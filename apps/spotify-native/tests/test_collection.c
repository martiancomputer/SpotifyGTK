/*
 * test_collection.c — Byte-exact checks on the collection WriteRequest.
 *
 * The Mercury endpoint for collection writes is unknown (librespot has no
 * write path to copy). That makes it worth pinning the part that *is* known
 * down to the byte: if a live write fails, these tests are what let the
 * failure be attributed to the endpoint rather than to a malformed payload.
 *
 * Expected encodings below are computed by hand from collection2v2.proto
 * rather than captured from the encoder, so they cannot agree with a bug in
 * it -- the same discipline the base62 and duration tests in this suite use.
 */

#include <glib.h>
#include <string.h>

#include "spotify/collection.h"
#include "spotify/playlist.h"
#include "spotify/protobuf_min.h"

static gboolean capture_playlist_transport;
static MercuryCallback captured_callback;
static gpointer captured_data;
static GBytes *captured_payload;
static guint captured_requests;
static MercuryMethod captured_method;

/* Transport stubs. These tests exercise the encoder, and linking the real
 * Mercury would drag in the AP connection, Shannon and OpenSSL for code that
 * never runs here. spotifygtk_collection_write() is not called by any test;
 * these exist only to satisfy the linker. */
void
spotifygtk_mercury_request (SpotifyMercury *self, MercuryMethod method,
                            const gchar *uri, GBytes *payload,
                            MercuryCallback callback, gpointer user_data)
{
  (void) self; (void) method; (void) uri; (void) payload;
  (void) callback; (void) user_data;
}

void
spotifygtk_mercury_request_full (SpotifyMercury *self, MercuryMethod method,
                                 const gchar *method_override, const gchar *uri,
                                 GBytes *payload, MercuryCallback callback,
                                 gpointer user_data)
{
  (void) self; (void) method; (void) method_override; (void) uri;
  if (capture_playlist_transport) {
    captured_requests++; captured_method = method;
    captured_callback = callback; captured_data = user_data;
    g_clear_pointer (&captured_payload, g_bytes_unref);
    if (payload) captured_payload = g_bytes_ref (payload);
  }
  (void) payload; (void) callback; (void) user_data;
}

void
spotifygtk_mercury_set_content_type (SpotifyMercury *self, const gchar *content_type)
{
  (void) self; (void) content_type;
}

GType
spotifygtk_mercury_get_type (void)
{
  return G_TYPE_OBJECT;
}

#define URI_A "spotify:track:4uLU6hMCjMI75M1A2tKUQC"   /* 38 chars */

static void
assert_bytes (GByteArray *got, const guint8 *want, gsize want_len, const gchar *what)
{
  if (got->len != want_len || memcmp (got->data, want, want_len) != 0) {
    g_autoptr(GString) g = g_string_new (NULL);
    g_autoptr(GString) w = g_string_new (NULL);
    for (guint i = 0; i < got->len; i++) g_string_append_printf (g, "%02x", got->data[i]);
    for (gsize  i = 0; i < want_len;  i++) g_string_append_printf (w, "%02x", want[i]);
    g_error ("%s\n  got:  %s\n  want: %s", what, g->str, w->str);
  }
}

/* A like: username, set, one item carrying only its uri. added_at 0 and
 * is_removed FALSE are proto3 defaults and must be absent, not zeroed. */
static void
test_like_encoding (void)
{
  const gchar *uris[] = { URI_A };
  g_autoptr(GByteArray) buf =
    spotifygtk_collection_build_write ("bob", "collection", uris, 1, 0, FALSE);

  guint8 want[128];
  gsize  n = 0;
  want[n++] = 0x0A; want[n++] = 3;                       /* field 1, len 3 */
  memcpy (want + n, "bob", 3);            n += 3;
  want[n++] = 0x12; want[n++] = 10;                      /* field 2, len 10 */
  memcpy (want + n, "collection", 10);    n += 10;
  want[n++] = 0x1A; want[n++] = 2 + strlen (URI_A);      /* field 3, submessage */
  want[n++] = 0x0A; want[n++] = strlen (URI_A);          /*   item field 1 */
  memcpy (want + n, URI_A, strlen (URI_A)); n += strlen (URI_A);

  assert_bytes (buf, want, n, "like encoding");
}

/* An unlike differs by exactly one field: is_removed (3) = true. */
static void
test_unlike_sets_is_removed (void)
{
  const gchar *uris[] = { URI_A };
  g_autoptr(GByteArray) buf =
    spotifygtk_collection_build_write ("bob", "collection", uris, 1, 0, TRUE);

  guint8 want[128];
  gsize  n = 0;
  want[n++] = 0x0A; want[n++] = 3;
  memcpy (want + n, "bob", 3);            n += 3;
  want[n++] = 0x12; want[n++] = 10;
  memcpy (want + n, "collection", 10);    n += 10;
  want[n++] = 0x1A; want[n++] = 2 + strlen (URI_A) + 2;
  want[n++] = 0x0A; want[n++] = strlen (URI_A);
  memcpy (want + n, URI_A, strlen (URI_A)); n += strlen (URI_A);
  want[n++] = 0x18; want[n++] = 0x01;                    /*   is_removed = true */

  assert_bytes (buf, want, n, "unlike encoding");
}

/* added_at is only emitted when non-zero, and as a plain varint (int32 in the
 * schema, so not zigzagged -- the mistake that made track durations come back
 * doubled elsewhere in this project). */
static void
test_added_at_is_plain_varint (void)
{
  const gchar *uris[] = { URI_A };
  g_autoptr(GByteArray) buf =
    spotifygtk_collection_build_write ("bob", "collection", uris, 1, 300, FALSE);

  /* 300 -> varint ac 02. Zigzag would encode it as d8 04, so this also pins
   * that we are not zigzagging. */
  const guint8 marker[] = { 0x10, 0xAC, 0x02 };
  gboolean found = FALSE;
  for (guint i = 0; i + sizeof marker <= buf->len; i++)
    if (memcmp (buf->data + i, marker, sizeof marker) == 0) { found = TRUE; break; }
  g_assert_true (found);
}

/* Several URIs in one request: the repeated field simply recurs. */
static void
test_multiple_items_repeat_the_tag (void)
{
  const gchar *uris[] = { URI_A, URI_A };
  g_autoptr(GByteArray) one =
    spotifygtk_collection_build_write ("bob", "collection", uris, 1, 0, FALSE);
  g_autoptr(GByteArray) two =
    spotifygtk_collection_build_write ("bob", "collection", uris, 2, 0, FALSE);

  /* The second item adds exactly one more tag+len+submessage. */
  g_assert_cmpuint (two->len, ==, one->len + 2 + 2 + strlen (URI_A));
}

/* Empty or NULL URIs are skipped rather than encoded as empty items, so a
 * partially-populated caller array cannot produce a request that asks the
 * server to like nothing. */
static void
test_empty_uris_are_skipped (void)
{
  const gchar *uris[] = { "", NULL, URI_A };
  g_autoptr(GByteArray) buf =
    spotifygtk_collection_build_write ("bob", "collection", uris, 3, 0, FALSE);
  g_autoptr(GByteArray) one_only =
    spotifygtk_collection_build_write ("bob", "collection", (const gchar *const[]) { URI_A }, 1, 0, FALSE);

  g_assert_cmpuint (buf->len, ==, one_only->len);
}

static void
test_local_uri_is_rejected (void)
{
  const gchar *uris[] = { URI_A, "local:track:0123456789" };
  g_autoptr(GByteArray) body = spotifygtk_collection_build_write (
    "bob", "collection", uris, 2, 0, FALSE);
  g_assert_null (body);
}


/* ── PageRequest encoding / PageResponse decoding ─────────────────────────── */

static void
test_page_request_encoding (void)
{
  g_autoptr(GByteArray) buf =
    spotifygtk_collection_build_page_request ("bob", "collection", NULL, 100);

  /* field 1 "bob", field 2 "collection", field 4 varint 100. No field 3: proto3
   * omits an absent token rather than sending an empty string. */
  const guint8 want[] = {
    0x0a, 0x03, 'b','o','b',
    0x12, 0x0a, 'c','o','l','l','e','c','t','i','o','n',
    0x20, 0x64,
  };
  assert_bytes (buf, want, sizeof (want), "page request encoding");
}

static void
test_page_request_omits_zero_limit (void)
{
  g_autoptr(GByteArray) with_limit =
    spotifygtk_collection_build_page_request ("bob", "collection", NULL, 1);
  g_autoptr(GByteArray) no_limit =
    spotifygtk_collection_build_page_request ("bob", "collection", NULL, 0);

  /* A zero limit is proto3's default and must be absent, not written as 0 --
   * two bytes shorter, and the difference a real client shows on the wire. */
  g_assert_cmpuint (no_limit->len, ==, with_limit->len - 2);
}

static void
test_page_request_carries_token (void)
{
  g_autoptr(GByteArray) buf =
    spotifygtk_collection_build_page_request ("bob", "collection", "tok", 0);
  const guint8 want[] = {
    0x0a, 0x03, 'b','o','b',
    0x12, 0x0a, 'c','o','l','l','e','c','t','i','o','n',
    0x1a, 0x03, 't','o','k',
  };
  assert_bytes (buf, want, sizeof (want), "page request with token");
}

static void
test_page_response_decoding (void)
{
  /*
   * Built to the schema the server actually sends, captured from a live
   * account -- not to collection2v2's PageResponse, which this endpoint does
   * not speak. The previous fixture here encoded uri as a string at field 1
   * and added_at at field 2, and passed against a parser written to match it;
   * both were wrong together, so the test confirmed nothing. A real response
   * decoded to zero items under it.
   *
   *   items { type: 0  id: <16-byte gid>  added_at: 1700000000 }
   *   items { type: 2  id: "Artist:Album:Title:123" }
   *   next_page_token: "nxt"
   */
  GByteArray *msg = g_byte_array_new ();

  /* GID of a real track; base62-encodes to 007jnVFWpKwecqskY4FfFN. */
  const guint8 gid[16] = { 0x00,0x10,0x00,0x5e,0x26,0x47,0x46,0x27,
                           0x98,0xe0,0xd5,0xab,0xae,0x17,0xfe,0xd3 };
  GByteArray *item_a = g_byte_array_new ();
  pb_write_bytes_field (item_a, 2, gid, sizeof (gid));
  pb_write_varint_field (item_a, 5, 1700000000u);
  pb_write_message_field (msg, 1, item_a->data, item_a->len);
  g_byte_array_unref (item_a);

  const gchar *local = "Artist:Album:Title:123";
  GByteArray *item_b = g_byte_array_new ();
  pb_write_varint_field (item_b, 1, 2);   /* type 2 = local file */
  pb_write_bytes_field (item_b, 2, (const guint8 *) local, strlen (local));
  pb_write_message_field (msg, 1, item_b->data, item_b->len);
  g_byte_array_unref (item_b);

  pb_write_bytes_field (msg, 2, (const guint8 *) "nxt", 3);

  SpotifyCollectionItem *items = NULL;
  guint n = 0;
  g_autofree gchar *token = NULL;

  g_assert_true (spotifygtk_collection_parse_page_response (msg->data, msg->len,
                                                            &items, &n, &token));
  g_assert_cmpuint (n, ==, 2);
  g_assert_cmpstr (items[0].uri, ==, "spotify:track:007jnVFWpKwecqskY4FfFN");
  g_assert_cmpint (items[0].added_at, ==, 1700000000);
  g_assert_cmpstr (items[1].uri, ==, "spotify:local:Artist:Album:Title:123");
  g_assert_cmpint (items[1].added_at, ==, 0);
  g_assert_cmpstr (token, ==, "nxt");

  spotifygtk_collection_items_free (items, n);
  g_byte_array_unref (msg);
}

static void
test_page_response_added_at_is_not_zigzag (void)
{
  /* added_at is int32, so a plain varint. Decoding it as sint32 would halve it
   * -- the mirror of the bug that once doubled every track duration, and
   * invisible without a check like this because the result stays plausible. */
  GByteArray *msg = g_byte_array_new ();
  GByteArray *item = g_byte_array_new ();
  const guint8 gid[16] = { 0 };
  pb_write_bytes_field (item, 2, gid, sizeof (gid));
  pb_write_varint_field (item, 5, 1000000000u);
  pb_write_message_field (msg, 1, item->data, item->len);
  g_byte_array_unref (item);

  SpotifyCollectionItem *items = NULL;
  guint n = 0;
  g_assert_true (spotifygtk_collection_parse_page_response (msg->data, msg->len,
                                                            &items, &n, NULL));
  g_assert_cmpuint (n, ==, 1);
  g_assert_cmpint (items[0].added_at, ==, 1000000000);

  spotifygtk_collection_items_free (items, n);
  g_byte_array_unref (msg);
}

static void
test_page_response_empty_is_not_an_error (void)
{
  /* An empty page is a legitimate answer -- the end of the collection -- and
   * must not be reported the same way as an unparseable body. */
  const guint8 empty_but_valid[] = { 0x12, 0x00 };   /* next_page_token: "" */
  SpotifyCollectionItem *items = NULL;
  guint n = 0;
  g_autofree gchar *token = NULL;

  g_assert_true (spotifygtk_collection_parse_page_response (
                   empty_but_valid, sizeof (empty_but_valid), &items, &n, &token));
  g_assert_cmpuint (n, ==, 0);
  g_assert_null (token);

  g_assert_false (spotifygtk_collection_parse_page_response (NULL, 0, &items, &n, &token));

  spotifygtk_collection_items_free (items, n);
}

typedef struct { gboolean allowed, done, ok; gint32 status; } PictureWrite;
static gboolean picture_guard (gpointer data) { return ((PictureWrite *) data)->allowed; }
static void picture_done (gboolean ok, gint32 status, gpointer data)
{
  PictureWrite *write = data; write->done = TRUE; write->ok = ok; write->status = status;
}
static void
test_move_transaction (void)
{
  capture_playlist_transport = TRUE;
  g_autoptr(GObject) transport = g_object_new (G_TYPE_OBJECT, NULL);
  g_autoptr(GPtrArray) sequence = g_ptr_array_new ();
  g_ptr_array_add (sequence, URI_A);
  g_ptr_array_add (sequence, "spotify:track:middle");
  g_ptr_array_add (sequence, URI_A);
  g_autoptr(GByteArray) items = g_byte_array_new ();
  for (guint i = 0; i < sequence->len; i++) {
    g_autoptr(GByteArray) row = g_byte_array_new ();
    pb_write_bytes_field (row, 1, sequence->pdata[i], strlen (sequence->pdata[i]));
    pb_write_message_field (items, 3, row->data, row->len);
  }
  g_autoptr(GByteArray) head = g_byte_array_new ();
  const guint8 revision[] = { 42 };
  pb_write_bytes_field (head, 1, revision, 1);
  pb_write_message_field (head, 5, items->data, items->len);
  g_autoptr(GPtrArray) parts = g_ptr_array_new_with_free_func ((GDestroyNotify) g_bytes_unref);
  g_ptr_array_add (parts, g_bytes_new (head->data, head->len));
  MercuryResponse response = { .status_code = 200, .parts = parts };
  for (guint i = 0; i < 4; i++) {
    captured_requests = 0;
    PictureWrite write = { .allowed = i != 2 };
    if (i == 3) sequence->pdata[1] = "spotify:track:changed";
    spotifygtk_playlist_move_track ((SpotifyMercury *) transport, "spotify:playlist:example",
      sequence, i == 1 ? 0 : 2, i == 1 ? 2 : 0, picture_guard, picture_done, &write);
    g_assert_cmpint (captured_method, ==, MERCURY_METHOD_GET);
    captured_callback (&response, captured_data);
    if (i > 1) {
      g_assert_cmpuint (captured_requests, ==, 1);
      g_assert_true (write.done && !write.ok);
      continue;
    }
    g_assert_cmpint (captured_method, ==, MERCURY_METHOD_SEND);
    gsize len;
    const guint8 *p = g_bytes_get_data (captured_payload, &len);
    g_assert_true (pb_find_bytes_field (p, len, 2, &p, &len));
    g_assert_true (pb_find_bytes_field (p, len, 2, &p, &len));
    const guint8 expected[] = { 8, 4, 34, 6, 8, i ? 0 : 2, 16, 1, 24, i ? 3 : 0 };
    g_assert_cmpmem (p, len, expected, sizeof expected);
    captured_callback (&response, captured_data);
    g_assert_true (write.done && write.ok);
  }
  capture_playlist_transport = FALSE;
}

static void
test_picture_write_transaction (void)
{
  capture_playlist_transport = TRUE;
  g_autoptr(GObject) transport = g_object_new (G_TYPE_OBJECT, NULL);
  const guint8 image_id[20] = { 1, 2, 3 };
  const guint8 revision[] = { 0xaa, 0xbb };
  g_autoptr(GBytes) picture = g_bytes_new_static (image_id, sizeof image_id);
  g_autoptr(GByteArray) head = g_byte_array_new ();
  pb_write_bytes_field (head, 1, revision, sizeof revision);
  g_autoptr(GPtrArray) parts = g_ptr_array_new_with_free_func ((GDestroyNotify) g_bytes_unref);
  g_ptr_array_add (parts, g_bytes_new (head->data, head->len));
  MercuryResponse response = { .status_code = 200, .parts = parts };
  for (guint cancel = 0; cancel < 2; cancel++) {
    captured_requests = 0;
    PictureWrite write = { .allowed = TRUE };
    spotifygtk_playlist_set_picture ((SpotifyMercury *) transport,
      "spotify:playlist:0000000000000000000001", picture, picture_guard, picture_done, &write);
    g_assert_cmpuint (captured_requests, ==, 1); /* Head read, never blind write. */
    g_assert_cmpint (captured_method, ==, MERCURY_METHOD_GET);
    if (cancel) write.allowed = FALSE;
    captured_callback (&response, captured_data);
    if (cancel) {
      g_assert_cmpuint (captured_requests, ==, 1);
      g_assert_true (write.done); g_assert_false (write.ok); g_assert_cmpint (write.status, ==, 499);
      continue;
    }
    g_assert_cmpuint (captured_requests, ==, 2);
    g_assert_cmpint (captured_method, ==, MERCURY_METHOD_SEND);
    gsize size; const guint8 *bytes = g_bytes_get_data (captured_payload, &size);
    const guint8 *value = NULL; gsize length = 0;
    g_assert_true (pb_find_bytes_field (bytes, size, 1, &value, &length));
    g_assert_cmpmem (value, length, revision, sizeof revision);
    /* ListChanges.deltas -> Delta.ops -> Op.update_list_attributes ->
     * new_attributes -> values -> picture. Name is deliberately absent. */
    const guint fields[] = { 2, 2, 6, 1, 1 };
    for (guint i = 0; i < G_N_ELEMENTS (fields); i++) {
      g_assert_true (pb_find_bytes_field (bytes, size, fields[i], &value, &length));
      bytes = value; size = length;
    }
    g_assert_false (pb_find_bytes_field (bytes, size, 1, &value, &length));
    g_assert_true (pb_find_bytes_field (bytes, size, 3, &value, &length));
    g_assert_cmpmem (value, length, image_id, sizeof image_id);
    g_assert_false (write.done);
    captured_callback (&response, captured_data);
    g_assert_true (write.done); g_assert_true (write.ok);
  }
  captured_requests = 0;
  PictureWrite failed = { .allowed = TRUE };
  spotifygtk_playlist_set_picture ((SpotifyMercury *) transport,
    "spotify:playlist:0000000000000000000001", picture, picture_guard, picture_done, &failed);
  g_ptr_array_set_size (parts, 0); /* Missing revision must never cause a POST. */
  captured_callback (&response, captured_data);
  g_assert_true (failed.done); g_assert_false (failed.ok); g_assert_cmpuint (captured_requests, ==, 1);
  g_clear_pointer (&captured_payload, g_bytes_unref);
  capture_playlist_transport = FALSE;
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/collection/like-encoding",      test_like_encoding);
  g_test_add_func ("/collection/unlike-is-removed",  test_unlike_sets_is_removed);
  g_test_add_func ("/collection/added-at-varint",    test_added_at_is_plain_varint);
  g_test_add_func ("/collection/multiple-items",     test_multiple_items_repeat_the_tag);
  g_test_add_func ("/collection/empty-uris-skipped", test_empty_uris_are_skipped);
  g_test_add_func ("/collection/local-uri-rejected", test_local_uri_is_rejected);
  g_test_add_func ("/collection/page-request",        test_page_request_encoding);
  g_test_add_func ("/collection/page-request-limit",  test_page_request_omits_zero_limit);
  g_test_add_func ("/collection/page-request-token",  test_page_request_carries_token);
  g_test_add_func ("/collection/page-response",       test_page_response_decoding);
  g_test_add_func ("/collection/page-added-at",       test_page_response_added_at_is_not_zigzag);
  g_test_add_func ("/collection/page-empty",          test_page_response_empty_is_not_an_error);
  g_test_add_func ("/playlist/move", test_move_transaction);
  g_test_add_func ("/playlist/picture-transaction", test_picture_write_transaction);
  return g_test_run ();
}
