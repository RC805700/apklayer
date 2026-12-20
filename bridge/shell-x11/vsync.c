/* VSYNC/DISPLAY messages. Present completion is the real timing source; a clock
 * fallback answers requests the X server leaves unanswered (a hidden window, an
 * idle server) so SurfaceFlinger never stalls. */
#include "x11shell.h"

void vsync_init(void) { }

/* The window's output rate: one screen on X11 (a per-window output would need RandR tracking). */
int window_refresh_mhz(const struct window *w) { (void)w; return output_refresh_mhz; }
int window_app_refresh_mhz(const struct window *w) { return window_refresh_mhz(w); }

struct request { struct client *c; int id; };
static struct request requests[MAX_WINDOWS];
static uint64_t slots;
static long long pending_since, last_answer_us;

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
            requests[i] = (struct request){ c, id };
            if (!pending_since) pending_since = now_ms() * 1000;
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

static void answer(uint32_t ms)
{
    if (!slots) { pending_since = 0; return; }
    long long t = now_ms() * 1000;
    if (pending_since) pending_since = 0;
    last_answer_us = t;
    uint64_t s = slots;
    slots = 0;
    for (; s; s &= s - 1) {
        unsigned i = __builtin_ctzll(s);
        if (requests[i].c && requests[i].c->fd >= 0)
            send_msg(requests[i].c, MSG_VSYNC, (int32_t[]){ requests[i].id, (int32_t)ms }, 2);
        memset(&requests[i], 0, sizeof requests[i]);
    }
}

void vsync_complete(uint32_t serial, uint64_t ust)
{
    present_complete(serial, ust);
    answer((uint32_t)(ust / 1000));
}

int vsync_timeout(void)
{
    if (!slots) return -1;
    long long wait = 1500000 / output_refresh_mhz - (now_ms() * 1000 - pending_since);
    return wait > 0 ? (int)((wait + 999) / 1000) : 0;
}

void vsync_due(void)
{
    if (!slots || !pending_since) return;
    long long wait = 1500000 / output_refresh_mhz;
    if (now_ms() * 1000 - pending_since < wait) return;
    long long interval = 1000000000LL / (output_refresh_mhz > 0 ? output_refresh_mhz : 60000);
    long long base = last_answer_us ? last_answer_us : pending_since;
    long long n = (now_ms() * 1000 - base) / interval + 1;
    answer((uint32_t)((base + n * interval) / 1000));
}
