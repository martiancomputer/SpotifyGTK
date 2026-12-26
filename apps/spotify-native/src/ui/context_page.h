/*
 * context_page.h — A generic "resolved context" page (album or artist).
 *
 * "Go to Album" and "Go to Artist" both end at the same place: a URI handed
 * to /context-resolve, which comes back as an ordered track list — exactly
 * what the search and liked-songs pages already render. Rather than two
 * near-identical pages, this one loads any spotify:album:<id> or
 * spotify:artist:<id> (or, in principle, playlist) URI and shows its tracks,
 * with a header naming what was opened.
 *
 * Artist note: /context-resolve on an artist URI returns a *playback context*
 * for that artist, not a curated discography — the same caveat search carries.
 * It is still the artist's tracks, which is what "Go to Artist" promises here.
 */

#pragma once

#include <adwaita.h>

#include "spotify/session.h"
#include "track_list.h"
#include "device_playlists.h"

G_BEGIN_DECLS

#define SPOTIFYGTK_TYPE_CONTEXT_PAGE (spotifygtk_context_page_get_type ())
G_DECLARE_FINAL_TYPE (SpotifyGtkContextPage, spotifygtk_context_page,
                      SPOTIFYGTK, CONTEXT_PAGE, GtkBox)

SpotifyGtkContextPage *spotifygtk_context_page_new (void);
void spotifygtk_context_page_set_device_playlists (
  SpotifyGtkContextPage *self, SpotifyGtkDevicePlaylists *playlists);

void spotifygtk_context_page_set_session (SpotifyGtkContextPage *self,
                                          SpotifyNativeSession  *session);
/* Drop visited Spotify metadata when the user explicitly clears Spotify cache. */
void spotifygtk_context_page_clear_spotify_cache (SpotifyGtkContextPage *self);

/* Load `uri` and render its tracks. `title` is the album/artist name shown
 * large; `kind` is the small label above it ("Album", "Artist"). Re-loading
 * the same URI that is already shown is a no-op. */
/* The anchor belongs to the active compact or expanded header. */
typedef void (*SpotifyGtkContextActionFunc) (GtkWidget *anchor,
                                             const gchar *uri,
                                             const gchar *kind,
                                             gpointer     user_data);

void spotifygtk_context_page_set_action_handler (SpotifyGtkContextPage      *self,
                                                 SpotifyGtkContextActionFunc fn,
                                                 gpointer                    user_data);

/* Albums use a text button. Editable playlists use the overflow menu. */
void spotifygtk_context_page_set_action (SpotifyGtkContextPage *self,
                                         const gchar *label, gboolean visible,
                                         gboolean playlist_menu);

void spotifygtk_context_page_load (SpotifyGtkContextPage *self,
                                   const gchar           *uri,
                                   const gchar           *title,
                                   const gchar           *kind,
                                   const gchar           *cover_id,
                                   GdkTexture            *preview);

const gchar *spotifygtk_context_page_title (SpotifyGtkContextPage *self);
void spotifygtk_context_page_update_title (SpotifyGtkContextPage *self, const gchar *uri,
                                           const gchar *name);
GtkWidget *spotifygtk_context_page_playlist_thumbnail (SpotifyGtkContextPage *self);
void spotifygtk_context_page_position_notice (SpotifyGtkContextPage *self, GtkWidget *notice);
void spotifygtk_context_page_refresh_playlist (SpotifyGtkContextPage *self);
void spotifygtk_context_page_playlist_changed (SpotifyGtkContextPage *self, const gchar *uri);

/* Confirmed server append. Invalidates this URI's browsing snapshot and updates
 * its displayed rows without rebuilding the list. Disk revision invalidation
 * belongs to the operation completion, even if this page no longer exists. */
void spotifygtk_context_page_playlist_track_added (
    SpotifyGtkContextPage *self, const gchar *uri,
    const SpotifyNativeTrack *track);

/* Inner track list, so the window wires play-context and the row context menu
 * to it exactly as it does for search and liked songs. */
SpotifyGtkTrackList *spotifygtk_context_page_get_list (SpotifyGtkContextPage *self);

/* Mirror of the other pages, so the playing indicator follows across here. */
void spotifygtk_context_page_set_playing_uri (SpotifyGtkContextPage *self,
                                              const gchar *uri,
                                              gboolean playing);

/* Signals:
 * - loading-changed (gboolean loading)
 * - play-requested () — play the first track in the visible context
 */

void spotifygtk_context_page_update_artwork (SpotifyGtkContextPage *self, const gchar *uri, const gchar *cover);

G_END_DECLS
