#include "../src/ui/smooth_scroll.c"
#include <glib/gstdio.h>

static void
repeated_attach (void)
{
  GtkScrolledWindow *scroller = GTK_SCROLLED_WINDOW (gtk_scrolled_window_new ());
  g_object_ref_sink (scroller);
  spotifygtk_smooth_scroll_attach (scroller, GTK_ORIENTATION_VERTICAL);
  gpointer first = g_object_get_data (G_OBJECT (scroller), "spotifygtk-smooth-scroll");
  g_assert_nonnull (first);
  g_autoptr(GListModel) controllers = gtk_widget_observe_controllers (GTK_WIDGET (scroller));
  guint count = g_list_model_get_n_items (controllers);
  spotifygtk_smooth_scroll_attach (scroller, GTK_ORIENTATION_VERTICAL);
  g_assert_true (first == g_object_get_data (G_OBJECT (scroller), "spotifygtk-smooth-scroll"));
  g_assert_cmpuint (g_list_model_get_n_items (controllers), ==, count);
  g_clear_object (&controllers);
  g_object_unref (scroller);
}

static void
variable_row_anchors (void)
{
  GtkScrolledWindow *scroller = GTK_SCROLLED_WINDOW (gtk_scrolled_window_new ());
  g_object_ref_sink (scroller);
  gtk_scrolled_window_set_child (scroller, gtk_list_view_new (NULL, NULL));
  GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment (scroller);
  gtk_adjustment_configure (adj, 3000, 0, 60000, 1, 100, 792);
  spotifygtk_smooth_scroll_attach (scroller, GTK_ORIENTATION_VERTICAL);
  SmoothScroll *ss = g_object_get_data (G_OBJECT (scroller), "spotifygtk-smooth-scroll");
  ss->last_set = 3000; ss->target = 4000;
  gtk_adjustment_set_value (adj, 3219);
  g_assert_false (reconcile_scroll_anchor (ss, adj));
  spotifygtk_smooth_scroll_set_variable_rows (scroller);
  g_assert_true (reconcile_scroll_anchor (ss, adj));
  g_assert_cmpfloat (ss->target, ==, 4219);
  /* GTK can re-anchor a later frame without another upper notification. */
  gtk_adjustment_set_value (adj, 3000);
  g_assert_true (reconcile_scroll_anchor (ss, adj));
  g_assert_cmpfloat (ss->target, ==, 4000);
  gtk_adjustment_set_value (adj, 4500);
  g_assert_true (reconcile_scroll_anchor (ss, adj));
  g_assert_cmpfloat (ss->target, ==, 5500);
  gtk_adjustment_set_value (adj, 4719);
  ss->tick = gtk_widget_add_tick_callback (GTK_WIDGET (scroller), smooth_scroll_tick, ss, NULL);
  GtkEventController *wheel = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  gdouble step;
  scroll_character (&step, NULL);
  g_assert_true (on_scroll (GTK_EVENT_CONTROLLER_SCROLL (wheel), 0, 1, ss));
  g_assert_cmpfloat (ss->target, ==, 5500 + 219 + step);
  spotifygtk_smooth_scroll_cancel (scroller);
  g_object_unref (wheel);
  g_autoptr(GListModel) controllers = gtk_widget_observe_controllers (GTK_WIDGET (scroller));
  guint count = g_list_model_get_n_items (controllers);
  spotifygtk_smooth_scroll_set_variable_rows (scroller);
  g_assert_cmpuint (g_list_model_get_n_items (controllers), ==, count);
  ss->tick = gtk_widget_add_tick_callback (GTK_WIDGET (scroller), smooth_scroll_tick, ss, NULL);
  on_unmap (GTK_WIDGET (scroller), NULL);
  g_assert_cmpuint (ss->tick, ==, 0);
  g_assert_cmpfloat (ss->target, ==, gtk_adjustment_get_value (adj));
  ss->tick = gtk_widget_add_tick_callback (GTK_WIDGET (scroller), smooth_scroll_tick, ss, NULL);
  gtk_adjustment_set_page_size (adj, 850);
  g_assert_cmpuint (ss->tick, ==, 0);
  g_clear_object (&controllers);
  g_object_unref (scroller);
}

static void
pixel_coordinates (void)
{
  GtkScrolledWindow *scroller = GTK_SCROLLED_WINDOW (gtk_scrolled_window_new ());
  g_object_ref_sink (scroller);
  SmoothScroll ss = { .scroller = scroller };
  GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment (scroller);
  gtk_adjustment_configure (adj, 0, 0, 1000, 1, 100, 100);
  GtkWidget *list = gtk_list_view_new (NULL, NULL);
  gtk_scrolled_window_set_child (scroller, list);
  gtk_adjustment_configure (adj, 0, 0, 1000, 1, 100, 100);
  set_adjustment_value (&ss, adj, 123.7);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, 124);
  set_adjustment_value (&ss, adj, 12.2);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, 12);
  g_assert_false (ss.writing_adjustment);

  GtkWidget *grid = gtk_grid_view_new (NULL, NULL);
  gtk_scrolled_window_set_child (scroller, grid);
  gtk_adjustment_configure (adj, 0, 0, 1000, 1, 100, 100);
  set_adjustment_value (&ss, adj, 41.6);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, 42);

  gtk_scrolled_window_set_child (scroller, gtk_label_new ("Ordinary content"));
  gtk_adjustment_configure (adj, 0, 0, 1000, 1, 100, 100);
  set_adjustment_value (&ss, adj, 41.6);
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (adj), 41.6, 0.0001);
  g_object_unref (scroller);
}

static void
wheel_targets (void)
{
  g_autoptr(GtkWidget) widget = g_object_ref_sink (spotifygtk_smooth_scroll_new (GTK_ORIENTATION_VERTICAL));
  GtkScrolledWindow *scroller = GTK_SCROLLED_WINDOW (widget);
  GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment (scroller);
  gtk_adjustment_configure (adj, 10, 0, 2000, 30, 300, 300);
  SmoothScroll *ss = g_object_get_data (G_OBJECT (widget), "spotifygtk-smooth-scroll");
  g_autoptr(GtkEventController) ctrl = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  GtkEventControllerScroll *wheel = GTK_EVENT_CONTROLLER_SCROLL (ctrl);
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  spotifygtk_settings_set_scroll_smoothness (settings, 0);
  g_assert_true (on_scroll (wheel, 0, 0.5, ss));
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, 10);
  g_assert_cmpfloat (ss->target, ==, 54);
  spotifygtk_settings_set_scroll_smoothness (settings, 100);
  g_assert_true (on_scroll (wheel, 0, 1, ss));
  g_assert_cmpfloat (ss->target, ==, 202);
  /* A continuous device must immediately take over without a second ease. */
  g_assert_false (scroll_axis (ss, 2.5, FALSE));
  g_assert_false (spotifygtk_smooth_scroll_get_target (scroller, NULL));
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, 10);
  gboolean handled = FALSE;
  g_signal_emit_by_name (scroller, "scroll-child", GTK_SCROLL_PAGE_FORWARD, FALSE, &handled);
  g_assert_true (handled);
  g_assert_cmpfloat (ss->target, ==, 310);
  g_signal_emit_by_name (scroller, "scroll-child", GTK_SCROLL_END, FALSE, &handled);
  g_assert_cmpfloat (ss->target, ==, 1700);
  spotifygtk_smooth_scroll_cancel (scroller);
  spotifygtk_settings_set_scroll_smoothness (settings, 50);
}

static void
external_and_overflow (void)
{
  g_autoptr(GtkWidget) overlay = g_object_ref_sink (gtk_overlay_new ());
  GtkWidget *widget = spotifygtk_smooth_scroll_new (GTK_ORIENTATION_VERTICAL);
  GtkScrolledWindow *scroller = GTK_SCROLLED_WINDOW (widget);
  gtk_overlay_set_child (GTK_OVERLAY (overlay), widget);
  GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment (scroller);
  gtk_adjustment_configure (adj, 0, 0, 700, 10, 100, 100);
  GtkWidget *bar = gtk_scrollbar_new (GTK_ORIENTATION_VERTICAL, adj);
  gtk_overlay_add_overlay (GTK_OVERLAY (overlay), bar);
  spotifygtk_smooth_scroll_bind_bar (scroller, GTK_SCROLLBAR (bar));
  spotifygtk_smooth_scroll_bind_bar (scroller, GTK_SCROLLBAR (bar));
  g_autoptr(GListModel) controllers = gtk_widget_observe_controllers (bar);
  double step, target = 0;
  scroll_character (&step, NULL);
  guint handled = 0;
  for (guint i = 0; i < g_list_model_get_n_items (controllers); i++) {
    g_autoptr(GtkEventController) controller = g_list_model_get_item (controllers, i);
    if (!GTK_IS_EVENT_CONTROLLER_SCROLL (controller)) continue;
    gboolean used = FALSE;
    g_signal_emit_by_name (controller, "scroll", 0.0, 1.0, &used);
    handled += used;
  }
  g_assert_cmpuint (handled, ==, 1);
  g_assert_true (spotifygtk_smooth_scroll_get_target (scroller, &target));
  g_assert_cmpfloat (target, ==, step);

  g_autoptr(GtkAdjustment) x = g_object_ref_sink (gtk_adjustment_new (0, 0, 400, 1, 10, 100));
  g_autoptr(GtkAdjustment) y = g_object_ref_sink (gtk_adjustment_new (0, 0, 500, 1, 10, 100));
  GtkWidget *pan_bar = gtk_scrollbar_new (GTK_ORIENTATION_HORIZONTAL, x);
  gtk_overlay_add_overlay (GTK_OVERLAY (overlay), pan_bar);
  spotifygtk_smooth_scroll_bind_overflow (overlay, x, y);
  SmoothScroll *ss = g_object_get_data (G_OBJECT (widget), "spotifygtk-smooth-scroll");
  SmoothScroll *pan_y = g_object_get_data (G_OBJECT (overlay), PAN_Y);
  g_autoptr(GtkEventController) ctrl = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  on_scroll (GTK_EVENT_CONTROLLER_SCROLL (ctrl), 0, 1, ss);
  g_assert_cmpuint (pan_y->tick, ==, 0);
  gtk_adjustment_set_value (adj, 600);
  on_scroll (GTK_EVENT_CONTROLLER_SCROLL (ctrl), 0, 1, ss);
  g_assert_cmpuint (ss->tick, ==, 0);
  g_assert_cmpfloat (pan_y->target, ==, step);
  g_assert_cmpfloat (gtk_adjustment_get_value (y), ==, 0);
  g_assert_true (scroll_axis (pan_y, 1.5, FALSE));
  g_assert_cmpfloat (gtk_adjustment_get_value (y), ==, 1.5);
  g_assert_cmpuint (pan_y->tick, ==, 0);
  g_autoptr(GListModel) pan_controllers = gtk_widget_observe_controllers (pan_bar);
  for (guint i = 0; i < g_list_model_get_n_items (pan_controllers); i++) {
    g_autoptr(GtkEventController) controller = g_list_model_get_item (pan_controllers, i);
    if (!GTK_IS_EVENT_CONTROLLER_SCROLL (controller)) continue;
    gboolean used = FALSE;
    g_signal_emit_by_name (controller, "scroll", 0.0, 1.0, &used);
    g_assert_true (used);
  }
  SmoothScroll *pan_x = g_object_get_data (G_OBJECT (overlay), PAN_X);
  g_assert_cmpfloat (pan_x->target, ==, step);
  g_assert_cmpfloat (gtk_adjustment_get_value (x), ==, 0);
  g_assert_cmpfloat (gtk_adjustment_get_value (y), ==, 1.5);
  cancel_motion (pan_x);
}

static void
record_motion (GtkAdjustment *adj, guint *changes)
{
  (*changes)++;
  (void) adj;
}

static void
wheel_down (void)
{
  gint status;
  g_assert_true (g_spawn_command_line_sync (
    "xdotool search --name '^Smooth scroll fixture$' mousemove --window %1 90 65 click 5",
    NULL, NULL, &status, NULL));
  g_assert_cmpint (status, ==, 0);
}

static void
settle (void)
{
  gint64 until = g_get_monotonic_time () + 450000;
  do {
    while (g_main_context_iteration (NULL, FALSE)) {}
    g_usleep (1000);
  } while (g_get_monotonic_time () < until);
}

static void
nested_wheel (void)
{
  if (!g_getenv ("SPOTIFYGTK_TEST_REAL_POINTER")) {
    g_test_skip ("Optional pointer test requires an isolated X11 display and xdotool");
    return;
  }
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_title (GTK_WINDOW (window), "Smooth scroll fixture");
  gtk_window_set_decorated (GTK_WINDOW (window), FALSE);
  gtk_window_set_default_size (GTK_WINDOW (window), 480, 340);
  GtkWidget *page = spotifygtk_smooth_scroll_new (GTK_ORIENTATION_VERTICAL);
  GtkWidget *shelf = spotifygtk_smooth_scroll_new (GTK_ORIENTATION_HORIZONTAL);
  GtkWidget *column = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *wide = gtk_label_new ("Shelf");
  GtkWidget *tall = gtk_label_new ("Page");
  gtk_widget_set_size_request (wide, 1500, 130);
  gtk_widget_set_size_request (shelf, -1, 150);
  gtk_widget_set_size_request (tall, -1, 1600);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (shelf), GTK_POLICY_EXTERNAL, GTK_POLICY_NEVER);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (page), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (shelf), wide);
  gtk_box_append (GTK_BOX (column), shelf);
  gtk_box_append (GTK_BOX (column), tall);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (page), column);
  gtk_window_set_child (GTK_WINDOW (window), page);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkAdjustment *x = gtk_scrolled_window_get_hadjustment (GTK_SCROLLED_WINDOW (shelf));
  GtkAdjustment *y = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (page));
  guint changes_x = 0, changes_y = 0;
  g_signal_connect (x, "value-changed", G_CALLBACK (record_motion), &changes_x);
  g_signal_connect (y, "value-changed", G_CALLBACK (record_motion), &changes_y);
  double step;
  scroll_character (&step, NULL);
  wheel_down ();
  settle ();
  g_assert_cmpuint (changes_x, >, 1);
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (x), step, 0.5);
  g_assert_cmpuint (changes_y, ==, 0);
  gtk_adjustment_set_value (x, gtk_adjustment_get_upper (x));
  changes_x = 0;
  wheel_down ();
  settle ();
  g_assert_cmpuint (changes_x, ==, 0);
  g_assert_cmpuint (changes_y, >, 1);
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (y), step, 0.5);
  g_assert_false (spotifygtk_smooth_scroll_get_target (GTK_SCROLLED_WINDOW (page), NULL));
  spotifygtk_smooth_scroll_to (GTK_SCROLLED_WINDOW (page), 800);
  gtk_widget_set_visible (page, FALSE);
  g_assert_false (spotifygtk_smooth_scroll_get_target (GTK_SCROLLED_WINDOW (page), NULL));
  gtk_window_destroy (GTK_WINDOW (window));
}

int
main (int argc, char **argv)
{
  g_autofree gchar *config = g_dir_make_tmp ("spotifygtk-scroll-XXXXXX", NULL);
  g_assert_nonnull (config);
  g_setenv ("XDG_CONFIG_HOME", config, TRUE);
  g_test_init (&argc, &argv, NULL);
  if (!gtk_init_check ())
    return 77;
  g_test_add_func ("/smooth-scroll/virtual-list-pixel-coordinates", pixel_coordinates);
  g_test_add_func ("/smooth-scroll/repeated-attach", repeated_attach);
  g_test_add_func ("/smooth-scroll/variable-row-anchors", variable_row_anchors);
  g_test_add_func ("/smooth-scroll/wheel-and-keyboard", wheel_targets);
  g_test_add_func ("/smooth-scroll/external-and-overflow", external_and_overflow);
  g_test_add_func ("/smooth-scroll/nested-wheel", nested_wheel);
  int status = g_test_run ();
  g_autofree gchar *directory = g_build_filename (config, "spotify-native", NULL);
  g_autofree gchar *file = g_build_filename (directory, "settings.ini", NULL);
  g_remove (file);
  g_rmdir (directory);
  g_rmdir (config);
  return status;
}
