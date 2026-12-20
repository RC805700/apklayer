/* On-screen keyboard over the Maliit D-Bus input-context protocol, as
 * bridge/shell/maliit.c does for compositors without text-input-v3. X11 has no
 * text-input protocol, so this is the shell's IME: a focused field activates the
 * context, the keyboard's commits/preedit/keys become MSG_IME/MSG_KEY for the
 * window, and the area it covers becomes the window's bottom inset (CONFIGURE).
 * GDBus runs in the main loop through g_main_context_query/check/dispatch. */
#include "x11shell.h"
#include <gio/gio.h>

#define MALIIT_FDS 4

static GMainContext *ctx;
static GDBusConnection *conn;

/* The GMainContext of the shell's D-Bus work (Maliit here, ibus.c too), run by the main loop's
 * ime_pollfds/ime_dispatch. Created on first use, also when only ibus is present. */
void *ime_context(void)
{
    if (!ctx) { ctx = g_main_context_new(); g_main_context_acquire(ctx); }
    return ctx;
}
static int tried;
static struct window *mwin;
static GPollFD gfds[MALIIT_FDS];
static int gn;
static gint gprio;
static char *surround;
static int cursor, anchor;
static int hidden;

/* text-input-v3 content purpose/hint values (the app's kind is expressed in them) */
enum { P_NORMAL = 0, P_DIGITS = 2, P_NUMBER = 3, P_PHONE = 4, P_URL = 5, P_EMAIL = 6, P_PASSWORD = 8, P_PIN = 9, P_DATE = 10, P_TIME = 11, P_DATETIME = 12, P_TERMINAL = 13 };
enum { H_COMPLETION = 0x1, H_SPELLCHECK = 0x2, H_AUTOCAP = 0x4, H_UPPERCASE = 0x10, H_TITLECASE = 0x20, H_HIDDEN = 0x40 };
#define IME_FLAG_NO_PERSONALIZED_LEARNING 0x1000000  /* InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS */

/* What the server calls (maliit-framework's minputcontext1interface.xml). */
static const char introspection[] =
    "<node><interface name='com.meego.inputmethod.inputcontext1'>"
    "<method name='activationLostEvent'/><method name='imInitiatedHide'/>"
    "<method name='commitString'><arg type='s'/><arg type='i'/><arg type='i'/><arg type='i'/></method>"
    "<method name='updatePreedit'><arg type='s'/><arg type='a(iii)'/><arg type='i'/><arg type='i'/><arg type='i'/></method>"
    "<method name='keyEvent'><arg type='i'/><arg type='i'/><arg type='i'/><arg type='s'/><arg type='b'/><arg type='i'/><arg type='y'/></method>"
    "<method name='updateInputMethodArea'><arg type='i'/><arg type='i'/><arg type='i'/><arg type='i'/></method>"
    "<method name='setGlobalCorrectionEnabled'><arg type='b'/></method>"
    "<method name='preeditRectangle'><arg direction='out' type='b'/><arg direction='out' type='i'/><arg direction='out' type='i'/>"
    "<arg direction='out' type='i'/><arg direction='out' type='i'/></method>"
    "<method name='setRedirectKeys'><arg type='b'/></method><method name='setDetectableAutoRepeat'><arg type='b'/></method>"
    "<method name='setSelection'><arg type='i'/><arg type='i'/></method>"
    "<method name='selection'><arg direction='out' type='b'/><arg direction='out' type='s'/></method>"
    "<method name='setLanguage'><arg type='s'/></method>"
    "</interface></node>";

/* Qt key codes -> Android key codes (as bridge/shell/maliit.c) */
static int32_t qt_to_android(int32_t key)
{
    switch (key) {
    case 0x01000000: return 4;
    case 0x01000001: return 61;
    case 0x01000003: return 67;
    case 0x01000004: case 0x01000005: return 66;
    case 0x01000007: return 112;
    case 0x01000012: return 21;
    case 0x01000013: return 19;
    case 0x01000014: return 22;
    case 0x01000015: return 20;
    default: return 0;
    }
}

/* One IME message: {id, delete_before, delete_after} commit "\0" preedit */
void text_input_send(struct window *w, int before, int after, const char *commit, const char *preedit)
{
    if (!w) return;
    const char *c = commit ? commit : "", *p = preedit ? preedit : "";
    size_t cl = strlen(c), pl = strlen(p), n = 12 + cl + 1 + pl;
    if (n >= 60000) return;
    char *buf = malloc(n);
    if (!buf) return;
    int32_t head[3] = { W_ID(w), before, after };
    memcpy(buf, head, 12);
    memcpy(buf + 12, c, cl + 1);
    memcpy(buf + 12 + cl + 1, p, pl);
    send_bytes(W_TARGET(w), MSG_IME, buf, n);
    free(buf);
}

static struct window *area_win;
static int area_h, area_armed;

static void apply_area(struct window *w, int h)
{
    int px = h > 0 ? (int)((long)h * (w->scale > 0 ? w->scale : 100) / 100) : 0;
    if (w->ime_px == px) return;
    w->ime_px = px;
    if (w->configured) window_send_configure(w);
}

static gboolean area_tick(gpointer d)
{
    (void)d;
    area_armed = 0;
    if (area_win) apply_area(area_win, area_h);
    return G_SOURCE_REMOVE;
}

static void set_area(struct window *w, int h)
{
    if (h <= 0 || !ctx) { area_win = NULL; apply_area(w, 0); return; }
    area_win = w;
    area_h = h;
    if (area_armed) return;
    area_armed = 1;
    GSource *src = g_timeout_source_new(50);
    g_source_set_callback(src, area_tick, NULL, NULL);
    g_source_attach(src, ctx);
    g_source_unref(src);
}

static void call(const char *method, GVariant *args)
{
    if (!conn) return;
    g_dbus_connection_call(conn, NULL, "/com/meego/inputmethod/uiserver1", "com.meego.inputmethod.uiserver1",
                           method, args, NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static void method_call(GDBusConnection *c, const gchar *sender, const gchar *path, const gchar *iface, const gchar *method,
                        GVariant *p, GDBusMethodInvocation *inv, gpointer data)
{
    (void)c; (void)sender; (void)path; (void)iface; (void)data;
    if (!strcmp(method, "preeditRectangle")) { g_dbus_method_invocation_return_value(inv, g_variant_new("(biiii)", FALSE, 0, 0, 0, 0)); return; }
    if (!strcmp(method, "selection")) { g_dbus_method_invocation_return_value(inv, g_variant_new("(bs)", FALSE, "")); return; }
    g_dbus_method_invocation_return_value(inv, NULL);
    if (!strcmp(method, "updateInputMethodArea")) {
        gint32 x, y, w, h;
        g_variant_get(p, "(iiii)", &x, &y, &w, &h);
        fprintf(stderr, "[x11-shell] host keyboard area %dx%d at %d,%d\n", w, h, x, y);
        if (mwin) set_area(mwin, h);
        return;
    }
    if (!mwin) return;
    if (!strcmp(method, "commitString")) {
        const gchar *text;
        gint32 start, len, cur;
        g_variant_get(p, "(&siii)", &text, &start, &len, &cur);
        int before = len > 0 && start < 0 ? -start : 0, after = len > 0 && start + len > 0 ? start + len : 0;
        if (before > len) before = len;
        text_input_send(mwin, before, after, text, "");
    } else if (!strcmp(method, "updatePreedit")) {
        const gchar *text;
        g_variant_get(p, "(&sa(iii)iii)", &text, NULL, NULL, NULL, NULL);
        text_input_send(mwin, 0, 0, "", text);
    } else if (!strcmp(method, "keyEvent")) {
        gint32 type, key, mods, count;
        const gchar *text;
        gboolean rep;
        guchar req;
        g_variant_get(p, "(iii&sbiy)", &type, &key, &mods, &text, &rep, &count, &req);
        int32_t code = qt_to_android(key);
        if (code == 67 || code == 112) { if (type == 6) text_input_send(mwin, code == 67, code == 112, "", ""); }
        else if (code == 66) { if (type == 6) text_input_send(mwin, 0, 0, "\n", ""); }
        else if (code) send_msg(W_TARGET(mwin), MSG_KEY, (int32_t[]){ W_ID(mwin), type == 6 ? 0 : 1, code, 0, 0 }, 5);
        else if (type == 6 && *text) text_input_send(mwin, 0, 0, text, "");
    }
}
static const GDBusInterfaceVTable vtable = { .method_call = method_call };

static int connect_server(void)
{
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    GVariant *r = bus ? g_dbus_connection_call_sync(bus, "org.maliit.server", "/org/maliit/server/address", "org.freedesktop.DBus.Properties", "Get",
                                                    g_variant_new("(ss)", "org.maliit.Server.Address", "address"), G_VARIANT_TYPE("(v)"),
                                                    G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &err) : NULL;
    if (bus) g_object_unref(bus);
    if (!r) {
        fprintf(stderr, "[x11-shell] no Maliit server (%s): no on-screen keyboard\n", err ? err->message : "no session bus");
        g_clear_error(&err);
        return 0;
    }
    GVariant *v;
    g_variant_get(r, "(v)", &v);
    ctx = ime_context();  /* the shared context */
    g_main_context_push_thread_default(ctx);
    conn = g_dbus_connection_new_for_address_sync(g_variant_get_string(v, NULL), G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT, NULL, NULL, &err);
    GDBusNodeInfo *node = conn ? g_dbus_node_info_new_for_xml(introspection, NULL) : NULL;
    if (node) g_dbus_connection_register_object(conn, "/com/meego/inputmethod/inputcontext", node->interfaces[0], &vtable, NULL, NULL, &err);
    g_main_context_pop_thread_default(ctx);
    if (conn) call("registerAttributeExtension", g_variant_new("(is)", 0, ""));
    fprintf(stderr, "[x11-shell] Maliit server %s: %s\n", g_variant_get_string(v, NULL), conn ? "connected" : err ? err->message : "?");
    if (node) g_dbus_node_info_unref(node);
    g_variant_unref(v);
    g_variant_unref(r);
    g_clear_error(&err);
    return conn != NULL;
}

/* The field's EditorInfo (input_type, ime_options) as Maliit's content type and flags. */
static int content_type(int input_type)
{
    int cls = input_type & 0xf, var = input_type & 0xff0;
    if (cls == 3) return 2;                                   /* phone */
    if (cls == 4) return 1;                                   /* date/time: numbers */
    if (cls == 2) return 1;                                   /* digits, number, pin */
    if (cls == 1) return 0;                                   /* passwords: free text */
    if (var == 0x20 || var == 0xd0) return 3;                 /* email */
    if (var == 0x10) return 4;                                /* url */
    return 0;
}

static void send_field_state(struct window *w, gboolean focus_changed)
{
    int t = w->input_type, action = w->ime_options & 0xff;
    int password = (t & 0xf) == 1;
    int multiline = (t & 0x20000) && ((w->ime_options & 0x40000000) || action <= 1);
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "focusState", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&b, "{sv}", "contentType", g_variant_new_int32(content_type(t)));
    g_variant_builder_add(&b, "{sv}", "predictionEnabled", g_variant_new_boolean(!(t & IME_FLAG_NO_PERSONALIZED_LEARNING) && !password));
    g_variant_builder_add(&b, "{sv}", "correctionEnabled", g_variant_new_boolean(!(t & IME_FLAG_NO_PERSONALIZED_LEARNING) && !password));
    g_variant_builder_add(&b, "{sv}", "autocapitalizationEnabled", g_variant_new_boolean(!!(t & 0x4000)));
    g_variant_builder_add(&b, "{sv}", "hiddenText", g_variant_new_boolean(password));
    g_variant_builder_add(&b, "{sv}", "toolbarId", g_variant_new_int32(0));
    if (surround) {
        g_variant_builder_add(&b, "{sv}", "surroundingText", g_variant_new_string(surround));
        g_variant_builder_add(&b, "{sv}", "cursorPosition", g_variant_new_int32(cursor));
        g_variant_builder_add(&b, "{sv}", "anchorPosition", g_variant_new_int32(anchor));
        g_variant_builder_add(&b, "{sv}", "hasSelection", g_variant_new_boolean(cursor != anchor));
    }
    call("updateWidgetInformation", g_variant_new("(a{sv}b)", &b, focus_changed));
    if (debug_input) fprintf(stderr, "[x11-shell] host keyboard content type %d, multiline %d, cursor %d anchor %d\n",
                             content_type(t), multiline, cursor, anchor);
}

/* enable 1: a field took focus, 2: show again, 4: hide (field keeps focus), 0: no field */
void text_input_enable(struct window *w, int enable)
{
    /* ibus first when it runs: the desktop's input method (Maliit is the fallback for compositors
     * without one, as on Lipstick) */
    if (ibus_available()) {
        if (enable == 0 || enable == 1) { w->text_input_enabled = enable; w->ime_hidden = 0; }
        ibus_enable(w, enable);
        return;
    }
    if (fcitx_available()) {
        if (enable == 0 || enable == 1) { w->text_input_enabled = enable; w->ime_hidden = 0; }
        fcitx_enable(w, enable);
        return;
    }
    if ((!enable || enable == 4) && mwin != w) return;
    if (!conn && (tried++ || !connect_server())) return;
    if (enable == 1 || mwin != w) { g_free(surround); surround = NULL; cursor = anchor = 0; }
    if (enable == 1 || enable == 2) {
        mwin = w;
        cursor_text(w);   /* the I-beam over a focused field */
        static const char *const labels[8] = { "", "", "Go", "Search", "Send", "Next", "Done", "Previous" };
        int action = w->ime_options & 0xff;
        const char *label = w->ime_options & 0x40000000 || action > 7 ? "" : labels[action];
        call("setExtendedAttribute", g_variant_new("(isssv)", 0, "/keys", "actionKey", "label", g_variant_new_string(label)));
        call("activateContext", NULL);
        send_field_state(w, TRUE);
    } else {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&b, "{sv}", "focusState", g_variant_new_boolean(FALSE));
        call("updateWidgetInformation", g_variant_new("(a{sv}b)", &b, TRUE));
    }
    if (enable == 1) { hidden = FALSE; return; }
    int show = enable == 2;
    call(show ? "showInputMethod" : "hideInputMethod", NULL);
    if (!show) set_area(w, 0);
    if (!enable) { mwin = NULL; if (area_win == w) area_win = NULL; }
    hidden = enable == 4;
}

/* The field's text around the cursor; the app sends {id, 3, cursor, anchor} plus utf8. */
void text_input_surrounding(struct window *w, int cur, int anc, const char *text, size_t len)
{
    if (ibus_available()) { ibus_surrounding(w, cur, anc, text, len); return; }
    if (fcitx_available()) { fcitx_surrounding(w, cur, anc, text, len); return; }
    if (w != mwin || !conn) return;
    g_free(surround);
    surround = g_utf8_make_valid(text, (gssize)len);
    cursor = cur;
    anchor = anc;
    if (!hidden) send_field_state(w, FALSE);
}

/* The same entry point the Wayland shell uses when it has no text-input-v3. */
void maliit_surrounding(struct window *w, int cur, int anc, const char *text, size_t len)
{
    text_input_surrounding(w, cur, anc, text, len);
}

/* Test input: what an input method sends to w's enabled field (commit, preedit, or 2: delete text chars before the
 * cursor). The app-side message is the same the Maliit handlers produce. */
int ime_inject(struct window *w, const char *text, int preedit)
{
    if (!w || !w->text_input_enabled) return -2;
    if (preedit == 2) text_input_send(w, atoi(text), 0, "", "");
    else if (preedit) text_input_send(w, 0, 0, "", text);
    else text_input_send(w, 0, 0, text, "");
    return 0;
}

/* Descriptors and dispatch for the main loop's poll. */
int ime_pollfds(struct pollfd *p)
{
    int timeout = -1;
    gn = 0;
    if (ctx) {
        g_main_context_prepare(ctx, &gprio);
        gn = g_main_context_query(ctx, gprio, &timeout, gfds, MALIIT_FDS);
        if (gn > MALIIT_FDS) gn = MALIIT_FDS;
    }
    for (int i = 0; i < MALIIT_FDS; i++) p[i] = (struct pollfd){ .fd = i < gn ? gfds[i].fd : -1, .events = i < gn ? (short)gfds[i].events : 0 };
    return timeout;
}

void ime_dispatch(struct pollfd *p)
{
    if (!ctx) return;
    for (int i = 0; i < gn; i++) gfds[i].revents = p[i].revents;
    if (g_main_context_check(ctx, gprio, gfds, gn)) g_main_context_dispatch(ctx);
}
