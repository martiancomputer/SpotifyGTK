#include "../src/ui/playlist_create_dialog.c"
#include "../src/ui/dialog_host.c"
#include <glib/gstdio.h>

typedef struct {
  guint count;
  gboolean spotify;
  gchar *name;
} Creation;

static void
requested (SpotifyGtkPlaylistCreateDialog *dialog, gboolean spotify,
           const gchar *name, Creation *creation)
{
  (void) dialog;
  creation->count++;
  creation->spotify = spotify;
  g_free (creation->name);
  creation->name = g_strdup (name);
}

static void
test_steps_and_retry (void)
{
  g_autoptr(SpotifyGtkPlaylistCreateDialog) dialog = g_object_ref_sink (
    spotifygtk_playlist_create_dialog_new (TRUE));
  Creation creation = {0};
  g_signal_connect (dialog, "create-requested", G_CALLBACK (requested), &creation);
  g_assert_true (gtk_check_button_get_active (dialog->spotify));
  go_next (dialog->next, dialog);
  g_assert_true (dialog->naming);
  g_assert_false (gtk_widget_get_sensitive (GTK_WIDGET (dialog->next)));
  gtk_editable_set_text (GTK_EDITABLE (dialog->name), "   ");
  go_next (dialog->next, dialog);
  g_assert_cmpuint (creation.count, ==, 0);
  gtk_editable_set_text (GTK_EDITABLE (dialog->name), "  New playlist  ");
  go_back (dialog->back, dialog);
  g_assert_false (dialog->naming);
  go_next (dialog->next, dialog);
  g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (dialog->name)), ==, "  New playlist  ");
  go_next (dialog->next, dialog);
  g_assert_cmpuint (dialog->step, ==, 2);
  g_assert_cmpuint (creation.count, ==, 0);
  go_next (dialog->next, dialog);
  go_next (dialog->next, dialog);
  g_assert_cmpuint (creation.count, ==, 1);
  g_assert_true (creation.spotify);
  g_assert_null (spotifygtk_playlist_create_dialog_dup_artwork (dialog));
  g_assert_cmpstr (creation.name, ==, "New playlist");
  g_assert_true (dialog->busy);
  go_back (dialog->back, dialog);
  g_assert_cmpuint (dialog->step, ==, 2);
  spotifygtk_playlist_create_dialog_complete (dialog, "Try again");
  g_assert_false (dialog->busy);
  g_assert_true (gtk_widget_get_visible (GTK_WIDGET (dialog->error)));
  g_assert_true (gtk_widget_get_sensitive (GTK_WIDGET (dialog->next)));
  go_next (dialog->next, dialog);
  g_assert_cmpuint (creation.count, ==, 2);
  g_free (creation.name);
}

static void
test_signed_out_and_byte_limit (void)
{
  g_autoptr(SpotifyGtkPlaylistCreateDialog) dialog = g_object_ref_sink (
    spotifygtk_playlist_create_dialog_new (FALSE));
  g_assert_false (gtk_widget_get_sensitive (GTK_WIDGET (dialog->spotify)));
  g_assert_false (gtk_check_button_get_active (dialog->spotify));
  Creation creation = {0};
  g_signal_connect (dialog, "create-requested", G_CALLBACK (requested), &creation);
  go_next (dialog->next, dialog);
  GString *name = g_string_new (NULL);
  for (int i = 0; i < 100; i++) g_string_append (name, "曲");
  gtk_editable_set_text (GTK_EDITABLE (dialog->name), name->str);
  g_string_free (name, TRUE);
  g_assert_false (gtk_widget_get_sensitive (GTK_WIDGET (dialog->next)));
  go_next (dialog->next, dialog);
  g_assert_cmpuint (creation.count, ==, 0);
  gtk_editable_set_text (GTK_EDITABLE (dialog->name), "Device playlist");
  go_next (dialog->next, dialog);
  go_next (dialog->next, dialog);
  g_assert_cmpuint (creation.count, ==, 1);
  g_assert_false (creation.spotify);
  g_free (creation.name);
  /* A late completion cannot reopen a dismissed dialog. */
  dialog_closed (ADW_DIALOG (dialog), NULL);
  gtk_widget_set_visible (GTK_WIDGET (dialog->error), FALSE);
  spotifygtk_playlist_create_dialog_complete (dialog, "Late failure");
  g_assert_false (gtk_widget_get_visible (GTK_WIDGET (dialog->error)));
}

static void
settle (void)
{
  gint64 deadline = g_get_monotonic_time () + 250000;
  while (g_get_monotonic_time () < deadline) {
    g_main_context_iteration (NULL, FALSE);
    g_usleep (1000);
  }
}

static void
test_present_keyboard_and_close (void)
{
  GtkWidget *parent = g_object_new (ADW_TYPE_APPLICATION_WINDOW, NULL);
  spotifygtk_dialog_host_bind (ADW_APPLICATION_WINDOW (parent));
  gtk_window_set_default_size (GTK_WINDOW (parent), 800, 600);
  gtk_window_present (GTK_WINDOW (parent));
  g_autoptr(SpotifyGtkPlaylistCreateDialog) dialog = g_object_ref_sink (
    spotifygtk_playlist_create_dialog_new (TRUE));
  Creation creation = {0};
  g_signal_connect (dialog, "create-requested", G_CALLBACK (requested), &creation);
  adw_dialog_present (ADW_DIALOG (dialog), parent);
  settle ();
  g_assert_true (gtk_widget_get_mapped (GTK_WIDGET (dialog)));
  g_assert_true (gtk_widget_get_root (GTK_WIDGET (dialog)) == GTK_ROOT (parent));
  go_next (dialog->next, dialog);
  settle ();
  g_assert_false (dialog->closed);
  GtkWidget *focus = adw_dialog_get_focus (ADW_DIALOG (dialog));
  g_assert_nonnull (focus);
  g_assert_true (focus == GTK_WIDGET (dialog->name) ||
    gtk_widget_is_ancestor (focus, GTK_WIDGET (dialog->name)));
  gtk_editable_set_text (GTK_EDITABLE (dialog->name), "Keyboard playlist");
  g_signal_emit_by_name (dialog->name, "activate");
  settle ();
  g_assert_cmpuint (dialog->step, ==, 2);
  go_next (dialog->next, dialog);
  g_assert_cmpuint (creation.count, ==, 1);
  g_assert_false (dialog->closed);
  spotifygtk_playlist_create_dialog_complete (dialog, NULL);
  settle ();
  g_assert_true (dialog->closed);
  gtk_window_destroy (GTK_WINDOW (parent));
  g_free (creation.name);
}

static void
save_artwork_preview (GtkWidget *window, const gchar *name)
{
  const gchar *dir = g_getenv ("SPOTIFYGTK_TEST_PREVIEWS");
  if (!dir) return;
  g_autoptr(GdkPaintable) paintable = gtk_widget_paintable_new (window);
  GtkSnapshot *snapshot = gtk_snapshot_new ();
  gdk_paintable_snapshot (paintable, GDK_SNAPSHOT (snapshot), gtk_widget_get_width (window), gtk_widget_get_height (window));
  g_autoptr(GskRenderNode) node = gtk_snapshot_free_to_node (snapshot);
  g_assert_nonnull (node);
  g_autoptr(GdkTexture) texture = gsk_renderer_render_texture (gtk_native_get_renderer (GTK_NATIVE (window)), node, NULL);
  g_autofree gchar *path = g_build_filename (dir, name, NULL);
  g_assert_true (gdk_texture_save_to_png (texture, path));
}

static void
test_crop_encoding (void)
{
  g_autoptr(SpotifyGtkPlaylistCreateDialog) dialog = g_object_ref_sink (
    spotifygtk_playlist_create_dialog_new (FALSE));
  Creation creation = {0};
  g_signal_connect (dialog, "create-requested", G_CALLBACK (requested), &creation);
  go_next (dialog->next, dialog);
  gtk_editable_set_text (GTK_EDITABLE (dialog->name), "Cropped fixture");
  go_next (dialog->next, dialog);
  g_assert_cmpuint (dialog->step, ==, 2);
  GtkWidget *parent = adw_application_window_new (NULL);
  spotifygtk_dialog_host_bind (ADW_APPLICATION_WINDOW (parent));
  gtk_window_set_default_size (GTK_WINDOW (parent), 860, 800);
  gtk_window_present (GTK_WINDOW (parent));
  spotifygtk_dialog_prepare (ADW_DIALOG (dialog));
  adw_dialog_present (ADW_DIALOG (dialog), parent);
  settle ();
  g_assert_true (gtk_widget_get_mapped (dialog->hint));
  g_assert_true (gtk_widget_get_mapped (GTK_WIDGET (dialog->next)));
  g_assert_true (gtk_widget_get_sensitive (GTK_WIDGET (dialog->next)));
  g_assert_true (adw_dialog_get_default_widget (ADW_DIALOG (dialog)) == GTK_WIDGET (dialog->next));
  /* The standalone Adwaita theme has different horizontal and vertical
   * button padding. Measure the clickable square including its padding. */
  graphene_rect_t tile;
  g_assert_true (gtk_widget_compute_bounds (dialog->choose, parent, &tile));
  g_assert_cmpfloat_with_epsilon (tile.size.width, tile.size.height, 1);
  /* A non-square, two-colour input detects both crop position and stretching. */
  g_autoptr(GdkPixbuf) image = gdk_pixbuf_new (GDK_COLORSPACE_RGB, FALSE, 8, 400, 200);
  gdk_pixbuf_fill (image, 0xff0000ff);
  g_autoptr(GdkPixbuf) right = gdk_pixbuf_new_subpixbuf (image, 200, 0, 200, 200);
  gdk_pixbuf_fill (right, 0x0000ffff);
  g_autofree gchar *dir = g_dir_make_tmp ("spotifygtk-crop-test-XXXXXX", NULL);
  g_autofree gchar *path = g_build_filename (dir, "input.png", NULL);
  g_assert_true (gdk_pixbuf_save (image, path, "png", NULL, NULL));
  GTask *task = g_task_new (NULL, dialog->image_cancel, image_loaded, g_object_ref (dialog));
  g_task_set_task_data (task, g_file_new_for_path (path), g_object_unref);
  dialog->busy = TRUE;
  g_task_run_in_thread (task, load_image_worker); g_object_unref (task);
  gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
  while (dialog->busy && g_get_monotonic_time () < deadline) { g_main_context_iteration (NULL, FALSE); g_usleep (1000); }
  g_assert_nonnull (dialog->image); g_assert_nonnull (dialog->image_surface);
  settle ();
  g_assert_cmpuint (dialog->step, ==, 2);
  g_assert_false (gtk_widget_get_visible (dialog->hint));
  g_assert_true (gtk_widget_get_mapped (dialog->preview));
  g_assert_true (adw_dialog_get_default_widget (ADW_DIALOG (dialog)) == GTK_WIDGET (dialog->next));
  g_assert_true (gtk_widget_get_sensitive (GTK_WIDGET (dialog->next)));
  g_assert_cmpuint (creation.count, ==, 0);
  save_artwork_preview (parent, "playlist-image-preview.png");
  g_signal_emit_by_name (dialog->next, "clicked");
  g_assert_cmpuint (dialog->step, ==, 3);
  g_assert_true (gtk_widget_has_css_class (GTK_WIDGET (dialog), "cropping"));
  g_assert_null (gtk_widget_get_next_sibling (GTK_WIDGET (dialog->zoom)));
  go_back (dialog->back, dialog);
  g_assert_cmpuint (dialog->step, ==, 2);
  g_assert_false (gtk_widget_has_css_class (GTK_WIDGET (dialog), "cropping"));
  g_assert_true (gtk_widget_get_visible (GTK_WIDGET (dialog->next)));
  g_assert_false (gtk_widget_get_visible (dialog->hint));
  g_signal_emit_by_name (dialog->next, "clicked");
  g_assert_cmpuint (dialog->step, ==, 3);
  gtk_range_set_value (GTK_RANGE (dialog->zoom), 2);
  if (g_getenv ("SPOTIFYGTK_TEST_REAL_POINTER")) {
    gtk_window_set_title (GTK_WINDOW (parent), "SpotifyGTK crop pointer fixture");
    settle ();
    graphene_rect_t rect;
    g_assert_true (gtk_widget_compute_bounds (dialog->crop, parent, &rect));
    int x = rect.origin.x + rect.size.width * 0.8;
    int y = rect.origin.y + rect.size.height / 2;
    int end_x = rect.origin.x + rect.size.width * 0.15;
    g_autofree gchar *drag = g_strdup_printf (
      "xdotool search --name '^SpotifyGTK crop pointer fixture$' mousemove --window %%1 %d %d "
      "mousedown 1 sleep 0.1 mousemove --window %%1 %d %d sleep 0.1 mouseup 1",
      x, y, end_x, y);
    gint status;
    g_assert_true (g_spawn_command_line_sync (drag, NULL, NULL, &status, NULL));
    g_assert_cmpint (status, ==, 0);
    settle ();
    g_assert_cmpfloat (dialog->crop_x, >, 250);
    g_autofree gchar *click = g_strdup_printf (
      "xdotool search --name '^SpotifyGTK crop pointer fixture$' mousemove --window %%1 %d %d "
      "click --repeat 2 --delay 75 1", end_x, y);
    g_assert_true (g_spawn_command_line_sync (click, NULL, NULL, &status, NULL));
    g_assert_cmpint (status, ==, 0);
    settle ();
    g_assert_false (gtk_window_is_maximized (GTK_WINDOW (parent)));
    g_assert_false (gtk_window_is_fullscreen (GTK_WINDOW (parent)));
    g_assert_true (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (parent)) == ADW_DIALOG (dialog));
  } else {
    dialog->crop_x = 300;
    dialog->crop_y = 100;
    gtk_widget_queue_draw (dialog->crop);
  }
  settle (); save_artwork_preview (parent, "playlist-image-crop.png");
  go_next (dialog->next, dialog);
  deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
  while (!creation.count && g_get_monotonic_time () < deadline) { g_main_context_iteration (NULL, FALSE); g_usleep (1000); }
  g_assert_cmpuint (creation.count, ==, 1);
  g_autoptr(GBytes) bytes = spotifygtk_playlist_create_dialog_dup_artwork (dialog);
  g_assert_nonnull (bytes); g_assert_cmpuint (g_bytes_get_size (bytes), <=, ART_OUTPUT_LIMIT);
  g_autoptr(GInputStream) input = g_memory_input_stream_new_from_bytes (bytes);
  g_autoptr(GdkPixbuf) output = gdk_pixbuf_new_from_stream (input, NULL, NULL);
  g_assert_nonnull (output);
  g_assert_cmpint (gdk_pixbuf_get_width (output), ==, 640);
  g_assert_cmpint (gdk_pixbuf_get_height (output), ==, 640);
  g_assert_false (gdk_pixbuf_get_has_alpha (output));
  const guint8 *pixel = gdk_pixbuf_read_pixels (output) + 320 * gdk_pixbuf_get_rowstride (output) + 320 * 3;
  g_assert_cmpint (pixel[0], <, 20); g_assert_cmpint (pixel[2], >, 230);
  /* Guides belong to the editor only, never to encoded artwork. */
  pixel = gdk_pixbuf_read_pixels (output) + 200 * gdk_pixbuf_get_rowstride (output) + 213 * 3;
  g_assert_cmpint (pixel[0], <, 20);
  g_unlink (path); g_rmdir (dir); g_free (creation.name);
  gtk_window_destroy (GTK_WINDOW (parent));
}

static void
background_clicked (GtkButton *button, guint *count)
{
  (void) button;
  (*count)++;
}

static void
test_embedded_dismissal (void)
{
  GtkWidget *parent = g_object_new (ADW_TYPE_APPLICATION_WINDOW, NULL);
  spotifygtk_dialog_host_bind (ADW_APPLICATION_WINDOW (parent));
  GtkWidget *background = gtk_button_new_with_label ("Background action");
  guint background_actions = 0;
  g_signal_connect (background, "clicked", G_CALLBACK (background_clicked), &background_actions);
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (parent), background);
  gtk_window_set_default_size (GTK_WINDOW (parent), 800, 600);
  gtk_window_present (GTK_WINDOW (parent));
  for (guint escape = 0; escape < 2; escape++) {
    g_autoptr(SpotifyGtkPlaylistCreateDialog) dialog = g_object_ref_sink (
      spotifygtk_playlist_create_dialog_new (TRUE));
    spotifygtk_dialog_prepare (ADW_DIALOG (dialog));
    Creation creation = {0};
    g_signal_connect (dialog, "create-requested", G_CALLBACK (requested), &creation);
    adw_dialog_present (ADW_DIALOG (dialog), parent);
    settle ();
    go_next (dialog->next, dialog);
    gtk_editable_set_text (GTK_EDITABLE (dialog->name), "Unconfirmed playlist");
    settle ();
    g_assert_true (gtk_widget_get_root (GTK_WIDGET (dialog)) == GTK_ROOT (parent));
    g_assert_cmpint (adw_dialog_get_presentation_mode (ADW_DIALOG (dialog)), ==, ADW_DIALOG_FLOATING);
    g_assert_true (adw_dialog_get_can_close (ADW_DIALOG (dialog)));
    graphene_rect_t bounds;
    g_assert_true (gtk_widget_compute_bounds (adw_dialog_get_child (ADW_DIALOG (dialog)), parent, &bounds));
    g_assert_cmpfloat (bounds.size.width, <, gtk_widget_get_width (parent));
    g_autoptr(GListModel) controllers = gtk_widget_observe_controllers (parent);
    gboolean handled = FALSE;
    for (guint i = 0; i < g_list_model_get_n_items (controllers); i++) {
      g_autoptr(GObject) controller = g_list_model_get_item (controllers, i);
      if (gtk_event_controller_get_propagation_phase (GTK_EVENT_CONTROLLER (controller)) != GTK_PHASE_CAPTURE)
        continue;
      if (!escape && GTK_IS_GESTURE_CLICK (controller)) {
        /* A click inside must not dismiss; the same controller catches the
         * dimmed area outside before it can reach background controls. */
        g_signal_emit_by_name (controller, "pressed", 1,
          bounds.origin.x + bounds.size.width / 2,
          bounds.origin.y + bounds.size.height / 2);
        g_assert_false (dialog->closed);
        g_signal_emit_by_name (controller, "pressed", 1, 50.0, 50.0);
        handled = TRUE;
        break;
      }
      if (escape && GTK_IS_EVENT_CONTROLLER_KEY (controller)) {
        g_signal_emit_by_name (controller, "key-pressed", GDK_KEY_Escape,
                               0, (GdkModifierType) 0, &handled);
        if (handled) break;
      }
    }
    settle ();
    g_assert_true (handled);
    g_assert_true (dialog->closed);
    g_assert_cmpuint (creation.count, ==, 0);
    g_assert_cmpuint (background_actions, ==, 0);
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (parent)));
    g_free (creation.name);
  }
  gtk_window_destroy (GTK_WINDOW (parent));
}

typedef struct { guint count; gchar *response; } Cancellation;

static void
alert_chosen (GObject *source, GAsyncResult *result, gpointer data)
{
  Cancellation *cancel = data;
  cancel->count++;
  cancel->response = g_strdup (adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result));
}

static void
test_alert_cancel_response (void)
{
  GtkWidget *parent = g_object_new (ADW_TYPE_APPLICATION_WINDOW, NULL);
  spotifygtk_dialog_host_bind (ADW_APPLICATION_WINDOW (parent));
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (parent), gtk_label_new ("Main window"));
  gtk_window_set_default_size (GTK_WINDOW (parent), 800, 600);
  gtk_window_present (GTK_WINDOW (parent));
  for (guint escape = 0; escape < 2; escape++) {
    Cancellation cancel = {0};
    g_autoptr(AdwAlertDialog) alert = g_object_ref_sink (ADW_ALERT_DIALOG (
      adw_alert_dialog_new ("Confirm action", "Dismissal must cancel, not confirm.")));
    spotifygtk_dialog_prepare (ADW_DIALOG (alert));
    adw_alert_dialog_add_responses (alert, "cancel", "Cancel", "confirm", "Confirm", NULL);
    adw_alert_dialog_set_default_response (alert, "confirm");
    adw_alert_dialog_set_close_response (alert, "cancel");
    adw_alert_dialog_choose (alert, parent, NULL, alert_chosen, &cancel);
    settle ();
    g_assert_true (gtk_widget_get_root (GTK_WIDGET (alert)) == GTK_ROOT (parent));
    g_autoptr(GListModel) controllers = gtk_widget_observe_controllers (parent);
    gboolean handled = FALSE;
    for (guint i = 0; i < g_list_model_get_n_items (controllers); i++) {
      g_autoptr(GObject) controller = g_list_model_get_item (controllers, i);
      if (gtk_event_controller_get_propagation_phase (GTK_EVENT_CONTROLLER (controller)) != GTK_PHASE_CAPTURE)
        continue;
      if (!escape && GTK_IS_GESTURE_CLICK (controller)) {
        g_signal_emit_by_name (controller, "pressed", 1, 50.0, 50.0);
        handled = TRUE;
        break;
      }
      if (escape && GTK_IS_EVENT_CONTROLLER_KEY (controller)) {
        g_signal_emit_by_name (controller, "key-pressed", GDK_KEY_Escape,
          0, (GdkModifierType) 0, &handled);
        if (handled) break;
      }
    }
    settle ();
    g_assert_true (handled);
    g_assert_cmpuint (cancel.count, ==, 1);
    g_assert_cmpstr (cancel.response, ==, "cancel");
    g_free (cancel.response);
  }
  gtk_window_destroy (GTK_WINDOW (parent));
}

static void
test_real_backdrop_events (void)
{
  /* Opt-in integration test under Xvfb: unlike emitting GestureClick signals,
   * this exercises GtkWindowHandle's actual competing drag gesture. */
  if (!g_getenv ("SPOTIFYGTK_TEST_REAL_POINTER")) {
    g_test_skip ("Run under Xvfb with SPOTIFYGTK_TEST_REAL_POINTER=1 and xdotool");
    return;
  }
  GtkWidget *window = adw_application_window_new (NULL);
  spotifygtk_dialog_host_bind (ADW_APPLICATION_WINDOW (window));
  gtk_window_set_title (GTK_WINDOW (window), "SpotifyGTK backdrop integration fixture");
  gtk_window_set_default_size (GTK_WINDOW (window), 800, 600);
  GtkWidget *background = gtk_button_new_with_label ("Background action");
  guint actions = 0;
  g_signal_connect (background, "clicked", G_CALLBACK (background_clicked), &actions);
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (window), background);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  gchar *search[] = { "xdotool", "search", "--name", "^SpotifyGTK backdrop integration fixture$", NULL };
  g_autofree gchar *ids = NULL;
  gint status;
  g_assert_true (g_spawn_sync (NULL, search, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
                              &ids, NULL, &status, NULL));
  g_assert_cmpint (status, ==, 0);
  g_strstrip (ids);
  for (guint custom = 0; custom < 2; custom++) {
    Cancellation cancel = {0};
    g_autoptr(AdwDialog) dialog = g_object_ref_sink (custom
      ? ADW_DIALOG (spotifygtk_playlist_create_dialog_new (TRUE))
      : ADW_DIALOG (adw_alert_dialog_new ("Rename fixture", "Backdrop must cancel.")));
    spotifygtk_dialog_prepare (dialog);
    if (custom) adw_dialog_present (dialog, window);
    else {
      adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog), "cancel", "Cancel", "save", "Save", NULL);
      adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "cancel");
      adw_alert_dialog_choose (ADW_ALERT_DIALOG (dialog), window, NULL, alert_chosen, &cancel);
    }
    settle ();
    GtkWidget *surface = adw_dialog_get_child (dialog);
    for (GtkWidget *p = gtk_widget_get_parent (surface); p; p = gtk_widget_get_parent (p))
      if (g_str_equal (gtk_widget_get_css_name (p), "sheet")) { surface = p; break; }
    graphene_rect_t rect;
    g_assert_true (gtk_widget_compute_bounds (surface, window, &rect));
    g_autofree gchar *inside_x = g_strdup_printf ("%d", (gint) (rect.origin.x + rect.size.width / 2));
    g_autofree gchar *inside_y = g_strdup_printf ("%d", (gint) (rect.origin.y + 5));
    g_test_message ("%s sheet bounds: %.0f,%.0f %.0fx%.0f", custom ? "wizard" : "alert",
                    rect.origin.x, rect.origin.y, rect.size.width, rect.size.height);
    g_assert_false (is_backdrop (ADW_APPLICATION_WINDOW (window), atoi (inside_x), atoi (inside_y)));
    gchar *inside[] = { "xdotool", "mousemove", "--window", ids, inside_x, inside_y, "click", "1", NULL };
    g_assert_true (g_spawn_sync (NULL, inside, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
                                NULL, NULL, &status, NULL));
    g_assert_cmpint (status, ==, 0);
    settle ();
    g_assert_true (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)) == dialog);
    gchar *outside[] = { "xdotool", "mousemove", "--window", ids, "50", "50", "click", "1", NULL };
    g_assert_true (g_spawn_sync (NULL, outside, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
                                NULL, NULL, &status, NULL));
    g_assert_cmpint (status, ==, 0);
    settle ();
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
    g_assert_cmpuint (actions, ==, 0);
    if (!custom) {
      g_assert_cmpuint (cancel.count, ==, 1);
      g_assert_cmpstr (cancel.response, ==, "cancel");
      g_free (cancel.response);
    }
  }
  gtk_window_destroy (GTK_WINDOW (window));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  if (!gtk_init_check ()) return 77;
  /* Desktop GTK preferences must not make an unrelated Adwaita warning
   * fatal in this isolated test process. This does not change user settings. */
#if GTK_CHECK_VERSION(4, 24, 0)
  g_object_set (gtk_settings_get_default (), "gtk-interface-color-scheme",
                 GTK_INTERFACE_COLOR_SCHEME_DEFAULT, NULL);
#else
  g_object_set (gtk_settings_get_default (), "gtk-application-prefer-dark-theme", FALSE, NULL);
#endif
  adw_init ();
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", FALSE, NULL);
  g_test_add_func ("/playlist-create/crop-encoding", test_crop_encoding);
  g_test_add_func ("/playlist-create/steps-retry", test_steps_and_retry);
  g_test_add_func ("/playlist-create/signed-out-byte-limit", test_signed_out_and_byte_limit);
  g_test_add_func ("/playlist-create/present-keyboard-close", test_present_keyboard_and_close);
  g_test_add_func ("/playlist-create/embedded-dismissal", test_embedded_dismissal);
  g_test_add_func ("/playlist-create/alert-cancel-response", test_alert_cancel_response);
  g_test_add_func ("/playlist-create/real-backdrop-events", test_real_backdrop_events);
  return g_test_run ();
}
