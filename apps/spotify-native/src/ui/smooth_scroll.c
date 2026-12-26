/*
 * smooth_scroll.c — see smooth_scroll.h.
 */

#include "smooth_scroll.h"
#include "settings.h"
#include <math.h>
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/wayland/gdkwayland.h>
#endif

#define SMOOTH_SCROLL_FRAME_US 16666.0  /* what that fraction is calibrated against */
/* A long stall should catch up, not teleport: past this the easing saturates. */
#define SMOOTH_SCROLL_MAX_FRAMES 6.0
/* List/grid adjustments may re-anchor to integral row pixels after every
 * write. Easing asymptotically toward a fractional target can consequently
 * hover a handful of pixels away forever. Eight pixels is below one tenth of
 * a wheel step and visually indistinguishable from the exact landing point. */
#define SMOOTH_SCROLL_STOP_EPSILON 8.0
#define SMOOTH_SCROLL_STALL_FRAMES 3
/* GtkListView can make small anchor corrections as recycled rows are measured.
 * A larger change is a new page/layout or direct scroll takeover, not a row
 * rounding correction. Treating up to half a wheel notch as an anchor let an
 * old wheel target chase page-load adjustments and visibly oscillate. */
#define SMOOTH_SCROLL_ANCHOR_TOLERANCE 12.0

typedef struct {
  GtkWidget         *host;          /* tick owner, owns this state */
  GtkScrolledWindow *scroller;      /* NULL for presentation overflow */
  GWeakRef           hovered_child;
  GWeakRef           intent_owner;
  SpotifyGtkScrollIntentFunc intent_observer;
  GtkOrientation     orientation;
  guint              tick;
  gdouble            target;
  gdouble            last_set;      /* what we last wrote, to spot outside changes */
  gboolean           variable_rows;
  gboolean           absolute_target; /* shelf stops and lyric centers */
  gdouble            known_page_size;
  gint64             last_frame_us; /* to ease by elapsed time, not by frame count */
  gboolean           writing_adjustment;
  gboolean           trace;
  gdouble            observed_value;
  gint64             observed_us;
  gint               observed_direction;
  gdouble            progress_value;
  guint              stalled_frames;
  GtkAdjustment      *observed_adjustment; /* owned while handlers are live */
  gulong              value_handler;
  gulong              upper_handler;
  gulong              page_handler;
  guint64            gesture;
  guint              events;
  guint              frames;
  gint64             started_us;
  gint64             max_frame_gap_us;
  guint              frame_gaps_over_33ms;
  guint              frame_gaps_over_100ms;
  guint              adjustments;
  guint              external_adjustments;
  guint              reversals;
  guint              geometry_changes;
  guint              anchor_corrections;
  gdouble            max_adjustment_delta;
} SmoothScroll;

/* The centre reproduces the tuned 118px/0.30 behaviour. Moving toward Glide
 * increases the accumulated travel (wheel gravity) while lowering the easing
 * fraction, so motion carries farther and sheds momentum more gradually. */
static void
scroll_character (gdouble *step, gdouble *ease)
{
  gdouble amount = spotifygtk_settings_get_scroll_smoothness (
    spotifygtk_settings_get_default ()) / 100.0;
  if (step)
    *step = 88.0 + amount * 60.0;
  if (ease)
    *ease = 0.44 - amount * 0.28;
}

static void
smooth_scroll_free (gpointer data)
{
  SmoothScroll *ss = data;
  g_weak_ref_clear (&ss->hovered_child);
  g_weak_ref_clear (&ss->intent_owner);
  if (ss->observed_adjustment) {
    if (ss->value_handler)
      g_signal_handler_disconnect (ss->observed_adjustment, ss->value_handler);
    if (ss->upper_handler)
      g_signal_handler_disconnect (ss->observed_adjustment, ss->upper_handler);
    if (ss->page_handler)
      g_signal_handler_disconnect (ss->observed_adjustment, ss->page_handler);
    g_clear_object (&ss->observed_adjustment);
  }
  g_free (ss);
}

static void
set_adjustment_value (SmoothScroll *ss, GtkAdjustment *adj, gdouble value)
{
  /* GtkListBase stores adjustment positions as integers, then configures
   * the adjustment from that integer anchor during allocation. Fractional
   * wheel writes therefore generate a second value-changed every frame.
   * Match its coordinate precision before notifying the view. Other
   * scrollable widgets retain their subpixel motion. */
  GtkWidget *child = ss->scroller ? gtk_scrolled_window_get_child (ss->scroller) : NULL;
  if (GTK_IS_LIST_VIEW (child) || GTK_IS_GRID_VIEW (child))
    value = round (value);
  ss->writing_adjustment = TRUE;
  gtk_adjustment_set_value (adj, value);
  ss->writing_adjustment = FALSE;
}

static void
on_adjustment_value (GtkAdjustment *adj, gpointer user_data)
{
  SmoothScroll *ss = user_data;
  if (!ss->trace)
    return;

  gint64 now = g_get_monotonic_time ();
  gdouble value = gtk_adjustment_get_value (adj);
  gdouble delta = value - ss->observed_value;
  gint direction = delta > 0.5 ? 1 : delta < -0.5 ? -1 : 0;
  gboolean reversal = direction != 0 && ss->observed_direction != 0 &&
    direction != ss->observed_direction && now - ss->observed_us < 150000;

  ss->adjustments++;
  if (!ss->writing_adjustment)
    ss->external_adjustments++;
  if (reversal)
    ss->reversals++;
  ss->max_adjustment_delta = MAX (ss->max_adjustment_delta, fabs (delta));

  if (direction != 0)
    ss->observed_direction = direction;
  ss->observed_value = value;
  ss->observed_us = now;
}

static void
on_adjustment_geometry (GtkAdjustment *adj, GParamSpec *pspec, gpointer user_data)
{
  SmoothScroll *ss = user_data;
  gdouble page = gtk_adjustment_get_page_size (adj);
  if (ss->variable_rows && ss->tick && ss->known_page_size > 0 && page != ss->known_page_size)
    spotifygtk_smooth_scroll_cancel (ss->scroller);
  ss->known_page_size = page;
  if (ss->trace)
    ss->geometry_changes++;
  (void) adj;
  (void) pspec;
}

static gboolean
reconcile_scroll_anchor (SmoothScroll *ss, GtkAdjustment *adj)
{
  gdouble value = gtk_adjustment_get_value (adj);
  gdouble delta = value - ss->last_set;
  gdouble tolerance = SMOOTH_SCROLL_ANCHOR_TOLERANCE;
  if (ss->variable_rows && GTK_IS_LIST_VIEW (gtk_scrolled_window_get_child (ss->scroller)))
    /* Several large section headings may be remeasured together. Their
     * anchor correction can exceed a viewport; direct input and navigation
     * already cancel this mode explicitly, rather than guessing from size. */
    tolerance = G_MAXDOUBLE;
  if (fabs (delta) > tolerance)
    return FALSE;
  if (fabs (delta) > 1.0) {
    ss->target += delta;
    ss->last_set = value;
    if (ss->trace) ss->anchor_corrections++;
  }
  return TRUE;
}

static const gchar *
orientation_name (GtkOrientation orientation)
{
  return orientation == GTK_ORIENTATION_HORIZONTAL ? "horizontal" : "vertical";
}

static void
log_scroll_end (SmoothScroll *ss, const gchar *reason, gdouble value)
{
  if (!ss->trace)
    return;
  gint64 elapsed = ss->started_us > 0
    ? g_get_monotonic_time () - ss->started_us : 0;
  g_message ("scroll-profile: gesture=%" G_GUINT64_FORMAT
             " axis=%s end=%s events=%u frames=%u elapsed=%.1fms"
             " max-frame-gap=%.1fms gaps>33ms=%u gaps>100ms=%u"
             " adjustments=%u external=%u reversals=%u geometry=%u"
             " anchors=%u max-adjustment=%.1fpx value=%.1f target=%.1f",
             ss->gesture, orientation_name (ss->orientation), reason,
             ss->events, ss->frames, elapsed / 1000.0,
             ss->max_frame_gap_us / 1000.0, ss->frame_gaps_over_33ms,
             ss->frame_gaps_over_100ms, ss->adjustments,
             ss->external_adjustments, ss->reversals, ss->geometry_changes,
             ss->anchor_corrections, ss->max_adjustment_delta, value, ss->target);
}

static GtkAdjustment *
adjustment_for (SmoothScroll *ss)
{
  if (!ss->scroller) return ss->observed_adjustment;
  return ss->orientation == GTK_ORIENTATION_HORIZONTAL
    ? gtk_scrolled_window_get_hadjustment (ss->scroller)
    : gtk_scrolled_window_get_vadjustment (ss->scroller);
}

static void
cancel_motion (SmoothScroll *ss)
{
  if (!ss || !ss->tick) return;
  double value = gtk_adjustment_get_value (adjustment_for (ss));
  log_scroll_end (ss, "takeover", value);
  gtk_widget_remove_tick_callback (ss->host, ss->tick);
  ss->tick = 0;
  ss->target = ss->last_set = value;
}

/* Scroll events need not carry pointer coordinates. GTK already tracks the
 * hit-tested pointer path, including transformed widgets and recycled rows.
 * Keep one weak link per level, so crossing a shelf never scans its siblings. */
static void
pointer_crossed (GtkEventControllerMotion *motion, GParamSpec *pspec, gpointer data)
{
  GtkWidget *child = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (motion));
  if (!child) return;
  GtkWidget *parent = gtk_widget_get_parent (child);
  if (parent) parent = gtk_widget_get_ancestor (parent, GTK_TYPE_SCROLLED_WINDOW);
  if (!parent || gtk_widget_get_native (parent) != gtk_widget_get_native (child)) return;
  SmoothScroll *outer = g_object_get_data (G_OBJECT (parent), "spotifygtk-smooth-scroll");
  if (!outer) return;
  if (gtk_event_controller_motion_contains_pointer (motion))
    g_weak_ref_set (&outer->hovered_child, child);
  else {
    g_autoptr(GtkWidget) previous = g_weak_ref_get (&outer->hovered_child);
    if (previous == child) g_weak_ref_set (&outer->hovered_child, NULL);
  }
  (void) pspec; (void) data;
}

static GtkWidget *
innermost_scroller (SmoothScroll *ss)
{
  g_autoptr(GtkWidget) current = g_object_ref (ss->host);
  while (ss) {
    g_autoptr(GtkWidget) child = g_weak_ref_get (&ss->hovered_child);
    if (!child || !gtk_widget_get_mapped (child) ||
        !gtk_widget_is_ancestor (child, current)) break;
    g_object_unref (current);
    current = g_steal_pointer (&child);
    ss = g_object_get_data (G_OBJECT (current), "spotifygtk-smooth-scroll");
  }
  return g_steal_pointer (&current);
}

static gboolean
smooth_scroll_tick (GtkWidget *widget, GdkFrameClock *clock, gpointer user_data)
{
  SmoothScroll  *ss  = user_data;
  GtkAdjustment *adj = adjustment_for (ss);
  (void) widget;

  if (!adj) {
    log_scroll_end (ss, "no-adjustment", 0.0);
    ss->tick = 0;
    return G_SOURCE_REMOVE;
  }

  gdouble value = gtk_adjustment_get_value (adj);

  /* GtkListView performs small viewport-anchor corrections when its recycled
   * rows are remeasured. Preserve the remaining animation distance across
   * those corrections; otherwise every correction looks like outside input,
   * kills the easing after a few frames, and the next correction can visibly
   * pull the viewport back. Variable-height lists permit larger corrections;
   * their pointer/keyboard input and model navigation cancel motion explicitly.
   * Other views retain the small correction tolerance. */
  if (!ss->absolute_target && !reconcile_scroll_anchor (ss, adj)) {
    if (ss->trace)
      g_message ("scroll-profile-stop: outside-delta=%.1f upper=%.1f page=%.1f",
        value - ss->last_set, gtk_adjustment_get_upper (adj), gtk_adjustment_get_page_size (adj));
    log_scroll_end (ss, "external-change", value);
    ss->tick = 0;
    return G_SOURCE_REMOVE;
  }

  /*
   * Re-clamp against the bounds as they are now, not as they were when the
   * wheel turned.
   *
   * These lists grow and shrink under the pointer -- rows spliced in, a grid
   * replaced, a page rebuilt -- and the target was clamped once, at wheel
   * time. When the content shrank afterwards the animation went on driving
   * toward a position past the end, and GTK clamped every step, so the view
   * slid to the bottom and stayed. The same in reverse put it at the top.
   * That is the viewport "randomly" jumping to one end.
   */
  gdouble lower = gtk_adjustment_get_lower (adj);
  gdouble upper = gtk_adjustment_get_upper (adj) - gtk_adjustment_get_page_size (adj);
  if (upper < lower)
    upper = lower;

  /* Keep easing toward the reachable destination after a resize. */
  ss->target = CLAMP (ss->target, lower, upper);

  gdouble remaining = ss->target - value;
  /* GtkAdjustment and the virtualized view can quantise/re-anchor separately.
   * Do not wait for an exact floating-point target that the view cannot hold. */
  if (ABS (remaining) <= SMOOTH_SCROLL_STOP_EPSILON) {
    set_adjustment_value (ss, adj, ss->target);
    log_scroll_end (ss, "complete", ss->target);
    ss->tick = 0;
    return G_SOURCE_REMOVE;
  }

  /*
   * Ease by elapsed time, not by frame.
   *
   * A fixed fraction per frame is only a fixed speed if the frames arrive on
   * time. This app drops around one frame in six even when idle -- measured,
   * steady, roughly ten a second, with occasional half-second hitches while a
   * large list loads -- so a per-frame ease produced half as many steps at
   * twice the size exactly when the machine was busiest. That is mechanically
   * the same motion as GtkScrolledWindow's stepped wheel handling, which is
   * why scrolling "went back to default GTK" while media was loading and
   * recovered afterwards. It was never switching handlers.
   *
   * Raising the per-frame fraction to the elapsed number of 60Hz frames keeps
   * the travel time constant however the frames actually land, so jank costs
   * smoothness rather than changing the character of the motion.
  */
  gint64  now_us  = gdk_frame_clock_get_frame_time (clock);
  gint64  frame_gap_us = ss->trace && ss->last_frame_us > 0
    ? now_us - ss->last_frame_us : 0;
  gdouble frames  = (ss->last_frame_us > 0)
    ? (gdouble) (now_us - ss->last_frame_us) / SMOOTH_SCROLL_FRAME_US : 1.0;
  frames = CLAMP (frames, 0.1, SMOOTH_SCROLL_MAX_FRAMES);
  ss->last_frame_us = now_us;

  if (ss->trace) {
    ss->frames++;
    ss->max_frame_gap_us = MAX (ss->max_frame_gap_us, frame_gap_us);
    if (frame_gap_us > 33000)
      ss->frame_gaps_over_33ms++;
    if (frame_gap_us > 100000)
      ss->frame_gaps_over_100ms++;
  }

  gdouble ease = 0.30;
  scroll_character (NULL, &ease);
  gdouble factor = 1.0 - pow (1.0 - ease, frames);

  set_adjustment_value (ss, adj, value + remaining * factor);
  ss->last_set = gtk_adjustment_get_value (adj);

  /* A view can accept our fractional value and snap it back before the next
   * tick, evading the immediate equality check below. Detect lack of progress
   * across ticks as well and finish the gesture deterministically. */
  if (ABS (value - ss->progress_value) < 0.5)
    ss->stalled_frames++;
  else
    ss->stalled_frames = 0;
  ss->progress_value = value;

  if (ss->stalled_frames >= SMOOTH_SCROLL_STALL_FRAMES) {
    set_adjustment_value (ss, adj, ss->target);
    ss->last_set = gtk_adjustment_get_value (adj);
    log_scroll_end (ss, "stalled", ss->last_set);
    ss->tick = 0;
    return G_SOURCE_REMOVE;
  }

  /* Be defensive about other quantisation steps too. If GTK accepted no
   * movement at all, another eased frame cannot improve the situation; snap
   * once rather than leaving a permanent frame-clock callback behind. */
  if (ss->last_set == value) {
    set_adjustment_value (ss, adj, ss->target);
    ss->last_set = gtk_adjustment_get_value (adj);
    log_scroll_end (ss, "quantized", ss->last_set);
    ss->tick = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

static void
notify_scroll_intent (SmoothScroll *ss, double destination, double delta)
{
  if (!ss->intent_observer) return;
  g_autoptr(GObject) owner = g_weak_ref_get (&ss->intent_owner);
  if (owner)
    ss->intent_observer (ss->scroller, destination, delta, owner);
}

static void
animate_to (SmoothScroll *ss, double destination, gboolean absolute)
{
  GtkAdjustment *adj = adjustment_for (ss);
  double value = gtk_adjustment_get_value (adj);
  double lower = gtk_adjustment_get_lower (adj);
  double upper = MAX (lower, gtk_adjustment_get_upper (adj) - gtk_adjustment_get_page_size (adj));
  ss->absolute_target = absolute;
  ss->target = CLAMP (destination, lower, upper);
  ss->last_set = value;
  if (ss->target == value) {
    cancel_motion (ss);
    return;
  }
  if (ss->trace && ss->tick == 0) {
    ss->gesture++;
    ss->events = 0;
    ss->frames = 0;
    ss->started_us = g_get_monotonic_time ();
    ss->max_frame_gap_us = 0;
    ss->frame_gaps_over_33ms = 0;
    ss->frame_gaps_over_100ms = 0;
    ss->adjustments = 0;
    ss->external_adjustments = 0;
    ss->reversals = 0;
    ss->geometry_changes = 0;
    ss->anchor_corrections = 0;
    ss->max_adjustment_delta = 0.0;
  }
  if (ss->trace)
    ss->events++;
  if (ss->tick == 0) {
    ss->progress_value = value;
    ss->stalled_frames = 0;
    ss->last_frame_us = 0;
    ss->tick = gtk_widget_add_tick_callback (ss->host, smooth_scroll_tick, ss, NULL);
  }
}

void
spotifygtk_smooth_scroll_to (GtkScrolledWindow *scroller, double destination)
{
  SmoothScroll *ss = g_object_get_data (G_OBJECT (scroller), "spotifygtk-smooth-scroll");
  g_return_if_fail (ss != NULL);
  animate_to (ss, destination, TRUE);
}

static gboolean
scroll_axis (SmoothScroll *ss, double delta, gboolean wheel)
{
  if (!delta) return FALSE;
  GtkAdjustment *adj = adjustment_for (ss);
  double lower = gtk_adjustment_get_lower (adj);
  double upper = MAX (lower, gtk_adjustment_get_upper (adj) - gtk_adjustment_get_page_size (adj));
  double value = gtk_adjustment_get_value (adj);
  if (!wheel) cancel_motion (ss);
  if ((delta < 0 && value <= lower) || (delta > 0 && value >= upper)) {
    cancel_motion (ss);
    notify_scroll_intent (ss, value, delta);
    return FALSE;
  }
  if (!wheel) {
    /* Ordinary surface input belongs to GTK, including its kinetic tail.
     * A transformed overflow view has no native scroll handler of its own. */
    if (!ss->scroller) {
      set_adjustment_value (ss, adj, CLAMP (value + delta, lower, upper));
      return TRUE;
    }
    notify_scroll_intent (ss, CLAMP (value + delta * 2.5, lower, upper), delta);
    return FALSE;
  }
  if (ss->variable_rows && ss->tick)
    reconcile_scroll_anchor (ss, adj);
  double step;
  scroll_character (&step, NULL);
  double base = ss->tick ? ss->target : value;
  animate_to (ss, base + delta * step, FALSE);
  notify_scroll_intent (ss, ss->target, delta);
  return TRUE;
}

/* Preserve fractional wheel detents. DISCRETE would also convert touchpad
 * surface motion into wheel clicks before the unit check can run. */
static gboolean
wheel_input (GtkEventControllerScroll *ctrl, double *dx, double *dy)
{
#if GTK_CHECK_VERSION (4, 8, 0)
  if (gtk_event_controller_scroll_get_unit (ctrl) == GDK_SCROLL_UNIT_SURFACE) {
#ifdef GDK_WINDOWING_WAYLAND
    /* Only Wayland identifies legacy wheel surface events separately.
     * On Windows precision touchpads may report the core mouse device. */
    GdkDevice *device = gtk_event_controller_get_current_event_device (GTK_EVENT_CONTROLLER (ctrl));
    if (device && GDK_IS_WAYLAND_DISPLAY (gdk_device_get_display (device)) &&
        gdk_device_get_source (device) == GDK_SOURCE_MOUSE) {
      *dx /= 10.0;
      *dy /= 10.0;
      return TRUE;
    }
#endif
    return FALSE;
  }
#endif
  (void) ctrl; (void) dx; (void) dy;
  return TRUE;
}

#define PAN_X "spotifygtk-smooth-overflow-x"
#define PAN_Y "spotifygtk-smooth-overflow-y"

static gboolean
on_scroll (GtkEventControllerScroll *ctrl, double dx, double dy, gpointer data)
{
  SmoothScroll *ss = data;
  gboolean wheel = wheel_input (ctrl, &dx, &dy);
  g_autoptr(GtkWidget) nested = innermost_scroller (ss);
  if (!wheel && nested != ss->host) {
    cancel_motion (ss);
    return GDK_EVENT_PROPAGATE;
  }

  /* Capture runs outermost first. A wheel can exhaust multiple embedded
   * views, but exactly one adjustment should move per event. */
  for (GtkWidget *w = nested; w;
       w = gtk_widget_get_parent (w)) {
    SmoothScroll *axis = g_object_get_data (G_OBJECT (w), "spotifygtk-smooth-scroll");
    if (axis) {
      double delta = axis->orientation == GTK_ORIENTATION_HORIZONTAL
        ? (dx != 0 || !wheel ? dx : dy) : dy;
      if (scroll_axis (axis, delta, wheel)) return GDK_EVENT_STOP;
    }
    if (w == ss->host) break;
  }
  if (!wheel) return GDK_EVENT_PROPAGATE;

  /* The zoom wrapper is not itself a GtkScrolledWindow. Give real
   * overflow at the page boundary a chance before suppressing overshoot. */
  for (GtkWidget *w = gtk_widget_get_parent (ss->host);
       w && !GTK_IS_NATIVE (w); w = gtk_widget_get_parent (w)) {
    SmoothScroll *vertical = g_object_get_data (G_OBJECT (w), PAN_Y);
    SmoothScroll *horizontal = g_object_get_data (G_OBJECT (w), PAN_X);
    if ((vertical && scroll_axis (vertical, dy, TRUE)) ||
        (horizontal && scroll_axis (horizontal, dx, TRUE)))
      return GDK_EVENT_STOP;
  }
  return GDK_EVENT_STOP;
}

/* Keep GTK's step/page distances and focus semantics, and use the same
 * interpolation and intent notification as the wheel. */
static gboolean
scroll_child (GtkScrolledWindow *scroller, GtkScrollType type,
              gboolean horizontal, SmoothScroll *ss)
{
  GtkAdjustment *adj = adjustment_for (ss);
  double current = gtk_adjustment_get_value (adj);
  double destination = ss->tick ? ss->target : current;
  switch (type) {
    case GTK_SCROLL_STEP_UP: case GTK_SCROLL_STEP_DOWN:
    case GTK_SCROLL_PAGE_UP: case GTK_SCROLL_PAGE_DOWN: horizontal = FALSE; break;
    case GTK_SCROLL_STEP_LEFT: case GTK_SCROLL_STEP_RIGHT:
    case GTK_SCROLL_PAGE_LEFT: case GTK_SCROLL_PAGE_RIGHT: horizontal = TRUE; break;
    default: break;
  }
  if (horizontal != (ss->orientation == GTK_ORIENTATION_HORIZONTAL))
    return FALSE;
  switch (type) {
    case GTK_SCROLL_STEP_UP: case GTK_SCROLL_STEP_LEFT:
    case GTK_SCROLL_STEP_BACKWARD: destination -= gtk_adjustment_get_step_increment (adj); break;
    case GTK_SCROLL_STEP_DOWN: case GTK_SCROLL_STEP_RIGHT:
    case GTK_SCROLL_STEP_FORWARD: destination += gtk_adjustment_get_step_increment (adj); break;
    case GTK_SCROLL_PAGE_UP: case GTK_SCROLL_PAGE_LEFT:
    case GTK_SCROLL_PAGE_BACKWARD: destination -= gtk_adjustment_get_page_increment (adj); break;
    case GTK_SCROLL_PAGE_DOWN: case GTK_SCROLL_PAGE_RIGHT:
    case GTK_SCROLL_PAGE_FORWARD: destination += gtk_adjustment_get_page_increment (adj); break;
    case GTK_SCROLL_START: destination = gtk_adjustment_get_lower (adj); break;
    case GTK_SCROLL_END: destination = gtk_adjustment_get_upper (adj); break;
    default: return FALSE;
  }
  animate_to (ss, destination, FALSE);
  notify_scroll_intent (ss, ss->target, ss->target - current);
  (void) scroller;
  return TRUE;
}

static void bind_takeover (GtkWidget *widget, GtkWidget *host);

GtkWidget *
spotifygtk_smooth_scroll_new (GtkOrientation orientation)
{
  GtkWidget *widget = gtk_scrolled_window_new ();
  spotifygtk_smooth_scroll_attach (GTK_SCROLLED_WINDOW (widget), orientation);
  return widget;
}

void
spotifygtk_smooth_scroll_attach (GtkScrolledWindow *scroller,
                                 GtkOrientation     orientation)
{
  g_return_if_fail (GTK_IS_SCROLLED_WINDOW (scroller));
  /* Replacing this state leaves the old event controller's callback pointing
   * at freed memory. Composite pages may reuse an already wired TrackList. */
  if (g_object_get_data (G_OBJECT (scroller), "spotifygtk-smooth-scroll"))
    return;

  SmoothScroll *ss = g_new0 (SmoothScroll, 1);
  ss->host        = GTK_WIDGET (scroller);
  ss->scroller    = scroller;
  ss->orientation = orientation;
  ss->trace       = g_getenv ("SPOTIFY_SCROLL_STATS") != NULL;
  g_weak_ref_init (&ss->hovered_child, NULL);
  g_weak_ref_init (&ss->intent_owner, NULL);

  /* Tied to the widget's lifetime: the tick callback is removed with the
   * widget, and this frees with it, so there is nothing to unregister. */
  g_object_set_data_full (G_OBJECT (scroller), "spotifygtk-smooth-scroll",
                          ss, smooth_scroll_free);

  GtkAdjustment *adj = adjustment_for (ss);
  if (adj) {
    ss->observed_adjustment = g_object_ref (adj);
    ss->observed_value = gtk_adjustment_get_value (adj);
    ss->value_handler = g_signal_connect (adj, "value-changed",
      G_CALLBACK (on_adjustment_value), ss);
    ss->upper_handler = g_signal_connect (adj, "notify::upper",
      G_CALLBACK (on_adjustment_geometry), ss);
    ss->page_handler = g_signal_connect (adj, "notify::page-size",
      G_CALLBACK (on_adjustment_geometry), ss);
  }

  GtkEventController *motion = gtk_event_controller_motion_new ();
  gtk_event_controller_set_propagation_phase (motion, GTK_PHASE_CAPTURE);
  g_signal_connect (motion, "notify::contains-pointer", G_CALLBACK (pointer_crossed), NULL);
  gtk_widget_add_controller (ss->host, motion);
  bind_takeover (ss->host, ss->host);
  g_signal_connect (scroller, "scroll-child", G_CALLBACK (scroll_child), ss);
  GtkEventController *wheel =
    gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);

  /*
   * CAPTURE, so this runs *before* GtkScrolledWindow's own scroll handling
   * rather than after it. In the default bubble phase both handlers acted on
   * the same event: the scrolled window applied its stepped jump first, which
   * moved the adjustment behind this animation's back, and the tick below
   * correctly concluded that something else had taken over and bailed out.
   * The visible result was scrolling that intermittently reverted to the old
   * stepped feel for a stretch and then went smooth again.
   */
  gtk_event_controller_set_propagation_phase (wheel, GTK_PHASE_CAPTURE);
  g_signal_connect (wheel, "scroll", G_CALLBACK (on_scroll), ss);
  gtk_widget_add_controller (GTK_WIDGET (scroller), wheel);
}

static void
cancel_host (GtkWidget *host)
{
  if (GTK_IS_SCROLLED_WINDOW (host))
    spotifygtk_smooth_scroll_cancel (GTK_SCROLLED_WINDOW (host));
  else {
    cancel_motion (g_object_get_data (G_OBJECT (host), PAN_X));
    cancel_motion (g_object_get_data (G_OBJECT (host), PAN_Y));
  }
}

static gboolean
direct_input (GtkEventControllerLegacy *controller, GdkEvent *event,
              GtkWidget *host)
{
  (void) controller;
  GdkEventType type = gdk_event_get_event_type (event);
  gboolean takeover = type == GDK_BUTTON_PRESS || type == GDK_TOUCH_BEGIN;
  if (type == GDK_KEY_PRESS) {
    guint key = gdk_key_event_get_keyval (event);
    takeover = key == GDK_KEY_Up || key == GDK_KEY_Down ||
      key == GDK_KEY_Left || key == GDK_KEY_Right ||
      key == GDK_KEY_Page_Up || key == GDK_KEY_Page_Down ||
      key == GDK_KEY_Home || key == GDK_KEY_End ||
      key == GDK_KEY_KP_Up || key == GDK_KEY_KP_Down ||
      key == GDK_KEY_KP_Page_Up || key == GDK_KEY_KP_Page_Down ||
      key == GDK_KEY_KP_Home || key == GDK_KEY_KP_End;
  }
  if (takeover) cancel_host (host);
  return GDK_EVENT_PROPAGATE;
}

static void
on_unmap (GtkWidget *widget, gpointer unused)
{
  cancel_host (widget);
  (void) unused;
}

static void
bind_takeover (GtkWidget *widget, GtkWidget *host)
{
  GtkEventController *input = gtk_event_controller_legacy_new ();
  gtk_event_controller_set_propagation_phase (input, GTK_PHASE_CAPTURE);
  g_signal_connect_object (input, "event", G_CALLBACK (direct_input), host, 0);
  gtk_widget_add_controller (widget, input);
  if (widget == host)
    g_signal_connect (widget, "unmap", G_CALLBACK (on_unmap), NULL);
}

static gboolean
bar_scroll (GtkEventControllerScroll *ctrl, double dx, double dy, GtkWidget *host)
{
  if (GTK_IS_SCROLLED_WINDOW (host)) {
    SmoothScroll *ss = g_object_get_data (G_OBJECT (host), "spotifygtk-smooth-scroll");
    return on_scroll (ctrl, dx, dy, ss);
  }
  GtkWidget *bar = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (ctrl));
  gboolean x = gtk_orientable_get_orientation (GTK_ORIENTABLE (bar)) == GTK_ORIENTATION_HORIZONTAL;
  SmoothScroll *axis = g_object_get_data (G_OBJECT (host), x ? PAN_X : PAN_Y);
  gboolean wheel = wheel_input (ctrl, &dx, &dy);
  scroll_axis (axis, x && (dx || !wheel) ? dx : dy, wheel);
  return GDK_EVENT_STOP;
}

static void
bind_bar (GtkWidget *host, GtkScrollbar *bar)
{
  if (g_object_get_data (G_OBJECT (bar), "spotifygtk-scroll-bar-bound")) return;
  g_object_set_data (G_OBJECT (bar), "spotifygtk-scroll-bar-bound", GINT_TO_POINTER (1));
  GtkEventController *wheel = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  gtk_event_controller_set_propagation_phase (wheel, GTK_PHASE_CAPTURE);
  g_signal_connect_object (wheel, "scroll", G_CALLBACK (bar_scroll), host, 0);
  gtk_widget_add_controller (GTK_WIDGET (bar), wheel);
  if (GTK_IS_SCROLLED_WINDOW (host))
    bind_takeover (GTK_WIDGET (bar), host);
}

void
spotifygtk_smooth_scroll_bind_bar (GtkScrolledWindow *scroller, GtkScrollbar *bar)
{
  g_return_if_fail (GTK_IS_SCROLLED_WINDOW (scroller) && GTK_IS_SCROLLBAR (bar));
  g_return_if_fail (g_object_get_data (G_OBJECT (scroller), "spotifygtk-smooth-scroll"));
  bind_bar (GTK_WIDGET (scroller), bar);
}

static gboolean
overflow_scroll (GtkEventControllerScroll *ctrl, double dx, double dy, GtkWidget *host)
{
  gboolean wheel = wheel_input (ctrl, &dx, &dy);
  gboolean x = scroll_axis (g_object_get_data (G_OBJECT (host), PAN_X), dx, wheel);
  gboolean y = scroll_axis (g_object_get_data (G_OBJECT (host), PAN_Y), dy, wheel);
  return x || y;
}

void
spotifygtk_smooth_scroll_bind_overflow (GtkWidget *host, GtkAdjustment *horizontal,
                                       GtkAdjustment *vertical)
{
  if (g_object_get_data (G_OBJECT (host), PAN_X)) return;
  for (int i = 0; i < 2; i++) {
    SmoothScroll *ss = g_new0 (SmoothScroll, 1);
    ss->host = host;
    ss->orientation = i ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL;
    ss->observed_adjustment = g_object_ref (i ? vertical : horizontal);
    g_weak_ref_init (&ss->hovered_child, NULL);
    g_weak_ref_init (&ss->intent_owner, NULL);
    g_object_set_data_full (G_OBJECT (host), i ? PAN_Y : PAN_X, ss, smooth_scroll_free);
  }
  /* GtkRange consumes wheel events before they bubble to the overlay. */
  for (GtkWidget *child = gtk_widget_get_first_child (host); child;
       child = gtk_widget_get_next_sibling (child)) {
    if (!GTK_IS_SCROLLBAR (child)) continue;
    GtkAdjustment *adj = gtk_scrollbar_get_adjustment (GTK_SCROLLBAR (child));
    if (adj == horizontal || adj == vertical) bind_bar (host, GTK_SCROLLBAR (child));
  }
  bind_takeover (host, host);
  GtkEventController *wheel = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  gtk_event_controller_set_propagation_phase (wheel, GTK_PHASE_BUBBLE);
  g_signal_connect (wheel, "scroll", G_CALLBACK (overflow_scroll), host);
  gtk_widget_add_controller (host, wheel);
}

void
spotifygtk_smooth_scroll_set_variable_rows (GtkScrolledWindow *scroller)
{
  g_return_if_fail (GTK_IS_SCROLLED_WINDOW (scroller));
  SmoothScroll *ss = g_object_get_data (G_OBJECT (scroller), "spotifygtk-smooth-scroll");
  g_return_if_fail (ss != NULL);
  if (ss->variable_rows) return;
  ss->variable_rows = TRUE;
  GtkAdjustment *adj = adjustment_for (ss);
  ss->known_page_size = adj ? gtk_adjustment_get_page_size (adj) : 0;
}

gboolean
spotifygtk_smooth_scroll_get_target (GtkScrolledWindow *scroller,
                                     gdouble           *target)
{
  g_return_val_if_fail (GTK_IS_SCROLLED_WINDOW (scroller), FALSE);

  SmoothScroll *ss = g_object_get_data (G_OBJECT (scroller),
                                        "spotifygtk-smooth-scroll");
  if (!ss || ss->tick == 0)
    return FALSE;

  if (target)
    *target = ss->target;
  return TRUE;
}

void
spotifygtk_smooth_scroll_cancel (GtkScrolledWindow *scroller)
{
  g_return_if_fail (GTK_IS_SCROLLED_WINDOW (scroller));
  SmoothScroll *ss = g_object_get_data (G_OBJECT (scroller),
                                        "spotifygtk-smooth-scroll");
  cancel_motion (ss);
}


void
spotifygtk_smooth_scroll_set_intent_observer (GtkScrolledWindow *scroller,
                                              SpotifyGtkScrollIntentFunc observer,
                                              GObject *owner)
{
  SmoothScroll *ss = g_object_get_data (G_OBJECT (scroller), "spotifygtk-smooth-scroll");
  g_return_if_fail (ss != NULL);
  ss->intent_observer = observer;
  g_weak_ref_set (&ss->intent_owner, owner);
}

gboolean
spotifygtk_drag_scroll_edge (GtkWidget *view, GdkFrameClock *clock, GtkAdjustment *adj,
                             double y, gint64 *last_frame)
{
  /* Preserve the 60 Hz edge speed on faster displays. Dragging is direct
   * input, so it stops immediately when the user releases the row. */
  gint64 now = gdk_frame_clock_get_frame_time (clock);
  double seconds = *last_frame
    ? CLAMP ((now - *last_frame) / 1000000.0, 0, 0.05) : 1.0 / 60;
  *last_frame = now;
  double height = gtk_widget_get_height (view);
  double step = y < 36 ? y - 36 : y > height - 36 ? y - height + 36 : 0;
  if (adj && step && y >= 0 && y < height) {
    gtk_adjustment_set_value (adj, gtk_adjustment_get_value (adj) + step * 24 * seconds);
    return TRUE;
  }
  return FALSE;
}
