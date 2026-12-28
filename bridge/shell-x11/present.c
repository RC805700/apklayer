/* Frame presentation on X11: the shell's dmabuf/shm buffers become X pixmaps and are
 * shown through Present (DRI3 for zero-copy, an XImage copy where DRI3 is unavailable).
 * Present completion is also the shell's vsync source, and it releases the app's
 * buffer or the render filter's output slot.
 *
 * The chain matches bridge/shell/dmabuf.c: window_dmabuf_show tries the render filter
 * (sharpen_win_show) first and falls back to the app's own buffer (window_dmabuf_attach). */
#include "x11shell.h"
#include <xcb/dri3.h>
#include <xcb/present.h>
#include <xcb/shm.h>
#include <xcb/xfixes.h>
#include <xcb/xcb_image.h>
#include <sys/shm.h>

#define DRM_FORMAT_XRGB8888 0x34325258u
#define DRM_FORMAT_ARGB8888 0x34325241u
#define DRM_FORMAT_XBGR8888 0x34324258u
#define DRM_FORMAT_ABGR8888 0x34324241u
#define DRM_FORMAT_RGB565   0x36314752u

/* One Present request in flight: the app buffer it showed (released to the app when the
 * compositor is done), or the render filter's output slot (slot >= 0, released to the pass),
 * and a temporary pixmap (shm copies) that this side frees on completion. */
struct pending { uint32_t serial; struct window *w; int buf; int slot; int release_msg; xcb_pixmap_t pixmap; };
static struct pending pending[64];
static uint32_t serial_next = 1;
static xcb_gcontext_t gc;

/* Buffer buf goes back to the app: once for each frame it sent (dbuf_held). */
void window_dmabuf_release(struct window *w, int buf)
{
    if (!w || buf < 0 || buf >= DBUF_MAX || !(w->dbuf_held & (1u << buf))) return;
    w->dbuf_held &= ~(1u << buf);
    send_msg(w->client, MSG_DMABUF_RELEASE, (int32_t[]){ w->id, buf }, 2);
}

static void release_app(struct window *w, int release_msg, int buf)
{
    if (!w || !release_msg) return;
    if (release_msg == MSG_DMABUF_RELEASE) {
        if (buf >= 0 && fgwin_holds(w, buf)) return;  /* frame generation still reads it: it releases when done */
        window_dmabuf_release(w, buf);
    } else send_msg(w->client, release_msg, (int32_t[]){ w->id, buf }, 2);
}

static xcb_gcontext_t get_gc(void)
{
    if (!gc) {
        gc = xcb_generate_id(xc);
        xcb_create_gc(xc, gc, root_window, 0, NULL);
    }
    return gc;
}

static xcb_pixmap_t blank_pixmap(struct window *w, int width, int height)
{
    xcb_pixmap_t p = xcb_generate_id(xc);
    xcb_create_pixmap(xc, 24, p, w->xwin, width, height);
    return p;
}

/* MIT-SHM pool for CPU-presented pictures (copy_dmabuf on Xvfb, shm_show splash/initial frames).
 * Upstream X11 presenters (Mesa WSI, Pixelflow) reuse attached segments instead of sending every
 * frame over the X11 socket with core PutImage: ~2-2.5x faster and no per-frame malloc of a full
 * frame. Three segments let the server still read one while we fill the next; a ShmCompletion event
 * clears busy. If all are busy (rare), the caller falls back to xcb_image_put. */
#define SHM_POOL 3
struct shm_seg {
    xcb_shm_seg_t id;
    void *addr;
    size_t size;
    int busy;
};
static struct shm_seg shm[SHM_POOL];
static int shm_ready = -1;

static int shm_attach(struct shm_seg *s, size_t size)
{
    if (s->id) { xcb_shm_detach(xc, s->id); shmdt(s->addr); s->id = 0; s->addr = NULL; s->size = 0; }
    int id = shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
    if (id < 0) return -1;
    void *addr = shmat(id, NULL, 0);
    if (addr == (void *)-1) { shmctl(id, IPC_RMID, NULL); return -1; }
    xcb_shm_seg_t seg = xcb_generate_id(xc);
    xcb_generic_error_t *e = xcb_request_check(xc, xcb_shm_attach_checked(xc, seg, (uint32_t)id, 0));
    shmctl(id, IPC_RMID, NULL);   /* both sides keep their attachment; the segment goes when both detach */
    if (e) { if (debug_input) fprintf(stderr, "[x11-shell] ShmAttach refused: error %u\n", e->error_code); free(e); shmdt(addr); return -1; }
    s->id = seg; s->addr = addr; s->size = size; s->busy = 0;
    if (debug_input) fprintf(stderr, "[x11-shell] dmabuf/gralloc SHM segment %zu bytes attached\n", size);
    return 0;
}

/* Copy `bytes` of packed 24/32-bit pixels into a free segment and ShmPutImage them onto drawable.
 * 1: sent through shared memory, 0: caller should use core PutImage. */
static int shm_put_pixels(xcb_drawable_t drawable, const uint8_t *data, size_t bytes, uint16_t w, uint16_t h)
{
    if (!have_shm || shm_ready == 0 || bytes > (1u << 28)) return 0;
    struct shm_seg *s = NULL;
    for (int i = 0; i < SHM_POOL; i++) if (!shm[i].busy && shm[i].size >= bytes) { s = &shm[i]; break; }
    if (!s) {
        for (int i = 0; i < SHM_POOL; i++) if (!shm[i].busy) { s = &shm[i]; break; }
        if (!s) return 0;
        if (s->size < bytes && shm_attach(s, bytes) < 0) { shm_ready = 0; return 0; }
    }
    memcpy(s->addr, data, bytes);
    xcb_shm_put_image(xc, drawable, get_gc(), w, h, 0, 0, w, h, 0, 0, 24,
                      XCB_IMAGE_FORMAT_Z_PIXMAP, 1, s->id, 0);
    s->busy = 1;
    return 1;
}

void shm_complete(xcb_shm_seg_t seg)
{
    for (int i = 0; i < SHM_POOL; i++) if (shm[i].id == seg) shm[i].busy = 0;
}

static void record(uint32_t serial, struct window *w, int buf, int slot, int release_msg, xcb_pixmap_t pixmap)
{
    for (unsigned i = 0; i < sizeof pending / sizeof *pending; i++)
        if (!pending[i].serial) {
            pending[i] = (struct pending){ serial, w, buf, slot, release_msg, pixmap };
            return;
        }
    /* too many in flight (a compositor that never answers): drop the oldest */
    if (pending[0].pixmap) xcb_free_pixmap(xc, pending[0].pixmap);
    memmove(pending, pending + 1, sizeof pending - sizeof *pending);
    memset(pending + sizeof pending / sizeof *pending - 1, 0, sizeof *pending);
}

/* Called by vsync.c on XCB_PRESENT_COMPLETE_NOTIFY: the pixmap is off screen, so the
 * producer may draw into its dmabuf again (or the render filter reuse its slot). */
void present_complete(uint32_t serial, uint64_t ust)
{
    (void)ust;
    for (unsigned i = 0; i < sizeof pending / sizeof *pending; i++)
        if (pending[i].serial == serial) {
            struct pending p = pending[i];
            memset(&pending[i], 0, sizeof *pending);
            if (p.pixmap) xcb_free_pixmap(xc, p.pixmap);
            if (p.slot >= 0) sharpen_win_slot_released(p.w, p.slot);
            else if (p.w && p.release_msg) release_app(p.w, p.release_msg, p.buf);
            return;
        }
}

/* The window goes away (the app closed it or exited): the presents still in flight will
 * never complete on it, so release now what they hold - the app's buffers (its render
 * thread waits for them: a closed window must not leave the process stuck) or the filter's
 * slots. A completion that comes later finds no entry for that serial. */
void present_forget_window(struct window *w)
{
    for (unsigned i = 0; i < sizeof pending / sizeof *pending; i++)
        if (pending[i].serial && pending[i].w == w) {
            struct pending p = pending[i];
            memset(&pending[i], 0, sizeof *pending);
            if (p.pixmap) xcb_free_pixmap(xc, p.pixmap);
            if (p.slot >= 0) sharpen_win_slot_released(p.w, p.slot);
            else if (p.release_msg) release_app(p.w, p.release_msg, p.buf);
        }
}

/* The window's content size in pixels: what the WM gave it (CONFIGURE) or the creation size. */
static void window_pixels(const struct window *w, int *cw, int *ch)
{
    *cw = w->client_w > 0 ? w->client_w : w->w;
    *ch = w->client_h > 0 ? w->client_h : w->h;
}

/* A pixmap of the window's size with pixmap (bw x bh) copied unscaled onto black, clipped by
 * the window: as a Wayland surface larger or smaller than its window is. Present would
 * stretch a buffer of another size than the window (a frame drawn before the app took a
 * resize). free_src: the caller hands pixmap over (it is ours to free). */
static xcb_pixmap_t fit_pixmap(struct window *w, xcb_pixmap_t pixmap, int bw, int bh, int free_src)
{
    int cw, ch;
    window_pixels(w, &cw, &ch);
    xcb_pixmap_t fitted = xcb_generate_id(xc);
    xcb_create_pixmap(xc, 24, fitted, w->xwin, cw, ch);
    uint32_t black = screen->black_pixel;
    xcb_change_gc(xc, get_gc(), XCB_GC_FOREGROUND, &black);
    xcb_rectangle_t all = { 0, 0, (uint16_t)cw, (uint16_t)ch };
    xcb_poly_fill_rectangle(xc, fitted, get_gc(), 1, &all);
    if (bw > 0 && bh > 0)
        xcb_copy_area(xc, pixmap, fitted, get_gc(), 0, 0, 0, 0,
                      (uint16_t)(bw < cw ? bw : cw), (uint16_t)(bh < ch ? bh : ch));
    if (free_src) xcb_free_pixmap(xc, pixmap);
    return fitted;
}

/* Shows pixmap (bw x bh) for the window. temporary: this call owns the pixmap (a shm copy), freed
 * on completion. release_msg: MSG_DMABUF_RELEASE / MSG_RELEASE to the app (0: none).
 * Present scales the pixmap to the window, so a buffer of another size than the window (drawn
 * before the app took a resize) would show stretched: it is copied unscaled onto black instead,
 * clipped by the window, as a Wayland surface larger or smaller than its window is. */
/* Present's update_area: an XFixes region cached per window, so the compositor only recomposes
 * the damaged rect instead of the whole window (XPresentPixmap/picom). 0 = full window. */
static xcb_xfixes_region_t present_damage(struct window *w, const int32_t *damage, int cw, int ch)
{
    if (!damage || damage[2] <= 0 || damage[3] <= 0 || damage[2] >= cw || damage[3] >= ch) return XCB_NONE;
    int16_t x = (int16_t)damage[0], y = (int16_t)damage[1];
    uint16_t rw = (uint16_t)damage[2], rh = (uint16_t)damage[3];
    if (x < 0) { rw = (uint16_t)((int)rw + x); x = 0; }
    if (y < 0) { rh = (uint16_t)((int)rh + y); y = 0; }
    if (x + rw > cw) rw = (uint16_t)(cw - x);
    if (y + rh > ch) rh = (uint16_t)(ch - y);
    if (!rw || !rh) return XCB_NONE;
    xcb_rectangle_t rect = { x, y, rw, rh };
    if (!w->damage_region) {
        w->damage_region = xcb_generate_id(xc);
        xcb_xfixes_create_region(xc, w->damage_region, 1, &rect);
    } else xcb_xfixes_set_region(xc, w->damage_region, 1, &rect);
    return w->damage_region;
}

static void present_pixmap(struct window *w, xcb_pixmap_t pixmap, int bw, int bh, int buf, int temporary, int release_msg, const int32_t *damage)
{
    int cw, ch;
    window_pixels(w, &cw, &ch);
    if (!pixmap) {
        if (release_msg) release_app(w, release_msg, buf);
        return;
    }
    int same_size = bw == cw && bh == ch;
    xcb_xfixes_region_t update = same_size ? present_damage(w, damage, cw, ch) : XCB_NONE;
    if (bw <= 0 || bh <= 0 || !same_size) {
        pixmap = fit_pixmap(w, pixmap, bw, bh, temporary);
        temporary = 1;
    }
    /* mapped on the first frame: the window appears with content instead of staying black
     * through the app's boot (the WM then tiles it and both it and the display resize) */
    if (!w->mapped) { xcb_map_window(xc, w->xwin); w->mapped = 1; }
    uint32_t serial = serial_next++;
    if (have_present) {
        xcb_present_pixmap(xc, w->xwin, pixmap, serial,
                           XCB_NONE, update, 0, 0, XCB_NONE, XCB_NONE, XCB_NONE,
                           0, 0, 0, 0, 0, NULL);
        record(serial, w, buf, -1, release_msg, temporary ? pixmap : 0);
    } else {
        xcb_copy_area(xc, pixmap, w->xwin, get_gc(), 0, 0, 0, 0, (uint16_t)cw, (uint16_t)ch);
        xcb_flush(xc);
        if (temporary) xcb_free_pixmap(xc, pixmap);
        if (release_msg) release_app(w, release_msg, buf);
    }
}

/* The splash logo of a window that has not presented its first frame (splash_x11.c): shown
 * when the window is created and again when a WM resize or Expose needs it repainted. */
void window_show_splash(struct window *w)
{
    if (!w || w->framed) return;
    int cw, ch;
    window_pixels(w, &cw, &ch);
    xcb_pixmap_t p = window_splash_pixmap(w, cw, ch);
    if (!p) return;
    present_pixmap(w, p, cw, ch, -1, 1, 0, NULL);
}

/* The render filter's output slot: the pixmap holds the slot's dmabuf and the slot goes
 * back to the pass on completion (sharpen_win_x11.c). */
void window_present_slot(struct window *w, xcb_pixmap_t pixmap, int bw, int bh, int slot)
{
    int cw, ch;
    window_pixels(w, &cw, &ch);
    if (!pixmap) { sharpen_win_slot_released(w, slot); return; }
    if (bw != cw || bh != ch) {
        /* shown clipped instead of dropped (a dropped frame starves the picture during a
         * resize): the slot's pixels are copied, so the slot goes back right away */
        pixmap = fit_pixmap(w, pixmap, bw, bh, 1);
        sharpen_win_slot_released(w, slot);
        slot = -1;
    }
    if (!w->mapped) { xcb_map_window(xc, w->xwin); w->mapped = 1; }
    uint32_t serial = serial_next++;
    xcb_present_pixmap(xc, w->xwin, pixmap, serial,
                       0, 0, 0, 0, XCB_NONE, XCB_NONE, XCB_NONE,
                       0, 0, 0, 0, 0, NULL);
    record(serial, w, -1, slot, 0, pixmap);
}

/* dmabuf: m[1] buf, m[2] fourcc, m[3] w, m[4] h, m[5] planes, m[6/7] modifier,
 * m[8..11] strides, m[12..15] offsets (shell.h MSG_DMABUF_FRAME). fds are borrowed: the
 * request takes its copies (libxcb closes the fds it sends), so the caller's stay usable
 * for the copy fallback and for the render filter's own import. */
static xcb_pixmap_t import_dri3(struct window *w, const int32_t *m, const int *fds, int nfds)
{
    xcb_pixmap_t p = xcb_generate_id(xc);
    uint64_t mod = ((uint64_t)(uint32_t)m[7] << 32) | (uint32_t)m[6];
    int32_t dupfds[4];
    for (int i = 0; i < nfds && i < 4; i++) dupfds[i] = dup(fds[i]);
    /* Unchecked void request: no xcb_request_check round-trip per frame (KWin/Mesa/GameNative
     * all import this way). A refusal arrives as an async X error, handled by present_import_error. */
    xcb_dri3_pixmap_from_buffers(xc, p, w->xwin, nfds,
        m[3], m[4], m[8], m[12], m[9], m[13], m[10], m[14], m[11], m[15],
        24, 32, mod, dupfds);
    return p;
}

/* An async X error on a DRI3 PixmapFromBuffers (main.c): the buffer could not be imported.
 * Forget the slot so the app's buffer goes back instead of stalling the producer. */
void present_import_error(xcb_pixmap_t p)
{
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &windows[i];
        for (int b = 0; b < DBUF_MAX; b++)
            if (w->dbufs[b].pixmap == p && w->dbufs[b].valid) {
                if (debug_input) fprintf(stderr, "[x11-shell] DRI3 refused pixmap %u (buffer %d)\n", p, b);
                w->dbufs[b].pixmap = 0;
                w->dbufs[b].valid = 0;
                sharpen_win_forget(w, b);
                window_dmabuf_release(w, b);
                return;
            }
    }
}

/* Drop one app buffer's import and give the buffer back (a size change replaces all slots). */
static void drop_dbuf(struct window *w, int buf)
{
    if (w->dbufs[buf].pixmap) { sharpen_win_forget(w, buf); xcb_free_pixmap(xc, w->dbufs[buf].pixmap); }
    w->dbufs[buf].pixmap = 0;
    w->dbufs[buf].valid = 0;
    window_dmabuf_release(w, buf);
}

/* Linear single-plane 8888 dmabuf: copy it into an XImage pixmap. Works on Xvfb and on
 * servers without a usable DRI3 import (a modifier/non-GPU buffer). */
static xcb_pixmap_t copy_dmabuf(struct window *w, const int32_t *m, const int *fds, int nfds)
{
    uint32_t fourcc = (uint32_t)m[2];
    int swap = fourcc == DRM_FORMAT_ABGR8888 || fourcc == DRM_FORMAT_XBGR8888;   /* R,B in memory order: X wants B,G,R */
    if (nfds < 1 || (fourcc != DRM_FORMAT_XRGB8888 && fourcc != DRM_FORMAT_ARGB8888 && !swap)) { if (debug_input) fprintf(stderr, "[x11-shell] copy: format %x nfds %d\n", m[2], nfds); return 0; }
    uint32_t stride = m[8], h = m[4], wpx = m[3];
    size_t row = (size_t)wpx * 4;
    if (!stride || !h || !wpx || stride > 65536 || stride < row || h > 65535 || wpx > 65535) return 0;
    size_t mapped = (size_t)stride * h, bytes = row * h;
    void *src = mmap(NULL, mapped, PROT_READ, MAP_SHARED, fds[0], 0);
    if (src == MAP_FAILED) { if (debug_input) fprintf(stderr, "[x11-shell] copy: mmap %zu bytes of fd %d: %s\n", mapped, fds[0], strerror(errno)); return 0; }
    uint8_t *dst = malloc(bytes);
    if (!dst) { munmap(src, mapped); return 0; }
    /* PutImage takes packed rows, while GBM dmabufs have an aligned stride: repack row by row,
     * swapping R and B for Android's RGBA_8888 (the same pixels as 24-bit X B,G,R). */
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = (const uint8_t *)src + (size_t)y * stride;
        uint8_t *d = dst + (size_t)y * row;
        if (swap) for (size_t x = 0; x < wpx; x++, s += 4, d += 4) {
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 0;
        } else memcpy(d, s, row);
    }
    munmap(src, mapped);
    xcb_pixmap_t p = xcb_generate_id(xc);
    xcb_create_pixmap(xc, 24, p, w->xwin, wpx, h);
    if (!shm_put_pixels(p, dst, bytes, (uint16_t)wpx, (uint16_t)h)) {
        xcb_image_t *img = xcb_image_create(wpx, h, XCB_IMAGE_FORMAT_Z_PIXMAP, 32, 24, 32, 32,
            XCB_IMAGE_ORDER_LSB_FIRST, XCB_IMAGE_ORDER_LSB_FIRST, NULL, 0, dst);
        if (img) {
            xcb_image_put(xc, p, get_gc(), img, 0, 0, 0);
            xcb_image_destroy(img);   /* does not free dst: base was NULL, data was dst */
        }
    }
    free(dst);
    return p;
}

/* The app's own buffer, as it is (dmabuf.c window_dmabuf_attach). */
void window_dmabuf_attach(struct window *w, int buf, const int32_t *damage)
{
    if (buf < 0 || buf >= DBUF_MAX || !w->dbufs[buf].valid) return;  /* a stale index: attaching nothing would blank the window */
    w->framed = 1;
    w->plain_buf = buf;
    present_pixmap(w, w->dbufs[buf].pixmap, w->dbufs[buf].bw, w->dbufs[buf].bh, buf, 0, MSG_DMABUF_RELEASE, damage);
}

/* The app's buffer through the render filter when it can draw it, then frame generation
 * (over filtered pictures or the app's own), else as it is (dmabuf.c window_dmabuf_show). */
void window_dmabuf_show(struct window *w, int buf, const int32_t *damage)
{
    fgwin_rate(w, buf);                    /* a game at a whole multiple of the display's rate: its own frames go the plain way */
    if (sharpen_win_show(w, buf)) return;  /* the render filter: frame generation, when on, takes its pictures */
    if (fgwin_frame(w, buf)) return;
    window_dmabuf_attach(w, buf, damage);
}

void window_dmabuf_frame(struct window *w, const int32_t *m, const int *fds, int nfds)
{
    int buf = m[1];
    if (buf < 0 || buf >= DBUF_MAX) return;
    w->dbuf_held |= 1u << buf;
    sharpen_win_new_frame(w, buf);
    if (nfds > 0) {
        /* fds come only on the first frame naming a buffer (or after a size change): import once
         * and cache the pixmap by index, as the Wayland shell caches wl_buffers (dmabuf.c). */
        if (m[3] > 0 && m[4] > 0 && (m[3] != w->w || m[4] != w->h)) {
            for (int i = 0; i < DBUF_MAX; i++) if (i != buf && w->dbufs[i].pixmap) drop_dbuf(w, i);
            w->w = m[3]; w->h = m[4];
        }
        if (w->dbufs[buf].pixmap) { sharpen_win_forget(w, buf); xcb_free_pixmap(xc, w->dbufs[buf].pixmap); w->dbufs[buf].pixmap = 0; }
        xcb_pixmap_t p = have_dri3 ? import_dri3(w, m, fds, nfds) : 0;
        if (!p) p = copy_dmabuf(w, m, fds, nfds);
        if (debug_input) fprintf(stderr, "[x11-shell] dmabuf %d: %dx%d fourcc %x mod %llx -> pixmap %u\n",
            buf, m[3], m[4], m[2], (unsigned long long)(((uint64_t)(uint32_t)m[7] << 32) | (uint32_t)m[6]), p);
        w->dbufs[buf].pixmap = p;
        w->dbufs[buf].valid = p != 0;
        w->dbufs[buf].bw = m[3]; w->dbufs[buf].bh = m[4];
        sharpen_win_import(w, buf, m, fds, nfds);   /* dups what the filter keeps (only with fds) */
    }
    if (w->dbufs[buf].valid) {
        int32_t damage[4] = { m[16], m[17], m[18], m[19] };
        window_dmabuf_show(w, buf, damage);
    } else if (nfds > 0) {
        window_dmabuf_release(w, buf);
    }
}

/* Android's HAL_PIXEL_FORMAT_* as the DRM fourcc of the same memory: Android names the
 * channels in memory order (RGBA_8888 is R,G,B,A bytes), DRM names them by the
 * little-endian word (ABGR8888). */
static uint32_t fourcc_from_android(int32_t format)
{
    switch (format) {
    case 1: return DRM_FORMAT_ABGR8888;   /* RGBA_8888 */
    case 2: return DRM_FORMAT_XBGR8888;   /* RGBX_8888 */
    case 4: return DRM_FORMAT_RGB565;     /* RGB_565 */
    case 5: return DRM_FORMAT_ARGB8888;   /* BGRA_8888 */
    default: return 0;                   /* YUV and the like: their planes' layout is in the handle's private ints */
    }
}

/* A device gralloc buffer (Halium) as the dmabuf descriptor the import takes: the handle's
 * fds plus the frame's metadata, no android_wlegl needed. m is GRALLOC_FRAME (shell.h): id,
 * buf, w, h, stride in pixels, android format, usage, num_fds, num_ints, damage x,y,w,h,
 * ints[]; fds are the handle's (the caller closes them after this returns, so anything
 * kept - the pixmap's fd is duped by import_dri3 - is duped here). */
void window_gralloc_frame(struct window *w, const int32_t *m, uint32_t len, const int *fds, int nfds)
{
    (void)len;
    int buf = m[1];
    if (buf < 0 || buf >= DBUF_MAX) return;
    w->dbuf_held |= 1u << buf;
    sharpen_win_new_frame(w, buf);
    int32_t d[20] = { 0 };
    uint32_t fourcc = fourcc_from_android(m[5]);
    int bpp = fourcc == DRM_FORMAT_RGB565 ? 2 : 4;
    int have = nfds > 0 && fourcc && m[2] > 0 && m[3] > 0 && m[4] > 0 && m[4] < 65536;
    if (have) {
        if (m[2] != w->w || m[3] != w->h) {
            for (int i = 0; i < DBUF_MAX; i++) if (i != buf && w->dbufs[i].pixmap) drop_dbuf(w, i);
            w->w = m[2]; w->h = m[3];
        }
        d[1] = buf; d[2] = (int32_t)fourcc; d[3] = m[2]; d[4] = m[3]; d[5] = 1;
        d[8] = m[4] * bpp;   /* gralloc strides in pixels, dmabuf ones in bytes */
        if (w->dbufs[buf].pixmap) { sharpen_win_forget(w, buf); xcb_free_pixmap(xc, w->dbufs[buf].pixmap); w->dbufs[buf].pixmap = 0; }
        xcb_pixmap_t p = have_dri3 ? import_dri3(w, d, fds, nfds) : 0;
        if (!p) p = copy_dmabuf(w, d, fds, nfds);
        if (debug_input)
            fprintf(stderr, "[x11-shell] gralloc %d: %dx%d stride %d format %d -> pixmap %u\n",
                    buf, m[2], m[3], m[4], m[5], p);
        w->dbufs[buf].pixmap = p;
        w->dbufs[buf].valid = p != 0;
        w->dbufs[buf].bw = m[2]; w->dbufs[buf].bh = m[3];
        sharpen_win_import(w, buf, d, fds, nfds);   /* dups what the filter keeps */
    }
    if (w->dbufs[buf].valid) {
        int32_t damage[4] = { m[9], m[10], m[11], m[12] };
        window_dmabuf_show(w, buf, damage);
    } else if (nfds > 0) {
        window_dmabuf_release(w, buf);
    }
}

/* shm frames (WINDOW_CREATE carries a file of two ARGB buffers): a wl_buffer's release
 * is MSG_RELEASE to the app. The file's buffers keep their creation size, also after a
 * resize of the window (the app then draws through dmabufs). */
/* Copies the shm frame buf onto a fresh pixmap and shows it. release: the app gets
 * MSG_RELEASE back when the show completes (a repaint of the same frame must not). */
static void shm_show(struct window *w, int buf, int release, const int32_t *damage)
{
    size_t bytes = (size_t)w->map_w * w->map_h * 4;
    if (!bytes || (size_t)buf * bytes + bytes > w->map_len) return;
    xcb_pixmap_t p = blank_pixmap(w, w->map_w, w->map_h);
    const uint8_t *src = (const uint8_t *)w->map + (size_t)buf * bytes;
    if (!shm_put_pixels(p, src, bytes, (uint16_t)w->map_w, (uint16_t)w->map_h)) {
        xcb_image_t *img = xcb_image_create(w->map_w, w->map_h, XCB_IMAGE_FORMAT_Z_PIXMAP, 32, 24, 32, 32,
            XCB_IMAGE_ORDER_LSB_FIRST, XCB_IMAGE_ORDER_LSB_FIRST, NULL, 0, (uint8_t *)src);
        if (img) {
            xcb_image_put(xc, p, get_gc(), img, 0, 0, 0);
            xcb_image_destroy(img);
        }
    }
    present_pixmap(w, p, w->map_w, w->map_h, buf, 1, release ? MSG_RELEASE : 0, damage);
}

void window_frame(struct window *w, int buf, const int32_t *damage)
{
    if (!w->map) return;
    w->framed = 1;
    w->last_buf = buf; w->have_last = 1;
    shm_show(w, buf, 1, damage);
}

/* The server dropped the window's content (a WM reparented or resized it after the
 * frame was shown and the app does not draw again): the shm buffer is still mapped,
 * so the last frame is shown again - without a second MSG_RELEASE to the app. */
void window_expose(struct window *w)
{
    if (!w->framed) { window_show_splash(w); return; }
    if (!w->map || !w->have_last) return;
    shm_show(w, w->last_buf, 0, NULL);
}
