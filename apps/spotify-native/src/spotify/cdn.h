/*
 * cdn.h — Encrypted audio chunk fetching from Spotify's CDN.
 *
 * Unlike the AP connection, this is plain HTTPS (libsoup3) — no
 * custom protocol here. The CDN URL comes from a Mercury track
 * metadata lookup; chunks are fetched with Range requests and
 * decrypted client-side with AES-128-CTR using the key from
 * audio_key.c, then handed to audio/decoder.c as Ogg/Vorbis bytes.
 */

#pragma once

#include <glib-object.h>
#include "audio_key.h"

G_BEGIN_DECLS

#define CDN_CHUNK_SIZE (16 * 1024)   /* bytes per Range request */

/*
 * `offset` is the logical offset the completed request was for, and is
 * supplied on failure as well as success. A caller that only ever has one
 * request outstanding still needs it: a stalled request is reported when its
 * deadline expires, which can be long after the caller has moved on, and
 * without the offset it cannot tell that failure apart from one belonging to
 * the range it is actually waiting on.
 */
typedef void (*CdnChunkCallback) (GBytes *decrypted_chunk, goffset offset,
                                  GError *error, gpointer user_data);

#define SPOTIFYGTK_TYPE_CDN_FETCHER (spotifygtk_cdn_fetcher_get_type ())
G_DECLARE_FINAL_TYPE (SpotifyCdnFetcher, spotifygtk_cdn_fetcher, SPOTIFYGTK, CDN_FETCHER, GObject)

SpotifyCdnFetcher *spotifygtk_cdn_fetcher_new (void);
void spotifygtk_cdn_fetcher_set_cancellable (SpotifyCdnFetcher *self,
                                             GCancellable *cancellable);

/* Fetches byte range [offset, offset+length) from cdn_url, decrypts
 * it in place with AES-128-CTR using `key`, and the CTR counter
 * derived from `offset` (CTR mode lets us seek without decrypting
 * from the start — essential for scrubbing playback position). */
void spotifygtk_cdn_fetch_chunk (SpotifyCdnFetcher *self,
                                 const gchar *cdn_url,
                                 const guint8 key[AUDIO_KEY_LEN],
                                 goffset offset, gsize length,
                                 gpointer owner,
                                 CdnChunkCallback callback, gpointer user_data);

/* Cancel and immediately report one outstanding request owned by the given
 * callback/user-data pair. NULL user_data matches any request with that owner
 * and callback; cancellation still invokes the callback with the request's
 * original user_data. This is intentionally narrower than cancelling the
 * fetcher: gapless playback can have requests for several tracks sharing
 * its persistent HTTP session. */
gboolean spotifygtk_cdn_fetcher_cancel_request (SpotifyCdnFetcher *self,
                                                gpointer owner,
                                                CdnChunkCallback callback,
                                                gpointer user_data);

/*
 * A range that starts at or past the end of the file.
 *
 * The CDN answers 416 for it, which is correct and expected: read-ahead walks
 * forward in fixed steps and the last step always lands past the end. Callers
 * must treat this as end of stream, not as a failed fetch -- doing otherwise
 * fails the track a few seconds before it ends.
 */
gboolean spotifygtk_cdn_error_is_past_eof (const GError *error);

typedef void (*SpotifyNormalizationCallback) (const gfloat values[4],
                                              gpointer data);
void spotifygtk_cdn_fetch_normalized_initial (
    SpotifyCdnFetcher *self, const gchar *url, const guint8 key[AUDIO_KEY_LEN],
    gsize length, gpointer owner, SpotifyNormalizationCallback normalization,
    CdnChunkCallback callback, gpointer data);

void spotifygtk_cdn_fetcher_retire_owner (SpotifyCdnFetcher *self, gpointer owner);

G_END_DECLS
