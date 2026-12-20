/* Frame presentation on X11: the shell's dmabuf/shm buffers become X pixmaps and are
 * shown through Present (DRI3 for zero-copy, an XImage copy where DRI3 is unavailable).
 * Present completion is also the shell's vsync source. */
#include "x11shell.h"
#include <xcb/dri3.h>
#include <xcb/present.h>
#include <xcb/xcb_image.h>

#define DRM_FORMAT_XRGB8888 0x34325258u
#define DRM_FORMAT_ARGB8888 0x34325241u

static xcb_gcontext_t gc;
static uint32_t serial_next = 1;
struct pending { uint32_t serial; struct window *w; int buf; xcb_pixmap_t pixmap; };
static struct pending pending[64];

static xcb_gcontext_t get_gc(void)
{
    if (!gc) {
        gc = xcb_generate_id(xc);
        xcb_create_gc(xc, gc, root_window, 0, NULL);
    }
    return gc;
}

static xcb_pixmap_t blank_pixmap(struct window *w)
{
    xcb_pixmap_t p = xcb_generate_id(xc);
    xcb_create_pixmap(xc, 24, p, w->xwin, w->client_w > 0 ? w->client_w : w->w, w->client_h > 0 ? w->client_h : w->h);
    return p;
}

static void record(uint32_t serial, struct window *w, int buf, xcb_pixmap_t pixmap)
{
    for (unsigned i = 0; i < sizeof pending / sizeof *pending; i++)
        if (!pending[i].serial) {
            pending[i] = (struct pending){ serial, w, buf, pixmap };
            return;
        }
    if (pending[0].pixmap) xcb_free_pixmap(xc, pending[0].pixmap);
    memmove(pending, pending + 1, sizeof pending - sizeof *pending);
    memset(pending + sizeof pending / sizeof *pending - 1, 0, sizeof *pending);
}

/* Called by vsync.c on XCB_PRESENT_COMPLETE_NOTIFY: the pixmap is off screen, so the
 * producer may draw into its dmabuf again. pixmap != 0 only for short-lived shm copies;
 * dmabuf pixmaps stay in their slot until a new frame replaces them. */
void present_complete(uint32_t serial, uint64_t ust)
{
    (void)ust;
    for (unsigned i = 0; i < sizeof pending / sizeof *pending; i++)
        if (pending[i].serial == serial) {
            struct pending p = pending[i];
            memset(&pending[i], 0, sizeof *pending);
            if (p.pixmap) xcb_free_pixmap(xc, p.pixmap);
            if (p.w) send_msg(p.w->client, MSG_DMABUF_RELEASE, (int32_t[]){ p.w->id, p.buf }, 2);
            return;
        }
}

/* pixmap is owned by the slot (dmabuf, temporary = 0) or by this call (shm, temporary = 1). */
void window_present(struct window *w, xcb_pixmap_t pixmap, int buf, int temporary, const int32_t *damage)
{
    (void)damage;
    if (!pixmap || !w->mapped) { if (pixmap && temporary) xcb_free_pixmap(xc, pixmap); return; }
    uint32_t serial = serial_next++;
    if (have_present) {
        xcb_present_pixmap(xc, w->xwin, pixmap, serial,
                           0, 0, 0, 0, XCB_NONE, XCB_NONE, XCB_NONE,
                           0, 0, 0, 0, 0, NULL);
        record(serial, w, buf, temporary ? pixmap : 0);
    } else {
        xcb_copy_area(xc, pixmap, w->xwin, get_gc(), 0, 0, 0, 0, w->w, w->h);
        xcb_flush(xc);
        if (temporary) xcb_free_pixmap(xc, pixmap);
        send_msg(w->client, MSG_DMABUF_RELEASE, (int32_t[]){ w->id, buf }, 2);
    }
}

/* dmabuf: m[1] buf, m[2] fourcc, m[3] w, m[4] h, m[5] planes, m[6/7] modifier,
 * m[8..11] strides, m[12..15] offsets (shell.h MSG_DMABUF_FRAME). fds are borrowed. */
static xcb_pixmap_t import_dri3(struct window *w, const int32_t *m, const int *fds, int nfds)
{
    xcb_pixmap_t p = xcb_generate_id(xc);
    uint64_t mod = ((uint64_t)(uint32_t)m[7] << 32) | (uint32_t)m[6];
    xcb_void_cookie_t ck = xcb_dri3_pixmap_from_buffers_checked(xc, p, w->xwin, nfds,
        m[3], m[4], m[8], m[12], m[9], m[13], m[10], m[14], m[11], m[15],
        24, 32, mod, fds);
    xcb_generic_error_t *e = xcb_request_check(xc, ck);
    if (e) { free(e); return 0; }
    return p;
}

/* Linear single-plane 8888 dmabuf: copy it into an XImage pixmap. Works on Xvfb and on
 * servers without a usable DRI3 import (a modifier/non-GPU buffer). */
static xcb_pixmap_t copy_dmabuf(struct window *w, const int32_t *m, const int *fds, int nfds)
{
    if (nfds < 1 || (m[2] != DRM_FORMAT_XRGB8888 && m[2] != DRM_FORMAT_ARGB8888)) return 0;
    uint32_t stride = m[8], h = m[4], wpx = m[3];
    if (!stride || !h || !wpx || stride > 65536) return 0;
    size_t bytes = (size_t)stride * h;
    void *src = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fds[0], 0);
    if (src == MAP_FAILED) return 0;
    uint8_t *dst = malloc(bytes);
    if (!dst) { munmap(src, bytes); return 0; }
    memcpy(dst, src, bytes);
    munmap(src, bytes);
    xcb_pixmap_t p = xcb_generate_id(xc);
    xcb_create_pixmap(xc, 24, p, w->xwin, wpx, h);
    xcb_image_t *img = xcb_image_create(wpx, h, XCB_IMAGE_FORMAT_Z_PIXMAP, 32, 24, 32, 32,
        XCB_IMAGE_ORDER_LSB_FIRST, XCB_IMAGE_ORDER_LSB_FIRST, NULL, 0, dst);
    if (img) {
        xcb_image_put(xc, p, get_gc(), img, 0, 0, 0);
        xcb_image_destroy(img);   /* does not free dst: base was NULL, data was dst */
    }
    free(dst);
    return p;
}

void window_dmabuf_frame(struct window *w, const int32_t *m, const int *fds, int nfds)
{
    int buf = m[1];
    if (buf < 0 || buf >= DBUF_MAX) return;
    if (nfds > 0) {
        xcb_pixmap_t p = 0;
        if (have_dri3) p = import_dri3(w, m, fds, nfds);
        if (!p) p = copy_dmabuf(w, m, fds, nfds);
        if (getenv("APKLAYER_DEBUG_INPUT")) fprintf(stderr, "[x11-shell] dmabuf %d: %dx%d fourcc %x mod %llx -> pixmap %u\n",
            buf, m[3], m[4], m[2], (unsigned long long)(((uint64_t)(uint32_t)m[7] << 32) | (uint32_t)m[6]), p);
        if (w->dbufs[buf].pixmap) xcb_free_pixmap(xc, w->dbufs[buf].pixmap);
        w->dbufs[buf].pixmap = p;
        w->dbufs[buf].valid = p != 0;
        if (p && (m[3] != w->w || m[4] != w->h)) { w->w = m[3]; w->h = m[4]; }
    }
    if (w->dbufs[buf].valid) {
        int32_t damage[4] = { m[16], m[17], m[18], m[19] };
        window_present(w, w->dbufs[buf].pixmap, buf, 0, damage);
    } else if (nfds > 0) {
        send_msg(w->client, MSG_DMABUF_RELEASE, (int32_t[]){ w->id, buf }, 2);
    }
}

/* shm frames (WINDOW_CREATE carries a file of two ARGB buffers) */
void window_frame(struct window *w, int buf, const int32_t *damage)
{
    if (!w->map || !w->mapped) return;
    size_t bytes = (size_t)w->w * w->h * 4;
    if ((size_t)buf * bytes + bytes > w->map_len) return;
    xcb_pixmap_t p = blank_pixmap(w);
    xcb_image_t *img = xcb_image_create(w->w, w->h, XCB_IMAGE_FORMAT_Z_PIXMAP, 32, 24, 32, 32,
        XCB_IMAGE_ORDER_LSB_FIRST, XCB_IMAGE_ORDER_LSB_FIRST, NULL, 0, (uint8_t *)w->map + (size_t)buf * bytes);
    if (img) {
        xcb_image_put(xc, p, get_gc(), img, 0, 0, 0);
        xcb_image_destroy(img);
    }
    window_present(w, p, buf, 1, damage);
}
