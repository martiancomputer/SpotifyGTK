#pragma once
#include <json-glib/json-glib.h>
#include <gio/gio.h>

#define SPOTIFYGTK_HOME_MAX_SECTIONS 32
#define SPOTIFYGTK_HOME_MAX_CARDS 64
#define SPOTIFYGTK_HOME_MAX_BYTES (4 * 1024 * 1024)
/* Display snapshots can survive offline days; only fresh snapshots suppress
 * the asynchronous server refresh. Neither duration retains decoded artwork. */
#define SPOTIFYGTK_HOME_FRESH_SECONDS (15 * 60)
#define SPOTIFYGTK_HOME_SAVED_SECONDS (7 * 24 * 60 * 60)

typedef struct { gchar *uri, *title, *subtitle, *cover; } SpotifyHomeCard;
typedef struct { gchar *title, *subtitle; GPtrArray *cards; } SpotifyHomeSection;
typedef struct { gchar *greeting; GPtrArray *sections; } SpotifyHomeFeed;

void spotifygtk_home_feed_free (SpotifyHomeFeed *feed);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (SpotifyHomeFeed, spotifygtk_home_feed_free)
/* Choose shelf-sized artwork from approved sources. Returns an owned hex
 * image ID, a full CDN URL, or an empty string when no source is usable. */
gchar *spotifygtk_card_cover_from_sources (JsonArray *sources);
gboolean spotifygtk_home_uri_supported (const gchar *uri);
SpotifyHomeFeed *spotifygtk_home_feed_parse (JsonNode *root, GError **error);
/* Compact snapshots contain display fields only, never tracking payloads. */
GBytes *spotifygtk_home_feed_encode (const SpotifyHomeFeed *feed);
SpotifyHomeFeed *spotifygtk_home_feed_decode (GBytes *bytes);
