/* Sends a real GBM dmabuf (from the render node) to a running X11 shell, as the display HAL
 * does, and waits for the buffer's release. With the filter flag (bit 0) the shell's render
 * filter imports it, draws it into its output ring and presents the output through DRI3.
 *
 * Build and run (against the desktop in $DISPLAY, the shell started by the smoke test or by
 * hand with $XDG_RUNTIME_DIR set):
 *   cc tests/x11/gbm-frame.c -o /tmp/gbm-frame $(pkg-config --cflags --libs gbm) && /tmp/gbm-frame [filter]
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <gbm.h>

enum { MSG_HELLO = 1, MSG_WINDOW_CREATE = 2, MSG_WINDOW_DESTROY = 4, MSG_DMABUF_FRAME = 8, MSG_GRALLOC_FRAME = 14, MSG_WINDOW_MODE = 15, MSG_DMABUF_RELEASE = 114 };

static int sock;
static void send_msg(int type, const int32_t *v, int n)
{
    uint32_t hdr[2] = { (uint32_t)type, (uint32_t)n * 4 };
    if (send(sock, hdr, sizeof hdr, MSG_NOSIGNAL) != (ssize_t)sizeof hdr ||
        (n && send(sock, v, (size_t)n * 4, MSG_NOSIGNAL) != (ssize_t)((size_t)n * 4))) {
        fprintf(stderr, "send failed: %s\n", strerror(errno));
        exit(1);
    }
}

static int send_frame(int type, const int32_t *v, int n, int fd)
{
    char control[CMSG_SPACE(sizeof(int))] = { 0 };
    struct iovec iov[2] = { { (uint32_t[]){ (uint32_t)type, (uint32_t)n * 4 }, 8 }, { (void *)v, (size_t)n * 4 } };
    struct msghdr mh = { .msg_iov = iov, .msg_iovlen = 2 };
    if (fd >= 0) {
        mh.msg_control = control;
        mh.msg_controllen = sizeof control;
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &fd, sizeof fd);
    }
    return sendmsg(sock, &mh, MSG_NOSIGNAL) < 0 ? -1 : 0;
}

/* one message from the shell: the 8-byte header, then exactly its payload (a stream
 * socket may coalesce several messages into one recvmsg, so each is read by length) */
static int recv_msg(uint32_t *type, int32_t *v, int max, int *fd_out)
{
    uint32_t hdr[2];
    size_t got = 0;
    while (got < sizeof hdr) {
        ssize_t n = recv(sock, (char *)hdr + got, sizeof hdr - got, MSG_WAITALL);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    if (getenv("GBM_FRAME_DEBUG")) fprintf(stderr, "hdr: type %u len %u\n", hdr[0], hdr[1]);
    *type = hdr[0];
    /* the length is bytes, not words: text payloads (a gamepad's name) need not be a multiple of 4 */
    if (hdr[1] > (uint32_t)max * 4) return -1;
    int words = (int)((hdr[1] + 3) / 4);
    if (words == 0) return 0;
    struct iovec iov = { v, hdr[1] };
    char control[CMSG_SPACE(sizeof(int))];
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control };
    if (recvmsg(sock, &mh, MSG_CMSG_CLOEXEC) <= 0) return -1;
    if (fd_out) {
        *fd_out = -1;
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) memcpy(fd_out, CMSG_DATA(cm), sizeof(int));
    }
    return words;
}

int main(int argc, char **argv)
{
    int filter = argc > 1 && !strcmp(argv[1], "filter");
    int framegen = argc > 1 && !strcmp(argv[1], "framegen");
    int gralloc = argc > 1 && !strcmp(argv[1], "gralloc");   /* GRALLOC_FRAME: a native handle over the same dmabuf */
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt) { fprintf(stderr, "XDG_RUNTIME_DIR not set\n"); return 1; }
    sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s/apklayer/shell.sock", rt);
    if (connect(sock, (struct sockaddr *)&a, sizeof a) < 0) { fprintf(stderr, "connect: %s\n", strerror(errno)); return 1; }

    const char *node = getenv("APKLAYER_TEST_RENDER_NODE");
    int drm = open(node && *node ? node : "/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (drm < 0) { fprintf(stderr, "no render node: %s\n", strerror(errno)); return 1; }
    struct gbm_device *dev = gbm_create_device(drm);
    const int BW = 200, BH = 150;
    struct gbm_bo *bo = gbm_bo_create(dev, BW, BH, gralloc ? GBM_FORMAT_ARGB8888 : GBM_FORMAT_XRGB8888, GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING);
    if (!bo) { fprintf(stderr, "no gbm bo\n"); return 1; }
    uint32_t stride = 0;
    void *map_data = NULL;
    void *map = gbm_bo_map(bo, 0, 0, BW, BH, GBM_BO_TRANSFER_WRITE, &stride, &map_data);
    if (!map) { fprintf(stderr, "gbm map failed\n"); return 1; }
    for (int y = 0; y < BH; y++)
        for (int x = 0; x < BW; x++)
            ((uint32_t *)((char *)map + y * stride))[x] = ((x * 255 / BW) << 16) | ((y * 255 / BH) << 8) | 0x40;
    gbm_bo_unmap(bo, map_data);
    int fd = gbm_bo_get_fd(bo);
    uint32_t offset = gbm_bo_get_offset(bo, 0);
    uint64_t mod = gbm_bo_get_modifier(bo);
    printf("gbm buffer %dx%d stride %u offset %u modifier 0x%llx fd %d\n", BW, BH, stride, offset, (unsigned long long)mod, fd);

    int32_t v[3] = { (int32_t)getpid() };
    send_frame(MSG_HELLO, v, 1, -1);
    send_msg(MSG_WINDOW_MODE, (int32_t[]){ 1, 1, 0 }, 3);
    /* WINDOW_CREATE: {id, w, h} utf8 "shm-path\0title": an empty shm path, a dmabuf-only window */
    struct { int32_t v[3]; char text[16]; } create = { { 1, 320, 240 }, "\0GBM Window" };
    int bytes = 12 + 1 + (int)strlen("GBM Window");
    send_msg(MSG_WINDOW_CREATE, (int32_t *)&create, (bytes + 3) / 4);   /* n counts 32-bit words */

    int32_t flags = filter ? 1 : framegen ? 2 << 14 : 0;
    /* a burst like a game's: the pass prepares (~100 ms) while frames keep arriving,
     * so the later ones go through it (and frame generation draws ahead between them) */
    int rounds = filter || framegen ? 30 : 4;
    for (int round = 0; round < rounds; round++) {
        if (gralloc) {
            /* GRALLOC_FRAME (shell.h): a native handle's metadata and fds, sent once, then
             * the buffer shown again. The fd is the same GBM dmabuf. */
            int first = round == 0;
            int32_t g[13 + 8] = { 0 };
            g[0] = 1; g[1] = 0; g[2] = BW; g[3] = BH; g[4] = (int32_t)(stride / 4);  /* stride in pixels */
            g[5] = 5;        /* HAL_PIXEL_FORMAT_BGRA_8888: GBM ARGB8888's bytes are B,G,R,A */
            g[6] = 0x2b00;   /* usage: SW/HW read, HW render, compositor */
            g[7] = first ? 1 : 0;
            g[8] = first ? 8 : 0;
            g[9] = 0; g[10] = 0; g[11] = BW; g[12] = BH;
            if (first) {
                /* the handle's ints as the shell sees them: version, numFds, numInts, private */
                g[13] = 12; g[14] = 1; g[15] = 8;
                g[16] = (int32_t)(stride / 4); g[17] = BW; g[18] = BH; g[19] = 5; g[20] = 0x2b00;
            }
            if (send_frame(MSG_GRALLOC_FRAME, g, 13 + g[8], first ? fd : -1) < 0) { fprintf(stderr, "gralloc frame send failed\n"); return 1; }
        } else {
            int32_t m[21] = { 0 };
            m[0] = 1; m[1] = round % 4; m[2] = 0x34325258; m[3] = BW; m[4] = BH; m[5] = 1;
            m[6] = (int32_t)(mod & 0xffffffff); m[7] = (int32_t)(mod >> 32);
            m[8] = (int32_t)stride; m[12] = (int32_t)offset;
            m[16] = 0; m[17] = 0; m[18] = BW; m[19] = BH; m[20] = flags;
            if (send_frame(MSG_DMABUF_FRAME, m, 21, fd) < 0) { fprintf(stderr, "frame send failed\n"); return 1; }
        }
        usleep(60000);
    }
    /* what the shell answered: releases, and the filter's own slot presents */
    int releases = 0;
    for (;;) {
        uint32_t type;
        int32_t rv[1024];
        int rfd = -1;
        fd_set rf;
        FD_ZERO(&rf); FD_SET(sock, &rf);
        struct timeval tv = { 2, 0 };
        int rc = select(sock + 1, &rf, NULL, NULL, &tv);
        if (rc <= 0) break;
        int n = recv_msg(&type, rv, 1024, &rfd);
        if (n < 0) break;
        printf("message %u (%d words)\n", type, n);
        if (type == MSG_DMABUF_RELEASE) releases++;
        if (rfd >= 0) close(rfd);
    }
    printf("releases: %d\n", releases);
    send_msg(MSG_WINDOW_DESTROY, (int32_t[]){ 1 }, 1);
    close(fd);
    gbm_bo_destroy(bo);
    gbm_device_destroy(dev);
    close(drm);
    return releases > 0 ? 0 : 1;
}
