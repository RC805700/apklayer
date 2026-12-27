/* XInput2 input parity with the Wayland shell's touch.c, tablet.c and pointerlock.c:
 * multi-touch (MSG_TOUCH), pen/tablet valuators (MSG_TABLET) and captured mouse
 * motion/buttons (MSG_MOUSE). XI2 has no tool lifecycle protocol like zwp_tablet_v2,
 * so a device with pressure valuators is treated as a stylus. */
#include "x11shell.h"
#include <xcb/xinput.h>
#include <xcb/xfixes.h>
#include <math.h>

enum { A_DOWN = 0, A_UP = 1, A_MOVE = 2, A_HOVER_MOVE = 7, A_HOVER_ENTER = 9, A_HOVER_EXIT = 10 };
enum { T_STYLUS = 2, T_ERASER = 4 };
#define BTN_STYLUS 0x14b
#define BTN_STYLUS2 0x14c

uint8_t xi2_opcode;   /* XInput2's major opcode: its events are Generic Events of that extension */
static int have_xi, seat_touch;   /* a touchscreen on the seat: WO_AUTO opens maximized on a tablet (mobile.c) */

int xi2_seat_touch(void) { return seat_touch; }

struct touchpt { int id; struct window *w; };
static struct touchpt touches[16];

struct pen {
    uint16_t id;
    struct window *w;
    int type, down, in, dirty, buttons;
    int x, y, pressure, distance, slider;
    double tilt_x, tilt_y, rot;
};
static struct pen pens[8];

static struct window *mouse_wanted;
static int mouse_active;

static double fp1616(int32_t v) { return v / 65536.0; }
static double fp3232(const xcb_input_fp3232_t *v) { return v->integral + (double)v->frac / 4294967296.0; }

void xi2_init(void)
{
    const xcb_query_extension_reply_t *r = xcb_get_extension_data(xc, &xcb_input_id);
    if (!r || !r->present) return;
    have_xi = 1;
    xi2_opcode = r->major_opcode;
    xcb_input_xi_query_device_reply_t *devs = xcb_input_xi_query_device_reply(xc,
        xcb_input_xi_query_device(xc, XCB_INPUT_DEVICE_ALL), NULL);
    if (devs) {
        xcb_input_xi_device_info_iterator_t di = xcb_input_xi_query_device_infos_iterator(devs);
        for (; di.rem; xcb_input_xi_device_info_next(&di)) {
            xcb_input_device_class_iterator_t ci = xcb_input_xi_device_info_classes_iterator(di.data);
            for (; ci.rem; xcb_input_device_class_next(&ci))
                if (ci.data->type == XCB_INPUT_DEVICE_CLASS_TYPE_TOUCH) seat_touch = 1;
        }
        free(devs);
    }
    struct { xcb_input_event_mask_t h; uint32_t mask; } m;
    m.h.deviceid = XCB_INPUT_DEVICE_ALL;
    m.h.mask_len = 1;
    m.mask = XCB_INPUT_XI_EVENT_MASK_TOUCH_BEGIN | XCB_INPUT_XI_EVENT_MASK_TOUCH_UPDATE |
             XCB_INPUT_XI_EVENT_MASK_TOUCH_END | XCB_INPUT_XI_EVENT_MASK_BUTTON_PRESS |
             XCB_INPUT_XI_EVENT_MASK_BUTTON_RELEASE | XCB_INPUT_XI_EVENT_MASK_MOTION |
             XCB_INPUT_XI_EVENT_MASK_RAW_MOTION;
    xcb_input_xi_select_events(xc, root_window, 1, &m.h);
    xcb_flush(xc);
    fprintf(stderr, "[x11-shell] XInput2 ready (opcode %u)\n", xi2_opcode);
}

/* x, y: the window's logical coordinates (the touch event's physical pixels were converted). */
static void send_touch(int action, int id, int x, int y)
{
    struct window *w = NULL;
    for (unsigned i = 0; i < sizeof touches / sizeof *touches; i++)
        if (touches[i].id == id) { w = touches[i].w; break; }
    if (!w) return;
    int ax = x, ay = y;
    window_to_app(w, &ax, &ay);
    send_msg(W_TARGET(w), MSG_TOUCH, (int32_t[]){ W_ID(w), action, id, window_px(w, ax), window_px(w, ay) }, 5);
}

static void pen_emit(struct pen *p, int action)
{
    if (!p->w || !p->dirty) return;
    int x, y;
    window_input_logical(p->w, p->x, p->y, &x, &y);
    window_to_app(p->w, &x, &y);
    int32_t v[13] = { W_ID(p->w), action, window_px(p->w, x), window_px(p->w, y), p->type, p->buttons,
        p->pressure * 10000 / 65535, p->distance * 10000 / 65535,
        (int32_t)(p->tilt_x * 100), (int32_t)(p->tilt_y * 100), (int32_t)(p->rot * 100), p->slider, 0 };
    send_msg(W_TARGET(p->w), MSG_TABLET, v, 13);
    p->dirty = 0;
}

static uint16_t pen_devices[16];
static int pen_device(uint16_t id)
{
    for (unsigned i = 0; i < sizeof pen_devices / sizeof *pen_devices; i++)
        if (pen_devices[i] && pen_devices[i] == id) return 1;
    return 0;
}
static struct pen *pen_for(uint16_t id, int pen)
{
    for (unsigned i = 0; i < sizeof pens / sizeof *pens; i++)
        if (pens[i].id == id) return &pens[i];
    if (!pen) return NULL;
    for (unsigned i = 0; i < sizeof pen_devices / sizeof *pen_devices; i++)
        if (!pen_devices[i]) { pen_devices[i] = id; break; }
    for (unsigned i = 0; i < sizeof pens / sizeof *pens; i++)
        if (!pens[i].id) { pens[i].id = id; pens[i].type = T_STYLUS; return &pens[i]; }
    return NULL;
}

/* XI2 devices with pressure valuators are pens. The event's axis values follow the
 * device's valuator numbering: x, y, then pressure/distance/tilt/rotation as present. */
static void pen_axis(struct pen *p, const xcb_input_fp3232_t *ax, int n, struct window *w)
{
    if (n > 0) p->x = (int)fp3232(&ax[0]);
    if (n > 1) p->y = (int)fp3232(&ax[1]);
    if (n > 2) p->pressure = (int)(fmax(0, fmin(1, fp3232(&ax[2]))) * 65535);
    if (n > 3) p->distance = (int)(fmax(0, fmin(1, fp3232(&ax[3]))) * 65535);
    if (n > 4) p->tilt_x = fp3232(&ax[4]);
    if (n > 5) p->tilt_y = fp3232(&ax[5]);
    if (n > 6) p->rot = fp3232(&ax[6]);
    p->dirty = 1;
    (void)w;
}

static void send_mouse(int kind, int a, int b, int x, int y)
{
    if (!mouse_wanted) return;
    send_msg(W_TARGET(mouse_wanted), MSG_MOUSE, (int32_t[]){ W_ID(mouse_wanted), kind, a, b, x, y }, 6);
}

int pointerlock_wanted(const struct window *w) { return w && mouse_wanted == w; }

void pointerlock_set(struct window *w, int on)
{
    if (!on) {
        if (mouse_wanted == w || !w) {
            if (mouse_active) xcb_ungrab_pointer(xc, XCB_CURRENT_TIME);
            xcb_xfixes_show_cursor(xc, root_window);
            mouse_wanted = NULL; mouse_active = 0;
            xcb_flush(xc);
        }
        return;
    }
    if (mouse_wanted == w) return;
    pointerlock_set(NULL, 0);
    mouse_wanted = w;
    xcb_grab_pointer_cookie_t g = xcb_grab_pointer(xc, 0, w->xwin, 0, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
                                                   w->xwin, XCB_NONE, XCB_CURRENT_TIME);
    xcb_grab_pointer_reply_t *r = xcb_grab_pointer_reply(xc, g, NULL);
    mouse_active = r && r->status == XCB_GRAB_STATUS_SUCCESS;
    free(r);
    if (!mouse_active) {
        fprintf(stderr, "[x11-shell] pointer capture refused by the X server\n");
        send_mouse(MOUSE_CAPTURE_LOST, 0, 0, 0, 0);
        mouse_wanted = NULL;
        return;
    }
    xcb_xfixes_hide_cursor(xc, root_window);
    xcb_flush(xc);
    if (debug_input) fprintf(stderr, "[x11-shell] pointer captured for '%s'\n", w->title);
}

static int nav_finger;   /* finger id on the navigation strip (the bar's, not the app's) */

/* et: the Generic Event's event_type (XCB_INPUT_TOUCH_BEGIN ... XCB_INPUT_GESTURE_SWIPE_END) */
void xi2_events(xcb_generic_event_t *ev, uint16_t et)
{
    if (et == XCB_INPUT_TOUCH_BEGIN || et == XCB_INPUT_TOUCH_UPDATE || et == XCB_INPUT_TOUCH_END) {
        xcb_input_touch_begin_event_t *e = (void *)ev;
        int id = (int)e->detail;
        struct window *w = window_for_window(e->event);
        int y = (int)fp1616(e->event_y);
        int lx = (int)fp1616(e->event_x), ly = y;
        if (w) window_input_logical(w, (int)fp1616(e->event_x), y, &lx, &ly);
        if (et == XCB_INPUT_TOUCH_BEGIN) {
            if (w) { keyboard_focus = w; pointer_focus = w; }
            if (w && nav_finger == 0 && window_nav_strip(w, y)) { nav_finger = id; nav_touch(w, 1, 1); return; }   /* the display-composed bar takes it */
            for (unsigned i = 0; i < sizeof touches / sizeof *touches; i++)
                if (!touches[i].id) { touches[i] = (struct touchpt){ id, w }; break; }
            send_touch(0, id, lx, ly);
        } else if (et == XCB_INPUT_TOUCH_UPDATE) {
            if (id == nav_finger) return;
            send_touch(2, id, lx, ly);
        } else {
            if (id == nav_finger) {
                nav_finger = 0;
                nav_touch(w, 0, w && window_nav_strip(w, y));   /* a release over the bar is Back */
            } else send_touch(1, id, 0, 0);
            for (unsigned i = 0; i < sizeof touches / sizeof *touches; i++)
                if (touches[i].id == id) touches[i].id = 0;
        }
        return;
    }
    if (et == XCB_INPUT_RAW_MOTION) {
        xcb_input_raw_button_press_event_t *e = (void *)ev;
        xcb_input_fp3232_t *ax = xcb_input_raw_button_press_axisvalues_raw(e);
        int n = xcb_input_raw_button_press_axisvalues_raw_length(e);
        if (mouse_active && n >= 2) {
            double dx = fp3232(&ax[0]), dy = fp3232(&ax[1]);
            if (keymap_motion(mouse_wanted, dx, dy)) return;  /* mouse look: a finger drags, the app sees no mouse (keymap.c) */
            send_mouse(MOUSE_MOTION, (int)(dx * 100), (int)(dy * 100), 0, 0);
        }
        return;
    }
    if (et == XCB_INPUT_BUTTON_PRESS || et == XCB_INPUT_BUTTON_RELEASE || et == XCB_INPUT_MOTION) {
        xcb_input_button_press_event_t *e = (void *)ev;
        xcb_input_fp3232_t *ax = xcb_input_button_press_axisvalues(e);
        int n = xcb_input_button_press_axisvalues_length(e);
        if (n <= 2 && !pen_device(e->sourceid)) return;   /* a mouse (x, y only): not a pen */
        struct pen *p = pen_for(e->sourceid, n > 2);
        if (!p) return;
        struct window *w = window_for_window(e->event);
        if (et == XCB_INPUT_MOTION) {
            pen_axis(p, ax, n, w);
            p->w = w;
            if (w && !p->in) { p->in = 1; pen_emit(p, A_HOVER_ENTER); }
            else pen_emit(p, p->down ? A_MOVE : A_HOVER_MOVE);
        } else if (et == XCB_INPUT_BUTTON_PRESS) {
            pen_axis(p, ax, n, w);
            p->w = w;
            if (e->detail == BTN_STYLUS2) p->buttons |= 64;
            if (p->pressure > 0 || e->detail == 1) { p->down = 1; pen_emit(p, A_DOWN); }
            else pen_emit(p, A_MOVE);
        } else {
            if (e->detail == BTN_STYLUS2) p->buttons &= ~64;
            p->down = 0;
            pen_emit(p, A_UP);
        }
        return;
    }
}

void xi2_forget_window(struct window *w)
{
    for (unsigned i = 0; i < sizeof touches / sizeof *touches; i++)
        if (touches[i].w == w) touches[i].id = 0;
    for (unsigned i = 0; i < sizeof pens / sizeof *pens; i++)
        if (pens[i].w == w) { pens[i].w = NULL; pens[i].down = 0; pens[i].in = 0; }
    if (mouse_wanted == w) pointerlock_set(NULL, 0);
}
