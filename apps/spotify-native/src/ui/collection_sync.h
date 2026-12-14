#pragma once
#include <gio/gio.h>

G_BEGIN_DECLS

typedef void (*SpotifyCollectionSyncDone) (gboolean ok, guint16 status,
                                           gpointer data);
typedef gboolean (*SpotifyCollectionSyncSend) (
    const gchar *account, const gchar *set, const gchar *uri, gboolean desired,
    SpotifyCollectionSyncDone done, gpointer done_data, gpointer data);

#define SPOTIFYGTK_TYPE_COLLECTION_SYNC                                       \
  (spotifygtk_collection_sync_get_type ())
G_DECLARE_FINAL_TYPE (SpotifyGtkCollectionSync, spotifygtk_collection_sync,
                      SPOTIFYGTK, COLLECTION_SYNC, GObject)
SpotifyGtkCollectionSync *
spotifygtk_collection_sync_new (SpotifyCollectionSyncSend send, gpointer data);
void spotifygtk_collection_sync_set_account (SpotifyGtkCollectionSync *self,
                                             const gchar *account);
void spotifygtk_collection_sync_set_ready (SpotifyGtkCollectionSync *self,
                                           gboolean ready);
gboolean spotifygtk_collection_sync_set (SpotifyGtkCollectionSync *self,
                                         const gchar *set, const gchar *uri,
                                         gboolean desired, gboolean previous);
/* Overlay pending intentions onto a server collection snapshot. */
void spotifygtk_collection_sync_overlay (SpotifyGtkCollectionSync *self,
                                         const gchar *set, GHashTable *uris);
/* settled(set, uri, desired, success), always on the creating main context. */

void spotifygtk_collection_sync_stop (SpotifyGtkCollectionSync *self);

G_END_DECLS
