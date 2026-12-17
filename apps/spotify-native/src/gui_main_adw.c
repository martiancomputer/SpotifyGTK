/*
 * gui_main_adw.c — Entry point for the libadwaita SpotifyGTK Native shell.
 */

#include "config.h"
#include "ui/window.h"
#include "playback_probe.h"
#include "log_file.h"
#include "ui/ui_trace.h"
#include "ui/cover_loader.h"
#include "ui/settings.h"
#include "ui/frame_stats.h"
#ifdef G_OS_WIN32
#include <glib/gwin32.h>
#endif

static gboolean
stats_tick (gpointer data)
{
  (void) data;
  spotifygtk_cover_log_stats ("periodic");
  return G_SOURCE_CONTINUE;
}

static void
log_active_renderer (GtkWidget *widget, gpointer user_data)
{
  GskRenderer *renderer = gtk_native_get_renderer (GTK_NATIVE (widget));
  GdkDisplay *display = gtk_widget_get_display (widget);
  g_message ("renderer: active=%s display=%s",
             renderer ? G_OBJECT_TYPE_NAME (renderer) : "unavailable",
             display ? G_OBJECT_TYPE_NAME (display) : "unavailable");
  if (g_getenv ("SPOTIFY_FONT_DIAGNOSTICS")) {
    PangoContext *context = gtk_widget_get_pango_context (widget);
    const PangoFontDescription *requested = pango_context_get_font_description (context);
    g_autoptr(PangoFont) font = pango_context_load_font (context, requested);
    g_autoptr(PangoFontDescription) actual = font ? pango_font_describe (font) : NULL;
    g_autofree gchar *description = actual ? pango_font_description_to_string (actual) : NULL;
    g_message ("font-diagnostics: map=%s resolved=%s",
      G_OBJECT_TYPE_NAME (pango_context_get_font_map (context)),
      description ? description : "unavailable");
  }
  spotifygtk_frame_stats_attach (widget);
  (void) user_data;
}

/* GSK chooses its renderer while GTK initializes the display, so a saved
 * preference must become an environment override before GtkApplication can
 * get that far. An explicit process environment always wins; this keeps
 * command-line diagnostics and emergency software fallback available. */
static void
apply_renderer_preference (void)
{
  const gchar *external = g_getenv ("GSK_RENDERER");
  if (external && *external) {
    g_message ("renderer: using external GSK_RENDERER=%s", external);
    return;
  }

  SpotifyGtkRenderer preference = spotifygtk_settings_get_renderer (
    spotifygtk_settings_get_default ());
  const gchar *backend = spotifygtk_renderer_backend (preference);
  if (!backend) {
    g_message ("renderer: Automatic (GTK chooses)");
    return;
  }

  if (g_setenv ("GSK_RENDERER", backend, TRUE))
    g_message ("renderer: requested=%s from settings", backend);
  else
    g_warning ("renderer: could not set GSK_RENDERER=%s", backend);
}

static void
on_activate (GtkApplication *app, gpointer user_data)
{
  adw_init ();
#ifdef G_OS_WIN32
  /* GDI private registration alone does not populate Pango's DirectWrite
   * collection. Load the same UI faces used by the Linux CSS into Pango. */
  static gboolean fonts_loaded;
  if (!fonts_loaded) {
    g_autofree gchar *module_dir = g_win32_get_package_installation_directory_of_module (NULL);
    static const gchar *faces[] = {
      "Adwaita/AdwaitaSans-Regular.ttf", "Adwaita/AdwaitaSans-Italic.ttf",
      "noto/NotoSans-Regular.ttf", "noto/NotoSans-Bold.ttf",
      "noto/NotoSans-Italic.ttf", "noto/NotoSans-BoldItalic.ttf"
    };
    for (guint i = 0; i < G_N_ELEMENTS (faces); i++) {
      g_autofree gchar *path = g_build_filename (module_dir, "share", "fonts", faces[i], NULL);
      g_autoptr(GError) error = NULL;
      if (!pango_font_map_add_font_file (pango_cairo_font_map_get_default (), path, &error))
        g_warning ("Could not load a bundled interface font: %s", error ? error->message : "unsupported backend");
    }
    /* Preserve fractional glyph advances before interface zoom is applied.
     * Integer metric hinting disables subpixel positioning, while RGB
     * subpixel antialiasing is unsuitable for transformed text. */
    g_object_set (gtk_settings_get_default (), "gtk-font-name", "Adwaita Sans 10",
      "gtk-hint-font-metrics", FALSE,
      "gtk-xft-antialias", 1,
      "gtk-xft-hintstyle", "hintslight",
      "gtk-xft-rgba", "none",
      "gtk-primary-button-warps-slider", TRUE, NULL);
    fonts_loaded = TRUE;
  }
#endif

  /* GtkApplication is single-instance, so launching again while one is
   * running routes here rather than starting a new process. Building a
   * second window each time meant a second launch silently stacked another
   * copy of the whole UI -- including a second sign-in -- instead of
   * raising the one already open. */
  GtkWindow *existing = gtk_application_get_active_window (app);
  if (existing) {
    gtk_window_present (existing);
    (void) user_data;
    return;
  }

  spotifygtk_ui_trace_init (spotifygtk_log_file_path ());

  /* Periodic rather than at exit: the app is usually killed rather than closed
   * cleanly -- a timeout, a window manager, Ctrl-C -- and none of those reach
   * a shutdown path, so an exit-time report measures nothing most of the time.
   * The scroll-settle hook has the opposite problem: it needs someone to
   * scroll. */
  if (g_getenv ("SPOTIFY_COVER_STATS"))
    g_timeout_add_seconds (15, (GSourceFunc) stats_tick, NULL);

  /*
   * Name the window's icon, and make sure the name resolves.
   *
   * Only the legacy gui_main did this, so the libadwaita build -- the one that
   * ships -- presented a generic placeholder in the launcher, the task
   * switcher and the window list, despite data/ carrying a perfectly good
   * SVG all along. Setting the default covers every window the app opens.
   *
   * The search path is for running uninstalled: the icon lives in the source
   * tree, not in any theme directory, so a build-dir run would otherwise find
   * nothing to draw and fall back to the same placeholder.
   */
  gtk_window_set_default_icon_name (APP_ID);

  if (g_file_test (SPOTIFYGTK_SRC_DATA_DIR, G_FILE_TEST_IS_DIR))
    gtk_icon_theme_add_search_path (
      gtk_icon_theme_get_for_display (gdk_display_get_default ()),
      SPOTIFYGTK_SRC_DATA_DIR);

  SpotifyGtkNativeWindow *win = spotifygtk_native_window_new (app);
  g_signal_connect (win, "realize", G_CALLBACK (log_active_renderer), NULL);
  gtk_window_set_icon_name (GTK_WINDOW (win), APP_ID);
  gtk_window_present (GTK_WINDOW (win));
  (void) user_data;
}

int
main (int argc, char *argv[])
{
  /* Before anything else that might log, so a bug report covers sign-in and
   * the AP handshake rather than starting halfway through the session. */
#ifdef SPOTIFYGTK_VERBOSE
  /* Set before GTK or workers start. A diagnostic build enables the existing
   * bounded performance/layout summaries without extra shell switches. Never
   * enable active probes or protocol payload/authentication dumps here. */
  const gchar *diagnostics[] = { "SPOTIFY_COVER_STATS", "SPOTIFY_SCROLL_STATS",
    "SPOTIFYGTK_LAYOUT_DIAGNOSTICS", "SPOTIFY_FONT_DIAGNOSTICS",
    "SPOTIFY_WINDOW_DIAGNOSTICS" };
  for (guint i = 0; i < G_N_ELEMENTS (diagnostics); i++)
    g_setenv (diagnostics[i], "1", FALSE);
#endif
  spotifygtk_runtime_init ();
  spotifygtk_log_file_init ();
  apply_renderer_preference ();

  /* Single-instance is right for users but blocks running a freshly built
   * copy while another is already open, which makes verifying UI changes
   * awkward. SPOTIFY_DEV_INSTANCE opts out for development. */
  GApplicationFlags flags = G_APPLICATION_DEFAULT_FLAGS;
  const gchar *dev_instance = g_getenv ("SPOTIFY_DEV_INSTANCE");
  if (dev_instance && *dev_instance) {
    flags |= G_APPLICATION_NON_UNIQUE;
    g_message ("running as a non-unique dev instance");
  }

  /* Diagnostic path: drives player_service directly with no window, which
   * is the only way to exercise it — it is not linked into the harness. */
  const gchar *playback_probe = g_getenv ("SPOTIFY_PROBE_PLAYBACK");
  if (playback_probe && *playback_probe) {
    gtk_init ();
    return spotifygtk_run_playback_probe (playback_probe);
  }

  GtkApplication *app = gtk_application_new (APP_ID, flags);
  g_signal_connect (app, "activate", G_CALLBACK (on_activate), NULL);

  int status = g_application_run (G_APPLICATION (app), argc, argv);

  g_object_unref (app);
  spotifygtk_ui_trace_shutdown ();
  spotifygtk_log_file_shutdown ();
  return status;
}
