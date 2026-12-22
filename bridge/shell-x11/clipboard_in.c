/* Incoming clipboard from the desktop: reads a selection stage by stage (TARGETS, text,
 * HTML, image, uri-list), with INCR, and sends it to the app as MSG_CLIPBOARD (text) or
 * MSG_CLIPBOARD_RICH (files in the clip directory). See clipboard.c for the outgoing side. */
#include "x11shell.h"
#include <ctype.h>
#include <dirent.h>
#include <limits.h>

#define CLIP_TEXT_MAX (4u << 20)
#define CLIP_HTML_MAX (4u << 20)
#define CLIP_IMAGE_MAX (16u << 20)
#define CLIP_FILES_MAX (128u << 20)
#define CLIP_FILE_MAX (128u << 20)
#define CLIP_FILES_N 128
#define CLIP_INLINE_MAX 30000

struct part { uint8_t *data; size_t len; };

static xcb_window_t in_win;
static xcb_atom_t in_prop, a_clipboard, a_primary, a_targets, a_utf8, a_string, a_uri, a_html, a_png, a_incr;
static xcb_atom_t a_text_utf8, a_text_plain, a_image;

static int shared_dir(void)
{
    const char *s = getenv("APKLAYER_SANDBOX");
    return s && !strcmp(s, "1");
}

struct incoming {
    int active;
    xcb_atom_t selection;
    struct client *target;
    int pid;
    int primary;                  /* reading PRIMARY (text only) */
    int state;                    /* 0 targets, 1 data stage, 2 INCR chunks */
    struct { xcb_atom_t atom; int kind; } req[K_N];
    int nreq, cur;
    struct part got[K_N];
    char image_mime[64];
    uint8_t *buf; size_t len, cap;   /* the stage being transferred */
    int overflow;
};
static struct incoming in;

static void in_reset(void)
{
    for (int i = 0; i < K_N; i++) { free(in.got[i].data); in.got[i] = (struct part){ 0 }; }
    free(in.buf);
    memset(&in, 0, sizeof in);
}

static size_t kind_cap(int kind)
{
    switch (kind) {
    case K_TEXT: return CLIP_TEXT_MAX;
    case K_HTML: return CLIP_HTML_MAX;
    case K_IMAGE: return CLIP_IMAGE_MAX;
    default: return 4u << 20;
    }
}

/* fnv signature of a rich selection (Wayland's clip_sig): an echo of the app's own copy is not sent back. */
static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ULL;
    return h;
}
static uint64_t rich_sig(const struct part *text, const struct part *html, const struct part *img, const char *uris, size_t ul)
{
    uint64_t h = 14695981039346656037ULL;
    const struct part *ps[3] = { text, html, img };
    for (int i = 0; i < 3; i++) {
        uint64_t n = ps[i]->len;
        h = fnv(h, &n, sizeof n);
        if (n) h = fnv(h, ps[i]->data, (size_t)n);
    }
    h = fnv(h, &ul, sizeof ul);
    if (ul) h = fnv(h, uris, ul);
    return h ? h : 1;
}

static void uri_decode(char *out, const char *s, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            char h[3] = { s[i + 1], s[i + 2], 0 };
            out[o++] = (char)strtol(h, NULL, 16);
            i += 2;
        } else out[o++] = s[i];
    }
    out[o] = 0;
}

/* The desktop's copied files (uri-list of file:// regular files, bounded) copied into a fresh
 * files-in-* directory of the clip directory: how many; dir gets the path. */
static int clip_copy_in(const char *uris, size_t len, char *dir, size_t size)
{
    static unsigned seq;
    const char *d = clip_dir();
    dir[0] = 0;
    if (!d || !uris || !len) return 0;
    snprintf(dir, size, "%s/files-in-%u-%u", d, (unsigned)getpid(), ++seq);
    int shared = shared_dir();
    if (mkdir(dir, shared ? 0777 : 0700) < 0) { dir[0] = 0; return 0; }
    if (shared) chmod(dir, 0777);
    int kept = 0;
    size_t total = 0;
    for (const char *p = uris, *end = uris + len; p < end && kept < CLIP_FILES_N;) {
        const char *eol = memchr(p, '\n', (size_t)(end - p)), *line = p;
        size_t n = eol ? (size_t)(eol - p) : (size_t)(end - p);
        p = eol ? eol + 1 : end;
        while (n && (line[n - 1] == '\r' || line[n - 1] == ' ')) n--;
        if (n < 8 || strncmp(line, "file://", 7)) continue;
        line += 7; n -= 7;
        if (*line != '/') {
            const char *slash = memchr(line, '/', n);
            if (!slash || slash - line != 9 || strncmp(line, "localhost", 9)) continue;
            n -= (size_t)(slash - line); line = slash;
        }
        char path[PATH_MAX], name[NAME_MAX + 1], out[PATH_MAX + NAME_MAX + 2];
        if (n >= sizeof path) continue;
        uri_decode(path, line, n);
        const char *slash = strrchr(path, '/'), *base = slash && slash[1] ? slash + 1 : "file";
        struct stat st;
        int fd_in = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd_in < 0) continue;
        if (fstat(fd_in, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (size_t)st.st_size > CLIP_FILE_MAX ||
            total + (size_t)st.st_size > CLIP_FILES_MAX) { close(fd_in); continue; }
        int fd = -1;
        for (int k = 0; fd < 0 && k < 100; k++) {
            if (k) snprintf(name, sizeof name, "%d-%.200s", k, base); else snprintf(name, sizeof name, "%.250s", base);
            snprintf(out, sizeof out, "%s/%s", dir, name);
            fd = open(out, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, shared ? 0666 : 0600);
        }
        if (fd >= 0 && shared) fchmod(fd, 0666);
        char buf[65536];
        ssize_t r;
        size_t got = 0;
        while (fd >= 0 && (r = read(fd_in, buf, sizeof buf)) > 0 && write(fd, buf, (size_t)r) == r) got += (size_t)r;
        close(fd_in);
        if (fd >= 0) close(fd);
        if (fd >= 0 && got == (size_t)st.st_size) { kept++; total += got; } else if (fd >= 0) unlink(out);
    }
    if (!kept) { rmdir(dir); dir[0] = 0; }
    return kept;
}

/* MSG_CLIPBOARD_RICH / MSG_DROP: write the rich parts to files and send their paths to c;
 * text inline (or a file when long). A drop prefixes {id, x, y} (the app's pixels). */
static void deliver_rich_as(struct client *c, int drop, int drop_id, int drop_x, int drop_y,
                            const struct part *text, const struct part *html, const struct part *img, const char *mime,
                            const char *uris, size_t uris_len)
{
    if (!c || c->fd < 0) return;
    char htmlpath[PATH_MAX] = "", imgpath[PATH_MAX] = "", txtpath[PATH_MAX] = "", dirpath[PATH_MAX] = "";
    if (html->len) clip_write_file(".html", html->data, html->len, htmlpath, sizeof htmlpath);
    if (img->len) clip_write_file(".img", img->data, img->len, imgpath, sizeof imgpath);
    size_t inline_len = text->len, tp = 0;
    if (text->len && (text->len > CLIP_INLINE_MAX || !htmlpath[0] && !imgpath[0] && !uris_len)) {
        if (text->len > CLIP_INLINE_MAX) { clip_write_file(".txt", text->data, text->len, txtpath, sizeof txtpath); tp = strlen(txtpath); }
        if (tp) inline_len = 0;
    }
    if (uris_len) clip_copy_in(uris, uris_len, dirpath, sizeof dirpath);
    if (!htmlpath[0] && !imgpath[0] && !txtpath[0] && !dirpath[0] && !inline_len) return;
    int mlen = imgpath[0] && mime ? (int)strlen(mime) : 0;
    size_t head = drop ? 12 : 0;
    size_t size = head + 4 + inline_len + strlen(htmlpath) + 1 + (size_t)mlen + 1 + strlen(imgpath) + 1 + strlen(txtpath) + 1 + strlen(dirpath) + 1;
    if (size > 59000) {   /* should not happen (files only); keep the text inline short */
        if (htmlpath[0]) unlink(htmlpath);
        if (imgpath[0]) unlink(imgpath);
        if (txtpath[0]) unlink(txtpath);
        return;
    }
    uint8_t *body = malloc(size);
    if (!body) return;
    uint8_t *at = body;
    if (drop) {
        int32_t h[3] = { drop_id, drop_x, drop_y };
        memcpy(at, h, 12); at += 12;
    }
    uint32_t tl = (uint32_t)inline_len;
    memcpy(at, &tl, 4); at += 4;
    if (inline_len) { memcpy(at, text->data, inline_len); at += inline_len; }
    memcpy(at, htmlpath, strlen(htmlpath) + 1); at += strlen(htmlpath) + 1;
    if (mlen) memcpy(at, mime, (size_t)mlen);
    at[mlen] = 0; at += mlen + 1;
    memcpy(at, imgpath, strlen(imgpath) + 1); at += strlen(imgpath) + 1;
    memcpy(at, txtpath, strlen(txtpath) + 1); at += strlen(txtpath) + 1;
    memcpy(at, dirpath, strlen(dirpath) + 1);
    send_bytes(c, drop ? MSG_DROP : MSG_CLIPBOARD_RICH, (const char *)body, size);
    free(body);
}

static void deliver_rich(struct client *c, const struct part *text, const struct part *html, const struct part *img, const char *mime,
                         const char *uris, size_t uris_len)
{
    deliver_rich_as(c, 0, 0, 0, 0, text, html, img, mime, uris, uris_len);
}

/* The selection's parts are in: send the app either plain text or the rich message. */
static void in_finish(void)
{
    struct client *c = in.target;
    int was_primary = in.primary;
    int ok = c && c->fd >= 0 && c->pid == in.pid;
    if (ok) {
        struct part *text = &in.got[K_TEXT], *html = &in.got[K_HTML], *img = &in.got[K_IMAGE], *uris = &in.got[K_URIS];
        if (uris->len && uris->data) {   /* the uri-list as a C string */
            uris->data = realloc(uris->data, uris->len + 1);
            if (uris->data) uris->data[uris->len] = 0;
            else uris->len = 0;
        }
        if (debug_input) fprintf(stderr, "[x11-shell] clipboard read: text %zu html %zu image %zu uris %zu%s\n", text->len, html->len, img->len, uris->len, in.primary ? " (primary)" : "");
        if (!in.primary && (html->len || img->len || uris->len)) {
            clipin_deliver(c, text->data, text->len, html->data, html->len, img->data, img->len,
                           in.image_mime[0] ? in.image_mime : "image/png", uris->data ? (const char *)uris->data : "", uris->len);
        } else if (text->len) {
            clip_send_text(c, (const char *)text->data, text->len);
        }
        in_reset();
        return;
    }
    in_reset();
    /* PRIMARY fallback: CLIPBOARD had no owner or read nothing */
    if (!was_primary && c && c->fd >= 0 && keyboard_focus && W_TARGET(keyboard_focus) == c) {
        xcb_get_selection_owner_reply_t *po = xcb_get_selection_owner_reply(xc, xcb_get_selection_owner(xc, a_primary), NULL);
        int has_primary = po && po->owner != XCB_NONE && po->owner != in_win;
        free(po);
        if (has_primary) {
            memset(&in, 0, sizeof in);
            in.active = 1; in.primary = 1; in.selection = a_primary; in.target = c; in.pid = c->pid;
            in.req[0].atom = a_utf8; in.req[0].kind = K_TEXT; in.nreq = 1; in.cur = 0; in.state = 1;
            xcb_convert_selection(xc, in_win, a_primary, a_utf8, in_prop, XCB_CURRENT_TIME);
            xcb_flush(xc);
        }
    }
}

static void in_request_next(void)
{
    if (in.cur >= in.nreq) { in_finish(); return; }
    in.state = 1;
    in.len = 0; in.overflow = 0;
    xcb_convert_selection(xc, in_win, in.selection, in.req[in.cur].atom, in_prop, XCB_CURRENT_TIME);
    xcb_flush(xc);
}

static void in_stage_data(const uint8_t *data, size_t n, int final)
{
    if (!in.overflow && n) {
        size_t cap = kind_cap(in.req[in.cur].kind);
        if (in.len + n > cap) { n = cap > in.len ? cap - in.len : 0; }
        if (in.len + n > in.cap) {
            size_t nc = in.cap ? in.cap : 4096;
            while (nc < in.len + n) nc *= 2;
            uint8_t *b = realloc(in.buf, nc);
            if (!b) { n = 0; in.overflow = 1; }
            else { in.buf = b; in.cap = nc; }
        }
        if (n) { memcpy(in.buf + in.len, data, n); in.len += n; }
        if (in.len >= kind_cap(in.req[in.cur].kind)) in.overflow = 1;
    }
    if (!final) return;
    struct part *dst = &in.got[in.req[in.cur].kind];
    if (debug_input) fprintf(stderr, "[x11-shell] clipboard stage kind %d: %zu bytes\n", in.req[in.cur].kind, in.len);
    free(dst->data);
    dst->data = in.buf; dst->len = in.len;
    if (dst->data) {
        /* keep a NUL after binary data: parts are also used as strings (mime, uris, paths) */
        uint8_t *z = realloc(dst->data, dst->len + 1);
        if (z) { dst->data = z; z[dst->len] = 0; }
    }
    in.buf = NULL; in.cap = 0; in.len = 0; in.overflow = 0;
    in.cur++;
    in_request_next();
}

static void in_read_property(int delete, int initial)
{
    xcb_get_property_cookie_t q = xcb_get_property(xc, delete, in_win, in_prop, XCB_ATOM_ANY, 0, 0x1fffffff / 4);
    xcb_get_property_reply_t *r = xcb_get_property_reply(xc, q, NULL);
    if (!r) { if (initial) in_request_next(); return; }
    int n = xcb_get_property_value_length(r);
    uint8_t *v = xcb_get_property_value(r);
    if (initial && r->type == a_incr) {
        in.state = 2;   /* INCR: chunks follow as PropertyNotify on in_prop; the first is empty? spec: initial prop is INCR, content follows */
        free(r);
        return;
    }
    if (!r->type || r->type == XCB_ATOM_NONE) { if (initial) { free(r); in_request_next(); return; } free(r); return; }
    if (in.state == 2) {
        if (n == 0) { in_stage_data(NULL, 0, 1); free(r); return; }
        in_stage_data(v, (size_t)n, 0);
    } else {
        in_stage_data(v, (size_t)n, 1);
    }
    free(r);
}

/* TARGETS answered: choose the stages (UTF8 text, HTML, image, uri-list) and start. */
static void in_parse_targets(const uint8_t *v, int nbytes, xcb_atom_t type)
{
    xcb_atom_t text = 0, html = 0, img = 0, uris = 0;
    if (type == XCB_ATOM_ATOM && nbytes >= 4) {
        int n = nbytes / 4;
        const xcb_atom_t *a = (const xcb_atom_t *)v;
        for (int i = 0; i < n; i++) {
            if (a[i] == a_utf8 || a[i] == a_text_utf8) { if (!text || a[i] == a_utf8) text = a[i]; }
            else if ((a[i] == XCB_ATOM_STRING || a[i] == a_string || a[i] == a_text_plain) && !text) text = a[i];
            else if (a[i] == a_html) html = a[i];
            else if (a[i] == a_png) img = a[i];
            else if (a[i] == a_uri) uris = a[i];
        }
    }
    in.nreq = 0;
    if (text) { in.req[in.nreq].atom = text; in.req[in.nreq].kind = K_TEXT; in.nreq++; }
    if (html) { in.req[in.nreq].atom = html; in.req[in.nreq].kind = K_HTML; in.nreq++; }
    if (img) { in.req[in.nreq].atom = img; in.req[in.nreq].kind = K_IMAGE; in.nreq++; snprintf(in.image_mime, sizeof in.image_mime, "image/png"); }
    if (uris) { in.req[in.nreq].atom = uris; in.req[in.nreq].kind = K_URIS; in.nreq++; }
    in.cur = 0;
    if (debug_input) fprintf(stderr, "[x11-shell] clipboard targets: %d (%s%s%s%s)\n", in.nreq, text ? "text " : "", html ? "html " : "", img ? "image " : "", uris ? "uris" : "");
    if (in.nreq == 0) {
        /* no TARGETS or none we know: try plain UTF8 text once */
        in.req[0].atom = a_utf8; in.req[0].kind = K_TEXT; in.nreq = 1; in.cur = 0;
    }
    in_request_next();
}

static void start_incoming(struct client *c, int primary)
{
    in_reset();
    if (!c || c->fd < 0) return;
    in.active = 1; in.target = c; in.pid = c->pid; in.primary = primary;
    in.selection = primary ? a_primary : a_clipboard;
    if (primary) {
        in.req[0].atom = a_utf8; in.req[0].kind = K_TEXT; in.nreq = 1; in.cur = 0;
        in_request_next();
    } else {
        in.state = 0;
        xcb_convert_selection(xc, in_win, a_clipboard, a_targets, in_prop, XCB_CURRENT_TIME);
        xcb_flush(xc);
    }
}



/* ---- exported to clipboard.c ---- */

void clipin_reset(void) { in_reset(); }

void clipin_client_drop(struct client *c) { if (in.active && in.target == c) in_reset(); }

/* Send a rich selection to c (text inline or as a file, HTML/image/files as files); a repeated
 * selection (the app's own copy echoed back) is not sent again. */
void clipin_deliver(struct client *c, const void *text, size_t tl, const void *html, size_t hl, const void *img, size_t il,
                    const char *mime, const char *uris, size_t ul)
{
    if (!c || c->fd < 0) return;
    struct part pt = { (uint8_t *)text, tl }, ph = { (uint8_t *)html, hl }, pi = { (uint8_t *)img, il };
    uint64_t sig = rich_sig(&pt, &ph, &pi, uris, ul);
    if (sig == c->last_rich_sig) return;
    deliver_rich(c, &pt, &ph, &pi, mime, uris, ul);
    c->last_rich_sig = sig;
    if (tl) {   /* what the app has as plain text too (dedupe a later push of the same text) */
        free(c->last_clipboard);
        size_t n = tl > 60000 ? 60000 : tl;
        c->last_clipboard = malloc(n);
        if (c->last_clipboard) { memcpy(c->last_clipboard, text, n); c->last_clipboard_len = n; }
        else c->last_clipboard_len = 0;
    }
}

/* MSG_DROP: a desktop drag was dropped on the app's window: one kind of data (K_TEXT,
 * K_HTML, K_IMAGE, K_URIS), at (x, y) the app's pixels. */
void clipin_send_drop(struct client *c, int kind, int id, int x, int y, const void *data, size_t len, const char *mime)
{
    if (!c || c->fd < 0 || !data || !len) return;
    struct part pt = { 0 }, ph = { 0 }, pi = { 0 };
    const char *uris = NULL; size_t ul = 0;
    if (kind == K_TEXT) { pt.data = (uint8_t *)data; pt.len = len; }
    else if (kind == K_HTML) { ph.data = (uint8_t *)data; ph.len = len; }
    else if (kind == K_IMAGE) { pi.data = (uint8_t *)data; pi.len = len; }
    else { uris = data; ul = len; }
    deliver_rich_as(c, 1, id, x, y, &pt, &ph, &pi, mime ? mime : "image/png", uris, ul);
}

/* The window got the focus: start reading CLIPBOARD (TARGETS...); with no CLIPBOARD owner, PRIMARY text. */
void clipin_start(struct client *c)
{
    in_reset();
    if (!c || c->fd < 0) return;
    xcb_get_selection_owner_reply_t *co = xcb_get_selection_owner_reply(xc, xcb_get_selection_owner(xc, a_clipboard), NULL);
    int has_clip = co && co->owner != XCB_NONE && co->owner != in_win;
    free(co);
    if (has_clip) { start_incoming(c, 0); return; }
    xcb_get_selection_owner_reply_t *po = xcb_get_selection_owner_reply(xc, xcb_get_selection_owner(xc, a_primary), NULL);
    int has_primary = po && po->owner != XCB_NONE && po->owner != in_win;
    free(po);
    if (has_primary) start_incoming(c, 1);
}

/* SelectionNotify / PropertyNotify of the incoming transfers. */
void clipin_event(xcb_generic_event_t *ev)
{
    uint8_t t = ev->response_type & 0x7f;
    if (t == XCB_SELECTION_NOTIFY) {
        xcb_selection_notify_event_t *e = (void *)ev;
        if (!in.active || e->requestor != in_win) return;
        if (in.state == 0) {   /* TARGETS */
            if (e->property == XCB_ATOM_NONE || e->property != in_prop) {
                in.nreq = 1; in.req[0].atom = a_utf8; in.req[0].kind = K_TEXT; in.cur = 0;
                in_request_next();
                return;
            }
            xcb_get_property_reply_t *r = xcb_get_property_reply(xc, xcb_get_property(xc, 1, in_win, in_prop, XCB_ATOM_ANY, 0, 65536), NULL);
            if (!r) { in.nreq = 1; in.req[0].atom = a_utf8; in.req[0].kind = K_TEXT; in.cur = 0; in_request_next(); return; }
            in_parse_targets(xcb_get_property_value(r), xcb_get_property_value_length(r), r->type);
            free(r);
        } else {
            if (e->property == XCB_ATOM_NONE) {
                in.got[in.req[in.cur].kind].len = 0;
                in.cur++;
                in_request_next();
                return;
            }
            in_read_property(1, 1);
        }
    } else if (t == XCB_PROPERTY_NOTIFY) {
        xcb_property_notify_event_t *e = (void *)ev;
        if (in.active && in.state == 2 && e->window == in_win && e->atom == in_prop && e->state == XCB_PROPERTY_NEW_VALUE)
            in_read_property(1, 0);
    }
}

static xcb_atom_t in_intern(const char *name)
{
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = r ? r->atom : XCB_ATOM_STRING;
    free(r);
    return a;
}

void clipin_init(void)
{
    in_prop = in_intern("APKLAYER_XFER_IN");
    a_clipboard = in_intern("CLIPBOARD");
    a_primary = in_intern("PRIMARY");
    a_targets = in_intern("TARGETS");
    a_utf8 = in_intern("UTF8_STRING");
    a_string = in_intern("STRING");
    a_uri = in_intern("text/uri-list");
    a_html = in_intern("text/html");
    a_png = in_intern("image/png");
    a_incr = in_intern("INCR");
    a_text_utf8 = in_intern("text/plain;charset=utf-8");
    a_text_plain = in_intern("text/plain");
    a_image = a_png;
    in_win = xcb_generate_id(xc);
    uint32_t events = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(xc, 0, in_win, root_window, -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &events);
}
