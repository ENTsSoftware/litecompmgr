/*
 * litecompmgr - a lightweight compositor for X11
 *
 * based on fastcompmgr 0.6.1 by Tycho Kirchner, which is based on
 * xcompmgr - copyright (c) 2003, keith packard
 *                             2008, Dana Jansens
 *          compton              2011, Christopher Jeffrey
 *
 * copyright (c) 2023, Tycho Kirchner
 * copyright (c) 2026, 清遥Singal
 * See LICENSE for more information.
 *
 */

#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <errno.h>
#include <strings.h>
#include <math.h>
#include <sys/poll.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <getopt.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xrender.h>
#include <X11/Xlib-xcb.h>
#include <xcb/xcb.h>
#include <xcb/present.h>

#include "cm-global.h"
#include "cm-event.h"
#include "cm-root.h"
#include "cm-util.h"
#include "cm-window.h"
#include "comp_rect.h"


typedef struct _ignore {
  struct _ignore *next;
  unsigned long sequence;
} ignore;


typedef struct _conv {
  int size;
  double *data;
} conv;

typedef struct _fade {
  struct _fade *next;
  win *w;
  double cur;
  double finish;
  double step;
  void (*callback) (Display *dpy, win *w);
  Display *dpy;
} fade;

fade *fades;
Display *dpy;
static void add_damage(Display *dpy, XserverRegion damage);
Picture black_picture;
static Picture shadow_tint_picture;
Picture root_tile;
static Pixmap root_pixmap = None;
static xcb_connection_t *present_conn;
static Bool present_available;
/* One alpha picture for all windows with a translucent frame: the frame
   opacity is global, so per-window pixmaps only duplicated the same mask. */
Picture frame_alpha_picture;

/* Shared shadows: identical (size, type, opacity) shadows are reused by
   several windows instead of rasterizing and uploading the same A8 image
   again.  Pictures are reference counted; an entry is only evicted when it
   is no longer used by any window. */
static Picture shadow_picture(Display *dpy, double opacity, shadowtype shadow_type,
                              int width, int height, int *wp, int *hp);
static void shadow_picture_release(Display *dpy, Picture picture);

/* Shared 1x1 opacity masks, keyed by the 16-bit alpha value.  Windows hold a
   reference to the cached Picture instead of owning a private pixmap. */
static void alpha_picture_release(Display *dpy, Picture picture);
static void flush_pending_damage(Display *dpy, XserverRegion region);

XserverRegion all_damage;
XserverRegion g_xregion_tmp;
XserverRegion g_saved_damage;
#define MAX_FADE_DAMAGE_RECTS 256
static XserverRegion g_fade_damage;
static XRectangle g_fade_rects[MAX_FADE_DAMAGE_RECTS];
static int g_nfade_rects;
static Bool g_fade_batching;
/* Background region for the root prepaint: the damage area minus the inner
   rectangles of opaque solid windows.  Keeping the window borders in this
   region gives the anti-aliased rounded-corner mask something to blend with
   without filling the whole screen twice. */
XserverRegion g_bg_region;
XserverRegion g_bg_tmp;
Bool all_damage_is_dirty;
Bool clip_changed;
#if HAS_NAME_WINDOW_PIXMAP
Bool has_name_pixmap;
#endif
int xfixes_event, xfixes_error;
int damage_event, damage_error;
int composite_event, composite_error;
int render_event, render_error;
Bool synchronize;
int composite_opcode;
static Bool g_paint_ignore_region_is_dirty = True;

/* Damage rectangles collected from XDamageNotify events, translated to root
   coordinates.  They replace the synchronous XFixesFetchRegion() call in the
   paint path; a non-damage source (configure, map, property, ...) clears the
   valid flag so the region is not used when it would be incomplete. */
#define MAX_DAMAGE_RECTS 64
static XRectangle g_damage_rects[MAX_DAMAGE_RECTS];
static int g_ndamage_rects;
static Bool g_damage_rects_valid;
/* A non-damage source (or rectangle overflow) makes the cache incomplete
   for the current frame; filtering must stay off until the next paint. */
static Bool g_damage_rects_disabled;

/* Interned root background atoms, so PropertyNotify does not call
   XInternAtom() for every event. */
static Atom root_bg_atoms[3];

/* During the initial add_win() loop the children are passed in stacking
   order, so each new window belongs directly after the previous one.
   Tracking that tail avoids the O(n^2) list scan at startup. */
static Bool g_startup_building;
static win *g_startup_tail;

Atom win_type[NUM_WINTYPES];
double win_type_opacity[NUM_WINTYPES];
Bool win_type_shadow[NUM_WINTYPES];
Bool win_type_fade[NUM_WINTYPES];


#define OPAQUE 0xffffffff
#define LITECOMPMGR_VERSION "0.8.0"

conv *gaussian_map;

#define WINDOW_SOLID 0
#define WINDOW_TRANS 1
#define WINDOW_ARGB 2

#ifndef DEBUG_REPAINT
#define DEBUG_REPAINT 0
#endif
#ifndef DEBUG_EVENTS
#define DEBUG_EVENTS 0
#endif
#ifndef MONITOR_REPAINT
#define MONITOR_REPAINT 0
#endif

static void
determine_mode(Display *dpy, win *w);
static bool
is_gtk_frame_extent(Display *dpy, Window w);

#if CAN_DO_USABLE
static double
get_opacity_percent(Display *dpy, win *w);
#endif
static unsigned int
win_suggest_opacity(win *w, bool *is_userdefined);
static void
do_configure_win(Display *dpy, win* w);
static void
set_paint_ignore_region_dirty(void);
static void
damage_rects_invalidate(void);

static XserverRegion
win_extents(Display *dpy, win *w);

static void
update_fade_snapshot(Display *dpy, win *w, XRectangle *damage);

int shadow_radius = 12;
int shadow_offset_x = -15;
int shadow_offset_y = -15;
double shadow_opacity = .75;
static double shadow_red = 0.0;
static double shadow_green = 0.0;
static double shadow_blue = 0.0;

double fade_in_step = 0.08;
double fade_out_step = 0.08;
int fade_delta = 32;
long long fade_time = 0;

/* WM_CLASS names excluded from all effects (fades, rounded corners,
   shadows).  The window contents are still composited normally. */
static char **exclude_classes;
static int n_exclude_classes;

static void
add_exclude_class(const char *name) {
  char *copy = strdup(name);
  char **n;

  if (!copy) {
    fprintf(stderr, "litecompmgr: out of memory while adding --exclude-class\n");
    exit(1);
  }

  n = realloc(exclude_classes,
      (n_exclude_classes + 1) * sizeof(*n));
  if (!n) {
    fprintf(stderr, "litecompmgr: out of memory while adding --exclude-class\n");
    free(copy);
    exit(1);
  }

  exclude_classes = n;
  exclude_classes[n_exclude_classes++] = copy;
}

static Bool
win_is_excluded(Display *dpy, Window id) {
  XClassHint ch;
  Bool hit = False;
  int i;

  if (n_exclude_classes == 0) return False;
  /* The window may already be gone by the time we ask for WM_CLASS. */
  set_ignore(dpy, NextRequest(dpy));
  if (!XGetClassHint(dpy, id, &ch)) return False;
  for (i = 0; i < n_exclude_classes; i++) {
    if ((ch.res_name && strcasecmp(ch.res_name, exclude_classes[i]) == 0)
        || (ch.res_class && strcasecmp(ch.res_class, exclude_classes[i]) == 0)) {
      hit = True;
      break;
    }
  }
  if (ch.res_name) XFree(ch.res_name);
  if (ch.res_class) XFree(ch.res_class);
  return hit;
}
Bool fade_trans = False;

double inactive_opacity = 0;
double frame_opacity = 0;

int corner_radius = 8;
#define MAX_CORNER_RADIUS 64

/* Upper bound for -r.  Larger radii overflow the gaussian map size
   calculation and allocate unreasonably large shadow caches. */
#define MAX_SHADOW_RADIUS 128

/* Minimum interval between fade-snapshot refreshes.  High-frequency damage
   (scrolling, animations) would otherwise re-scale the whole window on
   every damage event.  Capped at one frame of content, so the snapshot is
   at most one frame behind when a fade-out starts. */
#define SNAPSHOT_MIN_INTERVAL_MS 16

/* Minimum interval between damage-driven paints.  High-frequency damage
   streams (scrolling, video) otherwise repaint on every event batch; one
   frame of merging bounds the added latency. */
#define PAINT_MIN_INTERVAL_MS 16
/* Configure-driven paints are cheap to coalesce; 8ms still feels live. */
#define CONFIGURE_MIN_INTERVAL_MS 8

#define INACTIVE_OPACITY \
(unsigned long)((double)inactive_opacity * OPAQUE)

#define IS_NORMAL_WIN(w) \
((w) && ((w)->window_type == WINTYPE_NORMAL \
         || (w)->window_type == WINTYPE_UTILITY))

#define HAS_FRAME_OPACITY(w) (frame_opacity && (w)->top_width)

/* For shadow precomputation */
int Gsize = -1;
unsigned char *shadow_corner = NULL;
unsigned char *shadow_top = NULL;


fade *
find_fade(win *w) {
  fade *f;

  for (f = fades; f; f = f->next) {
    if (f->w == w) return f;
  }

  return 0;
}

void
dequeue_fade(Display *dpy, fade *f) {
  fade **prev;

  for (prev = &fades; *prev; prev = &(*prev)->next) {
    if (*prev == f) {
      *prev = f->next;
      if (f->callback) {
        (*f->callback)(dpy, f->w);
      }
      free(f);
      break;
    }
  }
}

void
cleanup_fade(Display *dpy, win *w) {
  fade *f = find_fade (w);
  if (f) {
    dequeue_fade(dpy, f);
  }
}

void
enqueue_fade(Display *dpy, fade *f) {
  if (!fades || fade_time < get_time_in_milliseconds()) {
    fade_time = get_time_in_milliseconds() + fade_delta;
  }
  f->next = fades;
  fades = f;
}

static void
set_fade(Display *dpy, win *w, double start,
         double finish, double step,
         void(*callback) (Display *dpy, win *w),
         Bool exec_callback, Bool override) {
  fade *f;

  f = find_fade(w);
  if (!f) {
    f = malloc(sizeof(fade));
    if (!f) return;
    f->next = 0;
    f->w = w;
    f->cur = start;
    enqueue_fade(dpy, f);
  } else if (!override) {
    return;
  } else {
    if (exec_callback && f->callback) {
      (*f->callback)(dpy, f->w);
    }
  }

  if (finish < 0) finish = 0;
  if (finish > 1) finish = 1;
  f->finish = finish;

  if (f->cur < finish) {
    f->step = step;
  } else if (f->cur > finish) {
    f->step = -step;
  } else {
    /* Already at the target: complete immediately instead of spinning with
       an uninitialized step.  dequeue_fade() invokes the callback exactly
       once; it may free the window, so nothing may touch w afterwards. */
    f->callback = callback;
    w->opacity = finish * OPAQUE;
    determine_mode(dpy, w);
    dequeue_fade(dpy, f);
    return;
  }

  f->callback = callback;
  w->opacity = f->cur * OPAQUE;

  {
    int old_mode = w->mode;
    determine_mode(dpy, w);
    if (w->mode != old_mode) w->extents_dirty = True;
    /* The shadow of an opaque window does not depend on its opacity.
       Only rebuild it when the mode (and thus the shadow opacity scale)
       may have changed. */
    if (w->shadow && (w->mode != WINDOW_SOLID || old_mode != WINDOW_SOLID)) {
      shadow_picture_release(dpy, w->shadow);
      w->shadow = None;
      w->extents_dirty = True;
      win_extents(dpy, w);
    }
  }

  /* fading windows need to be drawn, mark
     them as damaged.  when a window maps,
     if it tries to fade in but it already
     at the right opacity (map/unmap/map fast)
     then it will never get drawn without this
     until it repaints */
  w->damaged = 1;
}

long long
fade_timeout(void) {
  long long now;
  long long delta;

  if (!fades) return -1;

  now = get_time_in_milliseconds();
  delta = fade_time - now;

  if (delta < 0) delta = 0;
/* printf("timeout %d\n", delta); */

  return delta;
}

static void
fade_window_rect(win *w, XRectangle *r) {
  int x = w->a.x, y = w->a.y;
  int x2 = x + w->a.width + 2 * w->a.border_width;
  int y2 = y + w->a.height + 2 * w->a.border_width;

  if (w->shadow) {
    int sx = w->a.x + w->shadow_dx;
    int sy = w->a.y + w->shadow_dy;
    if (sx < x) x = sx;
    if (sy < y) y = sy;
    if (sx + w->shadow_width > x2) x2 = sx + w->shadow_width;
    if (sy + w->shadow_height > y2) y2 = sy + w->shadow_height;
  }
  r->x = x;
  r->y = y;
  r->width = x2 - x;
  r->height = y2 - y;
}

void
run_fades(Display *dpy) {
  long long now = get_time_in_milliseconds();
  fade *next = fades;
  int steps;
  Bool need_dequeue;
  Bool old_batching = g_fade_batching;


  if (fade_time - now > 0) return;
  g_fade_batching = True;
  g_nfade_rects = 0;
  {
    long long steps_ll = 1 + (now - fade_time) / fade_delta;
    /* A suspend/resume or a long stall must not overflow the step count. */
    if (steps_ll > 1000) steps_ll = 1000;
    steps = (int)steps_ll;
  }

  while (next) {
    fade *f = next;
    win *w = f->w;
    next = f->next;

    f->cur += f->step * steps;
    if (f->cur >= 1) {
      f->cur = 1;
    } else if (f->cur < 0) {
      f->cur = 0;
    }


    w->opacity = f->cur * OPAQUE;
    need_dequeue = False;
    if (f->step > 0) {
      if (f->cur >= f->finish) {
        w->opacity = f->finish * OPAQUE;
        need_dequeue = True;
      }
    } else {
      if (f->cur <= f->finish) {
        w->opacity = f->finish * OPAQUE;
        need_dequeue = True;
      }
    }

    {
      int old_mode = w->mode;
      determine_mode(dpy, w);
      if (w->mode != old_mode) w->extents_dirty = True;

      /* The shadow of an opaque window does not depend on w->opacity, so
         rebuilding it on every fade step only re-uploads an identical
         pixmap.  Rebuild when the mode (and therefore the shadow's opacity
         scaling) may have changed. */
      if (w->shadow && (w->mode != WINDOW_SOLID || old_mode != WINDOW_SOLID)) {
        shadow_picture_release(dpy, w->shadow);
        w->shadow = None;
        w->extents_dirty = True;
        win_extents(dpy, w);
      }
    }

    if (g_nfade_rects < MAX_FADE_DAMAGE_RECTS) {
      fade_window_rect(w, &g_fade_rects[g_nfade_rects++]);
    } else if (w->extents) {
      add_damage(dpy, w->extents);
    }

    /* The opacity changed, so this window must be painted even if it is
       unmapped and has no client damage: callbacks and paint both rely on
       w->damaged to know that it is still part of the fade. */
    w->damaged = 1;
    /* Must do this last as it might
       destroy f->w in callbacks */
    if (need_dequeue) dequeue_fade(dpy, f);
  }

  fade_time = now + fade_delta;
  g_fade_batching = old_batching;
  if (g_nfade_rects > 0) {
    XFixesSetRegion(dpy, g_fade_damage, g_fade_rects, g_nfade_rects);
    add_damage(dpy, g_fade_damage);
    g_nfade_rects = 0;
  }
}

static double
gaussian(double r, double x, double y) {
  return ((1 / (sqrt(2 * M_PI * r))) *
      exp((- (x * x + y * y)) / (2 * r * r)));
}


static conv *
make_gaussian_map(Display *dpy, double r) {
  conv *c;
  int size = ((int) ceil((r * 3)) + 1) & ~1;
  int center = size / 2;
  int x, y;
  double t;
  double g;

  c = malloc(sizeof(conv) + size * size * sizeof(double));
  if (!c) return NULL;
  c->size = size;
  c->data = (double *) (c + 1);
  t = 0.0;

  for (y = 0; y < size; y++) {
    for (x = 0; x < size; x++) {
      g = gaussian(r, (double) (x - center), (double) (y - center));
      t += g;
      c->data[y * size + x] = g;
    }
  }

/*  printf("gaussian total %f\n", t); */

  for (y = 0; y < size; y++) {
    for (x = 0; x < size; x++) {
      c->data[y * size + x] /= t;
    }
  }

  return c;
}

/*
 * A picture will help
 *
 *      -center   0                width  width+center
 *  -center +-----+-------------------+-----+
 *          |     |                   |     |
 *          |     |                   |     |
 *        0 +-----+-------------------+-----+
 *          |     |                   |     |
 *          |     |                   |     |
 *          |     |                   |     |
 *   height +-----+-------------------+-----+
 *          |     |                   |     |
 * height+  |     |                   |     |
 *  center  +-----+-------------------+-----+
 */

static unsigned char
sum_gaussian(conv *map, double opacity,
             int x, int y, int width, int height) {
  int fx, fy;
  double *g_data;
  double *g_line = map->data;
  int g_size = map->size;
  int center = g_size / 2;
  int fx_start, fx_end;
  int fy_start, fy_end;
  double v;

  /*
   * Compute set of filter values which are "in range",
   * that's the set with:
   *    0 <= x + (fx-center) && x + (fx-center) < width &&
   *  0 <= y + (fy-center) && y + (fy-center) < height
   *
   *  0 <= x + (fx - center)    x + fx - center < width
   *  center - x <= fx    fx < width + center - x
   */

  fx_start = center - x;
  if (fx_start < 0) fx_start = 0;
  fx_end = width + center - x;
  if (fx_end > g_size) fx_end = g_size;

  fy_start = center - y;
  if (fy_start < 0) fy_start = 0;
  fy_end = height + center - y;
  if (fy_end > g_size) fy_end = g_size;

  g_line = g_line + fy_start * g_size + fx_start;

  v = 0;

  for (fy = fy_start; fy < fy_end; fy++) {
    g_data = g_line;
    g_line += g_size;

    for (fx = fx_start; fx < fx_end; fx++) {
      v += *g_data++;
    }
  }

  if (v > 1) v = 1;

  return ((unsigned char) (v * opacity * 255.0));
}

/* precompute shadow corners and sides
   to save time for large windows */
static void
presum_gaussian(conv *map) {
  int center = map->size/2;
  int opacity, x, y;

  Gsize = map->size;

  if (shadow_corner) free((void *)shadow_corner);
  if (shadow_top) free((void *)shadow_top);

  shadow_corner = (unsigned char *)(malloc((Gsize + 1) * (Gsize + 1) * 26));
  shadow_top = (unsigned char *)(malloc((Gsize + 1) * 26));
  if (!shadow_corner || !shadow_top) {
    fprintf(stderr, "Cannot allocate shadow lookup tables\n");
    exit(1);
  }

  for (x = 0; x <= Gsize; x++) {
    shadow_top[25 * (Gsize + 1) + x] =
      sum_gaussian(map, 1, x - center, center, Gsize * 2, Gsize * 2);

    for (opacity = 0; opacity < 25; opacity++) {
      shadow_top[opacity * (Gsize + 1) + x] =
        shadow_top[25 * (Gsize + 1) + x] * opacity / 25;
    }

    for (y = 0; y <= x; y++) {
      shadow_corner[25 * (Gsize + 1) * (Gsize + 1) + y * (Gsize + 1) + x]
        = sum_gaussian(map, 1, x - center, y - center, Gsize * 2, Gsize * 2);
      shadow_corner[25 * (Gsize + 1) * (Gsize + 1) + x * (Gsize + 1) + y]
        = shadow_corner[25 * (Gsize + 1) * (Gsize + 1) + y * (Gsize + 1) + x];

      for (opacity = 0; opacity < 25; opacity++) {
        shadow_corner[opacity * (Gsize + 1) * (Gsize + 1)
                      + y * (Gsize + 1) + x]
          = shadow_corner[opacity * (Gsize + 1) * (Gsize + 1)
                          + x * (Gsize + 1) + y]
          = shadow_corner[25 * (Gsize + 1) * (Gsize + 1)
                          + y * (Gsize + 1) + x] * opacity / 25;
      }
    }
  }
}

/// Make that part of the shadow transparent that is immediately below its window
static void make_transparent_shadowcenter(int width, int height, int swidth, int sheight,
                                          unsigned char *data){
  int ylimit;
  int x, y;
  int x_diff;

  if(shadow_offset_x < 0){
    x = -shadow_offset_x;
    if(swidth - x < width){
      x_diff = swidth-x;
    } else {
      x_diff = width;
    }
  } else {
    x = 0;
    x_diff = width - shadow_offset_x;
  }

  if(shadow_offset_y < 0){
    y = -shadow_offset_y;
    if(sheight - y < height){
      ylimit = sheight;
    } else {
      ylimit = height + y;
    }
  } else {
    y = 0;
    ylimit = height - shadow_offset_y;
  }

  if(likely(x_diff > 0)){
    assert(y >=0);
    assert(ylimit <= sheight);
    assert(x >=0 && x < swidth);
    assert(x+x_diff <= swidth);
    for(; y < ylimit ; y++){
      memset(&data[(size_t)y * swidth + x], 0, x_diff);
    }
  }
}

static XImage *
make_shadow(Display *dpy, double opacity,
            int width, int height, shadowtype shadow_type) {
  XImage *ximage;
  unsigned char *data;
  int gsize = gaussian_map->size;
  int ylimit, xlimit;
  int swidth = width + gsize;
  int sheight = height + gsize;
  int center = gsize / 2;
  int x, y;
  unsigned char d;
  int x_diff;
  int opacity_int = (int)(opacity * 25);

  data = malloc((size_t)swidth * (size_t)sheight);
  if (!data) return 0;

  ximage = XCreateImage(
    dpy, DefaultVisual(dpy, DefaultScreen(dpy)), 8,
    ZPixmap, 0, (char *) data, swidth, sheight, 8,
    swidth * sizeof(unsigned char));

  if (!ximage) {
    free(data);
    return 0;
  }

  /*
   * Build the gaussian in sections
   */

  /*
   * center (fill the complete data array)
   */

  if (Gsize > 0) {
    d = shadow_top[opacity_int * (Gsize + 1) + Gsize];
  } else {
    d = sum_gaussian(gaussian_map,
      opacity, center, center, width, height);
  }

  memset(data, d, sheight * swidth);

  /*
   * corners
   */

  ylimit = gsize;
  if (ylimit > sheight / 2) ylimit = (sheight + 1) / 2;

  xlimit = gsize;
  if (xlimit > swidth / 2) xlimit = (swidth + 1) / 2;

  for (y = 0; y < ylimit; y++)
    for (x = 0; x < xlimit; x++) {
      if (xlimit == Gsize && ylimit == Gsize) {
        d = shadow_corner[opacity_int * (Gsize + 1) * (Gsize + 1)
                          + y * (Gsize + 1) + x];
      } else {
        d = sum_gaussian(gaussian_map,
          opacity, x - center, y - center, width, height);
      }
      data[y * swidth + x] = d;
      data[(sheight - y - 1) * swidth + x] = d;
      data[(sheight - y - 1) * swidth + (swidth - x - 1)] = d;
      data[y * swidth + (swidth - x - 1)] = d;
    }

  /*
   * top/bottom
   */

  x_diff = swidth - (gsize * 2);
  if (x_diff > 0 && ylimit > 0) {
    for (y = 0; y < ylimit; y++) {
      if (ylimit == Gsize) {
        d = shadow_top[opacity_int * (Gsize + 1) + y];
      } else {
        d = sum_gaussian(gaussian_map,
          opacity, center, y - center, width, height);
      }
      memset(&data[y * swidth + gsize], d, x_diff);
      memset(&data[(sheight - y - 1) * swidth + gsize], d, x_diff);
    }
  }

  /*
   * sides
   */

  for (x = 0; x < xlimit; x++) {
    if (xlimit == Gsize) {
      d = shadow_top[opacity_int * (Gsize + 1) + x];
    } else {
      d = sum_gaussian(gaussian_map,
        opacity, x - center, center, width, height);
    }
    for (y = gsize; y < sheight - gsize; y++) {
      data[y * swidth + x] = d;
      data[y * swidth + (swidth - x - 1)] = d;
    }
  }

  switch (shadow_type) {
  case SHADOW_UNKNOWN:
  case SHADOW_NO: assert(false);
  case SHADOW_FULL: break;
  case SHADOW_NOCENTER:
    make_transparent_shadowcenter(width, height, swidth, sheight, data);
  }
  return ximage;
}

static Picture
shadow_picture_create(Display *dpy, double opacity, shadowtype shadow_type,
                      int width, int height, int *wp, int *hp) {
  XImage *shadowImage;
  Pixmap shadowPixmap;
  Picture shadow_picture;
  GC gc;

  shadowImage = make_shadow(dpy, opacity, width, height, shadow_type);
  if (!shadowImage) return None;

  shadowPixmap = XCreatePixmap(dpy, root,
    shadowImage->width, shadowImage->height, 8);

  if (!shadowPixmap) {
    XDestroyImage(shadowImage);
    return None;
  }

  shadow_picture = XRenderCreatePicture(dpy, shadowPixmap,
    XRenderFindStandardFormat(dpy, PictStandardA8), 0, 0);
  if (!shadow_picture) {
    XDestroyImage(shadowImage);
    XFreePixmap(dpy, shadowPixmap);
    return None;
  }

  gc = XCreateGC(dpy, shadowPixmap, 0, 0);
  if (!gc) {
    XDestroyImage(shadowImage);
    XFreePixmap(dpy, shadowPixmap);
    XRenderFreePicture(dpy, shadow_picture);
    return None;
  }

  XPutImage(
    dpy, shadowPixmap, gc, shadowImage, 0, 0, 0, 0,
    shadowImage->width, shadowImage->height);

  *wp = shadowImage->width;
  *hp = shadowImage->height;
  XFreeGC(dpy, gc);
  XDestroyImage(shadowImage);
  XFreePixmap(dpy, shadowPixmap);

  return shadow_picture;
}

/* ---- shared shadow cache -------------------------------------------- */

#define SHADOW_CACHE_MAX 16

typedef struct {
  Picture picture;
  int out_w, out_h;
  int width, height;
  shadowtype type;
  int opacity_q;             /* opacity quantized to 0..255 */
  unsigned refs;
  unsigned long stamp;
} shadow_cache_entry;

static shadow_cache_entry shadow_cache[SHADOW_CACHE_MAX];
static int shadow_cache_count;
static unsigned long shadow_cache_tick;

static Picture
shadow_picture(Display *dpy, double opacity, shadowtype shadow_type,
               int width, int height, int *wp, int *hp) {
  int opacity_q;
  int i;
  int free_slot = -1;
  unsigned long oldest = ~0UL;
  Picture picture;

  opacity_q = (int)(opacity * 255.0 + 0.5);
  if (opacity_q < 0) opacity_q = 0;
  if (opacity_q > 255) opacity_q = 255;

  for (i = 0; i < shadow_cache_count; i++) {
    shadow_cache_entry *e = &shadow_cache[i];
    if (e->picture && e->width == width && e->height == height
        && e->type == shadow_type && e->opacity_q == opacity_q) {
      e->refs++;
      e->stamp = ++shadow_cache_tick;
      *wp = e->out_w;
      *hp = e->out_h;
      return e->picture;
    }
  }

  /* Find an unused entry to replace; reuse an empty slot first. */
  for (i = 0; i < SHADOW_CACHE_MAX; i++) {
    if (shadow_cache[i].picture == None) {
      free_slot = i;
      break;
    }
    if (shadow_cache[i].refs == 0 && shadow_cache[i].stamp < oldest) {
      oldest = shadow_cache[i].stamp;
      free_slot = i;
    }
  }

  picture = shadow_picture_create(dpy, (double)opacity_q / 255.0,
                                  shadow_type, width, height, wp, hp);
  if (!picture) return None;

  if (free_slot >= 0) {
    if (shadow_cache[free_slot].picture) {
      XRenderFreePicture(dpy, shadow_cache[free_slot].picture);
    } else {
      shadow_cache_count++;
    }
    shadow_cache[free_slot].picture = picture;
    shadow_cache[free_slot].out_w = *wp;
    shadow_cache[free_slot].out_h = *hp;
    shadow_cache[free_slot].width = width;
    shadow_cache[free_slot].height = height;
    shadow_cache[free_slot].type = shadow_type;
    shadow_cache[free_slot].opacity_q = opacity_q;
    shadow_cache[free_slot].refs = 1;
    shadow_cache[free_slot].stamp = ++shadow_cache_tick;
  }
  /* If every slot is still referenced, use an uncached picture.  It is
     freed by shadow_picture_release() when its last user drops it. */

  return picture;
}

static void
shadow_picture_release(Display *dpy, Picture picture) {
  int i;
  if (!picture) return;
  for (i = 0; i < shadow_cache_count; i++) {
    if (shadow_cache[i].picture == picture) {
      if (shadow_cache[i].refs > 0) shadow_cache[i].refs--;
      return;
    }
  }
  XRenderFreePicture(dpy, picture);
}

Picture
solid_picture(Display *dpy, Bool argb, double a,
              double r, double g, double b) {
  Pixmap pixmap;
  Picture picture;
  XRenderPictureAttributes pa;
  XRenderColor c;

  pixmap = XCreatePixmap(dpy, root, 1, 1, argb ? 32 : 8);

  if (!pixmap) return None;

  pa.repeat = True;
  picture = XRenderCreatePicture(dpy, pixmap,
    XRenderFindStandardFormat(dpy, argb
      ? PictStandardARGB32 : PictStandardA8),
    CPRepeat,
    &pa);

  if (!picture) {
    XFreePixmap(dpy, pixmap);
    return None;
  }

  c.alpha = a * 0xffff;
  c.red = r * 0xffff;
  c.green = g * 0xffff;
  c.blue = b * 0xffff;

  XRenderFillRectangle(dpy, PictOpSrc, picture, &c, 0, 0, 1, 1);
  XFreePixmap(dpy, pixmap);

  return picture;
}


static void
paint_root(Display *dpy) {
  if (!root_tile) {
    root_tile = root_create_tile();
  }

  /* Without a root tile there is no wallpaper to sample.  Fill black
     instead of compositing with a None source (an X Render BadPicture
     error) so the rest of the frame is still usable. */
  if (!root_tile) {
    XRenderColor black = { 0, 0, 0, 0xffff };
    XRenderFillRectangle(dpy, PictOpSrc, root_buffer, &black,
                         0, 0, root_width, root_height);
    return;
  }

  XRenderComposite(
    dpy, PictOpSrc, root_tile, None,
    root_buffer, 0, 0, 0, 0, 0, 0,
    root_width, root_height);
}

static shadowtype shadow_find_type(win *w){
  if (w->excluded) return SHADOW_NO;
  if(unlikely(!w->window_type) ||
     ! win_type_shadow[w->window_type] ||
     is_gtk_frame_extent(dpy, w->id)){
    return SHADOW_NO;
  }
  if (w->mode == WINDOW_SOLID && ! w->a.override_redirect) {
    return SHADOW_FULL;
  }
  if (w->mode != WINDOW_SOLID && w->a.override_redirect) {
    // GTK4 may may render popups and menus using non-solid override_redirect windows.
    // Avoid Double-shadow and only draw shadows in case of WINTYPE_NOTIFY. Alternatively,
    // or additionally, we could use _NET_WM_OPAQUE_REGION, s. also
    // https://gitlab.gnome.org/GNOME/gtk/-/issues/3879
    switch(w->window_type){
    case WINTYPE_NOTIFY: return SHADOW_FULL;
    default: return SHADOW_NO;
    }
  }

  // A non-solid (e.g. ARGB) XOR override_redirect window. Render a shadow for those only
  // at the borders but not directly below the window. Examples include:
  // * transparent terminals (ARGB): a center-shadow would make the font less readable
  // * zoom's screen-share (override_redirect): a center-shadow darkens the whole desktop.
  //   Note: currently, we do not track whether a window makes use of the XShape extension.
  //         zoom does, so in the future we may use that instead.
  return SHADOW_NOCENTER;

}

static bool shadow_should_render(shadowtype t){
  switch (t) {
  case SHADOW_UNKNOWN: return false;
  case SHADOW_FULL: return true;
  case SHADOW_NOCENTER: return true;
  case SHADOW_NO: return false;
  }
  assert(false);
  return false;
}

static void
win_outer_rect(win *w, int *x, int *y, int *wd, int *ht) {
  if (x) *x = w->a.x;
  if (y) *y = w->a.y;
  if (wd) *wd = w->a.width + w->a.border_width * 2;
  if (ht) *ht = w->a.height + w->a.border_width * 2;
}

static XserverRegion
win_extents(Display *dpy, win *w) {
  XRectangle r;
  int x, y, wd, ht;

  win_outer_rect(w, &x, &y, &wd, &ht);
  r.x = x;
  r.y = y;
  r.width = wd;
  r.height = ht;

  if(unlikely(w->shadow_type == SHADOW_UNKNOWN)){
    w->shadow_type = shadow_find_type(w);
  }

  if (shadow_should_render(w->shadow_type)) {
    XRectangle sr;

    w->shadow_dx = shadow_offset_x;
    w->shadow_dy = shadow_offset_y;

    if (!w->shadow) {
      /* Bake the shadow shape at full opacity.  The shadow opacity (which
         depends on the window mode/opacity and the frame opacity) is applied
         at composite time through a 1x1 tint picture, so fades no longer
         rasterize a new shadow mask on every step. */
      w->shadow = shadow_picture(
        dpy, 1.0, w->shadow_type,
        w->a.width + w->a.border_width * 2,
        w->a.height + w->a.border_width * 2,
        &w->shadow_width, &w->shadow_height);
    }

    sr.x = w->a.x + w->shadow_dx;
    sr.y = w->a.y + w->shadow_dy;
    sr.width = w->shadow_width;
    sr.height = w->shadow_height;

    if (sr.x < r.x) {
      r.width = (r.x + r.width) - sr.x;
      r.x = sr.x;
    }

    if (sr.y < r.y) {
      r.height = (r.y + r.height) - sr.y;
      r.y = sr.y;
    }

    if (sr.x + sr.width > r.x + r.width) {
      r.width = sr.x + sr.width - r.x;
    }

    if (sr.y + sr.height > r.y + r.height) {
      r.height = sr.y + sr.height - r.y;
    }
  }
  if(! w->extents){
    w->extents = XFixesCreateRegion(dpy, &r, 1);
  } else {
    XFixesSetRegion(dpy, w->extents, &r, 1);
  }
  return w->extents;

}

static XserverRegion
border_size(Display *dpy, win *w) {
  XserverRegion border;

  /* Prefer the real window shape while the window exists.  Once it is gone
     (during a fade-out) fall back to the cached rectangle, since the shape
     request would fail.  Use the cached attributes instead of another
     synchronous XGetWindowAttributes() round-trip. */
  if (!w->destroyed) {
    set_ignore(dpy, NextRequest(dpy));
    border = XFixesCreateRegionFromWindow(dpy, w->id, WindowRegionBounding);
    set_ignore(dpy, NextRequest(dpy));
    XFixesTranslateRegion(dpy, border,
        w->a.x + w->a.border_width,
        w->a.y + w->a.border_width);
    return border;
  }

  {
    XRectangle r;
    int x, y, wd, ht;
    win_outer_rect(w, &x, &y, &wd, &ht);
    r.x = x;
    r.y = y;
    r.width = wd;
    r.height = ht;
    return XFixesCreateRegion(dpy, &r, 1);
  }
}

/* Anti-aliased quarter-circle alpha templates: 0=TL, 1=TR, 2=BL, 3=BR. */
static Picture corner_pics[4];

static unsigned char *
corner_alpha_data(int r, int dir) {
  unsigned char *data = calloc(r * r, 1);
  int x, y, sx, sy;

  if (!data) return NULL;

  for (y = 0; y < r; y++) {
    for (x = 0; x < r; x++) {
      int cover = 0;
      for (sy = 0; sy < 4; sy++) {
        for (sx = 0; sx < 4; sx++) {
          double px = x + (sx + 0.5) / 4.0;
          double py = y + (sy + 0.5) / 4.0;
          double cx = (dir == 1 || dir == 3) ? 0.0 : (double)r;
          double cy = (dir == 2 || dir == 3) ? 0.0 : (double)r;
          if ((px - cx) * (px - cx) + (py - cy) * (py - cy) <= (double)r * r)
            cover++;
        }
      }
      data[y * r + x] = (unsigned char)(cover * 255 / 16);
    }
  }
  return data;
}

static void
init_corner_templates(Display *dpy) {
  XRenderPictFormat *fmt = XRenderFindStandardFormat(dpy, PictStandardA8);
  int i, r = (corner_radius + 1) / 2; /* half resolution */

  if (r <= 0 || !fmt) return;

  for (i = 0; i < 4; i++) {
    unsigned char *data = corner_alpha_data(r, i);
    Pixmap pm;
    XImage *img;
    GC gc;
    if (!data) continue;
    pm = XCreatePixmap(dpy, DefaultRootWindow(dpy), r, r, 8);
    if (!pm) { free(data); continue; }
    img = XCreateImage(dpy, NULL, 8, ZPixmap, 0, (char *)data, r, r, 8, 0);
    if (!img) { free(data); XFreePixmap(dpy, pm); continue; }
    gc = XCreateGC(dpy, pm, 0, NULL);
    if (!gc) { XDestroyImage(img); XFreePixmap(dpy, pm); continue; }
    XPutImage(dpy, pm, gc, img, 0, 0, 0, 0, r, r);
    XFreeGC(dpy, gc);
    XDestroyImage(img);
    corner_pics[i] = XRenderCreatePicture(dpy, pm, fmt, 0, NULL);
    if (!corner_pics[i])
      fprintf(stderr, "Cannot create rounded-corner picture\n");
    XFreePixmap(dpy, pm);
  }
}

/* Hard-edged rounded region (used while fading, where the opacity mask is
   needed; the anti-aliased mask cannot carry the opacity). */
static XserverRegion
win_rounded_region(Display *dpy, win *w) {
  XRectangle rects[2 * MAX_CORNER_RADIUS + 1];
  XRectangle full;
  int r = corner_radius;
  int x, y, wd, ht, n = 0, i;

  x = w->a.x;
  y = w->a.y;
  wd = w->a.width + w->a.border_width * 2;
  ht = w->a.height + w->a.border_width * 2;

  if (wd <= 0 || ht <= 0) return None;
  if (r > wd / 2) r = wd / 2;
  if (r > ht / 2) r = ht / 2;

  if (r <= 0) {
    full.x = x;
    full.y = y;
    full.width = wd;
    full.height = ht;
    return XFixesCreateRegion(dpy, &full, 1);
  }

  for (i = 0; i < r; i++) {
    double dy = i + 0.5 - r;
    int dx = r - (int)(sqrt(r * r - dy * dy) + 0.5);
    rects[n].x = x + dx;
    rects[n].y = y + i;
    rects[n].width = wd - 2 * dx;
    rects[n].height = 1;
    n++;
  }

  if (ht > 2 * r) {
    rects[n].x = x;
    rects[n].y = y + r;
    rects[n].width = wd;
    rects[n].height = ht - 2 * r;
    n++;
  }

  for (i = 0; i < r; i++) {
    double dy = r - i - 0.5;
    int dx = r - (int)(sqrt(r * r - dy * dy) + 0.5);
    rects[n].x = x + dx;
    rects[n].y = y + ht - 1 - i;
    rects[n].width = wd - 2 * dx;
    rects[n].height = 1;
    n++;
  }

  return XFixesCreateRegion(dpy, rects, n);
}

static void
update_rounded_region(Display *dpy, win *w) {
  if (w->rounded) {
    XFixesDestroyRegion(dpy, w->rounded);
    w->rounded = None;
  }
  if (corner_radius <= 0) return;
  if (w->window_type == WINTYPE_DOCK || w->window_type == WINTYPE_DESKTOP)
    return;
  w->rounded = win_rounded_region(dpy, w);
}

static void
update_rounded_mask(Display *dpy, win *w) {
  XRenderPictFormat *fmt = XRenderFindStandardFormat(dpy, PictStandardA8);
  XRenderColor white;
  int wd, ht, r = corner_radius;

  if (w->rounded_mask_picture) {
    XRenderFreePicture(dpy, w->rounded_mask_picture);
    w->rounded_mask_picture = None;
  }
  if (w->rounded_mask_pixmap) {
    XFreePixmap(dpy, w->rounded_mask_pixmap);
    w->rounded_mask_pixmap = None;
  }
  if (r <= 0 || !fmt) return;
  if (w->window_type == WINTYPE_DOCK || w->window_type == WINTYPE_DESKTOP)
    return;

  /* Without all four templates the mask would keep opaque corners while
     the rounded region cuts them out, letting lower windows show through
     an opaque window.  Disable rounded corners instead. */
  {
    int ci;
    for (ci = 0; ci < 4; ci++)
      if (!corner_pics[ci]) return;
  }

  wd = w->a.width + w->a.border_width * 2;
  ht = w->a.height + w->a.border_width * 2;
  if (wd <= 0 || ht <= 0 || wd < 2 * r || ht < 2 * r) return;

  {
    /* Half-resolution mask: memory drops to a quarter.  The mask is scaled
       back up during compositing with bilinear filtering (see the picture
       transform below), which keeps the edges smooth. */
    int mr = (r + 1) / 2;
    int mw = (wd + 1) / 2;
    int mh = (ht + 1) / 2;
    XTransform t = { { { XDoubleToFixed(0.5), 0, 0 },
                       { 0, XDoubleToFixed(0.5), 0 },
                       { 0, 0, XDoubleToFixed(1.0) } } };

    w->rounded_mask_pixmap = XCreatePixmap(
        dpy, DefaultRootWindow(dpy), mw, mh, 8);
    if (!w->rounded_mask_pixmap)
      return;
    w->rounded_mask_picture = XRenderCreatePicture(
        dpy, w->rounded_mask_pixmap, fmt, 0, NULL);
    if (!w->rounded_mask_picture) {
      XFreePixmap(dpy, w->rounded_mask_pixmap);
      w->rounded_mask_pixmap = None;
      return;
    }

    white.red = white.green = white.blue = white.alpha = 0xffff;
    XRenderFillRectangle(dpy, PictOpSrc, w->rounded_mask_picture,
        &white, 0, 0, mw, mh);

    {
      int ci;
      for (ci = 0; ci < 4; ci++) {
        int cx = (ci & 1) ? mw - mr : 0;
        int cy = (ci & 2) ? mh - mr : 0;
        if (!corner_pics[ci])
          continue;
        XRenderComposite(dpy, PictOpSrc, corner_pics[ci], None,
            w->rounded_mask_picture, 0, 0, 0, 0, cx, cy, mr, mr);
      }
    }

    /* Sampling uses the mask picture's own coordinates (relative to
       mask_x/mask_y), so the 0.5 scale maps target pixels to the
       half-resolution mask regardless of the window position. */
    XRenderSetPictureTransform(dpy, w->rounded_mask_picture, &t);
    XRenderSetPictureFilter(dpy, w->rounded_mask_picture, "bilinear", NULL, 0);
  }
}

static Window
find_client_win(Display *dpy, Window win) {
  Window root_ret, parent_ret;
  Window *children;
  unsigned int nchildren;
  unsigned int i;
  Window client = 0;

  if(win_is_client(win)){
    return win;
  }

  if (!XQueryTree(dpy, win, &root_ret,
      &parent_ret, &children, &nchildren)) {
    return 0;
  }

  for (i = 0; i < nchildren; i++) {
    client = find_client_win(dpy, children[i]);
    if (client) break;
  }

  if (children) XFree((char *)children);

  return client;
}

static void
get_frame_extents(win* w,
                  unsigned int *left,
                  unsigned int *right,
                  unsigned int *top,
                  unsigned int *bottom) {
  long *extents;
  Atom type;
  int format;
  unsigned long nitems, after;
  unsigned char *data = NULL;
  int result;
  Window client_window = 0;

  *left = 0;
  *right = 0;
  *top = 0;
  *bottom = 0;

  client_window = find_client_win(dpy, w->id);
  if (!client_window) {
    w->hidden_type = win_state_is_hidden( w->id) ? HIDDEN_YES : HIDDEN_NO;
    return;
  }

  if(w->id != client_window){
    // i3 in tabbed mode changes the _NET_WM_STATE attribute from
    // _NET_WM_STATE_FOCUSED to _NET_WM_STATE_HIDDEN when switching tabs. Further, i3
    // spans a "container" window around the client, while only the client has the
    // _NET_WM_STATE attribute set. Thus, although litecompmgr normally only listens to
    // events of "container" windows, in this case, we also have to register for
    // "Property" changes of the client window:
    win_register_client_events(client_window);
  }
  w->hidden_type = win_state_is_hidden(client_window) ? HIDDEN_YES : HIDDEN_NO;

  // FIXME: determine the active window on litecompmgr startup and set opacity accordingly
  // if(win_has_focus(client_window)){
  //   fprintf(stderr, "YES, HAS FOCUS: 0x%lx\n", client_window);
  // }

  /* Frame extents are only used to avoid compositing translucency over the
     window manager frame.  Without -e they are dead weight: skip the
     property round-trip entirely (hidden-state detection above still runs). */
  if (frame_opacity == 0.0)
    return;

  result = XGetWindowProperty(
    dpy, client_window, atom_net_frame_extents,
    0L, 4L, False, XA_CARDINAL,
    &type, &format, &nitems, &after,
    (unsigned char **)&data);

  if (result == Success && data != NULL) {
    if (format == 32 && type == XA_CARDINAL && nitems == 4 && after == 0) {
      long l, r, t, b;
      unsigned int wd, ht;

      extents = (long *)data;
      l = extents[0];
      r = extents[1];
      t = extents[2];
      b = extents[3];

      wd = (unsigned int)(w->a.width + 2 * w->a.border_width);
      ht = (unsigned int)(w->a.height + 2 * w->a.border_width);

      /* The property is client-controlled.  Reject negative or oversized
         values, and combinations that would make the unsigned subtractions
         in the frame-opacity paint path underflow. */
      if (l < 0 || r < 0 || t < 0 || b < 0
          || (unsigned long)l > wd || (unsigned long)r > wd
          || (unsigned long)t > ht || (unsigned long)b > ht
          || (unsigned long)l + (unsigned long)r >= wd
          || (unsigned long)t + (unsigned long)b >= ht) {
        l = r = t = b = 0;
      }

      *left = (unsigned int)l;
      *right = (unsigned int)r;
      *top = (unsigned int)t;
      *bottom = (unsigned int)b;
    }
    XFree(data);
  }
}

static Bool
win_paint_needed(win* w, CompRect* ignore_reg){
  // if invisible, ignore it
    if (unlikely(w->a.x + w->a.width < 1 || w->a.y + w->a.height < 1
        || w->a.x >= root_width || w->a.y >= root_height)) {
      return False;
    }

    switch (w->hidden_type) {
    case HIDDEN_UNKNOWN: {
      fprintf(stderr, "litecompmgr warning: hidden state still unknown in "
                      "win_paint_needed: 0x%lx\n", w->id);
      Window client_window = find_client_win(dpy, w->id);
      if (!client_window) {
        // We already tried to find a client on add_win - give up for now.
        w->hidden_type = HIDDEN_IGNORE;
        break;
      }

      win_register_client_events(client_window);
      if(win_state_is_hidden(client_window)){
        w->hidden_type = HIDDEN_YES;
        return false;
      } else {
        w->hidden_type = HIDDEN_NO;
      }
      break;
    }
    case HIDDEN_YES: return false;
    case HIDDEN_NO: break;
    case HIDDEN_IGNORE: break;
    }

    // Unmapped, destroyed or translucent windows must not contribute to the ignore region.
    // Same applies to override_redirect windows, which some screenshooter apps employ
    // (s. e.g. xfce4-screenshooter
    // screenshooter-capture.c::get_rectangle_screenshot_composited )
    if (w->a.map_state != IsViewable || w->destroyed || w->opacity != OPAQUE ||
        w->a.override_redirect || w->mode == WINDOW_ARGB ||
        HAS_FRAME_OPACITY(w)) {
      /* ARGB windows may contain translucent content, and a translucent
         frame leaves only the body opaque: neither may hide the windows
         below them. */
      return True;
    }
    CompRect w_rect = {.x1 = w->a.x, .y1 = w->a.y,
                   .x2 = w->a.x + w->a.width, .y2 = w->a.y + w->a.height,
                   .w = w->a.width , .h = w->a.height };

    /* Rounded corners are cut out of an otherwise opaque window.  Only the
       inner rectangle is known to be covered; shrinking the claimed area
       avoids skipping a window that is visible through a corner. */
    if (corner_radius > 0 && !w->excluded
        && w->window_type != WINTYPE_DOCK
        && w->window_type != WINTYPE_DESKTOP) {
      int r = corner_radius;
      if (r > w_rect.w / 2) r = w_rect.w / 2;
      if (r > w_rect.h / 2) r = w_rect.h / 2;
      if (r > 0) {
        w_rect.x1 += r;
        w_rect.y1 += r;
        w_rect.x2 -= r;
        w_rect.y2 -= r;
        w_rect.w -= 2 * r;
        w_rect.h -= 2 * r;
      }
    }
    return rect_paint_needed(ignore_reg, &w_rect);
}

/* ---- shared opacity masks ------------------------------------------- */

#define ALPHA_CACHE_MAX 32

typedef struct {
  Picture picture;
  unsigned short value;
  unsigned refs;
  unsigned long stamp;
} alpha_cache_entry;

static alpha_cache_entry alpha_cache[ALPHA_CACHE_MAX];
static int alpha_cache_count;
static unsigned long alpha_cache_tick;

static Picture
alpha_picture_set(Display *dpy, Picture picture, unsigned short alpha) {
  XRenderColor c;
  c.red = c.green = c.blue = 0;
  c.alpha = alpha;
  XRenderFillRectangle(dpy, PictOpSrc, picture, &c, 0, 0, 1, 1);
  return picture;
}

static Picture
alpha_picture_acquire(Display *dpy, unsigned short alpha) {
  int i;
  int slot = -1;
  unsigned long oldest = ~0UL;
  Picture picture;

  for (i = 0; i < alpha_cache_count; i++) {
    if (alpha_cache[i].picture && alpha_cache[i].value == alpha) {
      alpha_cache[i].refs++;
      alpha_cache[i].stamp = ++alpha_cache_tick;
      return alpha_cache[i].picture;
    }
  }

  for (i = 0; i < ALPHA_CACHE_MAX; i++) {
    if (alpha_cache[i].picture == None) { slot = i; break; }
    if (alpha_cache[i].refs == 0 && alpha_cache[i].stamp < oldest) {
      oldest = alpha_cache[i].stamp;
      slot = i;
    }
  }

  if (slot >= 0 && alpha_cache[slot].picture) {
    /* Reuse the cached 1x1 mask instead of destroying and recreating an
       identical picture on every fade step. */
    picture = alpha_picture_set(dpy, alpha_cache[slot].picture, alpha);
  } else {
    picture = solid_picture(dpy, False, (double)alpha / 65535.0, 0, 0, 0);
    if (!picture) return None;
  }

  if (slot >= 0) {
    if (alpha_cache[slot].picture == None)
      alpha_cache_count++;
    alpha_cache[slot].picture = picture;
    alpha_cache[slot].value = alpha;
    alpha_cache[slot].refs = 1;
    alpha_cache[slot].stamp = ++alpha_cache_tick;
  }
  /* If all entries are in use, return an uncached mask; release frees it. */
  return picture;
}

static void
alpha_picture_release(Display *dpy, Picture picture) {
  int i;
  if (!picture) return;
  for (i = 0; i < alpha_cache_count; i++) {
    if (alpha_cache[i].picture == picture) {
      if (alpha_cache[i].refs > 0) alpha_cache[i].refs--;
      return;
    }
  }
  XRenderFreePicture(dpy, picture);
}

/* Attach the cached opacity mask that matches w->opacity. */
static void
update_alpha_pict(Display *dpy, win *w) {
  unsigned short alpha;

  if (w->opacity == OPAQUE) {
    if (w->alpha_pict) {
      alpha_picture_release(dpy, w->alpha_pict);
      w->alpha_pict = None;
    }
    w->alpha_pict_value = 0xffffffff;
    return;
  }

  alpha = (unsigned short)((double)w->opacity / OPAQUE * 0xffff);
  if (w->alpha_pict && w->alpha_pict_value == alpha) return;
  if (w->alpha_pict) {
    alpha_picture_release(dpy, w->alpha_pict);
    w->alpha_pict = None;
  }
  w->alpha_pict = alpha_picture_acquire(dpy, alpha);
  w->alpha_pict_value = w->alpha_pict ? alpha : 0xffffffff;
}

/* Current shadow opacity as a 16-bit alpha.  The shadow mask is baked at
   full opacity; this value is applied at composite time through
   shadow_tint_picture, so changing the window opacity does not require a
   new mask. */
static unsigned short
shadow_alpha_value(win *w) {
  double a = shadow_opacity;

  if (w->mode != WINDOW_SOLID)
    a *= (double)w->opacity / (double)OPAQUE;
  if (HAS_FRAME_OPACITY(w))
    a *= frame_opacity;

  a = normalize_d(a);
  return (unsigned short)(a * 65535.0 + 0.5);
}

/* Refill the shared 1x1 shadow tint only when the alpha actually changes;
   the picture state is persistent, so consecutive composites can reuse it. */
static void
update_shadow_tint(Display *dpy, unsigned short alpha) {
  static unsigned short current = 0xffff;
  XRenderColor c;

  if (!shadow_tint_picture || alpha == current) return;

  c.red = (unsigned short)(normalize_d(shadow_red) * 0xffff + 0.5);
  c.green = (unsigned short)(normalize_d(shadow_green) * 0xffff + 0.5);
  c.blue = (unsigned short)(normalize_d(shadow_blue) * 0xffff + 0.5);
  c.alpha = alpha;
  XRenderFillRectangle(dpy, PictOpSrc, shadow_tint_picture, &c, 0, 0, 1, 1);
  current = alpha;
}

static void
paint_all(Display *dpy, XserverRegion region) {
  win *w;
  win *t = 0;
  Bool ignore_region_is_dirty = g_paint_ignore_region_is_dirty;
  g_paint_ignore_region_is_dirty = False;

  /* Fold queued XDamage events into the paint region and clear XDamage
     once per window instead of once per event. */
  flush_pending_damage(dpy, region);

  /* Windows with shadows are painted whenever their shadow overlaps the
     damage, but their shadow extent may be larger than the event area.
     Include it so the root background under the shadow is refreshed;
     otherwise a static window shadowed by a moving window is composited
     over its previous shadow every frame and slowly turns black. */
  for (w = list; w; w = w->next) {
    if (!w->destroyed && w->a.map_state == IsViewable
        && w->shadow && shadow_should_render(w->shadow_type)
        && w->extents)
      XFixesUnionRegion(dpy, region, region, w->extents);
  }

  /* Keep a copy of the original damage: the paint loops below modify the
     region, but the screen copy at the end must use the untouched set. */
  XFixesCopyRegion(dpy, g_saved_damage, region);

  /* Damage rectangles collected from the damage events.  This avoids the
     synchronous XFixesFetchRegion() round-trip in the paint path. */
  int ndmg_rects = 0;
  XRectangle *dmg_rects = NULL;
  /* Rounded-corner bands are collected and uploaded in chunks instead of
     one XFixesSetRegion/UnionRegion pair per window. */
  XRectangle bg_rings[256];
  int nbg_rings = 0;
  Bool bg_added = False;
  if (g_damage_rects_valid && !g_damage_rects_disabled) {
    dmg_rects = g_damage_rects;
    ndmg_rects = g_ndamage_rects;
  }

#if MONITOR_REPAINT
  root_buffer = root_picture;
#else
  if (unlikely(!root_buffer)) {
    if (root_pixmap != None) {
      XFreePixmap(dpy, root_pixmap);
      root_pixmap = None;
    }
    root_pixmap = XCreatePixmap(
      dpy, root, root_width, root_height,
      DefaultDepth(dpy, g_screen));

    if (!root_pixmap) {
      fprintf(stderr, "Cannot create root buffer pixmap\n");
      exit(1);
    }

    root_buffer = XRenderCreatePicture(dpy, root_pixmap,
      XRenderFindVisualFormat(dpy, DefaultVisual(dpy, g_screen)),
      0, 0);

    if (!root_buffer) {
      fprintf(stderr, "Cannot create root buffer picture\n");
      exit(1);
    }
  }
#endif

  /* Opaque solid windows are painted before the root background below,
     because the root fill is clipped to the region those windows leave
     uncovered.  A rounded window's anti-aliased border, however, is
     composited with PictOpOver and must already have background pixels.
     Collect just those border bands and paint the root there first; the
     rest of the damage is filled after the solid windows.  This avoids
     filling the whole screen twice while keeping the corners correct even
     when a lower opaque window covers them. */
  XFixesSetRegion(dpy, g_bg_region, NULL, 0);
  for (w = list; w; w = w->next) {
    int bx, by, bwd, bht, rr;
    XRectangle ring[4];

    if (w->destroyed || w->a.map_state != IsViewable
        || w->mode != WINDOW_SOLID || HAS_FRAME_OPACITY(w))
      continue;
    if (w->excluded || corner_radius <= 0
        || w->window_type == WINTYPE_DOCK
        || w->window_type == WINTYPE_DESKTOP)
      continue;

    win_outer_rect(w, &bx, &by, &bwd, &bht);
    rr = corner_radius;
    if (bwd <= 0 || bht <= 0 || rr * 2 >= bwd || rr * 2 >= bht)
      continue;

    if (dmg_rects) {
      int ri, hit = 0;
      for (ri = 0; ri < ndmg_rects; ri++) {
        if (bx < dmg_rects[ri].x + dmg_rects[ri].width
            && bx + bwd > dmg_rects[ri].x
            && by < dmg_rects[ri].y + dmg_rects[ri].height
            && by + bht > dmg_rects[ri].y) {
          hit = 1;
          break;
        }
      }
      if (!hit) continue;
    }

    ring[0] = (XRectangle){ bx, by, bwd, rr };
    ring[1] = (XRectangle){ bx, by + bht - rr, bwd, rr };
    ring[2] = (XRectangle){ bx, by + rr, rr, bht - 2 * rr };
    ring[3] = (XRectangle){ bx + bwd - rr, by + rr, rr, bht - 2 * rr };

    if (nbg_rings + 4 > (int)(sizeof(bg_rings) / sizeof(bg_rings[0]))) {
      XFixesSetRegion(dpy, g_bg_tmp, bg_rings, nbg_rings);
      XFixesUnionRegion(dpy, g_bg_region, g_bg_region, g_bg_tmp);
      nbg_rings = 0;
    }
    memcpy(&bg_rings[nbg_rings], ring, sizeof(ring));
    nbg_rings += 4;
    bg_added = True;
  }
  if (nbg_rings > 0) {
    XFixesSetRegion(dpy, g_bg_tmp, bg_rings, nbg_rings);
    XFixesUnionRegion(dpy, g_bg_region, g_bg_region, g_bg_tmp);
  }
  /* Only the damaged part of the bands needs painting. */
  XFixesIntersectRegion(dpy, g_bg_region, g_bg_region, region);
  if (bg_added) {
    XFixesSetPictureClipRegion(dpy, root_buffer, 0, 0, g_bg_region);
    paint_root(dpy);
  }

#if MONITOR_REPAINT
  XRenderComposite(
    dpy, PictOpSrc, black_picture, None,
    root_picture, 0, 0, 0, 0, 0, 0,
    root_width, root_height);
#endif

#if DEBUG_REPAINT
  printf("paint:");
#endif

  CompRect ignore_reg = {0};
  for (w = list; w; w = w->next) {
    // Don't do this here, otherwise we get artifacts after move.
    // if (w->need_configure){
    //   do_configure_win(dpy, w);
    // }

    /* InputOnly windows have no drawable contents to composite. */
    if (w->a.class == InputOnly) continue;

#if CAN_DO_USABLE
    if (!w->usable) continue;
#endif

    /* Also repaint windows without their own damage: a repainted (possibly
       translucent) window above them exposes the background in the damaged
       area they cover.  Skip those that do not intersect the damage. */
    int dmg_hit = 1;
    if (likely(!w->damaged)) {
      int ri;
      if (w->a.map_state != IsViewable) continue;
      dmg_hit = 0;
      if (dmg_rects) {
        int wx1 = w->a.x, wy1 = w->a.y;
        int wx2 = w->a.x + w->a.width + 2 * w->a.border_width;
        int wy2 = w->a.y + w->a.height + 2 * w->a.border_width;
        for (ri = 0; ri < ndmg_rects; ri++) {
          if (wx1 < dmg_rects[ri].x + dmg_rects[ri].width &&
              wx2 > dmg_rects[ri].x &&
              wy1 < dmg_rects[ri].y + dmg_rects[ri].height &&
              wy2 > dmg_rects[ri].y) { dmg_hit = 1; break; }
        }
      } else {
        dmg_hit = 1;
      }
      if (!dmg_hit) continue;
    }

    // Note that undamaged windows should not contribute to the ignore
    // region. Otherwise VBoxManager makes other windows disappear during startup.
    if(unlikely(ignore_region_is_dirty || clip_changed)){
      // maybe_todo: pass only clipped rects, actually visible on screen.
      // Now we may choose the ignore region from a big window which
      // resides largely outside the screen.
      w->paint_needed = win_paint_needed(w, &ignore_reg);
    }
    if (!w->paint_needed) {
      if (!w->damaged && dmg_hit) {
        /* It intersects the newly damaged area: repaint (it may have just
           become visible again). */
        w->paint_needed = True;
        w->snapshot_stale = True;
      } else {
        continue;
      }
    }

    if (!w->picture) {
      XRenderPictureAttributes pa;
      XRenderPictFormat *format;
      Drawable draw = w->id;

#if HAS_NAME_WINDOW_PIXMAP
      if (has_name_pixmap && !w->pixmap) {
        /* The window may have been destroyed between discovery and this
           first paint; naming its pixmap would leave a broken picture. */
        XWindowAttributes a;
        if (unlikely(!XGetWindowAttributes(dpy, w->id, &a))) continue;
        set_ignore(dpy, NextRequest(dpy));
        w->pixmap = XCompositeNameWindowPixmap(dpy, w->id);
      }
      if (w->pixmap) draw = w->pixmap;
#endif

      format = w->format;
      if (!format) {
        format = XRenderFindVisualFormat(dpy, w->a.visual);
        w->format = format;
      }
      if (likely(format)) {
        pa.subwindow_mode = IncludeInferiors;
        w->picture = XRenderCreatePicture(
          dpy, draw, format, CPSubwindowMode, &pa);
      }
    }

    /* No live picture means there is nothing valid to composite this frame.
       Keep the window in the list so a later damage event can retry.  A
       fading-out window may already have lost its live picture but still
       have a snapshot, so let it reach the selection below. */
    if (!w->picture && !w->destroyed && w->a.map_state == IsViewable
        && !w->content_gone)
      continue;

    /* Seed the fade-out snapshot for windows that may never receive
       another damage event (static windows). */
    if (unlikely(!w->fade_picture || w->snapshot_stale)) {
      w->snapshot_stale = False;
      update_fade_snapshot(dpy, w, NULL);
    }

    /* (Re)create the rounded-corner mask/region on first paint after a
       map; both are released when the window is unmapped. */
    if (corner_radius > 0 && !w->excluded
        && w->window_type != WINTYPE_DOCK
        && w->window_type != WINTYPE_DESKTOP) {
      if (!w->rounded_mask_picture) {
        update_rounded_mask(dpy, w);
      }
      if (!w->rounded) {
        update_rounded_region(dpy, w);
      }
    }

    /* Fade-out a snapshot when the live window contents are already gone.
       Visible windows must always be painted from their live contents. */
    Picture picture = (w->destroyed || w->a.map_state != IsViewable || w->content_gone)
        ? (w->fade_picture ? w->fade_picture : w->picture)
        : w->picture;
    if (!picture) continue;

#if DEBUG_REPAINT
    printf(" 0x%x", w->id);
#endif

    if (w->extents_dirty && !w->destroyed && w->a.map_state == IsViewable) {
      /* border_size follows the window: it is rebuilt on a size change
         (do_configure_win) and translated on a move, so restacking or
         repainting does not require a new shape query. */
      win_extents(dpy, w);
      w->extents_dirty = False;
    }

    if (!w->border_size) {
      /* The X window may already be gone while its fade-out is still being
         painted.  XFixesCreateRegionFromWindow would fail and return an
         invalid region, which would be used for every remaining fade step.
         Keep the last valid region instead. */
      if (w->destroyed || w->a.map_state != IsViewable) continue;
      w->border_size = border_size (dpy, w);
      if (!w->border_size) continue;
    }

    if (unlikely(!w->extents)) {
      win_extents(dpy, w);
      w->extents_dirty = False;
    }

    if (w->mode == WINDOW_SOLID && !HAS_FRAME_OPACITY(w)) {
      int x, y, wid, hei;

#if HAS_NAME_WINDOW_PIXMAP
      x = w->a.x;
      y = w->a.y;
      wid = w->a.width + w->a.border_width * 2;
      hei = w->a.height + w->a.border_width * 2;
#else
      x = w->a.x + w->a.border_width;
      y = w->a.y + w->a.border_width;
      wid = w->a.width;
      hei = w->a.height;
#endif

      set_ignore(dpy, NextRequest(dpy));
      XFixesSetPictureClipRegion(dpy, root_buffer, 0, 0, region);

      set_ignore(dpy, NextRequest(dpy));
      /* Subtract the visible shape, not the whole rectangle: the corner
         cut-outs must stay in the damage region so windows below can be
         painted there. */
      XFixesSubtractRegion(dpy, region, region,
        (w->rounded && w->rounded_mask_picture) ? w->rounded : w->border_size);

      if (w->rounded_mask_picture) {
        XRenderComposite(
          dpy, PictOpOver, picture,
          w->rounded_mask_picture, root_buffer, 0, 0, 0, 0,
          x, y, wid, hei);
      } else {
        XRenderComposite(
          dpy, PictOpSrc, picture,
          None, root_buffer, 0, 0, 0, 0,
          x, y, wid, hei);
      }
    }

    /* Only windows that actually draw in the second pass need their clip
       region copied: opaque solid windows without shadow or translucent
       frame were fully painted above. */
    Bool needs_trans = (w->mode != WINDOW_SOLID || HAS_FRAME_OPACITY(w)
      || (w->shadow && shadow_tint_picture
          && shadow_should_render(w->shadow_type)));
    if (!needs_trans)
      continue;

    XFixesCopyRegion(dpy, w->border_clip, region);
    /* The hard-edged region is only needed while fading (where the opacity
       mask is required) and for translucent frames (which bypass the
       anti-aliased mask path).  At full opacity without frame transparency
       the anti-aliased mask handles the corners, and intersecting here
       would cut away its edge pixels. */
    if (w->rounded && (w->opacity != OPAQUE || HAS_FRAME_OPACITY(w))) {
      XFixesIntersectRegion(dpy, w->border_clip, w->border_clip, w->rounded);
    }

    w->prev_trans = t;
    t = w;
  }

  /* The solid windows have consumed their parts of the damage region.  What
     remains is background that no opaque window painted, plus the rounded
     bands that were pre-filled above.  Fill the former with the root; the
     latter must not be touched again or the anti-aliased edges would be
     overwritten. */
  XFixesSubtractRegion(dpy, region, region, g_bg_region);
  XFixesSetPictureClipRegion(dpy, root_buffer, 0, 0, region);
  paint_root(dpy);

#if DEBUG_REPAINT
  printf("\n");
  fflush(stdout);
#endif

  for (w = t; w; w = w->prev_trans) {
    Picture picture = (w->destroyed || w->a.map_state != IsViewable || w->content_gone)
        ? (w->fade_picture ? w->fade_picture : w->picture)
        : w->picture;

    if (!picture) continue;

    /* Update the opacity mask first: if it cannot be created, skip the
       whole window, including its shadow, instead of leaving an orphaned
       shadow behind. */
    update_alpha_pict(dpy, w);
    if (w->opacity != OPAQUE && !w->alpha_pict) continue;

    XFixesSetPictureClipRegion(dpy,
      root_buffer, 0, 0, w->border_clip);

    if (w->shadow && shadow_tint_picture
        && shadow_should_render(w->shadow_type)) {
      unsigned short shadow_alpha = shadow_alpha_value(w);
      if (shadow_alpha > 0) {
        /* The shadow extends past the window; clip it to the area outside
           the window so it cannot darken the window itself. */
        if (w->border_size) {
          XFixesSubtractRegion(dpy, g_xregion_tmp, w->extents, w->border_size);
          /* Do not let a lower window's shadow paint over a higher opaque
             window.  border_clip already has the higher solid windows
             subtracted in paint order. */
          if (w->border_clip)
            XFixesIntersectRegion(dpy, g_xregion_tmp, g_xregion_tmp,
                                  w->border_clip);
          XFixesSetPictureClipRegion(dpy, root_buffer, 0, 0, g_xregion_tmp);
        } else {
          XFixesSetPictureClipRegion(dpy, root_buffer, 0, 0, w->extents);
        }
        update_shadow_tint(dpy, shadow_alpha);
        XRenderComposite(
          dpy, PictOpOver, shadow_tint_picture, w->shadow,
          root_buffer, 0, 0, 0, 0,
          w->a.x + w->shadow_dx, w->a.y + w->shadow_dy,
          w->shadow_width, w->shadow_height);
      }
    }

    /* The frame opacity is global: one alpha picture is shared by every
       window instead of allocating an identical mask per window. */
    {
      int x, y, wid, hei;
      Bool frame_op = HAS_FRAME_OPACITY(w);
      unsigned int fl = 0, fr = 0, ft = 0, fb = 0;

#if HAS_NAME_WINDOW_PIXMAP
      x = w->a.x;
      y = w->a.y;
      wid = w->a.width + w->a.border_width * 2;
      hei = w->a.height + w->a.border_width * 2;
#else
      x = w->a.x + w->a.border_width;
      y = w->a.y + w->a.border_width;
      wid = w->a.width;
      hei = w->a.height;
#endif

      if (frame_op) {
        fl = w->left_width;
        fr = w->right_width;
        ft = w->top_width;
        fb = w->bottom_width;

        /* Cached extents are client-controlled and can become stale after
           a resize.  Never let wid - fl - fr underflow; fall back to
           compositing the whole window instead. */
        if (wid <= 0 || hei <= 0 || ft == 0
            || fl + fr >= (unsigned int)wid
            || ft + fb >= (unsigned int)hei)
          frame_op = False;
      }

      if (frame_op) {
        if (!frame_alpha_picture) {
          frame_alpha_picture = solid_picture(
            dpy, False, frame_opacity, 0, 0, 0);
        }
        /* Do not composite the frame with a None mask: that would silently
           turn the requested translucent frame into a fully opaque one. */
        if (!frame_alpha_picture)
          frame_op = False;
      }

      if (w->mode != WINDOW_SOLID || HAS_FRAME_OPACITY(w)) {
        // 2024-11-26: Without the next two lines, the Microsoft-Teams screen-share
        // window has a broken frame instead of a shadow, with a "startup-frozen"
        // picture. Inspired by xcompmgr's commit 5a7d139f (2012-08-11).
        XFixesIntersectRegion(dpy, w->border_clip, w->border_clip, w->border_size);
        XFixesSetPictureClipRegion(dpy, root_buffer, 0, 0, w->border_clip);

        set_ignore(dpy, NextRequest(dpy));

        if (!frame_op) {
          if (w->rounded_mask_picture && w->opacity == OPAQUE) {
            XRenderComposite(
              dpy, PictOpOver, picture, w->rounded_mask_picture,
              root_buffer, 0, 0, 0, 0, x, y, wid, hei);
          } else {
            XRenderComposite(
              dpy, PictOpOver, picture, w->alpha_pict,
              root_buffer, 0, 0, 0, 0, x, y, wid, hei);
          }
        } else {
          unsigned int top_h = ft;
          unsigned int left_w = fl;
          unsigned int bottom_h = fb;
          unsigned int right_w = fr;

          /* top */
          XRenderComposite(
            dpy, PictOpOver, picture, frame_alpha_picture, root_buffer,
            0, 0, 0, 0, x, y, wid, top_h);

          /* left */
          if (left_w > 0 && (unsigned int)hei > top_h)
            XRenderComposite(
              dpy, PictOpOver, picture, frame_alpha_picture, root_buffer,
              0, top_h, 0, top_h, x, y + top_h, left_w, hei - top_h);

          /* bottom */
          if (bottom_h > 0 && (unsigned int)wid > left_w + right_w)
            XRenderComposite(
              dpy, PictOpOver, picture, frame_alpha_picture, root_buffer,
              left_w, hei - bottom_h, left_w, hei - bottom_h,
              x + left_w, y + hei - bottom_h,
              wid - left_w - right_w, bottom_h);

          /* right */
          if (right_w > 0 && (unsigned int)hei > top_h)
            XRenderComposite(
              dpy, PictOpOver, picture, frame_alpha_picture, root_buffer,
              wid - right_w, top_h, wid - right_w, top_h,
              x + wid - right_w, y + top_h, right_w, hei - top_h);

          /* body */
          if ((unsigned int)wid > left_w + right_w
              && (unsigned int)hei > top_h + bottom_h)
            XRenderComposite(
              dpy, PictOpOver, picture, w->alpha_pict, root_buffer,
              left_w, top_h, left_w, top_h, x + left_w, y + top_h,
              wid - left_w - right_w, hei - top_h - bottom_h);
        }
      }
    }

  }

  /* All damage accumulated so far has been consumed into this frame (or
     was skipped because the window is fully occluded); it is safe to reset
     the flags.  Without this, every window that ever received damage stayed
     damaged forever and the dmg_rects intersection test never filtered
     anything. */
  for (w = list; w; w = w->next)
    w->damaged = 0;

#if ! MONITOR_REPAINT
    if (fades && present_available && present_conn && root_pixmap != None) {
      /* Hand the completed frame to Present.  PresentCopy is synchronized
         with the display's vertical blank, unlike a direct XRender blit. */
      XFlush(dpy);
      xcb_present_pixmap(present_conn, root, root_pixmap, 0,
                         (xcb_xfixes_region_t)g_saved_damage, 0,
                         0, 0, 0, 0, 0,
                         XCB_PRESENT_OPTION_COPY, 0, 0, 0, 0, NULL);
      xcb_flush(present_conn);
    } else {
      /* Fallback for servers without Present (e.g. Xvfb).  During a fade
         present one complete frame instead of a disjoint damage region. */
      if (fades)
        XFixesSetPictureClipRegion(dpy, root_buffer, 0, 0, None);
      else
        XFixesSetPictureClipRegion(dpy, root_buffer, 0, 0, g_saved_damage);
      XRenderComposite(
        dpy, PictOpSrc, root_buffer, None,
        root_picture, 0, 0, 0, 0, 0, 0,
        root_width, root_height);
    }
#endif // ! MONITOR_REPAINT

  g_ndamage_rects = 0;
  g_damage_rects_valid = False;
  g_damage_rects_disabled = False;
}

static void
add_damage(Display *dpy, XserverRegion damage) {
  if (all_damage_is_dirty) {
    XFixesUnionRegion(dpy, all_damage, all_damage, damage);
  } else {
    XFixesCopyRegion(dpy, all_damage, damage);
    all_damage_is_dirty = True;
  }
}


static void
add_damage_if_hidden_changed(Window window, bool is_reparent_event) {
  win *w = find_win_any_parent(window);
  if(unlikely(!w)){
    return;
  }
  if(is_reparent_event){
    win_register_client_events(window);
  }
  hiddentype hidden_type = win_state_is_hidden(window) ? HIDDEN_YES : HIDDEN_NO;
  // _NET_WM_STATE may change without altering _NET_WM_STATE_HIDDEN, so
  // check, if there's need for action.
  if(w->hidden_type == hidden_type){
    return;
  }
  w->hidden_type = hidden_type;
  w->extents_dirty = True;
  if(w->extents){
    damage_rects_invalidate();
    add_damage(dpy, w->extents);
  }
  clip_changed = True;
  set_paint_ignore_region_dirty();
}

static void
queue_damage(Display *dpy, win *w, XRectangle *area) {
  XRectangle r;

  if (!w->damaged) w->pending_full_damage = True;
  w->damaged = 1;

  r.x = area->x + w->a.x + w->a.border_width;
  r.y = area->y + w->a.y + w->a.border_width;
  r.width = area->width;
  r.height = area->height;

  /* Make check_paint() notice the event before the queued region is
     flushed.  Only the first event needs to seed all_damage. */
  if (!all_damage_is_dirty) {
    XserverRegion one = XFixesCreateRegion(dpy, &r, 1);
    XFixesCopyRegion(dpy, all_damage, one);
    XFixesDestroyRegion(dpy, one);
    all_damage_is_dirty = True;
  }

  if (w->pending_damage_region) {
    XserverRegion one = XFixesCreateRegion(dpy, &r, 1);
    XFixesUnionRegion(dpy, w->pending_damage_region,
                      w->pending_damage_region, one);
    XFixesDestroyRegion(dpy, one);
  } else if (w->npending_damage < MAX_PENDING_DAMAGE) {
    w->pending_damage[w->npending_damage++] = r;
  } else {
    XserverRegion one;
    w->pending_damage_region = XFixesCreateRegion(
        dpy, w->pending_damage, MAX_PENDING_DAMAGE);
    one = XFixesCreateRegion(dpy, &r, 1);
    XFixesUnionRegion(dpy, w->pending_damage_region,
                      w->pending_damage_region, one);
    XFixesDestroyRegion(dpy, one);
    w->npending_damage = 0;
  }
}

/* Merge queued damage into the paint region and clear the XDamage object
   once per window.  Must run before paint_all() copies the region. */
static void
flush_pending_damage(Display *dpy, XserverRegion region) {
  win *w;

  for (w = list; w; w = w->next) {
    Bool had = False;

    if (w->pending_damage_region) {
      XFixesUnionRegion(dpy, region, region, w->pending_damage_region);
      XFixesDestroyRegion(dpy, w->pending_damage_region);
      w->pending_damage_region = None;
      had = True;
    } else if (w->npending_damage > 0) {
      XserverRegion tmp = XFixesCreateRegion(
          dpy, w->pending_damage, w->npending_damage);
      XFixesUnionRegion(dpy, region, region, tmp);
      XFixesDestroyRegion(dpy, tmp);
      w->npending_damage = 0;
      had = True;
    }

    if (w->pending_full_damage) {
      if (w->extents) XFixesUnionRegion(dpy, region, region, w->extents);
      w->pending_full_damage = False;
      had = True;
    }

    if (had && w->damage != None) {
      set_ignore(dpy, NextRequest(dpy));
      XDamageSubtract(dpy, w->damage, None, None);
    }
  }
}


#define WINTYPE_READ_BATCH 32UL
#define WINTYPE_MAX_ATOMS 256UL

static wintype
get_wintype_prop(Display * dpy, Window w) {
  Atom actual;
  int format;
  unsigned long n, left, off;
  unsigned char *data = NULL;

  off = 0;

  do {
    int result;
    unsigned long i;
    unsigned long want = WINTYPE_READ_BATCH;

    if (WINTYPE_MAX_ATOMS - off < want)
      want = WINTYPE_MAX_ATOMS - off;
    if (want == 0) break;

    /* Read a batch instead of one atom per synchronous round-trip: a client
       can put an arbitrarily long atom list into _NET_WM_WINDOW_TYPE. */
    set_ignore(dpy, NextRequest(dpy));
    result = XGetWindowProperty(
      dpy, w, atom_win_type, off, (long)want, False, XA_ATOM,
      &actual, &format, &n, &left, &data);

    if (unlikely(result != Success)) break;

    if (data != NULL) {
      if (likely(format == 32 && actual == XA_ATOM)) {
        Atom *atoms = (Atom *)data;
        for (i = 0; i < n; i++) {
          int t;
          for (t = 1; t < NUM_WINTYPES; ++t) {
            if (atoms[i] == win_type[t]) {
              /* known type */
              XFree((void *) data);
              return t;
            }
          }
        }
      }
      XFree((void *) data);
      data = NULL;
    }

    if (n == 0) break; /* no progress */
    off += n;
  } while (left > 0 && off < WINTYPE_MAX_ATOMS);

  if (data) XFree((void *)data);
  return WINTYPE_UNKNOWN;
}

static wintype
determine_wintype(Display *dpy, Window w, Window top, int depth) {
  Window root_return, parent_return;
  Window *children = NULL;
  unsigned int nchildren, i;
  wintype type;

  /* A pathological tree should not turn every new window into a deep
     recursive XQueryTree walk. */
  if (depth <= 0) return (w == top) ? WINTYPE_NORMAL : WINTYPE_UNKNOWN;

  type = get_wintype_prop(dpy, w);
  if (type != WINTYPE_UNKNOWN) return type;

  set_ignore(dpy, NextRequest(dpy));
  if (unlikely(!XQueryTree(dpy, w, &root_return, &parent_return,
                  &children, &nchildren))) {
    goto free_out;
  }

  for (i = 0; i < nchildren; i++) {
    type = determine_wintype(dpy, children[i], top, depth - 1);
    if (type != WINTYPE_UNKNOWN) goto free_out;
  }

  if (w != top) {
    type = WINTYPE_UNKNOWN;
  } else {
    type = WINTYPE_NORMAL;
  }

free_out:
  if (children) XFree((void *)children);
  return type;
}

static unsigned int
get_opacity_prop(Display *dpy, win *w, unsigned int def);

static void
handle_ConfigureNotify(Display *dpy, XConfigureEvent *ce);

static void sync_stack_order(Display *dpy);

static void
map_win(Display *dpy, Window id,
        unsigned long sequence, Bool fade) {
  win *w = find_win(id);

  if (unlikely(!w)) return;

  w->a.map_state = IsViewable;
  w->content_gone = False;
  w->snapshot_stale = False;
  if (!w->wintype_known) {
    w->window_type = determine_wintype(dpy, w->id, w->id, 8);
    w->wintype_known = True;
  }

  if (! w->border_clip) {
    w->border_clip = XFixesCreateRegion(dpy, 0, 0);
  }


  /* select before reading the property
     so that no property changes are lost */
  XSelectInput(dpy, id, PropertyChangeMask | FocusChangeMask
      | SubstructureNotifyMask);

  /*
   * WM_CLASS is usually set after the window is created but before it is
   * mapped, so the check done in add_win() (at CreateNotify time) normally
   * runs too early.  Re-check it now that the client has had a chance to
   * set the property.
   */
  if (!w->class_checked) {
    w->excluded = win_is_excluded(dpy, id);
    w->class_checked = True;
  }

  // apply the opacity property (and per-type defaults such as -m) before
  // determining the paint mode; otherwise newly mapped windows stay fully
  // opaque until the property changes again or a fade starts.
  w->opacity = win_suggest_opacity(w, &w->userdefined_opacity);

  determine_mode(dpy, w);

#if CAN_DO_USABLE
  w->damage_bounds.x = w->damage_bounds.y = 0;
  w->damage_bounds.width = w->damage_bounds.height = 0;
#endif
  w->damaged = 0;
  w->paint_needed = True;

  /* Make sure the (re)appearing window is painted: its initial damage may
     have been produced before we started listening, and a window that is
     mapped again (menus, input-method candidate windows) would otherwise
     show a stale frame until its next repaint.  The fade below also needs
     a damage source to advance even if the window never repaints. */
  damage_rects_invalidate();
  add_damage(dpy, win_extents(dpy, w));

  /* The X server has the new window on top; mirror that order before
     starting its fade.  ConfigureNotify alone is not enough because WMs
     wrap clients in helper windows that do not emit useful above values. */
  if (!g_startup_building && !fades) sync_stack_order(dpy);

  if (fade && win_type_fade[w->window_type] && !w->excluded) {
    set_fade(
      dpy, w, 0, (double)w->opacity / OPAQUE,
      fade_in_step, 0, True, True);
  }

  set_paint_ignore_region_dirty();

  /* if any configure events happened while
     the window was unmapped, then configure
     the window to its correct place */
  // if (w->need_configure) {
  //   handle_ConfigureNotify(dpy, &w->queue_configure);
  // }
}

static void
finish_unmap_win(Display *dpy, win *w) {
  w->damaged = 0;
#if CAN_DO_USABLE
  w->usable = False;
#endif

  if (w->extents != None) {
    damage_rects_invalidate();
    add_damage(dpy, w->extents);
  }

#if HAS_NAME_WINDOW_PIXMAP
  if (w->pixmap) {
    XFreePixmap(dpy, w->pixmap);
    w->pixmap = None;
  }
#endif

  if (w->fade_picture) {
    XRenderFreePicture(dpy, w->fade_picture);
    w->fade_picture = None;
  }
  if (w->fade_pixmap) {
    XFreePixmap(dpy, w->fade_pixmap);
    w->fade_pixmap = None;
  }

  if (w->alpha_pict) {
    alpha_picture_release(dpy, w->alpha_pict);
    w->alpha_pict = None;
  }
  if (w->alpha_pixmap) {
    XFreePixmap(dpy, w->alpha_pixmap);
    w->alpha_pixmap = None;
  }
  if (w->alpha_border_pict) {
    XRenderFreePicture(dpy, w->alpha_border_pict);
    w->alpha_border_pict = None;
  }
  w->alpha_pict_value = 0xffffffff;

  /* Release the rounded-corner mask/region as well: they are rebuilt on the
     next paint after the window is mapped again. */
  if (w->rounded_mask_picture) {
    XRenderFreePicture(dpy, w->rounded_mask_picture);
    w->rounded_mask_picture = None;
  }
  if (w->rounded_mask_pixmap) {
    XFreePixmap(dpy, w->rounded_mask_pixmap);
    w->rounded_mask_pixmap = None;
  }
  if (w->rounded) {
    XFixesDestroyRegion(dpy, w->rounded);
    w->rounded = None;
  }

  if (w->picture) {
    set_ignore(dpy, NextRequest(dpy));
    XRenderFreePicture(dpy, w->picture);
    w->picture = None;
  }

  if (w->border_size) {
    set_ignore(dpy, NextRequest(dpy));
      XFixesDestroyRegion(dpy, w->border_size);
      w->border_size = None;
  }

  if (w->shadow) {
    shadow_picture_release(dpy, w->shadow);
    w->shadow = None;
  }

  clip_changed = True;
}

/* Keep a copy of the window's visible contents.  The client window is
   usually destroyed before its frame is unmapped, so at fade-out time the
   frame's composite pixmap only contains the bare frame.  Updating this
   snapshot whenever the window repaints preserves the last real contents
   for the fade-out. */
static void
update_fade_snapshot(Display *dpy, win *w, XRectangle *damage) {
  int wd, ht, mw, mh;
  XRenderPictFormat *format;
  XRenderPictureAttributes pa;
  XTransform up = { { { XDoubleToFixed(2.0), 0, 0 },
                      { 0, XDoubleToFixed(2.0), 0 },
                      { 0, 0, XDoubleToFixed(1.0) } } };
  XTransform identity = { { { XDoubleToFixed(1.0), 0, 0 },
                            { 0, XDoubleToFixed(1.0), 0 },
                            { 0, 0, XDoubleToFixed(1.0) } } };

  if (!w->picture || w->a.class == InputOnly || w->a.depth == 0) return;
  if (w->a.map_state != IsViewable || w->destroyed) return;
  /* Only windows that fade need the snapshot. */
  if (!win_type_fade[w->window_type] || w->excluded) return;
  /* Skip fully occluded windows; the snapshot is refreshed once they
     become visible again. */
  if (!w->paint_needed) return;

  win_outer_rect(w, NULL, NULL, &wd, &ht);
  if (wd <= 0 || ht <= 0) return;

  /* Throttle: skip refreshes that come faster than one frame.  The first
     copy and size changes always go through.  Client destruction is caught
     by the DestroyNotify path; a snapshot update that races it cannot
     occur because the throttled damage is not copied at all. */
  {
    struct timespec ts;
    unsigned long long now;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    now = (unsigned long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (w->fade_pixmap && wd == w->fade_w && ht == w->fade_h
        && now - w->last_snap_ms < SNAPSHOT_MIN_INTERVAL_MS) {
      return;
    }
    w->last_snap_ms = now;
  }


  /* Half-resolution snapshot: a quarter of the memory.  It is scaled back
     up when painted (0.5 sampling transform + bilinear, set up below), and
     the content is scaled down on every update (2.0 sampling transform on
     the source).  For a 2x reduction the bilinear filter samples exactly
     at the corner shared by 2x2 source pixels, averaging them. */
  mw = (wd + 1) / 2;
  mh = (ht + 1) / 2;

  if (w->fade_pixmap && (wd != w->fade_w || ht != w->fade_h)) {
    XRenderFreePicture(dpy, w->fade_picture);
    w->fade_picture = None;
    XFreePixmap(dpy, w->fade_pixmap);
    w->fade_pixmap = None;
  }

  if (!w->fade_pixmap) {
    format = w->format;
    if (!format) {
      format = XRenderFindVisualFormat(dpy, w->a.visual);
      w->format = format;
    }
    if (!format) return;
    w->fade_pixmap = XCreatePixmap(dpy, DefaultRootWindow(dpy),
        mw, mh, w->a.depth);
    if (!w->fade_pixmap) return;
    pa.subwindow_mode = IncludeInferiors;
    w->fade_picture = XRenderCreatePicture(
        dpy, w->fade_pixmap, format, CPSubwindowMode, &pa);
    if (!w->fade_picture) {
      XFreePixmap(dpy, w->fade_pixmap);
      w->fade_pixmap = None;
      return;
    }
    w->fade_w = wd;
    w->fade_h = ht;

    /* Scale the snapshot back up to window size when it is painted.  The
       0.25 translation keeps the upscaled image centred on the snapshot
       pixels (sampling uses the picture's own coordinates). */
    {
      XTransform down = { { { XDoubleToFixed(0.5), 0, XDoubleToFixed(0.25) },
                           { 0, XDoubleToFixed(0.5), XDoubleToFixed(0.25) },
                           { 0, 0, XDoubleToFixed(1.0) } } };
      XRenderSetPictureTransform(dpy, w->fade_picture, &down);
      XRenderSetPictureFilter(dpy, w->fade_picture, "bilinear", NULL, 0);
    }
  }

  /* Scale the window contents down into the snapshot.  The source
     transform lasts only for the compositing request below; paint_all's
     own use of w->picture comes later on the wire, after the reset. */
  XRenderSetPictureTransform(dpy, w->picture, &up);
  XRenderSetPictureFilter(dpy, w->picture, "bilinear", NULL, 0);
  if (damage && damage->width > 0 && damage->height > 0
      && (damage->x > 0 || damage->y > 0
          || damage->width < wd || damage->height < ht)) {
    /* Only copy the damaged part of the window into the half-resolution
       snapshot.  Round up the right/bottom edges so a one-pixel damage
       strip still updates the snapshot pixel that covers it. */
    XRectangle sr;
    sr.x = damage->x / 2;
    sr.y = damage->y / 2;
    sr.width = (damage->x + damage->width + 1) / 2 - sr.x;
    sr.height = (damage->y + damage->height + 1) / 2 - sr.y;
    if (sr.x < 0) { sr.width += sr.x; sr.x = 0; }
    if (sr.y < 0) { sr.height += sr.y; sr.y = 0; }
    if (sr.x + sr.width > mw) sr.width = mw - sr.x;
    if (sr.y + sr.height > mh) sr.height = mh - sr.y;
    if (sr.width > 0 && sr.height > 0) {
      XFixesSetRegion(dpy, g_bg_tmp, &sr, 1);
      XFixesSetPictureClipRegion(dpy, w->fade_picture, 0, 0, g_bg_tmp);
      XRenderComposite(dpy, PictOpSrc, w->picture, None, w->fade_picture,
          0, 0, 0, 0, 0, 0, mw, mh);
      XFixesSetPictureClipRegion(dpy, w->fade_picture, 0, 0, None);
    }
  } else {
    XRenderComposite(dpy, PictOpSrc, w->picture, None, w->fade_picture,
        0, 0, 0, 0, 0, 0, mw, mh);
  }
  XRenderSetPictureTransform(dpy, w->picture, &identity);
  XRenderSetPictureFilter(dpy, w->picture, "nearest", NULL, 0);
}

#if HAS_NAME_WINDOW_PIXMAP
static void
unmap_callback(Display *dpy, win *w) {
  finish_unmap_win(dpy, w);
}
#endif

static void
unmap_win(Display *dpy, Window id, Bool fade) {
  win *w = find_win(id);

  if (!w) return;

    /* don't care about properties anymore */
  set_ignore(dpy, NextRequest(dpy));
  XSelectInput(dpy, w->id, 0);

  w->a.map_state = IsUnmapped;
  set_paint_ignore_region_dirty();


#if HAS_NAME_WINDOW_PIXMAP
  if (w->pixmap && fade && win_type_fade[w->window_type] && !w->excluded) {
    /* Freeze the border geometry as a rectangle: the X window may be
       destroyed before the fade ends, and re-querying its shape then
       would produce an invalid region. */
    if (w->border_size) {
      set_ignore(dpy, NextRequest(dpy));
      XFixesDestroyRegion(dpy, w->border_size);
    }
    {
      XRectangle r;
      int x, y, wd, ht;
      win_outer_rect(w, &x, &y, &wd, &ht);
      r.x = x;
      r.y = y;
      r.width = wd;
      r.height = ht;
      w->border_size = XFixesCreateRegion(dpy, &r, 1);
    }
    set_fade(dpy, w, w->opacity * 1.0 / OPAQUE, 0.0,
             fade_out_step, unmap_callback, False, True);
  } else
#endif
    finish_unmap_win(dpy, w);
}

static bool is_gtk_frame_extent(Display *dpy, Window w){
  Atom type;
  int format;
  unsigned long nitems, after;
  unsigned char *data = NULL;
  int result;

  /* Only four values are meaningful; read one extra so an oversized
     property is rejected instead of allocated in full. */
  result = XGetWindowProperty(dpy, w, atom_gtk_frame_extents, 0, 5L,
    false, XA_CARDINAL, &type, &format, &nitems, &after, (unsigned char **)&data);
  if (result == Success && data!=NULL) {
    XFree((void *)data);
    return nitems == 4 && after == 0;
  }
  return false;
}

/* Get the opacity prop from window
   not found: default
   otherwise the value
 */
static unsigned int
get_opacity_prop(Display *dpy, win *w, unsigned int def) {
  Atom actual;
  int format;
  unsigned long n, left;

  unsigned char *data = NULL;
  int result = XGetWindowProperty(
    dpy, w->id, atom_opacity, 0L, 1L, False,
    XA_CARDINAL, &actual, &format, &n, &left, &data);

  if (result == Success && data != NULL) {
    unsigned int i = def;
    if (format == 32 && n >= 1) {
      memcpy(&i, data, sizeof(unsigned int));
    }
    XFree((void *)data);
    return i;
  }

  return def;
}

/*
 * Get the opacity property from the window in a percent format
 * not found: default
 * otherwise: the value
*/

#if CAN_DO_USABLE
static double
get_opacity_percent(Display *dpy, win *w) {
  double def = win_type_opacity[w->window_type];
  unsigned int opacity =
    get_opacity_prop(dpy, w, (unsigned int)(OPAQUE * def));

  return opacity * 1.0 / OPAQUE;
}
#endif

static void
determine_mode(Display *dpy, win *w) {
  int mode;
  XRenderPictFormat *format;

  /* if trans prop == -1 fall back on  previous tests*/

  /* alpha_pict is reused by update_alpha_pict (1x1 mask, refilled). */

  if (w->a.class == InputOnly) {
    format = 0;
  } else {
    format = w->format;
    if (!format) {
      format = XRenderFindVisualFormat(dpy, w->a.visual);
      w->format = format;
    }
  }

  if (format && format->type == PictTypeDirect
      && format->direct.alphaMask) {
    mode = WINDOW_ARGB;
  } else if (w->opacity != OPAQUE) {
    mode = WINDOW_TRANS;
  } else {
    mode = WINDOW_SOLID;
  }

  w->mode = mode;

  if (w->extents) {
    damage_rects_invalidate();
    if (!g_fade_batching)
      add_damage(dpy, w->extents);
  }
}

static void
set_opacity(Display *dpy, win *w, unsigned long opacity) {
  if (fade_trans && !w->excluded) {
    double old_opacity = (double)w->opacity / OPAQUE;
    double target = (double)opacity / OPAQUE;
    fade *f = find_fade(w);

    /* Do not steal the completion callback of a pending unmap/destroy fade.
       Mapped windows (the only ones that deliver property events) have
       either no fade or a plain fade-in with callback == NULL. */
    if (f && f->callback)
      return;

    /* Override the existing fade's target instead of returning early in
       set_fade(): otherwise the new opacity is overwritten by the next
       run_fades() step and the request is lost. */
    w->opacity = opacity;
    set_fade(dpy, w, old_opacity, target,
      fade_out_step, 0, False, True);
  } else {
    int old_mode = w->mode;
    w->opacity = opacity;
    determine_mode(dpy, w);
    if (w->mode != old_mode) w->extents_dirty = True;
    if (w->shadow && (w->mode != WINDOW_SOLID || old_mode != WINDOW_SOLID)) {
      shadow_picture_release(dpy, w->shadow);
      w->shadow = None;
      w->extents_dirty = True;
      win_extents(dpy, w);
    }
  }
  set_paint_ignore_region_dirty();
}


static unsigned int
win_suggest_opacity(win* w, bool* is_userdefined){
  unsigned int default_op = (unsigned int)(win_type_opacity[w->window_type]*OPAQUE);
  unsigned int actual_opacity = get_opacity_prop(g_dpy, w, default_op);
  *is_userdefined = actual_opacity != default_op;
  return actual_opacity;
}


static void
add_win(Display *dpy, Window id, Window prev) {
  win *new;
  win **p;

  /* Keep the invariant that a non-destroyed XID has at most one managed
     node.  Duplicates would stay in the list (win_hash_insert only unlinks
     the stale hash entry) and be painted twice while never being freed. */
  if (unlikely(find_win(id) != NULL))
    return;

  new = calloc(1, sizeof(win));
  if (unlikely(!new)) return;

  if (g_startup_building && g_startup_tail
      && g_startup_tail->id == prev) {
    p = &g_startup_tail->next;
  } else if (prev) {
    for (p = &list; *p; p = &(*p)->next) {
      if ((*p)->id == prev && !(*p)->destroyed)
        break;
    }
  } else {
    p = &list;
  }

  new->id = id;
  set_ignore(dpy, NextRequest(dpy));

  if (unlikely(!XGetWindowAttributes(dpy, id, &new->a))) {
    free(new);
    return;
  }

#if HAS_NAME_WINDOW_PIXMAP
  new->pixmap = None;
#endif
  new->picture = None;
  new->format = (new->a.class == InputOnly) ? NULL :
                XRenderFindVisualFormat(dpy, new->a.visual);
  new->extents_dirty = True;

  if (new->a.class == InputOnly) {
    // we used calloc, so no need to set zeroes
    // new->damage_sequence = 0;
    new->damage = None;
  } else {
    new->damage_sequence = NextRequest(dpy);
    set_ignore(dpy, NextRequest(dpy));
    new->damage = XDamageCreate(dpy, id, XDamageReportNonEmpty);
  }

  new->alpha_pict = None;
  new->alpha_pict_value = 0xffffffff;
  new->alpha_border_pict = None;
  new->border_size = None;
  new->extents = None;
  new->shadow = None;

  // we used calloc, so no need to set zeroes
  // new->shadow_dx = 0;
  // new->shadow_dy = 0;
  // new->shadow_width = 0;
  // new->shadow_height = 0;
  // new->window_type = WINTYPE_UNKNOWN;
  // new->prev_trans = 0;
  // new->left_width = 0;
  // new->right_width = 0;
  // new->top_width = 0;
  // new->bottom_width = 0;
  // new->need_configure = False;
  // new->destroyed = False;
  // new->damaged = 0;
// #if CAN_DO_USABLE
  // new->usable = False;
// #endif

  new->opacity = OPAQUE;

  new->border_clip = None;
  get_frame_extents(new,
    &new->left_width, &new->right_width,
    &new->top_width, &new->bottom_width);

  new->next = *p;
  *p = new;
  win_hash_insert(new);
  if (g_startup_building) g_startup_tail = new;

  if (new->a.map_state == IsViewable) {
    /* Do not fade windows that are already mapped when the compositor
       starts: their first paint would use opacity 0 and a static window
       may never produce the damage that advances the fade.  New windows
       still fade in through map events. */
    map_win(dpy, id, new->damage_sequence - 1, False);
  }
}

static void
set_paint_ignore_region_dirty(void){
  g_paint_ignore_region_is_dirty = True;
}

/* Rebuild the managed list from the X server's current root stacking
   order.  i3 (and other WMs) wrap clients in several unmapped/floating
   helper windows, so trying to mirror ConfigureNotify.above one event at
   a time is fragile and can leave a newly opened window below its parent
   terminal.  XQueryTree returns root children bottom-to-top; walk it in
   reverse to get our top-to-bottom paint order. */
static void
sync_stack_order(Display *dpy) {
  Window rr, parent, *children = NULL;
  unsigned int n = 0, i;
  win *w, **order;
  int m = 0, count = 0, j;

  if (!XQueryTree(dpy, root, &rr, &parent, &children, &n)) return;
  for (w = list; w; w = w->next) count++;

  order = calloc((size_t)n + (size_t)count + 1, sizeof(*order));
  if (!order) {
    if (children) XFree(children);
    return;
  }

  for (i = n; i > 0; i--) {
    w = find_win(children[i - 1]);
    if (!w || w->stack_seen) continue;
    w->stack_seen = True;
    order[m++] = w;
  }
  for (w = list; w; w = w->next) {
    if (w->stack_seen) continue;
    w->stack_seen = True;
    order[m++] = w;
  }

  for (j = 0; j < m; j++) {
    order[j]->next = (j + 1 < m) ? order[j + 1] : NULL;
    order[j]->stack_seen = False;
  }
  list = m ? order[0] : NULL;

  free(order);
  if (children) XFree(children);
}

/* Place w directly below the given sibling in the top-to-bottom list.
   XConfigureEvent.above is the window immediately above w, or None when w
   is at the top of the X stacking order.  The older restack_win() uses
   "above" as the window w should be placed above, which is the opposite
   direction and only fits the CirculateNotify paths. */
static void
restack_win_below(Display *dpy, win *w, Window above) {
  win **prev = &list;
  Window old_above = None;

  (void)dpy;

  /* list is top-to-bottom: the entry that precedes w is the window directly
     above it.  Walk once, remembering both the predecessor and its id. */
  while (*prev && *prev != w) {
    old_above = (*prev)->id;
    prev = &(*prev)->next;
  }
  if (!*prev) return; /* w is not managed */

  if (old_above == above)
    return;

  /* unhook */
  *prev = w->next;

  if (above == None) {
    w->next = list;
    list = w;
    return;
  }

  {
    win **p;
    for (p = &list; *p; p = &(*p)->next) {
      if ((*p)->id == above && !(*p)->destroyed)
        break;
    }
    if (*p) {
      w->next = (*p)->next;
      (*p)->next = w;
    } else {
      /* The sibling may not be managed (e.g. an override-redirect or
         unmapped window).  Falling back to the top is safer than dropping
         the window to the bottom of the stack. */
      w->next = list;
      list = w;
    }
  }
}

void
restack_win(Display *dpy, win *w, Window new_above) {
  Window old_above;

  if (w->next) {
    old_above = w->next->id;
  } else {
    old_above = None;
  }

  if (old_above != new_above) {
    win **prev;

    /* unhook */
    for (prev = &list; *prev; prev = &(*prev)->next) {
      if ((*prev) == w) break;
    }

    *prev = w->next;

    /* rehook */
    for (prev = &list; *prev; prev = &(*prev)->next) {
      if ((*prev)->id == new_above && !(*prev)->destroyed)
        break;
    }

    w->next = *prev;
    *prev = w;
  }
}

static void
do_configure_win(Display *dpy, win* w){
  XConfigureEvent* ce = &w->queue_configure;

  int old_x = w->a.x, old_y = w->a.y;
  w->need_configure = False;
  w->a.x = ce->x;
  w->a.y = ce->y;
  if (w->configure_size_changed) {

#if HAS_NAME_WINDOW_PIXMAP
    if (w->pixmap) {
      XFreePixmap(dpy, w->pixmap);
      w->pixmap = None;
      if (w->picture) {
        XRenderFreePicture(dpy, w->picture);
        w->picture = None;
      }
    }
#endif

    if (w->shadow) {
      shadow_picture_release(dpy, w->shadow);
      w->shadow = None;
    }
  }

  w->a.width = ce->width;
  w->a.height = ce->height;
  w->a.border_width = ce->border_width;

  if (w->configure_size_changed) {
    if (!w->excluded) {
      update_rounded_region(dpy, w);
      update_rounded_mask(dpy, w);
    }
    /* The window shape follows the size; rebuilt on the next paint. */
    if (w->border_size) {
      set_ignore(dpy, NextRequest(dpy));
      XFixesDestroyRegion(dpy, w->border_size);
      w->border_size = None;
    }
  } else if (ce->x != old_x || ce->y != old_y) {
    /* Only moved: shift the cached regions instead of rebuilding them. */
    if (w->rounded) {
      XFixesTranslateRegion(dpy, w->rounded, ce->x - old_x, ce->y - old_y);
    }
    if (w->border_size) {
      XFixesTranslateRegion(dpy, w->border_size, ce->x - old_x, ce->y - old_y);
    }
  }

  if (w->a.map_state != IsUnmapped
#if CAN_DO_USABLE
    && w->usable
#endif
      ) {
    // both, the old and new window position/size are damaged.
    damage_rects_invalidate();
    if (likely(w->extents != None)) {
      add_damage(dpy, w->extents);
    }
    add_damage(dpy, win_extents(dpy, w));
  }

  clip_changed = True;
  w->extents_dirty = True;
  w->a.override_redirect = ce->override_redirect;
  w->configure_size_changed = false;
  set_paint_ignore_region_dirty();
}

Bool g_configure_needed = False;

static void
handle_ConfigureNotify(Display *dpy, XConfigureEvent *ce) {
  win *w = find_win(ce->window);

  if (unlikely(!w)) {
    if (ce->window == root) {
      if (root_buffer) {
        /* Requests are processed in order, so the pending paint/Present
           requests complete before this free; no blocking XSync needed. */
        XRenderFreePicture(dpy, root_buffer);
        root_buffer = None;
      }
      if (root_pixmap != None) {
        XFreePixmap(dpy, root_pixmap);
        root_pixmap = None;
      }
      root_width = ce->width;
      root_height = ce->height;
      /* Repaint the whole new screen instead of waiting for a root Expose,
         which may be absent (or may not cover the enlarged area). */
      {
        XRectangle r = { .x = 0, .y = 0,
                         .width = root_width, .height = root_height };
        damage_rects_invalidate();
        XFixesSetRegion(dpy, g_xregion_tmp, &r, 1);
        add_damage(dpy, g_xregion_tmp);
      }
      clip_changed = True;
      set_paint_ignore_region_dirty();
    }
    return;
  }
  {
    Bool stack_changed = (w->queue_configure.above != ce->above);
    // save the configure event for later. While on the one hand, we're only
    // interested in the final position and size (after timeout), a change in size
    // invalidates the pixmap, so remember any resize event.
    g_configure_needed = True;
    if (stack_changed) {
      if (!fades)
        sync_stack_order(dpy);
      else
        restack_win_below(dpy, w, ce->above);
    }
  }
  w->need_configure = True;
  if (w->a.width != ce->width || w->a.height != ce->height
      || w->a.border_width != ce->border_width) {
    w->configure_size_changed = true;
  }

  w->queue_configure = *ce;

  // w->a.override_redirect = ce->override_redirect;
}

static void
circulate_win(Display *dpy, XCirculateEvent *ce) {
  win *w = find_win(ce->window);
  Window new_above;

  if (!w) return;

  if (ce->place == PlaceOnTop) {
    win *top = list;
    while (top && top->destroyed) top = top->next;
    /* Already on top (or nothing else is managed): nothing to do.  Without
       this, restack_win() would unhook w and then never find new_above,
       inserting it at the bottom. */
    if (!top || top == w) return;
    new_above = top->id;
  } else {
    new_above = None;
  }

  if (fades)
    restack_win(dpy, w, new_above);
  else
    sync_stack_order(dpy);
  clip_changed = True;
}

static void
finish_destroy_win(Display *dpy, Window id) {
  win **prev, *w;

  for (prev = &list; (w = *prev); prev = &w->next) {
    if (w->id == id && w->destroyed) {
      finish_unmap_win(dpy, w);
      *prev = w->next;

      if (w->alpha_pict) {
        alpha_picture_release(dpy, w->alpha_pict);
        w->alpha_pict = None;
      }

      if (w->alpha_border_pict) {
        XRenderFreePicture(dpy, w->alpha_border_pict);
        w->alpha_border_pict = None;
      }

      if (w->shadow_pict) {
        XRenderFreePicture(dpy, w->shadow_pict);
        w->shadow_pict = None;
      }

      /* fix leak, from freedesktop repo */
      if (w->shadow) {
        shadow_picture_release(dpy, w->shadow);
        w->shadow = None;
      }

      if (w->damage != None) {
        set_ignore(dpy, NextRequest(dpy));
        XDamageDestroy(dpy, w->damage);
        w->damage = None;
      }

      cleanup_fade(dpy, w);

      if (w->border_clip) {
        XFixesDestroyRegion(dpy, w->border_clip);
        w->border_clip = None;
      }
      if(w->extents){
        XFixesDestroyRegion(dpy, w->extents);
        w->extents = None;
      }
      if (w->pending_damage_region) {
        XFixesDestroyRegion(dpy, w->pending_damage_region);
        w->pending_damage_region = None;
      }
      win_hash_remove(w);
      free(w);
      break;
    }
  }
}

#if HAS_NAME_WINDOW_PIXMAP
static void
destroy_callback(Display *dpy, win *w) {
  finish_destroy_win(dpy, w->id);
}
#endif

static void
destroy_win(Display *dpy, Window id, Bool fade) {
  win *w = find_win(id);

  if (w) w->destroyed = True;

  set_paint_ignore_region_dirty();

#if HAS_NAME_WINDOW_PIXMAP
  if (w && w->pixmap && fade && win_type_fade[w->window_type] && !w->excluded) {
    set_fade(dpy, w, w->opacity * 1.0 / OPAQUE,
      0.0, fade_out_step, destroy_callback,
      False, True);
  } else
#endif
  {
    finish_destroy_win(dpy, id);
  }
}


static void
damage_win(Display *dpy, XDamageNotifyEvent *de) {
  win *w = find_win(de->drawable);

  if (unlikely(!w)) return;

#if CAN_DO_USABLE
  if (!w->usable) {
    if (w->damage_bounds.width == 0 || w->damage_bounds.height == 0) {
      w->damage_bounds = de->area;
    } else {
      if (de->area.x < w->damage_bounds.x) {
        w->damage_bounds.width += (w->damage_bounds.x - de->area.x);
        w->damage_bounds.x = de->area.x;
      }
      if (de->area.y < w->damage_bounds.y) {
        w->damage_bounds.height += (w->damage_bounds.y - de->area.y);
        w->damage_bounds.y = de->area.y;
      }
      if (de->area.x + de->area.width
          > w->damage_bounds.x + w->damage_bounds.width) {
        w->damage_bounds.width =
          de->area.x + de->area.width - w->damage_bounds.x;
      }
      if (de->area.y + de->area.height
          > w->damage_bounds.y + w->damage_bounds.height) {
        w->damage_bounds.height =
          de->area.y + de->area.height - w->damage_bounds.y;
      }
    }


    if (w->damage_bounds.x <= 0
        && w->damage_bounds.y <= 0
        && w->a.width <= w->damage_bounds.x + w->damage_bounds.width
        && w->a.height <= w->damage_bounds.y + w->damage_bounds.height) {
      clip_changed = True;
      if (win_type_fade[w->window_type]) {
        set_fade(dpy, w, 0, get_opacity_percent(dpy, w),
                 fade_in_step, 0, True, True);
      }
      w->usable = True;
    }
  }

  if (w->usable)
#endif
  {
    queue_damage(dpy, w, &de->area);
    if (w->picture) update_fade_snapshot(dpy, w, &de->area);
  }

  if (!g_damage_rects_disabled) {
    if (!g_damage_rects_valid) {
      g_ndamage_rects = 0;
      g_damage_rects_valid = True;
    }
    if (g_ndamage_rects < MAX_DAMAGE_RECTS) {
      g_damage_rects[g_ndamage_rects].x =
        de->area.x + w->a.x + w->a.border_width;
      g_damage_rects[g_ndamage_rects].y =
        de->area.y + w->a.y + w->a.border_width;
      g_damage_rects[g_ndamage_rects].width = de->area.width;
      g_damage_rects[g_ndamage_rects].height = de->area.height;
      g_ndamage_rects++;
    } else {
      /* Too many rectangles: fall back to no client-side filtering rather
         than growing the array or scanning hundreds of rectangles. */
      g_damage_rects_valid = False;
      g_damage_rects_disabled = True;
    }
  }
}

static void
damage_rects_invalidate(void) {
  g_damage_rects_valid = False;
  g_ndamage_rects = 0;
  g_damage_rects_disabled = True;
}

static int
error(Display *dpy, XErrorEvent *ev) {
  int o;
  const char *name = "Unknown";

  if (should_ignore(dpy, ev->serial)) {
    return 0;
  }

  if (ev->request_code == composite_opcode
      && ev->minor_code == X_CompositeRedirectSubwindows) {
    fprintf(stderr, "Another composite manager is already running\n");
    exit(1);
  }

  o = ev->error_code - xfixes_error;
  switch (o) {
    case BadRegion:
      name = "BadRegion";
      break;
    default:
      break;
  }

  o = ev->error_code - damage_error;
  switch (o) {
    case BadDamage:
      name = "BadDamage";
      break;
    default:
      break;
  }

  o = ev->error_code - render_error;
  switch (o) {
    case BadPictFormat:
      name ="BadPictFormat";
      break;
    case BadPicture:
      name ="BadPicture";
      break;
    case BadPictOp:
      name ="BadPictOp";
      break;
    case BadGlyphSet:
      name ="BadGlyphSet";
      break;
    case BadGlyph:
      name ="BadGlyph";
      break;
    default:
      break;
  }

  fprintf(stderr, "error %d (%s) request %d minor %d serial %lu\n",
      ev->error_code, name, ev->request_code,
      ev->minor_code, ev->serial);

/*  abort();      this is just annoying to most people */
  return 0;
}

static void
expose_root(Display *dpy, Window root, XRectangle *rects, int nrects) {
  XFixesSetRegion(dpy, g_xregion_tmp, rects, nrects);
  damage_rects_invalidate();
  add_damage(dpy, g_xregion_tmp);
}

#if DEBUG_EVENTS
static int
ev_serial(XEvent *ev) {
  if ((ev->type & 0x7f) != KeymapNotify) {
    return ev->xany.serial;
  }
  return NextRequest(ev->xany.display);
}

static char *
ev_name(XEvent *ev) {
  static char buf[128];
  // what?? switch (ev->type & 0x7f) {
  switch (ev->type) {
    case FocusIn:
      return "FocusIn";
    case FocusOut:
      return "FocusOut";
    case CreateNotify:
      return "CreateNotify";
    case ConfigureNotify:
      return "ConfigureNotify";
    case DestroyNotify:
      return "DestroyNotify";
    case Expose:
      return "Expose";
    case MapNotify:
      return "Map";
    case UnmapNotify:
      return "Unmap";
    case ReparentNotify:
      return "Reparent";
    case CirculateNotify:
      return "Circulate";
    case PropertyNotify:
      return "PropertyNotify";
    default:
      if (ev->type == damage_event + XDamageNotify) {
        return "Damage";
      }
      sprintf(buf, "Event %d", ev->type);
      return buf;
  }
}

static Window
ev_window(XEvent *ev) {
  switch (ev->type) {
    case Expose:
      return ev->xexpose.window;
    case MapNotify:
      return ev->xmap.window;
    case UnmapNotify:
      return ev->xunmap.window;
    case ReparentNotify:
      return ev->xreparent.window;
    case CirculateNotify:
      return ev->xcirculate.window;
    default:
      if (ev->type == damage_event + XDamageNotify) {
        return ((XDamageNotifyEvent *)ev)->drawable;
      }
      return 0;
  }
}
#endif

/* Parse a floating point option and clamp it to [0,1].  Invalid values
   (including NaN/infinity) fall back to the supplied default. */
static double
parse_unit_double(const char *arg, double fallback) {
  char *end;
  double v = strtod(arg, &end);
  if (end == arg || *end != '\0' || !isfinite(v)) return fallback;
  return normalize_d(v);
}

static int
parse_shadow_radius(const char *arg) {
  char *end;
  long r = strtol(arg, &end, 10);
  if (end == arg || *end != '\0' || r < 0) return 12;
  if (r > MAX_SHADOW_RADIUS) return MAX_SHADOW_RADIUS;
  return (int)r;
}

/* Parse a plain integer option, clamping to [min, max].  Malformed values
   (including overflow) fall back to the supplied default. */
static int
parse_int_arg(const char *arg, int fallback, int min, int max) {
  char *end;
  long v;

  errno = 0;
  v = strtol(arg, &end, 10);
  if (end == arg || *end != '\0' || errno == ERANGE) return fallback;
  if (v < min) return min;
  if (v > max) return max;
  return (int)v;
}

void
usage(char *program, int exitcode) {
  fprintf(stderr, "%s v%s\n", program, LITECOMPMGR_VERSION);
  fprintf(stderr, "usage: %s [options]\n", program);

  fprintf(stderr,
      "Options\n"
      "    -d display\n"
      "    Which display should be managed\n"
      "    -r radius\n"
      "    The blur radius for shadows. (default 12)\n"
      "    -o opacity\n"
      "    The translucency for shadows. (default .75)\n"
      "    -l left-offset\n"
      "    The left offset for shadows. (default -15)\n"
      "    -t top-offset\n"
      "    The top offset for shadows. (default -15)\n"
      "    -I fade-in-step\n"
      "    Opacity change between steps while fading in. (default 0.08)\n"
      "    -O fade-out-step\n"
      "    Opacity change between steps while fading out. (default 0.08)\n"
      "    -D fade-delta-time\n"
      "    The time between steps in a fade in milliseconds. (default 32)\n"
      "    -m opacity\n"
      "    The opacity for menus. (default 1.0)\n"
      "    -c\n"
      "    Enabled client-side shadows on windows.\n"
      "    -C\n"
      "    Avoid drawing shadows on dock/panel windows.\n"
      "    -f\n"
      "    Fade windows in/out when opening/closing.\n"
      "    -F\n"
      "    Fade windows during opacity changes.\n"
      "    -i opacity\n"
      "    Opacity of inactive windows. (0.1 - 1.0)\n"
      "    -e opacity\n"
      "    Opacity of window titlebars and borders. (0.1 - 1.0)\n"
      "    -R radius\n"
      "    The radius for rounded window corners. (default 8, 0 disables)\n"
      "    --corner-radius radius\n"
      "    Same as -R.\n"
      "    -S\n"
      "    Enable synchronous operation (for debugging).\n"
      "    --shadow-red value\n"
      "    Red color value of shadow (0.0 - 1.0, defaults to 0).\n"
      "    --shadow-green value\n"
      "    Green color value of shadow (0.0 - 1.0, defaults to 0).\n"
      "    --shadow-blue value\n"
      "    Blue color value of shadow (0.0 - 1.0, defaults to 0).\n"
      "    --exclude-class=class\n"
      "    Disable all effects for windows whose WM_CLASS matches.\n"
      "    May be given multiple times.\n"
      "    -h, --help\n"
      "    Show this help.\n"
  );
  fprintf(stderr, "\n");

  exit(exitcode);
}

static Bool
register_cm (Display *dpy)
{
  Window w;
  Atom a;
  static char net_wm_cm[] = "_NET_WM_CM_Sxx";

  snprintf (net_wm_cm, sizeof (net_wm_cm), "_NET_WM_CM_S%d", g_screen);
  a = XInternAtom (dpy, net_wm_cm, False);
  w = XGetSelectionOwner (dpy, a);
  if (w != None) {
    XTextProperty tp;
    char **strs;
    int count;
    Atom winNameAtom = XInternAtom (dpy, "_NET_WM_NAME", False);

    if (!XGetTextProperty (dpy, w, &tp, winNameAtom) &&
        !XGetTextProperty (dpy, w, &tp, XA_WM_NAME))
    {
      fprintf (stderr,
         "Another composite manager is already running (0x%lx)\n",
         (unsigned long) w);
      return False;
    }
    if (XmbTextPropertyToTextList (dpy, &tp, &strs, &count) == Success)
    {
      fprintf (stderr,
         "Another composite manager is already running (%s)\n", strs[0]);
      XFreeStringList (strs);
    }
    XFree (tp.value);
    return False;
  }

  w = XCreateSimpleWindow (dpy, RootWindow (dpy, g_screen), 0, 0, 1, 1, 0, None,
          None);

  Xutf8SetWMProperties (dpy, w, "litecompmgr", "litecompmgr", NULL, 0, NULL, NULL,
      NULL);

  XSetSelectionOwner (dpy, a, w, 0);
  return True;
}

static void run_configures(Display *dpy){
  win *w;
  for (w = list; w; w = w->next) {
    if (w->need_configure && !w->destroyed){
      do_configure_win(dpy, w);
    }
  }
}

static long long g_last_paint_ms;

static void
do_paint(Display *dpy){
   paint_all(dpy, all_damage);
   XFlush(dpy);
   g_last_paint_ms = get_time_in_milliseconds();
   all_damage_is_dirty = False;
   clip_changed = False;
}

static Bool configure_timer_started = False;
static long long configure_time = 0;

/// When a window is moved, or resized, a lot of ConfigureNotify events
/// occur. However, painting and Xsyncing of complex windows, e.g.
/// web-browser contents, may introduce a considerable lag. Therefore, for each
/// window, we cache the "latest" configure event and paint the events after
/// some timeout. On the other hand, we want to handle other events, especially
/// damage events, as fast as possible, so we do not timeout in this case.
static void
check_paint(Display *dpy){
  if(unlikely(g_configure_needed)){
    const int EVERY_MILISEC = CONFIGURE_MIN_INTERVAL_MS;
    if(!configure_timer_started){
      // Not strictly necessary to paint now, but until we run, the
      // configured window has already been moving/resizing for a (short)
      // while, so give early feedback to the user.
      run_configures(dpy);
      do_paint(dpy);
      configure_timer_started = True;
      configure_time = get_time_in_milliseconds() + EVERY_MILISEC;
    } else {
      long long delta;
      delta = get_time_in_milliseconds() - configure_time;
      if (delta < EVERY_MILISEC){
        return;
      }
      g_configure_needed = False;
      configure_timer_started = False;
      run_configures(dpy);
      do_paint(dpy);
    }
  } else {
    if(likely(all_damage_is_dirty)
       && get_time_in_milliseconds() - g_last_paint_ms
          >= PAINT_MIN_INTERVAL_MS) {
      do_paint(dpy);
    }
  }
}


int
main(int argc, char **argv) {
  static const struct option longopt[] = {
    { "shadow-red", required_argument, NULL, 0 },
    { "shadow-green", required_argument, NULL, 0 },
    { "shadow-blue", required_argument, NULL, 0 },
    { "help", no_argument, NULL, 0 },
    { "corner-radius", required_argument, NULL, 'R' },
    { "exclude-class", required_argument, NULL, 0 },
    { 0, 0, 0, 0 },
  };

  XEvent ev;
  Window root_return, parent_return;
  Window *children = NULL;
  unsigned int nchildren = 0;
  int i;
  XRectangle *expose_rects = 0;
  int size_expose = 0;
  int n_expose = 0;
  struct pollfd ufd;
  int p;
  int composite_major = 0, composite_minor = 0;
  char *display = 0;
  int o;
  int longopt_idx;
  Bool no_dock_shadow = False;
  clock_gettime(CLOCK_MONOTONIC, &_program_start_time);

  if(!event_init()){
    exit(1);
  }

  for (i = 0; i < NUM_WINTYPES; ++i) {
    win_type_fade[i] = False;
    win_type_shadow[i] = False;
    win_type_opacity[i] = 1.0;
  }

  while ((o = getopt_long(argc, argv, "D:I:O:R:d:r:o:m:l:t:i:e:schnfFCaS",
                          longopt, &longopt_idx)) != -1) {
    switch (o) {
       // Long options
      case 0:
        switch (longopt_idx) {
          case 0: shadow_red = parse_unit_double(optarg, 0.0); break;
          case 1: shadow_green = parse_unit_double(optarg, 0.0); break;
          case 2: shadow_blue = parse_unit_double(optarg, 0.0); break;
          case 3: usage(argv[0], 0); break;
          case 5: add_exclude_class(optarg); break;
          default:
            fprintf(stderr, "Bug, unhandeled longopt_idx %d\n", longopt_idx);
            exit(2);
        }
        break;
      // Short options
      case 'd':
        display = optarg;
        break;
      case 'D':
        fade_delta = parse_int_arg(optarg, fade_delta, 1, 60000);
        break;
      case 'I':
        fade_in_step = parse_unit_double(optarg, 0.08);
        if (fade_in_step <= 0) {
          fade_in_step = 0.01;
        }
        break;
      case 'O':
        fade_out_step = parse_unit_double(optarg, 0.08);
        if (fade_out_step <= 0) {
          fade_out_step = 0.01;
        }
        break;
      case 'c':
        for (i = 1; i < NUM_WINTYPES; ++i) {
          win_type_shadow[i] = True;
        }
        win_type_shadow[WINTYPE_DESKTOP] = False;
        break;
      case 'h': usage(argv[0], 0); break;
      case 'C':
        no_dock_shadow = True;
        break;
      case 'm':
        win_type_opacity[WINTYPE_MENU] =
          parse_unit_double(optarg, 1.0);
        win_type_opacity[WINTYPE_DROPDOWN_MENU] =
          parse_unit_double(optarg, 1.0);
        win_type_opacity[WINTYPE_POPUP_MENU] =
          parse_unit_double(optarg, 1.0);
        break;
      case 'f':
        for (i = 1; i < NUM_WINTYPES; ++i) {
          win_type_fade[i] = True;
        }
        break;
      case 'F':
        fade_trans = True;
        break;
      case 'S':
        synchronize = True;
        break;
      case 'r':
        shadow_radius = parse_shadow_radius(optarg);
        break;
      case 'o':
        shadow_opacity = parse_unit_double(optarg, .75);
        break;
      case 'l':
        shadow_offset_x = parse_int_arg(optarg, shadow_offset_x,
                                        -32768, 32767);
        break;
      case 't':
        shadow_offset_y = parse_int_arg(optarg, shadow_offset_y,
                                        -32768, 32767);
        break;
      case 'i':
        inactive_opacity = parse_unit_double(optarg, 0.0);
        break;
      case 'e':
        frame_opacity = parse_unit_double(optarg, 0.0);
        break;
      case 'R':
        corner_radius = parse_int_arg(optarg, corner_radius,
                                      0, MAX_CORNER_RADIUS);
        break;
      case 'n':
      case 'a':
      case 's':
        fprintf(stderr, "Warning: "
          "-n, -a, and -s have been removed.\n");
        break;
      default:
        usage(argv[0], 1);
        break;
    }
  }

  if (no_dock_shadow) {
    win_type_shadow[WINTYPE_DOCK] = False;
  }

  dpy = XOpenDisplay(display);
  if (!dpy) {
    fprintf(stderr, "Can't open display\n");
    exit(1);
  }
  g_dpy = dpy;

  present_conn = XGetXCBConnection(dpy);
  if (present_conn) {
    const xcb_query_extension_reply_t *pext =
      xcb_get_extension_data(present_conn, &xcb_present_id);
    if (pext && pext->present) {
      xcb_present_query_version_cookie_t vc =
        xcb_present_query_version(present_conn, 1, 0);
      xcb_present_query_version_reply_t *vr =
        xcb_present_query_version_reply(present_conn, vc, NULL);
      if (vr) {
        present_available = (vr->major_version >= 1);
        free(vr);
      }
    }
  }

  XSetErrorHandler(error);
  if (synchronize) {
    XSynchronize(dpy, 1);
  }

  g_screen = DefaultScreen(dpy);
  root = RootWindow(dpy, g_screen);

  if (!XRenderQueryExtension(dpy, &render_event, &render_error)) {
    fprintf(stderr, "No render extension\n");
    exit(1);
  }

  if (!XQueryExtension(dpy, COMPOSITE_NAME, &composite_opcode,
                       &composite_event, &composite_error)) {
    fprintf(stderr, "No composite extension\n");
    exit(1);
  }

  if (!XCompositeQueryVersion(dpy, &composite_major, &composite_minor)) {
    fprintf(stderr, "Cannot query composite extension version\n");
    exit(1);
  }

#if HAS_NAME_WINDOW_PIXMAP
  if (composite_major > 0 || composite_minor >= 2) {
    has_name_pixmap = True;
  }
#endif

  if (!XDamageQueryExtension(dpy, &damage_event, &damage_error)) {
    fprintf(stderr, "No damage extension\n");
    exit(1);
  }

  if (!XFixesQueryExtension(dpy, &xfixes_event, &xfixes_error)) {
    fprintf(stderr, "No XFixes extension\n");
    exit(1);
  }

  if(! register_cm(dpy))
    exit(1);


  /* get atoms */
  atom_opacity = XInternAtom(dpy,
    "_NET_WM_WINDOW_OPACITY", False);
  atom_win_type = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE", False);
  atom_wm_class = XInternAtom(dpy,
    "WM_CLASS", False);
  root_bg_atoms[0] = XInternAtom(dpy, "_XROOTPMAP_ID", False);
  root_bg_atoms[1] = XInternAtom(dpy, "_XSETROOT_ID", False);
  root_bg_atoms[2] = None;
  atom_pixmap = XInternAtom(dpy,
    "PIXMAP", False);
  atom_wm_state = XInternAtom(dpy,
    "WM_STATE", False);
  atom_net_frame_extents = XInternAtom(dpy,
    "_NET_FRAME_EXTENTS", False);
  atom_gtk_frame_extents = XInternAtom(dpy,
    "_GTK_FRAME_EXTENTS", False);
  atom_net_wm_state = XInternAtom(dpy,
    "_NET_WM_STATE", False);
  atom_net_wm_state_hidden = XInternAtom (dpy,
    "_NET_WM_STATE_HIDDEN", False);
  atom_net_wm_state_focused = XInternAtom (dpy,
    "_NET_WM_STATE_FOCUSED", False);
  atom_net_active_window = XInternAtom (dpy,
    "_NET_ACTIVE_WINDOW", False);
  win_type[WINTYPE_DESKTOP] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_DESKTOP", False);
  win_type[WINTYPE_DOCK] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_DOCK", False);
  win_type[WINTYPE_TOOLBAR] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_TOOLBAR", False);
  win_type[WINTYPE_MENU] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_MENU", False);
  win_type[WINTYPE_UTILITY] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_UTILITY", False);
  win_type[WINTYPE_SPLASH] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_SPLASH", False);
  win_type[WINTYPE_DIALOG] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_DIALOG", False);
  win_type[WINTYPE_NORMAL] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_NORMAL", False);
  win_type[WINTYPE_DROPDOWN_MENU] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", False);
  win_type[WINTYPE_POPUP_MENU] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_POPUP_MENU", False);
  win_type[WINTYPE_TOOLTIP] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_TOOLTIP", False);
  win_type[WINTYPE_NOTIFY] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_NOTIFICATION", False);
  win_type[WINTYPE_COMBO] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_COMBO", False);
  win_type[WINTYPE_DND] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_DND", False);

  gaussian_map = make_gaussian_map(dpy, shadow_radius);
  if (!gaussian_map) {
    fprintf(stderr, "Cannot create gaussian map\n");
    exit(1);
  }
  presum_gaussian(gaussian_map);

  if(!root_init()){
    exit(1);
  }

  black_picture = solid_picture(dpy, True, 1, 0, 0, 0);
  if (!black_picture) {
    fprintf(stderr, "Cannot create solid picture\n");
    exit(1);
  }

  // Allow for user-defined shadow color:
  shadow_tint_picture = solid_picture(dpy, True, 1,
      shadow_red, shadow_green, shadow_blue);
  if (!shadow_tint_picture) {
    fprintf(stderr, "Cannot create shadow tint picture; shadows disabled\n");
  }

  init_corner_templates(dpy);

  all_damage = XFixesCreateRegion(dpy, 0, 0);
  g_fade_damage = XFixesCreateRegion(dpy, 0, 0);
  all_damage_is_dirty = False;
  g_xregion_tmp = XFixesCreateRegion(dpy, 0, 0);
  g_saved_damage = XFixesCreateRegion(dpy, 0, 0);
  g_bg_region = XFixesCreateRegion(dpy, 0, 0);
  g_bg_tmp = XFixesCreateRegion(dpy, 0, 0);
  if (!all_damage || !g_fade_damage || !g_xregion_tmp || !g_saved_damage
      || !g_bg_region || !g_bg_tmp) {
    fprintf(stderr, "Cannot create XFixes regions\n");
    exit(1);
  }

  clip_changed = True;
  XGrabServer(dpy);

  XCompositeRedirectSubwindows(
    dpy, root, CompositeRedirectManual);

  XSelectInput(dpy, root,
    SubstructureNotifyMask
    | ExposureMask
    | StructureNotifyMask
    | PropertyChangeMask);

  if (!XQueryTree(dpy, root, &root_return,
      &parent_return, &children, &nchildren)) {
    fprintf(stderr, "Cannot query root window children\n");
    exit(1);
  }

  g_startup_building = True;
  for (i = 0; i < (int)nchildren; i++) {
    add_win(dpy, children[i], i ? children[i-1] : None);
  }
  g_startup_building = False;
  g_startup_tail = NULL;

  XFree(children);

  XUngrabServer(dpy);

  ufd.fd = ConnectionNumber(dpy);
  ufd.events = POLLIN;

  {
    XRectangle root_rect = { .x=0, .y=0,
                             .width=root_width , .height=root_height };
    XFixesSetRegion(dpy, g_xregion_tmp, &root_rect, 1);
    paint_all(dpy, g_xregion_tmp);
    XFlush(dpy);
  }

  for (;;) {
    /*    dump_wins(); */
    do {
      if (!QLength(dpy)) {
        long long timeout = (configure_timer_started) ? CONFIGURE_MIN_INTERVAL_MS : fade_timeout();
        if (all_damage_is_dirty) {
          long long remain = PAINT_MIN_INTERVAL_MS
              - (get_time_in_milliseconds() - g_last_paint_ms);
          if (remain < 0) remain = 0;
          if (timeout < 0 || remain < timeout) timeout = remain;
        }
        if (timeout > INT_MAX) timeout = INT_MAX;
        {
          int pr = poll(&ufd, 1, (int)timeout);
          if (unlikely(pr < 0)) {
            if (errno == EINTR) {
              /* A signal interrupted the wait.  Do not block in
                 XNextEvent: there may be damage waiting to be painted. */
              if (fades) {
                run_fades(dpy);
              }
              check_paint(dpy);
              break;
            }
            usleep(1000);
            continue;
          }
          if (unlikely(pr == 0)) {
            if (fades) {
              run_fades(dpy);
            }
            check_paint(dpy);
            break;
          }
          /* poll() may wake for a protocol reply that Xlib consumes without
             producing an event.  Calling XNextEvent() then blocks until the
             next real event, which stops fade timers.  Only enter the event
             path when XPending() actually has an event queued. */
          if (XPending(dpy) == 0) {
            if (fades && fade_timeout() == 0) {
              run_fades(dpy);
            }
            check_paint(dpy);
            continue;
          }
        }
      }

      XNextEvent(dpy, &ev);

      if (likely((ev.type & 0x7f) != KeymapNotify)) {
        discard_ignore(dpy, ev.xany.serial);
      }

#if DEBUG_EVENTS
      fprintf(stderr, "event %s serial 0x%08x window 0x%08lx\n",
          ev_name(&ev), ev_serial(&ev), ev_window(&ev));
#endif

      switch (ev.type) {
        case FocusIn: {
          if (!inactive_opacity) break;

          // stop focusing windows the cursor is over.
          // with this, windows dont focus right after being
          // deiconified, this needs to be fixed by blocking
          // the right kind of FocusOut event
          if (ev.xfocus.detail == NotifyPointer) break;

          win *fw = find_win(ev.xfocus.window);
          if (IS_NORMAL_WIN(fw) && ! fw->userdefined_opacity) {
            set_opacity(dpy, fw, OPAQUE);
          }
          break;
        }
        case FocusOut: {
          if (!inactive_opacity) break;

          // this fixes deiconify refocus
          // need != notifygrab here otherwise windows wont
          // lower opacity when grabbed for dragging
          if (ev.xfocus.mode != NotifyGrab
              && ev.xfocus.detail == NotifyVirtual) break;

          win *fw = find_win(ev.xfocus.window);
          if (IS_NORMAL_WIN(fw) && ! fw->userdefined_opacity) {
            set_opacity(dpy, fw, INACTIVE_OPACITY);
          }
          break;
        }
        case CreateNotify:
          /* Only manage top-level windows (direct children of root); the
             substructure events of our frames also report client windows. */
          if (ev.xcreatewindow.parent == root) {
            add_win(dpy, ev.xcreatewindow.window, 0);
          }
          break;
        case ConfigureNotify:
          handle_ConfigureNotify(dpy, &ev.xconfigure);
          break;
        case DestroyNotify: {
          win *parent = find_win(ev.xdestroywindow.event);
          if (parent && parent->id != ev.xdestroywindow.window) {
            parent->content_gone = True;
          }
          destroy_win(dpy, ev.xdestroywindow.window, True);
          break;
        }
        case MapNotify: {
          /* A window that was already viewable when it was discovered and
             added (fast create+map) was initialized by add_win; re-running
             the map path would restart its fade from zero. */
          win *mw = find_win(ev.xmap.window);
          if (mw && mw->a.map_state != IsViewable) {
            map_win(dpy, ev.xmap.window, ev.xmap.serial, True);
          }
          break;
        }
        case UnmapNotify:
          unmap_win(dpy, ev.xunmap.window, True);
          break;
        case ReparentNotify:
          // Reparent for instance occurs, when the window manager restarts. In the
          // process, events we registered for previously are lost. Events for toplevel
          // windows, as well as PropertyChange events for non-toplevel clients are
          // re-registered in add_win. However, *afterwards* the client may be reparented
          // *again*, from root to its corresponding toplevel window. Thus, we have to
          // register client events again!
          // Note that currently we do NOT check for "stale" window states. Possibly,
          // a hidden window where the client is reparented may remain hidden.
          // I did not see this in pracice though, since we take the _NET_WM_STATE_HIDDEN
          // from the client window and the client *should* be tied to its toplevel window.
          if (ev.xreparent.event == root && ev.xreparent.parent == root) {
            add_win(dpy, ev.xreparent.window, 0);
          } else {
            add_damage_if_hidden_changed(ev.xreparent.window, true);
            // FIXME: we only manage toplevel windows, so does this EVER fire?
            destroy_win(dpy, ev.xreparent.window, True);
          }
          break;
        case CirculateNotify:
          circulate_win(dpy, &ev.xcirculate);
          break;
        case Expose:
          if (ev.xexpose.window == root) {
            int more = ev.xexpose.count + 1;
            if (size_expose + more > 65536) {
              /* A pathological Expose burst: drop it instead of growing
                 without bound. */
              n_expose = 0;
              break;
            }
            if (n_expose == size_expose) {
              XRectangle *tmp;
              int new_size = size_expose + more;
              tmp = realloc(expose_rects,
                (size_t)new_size * sizeof(*tmp));
              if (!tmp) {
                fprintf(stderr,
                  "litecompmgr: out of memory collecting Expose rects\n");
                free(expose_rects);
                expose_rects = NULL;
                size_expose = 0;
                n_expose = 0;
                break;
              }
              expose_rects = tmp;
              size_expose = new_size;
            }
            expose_rects[n_expose].x = ev.xexpose.x;
            expose_rects[n_expose].y = ev.xexpose.y;
            expose_rects[n_expose].width = ev.xexpose.width;
            expose_rects[n_expose].height = ev.xexpose.height;
            n_expose++;
            if (ev.xexpose.count == 0) {
              expose_root(dpy, root, expose_rects, n_expose);
              n_expose = 0;
              free(expose_rects);
              expose_rects = NULL;
              size_expose = 0;
            }
          }
          break;
        case PropertyNotify:
          for (p = 0; root_bg_atoms[p]; p++) {
            if (ev.xproperty.atom == root_bg_atoms[p]) {
              if (root_tile) {
                XClearArea(dpy, root, 0, 0, 0, 0, True);
                XRenderFreePicture(dpy, root_tile);
                root_tile = None;
                break;
              }
            }
          }
          // if (ev.xproperty.atom == atom_net_active_window) {
          //   fprintf(stderr, "active win changed\n");
          // }

          /* check if Trans property was changed */
          if (ev.xproperty.atom == atom_opacity) {
            /* reset mode and redraw window */
            win *w = find_win(ev.xproperty.window);
            if (w) {
              unsigned int opacity = win_suggest_opacity(w, &w->userdefined_opacity);
              set_opacity(dpy, w, opacity);
            }
          } else if (ev.xproperty.atom == atom_net_wm_state) {
            add_damage_if_hidden_changed(ev.xproperty.window, false);
          } else if (ev.xproperty.atom == atom_win_type) {
            /* The type controls the default opacity, shadow and rounded
               corner eligibility.  Recompute it here instead of on every
               map. */
            win *w = find_win(ev.xproperty.window);
            if (w) {
              w->window_type = determine_wintype(dpy, w->id, w->id, 8);
              w->wintype_known = True;
              w->shadow_type = SHADOW_UNKNOWN;
              w->extents_dirty = True;
              if (w->shadow) {
                shadow_picture_release(dpy, w->shadow);
                w->shadow = None;
              }
              if (!w->userdefined_opacity) {
                w->opacity = win_suggest_opacity(w, &w->userdefined_opacity);
              }
              determine_mode(dpy, w);
              if (w->extents) {
                damage_rects_invalidate();
                add_damage(dpy, w->extents);
              }
              set_paint_ignore_region_dirty();
            }
          } else if (ev.xproperty.atom == atom_wm_class) {
            win *w = find_win(ev.xproperty.window);
            if (w) {
              w->excluded = win_is_excluded(dpy, w->id);
              w->class_checked = True;
              w->shadow_type = SHADOW_UNKNOWN;
              if (w->shadow) {
                shadow_picture_release(dpy, w->shadow);
                w->shadow = None;
              }
              w->extents_dirty = True;
              set_paint_ignore_region_dirty();
              if (w->extents) {
                damage_rects_invalidate();
                add_damage(dpy, w->extents);
              }
            }
          }
          break;
        case SelectionClear:
          fprintf(stderr, "Another composite manager started and took the _NET_WM_CM_Sn "
	          "selection. Bye.\n");
          exit(0);
          break;
        default:
          if (likely(ev.type == damage_event + XDamageNotify)) {
            damage_win(dpy, (XDamageNotifyEvent *)&ev);
          }
          break;
      }
      /* Advance fades with elapsed time even while events keep arriving:
         the poll-timeout branch below is only reached on idle streams. */
      if (fades) {
        run_fades(dpy);
      }
    } while (QLength(dpy));

    check_paint(dpy);
  }
}
