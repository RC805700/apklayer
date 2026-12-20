/* The ibus input method (org.freedesktop.IBus), the desktop's IME on X11 as text-input-v3
 * is on Wayland. ibus runs one input context per client: the shell creates one on the
 * daemon's own bus address, focuses it with the field's window, forwards key events to it
 * (ProcessKeyEvent: consumed or not) and turns its signals back into the app's IME
 * messages (commit, preedit) or key events (ForwardKeyEvent).
 * tests/x11/ibus-mock.py speaks the same protocol, so this is testable without ibus
 * installed; tests/x11/ibus-real.py runs it against ibus-daemon and anthy. */
#include "x11shell.h"
#include <gio/gio.h>

#define IBUS_NAME "org.freedesktop.IBus"
#define IBUS_PATH "/org/freedesktop/IBus"
#define IBUS_IFACE "org.freedesktop.IBus"
#define IC_IFACE "org.freedesktop.IBus.InputContext"
#define PROPS_IFACE "org.freedesktop.DBus.Properties"

/* IBusCapability bits */
enum { CAP_PREEDIT = 1, CAP_FOCUS = 8, CAP_SURROUNDING = 32 };
/* IBusInputPurpose */
enum { IP_FREE_FORM = 0, IP_ALPHA = 1, IP_DIGITS = 2, IP_NUMBER = 3, IP_PHONE = 4, IP_URL = 5, IP_EMAIL = 6, IP_PASSWORD = 7, IP_PIN = 8 };

static GDBusConnection *bus;
static char *ic_path;
static int tried;
static struct window *ib_focus;
static char *surround;

/* The daemon's own bus address: $IBUS_ADDRESS, else $IBUS_ADDRESS_FILE, else the registry file
 * <config>/ibus/bus/<machine-id>-<host>-<display> (ibus's ibus_get_address/ibus_get_socket_path:
 * /var/lib/dbus/machine-id first, the display from WAYLAND_DISPLAY or DISPLAY, "unix" for a local
 * socket; the written daemon pid must be alive). NULL when no daemon answers. */
static char *daemon_address(void)
{
    const char *a = getenv("IBUS_ADDRESS");
    if (a && *a) return g_strdup(a);
    char *path = NULL;
    const char *file = getenv("IBUS_ADDRESS_FILE");
    if (file && *file) path = g_strdup(file);
    else {
        char *mid = NULL;
        if (!g_file_get_contents("/var/lib/dbus/machine-id", &mid, NULL, NULL) &&
            !g_file_get_contents("/etc/machine-id", &mid, NULL, NULL))
            mid = g_strdup("machine-id");
        g_strstrip(mid);
        const char *wl = getenv("WAYLAND_DISPLAY"), *disp = getenv("DISPLAY");
        char *host = g_strdup("unix"), *num = g_strdup("0");
        if (wl && *wl) { g_free(num); num = g_strdup(wl); }
        else if (disp && *disp) {
            char *d = g_strdup(disp), *colon = strchr(d, ':');
            if (colon) {
                *colon = 0;
                if (*d) { g_free(host); host = g_strdup(d); }
                char *p = colon + 1, *dot = strchr(p, '.');
                if (dot) *dot = 0;
                g_free(num); num = g_strdup(p);
            }
            g_free(d);
        }
        if (!*host) { g_free(host); host = g_strdup("unix"); }
        char *name = g_strdup_printf("%s-%s-%s", mid, host, num);
        path = g_build_filename(g_get_user_config_dir(), "ibus", "bus", name, NULL);
        g_free(name); g_free(mid); g_free(host); g_free(num);
    }
    char *text = NULL, *addr = NULL;
    long pid = -1;
    if (path && g_file_get_contents(path, &text, NULL, NULL)) {
        for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
            if (!strncmp(line, "IBUS_ADDRESS=", 13)) { g_free(addr); addr = g_strdup(line + 13); }
            else if (!strncmp(line, "IBUS_DAEMON_PID=", 16)) pid = atol(line + 16);
        }
        if (pid != -1 && kill((pid_t)pid, 0) != 0) { g_free(addr); addr = NULL; }  // a stale file
    }
    g_free(text);
    g_free(path);
    return addr;
}

static GVariant *call_full(const char *object, const char *iface, const char *method, GVariant *args,
                           const GVariantType *reply, int timeout_ms, int quiet)
{
    if (!bus) return NULL;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_sync(bus, IBUS_NAME, object, iface, method, args, reply,
                                             G_DBUS_CALL_FLAGS_NONE, timeout_ms, NULL, &err);
    if (!r && !quiet && (debug_input || strcmp(method, "ProcessKeyEvent")))
        fprintf(stderr, "[x11-shell] ibus %s: %s\n", method, err ? err->message : "failed");
    g_clear_error(&err);
    return r;
}

static void call(const char *method, GVariant *args)
{
    GVariant *r = call_full(ic_path, IC_IFACE, method, args, NULL, 500, 0);
    if (r) g_variant_unref(r);
}

/* A writable property of the input context (ContentType is one; there is no SetContentType). */
static void call_prop(const char *name, GVariant *value)
{
    GVariant *r = call_full(ic_path, PROPS_IFACE, "Set", g_variant_new("(ssv)", IC_IFACE, name, value), NULL, 500, 0);
    if (r) g_variant_unref(r);
}

/* The text in a signal argument, copied (the caller frees it). The daemon serializes an
 * IBusText as a struct (name, attributes, text, attribute list) inside a variant; the mock
 * and some versions send a plain string. NULL when the argument has no text. */
static char *text_arg(GVariant *params, unsigned index)
{
    if (!params || index >= g_variant_n_children(params)) return NULL;
    char *out = NULL;
    GVariant *c = g_variant_get_child_value(params, index);
    GVariant *v = c;
    if (g_variant_is_of_type(c, G_VARIANT_TYPE_VARIANT)) v = g_variant_get_variant(c);
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) out = g_variant_dup_string(v, NULL);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_TUPLE) && g_variant_n_children(v) >= 3) {
        GVariant *t = g_variant_get_child_value(v, 2);   /* IBusText: name, a{sv}, text, attribute list */
        if (g_variant_is_of_type(t, G_VARIANT_TYPE_STRING)) out = g_variant_dup_string(t, NULL);
        g_variant_unref(t);
    }
    if (v != c) g_variant_unref(v);
    g_variant_unref(c);
    return out;
}

/* An IBusText as ibus serializes it: (name, attributes, text, attribute list), the list an
 * IBusAttrList (name, attributes, an array of variants), wrapped in a variant as the wire sends it. */
static GVariant *ibus_text_variant(const char *text)
{
    GVariant *attrlist = g_variant_new("(s@a{sv}@av)", "IBusAttrList",
                                      g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0),
                                      g_variant_new_array(G_VARIANT_TYPE_VARIANT, NULL, 0));
    GVariant *t = g_variant_new("(s@a{sv}sv)", "IBusText",
                               g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0), text, attrlist);
    return g_variant_new_variant(t);
}

/* The daemon's signals on the input context: the object path is the sender's, not an argument.
 * CommitText(v), UpdatePreeditText(vub), UpdatePreeditTextWithMode(vubu),
 * ForwardKeyEvent(uuu), DeleteSurroundingText(iu), HidePreeditText(). */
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
        char *text = text_arg(params, 0);
        if (text && *text) text_input_send(w, 0, 0, text, "");
        g_free(text);
    } else if (!strcmp(member, "UpdatePreeditText") || !strcmp(member, "UpdatePreeditTextWithMode")) {
        char *text = text_arg(params, 0);
        int visible = 0;
        if (g_variant_n_children(params) > 2) g_variant_get_child(params, 2, "b", &visible);
        text_input_send(w, 0, 0, "", visible && text ? text : "");
        g_free(text);
    } else if (!strcmp(member, "HidePreeditText")) {
        text_input_send(w, 0, 0, "", "");
    } else if (!strcmp(member, "DeleteSurroundingText")) {
        gint32 offset = 0;
        guint32 n = 0;
        if (g_variant_n_children(params) >= 2) {
            g_variant_get_child(params, 0, "i", &offset);
            g_variant_get_child(params, 1, "u", &n);
        }
        /* ibus counts characters around the cursor; the host deletes UTF-16 units of its field */
        int before = offset < 0 ? (int)(n < (guint32)-offset ? n : (guint32)-offset) : 0;
        int after = (int)n - before;
        text_input_send(w, before, after, "", "");
    } else if (!strcmp(member, "ForwardKeyEvent")) {
        guint32 keyval = 0, keycode = 0, state = 0;
        if (g_variant_n_children(params) >= 3) {
            g_variant_get_child(params, 0, "u", &keyval);
            g_variant_get_child(params, 1, "u", &keycode);
            g_variant_get_child(params, 2, "u", &state);
        }
        int32_t uni = 0;
        int32_t code = x11_keysym_to_android(keyval, &uni);
        (void)keycode; (void)state;
        send_msg(W_TARGET(w), MSG_KEY, (int32_t[]){ W_ID(w), 0, code, uni, 0 }, 5);
        send_msg(W_TARGET(w), MSG_KEY, (int32_t[]){ W_ID(w), 1, code, uni, 0 }, 5);
    }
}

/* 1 when an ibus daemon runs and gave us an input context. Cheap after the first call. */
int ibus_available(void)
{
    if (bus) return ic_path != NULL;
    if (tried) return 0;
    tried = 1;
    GMainContext *ctx = ime_context();
    g_main_context_push_thread_default(ctx);
    char *addr = daemon_address();
    GError *err = NULL;
    /* the daemon serves on its own bus address, not the session bus (ibusbus.c: ibus_get_address) */
    if (addr)
        bus = g_dbus_connection_new_for_address_sync(addr, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                                                    NULL, NULL, &err);
    if (!bus) {
        if (debug_input) fprintf(stderr, "[x11-shell] ibus: no daemon at %s (%s)\n", addr ? addr : "?", err ? err->message : "no address");
        g_clear_error(&err);
        g_free(addr);
        g_main_context_pop_thread_default(ctx);
        return 0;
    }
    g_free(addr);
    GVariant *r = call_full(IBUS_PATH, IBUS_IFACE, "CreateInputContext", g_variant_new("(s)", "apklayer"),
                            G_VARIANT_TYPE("(o)"), 1000, 0);
    if (!r) {   /* newer ibus takes an argument dictionary */
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
        r = call_full(IBUS_PATH, IBUS_IFACE, "CreateInputContext", g_variant_new("(a{sv})", &b),
                      G_VARIANT_TYPE("(o)"), 1000, 0);
    }
    if (r) { g_variant_get(r, "(o)", &ic_path); g_variant_unref(r); }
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
        call_prop("ContentType", g_variant_new("(uu)", type, purpose));
        if (surround) call("SetSurroundingText", g_variant_new("(@vuu)", ibus_text_variant(surround), 0, 0));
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
    call("SetSurroundingText", g_variant_new("(@vuu)", ibus_text_variant(valid ? valid : ""), c, a));
}

/* A key event of the window: 1 when ibus consumed it (a commit or preedit follows as signals). */
int ibus_key(struct window *w, uint32_t keycode, uint16_t state, uint32_t keysym)
{
    if (!ic_path || !w || w != ib_focus || !w->text_input_enabled) return 0;
    GVariant *r = call_full(ic_path, IC_IFACE, "ProcessKeyEvent", g_variant_new("(uuu)", keysym, keycode, (guint32)state),
                            G_VARIANT_TYPE("(b)"), 250, 1);
    if (!r) return 0;
    int consumed = 0;
    g_variant_get(r, "(b)", &consumed);
    g_variant_unref(r);
    if (debug_input) fprintf(stderr, "[x11-shell] ibus key 0x%x (%u): %s\n", keysym, keycode, consumed ? "consumed" : "passed on");
    return consumed;
}
