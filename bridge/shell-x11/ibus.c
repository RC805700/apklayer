/* The ibus input method (org.freedesktop.IBus over the session bus), the desktop's IME
 * on X11 as text-input-v3 is on Wayland. ibus runs one input context per client: the
 * shell creates one, focuses it with the field's window, forwards key events to it
 * (ProcessKeyEvent: consumed or not) and turns its signals back into the app's IME
 * messages (commit, preedit, delete surrounding text) or key events (ForwardKeyEvent).
 * The mock in tests/x11/ibus-mock.py speaks the same protocol, so this is testable
 * without ibus installed. */
#include "x11shell.h"
#include <gio/gio.h>

#define IBUS_NAME "org.freedesktop.IBus"
#define IBUS_PATH "/org/freedesktop/IBus"
#define IBUS_IFACE "org.freedesktop.IBus"
#define IC_IFACE "org.freedesktop.IBus.InputContext"

/* IBusCapability bits */
enum { CAP_PREEDIT = 1, CAP_FOCUS = 8, CAP_SURROUNDING = 32 };
/* IBusInputPurpose */
enum { IP_FREE_FORM = 0, IP_ALPHA = 1, IP_DIGITS = 2, IP_NUMBER = 3, IP_PHONE = 4, IP_URL = 5, IP_EMAIL = 6, IP_PASSWORD = 7, IP_PIN = 8 };

static GDBusConnection *bus;
static char *ic_path;
static int tried;
static struct window *ib_focus;
static char *surround;

static GVariant *call_sync(const char *method, GVariant *args, const GVariantType *reply, int timeout_ms)
{
    if (!bus || !ic_path) return NULL;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_sync(bus, IBUS_NAME, ic_path, IC_IFACE, method, args, reply,
                                             G_DBUS_CALL_FLAGS_NONE, timeout_ms, NULL, &err);
    if (!r) {
        if (debug_input || strcmp(method, "ProcessKeyEvent")) fprintf(stderr, "[x11-shell] ibus %s: %s\n", method, err ? err->message : "failed");
        g_clear_error(&err);
    }
    return r;
}

static void call(const char *method, GVariant *args)
{
    GVariant *r = call_sync(method, args, NULL, 500);
    if (r) g_variant_unref(r);
}

/* The string in a signal argument: ibus sends it as a variant ("v") in most versions, a plain
 * string in some; NULL when it is neither. */
static const char *arg_string(GVariant *params, unsigned index)
{
    if (!params || index >= g_variant_n_children(params)) return NULL;
    GVariant *c = g_variant_get_child_value(params, index);
    const char *s = NULL;
    if (g_variant_is_of_type(c, G_VARIANT_TYPE_VARIANT)) {
        GVariant *v = g_variant_get_variant(c);
        if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) s = g_variant_get_string(v, NULL);
        g_variant_unref(v);
    } else if (g_variant_is_of_type(c, G_VARIANT_TYPE_STRING)) s = g_variant_get_string(c, NULL);
    g_variant_unref(c);
    return s;
}

static void on_signal(GDBusConnection *conn, const char *sender, const char *path, const char *iface, const char *member,
                      GVariant *params, gpointer data)
{
    (void)conn; (void)sender; (void)path; (void)iface; (void)data;
    struct window *w = ib_focus;
    if (!w) return;
    if (debug_input) {
        char *s = g_variant_print(params, FALSE);
        fprintf(stderr, "[x11-shell] ibus %s %s\n", member, s);
        g_free(s);
    }
    if (!strcmp(member, "CommitText")) {
        const char *text = arg_string(params, 1);
        if (text && *text) text_input_send(w, 0, 0, text, "");
    } else if (!strcmp(member, "UpdatePreeditText")) {
        const char *text = arg_string(params, 1);
        int visible = 0;
        if (g_variant_n_children(params) > 3) g_variant_get_child(params, 3, "b", &visible);
        text_input_send(w, 0, 0, "", visible && text ? text : "");
    } else if (!strcmp(member, "HidePreeditText")) {
        text_input_send(w, 0, 0, "", "");
    } else if (!strcmp(member, "DeleteSurroundingText")) {
        gint32 offset = 0;
        guint32 n = 0;
        g_variant_get_child(params, 1, "i", &offset);
        g_variant_get_child(params, 2, "u", &n);
        /* ibus counts characters around the cursor; the host deletes UTF-16 units of its field */
        int before = offset < 0 ? (int)(n < (guint32)-offset ? n : (guint32)-offset) : 0;
        int after = (int)n - before;
        text_input_send(w, before, after, "", "");
    } else if (!strcmp(member, "ForwardKeyEvent")) {
        guint32 keyval = 0, keycode = 0, state = 0;
        g_variant_get_child(params, 1, "u", &keyval);
        if (g_variant_n_children(params) > 2) g_variant_get_child(params, 2, "u", &keycode);
        if (g_variant_n_children(params) > 3) g_variant_get_child(params, 3, "u", &state);
        int32_t uni = 0;
        int32_t code = x11_keysym_to_android(keyval, &uni);
        (void)keycode; (void)state;
        send_msg(W_TARGET(w), MSG_KEY, (int32_t[]){ W_ID(w), 0, code, uni, 0 }, 5);
        send_msg(W_TARGET(w), MSG_KEY, (int32_t[]){ W_ID(w), 1, code, uni, 0 }, 5);
    }
}

/* 1 when ibus runs on the session bus and gave us an input context. Cheap after the first call. */
int ibus_available(void)
{
    if (bus) return ic_path != NULL;
    if (tried) return 0;
    tried = 1;
    GMainContext *ctx = ime_context();
    g_main_context_push_thread_default(ctx);
    GError *err = NULL;
    bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!bus) { g_clear_error(&err); g_main_context_pop_thread_default(ctx); return 0; }
    GVariant *r = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                             "NameHasOwner", g_variant_new("(s)", IBUS_NAME), G_VARIANT_TYPE("(b)"),
                                             G_DBUS_CALL_FLAGS_NONE, 200, NULL, &err);
    int has = 0;
    if (r) { g_variant_get(r, "(b)", &has); g_variant_unref(r); }
    g_clear_error(&err);
    if (has)
        r = g_dbus_connection_call_sync(bus, IBUS_NAME, IBUS_PATH, IBUS_IFACE, "CreateInputContext",
                                       g_variant_new("(s)", "apklayer"), G_VARIANT_TYPE("(o)"),
                                       G_DBUS_CALL_FLAGS_NONE, 500, NULL, &err);
    if (has && !r) {   /* newer ibus takes an argument dictionary */
        g_clear_error(&err);
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
        r = g_dbus_connection_call_sync(bus, IBUS_NAME, IBUS_PATH, IBUS_IFACE, "CreateInputContext",
                                       g_variant_new("(a{sv})", &b), G_VARIANT_TYPE("(o)"),
                                       G_DBUS_CALL_FLAGS_NONE, 500, NULL, &err);
    }
    if (r) { g_variant_get(r, "(o)", &ic_path); g_variant_unref(r); }
    g_clear_error(&err);
    if (ic_path) {
        g_dbus_connection_signal_subscribe(bus, NULL, IC_IFACE, NULL, ic_path, NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_signal, NULL, NULL);
        call("SetCapabilities", g_variant_new("(u)", (guint)(CAP_PREEDIT | CAP_FOCUS | CAP_SURROUNDING)));
    }
    g_main_context_pop_thread_default(ctx);
    fprintf(stderr, "[x11-shell] ibus: %s\n", ic_path ? ic_path : "not available, Maliit is next");
    return ic_path != NULL;
}

/* Android's EditorInfo.inputType as ibus's content type and purpose. */
static void content_type(int t, guint *type, guint *purpose)
{
    int cls = t & 0xf, var = t & 0xff0;
    *type = 0;
    *purpose = IP_FREE_FORM;
    if (cls == 2) *purpose = var == 0x10 ? IP_PIN : (t & 0x3000) ? IP_NUMBER : IP_DIGITS;
    else if (cls == 3) *purpose = IP_PHONE;
    else if (cls == 4) *purpose = IP_NUMBER;
    else if (cls == 1) {
        if (var == 0x80 || var == 0x90 || var == 0xe0) *purpose = IP_PASSWORD;
        else if (var == 0x20 || var == 0xd0) *purpose = IP_EMAIL;
        else if (var == 0x10) *purpose = IP_URL;
        else *purpose = IP_ALPHA;
    }
}

void ibus_enable(struct window *w, int enable)
{
    if (!ic_path) return;
    if (enable == 1 || enable == 2) {
        if (ib_focus != w) {
            call("FocusIn", NULL);
            ib_focus = w;
        }
        guint type, purpose;
        content_type(w->input_type, &type, &purpose);
        call("SetContentType", g_variant_new("(uu)", type, purpose));
        if (surround) call("SetSurroundingText", g_variant_new("(suu)", surround, 0, 0));
        cursor_text(w);
    } else if (!enable) {
        if (ib_focus == w) ib_focus = NULL;
        call("FocusOut", NULL);
    }
    /* 4: hide the keyboard: ibus's panel owns it, the preedit goes with the next HidePreeditText */
}

void ibus_surrounding(struct window *w, int cursor, int anchor, const char *text, size_t len)
{
    if (!ic_path || w != ib_focus || !text) return;
    char *valid = g_utf8_make_valid(text, (gssize)len);
    g_free(surround);
    surround = valid;
    /* ibus counts characters; the app gives UTF-8 byte offsets */
    guint c = valid ? (guint)g_utf8_strlen(valid, cursor) : 0;
    guint a = valid ? (guint)g_utf8_strlen(valid, anchor) : 0;
    call("SetSurroundingText", g_variant_new("(suu)", valid ? valid : "", c, a));
}

/* A key event of the window: 1 when ibus consumed it (a commit or preedit follows as signals). */
int ibus_key(struct window *w, uint32_t keycode, uint16_t state, uint32_t keysym)
{
    if (!ic_path || !w || w != ib_focus || !w->text_input_enabled) return 0;
    GVariant *r = call_sync("ProcessKeyEvent", g_variant_new("(uuu)", keysym, keycode, (guint32)state), G_VARIANT_TYPE("(b)"), 250);
    if (!r) return 0;
    int consumed = 0;
    g_variant_get(r, "(b)", &consumed);
    g_variant_unref(r);
    return consumed;
}
