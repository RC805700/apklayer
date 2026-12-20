/* ICCCM CLIPBOARD/PRIMARY selections, text and rich (text/html, image/png,
 * text/uri-list), with INCR for large transfers both ways. The app-side message
 * format is the Wayland shell's (shell.h 60/109/130): a rich selection travels as
 * files in $XDG_RUNTIME_DIR/apklayer-clip-<uid>/ that the shell reads and unlinks.
 * The shell owns the selection while it runs, as the Wayland shell does. */
#include "x11shell.h"
#include <dirent.h>
#include <limits.h>

#define CLIP_HTML_MAX (4u << 20)
#define CLIP_IMAGE_MAX (16u << 20)
#define CLIP_FILES_MAX (128u << 20)

struct part {
    uint8_t *data;
    size_t len;
};

/* What the shell offers: text always, the others when present. */
static struct part offer_text, offer_html, offer_image;
static char *offer_mimes[2];        /* image MIME and text/uri-list */
static int have_rich;

static xcb_atom_t atom_html, atom_png, atom_incr, atom_none;
static xcb_window_t sel_win;
static xcb_atom_t xfer_prop;

/* outgoing transfer (a requestor asked for one of our targets) */
static struct { xcb_selection_request_event_t req; struct part *part; xcb_atom_t target; int active; } send_req;
static xcb_atom_t send_property;
static size_t send_offset;

/* incoming transfer (we asked another client) */
static struct { int fd; size_t len, cap; uint8_t *buf; xcb_atom_t prop; } recv_incr = { -1 };

static void send_text_to(struct client *c, const char *text, size_t len);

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
    (void)c;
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
    size_t textfile_len = 0;
    struct part textfile = read_file(fields[3], 50u << 20);
    if (!offer_text.len && textfile.len) { offer_text = textfile; textfile = (struct part){ 0 }; }
    else { free(textfile.data); (void)textfile_len; }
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
    const char *rt = getenv("XDG_RUNTIME_DIR");
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/apklayer-clip-%d", rt ? rt : "/tmp", (int)getuid());
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char path[PATH_MAX * 2];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        unlink(path);
    }
    closedir(d);
}

/* ---- outgoing: answering selection requests ---- */

static xcb_atom_t target_atom(const char *mime)
{
    if (!strcmp(mime, "text/html")) return atom_html;
    if (!strncmp(mime, "image/", 6)) return atom_png;
    if (!strcmp(mime, "text/uri-list")) return atom_uri_list;
    return atom_utf8;
}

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

/* ---- incoming: asking the selection owner for text ---- */

static void send_text_to(struct client *c, const char *text, size_t len)
{
    if (!c || c->fd < 0 || !text || !len) return;
    if (len > 60000) len = 60000;
    send_bytes(c, MSG_CLIPBOARD, text, len);
    free(c->last_clipboard);
    c->last_clipboard = malloc(len);
    if (c->last_clipboard) { memcpy(c->last_clipboard, text, len); c->last_clipboard_len = len; }
    else c->last_clipboard_len = 0;
}

static void deliver_text(void)
{
    if (!recv_incr.buf || !recv_incr.len) return;
    send_text_to(keyboard_focus ? W_TARGET(keyboard_focus) : NULL, (const char *)recv_incr.buf, recv_incr.len);
}

void clipboard_push_to(struct window *w)
{
    if (!w) return;
    if (offer_text.len) {  /* we own the selection: what the app copied is what it already has */
        struct client *c = W_TARGET(w);
        if (c && !(c->last_clipboard && c->last_clipboard_len == offer_text.len && !memcmp(c->last_clipboard, offer_text.data, offer_text.len)))
            send_text_to(c, (const char *)offer_text.data, offer_text.len);
    } else {
        recv_incr.len = 0;
        recv_incr.prop = xfer_prop;
        xcb_convert_selection(xc, sel_win, atom_clipboard, atom_utf8, xfer_prop, XCB_CURRENT_TIME);
        xcb_flush(xc);
    }
}

void clipboard_client_drop(struct client *c)
{
    if (c && c->last_clipboard) { free(c->last_clipboard); c->last_clipboard = NULL; c->last_clipboard_len = 0; }
}

/* ---- events ---- */

static void property_notify(xcb_property_notify_event_t *e)
{
    if (e->window != sel_win || e->atom != recv_incr.prop) return;
    if (e->state != XCB_PROPERTY_NEW_VALUE) return;
    xcb_get_property_cookie_t q = xcb_get_property(xc, 1, sel_win, recv_incr.prop, XCB_ATOM_ANY, 0, 0x1fffffff / 4);
    xcb_get_property_reply_t *r = xcb_get_property_reply(xc, q, NULL);
    if (!r) return;
    if (r->type == atom_incr) {
        recv_incr.cap = 1 << 20;
        recv_incr.buf = malloc(recv_incr.cap);
        recv_incr.len = 0;
    } else if (r->type == XCB_ATOM_NONE) {
        free(r);
        return;
    } else {
        int n = xcb_get_property_value_length(r);
        if (n > 0) {
            if (recv_incr.len + (size_t)n > recv_incr.cap) {
                size_t cap = recv_incr.cap ? recv_incr.cap : 4096;
                while (cap < recv_incr.len + (size_t)n) cap *= 2;
                uint8_t *bigger = realloc(recv_incr.buf, cap);
                if (!bigger) { free(r); return; }
                recv_incr.buf = bigger;
                recv_incr.cap = cap;
            }
            memcpy(recv_incr.buf + recv_incr.len, xcb_get_property_value(r), (size_t)n);
            recv_incr.len += (size_t)n;
        }
        /* an empty chunk ends the transfer */
        if (n == 0) deliver_text();
    }
    free(r);
}

void clipboard_events(xcb_generic_event_t *ev)
{
    uint8_t t = ev->response_type & 0x7f;
    if (t == XCB_SELECTION_REQUEST) selection_request((void *)ev);
    else if (t == XCB_SELECTION_CLEAR) {
        xcb_selection_clear_event_t *e = (void *)ev;
        if (e->selection == atom_clipboard || e->selection == atom_primary) free_offers();
    } else if (t == XCB_SELECTION_NOTIFY) {
        xcb_selection_notify_event_t *e = (void *)ev;
        if (e->property == recv_incr.prop && e->property != XCB_ATOM_NONE)
            property_notify(&(xcb_property_notify_event_t){ .response_type = XCB_PROPERTY_NOTIFY, .window = sel_win, .atom = recv_incr.prop, .state = XCB_PROPERTY_NEW_VALUE });
    } else if (t == XCB_PROPERTY_NOTIFY) property_notify((void *)ev);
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
    r = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, 10, "text/html"), NULL); atom_html = r ? r->atom : XCB_ATOM_STRING; free(r);
    r = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, 9, "image/png"), NULL); atom_png = r ? r->atom : XCB_ATOM_STRING; free(r);
    r = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, 4, "INCR"), NULL); atom_incr = r ? r->atom : XCB_ATOM_STRING; free(r);
    sel_win = xcb_generate_id(xc);
    uint32_t events = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(xc, 0, sel_win, root_window, -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &events);
    atom_none = XCB_ATOM_NONE;
    (void)atom_none;
    clean_clip_dir();
}
