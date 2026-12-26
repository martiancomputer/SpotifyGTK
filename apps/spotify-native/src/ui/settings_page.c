/*
 * settings_page.c — Settings page implementation.
 *
 * Grouped rows in the libadwaita idiom. Options that are not implemented yet
 * are present but insensitive, with a note saying so: the point of listing
 * them is to show the intended shape, and a control that silently does
 * nothing is worse than one that says it cannot.
 */

#include "settings_page.h"
#include "app_logo.h"
#include "audio/output.h"
#include "audio/sink.h"
#include "config.h"
#include "content_filter.h"
#include "dialog_host.h"
#include "local_catalog.h"

#include <glib/gstdio.h>
#include "settings.h"
#include "../audio/dsp.h"
#include "eq_graph.h"
#include "smooth_scroll.h"
#include "cover_loader.h"
#include "frame_policy.h"
#include "shortcuts.h"

static GdkTexture *
load_theme_preview_texture (const gchar *resource)
{
  /* These static thumbnails occupy roughly 280 logical pixels per pane.
   * Decode the trusted bundled SVG directly at that size on the CPU, once.
   * GdkMemoryTexture shares the pixbuf's pixels; four RGBA buffers total
   * 739 KiB. No full-size intermediate, SVG scene, or render node is retained.
   * Do not export a texture through the window renderer: on Vulkan that can
   * initialize an additional display-lifetime EGL/GL renderer. */
  g_autoptr(GdkPixbuf) pixels = gdk_pixbuf_new_from_resource_at_scale (
    resource, 280, 169, TRUE, NULL);
  if (!pixels) return NULL;
  g_autoptr(GBytes) bytes = gdk_pixbuf_read_pixel_bytes (pixels);
  return gdk_memory_texture_new (
    gdk_pixbuf_get_width (pixels), gdk_pixbuf_get_height (pixels),
    gdk_pixbuf_get_has_alpha (pixels) ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8,
    bytes, gdk_pixbuf_get_rowstride (pixels));
}

static void
freeze_theme_preview (GtkWidget *picture, gpointer unused)
{
  (void) unused;
  if (g_object_get_data (G_OBJECT (picture), "preview-frozen")) return;
  const gchar *resource = g_object_get_data (G_OBJECT (picture), "preview-resource");
  g_autoptr(GdkTexture) texture = load_theme_preview_texture (resource);
  if (!texture) {
    g_warning ("Could not decode a bundled theme preview; check the SVG image loader");
    g_object_set_data (G_OBJECT (picture), "preview-frozen", GINT_TO_POINTER (1));
    return;
  }
  gtk_picture_set_paintable (GTK_PICTURE (picture), GDK_PAINTABLE (texture));
  g_object_set_data (G_OBJECT (picture), "preview-frozen", GINT_TO_POINTER (1));
}

static GtkWidget *
build_theme_preview (const gchar *resource)
{
  GtkWidget *picture = gtk_picture_new ();
  g_object_set_data_full (G_OBJECT (picture), "preview-resource", g_strdup (resource), g_free);
  gtk_picture_set_can_shrink (GTK_PICTURE (picture), TRUE);
  gtk_picture_set_content_fit (GTK_PICTURE (picture), GTK_CONTENT_FIT_CONTAIN);
  gtk_widget_set_size_request (picture, 1, 1);
  gtk_widget_set_overflow (picture, GTK_OVERFLOW_HIDDEN);
  gtk_widget_add_css_class (picture, "theme-preview");
  g_signal_connect (picture, "map", G_CALLBACK (freeze_theme_preview), NULL);
  GtkWidget *aspect = gtk_aspect_frame_new (0.5f, 0.5f, 560.0f / 338.0f, FALSE);
  gtk_aspect_frame_set_child (GTK_ASPECT_FRAME (aspect), picture);
  return aspect;
}

struct _SpotifyGtkSettingsPage {
  GtkBox parent_instance;
  SpotifyGtkSettings *settings;
  SpotifyGtkEqGraph  *eq_graph;
  AdwAvatar          *account_avatar;
  GtkWidget          *output_picker;
  GtkWidget          *account_name;
  GtkWidget          *account_id;
  GtkWidget          *account_plan;
  GtkWidget          *account_status;
  guint               account_generation;
  GtkWidget          *account_sign_in;
  GtkWidget          *account_sign_out;
  GtkWidget          *local_directories_box;
  guint               scroll_commit_source;
  guint               pending_scroll_smoothness;
  GtkWidget          *custom_scale_row;
  GtkSpinButton      *custom_scale;
  GtkDropDown        *scale_dropdown;
  GtkWidget          *theme_panes[4];
  guint               theme_selection; /* enum + 1; zero before initial sync */
};

/* The stored array and the filter must agree on how many bands there are. */
G_STATIC_ASSERT (SPOTIFYGTK_SETTINGS_EQ_BANDS == SPOTIFYGTK_EQ_BANDS);

G_DEFINE_FINAL_TYPE (SpotifyGtkSettingsPage, spotifygtk_settings_page, GTK_TYPE_BOX)

enum { LOG_OUT, SIGN_IN, N_SIGNALS };
static guint signals[N_SIGNALS];

static void on_local_directory_remove (SpotifyGtkSettingsPage *self,
                                       GtkButton *button);

static void
spotifygtk_settings_page_dispose (GObject *object)
{
  SpotifyGtkSettingsPage *self = SPOTIFYGTK_SETTINGS_PAGE (object);

  if (self->scroll_commit_source) {
    g_source_remove (self->scroll_commit_source);
    self->scroll_commit_source = 0;
    spotifygtk_settings_set_scroll_smoothness (
      self->settings, self->pending_scroll_smoothness);
  }

  G_OBJECT_CLASS (spotifygtk_settings_page_parent_class)->dispose (object);
}

static void
spotifygtk_settings_page_class_init (SpotifyGtkSettingsPageClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = spotifygtk_settings_page_dispose;

  /* The page does not own the session or the credentials, so it asks rather
   * than acts -- the window owns both and does the actual sign-out. */
  signals[LOG_OUT] = g_signal_new ("log-out", G_TYPE_FROM_CLASS (klass),
                                   G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                                   G_TYPE_NONE, 0);
  signals[SIGN_IN] = g_signal_new ("sign-in", G_TYPE_FROM_CLASS (klass),
                                   G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                                   G_TYPE_NONE, 0);
}

static void
on_log_out_clicked (GtkButton *button, gpointer user_data)
{
  g_signal_emit (SPOTIFYGTK_SETTINGS_PAGE (user_data), signals[LOG_OUT], 0);
  (void) button;
}

static void
on_sign_in_clicked (GtkButton *button, gpointer user_data)
{
  g_signal_emit (SPOTIFYGTK_SETTINGS_PAGE (user_data), signals[SIGN_IN], 0);
  (void) button;
}

static void
refresh_local_directories (SpotifyGtkSettingsPage *self)
{
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (self->local_directories_box)))
    gtk_box_remove (GTK_BOX (self->local_directories_box), child);
  const GPtrArray *dirs = spotifygtk_settings_get_local_directories (self->settings);
  for (guint i = 0; dirs && i < dirs->len; i++) {
    const gchar *path = g_ptr_array_index ((GPtrArray *) dirs, i);
    GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *label = gtk_label_new (path);
    gtk_label_set_xalign (GTK_LABEL (label), 0.0);
    gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_set_hexpand (label, TRUE);
    gtk_widget_set_tooltip_text (label, path);
    gtk_box_append (GTK_BOX (row), label);
    GtkWidget *remove = gtk_button_new_with_label ("Remove");
    gtk_widget_add_css_class (remove, "destructive-hover");
    g_object_set_data_full (G_OBJECT (remove), "local-path", g_strdup (path), g_free);
    g_signal_connect_swapped (remove, "clicked",
                              G_CALLBACK (on_local_directory_remove), self);
    gtk_box_append (GTK_BOX (row), remove);
    gtk_box_append (GTK_BOX (self->local_directories_box), row);
  }
}

static void
on_local_directory_remove (SpotifyGtkSettingsPage *self, GtkButton *button)
{
  const gchar *path = g_object_get_data (G_OBJECT (button), "local-path");
  spotifygtk_settings_remove_local_directory (self->settings, path);
  refresh_local_directories (self);
}

typedef struct { GWeakRef page; } LocalFolderChoice;

static void
on_local_folder_chosen (GObject *source, GAsyncResult *result, gpointer data)
{
  LocalFolderChoice *choice = data;
  g_autoptr(SpotifyGtkSettingsPage) self = g_weak_ref_get (&choice->page);
  g_weak_ref_clear (&choice->page);
  g_free (choice);
  g_autoptr(GError) error = NULL;
  g_autoptr(GFile) folder = gtk_file_dialog_select_folder_finish (
    GTK_FILE_DIALOG (source), result, &error);
  if (!self || !folder) return;
  g_autofree gchar *path = g_file_get_path (folder);
  if (path && spotifygtk_settings_add_local_directory (self->settings, path))
    refresh_local_directories (self);
}

static void
on_local_directory_add (GtkButton *button, gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (button));
  if (!GTK_IS_WINDOW (root)) return;
  g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new ();
  gtk_file_dialog_set_title (dialog, "Choose a music folder");
  LocalFolderChoice *choice = g_new0 (LocalFolderChoice, 1);
  g_weak_ref_init (&choice->page, self);
  gtk_file_dialog_select_folder (dialog, GTK_WINDOW (root), NULL,
                                 on_local_folder_chosen, choice);
}

static void
on_local_files_toggled (GtkSwitch *sw, GParamSpec *pspec, gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_set_local_files_enabled (self->settings,
                                                gtk_switch_get_active (sw));
  (void) pspec;
}

typedef struct { GWeakRef page; guint generation; } AccountAvatarLoad;

static void
on_account_avatar_loaded (GdkTexture *texture, gpointer user_data)
{
  AccountAvatarLoad *load = user_data;
  g_autoptr(SpotifyGtkSettingsPage) self = g_weak_ref_get (&load->page);
  guint generation = load->generation;
  g_weak_ref_clear (&load->page);
  g_free (load);
  if (self && self->account_avatar && generation == self->account_generation) {
    adw_avatar_set_custom_image (self->account_avatar,
                                 texture ? GDK_PAINTABLE (texture) : NULL);
    gtk_widget_set_visible (GTK_WIDGET (self->account_avatar), texture != NULL);
  }
}

/* === About === */

#define REPO_URL "https://github.com/martiancomputer/SpotifyGTK"

/*
 * When this install was first run.
 *
 * Stamped on first launch rather than read from the binary's mtime: a rebuild
 * rewrites the binary, so mtime answers "when was this last compiled", which
 * is not the question. The stamp is written once and then only read, so it
 * survives every later build.
 *
 * Returns a display string; the caller frees it.
 */
/*
 * Fold `path` and anything directly inside it into the oldest mtime seen.
 *
 * Both the config and the cache directory are considered. The config one alone
 * is misleading: the credentials file is rewritten on every token refresh, so
 * its mtime is always recent. The cover cache is only ever added to, so its
 * directory keeps the date it was created -- which is the first run.
 */
static void
fold_oldest_mtime (const gchar *path, gint64 *oldest)
{
  GStatBuf st;
  if (g_stat (path, &st) == 0 && st.st_mtime > 0 &&
      (*oldest == 0 || (gint64) st.st_mtime < *oldest))
    *oldest = (gint64) st.st_mtime;

  g_autoptr(GDir) d = g_dir_open (path, 0, NULL);
  const gchar *name;
  while (d && (name = g_dir_read_name (d)) != NULL) {
    g_autofree gchar *child = g_build_filename (path, name, NULL);
    if (g_stat (child, &st) == 0 && st.st_mtime > 0 &&
        (*oldest == 0 || (gint64) st.st_mtime < *oldest))
      *oldest = (gint64) st.st_mtime;
  }
}

static gchar *
installed_on (void)
{
  g_autofree gchar *dir = g_build_filename (g_get_user_config_dir (),
                                            "spotify-native", NULL);
  g_autofree gchar *path = g_build_filename (dir, "installed", NULL);

  g_autofree gchar *stamp = NULL;
  if (!g_file_get_contents (path, &stamp, NULL, NULL)) {
    /*
     * No stamp yet. On a fresh install that is because this is the first run,
     * and now is the right answer -- but on an install that predates this
     * feature it would claim the client appeared the moment About was added.
     *
     * So seed from the oldest thing in the config directory instead. The
     * credentials written at first sign-in are usually the earliest, which is
     * as close to "installed" as anything on disk gets. Falls back to now when
     * the directory is empty, which is the fresh-install case.
     */
    g_mkdir_with_parents (dir, 0700);

    g_autofree gchar *cache = g_build_filename (g_get_user_cache_dir (),
                                                "spotifygtk", NULL);
    gint64 oldest = 0;
    fold_oldest_mtime (dir, &oldest);
    fold_oldest_mtime (cache, &oldest);

    g_autoptr(GDateTime) seed = oldest > 0
      ? g_date_time_new_from_unix_local (oldest)
      : g_date_time_new_now_local ();
    stamp = g_date_time_format_iso8601 (seed);
    if (!g_file_set_contents (path, stamp, -1, NULL))
      return g_strdup ("Unknown");
  }

  g_autoptr(GDateTime) when = g_date_time_new_from_iso8601 (g_strstrip (stamp), NULL);
  if (!when)
    return g_strdup ("Unknown");

  /* Local time, spelled out -- this is read once out of curiosity, not
   * scanned, so it is worth being unambiguous rather than compact. */
  return g_date_time_format (when, "%e %B %Y at %H:%M");
}

/* === Building blocks === */

static GtkWidget *
build_group (const gchar *title)
{
  GtkWidget *group = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);

  GtkWidget *label = gtk_label_new (title);
  gtk_widget_add_css_class (label, "section-heading");
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  gtk_box_append (GTK_BOX (group), label);

  return group;
}

static GtkWidget *
build_subgroup (const gchar *title)
{
  GtkWidget *group = build_group (title);
  GtkWidget *heading = gtk_widget_get_first_child (group);
  gtk_widget_remove_css_class (heading, "section-heading");
  gtk_widget_add_css_class (heading, "normal-text");
  gtk_widget_add_css_class (heading, "heading");
  return group;
}

/* One row: title on the left, control on the right, optional subtitle. */
static GtkWidget *
build_row (const gchar *title, const gchar *subtitle, GtkWidget *control)
{
  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 16);
  gtk_widget_add_css_class (row, "card");
  gtk_widget_set_margin_start (row, 0);
  gtk_widget_set_margin_end (row, 0);

  GtkWidget *text = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_hexpand (text, TRUE);
  gtk_widget_set_margin_start (text, 16);
  gtk_widget_set_margin_top (text, 12);
  gtk_widget_set_margin_bottom (text, 12);

  GtkWidget *title_label = gtk_label_new (title);
  gtk_widget_add_css_class (title_label, "normal-text");
  gtk_label_set_xalign (GTK_LABEL (title_label), 0.0);
  gtk_box_append (GTK_BOX (text), title_label);

  if (subtitle) {
    GtkWidget *sub = gtk_label_new (subtitle);
    gtk_widget_add_css_class (sub, "dim-text");
    gtk_label_set_xalign (GTK_LABEL (sub), 0.0);
    gtk_label_set_wrap (GTK_LABEL (sub), TRUE);
    gtk_label_set_max_width_chars (GTK_LABEL (sub), 62);
    gtk_box_append (GTK_BOX (text), sub);
  }

  gtk_box_append (GTK_BOX (row), text);

  if (control) {
    gtk_widget_set_valign (control, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_end (control, 16);
    gtk_box_append (GTK_BOX (row), control);
  }

  return row;
}

static void
configure_dropdown_popup (GtkWidget *widget, gint popup_width)
{
  if (GTK_IS_POPOVER (widget)) {
    gtk_widget_add_css_class (widget, "settings-dropdown-menu");
    if (popup_width > 0)
      gtk_widget_set_size_request (gtk_popover_get_child (GTK_POPOVER (widget)),
                                    popup_width, -1);
  }
  if (GTK_IS_SCROLLED_WINDOW (widget)) {
    spotifygtk_smooth_scroll_attach (GTK_SCROLLED_WINDOW (widget), GTK_ORIENTATION_VERTICAL);
    gtk_scrolled_window_set_overlay_scrolling (GTK_SCROLLED_WINDOW (widget), FALSE);
    return;
  }
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child;
       child = gtk_widget_get_next_sibling (child))
    configure_dropdown_popup (child, popup_width);
}

static GtkWidget *
build_dropdown (const gchar * const *options, guint selected, gboolean enabled)
{
  GtkWidget *dropdown = gtk_drop_down_new_from_strings (options);
  configure_dropdown_popup (dropdown, 0);
  gtk_drop_down_set_selected (GTK_DROP_DOWN (dropdown), selected);
  gtk_widget_set_sensitive (dropdown, enabled);
  if (!enabled)
    gtk_widget_set_tooltip_text (dropdown, "Not implemented yet");
  return dropdown;
}

/* === Handlers === */

static void
on_accent_changed (GtkDropDown *dropdown, GParamSpec *pspec, gpointer data)
{
  SpotifyGtkSettingsPage *self = data;
  spotifygtk_settings_set_accent (self->settings, gtk_drop_down_get_selected (dropdown));
  (void) pspec;
}

static void
sync_accent (SpotifyGtkSettings *settings, GtkDropDown *dropdown)
{
  gtk_drop_down_set_selected (dropdown, spotifygtk_settings_get_accent (settings));
}

static void
on_media_mode_changed (GtkDropDown *dropdown, GParamSpec *pspec, gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  guint selected = gtk_drop_down_get_selected (dropdown);

  /* UI order is friendly; persisted enum order preserves older settings. */
  SpotifyGtkMediaMode mode = SPOTIFYGTK_MEDIA_NONE;
  if (selected == 0)
    mode = SPOTIFYGTK_MEDIA_FULL;
  else if (selected == 1)
    mode = SPOTIFYGTK_MEDIA_PLAYBACK_ONLY;
  spotifygtk_settings_set_media_mode (self->settings, mode);
  (void) pspec;
}

static void
on_sample_rate_changed (GtkDropDown *dropdown, GParamSpec *pspec, gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_set_sample_rate (self->settings,
    (SpotifyGtkSampleRate) gtk_drop_down_get_selected (dropdown));
  (void) pspec;
}

static void
on_sample_format_changed (GtkDropDown *dropdown, GParamSpec *pspec, gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_set_sample_format (self->settings,
    (SpotifyGtkSampleFormat) gtk_drop_down_get_selected (dropdown));
  (void) pspec;
}

static void
on_resampler_changed (GtkDropDown *dropdown, GParamSpec *pspec, gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_set_resampler_mode (self->settings,
    (SpotifyGtkResamplerMode) gtk_drop_down_get_selected (dropdown));
  (void) pspec;
}

static void
sync_theme_panes (SpotifyGtkSettings *settings, SpotifyGtkSettingsPage *self)
{
  SpotifyGtkTheme selected = spotifygtk_settings_get_theme (settings);
  if (self->theme_selection == (guint) selected + 1) return;
  self->theme_selection = (guint) selected + 1;
  for (guint i = 0; i < G_N_ELEMENTS (self->theme_panes); i++) {
    GtkWidget *pane = self->theme_panes[i];
    if (!pane) continue;
    gboolean active = i == (guint) selected;
    if (active) gtk_widget_add_css_class (pane, "selected");
    else gtk_widget_remove_css_class (pane, "selected");
    gtk_accessible_update_state (GTK_ACCESSIBLE (pane), GTK_ACCESSIBLE_STATE_PRESSED, active, -1);
  }
}

static void
on_theme_pane_clicked (GtkButton *button, SpotifyGtkSettingsPage *self)
{
  SpotifyGtkTheme theme = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (button), "theme-choice"));
  spotifygtk_settings_set_theme (self->settings, theme);
}

static GtkWidget *
build_theme_selector (SpotifyGtkSettingsPage *self)
{
  static const struct { const gchar *name, *file; SpotifyGtkTheme theme; } choices[] = {
    { "White", "white", SPOTIFYGTK_THEME_LIGHT },
    { "Milk", "milk", SPOTIFYGTK_THEME_MILK },
    { "Dark", "dark", SPOTIFYGTK_THEME_DARK },
    { "Dark+", "dark-plus", SPOTIFYGTK_THEME_DARK_PLUS },
  };
  GtkWidget *island = gtk_box_new (GTK_ORIENTATION_VERTICAL, 16);
  gtk_widget_add_css_class (island, "settings-island");
  gtk_widget_add_css_class (island, "theme-selector");
  GtkWidget *heading = gtk_label_new ("Theme");
  gtk_label_set_xalign (GTK_LABEL (heading), 0);
  gtk_widget_add_css_class (heading, "settings-island-title");
  gtk_box_append (GTK_BOX (island), heading);
  GtkWidget *description = gtk_label_new ("Choose your appearance.");
  gtk_label_set_xalign (GTK_LABEL (description), 0);
  gtk_label_set_wrap (GTK_LABEL (description), TRUE);
  gtk_widget_add_css_class (description, "dim-text");
  gtk_box_append (GTK_BOX (island), description);
  GtkWidget *grid = gtk_grid_new ();
  gtk_grid_set_column_homogeneous (GTK_GRID (grid), TRUE);
  gtk_grid_set_row_homogeneous (GTK_GRID (grid), TRUE);
  gtk_grid_set_column_spacing (GTK_GRID (grid), 16);
  gtk_grid_set_row_spacing (GTK_GRID (grid), 16);
  for (guint i = 0; i < G_N_ELEMENTS (choices); i++) {
    GtkWidget *pane = gtk_button_new ();
    gtk_widget_add_css_class (pane, "theme-pane");
    gtk_widget_set_hexpand (pane, TRUE);
    GtkWidget *content = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
    g_autofree gchar *resource = g_strdup_printf (
      "/com/github/spotifygtk/SpotifyNative/theme-previews/%s.svg", choices[i].file);
    gtk_box_append (GTK_BOX (content), build_theme_preview (resource));
    GtkWidget *label = gtk_label_new (choices[i].name);
    gtk_widget_add_css_class (label, "theme-pane-label");
    gtk_box_append (GTK_BOX (content), label);
    gtk_button_set_child (GTK_BUTTON (pane), content);
    g_autofree gchar *accessible = g_strdup_printf ("%s theme", choices[i].name);
    gtk_accessible_update_property (GTK_ACCESSIBLE (pane), GTK_ACCESSIBLE_PROPERTY_LABEL, accessible, -1);
    g_object_set_data (G_OBJECT (pane), "theme-choice", GUINT_TO_POINTER (choices[i].theme));
    g_signal_connect_object (pane, "clicked", G_CALLBACK (on_theme_pane_clicked), self, 0);
    self->theme_panes[choices[i].theme] = pane;
    gtk_grid_attach (GTK_GRID (grid), pane, i, 0, 1, 1);
  }
  gtk_box_append (GTK_BOX (island), grid);
  sync_theme_panes (self->settings, self);
  g_signal_connect_object (self->settings, "changed", G_CALLBACK (sync_theme_panes), self, 0);
  return island;
}

static void
on_renderer_changed (GtkDropDown *dropdown, GParamSpec *pspec, gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_set_renderer (
    self->settings,
    (SpotifyGtkRenderer) gtk_drop_down_get_selected (dropdown));
  (void) pspec;
}

static void
device_label_setup (GtkSignalListItemFactory *factory, GtkListItem *item,
                    gpointer data)
{
  GtkWidget *label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
  guint width = GPOINTER_TO_UINT (data);
  gtk_label_set_max_width_chars (GTK_LABEL (label), width ? width : 26);
  gtk_list_item_set_child (item, label);
  (void)factory;
  (void)data;
}
static void
device_label_bind (GtkSignalListItemFactory *factory, GtkListItem *item,
                   gpointer data)
{
  GtkStringObject *name = GTK_STRING_OBJECT (gtk_list_item_get_item (item));
  GtkWidget *label = gtk_list_item_get_child (item);
  gtk_label_set_text (GTK_LABEL (label), gtk_string_object_get_string (name));
  gtk_widget_set_tooltip_text (label, gtk_string_object_get_string (name));
  (void)factory;
  (void)data;
}

static void
on_output_device_selected (GtkDropDown *dropdown, GParamSpec *pspec,
                           gpointer data)
{
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  GPtrArray *devices
      = g_object_get_data (G_OBJECT (dropdown), "output-devices");
  guint index = gtk_drop_down_get_selected (dropdown);
  if (devices && index < devices->len)
    {
      SpotifyAudioDevice *device = devices->pdata[index];
      spotifygtk_settings_set_output_device (
          settings, device->id,
          spotifygtk_settings_get_output_fallback (settings));
    }
  (void)pspec;
  (void)data;
}
static void
output_devices_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  GWeakRef *weak = data;
  g_autoptr (GtkDropDown) dropdown = g_weak_ref_get (weak);
  g_weak_ref_clear (weak);
  g_free (weak);
  g_autoptr (GPtrArray) devices
      = spotifygtk_output_list_devices_finish (result, NULL);
  if (!dropdown)
    return;
  g_object_set_data (G_OBJECT (dropdown), "device-refresh-pending", NULL);
  if (!devices)
    return;
  g_autoptr (GtkStringList) names = gtk_string_list_new (NULL);
  const gchar *selected = spotifygtk_settings_get_output_device (
      spotifygtk_settings_get_default ());
  guint index = 0;
  gboolean found = !selected || !*selected;
  for (guint i = 0; i < devices->len; i++)
    {
      SpotifyAudioDevice *device = devices->pdata[i];
      gtk_string_list_append (names, device->name);
      if (g_strcmp0 (selected, device->id) == 0)
        {
          index = i;
          found = TRUE;
        }
    }
  if (!found)
    {
      SpotifyAudioDevice *missing = g_new0 (SpotifyAudioDevice, 1);
      missing->id = g_strdup (selected);
      missing->name = g_strdup ("Selected device unavailable");
      index = devices->len;
      g_ptr_array_add (devices, missing);
      gtk_string_list_append (names, missing->name);
    }
  g_signal_handlers_block_by_func (dropdown, on_output_device_selected, NULL);
  gtk_drop_down_set_model (dropdown, G_LIST_MODEL (names));
  g_object_set_data_full (G_OBJECT (dropdown), "output-devices",
                          g_steal_pointer (&devices),
                          (GDestroyNotify)g_ptr_array_unref);
  gtk_drop_down_set_selected (dropdown, index);
  g_signal_handlers_unblock_by_func (dropdown, on_output_device_selected,
                                     NULL);
  (void)source;
}
static void
refresh_output_devices (GtkWidget *source, gpointer data)
{
  GtkDropDown *dropdown = data;
  if (g_object_get_data (G_OBJECT (dropdown), "device-refresh-pending"))
    return;
  g_object_set_data (G_OBJECT (dropdown), "device-refresh-pending",
                     GINT_TO_POINTER (1));
  GWeakRef *weak = g_new0 (GWeakRef, 1);
  g_weak_ref_init (weak, dropdown);
  spotifygtk_output_list_devices_async (NULL, output_devices_ready, weak);
  (void)source;
}
static void
first_output_devices_map (GtkWidget *widget, gpointer data)
{
  if (!g_object_get_data (G_OBJECT (widget), "output-devices"))
    refresh_output_devices (widget, data);
}

static void
on_output_fallback (GtkSwitch *toggle, GParamSpec *pspec, gpointer data)
{
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  spotifygtk_settings_set_output_device (
      settings, spotifygtk_settings_get_output_device (settings),
      gtk_switch_get_active (toggle));
  (void)pspec;
  (void)data;
}

static gboolean
update_audio_diagnostics (gpointer data)
{
  GtkLabel *label = data;
  if (!gtk_widget_get_mapped (GTK_WIDGET (label)))
    return G_SOURCE_CONTINUE;
  SpotifyAudioDiagnostics diagnostics;
  spotifygtk_audio_sink_diagnostics (spotifygtk_audio_sink_get (),
                                     &diagnostics);
  g_autofree gchar *latency
      = diagnostics.latency_us < 0
            ? g_strdup ("Unavailable")
            : g_strdup_printf ("%.1f ms", diagnostics.latency_us / 1000.0);
  g_autofree gchar *source_bits
      = diagnostics.source.source_bits > 0
            ? g_strdup_printf ("%d-bit", diagnostics.source.source_bits)
            : g_strdup ("Not reported");
  g_autofree gchar *text = g_strdup_printf (
      "Source codec  %s\nSource bitrate  %d bits/s\nSource rate  %d "
      "Hz\nSource bit depth  %s\n"
      "Decoded PCM  %d-bit\nOutput  %d Hz, %d-bit\nBackend  %s\nDevice  %s\n"
      "Resampler  %s\nEqualizer  %s\nRead-ahead  %.2f / %u seconds\nBuffer starvation events "
      " %" G_GUINT64_FORMAT "\n"
      "Backend latency estimate  %s\nState  %s\n"
      "Additional DSP  preamp %.1f dB, balance %.2f, mono %s, swap %s, "
      "clipping %s, headroom %s\n"
      "Normalization metadata  %s",
      *diagnostics.source.codec ? diagnostics.source.codec : "Not reported",
      diagnostics.source.bitrate, diagnostics.source.sample_rate, source_bits,
      diagnostics.decoded_bits, diagnostics.output_rate,
      diagnostics.output_bits,
      *diagnostics.backend ? diagnostics.backend : "Not open",
      diagnostics.device,
      diagnostics.resampling ? (diagnostics.resampler_mode == SPOTIFYGTK_RESAMPLER_LINEAR ? "Linear" : "Polyphase") : "Bypassed",
      spotifygtk_settings_get_eq_enabled (spotifygtk_settings_get_default ()) ? "On" : "Off",
      diagnostics.source_rate > 0
          ? (gdouble)diagnostics.queued_frames / diagnostics.source_rate
          : 0,
      diagnostics.options.buffer_seconds, diagnostics.underruns, latency,
      diagnostics.paused    ? "Paused"
      : diagnostics.running ? "Running"
                            : "Stopped or failed",
      diagnostics.options.preamp_db, diagnostics.options.balance,
      diagnostics.options.mono ? "on" : "off",
      diagnostics.options.swap ? "on" : "off",
      diagnostics.options.clipping_protection ? "on" : "off",
      diagnostics.options.eq_headroom ? "on" : "off",
      diagnostics.source.normalization_available ? "Available"
                                                 : "Unavailable");
  gtk_label_set_text (label, text);
  return G_SOURCE_CONTINUE;
}
static void
stop_audio_diagnostics (gpointer data)
{
  guint source = GPOINTER_TO_UINT (data);
  g_source_remove (source);
  spotifygtk_audio_sink_enable_diagnostics (spotifygtk_audio_sink_get (),
                                            FALSE);
}
static void
show_audio_diagnostics (GtkButton *button, gpointer data)
{
  AdwDialog *dialog = adw_dialog_new ();
  spotifygtk_dialog_prepare (dialog);
  adw_dialog_set_title (dialog, "Audio diagnostics");
  adw_dialog_set_content_width (dialog, 620);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_box_append (GTK_BOX (box), adw_header_bar_new ());
  GtkWidget *label = gtk_label_new ("");
  gtk_label_set_selectable (GTK_LABEL (label), TRUE);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_wrap (GTK_LABEL (label), TRUE);
  gtk_widget_set_margin_start (label, 16);
  gtk_widget_set_margin_end (label, 16);
  gtk_widget_set_margin_bottom (label, 16);
  gtk_box_append (GTK_BOX (box), label);
  adw_dialog_set_child (dialog, box);
  spotifygtk_audio_sink_enable_diagnostics (spotifygtk_audio_sink_get (),
                                            TRUE);
  guint timer = g_timeout_add (1000, update_audio_diagnostics, label);
  g_object_set_data_full (G_OBJECT (label), "diagnostics-timer",
                          GUINT_TO_POINTER (timer), stop_audio_diagnostics);
  adw_dialog_present (dialog,
                      GTK_WIDGET (gtk_widget_get_root (GTK_WIDGET (button))));
  update_audio_diagnostics (label);
  (void)data;
}

static void
local_scan_progress (SpotifyGtkLocalCatalog *catalog, guint count,
                     gboolean finished, GtkLabel *label)
{
  g_autofree gchar *text
      = finished ? g_strdup_printf ("Scan finished · %u indexed files", count)
                 : g_strdup_printf ("Scanning · %u indexed files", count);
  gtk_label_set_text (label, text);
  (void)catalog;
}
static void
rescan_local_files (GtkButton *button, gpointer data)
{
  spotifygtk_local_catalog_refresh (spotifygtk_local_catalog_get_default ());
  (void)button;
  (void)data;
}
static void
cancel_local_scan (GtkButton *button, gpointer data)
{
  spotifygtk_local_catalog_cancel (spotifygtk_local_catalog_get_default ());
  (void)button;
  (void)data;
}

static void
on_audio_option_changed (GObject *control, GParamSpec *pspec, gpointer data)
{
  SpotifyGtkSettingsPage *self = data;
  SpotifyAudioOptions options
      = *spotifygtk_settings_get_audio_options (self->settings);
  const gchar *key = g_object_get_data (control, "audio-option");
  if (g_str_equal (key, "crossfade"))
    options.crossfade_seconds
        = gtk_spin_button_get_value_as_int (GTK_SPIN_BUTTON (control));
  else if (g_str_equal (key, "normalization"))
    options.normalization
        = gtk_drop_down_get_selected (GTK_DROP_DOWN (control));
  else if (g_str_equal (key, "quality"))
    {
      const guint values[] = { 96, 160, 320 };
      guint selected = gtk_drop_down_get_selected (GTK_DROP_DOWN (control));
      if (selected < G_N_ELEMENTS (values))
        options.quality = values[selected];
    }
  else if (g_str_equal (key, "buffer"))
    {
      const guint values[] = { 5, 30, 60 };
      guint selected = gtk_drop_down_get_selected (GTK_DROP_DOWN (control));
      if (selected < G_N_ELEMENTS (values))
        options.buffer_seconds = values[selected];
    }
  else if (g_str_equal (key, "preamp"))
    options.preamp_db = gtk_spin_button_get_value (GTK_SPIN_BUTTON (control));
  else if (g_str_equal (key, "balance"))
    options.balance = gtk_spin_button_get_value (GTK_SPIN_BUTTON (control));
  else if (g_str_equal (key, "mono"))
    options.mono = gtk_switch_get_active (GTK_SWITCH (control));
  else if (g_str_equal (key, "swap"))
    options.swap = gtk_switch_get_active (GTK_SWITCH (control));
  else if (g_str_equal (key, "clipping"))
    options.clipping_protection = gtk_switch_get_active (GTK_SWITCH (control));
  else if (g_str_equal (key, "headroom"))
    options.eq_headroom = gtk_switch_get_active (GTK_SWITCH (control));
  spotifygtk_settings_set_audio_options (self->settings, &options);
  (void)pspec;
}

static void
connect_audio_option (GtkWidget *control, const gchar *key,
                      const gchar *signal, SpotifyGtkSettingsPage *self)
{
  g_object_set_data (G_OBJECT (control), "audio-option", (gpointer)key);
  g_signal_connect (control, signal, G_CALLBACK (on_audio_option_changed),
                    self);
}

static void
on_content_filters (GtkButton *button, gpointer data)
{
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (button));
  spotifygtk_content_filter_manage (spotifygtk_content_filter_get_default (),
                                    root);
  (void)data;
}

static void
on_aggressive_filtering_toggled (GtkDropDown *sw, GParamSpec *pspec,
                                 gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_set_search_mode (self->settings,
                                       gtk_drop_down_get_selected (sw));
  (void) pspec;
}

static const guint frame_rates[] = { 0, 30, 60, 120, 144, 240, 360 };

static void
on_frame_rate_changed (GtkDropDown *dropdown, GParamSpec *pspec, gpointer data)
{
  SpotifyGtkSettingsPage *self = data;
  guint selected = gtk_drop_down_get_selected (dropdown);
  if (selected < G_N_ELEMENTS (frame_rates))
    spotifygtk_settings_set_frame_rate (self->settings, frame_rates[selected]);
  (void) pspec;
}

static void
on_frame_rate_map (GtkWidget *dropdown, gpointer data)
{
  gboolean available = spotifygtk_frame_policy_supported (dropdown);
  gtk_widget_set_sensitive (dropdown, available);
  gtk_widget_set_tooltip_text (dropdown, available
    ? "Experimental GDK frame-rate ceiling. Actual presentation is limited by the display and compositor."
    : "Stock GTK detected: native frame pacing is unchanged. Your saved choice is retained.");
  (void) data;
}

static void
on_unsynchronized_map (GtkWidget *control, gpointer unused)
{
  (void) unused;
  gboolean available = spotifygtk_frame_policy_unsync_available (control);
  gboolean explicit_rate = spotifygtk_settings_get_frame_rate (spotifygtk_settings_get_default ()) != 0;
  gtk_widget_set_sensitive (control, available && explicit_rate);
  gtk_widget_set_tooltip_text (control,
    !available ? "Unavailable: requires enhanced GTK, Wayland, Vulkan and MAILBOX/IMMEDIATE presentation. Your saved choice is retained."
    : !explicit_rate ? "Choose an explicit frame-rate limit to enable unsynchronized rendering."
    : "Experimental: focused windows only; compositor/driver limits may still apply. Higher power use. Extra rendered frames are not extra monitor refreshes.");
}

static void
sync_unsynchronized_availability (SpotifyGtkSettings *settings, GtkWidget *control)
{
  (void) settings;
  if (gtk_widget_get_mapped (control)) on_unsynchronized_map (control, NULL);
}

static void
on_unsynchronized_changed (GtkSwitch *control, GParamSpec *pspec, SpotifyGtkSettingsPage *self)
{
  (void) pspec;
  spotifygtk_settings_set_unsynchronized_rendering (self->settings,
    gtk_switch_get_active (control));
}

static void
build_frame_rate_settings (SpotifyGtkSettingsPage *self, GtkWidget *group)
{
  static const gchar * const fps_options[] = {
    "Default", "30 FPS", "60 FPS", "120 FPS", "144 FPS", "240 FPS", "360 FPS", NULL
  };
  guint selected = 0;
  for (guint i = 0; i < G_N_ELEMENTS (frame_rates); i++)
    if (frame_rates[i] == spotifygtk_settings_get_frame_rate (self->settings)) selected = i;
  GtkWidget *fps = build_dropdown (fps_options, selected, FALSE);
  g_signal_connect (fps, "map", G_CALLBACK (on_frame_rate_map), NULL);
  g_signal_connect (fps, "notify::selected", G_CALLBACK (on_frame_rate_changed), self);
  gtk_box_append (GTK_BOX (group), build_row ("Frame rate",
    "Frame-rate limit. Default uses native pacing; requires GTK4-Enhanced.", fps));
  GtkWidget *unsynchronized = gtk_switch_new ();
  gtk_switch_set_active (GTK_SWITCH (unsynchronized),
    spotifygtk_settings_get_unsynchronized_rendering (self->settings));
  g_signal_connect (unsynchronized, "map", G_CALLBACK (on_unsynchronized_map), NULL);
  g_signal_connect_object (self->settings, "changed",
    G_CALLBACK (sync_unsynchronized_availability), unsynchronized, 0);
  g_signal_connect (unsynchronized, "notify::active", G_CALLBACK (on_unsynchronized_changed), self);
  gtk_box_append (GTK_BOX (group), build_row ("Unsynchronized rendering",
    "Experimental rendering beyond display refresh. Higher power use; requires an explicit FPS limit.",
    unsynchronized));
}

static const guint interface_scales[] = { 0, 0, 25, 50, 75, 90, 100, 150, 300 };

static void
on_interface_scale_changed (GtkDropDown *dropdown, GParamSpec *pspec, gpointer data)
{
  SpotifyGtkSettingsPage *self = data;
  guint selected = gtk_drop_down_get_selected (dropdown);
  if (selected >= G_N_ELEMENTS (interface_scales)) return;
  gboolean custom = selected == 1;
  guint percent = custom ? spotifygtk_settings_get_ui_scale (self->settings)
                         : interface_scales[selected];
  if (custom && !percent) percent = 100;
  gtk_widget_set_visible (self->custom_scale_row, custom);
  gtk_spin_button_set_value (self->custom_scale, percent ? percent : 100);
  spotifygtk_settings_set_ui_scale (self->settings, percent, custom);
  (void) pspec;
}

static void
on_custom_scale_apply (GtkButton *button, gpointer data)
{
  SpotifyGtkSettingsPage *self = data;
  gtk_spin_button_update (self->custom_scale);
  spotifygtk_settings_set_ui_scale (self->settings,
    (guint) gtk_spin_button_get_value_as_int (self->custom_scale), TRUE);
  (void) button;
}

static void
build_presentation_settings (SpotifyGtkSettingsPage *self, GtkWidget *group)
{
  static const gchar * const scale_options[] = {
    "Default", "Custom", "25%", "50%", "75%", "90%", "100%", "150%", "300%", NULL
  };
  guint percent = spotifygtk_settings_get_ui_scale (self->settings);
  gboolean custom = spotifygtk_settings_get_ui_scale_custom (self->settings);
  guint selected = 0;
  if (custom) selected = 1;
  else for (guint i = 2; i < G_N_ELEMENTS (interface_scales); i++)
    if (interface_scales[i] == percent) selected = i;
  GtkWidget *scale = build_dropdown (scale_options, selected, TRUE);
  self->scale_dropdown = GTK_DROP_DOWN (scale);
  gtk_box_append (GTK_BOX (group), build_row ("Interface scale",
    "Resize text, artwork and controls together.", scale));
  gtk_widget_set_tooltip_text (scale,
    "Applies immediately, relative to your desktop scale. Default adds no extra scaling.");

  GtkWidget *controls = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  self->custom_scale = GTK_SPIN_BUTTON (gtk_spin_button_new_with_range (25, 300, 1));
  gtk_spin_button_set_numeric (self->custom_scale, TRUE);
  gtk_spin_button_set_value (self->custom_scale, percent ? percent : 100);
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->custom_scale),
    GTK_ACCESSIBLE_PROPERTY_LABEL, "Custom interface scale percentage", -1);
  gtk_box_append (GTK_BOX (controls), GTK_WIDGET (self->custom_scale));
  gtk_box_append (GTK_BOX (controls), gtk_label_new ("%"));
  GtkWidget *apply = gtk_button_new_with_label ("Apply");
  gtk_widget_add_css_class (apply, "settings-action");
  gtk_box_append (GTK_BOX (controls), apply);
  g_signal_connect (apply, "clicked", G_CALLBACK (on_custom_scale_apply), self);
  self->custom_scale_row = build_row ("Custom scale", "Choose 25% to 300%, then Apply.", controls);
  gtk_widget_set_visible (self->custom_scale_row, custom);
  gtk_box_append (GTK_BOX (group), self->custom_scale_row);
  g_signal_connect (scale, "notify::selected", G_CALLBACK (on_interface_scale_changed), self);
}

static void
sync_interface_scale (SpotifyGtkSettings *settings, SpotifyGtkSettingsPage *self)
{
  guint percent = spotifygtk_settings_get_ui_scale (settings);
  gboolean custom = spotifygtk_settings_get_ui_scale_custom (settings);
  guint selected = custom ? 1 : 0;
  if (!custom) for (guint i = 2; i < G_N_ELEMENTS (interface_scales); i++)
    if (interface_scales[i] == percent) selected = i;
  g_signal_handlers_block_by_func (self->scale_dropdown, on_interface_scale_changed, self);
  gtk_drop_down_set_selected (self->scale_dropdown, selected);
  gtk_widget_set_visible (self->custom_scale_row, custom);
  gtk_spin_button_set_value (self->custom_scale, percent ? percent : 100);
  g_signal_handlers_unblock_by_func (self->scale_dropdown, on_interface_scale_changed, self);
}

static void
on_detail_view_toggled (GtkSwitch *sw, GParamSpec *pspec, gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_set_compact_mode (self->settings,
                                        gtk_switch_get_active (sw));
  (void) pspec;
}

static void
on_separate_playlists_toggled (GtkSwitch *sw, GParamSpec *pspec,
                               gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_set_show_playlists_separately (
    self->settings, gtk_switch_get_active (sw));
  (void) pspec;
}

static void
on_page_crossfade_toggled (GtkSwitch *sw, GParamSpec *pspec,
                           gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_set_page_crossfade (self->settings,
                                          gtk_switch_get_active (sw));
  (void) pspec;
}

static void
on_online_lyrics_toggled (GtkSwitch *sw, GParamSpec *pspec,
                          gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_set_online_lyrics (self->settings,
                                         gtk_switch_get_active (sw));
  (void) pspec;
}

static const guint lyric_font_sizes[] = { 19, 20, 22, 24, 26, 28 };

static guint
lyrics_font_size_index (guint pixels)
{
  for (guint i = 0; i < G_N_ELEMENTS (lyric_font_sizes); i++)
    if (lyric_font_sizes[i] == pixels)
      return i;
  return 0;
}

static void
on_lyrics_font_size_changed (GtkDropDown *dropdown, GParamSpec *pspec,
                             gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  guint selected = gtk_drop_down_get_selected (dropdown);
  if (selected < G_N_ELEMENTS (lyric_font_sizes))
    spotifygtk_settings_set_lyrics_font_size (
      self->settings, lyric_font_sizes[selected]);
  (void) pspec;
}

static gboolean
commit_scroll_smoothness_cb (gpointer user_data)
{
  SpotifyGtkSettingsPage *self = SPOTIFYGTK_SETTINGS_PAGE (user_data);
  self->scroll_commit_source = 0;
  spotifygtk_settings_set_scroll_smoothness (
    self->settings, self->pending_scroll_smoothness);
  return G_SOURCE_REMOVE;
}

static void
on_scroll_smoothness_changed (GtkRange *range, gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  self->pending_scroll_smoothness =
    (guint) (gtk_range_get_value (range) + 0.5);

  /* value-changed fires for every pixel of a drag. Persisting there writes
   * the complete settings file and broadcasts a global change on GTK's main
   * thread, which makes the scale itself fall behind the pointer. Keep the
   * visual interaction local and commit once the drag pauses. */
  if (self->scroll_commit_source)
    g_source_remove (self->scroll_commit_source);
  self->scroll_commit_source = g_timeout_add_full (
    G_PRIORITY_DEFAULT_IDLE, 120, commit_scroll_smoothness_cb, self, NULL);
}

static void
on_caching_toggled (GtkSwitch *sw, GParamSpec *pspec, gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  gboolean enabled = gtk_switch_get_active (sw);
  spotifygtk_settings_set_caching_enabled (self->settings, enabled);
  if (!enabled)
    spotifygtk_cover_trim_to (0);
  (void) pspec;
}

static void
on_cache_cleared (GObject *source, GAsyncResult *result, gpointer user_data)
{
  GtkButton *button = GTK_BUTTON (user_data);
  g_autoptr(GError) error = NULL;
  gboolean ok = spotifygtk_cache_clear_finish (result, &error);
  gtk_button_set_label (button, ok ? "Cache cleared" : "Clear failed");
  gtk_widget_set_tooltip_text (GTK_WIDGET (button),
                               error ? error->message : NULL);
  gtk_widget_set_sensitive (GTK_WIDGET (button), TRUE);
  g_object_unref (button);
  (void) source;
}

static void
on_clear_cache_clicked (GtkButton *button, gpointer user_data)
{
  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  gtk_button_set_label (button, "Clearing…");
  gtk_widget_set_tooltip_text (GTK_WIDGET (button), NULL);
  spotifygtk_cache_clear_async (NULL, on_cache_cleared, g_object_ref (button));
  (void) user_data;
}


/* === Equaliser === */


static void
on_eq_enabled_toggled (GtkSwitch *sw, GParamSpec *pspec, gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_set_eq_enabled (self->settings, gtk_switch_get_active (sw));
  (void) pspec;
}


static void
on_eq_reset_clicked (GtkButton *button, gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_reset_eq (self->settings);

  /* One write, then redraw the curve flat. The graph does not emit for a
   * programmatic set, so this cannot loop back through on_eq_band_changed. */
  if (self->eq_graph)
    spotifygtk_eq_graph_set_gains (self->eq_graph,
                                   spotifygtk_settings_get_eq_gains (self->settings));
  (void) button;
}

static void
on_eq_graph_band_changed (SpotifyGtkEqGraph *graph, guint band, gdouble gain_db,
                          gpointer user_data)
{
  SpotifyGtkSettingsPage *self = user_data;
  spotifygtk_settings_set_eq_band (self->settings, band, gain_db);
  (void) graph;
}

/* A 15-band graphic EQ: an enable switch, a reset, and the response curve
 * itself, dragged directly. The curve replaced a strip of vertical sliders --
 * see eq_graph.c for why showing the summed response beats showing 15
 * independent handle positions. */
static GtkWidget *
build_equalizer (SpotifyGtkSettingsPage *self)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_add_css_class (box, "card");
  gtk_widget_set_margin_top (box, 4);

  GtkWidget *head = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_set_margin_start (head, 16);
  gtk_widget_set_margin_end (head, 16);
  gtk_widget_set_margin_top (head, 12);

  GtkWidget *sw = gtk_switch_new ();
  gtk_switch_set_active (GTK_SWITCH (sw),
                         spotifygtk_settings_get_eq_enabled (self->settings));
  gtk_widget_set_valign (sw, GTK_ALIGN_CENTER);
  g_signal_connect (sw, "notify::active", G_CALLBACK (on_eq_enabled_toggled), self);
  gtk_box_append (GTK_BOX (head), sw);

  GtkWidget *on_label = gtk_label_new ("Enabled");
  gtk_widget_add_css_class (on_label, "normal-text");
  gtk_widget_set_hexpand (on_label, TRUE);
  gtk_label_set_xalign (GTK_LABEL (on_label), 0.0);
  gtk_box_append (GTK_BOX (head), on_label);

  GtkWidget *reset = gtk_button_new_with_label ("Reset");
  gtk_widget_add_css_class (reset, "settings-action");
  g_signal_connect (reset, "clicked", G_CALLBACK (on_eq_reset_clicked), self);
  gtk_box_append (GTK_BOX (head), reset);
  gtk_box_append (GTK_BOX (box), head);

  self->eq_graph = spotifygtk_eq_graph_new ();
  spotifygtk_eq_graph_set_gains (self->eq_graph,
                                 spotifygtk_settings_get_eq_gains (self->settings));
  g_signal_connect (self->eq_graph, "band-changed",
                    G_CALLBACK (on_eq_graph_band_changed), self);
  gtk_widget_set_margin_start (GTK_WIDGET (self->eq_graph), 12);
  gtk_widget_set_margin_end (GTK_WIDGET (self->eq_graph), 12);
  gtk_widget_set_margin_bottom (GTK_WIDGET (self->eq_graph), 12);
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (self->eq_graph));

  return box;
}

/* === Construction === */

static void
spotifygtk_settings_page_init (SpotifyGtkSettingsPage *self)
{
  self->settings = spotifygtk_settings_get_default ();

  gtk_orientable_set_orientation (GTK_ORIENTABLE (self), GTK_ORIENTATION_VERTICAL);
  gtk_widget_set_hexpand (GTK_WIDGET (self), TRUE);
  gtk_widget_set_vexpand (GTK_WIDGET (self), TRUE);

  GtkWidget *scroller = spotifygtk_smooth_scroll_new (GTK_ORIENTATION_VERTICAL);
  gtk_widget_set_vexpand (scroller, TRUE);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroller),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_overlay_scrolling (GTK_SCROLLED_WINDOW (scroller), FALSE);

  GtkWidget *content = gtk_box_new (GTK_ORIENTATION_VERTICAL, 28);
  gtk_widget_set_margin_start (content, 34);
  gtk_widget_set_margin_end (content, 24);
  gtk_widget_set_margin_top (content, 22);
  gtk_widget_set_margin_bottom (content, 24);

  GtkWidget *title = gtk_label_new ("Settings");
  gtk_widget_add_css_class (title, "title-text");
  gtk_label_set_xalign (GTK_LABEL (title), 0.0);
  gtk_box_append (GTK_BOX (content), title);

  /* ── Interface ─────────────────────────────────────────────── */
  GtkWidget *interface_group = build_group ("Interface");
  /* Canonical order on every platform and theme: appearance first, other
   * interface controls next, and the compact keybind manager last. */
  gtk_box_append (GTK_BOX (interface_group), build_theme_selector (self));
  static const gchar * const accents[] = { "Blue", "Orange", NULL };
  GtkWidget *accent = build_dropdown (accents, spotifygtk_settings_get_accent (self->settings), TRUE);
  gtk_box_append (GTK_BOX (interface_group),
    build_row ("Accent color", "Applies throughout the app. Playback indicators stay green.", accent));
  g_signal_connect (accent, "notify::selected", G_CALLBACK (on_accent_changed), self);
  g_signal_connect_object (self->settings, "changed", G_CALLBACK (sync_accent), accent, 0);
  build_presentation_settings (self, interface_group);
  g_signal_connect_object (self->settings, "changed", G_CALLBACK (sync_interface_scale), self, 0);

  /* Preview policy is applied immediately by every artwork surface. */
  static const gchar * const media_modes[] = {
    "Media", "Now playing only", "None", NULL
  };
  SpotifyGtkMediaMode media_mode =
    spotifygtk_settings_get_media_mode (self->settings);
  guint media_selected = media_mode == SPOTIFYGTK_MEDIA_FULL ? 0
                       : media_mode == SPOTIFYGTK_MEDIA_PLAYBACK_ONLY ? 1 : 2;
  GtkWidget *media_dd = build_dropdown (
    media_modes, media_selected, TRUE);
  g_signal_connect (media_dd, "notify::selected", G_CALLBACK (on_media_mode_changed), self);
  gtk_box_append (GTK_BOX (interface_group),
                  build_row ("Previews",
                             "Choose where artwork loads.",
                             media_dd));
  gtk_widget_set_tooltip_text (media_dd,
    "Media: everywhere. Now playing only: player panel and bar. None: no artwork loading.");

  GtkWidget *detail_view = gtk_switch_new ();
  gtk_switch_set_active (GTK_SWITCH (detail_view),
    spotifygtk_settings_get_compact_mode (self->settings));
  g_signal_connect (detail_view, "notify::active",
                    G_CALLBACK (on_detail_view_toggled), self);
  gtk_box_append (GTK_BOX (interface_group),
                  build_row ("Compact mode",
                             "Smaller headers and covers across browsing pages.",
                             detail_view));

  GtkWidget *separate_playlists = gtk_switch_new ();
  gtk_switch_set_active (GTK_SWITCH (separate_playlists),
    spotifygtk_settings_get_show_playlists_separately (self->settings));
  g_signal_connect (separate_playlists, "notify::active",
                    G_CALLBACK (on_separate_playlists_toggled), self);
  gtk_box_append (GTK_BOX (interface_group),
                  build_row ("Show playlists separately",
                             "Keep playlists in the sidebar instead of Library.",
                             separate_playlists));

  GtkWidget *page_crossfade = gtk_switch_new ();
  gtk_switch_set_active (GTK_SWITCH (page_crossfade),
    spotifygtk_settings_get_page_crossfade (self->settings));
  g_signal_connect (page_crossfade, "notify::active",
                    G_CALLBACK (on_page_crossfade_toggled), self);
  gtk_box_append (GTK_BOX (interface_group),
                  build_row ("Page crossfade",
                             "Fade between pages.",
                             page_crossfade));

  GtkWidget *scroll_scale = gtk_scale_new_with_range (
    GTK_ORIENTATION_HORIZONTAL, 0.0, 100.0, 1.0);
  gtk_range_set_value (
    GTK_RANGE (scroll_scale),
    spotifygtk_settings_get_scroll_smoothness (self->settings));
  gtk_scale_set_draw_value (GTK_SCALE (scroll_scale), FALSE);
  gtk_widget_add_css_class (scroll_scale, "scroll-smoothness-scale");
  gtk_widget_set_size_request (scroll_scale, 220, -1);
  gtk_scale_add_mark (GTK_SCALE (scroll_scale), 0.0, GTK_POS_BOTTOM, "Responsive");
  gtk_scale_add_mark (GTK_SCALE (scroll_scale), 100.0, GTK_POS_BOTTOM, "Glide");
  g_signal_connect (scroll_scale, "value-changed",
                    G_CALLBACK (on_scroll_smoothness_changed), self);
  gtk_box_append (GTK_BOX (interface_group),
                  build_row ("Scroll smoothness",
                             "Mouse-wheel glide. Touchpad scrolling is unchanged.",
                             scroll_scale));

  gtk_box_append (GTK_BOX (interface_group), build_row (
    "Keybind manager", NULL, spotifygtk_shortcuts_manager_new ()));
  gtk_box_append (GTK_BOX (content), interface_group);

  /* Local lyric sidecars need no network permission. LRCLIB receives title,
   * artist, album and duration, so make that lookup an explicit opt-in. */
  GtkWidget *lyrics_group = build_group ("Lyrics");
  GtkWidget *online_lyrics = gtk_switch_new ();
  gtk_switch_set_active (GTK_SWITCH (online_lyrics),
    spotifygtk_settings_get_online_lyrics (self->settings));
  g_signal_connect (online_lyrics, "notify::active",
                    G_CALLBACK (on_online_lyrics_toggled), self);
  gtk_box_append (GTK_BOX (lyrics_group),
    build_row ("Online lyrics",
               "Sends title, artist, album and duration to LRCLIB when no local lyrics exist.",
               online_lyrics));
  static const gchar * const lyric_font_options[] = {
    "19 px", "20 px", "22 px", "24 px", "26 px", "28 px", NULL
  };
  GtkWidget *lyrics_font = build_dropdown (
    lyric_font_options,
    lyrics_font_size_index (spotifygtk_settings_get_lyrics_font_size (
      self->settings)), TRUE);
  g_signal_connect (lyrics_font, "notify::selected",
                    G_CALLBACK (on_lyrics_font_size_changed), self);
  gtk_box_append (GTK_BOX (lyrics_group),
    build_row ("Font size",
               "Resize lyrics, including surrounding lines.",
               lyrics_font));
  gtk_box_append (GTK_BOX (content), lyrics_group);

  /* ── Search Settings ──────────────────────────────────────── */
  GtkWidget *search_group = build_group ("Search Settings");
  const gchar *search_modes[] = { "Standard", "Aggressive", "Strict", NULL };
  GtkWidget *aggressive = build_dropdown (
      search_modes, spotifygtk_settings_get_search_mode (self->settings),
      TRUE);
  g_signal_connect (aggressive, "notify::selected",
                    G_CALLBACK (on_aggressive_filtering_toggled), self);
  gtk_box_append (
      GTK_BOX (search_group),
      build_row ("Search relevance",
                 "Spotify order, local ranking, or full query coverage.",
                 aggressive));
  GtkWidget *filters = gtk_button_new_with_label ("Manage filters");
  g_signal_connect (filters, "clicked", G_CALLBACK (on_content_filters), self);
  gtk_box_append (GTK_BOX (search_group),
                  build_row ("Content subscriptions",
                             "Choose external lists and personal exceptions.",
                             filters));
  gtk_box_append (GTK_BOX (content), search_group);

  GtkWidget *home_group = build_group ("Home");
  GtkWidget *customize_home = gtk_button_new_with_label ("Customize Home");
  gtk_widget_add_css_class (customize_home, "settings-action");
  gtk_widget_set_sensitive (customize_home, FALSE);
  gtk_widget_set_tooltip_text (customize_home, "Home customization is planned, but not available yet.");
  gtk_box_append (GTK_BOX (home_group), build_row (
    "Home layout", "Customization coming later.",
    customize_home));
  gtk_box_append (GTK_BOX (content), home_group);

  /* Local folders are scanned off the GTK thread and rendered through the
   * ordinary Library album grid. Keep this near the Library-related controls,
   * not among output-device choices. */
  GtkWidget *local_group = build_group ("Local Files");
#if !HAVE_LOCAL_AV
  gtk_widget_set_sensitive (local_group, FALSE);
  gtk_widget_set_tooltip_text (local_group,
    "Local files require a build with FFmpeg development libraries.");
#endif
  GtkWidget *local_enabled = gtk_switch_new ();
  gtk_switch_set_active (GTK_SWITCH (local_enabled),
    spotifygtk_settings_get_local_files_enabled (self->settings));
  g_signal_connect (local_enabled, "notify::active",
                    G_CALLBACK (on_local_files_toggled), self);
  gtk_box_append (GTK_BOX (local_group),
    build_row ("Show local files",
               "Add music from your folders to Library.", local_enabled));
  GtkWidget *add_folder = gtk_button_new_with_label ("Add folder");
  g_signal_connect (add_folder, "clicked",
                    G_CALLBACK (on_local_directory_add), self);
  gtk_box_append (GTK_BOX (local_group),
    build_row ("Music folders", "Subfolders are included automatically.",
               add_folder));
  self->local_directories_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_start (self->local_directories_box, 16);
  gtk_widget_set_margin_end (self->local_directories_box, 16);
  gtk_box_append (GTK_BOX (local_group), self->local_directories_box);
  refresh_local_directories (self);
  GtkWidget *scan_controls = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  GtkWidget *rescan = gtk_button_new_with_label ("Rescan folders");
  GtkWidget *cancel_scan = gtk_button_new_with_label ("Cancel scan");
  g_signal_connect (rescan, "clicked", G_CALLBACK (rescan_local_files), NULL);
  g_signal_connect (cancel_scan, "clicked", G_CALLBACK (cancel_local_scan),
                    NULL);
  gtk_box_append (GTK_BOX (scan_controls), rescan);
  gtk_box_append (GTK_BOX (scan_controls), cancel_scan);
  gtk_box_append (GTK_BOX (local_group), scan_controls);
  GtkWidget *scan_status = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (scan_status), 0);
  gtk_box_append (GTK_BOX (local_group), scan_status);
  g_signal_connect_object (spotifygtk_local_catalog_get_default (),
                           "scan-progress", G_CALLBACK (local_scan_progress),
                           scan_status, 0);

  gtk_box_append (GTK_BOX (content), local_group);

  /* ── Audio ─────────────────────────────────────────────────── */
  GtkWidget *audio_section = build_group ("Audio");
  GtkWidget *audio_sections = gtk_box_new (GTK_ORIENTATION_VERTICAL, 20);
  gtk_box_append (GTK_BOX (audio_section), audio_sections);
  const SpotifyAudioOptions *audio_options
      = spotifygtk_settings_get_audio_options (self->settings);
  GtkWidget *playback_group = build_subgroup ("Playback");
  const gchar *qualities[]
      = { "96 kbps Vorbis", "160 kbps Vorbis", "320 kbps Vorbis", NULL };
  GtkWidget *quality = build_dropdown (qualities,
                                       audio_options->quality == 96    ? 0
                                       : audio_options->quality == 160 ? 1
                                                                       : 2,
                                       TRUE);
  connect_audio_option (quality, "quality", "notify::selected", self);
  gtk_box_append (GTK_BOX (playback_group),
                  build_row ("Streaming quality",
                             "Applies when the next stream is opened.",
                             quality));
  const gchar *profiles[]
      = { "5 seconds", "30 seconds", "60 seconds", NULL };
  GtkWidget *buffer
      = build_dropdown (profiles,
                        audio_options->buffer_seconds == 5    ? 0
                        : audio_options->buffer_seconds == 30 ? 1
                                                              : 2,
                        TRUE);
  connect_audio_option (buffer, "buffer", "notify::selected", self);
  gtk_box_append (GTK_BOX (playback_group),
                  build_row ("Read-ahead buffer",
                             "Short buffers tolerate less network disruption.",
                             buffer));
  const gchar *normalization_modes[]
      = { "Off", "Track gain", "Album gain", NULL };
  GtkWidget *normalization = build_dropdown (
      normalization_modes, audio_options->normalization, TRUE);
  connect_audio_option (normalization, "normalization", "notify::selected",
                        self);
  gtk_box_append (GTK_BOX (playback_group),
                  build_row ("Spotify normalization",
                             "Uses Spotify's gain and peak metadata. Local "
                             "files retain their original gain.",
                             normalization));
  GtkWidget *crossfade = gtk_spin_button_new_with_range (0, 12, 1);
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (crossfade),
                             audio_options->crossfade_seconds);
  connect_audio_option (crossfade, "crossfade", "notify::value", self);
  gtk_box_append (GTK_BOX (playback_group),
                  build_row ("Crossfade",
                             "Seconds of overlap when the next track is "
                             "buffered. Zero keeps gapless playback.",
                             crossfade));
  gtk_box_append (GTK_BOX (audio_sections), playback_group);
  GtkWidget *audio_group = build_subgroup ("Output");
  const gchar *default_devices[] = { "System default", NULL };
  GtkWidget *devices = build_dropdown (default_devices, 0, TRUE);
  self->output_picker = devices;
  GtkListItemFactory *device_factory = gtk_signal_list_item_factory_new ();
  g_signal_connect (device_factory, "setup", G_CALLBACK (device_label_setup),
                    NULL);
  g_signal_connect (device_factory, "bind", G_CALLBACK (device_label_bind),
                    NULL);
  gtk_drop_down_set_factory (GTK_DROP_DOWN (devices), device_factory);
  g_object_unref (device_factory);
  GtkListItemFactory *device_list_factory = gtk_signal_list_item_factory_new ();
  g_signal_connect (device_list_factory, "setup", G_CALLBACK (device_label_setup),
                    GUINT_TO_POINTER (40));
  g_signal_connect (device_list_factory, "bind", G_CALLBACK (device_label_bind),
                    NULL);
  gtk_drop_down_set_list_factory (GTK_DROP_DOWN (devices), device_list_factory);
  g_object_unref (device_list_factory);
  configure_dropdown_popup (devices, 360);
  g_signal_connect (devices, "notify::selected",
                    G_CALLBACK (on_output_device_selected), NULL);
  gtk_box_append (
      GTK_BOX (audio_group),
      build_row ("Audio device",
                 "Device changes apply at the next track boundary.", devices));
  GtkWidget *device_refresh = gtk_button_new_with_label ("Refresh devices");
  gtk_widget_set_halign (device_refresh, GTK_ALIGN_END);
  gtk_widget_set_margin_end (device_refresh, 16);
  g_signal_connect (device_refresh, "clicked",
                    G_CALLBACK (refresh_output_devices), devices);
  gtk_box_append (GTK_BOX (audio_group), device_refresh);
  g_signal_connect (devices, "map", G_CALLBACK (first_output_devices_map),
                    devices);
  GtkWidget *fallback = gtk_switch_new ();
  gtk_switch_set_active (
      GTK_SWITCH (fallback),
      spotifygtk_settings_get_output_fallback (self->settings));
  g_signal_connect (fallback, "notify::active",
                    G_CALLBACK (on_output_fallback), NULL);
  gtk_box_append (GTK_BOX (audio_group),
                  build_row ("Fallback to system default",
                             "Recover through the default device if the "
                             "selected output becomes unavailable.",
                             fallback));

  static const gchar * const rates[] = { "Default", "44.1 kHz", "48 kHz", "96 kHz",
                                         "192 kHz", "384 kHz", NULL };
  GtkWidget *rate_dd = build_dropdown (rates,
    (guint) spotifygtk_settings_get_sample_rate (self->settings), TRUE);
  g_signal_connect (rate_dd, "notify::selected",
                    G_CALLBACK (on_sample_rate_changed), self);
  gtk_box_append (GTK_BOX (audio_group),
                  build_row ("Sample rate",
                             "Default follows the source. Higher rates do not add detail.",
                             rate_dd));

  static const gchar * const formats[] = { "16-bit", "24-bit", "32-bit", NULL };
  GtkWidget *format_dd = build_dropdown (formats,
    (guint) spotifygtk_settings_get_sample_format (self->settings), TRUE);
  g_signal_connect (format_dd, "notify::selected",
                    G_CALLBACK (on_sample_format_changed), self);
  gtk_box_append (GTK_BOX (audio_group),
                  build_row ("Sample format",
                             "Output bit depth. Spotify decoding remains 16-bit.",
                             format_dd));

  static const gchar * const resamplers[] = { "Polyphase (quality)",
                                             "Linear (fast)", NULL };
  GtkWidget *resampler_dd = build_dropdown (resamplers,
    (guint) spotifygtk_settings_get_resampler_mode (self->settings), TRUE);
  g_signal_connect (resampler_dd, "notify::selected",
                    G_CALLBACK (on_resampler_changed), self);
  gtk_box_append (GTK_BOX (audio_group),
                  build_row ("Resampler",
                             "Quality or speed when converting sample rates.",
                             resampler_dd));

  gtk_box_append (GTK_BOX (audio_sections), audio_group);

  GtkWidget *equalizer_group = build_subgroup ("Equalizer");
  gtk_box_append (GTK_BOX (equalizer_group), build_equalizer (self));
  gtk_box_append (GTK_BOX (audio_sections), equalizer_group);

  GtkWidget *dsp_group = build_subgroup ("Additional DSP");
  GtkWidget *preamp = gtk_spin_button_new_with_range (-24, 6, 0.5);
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (preamp),
                             audio_options->preamp_db);
  connect_audio_option (preamp, "preamp", "notify::value", self);
  gtk_box_append (
      GTK_BOX (dsp_group),
      build_row ("Preamp", "Gain in dB, before the equalizer.", preamp));
  GtkWidget *balance = gtk_spin_button_new_with_range (-1, 1, 0.05);
  gtk_spin_button_set_digits (GTK_SPIN_BUTTON (balance), 2);
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (balance),
                             audio_options->balance);
  connect_audio_option (balance, "balance", "notify::value", self);
  gtk_box_append (
      GTK_BOX (dsp_group),
      build_row ("Stereo balance", "−1 is left, +1 is right.", balance));
  const gchar *dsp_labels[]
      = { "Mono downmix", "Swap left and right", "Clipping protection",
          "Automatic EQ headroom" };
  const gchar *dsp_keys[] = { "mono", "swap", "clipping", "headroom" };
  gboolean dsp_values[]
      = { audio_options->mono, audio_options->swap,
          audio_options->clipping_protection, audio_options->eq_headroom };
  for (guint i = 0; i < G_N_ELEMENTS (dsp_keys); i++)
    {
      GtkWidget *toggle = gtk_switch_new ();
      gtk_switch_set_active (GTK_SWITCH (toggle), dsp_values[i]);
      connect_audio_option (toggle, dsp_keys[i], "notify::active", self);
      gtk_box_append (GTK_BOX (dsp_group),
                      build_row (dsp_labels[i], "", toggle));
    }
  gtk_box_append (GTK_BOX (audio_sections), dsp_group);
  GtkWidget *advanced = build_subgroup ("Advanced and diagnostics");
  GtkWidget *diagnostics = gtk_button_new_with_label ("Audio diagnostics");
  g_signal_connect (diagnostics, "clicked",
                    G_CALLBACK (show_audio_diagnostics), self);
  gtk_box_append (
      GTK_BOX (advanced),
      build_row ("Current audio path",
                 "Source, negotiated output, buffers, and processing.",
                 diagnostics));
  gtk_box_append (GTK_BOX (audio_sections), advanced);
  gtk_box_append (GTK_BOX (content), audio_section);

  /* ── Performance ───────────────────────────────────────────── */
  GtkWidget *perf_group = build_group ("Performance");

  static const gchar * const renderers[] = {
    "Automatic", "Vulkan", "OpenGL", "Cairo (software)", NULL
  };
  GtkWidget *renderer_dd = build_dropdown (
    renderers, spotifygtk_settings_get_renderer (self->settings), TRUE);
  g_signal_connect (renderer_dd, "notify::selected",
                    G_CALLBACK (on_renderer_changed), self);
  gtk_box_append (GTK_BOX (perf_group),
                  build_row ("Renderer",
                             "Graphics backend. Changes require a restart.",
                             renderer_dd));
  gtk_widget_set_tooltip_text (renderer_dd,
    "Automatic lets GTK choose. GSK_RENDERER from the environment takes precedence.");

  build_frame_rate_settings (self, perf_group);

  GtkWidget *cache_switch = gtk_switch_new ();
  gtk_switch_set_active (
    GTK_SWITCH (cache_switch),
    spotifygtk_settings_get_caching_enabled (self->settings));
  g_signal_connect (cache_switch, "notify::active",
                    G_CALLBACK (on_caching_toggled), self);
  gtk_box_append (GTK_BOX (perf_group),
                  build_row ("Caching",
                             "Save artwork and media information on disk.",
                             cache_switch));

  GtkWidget *clear_cache = gtk_button_new_with_label ("Clear cache");
  gtk_widget_add_css_class (clear_cache, "settings-action");
  g_signal_connect (clear_cache, "clicked",
                    G_CALLBACK (on_clear_cache_clicked), self);
  gtk_box_append (GTK_BOX (perf_group),
                  build_row ("Cached data",
                             "Clear saved metadata and artwork.",
                             clear_cache));

  gtk_box_append (GTK_BOX (content), perf_group);

  /* ── Account ───────────────────────────────────────────────── */
  GtkWidget *account_group = build_group ("Account");

  /*
   * Keep the identity, session state and matching account action together.
   *
   * The profile endpoint supplies the display name, canonical id, product
   * tier and avatar. Keep the canonical id visible as the unambiguous account
   * identity even when the display name is shared or later changed.
   */
  GtkWidget *account_card = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 18);
  gtk_widget_add_css_class (account_card, "card");
  gtk_widget_set_margin_top (account_card, 2);
  self->account_avatar = ADW_AVATAR (adw_avatar_new (112, "", FALSE));
  gtk_widget_set_visible (GTK_WIDGET (self->account_avatar), FALSE);
  gtk_widget_set_margin_start (GTK_WIDGET (self->account_avatar), 16);
  gtk_widget_set_margin_top (GTK_WIDGET (self->account_avatar), 16);
  gtk_widget_set_margin_bottom (GTK_WIDGET (self->account_avatar), 16);
  gtk_box_append (GTK_BOX (account_card), GTK_WIDGET (self->account_avatar));

  GtkWidget *identity = gtk_box_new (GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_valign (identity, GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand (identity, TRUE);
  gtk_widget_set_margin_end (identity, 18);
  gtk_widget_set_margin_start (identity, 16);
  gtk_widget_set_margin_top (identity, 16);
  gtk_widget_set_margin_bottom (identity, 16);
  self->account_name = gtk_label_new ("Not signed in");
  gtk_widget_add_css_class (self->account_name, "section-heading");
  gtk_label_set_xalign (GTK_LABEL (self->account_name), 0.0);
  self->account_plan = gtk_label_new ("");
  gtk_widget_add_css_class (self->account_plan, "normal-text");
  gtk_label_set_xalign (GTK_LABEL (self->account_plan), 0.0);
  self->account_id = gtk_label_new ("");
  gtk_widget_add_css_class (self->account_id, "dim-text");
  gtk_label_set_xalign (GTK_LABEL (self->account_id), 0.0);
  gtk_box_append (GTK_BOX (identity), self->account_name);
  gtk_box_append (GTK_BOX (identity), self->account_plan);
  gtk_box_append (GTK_BOX (identity), self->account_id);
  self->account_status = gtk_label_new ("Sign in without stopping local playback.");
  gtk_widget_add_css_class (self->account_status, "dim-text");
  gtk_label_set_xalign (GTK_LABEL (self->account_status), 0.0);
  gtk_label_set_wrap (GTK_LABEL (self->account_status), TRUE);
  gtk_box_append (GTK_BOX (identity), self->account_status);
  gtk_box_append (GTK_BOX (account_card), identity);
  GtkWidget *account_actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_valign (account_actions, GTK_ALIGN_CENTER);
  gtk_widget_set_margin_end (account_actions, 16);

  GtkWidget *login = gtk_button_new_with_label ("Sign in");
  self->account_sign_in = login;
  gtk_widget_add_css_class (login, "settings-action");
  g_signal_connect (login, "clicked", G_CALLBACK (on_sign_in_clicked), self);
  gtk_box_append (GTK_BOX (account_actions), login);

  GtkWidget *logout = gtk_button_new_with_label ("Log out");
  self->account_sign_out = logout;
  gtk_widget_add_css_class (logout, "settings-action");
  gtk_widget_set_visible (logout, FALSE);
  g_signal_connect (logout, "clicked", G_CALLBACK (on_log_out_clicked), self);
  gtk_box_append (GTK_BOX (account_actions), logout);
  gtk_box_append (GTK_BOX (account_card), account_actions);
  gtk_box_append (GTK_BOX (account_group), account_card);
  gtk_box_append (GTK_BOX (content), account_group);

  /* --- About --- */
  GtkWidget *about_group = build_group ("About");

  GtkWidget *about_card = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 18);
  gtk_widget_add_css_class (about_card, "card");
  gtk_widget_set_margin_top (about_card, 2);

  GtkWidget *logo = spotifygtk_app_logo_new (112);
  gtk_widget_set_margin_start (logo, 16);
  gtk_widget_set_margin_top (logo, 16);
  gtk_widget_set_margin_bottom (logo, 16);
  gtk_box_append (GTK_BOX (about_card), logo);

  GtkWidget *details = gtk_box_new (GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_valign (details, GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand (details, TRUE);
  gtk_widget_set_margin_start (details, 16);
  gtk_widget_set_margin_top (details, 16);
  gtk_widget_set_margin_bottom (details, 16);
  g_autofree gchar *since = installed_on ();
  g_autofree gchar *first_run = g_strdup_printf ("First run · %s", since);
  const gchar *lines[] = {
    "SpotifyGTK " APP_VERSION,
    "Native Spotify client for Linux and Windows · GPLv3",
    first_run
  };
  for (guint i = 0; i < G_N_ELEMENTS (lines); i++) {
    GtkWidget *label = gtk_label_new (lines[i]);
    gtk_widget_add_css_class (label, i == 0 ? "section-heading" : "dim-text");
    gtk_label_set_xalign (GTK_LABEL (label), 0);
    gtk_label_set_wrap (GTK_LABEL (label), TRUE);
    gtk_box_append (GTK_BOX (details), label);
  }
  gtk_box_append (GTK_BOX (about_card), details);

  GtkWidget *repo = gtk_link_button_new_with_label (REPO_URL, "Open on GitHub");
  gtk_widget_add_css_class (repo, "settings-action");
  gtk_widget_set_valign (repo, GTK_ALIGN_CENTER);
  gtk_widget_set_margin_end (repo, 16);
  gtk_box_append (GTK_BOX (about_card), repo);
  gtk_box_append (GTK_BOX (about_group), about_card);
  gtk_box_append (GTK_BOX (content), about_group);

  /* Settings contain aspect-ratio previews. Use their natural height when
   * scrolling, rather than compressing every image to its tiny minimum. */
  GtkWidget *viewport = gtk_viewport_new (NULL, NULL);
  gtk_scrollable_set_vscroll_policy (GTK_SCROLLABLE (viewport), GTK_SCROLL_NATURAL);
  gtk_viewport_set_child (GTK_VIEWPORT (viewport), content);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroller), viewport);
  gtk_box_append (GTK_BOX (self), scroller);
}

void
spotifygtk_settings_page_set_account (SpotifyGtkSettingsPage *self,
                                      const gchar            *username)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS_PAGE (self));
  if (!self->account_name)
    return;
  self->account_generation++;
  gtk_label_set_text (GTK_LABEL (self->account_name),
                      (username && *username) ? username : "Not signed in");
  if (self->account_sign_in)
    gtk_widget_set_visible (self->account_sign_in, !username || !*username);
  if (self->account_sign_out)
    gtk_widget_set_visible (self->account_sign_out, username && *username);
  if (self->account_id)
    gtk_label_set_text (GTK_LABEL (self->account_id),
                        (username && *username) ? username : "");
  gtk_label_set_text (GTK_LABEL (self->account_status), username && *username
    ? "Signed in" : "Sign in without stopping local playback.");
  if (!username || !*username) {
    gtk_widget_set_visible (self->account_plan, FALSE);
    adw_avatar_set_custom_image (self->account_avatar, NULL);
    gtk_widget_set_visible (GTK_WIDGET (self->account_avatar), FALSE);
  }
}

void
spotifygtk_settings_page_set_account_profile (
  SpotifyGtkSettingsPage *self, const gchar *display_name,
  const gchar *canonical_id, const gchar *product, const gchar *avatar_id)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS_PAGE (self));
  const gchar *name = display_name && *display_name ? display_name : canonical_id;
  self->account_generation++;
  gtk_label_set_text (GTK_LABEL (self->account_name), name ? name : "Not signed in");
  gtk_label_set_text (GTK_LABEL (self->account_id), canonical_id ? canonical_id : "");
  g_autofree gchar *plan = product && *product
    ? g_strdup_printf ("%c%s plan", g_ascii_toupper (*product), product + 1) : NULL;
  gtk_label_set_text (GTK_LABEL (self->account_plan), plan ? plan : "");
  gtk_widget_set_visible (self->account_plan, plan != NULL);
  gtk_widget_set_visible (self->account_id,
                          canonical_id && *canonical_id &&
                          g_strcmp0 (canonical_id, name) != 0);
  adw_avatar_set_custom_image (self->account_avatar, NULL);
  gtk_widget_set_visible (GTK_WIDGET (self->account_avatar), FALSE);
  AccountAvatarLoad *load = g_new0 (AccountAvatarLoad, 1);
  g_weak_ref_init (&load->page, self);
  load->generation = self->account_generation;
  spotifygtk_cover_load (avatar_id, 224, NULL, on_account_avatar_loaded, load);
}

SpotifyGtkSettingsPage *
spotifygtk_settings_page_new (void)
{
  return g_object_new (SPOTIFYGTK_TYPE_SETTINGS_PAGE, NULL);
}

void
spotifygtk_settings_page_focus_output (SpotifyGtkSettingsPage *self)
{
  gtk_widget_grab_focus (self->output_picker);
  refresh_output_devices (NULL, self->output_picker);
}
