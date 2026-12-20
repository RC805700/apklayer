/* The refresh callback frame generation paces on, on X11: wl_surface.frame's next-refresh
 * callback as a timer on the output's refresh grid, since an X11 window has no frame
 * callback of its own. The main loop asks framecb_timeout for the wait and runs due
 * callbacks with framecb_fire (as it dispatches Wayland's callbacks). */
#include "x11shell.h"

struct fgc_cb {
    void (*done)(void *data, uint32_t ms);
    void *data;
    long long due_us;
    struct fgc_cb *next;
};

static struct fgc_cb *queue;
static long long last_fire_us;   /* a refresh on the grid: the next callbacks align to it */

static long long mono_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

struct fgc_cb *fgc_cb_request(void (*done)(void *data, uint32_t ms), void *data)
{
    struct fgc_cb *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->done = done;
    c->data = data;
    long long now = mono_us();
    long long per = 1000000000LL / (output_refresh_mhz > 0 ? output_refresh_mhz : 60000);  /* mHz -> us */
    if (!last_fire_us) last_fire_us = now;
    c->due_us = last_fire_us + ((now - last_fire_us) / per + 1) * per;
    c->next = queue;
    queue = c;
    return c;
}

void fgc_cb_cancel(struct fgc_cb *c)
{
    if (!c) return;
    for (struct fgc_cb **p = &queue; *p; p = &(*p)->next)
        if (*p == c) { *p = c->next; break; }
    free(c);
}

/* Keep the callbacks coming while the same picture stays on screen: nothing to
 * commit on X11 (the next request is the pacing). */
void fgc_commit(struct fgwin *fg) { (void)fg; xcb_flush(xc); }

void framecb_timeout(int *timeout)
{
    if (!queue) return;
    long long next = queue->due_us;
    for (struct fgc_cb *c = queue->next; c; c = c->next) if (c->due_us < next) next = c->due_us;
    long long wait = (next - mono_us()) / 1000;
    if (wait < 0) wait = 0;
    if (*timeout < 0 || wait < *timeout) *timeout = (int)wait;
}

void framecb_fire(void)
{
    for (;;) {
        long long now = mono_us();
        struct fgc_cb *due = NULL;
        for (struct fgc_cb *c = queue; c; c = c->next) if (c->due_us <= now) { due = c; break; }
        if (!due) return;
        for (struct fgc_cb **p = &queue; *p; p = &(*p)->next) if (*p == due) { *p = due->next; break; }
        last_fire_us = now;
        void (*done)(void *, uint32_t) = due->done;
        void *data = due->data;
        free(due);   /* the callback may arm a new one; it never touches this one */
        if (done) done(data, (uint32_t)(now / 1000));
    }
}
