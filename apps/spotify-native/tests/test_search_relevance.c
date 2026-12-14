#include "spotify/session.h"
#include "ui/search_relevance.h"

static void
combined (void)
{
  SpotifyNativeTrack records[] = {
    { .uri = "spotify:track:a", .name = "Warning", .artists = "Someone else" },
    { .uri = "spotify:track:b", .name = "Warning", .artists = "i_o" },
    { .uri = "spotify:track:c",
      .name = "Warning bells",
      .artists = "Another band" },
    { .uri = "spotify:track:b", .name = "Warning", .artists = "i_o" }
  };
  g_autoptr (GPtrArray) input = g_ptr_array_new ();
  for (guint i = 0; i < G_N_ELEMENTS (records); i++)
    g_ptr_array_add (input, &records[i]);
  g_autoptr (GPtrArray) ranked = spotifygtk_search_ranked (
      input, "i_o warning", SPOTIFYGTK_SEARCH_AGGRESSIVE);
  g_assert_true (ranked->pdata[0] == &records[1]);
  g_assert_cmpuint (ranked->len, ==, 3);
  g_autoptr (GPtrArray) strict = spotifygtk_search_ranked (
      input, "artist:i-o track:warning", SPOTIFYGTK_SEARCH_STRICT);
  g_assert_cmpuint (strict->len, ==, 1);
  g_autoptr (GPtrArray) standard = spotifygtk_search_ranked (
      input, "i_o warning", SPOTIFYGTK_SEARCH_STANDARD);
  g_assert_true (standard->pdata[0] == &records[0]);
}

static void
unicode (void)
{
  SpotifyNativeTrack records[]
      = { { .uri = "a", .name = "Vår", .artists = "Bjo\314\210rk" },
          { .uri = "b", .name = "Vår", .artists = "Other" } };
  g_autoptr (GPtrArray) input = g_ptr_array_new ();
  for (guint i = 0; i < 2; i++)
    g_ptr_array_add (input, &records[i]);
  g_autoptr (GPtrArray) ranked = spotifygtk_search_ranked (
      input, "artist:BJÖRK track:vår", SPOTIFYGTK_SEARCH_STRICT);
  g_assert_cmpuint (ranked->len, ==, 1);
  g_assert_true (ranked->pdata[0] == &records[0]);
}
static void
album_alias_and_ties (void)
{
  g_autoptr (GVariant) credits = g_variant_ref_sink (
      g_variant_new_parsed ("[('Alternate Name', 'spotify:artist:alias')]"));
  SpotifyNativeTrack records[] = { { .uri = "a",
                                     .name = "Other",
                                     .album = "Long Album",
                                     .artists = "A Band" },
                                   { .uri = "b",
                                     .name = "Night Song",
                                     .album = "Other",
                                     .artists = "Primary",
                                     .artist_credits = credits },
                                   { .uri = "c",
                                     .name = "Night Song",
                                     .album = "Other",
                                     .artists = "Primary",
                                     .artist_credits = credits },
                                   { .uri = "d",
                                     .name = "Long Album",
                                     .album = "Other",
                                     .artists = "Unrelated" } };
  g_autoptr (GPtrArray) input = g_ptr_array_new ();
  for (guint i = 0; i < G_N_ELEMENTS (records); i++)
    g_ptr_array_add (input, &records[i]);
  g_autoptr (GPtrArray) album = spotifygtk_search_ranked (
      input, "artist:\"A Band\" album:\"Long Album\"",
      SPOTIFYGTK_SEARCH_STRICT);
  g_assert_cmpuint (album->len, ==, 1);
  g_assert_true (album->pdata[0] == &records[0]);
  g_autoptr (GPtrArray) aliases = spotifygtk_search_ranked (
      input, "artist:\"Alternate Name\" track:\"Night Song\"",
      SPOTIFYGTK_SEARCH_STRICT);
  g_assert_cmpuint (aliases->len, ==, 2);
  g_assert_true (aliases->pdata[0] == &records[1]);
  g_assert_true (aliases->pdata[1] == &records[2]);
}
int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/search/combined", combined);
  g_test_add_func ("/search/unicode", unicode);
  g_test_add_func ("/search/album-alias-stable-ties", album_alias_and_ties);
  return g_test_run ();
}
