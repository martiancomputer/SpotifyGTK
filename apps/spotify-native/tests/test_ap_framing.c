/* Exercise the real receive loop without connecting to Spotify. */
#include "../src/spotify/ap.c"
#include "../src/spotify/audio_key.h"

typedef struct {
  SpotifyApSession *session;
  GSocketConnection *peer;
  guint packets, disconnects;
} Fixture;

static void
received (SpotifyApSession *session, ApCommandId cmd,
          const guint8 *payload, gsize length, gpointer data)
{
  Fixture *f = data;
  g_assert_cmpuint (length, ==, 4);
  g_assert_cmpmem (payload, length, "test", 4);
  f->packets++;
  (void) session;
  (void) cmd;
}

static void
disconnected (SpotifyApSession *session, GError *error, gpointer data)
{
  ((Fixture *) data)->disconnects++;
  g_assert_nonnull (error);
  (void) session;
}

static void
setup (Fixture *f, gconstpointer data)
{
  g_autoptr(GSocketListener) listener = g_socket_listener_new ();
  g_autoptr(GSocketClient) client = g_socket_client_new ();
  g_autoptr(GError) error = NULL;
  guint16 port = g_socket_listener_add_any_inet_port (listener, NULL, &error);
  g_assert_no_error (error);
  f->peer = g_socket_client_connect_to_host (client, "localhost", port, NULL, &error);
  g_assert_no_error (error);
  f->session = spotifygtk_ap_session_new ();
  f->session->connection = g_socket_listener_accept (listener, NULL, NULL, &error);
  g_assert_no_error (error);
  f->session->connected = TRUE;
  guint8 key[32] = {0};
  shannon_key_setup (&f->session->recv_cipher, key, sizeof key);
  shannon_key_setup (&f->session->send_cipher, key, sizeof key);
  spotifygtk_ap_session_set_handler (f->session, AP_CMD_MERCURY_REQ, received, f);
  g_signal_connect (f->session, "disconnected", G_CALLBACK (disconnected), f);
  spotifygtk_ap_session_start_receiving (f->session);
  (void) data;
}

static void
pump (guint milliseconds)
{
  gint64 deadline = g_get_monotonic_time () + milliseconds * 1000;
  do {
    while (g_main_context_iteration (NULL, FALSE)) {}
    g_usleep (1000);
  } while (g_get_monotonic_time () < deadline);
}

static void
teardown (Fixture *f, gconstpointer data)
{
  spotifygtk_ap_session_disconnect (f->session);
  g_io_stream_close (G_IO_STREAM (f->peer), NULL, NULL);
  pump (20); /* finish the cancelled/closed read before dropping the fixture */
  g_object_unref (f->peer);
  g_object_unref (f->session);
  (void) data;
}

static void
make_packet (guint8 packet[11], guint nonce)
{
  guint8 key[32] = {0};
  ShannonCipher cipher;
  shannon_key_setup (&cipher, key, sizeof key);
  shannon_nonce_u32 (&cipher, nonce);
  packet[0] = AP_CMD_MERCURY_REQ;
  packet[1] = 0;
  packet[2] = 4;
  memcpy (packet + 3, "test", 4);
  shannon_encrypt (&cipher, packet, 7);
  shannon_finish (&cipher, packet + 7, 4);
}

static void
write_bytes (Fixture *f, const guint8 *bytes, gsize size)
{
  g_autoptr(GError) error = NULL;
  g_assert_true (g_output_stream_write_all (
    g_io_stream_get_output_stream (G_IO_STREAM (f->peer)), bytes, size,
    NULL, NULL, &error));
  g_assert_no_error (error);
}

static void
fragmented (Fixture *f, gconstpointer data)
{
  guint8 packet[11];
  make_packet (packet, 0);
  /* Each header byte arrives on a different main-loop turn. */
  for (guint i = 0; i < 3; i++) {
    write_bytes (f, packet + i, 1);
    pump (10);
    g_assert_cmpuint (f->disconnects, ==, 0);
    g_assert_cmpuint (f->packets, ==, 0);
  }
  /* The main loop remains responsive while an incomplete body is pending. */
  write_bytes (f, packet + 3, 2);
  pump (10);
  g_assert_cmpuint (f->packets, ==, 0);
  write_bytes (f, packet + 5, 6);
  pump (30);
  g_assert_cmpuint (f->packets, ==, 1);
  make_packet (packet, 1);
  write_bytes (f, packet, sizeof packet);
  pump (30);
  g_assert_cmpuint (f->packets, ==, 2);
  g_assert_cmpuint (f->session->recv_nonce, ==, 2);
  g_assert_cmpuint (f->disconnects, ==, 0);
  (void) data;
}

static void
truncated (Fixture *f, gconstpointer data)
{
  guint8 packet[11];
  make_packet (packet, 0);
  write_bytes (f, packet, GPOINTER_TO_UINT (data));
  g_io_stream_close (G_IO_STREAM (f->peer), NULL, NULL);
  pump (30);
  g_assert_cmpuint (f->packets, ==, 0);
  g_assert_cmpuint (f->disconnects, ==, 1);
  g_assert_false (f->session->connected);
}

static void
intentional_close (Fixture *f, gconstpointer data)
{
  spotifygtk_ap_session_disconnect (f->session);
  pump (30);
  g_assert_cmpuint (f->disconnects, ==, 0);
  g_assert_cmpuint (f->packets, ==, 0);
  (void) data;
}

typedef struct {
  guint calls;
  guint8 key[AUDIO_KEY_LEN];
} KeyResult;

static void
key_received (const guint8 *key, GError *error, gpointer data)
{
  KeyResult *result = data;
  g_assert_no_error (error);
  g_assert_nonnull (key);
  result->calls++;
  memcpy (result->key, key, AUDIO_KEY_LEN);
}

static void
audio_key_track_replacement (Fixture *f, gconstpointer data)
{
  guint8 track_gid[16] = {1}, file_id[20] = {2}, transport_key[32] = {0};
  g_socket_set_timeout (g_socket_connection_get_socket (f->peer), 2);
  for (guint i = 0; i < 3; i++) {
    /* Match playback: replace the audio-key client, retaining the same AP. */
    g_autoptr(SpotifyAudioKeyClient) client = spotifygtk_audio_key_client_new (f->session);
    KeyResult result = {0};
    spotifygtk_audio_key_request (client, track_gid, sizeof track_gid,
                                  file_id, sizeof file_id, key_received, &result);

    guint8 frame[49]; /* encrypted header + 42-byte request + MAC */
    gsize read;
    g_autoptr(GError) error = NULL;
    g_assert_true (g_input_stream_read_all (
      g_io_stream_get_input_stream (G_IO_STREAM (f->peer)), frame, sizeof frame,
      &read, NULL, &error));
    g_assert_no_error (error);
    g_assert_cmpuint (read, ==, sizeof frame);
    ShannonCipher cipher;
    shannon_key_setup (&cipher, transport_key, sizeof transport_key);
    shannon_nonce_u32 (&cipher, i);
    shannon_decrypt (&cipher, frame, 45);
    g_assert_true (shannon_check_mac (&cipher, frame + 45, 4));
    g_assert_cmpuint (frame[0], ==, AP_CMD_REQUEST_KEY);
    g_assert_cmpuint (frame[1], ==, 0);
    g_assert_cmpuint (frame[2], ==, 42);
    guint32 sequence = ((guint32) frame[39] << 24) | ((guint32) frame[40] << 16) |
                       ((guint32) frame[41] << 8) | frame[42];
    g_assert_cmpuint (sequence, ==, i);

    if (i > 0) {
      guint8 stale_error[6] = {0, 0, 0, i - 1, 0, 2};
      g_test_expect_message (NULL, G_LOG_LEVEL_WARNING, "*pending=no, code=2)*");
      spotifygtk_audio_key_handle_error (client, stale_error, sizeof stale_error);
      g_test_assert_expected_messages ();
      g_assert_cmpuint (result.calls, ==, 0);
    }
    guint8 reply[20] = {0, 0, 0, i};
    memset (reply + 4, 0x5a, AUDIO_KEY_LEN);
    spotifygtk_audio_key_handle_response (client, reply, sizeof reply);
    g_assert_cmpuint (result.calls, ==, 1);
    g_assert_cmpmem (result.key, sizeof result.key, reply + 4, AUDIO_KEY_LEN);
  }
  (void) data;
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add ("/ap/fragmented-header-and-body", Fixture, NULL, setup, fragmented, teardown);
  g_test_add ("/ap/truncated-header", Fixture, GUINT_TO_POINTER (1), setup, truncated, teardown);
  g_test_add ("/ap/truncated-body", Fixture, GUINT_TO_POINTER (5), setup, truncated, teardown);
  g_test_add ("/ap/intentional-close", Fixture, NULL, setup, intentional_close, teardown);
  g_test_add ("/ap/audio-key-track-replacement", Fixture, NULL, setup,
              audio_key_track_replacement, teardown);
  return g_test_run ();
}
