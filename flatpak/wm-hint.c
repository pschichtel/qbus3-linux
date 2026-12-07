/*
 * qbus-wm-hint - tag a Wine app's X11 windows with its desktop file ID so that
 * task bars show the right name and icon.
 *
 * Inside Flatpak, desktops cannot map Wine windows to the app by PID (_NET_WM_PID
 * is a sandbox-local PID), and VB6 apps keep their real icon on a hidden owner
 * window while the visible form is a transient. Setting the desktop file ID
 * explicitly removes the guesswork:
 *   _KDE_NET_WM_DESKTOP_FILE  (KDE Plasma / KWin, X11 and XWayland)
 *   _GTK_APPLICATION_ID       (GNOME Shell and others)
 *
 * Usage: qbus-wm-hint <wm-class> <desktop-id>
 * Watches for new top-level windows whose WM_CLASS class equals <wm-class>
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
static Atom a_kde, a_gtk, a_utf8, a_client_list;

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

/* returns 1 if the window has a WM_CLASS at all (so we can stop watching it) */
static int tag(Display *d, Window w)
{
    XClassHint ch = { NULL, NULL };
    int match;
    if (!XGetClassHint(d, w, &ch)) return 0;
    match = ch.res_class && !strcasecmp(ch.res_class, want_class);
    if (ch.res_name) XFree(ch.res_name);
    if (ch.res_class) XFree(ch.res_class);
    if (match && !has_prop(d, w, a_kde))
    {
        int len = (int)strlen(desktop_id);
        XChangeProperty(d, w, a_kde, a_utf8, 8, PropModeReplace, (const unsigned char *)desktop_id, len);
        XChangeProperty(d, w, a_gtk, a_utf8, 8, PropModeReplace, (const unsigned char *)desktop_id, len);
        XFlush(d);
    }
    return 1;
}

static void watch(Display *d, Window w)
{
    /* WM_CLASS may be set right after creation: also react to property changes */
    XSelectInput(d, w, PropertyChangeMask);
    if (tag(d, w)) XSelectInput(d, w, NoEventMask);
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
            else if (ev.xproperty.atom == XA_WM_CLASS)
                watch(d, ev.xproperty.window);
        }
    }
    return 0;
}
