/*
 * Small X11 client used by tests/run-integration.sh.  It creates, maps,
 * restacks, fades, resizes and destroys windows while litecompmgr runs on
 * the same (disposable) X server.  It deliberately feeds the compositor
 * oversized/ malformed properties.
 */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int x_errors;

static int
on_error(Display *dpy, XErrorEvent *ev) {
  (void)dpy;
  x_errors++;
  fprintf(stderr, "xclient: X error %d request %d\n",
          ev->error_code, ev->request_code);
  return 0;
}

static void
msleep(int ms) {
  struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
  nanosleep(&ts, NULL);
}

static Atom
atom(Display *dpy, const char *name) {
  return XInternAtom(dpy, name, False);
}

static Window
make_win(Display *dpy, Window root, int x, int y, int w, int h,
         const char *name) {
  Window win = XCreateSimpleWindow(dpy, root, x, y, w, h, 0, 0, 0);
  XClassHint ch;
  Atom type_prop, normal;

  XStoreName(dpy, win, name);
  ch.res_name = (char *)"testwin";
  ch.res_class = (char *)"TestWin";
  XSetClassHint(dpy, win, &ch);

  type_prop = atom(dpy, "_NET_WM_WINDOW_TYPE");
  normal = atom(dpy, "_NET_WM_WINDOW_TYPE_NORMAL");
  XChangeProperty(dpy, win, type_prop, XA_ATOM, 32, PropModeReplace,
                  (unsigned char *)&normal, 1);
  return win;
}

static void
set_opacity(Display *dpy, Window win, unsigned long opacity) {
  Atom a = atom(dpy, "_NET_WM_WINDOW_OPACITY");
  XChangeProperty(dpy, win, a, XA_CARDINAL, 32, PropModeReplace,
                  (unsigned char *)&opacity, 1);
}

static void
set_frame_extents(Display *dpy, Window win, unsigned long l, unsigned long r,
                  unsigned long t, unsigned long b) {
  Atom a = atom(dpy, "_NET_FRAME_EXTENTS");
  unsigned long vals[4] = { l, r, t, b };
  XChangeProperty(dpy, win, a, XA_CARDINAL, 32, PropModeReplace,
                  (unsigned char *)vals, 4);
}

static void
set_bad_frame_extents(Display *dpy, Window win) {
  Atom a = atom(dpy, "_NET_FRAME_EXTENTS");
  unsigned long vals[4] = { 0xfffffffful, 0xfffffffful,
                            0xfffffffful, 0xfffffffful };
  XChangeProperty(dpy, win, a, XA_CARDINAL, 32, PropModeReplace,
                  (unsigned char *)vals, 4);
}

/* Create a window under a temporary non-root parent, set its properties,
   then reparent it to the root.  This makes the compositor's add_win() (and
   therefore get_frame_extents()) run *after* the properties exist. */
static void
reparent_window_with_extents(Display *dpy, Window root, int x, int y,
                             int w, int h, int valid) {
  Window parent = XCreateSimpleWindow(dpy, root, -10, -10, 1, 1, 0, 0, 0);
  Window win = make_win(dpy, parent, 0, 0, w, h, "late-frame");
  Atom wm_state = atom(dpy, "WM_STATE");
  unsigned long state = 0;

  XChangeProperty(dpy, win, wm_state, XA_CARDINAL, 32, PropModeReplace,
                  (unsigned char *)&state, 1);

  if (valid)
    set_frame_extents(dpy, win, 10, 10, 30, 10);
  else
    set_bad_frame_extents(dpy, win);

  XReparentWindow(dpy, win, root, x, y);
  XMapWindow(dpy, win);
  XFlush(dpy);
  msleep(200);
  XDestroyWindow(dpy, win);
  XDestroyWindow(dpy, parent);
  XFlush(dpy);
  msleep(100);
}

static void
set_huge_cardinal_property(Display *dpy, Window win, const char *prop,
                           unsigned long count) {
  Atom a = atom(dpy, prop);
  unsigned long *vals = calloc(count, sizeof(*vals));
  unsigned long i;

  if (!vals) return;
  for (i = 0; i < count; i++)
    vals[i] = 0xfffffffful;
  XChangeProperty(dpy, win, a, XA_CARDINAL, 32, PropModeReplace,
                  (unsigned char *)vals, (int)count);
  free(vals);
}

/* An atom list far longer than the compositor's read cap. */
static void
set_huge_atom_property(Display *dpy, Window win, const char *prop,
                       unsigned long count) {
  Atom a = atom(dpy, prop);
  Atom *vals = calloc(count, sizeof(*vals));
  Atom normal = atom(dpy, "_NET_WM_WINDOW_TYPE_NORMAL");
  Atom hidden = atom(dpy, "_NET_WM_STATE_HIDDEN");
  unsigned long i;

  if (!vals) return;
  for (i = 0; i < count; i++)
    vals[i] = (strcmp(prop, "_NET_WM_STATE") == 0) ? hidden : normal;
  XChangeProperty(dpy, win, a, XA_ATOM, 32, PropModeReplace,
                  (unsigned char *)vals, (int)count);
  free(vals);
}

int
main(void) {
  Display *dpy = XOpenDisplay(NULL);
  Window root;
  Window wins[4];
  Window early;
  int i;

  if (!dpy) {
    fprintf(stderr, "xclient: cannot open display\n");
    return 1;
  }
  XSetErrorHandler(on_error);
  root = DefaultRootWindow(dpy);

  /* 1. A fully transparent window is destroyed while it still has a named
     pixmap: this used to invoke the destroy callback twice (use-after-free). */
  early = make_win(dpy, root, 20, 20, 300, 200, "early-destroy");
  set_opacity(dpy, early, 0);
  XMapWindow(dpy, early);
  XFlush(dpy);
  msleep(200);
  XDestroyWindow(dpy, early);
  XFlush(dpy);
  msleep(120);

  /* 2. Three overlapping windows: fade-in, move, resize, restack. */
  for (i = 0; i < 3; i++) {
    wins[i] = make_win(dpy, root, 40 + i * 90, 60 + i * 70,
                       420, 300, "main-window");
    XMapWindow(dpy, wins[i]);
  }
  XFlush(dpy);
  msleep(150);

  set_opacity(dpy, wins[0], 0x80000000ul);
  XFlush(dpy);
  msleep(120);

  XMoveResizeWindow(dpy, wins[1], 120, 100, 500, 340);
  XFlush(dpy);
  msleep(80);

  XRaiseWindow(dpy, wins[0]);
  XFlush(dpy);
  msleep(80);
  XLowerWindow(dpy, wins[0]);
  XFlush(dpy);
  msleep(80);

  {
    XWindowChanges wc;
    wc.sibling = wins[2];
    wc.stack_mode = Below;
    XConfigureWindow(dpy, wins[1], CWSibling | CWStackMode, &wc);
    XFlush(dpy);
    msleep(120);
  }

  /* 3. Frame opacity with valid extents, then malformed extents. */
  /* Valid and malformed extents read by add_win() (via reparent). */
  reparent_window_with_extents(dpy, root, 760, 420, 260, 180, 1);
  reparent_window_with_extents(dpy, root, 700, 60, 260, 180, 0);

  /* Property-change path: oversized atom lists. */
  set_bad_frame_extents(dpy, wins[2]);
  XFlush(dpy);
  msleep(80);

  set_huge_atom_property(dpy, wins[0], "_NET_WM_STATE", 20000);
  XFlush(dpy);
  msleep(120);

  set_huge_atom_property(dpy, wins[1], "_NET_WM_WINDOW_TYPE", 20000);
  XFlush(dpy);
  msleep(120);

  /* 4. Unmap/remap and rapid opacity changes while fades are active. */
  XUnmapWindow(dpy, wins[2]);
  XFlush(dpy);
  msleep(120);
  XMapWindow(dpy, wins[2]);
  XFlush(dpy);
  msleep(120);

  set_opacity(dpy, wins[1], 0x40000000ul);
  XFlush(dpy);
  msleep(60);
  set_opacity(dpy, wins[1], 0xfffffffful);
  XFlush(dpy);
  msleep(80);

  /* 5. Rapid create/map/destroy (fade state machine under churn). */
  for (i = 0; i < 8; i++) {
    Window tmp = make_win(dpy, root, 600 + i * 10, 400, 160, 120, "churn");
    set_opacity(dpy, tmp, (i & 1) ? 0 : 0xfffffffful);
    XMapWindow(dpy, tmp);
    XFlush(dpy);
    msleep(35);
    XDestroyWindow(dpy, tmp);
    XFlush(dpy);
  }
  msleep(200);

  for (i = 0; i < 3; i++)
    XDestroyWindow(dpy, wins[i]);
  XFlush(dpy);
  msleep(200);

  XCloseDisplay(dpy);
  if (x_errors) {
    fprintf(stderr, "xclient: %d X errors\n", x_errors);
    return 2;
  }
  printf("xclient: done\n");
  return 0;
}
