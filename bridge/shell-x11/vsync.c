/* VSYNC/DISPLAY messages. Present completion is the real timing source; a clock
 * fallback answers requests the X server leaves unanswered (a hidden window, an
 * idle server) so SurfaceFlinger never stalls. A client whose windows are all
 * minimized (the window manager hid them) is answered at 10 Hz, as the Wayland
 * shell's vsync.c slows a suspended window. */
#include "x11shell.h"

void vsync_init(void) { }

/* The window's output rate: one screen on X11 (a per-window output would need RandR tracking). */
int window_refresh_mhz(const struct window *w) { (void)w; return output_refresh_mhz; }
int window_app_refresh_mhz(const struct window *w) { return window_refresh_mhz(w); }

struct request { struct client *c; int id; long long since; };
static struct request requests[MAX_WINDOWS];
static uint64_t slots;

static long long now_us(void) { return now_ms() * 1000; }
static long long frame_us(void) { return 1000000000LL / (output_refresh_mhz > 0 ? output_refresh_mhz : 60000); }
static long long hidden_interval_us(void) { return 100000; }   /* 10 Hz: a hidden (minimized) window's client */

/* All of the client's windows (owner or proxy) are hidden: minimized by the window manager. */
static int client_hidden(const struct client *c)
{
    int any = 0;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        const struct window *w = &windows[i];
        if (!w->client || (w->client != c && w->proxy != c)) continue;
        any = 1;
        if (!w->minimized) return 0;
    }
    return any;
}

void display_refresh_changed(void)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0)
            send_msg(&clients[i], MSG_DISPLAY, (int32_t[]){ output_refresh_mhz }, 1);
}
void display_refresh_poll(void) { }
void vsync_source_changed(void) { }

void client_vsync_request(struct client *c, int id)
{
    for (unsigned i = 0; i < MAX_WINDOWS; i++)
        if (!((slots >> i) & 1)) {
            slots |= 1ull << i;
            requests[i] = (struct request){ c, id, now_us() };
            return;
        }
}

void client_vsync_forget(struct client *c)
{
    uint64_t s = slots;
    for (; s; s &= s - 1) {
        unsigned i = __builtin_ctzll(s);
        if (requests[i].c == c) { slots &= ~(1ull << i); requests[i].c = NULL; }
    }
}

static void reply(unsigned i, uint32_t ms)
{
    struct request r = requests[i];
    slots &= ~(1ull << i);
    requests[i] = (struct request){ 0 };
    if (r.c && r.c->fd >= 0) send_msg(r.c, MSG_VSYNC, (int32_t[]){ r.id, (int32_t)ms }, 2);
}

/* Present completion: the timing for the clients that have a window on screen.
 * Clients with only minimized windows stay queued for the 10 Hz fallback. */
void vsync_complete(uint32_t serial, uint64_t ust)
{
    present_complete(serial, ust);
    uint64_t s = slots;
    if (!s) return;
    for (; s; s &= s - 1) {
        unsigned i = __builtin_ctzll(s);
        if (requests[i].c && !client_hidden(requests[i].c)) reply(i, (uint32_t)(ust / 1000));
    }
}

int vsync_timeout(void)
{
    if (!slots) return -1;
    long long now = now_us(), best = -1;
    uint64_t s = slots;
    for (; s; s &= s - 1) {
        unsigned i = __builtin_ctzll(s);
        if (!requests[i].c) continue;
        long long interval = client_hidden(requests[i].c) ? hidden_interval_us() : frame_us() * 3 / 2;
        long long wait = requests[i].since + interval - now;
        if (best < 0 || wait < best) best = wait;
    }
    if (best < 0) return -1;
    return best > 0 ? (int)((best + 999) / 1000) : 0;
}

void vsync_due(void)
{
    if (!slots) return;
    long long now = now_us();
    uint64_t s = slots;
    for (; s; s &= s - 1) {
        unsigned i = __builtin_ctzll(s);
        struct request *r = &requests[i];
        if (!r->c) continue;
        int hidden = client_hidden(r->c);
        long long interval = hidden ? hidden_interval_us() : frame_us() * 3 / 2;
        if (now - r->since < interval) continue;
        reply(i, (uint32_t)(now / 1000));
    }
}
