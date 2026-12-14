#include <libsoup/soup.h>
static gchar *endpoint;
static SoupMessage *fixture_message (const gchar *method, const gchar *url);
#define soup_message_new fixture_message
#include "../src/ui/content_filter.c"
#undef soup_message_new
static SoupMessage *
fixture_message (const gchar *method, const gchar *url)
{
  g_assert_nonnull (endpoint);
  return soup_message_new (method, endpoint);
}
static const gchar *response_body;
static void
serve (SoupServer *server, SoupServerMessage *message, const gchar *path,
       GHashTable *query, gpointer data)
{
  soup_server_message_set_status (message, 200, NULL);
  soup_server_message_set_response (message, "text/plain", SOUP_MEMORY_COPY,
                                    response_body, strlen (response_body));
}
static void
wait_idle (SpotifyGtkContentFilter *filter)
{
  gint64 until = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
  while (g_get_monotonic_time () < until)
    {
      while (g_main_context_iteration (NULL, FALSE))
        ;
      gboolean busy = FALSE;
      for (guint i = 0; i < filter->subscriptions->len; i++)
        busy |= ((Subscription *)filter->subscriptions->pdata[i])->fetching;
      if (!busy)
        return;
      g_usleep (1000);
    }
  g_error ("Filter update did not finish");
}
static void
lifecycle (void)
{
  g_autoptr (SoupServer) server = soup_server_new (NULL, NULL);
  soup_server_add_handler (server, NULL, serve, NULL, NULL);
  g_assert_true (soup_server_listen_local (
      server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, NULL));
  GSList *uris = soup_server_get_uris (server);
  endpoint = g_uri_to_string (uris->data);
  g_slist_free_full (uris, (GDestroyNotify)g_uri_unref);
  g_autoptr (SpotifyGtkContentFilter) filter
      = g_object_new (SPOTIFYGTK_TYPE_CONTENT_FILTER, NULL);
  response_body = "! SpotifyGTK Filter List 1\n! Title: Test "
                  "list\nartist:0000000000000000000001\n";
  g_assert_true (spotifygtk_content_filter_add (
      filter, "https://filters.example/test", NULL));
  wait_idle (filter);
  SpotifyNativeTrack track
      = { .uri = "spotify:track:0000000000000000000002",
          .artist_uri = "spotify:artist:0000000000000000000001" };
  gboolean downrank;
  const gchar *reason;
  g_assert_true (spotifygtk_content_filter_blocked (
      filter, &track, SPOTIFYGTK_FILTER_SEARCH, &reason, &downrank));
  g_assert_cmpstr (reason, ==, "Test list");
  g_assert_false (downrank);
  Subscription *sub = filter->subscriptions->pdata[0];
  sub->scope = SPOTIFYGTK_FILTER_SEARCH;
  sub->downrank = TRUE;
  g_assert_false (spotifygtk_content_filter_blocked (
      filter, &track, SPOTIFYGTK_FILTER_QUEUE, NULL, &downrank));
  g_assert_true (spotifygtk_content_filter_blocked (
      filter, &track, SPOTIFYGTK_FILTER_SEARCH, NULL, &downrank));
  g_assert_true (downrank);
  response_body = "invalid replacement";
  spotifygtk_content_filter_refresh (filter);
  wait_idle (filter);
  g_assert_true (spotifygtk_content_filter_blocked (
      filter, &track, SPOTIFYGTK_FILTER_SEARCH, NULL, &downrank));
  const gchar *allow
      = "! SpotifyGTK Filter List 1\n@@track:0000000000000000000002\n";
  spotifygtk_filter_list_free (filter->personal);
  filter->personal
      = spotifygtk_filter_list_parse (allow, strlen (allow), NULL);
  g_assert_false (spotifygtk_content_filter_blocked (
      filter, &track, SPOTIFYGTK_FILTER_SEARCH, NULL, &downrank));
  response_body = "! SpotifyGTK Filter List 1\n! Title: Cached "
                  "list\ntrack:0000000000000000000003\n";
  g_assert_true (spotifygtk_content_filter_add (
      filter, "https://filters.example/second", NULL));
  g_assert_true (spotifygtk_content_filter_add (
      filter, "https://filters.example/third", NULL));
  wait_idle (filter);
  while (filter->config_saving || filter->config_pending)
    g_main_context_iteration (NULL, TRUE);
  g_autoptr (SpotifyGtkContentFilter) reloaded
      = g_object_new (SPOTIFYGTK_TYPE_CONTENT_FILTER, NULL);
  guint busy = 0;
  for (guint i = 0; i < reloaded->subscriptions->len; i++)
    busy += ((Subscription *)reloaded->subscriptions->pdata[i])->fetching;
  g_assert_cmpuint (reloaded->subscriptions->len, ==, 3);
  g_assert_cmpuint (busy, ==, 1);
  wait_idle (reloaded);
  for (guint i = 0; i < reloaded->subscriptions->len; i++)
    g_assert_nonnull (
        ((Subscription *)reloaded->subscriptions->pdata[i])->list);
  g_clear_pointer (&endpoint, g_free);
}
int
main (int argc, char **argv)
{
  g_autofree gchar *dir = g_dir_make_tmp ("content-filter-test-XXXXXX", NULL);
  g_setenv ("XDG_CONFIG_HOME", dir, TRUE);
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/filters/subscription-lifecycle", lifecycle);
  return g_test_run ();
}
