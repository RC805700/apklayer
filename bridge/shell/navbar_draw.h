/* The navigation bar's drawing alone (navbar.c, bridge/shell-x11/nav.c): cairo into an
 * XRGB8888 buffer, no Wayland. The X11 shell sends the pixels to the display owner, which
 * composes the bar; the Wayland shell shows them in a subsurface. */
#ifndef APKLAYER_NAVBAR_DRAW_H
#define APKLAYER_NAVBAR_DRAW_H

/* Draws the bar lw x lh logical into px (pw x ph pixels, stride pw * 4). dark: the instance's
 * colour scheme. pressed: a button value of navbar.h (NAV_NONE, NAV_BAR, NAV_BACK). */
void navbar_draw_pixels(void *px, int pw, int ph, int lw, int lh, int dark, int pressed);

#endif
