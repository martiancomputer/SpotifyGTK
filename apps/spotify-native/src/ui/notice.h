#pragma once

#include <gtk/gtk.h>

/* An inline status with a single, context-specific action. Its owner is
 * responsible for checking the current operation before acting on it. */
typedef enum {
  NOTICE_INFO, NOTICE_SUCCESS, NOTICE_WARNING, NOTICE_ERROR
} NoticeKind;

typedef struct {
  GtkWidget *box, *action;
  GtkImage *icon;
  GtkLabel *heading, *body;
  guint expiry;
} SpotifyGtkNotice;

static inline void
notice_hide (SpotifyGtkNotice *n)
{
  g_clear_handle_id (&n->expiry, g_source_remove);
  gtk_widget_set_visible (n->box, FALSE);
}

static inline void
notice_destroy (gpointer data)
{
  SpotifyGtkNotice *n = data;
  g_clear_handle_id (&n->expiry, g_source_remove);
  g_free (n);
}

static inline gboolean
notice_expire (gpointer data)
{
  SpotifyGtkNotice *n = data;
  n->expiry = 0;
  notice_hide (n);
  return G_SOURCE_REMOVE;
}

static inline SpotifyGtkNotice *
notice_new (GCallback activate, gpointer owner)
{
  SpotifyGtkNotice *n = g_new0 (SpotifyGtkNotice, 1);
  n->box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  g_object_set_data_full (G_OBJECT (n->box), "spotifygtk-notice", n, notice_destroy);
  gtk_widget_add_css_class (n->box, "notice");
  gtk_widget_set_visible (n->box, FALSE);
  n->icon = GTK_IMAGE (gtk_image_new ());
  gtk_image_set_pixel_size (n->icon, 21);
  gtk_widget_add_css_class (GTK_WIDGET (n->icon), "notice-icon");
  gtk_box_append (GTK_BOX (n->box), GTK_WIDGET (n->icon));

  GtkWidget *copy = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_hexpand (copy, TRUE);
  gtk_widget_set_valign (copy, GTK_ALIGN_CENTER);
  n->heading = GTK_LABEL (gtk_label_new (NULL));
  n->body = GTK_LABEL (gtk_label_new (NULL));
  gtk_widget_add_css_class (GTK_WIDGET (n->heading), "notice-heading");
  gtk_widget_add_css_class (GTK_WIDGET (n->body), "notice-detail");
  GtkLabel *labels[] = { n->heading, n->body };
  for (guint i = 0; i < G_N_ELEMENTS (labels); i++) {
    gtk_label_set_wrap (labels[i], TRUE);
    gtk_label_set_wrap_mode (labels[i], PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars (labels[i], 54);
    gtk_label_set_ellipsize (labels[i], PANGO_ELLIPSIZE_END);
    gtk_label_set_lines (labels[i], 3);
    gtk_label_set_xalign (labels[i], 0);
    gtk_box_append (GTK_BOX (copy), GTK_WIDGET (labels[i]));
  }
  gtk_box_append (GTK_BOX (n->box), copy);

  n->action = gtk_button_new ();
  gtk_widget_set_valign (n->action, GTK_ALIGN_CENTER);
  if (activate) g_signal_connect_object (n->action, "clicked", activate, owner, 0);
  gtk_box_append (GTK_BOX (n->box), n->action);
  GtkWidget *close = gtk_button_new_from_icon_name ("spotifygtk-close-symbolic");
  gtk_widget_add_css_class (close, "flat");
  gtk_widget_set_valign (close, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (close, "Dismiss");
  g_signal_connect_swapped (close, "clicked", G_CALLBACK (notice_hide), n);
  gtk_box_append (GTK_BOX (n->box), close);
  return n;
}

static inline void
notice_show (SpotifyGtkNotice *n, NoticeKind kind, const gchar *icon,
             const gchar *title, const gchar *detail, const gchar *action)
{
  static const gchar *const styles[] = { "information", "positive", "caution", "failure" };
  static const gchar *const defaults[] = {
    "spotifygtk-info-symbolic", "spotifygtk-success-symbolic",
    "spotifygtk-warning-symbolic", "spotifygtk-error-symbolic"
  };
  g_clear_handle_id (&n->expiry, g_source_remove);
  for (guint i = 0; i < G_N_ELEMENTS (styles); i++)
    gtk_widget_remove_css_class (n->box, styles[i]);
  gtk_widget_add_css_class (n->box, styles[kind]);
  gtk_image_set_from_icon_name (n->icon, icon ? icon : defaults[kind]);
  gtk_label_set_text (n->heading, title);
  gtk_widget_set_tooltip_text (GTK_WIDGET (n->heading), title);
  gtk_widget_set_tooltip_text (GTK_WIDGET (n->body), detail);
  gtk_label_set_text (n->body, detail ? detail : "");
  gtk_widget_set_visible (GTK_WIDGET (n->body), detail && *detail);
  if (action) gtk_button_set_label (GTK_BUTTON (n->action), action);
  gtk_widget_set_visible (n->action, action != NULL);
  gtk_widget_set_visible (n->box, TRUE);
#if GTK_CHECK_VERSION(4,14,0)
  if (gtk_widget_get_mapped (n->box)) {
    g_autofree gchar *announcement = g_strjoin (" ", title, detail, NULL);
    gtk_accessible_announce (GTK_ACCESSIBLE (n->box), announcement,
                             GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
  }
#endif
  if (kind == NOTICE_SUCCESS)
    n->expiry = g_timeout_add_seconds (3, notice_expire, n);
}
