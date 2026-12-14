/*
 * cdn.c — CDN chunk fetching + AES-128-CTR decryption.
 *
 * This part of the pipeline is "boring" by design — plain HTTPS Range
 * requests via libsoup3, decrypted with standard AES-128-CTR via
 * OpenSSL's EVP API. No Spotify-specific framing to reverse-engineer
 * here, which is why it's implemented fully rather than stubbed.
 *
 * One open question flagged rather than guessed at: some audio file
 * formats historically used by Spotify prepend a small unencrypted
 * header before the encrypted Ogg stream begins (so "byte offset 0 in
 * the decrypted stream" isn't necessarily "byte offset 0 in the CDN
 * file"). That header size needs to be confirmed against a real
 * fetched file before wiring this into decoder.c — see the
 * STREAM_HEADER_OFFSET constant below.
 */

#include "config.h"
#include "cdn.h"
#include "../log_file.h"

#include <libsoup/soup.h>
#if HAVE_OPENSSL
#include <openssl/evp.h>
#endif
#include <math.h>
#include <string.h>

/* Spotify's custom Ogg packet with normalisation data is 167 bytes. */
#define STREAM_HEADER_OFFSET 167

struct _SpotifyCdnFetcher {
  GObject      parent_instance;
  SoupSession *session;
  GCancellable *cancellable;
  GSList       *active_requests; /* FetchClosure*, engine-context confined */
  gint64        last_request_us;
};

G_DEFINE_FINAL_TYPE (SpotifyCdnFetcher, spotifygtk_cdn_fetcher, G_TYPE_OBJECT)
static guint cdn_range_length_signal;

/*
 * Our own deadline per range request.
 *
 * libsoup's SoupSession:timeout does not rescue this case -- observed live, a
 * request outstanding for over three minutes with the property set to 20. The
 * connection was in CLOSE-WAIT: the CDN had closed its side during a pause and
 * libsoup reused the corpse from its pool, writing the request into a socket
 * whose peer was already gone. Writing succeeds there, so nothing fails; the
 * response simply never arrives.
 *
 * So do not depend on the library's semantics. Arm a timer per request against
 * a cancellable of our own, and if it fires, cancel -- which surfaces as an
 * ordinary error the read-ahead path already recovers from by re-resolving and
 * retrying.
 */
/*
 * Sized against two things at once: the slowest healthy transfer, and the
 * buffer this is protecting.
 *
 * It has to be longer than a slow-but-working fetch. It was 12s when the
 * read-ahead chunk became 256KB, and 256KB at 20KB/s legitimately takes 13s,
 * so it started killing healthy transfers and turning a survivable slowdown
 * into a dead stream. That is why it went to 45s.
 *
 * But it also has to be shorter than the audio already queued, or a stall is
 * not noticed until long after the sound has stopped. At 45s against a 10s
 * buffer, any stall meant 35 seconds of silence before the retry that would
 * have fixed it was even attempted -- which is what "music randomly stops"
 * was. The 45s figure also passes a transfer running at 5.7KB/s, seven times
 * too slow to sustain the 40KB/s that 320kbps playback consumes.
 *
 * Those two constraints did not overlap while the buffer was 10s. It is 30s
 * now (see SINK_TRACK_MAX_FRAMES), so 25s sits between them: twice the
 * worst healthy case, and five seconds of audio still in hand when the retry
 * starts.
 */
#define CDN_REQUEST_DEADLINE_S 25
#define CDN_CONNECTION_IDLE_US (15 * G_USEC_PER_SEC)

typedef struct {
  SpotifyCdnFetcher *self;
  SoupMessage       *message;
  CdnChunkCallback   callback;
  gpointer           owner;
  gpointer           user_data;
  guint8             key[AUDIO_KEY_LEN];
  goffset            offset;
  gsize              length;
  goffset physical_offset;
  guint prefix;
  SpotifyNormalizationCallback normalization;

  GCancellable      *cancel;        /* this request only */
  gboolean           reported;      /* the caller has already been told */
  gulong             parent_id;     /* handler on the shared cancellable */
  GCancellable      *parent;        /* the exact one parent_id belongs to */
  GSource           *deadline;
  gboolean           timed_out;
  GInputStream      *body;
  GByteArray        *received;
  gsize              expected_length;
} FetchClosure;

static void
fetch_closure_disarm (FetchClosure *cl)
{
  cl->self->active_requests = g_slist_remove (cl->self->active_requests, cl);
  if (cl->deadline) {
    g_source_destroy (cl->deadline);
    g_source_unref (cl->deadline);
    cl->deadline = NULL;
  }
  /*
   * Disconnect from the cancellable the handler was actually put on, not
   * whichever one the fetcher holds now.
   *
   * The fetcher outlives a track and set_cancellable swaps in a new one per
   * run, so a request that completed after a track change was disconnecting
   * an id from the old cancellable against the new one. glib said so on every
   * such completion -- "instance ... has no handler with id" -- and the
   * consequences were both a handler and a ref left on the old cancellable
   * for good, and an id that could match an unrelated live handler on the new
   * one and silently disconnect someone else's.
   */
  if (cl->parent_id && cl->parent) {
    g_cancellable_disconnect (cl->parent, cl->parent_id);
    cl->parent_id = 0;
  }
  g_clear_object (&cl->parent);
  g_clear_object (&cl->cancel);
}

static gboolean
on_request_deadline (gpointer user_data)
{
  FetchClosure *cl = user_data;

  /* Drop our ref here: returning G_SOURCE_REMOVE destroys the source, and GLib
   * holds its own ref for the dispatch. */
  GSource *fired = cl->deadline;
  cl->deadline = NULL;
  if (fired)
    g_source_unref (fired);

  /* A seek already reported this request as superseded. The underlying soup
   * operation may remain wedged despite cancellation, but its deadline must
   * not deliver a second callback 25 seconds later. */
  if (cl->reported)
    return G_SOURCE_REMOVE;

  cl->timed_out = TRUE;
  g_warning ("cdn: no response for logical offset %" G_GOFFSET_FORMAT " after %ds "
             "-- reporting the failure directly", cl->offset, CDN_REQUEST_DEADLINE_S);

  /*
   * Report the failure from here rather than waiting for the cancelled request
   * to complete. This is the third design for this, and the first backed by
   * evidence instead of by what the API ought to do.
   *
   * With entry logging in the response callback, a live session showed it
   * running normally for every successful range and *never* running after a
   * deadline cancelled one -- 45 seconds and counting, with the loop still
   * iterating (the deadline itself had just fired on it). So cancelling a
   * stuck send_and_read_async does not complete it, and every recovery built
   * on "cancel, then handle the error in the callback" could not work.
   *
   * So the deadline is the recovery trigger, not a way to make libsoup report
   * one. `reported` makes that safe: if the operation does eventually complete,
   * the callback sees the caller has already been told and only cleans up.
   *
   * Ordering matters. The session is aborted *before* the callback runs,
   * because the callback re-resolves and issues a fresh request and aborting
   * after would kill that one too. And the callback is invoked through locals
   * rather than through `cl`, because the abort may complete this operation
   * synchronously, which frees the closure.
   */
  cl->reported = TRUE;

  CdnChunkCallback callback   = cl->callback;
  gpointer         caller_data = cl->user_data;
  goffset          offset      = cl->offset;

  g_cancellable_cancel (cl->cancel);

  /*
   * The session is NOT aborted here, though purging the dead connection is
   * tempting. soup_session_abort() takes down *every* in-flight request, and
   * the engine usually has a healthy one outstanding: observed in a live log,
   * a stalled request for an early offset hit its deadline and the abort
   * cancelled the legitimate fetch for the offset actually being played. Both
   * failures then reported, both retried the same range, and the same 256KB
   * was fetched and decoded twice -- which is audible as a few seconds of
   * music repeating.
   *
   * The dead connection is left for libsoup's own idle handling to reap. One
   * request paying a stale connection is a far smaller cost than cancelling
   * a good one.
   */

  if (callback) {
    g_autoptr(GError) err = g_error_new (G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                                         "no response within %ds for logical offset %"
                                         G_GOFFSET_FORMAT " (connection abandoned)",
                                         CDN_REQUEST_DEADLINE_S, offset);
    callback (NULL, offset, err, caller_data);
  }

  return G_SOURCE_REMOVE;
}

#if HAVE_OPENSSL
static GBytes *
aes_ctr_decrypt (const guint8 *key, goffset stream_offset, const guint8 *ciphertext, gsize len)
{
  guint8 iv[16] = {
    0x72, 0xe0, 0x67, 0xfb, 0xdd, 0xcb, 0xcf, 0x77,
    0xeb, 0xe8, 0xbc, 0x64, 0x3f, 0x63, 0x0d, 0x93
  };
  
  guint64 block_offset = (guint64) (stream_offset / 16);
  guint8 intra_block_offset = stream_offset % 16;

  if (block_offset > 0) {
    guint64 carry = block_offset;
    for (int i = 15; i >= 0 && carry > 0; i--) {
      guint64 sum = iv[i] + (carry & 0xFF);
      iv[i] = sum & 0xFF;
      carry = (carry >> 8) + (sum >> 8);
    }
  }

  EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new ();
  EVP_DecryptInit_ex (ctx, EVP_aes_128_ctr (), NULL, key, iv);

  if (intra_block_offset > 0) {
    guint8 dummy_in[16] = {0};
    guint8 dummy_out[16] = {0};
    int dummy_len = 0;
    EVP_DecryptUpdate (ctx, dummy_out, &dummy_len, dummy_in, intra_block_offset);
  }

  guint8 *out = g_malloc (len);
  int outlen = 0;
  EVP_DecryptUpdate (ctx, out, &outlen, ciphertext, (int) len);
  EVP_CIPHER_CTX_free (ctx);

  return g_bytes_new_take (out, (gsize) outlen);
}
#endif

static void
on_range_response (GObject *source, GAsyncResult *result, gpointer user_data)
{
  FetchClosure *cl = user_data;
  g_autoptr(GError) err = NULL;

  /* Entry logging on purpose: the open question is whether this callback runs
   * at all after a deadline cancels the request. Two deadlines were observed
   * with no sign of the read-ahead failure path afterwards, which means either
   * this never ran or it ran and went somewhere unexpected. One line settles
   * that; without it the next occurrence is as unreadable as the last. */
  GBytes *bytes = g_task_propagate_pointer (G_TASK (result), &err);
  gboolean timed_out = cl->timed_out;
  gboolean reported  = cl->reported;
  g_message ("cdn: response callback for logical offset %" G_GOFFSET_FORMAT
             " (bytes=%s, timed_out=%s, err=%s)",
             cl->offset, bytes ? "yes" : "no", timed_out ? "yes" : "no",
             err ? err->message : "none");
  fetch_closure_disarm (cl);

  /* The deadline already told the caller and already purged the pool. Anything
   * arriving now is a late answer to a request that has been given up on:
   * clean up and say nothing, or the caller would be handed a second result
   * for a range it has already moved past. */
  if (reported) {
    g_clear_object (&cl->message);
    g_free (cl);
    if (bytes)
      g_bytes_unref (bytes);
    return;
  }

  if (!bytes) {
    /* Report a deadline as a deadline. Cancellation from a Stop looks identical
     * at this level, and the two want opposite responses -- one is retried, the
     * other means the user has moved on. */
    g_autoptr(GError) synthetic = NULL;
    if (timed_out) {
      synthetic = g_error_new (G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                               "no response within %ds (connection abandoned)",
                               CDN_REQUEST_DEADLINE_S);
    }
    cl->callback (NULL, cl->offset, timed_out ? synthetic : err, cl->user_data);
    g_clear_object (&cl->message);
    g_free (cl);
    return;
  }

  guint status = soup_message_get_status (cl->message);
  if (status != SOUP_STATUS_PARTIAL_CONTENT) {
    /* 416 is the file ending, not the fetch failing -- see
     * spotifygtk_cdn_error_is_past_eof(). Kept as an error so the caller still
     * decides, but a distinguishable one, and not shouted about. */
    gboolean past_eof = (status == SOUP_STATUS_REQUESTED_RANGE_NOT_SATISFIABLE);
    GError *status_error = g_error_new (G_IO_ERROR,
                                        past_eof ? G_IO_ERROR_NOT_FOUND
                                                 : G_IO_ERROR_FAILED,
                                        "CDN range request returned HTTP %u (expected 206)", status);
    if (past_eof)
      g_message ("cdn: logical offset %" G_GOFFSET_FORMAT " is past the end of "
                 "the file (HTTP 416); treating it as end of stream", cl->offset);
    else
      g_warning ("cdn: logical offset %" G_GOFFSET_FORMAT ", length %" G_GSIZE_FORMAT
                 " returned HTTP %u instead of 206 Partial Content",
                 cl->offset, cl->length, status);
    cl->callback (NULL, cl->offset, status_error, cl->user_data);
    g_error_free (status_error);
    g_bytes_unref (bytes);
    g_clear_object (&cl->message);
    g_free (cl);
    return;
  }

#if HAVE_OPENSSL
  gsize len = 0;
  const guint8 *data = g_bytes_get_data (bytes, &len);
  g_message ("cdn: received HTTP 206 for logical offset %" G_GOFFSET_FORMAT
             ", requested %" G_GSIZE_FORMAT ", received %" G_GSIZE_FORMAT " bytes",
             cl->offset, cl->length, len);
  GBytes *decrypted
      = aes_ctr_decrypt (cl->key, cl->physical_offset, data, len);
  if (cl->prefix)
    {
      gsize decoded_size;
      const guint8 *decoded = g_bytes_get_data (decrypted, &decoded_size);
      if (decoded_size < cl->prefix)
        {
          g_autoptr (GError) bad
              = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                     "Truncated normalization header");
          cl->callback (NULL, cl->offset, bad, cl->user_data);
          g_bytes_unref (decrypted);
          g_bytes_unref (bytes);
          g_clear_object (&cl->message);
          g_free (cl);
          return;
        }
      gfloat values[4];
      gboolean valid = TRUE;
      for (guint i = 0; i < 4; i++)
        {
          guint32 bits;
          memcpy (&bits, decoded + 144 + i * 4, 4);
          bits = GUINT32_FROM_LE (bits);
          memcpy (&values[i], &bits, 4);
          valid &= isfinite (values[i]);
        }
      valid &= values[0] >= -60 && values[0] <= 24 && values[2] >= -60
               && values[2] <= 24 && values[1] > 0 && values[1] <= 16
               && values[3] > 0 && values[3] <= 16;
      if (valid && cl->normalization)
        cl->normalization (values, cl->user_data);
      GBytes *audio = g_bytes_new_from_bytes (decrypted, cl->prefix,
                                              decoded_size - cl->prefix);
      g_bytes_unref (decrypted);
      decrypted = audio;
    }
  cl->callback (decrypted, cl->offset, NULL, cl->user_data);
  g_bytes_unref (decrypted);
#else
  g_warning ("cdn.c: built without OpenSSL — cannot decrypt audio chunks");
  GError *no_ssl = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                        "OpenSSL not available at build time");
  cl->callback (NULL, cl->offset, no_ssl, cl->user_data);
  g_error_free (no_ssl);
#endif

  g_bytes_unref (bytes);
  g_clear_object (&cl->message);
  g_free (cl);
}

static void
read_range_piece (GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data;
  FetchClosure *cl = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) piece = g_input_stream_read_bytes_finish (G_INPUT_STREAM (source), result, &error);
  gsize size = piece ? g_bytes_get_size (piece) : 0;
  if (error || size > cl->length - cl->received->len) {
    if (!error)
      error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "CDN response exceeds requested range");
    g_task_return_error (task, g_steal_pointer (&error));
  } else if (!size && cl->received->len != cl->expected_length) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PARTIAL_INPUT, "Truncated CDN range");
  } else if (!size) {
    g_task_return_pointer (task, g_byte_array_free_to_bytes (g_steal_pointer (&cl->received)),
                           (GDestroyNotify) g_bytes_unref);
  } else {
    g_byte_array_append (cl->received, g_bytes_get_data (piece, NULL), size);
    g_input_stream_read_bytes_async (cl->body,
      MIN ((gsize) 65536, cl->length - cl->received->len + 1),
      G_PRIORITY_DEFAULT, cl->cancel, read_range_piece, task);
    return;
  }
  g_clear_object (&cl->body);
  g_clear_pointer (&cl->received, g_byte_array_unref);
  g_object_unref (task);
}

static void
range_headers_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data;
  FetchClosure *cl = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL;
  cl->body = soup_session_send_finish (SOUP_SESSION (source), result, &error);
  if (error) {
    g_task_return_error (task, g_steal_pointer (&error));
    g_object_unref (task);
    return;
  }
  if (soup_message_get_status (cl->message) != SOUP_STATUS_PARTIAL_CONTENT) {
    g_clear_object (&cl->body);
    g_task_return_pointer (task, g_bytes_new_static ("", 0), (GDestroyNotify) g_bytes_unref);
    g_object_unref (task);
    return;
  }
  goffset start, end, total;
  if (!soup_message_headers_get_content_range (
          soup_message_get_response_headers (cl->message), &start, &end,
          &total)
      || start != cl->physical_offset || end < start
      || (guint64)(end - start) >= cl->length || (total >= 0 && end >= total)
      )
    {
      g_clear_object (&cl->body);
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                               "Invalid CDN content range");
      g_object_unref (task);
      return;
    }
  if (!cl->reported && total >= STREAM_HEADER_OFFSET)
    g_signal_emit (cl->self, cdn_range_length_signal, 0, cl->owner,
                   total - STREAM_HEADER_OFFSET);
  cl->expected_length = (gsize) (end - start + 1);
  cl->received = g_byte_array_new ();
  g_input_stream_read_bytes_async (cl->body, MIN ((gsize) 65536, cl->length),
    G_PRIORITY_DEFAULT, cl->cancel, read_range_piece, task);
}

static void
fetch_chunk (SpotifyCdnFetcher *self, const gchar *cdn_url,
             const guint8 key[AUDIO_KEY_LEN], goffset offset, gsize length,
             gpointer owner, CdnChunkCallback callback, gpointer user_data,
             SpotifyNormalizationCallback normalization)
{
  g_return_if_fail (SPOTIFYGTK_IS_CDN_FETCHER (self));
  if (!length || length > 32u * 1024u * 1024u || offset < 0
      || offset > G_MAXINT64 - STREAM_HEADER_OFFSET - (gint64)length)
    {
      g_autoptr (GError) invalid
          = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                 "Invalid or oversized audio range");
      if (callback)
        callback (NULL, offset, invalid, user_data);
      return;
    }

  /*
   * A missing or unparseable URL used to be carried right through: soup_message_new
   * answers NULL, and everything after it -- the Range header, the ref, the send --
   * asserted against that NULL in turn. The request then never completed, so its
   * closure, cancellable and deadline were never freed and, worse, whoever was
   * waiting on the chunk waited for good.
   *
   * Answer the caller instead. It has an error path already; what it did not have
   * was a reply.
   */
  SoupMessage *msg = cdn_url ? soup_message_new (SOUP_METHOD_GET, cdn_url) : NULL;
  if (!msg) {
    g_autoptr(GError) bad = g_error_new (G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                         "no usable CDN url for offset %" G_GOFFSET_FORMAT,
                                         offset);
    g_warning ("cdn: %s", bad->message);
    if (callback)
      callback (NULL, offset, bad, user_data);
    return;
  }

  guint prefix = normalization && offset == 0 ? STREAM_HEADER_OFFSET : 0;
  goffset actual_offset = offset + STREAM_HEADER_OFFSET - prefix;
  length += prefix;
  g_autofree gchar *range = g_strdup_printf ("bytes=%" G_GOFFSET_FORMAT "-%" G_GOFFSET_FORMAT,
                                             actual_offset, actual_offset + (goffset) length - 1);
  soup_message_headers_replace (soup_message_get_request_headers (msg), "Range", range);

  /* Queue backpressure can park this context for an entire pause. The
   * session's idle-reaper timer cannot run then; do not reuse an aged socket
   * just because that timer has not dispatched yet. Other tracks' requests
   * and their connections are left alone. */
  gint64 now = g_get_monotonic_time ();
  if (self->last_request_us && now - self->last_request_us >= CDN_CONNECTION_IDLE_US)
    soup_message_add_flags (msg, SOUP_MESSAGE_NEW_CONNECTION);
  self->last_request_us = now;

  FetchClosure *cl = g_new0 (FetchClosure, 1);
  cl->self      = self;
  cl->message   = g_object_ref (msg);
  cl->callback  = callback;
  cl->owner     = owner;
  cl->user_data = user_data;
  cl->offset    = offset;
  cl->length    = length;
  cl->physical_offset = actual_offset;
  cl->prefix = prefix;
  cl->normalization = normalization;
  memcpy (cl->key, key, AUDIO_KEY_LEN);

  g_message ("cdn: requesting logical range %" G_GOFFSET_FORMAT "+%" G_GSIZE_FORMAT
             " (physical range starts at %" G_GOFFSET_FORMAT ")",
             offset, length, actual_offset);

  /* Chained to the engine's cancellable so a Stop still aborts this, while the
   * deadline below can cancel just this request without touching the rest. */
  cl->cancel = g_cancellable_new ();
  if (self->cancellable) {
    cl->parent = g_object_ref (self->cancellable);
    cl->parent_id = g_cancellable_connect (cl->parent,
                                           G_CALLBACK (g_cancellable_cancel),
                                           g_object_ref (cl->cancel),
                                           g_object_unref);
  }

  cl->deadline = g_timeout_source_new_seconds (CDN_REQUEST_DEADLINE_S);
  g_source_set_callback (cl->deadline, on_request_deadline, cl, NULL);
  g_source_attach (cl->deadline, g_main_context_get_thread_default ());

  self->active_requests = g_slist_prepend (self->active_requests, cl);

  GTask *task = g_task_new (self->session, NULL, on_range_response, cl);
  g_task_set_task_data (task, cl, NULL);
  soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT, cl->cancel,
                           range_headers_ready, task);
  g_object_unref (msg);
}

gboolean
spotifygtk_cdn_fetcher_cancel_request (SpotifyCdnFetcher *self,
                                       gpointer owner,
                                       CdnChunkCallback callback,
                                       gpointer user_data)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_CDN_FETCHER (self), FALSE);

  for (GSList *it = self->active_requests; it; it = it->next) {
    FetchClosure *cl = it->data;
    if (cl->reported || cl->owner != owner || cl->callback != callback ||
        (user_data && cl->user_data != user_data))
      continue;

    /* A cancelled libsoup operation is not guaranteed to complete when its
     * pooled connection is wedged (the deadline path documents the observed
     * case), so report cancellation synchronously as well as cancelling it.
     * `reported` prevents a late response from notifying the caller twice.
     * The caller may pass NULL as a wildcard when finding the request, but
     * the callback must receive the request's original context. Capture it
     * before cancellation: libsoup may finish synchronously and free cl. */
    cl->reported = TRUE;
    CdnChunkCallback notify = cl->callback;
    gpointer caller_data = cl->user_data;
    goffset offset = cl->offset;
    g_cancellable_cancel (cl->cancel);

    g_autoptr(GError) err = g_error_new_literal (G_IO_ERROR,
                                                  G_IO_ERROR_CANCELLED,
                                                  "request superseded");
    notify (NULL, offset, err, caller_data);
    return TRUE;
  }

  return FALSE;
}

static void
spotifygtk_cdn_fetcher_dispose (GObject *object)
{
  SpotifyCdnFetcher *self = SPOTIFYGTK_CDN_FETCHER (object);
  g_clear_object (&self->session);
  g_clear_object (&self->cancellable);
  G_OBJECT_CLASS (spotifygtk_cdn_fetcher_parent_class)->dispose (object);
}

static void
spotifygtk_cdn_fetcher_class_init (SpotifyCdnFetcherClass *klass)
{
  cdn_range_length_signal = g_signal_new ("range-length", G_TYPE_FROM_CLASS (klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_POINTER, G_TYPE_INT64);

  G_OBJECT_CLASS (klass)->dispose = spotifygtk_cdn_fetcher_dispose;
}

static void
spotifygtk_cdn_fetcher_init (SpotifyCdnFetcher *self)
{
  /*
   * Both timeouts are load-bearing, and their absence is what killed playback
   * after a long pause.
   *
   * libsoup pools connections and, with no timeout set, waits forever. Observed
   * live: a 73-second pause, then the range request issued on resume never got
   * an answer at all -- no 206, no error, nothing for 96 seconds until the user
   * gave up. The connection had gone away while idle (server or an intermediary
   * dropping it, silently, as they do), and the request went out on a socket
   * with nobody at the other end.
   *
   * idle-timeout is the actual fix: a pooled connection older than this is
   * closed rather than reused, so a resume after a pause opens a fresh one.
   * timeout is the backstop for a request that stalls anyway, and turns an
   * indefinite hang into an error -- which the read-ahead path already knows
   * how to recover from by re-resolving and retrying.
   *
   * Chunks arrive every second or two during playback, so idle-timeout is never
   * reached while audio is actually flowing; it only bites across a pause,
   * which is precisely when the connection is not worth keeping.
   */
  self->session = soup_session_new_with_options ("user-agent", "SpotifyGTK/" APP_VERSION,
                                                 "timeout", 20,
                                                 "idle-timeout", 15,
                                                 NULL);
  spotifygtk_soup_session_configure_tls (self->session);
}

SpotifyCdnFetcher *
spotifygtk_cdn_fetcher_new (void)
{
  return g_object_new (SPOTIFYGTK_TYPE_CDN_FETCHER, NULL);
}

void
spotifygtk_cdn_fetcher_set_cancellable (SpotifyCdnFetcher *self,
                                        GCancellable *cancellable)
{
  g_return_if_fail (SPOTIFYGTK_IS_CDN_FETCHER (self));
  g_set_object (&self->cancellable, cancellable);
}

gboolean
spotifygtk_cdn_error_is_past_eof (const GError *error)
{
  return error && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
}

void
spotifygtk_cdn_fetch_chunk (SpotifyCdnFetcher *self, const gchar *url,
                            const guint8 key[AUDIO_KEY_LEN], goffset offset,
                            gsize length, gpointer owner,
                            CdnChunkCallback callback, gpointer data)
{
  fetch_chunk (self, url, key, offset, length, owner, callback, data, NULL);
}
void
spotifygtk_cdn_fetch_normalized_initial (
    SpotifyCdnFetcher *self, const gchar *url, const guint8 key[AUDIO_KEY_LEN],
    gsize length, gpointer owner, SpotifyNormalizationCallback normalization,
    CdnChunkCallback callback, gpointer data)
{
  fetch_chunk (self, url, key, 0, length, owner, callback, data,
               normalization);
}

void
spotifygtk_cdn_fetcher_retire_owner (SpotifyCdnFetcher *self, gpointer owner)
{
  typedef struct {
    GCancellable *cancel;
    CdnChunkCallback callback;
    gpointer data;
    goffset offset;
  } RetiredRange;
  g_autoptr(GArray) retired = g_array_new (FALSE, FALSE, sizeof (RetiredRange));
  /* Mark every request first. Cancellation can dispatch a completion and
   * remove its closure, so later phases operate only on copied callbacks. */
  for (GSList *entry = self->active_requests; entry; entry = entry->next) {
    FetchClosure *cl = entry->data;
    if (cl->owner != owner || cl->reported) continue;
    cl->reported = TRUE;
    RetiredRange range = { g_object_ref (cl->cancel), cl->callback, cl->user_data, cl->offset };
    g_array_append_val (retired, range);
  }
  g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "playback attempt retired");
  for (guint i = 0; i < retired->len; i++) {
    RetiredRange *range = &g_array_index (retired, RetiredRange, i);
    g_cancellable_cancel (range->cancel);
    range->callback (NULL, range->offset, error, range->data);
    g_object_unref (range->cancel);
  }
}
