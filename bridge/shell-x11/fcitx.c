/* The fcitx5 input method (org.fcitx.Fcitx5 over the session bus), the other desktop IME
 * on X11 as text-input-v3 is on Wayland. fcitx5 serves one input context per client on the
 * D-Bus frontend: the shell creates one, focuses it with the field's window, forwards key
 * events to it (ProcessKeyEvent: consumed or not) and turns its signals back into the app's
 * IME messages (commit, preedit, delete surrounding text) or key events (ForwardKey).
 * The interface is fcitx5's src/frontend/dbusfrontend: org.fcitx.Fcitx.InputMethod1 at
 * /org/freedesktop/portal/inputmethod, the context at /org/freedesktop/portal/inputcontext/N. */
#include "x11shell.h"
#include <gio/gio.h>

#define FCITX_NAME "org.fcitx.Fcitx5"
#define IM_PATH "/org/freedesktop/portal/inputmethod"
#define IM_IFACE "org.fcitx.Fcitx.InputMethod1"
#define IC_IFACE "org.fcitx.Fcitx.InputContext1"

/* fcitx's CapabilityFlag bits (fcitx-utils/capabilityflags.h) */
enum { CAP_PREEDIT = 1 << 1, CAP_PASSWORD = 1 << 3, CAP_FORMATTED_PREEDIT = 1 << 4,
       CAP_SURROUNDING = 1 << 6 };

static GDBusConnection *bus;
static char *ic_path;
static int tried;
static struct window *fx_focus;
static char *surround;

static GVariant *call_full(const char *object, const char *iface, const char *method, GVariant *args,
                           const GVariantType *reply, int timeout_ms, int quiet)
{
    if (!bus) return NULL;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_sync(bus, FCITX_NAME, object, iface, method, args, reply,
                                             G_DBUS_CALL_FLAGS_NONE, timeout_ms, NULL, &err);
    if (!r && !quiet && (debug_input || strcmp(method, "ProcessKeyEvent")))
        fprintf(stderr, "[x11-shell] fcitx %s: %s\n", method, err ? err->message : "failed");
    g_clear_error(&err);
    return r;
}

static void call(const char *method, GVariant *args)
{
    GVariant *r = call_full(ic_path, IC_IFACE, method, args, NULL, 500, 0);
    if (r) g_variant_unref(r);
}

/* 1 when a password field: Android's TYPE_TEXT_VARIATION_PASSWORD/WEB_PASSWORD/VISIBLE_PASSWORD */
static int password_field(int t)
{
    int cls = t & 0xf, var = t & 0xff0;
    return cls == 1 && (var == 0x80 || var == 0x90 || var == 0xe0);
}

/* The text of an UpdateFormattedPreedit argument: a(si), the segments' strings joined. */
static char *preedit_text(GVariant *value)
{
    GString *s = g_string_new("");
    GVariantIter *it = NULL;
    g_variant_get(value, "a(si)", &it);
    const char *segment = NULL;
    gint32 cursor = 0;
    while (g_variant_iter_next(it, "(si)", &segment, &cursor))
        g_string_append(s, segment ? segment : "");
    g_variant_iter_free(it);
    return g_string_free(s, FALSE);
}

/* The context's signals: CommitString(s), UpdateFormattedPreedit(a(si)i),
 * DeleteSurroundingText(iu), ForwardKey(uub). */
static void on_signal(GDBusConnection *conn, const char *sender, const char *path, const char *iface, const char *member,
                      GVariant *params, gpointer data)
{
    (void)conn; (void)sender; (void)path; (void)iface; (void)data;
    struct window *w = fx_focus;
    if (!w) return;
    if (debug_input) {
        char *s = g_variant_print(params, FALSE);
        fprintf(stderr, "[x11-shell] fcitx %s %s\n", member, s);
        g_free(s);
    }
    if (!strcmp(member, "CommitString")) {
        const char *text = NULL;
        g_variant_get(params, "(s)", &text);
        if (text && *text) text_input_send(w, 0, 0, text, "");
    } else if (!strcmp(member, "UpdateFormattedPreedit")) {
        GVariant *v = g_variant_get_child_value(params, 0);
        char *text = preedit_text(v);
        g_variant_unref(v);
        text_input_send(w, 0, 0, "", text);
        g_free(text);
    } else if (!strcmp(member, "DeleteSurroundingText")) {
        gint32 offset = 0;
        guint32 n = 0;
        g_variant_get(params, "(iu)", &offset, &n);
        /* fcitx counts characters around the cursor; the host deletes UTF-16 units of its field */
        int before = offset < 0 ? (int)(n < (guint32)-offset ? n : (guint32)-offset) : 0;
        int after = (int)n - before;
        text_input_send(w, before, after, "", "");
    } else if (!strcmp(member, "ForwardKey")) {
        guint32 keyval = 0, keycode = 0;
        gboolean release = FALSE;
        g_variant_get(params, "(uub)", &keyval, &keycode, &release);
        int32_t uni = 0;
        int32_t code = x11_keysym_to_android(keyval, &uni);
        (void)keycode;
        send_msg(W_TARGET(w), MSG_KEY, (int32_t[]){ W_ID(w), release ? 1 : 0, code, uni, 0 }, 5);
    }
}

/* 1 when fcitx5 runs and gave us an input context. Cheap after the first call. */
int fcitx_available(void)
{
    if (bus) return ic_path != NULL;
    if (tried) return 0;
    tried = 1;
    GMainContext *ctx = ime_context();
    g_main_context_push_thread_default(ctx);
    GError *err = NULL;
    bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!bus) { g_clear_error(&err); g_main_context_pop_thread_default(ctx); return 0; }
    GVariantBuilder args;
    g_variant_builder_init(&args, G_VARIANT_TYPE("a(ss)"));
    g_variant_builder_add(&args, "(ss)", "program", "apklayer");
    const char *display = getenv("DISPLAY");
    if (display) g_variant_builder_add(&args, "(ss)", "display", display);
    GVariant *r = g_dbus_connection_call_sync(bus, FCITX_NAME, IM_PATH, IM_IFACE, "CreateInputContext",
                                             g_variant_new("(a(ss))", &args), G_VARIANT_TYPE("(oay)"),
                                             G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &err);
    if (r) {
        g_variant_get_child(r, 0, "o", &ic_path);
        g_variant_unref(r);
    }
    g_clear_error(&err);
    if (ic_path) {
        g_dbus_connection_signal_subscribe(bus, FCITX_NAME, IC_IFACE, NULL, ic_path, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                          on_signal, NULL, NULL);
    }
    g_main_context_pop_thread_default(ctx);
    fprintf(stderr, "[x11-shell] fcitx5: %s\n", ic_path ? ic_path : "not available, Maliit is next");
    return ic_path != NULL;
}

void fcitx_enable(struct window *w, int enable)
{
    if (!ic_path) return;
    if (enable == 1 || enable == 2) {
        if (fx_focus != w) {
            call("FocusIn", NULL);
            fx_focus = w;
        }
        guint64 caps = CAP_PREEDIT | CAP_FORMATTED_PREEDIT | CAP_SURROUNDING;
        if (password_field(w->input_type)) caps |= CAP_PASSWORD;
        call("SetCapability", g_variant_new("(t)", caps));
        if (surround) call("SetSurroundingText", g_variant_new("(suu)", surround, 0, 0));
    } else if (!enable) {
        if (fx_focus == w) fx_focus = NULL;
        call("FocusOut", NULL);
    }
    /* 4: hide the keyboard: fcitx5's panel owns it */
}

void fcitx_surrounding(struct window *w, int cursor, int anchor, const char *text, size_t len)
{
    if (!ic_path || w != fx_focus || !text) return;
    char *valid = g_utf8_make_valid(text, (gssize)len);
    g_free(surround);
    surround = valid;
    /* fcitx counts characters; the app gives UTF-8 byte offsets */
    guint c = valid ? (guint)g_utf8_strlen(valid, cursor) : 0;
    guint a = valid ? (guint)g_utf8_strlen(valid, anchor) : 0;
    call("SetSurroundingText", g_variant_new("(suu)", valid ? valid : "", c, a));
}

/* A key event of the window: 1 when fcitx5 consumed it (a commit or preedit follows as signals). */
int fcitx_key(struct window *w, uint32_t keycode, uint16_t state, uint32_t keysym)
{
    if (!ic_path || !w || w != fx_focus || !w->text_input_enabled) return 0;
    GVariant *r = call_full(ic_path, IC_IFACE, "ProcessKeyEvent", g_variant_new("(uuubu)", keysym, keycode, (guint32)state, FALSE, 0),
                            G_VARIANT_TYPE("(b)"), 250, 1);
    if (!r) return 0;
    int consumed = 0;
    g_variant_get(r, "(b)", &consumed);
    g_variant_unref(r);
    if (debug_input) fprintf(stderr, "[x11-shell] fcitx key 0x%x (%u): %s\n", keysym, keycode, consumed ? "consumed" : "passed on");
    return consumed;
}
