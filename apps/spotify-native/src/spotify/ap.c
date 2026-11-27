/*
 * ap.c — Access Point connection implementation.
 *
 * STATUS: SRV resolution, TCP connect, packet framing, the
 * Diffie-Hellman handshake, the post-handshake receive loop, and
 * login are all real now, and the handshake has been confirmed
 * working against a live Spotify server (DH exchange, RSA signature
 * verification, and HMAC key derivation all checked out). Login
 * itself is implemented and sends correctly, but hasn't yet produced
 * a confirmed APWelcome — see research/auth/ for the current status
 * of that specific gap.
 */

#include "config.h"
#include "ap.h"
#include "apresolve.h"
#include "dh.h"
#include "handshake_crypto.h"
#include "protobuf_min.h"

#include <gio/gio.h>
#include <string.h>
#if HAVE_OPENSSL
#include <openssl/rand.h>
#endif

#define AP_FALLBACK_HOST "ap.spotify.com"
#define AP_FALLBACK_PORT 4070

struct _SpotifyApSession {
  GObject          parent_instance;

  GSocketClient   *client;
  GSocketConnection *connection;
  ShannonCipher    send_cipher;
  ShannonCipher    recv_cipher;
  guint32          send_nonce;
  guint32          recv_nonce;
  GMutex           audio_key_sequence_lock;
  guint32          audio_key_sequence;
  GCancellable    *cancellable;

  GHashTable      *handlers;   /* ApCommandId -> ApPacketHandler */
  GHashTable      *handler_data;

  gboolean         connected;
  gboolean         disconnect_emitted;
  gboolean         header_read_pending;

  /* Captured from APWelcome on successful login -- this is what
   * feeds login5's StoredCredential, NOT the original OAuth token.
   * See research/playback/ for why this exists: login5 mints the
   * bearer token spclient's HTTPS API actually needs, and it wants
   * this reusable credential, not the AP-login OAuth token. */
  gchar           *welcome_username;
  /* Set when APWelcome lands. Distinct from `connected`, which only says the
   * encrypted channel is up -- a session can be connected with a login still
   * in flight, or one that failed, and neither can serve an audio key. */
  gboolean         logged_in;
  guint8          *reusable_creds;
  gsize            reusable_creds_len;
  guint64          reusable_creds_type;  /* AuthenticationType enum value */
};

G_DEFINE_FINAL_TYPE (SpotifyApSession, spotifygtk_ap_session, G_TYPE_OBJECT)

enum {
  SIG_DISCONNECTED,
  N_SIGNALS
};
static guint signals[N_SIGNALS];

/* ── DNS SRV resolution ──────────────────────────────────────────────────
 * Spotify publishes AP hosts via _spotify-client._tcp SRV records.
 * GLib's GResolver exposes this directly — no custom DNS code needed. */

/* Advances once per resolution so consecutive connections do not all land on
 * the same access point.
 *
 * This used to take targets->data unconditionally -- the single
 * highest-priority host -- which meant every connection this client ever
 * made went to one AP. Spotify starts refusing new connections when they
 * arrive too fast from one client, and because the playback engine opens a
 * fresh connection per track, that refusal was reachable within a handful of
 * tracks ("Could not connect to ap.single-gslb.spotify.com: Connection
 * refused"). Spreading across the advertised hosts is what librespot does,
 * via apresolve rather than SRV, and for the same reason.
 *
 * Not a substitute for opening fewer connections in the first place; see the
 * note on session reuse in native_engine.h. */
static guint ap_target_rotation = 0;

static void resolve_via_srv (GTask *task);

static void
on_apresolve_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  GTask *task = user_data;
  g_autoptr(GError) err = NULL;

  g_auto(GStrv) hosts = spotifygtk_apresolve_get_finish (result, &err);
  if (!hosts) {
    g_message ("ap.c: apresolve unavailable (%s); falling back to SRV",
               err ? err->message : "unknown");
    resolve_via_srv (task);
    return;
  }

  /* apresolve advertises 4070, 443 and 80. Only 4070 speaks the AP protocol
   * directly -- 443 and 80 exist for firewall traversal and refused our raw
   * handshake outright ("Could not connect to ap-gae2.spotify.com:443:
   * Connection refused"), so taking them in the rotation turned a working
   * connection into a failed one every other attempt. */
  GPtrArray *usable = g_ptr_array_new ();
  for (guint i = 0; hosts[i]; i++) {
    if (g_str_has_suffix (hosts[i], ":4070"))
      g_ptr_array_add (usable, hosts[i]);
  }

  if (usable->len == 0) {
    g_ptr_array_free (usable, TRUE);
    g_message ("ap.c: apresolve offered no port-4070 access points; using SRV");
    resolve_via_srv (task);
    return;
  }

  guint index = ap_target_rotation++ % usable->len;
  const gchar *chosen = g_ptr_array_index (usable, index);

  g_message ("ap.c: apresolve offered %u access point(s), %u usable; using %s (#%u)",
             g_strv_length (hosts), usable->len, chosen, index);

  g_task_return_pointer (task, g_strdup (chosen), g_free);
  g_ptr_array_free (usable, TRUE);
  (void) source;
}

static void
on_srv_resolved (GObject *source, GAsyncResult *result, gpointer user_data)
{
  GTask *task = user_data;
  g_autoptr(GError) err = NULL;

  GList *targets = g_resolver_lookup_service_finish (G_RESOLVER (source), result, &err);
  if (!targets || err) {
    g_message ("SRV lookup failed (%s), falling back to %s:%d",
              err ? err->message : "no records", AP_FALLBACK_HOST, AP_FALLBACK_PORT);
    g_task_return_pointer (task,
      g_strdup_printf ("%s:%d", AP_FALLBACK_HOST, AP_FALLBACK_PORT), g_free);
    return;
  }

  guint n_targets = g_list_length (targets);
  guint index = ap_target_rotation++ % n_targets;

  /* GResolver has already sorted by priority and weight, so index 0 remains
   * the preferred host; the rotation trades a little preference for not
   * hammering one server. */
  GSrvTarget *chosen = g_list_nth_data (targets, index);
  g_autofree gchar *result_str =
    g_strdup_printf ("%s:%d", g_srv_target_get_hostname (chosen),
                     g_srv_target_get_port (chosen));

  g_message ("ap.c: SRV returned %u access point(s); using %s (#%u)",
             n_targets, result_str, index);

  g_task_return_pointer (task, g_strdup (result_str), g_free);

  g_resolver_free_targets (targets);
}

static void
resolve_via_srv (GTask *task)
{
  GResolver *resolver = g_resolver_get_default ();
  g_resolver_lookup_service_async (resolver, "spotify-client", "tcp", "spotify.com",
                                   g_task_get_cancellable (task),
                                   on_srv_resolved, task);
}

/* apresolve first, SRV second, hardcoded host last. SRV answers with a single
 * load-balancer hostname, so on its own it gives the rotation nothing to
 * spread across. */
static void
resolve_ap_host (GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
  GTask *task = g_task_new (NULL, cancellable, callback, user_data);
  spotifygtk_apresolve_get_async (cancellable, on_apresolve_done, task);
}

/* ── Packet framing ──────────────────────────────────────────────────────
 * Wire format per packet (post-handshake): [1 byte cmd][2 bytes BE len][payload]
 * the whole thing Shannon-encrypted, with a 4-byte MAC appended per the
 * cipher's internal counter. This framing is independent of whether the
 * cipher's round function is complete. */

void
spotifygtk_ap_session_send (SpotifyApSession *self, ApCommandId cmd,
                            const guint8 *payload, gsize len)
{
  g_return_if_fail (SPOTIFYGTK_IS_AP_SESSION (self));
  if (!self->connected) {
    g_warning ("ap_session_send called before handshake completed");
    return;
  }

  /* librespot's ApCodec re-nonces from the per-direction counter
   * before every single packet (see codec.rs) -- this was previously
   * missing here: send_nonce incremented but was never fed back into
   * the cipher, so every packet after the very first (which inherited
   * the handshake's initial nonce-0 state) would have used stale
   * keystream/MAC state and corrupted the connection. */
  shannon_nonce_u32 (&self->send_cipher, self->send_nonce);

  guint8 header[3];
  header[0] = (guint8) cmd;
  header[1] = (guint8) ((len >> 8) & 0xff);
  header[2] = (guint8) (len & 0xff);

  g_autofree guint8 *frame = g_malloc (3 + len);
  memcpy (frame, header, 3);
  if (len > 0) memcpy (frame + 3, payload, len);

  shannon_encrypt (&self->send_cipher, frame, 3 + len);

  GOutputStream *out = g_io_stream_get_output_stream (G_IO_STREAM (self->connection));
  g_output_stream_write_all (out, frame, 3 + len, NULL, NULL, NULL);

  guint8 mac[4];
  shannon_finish (&self->send_cipher, mac, sizeof (mac));
  g_output_stream_write_all (out, mac, sizeof (mac), NULL, NULL, NULL);

  self->send_nonce++;
}

void
spotifygtk_ap_session_set_handler (SpotifyApSession *self, ApCommandId cmd,
                                   ApPacketHandler handler, gpointer user_data)
{
  g_hash_table_insert (self->handlers,      GUINT_TO_POINTER (cmd), handler);
  g_hash_table_insert (self->handler_data,  GUINT_TO_POINTER (cmd), user_data);
}

/* ── Handshake ────────────────────────────────────────────────────────────
 * Ported from librespot's core/src/connection/handshake.rs. See
 * research/auth/ for the upstream mapping and confirmed findings.
 *
 * Wire framing during the handshake is NOT the post-handshake
 * [cmd][len][payload]+Shannon-MAC framing used elsewhere in this
 * file -- it's specific to these two messages:
 *   ClientHello:             [0x00,0x04][4-byte BE total_size][protobuf]
 *   APResponseMessage:                  [4-byte BE total_size][protobuf]
 *   ClientResponsePlaintext:            [4-byte BE total_size][protobuf]
 * total_size includes its own header bytes. Nothing is encrypted yet
 * at this stage -- encryption only starts once the Shannon ciphers
 * are keyed at the very end of the handshake.
 */

typedef struct {
  SpotifyApSession *session;
  gchar            *access_token;
} ConnectClosure;

#define HANDSHAKE_MAX_RESPONSE (64 * 1024)  /* sanity bound on the size field */

static void
write_be32 (guint8 *out, guint32 v)
{
  out[0] = (guint8) (v >> 24);
  out[1] = (guint8) (v >> 16);
  out[2] = (guint8) (v >> 8);
  out[3] = (guint8) v;
}

static guint32
read_be32 (const guint8 *in)
{
  return ((guint32) in[0] << 24) | ((guint32) in[1] << 16) |
         ((guint32) in[2] << 8)  |  (guint32) in[3];
}

/* Walks APResponseMessage.challenge.login_crypto_challenge.diffie_hellman
 * to pull out {gs, gs_signature}, or APResponseMessage.login_failed's
 * error_code if the server rejected us outright -- field numbers per
 * research/auth/ (extracted fresh from keyexchange.proto, not from
 * memory). Returns FALSE and sets *error either way on failure. */
static gboolean
parse_ap_response (const guint8 *payload, gsize len,
                   const guint8 **out_gs, gsize *out_gs_len,
                   const guint8 **out_gs_sig, gsize *out_gs_sig_len,
                   GError **error)
{
  const guint8 *challenge_data = NULL; gsize challenge_len = 0;
  if (!pb_find_bytes_field (payload, len, 10, &challenge_data, &challenge_len)) {
    const guint8 *login_failed_data = NULL; gsize login_failed_len = 0;
    if (pb_find_bytes_field (payload, len, 30, &login_failed_data, &login_failed_len)) {
      guint64 error_code = 0;
      pb_find_varint_field (login_failed_data, login_failed_len, 10, &error_code);
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                  "AP rejected handshake, error_code=%" G_GUINT64_FORMAT
                  " (11=PremiumAccountRequired, 2=TryAnotherAP -- see keyexchange.proto ErrorCode)",
                  error_code);
    } else {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                          "APResponseMessage has neither challenge nor login_failed");
    }
    return FALSE;
  }

  const guint8 *lcc_data = NULL; gsize lcc_len = 0;
  if (!pb_find_bytes_field (challenge_data, challenge_len, 10, &lcc_data, &lcc_len)) {
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "APChallenge missing login_crypto_challenge");
    return FALSE;
  }

  const guint8 *dh_chal_data = NULL; gsize dh_chal_len = 0;
  if (!pb_find_bytes_field (lcc_data, lcc_len, 10, &dh_chal_data, &dh_chal_len)) {
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "LoginCryptoChallengeUnion missing diffie_hellman");
    return FALSE;
  }

  if (!pb_find_bytes_field (dh_chal_data, dh_chal_len, 10, out_gs, out_gs_len)) {
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "LoginCryptoDiffieHellmanChallenge missing gs");
    return FALSE;
  }
  if (!pb_find_bytes_field (dh_chal_data, dh_chal_len, 30, out_gs_sig, out_gs_sig_len)) {
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "LoginCryptoDiffieHellmanChallenge missing gs_signature");
    return FALSE;
  }

  return TRUE;
}

static gboolean
perform_handshake (SpotifyApSession *self, GError **error)
{
  GInputStream  *in  = g_io_stream_get_input_stream  (G_IO_STREAM (self->connection));
  GOutputStream *out = g_io_stream_get_output_stream (G_IO_STREAM (self->connection));

  DhLocalKeys local_keys;
  dh_local_keys_generate (&local_keys);

  guint8 client_nonce[16];
#if HAVE_OPENSSL
  RAND_bytes (client_nonce, sizeof (client_nonce));
#else
  for (gsize i = 0; i < sizeof (client_nonce); i++) client_nonce[i] = (guint8) g_random_int ();
#endif

  /* ── Build ClientHello ── */
  g_autoptr(GByteArray) dh_hello = g_byte_array_new ();
  pb_write_bytes_field  (dh_hello, 10, local_keys.public_key, DH_KEY_BYTES);
  pb_write_varint_field (dh_hello, 20, 1);  /* server_keys_known */

  g_autoptr(GByteArray) crypto_hello_union = g_byte_array_new ();
  pb_write_message_field (crypto_hello_union, 10, dh_hello->data, dh_hello->len);

  g_autoptr(GByteArray) build_info = g_byte_array_new ();
  pb_write_varint_field (build_info, 10, 0);          /* product = PRODUCT_CLIENT */
  pb_write_varint_field (build_info, 20, 0);          /* product_flags = PRODUCT_FLAG_NONE */
  pb_write_varint_field (build_info, 30, 8);          /* platform = PLATFORM_LINUX_X86_64 */
  pb_write_varint_field (build_info, 40, 124200290);  /* version = librespot's SPOTIFY_VERSION */

  g_autoptr(GByteArray) client_hello = g_byte_array_new ();
  pb_write_message_field (client_hello, 10, build_info->data, build_info->len);
  pb_write_varint_field  (client_hello, 30, 0);  /* cryptosuites_supported = [CRYPTO_SUITE_SHANNON] */
  pb_write_message_field (client_hello, 50, crypto_hello_union->data, crypto_hello_union->len);
  pb_write_bytes_field   (client_hello, 60, client_nonce, sizeof (client_nonce));
  guint8 padding_byte = 0x1e;
  pb_write_bytes_field   (client_hello, 70, &padding_byte, 1);

  /* ── Frame + send, accumulating every exchanged byte for compute_keys() ── */
  g_autoptr(GByteArray) accumulator = g_byte_array_new ();

  guint8 hello_prefix[6];
  hello_prefix[0] = 0x00; hello_prefix[1] = 0x04;
  write_be32 (hello_prefix + 2, 2 + 4 + client_hello->len);
  g_byte_array_append (accumulator, hello_prefix, sizeof (hello_prefix));
  g_byte_array_append (accumulator, client_hello->data, client_hello->len);

  if (!g_output_stream_write_all (out, accumulator->data, accumulator->len,
                                  NULL, self->cancellable, error))
    return FALSE;

  /* ── Receive APResponseMessage ── */
  guint8 resp_size_be[4];
  if (!g_input_stream_read_all (in, resp_size_be, sizeof (resp_size_be),
                                NULL, self->cancellable, error))
    return FALSE;

  guint32 resp_total = read_be32 (resp_size_be);
  if (resp_total < 4 || resp_total > HANDSHAKE_MAX_RESPONSE) {
    /*
     * Log the raw bytes, not just the decoded number. This fires intermittently
     * against some access points and retrying a different one succeeds, so the
     * value itself is the only evidence of what went wrong -- and it is
     * informative: one observed failure decoded to 872415232 = 0x34000000,
     * which is the plausible length 0x34 sitting in the top byte rather than
     * the bottom, i.e. the stream one position out of step rather than random
     * garbage. Whether that is a short greeting from the server, a stale
     * socket, or something on our side is not yet known; without the bytes
     * there is nothing to reason from.
     */
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "implausible handshake response size: %u (raw bytes %02x %02x %02x %02x)",
                resp_total, resp_size_be[0], resp_size_be[1],
                resp_size_be[2], resp_size_be[3]);
    return FALSE;
  }
  guint32 resp_payload_len = resp_total - 4;
  g_autofree guint8 *resp_payload = g_malloc (resp_payload_len);
  if (!g_input_stream_read_all (in, resp_payload, resp_payload_len,
                                NULL, self->cancellable, error))
    return FALSE;

  g_byte_array_append (accumulator, resp_size_be, sizeof (resp_size_be));
  g_byte_array_append (accumulator, resp_payload, resp_payload_len);

  const guint8 *gs = NULL, *gs_sig = NULL;
  gsize gs_len = 0, gs_sig_len = 0;
  if (!parse_ap_response (resp_payload, resp_payload_len, &gs, &gs_len, &gs_sig, &gs_sig_len, error))
    return FALSE;

  if (!hs_verify_server_signature (gs, gs_len, gs_sig, gs_sig_len)) {
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "AP server signature verification failed -- possible MITM, or "
                        "AP_SERVER_KEY in handshake_constants.h is stale");
    return FALSE;
  }

  guint8 shared_secret[DH_KEY_BYTES];
  if (!dh_compute_shared_secret (&local_keys, gs, gs_len, shared_secret, sizeof (shared_secret))) {
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "DH shared secret computation failed");
    return FALSE;
  }

  guint8 challenge_response[HS_CHALLENGE_LEN];
  guint8 send_key[HS_SEND_KEY_LEN], recv_key[HS_RECV_KEY_LEN];
  if (!hs_compute_keys (shared_secret, sizeof (shared_secret),
                        accumulator->data, accumulator->len,
                        challenge_response, send_key, recv_key)) {
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "HMAC key derivation failed");
    return FALSE;
  }

  /* ── Build + send ClientResponsePlaintext ──
   * pow_response (field 20) and crypto_response (field 30) are sent
   * as empty embedded messages -- librespot does the same
   * (mut_or_insert_default with no sub-fields set), matching what
   * the server actually expects here rather than real PoW/crypto
   * challenge answers. */
  g_autoptr(GByteArray) dh_response = g_byte_array_new ();
  pb_write_bytes_field (dh_response, 10, challenge_response, sizeof (challenge_response));

  g_autoptr(GByteArray) crypto_response_union = g_byte_array_new ();
  pb_write_message_field (crypto_response_union, 10, dh_response->data, dh_response->len);

  g_autoptr(GByteArray) client_response = g_byte_array_new ();
  pb_write_message_field (client_response, 10, crypto_response_union->data, crypto_response_union->len);
  pb_write_message_field (client_response, 20, NULL, 0);  /* pow_response, empty */
  pb_write_message_field (client_response, 30, NULL, 0);  /* crypto_response, empty */

  guint8 resp2_size_be[4];
  write_be32 (resp2_size_be, 4 + client_response->len);

  if (!g_output_stream_write_all (out, resp2_size_be, sizeof (resp2_size_be), NULL, NULL, error))
    return FALSE;
  if (!g_output_stream_write_all (out, client_response->data, client_response->len, NULL, NULL, error))
    return FALSE;

  /* ── Encryption starts now ── */
  shannon_key_setup (&self->send_cipher, send_key, sizeof (send_key));
  shannon_key_setup (&self->recv_cipher, recv_key, sizeof (recv_key));
  self->send_nonce = 0;
  self->recv_nonce = 0;
  shannon_nonce_u32 (&self->send_cipher, self->send_nonce);
  shannon_nonce_u32 (&self->recv_cipher, self->recv_nonce);

  self->connected = TRUE;
  self->disconnect_emitted = FALSE;
  return TRUE;
}

static void
on_tcp_connected (GObject *source, GAsyncResult *result, gpointer user_data)
{
  GTask *task = user_data;
  ConnectClosure *cl = g_task_get_task_data (task);
  g_autoptr(GError) err = NULL;

  GSocketConnection *conn = g_socket_client_connect_to_host_finish (
    G_SOCKET_CLIENT (source), result, &err);

  if (!conn) {
    g_task_return_error (task, err ? g_steal_pointer (&err) :
      g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "AP connect failed"));
    return;
  }

  cl->session->connection = conn;

  g_autoptr(GError) hs_err = NULL;
  if (!perform_handshake (cl->session, &hs_err)) {
    g_warning ("ap.c: handshake failed: %s", hs_err ? hs_err->message : "unknown error");
    g_task_return_error (task, g_steal_pointer (&hs_err));
    return;
  }

  g_message ("ap.c: handshake completed, encrypted channel established");
  g_task_return_boolean (task, TRUE);
}

static void
on_host_resolved (GObject *source, GAsyncResult *result, gpointer user_data)
{
  GTask *task = user_data;
  ConnectClosure *cl = g_task_get_task_data (task);

  g_autofree gchar *hostport = g_task_propagate_pointer (G_TASK (result), NULL);
  if (!hostport) hostport = g_strdup_printf ("%s:%d", AP_FALLBACK_HOST, AP_FALLBACK_PORT);

  gchar **parts = g_strsplit (hostport, ":", 2);
  const gchar *host = parts[0];
  guint16 port = parts[1] ? (guint16) g_ascii_strtoull (parts[1], NULL, 10) : AP_FALLBACK_PORT;

  cl->session->client = g_socket_client_new ();
  g_socket_client_connect_to_host_async (cl->session->client, host, port,
                                         cl->session->cancellable,
                                         on_tcp_connected, task);
  g_strfreev (parts);
  (void) source;
}

static void
connect_closure_free (ConnectClosure *cl)
{
  g_free (cl->access_token);
  g_free (cl);
}

void
spotifygtk_ap_session_connect (SpotifyApSession *self, const gchar *access_token,
                               GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_AP_SESSION (self));

  GTask *task = g_task_new (self, self->cancellable, callback, user_data);
  ConnectClosure *cl = g_new0 (ConnectClosure, 1);
  cl->session = self;
  cl->access_token = g_strdup (access_token);
  g_task_set_task_data (task, cl, (GDestroyNotify) connect_closure_free);

  resolve_ap_host (self->cancellable, on_host_resolved, task);
}

gboolean
spotifygtk_ap_session_connect_finish (SpotifyApSession *self, GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}

/* ── Post-handshake receive loop ─────────────────────────────────────────────
 * Ported against codec.rs's decode path: read a 3-byte header, Shannon-
 * decrypt it (re-nonced from recv_nonce first, same as the send side),
 * pull cmd+len out, read that many payload bytes + the trailing 4-byte
 * MAC, decrypt the payload (continuing the same per-packet keystream
 * the header started), then verify the MAC before dispatching to a
 * handler.
 *
 * Both reads must accumulate TCP fragments asynchronously. A short read is
 * not EOF, and receiving a header does not guarantee its body is buffered. */

static void start_next_read (SpotifyApSession *self);

static void
emit_disconnected_once (SpotifyApSession *self, GError *error)
{
  if (self->disconnect_emitted)
    return;
  self->disconnect_emitted = TRUE;
  g_signal_emit (self, signals[SIG_DISCONNECTED], 0, error);
}

static void
on_payload_read (GObject *source, GAsyncResult *result, gpointer user_data);

typedef struct {
  SpotifyApSession *self;
  GSocketConnection *connection;
  guint8 header[3];
  guint8 *body;
  guint16 length;
} PacketRead;

static void
packet_read_free (PacketRead *read)
{
  g_free (read->body);
  g_object_unref (read->connection);
  g_object_unref (read->self);
  g_free (read);
}

static gboolean
packet_read_finish (PacketRead *read, GObject *source, GAsyncResult *result,
                    gsize expected)
{
  g_autoptr(GError) err = NULL;
  gsize received = 0;
  gboolean ok = g_input_stream_read_all_finish (G_INPUT_STREAM (source), result,
                                                &received, &err);
  SpotifyApSession *self = read->self;
  /* A callback from an explicitly closed/replaced connection must not tear
   * down a newer session or dispatch an old packet into it. */
  if (!self->connected || self->connection != read->connection)
    return FALSE;
  if (ok && received == expected)
    return TRUE;
  self->header_read_pending = FALSE;
  if (!err)
    err = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED,
                               "AP connection closed during packet read");
  g_message ("ap.c: receive loop stopped: %s", err->message);
  spotifygtk_ap_session_disconnect (self);
  emit_disconnected_once (self, err);
  return FALSE;
}

static void
on_header_read (GObject *source, GAsyncResult *result, gpointer user_data)
{
  PacketRead *read = user_data;
  SpotifyApSession *self = read->self;
  if (!packet_read_finish (read, source, result, sizeof read->header)) {
    packet_read_free (read);
    return;
  }
  shannon_nonce_u32 (&self->recv_cipher, self->recv_nonce);
  shannon_decrypt (&self->recv_cipher, read->header, sizeof read->header);
  read->length = (guint16) ((read->header[1] << 8) | read->header[2]);
  read->body = g_malloc ((gsize) read->length + 4);
  g_input_stream_read_all_async (G_INPUT_STREAM (source), read->body,
                                 (gsize) read->length + 4, G_PRIORITY_DEFAULT,
                                 self->cancellable, on_payload_read, read);
}

static void
on_payload_read (GObject *source, GAsyncResult *result, gpointer user_data)
{
  PacketRead *read = user_data;
  SpotifyApSession *self = read->self;
  if (!packet_read_finish (read, source, result, (gsize) read->length + 4)) {
    packet_read_free (read);
    return;
  }
  ApCommandId cmd = (ApCommandId) read->header[0];
  guint16 pay_len = read->length;
  guint8 *payload_ptr = read->body;
  if (pay_len > 0)
    shannon_decrypt (&self->recv_cipher, payload_ptr, pay_len);

  const guint8 *expected_mac = read->body + pay_len;
  if (!shannon_check_mac (&self->recv_cipher, expected_mac, 4)) {
    g_warning ("ap.c: MAC verification failed on incoming packet (cmd=0x%02x) -- "
              "dropping connection, this should never happen on a correct wire", cmd);
    spotifygtk_ap_session_disconnect (self);
    g_autoptr(GError) mac_err = g_error_new (G_IO_ERROR, G_IO_ERROR_FAILED,
                                             "MAC verification failed on incoming packet (cmd=0x%02x)", cmd);
    emit_disconnected_once (self, mac_err);
    packet_read_free (read);
    return;
  }

  /* Answer the access point's keepalive before anything else.
   *
   * Spotify's AP pings periodically and closes the connection on a client that
   * does not pong -- which surfaces as "An existing connection was forcibly
   * closed by the remote host" some time after login, with nothing else in the
   * log to explain it. The reply is the same four payload bytes back under
   * opcode 0x49.
   *
   * Handled here rather than left to callers so every AP consumer gets it: the
   * session and the playback engine both hold long-lived connections, and
   * neither had any reason to know the protocol needs this. */
  if (cmd == AP_CMD_PING) {
    /* Must not return early here: the tail of this function bumps recv_nonce
     * and queues the next read. Skipping either desyncs the Shannon stream --
     * every later packet then fails its MAC -- and stops the receive loop. */
    spotifygtk_ap_session_send (self, AP_CMD_PONG, payload_ptr, pay_len);
  } else if (cmd == AP_CMD_PONG_ACK) {
    /* The server acknowledging our pong. Nothing to do, but recognise it so it
     * is not logged as an unhandled packet. */
  } else {
    ApPacketHandler handler = g_hash_table_lookup (self->handlers, GUINT_TO_POINTER (cmd));
    if (handler) {
      gpointer hdata2 = g_hash_table_lookup (self->handler_data, GUINT_TO_POINTER (cmd));
      handler (self, cmd, payload_ptr, pay_len, hdata2);
    } else {
      g_message ("ap.c: no handler registered for incoming cmd=0x%02x (%u bytes), ignoring",
                cmd, pay_len);
    }
  }

  if (self->connected && self->connection == read->connection) {
    self->recv_nonce++;
    self->header_read_pending = FALSE;
    start_next_read (self);
  }

  /* The next packet owns a separate reference and buffer. */
  packet_read_free (read);
}

static void
start_next_read (SpotifyApSession *self)
{
  if (!self->connected || !self->connection || self->header_read_pending)
    return;

  /* Retain the session, connection and buffers across both async reads. */
  PacketRead *read = g_new0 (PacketRead, 1);
  read->self = g_object_ref (self);
  read->connection = g_object_ref (self->connection);
  self->header_read_pending = TRUE;

  GInputStream *in = g_io_stream_get_input_stream (G_IO_STREAM (self->connection));
  g_input_stream_read_all_async (in, read->header, sizeof read->header,
                                 G_PRIORITY_DEFAULT, self->cancellable,
                                 on_header_read, read);
}

void
spotifygtk_ap_session_start_receiving (SpotifyApSession *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_AP_SESSION (self));
  start_next_read (self);
}

/* ── Login ────────────────────────────────────────────────────────────────── */

typedef struct {
  SpotifyApSession *session;
  ApLoginCallback   callback;
  gpointer          user_data;
  gulong            disconnect_handler_id;
} LoginClosure;

static void
login_closure_finish (LoginClosure *lc, SpotifyApSession *session)
{
  /* Common cleanup shared by all three ways a pending login can
   * resolve (APWelcome, AuthFailure, or the connection dropping
   * before either arrives) -- unregister both packet handlers and
   * the "disconnected" listener, then free the closure. Centralized
   * here so a future fourth resolution path can't forget a step. */
  spotifygtk_ap_session_set_handler (session, AP_CMD_APWELCOME, NULL, NULL);
  spotifygtk_ap_session_set_handler (session, AP_CMD_AUTH_FAILURE, NULL, NULL);
  if (lc->disconnect_handler_id)
    g_signal_handler_disconnect (session, lc->disconnect_handler_id);
  g_free (lc);
}

static void
on_apwelcome (SpotifyApSession *session, ApCommandId cmd,
             const guint8 *payload, gsize len, gpointer user_data)
{
  (void) cmd;
  LoginClosure *lc = user_data;

  /* Field numbers per authentication.proto's APWelcome, re-verified
   * against the schema directly rather than trusted from an earlier
   * pass in this file -- canonical_username is 0xa, NOT 0x14 (that's
   * account_type_logged_in, a varint enum). The earlier wrong number
   * meant a length-delimited lookup at 0x14 correctly found nothing,
   * which is exactly why login succeeded but no username ever
   * printed: this went unnoticed because login itself still worked,
   * only the username extraction was silently broken. */
  const guint8 *username_data = NULL; gsize username_len = 0;
  pb_find_bytes_field (payload, len, 0xa, &username_data, &username_len);

  g_free (session->welcome_username);
  session->welcome_username = username_data
    ? g_strndup ((const gchar *) username_data, username_len) : NULL;
  session->logged_in = TRUE;

  /* reusable_auth_credentials (0x28) + its type (0x1e, varint enum) --
   * this is what login5's StoredCredential needs downstream (NOT the
   * original OAuth token from native_auth). See research/playback/. */
  const guint8 *creds_data = NULL; gsize creds_len = 0;
  if (pb_find_bytes_field (payload, len, 0x28, &creds_data, &creds_len)) {
    g_free (session->reusable_creds);
    session->reusable_creds = g_memdup2 (creds_data, creds_len);
    session->reusable_creds_len = creds_len;
  } else {
    g_warning ("ap.c: APWelcome missing reusable_auth_credentials -- "
              "login5/spclient calls will not be possible");
  }
  pb_find_varint_field (payload, len, 0x1e, &session->reusable_creds_type);

  g_message ("ap.c: login succeeded%s%s", session->welcome_username ? " as " : "",
            session->welcome_username ? session->welcome_username : "");

  if (lc->callback) lc->callback (TRUE, session->welcome_username, NULL, lc->user_data);

  login_closure_finish (lc, session);
}

static void
on_auth_failure (SpotifyApSession *session, ApCommandId cmd,
                 const guint8 *payload, gsize len, gpointer user_data)
{
  (void) cmd;
  LoginClosure *lc = user_data;

  guint64 error_code = 0;
  pb_find_varint_field (payload, len, 10, &error_code);  /* APLoginFailed.error_code */

  /* Values per keyexchange.proto's ErrorCode enum, see research/auth/. */
  const gchar *desc = "unknown error";
  switch (error_code) {
    case 0x0:  desc = "ProtocolError"; break;
    case 0x2:  desc = "TryAnotherAP"; break;
    case 0x5:  desc = "BadConnectionId"; break;
    case 0x9:  desc = "TravelRestriction"; break;
    case 0xb:  desc = "PremiumAccountRequired"; break;
    case 0xc:  desc = "BadCredentials"; break;
    case 0xd:  desc = "CouldNotValidateCredentials"; break;
    case 0xe:  desc = "AccountExists"; break;
    case 0xf:  desc = "ExtraVerificationRequired"; break;
    case 0x10: desc = "InvalidAppKey"; break;
    case 0x11: desc = "ApplicationBanned"; break;
  }

  GError *err = g_error_new (G_IO_ERROR, G_IO_ERROR_FAILED,
                             "AP login failed: %s (code 0x%" G_GINT64_MODIFIER "x)",
                             desc, error_code);
  g_warning ("ap.c: %s", err->message);

  if (lc->callback) lc->callback (FALSE, NULL, err, lc->user_data);
  g_error_free (err);

  login_closure_finish (lc, session);
}

static void
on_session_disconnected_during_login (SpotifyApSession *session, GError *error, gpointer user_data)
{
  LoginClosure *lc = user_data;

  /* Remove this closure before invoking arbitrary caller code.  Disconnecting
   * the currently-running handler is supported by GObject: this invocation
   * continues, while a second terminal read error cannot invoke us again with
   * the LoginClosure we free below.  Payload and header reads can both report
   * the same socket shutdown, so leaving the handler installed is a real UAF,
   * not merely redundant error reporting. */
  if (lc->disconnect_handler_id) {
    g_signal_handler_disconnect (session, lc->disconnect_handler_id);
    lc->disconnect_handler_id = 0;
  }

  /* The connection dropped (closed, read failure, or MAC failure)
   * before either APWelcome or AuthFailure arrived. Spotify's AP
   * service doesn't always send a structured AuthFailure for a
   * rejected login (a clearly invalid token, for instance, can just
   * get the raw connection closed) -- this is what lets that case
   * fail fast as a login failure, instead of the caller waiting out
   * its own timeout for a structured response that was never coming. */
  GError *login_err = g_error_new (G_IO_ERROR, G_IO_ERROR_FAILED,
                                   "AP connection dropped before login completed%s%s",
                                   error ? ": " : "", error ? error->message : "");
  g_warning ("ap.c: %s", login_err->message);

  if (lc->callback) lc->callback (FALSE, NULL, login_err, lc->user_data);
  g_error_free (login_err);

  login_closure_finish (lc, session);
}

void
spotifygtk_ap_session_login (SpotifyApSession *self, const gchar *spotify_username,
                             const gchar *oauth_access_token,
                             ApLoginCallback callback, gpointer user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_AP_SESSION (self));

  if (!self->connected) {
    GError *err = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED,
                                       "login attempted before handshake completed");
    if (callback) callback (FALSE, NULL, err, user_data);
    g_error_free (err);
    return;
  }

  /* LoginCredentials: username (field 0x0a), typ (0x14, enum
   * AuthenticationType -- AUTHENTICATION_SPOTIFY_TOKEN = 8 per
   * authentication.proto), auth_data (0x1e, the raw token bytes). */
  g_autoptr(GByteArray) login_credentials = g_byte_array_new ();
  if (spotify_username && *spotify_username)
    pb_write_bytes_field (login_credentials, 0x0a,
                          (const guint8 *) spotify_username, strlen (spotify_username));
  pb_write_varint_field (login_credentials, 0x14, 3);  /* AUTHENTICATION_SPOTIFY_TOKEN (0x3 per authentication.proto) */
  pb_write_bytes_field  (login_credentials, 0x1e,
                        (const guint8 *) oauth_access_token, strlen (oauth_access_token));

  /* SystemInfo (authentication.proto): cpu_family (0x0a, REQUIRED)
   * and os (0x3c, REQUIRED) -- a previous version of this function
   * sent SystemInfo entirely empty, which is invalid proto2 (both
   * fields lack defaults) and is the most likely reason a live login
   * attempt got a fast, silent connection close instead of a
   * structured AuthFailure: a strict server-side parser is entitled
   * to hard-reject a message missing required fields rather than
   * respond gracefully. Values below match librespot's own
   * connection/mod.rs construction for a Linux x86_64 build:
   * CPU_X86_64 = 0x2, OS_LINUX = 0x5 (both per authentication.proto's
   * enums, re-verified against the source, not reused from memory of
   * an earlier pass in this file). system_information_string (0x5a)
   * and device_id (0x64) are optional but included for parity with
   * librespot's real client, which always sends them. */
  g_autoptr(GByteArray) system_info = g_byte_array_new ();
  pb_write_varint_field (system_info, 0x0a, 0x2);  /* cpu_family = CPU_X86_64 */
  pb_write_varint_field (system_info, 0x3c, 0x5);  /* os = OS_LINUX */
  {
    g_autofree gchar *sysinfo_str = g_strdup_printf ("spotify-native-%s", APP_VERSION);
    pb_write_bytes_field (system_info, 0x5a, (const guint8 *) sysinfo_str, strlen (sysinfo_str));
  }
  pb_write_bytes_field (system_info, 0x64, (const guint8 *) "spotifygtk-native", 17);

  /* ClientResponseEncrypted: login_credentials (0x0a, required),
   * system_info (0x32, required -- NOT 0x14, which is actually
   * account_creation on this message; a prior version of this
   * function used 0x14 by mistake, meaning even a correctly-built
   * SystemInfo would have landed in the wrong field entirely).
   * version_string (0x46, optional) included for parity with
   * librespot's real client. */
  g_autoptr(GByteArray) client_response = g_byte_array_new ();
  pb_write_message_field (client_response, 0x0a, login_credentials->data, login_credentials->len);
  pb_write_message_field (client_response, 0x32, system_info->data, system_info->len);
  {
    const gchar *version_str = "spotify-native " APP_VERSION;
    pb_write_bytes_field (client_response, 0x46, (const guint8 *) version_str, strlen (version_str));
  }

  LoginClosure *lc = g_new0 (LoginClosure, 1);
  lc->session   = self;
  lc->callback  = callback;
  lc->user_data = user_data;

  spotifygtk_ap_session_set_handler (self, AP_CMD_APWELCOME,    on_apwelcome,    lc);
  spotifygtk_ap_session_set_handler (self, AP_CMD_AUTH_FAILURE, on_auth_failure, lc);
  lc->disconnect_handler_id = g_signal_connect (self, "disconnected",
                                                G_CALLBACK (on_session_disconnected_during_login), lc);

  spotifygtk_ap_session_send (self, AP_CMD_LOGIN, client_response->data, client_response->len);
}

const gchar *
spotifygtk_ap_session_get_username (SpotifyApSession *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_AP_SESSION (self), NULL);
  return self->welcome_username;
}

const guint8 *
spotifygtk_ap_session_get_reusable_creds (SpotifyApSession *self, gsize *out_len)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_AP_SESSION (self), NULL);
  if (out_len) *out_len = self->reusable_creds_len;
  return self->reusable_creds;
}

guint64
spotifygtk_ap_session_get_reusable_creds_type (SpotifyApSession *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_AP_SESSION (self), 0);
  return self->reusable_creds_type;
}

void
spotifygtk_ap_session_disconnect (SpotifyApSession *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_AP_SESSION (self));
  if (self->connection) {
    g_io_stream_close (G_IO_STREAM (self->connection), NULL, NULL);
    g_clear_object (&self->connection);
  }
  self->connected = FALSE;
  self->logged_in = FALSE;
  self->header_read_pending = FALSE;
}

gboolean
spotifygtk_ap_session_is_live (SpotifyApSession *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_AP_SESSION (self), FALSE);
  return self->connected && self->logged_in && self->connection != NULL;
}

static void
spotifygtk_ap_session_dispose (GObject *object)
{
  SpotifyApSession *self = SPOTIFYGTK_AP_SESSION (object);
  spotifygtk_ap_session_disconnect (self);
  g_clear_object (&self->client);
  g_clear_object (&self->cancellable);
  g_clear_pointer (&self->handlers, g_hash_table_unref);
  g_clear_pointer (&self->handler_data, g_hash_table_unref);
  G_OBJECT_CLASS (spotifygtk_ap_session_parent_class)->dispose (object);
}

static void
spotifygtk_ap_session_finalize (GObject *object)
{
  SpotifyApSession *self = SPOTIFYGTK_AP_SESSION (object);
  g_mutex_clear (&self->audio_key_sequence_lock);
  g_free (self->welcome_username);
  g_free (self->reusable_creds);
  G_OBJECT_CLASS (spotifygtk_ap_session_parent_class)->finalize (object);
}

static void
spotifygtk_ap_session_class_init (SpotifyApSessionClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose  = spotifygtk_ap_session_dispose;
  G_OBJECT_CLASS (klass)->finalize = spotifygtk_ap_session_finalize;

  signals[SIG_DISCONNECTED] =
    g_signal_new ("disconnected", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_POINTER);
}

static void
spotifygtk_ap_session_init (SpotifyApSession *self)
{
  g_mutex_init (&self->audio_key_sequence_lock);
  self->handlers     = g_hash_table_new (NULL, NULL);
  self->handler_data = g_hash_table_new (NULL, NULL);
}

SpotifyApSession *
spotifygtk_ap_session_new (void)
{
  return g_object_new (SPOTIFYGTK_TYPE_AP_SESSION, NULL);
}

guint32
spotifygtk_ap_session_next_audio_key_sequence (SpotifyApSession *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_AP_SESSION (self), 0);
  g_mutex_lock (&self->audio_key_sequence_lock);
  guint32 sequence = self->audio_key_sequence++;
  g_mutex_unlock (&self->audio_key_sequence_lock);
  return sequence;
}

void
spotifygtk_ap_session_set_cancellable (SpotifyApSession *self, GCancellable *cancellable)
{
  g_return_if_fail (SPOTIFYGTK_IS_AP_SESSION (self));
  g_set_object (&self->cancellable, cancellable);
}
