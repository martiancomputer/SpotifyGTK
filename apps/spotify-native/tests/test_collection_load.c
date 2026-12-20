/* Offline regression for shared collection loads. The session state machine,
 * task completion, paging and cache are real; only HTTPS responses are fixtures. */
#include "spotify/spclient.h"
static void fixture_context (SpotifySpclient *, const gchar *, const gchar *,
                             const gchar *, SpclientContextCallback, gpointer);
static void fixture_metadata (SpotifySpclient *, const gchar *const *, guint,
                              const gchar *, const gchar *, SpclientBatchCallback, gpointer);
#define spotifygtk_spclient_get_context fixture_context
#define spotifygtk_spclient_get_tracks_metadata fixture_metadata
#include "../src/spotify/session.c"
#undef spotifygtk_spclient_get_context
#undef spotifygtk_spclient_get_tracks_metadata

typedef struct { SpclientContextCallback callback; gpointer data; } PendingContext;
static GQueue pending;
static guint metadata_calls;
static gboolean fail_metadata;
static const gchar *collection = "spotify:user:fixture:collection";

typedef struct { guint calls; GPtrArray *tracks; GError *error; } Result;
static void
loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  Result *r = data;
  r->calls++;
  g_assert_cmpuint (r->calls, ==, 1);
  r->tracks = spotifygtk_native_session_load_tracks_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), result, &r->error);
}
static void
settle (void)
{
  while (g_main_context_iteration (NULL, FALSE));
}
static void
clear_result (Result *r)
{
  g_clear_pointer (&r->tracks, g_ptr_array_unref);
  g_clear_error (&r->error);
}
static SpotifyNativeSession *
new_session (void)
{
  g_assert_true (g_queue_is_empty (&pending));
  metadata_calls = 0;
  fail_metadata = FALSE;
  SpotifyNativeSession *session = spotifygtk_native_session_new ();
  session->context = g_main_context_ref (g_main_context_default ());
  session->state = SPOTIFYGTK_SESSION_READY;
  /* No real credentials, HTTP client or worker thread are created. */
  session->spclient = (SpotifySpclient *) g_object_new (G_TYPE_OBJECT, NULL);
  return session;
}
static void
request (SpotifyNativeSession *session, const gchar *uri, GCancellable *cancel, Result *r)
{
  spotifygtk_native_session_load_tracks (session, uri, SPOTIFYGTK_SESSION_MAX_TRACKS,
                                         cancel, loaded, r);
}
static void
fixture_context (SpotifySpclient *client, const gchar *uri, const gchar *bearer,
                 const gchar *token, SpclientContextCallback callback, gpointer data)
{
  PendingContext *p = g_new (PendingContext, 1);
  *p = (PendingContext) { callback, data };
  g_queue_push_tail (&pending, p);
  (void)client; (void)uri; (void)bearer; (void)token;
}
static void
fixture_metadata (SpotifySpclient *client, const gchar *const *uris, guint n,
                  const gchar *bearer, const gchar *token,
                  SpclientBatchCallback callback, gpointer data)
{
  metadata_calls++;
  if (fail_metadata) {
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED,
                                                 "fixture metadata unavailable");
    callback (NULL, 0, error, data);
    return;
  }
  SpclientTrackInfo *tracks = g_new0 (SpclientTrackInfo, n);
  for (guint i = 0; i < n; i++) {
    tracks[i].entity_uri = (gchar *)uris[i];
    tracks[i].meta.name = "Fixture track";
    tracks[i].meta.duration_ms = 180000;
  }
  callback (tracks, n, NULL, data);
  g_free (tracks);
  (void)client; (void)bearer; (void)token;
}
static void
complete_context (guint count, GError *error)
{
  PendingContext *p = g_queue_pop_head (&pending);
  g_assert_nonnull (p);
  if (error) p->callback (NULL, error, p->data);
  else {
    JsonObject *root = json_object_new (), *page = json_object_new ();
    JsonArray *pages = json_array_new (), *tracks = json_array_new ();
    for (guint i = 0; i < count; i++) {
      JsonObject *track = json_object_new ();
      g_autofree gchar *uri = g_strdup_printf ("spotify:track:fixture%u", i);
      json_object_set_string_member (track, "uri", uri);
      json_array_add_object_element (tracks, track);
    }
    json_object_set_array_member (page, "tracks", tracks);
    json_array_add_object_element (pages, page);
    json_object_set_array_member (root, "pages", pages);
    JsonNode *node = json_node_new (JSON_NODE_OBJECT);
    json_node_take_object (node, root);
    p->callback (node, NULL, p->data);
  }
  g_free (p);
  settle ();
}
static void
assert_failed (Result *r)
{
  g_assert_cmpuint (r->calls, ==, 1);
  g_assert_null (r->tracks);
  g_assert_nonnull (r->error);
}
static void
assert_clear (SpotifyNativeSession *session)
{
  g_assert_null (session->collection_inflight_uri);
  g_assert_null (session->collection_waiters);
}
static void
context_failure_then_retry (gconstpointer data)
{
  g_autoptr(SpotifyNativeSession) session = new_session ();
  Result leader = { 0 }, joined = { 0 }, retry = { 0 };
  request (session, collection, NULL, &leader);
  request (session, collection, NULL, &joined);
  g_assert_cmpuint (g_queue_get_length (&pending), ==, 1);
  g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, GPOINTER_TO_INT (data),
                                               "fixture context unavailable");
  complete_context (0, error);
  assert_failed (&leader);
  /* Before the fix, this marker survived and the joined task never returned. */
  assert_clear (session);
  assert_failed (&joined);
  request (session, collection, NULL, &retry);
  g_assert_cmpuint (g_queue_get_length (&pending), ==, 1);
  complete_context (4501, NULL);
  g_assert_cmpuint (retry.calls, ==, 1);
  g_assert_no_error (retry.error);
  g_assert_cmpuint (retry.tracks->len, ==, 4501);
  g_assert_cmpuint (metadata_calls, ==, (4501 + SPOTIFYGTK_SESSION_MAX_BATCH - 1) / SPOTIFYGTK_SESSION_MAX_BATCH);
  assert_clear (session);
  clear_result (&leader); clear_result (&joined); clear_result (&retry);
}
static void
empty_collection (void)
{
  g_autoptr(SpotifyNativeSession) session = new_session ();
  Result a = { 0 }, b = { 0 };
  request (session, collection, NULL, &a);
  request (session, collection, NULL, &b);
  complete_context (0, NULL);
  g_assert_cmpuint (a.calls, ==, 1); g_assert_cmpuint (b.calls, ==, 1);
  g_assert_cmpuint (a.tracks->len, ==, 0); g_assert_cmpuint (b.tracks->len, ==, 0);
  assert_clear (session);
  clear_result (&a); clear_result (&b);
}
static void
unrelated_metadata_failure (void)
{
  g_autoptr(SpotifyNativeSession) session = new_session ();
  Result album = { 0 }, leader = { 0 }, joined = { 0 };
  request (session, "spotify:album:fixture", NULL, &album);
  request (session, collection, NULL, &leader);
  request (session, collection, NULL, &joined);
  fail_metadata = TRUE;
  complete_context (1, NULL);
  assert_failed (&album);
  g_assert_cmpstr (session->collection_inflight_uri, ==, collection);
  g_assert_cmpuint (joined.calls, ==, 0);
  fail_metadata = FALSE;
  complete_context (3, NULL);
  g_assert_cmpuint (leader.tracks->len, ==, 3);
  g_assert_cmpuint (joined.tracks->len, ==, 3);
  assert_clear (session);
  clear_result (&album); clear_result (&leader); clear_result (&joined);
}
static void
refresh_failure (void)
{
  g_autoptr(SpotifyNativeSession) session = new_session ();
  Result leader = { 0 }, joined = { 0 };
  session->refreshing = TRUE;
  request (session, collection, NULL, &leader);
  request (session, collection, NULL, &joined);
  flush_pending_ops (session, FALSE);
  settle ();
  assert_clear (session);
  assert_failed (&leader); assert_failed (&joined);
  clear_result (&leader); clear_result (&joined);
}
static void
late_failure (void)
{
  g_autoptr(SpotifyNativeSession) session = new_session ();
  Result old = { 0 }, current = { 0 }, joined = { 0 };
  request (session, collection, NULL, &old);
  /* Transport replacement releases the old generation's coalescing state. */
  collection_drain_waiters (session, NULL, "fixture connection replaced");
  request (session, collection, NULL, &current);
  request (session, collection, NULL, &joined);
  fail_metadata = TRUE;
  complete_context (1, NULL); /* Old response arrives after replacement. */
  assert_failed (&old);
  g_assert_cmpuint (joined.calls, ==, 0);
  fail_metadata = FALSE;
  complete_context (4, NULL);
  g_assert_cmpuint (joined.tracks->len, ==, 4);
  assert_clear (session);
  clear_result (&old); clear_result (&current); clear_result (&joined);
}
static void
cancelled_collection (void)
{
  g_autoptr(SpotifyNativeSession) session = new_session ();
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  Result leader = { 0 }, joined = { 0 };
  request (session, collection, cancel, &leader);
  request (session, collection, NULL, &joined);
  g_cancellable_cancel (cancel);
  complete_context (3, NULL);
  assert_failed (&leader); assert_failed (&joined);
  g_assert_error (leader.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_assert_cmpuint (metadata_calls, ==, 0);
  assert_clear (session);
  clear_result (&leader); clear_result (&joined);
}
static void
late_success (void)
{
  g_autoptr(SpotifyNativeSession) session = new_session ();
  Result old = { 0 }, current = { 0 }, joined = { 0 }, cached = { 0 };
  request (session, collection, NULL, &old);
  collection_drain_waiters (session, NULL, "fixture connection replaced");
  request (session, collection, NULL, &current);
  request (session, collection, NULL, &joined);
  complete_context (5, NULL);
  g_assert_cmpuint (old.tracks->len, ==, 5);
  g_assert_null (session->collection_cache);
  g_assert_cmpuint (joined.calls, ==, 0);
  complete_context (4, NULL);
  g_assert_cmpuint (current.tracks->len, ==, 4);
  g_assert_cmpuint (joined.tracks->len, ==, 4);
  g_assert_true (current.tracks != joined.tracks);
  guint before = metadata_calls;
  request (session, collection, NULL, &cached);
  settle ();
  g_assert_cmpuint (cached.tracks->len, ==, 4);
  g_assert_cmpuint (metadata_calls, ==, before);
  g_assert_true (g_queue_is_empty (&pending));
  SpotifyNativeTrack *a = current.tracks->pdata[0], *b = joined.tracks->pdata[0];
  g_assert_true (a != b);
  g_free (a->name); a->name = g_strdup ("Changed fixture");
  g_assert_cmpstr (b->name, ==, "Fixture track");
  assert_clear (session);
  clear_result (&old); clear_result (&current); clear_result (&joined); clear_result (&cached);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  spotifygtk_catalog_cache_set_enabled (FALSE);
  g_test_add_data_func ("/collection-load/context-failure-retry", GINT_TO_POINTER (G_IO_ERROR_FAILED), context_failure_then_retry);
  g_test_add_data_func ("/collection-load/context-timeout-retry", GINT_TO_POINTER (G_IO_ERROR_TIMED_OUT), context_failure_then_retry);
  g_test_add_data_func ("/collection-load/context-no-data-retry", GINT_TO_POINTER (G_IO_ERROR_NOT_FOUND), context_failure_then_retry);
  g_test_add_func ("/collection-load/cancelled", cancelled_collection);
  g_test_add_func ("/collection-load/late-success-cache", late_success);
  g_test_add_func ("/collection-load/empty", empty_collection);
  g_test_add_func ("/collection-load/unrelated-metadata-failure", unrelated_metadata_failure);
  g_test_add_func ("/collection-load/refresh-failure", refresh_failure);
  g_test_add_func ("/collection-load/late-failure", late_failure);
  return g_test_run ();
}
