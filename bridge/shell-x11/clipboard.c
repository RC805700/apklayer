/* ICCCM CLIPBOARD/PRIMARY selections between the desktop and the app's ClipboardManager, as
 * the Wayland shell's clipboard.c/clipboard_rich.c: text, HTML, an image and text/uri-list
 * (copied files), both ways, with INCR for large transfers. Rich selections travel as files
 * in $XDG_RUNTIME_DIR/apklayer-clip-<uid>/ (or .../apklayer-clip-shared in the sandbox):
 * the writer leaves files there, the reader takes and unlinks them. The app-side messages are
 * the Wayland shell's: MSG_CLIPBOARD (plain text) and MSG_CLIPBOARD_RICH {u32 text len} text,
 * html path, image mime, image path, text path, files dir (NUL-terminated strings).
 * The same offer also serves XdndSelection while an app's drag goes out to the desktop
 * (dnd.c): clipboard_set_drag_offer registers the drag's body here. */
#include "x11shell.h"
#include <ctype.h>
#include <dirent.h>
#include <limits.h>

#define CLIP_TEXT_MAX (4u << 20)
#define CLIP_HTML_MAX (4u << 20)
#define CLIP_IMAGE_MAX (16u << 20)
#define CLIP_FILES_MAX (128u << 20)
#define CLIP_FILE_MAX (64u << 20)
#define CLIP_FILES_N 32
#define CLIP_URIS_MAX 65536u
#define CLIP_INLINE_MAX 30000     /* text longer goes as a file in a rich message (one message < 60 KB) */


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

/* a file or directory made by us in the clip directory (the shared directory's may be the app's uid's) */
static int ours(const struct stat *st) { return shared_dir() || st->st_uid == getuid(); }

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

/* `path` after realpath: a direct child of the clip directory (with `dir`: a directory named files-*); `real` gets it. 0: refused (so no '..', no
 * symlink out, nothing outside the clip directory) */
static int clip_child(const char *path, char *real, int dir)
{
    char root[PATH_MAX];
    const char *d = clip_dir();
    if (!*path || !d || !realpath(d, root) || !realpath(path, real)) return 0;
    size_t n = strlen(root);
    if (strncmp(real, root, n) || real[n] != '/' || strchr(real + n + 1, '/')) return 0;
    return !dir || !strncmp(real + n + 1, "files-", 6);
}

static void encode(char *out, const char *s)
{
    for (; *s; s++) {
        if (isalnum((unsigned char)*s) || strchr("/-_.~", *s)) *out++ = *s;
        else out += sprintf(out, "%%%02X", (unsigned char)*s);
    }
    *out = 0;
}

void clip_rmdir(const char *dir)
{
    char real[PATH_MAX];
    if (!clip_child(dir, real, 1)) return;
    DIR *d = opendir(real);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char f[PATH_MAX];
        if (e->d_name[0] != '.' && snprintf(f, sizeof f, "%s/%s", real, e->d_name) < (int)sizeof f) unlink(f);
    }
    if (d) closedir(d);
    rmdir(real);
}

/* The file a message named, read whole and unlinked, or NULL: it must lie in the clip directory
 * (after realpath, so no '..' and no symlink out), be a regular file of ours, and at most `cap` bytes. */
char *clip_take_file(const char *path, size_t cap, size_t *len)
{
    char real[PATH_MAX];
    if (!clip_child(path, real, 0)) return NULL;
    int fd = open(real, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    struct stat st;
    char *buf = NULL;
    if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && ours(&st) && st.st_size > 0 && (size_t)st.st_size <= cap &&
        (buf = malloc((size_t)st.st_size + 1))) {
        size_t got = 0;
        ssize_t r;
        while (got < (size_t)st.st_size && (r = read(fd, buf + got, (size_t)st.st_size - got)) > 0) got += (size_t)r;
        if (got == (size_t)st.st_size) { buf[got] = 0; *len = got; } else { free(buf); buf = NULL; }
    }
    if (fd >= 0) close(fd);
    unlink(real);
    return buf;
}

/* The app's copied files: its files-* directory (regular files, at most CLIP_FILES_N, each CLIP_FILE_MAX, together CLIP_FILES_MAX) as the
 * text/uri-list the desktop is offered, sorted by name. `real` gets the directory's real path. NULL: refused (outside the clip directory, no usable file). */
static char *clip_files_uris(const char *dir, size_t *len, char *real, size_t size)
{
    char path[PATH_MAX];
    if (!clip_child(dir, path, 1)) return NULL;
    struct dirent **names;
    int count = scandir(path, &names, NULL, alphasort);
    char *out = malloc(CLIP_URIS_MAX + 1);
    size_t o = 0, total = 0;
    int kept = 0;
    for (int i = 0; i < count; i++) {
        char f[PATH_MAX];
        struct stat st;
        if (out && names[i]->d_name[0] != '.' && kept < CLIP_FILES_N && snprintf(f, sizeof f, "%s/%s", path, names[i]->d_name) < (int)sizeof f &&
            lstat(f, &st) == 0 && S_ISREG(st.st_mode) && ours(&st) && st.st_size > 0 && (size_t)st.st_size <= CLIP_FILE_MAX &&
            total + (size_t)st.st_size <= CLIP_FILES_MAX && o + 3 * strlen(f) + 16 < CLIP_URIS_MAX) {
            o += (size_t)sprintf(out + o, "file://");
            encode(out + o, f);
            o += strlen(out + o);
            o += (size_t)sprintf(out + o, "\r\n");
            kept++;
            total += (size_t)st.st_size;
        }
        free(names[i]);
    }
    if (count > 0) free(names);
    if (!kept) { free(out); return NULL; }
    out[o] = 0;
    *len = o;
    snprintf(real, size, "%s", path);
    return out;
}

void clip_offer_clear(struct clip_offer *o)
{
    if (!o) return;
    free(o->text.data); free(o->html.data); free(o->image.data); free(o->uris.data);
    if (o->files_dir) { clip_rmdir(o->files_dir); free(o->files_dir); }
    memset(o, 0, sizeof *o);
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

static xcb_atom_t clip_atom(const char *name)
{
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;
    free(r);
    return a;
}

/* A rich message body: {u32 text len} text, html path, image mime, image path, text path, files dir
 * (NUL-terminated strings; the last two may be missing). Reads and unlinks the app's files and turns
 * a files-* directory into text/uri-list; o takes ownership (clip_offer_clear frees it). */
static int parse_rich(const uint8_t *p, size_t len, struct clip_offer *o)
{
    memset(o, 0, sizeof *o);
    if (len < 4) return 0;
    uint32_t tl;
    memcpy(&tl, p, 4);
    if (tl > len - 4) return 0;
    const char *s = (const char *)p + 4 + tl, *end = (const char *)p + len;
    char fields[5][PATH_MAX] = { { 0 } };
    for (int i = 0; i < 5 && s < end; i++) {
        const char *z = memchr(s, 0, (size_t)(end - s));
        if (!z) z = end;
        size_t n = (size_t)(z - s);
        if (n >= sizeof fields[i]) n = sizeof fields[i] - 1;
        memcpy(fields[i], s, n);
        fields[i][n] = 0;
        if (z == end) break;
        s = z + 1;
    }
    size_t n = 0;
    if (fields[3][0]) {
        o->text.data = (uint8_t *)clip_take_file(fields[3], CLIP_TEXT_MAX, &n);
        o->text.len = o->text.data ? n : 0;
    } else if (tl) {
        o->text.data = malloc(tl + 1);
        if (o->text.data) {
            memcpy(o->text.data, p + 4, tl);
            o->text.data[tl] = 0;
            o->text.len = tl;
        }
    }
    if (fields[0][0]) {
        n = 0;
        o->html.data = (uint8_t *)clip_take_file(fields[0], CLIP_HTML_MAX, &n);
        o->html.len = o->html.data ? n : 0;
    }
    if (fields[2][0] && !strncmp(fields[1], "image/", 6) && strlen(fields[1]) < sizeof o->image_mime) {
        n = 0;
        o->image.data = (uint8_t *)clip_take_file(fields[2], CLIP_IMAGE_MAX, &n);
        if (o->image.data) {
            o->image.len = n;
            snprintf(o->image_mime, sizeof o->image_mime, "%s", fields[1]);
            o->image_atom = clip_atom(o->image_mime);
        }
    }
    if (fields[4][0]) {
        char real[PATH_MAX] = "";
        size_t ul = 0;
        char *uris = clip_files_uris(fields[4], &ul, real, sizeof real);
        if (uris && ul) {
            o->uris.data = (uint8_t *)uris;
            o->uris.len = ul;
            o->files_dir = strdup(real);
            if (!o->files_dir) {
                free(uris);
                o->uris = (struct clip_part){ 0 };
                clip_rmdir(real);
            }
        } else {
            free(uris);
            clip_rmdir(fields[4]);
        }
    }
    return o->text.len || o->html.len || o->image.len || o->uris.len;
}

/* ---- outgoing: what the app copied, offered to the desktop ---- */

static struct clip_offer clipboard_offer;
static struct clip_offer *drag_offer;      /* registered by dnd.c while an app drag is out */

static xcb_atom_t atom_html, atom_png, atom_incr, atom_text_utf8, atom_text_plain, atom_xdnd_selection;
static xcb_window_t sel_win;
static xcb_atom_t xfer_prop;

/* outgoing transfer (a requestor asked for one of our targets) */
static struct {
    xcb_selection_request_event_t req;
    struct clip_offer *offer;
    xcb_atom_t target;
    xcb_atom_t property;
    size_t offset;
    int active;
    int incr;                 /* INCR transfer: a chunk goes out on each PropertyDelete (send_incr_next) */
} send_req;

static void free_offers(void)
{
    clip_offer_clear(&clipboard_offer);
    if (send_req.active && send_req.offer == &clipboard_offer) send_req.active = 0;
}

void clipboard_set_drag_offer(struct clip_offer *o) { drag_offer = o; }

void clipboard_clear_drag_offer(struct clip_offer *o)
{
    if (drag_offer == o) drag_offer = NULL;
    if (send_req.active && send_req.offer == o) send_req.active = 0;
}

static void own_selections(void)
{
    xcb_set_selection_owner(xc, sel_win, atom_clipboard, XCB_CURRENT_TIME);
    xcb_set_selection_owner(xc, sel_win, atom_primary, XCB_CURRENT_TIME);
    xcb_flush(xc);
}

void clipboard_set(struct client *c, const char *text, size_t len)
{
    (void)c;
    free_offers();
    clipboard_offer.text.data = malloc(len ? len : 1);
    if (clipboard_offer.text.data) {
        if (len) memcpy(clipboard_offer.text.data, text, len);
        clipboard_offer.text.data[len] = 0;
        clipboard_offer.text.len = len;
    }
    own_selections();
}

/* {u32 text len} text "\0" html path "\0" image mime "\0" image path "\0" text path "\0" files dir "\0" */
void clipboard_set_rich(struct client *c, const uint8_t *p, size_t len)
{
    (void)c;
    struct clip_offer tmp;
    int any = parse_rich(p, len, &tmp);
    if (debug_input) fprintf(stderr, "[x11-shell] clipboard rich from app: text %zu, html %zu, image %zu (%s), uris %zu\n",
                             tmp.text.len, tmp.html.len, tmp.image.len, tmp.image_mime, tmp.uris.len);
    free_offers();
    if (any) clipboard_offer = tmp;
    else clip_offer_clear(&tmp);
    own_selections();
}

/* MSG_DRAG_OUT: the app's own drag left its window with the button held; the body is the rich
 * clipboard message. It becomes an XDND drag to the desktop, not a copy (the selection stays). */
void clipboard_drag_out(struct client *c, const uint8_t *p, uint32_t len)
{
    struct window *origin = pointer_drag_origin(c);
    if (!origin) { dragicon_discard(); return; }
    struct clip_offer *o = calloc(1, sizeof *o);
    if (!o || !parse_rich(p, len, o)) {
        if (o) { clip_offer_clear(o); free(o); }
        dragicon_discard();
        return;
    }
    if (!dnd_source_start(c, origin, o)) {
        clip_offer_clear(o);
        free(o);
        dragicon_discard();
    }
}

/* ---- outgoing: answering selection requests ---- */

static struct clip_part *part_for(struct clip_offer *o, xcb_atom_t target)
{
    if (!o) return NULL;
    if (target == atom_utf8 || target == atom_string || target == XCB_ATOM_STRING || target == atom_text_utf8 || target == atom_text_plain)
        return o->text.len ? &o->text : NULL;
    if (target == atom_html && o->html.len) return &o->html;
    if (target == o->image_atom && o->image.len && o->image_atom) return &o->image;
    if (target == atom_uri_list && o->uris.len) return &o->uris;
    return NULL;
}

static void send_notify(xcb_atom_t property)
{
    xcb_selection_notify_event_t n = { 0 };
    n.response_type = XCB_SELECTION_NOTIFY;
    n.time = send_req.req.time;
    n.requestor = send_req.req.requestor;
    n.selection = send_req.req.selection;
    n.target = send_req.req.target;
    n.property = property;
    xcb_send_event(xc, 0, n.requestor, XCB_EVENT_MASK_PROPERTY_CHANGE, (const char *)&n);
    xcb_flush(xc);
}

static void offer_targets(struct clip_offer *o, xcb_selection_request_event_t *e)
{
    xcb_atom_t atoms[12];
    int n = 0;
    atoms[n++] = atom_targets;
    if (o->text.len) {
        atoms[n++] = atom_utf8;
        atoms[n++] = atom_text_utf8;
        atoms[n++] = atom_text_plain;
        atoms[n++] = atom_string;
    }
    if (o->html.len) atoms[n++] = atom_html;
    if (o->image.len) atoms[n++] = o->image_atom ? o->image_atom : atom_png;
    if (o->uris.len) atoms[n++] = atom_uri_list;
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, e->requestor, e->property, XCB_ATOM_ATOM, 32, (uint32_t)n, atoms);
    send_req.req = *e;
    send_notify(e->property);
}

static void reject_request(xcb_selection_request_event_t *e)
{
    send_req.req = *e;
    send_notify(XCB_ATOM_NONE);
}

static void selection_request(xcb_selection_request_event_t *e)
{
    struct clip_offer *o = NULL;
    if (e->selection == atom_clipboard || e->selection == atom_primary) o = &clipboard_offer;
    else if (atom_xdnd_selection && e->selection == atom_xdnd_selection && drag_offer) o = drag_offer;
    if (!o || e->property == XCB_ATOM_NONE) { reject_request(e); return; }
    if (e->target == atom_targets) { offer_targets(o, e); return; }
    struct clip_part *part = part_for(o, e->target);
    if (!part || !part->len) { reject_request(e); return; }
    size_t len = part->len;
    /* INCR for large transfers: the requestor reads the property and deletes it; each delete sends the next chunk */
    if (len > 256 * 1024) {
        uint32_t events = XCB_EVENT_MASK_PROPERTY_CHANGE;
        xcb_change_window_attributes(xc, e->requestor, XCB_CW_EVENT_MASK, &events);
        uint32_t sz = (uint32_t)len;
        xcb_change_property(xc, XCB_PROP_MODE_REPLACE, e->requestor, e->property, atom_incr, 32, 1, &sz);
        send_req.req = *e;
        send_req.offer = o;
        send_req.target = e->target;
        send_req.property = e->property;
        send_req.offset = 0;
        send_req.active = 1;
        send_req.incr = 1;
        send_notify(e->property);
        return;
    }
    send_req.active = 0;
    send_req.incr = 0;
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, e->requestor, e->property, e->target, 8, (uint32_t)len, part->data);
    send_req.req = *e;
    send_notify(e->property);
}

/* The requestor deleted an INCR chunk (PropertyNotify): write the next one, or a zero-length property at the end. */
static void send_incr_next(void)
{
    if (!send_req.active || !send_req.incr || !send_req.offer) return;
    struct clip_part *part = part_for(send_req.offer, send_req.target);
    size_t len = part ? part->len : 0;
    if (send_req.offset >= len) {
        xcb_change_property(xc, XCB_PROP_MODE_REPLACE, send_req.req.requestor, send_req.property, send_req.target, 8, 0, NULL);
        xcb_flush(xc);
        send_req.active = 0;
        send_req.incr = 0;
        return;
    }
    size_t n = len - send_req.offset > 128 * 1024 ? 128 * 1024 : len - send_req.offset;
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, send_req.req.requestor, send_req.property, send_req.target, 8, (uint32_t)n, part->data + send_req.offset);
    xcb_flush(xc);
    send_req.offset += n;
}

/* The app's window (re)gained focus: send it the current selection - our own offers, or read the desktop's. */
void clipboard_push_to(struct window *w)
{
    if (!w) return;
    struct client *c = W_TARGET(w);
    if (!c || c->fd < 0) return;
    clipin_reset();
    int rich = clipboard_offer.html.len || clipboard_offer.image.len || clipboard_offer.uris.len;
    if (clipboard_offer.text.len || rich) {
        if (rich) {
            clipin_deliver(c, clipboard_offer.text.data, clipboard_offer.text.len, clipboard_offer.html.data, clipboard_offer.html.len,
                           clipboard_offer.image.data, clipboard_offer.image.len, clipboard_offer.image_mime[0] ? clipboard_offer.image_mime : "image/png",
                           clipboard_offer.uris.data ? (const char *)clipboard_offer.uris.data : "", clipboard_offer.uris.len);
        } else if (clipboard_offer.text.len) {
            if (!(c->last_clipboard && c->last_clipboard_len == clipboard_offer.text.len &&
                  !memcmp(c->last_clipboard, clipboard_offer.text.data, clipboard_offer.text.len)))
                clip_send_text(c, (const char *)clipboard_offer.text.data, clipboard_offer.text.len);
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
    dnd_source_client_drop(c);
}

/* ---- events ---- */

void clipboard_events(xcb_generic_event_t *ev)
{
    uint8_t t = ev->response_type & 0x7f;
    if (t == XCB_SELECTION_REQUEST) selection_request((void *)ev);
    else if (t == XCB_SELECTION_CLEAR) {
        xcb_selection_clear_event_t *e = (void *)ev;
        if (e->selection == atom_clipboard) free_offers();
    } else if (t == XCB_PROPERTY_NOTIFY) {
        xcb_property_notify_event_t *e = (void *)ev;
        if (send_req.active && send_req.incr && e->window == send_req.req.requestor && e->atom == send_req.property &&
            e->state == XCB_PROPERTY_DELETE)
            send_incr_next();
        clipin_event(ev);
    } else if (t == XCB_SELECTION_NOTIFY) clipin_event(ev);
}

void clipboard_pollfds(struct pollfd *p)
{
    p[0].fd = -1; p[0].events = 0;
    p[1].fd = -1; p[1].events = 0;
}

void clipboard_dispatch(struct pollfd *p)
{
    (void)p;
}

void clipboard_init(void)
{
    xfer_prop = clip_atom("APKLAYER_XFER");
    atom_html = clip_atom("text/html");
    atom_png = clip_atom("image/png");
    atom_incr = clip_atom("INCR");
    atom_text_utf8 = clip_atom("text/plain;charset=utf-8");
    atom_text_plain = clip_atom("text/plain");
    atom_xdnd_selection = clip_atom("XdndSelection");
    sel_win = xcb_generate_id(xc);
    uint32_t events = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(xc, 0, sel_win, root_window, -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &events);
    clean_clip_dir();
    clipin_init();
}
