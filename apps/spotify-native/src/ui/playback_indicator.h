#pragma once
#include <gtk/gtk.h>
#include <math.h>

#define SPOTIFYGTK_PLAYBACK_WIDTH 10
#define SPOTIFYGTK_PLAYBACK_HEIGHT 11

/* Shared pixel geometry, color, and phases for song rows and media cards. */
static inline void
spotifygtk_playback_bars_paint (GtkDrawingArea *area, cairo_t *cr, gdouble origin,
                                gdouble seconds, gint height)
{
  static const gdouble periods[] = { 0.62, 0.43, 0.81 };
  static const gdouble phases[] = { 0.0, 0.5, 0.25 };
  GdkRGBA fg;
  gtk_widget_get_color (GTK_WIDGET (area), &fg);
  gdk_cairo_set_source_rgba (cr, &fg);
  for (guint i = 0; i < 3; i++)
    {
      gdouble t = seconds / periods[i] + phases[i];
      gdouble h = (0.25 + 0.75 * (0.5 + 0.5 * sin (t * 2.0 * G_PI))) * height;
      cairo_rectangle (cr, origin + i * 4, height - h, 2, h);
    }
  cairo_fill (cr);
}

typedef struct
{
  gboolean current, playing;
  guint tick;
  gint64 last_draw;
  gdouble seconds;
} SpotifyGtkPlaybackIndicator;

static inline void
spotifygtk_playback_indicator_draw (GtkDrawingArea *area, cairo_t *cr,
                                    gint width, gint height, gpointer data)
{
  SpotifyGtkPlaybackIndicator *state = data;
  spotifygtk_playback_bars_paint (area, cr, 0, state->seconds, height);
  (void)width;
}

static inline gboolean
spotifygtk_playback_indicator_tick (GtkWidget *widget, GdkFrameClock *clock,
                                    gpointer data)
{
  SpotifyGtkPlaybackIndicator *state = data;
  gint64 now = gdk_frame_clock_get_frame_time (clock);
  if (!state->last_draw || now - state->last_draw >= 50000)
    {
      state->last_draw = now;
      state->seconds = (gdouble)now / G_USEC_PER_SEC;
      gtk_widget_queue_draw (widget);
    }
  return G_SOURCE_CONTINUE;
}

static inline void
spotifygtk_playback_indicator_stop (GtkWidget *widget, gpointer data)
{
  SpotifyGtkPlaybackIndicator *state = data;
  if (state->tick)
    gtk_widget_remove_tick_callback (widget, state->tick);
  state->tick = 0;
  state->last_draw = 0;
}

static inline void
spotifygtk_playback_indicator_map (GtkWidget *widget, gpointer data)
{
  SpotifyGtkPlaybackIndicator *state = data;
  if (state->current && state->playing && !state->tick)
    state->tick = gtk_widget_add_tick_callback (
        widget, spotifygtk_playback_indicator_tick, state, NULL);
}

static inline GtkWidget *
spotifygtk_playback_indicator_new (void)
{
  GtkWidget *area = gtk_drawing_area_new ();
  gtk_widget_add_css_class (area, "playback-indicator");
  SpotifyGtkPlaybackIndicator *state = g_new0 (SpotifyGtkPlaybackIndicator, 1);
  g_object_set_data_full (G_OBJECT (area), "playback-indicator", state,
                          g_free);
  gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (area),
                                  spotifygtk_playback_indicator_draw, state,
                                  NULL);
  gtk_widget_set_size_request (area, SPOTIFYGTK_PLAYBACK_WIDTH,
                               SPOTIFYGTK_PLAYBACK_HEIGHT);
  gtk_widget_set_can_target (area, FALSE);
  gtk_widget_set_halign (area, GTK_ALIGN_END);
  gtk_widget_set_valign (area, GTK_ALIGN_CENTER);
  gtk_widget_set_visible (area, FALSE);
  g_signal_connect (area, "map",
                    G_CALLBACK (spotifygtk_playback_indicator_map), state);
  g_signal_connect (area, "unmap",
                    G_CALLBACK (spotifygtk_playback_indicator_stop), state);
  return area;
}

static inline void
spotifygtk_playback_indicator_set (GtkWidget *area, gboolean current,
                                   gboolean playing)
{
  SpotifyGtkPlaybackIndicator *state
      = g_object_get_data (G_OBJECT (area), "playback-indicator");
  if (state->current == !!current && state->playing == !!playing)
    return;
  state->current = !!current;
  state->playing = !!playing;
  if (!current || !playing)
    spotifygtk_playback_indicator_stop (area, state);
  gtk_widget_set_visible (area, current);
  if (gtk_widget_get_mapped (area))
    spotifygtk_playback_indicator_map (area, state);
}
