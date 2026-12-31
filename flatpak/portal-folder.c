/*
 * qbus-portal-folder - ask the user for a folder (or, with --file, for the Qbus
 * installer) via xdg-desktop-portal (FileChooser)
 * and print its path inside the sandbox (a document-portal path, e.g.
 * /run/user/1000/doc/1a2b3c4d/Qbus). The grant is persistent for this app.
 *
 * Usage: qbus-portal-folder [--file] [title]
 * Exit codes: 0 = path printed, 1 = cancelled by the user,
 *             2 = no usable portal (missing, or too old for folder selection),
 *             3 = other error
 */
#include <gio/gio.h>
#include <stdio.h>
#include <string.h>

#define PORTAL_BUS  "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define FC_IFACE    "org.freedesktop.portal.FileChooser"
#define REQ_IFACE   "org.freedesktop.portal.Request"

typedef struct
{
    GMainLoop *loop;
    int exit_code;
    char *path;
} state_t;

static void on_response(GDBusConnection *c, const char *sender, const char *obj, const char *iface,
                        const char *signal, GVariant *params, gpointer data)
{
    state_t *st = data;
    guint32 response;
    GVariant *results = NULL;
    const char **uris = NULL;

    g_variant_get(params, "(u@a{sv})", &response, &results);
    if (response == 0)
    {
        if (g_variant_lookup(results, "uris", "^a&s", &uris) && uris && uris[0])
        {
            st->path = g_filename_from_uri(uris[0], NULL, NULL);
            st->exit_code = st->path ? 0 : 3;
        }
        else st->exit_code = 3;
        g_free(uris);
    }
    else st->exit_code = response == 1 ? 1 : 3;
    g_variant_unref(results);
    g_main_loop_quit(st->loop);
}

static guint32 filechooser_version(GDBusConnection *conn)
{
    GError *err = NULL;
    GVariant *v, *inner;
    guint32 ver = 0;
    v = g_dbus_connection_call_sync(conn, PORTAL_BUS, PORTAL_PATH, "org.freedesktop.DBus.Properties", "Get",
                                    g_variant_new("(ss)", FC_IFACE, "version"), G_VARIANT_TYPE("(v)"),
                                    G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
    if (!v)
    {
        g_printerr("qbus-portal-folder: FileChooser portal not available: %s\n", err->message);
        g_error_free(err);
        return 0;
    }
    g_variant_get(v, "(v)", &inner);
    if (g_variant_is_of_type(inner, G_VARIANT_TYPE_UINT32)) ver = g_variant_get_uint32(inner);
    g_variant_unref(inner);
    g_variant_unref(v);
    return ver;
}

int main(int argc, char **argv)
{
    gboolean pick_file = argc > 1 && !strcmp(argv[1], "--file");
    const char *title;
    GError *err = NULL;
    GDBusConnection *conn;
    state_t st = { NULL, 3, NULL };
    char *sender, *p, *token, *req_path;
    const char *returned = NULL;
    guint sub, sub2 = 0;
    GVariantBuilder opts;
    GVariant *ret;
    guint32 ver;

    if (pick_file) { argc--; argv++; }
    title = argc > 1 ? argv[1] : pick_file ? "Choose a file" : "Choose a folder";

    conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!conn)
    {
        g_printerr("qbus-portal-folder: no session bus: %s\n", err->message);
        return 2;
    }

    ver = filechooser_version(conn);
    if (ver == 0) return 2;
    if (!pick_file && ver < 3)
    {
        g_printerr("qbus-portal-folder: FileChooser portal version %u cannot select folders (need >= 3)\n", ver);
        return 2;
    }

    /* subscribe to the Response signal on the predictable request path BEFORE calling */
    sender = g_strdup(g_dbus_connection_get_unique_name(conn) + 1); /* drop ':' */
    for (p = sender; *p; p++) if (*p == '.') *p = '_';
    token = g_strdup_printf("qbus%u", g_random_int());
    req_path = g_strdup_printf("%s/request/%s/%s", PORTAL_PATH, sender, token);

    st.loop = g_main_loop_new(NULL, FALSE);
    sub = g_dbus_connection_signal_subscribe(conn, PORTAL_BUS, REQ_IFACE, "Response", req_path, NULL,
                                             G_DBUS_SIGNAL_FLAGS_NONE, on_response, &st, NULL);

    g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opts, "{sv}", "handle_token", g_variant_new_string(token));
    g_variant_builder_add(&opts, "{sv}", "directory", g_variant_new_boolean(!pick_file));
    g_variant_builder_add(&opts, "{sv}", "modal", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&opts, "{sv}", "accept_label", g_variant_new_string(pick_file ? "Use this file" : "Use this folder"));
    if (pick_file)
        g_variant_builder_add(&opts, "{sv}", "filters",
                              g_variant_new_parsed("[('Qbus installer (zip, exe)', [(uint32 0, '*.zip'),"
                                                   " (uint32 0, '*.ZIP'), (uint32 0, '*.exe'), (uint32 0, '*.EXE')])]"));

    ret = g_dbus_connection_call_sync(conn, PORTAL_BUS, PORTAL_PATH, FC_IFACE, "OpenFile",
                                      g_variant_new("(ssa{sv})", "", title, &opts), G_VARIANT_TYPE("(o)"),
                                      G_DBUS_CALL_FLAGS_NONE, G_MAXINT, NULL, &err);
    if (!ret)
    {
        g_printerr("qbus-portal-folder: OpenFile failed: %s\n", err->message);
        return 2;
    }
    g_variant_get(ret, "(&o)", &returned);
    if (strcmp(returned, req_path) != 0)
    {
        /* very old portals ignore handle_token: listen on the path they returned */
        sub2 = g_dbus_connection_signal_subscribe(conn, PORTAL_BUS, REQ_IFACE, "Response", returned, NULL,
                                                  G_DBUS_SIGNAL_FLAGS_NONE, on_response, &st, NULL);
    }
    g_variant_unref(ret);

    g_main_loop_run(st.loop);

    g_dbus_connection_signal_unsubscribe(conn, sub);
    if (sub2) g_dbus_connection_signal_unsubscribe(conn, sub2);
    if (st.exit_code == 0) printf("%s\n", st.path);
    g_free(st.path);
    g_free(token);
    g_free(sender);
    g_free(req_path);
    return st.exit_code;
}
