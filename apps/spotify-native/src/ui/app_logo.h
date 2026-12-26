#pragma once

#include <gtk/gtk.h>

static inline void
spotifygtk_app_logo_map (GtkImage *logo, gpointer user_data)
{
  gtk_image_set_from_resource (logo, "/com/github/spotifygtk/SpotifyNative/startup.png");
  (void) user_data;
}

/* Both the login gate and Settings stay alive while hidden. Reserve the
 * requested space up front and release the decoded artwork on unmap. */
static inline GtkWidget *
spotifygtk_app_logo_new (int size)
{
  GtkWidget *logo = gtk_image_new ();
  gtk_image_set_pixel_size (GTK_IMAGE (logo), size);
  gtk_widget_set_halign (logo, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (logo, GTK_ALIGN_CENTER);
  g_signal_connect (logo, "map", G_CALLBACK (spotifygtk_app_logo_map), NULL);
  g_signal_connect (logo, "unmap", G_CALLBACK (gtk_image_clear), NULL);
  return logo;
}
