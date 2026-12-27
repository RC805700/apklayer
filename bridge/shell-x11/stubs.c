/* Interfaces not yet implemented in the X11 backend. Keeping the message handlers
 * present means the app never waits for an answer the shell cannot give. */
#include "x11shell.h"

static int gamemode_flag;
void window_gamemode(int on)
{
    gamemode_flag = !!on;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].xwin) window_set_fullscreen(&windows[i], on);
}

/* bridge/shell/window.c's game mode check, used by the shared keymap.c: gamescope or `apklayer gamemode`. */
int gamemode_wanted(void)
{
    return gamemode_flag || getenv("GAMESCOPE_WAYLAND_DISPLAY") != NULL || getenv("APKLAYER_GAMEMODE") != NULL;
}

/* bridge/shell/textinput.c's cursor rectangle (text-input-v3, used by the shared client.c): the X11 input methods
 * (Maliit, ibus, fcitx5) do not take one yet. */
void text_input_cursor(struct window *w, int x, int top, int bottom)
{
    (void)w; (void)x; (void)top; (void)bottom;
}


/* Message: {utf8 window title "\0" utf8 xdg-activation token or ""}. On X11 we
 * approximate xdg_activation_v1 with EWMH _NET_ACTIVE_WINDOW. */
void activate_message(struct client *c, const uint8_t *p, uint32_t len)
{
    (void)c;
    char title[128] = { 0 };
    size_t n = len < sizeof title - 1 ? len : sizeof title - 1;
    memcpy(title, p, n);
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &windows[i];
        if (!w->xwin || strncmp(w->title, title, sizeof w->title - 1)) continue;
        xcb_client_message_event_t ev = { 0 };
        ev.response_type = XCB_CLIENT_MESSAGE;
        ev.format = 32;
        ev.window = w->xwin;
        ev.type = atom_net_active;
        ev.data.data32[0] = 1;              /* _NET_ACTIVE_WINDOW source: application */
        ev.data.data32[1] = XCB_CURRENT_TIME;
        xcb_send_event(xc, 0, root_window,
                       XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                       (const char *)&ev);
        xcb_flush(xc);
        return;
    }
}

/* Drag out of an app to the desktop is not implemented in the X11 shell yet. */
void clipboard_drag_out(struct client *c, const uint8_t *p, uint32_t len)
{
    (void)c; (void)p; (void)len;
}

void dragicon_set(const uint8_t *p, uint32_t len)
{
    (void)p; (void)len;
}

