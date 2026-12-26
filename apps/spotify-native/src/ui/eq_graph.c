/*
 * eq_graph.c — Draggable equaliser response curve.
 *
 * The curve is not an interpolation through the handles: it is the real summed
 * magnitude response of the biquad cascade, from the same coefficient maths the
 * audio path runs (spotifygtk_eq_response_curve). What is drawn is what is
 * heard — including the parts a slider strip hides, like two adjacent bands
 * summing to more boost than either was set to.
 *
 * PERFORMANCE
 *
 * The first version called a per-frequency magnitude helper once per pixel
 * column, and that helper recomputed all fifteen biquads from scratch every
 * time — roughly 16,000 pow/cos/log10 calls per frame, on the main thread,
 * during a drag. It was visibly laggy. Now the coefficients are computed once
 * per curve, and the curve itself is cached: it is rebuilt only when a gain
 * actually changes or the widget is resized, not on every frame.
 *
 * Axes: log frequency across (20 Hz .. 20 kHz, matching how pitch is heard),
 * linear dB up (+-12, the range the settings clamp to).
 */

#include "eq_graph.h"
#include "../audio/dsp.h"


#include <math.h>

#define EQ_MIN_DB     (-12.0)
#define EQ_MAX_DB     ( 12.0)
#define EQ_MIN_HZ     20.0
#define EQ_MAX_HZ     20000.0
#define GRAPH_HEIGHT  210
#define PAD_L         42.0
#define PAD_R         14.0
#define PAD_T         14.0
#define PAD_B         26.0
#define HANDLE_R      4.5

/* The filter shape is rate-dependent; this is the rate Spotify decodes at. */
#define DISPLAY_RATE  44100

/*
 * Pixels between curve samples.
 *
 * The curve used to be evaluated and drawn at one point per pixel -- around a
 * thousand of them at this width. Every redraw then traced a thousand-segment
 * path and stroked it twice, once wide for the glow and once narrow, both with
 * round joins, and every drag motion re-evaluated all thousand points through
 * fifteen biquads. That is the lag, and almost all of it was wasted: the
 * response is smooth on a log axis, so consecutive pixels differ by far less
 * than a pixel.
 *
 * At four pixels the drawn shape is indistinguishable and there is a quarter
 * as much of everything.
 */
#define CURVE_STEP_PX 4

struct _SpotifyGtkEqGraph {
  GtkDrawingArea parent_instance;

  gdouble gains[SPOTIFYGTK_EQ_BANDS];

  /*
   * The grid, its labels and the panel behind them do not change while a
   * handle is dragged, but they were redrawn on every motion event -- including
   * every label through cairo's toy text API, which re-resolves a font each
   * call. Rendered once into a surface and blitted instead, so a drag costs the
   * curve and nothing else.
   */
  cairo_surface_t *bg;
  gint             bg_w, bg_h;
  /* Text colour the cached background was drawn with. Everything in it is
   * derived from that, so a palette change has to invalidate it. */
  GdkRGBA          bg_fg;

  /* Frequency per pixel column. Depends only on width, so it is not rebuilt
   * with the curve. */
  gdouble *freqs;
  gint     freqs_len;
  gint    active_band;      /* -1 when not dragging */
  gint    hover_band;       /* -1 when the pointer is away */
  gdouble drag_start_y;

  /* Cached response, one dB value per pixel column of the plot area. */
  gdouble *curve;
  gint     curve_len;
  gboolean curve_dirty;
};

G_DEFINE_FINAL_TYPE (SpotifyGtkEqGraph, spotifygtk_eq_graph, GTK_TYPE_DRAWING_AREA)

/*
 * Redraw when the palette changes.
 *
 * Invalidating the cached background is only half of it -- something has to
 * ask for a frame, and a drawing area whose own geometry has not changed does
 * not necessarily get one from a stylesheet reload. Without this the new
 * colours appeared at the next unrelated redraw, or at the next start, which
 * is what "it needs a full restart" was.
 */
static void
eq_graph_css_changed (GtkWidget *widget, GtkCssStyleChange *change)
{
  GTK_WIDGET_CLASS (spotifygtk_eq_graph_parent_class)->css_changed (widget, change);
  gtk_widget_queue_draw (widget);
}

enum { BAND_CHANGED, N_SIGNALS };
static guint signals[N_SIGNALS];

/* --- coordinate mapping --- */

static gdouble
freq_to_x (gdouble hz, gdouble w)
{
  gdouble t = (log10 (hz) - log10 (EQ_MIN_HZ)) /
              (log10 (EQ_MAX_HZ) - log10 (EQ_MIN_HZ));
  return PAD_L + t * (w - PAD_L - PAD_R);
}

static gdouble
x_to_freq (gdouble x, gdouble w)
{
  gdouble t = (x - PAD_L) / MAX (1.0, w - PAD_L - PAD_R);
  return pow (10.0, log10 (EQ_MIN_HZ) + t * (log10 (EQ_MAX_HZ) - log10 (EQ_MIN_HZ)));
}

static gdouble
db_to_y (gdouble db, gdouble h)
{
  gdouble t = (EQ_MAX_DB - db) / (EQ_MAX_DB - EQ_MIN_DB);
  return PAD_T + t * (h - PAD_T - PAD_B);
}

static gdouble
y_to_db (gdouble y, gdouble h)
{
  gdouble t = (y - PAD_T) / MAX (1.0, h - PAD_T - PAD_B);
  return CLAMP (EQ_MAX_DB - t * (EQ_MAX_DB - EQ_MIN_DB), EQ_MIN_DB, EQ_MAX_DB);
}

static gchar *
freq_label (gint hz)
{
  if (hz >= 1000)
    return g_strdup_printf ("%gk", hz / 1000.0);
  return g_strdup_printf ("%d", hz);
}

/* --- cached curve --- */

/* Rebuilt only when a gain changes or the width does; see the header comment
 * on why this is not done per frame. */
/* Samples needed to span the plot at CURVE_STEP_PX, including the right edge. */
static gint
curve_points_for (gdouble w)
{
  gint span = (gint) (w - PAD_L - PAD_R);
  if (span < 2)
    return 0;
  return span / CURVE_STEP_PX + 2;
}

/* Plot x of sample `i`, clamped to the right edge so the last one lands on it
 * exactly rather than short of it. */
static gdouble
curve_x (gint i, gdouble w)
{
  gdouble x = PAD_L + (gdouble) i * CURVE_STEP_PX;
  return MIN (x, w - PAD_R);
}

static void
rebuild_curve (SpotifyGtkEqGraph *self, gdouble w)
{
  gint n = curve_points_for (w);
  if (n < 2)
    return;

  if (n != self->curve_len) {
    g_free (self->curve);
    self->curve     = g_new0 (gdouble, n);
    self->curve_len = n;
  }

  if (self->freqs_len != n) {
    g_free (self->freqs);
    self->freqs = g_new (gdouble, n);
    for (gint i = 0; i < n; i++)
      self->freqs[i] = x_to_freq (curve_x (i, w), w);
    self->freqs_len = n;
  }

  spotifygtk_eq_response_curve (self->gains, DISPLAY_RATE, self->freqs,
                                self->curve, n);
  self->curve_dirty = FALSE;
}

/* --- drawing --- */

static void
rounded_rect (cairo_t *cr, gdouble x, gdouble y, gdouble w, gdouble h, gdouble r)
{
  cairo_new_sub_path (cr);
  cairo_arc (cr, x + w - r, y + r,     r, -G_PI / 2, 0);
  cairo_arc (cr, x + w - r, y + h - r, r, 0,          G_PI / 2);
  cairo_arc (cr, x + r,     y + h - r, r, G_PI / 2,   G_PI);
  cairo_arc (cr, x + r,     y + r,     r, G_PI,       1.5 * G_PI);
  cairo_close_path (cr);
}

static void
draw_func (GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer data)
{
  SpotifyGtkEqGraph *self = SPOTIFYGTK_EQ_GRAPH (area);
  gdouble w = width, h = height;
  gdouble plot_top = PAD_T, plot_bot = h - PAD_B;
  gdouble x0 = PAD_L, x1 = w - PAD_R;

  if (x1 - x0 < 4.0 || plot_bot - plot_top < 4.0)
    return;

  if (self->curve_dirty || self->curve_len != curve_points_for (w))
    rebuild_curve (self, w);
  if (!self->curve)
    return;

  GdkRGBA fg;
  gtk_widget_get_color (GTK_WIDGET (area), &fg);

  /*
   * Every neutral here is expressed relative to the text colour, and nothing
   * branches on which theme is in use.
   *
   * Branching is what kept breaking: fixing the light theme meant literal
   * blacks became greys the dark theme could not show, fixing the dark theme
   * put them back and the light one turned muddy, and a wrong guess about
   * which theme was active flipped both at once.
   *
   * The text colour is reliably the opposite of the page behind it, whichever
   * theme that is -- so `fg` at a low alpha is a subtle tint against the page
   * in either, and its inverse is near enough the page colour itself for
   * anything that needs to sit on top of the drawing. Same contrast both ways
   * round, one code path, nothing to detect.
   */
  GdkRGBA bg = { 1.0 - fg.red, 1.0 - fg.green, 1.0 - fg.blue, 1.0 };

  /* Static layer: panel, grid and labels. Redrawn only when the size changes. */
  /*
   * Rebuild on a palette change as well as a resize.
   *
   * The well, the grid and the labels are all drawn from the text colour and
   * then cached, so switching theme left the previous theme's background in
   * place -- correct only after a restart, when the cache was built fresh.
   * Size was the only thing invalidating it.
   */
  if (!self->bg || self->bg_w != width || self->bg_h != height ||
      !gdk_rgba_equal (&self->bg_fg, &fg)) {
    g_clear_pointer (&self->bg, cairo_surface_destroy);
    self->bg = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, width, height);
    self->bg_w = width; self->bg_h = height;
    self->bg_fg = fg;

    cairo_t *bc = cairo_create (self->bg);
    cairo_select_font_face (bc, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size (bc, 10.0);
    cairo_set_line_width (bc, 1.0);

    /* A recessed plot area, the way a mixing EQ reads: the curve sits inside a
     * darker well rather than floating on the page. */
    cairo_set_source_rgba (bc, fg.red, fg.green, fg.blue, 0.06);
    rounded_rect (bc, x0, plot_top, x1 - x0, plot_bot - plot_top, 6.0);
    cairo_fill (bc);

    /* Decade lines carry the eye; the intermediate bands are hints. */
    for (int b = 0; b < SPOTIFYGTK_EQ_BANDS; b++) {
      gdouble f = spotifygtk_eq_frequencies[b];
      gdouble x = freq_to_x (f, w);
      gboolean decade = (b % 2) == 0;
      cairo_set_source_rgba (bc, fg.red, fg.green, fg.blue, decade ? 0.10 : 0.045);
      cairo_move_to (bc, x, plot_top);
      cairo_line_to (bc, x, plot_bot);
      cairo_stroke (bc);

      if (!decade)
        continue;
      g_autofree gchar *lbl = freq_label (f);
      cairo_text_extents_t ext;
      cairo_text_extents (bc, lbl, &ext);
      cairo_set_source_rgba (bc, fg.red, fg.green, fg.blue, 0.42);
      cairo_move_to (bc, x - ext.width / 2.0, h - 8.0);
      cairo_show_text (bc, lbl);
    }

    for (gdouble db = EQ_MIN_DB; db <= EQ_MAX_DB + 0.1; db += 6.0) {
      gdouble y = db_to_y (db, h);
      gboolean zero = fabs (db) < 0.001;
      cairo_set_source_rgba (bc, fg.red, fg.green, fg.blue, zero ? 0.30 : 0.085);
      cairo_set_line_width (bc, zero ? 1.4 : 1.0);
      cairo_move_to (bc, x0, y);
      cairo_line_to (bc, x1, y);
      cairo_stroke (bc);

      g_autofree gchar *lbl = g_strdup_printf ("%+g", db);
      cairo_text_extents_t ext;
      cairo_text_extents (bc, lbl, &ext);
      cairo_set_source_rgba (bc, fg.red, fg.green, fg.blue, 0.42);
      cairo_move_to (bc, PAD_L - 8.0 - ext.width, y + 3.5);
      cairo_show_text (bc, lbl);
    }
    cairo_destroy (bc);
  }

  cairo_set_source_surface (cr, self->bg, 0, 0);
  cairo_paint (cr);

  /* Clip so the fill and curve cannot bleed into the label gutters. */
  cairo_save (cr);
  cairo_rectangle (cr, x0, plot_top, x1 - x0, plot_bot - plot_top);
  cairo_clip (cr);

  /* Trace the response once; reuse the path for the fill and the stroke. */
  cairo_new_path (cr);
  for (gint i = 0; i < self->curve_len; i++) {
    gdouble x = curve_x (i, w);
    gdouble y = db_to_y (CLAMP (self->curve[i], EQ_MIN_DB, EQ_MAX_DB), h);
    if (i == 0) cairo_move_to (cr, x, y);
    else        cairo_line_to (cr, x, y);
  }
  cairo_path_t *curve = cairo_copy_path (cr);

  /* Fill from the curve down to the floor, fading out — the shape reads as a
   * solid mass hanging off the curve rather than a band pinned to 0 dB, which
   * is what made the old fill-to-zero look like a detached blob. */
  cairo_line_to (cr, x1, plot_bot);
  cairo_line_to (cr, x0, plot_bot);
  cairo_close_path (cr);

  cairo_pattern_t *grad = cairo_pattern_create_linear (0, plot_top, 0, plot_bot);
  cairo_pattern_add_color_stop_rgba (grad, 0.0, fg.red, fg.green, fg.blue, 0.34);
  cairo_pattern_add_color_stop_rgba (grad, 1.0, fg.red, fg.green, fg.blue, 0.02);
  cairo_set_source (cr, grad);
  cairo_fill (cr);
  cairo_pattern_destroy (grad);

  /* A soft wide pass under a crisp one: the curve glows the way a plugin's
   * response trace does, instead of reading as a flat vector line. */
  cairo_new_path (cr);
  cairo_append_path (cr, curve);
  cairo_set_source_rgba (cr, fg.red, fg.green, fg.blue, 0.18);
  cairo_set_line_width (cr, 6.0);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
  cairo_stroke (cr);

  cairo_new_path (cr);
  cairo_append_path (cr, curve);
  cairo_path_destroy (curve);
  cairo_set_source_rgba (cr, fg.red, fg.green, fg.blue, 0.98);
  cairo_set_line_width (cr, 2.0);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
  cairo_stroke (cr);

  cairo_restore (cr);

  /* A guide down the band being touched, so the frequency being changed is
   * unambiguous while dragging. */
  gint focus = self->active_band >= 0 ? self->active_band : self->hover_band;
  if (focus >= 0 && focus < SPOTIFYGTK_EQ_BANDS) {
    gdouble fx = freq_to_x (spotifygtk_eq_frequencies[focus], w);
    cairo_save (cr);
    cairo_rectangle (cr, x0, plot_top, x1 - x0, plot_bot - plot_top);
    cairo_clip (cr);
    cairo_set_source_rgba (cr, fg.red, fg.green, fg.blue, 0.22);
    cairo_set_line_width (cr, 1.0);
    cairo_move_to (cr, fx, plot_top);
    cairo_line_to (cr, fx, plot_bot);
    cairo_stroke (cr);
    cairo_restore (cr);
  }

  /* Handles sit on the curve at each band centre. */
  for (int b = 0; b < SPOTIFYGTK_EQ_BANDS; b++) {
    gdouble x = freq_to_x (spotifygtk_eq_frequencies[b], w);
    gint    i = CLAMP ((gint) ((x - x0) / CURVE_STEP_PX), 0, self->curve_len - 1);
    gdouble y = db_to_y (CLAMP (self->curve[i], EQ_MIN_DB, EQ_MAX_DB), h);
    gboolean hot = (b == self->active_band || b == self->hover_band);
    gdouble  r   = hot ? HANDLE_R + 1.5 : HANDLE_R;

    cairo_set_source_rgba (cr, fg.red, fg.green, fg.blue, 1.0);
    cairo_arc (cr, x, y, r, 0, 2 * G_PI);
    cairo_fill (cr);

    /* The ring separates the handle from the curve running under it, so it is
     * the page behind -- which is white only on a light theme. */
    cairo_set_source_rgba (cr, bg.red, bg.green, bg.blue, hot ? 0.95 : 0.75);
    cairo_set_line_width (cr, 1.5);
    cairo_arc (cr, x, y, r, 0, 2 * G_PI);
    cairo_stroke (cr);
  }
  /* Numeric readout for the focused band. A curve says the shape; the number
   * says what was actually set, which is the thing a mix decision needs. */
  if (focus >= 0 && focus < SPOTIFYGTK_EQ_BANDS) {
    g_autofree gchar *fl = freq_label (spotifygtk_eq_frequencies[focus]);
    g_autofree gchar *txt =
      g_strdup_printf ("%s   %+.1f dB", fl, self->gains[focus]);

    cairo_select_font_face (cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size (cr, 11.0);
    cairo_text_extents_t ext;
    cairo_text_extents (cr, txt, &ext);

    gdouble bx = x1 - ext.width - 12.0, by = plot_top + 8.0;
    /* The chip only has to lift the text off the grid behind it, so it is the
     * page colour at most of full opacity -- dark on a dark theme, light on a
     * light one, without being told which. */
    cairo_set_source_rgba (cr, bg.red, bg.green, bg.blue, 0.78);
    rounded_rect (cr, bx - 7.0, by - 2.0, ext.width + 14.0, ext.height + 10.0, 4.0);
    cairo_fill (cr);

    cairo_set_source_rgba (cr, fg.red, fg.green, fg.blue, 1.0);
    cairo_move_to (cr, bx, by + ext.height + 2.0);
    cairo_show_text (cr, txt);
  }

  (void) data;
}

/* --- interaction --- */

/* Nearest band by horizontal distance: the handle rides the curve, so its
 * height moves as neighbours change, and x is what the pointer is aiming at. */
static gint
band_at_x (gdouble x, gdouble w)
{
  gint    best = 0;
  gdouble best_d = G_MAXDOUBLE;
  for (int b = 0; b < SPOTIFYGTK_EQ_BANDS; b++) {
    gdouble d = fabs (freq_to_x (spotifygtk_eq_frequencies[b], w) - x);
    if (d < best_d) { best_d = d; best = b; }
  }
  return best;
}

static void
apply_drag (SpotifyGtkEqGraph *self, gdouble y)
{
  if (self->active_band < 0)
    return;

  gdouble h  = gtk_widget_get_height (GTK_WIDGET (self));
  /* Snap to whole dB: the settings store works in 1 dB steps, and a continuous
   * value would write a setting and rebuild the curve on every motion event. */
  gdouble db = CLAMP (round (y_to_db (y, h)), EQ_MIN_DB, EQ_MAX_DB);

  if (self->gains[self->active_band] == db)
    return;

  self->gains[self->active_band] = db;
  self->curve_dirty = TRUE;
  g_signal_emit (self, signals[BAND_CHANGED], 0, (guint) self->active_band, db);
  gtk_widget_queue_draw (GTK_WIDGET (self));
}

static void
on_drag_begin (GtkGestureDrag *gesture, gdouble x, gdouble y, gpointer user_data)
{
  SpotifyGtkEqGraph *self = user_data;
  self->active_band  = band_at_x (x, gtk_widget_get_width (GTK_WIDGET (self)));
  self->drag_start_y = y;
  apply_drag (self, y);
  gtk_widget_queue_draw (GTK_WIDGET (self));
  (void) gesture;
}

static void
on_drag_update (GtkGestureDrag *gesture, gdouble ox, gdouble oy, gpointer user_data)
{
  SpotifyGtkEqGraph *self = user_data;
  apply_drag (self, self->drag_start_y + oy);
  (void) gesture; (void) ox;
}

static void
on_drag_end (GtkGestureDrag *gesture, gdouble ox, gdouble oy, gpointer user_data)
{
  SpotifyGtkEqGraph *self = user_data;
  apply_drag (self, self->drag_start_y + oy);
  self->active_band = -1;
  gtk_widget_queue_draw (GTK_WIDGET (self));
  (void) gesture; (void) ox;
}

static void
on_motion (GtkEventControllerMotion *ctl, gdouble x, gdouble y, gpointer user_data)
{
  SpotifyGtkEqGraph *self = user_data;
  gint b = band_at_x (x, gtk_widget_get_width (GTK_WIDGET (self)));
  if (b != self->hover_band) {
    self->hover_band = b;
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
  (void) ctl; (void) y;
}

static void
on_motion_leave (GtkEventControllerMotion *ctl, gpointer user_data)
{
  SpotifyGtkEqGraph *self = user_data;
  if (self->hover_band != -1) {
    self->hover_band = -1;
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
  (void) ctl;
}

/* --- boilerplate --- */

void
spotifygtk_eq_graph_set_gains (SpotifyGtkEqGraph *self, const gdouble *gains_db)
{
  g_return_if_fail (SPOTIFYGTK_IS_EQ_GRAPH (self));
  if (!gains_db)
    return;
  for (int b = 0; b < SPOTIFYGTK_EQ_BANDS; b++)
    self->gains[b] = CLAMP (gains_db[b], EQ_MIN_DB, EQ_MAX_DB);
  self->curve_dirty = TRUE;
  gtk_widget_queue_draw (GTK_WIDGET (self));
}

static void
spotifygtk_eq_graph_finalize (GObject *object)
{
  SpotifyGtkEqGraph *self = SPOTIFYGTK_EQ_GRAPH (object);
  g_clear_pointer (&self->bg, cairo_surface_destroy);
  g_clear_pointer (&self->freqs, g_free);
  g_clear_pointer (&self->curve, g_free);
  G_OBJECT_CLASS (spotifygtk_eq_graph_parent_class)->finalize (object);
}

static void
spotifygtk_eq_graph_class_init (SpotifyGtkEqGraphClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = spotifygtk_eq_graph_finalize;
  GTK_WIDGET_CLASS (klass)->css_changed = eq_graph_css_changed;

  signals[BAND_CHANGED] = g_signal_new (
    "band-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
    NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_UINT, G_TYPE_DOUBLE);
}

static void
spotifygtk_eq_graph_init (SpotifyGtkEqGraph *self)
{
  self->active_band = -1;
  self->hover_band  = -1;
  self->curve_dirty = TRUE;
  gtk_widget_set_size_request (GTK_WIDGET (self), -1, GRAPH_HEIGHT);
  gtk_widget_set_hexpand (GTK_WIDGET (self), TRUE);

  gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (self), draw_func, NULL, NULL);

  GtkGesture *drag = gtk_gesture_drag_new ();
  g_signal_connect (drag, "drag-begin",  G_CALLBACK (on_drag_begin),  self);
  g_signal_connect (drag, "drag-update", G_CALLBACK (on_drag_update), self);
  g_signal_connect (drag, "drag-end",    G_CALLBACK (on_drag_end),    self);
  gtk_widget_add_controller (GTK_WIDGET (self), GTK_EVENT_CONTROLLER (drag));

  GtkEventController *motion = gtk_event_controller_motion_new ();
  g_signal_connect (motion, "motion", G_CALLBACK (on_motion), self);
  g_signal_connect (motion, "leave",  G_CALLBACK (on_motion_leave), self);
  gtk_widget_add_controller (GTK_WIDGET (self), motion);
}

SpotifyGtkEqGraph *
spotifygtk_eq_graph_new (void)
{
  return g_object_new (SPOTIFYGTK_TYPE_EQ_GRAPH, NULL);
}
