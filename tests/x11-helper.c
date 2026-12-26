/* Minimal X11 property helper for tests: set/clear the root's _NET_ACTIVE_WINDOW with the
   proper WINDOW type (xprop can only create CARDINAL/ATOM/etc. properties). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>

int main(int argc, char **argv) {
    if (argc < 2 || (strcmp(argv[1], "clear-active") && (strcmp(argv[1], "set-active") || argc != 3))) {
        fprintf(stderr, "use: x11-helper set-active <window-id> | clear-active\n");
        return 1;
    }
    Display *d = XOpenDisplay(NULL);
    if (!d) { fprintf(stderr, "x11-helper: cannot open display %s\n", XDisplayName(NULL)); return 1; }
    Atom a = XInternAtom(d, "_NET_ACTIVE_WINDOW", False);
    Window root = DefaultRootWindow(d);
    if (!strcmp(argv[1], "set-active")) {
        Window w = (Window)strtoul(argv[2], NULL, 0);
        XChangeProperty(d, root, a, XA_WINDOW, 32, PropModeReplace, (unsigned char *)&w, 1);
    } else {
        XDeleteProperty(d, root, a);
    }
    XSync(d, False);
    XCloseDisplay(d);
    return 0;
}
