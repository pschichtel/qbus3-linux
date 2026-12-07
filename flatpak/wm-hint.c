/*
 * qbus-wm-hint - give a Wine (VB6) app a proper task bar entry: tag its X11 windows
 * with its desktop file ID and untangle VB6 window ownership.
 *
 * Inside Flatpak, desktops cannot map Wine windows to the app by PID (_NET_WM_PID
 * is a sandbox-local PID), and VB6 apps keep their real icon on a hidden owner
 * window while the visible form is a transient. Setting the desktop file ID
 * explicitly removes the guesswork:
 *   _KDE_NET_WM_DESKTOP_FILE  (KDE Plasma / KWin, X11 and XWayland)
 *   _GTK_APPLICATION_ID       (GNOME Shell and others)
 *
 * VB6 apps also need their taskbar entry back: every form is owned by a hidden
 * "ThunderRT6Main" window, so Wine marks the visible form WM_TRANSIENT_FOR that
 * window, and the owner itself _NET_WM_STATE_SKIP_TASKBAR. Task managers hide
 * transient windows (Plasma: libtaskmanager treats any window with a parent as
 * skip-taskbar), so the app gets no entry at all. For normal (not dialog) windows
 * whose owner is such a skip-taskbar window, this helper deletes WM_TRANSIENT_FOR,
 * making the form a regular top-level window. Dialogs stay transient.
 *
 * Usage: qbus-wm-hint <wm-class> <desktop-id>
 * Watches top-level windows whose WM_CLASS class equals <wm-class>
 * (case-insensitive) until killed or until its parent exits.
 */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/prctl.h>

static const char *want_class, *desktop_id;
static Atom a_kde, a_gtk, a_utf8, a_client_list, a_state, a_skip_taskbar, a_type, a_type_normal;

static int ignore_errors(Display *d, XErrorEvent *e)
{
    (void)d; (void)e; /* windows may vanish between event and request */
    return 0;
}

static int has_prop(Display *d, Window w, Atom prop)
{
    Atom type;
    int fmt;
    unsigned long n, after;
    unsigned char *data = NULL;
    int ok = XGetWindowProperty(d, w, prop, 0, 0, False, AnyPropertyType, &type, &fmt, &n, &after, &data) == Success
             && type != None;
    if (data) XFree(data);
    return ok;
}

/* does the window's _NET_WM_STATE / _NET_WM_WINDOW_TYPE list contain atom? */
static int atom_list_has(Display *d, Window w, Atom prop, Atom want, int if_missing)
{
    Atom type;
    int fmt, found = 0;
    unsigned long n, after, i;
    unsigned char *data = NULL;
    if (XGetWindowProperty(d, w, prop, 0, 64, False, XA_ATOM, &type, &fmt, &n, &after, &data) != Success
        || type != XA_ATOM)
    {
        if (data) XFree(data);
        return if_missing;
    }
    for (i = 0; i < n; i++)
        if (((Atom *)data)[i] == want) found = 1;
    XFree(data);
    return found;
}

/* 1 = window is ours, 0 = not ours, -1 = no WM_CLASS yet */
static int is_ours(Display *d, Window w)
{
    XClassHint ch = { NULL, NULL };
    int match;
    if (!XGetClassHint(d, w, &ch)) return -1;
    match = ch.res_class && !strcasecmp(ch.res_class, want_class);
    if (ch.res_name) XFree(ch.res_name);
    if (ch.res_class) XFree(ch.res_class);
    return match;
}

static void fix(Display *d, Window w)
{
    Window owner = None;

    if (!has_prop(d, w, a_kde))
    {
        int len = (int)strlen(desktop_id);
        XChangeProperty(d, w, a_kde, a_utf8, 8, PropModeReplace, (const unsigned char *)desktop_id, len);
        XChangeProperty(d, w, a_gtk, a_utf8, 8, PropModeReplace, (const unsigned char *)desktop_id, len);
    }
    /* normal window (a missing type counts as normal), transient for a hidden skip-taskbar owner */
    if (XGetTransientForHint(d, w, &owner) && owner != None
        && atom_list_has(d, w, a_type, a_type_normal, 1)
        && atom_list_has(d, owner, a_state, a_skip_taskbar, 0))
        XDeleteProperty(d, w, XA_WM_TRANSIENT_FOR);
    XFlush(d);
}

static void watch(Display *d, Window w)
{
    /* WM_CLASS may be set right after creation, and Wine may set WM_TRANSIENT_FOR again
       later: keep watching our windows (and windows without WM_CLASS yet) */
    int ours;
    XSelectInput(d, w, PropertyChangeMask);
    ours = is_ours(d, w);
    if (ours == 1) fix(d, w);
    else if (ours == 0) XSelectInput(d, w, NoEventMask);
}

static void scan_existing(Display *d, Window root)
{
    Window r, p, *kids = NULL;
    unsigned int n = 0, i;
    Atom type;
    int fmt;
    unsigned long cnt, after;
    unsigned char *data = NULL;

    if (XQueryTree(d, root, &r, &p, &kids, &n))
    {
        for (i = 0; i < n; i++) watch(d, kids[i]);
        if (kids) XFree(kids);
    }
    /* windows already reparented by the window manager */
    if (XGetWindowProperty(d, root, a_client_list, 0, 4096, False, XA_WINDOW, &type, &fmt, &cnt, &after, &data) == Success
        && data)
    {
        for (i = 0; i < cnt; i++) watch(d, ((Window *)data)[i]);
        XFree(data);
    }
}

int main(int argc, char **argv)
{
    Display *d;
    Window root;
    XEvent ev;

    if (argc != 3)
    {
        fprintf(stderr, "usage: %s <wm-class> <desktop-id>\n", argv[0]);
        return 2;
    }
    want_class = argv[1];
    desktop_id = argv[2];
    prctl(PR_SET_PDEATHSIG, SIGTERM); /* go away together with the launcher */

    if (!(d = XOpenDisplay(NULL))) return 0; /* no X display: nothing to do */
    XSetErrorHandler(ignore_errors);
    root = DefaultRootWindow(d);
    a_kde = XInternAtom(d, "_KDE_NET_WM_DESKTOP_FILE", False);
    a_gtk = XInternAtom(d, "_GTK_APPLICATION_ID", False);
    a_utf8 = XInternAtom(d, "UTF8_STRING", False);
    a_client_list = XInternAtom(d, "_NET_CLIENT_LIST", False);
    a_state = XInternAtom(d, "_NET_WM_STATE", False);
    a_skip_taskbar = XInternAtom(d, "_NET_WM_STATE_SKIP_TASKBAR", False);
    a_type = XInternAtom(d, "_NET_WM_WINDOW_TYPE", False);
    a_type_normal = XInternAtom(d, "_NET_WM_WINDOW_TYPE_NORMAL", False);

    XSelectInput(d, root, SubstructureNotifyMask | PropertyChangeMask);
    scan_existing(d, root);

    for (;;)
    {
        XNextEvent(d, &ev);
        if (ev.type == CreateNotify && ev.xcreatewindow.parent == root)
            watch(d, ev.xcreatewindow.window);
        else if (ev.type == PropertyNotify)
        {
            if (ev.xproperty.window == root && ev.xproperty.atom == a_client_list)
                scan_existing(d, root);
            else if (ev.xproperty.atom == XA_WM_CLASS || ev.xproperty.atom == XA_WM_TRANSIENT_FOR
                     || ev.xproperty.atom == a_type)
            {
                if (ev.xproperty.state == PropertyNewValue) watch(d, ev.xproperty.window);
            }
        }
    }
    return 0;
}
