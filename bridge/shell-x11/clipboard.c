/* ICCCM CLIPBOARD/PRIMARY selections between the desktop and the app's ClipboardManager, as
 * the Wayland shell's clipboard.c/clipboard_rich.c: text, HTML, an image and text/uri-list
 * (copied files), both ways, with INCR for large transfers. Rich selections travel as files
 * in $XDG_RUNTIME_DIR/apklayer-clip-<uid>/ (or .../apklayer-clip-shared in the sandbox):
 * the writer leaves files there, the reader takes and unlinks them. The app-side messages are
 * the Wayland shell's: MSG_CLIPBOARD (plain text) and MSG_CLIPBOARD_RICH {u32 text len} text,
 * html path, image mime, image path, text path, files dir (NUL-terminated strings). */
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
#define CLIP_INLINE_MAX 30000     /* text longer goes as a file in a rich message (one message < 60 KB) */


struct part { uint8_t *data; size_t len; };

/* ---- the clip directory (same path the app's host JVM uses) ---- */

static int shared_dir(void)
{
    const char *s = getenv("APKLAYER_SANDBOX");
    return s && !strcmp(s, "1");
}

const char *clip_dir(void)
{
    static char dir[PATH_MAX];
    if (dir[0]) return dir;
    const char *x = getenv("XDG_RUNTIME_DIR");
    if (shared_dir()) snprintf(dir, sizeof dir, "%s/apklayer-clip-shared", x && *x ? x : "/tmp");
    else snprintf(dir, sizeof dir, "%s/apklayer-clip-%u", x && *x ? x : "/tmp", (unsigned)getuid());
    struct stat st;
    if (shared_dir()) {
        if ((mkdir(dir, 0777) < 0 && errno != EEXIST) || lstat(dir, &st) < 0 || !S_ISDIR(st.st_mode)) { dir[0] = 0; return NULL; }
        if (st.st_uid == getuid()) chmod(dir, 0777);
    } else if ((mkdir(dir, 0700) < 0 && errno != EEXIST) || lstat(dir, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077)) {
        dir[0] = 0;
        return NULL;
    }
    return dir;
}

int clip_new_file(const char *ext, char *path, size_t size)
{
    static unsigned seq;
    const char *dir = clip_dir();
    if (!dir) return -1;
    snprintf(path, size, "%s/in-%u-%u%s", dir, (unsigned)getpid(), ++seq, ext);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, shared_dir() ? 0666 : 0600);
    if (fd >= 0 && shared_dir()) fchmod(fd, 0666);
    return fd;
}

void clip_write_file(const char *ext, const void *data, size_t len, char *path, size_t size)
{
    path[0] = 0;
    int fd = clip_new_file(ext, path, size);
    if (fd < 0) return;
    size_t done = 0;
    while (done < len) {
        ssize_t w = write(fd, (const uint8_t *)data + done, len - done);
        if (w <= 0) { close(fd); unlink(path); path[0] = 0; return; }
        done += (size_t)w;
    }
    close(fd);
}

/* ---- outgoing: what the app copied, offered to the desktop ---- */

/* What we offer: text always, the others when present. */
static struct part offer_text, offer_html, offer_image;
static char *offer_mimes[2];        /* image MIME and text/uri-list */
static int have_rich;

static xcb_atom_t atom_html, atom_png, atom_incr;
static xcb_window_t sel_win;
static xcb_atom_t xfer_prop;

/* outgoing transfer (a requestor asked for one of our targets) */
static struct { xcb_selection_request_event_t req; struct part *part; xcb_atom_t target; int active; } send_req;
static xcb_atom_t send_property;
static size_t send_offset;

void clip_send_text(struct client *c, const char *text, size_t len);

static void free_offers(void)
{
    free(offer_text.data); free(offer_html.data); free(offer_image.data);
    offer_text = offer_html = offer_image = (struct part){ 0 };
    for (int i = 0; i < 2; i++) { free(offer_mimes[i]); offer_mimes[i] = NULL; }
    have_rich = 0;
}

static void own_selections(void)
{
    xcb_set_selection_owner(xc, sel_win, atom_clipboard, XCB_CURRENT_TIME);
    xcb_set_selection_owner(xc, sel_win, atom_primary, XCB_CURRENT_TIME);
    xcb_flush(xc);
}

/* ---- the app's copies ---- */

static struct part read_file(const char *path, size_t max)
{
    struct part p = { 0 };
    FILE *f = path && *path ? fopen(path, "rb") : NULL;
    if (!f) return p;
    if (fseek(f, 0, SEEK_END) == 0) {
        long n = ftell(f);
        if (n > 0 && (size_t)n <= max && fseek(f, 0, SEEK_SET) == 0) {
            p.data = malloc((size_t)n);
            if (p.data && fread(p.data, 1, (size_t)n, f) == (size_t)n) p.len = (size_t)n;
            else { free(p.data); p.data = NULL; }
        }
    }
    fclose(f);
    return p;
}

/* A files-* directory of the clip dir as a text/uri-list, bounded. */
static char *files_uris(const char *dir, size_t *len)
{
    DIR *d = dir && *dir ? opendir(dir) : NULL;
    if (!d) return NULL;
    size_t cap = 4096, used = 0;
    char *out = malloc(cap);
    struct dirent *e;
    char real[PATH_MAX], root[PATH_MAX];
    if (!out || !realpath(dir, root)) { free(out); closedir(d); return NULL; }
    while (out && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (!realpath(path, real)) continue;
        if (strncmp(real, root, strlen(root)) || real[strlen(root)] != '/') continue;
        char uri[PATH_MAX + 16];
        int n = snprintf(uri, sizeof uri, "file://%s\r\n", real);
        if (used + (size_t)n > CLIP_FILES_MAX) break;
        if (used + (size_t)n > cap) {
            cap *= 2;
            char *bigger = realloc(out, cap);
            if (!bigger) { free(out); out = NULL; break; }
            out = bigger;
        }
        memcpy(out + used, uri, (size_t)n);
        used += (size_t)n;
    }
    closedir(d);
    if (out) *len = used;
    return out;
}

void clipboard_set(struct client *c, const char *text, size_t len)
{
    if (c) c->last_rich_sig = 0;
    free_offers();
    offer_text.len = len;
    offer_text.data = malloc(len ? len : 1);
    if (offer_text.data && len) memcpy(offer_text.data, text, len);
    own_selections();
}

/* {u32 text len} text "\0" html path "\0" image mime "\0" image path "\0" text path "\0" files dir "\0" */
void clipboard_set_rich(struct client *c, const uint8_t *p, size_t len)
{
    (void)c;
    if (len < 4) return;
    uint32_t tlen = 0;
    memcpy(&tlen, p, 4);
    if (tlen > len - 4) tlen = (uint32_t)(len - 4);
    const char *s = (const char *)p + 4 + tlen, *end = (const char *)p + len;
    char fields[5][PATH_MAX] = { { 0 } };
    for (int i = 0; i < 5 && s < end; i++) {
        size_t n = strnlen(s, (size_t)(end - s));
        snprintf(fields[i], sizeof fields[i], "%.*s", (int)n, s);
        s += n + 1;
    }
    free_offers();
    offer_text.len = tlen;
    offer_text.data = malloc(tlen ? tlen : 1);
    if (offer_text.data && tlen) memcpy(offer_text.data, p + 4, tlen);
    struct part textfile = read_file(fields[3], 50u << 20);
    if (!offer_text.len && textfile.len) { offer_text = textfile; textfile = (struct part){ 0 }; }
    else free(textfile.data);
    offer_html = read_file(fields[0], CLIP_HTML_MAX);
    offer_image = read_file(fields[2], CLIP_IMAGE_MAX);
    if (*fields[1]) offer_mimes[0] = strdup(fields[1]);
    size_t uris_len = 0;
    char *uris = files_uris(fields[4], &uris_len);
    if (uris) {
        if (uris_len) offer_mimes[1] = uris;
        else free(uris);
    }
    have_rich = offer_html.len || offer_image.len || (offer_mimes[1] && *offer_mimes[1]);
    own_selections();
}

/* The clip directory's files the shell read are unlinked (as the Wayland shell does). */
static void clean_clip_dir(void)
{
    const char *root = clip_dir();
    DIR *d = root ? opendir(root) : NULL;
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char path[PATH_MAX * 2];
        snprintf(path, sizeof path, "%s/%s", root, e->d_name);
        if (unlink(path) == 0) continue;
        DIR *sub = opendir(path);
        struct dirent *se;
        while (sub && (se = readdir(sub))) {
            if (se->d_name[0] == '.') continue;
            char f[PATH_MAX * 3];
            snprintf(f, sizeof f, "%s/%s", path, se->d_name);
            unlink(f);
        }
        if (sub) closedir(sub);
        rmdir(path);
    }
    closedir(d);
}

/* ---- outgoing: answering selection requests ---- */

static struct part *part_for(xcb_atom_t target)
{
    if (target == atom_utf8 || target == atom_string || target == XCB_ATOM_STRING) return &offer_text;
    if (target == atom_html && offer_html.len) return &offer_html;
    if (target == atom_png && offer_image.len) return &offer_image;
    return NULL;
}

static void send_notify(xcb_atom_t property)
{
    xcb_selection_notify_event_t n = { 0 };
    n.response_type = XCB_SELECTION_NOTIFY;
    n.requestor = send_req.req.requestor;
    n.selection = send_req.req.selection;
    n.target = send_req.req.target;
    n.property = property;
    xcb_send_event(xc, 0, n.requestor, XCB_EVENT_MASK_PROPERTY_CHANGE, (const char *)&n);
    xcb_flush(xc);
}

static void offer_targets(xcb_selection_request_event_t *e)
{
    xcb_atom_t atoms[6] = { atom_targets, atom_utf8, atom_string };
    int n = 3;
    if (offer_html.len) atoms[n++] = atom_html;
    if (offer_image.len) atoms[n++] = atom_png;
    if (offer_mimes[1] && *offer_mimes[1]) atoms[n++] = atom_uri_list;
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, e->requestor, e->property, XCB_ATOM_ATOM, 32, (uint32_t)n, atoms);
    send_notify(e->property);
}

static void selection_request(xcb_selection_request_event_t *e)
{
    if ((e->selection != atom_clipboard && e->selection != atom_primary) || e->property == XCB_ATOM_NONE) {
        send_req.req = *e;
        send_req.active = 1;
        send_notify(XCB_ATOM_NONE);
        send_req.active = 0;
        return;
    }
    if (e->target == atom_targets) { offer_targets(e); return; }
    struct part *part = part_for(e->target);
    char *uris = e->target == atom_uri_list ? offer_mimes[1] : NULL;
    size_t len = uris ? strlen(uris) : part ? part->len : 0;
    if (!len) { send_req.req = *e; send_req.active = 1; send_notify(XCB_ATOM_NONE); send_req.active = 0; return; }
    /* INCR for large transfers: the requestor reads the property as it grows */
    if (len > 256 * 1024) {
        uint32_t sz = (uint32_t)len;
        xcb_change_property(xc, XCB_PROP_MODE_REPLACE, e->requestor, e->property, atom_incr, 32, 1, &sz);
        send_req.req = *e;
        send_req.target = e->target;
        send_req.part = part;
        send_property = e->property;
        send_offset = 0;
        send_req.active = 1;
        send_notify(e->property);
        return;
    }
    const uint8_t *data = uris ? (const uint8_t *)uris : part->data;
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, e->requestor, e->property, e->target, 8, (uint32_t)len, data);
    send_req.req = *e;
    send_req.active = 1;
    send_notify(e->property);
    send_req.active = 0;
}

static void send_incr_chunk(void)
{
    if (!send_req.active) return;
    char *uris = send_req.target == atom_uri_list ? offer_mimes[1] : NULL;
    const uint8_t *data = uris ? (const uint8_t *)uris : send_req.part ? send_req.part->data : NULL;
    size_t len = uris ? strlen(uris) : send_req.part ? send_req.part->len : 0;
    if (send_offset >= len) {
        xcb_change_property(xc, XCB_PROP_MODE_REPLACE, send_req.req.requestor, send_property, send_req.target, 8, 0, NULL);
        send_req.active = 0;
        return;
    }
    size_t n = len - send_offset > 128 * 1024 ? 128 * 1024 : len - send_offset;
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, send_req.req.requestor, send_property, send_req.target, 8, (uint32_t)n, data + send_offset);
    send_offset += n;
}

/* The app's window (re)gained focus: send it the current selection - our own offers, or read the desktop's. */
void clipboard_push_to(struct window *w)
{
    if (!w) return;
    struct client *c = W_TARGET(w);
    if (!c || c->fd < 0) return;
    clipin_reset();
    if (offer_text.len || have_rich) {
        if (have_rich || offer_html.len || offer_image.len || (offer_mimes[1] && *offer_mimes[1])) {
            clipin_deliver(c, offer_text.data, offer_text.len, offer_html.data, offer_html.len, offer_image.data, offer_image.len,
                           offer_mimes[0] ? offer_mimes[0] : "image/png", offer_mimes[1] ? offer_mimes[1] : "", offer_mimes[1] ? strlen(offer_mimes[1]) : 0);
        } else if (offer_text.len) {
            if (!(c->last_clipboard && c->last_clipboard_len == offer_text.len && !memcmp(c->last_clipboard, offer_text.data, offer_text.len)))
                clip_send_text(c, (const char *)offer_text.data, offer_text.len);
        }
        return;
    }
    clipin_start(c);
}

/* ---- plain text delivery / remembering ---- */

void clip_send_text(struct client *c, const char *text, size_t len)
{
    if (!c || c->fd < 0 || !text || !len) return;
    if (len > 60000) len = 60000;
    send_bytes(c, MSG_CLIPBOARD, text, len);
    c->last_rich_sig = 0;
    free(c->last_clipboard);
    c->last_clipboard = malloc(len);
    if (c->last_clipboard) { memcpy(c->last_clipboard, text, len); c->last_clipboard_len = len; }
    else c->last_clipboard_len = 0;
}

void clipboard_client_drop(struct client *c)
{
    if (c && c->last_clipboard) { free(c->last_clipboard); c->last_clipboard = NULL; c->last_clipboard_len = 0; }
    clipin_client_drop(c);
}

/* ---- events ---- */

void clipboard_events(xcb_generic_event_t *ev)
{
    uint8_t t = ev->response_type & 0x7f;
    if (t == XCB_SELECTION_REQUEST) selection_request((void *)ev);
    else if (t == XCB_SELECTION_CLEAR) {
        xcb_selection_clear_event_t *e = (void *)ev;
        if (e->selection == atom_clipboard) free_offers();
    } else if (t == XCB_SELECTION_NOTIFY || t == XCB_PROPERTY_NOTIFY) clipin_event(ev);
}

void clipboard_pollfds(struct pollfd *p)
{
    p[0].fd = -1; p[0].events = 0;
    p[1].fd = -1; p[1].events = 0;
}

void clipboard_dispatch(struct pollfd *p)
{
    (void)p;
    send_incr_chunk();
}

void clipboard_init(void)
{
    xcb_intern_atom_reply_t *r;
    r = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, 13, "APKLAYER_XFER"), NULL); xfer_prop = r ? r->atom : XCB_ATOM_STRING; free(r);
    r = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, 9, "text/html"), NULL); atom_html = r ? r->atom : XCB_ATOM_STRING; free(r);
    r = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, 9, "image/png"), NULL); atom_png = r ? r->atom : XCB_ATOM_STRING; free(r);
    r = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, 4, "INCR"), NULL); atom_incr = r ? r->atom : XCB_ATOM_STRING; free(r);
    sel_win = xcb_generate_id(xc);
    uint32_t events = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(xc, 0, sel_win, root_window, -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &events);
    clean_clip_dir();
    clipin_init();
}
