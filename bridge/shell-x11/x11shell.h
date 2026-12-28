#ifndef APKLAYER_X11SHELL_H
#define APKLAYER_X11SHELL_H
/* X11 backend for apklayer-shell. It implements the app<->shell protocol documented in
 * ../shell/shell.h (the same wire format, the same messages) and reuses ../shell/client.c
 * verbatim (compiled with -DAPKLAYER_SHELL_X11 so it includes this header instead).
 *
 * Only the compositor-facing half is replaced: instead of wl_surface/xdg_toplevel/dmabuf,
 * windows are XCB windows, frames become pixmaps through DRI3 (or a plain XImage copy),
 * and presentation goes through the Present extension. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#include <xcb/xcb_image.h>
#include <cairo.h>

/* ---- wire protocol: kept in sync with ../shell/shell.h ---- */
enum { MSG_HELLO = 1, MSG_WINDOW_CREATE, MSG_FRAME, MSG_WINDOW_DESTROY,
       MSG_INPUT = 101, MSG_CLOSE = 103, MSG_RELEASE = 104,
       MSG_KEY = 105, MSG_SCROLL = 106, MSG_CONFIGURE = 107, MSG_STATE = 108, MSG_CLIPBOARD = 109, MSG_IME = 110, MSG_TOUCH = 111, MSG_DISPLAY = 112, MSG_VSYNC = 113, MSG_DMABUF_RELEASE = 114 };
#define MSG_DMABUF_FRAME 8
#define MSG_GRALLOC_FRAME 14
#define MSG_ATTACH_INPUT 9
#define MSG_WINDOW_SIZE 10
#define MSG_VSYNC_REQUEST 7
#define MSG_TEST_INPUT 11
#define MSG_TEST_DONE 115
#define MSG_DECOR_DARK 13
#define MSG_WINDOW_MODE 15
#define MSG_NAVBAR 16
#define MSG_FULLSCREEN 18
#define MSG_NAVBAR_LAYER 17
#define MSG_NAVBAR_PIXELS 116
#define MSG_LAYOUT 118
#define MSG_TABLET 117
#define MSG_PAD_DEVICE 119
#define MSG_PAD_EVENT 120
#define MSG_POINTER_CAPTURE 20
#define MSG_MOUSE 121
enum { MOUSE_MOTION = 0, MOUSE_BUTTON = 1, MOUSE_CAPTURE_LOST = 2 };
#define MSG_PAD_RUMBLE 19
#define MSG_GAMEMODE 22
#define MSG_ACTIVATE 12
#define MSG_TEXT_INPUT 6
#define MSG_CLIPBOARD_SET 5
#define MSG_CLIPBOARD_SET_RICH 60
#define MSG_DRAG_OUT 61
#define MSG_DRAG_ICON 62
#define MSG_CLIPBOARD_RICH 130
#define MSG_DROP 131
#define MSG_DRAG 132
#define MSG_PREPARE 23
enum { EV_DOWN = 0, EV_UP = 1, EV_MOVE = 2, EV_HOVER = 3, EV_SECONDARY = 4, EV_KEY = 100 };
#define KEYMETA_NAVBAR 0x40000000  /* MSG_KEY meta bit: the Back key is a navigation bar press (the host gives a haptic tick) */
enum { WM_AUTO = 0, WM_DESKTOP = 1, WM_MOBILE = 2 };
enum { WO_NORMAL = 0, WO_MAXIMIZED = 1, WO_FULLSCREEN = 2, WO_AUTO = 3 };
enum { NB_AUTO = 0, NB_ON = 1, NB_OFF = 2 };
enum { TEST_FOCUS, TEST_KEY, TEST_POINTER, TEST_TOUCH, TEST_TEXT, TEST_RESIZE, TEST_SCALE, TEST_MAXIMIZE, TEST_CLOSE, TEST_IME, TEST_OUTPUT, TEST_LAYOUT, TEST_WHEEL, TEST_PEN, TEST_SUSPEND, TEST_OVERLAY };
#define MAX_CLIENTS 32
#define MAX_WINDOWS 64
#define CLIENT_MAX_FDS 16
#define DBUF_MAX 8
#define CLIPBOARD_FDS 2         /* one selection pipe pair */
#define IME_FDS 4               /* the Maliit D-Bus main context */
#define GAMEPAD_FDS 9           /* the inotify watch and up to eight pads (bridge/shell/gamepad.c) */

/* One clip body (text, HTML, image bytes, text/uri-list): the clipboard offer and an app drag's export. */
struct clip_part { uint8_t *data; size_t len; };
struct clip_offer {
    struct clip_part text, html, image, uris;
    char image_mime[64];
    xcb_atom_t image_atom;
    char *files_dir;            /* files-* directory of the clip directory, removed with the offer */
};

struct client {
    int fd, pid;
    int stalled;
    uint8_t *pend;
    size_t pend_len, pend_cap;
    int refresh_mhz;
    char pkg[128];
    size_t last_clipboard_len;
    char *last_clipboard;
    uint64_t last_rich_sig;
    uint8_t rx[65536];
    size_t rx_len;
    int fds[CLIENT_MAX_FDS];
    int nfds;
    char attach_title[64];
    int attach_id;
    int dark;
    int window_mode;
    int navbar_pref;
    int window_open;
    int foreign, known;
    char dialog_app[256];
};

struct dbuf {
    xcb_pixmap_t pixmap;        /* DRI3 import or a copy fallback, 0 when absent */
    int used;                   /* a frame with this index was presented */
    int valid;                  /* the slot holds a usable pixmap */
    int bw, bh;                 /* the buffer's pixel size (the window may differ until the app resizes) */
};

struct fgwin;    /* frame generation's state (bridge/shell/framegen.c) */
struct fgc_cb;   /* a refresh callback (framecb_x11.c) */

/* The navigation bar the shell draws for the display owner (nav.c): the memfd of its pixels and what it shows. */
struct x11nav {
    int fd;
    void *map;
    size_t len;
    int lw, lh, scale, dark, pressed, shown;
};

struct window {
    struct client *client;
    int id, w, h;               /* w,h: pixels of the shown buffer */
    int shown_lw;               /* logical width those w pixels are shown at */
    int client_w, client_h;     /* the window's content size in physical pixels */
    int cfg_w, cfg_h;           /* the logical content size the app was told (CONFIGURE) */
    int scale;                  /* app scale, percent (the session scale) */
    int pref_scale;             /* per-window scale override (preferred scale / test input), 0: the session scale */
    int turn;                   /* always 0: no display rotation on X11 */
    int framed;                 /* a frame was presented */
    int plain_buf;              /* the app buffer on screen as it is (-1: the filter's picture) */
    int configured;
    int mapped;
    int activated;              /* it has the input focus */
    int minimized;              /* the WM unmapped it (iconic): Android's stop state */
    int suspended;              /* the compositor suspended it (never on X11) */
    int mobile;
    int mode;
    int lock, pre_w, pre_h;     /* orientation lock (MSG_WINDOW_SIZE): 0 none, 1 landscape, 2 portrait; the shape before it */
    int out_idx;                /* the monitor (RandR 1.5) the window was last configured on */
    int test_out_idx;           /* test input: a forced monitor index, -1: the real one */
    int navbar_pref;
    int fullscreen, maximized, keep_fullscreen, fullscreen_seen;
    int nav_hidden, nav_h, nav_layer;
    int input_type, ime_options;
    int text_input_enabled;
    int ime_hidden;            /* hideSoftInputFromWindow: the keyboard goes, the field keeps focus */
    int ime_px;                /* app pixels the on-screen keyboard covers (CONFIGURE's keyboard field) */
    int dark;
    int filter, neural, fast, sharpl, framegen, fg_said;
    uint32_t dbuf_held;         /* app buffers that came with a frame and were not given back yet */
    int proxy_id;
    struct client *proxy;
    char title[128];           /* the protocol title (attach/activate matching) */
    char package[128];         /* the app's package (identity, icon, splash) */
    xcb_window_t xwin;
    uint32_t present_eid;       /* Present needs its own XID, separate from the window */
    xcb_pixmap_t last_pixmap;
    xcb_xfixes_region_t damage_region;  /* cached Present update_area region */
    struct dbuf dbufs[DBUF_MAX];
    /* shm frames from WINDOW_CREATE */
    char *map;
    size_t map_len;
    int map_w, map_h;          /* the shm buffers' size, fixed at creation (the file does not grow on a resize) */
    int shm_fd;
    int last_buf, have_last;   /* the last shown shm frame, to show again when the server loses it (Expose) */
    xcb_shm_seg_t shm_seg;
    struct xcb_image_t *img[2];
    int shm_slot;
    int pending_damage[4];
    int32_t pending_ddamage[4];
    void *sharp;                /* the render filter's state (sharpen_win_x11.c) */
    struct fgwin *fg;           /* frame generation's state (bridge/shell/framegen.c) */
    struct x11nav nav;          /* the navigation bar's pixels for the display owner (nav.c) */
};

#define W_TARGET(w) ((w)->proxy ? (w)->proxy : (w)->client)
#define W_ID(w) ((w)->proxy ? (w)->proxy_id : (w)->id)
static inline int window_px(const struct window *w, int v)
{
    if (w->turn) { int s = w->scale > 0 ? w->scale : 100; return (int)((long)v * s / 100); }   /* the app's own pixels */
    return w->shown_lw > 0 ? (int)((long)v * w->w / w->shown_lw) : v;
}
/* Physical window coordinates of an input event -> the window's logical coordinates (what window_to_app takes). */
static inline void window_input_logical(const struct window *w, int x, int y, int *lx, int *ly)
{
    int pw = w->client_w > 0 ? w->client_w : w->w, ph = w->client_h > 0 ? w->client_h : w->h;
    *lx = pw > 0 && w->cfg_w > 0 ? (int)((long)x * w->cfg_w / pw) : x;
    *ly = ph > 0 && w->cfg_h > 0 ? (int)((long)y * w->cfg_h / ph) : y;
}

/* ---- globals defined in main.c ---- */
extern xcb_connection_t *xc;
extern xcb_screen_t *screen;
extern xcb_window_t root_window;
extern struct window windows[MAX_WINDOWS];
extern struct client clients[MAX_CLIENTS];
extern struct window *pointer_focus, *keyboard_focus;
extern uint32_t last_input_serial;
extern int output_refresh_mhz;
extern int output_w, output_h, output_mm_w, output_mm_h;  /* the screen's mode and physical size (RandR/screen) */
extern int output_scale;   /* percent from Xft.dpi (the session's UI scale), 100 without one */
extern xcb_atom_t atom_resource_manager;
void read_ui_scale(void);
extern int debug_input;
extern void *text_mgr;              /* no text-input-v3 on X11: always NULL in this backend */
extern int have_dri3, have_present, have_shm, have_randr;
extern uint8_t shm_base;
void shm_complete(xcb_shm_seg_t seg);
extern uint8_t dri3_base, present_base, present_opcode;
extern xcb_atom_t atom_wm_protocols, atom_wm_delete, atom_wm_name, atom_net_wm_name, atom_utf8,
                 atom_net_wm_state, atom_net_wm_state_fullscreen, atom_net_wm_state_max_v,
                 atom_net_wm_state_max_h, atom_net_wm_state_hidden, atom_wm_state, atom_net_active, atom_net_frame_extents,
                 atom_wm_class, atom_net_wm_window_type, atom_net_wm_window_type_dialog, atom_net_wm_icon, atom_net_wm_pid, atom_net_moveresize,
                 atom_clipboard, atom_primary, atom_targets, atom_string, atom_uri_list;

/* ---- functions shared with ../shell/client.c ---- */
int send_msg(struct client *c, uint32_t type, const int32_t *v, int n);
void send_msg_fd(struct client *c, uint32_t type, const int32_t *v, int n, int fd);
void send_bytes(struct client *c, uint32_t type, const char *data, size_t len);
void send_input(struct window *w, int32_t type, int32_t a, int32_t b);
void client_flush(struct client *c);
void client_read(struct client *c);

struct window *window_find(struct client *c, int id);
struct window *window_find_input(struct client *c, int id);
struct window *window_for_window(xcb_window_t xw);
void window_create(struct client *c, int id, int width, int height, const char *path, const char *title);
void window_destroy(struct window *w);
void window_frame(struct window *w, int buf, const int32_t *damage);
void window_expose(struct window *w);
void window_dmabuf_frame(struct window *w, const int32_t *m, const int *fds, int nfds);
void window_dmabuf_release(struct window *w, int buf);
void window_gralloc_frame(struct window *w, const int32_t *m, uint32_t len, const int *fds, int nfds);
void window_gamemode(int on);
int gamemode_wanted(void);
void window_attach_input(struct client *c, int own_id, const char *title);
void window_drop_proxy(struct client *c);
void window_request_size(struct window *w, int lw, int lh);
void window_set_mode(struct window *w, int mode);
void window_nav_visible(struct window *w, int visible);
void window_nav_layer(struct window *w);
void window_set_fullscreen(struct window *w, int on);
void window_set_dark(struct window *w, int dark);
void window_send_configure(struct window *w);
int x11_display_density(void);
int x11_display_mobile(void);
void x11_monitors_reload(void);
int window_monitor_index(const struct window *w);
int window_test_output(struct window *w, int index);
int window_output_dims(const struct window *w, int *ow, int *oh, int *omw, int *omh);
int window_monitor_scale(const struct window *w);
int window_dpi(const struct window *w);
int x11_density_dims(int ow, int oh, int mw, int mh, int scale);
xcb_pixmap_t window_splash_pixmap(struct window *w, int width, int height);
void window_show_splash(struct window *w);
void window_app_size(const struct window *w, int *aw, int *ah);   /* logical content size */
void window_output_px(const struct window *w, int lw, int lh, int *ow, int *oh);  /* logical -> physical */

/* key mapping (bridge/shell/keymap.c, docs/KEYMAP.md) */
void keymap_enter(struct window *w);
void keymap_leave(void);
int keymap_key(struct window *w, int code, int down);
int keymap_button(struct window *w, uint32_t button, int pressed, int x, int y);
int keymap_pointer(struct window *w, int x, int y);
int keymap_motion(struct window *w, double dx, double dy);
int keymap_abs(struct window *w, int code, int value, int fd);
int keymap_timeout(void);
void keymap_tick(void);
int keymap_dump(struct window *w, const char *path);
void keymap_window_gone(struct window *w);
void keymap_overlay_draw(struct window *w, void (*draw)(cairo_t *, int, int, void *), void *ctx);
void keymap_overlay_png(struct window *w, void (*draw)(cairo_t *, int, int, void *), void *ctx, const char *path);
void keymap_overlay_forget(struct window *w);
void keymap_overlay_follow(struct window *w);          /* the app window moved or resized */
int keymap_overlay_event(xcb_generic_event_t *ev);     /* 1: it was the overlay's Expose */
extern int inject_meta;                               /* test input: modifiers for the next key (input.c) */
int window_has_navbar(const struct window *w);
void window_metrics(struct window *w);
int window_nav_strip(const struct window *w, int y);   /* y is in the navigation bar strip */
void nav_update(struct window *w);                     /* nav.c: draw and send the bar, or hide it */
void nav_press(struct window *w, int x, int pressed);
void nav_touch(struct window *w, int down, int inside);
void nav_destroy(struct window *w);
void window_send_back(struct window *w, int from_navbar);
void window_press_nav(struct window *w, int pressed);
void ewmh_state(xcb_window_t xwin, xcb_atom_t state, int on);
void window_to_app(const struct window *w, int *x, int *y);
void window_close(struct window *w);
void window_focus(struct window *w, int focused);
void window_send_state(struct window *w);
void window_check_wm_state(struct window *w);
void window_present(struct window *w, xcb_pixmap_t pixmap, int buf, int temporary, const int32_t *damage);
void present_forget_window(struct window *w);
void present_import_error(xcb_pixmap_t p);
void window_present_slot(struct window *w, xcb_pixmap_t pixmap, int bw, int bh, int slot);
void present_complete(uint32_t serial, uint64_t ust);
void window_dmabuf_show(struct window *w, int buf, const int32_t *damage);
void window_dmabuf_attach(struct window *w, int buf, const int32_t *damage);
int window_scale(const struct window *w);

/* the render filter (sharpen_win_x11.c): the Wayland shell's interface */
void sharpen_win_import(struct window *w, int buf, const int32_t *m, const int *fds, int nfds);
void sharpen_win_poll(void);
int sharpen_win_timeout(void);
int sharpen_win_fd(void);
int sharpen_win_show(struct window *w, int buf);
void sharpen_win_new_frame(struct window *w, int buf);
void sharpen_win_ahead(int neural);
void sharpen_win_forget(struct window *w, int buf);
void sharpen_win_destroy(struct window *w);
int sharpen_win_own_pixels(const struct window *w, int bw, int bh, int ow, int oh);
void sharpen_win_trim(struct window *w);
int sharpen_win_busy(const struct window *w);
int sharpen_win_buf_size(struct window *w, int buf, int *bw, int *bh);
int sharpen_win_commit_blend(struct window *w, int slot, int fresh, int ow, int oh);
struct sharpen *sharpen_win_sharpen(struct window *w);
struct sharpen *sharpen_win_ready(struct window *w, int a, int b);
float sharpen_win_sharpness(const struct window *w);
void sharpen_win_slot_unbind(struct window *w, int slot);
void sharpen_win_ep_add(int fd);
void sharpen_win_ep_del(int fd);
void sharpen_win_slot_released(struct window *w, int slot);

/* frame generation: Wayland-only for now (stubbed on X11) */
int fgwin_want(const struct window *w);
int fgwin_set(const struct window *w);
int fgwin_picture(struct window *w, int slot, int fresh, int ow, int oh);
void fgwin_poll(struct window *w);
int fgwin_timeout(struct window *w);
int fgwin_idle_ms(const struct window *w);
int fgwin_holds(const struct window *w, int buf);
void fgwin_rate(struct window *w, int buf);
void fgwin_destroy(struct window *w);
int fgwin_upscales(const struct window *w);
int fgwin_frame(struct window *w, int buf);   /* 1: frame generation took the frame */
void framecb_timeout(int *timeout);   /* framecb_x11.c: the wait until the next refresh callback */
void framecb_fire(void);              /* run the callbacks that are due */

void input_init(void);
void input_events(xcb_generic_event_t *ev);
/* keyboard.c: xkbcommon (xkbcommon-x11) translation, layouts, compose, MSG_LAYOUT */
void kb_init(void);
int kb_event(uint8_t type, xcb_generic_event_t *ev);
void kb_key_event(struct window *w, xcb_key_press_event_t *e, int down);
void kb_inject_key(struct window *w, uint32_t evdev, int down);
void kb_layout_report(int force);
int32_t x11_keysym_to_android(uint32_t sym, int32_t *uni);
int kb_inject_layout(const char *spec);
extern int inject_meta;   /* test input: Android meta bits held for one key */
void xi2_init(void);
void xi2_events(xcb_generic_event_t *ev, uint16_t et);
extern uint8_t xi2_opcode;   /* XInput2's major opcode (Generic Events of that extension) */
void xi2_forget_window(struct window *w);
int xi2_seat_touch(void);
void pointerlock_set(struct window *w, int on);
int pointerlock_wanted(const struct window *w);
uint32_t kb_android_meta(void);   /* Android KeyEvent meta bits of the modifiers held now (keyboard.c) */
uint32_t kb_core_meta(uint16_t state);   /* the core event state bits as Android meta (fallback without XKB) */
void cursor_init(void);
void cursor_for(struct window *w, int x, int y);
void cursor_text(struct window *w);
void keyboard_inject_focus(struct window *w);

void vsync_init(void);
int window_refresh_mhz(const struct window *w);
int window_app_refresh_mhz(const struct window *w);
void client_vsync_request(struct client *c, int id);
void client_vsync_forget(struct client *c);
void vsync_source_changed(void);
void display_refresh_changed(void);
void display_refresh_poll(void);
int vsync_timeout(void);
void vsync_due(void);
void vsync_complete(uint32_t serial, uint64_t ust);

void clipboard_init(void);
void clipin_init(void);
void clipin_reset(void);
void clipin_start(struct client *c);
void clipin_deliver(struct client *c, const void *text, size_t tl, const void *html, size_t hl, const void *img, size_t il,
                    const char *mime, const char *uris, size_t ul);
void clipin_client_drop(struct client *c);
void clipin_event(xcb_generic_event_t *ev);
void clipin_send_drop(struct client *c, int kind, int id, int x, int y, const void *data, size_t len, const char *mime);
enum { K_TEXT = 0, K_HTML = 1, K_IMAGE = 2, K_URIS = 3, K_N = 4 };
void dnd_init(void);
int dnd_event(xcb_generic_event_t *ev);
void dnd_init_window(xcb_window_t xwin);
/* app -> desktop XDND source (dnd.c): drag starts from an app window with the pointer held */
int dnd_source_active(void);
int dnd_source_start(struct client *c, struct window *origin, struct clip_offer *offer);
void dnd_source_motion(int root_x, int root_y);
void dnd_source_release(int root_x, int root_y);
void dnd_source_client_drop(struct client *c);
void dnd_source_window_gone(struct window *w);
void pointer_forget_window(struct window *w);
void pointer_motion_flush(void);
int pointer_motion_timeout(void);
void pointer_motion_due(void);
struct window *pointer_drag_origin(struct client *c);
void pointer_drag_taken(void);
struct window *window_dialog_owner(const struct client *c);
void window_set_wm_icon(xcb_window_t xwin, const char *package);
void clip_send_text(struct client *c, const char *text, size_t len);
const char *clip_dir(void);
int clip_new_file(const char *ext, char *path, size_t size);
void clip_write_file(const char *ext, const void *data, size_t len, char *path, size_t size);
char *clip_take_file(const char *path, size_t cap, size_t *len);
void clip_rmdir(const char *dir);
void clip_offer_clear(struct clip_offer *o);
void clipboard_set_drag_offer(struct clip_offer *o);
void clipboard_clear_drag_offer(struct clip_offer *o);
void clipboard_set(struct client *c, const char *text, size_t len);
void clipboard_set_rich(struct client *c, const uint8_t *p, size_t len);
void clipboard_client_drop(struct client *c);
void clipboard_push_to(struct window *w);
void clipboard_events(xcb_generic_event_t *ev);
void clipboard_pollfds(struct pollfd *p);
void clipboard_dispatch(struct pollfd *p);

void gamepad_init(void);
void gamepad_client_hello(struct client *c);
void gamepad_rumble(const int32_t *v, uint32_t len);
void gamepad_pollfds(struct pollfd *p);
void gamepad_dispatch(struct pollfd *p);
int keymap_key(struct window *w, int code, int down);                 /* key mapping: stubbed on X11 for now */
int keymap_abs(struct window *w, int code, int value, int fd);

void *ime_context(void);   /* ime.c: the shared GMainContext of the D-Bus IME frontends (a GMainContext *) */
void text_input_enable(struct window *w, int enable);
void text_input_surrounding(struct window *w, int cursor, int anchor, const char *text, size_t len);
void text_input_cursor(struct window *w, int x, int top, int bottom);
void maliit_surrounding(struct window *w, int cursor, int anchor, const char *text, size_t len);
/* ibus.c: the ibus input method (used instead of Maliit when ibus runs on the session bus) */
int ibus_available(void);
void ibus_enable(struct window *w, int enable);
void ibus_surrounding(struct window *w, int cursor, int anchor, const char *text, size_t len);
int ibus_key(struct window *w, uint32_t keycode, uint16_t state, uint32_t keysym);
int fcitx_available(void);
void fcitx_enable(struct window *w, int enable);
void fcitx_surrounding(struct window *w, int cursor, int anchor, const char *text, size_t len);
int fcitx_key(struct window *w, uint32_t keycode, uint16_t state, uint32_t keysym);
int32_t x11_keysym_to_android(uint32_t sym, int32_t *uni);
int kb_inject_layout(const char *spec);
int ime_pollfds(struct pollfd *p);
void ime_dispatch(struct pollfd *p);
void text_input_send(struct window *w, int before, int after, const char *commit, const char *preedit);
int ime_inject(struct window *w, const char *text, int preedit);
void activate_message(struct client *c, const uint8_t *p, uint32_t len);
void clipboard_drag_out(struct client *c, const uint8_t *p, uint32_t len);
void dragicon_set(const uint8_t *p, uint32_t len);
void dragicon_show(int scale);
void dragicon_move(int root_x, int root_y);
void dragicon_done(void);
void dragicon_discard(void);
int dragicon_event(xcb_generic_event_t *ev);
void test_input(struct client *c, const uint8_t *p, uint32_t len);
long long now_ms(void);

/* the shell thread's own cost (bridge/shell/perf.c, APKLAYER_SHELL_PERF=1) */
void perf_turn_begin(void);
void perf_turn_end(void);
void perf_motion(int sent);
double perf_now(void);
void perf_filter(double t0);

#endif
