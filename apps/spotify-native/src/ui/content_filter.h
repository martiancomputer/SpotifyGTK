#pragma once
#include "spotify/session.h"
#include <gio/gio.h>

G_BEGIN_DECLS

typedef enum
{
  SPOTIFYGTK_FILTER_SEARCH = 1,
  SPOTIFYGTK_FILTER_DISCOVERY = 2,
  SPOTIFYGTK_FILTER_RECOMMENDATIONS = 4,
  SPOTIFYGTK_FILTER_QUEUE = 8
} SpotifyGtkFilterScope;
typedef struct _SpotifyGtkFilterList SpotifyGtkFilterList;
SpotifyGtkFilterList *
spotifygtk_filter_list_parse (const gchar *text, gsize length, GError **error);
void spotifygtk_filter_list_free (SpotifyGtkFilterList *list);
guint spotifygtk_filter_list_rule_count (SpotifyGtkFilterList *list);
const gchar *spotifygtk_filter_list_title (SpotifyGtkFilterList *list);
/* -1 allow, 0 no rule, 1 block. */
gint spotifygtk_filter_list_lookup (SpotifyGtkFilterList *list,
                                    const gchar *uri);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (SpotifyGtkFilterList,
                               spotifygtk_filter_list_free)

#define SPOTIFYGTK_TYPE_CONTENT_FILTER (spotifygtk_content_filter_get_type ())
G_DECLARE_FINAL_TYPE (SpotifyGtkContentFilter, spotifygtk_content_filter,
                      SPOTIFYGTK, CONTENT_FILTER, GObject)
SpotifyGtkContentFilter *spotifygtk_content_filter_get_default (void);
/* Returned containers own no tracks. Decision occurs before UI/artwork
 * creation. */
GPtrArray *spotifygtk_content_filter_tracks (SpotifyGtkContentFilter *self,
                                             GPtrArray *tracks,
                                             SpotifyGtkFilterScope scope,
                                             gboolean reveal, guint *hidden);
gboolean spotifygtk_content_filter_blocked (SpotifyGtkContentFilter *self,
                                            const SpotifyNativeTrack *track,
                                            SpotifyGtkFilterScope scope,
                                            const gchar **reason,
                                            gboolean *downrank);
/* Subscription IDs are SHA-256 digests of HTTPS URLs. Configuration is
 * persisted. */
gboolean spotifygtk_content_filter_add (SpotifyGtkContentFilter *self,
                                        const gchar *url, GError **error);
void spotifygtk_content_filter_refresh (SpotifyGtkContentFilter *self);
/* Open the native subscription/personal-rule manager. */
void spotifygtk_content_filter_manage (SpotifyGtkContentFilter *self,
                                       gpointer parent_window);

guint spotifygtk_content_filter_revision (SpotifyGtkContentFilter *self);

gboolean spotifygtk_content_filter_active (SpotifyGtkContentFilter *self,
                                           SpotifyGtkFilterScope scope);

G_END_DECLS
