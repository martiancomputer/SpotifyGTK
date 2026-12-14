#include "ui/content_filter.h"
#include <string.h>
#ifdef G_OS_UNIX
#include <sys/resource.h>
#endif

static void
validation (void)
{
  const gchar *text = "! SpotifyGTK Filter List 1\n! Title: "
                      "Fixture\nartist:0000000000000000000001\n@@artist:"
                      "0000000000000000000001\ntrack:0000000000000000000002\n";
  g_autoptr (SpotifyGtkFilterList) list
      = spotifygtk_filter_list_parse (text, strlen (text), NULL);
  g_assert_nonnull (list);
  g_assert_cmpuint (spotifygtk_filter_list_rule_count (list), ==, 2);
  g_assert_cmpint (spotifygtk_filter_list_lookup (
                       list, "spotify:artist:0000000000000000000001"),
                   ==, -1);
  g_assert_cmpint (spotifygtk_filter_list_lookup (
                       list, "spotify:track:0000000000000000000002"),
                   ==, 1);
  g_assert_cmpint (spotifygtk_filter_list_lookup (
                       list, "spotify:track:0000000000000000000003"),
                   ==, 0);
  g_assert_null (
      spotifygtk_filter_list_parse ("! SpotifyGTK Filter List 2", 26, NULL));
  g_assert_null (spotifygtk_filter_list_parse (
      "! SpotifyGTK Filter List 1\ntrack:bad",
      strlen ("! SpotifyGTK Filter List 1\ntrack:bad"), NULL));
  GRand *random = g_rand_new_with_seed (1);
  for (guint i = 0; i < 10000; i++)
    {
      gchar bytes[128];
      gsize len = g_rand_int_range (random, 0, sizeof bytes);
      for (gsize j = 0; j < len; j++)
        bytes[j] = g_rand_int (random);
      g_autoptr (SpotifyGtkFilterList) fuzz
          = spotifygtk_filter_list_parse (bytes, len, NULL);
    }
  g_rand_free (random);
}
static void
million (void)
{
  GString *text = g_string_sized_new (30000000);
  g_string_append (text,
                   "! SpotifyGTK Filter List 1\n! Title: Synthetic million\n");
  for (guint i = 0; i < 1000000; i++)
    g_string_append_printf (text, "track:%022u\n", i);
  gint64 start = g_get_monotonic_time ();
  g_autoptr (SpotifyGtkFilterList) list
      = spotifygtk_filter_list_parse (text->str, text->len, NULL);
  gint64 parsed = g_get_monotonic_time ();
  g_string_free (text, TRUE);
  g_assert_nonnull (list);
  g_assert_cmpuint (spotifygtk_filter_list_rule_count (list), ==, 1000000);
  for (guint i = 0; i < 1000000; i++)
    {
      gchar uri[64];
      g_snprintf (uri, sizeof uri, "spotify:track:%022u", i);
      g_assert_cmpint (spotifygtk_filter_list_lookup (list, uri), ==, 1);
    }
  long peak_rss = 0;
#ifdef G_OS_UNIX
  struct rusage usage;
  getrusage (RUSAGE_SELF, &usage);
  peak_rss = usage.ru_maxrss;
#endif
#ifdef __linux__
  g_autofree gchar *status = NULL;
  if (g_file_get_contents ("/proc/self/status", &status, NULL, NULL))
    {
      const gchar *high_water = strstr (status, "VmHWM:");
      if (high_water)
        peak_rss = g_ascii_strtoll (high_water + strlen ("VmHWM:"), NULL, 10);
    }
#endif
  g_test_message (
      "million rules parse %.3fs; million lookups including URI formatting "
      "%.3fs; peak RSS %ld KiB; packed rules 24 bytes each",
      (parsed - start) / 1000000.,
      (g_get_monotonic_time () - parsed) / 1000000., peak_rss);
}
int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/filters/validation", validation);
  g_test_add_func ("/filters/million", million);
  return g_test_run ();
}
