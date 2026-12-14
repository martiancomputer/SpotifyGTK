#pragma once
#include <glib.h>

G_BEGIN_DECLS

typedef enum
{
  SPOTIFYGTK_SEARCH_STANDARD,
  SPOTIFYGTK_SEARCH_AGGRESSIVE,
  SPOTIFYGTK_SEARCH_STRICT
} SpotifyGtkSearchMode;

/* Returned array owns only its container. Input tracks remain borrowed. */
GPtrArray *spotifygtk_search_ranked (GPtrArray *tracks, const gchar *query,
                                     SpotifyGtkSearchMode mode);

G_END_DECLS
