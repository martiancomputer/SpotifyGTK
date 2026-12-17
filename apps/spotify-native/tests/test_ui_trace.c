/* Real GTK signals and delivered X11 input, plus bounded writer coverage. */
#define TRACE_FILE_LIMIT (32u * 1024u)
#include "../src/ui/ui_trace.c"
#ifdef GDK_WINDOWING_X11
#include <gdk/x11/gdkx.h>
#endif

static void
pump (void)
{
  gint64 until = g_get_monotonic_time () + 100000;
  do {
    while (g_main_context_iteration (NULL, FALSE));
    g_usleep (1000);
  } while (g_get_monotonic_time () < until);
}

static void
remove_fixture (const gchar *dir)
{
  g_autoptr(GDir) directory = g_dir_open (dir, 0, NULL);
  const gchar *name;
  while ((name = g_dir_read_name (directory))) {
    g_autofree gchar *file = g_build_filename (dir, name, NULL);
    g_remove (file);
  }
  g_rmdir (dir);
}

static void
count_click (GtkButton *button, gpointer data)
{
  (*(guint *)data)++;
  (void)button;
}

static void
count_action (GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (*(guint *)data)++;
  (void)action; (void)parameter;
}

static gboolean
send_input (GtkWidget *window, GtkWidget *button, GtkWidget *entry)
{
#ifdef GDK_WINDOWING_X11
  g_autofree gchar *tool = g_find_program_in_path ("xdotool");
  if (!tool || !GDK_IS_X11_DISPLAY (gtk_widget_get_display (window))) return FALSE;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (window));
  g_autofree gchar *id = g_strdup_printf ("%lu", gdk_x11_surface_get_xid (surface));
  G_GNUC_END_IGNORE_DEPRECATIONS
  graphene_point_t origin = GRAPHENE_POINT_INIT (10, 10), point;
  g_assert_true (gtk_widget_compute_point (button, window, &origin, &point));
  g_autofree gchar *x = g_strdup_printf ("%d", (int)point.x);
  g_autofree gchar *y = g_strdup_printf ("%d", (int)point.y);
  gchar *motion[] = { tool, "mousemove", "--window", id, x, y, NULL };
  gint status;
  g_assert_true (g_spawn_sync (NULL, motion, NULL, 0, NULL, NULL, NULL, NULL, &status, NULL));
  g_assert_cmpint (status, ==, 0);
  pump ();
  gchar *click[] = { tool, "click", "1", NULL };
  g_assert_true (g_spawn_sync (NULL, click, NULL, 0, NULL, NULL, NULL, NULL, &status, NULL));
  g_assert_cmpint (status, ==, 0);
  pump ();
  if (!entry) return TRUE;
  gtk_widget_grab_focus (entry);
  pump ();
  gchar *key[] = { tool, "key", "--window", id, "a", "Return", NULL };
  g_assert_true (g_spawn_sync (NULL, key, NULL, 0, NULL, NULL, NULL, NULL, &status, NULL));
  g_assert_cmpint (status, ==, 0);
  pump ();
  return TRUE;
#else
  return FALSE;
#endif
}

static void
input_and_semantics (void)
{
  g_autofree gchar *dir = g_dir_make_tmp ("spotifygtk-ui-trace-XXXXXX", NULL);
  g_autofree gchar *main_log = g_build_filename (dir, "main.log", NULL);
  g_autofree gchar *trace = g_build_filename (dir, "spotify-native-ui.log", NULL);
  spotifygtk_ui_trace_init (main_log);
  GtkWidget *window = gtk_window_new ();
  g_object_ref_sink (window);
  gtk_window_set_default_size (GTK_WINDOW (window), 400, 300);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  gtk_window_set_child (GTK_WINDOW (window), box);
  GtkWidget *button = gtk_button_new_with_label ("Fixture Play");
  guint clicks = 0;
  g_signal_connect (button, "clicked", G_CALLBACK (count_click), &clicks);
  gtk_box_append (GTK_BOX (box), button);
  GtkWidget *entry = gtk_entry_new ();
  gtk_editable_set_text (GTK_EDITABLE (entry), "private-fixture-entry-content");
  gtk_box_append (GTK_BOX (box), entry);
  GtkWidget *password = gtk_password_entry_new ();
  gtk_editable_set_text (GTK_EDITABLE (password), "private-fixture-password-content");
  gtk_box_append (GTK_BOX (box), password);
  GtkWidget *secret = gtk_button_new_with_label ("Copy fixture secret");
  gtk_box_append (GTK_BOX (box), secret);
  GtkWidget *toggle = gtk_toggle_button_new_with_label ("Fixture shuffle");
  gtk_box_append (GTK_BOX (box), toggle);
  const gchar *options[] = { "First", "Second", NULL };
  GtkWidget *dropdown = gtk_drop_down_new_from_strings (options);
  gtk_box_append (GTK_BOX (box), dropdown);
  gtk_window_present (GTK_WINDOW (window));
  pump ();
  g_assert_nonnull (g_object_get_data (G_OBJECT (window), "ui-trace-capture"));
  g_signal_emit_by_name (button, "clicked");
  g_signal_emit_by_name (secret, "clicked");
  g_autoptr(GSimpleAction) action = g_simple_action_new ("fixture-play", NULL);
  guint actions = 0;
  g_signal_connect (action, "activate", G_CALLBACK (count_action), &actions);
  g_action_activate (G_ACTION (action), NULL);
  g_assert_cmpuint (actions, ==, 1);
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (toggle), TRUE);
  gtk_drop_down_set_selected (GTK_DROP_DOWN (dropdown), 1);
  gboolean input = send_input (window, button, entry);
  g_assert_cmpuint (clicks, ==, input ? 2 : 1);

  GtkWidget *popover = gtk_popover_new ();
  gtk_widget_set_parent (popover, button);
  GtkWidget *nested = gtk_button_new_with_label ("Nested action");
  guint nested_clicks = 0;
  g_signal_connect (nested, "clicked", G_CALLBACK (count_click), &nested_clicks);
  gtk_popover_set_child (GTK_POPOVER (popover), nested);
  gtk_popover_popup (GTK_POPOVER (popover));
  pump ();
  g_assert_nonnull (g_object_get_data (G_OBJECT (popover), "ui-trace-capture"));
  if (send_input (popover, nested, NULL)) g_assert_cmpuint (nested_clicks, ==, 1);
  gtk_popover_popdown (GTK_POPOVER (popover));
  gtk_widget_unparent (popover);
  AdwDialog *dialog = adw_dialog_new ();
  GtkWidget *dialog_button = gtk_button_new_with_label ("Dialog action");
  guint dialog_clicks = 0;
  g_signal_connect (dialog_button, "clicked", G_CALLBACK (count_click), &dialog_clicks);
  adw_dialog_set_child (dialog, dialog_button);
  adw_dialog_present (dialog, window);
  pump ();
  g_assert_nonnull (g_object_get_data (G_OBJECT (dialog), "ui-trace-capture"));
  if (send_input (GTK_WIDGET (gtk_widget_get_native (GTK_WIDGET (dialog))), dialog_button, NULL))
    g_assert_cmpuint (dialog_clicks, ==, 1);
  adw_dialog_force_close (dialog);
  pump ();
  spotifygtk_ui_trace_shutdown ();
  gtk_window_destroy (GTK_WINDOW (window));
  g_object_unref (window);
  pump ();

  g_autofree gchar *contents = NULL;
  g_assert_true (g_file_get_contents (trace, &contents, NULL, NULL));
  g_assert_nonnull (strstr (contents, "kind=clicked target=GtkButton#"));
  g_assert_nonnull (strstr (contents, "label=\"Fixture Play\""));
  g_assert_nonnull (strstr (contents, "kind=toggled"));
  g_assert_nonnull (strstr (contents, "name=\"fixture-play\" parameters=omitted"));
  g_assert_nonnull (strstr (contents, "selected=1"));
  g_assert_nonnull (strstr (contents, "label=\"<redacted>\""));
  g_assert_null (strstr (contents, "private-fixture-entry-content"));
  g_assert_null (strstr (contents, "private-fixture-password-content"));
  g_assert_null (strstr (contents, "Copy fixture secret"));
  g_assert_true (g_regex_match_simple ("[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:]{8}\\.[0-9]{6}[+-][0-9]{4} mono_us=[0-9]+ seq=", contents, 0, 0));
  if (input) {
    g_assert_nonnull (strstr (contents, "kind=motion"));
    g_assert_nonnull (strstr (contents, "kind=button-press"));
    g_assert_nonnull (strstr (contents, "kind=button-release"));
    g_assert_nonnull (strstr (contents, "key=<text-redacted>"));
    g_assert_false (g_regex_match_simple ("key=a(?:\\s|$)", contents, 0, 0));
  } else g_test_message ("X11/xdotool unavailable: delivered input assertions omitted");
#ifndef G_OS_WIN32
  GStatBuf file_stat;
  g_assert_cmpint (g_stat (trace, &file_stat), ==, 0);
  g_assert_cmpint (file_stat.st_mode & 0777, ==, 0600);
#endif
  remove_fixture (dir);
}

static void
queue_bound (void)
{
  records = g_async_queue_new ();
  g_atomic_int_set (&active, TRUE);
  for (guint i = 0; i < TRACE_QUEUE_LIMIT + 23; i++) record ("fixture", NULL, "");
  g_assert_cmpint (g_async_queue_length (records), ==, TRACE_QUEUE_LIMIT);
  g_assert_cmpint (g_atomic_int_get (&dropped), ==, 23);
  g_atomic_int_set (&active, FALSE);
  g_atomic_int_set (&dropped, 0);
  gpointer item;
  while ((item = g_async_queue_try_pop (records))) g_free (item);
  g_async_queue_unref (records); records = NULL;
}

static void
rotation (void)
{
  g_autofree gchar *dir = g_dir_make_tmp ("spotifygtk-ui-rotation-XXXXXX", NULL);
  path = g_build_filename (dir, "trace.log", NULL);
  FILE *stream = open_trace (FALSE);
  g_assert_nonnull (stream);
  records = g_async_queue_new ();
  for (guint i = 0; i < 120; i++) {
    gchar *line = g_strnfill (1024, 'x');
    line[1023] = '\n';
    g_async_queue_push (records, line);
  }
  g_async_queue_push (records, g_strdup ("final-record\n"));
  g_atomic_int_set (&dropped, 7);
  g_async_queue_push (records, GINT_TO_POINTER (1));
  write_records (stream);
  const gchar *suffixes[] = { "", ".prev", ".older" };
  for (guint i = 0; i < G_N_ELEMENTS (suffixes); i++) {
    g_autofree gchar *file = g_strconcat (path, suffixes[i], NULL);
    GStatBuf file_stat;
    g_assert_cmpint (g_stat (file, &file_stat), ==, 0);
    g_assert_cmpint (file_stat.st_size, <=, TRACE_FILE_LIMIT);
  }
  g_autofree gchar *contents = NULL;
  g_assert_true (g_file_get_contents (path, &contents, NULL, NULL));
  g_assert_nonnull (strstr (contents, "final-record"));
  g_async_queue_unref (records); records = NULL;
  g_clear_pointer (&path, g_free);
  remove_fixture (dir);
}

/* This installed GTK runtime warns under Xvfb's synthetic frame timing.
 * Structured GTK logs bypass g_test_log_set_fatal_handler(). Filter this one
 * known warning; every other warning/critical still fails the regression. */
static GLogWriterOutput
test_writer (GLogLevelFlags level, const GLogField *fields, gsize n, gpointer data)
{
  const gchar *domain = NULL, *message = NULL;
  for (gsize i = 0; i < n; i++) {
    if (fields[i].length != -1) continue;
    if (g_str_equal (fields[i].key, "GLIB_DOMAIN")) domain = fields[i].value;
    if (g_str_equal (fields[i].key, "MESSAGE")) message = fields[i].value;
  }
  if ((level & G_LOG_LEVEL_WARNING) && g_strcmp0 (domain, "Gdk") == 0 &&
      g_strcmp0 (message, "gdk_frame_timings_submitted() called on submitted frame.") == 0)
    return G_LOG_WRITER_HANDLED;
  GLogWriterOutput result = g_log_writer_default (level, fields, n, data);
  g_assert_cmpint (level & (G_LOG_LEVEL_WARNING | G_LOG_LEVEL_CRITICAL), ==, 0);
  return result;
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_log_set_always_fatal (G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL);
  g_log_set_writer_func (test_writer, NULL, NULL);
  if (!gtk_init_check ()) return 77;
  adw_init ();
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", FALSE, NULL);
  g_test_add_func ("/ui-trace/input-and-semantics", input_and_semantics);
  g_test_add_func ("/ui-trace/queue-bound", queue_bound);
  g_test_add_func ("/ui-trace/rotation", rotation);
  return g_test_run ();
}
