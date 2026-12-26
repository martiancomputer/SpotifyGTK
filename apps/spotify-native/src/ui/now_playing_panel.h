/*
 * now_playing_panel.h — Right-side Now Playing panel matching the mockup.
 *
 * 300px wide, dark theme (#202225), with:
 * - "Now Playing" header with collapse button
 * - Album art (220x220)
 * - Track title, artist, album
 * - Queue list below
 */

#pragma once

#include <adwaita.h>
#include <json-glib/json-glib.h>

#include "spotify/session.h"

G_BEGIN_DECLS

#define SPOTIFYGTK_TYPE_NOW_PLAYING_PANEL (spotifygtk_now_playing_panel_get_type ())
G_DECLARE_FINAL_TYPE (SpotifyGtkNowPlayingPanel, spotifygtk_now_playing_panel,
                      SPOTIFYGTK, NOW_PLAYING_PANEL, GtkBox)

SpotifyGtkNowPlayingPanel *spotifygtk_now_playing_panel_new (void);
void spotifygtk_now_playing_panel_show_view (SpotifyGtkNowPlayingPanel *self, gboolean lyrics);
gboolean spotifygtk_now_playing_panel_is_lyrics (SpotifyGtkNowPlayingPanel *self);

/* Update displayed information */
void spotifygtk_now_playing_panel_set_track (SpotifyGtkNowPlayingPanel *self,
                                             const gchar *track_name,
                                             const gchar *artist,
                                             const gchar *album);
void spotifygtk_now_playing_panel_set_album_art (SpotifyGtkNowPlayingPanel *self,
                                                 const gchar *image_path);
/* Emits context-requested (uri, title, kind) for internal artist/album links. */
void spotifygtk_now_playing_panel_set_navigation_track (SpotifyGtkNowPlayingPanel *self,
                                                       const SpotifyNativeTrack *track);
void spotifygtk_now_playing_panel_set_playing (SpotifyGtkNowPlayingPanel *self,
                                               gboolean is_playing);
void spotifygtk_now_playing_panel_set_progress (SpotifyGtkNowPlayingPanel *self,
                                                gint64 position_ms,
                                                gint64 duration_ms);

/* Set the audible track used for lyric lookup. Lookup is asynchronous, only
 * on track changes; position updates merely select an already parsed line. */
void spotifygtk_now_playing_panel_set_lyrics_track (SpotifyGtkNowPlayingPanel *self,
                                                    const SpotifyNativeTrack  *track);

/* Queue */
void spotifygtk_now_playing_panel_set_queue (SpotifyGtkNowPlayingPanel *self,
                                             JsonArray *tracks);

/* Render the "Next Up" list from native tracks (the window's play-context
 * tail plus any user-queued tracks). Pass NULL or an empty array to clear it.
 * Reordering emits queue-move (from, to) for the owner to apply to playback.
 * The view only stores display strings, not borrowed playback tracks. */
void spotifygtk_now_playing_panel_set_native_queue (SpotifyGtkNowPlayingPanel *self,
                                                    GPtrArray *tracks);

void spotifygtk_now_playing_panel_set_cover (SpotifyGtkNowPlayingPanel *self, const gchar *cover_id);

G_END_DECLS
