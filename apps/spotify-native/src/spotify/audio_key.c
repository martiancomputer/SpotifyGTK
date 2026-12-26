/*
 * audio_key.c — Per-track audio decryption key exchange.
 *
 * Request packet layout (AP_CMD_REQUEST_KEY):
 *   [file_id (20 bytes)][track_gid (16 bytes)][4-byte sequence, BE]
 * Response (AP_CMD_AES_KEY): [4-byte sequence, BE][16-byte AES key]
 * Error (AP_CMD_AES_KEY_ERROR): [4-byte sequence, BE][2-byte error code]
 *
 * This is a request/response pair over the same framed AP connection
 * as Mercury — no cryptographic work happens in this file itself
 * (the AES key it retrieves is *used* by cdn.c, not generated here),
 * so unlike shannon.c this is safe to implement in full.
 */

#include "config.h"
#include "audio_key.h"
#include <string.h>

struct _SpotifyAudioKeyClient {
  GObject           parent_instance;
  SpotifyApSession *ap_session;
  GHashTable       *pending;       /* seq -> AudioKeyCallback */
  GHashTable       *pending_data;
};

G_DEFINE_FINAL_TYPE (SpotifyAudioKeyClient, spotifygtk_audio_key_client, G_TYPE_OBJECT)

void
spotifygtk_audio_key_request (SpotifyAudioKeyClient *self,
                              const guint8 *track_gid, gsize track_gid_len,
                              const guint8 *file_id,   gsize file_id_len,
                              AudioKeyCallback callback, gpointer user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_AUDIO_KEY_CLIENT (self));

  /* This client is recreated per track while its AP connection stays alive.
   * Reusing a request ID could route a previous track's late reply here. */
  guint32 seq = spotifygtk_ap_session_next_audio_key_sequence (self->ap_session);

  GByteArray *buf = g_byte_array_new ();
  g_byte_array_append (buf, file_id, file_id_len);
  g_byte_array_append (buf, track_gid, track_gid_len);

  guint8 seq_be[4] = {
    (guint8) (seq >> 24), (guint8) (seq >> 16), (guint8) (seq >> 8), (guint8) seq
  };
  g_byte_array_append (buf, seq_be, sizeof (seq_be));
  
  guint8 trailer[2] = {0x00, 0x00};
  g_byte_array_append (buf, trailer, sizeof (trailer));

  g_message ("audio-key: sending request seq=%u (file_id=%" G_GSIZE_FORMAT
             " bytes, track_gid=%" G_GSIZE_FORMAT " bytes, wire=%u bytes)",
             seq, file_id_len, track_gid_len, buf->len);

  if (callback) {
    g_hash_table_insert (self->pending,      g_memdup2 (&seq, sizeof (seq)), callback);
    g_hash_table_insert (self->pending_data, g_memdup2 (&seq, sizeof (seq)), user_data);
  }

  spotifygtk_ap_session_send (self->ap_session, AP_CMD_REQUEST_KEY, buf->data, buf->len);
  g_byte_array_free (buf, TRUE);
}

/* Dispatch — wired by the owner via
 * ap_session_set_handler(AP_CMD_AES_KEY, ...) and
 * ap_session_set_handler(AP_CMD_AES_KEY_ERROR, ...) once a live AP
 * session exists. Kept as free functions here so player.c (or
 * whatever owns the session) can route both command IDs to us. */

void
spotifygtk_audio_key_handle_response (SpotifyAudioKeyClient *self,
                                      const guint8 *payload, gsize len)
{
  if (len < 4 + AUDIO_KEY_LEN) {
    g_warning ("audio-key: ignoring malformed key response (%" G_GSIZE_FORMAT
               " bytes; need at least %u)", len, 4 + AUDIO_KEY_LEN);
    return;
  }

  guint32 seq = ((guint32) payload[0] << 24) | ((guint32) payload[1] << 16) |
                ((guint32) payload[2] << 8)  |  (guint32) payload[3];

  AudioKeyCallback cb   = g_hash_table_lookup (self->pending, &seq);
  gpointer         data = g_hash_table_lookup (self->pending_data, &seq);
  g_message ("audio-key: received key response seq=%u (%" G_GSIZE_FORMAT
             " bytes, pending=%s)", seq, len, cb ? "yes" : "no");
  if (cb) cb (payload + 4, NULL, data);

  g_hash_table_remove (self->pending, &seq);
  g_hash_table_remove (self->pending_data, &seq);
}

gint
spotifygtk_audio_key_error_code (const guint8 *payload, gsize len)
{
  return len >= 6 ? ((gint) payload[4] << 8) | (gint) payload[5] : -1;
}

void
spotifygtk_audio_key_handle_error (SpotifyAudioKeyClient *self,
                                   const guint8 *payload, gsize len)
{
  if (len < 4) {
    g_warning ("audio-key: ignoring malformed error response (%" G_GSIZE_FORMAT
               " bytes; need at least 4)", len);
    return;
  }
  guint32 seq = ((guint32) payload[0] << 24) | ((guint32) payload[1] << 16) |
                ((guint32) payload[2] << 8)  |  (guint32) payload[3];

  /* The two bytes after the sequence are the reason the request was refused,
   * and they were previously parsed by nobody -- every distinct denial
   * collapsed into one generic string. That matters because the interesting
   * question is *which* refusal this is: an account not entitled to a format
   * looks identical to a track unavailable in the market unless the code is
   * carried through. Absent on a short packet, hence the sentinel. */
  gint key_error = spotifygtk_audio_key_error_code (payload, len);

  AudioKeyCallback cb   = g_hash_table_lookup (self->pending, &seq);
  gpointer         data = g_hash_table_lookup (self->pending_data, &seq);
  g_warning ("audio-key: received error response seq=%u (%" G_GSIZE_FORMAT
             " bytes, pending=%s, code=%d)", seq, len, cb ? "yes" : "no", key_error);
  if (cb) {
    GError *err = g_error_new (SPOTIFYGTK_AUDIO_KEY_ERROR, key_error,
                               "Audio key request denied (code %d)", key_error);
    cb (NULL, err, data);
    g_error_free (err);
  }
  g_hash_table_remove (self->pending, &seq);
  g_hash_table_remove (self->pending_data, &seq);
}

static void
spotifygtk_audio_key_client_dispose (GObject *object)
{
  SpotifyAudioKeyClient *self = SPOTIFYGTK_AUDIO_KEY_CLIENT (object);
  g_clear_object (&self->ap_session);
  g_clear_pointer (&self->pending,      g_hash_table_unref);
  g_clear_pointer (&self->pending_data, g_hash_table_unref);
  G_OBJECT_CLASS (spotifygtk_audio_key_client_parent_class)->dispose (object);
}

static void
spotifygtk_audio_key_client_class_init (SpotifyAudioKeyClientClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = spotifygtk_audio_key_client_dispose;
}

static void
spotifygtk_audio_key_client_init (SpotifyAudioKeyClient *self)
{
  self->pending      = g_hash_table_new_full (g_int_hash, g_int_equal, g_free, NULL);
  self->pending_data = g_hash_table_new_full (g_int_hash, g_int_equal, g_free, NULL);
}

SpotifyAudioKeyClient *
spotifygtk_audio_key_client_new (SpotifyApSession *ap_session)
{
  SpotifyAudioKeyClient *self = g_object_new (SPOTIFYGTK_TYPE_AUDIO_KEY_CLIENT, NULL);
  self->ap_session = g_object_ref (ap_session);
  return self;
}
