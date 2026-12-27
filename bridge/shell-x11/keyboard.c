/* Keyboard on X11: xkbcommon (xkbcommon-x11) translation to Android key events —
 * the active layout and its group, shift/AltGr from the XKB state, dead keys and
 * Compose (the locale's table), the physical US keycode for shortcuts on non-Latin
 * layouts, and the layout's language tag (MSG_LAYOUT: the app's input method
 * subtype), as bridge/shell/keyboard.c does from the Wayland keyboard. XKB events
 * keep the state and reload the keymap on a layout change; detectable auto-repeat
 * makes the server send repeated KeyPress without false releases. */
#include "x11shell.h"
#include <ctype.h>
#include <strings.h>
#include <xcb/xcb_keysyms.h>
#include <xcb/xkb.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon-x11.h>

static struct xkb_context *xkb_ctx;
static struct xkb_keymap *xkb_keymap_g, *us_map;
static struct xkb_state *xkb_state;
static struct xkb_compose_state *compose;
static int32_t kb_device = -1;
static int kb_own_state;   /* injected layout (test input): XKB StateNotify no longer overwrites it */
static uint8_t kb_base_event;
static uint16_t last_core_state;   /* fallback without XKB: the modifiers of the last event */
static xcb_key_symbols_t *symbols;  /* fallback without XKB: core key symbols */
int inject_meta;                    /* test input (testinput.c): Android meta bits held for one key */

/* keysym -> Android keycode (as keyboard.c); printable keys derive from the char,
 * specials by table. KEYCODE_UNKNOWN (0) with a nonzero unicode still types. */
int32_t x11_keysym_to_android(uint32_t sym, int32_t *uni)
{
    uint32_t ch = xkb_keysym_to_utf32(sym);
    *uni = (int32_t)ch;
    if (ch >= 'a' && ch <= 'z') return 29 + (int32_t)(ch - 'a');
    if (ch >= 'A' && ch <= 'Z') return 29 + (int32_t)(ch - 'A');
    if (ch >= '0' && ch <= '9') return 7 + (int32_t)(ch - '0');
    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F12) return 131 + (int32_t)(sym - XKB_KEY_F1);
    switch (sym) {
    case XKB_KEY_Insert: return 124;
    case XKB_KEY_Caps_Lock: return 115;
    case XKB_KEY_Num_Lock: return 143;
    case XKB_KEY_Scroll_Lock: return 116;
    case XKB_KEY_Menu: return 82;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: return 66;
    case XKB_KEY_BackSpace: return 67;
    case XKB_KEY_Tab: return 61;
    case XKB_KEY_space: return 62;
    case XKB_KEY_Escape: case XKB_KEY_XF86Back: return 4;
    case XKB_KEY_Delete: return 112;
    case XKB_KEY_Home: return 3;
    case XKB_KEY_End: return 123;
    case XKB_KEY_Page_Up: return 92;
    case XKB_KEY_Page_Down: return 93;
    case XKB_KEY_Up: return 19;
    case XKB_KEY_Down: return 20;
    case XKB_KEY_Left: return 21;
    case XKB_KEY_Right: return 22;
    case XKB_KEY_Shift_L: return 59;
    case XKB_KEY_Shift_R: return 60;
    case XKB_KEY_Control_L: return 129;
    case XKB_KEY_Control_R: return 130;
    case XKB_KEY_Alt_L: return 57;
    case XKB_KEY_Alt_R: return 58;
    case XKB_KEY_Meta_L: case XKB_KEY_Super_L: return 117;
    case XKB_KEY_Meta_R: case XKB_KEY_Super_R: return 118;
    case XKB_KEY_XF86AudioPlay: return 85;
    case XKB_KEY_XF86AudioPause: return 127;
    case XKB_KEY_XF86AudioStop: return 86;
    case XKB_KEY_XF86AudioNext: return 87;
    case XKB_KEY_XF86AudioPrev: return 88;
    case XKB_KEY_XF86AudioRaiseVolume: return 24;
    case XKB_KEY_XF86AudioLowerVolume: return 25;
    case XKB_KEY_XF86AudioMute: return 164;
#ifdef XKB_KEY_XF86Assistant
    case XKB_KEY_XF86Assistant: return 231;
#endif
#ifdef XKB_KEY_XF86VoiceCommand
    case XKB_KEY_XF86VoiceCommand: return 231;
#endif
    default: return 0;
    }
}

uint32_t kb_core_meta(uint16_t state)
{
    uint32_t m = 0;
    if (state & 1) m |= 1;             /* Shift */
    if (state & 8) m |= 2;             /* Mod1 = Alt */
    if (state & 4) m |= 0x1000;        /* Control */
    if (state & 64) m |= 0x10000;      /* Mod4 = Super/Meta */
    return m;
}

/* Android KeyEvent meta bits: SHIFT=1, ALT=2, CTRL=0x1000, META=0x10000. */
uint32_t kb_android_meta(void)
{
    uint32_t m = 0;
    if (xkb_state) {
        if (xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE)) m |= 1;
        if (xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE)) m |= 2;
        if (xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE)) m |= 0x1000;
        if (xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE)) m |= 0x10000;
    } else m = kb_core_meta(last_core_state);
    return m | (uint32_t)inject_meta;
}

/* The Android keycode of the key at this evdev position as a US keyboard has it,
 * for keys whose character under the layout in use has none (shortcuts read the
 * position, as on Android). */
static int32_t physical_code(xkb_keycode_t kc)
{
    if (!us_map && xkb_ctx) us_map = xkb_keymap_new_from_names(xkb_ctx, &(struct xkb_rule_names){ .layout = "us" }, XKB_KEYMAP_COMPILE_NO_FLAGS);
    const xkb_keysym_t *syms;
    int32_t uni;
    if (!us_map || xkb_keymap_key_get_syms_by_level(us_map, kc, 0, 0, &syms) < 1) return 0;
    return x11_keysym_to_android(syms[0], &uni);
}

/* ---- the layout in use as a language tag (MSG_LAYOUT), as bridge/shell/keyboard.c ---- */
static const char *const lang_of[][2] = { {"ara","ar"}, {"ir","fa"}, {"il","he"}, {"gr","el"}, {"jp","ja"}, {"cn","zh"}, {"kr","ko"}, {"ua","uk"},
    {"cz","cs"}, {"dk","da"}, {"se","sv"}, {"gb","en"}, {"us","en"}, {"in","hi"}, {"ge","ka"}, {"am","hy"}, {"by","be"}, {"kz","kk"}, {"tw","zh-TW"} };
static const char *const lang_name[][2] = { {"Arabic","ar"}, {"Armenian","hy"}, {"Belarusian","be"}, {"Bengali","bn"}, {"Bulgarian","bg"}, {"Chinese","zh"},
    {"Croatian","hr"}, {"Czech","cs"}, {"Danish","da"}, {"Dutch","nl"}, {"English","en"}, {"Finnish","fi"}, {"French","fr"}, {"Georgian","ka"}, {"German","de"},
    {"Greek","el"}, {"Hebrew","he"}, {"Hindi","hi"}, {"Hungarian","hu"}, {"Indian","hi"}, {"Italian","it"}, {"Japanese","ja"}, {"Kazakh","kk"}, {"Korean","ko"},
    {"Norwegian","nb"}, {"Persian","fa"}, {"Polish","pl"}, {"Portuguese","pt"}, {"Romanian","ro"}, {"Russian","ru"}, {"Serbian","sr"}, {"Spanish","es"},
    {"Swedish","sv"}, {"Thai","th"}, {"Turkish","tr"}, {"Ukrainian","uk"}, {"Urdu","ur"}, {"Vietnamese","vi"} };
static int layout_tag_by_name(struct xkb_keymap *km, unsigned group, char *out, size_t n)
{
    const char *name = km && group < xkb_keymap_num_layouts(km) ? xkb_keymap_layout_get_name(km, group) : NULL;
    for (size_t i = 0; name && i < sizeof lang_name / sizeof *lang_name; i++) {
        size_t len = strlen(lang_name[i][0]);
        if (!strncmp(name, lang_name[i][0], len) && (!name[len] || name[len] == ' ')) { snprintf(out, n, "%s", lang_name[i][1]); return 1; }
    }
    return 0;
}
static int layout_tag(struct xkb_keymap *km, unsigned group, char *out, size_t n)
{
    char *str = km ? xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
    char *sym = str ? strstr(str, "xkb_symbols \"") : NULL, *end;
    if (!sym || !(end = strchr(sym += 13, '"'))) { free(str); return layout_tag_by_name(km, group, out, n); }
    *end = 0;
    int depth = 0, ok = 0, inside = 0;
    unsigned idx = 0;
    char *o = sym;
    for (char *in = sym; ; in++) {
        if (*in == '(') depth++;
        if (!depth && (*o++ = *in) == 0) break;
        if (*in == ')') depth--;
    }
    for (char *piece = strtok(sym, "+_:"); piece && !ok; piece = strtok(NULL, "+_:")) {
        if (!strcmp(piece, "inet")) break;
        if (!strcmp(piece, "pc")) { inside = 1; continue; }
        if (!inside || !isalpha((unsigned char)*piece) || idx++ != group) continue;
        snprintf(out, n, "%s", piece);
        for (size_t i = 0; i < sizeof lang_of / sizeof *lang_of; i++) if (!strcmp(piece, lang_of[i][0])) snprintf(out, n, "%s", lang_of[i][1]);
        ok = 1;
    }
    free(str);
    return ok || layout_tag_by_name(km, group, out, n);
}
static char layout_sent[16];
void kb_layout_report(int force)
{
    char tag[16];
    if (!keyboard_focus || !xkb_state || !layout_tag(xkb_keymap_g, xkb_state_serialize_layout(xkb_state, XKB_STATE_LAYOUT_EFFECTIVE), tag, sizeof tag)) return;
    if (!force && !strcmp(tag, layout_sent)) return;
    snprintf(layout_sent, sizeof layout_sent, "%s", tag);
    char msg[4 + sizeof tag];
    int32_t id = W_ID(keyboard_focus);
    memcpy(msg, &id, 4);
    memcpy(msg + 4, tag, strlen(tag));
    send_bytes(W_TARGET(keyboard_focus), MSG_LAYOUT, msg, 4 + strlen(tag));
    if (debug_input) fprintf(stderr, "[x11-shell] layout %s\n", tag);
}

static int load_keymap(void)
{
    if (!xkb_ctx || kb_device < 0) return 0;
    struct xkb_keymap *km = xkb_x11_keymap_new_from_device(xkb_ctx, xc, kb_device, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!km) return 0;
    struct xkb_state *st = xkb_x11_state_new_from_device(km, xc, kb_device);
    if (!st) { xkb_keymap_unref(km); return 0; }
    if (xkb_state) xkb_state_unref(xkb_state);
    if (xkb_keymap_g) xkb_keymap_unref(xkb_keymap_g);
    xkb_keymap_g = km;
    xkb_state = st;
    return 1;
}

void kb_init(void)
{
    xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    uint8_t base = 0;
    if (xkb_ctx && xkb_x11_setup_xkb_extension(xc, XKB_X11_MIN_MAJOR_XKB_VERSION, XKB_X11_MIN_MINOR_XKB_VERSION,
                                               XKB_X11_SETUP_XKB_EXTENSION_NO_FLAGS, NULL, NULL, &base, NULL)) {
        kb_base_event = base;
        kb_device = xkb_x11_get_core_keyboard_device_id(xc);
    }
    if (kb_device >= 0 && load_keymap()) {
        const char *loc = getenv("LC_ALL");
        if (!loc || !*loc) loc = getenv("LC_CTYPE");
        if (!loc || !*loc) loc = getenv("LANG");
        if (!loc || !*loc || !strcmp(loc, "C") || !strcmp(loc, "POSIX")) loc = "en_US.UTF-8";
        struct xkb_compose_table *table = xkb_compose_table_new_from_locale(xkb_ctx, loc, XKB_COMPOSE_COMPILE_NO_FLAGS);
        if (table) { compose = xkb_compose_state_new(table, XKB_COMPOSE_STATE_NO_FLAGS); xkb_compose_table_unref(table); }
        uint16_t mask = XCB_XKB_EVENT_TYPE_STATE_NOTIFY | XCB_XKB_EVENT_TYPE_MAP_NOTIFY | XCB_XKB_EVENT_TYPE_NEW_KEYBOARD_NOTIFY;
        (void)xcb_xkb_select_events_aux(xc, XCB_XKB_ID_USE_CORE_KBD, mask, 0, mask, 0, 0, NULL);
        /* detectable auto-repeat: repeated KeyPress without a KeyRelease between them */
        xcb_xkb_per_client_flags_reply_t *r = xcb_xkb_per_client_flags_reply(xc,
            xcb_xkb_per_client_flags(xc, XCB_XKB_ID_USE_CORE_KBD, XCB_XKB_PER_CLIENT_FLAG_DETECTABLE_AUTO_REPEAT,
                                     XCB_XKB_PER_CLIENT_FLAG_DETECTABLE_AUTO_REPEAT, 0, 0, 0), NULL);
        free(r);
        fprintf(stderr, "[x11-shell] xkb keymap loaded (device %d, events at %u), %u layout(s)\n", kb_device, kb_base_event, xkb_keymap_num_layouts(xkb_keymap_g));
    } else {
        fprintf(stderr, "[x11-shell] no XKB keyboard (%s): keys through the first layout's symbols\n",
                kb_device < 0 ? "extension unavailable" : "no keymap");
        symbols = xcb_key_symbols_alloc(xc);
    }
    xcb_flush(xc);
}

/* Test input: the keymap the injected keys go through, "layout[,layout2...][:variant[:options]]" (xkb names, as setxkbmap), e.g. "us,ru:,:grp:caps_toggle". */
int kb_inject_layout(const char *spec)
{
    if (!xkb_ctx) xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    char *copy = strdup(spec), *variant = strchr(copy, ':'), *options = NULL;
    if (variant) { *variant++ = 0; options = strchr(variant, ':'); if (options) *options++ = 0; }
    struct xkb_rule_names names = { .layout = copy, .variant = variant, .options = options };
    struct xkb_keymap *km = xkb_ctx ? xkb_keymap_new_from_names(xkb_ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
    free(copy);
    if (!km) return -3;
    if (xkb_state) xkb_state_unref(xkb_state);
    if (xkb_keymap_g) xkb_keymap_unref(xkb_keymap_g);
    xkb_keymap_g = km;
    xkb_state = xkb_state_new(km);
    kb_own_state = 1;
    kb_layout_report(1);
    return 0;
}

/* XKB extension events: the keyboard state (modifiers, group/layout) changed, or the
 * keymap did. Returns 1 when the event was XKB's. */
int kb_event(uint8_t type, xcb_generic_event_t *ev)
{
    if (!kb_base_event) return 0;
    if (type == kb_base_event + XCB_XKB_STATE_NOTIFY) {
        xcb_xkb_state_notify_event_t *e = (void *)ev;
        if (xkb_state && !kb_own_state)
            xkb_state_update_mask(xkb_state, e->baseMods, e->latchedMods, e->lockedMods,
                                  e->baseGroup < 0 ? 0 : (xkb_layout_index_t)e->baseGroup,
                                  e->latchedGroup < 0 ? 0 : (xkb_layout_index_t)e->latchedGroup,
                                  (xkb_layout_index_t)e->lockedGroup);
        last_core_state = e->mods;
        kb_layout_report(0);
        return 1;
    }
    if (type == kb_base_event + XCB_XKB_MAP_NOTIFY || type == kb_base_event + XCB_XKB_NEW_KEYBOARD_NOTIFY) {
        load_keymap();
        kb_layout_report(1);
        return 1;
    }
    return 0;
}

static int ime_eaten = -1;   /* the X keycode whose release an input method consumed */

/* Sends one translated key event to w: the XKB state gives the symbol, the text it
 * types (shift, AltGr, dead keys and Compose) and the meta bits. */
static void kb_send(struct window *w, uint32_t evdev, int down)
{
    xcb_keycode_t kc = (xcb_keycode_t)(evdev + 8);
    int32_t uni = 0, code = 0;
    uint32_t m = kb_android_meta();
    if (xkb_state && xkb_keymap_g) {
        xkb_keysym_t sym = xkb_state_key_get_one_sym(xkb_state, kc);
        code = x11_keysym_to_android(sym, &uni);
        if (sym == XKB_KEY_Left && (m & 0x02)) code = 4;   /* Alt+Left = Back */
        uni = (int32_t)xkb_state_key_get_utf32(xkb_state, kc);
        if (down && compose) {
            xkb_compose_state_feed(compose, sym);
            enum xkb_compose_status st = xkb_compose_state_get_status(compose);
            if (st == XKB_COMPOSE_COMPOSING) return;
            if (st == XKB_COMPOSE_CANCELLED) { xkb_compose_state_reset(compose); return; }
            if (st == XKB_COMPOSE_COMPOSED) {
                uni = (int32_t)xkb_keysym_to_utf32(xkb_compose_state_get_one_sym(compose));
                code = 0;
                xkb_compose_state_reset(compose);
            }
        }
        if (uni < 32 || uni == 127) uni = 0;
        if (!code && uni >= 128) code = physical_code(kc);
    } else if (symbols) {
        xcb_keysym_t sym = xcb_key_symbols_get_keysym(symbols, kc, 0);
        code = x11_keysym_to_android(sym, &uni);
        if (uni < 32 || uni == 127) uni = 0;
    }
    int32_t v[5] = { W_ID(w), down ? 0 : 1, code, uni, (int32_t)m };
    send_msg(W_TARGET(w), MSG_KEY, v, 5);
    if (debug_input) fprintf(stderr, "[x11-shell] key %u -> %d '%c' meta %x %s\n", kc, code, uni >= 32 && uni < 127 ? (char)uni : '?', m, down ? "down" : "up");
    last_input_serial++;
}

static void kb_dispatch(struct window *w, uint32_t evdev, uint16_t state, int down)
{
    last_core_state = state;
    if (evdev == 87 /* KEY_F11 */ && w) {  /* the desktop's fullscreen key: the window, not the app */
        if (down) { w->keep_fullscreen = 0; window_set_fullscreen(w, !w->fullscreen); }
        return;
    }
    if (keymap_key(w, (int)evdev, down)) return;  /* a mapped key is a finger, not a key */
    xcb_keycode_t kc = (xcb_keycode_t)(evdev + 8);
    if (!down && ime_eaten == (int)kc) { ime_eaten = -1; return; }
    if (down) {
        xcb_keysym_t sym = xkb_state ? (xcb_keysym_t)xkb_state_key_get_one_sym(xkb_state, kc)
                                     : symbols ? xcb_key_symbols_get_keysym(symbols, kc, 0) : 0;
        if (ibus_key(w, kc, state, sym) || fcitx_key(w, kc, state, sym)) { ime_eaten = (int)kc; return; }
    }
    kb_send(w, evdev, down);
}

void kb_key_event(struct window *w, xcb_key_press_event_t *e, int down)
{
    if (!w) return;
    kb_dispatch(w, (uint32_t)e->detail - 8, e->state, down);
}

/* Test input: a key through the same path; the XKB state follows the injected keys. */
void kb_inject_key(struct window *w, uint32_t evdev, int down)
{
    if (!w) return;
    if (xkb_state) xkb_state_update_key(xkb_state, evdev + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
    kb_dispatch(w, evdev, last_core_state, down);
    kb_layout_report(0);
}
