/*
 * White-box tests for the pure (X-connection-free) parts of litecompmgr.
 *
 * litecompmgr.c is included directly so static functions can be exercised
 * without exporting them in a production header.  Its main() is renamed to
 * avoid clashing with the test runner.
 */
#define main litecompmgr_main
#include "../litecompmgr.c"
#undef main

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int cb_calls;

static void
count_callback(Display *dpy, win *w) {
  (void)dpy;
  (void)w;
  cb_calls++;
}

static void
reset_list(void) {
  /* Test windows are stack objects; only the links need clearing. */
  list = NULL;
}

static void
test_restack(void) {
  win w1, w2;

  memset(&w1, 0, sizeof(w1));
  memset(&w2, 0, sizeof(w2));
  w1.id = 1;
  w2.id = 2;

  /* Raising window 1 above window 2: ConfigureNotify arrives for w2 with
     above == 1.  The list must become [1, 2]. */
  w2.next = &w1;
  w1.next = NULL;
  list = &w2;
  restack_win_below(NULL, &w2, 1);
  assert(list == &w1);
  assert(w1.next == &w2);
  assert(w2.next == NULL);

  /* Already directly below the requested window: no change. */
  w1.next = NULL;
  w2.next = &w1;
  list = &w2;
  restack_win_below(NULL, &w1, 2);
  assert(list == &w2);
  assert(w2.next == &w1);
  assert(w1.next == NULL);

  /* Raising the bottom window to the top (above == None). */
  w1.next = &w2;
  w2.next = NULL;
  list = &w1;
  restack_win_below(NULL, &w2, None);
  assert(list == &w2);
  assert(w2.next == &w1);
  assert(w1.next == NULL);

  /* Unmanaged sibling: fall back to the top instead of dropping to the
     bottom. */
  w1.next = &w2;
  w2.next = NULL;
  list = &w1;
  restack_win_below(NULL, &w2, 12345);
  assert(list == &w2);
  assert(w2.next == &w1);
  assert(w1.next == NULL);

  /* Window is not in the list: no crash, no change. */
  w1.next = NULL;
  w2.next = NULL;
  list = &w1;
  restack_win_below(NULL, &w2, None);
  assert(list == &w1);
  assert(w1.next == NULL);

  reset_list();
}

static void
free_callback(Display *dpy, win *w) {
  (void)dpy;
  free(w);
}

static void
test_fade_callback_may_free(void) {
  static XRenderPictFormat fmt;
  win *w = calloc(1, sizeof(*w));

  assert(w != NULL);
  w->a.class = InputOutput;
  w->format = &fmt;
  w->extents = None;
  w->opacity = 0;

  fades = NULL;

  /* The destroy callback frees the window.  set_fade() must invoke it
     exactly once and must not touch w afterwards (this is a double-free /
     use-after-free under ASan if the callback is called twice). */
  set_fade(NULL, w, 0.0, 0.0, 0.08, free_callback, True, True);
  assert(fades == NULL);
}

static void
test_fade_callback_once(void) {
  static XRenderPictFormat fmt;
  win w;

  memset(&w, 0, sizeof(w));
  w.a.class = InputOutput;
  w.format = &fmt;
  w.extents = None;
  w.opacity = 0;

  fades = NULL;
  cb_calls = 0;

  /* start == finish: the immediate-completion path must invoke the callback
     exactly once.  It used to invoke it twice, freeing the window in the
     destroy path and then reading it again. */
  set_fade(NULL, &w, 0.0, 0.0, 0.08, count_callback, True, True);
  assert(cb_calls == 1);
  assert(fades == NULL);

  /* A real fade stays queued and does not call the callback yet. */
  w.opacity = 1.0;
  set_fade(NULL, &w, 0.0, 1.0, 0.08, count_callback, True, True);
  assert(fades != NULL);
  assert(cb_calls == 1);
  assert(fades->finish == 1.0);
  assert(fades->step > 0);

  /* Overriding the target of an active fade must update finish/step but
     keep the callback unchanged. */
  set_fade(NULL, &w, 0.0, 0.5, 0.08, count_callback, False, True);
  assert(cb_calls == 1);
  assert(fades != NULL);
  assert(fades->finish == 0.5);
  assert(fades->step > 0);

  cleanup_fade(NULL, &w);
  assert(cb_calls == 2);
  assert(fades == NULL);
}

static void
test_opacity_target_update(void) {
  static XRenderPictFormat fmt;
  win w;
  fade *f;
  Bool saved_fade_trans = fade_trans;

  memset(&w, 0, sizeof(w));
  w.a.class = InputOutput;
  w.format = &fmt;
  w.extents = None;
  w.opacity = 0;
  fades = NULL;
  cb_calls = 0;
  fade_trans = True;

  set_fade(NULL, &w, 0.0, 1.0, 0.08, 0, True, True);
  assert(fades != NULL);

  /* Simulate a fade already in progress; a property change must retarget it
     instead of being overwritten by the next fade step. */
  f = fades;
  f->cur = 0.8;
  set_opacity(NULL, &w, 0x40000000ul); /* ~0.25 */
  assert(fades == f);
  assert(f->finish == 0x40000000ul / (double)OPAQUE);
  assert(f->step < 0);

  /* A pending unmap/destroy callback must not be replaced by a property
     change on the same window. */
  f->callback = count_callback;
  f->finish = 1.0;
  set_opacity(NULL, &w, 0x20000000ul);
  assert(f->finish == 1.0);
  f->callback = NULL;

  cleanup_fade(NULL, &w);
  assert(fades == NULL);
  fade_trans = saved_fade_trans;
}

static void
test_parsers(void) {
  assert(parse_unit_double("0.5", 0.0) == 0.5);
  assert(parse_unit_double("1.5", 0.0) == 1.0);
  assert(parse_unit_double("-1", 0.0) == 0.0);
  assert(parse_unit_double("nan", 0.25) == 0.25);
  assert(parse_unit_double("inf", 0.25) == 0.25);
  assert(parse_unit_double("0.5junk", 0.25) == 0.25);
  assert(parse_unit_double("", 0.25) == 0.25);

  assert(parse_int_arg("12", 0, 0, 64) == 12);
  assert(parse_int_arg("abc", 7, 0, 64) == 7);
  assert(parse_int_arg("12x", 7, 0, 64) == 7);
  assert(parse_int_arg("999", 7, 0, 64) == 64);
  assert(parse_int_arg("-999", 7, 0, 64) == 0);
  assert(parse_int_arg("", 7, 0, 64) == 7);
}

static void
test_shadow_alpha(void) {
  win w;
  double saved_opacity = shadow_opacity;
  double saved_frame = frame_opacity;
  unsigned short expected;

  memset(&w, 0, sizeof(w));
  shadow_opacity = 0.75;
  frame_opacity = 0.0;

  w.mode = WINDOW_SOLID;
  w.opacity = OPAQUE;
  expected = (unsigned short)(0.75 * 65535.0 + 0.5);
  assert(shadow_alpha_value(&w) == expected);

  /* Fading window: scales with opacity. */
  w.mode = WINDOW_TRANS;
  w.opacity = OPAQUE / 2;
  expected = (unsigned short)(0.75 * 0.5 * 65535.0 + 0.5);
  assert(shadow_alpha_value(&w) == expected);

  w.opacity = 0;
  assert(shadow_alpha_value(&w) == 0);

  /* Frame opacity scales the shadow as well. */
  w.mode = WINDOW_SOLID;
  w.opacity = OPAQUE;
  w.top_width = 1;
  frame_opacity = 0.5;
  expected = (unsigned short)(0.75 * 0.5 * 65535.0 + 0.5);
  assert(shadow_alpha_value(&w) == expected);

  shadow_opacity = saved_opacity;
  frame_opacity = saved_frame;
}

static void
test_comp_rect(void) {
  CompRect ignore_reg = { .x1 = 0, .y1 = 0, .x2 = 100, .y2 = 100,
                          .w = 100, .h = 100 };
  CompRect inside = { .x1 = 10, .y1 = 10, .x2 = 20, .y2 = 20,
                      .w = 10, .h = 10 };
  CompRect disjoint = { .x1 = 200, .y1 = 200, .x2 = 400, .y2 = 400,
                        .w = 200, .h = 200 };

  assert(rect_paint_needed(&ignore_reg, &inside) == false);
  assert(ignore_reg.w == 100);

  assert(rect_paint_needed(&ignore_reg, &disjoint) == true);
  assert(ignore_reg.x1 == 200 && ignore_reg.w == 200);
}

int
main(void) {
  test_restack();
  test_fade_callback_once();
  test_fade_callback_may_free();
  test_opacity_target_update();
  test_parsers();
  test_shadow_alpha();
  test_comp_rect();

  printf("test_core: all tests passed\n");
  return 0;
}
