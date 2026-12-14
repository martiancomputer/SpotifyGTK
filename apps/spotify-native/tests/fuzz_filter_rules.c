/* Build with clang -fsanitize=fuzzer,address,undefined and filter_rules.c. */
#include "ui/content_filter.h"
#include <stddef.h>
#include <stdint.h>
int
LLVMFuzzerTestOneInput (const uint8_t *data, size_t size)
{
  g_autoptr (SpotifyGtkFilterList) list
      = spotifygtk_filter_list_parse ((const gchar *)data, size, NULL);
  if (list)
    {
      spotifygtk_filter_list_lookup (list,
                                     "spotify:track:0000000000000000000001");
      spotifygtk_filter_list_lookup (list,
                                     "spotify:artist:0000000000000000000001");
    }
  return 0;
}
