#include "ui/collection_sync.h"
#include <glib/gstdio.h>

typedef struct
{
  SpotifyCollectionSyncDone done;
  gpointer data;
  gboolean desired;
  gchar *account;
} Request;
static GPtrArray *requests;
static gboolean
send_request (const gchar *account, const gchar *set, const gchar *uri,
              gboolean desired, SpotifyCollectionSyncDone done, gpointer data,
              gpointer unused)
{
  Request *r = g_new0 (Request, 1);
  r->done = done;
  r->data = data;
  r->desired = desired;
  r->account = g_strdup (account);
  g_ptr_array_add (requests, r);
  return TRUE;
}
static void
settle (void)
{
  gint64 end = g_get_monotonic_time () + 200 * 1000;
  while (g_get_monotonic_time () < end)
    {
      while (g_main_context_iteration (NULL, FALSE))
        ;
      g_usleep (1000);
    }
}
static void
answer (guint index, gboolean ok, guint16 status)
{
  Request *r = g_ptr_array_index (requests, index);
  r->done (ok, status, r->data);
  r->done = NULL;
}
static const gchar *uri = "spotify:track:0000000000000000000001";
static void
serialized (void)
{
  g_autoptr (SpotifyGtkCollectionSync) sync
      = spotifygtk_collection_sync_new (send_request, NULL);
  spotifygtk_collection_sync_set_account (sync, "test-serialized");
  settle ();
  spotifygtk_collection_sync_set_ready (sync, TRUE);
  spotifygtk_collection_sync_set (sync, "collection", uri, TRUE, FALSE);
  spotifygtk_collection_sync_set (sync, "collection", uri, FALSE, TRUE);
  spotifygtk_collection_sync_set (sync, "collection", uri, TRUE, FALSE);
  g_assert_cmpuint (requests->len, ==, 1);
  answer (0, TRUE, 200);
  g_assert_cmpuint (requests->len, ==, 2);
  g_assert_true (((Request *)requests->pdata[1])->desired);
  answer (1, TRUE, 200);
  settle ();
}
static void
account (void)
{
  g_autoptr (SpotifyGtkCollectionSync) sync
      = spotifygtk_collection_sync_new (send_request, NULL);
  spotifygtk_collection_sync_set_account (sync, "test-account-a");
  settle ();
  spotifygtk_collection_sync_set (sync, "collection", uri, TRUE, FALSE);
  spotifygtk_collection_sync_set_account (sync, "test-account-b");
  settle ();
  guint count = requests->len;
  spotifygtk_collection_sync_set_ready (sync, TRUE);
  g_assert_cmpuint (requests->len, ==, count);
}
static void
account_pending_write (void)
{
  g_autoptr (SpotifyGtkCollectionSync) sync
      = spotifygtk_collection_sync_new (send_request, NULL);
  spotifygtk_collection_sync_set_account (sync, "pending-account-a");
  settle ();
  g_assert_true (
      spotifygtk_collection_sync_set (sync, "collection", uri, TRUE, FALSE));
  g_assert_true (
      spotifygtk_collection_sync_set (sync, "collection", uri, FALSE, TRUE));
  spotifygtk_collection_sync_set_account (sync, "pending-account-b");
  /* Switch back before either account's asynchronous work can complete. */
  spotifygtk_collection_sync_set_account (sync, "pending-account-a");
  settle ();
  guint count = requests->len;
  spotifygtk_collection_sync_set_ready (sync, TRUE);
  g_assert_cmpuint (requests->len, ==, count + 1);
  Request *request = requests->pdata[count];
  g_assert_cmpstr (request->account, ==, "pending-account-a");
  g_assert_false (request->desired);
  answer (count, TRUE, 200);
  settle ();
}
static void
restart (void)
{
  g_autoptr (SpotifyGtkCollectionSync) first
      = spotifygtk_collection_sync_new (send_request, NULL);
  spotifygtk_collection_sync_set_account (first, "test-restart");
  settle ();
  spotifygtk_collection_sync_set (first, "collection", uri, TRUE, FALSE);
  settle ();
  g_clear_object (&first);
  g_autoptr (SpotifyGtkCollectionSync) second
      = spotifygtk_collection_sync_new (send_request, NULL);
  spotifygtk_collection_sync_set_account (second, "test-restart");
  settle ();
  guint count = requests->len;
  spotifygtk_collection_sync_set_ready (second, TRUE);
  g_assert_cmpuint (requests->len, ==, count + 1);
  answer (count, TRUE, 200);
  settle ();
}
static guint authentication_requests;
static void
authentication_needed (SpotifyGtkCollectionSync *sync, gpointer data)
{
  authentication_requests++;
  (void)sync;
  (void)data;
}
static void
transient_failure (void)
{
  g_autoptr (SpotifyGtkCollectionSync) sync
      = spotifygtk_collection_sync_new (send_request, NULL);
  spotifygtk_collection_sync_set_account (sync, "transient-test");
  settle ();
  spotifygtk_collection_sync_set_ready (sync, TRUE);
  guint first = requests->len;
  g_assert_true (
      spotifygtk_collection_sync_set (sync, "collection", uri, TRUE, FALSE));
  answer (first, FALSE, 408);
  g_autoptr (GHashTable) state
      = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  spotifygtk_collection_sync_overlay (sync, "collection", state);
  g_assert_true (g_hash_table_contains (state, uri));
  spotifygtk_collection_sync_set (sync, "collection", uri, FALSE, TRUE);
  g_assert_cmpuint (requests->len, ==, first + 2);
  g_assert_false (((Request *)requests->pdata[first + 1])->desired);
  answer (first + 1, TRUE, 200);
  settle ();
}
static void
expired_authentication (void)
{
  g_autoptr (SpotifyGtkCollectionSync) sync
      = spotifygtk_collection_sync_new (send_request, NULL);
  spotifygtk_collection_sync_set_account (sync, "authentication-test");
  settle ();
  g_signal_connect (sync, "authentication-required",
                    G_CALLBACK (authentication_needed), NULL);
  spotifygtk_collection_sync_set_ready (sync, TRUE);
  guint first = requests->len;
  spotifygtk_collection_sync_set (sync, "collection", uri, TRUE, FALSE);
  answer (first, FALSE, 401);
  g_assert_cmpuint (authentication_requests, ==, 1);
  g_autoptr (GHashTable) state
      = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  spotifygtk_collection_sync_overlay (sync, "collection", state);
  g_assert_true (g_hash_table_contains (state, uri));
  settle ();
}
int
main (int argc, char **argv)
{
  g_autofree gchar *dir = g_dir_make_tmp ("collection-sync-test-XXXXXX", NULL);
  g_setenv ("XDG_STATE_HOME", dir, TRUE);
  g_test_init (&argc, &argv, NULL);
  requests = g_ptr_array_new ();
  g_test_add_func ("/collection-sync/serialized", serialized);
  g_test_add_func ("/collection-sync/account", account);
  g_test_add_func ("/collection-sync/restart", restart);
  g_test_add_func ("/collection-sync/account-pending-write",
                   account_pending_write);
  g_test_add_func ("/collection-sync/transient-failure", transient_failure);
  g_test_add_func ("/collection-sync/authentication", expired_authentication);
  int result = g_test_run ();
  for (guint i = 0; i < requests->len; i++)
    {
      Request *r = requests->pdata[i];
      g_free (r->account);
      g_free (r);
    }
  g_ptr_array_unref (requests);
  return result;
}
