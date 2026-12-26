/*
 * session.h — A long-lived authenticated Spotify session for the UI.
 *
 * WHY THIS EXISTS
 *
 * The client-token → login5 → spclient auth-relay works, but until now it
 * only existed inside main.c's one-shot playback pipeline: built at the
 * start of a playback attempt and torn down at the end. A UI needs the
 * opposite lifetime — sign in once, then answer many catalog queries — so
 * this holds the same chain open and serves requests against it.
 *
 * It is written against the existing public modules (ap.h, clienttoken.h,
 * login5.h, spclient.h) rather than by refactoring main.c, so the proven
 * playback harness is untouched by any of this.
 *
 * THREADING
 *
 * The session owns a worker thread running its own GMainContext, for the
 * same reason run_live_test() does: AP, libsoup and timeout sources must
 * never acquire GTK's default context and dispatch protocol callbacks on
 * the UI thread.
 *
 * The public API is main-thread-facing. Requests are handed to the worker
 * internally; results come back on the context the request was made from,
 * via GTask, so callers write ordinary async GIO code and never see the
 * worker.
 *
 * WHAT A CATALOG QUERY ACTUALLY COSTS
 *
 * Two round trips, because /context-resolve returns bare track URIs and
 * nothing else — no titles, no artists (confirmed live: ContextTrack has
 * only a `uri` field). load_tracks() does both halves: resolve the context,
 * then batch-resolve the URIs to display metadata in a single second
 * request. Callers should not try to assemble this themselves.
 */

#pragma once

#include <gio/gio.h>
#include <glib-object.h>
#include "mercury.h"
#include "spclient.h"
#include "home_feed.h"

G_BEGIN_DECLS

typedef enum {
  SPOTIFYGTK_SESSION_IDLE,
  SPOTIFYGTK_SESSION_CONNECTING,
  SPOTIFYGTK_SESSION_READY,
  SPOTIFYGTK_SESSION_FAILED,
} SpotifyNativeSessionState;

/* One renderable track. Owns its strings; free with
 * spotifygtk_native_track_free(). A NULL name/artists/album means the
 * server did not supply one — rendering a placeholder is the UI's call. */
typedef struct {
  gchar   *uri;
  gchar   *name;
  gchar   *artists;      /* ", "-joined */
  gchar   *album;
  gint64   duration_ms;
  gint64   liked_at;     /* seconds since epoch; 0 if not known */
  guint    device_index; /* playlist storage index + 1; 0 for server rows */
  gboolean is_explicit;
  gchar   *cover_id;       /* hex Image.file_id, widest variant; NULL if no art */
  /* Narrowest variant of the same art. A row thumbnail is 96px; fetching the
   * 640px original for it cost 112 KB a row. */
  gchar   *cover_id_small;
  gchar   *album_uri;    /* spotify:album:<id>;  NULL if unknown */
  gchar   *artist_uri;   /* spotify:artist:<id> (primary); NULL if unknown */
  GVariant *artist_credits; /* shared immutable a(ss): ordered (name, URI) pairs */
  gint     release_year; /* from the album; 0 when unknown */
  /* Optional section-boundary annotation in a flattened page input. The
   * track list extracts a separate non-playable heading and strips this
   * grouping from playable row metadata before activation or snapshots. */
  gchar   *section_title;
  gchar   *section_detail;
} SpotifyNativeTrack;

void spotifygtk_native_track_free (SpotifyNativeTrack *track);

/* Deep copy; free the result with spotifygtk_native_track_free(). NULL in,
 * NULL out. The UI keeps its own play-context and queue copies of tracks,
 * whose lifetimes are independent of the GPtrArray a load returned. */
SpotifyNativeTrack *spotifygtk_native_track_copy (const SpotifyNativeTrack *track);

#define SPOTIFYGTK_TYPE_NATIVE_SESSION (spotifygtk_native_session_get_type ())
G_DECLARE_FINAL_TYPE (SpotifyNativeSession, spotifygtk_native_session,
                      SPOTIFYGTK, NATIVE_SESSION, GObject)

SpotifyNativeSession *spotifygtk_native_session_new (void);

/*
 * Begin signing in. Returns immediately; watch "state-changed".
 * Calling this while already connecting or ready is a no-op.
 * After logout or failure, reuses the worker with fresh stored credentials.
 */
void spotifygtk_native_session_start (SpotifyNativeSession *self);

/*
 * Tell Spotify Connect what this device is playing.
 *
 * An active device that reports nothing playing is dropped, so this has to be
 * called when playback starts, stops or moves -- not only on a timer.
 */
/* Whether the server's last answer named this device the active one. A device
 * that has been refused should not be taking orders about what to play. */
gboolean spotifygtk_native_session_connect_is_active (SpotifyNativeSession *self);
/* Local output gain to advertise to controllers; does not change ownership. */
void spotifygtk_native_session_set_connect_volume (SpotifyNativeSession *self, guint percent);

/* A Spotify Connect output available to the signed-in account. */
typedef struct _SpotifyNativeConnectDevice {
  gchar *id;
  gchar *name;
  gchar *type;
  gboolean active;
  gboolean restricted;
  gboolean local;
  gint volume_percent; /* -1 when absent from the device snapshot */
} SpotifyNativeConnectDevice;

void spotifygtk_native_connect_device_free (SpotifyNativeConnectDevice *device);

typedef struct {
  gchar *device_id;
  gchar *track_uri;
  gchar *context_uri;
  gint64 position_ms;
  gint64 duration_ms;
  gint64 observed_at_ms;
  gboolean remote;
  gboolean playing;
  gint volume_percent;
} SpotifyNativeConnectPlayback;
void spotifygtk_native_connect_playback_free (SpotifyNativeConnectPlayback *playback);
SpotifyNativeConnectPlayback *spotifygtk_native_session_dup_connect_playback (SpotifyNativeSession *self);
gboolean spotifygtk_native_session_is_remote_playback (SpotifyNativeSession *self);
void spotifygtk_native_session_control_device (SpotifyNativeSession *self,
  const gchar *endpoint, gint64 value, const gchar *track_uri,
  GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data);
gboolean spotifygtk_native_session_control_device_finish (SpotifyNativeSession *self,
  GAsyncResult *result, GError **error);

/* These use the authenticated native Connect session, not the public Web API.
 * Network work is dispatched on the session worker, not the GTK thread.
 * Device-list finish returns a GPtrArray of SpotifyNativeConnectDevice* with
 * a free func set. */
void spotifygtk_native_session_get_connect_devices (
  SpotifyNativeSession *self, GCancellable *cancellable,
  GAsyncReadyCallback callback, gpointer user_data);
/* Owned snapshot; NULL before the first cluster arrives. */
GPtrArray *spotifygtk_native_session_dup_connect_devices (SpotifyNativeSession *self);
GPtrArray *spotifygtk_native_session_get_connect_devices_finish (
  SpotifyNativeSession *self, GAsyncResult *result, GError **error);
void spotifygtk_native_session_transfer_to_device (
  SpotifyNativeSession *self, const gchar *device_id,
  GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data);
gboolean spotifygtk_native_session_transfer_to_device_finish (
  SpotifyNativeSession *self, GAsyncResult *result, GError **error);

void spotifygtk_native_session_report_playback (SpotifyNativeSession *self,
                                                const gchar *track_uri,
                                                const gchar *context_uri,
                                                gint64 position_ms,
                                                gboolean playing,
                                                guint shuffle_mode);

/*
 * Drop the connection and sign in again.
 *
 * Unlike start(), this also replaces an already connecting or ready transport.
 */
void spotifygtk_native_session_reconnect (SpotifyNativeSession *self);
/* Disconnect account transport without destroying cached page models. The
 * worker remains available for a later explicit sign-in. */
void spotifygtk_native_session_disconnect (SpotifyNativeSession *self);

/* Stop delivering already-queued request/subscription callbacks to the UI.
 * Call this before disconnecting a window from the session during teardown. */
void spotifygtk_native_session_cancel_callbacks (SpotifyNativeSession *self);

gboolean spotifygtk_native_session_auth_failed (SpotifyNativeSession *self);
SpotifyNativeSessionState spotifygtk_native_session_get_state (SpotifyNativeSession *self);

/* Canonical username from APWelcome. NULL until the session is READY.
 * Returns a copy — the worker thread owns the original. */
gchar *spotifygtk_native_session_dup_username (SpotifyNativeSession *self);

void spotifygtk_native_session_load_home (SpotifyNativeSession *self,
                                          GCancellable *cancellable,
                                          GAsyncReadyCallback callback,
                                          gpointer user_data);
SpotifyHomeFeed *spotifygtk_native_session_load_home_finish (
  SpotifyNativeSession *self, GAsyncResult *result, GError **error);
/* Bounded, display-only cached Home for immediate startup/offline browsing. */
SpotifyHomeFeed *spotifygtk_native_session_get_cached_home (SpotifyNativeSession *self);

typedef void (*SpotifyNativeUserProfileFunc) (const gchar *display_name,
                                              const gchar *canonical_id,
                                              const gchar *product,
                                              const gchar *avatar_id,
                                              gpointer user_data);
void spotifygtk_native_session_get_user_profile (
  SpotifyNativeSession *self, SpotifyNativeUserProfileFunc callback,
  gpointer user_data);

/* Build the liked-songs context URI for the signed-in user, or NULL if
 * the session is not READY yet. */
gchar *spotifygtk_native_session_dup_collection_uri (SpotifyNativeSession *self);

/*
 * Mercury on this session's AP connection, created by the worker at sign-in.
 *
 * The engine builds its own for the duration of a track, which meant anything
 * needing Mercury -- reading Liked Songs, writing one -- could not happen until
 * something had played. This one exists from sign-in.
 *
 * NULL before the session is READY. Owned by the session.
 */
SpotifyMercury *spotifygtk_native_session_get_mercury (SpotifyNativeSession *self);

/*
 * Resolve a context URI to renderable tracks (both round trips).
 *
 * `context_uri` accepts anything /context-resolve takes: a search URI
 * from spotifygtk_spclient_build_search_uri(), a collection URI, or a
 * playlist/album/artist URI.
 *
 * `max_tracks` caps how many URIs are resolved to metadata. This is not
 * optional politeness: a real library is thousands of tracks and a single
 * batch that large is rejected by the server. 0 means "use the default".
 *
 * Finish returns a GPtrArray of SpotifyNativeTrack* with a free func set;
 * unref it when done.
 */
void spotifygtk_native_session_load_tracks (SpotifyNativeSession *self,
                                            const gchar          *context_uri,
                                            guint                 max_tracks,
                                            GCancellable         *cancellable,
                                            GAsyncReadyCallback   callback,
                                            gpointer              user_data);

/* Resolve display metadata for an already-ordered list of track URIs. Connect
 * transfers use this path because their order may contain server-injected
 * Smart Shuffle recommendations that context-resolve would discard. */
void spotifygtk_native_session_load_track_uris (SpotifyNativeSession *self,
                                                const gchar *const   *track_uris,
                                                guint                n_track_uris,
                                                GCancellable        *cancellable,
                                                GAsyncReadyCallback  callback,
                                                gpointer             user_data);

GPtrArray *spotifygtk_native_session_load_tracks_finish (SpotifyNativeSession *self,
                                                         GAsyncResult         *result,
                                                         GError              **error);

/* Optional playlist search, independent of the main track request. */
void spotifygtk_native_session_search_playlists (SpotifyNativeSession *self,
                                                 const gchar *query,
                                                 GCancellable *cancellable,
                                                 GAsyncReadyCallback callback,
                                                 gpointer user_data);
JsonNode *spotifygtk_native_session_search_playlists_finish (
  SpotifyNativeSession *self, GAsyncResult *result, GError **error);

/* One release, with its tracks. Free with spotifygtk_native_release_free(). */
typedef struct {
  gchar               *uri;
  gchar               *name;
  gint                 year;
  SpotifyAlbumType     type;    /* exact -- from Album.type, not guessed */
  SpotifyReleaseGroup  group;
  gchar               *cover_id;
  GPtrArray           *tracks;  /* SpotifyNativeTrack*, in running order */
  /* Library search retains folded song titles and credits after resolving track IDs. */
  GPtrArray           *track_uris;
  gchar               *search_terms;
  guint32              track_signature;
} SpotifyNativeRelease;

void spotifygtk_native_release_free (SpotifyNativeRelease *release);

/*
 * Metadata for albums the caller already has URIs for -- name, year, cover.
 * Batched requests return track IDs without full playback records.
 *
 * For the library's saved albums, which come out of the collection rather than
 * out of any artist.
 */
void spotifygtk_native_session_load_albums (SpotifyNativeSession *self,
                                            const gchar *const   *uris,
                                            guint                 n_uris,
                                            GCancellable         *cancellable,
                                            GAsyncReadyCallback   callback,
                                            gpointer              user_data);

GPtrArray *spotifygtk_native_session_load_albums_finish (SpotifyNativeSession *self,
                                                         GAsyncResult         *result,
                                                         GError              **error);

/*
 * The artist's whole discography, with every track of every release.
 *
 * Three requests, whatever the size of the catalogue: ARTIST_V4 for the
 * release URIs and their groups, ALBUM_V4 for names, years, types, covers and
 * track URIs, then the ordinary track batch for names and durations. Each of
 * the last two is chunked; the artist call is a single entity.
 *
 * This replaces deriving releases from a resolve of the artist context. That
 * resolve returns the artist's most-played tracks, so the releases it implied
 * were only the ones those tracks happened to sit on, and each showed only the
 * tracks that appeared -- one or two of a ten-track album. Nothing about that
 * was fixable by asking for more tracks; it is the wrong question to the wrong
 * endpoint.
 *
 * Finish returns a GPtrArray of SpotifyNativeRelease* with a free func set.
 */
void spotifygtk_native_session_load_discography (SpotifyNativeSession *self,
                                                 const gchar          *artist_uri,
                                                 GCancellable         *cancellable,
                                                 GAsyncReadyCallback   callback,
                                                 gpointer              user_data);

GPtrArray *spotifygtk_native_session_load_discography_finish (SpotifyNativeSession *self,
                                                              GAsyncResult         *result,
                                                              GError              **error);

/*
 * The artist page's wide banner image id, falling back to the portrait when
 * the artist has not published a banner.
 *
 * A track carries its album's cover and nothing else, so this is the only way
 * to show the artist rather than one of their releases. Runs on the session's
 * worker like every other request here; the callback arrives on the caller's
 * context. `cover_id` is NULL when the artist has no portrait.
 */
typedef void (*SpotifyNativeArtistImageFunc) (const gchar *cover_id,
                                              gpointer     user_data);
typedef void (*SpotifyNativeArtistIdentityFunc) (const gchar *name,
                                                 const gchar *cover_id,
                                                 gpointer     user_data);

void spotifygtk_native_session_get_artist_image (SpotifyNativeSession *self,
                                                 const gchar          *artist_uri,
                                                 SpotifyNativeArtistImageFunc callback,
                                                 gpointer              user_data);

/* The artist's profile/avatar image id. Unlike get_artist_image(), this never
 * substitutes the wide headerImage used by the artist-page hero. */
void spotifygtk_native_session_get_artist_portrait (SpotifyNativeSession *self,
                                                    const gchar          *artist_uri,
                                                    SpotifyNativeArtistImageFunc callback,
                                                    gpointer              user_data);

/* Authoritative Artist.name and profile image from the same ARTIST_V4
 * entity. This deliberately refreshes metadata instead of trusting a name
 * inferred from one of the artist's collaborative tracks. */
void spotifygtk_native_session_get_artist_identity (
  SpotifyNativeSession *self, const gchar *artist_uri,
  SpotifyNativeArtistIdentityFunc callback, gpointer user_data);

/*
 * Drop the cached resolution of a context, so the next load of it goes to the
 * network.
 *
 * The collection is cached for the life of the session, which is right for
 * navigation -- returning to Liked Songs should not refetch thousands of
 * tracks -- but wrong after the collection has been written to. Without this,
 * a caller that marks its page stale still gets served the pre-write set and
 * concludes nothing changed. Pass NULL to drop whatever is cached.
 */
void spotifygtk_native_session_invalidate_context (SpotifyNativeSession *self,
                                                   const gchar          *context_uri);

/* Default and ceiling for max_tracks.
 *
 * The ceiling is the largest batch the server has actually been observed to
 * accept: 500, 1000 and 2000 all resolve, 4773 (a whole real collection) is
 * rejected. It sat at 1000 while every page asked for 1000, so the pages were
 * silently pinned to half of what works. Raised to the measured limit rather
 * than to a round number -- going past it does not fail gracefully, the whole
 * request is refused and the page shows nothing.
 *
 * MAX_BATCH is one request's worth. A load larger than that is split into
 * several sequential requests and the results concatenated, so MAX_TRACKS --
 * the ceiling on a whole load -- is independent of it and exists only to stop
 * a pathological context from being fetched in its entirety. */
#define SPOTIFYGTK_SESSION_DEFAULT_MAX_TRACKS 200
#define SPOTIFYGTK_SESSION_MAX_BATCH          2000  /* one request; 500/1000/2000 confirmed, 4773 rejected */
#define SPOTIFYGTK_SESSION_MAX_TRACKS         10000 /* whole load, across pages */

/* Signal: state-changed (SpotifyNativeSessionState state, const gchar *message) */

/* Owner-checked, account-bound image upload and registration. Returns a cover
 * id, or an empty string when the service does not return one, on success. */
void spotifygtk_native_session_set_playlist_artwork (SpotifyNativeSession *self, const gchar *uri,
  GBytes *jpeg, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data);
gchar *spotifygtk_native_session_set_playlist_artwork_finish (SpotifyNativeSession *self,
  GAsyncResult *result, GError **error);

G_END_DECLS
