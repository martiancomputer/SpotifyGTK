/*
 * settings_page.h — Settings page.
 *
 * Interface, Search, Audio, Performance, User and Account groups. Live
 * controls persist through SpotifyGtkSettings; intentionally unavailable
 * output formats remain insensitive and explain the missing engine support.
 */

#pragma once

#include <adwaita.h>

G_BEGIN_DECLS

#define SPOTIFYGTK_TYPE_SETTINGS_PAGE (spotifygtk_settings_page_get_type ())
G_DECLARE_FINAL_TYPE (SpotifyGtkSettingsPage, spotifygtk_settings_page,
                      SPOTIFYGTK, SETTINGS_PAGE, GtkBox)

SpotifyGtkSettingsPage *spotifygtk_settings_page_new (void);

/* Show who is signed in, above the button that signs them out. */
void spotifygtk_settings_page_set_account (SpotifyGtkSettingsPage *self,
                                           const gchar            *username);
void spotifygtk_settings_page_set_account_profile (
  SpotifyGtkSettingsPage *self, const gchar *display_name,
  const gchar *canonical_id, const gchar *product, const gchar *avatar_id);

/* Signals: "log-out", "sign-in". The window owns the auth lifecycle. */

void spotifygtk_settings_page_focus_output (SpotifyGtkSettingsPage *self);

G_END_DECLS
