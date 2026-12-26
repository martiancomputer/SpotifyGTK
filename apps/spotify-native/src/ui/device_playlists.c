#include "device_playlists.h"

#include <glib/gstdio.h>
#include <string.h>

#define MAX_PLAYLISTS 1000
#define MAX_PLAYLIST_ENTRIES 100000
#define MAX_PLAYLIST_DATA_BYTES (24 * 1024 * 1024)

typedef struct {
  gchar *after_uri;
  guint occurrence;
  guint position;
  gboolean pinned;
} OverlayAnchor;

static void
anchor_free (gpointer data)
{
  OverlayAnchor *anchor = data;
  g_free (anchor->after_uri);
  g_free (anchor);
}

typedef struct {
  gchar *uri;
  gchar *name; /* NULL for a Spotify playlist overlay */
  gchar *artwork;
  guint artwork_generation;
  gchar *display_name; /* cached, device-only label for an overlay */
  gint64 added_at;
  GPtrArray *tracks; /* owned SpotifyNativeTrack, ordered */
  GPtrArray *anchors; /* one bounded device-only ordering anchor per track */
} DevicePlaylist;

struct _SpotifyGtkDevicePlaylists {
  gatomicrefcount refs;
  GHashTable *lists; /* URI -> DevicePlaylist */
  GFile *file;
  guint entry_count;
  guint save_id;
  gboolean saving;
  gboolean dirty;
};

static gboolean save_playlists (gpointer data);

static void
playlist_free (gpointer data)
{
  DevicePlaylist *list = data;
  g_free (list->uri);
  g_free (list->name);
  g_free (list->artwork);
  g_free (list->display_name);
  g_ptr_array_unref (list->tracks);
  g_ptr_array_unref (list->anchors);
  g_free (list);
}

static void
remove_unused_art (SpotifyGtkDevicePlaylists *self, const gchar *cover_id)
{
  if (!cover_id) return;
  GHashTableIter it; gpointer value;
  g_hash_table_iter_init (&it, self->lists);
  while (g_hash_table_iter_next (&it, NULL, &value))
    if (g_strcmp0 (((DevicePlaylist *) value)->artwork, cover_id) == 0) return;
  g_autofree gchar *path = spotifygtk_device_playlists_dup_art_path (cover_id);
  if (path) {
    g_autoptr(GFile) file = g_file_new_for_path (path);
    g_file_delete_async (file, G_PRIORITY_LOW, NULL, NULL, NULL);
  }
}

static DevicePlaylist *
playlist_new (const gchar *uri, const gchar *name)
{
  DevicePlaylist *list = g_new0 (DevicePlaylist, 1);
  list->uri = g_strdup (uri);
  list->name = g_strdup (name);
  list->added_at = g_get_real_time () / G_USEC_PER_SEC;
  list->tracks = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_track_free);
  list->anchors = g_ptr_array_new_with_free_func (anchor_free);
  return list;
}

static gboolean
playlist_uri_valid (const gchar *uri)
{
  return uri && (g_str_has_prefix (uri, "local:playlist:") ||
                 g_str_has_prefix (uri, "spotify:playlist:")) &&
         strlen (uri) <= 128;
}

static gboolean
track_uri_valid (const gchar *uri)
{
  return uri && (g_str_has_prefix (uri, "local:track:") ||
                 g_str_has_prefix (uri, "spotify:track:")) &&
         strlen (uri) <= 128;
}

static gchar *
storage_path (void)
{
  return g_build_filename (g_get_user_data_dir (), "spotifygtk",
                           "device-playlists.ini", NULL);
}

static void
store_unref (SpotifyGtkDevicePlaylists *self)
{
  if (!g_atomic_ref_count_dec (&self->refs)) return;
  g_hash_table_unref (self->lists);
  g_object_unref (self->file);
  g_free (self);
}

typedef struct {
  SpotifyGtkDevicePlaylists *store;
  gchar *contents;
} SaveOp;

static void
on_saved (GObject *source, GAsyncResult *result, gpointer user_data)
{
  SaveOp *op = user_data;
  SpotifyGtkDevicePlaylists *self = op->store;
  g_autoptr(GError) error = NULL;
  if (!g_file_replace_contents_finish (G_FILE (source), result, NULL, &error))
    g_warning ("device playlists: save failed: %s", error->message);
  self->saving = FALSE;
  if (self->dirty && !self->save_id)
    save_playlists (self);
  g_free (op->contents);
  g_free (op);
  store_unref (self);
}

static gboolean
save_playlists (gpointer data)
{
  SpotifyGtkDevicePlaylists *self = data;
  self->save_id = 0;
  if (self->saving) {
    self->dirty = TRUE;
    return G_SOURCE_REMOVE;
  }
  self->dirty = FALSE;
  g_autoptr(GKeyFile) key = g_key_file_new ();
  GHashTableIter iter;
  gpointer value;
  guint index = 0;
  g_hash_table_iter_init (&iter, self->lists);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    DevicePlaylist *list = value;
    g_autofree gchar *group = g_strdup_printf ("playlist-%u", index);
    g_key_file_set_string (key, group, "uri", list->uri);
    if (list->name)
      g_key_file_set_string (key, group, "name", list->name);
    if (list->display_name)
      g_key_file_set_string (key, group, "display-name", list->display_name);
    g_key_file_set_int64 (key, group, "added-at", list->added_at);
    if (list->artwork) g_key_file_set_string (key, group, "artwork", list->artwork);
    g_key_file_set_integer (key, group, "count", list->tracks->len);
    for (guint j = 0; j < list->tracks->len; j++) {
      SpotifyNativeTrack *track = g_ptr_array_index (list->tracks, j);
      g_autofree gchar *entry = g_strdup_printf ("entry-%u-%u", index, j);
      g_key_file_set_string (key, entry, "uri", track->uri);
      g_key_file_set_string (key, entry, "title", track->name ? track->name : "");
      g_key_file_set_string (key, entry, "artists", track->artists ? track->artists : "");
      g_key_file_set_string (key, entry, "album", track->album ? track->album : "");
      g_key_file_set_string (key, entry, "cover", track->cover_id ? track->cover_id : "");
      g_key_file_set_int64 (key, entry, "duration", track->duration_ms);
      OverlayAnchor *anchor = g_ptr_array_index (list->anchors, j);
      if (anchor->pinned) {
        g_key_file_set_string (key, entry, "after-uri", anchor->after_uri ?: "");
        g_key_file_set_integer (key, entry, "after-occurrence", anchor->occurrence);
        g_key_file_set_integer (key, entry, "position", anchor->position);
      }
    }
    index++;
  }
  gsize length = 0;
  gchar *contents = g_key_file_to_data (key, &length, NULL);
  if (!contents || length > MAX_PLAYLIST_DATA_BYTES) {
    g_warning ("device playlists: refusing oversized save");
    g_free (contents);
    return G_SOURCE_REMOVE;
  }
  g_autofree gchar *path = storage_path ();
  g_autofree gchar *dir = g_path_get_dirname (path);
  if (g_mkdir_with_parents (dir, 0700) != 0) {
    g_free (contents);
    return G_SOURCE_REMOVE;
  }
  SaveOp *op = g_new0 (SaveOp, 1);
  op->store = self;
  op->contents = contents;
  g_atomic_ref_count_inc (&self->refs);
  self->saving = TRUE;
  g_file_replace_contents_async (self->file, contents, length, NULL, FALSE,
                                 G_FILE_CREATE_PRIVATE, NULL, on_saved, op);
  return G_SOURCE_REMOVE;
}

static void
schedule_save (SpotifyGtkDevicePlaylists *self)
{
  if (!self->save_id)
    self->save_id = g_timeout_add (250, save_playlists, self);
}

SpotifyGtkDevicePlaylists *
spotifygtk_device_playlists_new (void)
{
  SpotifyGtkDevicePlaylists *self = g_new0 (SpotifyGtkDevicePlaylists, 1);
  g_atomic_ref_count_init (&self->refs);
  self->lists = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                      playlist_free);
  g_autofree gchar *path = storage_path ();
  self->file = g_file_new_for_path (path);
  GStatBuf st;
  if (g_stat (path, &st) != 0 || st.st_size <= 0 ||
      st.st_size > MAX_PLAYLIST_DATA_BYTES)
    return self;
  g_autoptr(GKeyFile) key = g_key_file_new ();
  if (!g_key_file_load_from_file (key, path, G_KEY_FILE_NONE, NULL))
    return self;
  guint entries = 0;
  for (guint i = 0; i < MAX_PLAYLISTS; i++) {
    g_autofree gchar *group = g_strdup_printf ("playlist-%u", i);
    if (!g_key_file_has_group (key, group)) break;
    g_autofree gchar *uri = g_key_file_get_string (key, group, "uri", NULL);
    g_autofree gchar *name = g_key_file_get_string (key, group, "name", NULL);
    g_autofree gchar *display_name = g_key_file_get_string (
      key, group, "display-name", NULL);
    if (!playlist_uri_valid (uri) ||
        (g_str_has_prefix (uri, "local:") && (!name || !*name)) ||
        (name && strlen (name) > 256) ||
        (display_name && strlen (display_name) > 256))
      continue;
    gint count = g_key_file_get_integer (key, group, "count", NULL);
    if (count < 0 || (guint) count > MAX_PLAYLIST_ENTRIES - entries) continue;
    DevicePlaylist *list = playlist_new (uri, name);
    g_autofree gchar *artwork = g_key_file_get_string (key, group, "artwork", NULL);
    g_autofree gchar *art_path = spotifygtk_device_playlists_dup_art_path (artwork);
    if (name && art_path) list->artwork = g_strdup (artwork);
    gint64 added_at = g_key_file_get_int64 (key, group, "added-at", NULL);
    if (added_at > 0) list->added_at = added_at;
    else list->added_at = 0; /* old files have no trustworthy creation time */
    if (!name && display_name)
      list->display_name = g_strdup (display_name);
    for (gint j = 0; j < count; j++) {
      g_autofree gchar *entry = g_strdup_printf ("entry-%u-%d", i, j);
      g_autofree gchar *track_uri = g_key_file_get_string (key, entry, "uri", NULL);
      if (!track_uri_valid (track_uri) ||
          (name == NULL && !g_str_has_prefix (track_uri, "local:")))
        continue;
      SpotifyNativeTrack *track = g_new0 (SpotifyNativeTrack, 1);
      track->uri = g_strdup (track_uri);
      track->name = g_key_file_get_string (key, entry, "title", NULL);
      track->artists = g_key_file_get_string (key, entry, "artists", NULL);
      track->album = g_key_file_get_string (key, entry, "album", NULL);
      track->cover_id = g_key_file_get_string (key, entry, "cover", NULL);
      track->duration_ms = g_key_file_get_int64 (key, entry, "duration", NULL);
      if (!track->name || strlen (track->name) > 4096 ||
          !track->artists || strlen (track->artists) > 4096 ||
          !track->album || strlen (track->album) > 4096 ||
          !track->cover_id || strlen (track->cover_id) > 128) {
        spotifygtk_native_track_free (track);
        continue;
      }
      g_ptr_array_add (list->tracks, track);
      OverlayAnchor *anchor = g_new0 (OverlayAnchor, 1);
      g_autofree gchar *after = g_key_file_get_string (key, entry, "after-uri", NULL);
      gint position = g_key_file_get_integer (key, entry, "position", NULL);
      gint occurrence = g_key_file_get_integer (key, entry, "after-occurrence", NULL);
      if (after && (!*after || (g_str_has_prefix (after, "spotify:track:") &&
                               strlen (after) <= 128)) &&
          position >= 0 && position <= MAX_PLAYLIST_ENTRIES &&
          occurrence >= 0 && occurrence < MAX_PLAYLIST_ENTRIES) {
        anchor->pinned = TRUE;
        anchor->after_uri = g_strdup (after);
        anchor->position = position;
        anchor->occurrence = occurrence;
      }
      g_ptr_array_add (list->anchors, anchor);
      entries++;
    }
    g_hash_table_replace (self->lists, g_strdup (uri), list);
  }
  self->entry_count = entries;
  return self;
}

void
spotifygtk_device_playlists_free (SpotifyGtkDevicePlaylists *self)
{
  if (!self) return;
  if (self->save_id) {
    g_source_remove (self->save_id);
    save_playlists (self);
  }
  while (self->saving || self->dirty)
    g_main_context_iteration (NULL, TRUE);
  store_unref (self);
}

gchar *
spotifygtk_device_playlists_create (SpotifyGtkDevicePlaylists *self,
                                    const gchar *name)
{
  g_return_val_if_fail (self != NULL, NULL);
  if (!name || !*name || strlen (name) > 256 ||
      g_hash_table_size (self->lists) >= MAX_PLAYLISTS)
    return NULL;
  g_autofree gchar *uuid = g_uuid_string_random ();
  gchar *uri = g_strconcat ("local:playlist:", uuid, NULL);
  g_hash_table_replace (self->lists, g_strdup (uri), playlist_new (uri, name));
  schedule_save (self);
  return uri;
}

gboolean
spotifygtk_device_playlists_rename (SpotifyGtkDevicePlaylists *self,
                                     const gchar *uri, const gchar *name)
{
  DevicePlaylist *list = self && uri ? g_hash_table_lookup (self->lists, uri) : NULL;
  if (!list || !g_str_has_prefix (uri, "local:playlist:") ||
      !name || !*name || strlen (name) > 256)
    return FALSE;
  g_free (list->name);
  list->name = g_strdup (name);
  schedule_save (self);
  return TRUE;
}

gboolean
spotifygtk_device_playlists_delete (SpotifyGtkDevicePlaylists *self,
                                     const gchar *uri)
{
  DevicePlaylist *list = self && uri ? g_hash_table_lookup (self->lists, uri) : NULL;
  if (!list || !g_str_has_prefix (uri, "local:playlist:")) return FALSE;
  self->entry_count -= list->tracks->len;
  g_autofree gchar *artwork = g_strdup (list->artwork);
  g_hash_table_remove (self->lists, uri);
  remove_unused_art (self, artwork);
  schedule_save (self);
  return TRUE;
}

void
spotifygtk_device_playlists_set_overlay_name (SpotifyGtkDevicePlaylists *self,
                                                const gchar *uri,
                                                const gchar *name)
{
  DevicePlaylist *list = self && uri ? g_hash_table_lookup (self->lists, uri) : NULL;
  if (!list || list->name || !name || !*name || strlen (name) > 256 ||
      !g_str_has_prefix (uri, "spotify:playlist:"))
    return;
  if (g_strcmp0 (list->display_name, name) == 0) return;
  g_free (list->artwork);
  g_free (list->display_name);
  list->display_name = g_strdup (name);
  schedule_save (self);
}

gboolean
spotifygtk_device_playlists_add (SpotifyGtkDevicePlaylists *self,
                                  const gchar *playlist_uri,
                                  const SpotifyNativeTrack *track)
{
  if (!self || !playlist_uri_valid (playlist_uri) || !track ||
      !track_uri_valid (track->uri)) return FALSE;
  if ((track->name && strlen (track->name) > 4096) ||
      (track->artists && strlen (track->artists) > 4096) ||
      (track->album && strlen (track->album) > 4096) ||
      (track->cover_id && strlen (track->cover_id) > 128) ||
      self->entry_count >= MAX_PLAYLIST_ENTRIES)
    return FALSE;
  if (g_str_has_prefix (playlist_uri, "spotify:playlist:") &&
      !g_str_has_prefix (track->uri, "local:track:"))
    return FALSE;
  DevicePlaylist *list = g_hash_table_lookup (self->lists, playlist_uri);
  if (!list) {
    if (!g_str_has_prefix (playlist_uri, "spotify:playlist:") ||
        g_hash_table_size (self->lists) >= MAX_PLAYLISTS)
      return FALSE;
    list = playlist_new (playlist_uri, NULL);
    g_hash_table_insert (self->lists, g_strdup (playlist_uri), list);
  }
  if (list->tracks->len >= MAX_PLAYLIST_ENTRIES)
    return FALSE;
  g_ptr_array_add (list->tracks, spotifygtk_native_track_copy (track));
  g_ptr_array_add (list->anchors, g_new0 (OverlayAnchor, 1));
  self->entry_count++;
  schedule_save (self);
  return TRUE;
}

gboolean
spotifygtk_device_playlists_remove (SpotifyGtkDevicePlaylists *self,
                                     const gchar *playlist_uri,
                                     const gchar *track_uri, guint occurrence)
{
  DevicePlaylist *list = self && playlist_uri
    ? g_hash_table_lookup (self->lists, playlist_uri) : NULL;
  if (!list || !track_uri) return FALSE;
  guint seen = 0;
  for (guint i = 0; i < list->tracks->len; i++) {
    SpotifyNativeTrack *track = g_ptr_array_index (list->tracks, i);
    if (g_strcmp0 (track->uri, track_uri) != 0) continue;
    if (seen++ != occurrence) continue;
    g_ptr_array_remove_index (list->tracks, i);
    g_ptr_array_remove_index (list->anchors, i);
    self->entry_count--;
    schedule_save (self);
    return TRUE;
  }
  return FALSE;
}

/* Rebuild device entries in visual order. A Spotify overlay stores only
 * local songs and their anchors, never copies of the server rows. */
gboolean
spotifygtk_device_playlists_move (SpotifyGtkDevicePlaylists *self, const gchar *uri,
                                  GPtrArray *rows, guint from, guint to)
{
  if (!self || !uri || !rows || from >= rows->len || to >= rows->len) return FALSE;
  DevicePlaylist *list = g_hash_table_lookup (self->lists, uri);
  gboolean device = g_str_has_prefix (uri, "local:playlist:");
  if (device && (!list || !list->name)) return FALSE;
  guint n = list ? list->tracks->len : 0;
  g_autofree gboolean *used = g_new0 (gboolean, n);
  guint count = 0;
  for (guint i = 0; i < rows->len; i++) {
    SpotifyNativeTrack *track = rows->pdata[i];
    if (!device && !track->device_index) continue;
    guint index = track->device_index - 1;
    if (index >= n || used[index] || (device && index != i)) return FALSE;
    SpotifyNativeTrack *stored = list->tracks->pdata[index];
    if (g_strcmp0 (stored->uri, track->uri)) return FALSE;
    used[index] = TRUE;
    count++;
  }
  if (count != n) return FALSE;
  if (!n) return TRUE;
  g_autofree gpointer *tracks = g_new (gpointer, n);
  g_autofree gpointer *anchors = g_new (gpointer, n);
  g_autoptr(GHashTable) occurrences = g_hash_table_new (g_str_hash, g_str_equal);
  const gchar *prev = "";
  guint occurrence = 0, position = 0, next = 0;
  for (guint i = 0; i < rows->len; i++) {
    guint old = i;
    if (i == to)
      old = from;
    else if (from < to && i >= from && i < to)
      old = i + 1;
    else if (from > to && i > to && i <= from)
      old = i - 1;
    SpotifyNativeTrack *track = rows->pdata[old];
    if (!track->device_index) {
      prev = track->uri;
      occurrence = GPOINTER_TO_UINT (g_hash_table_lookup (occurrences, prev));
      g_hash_table_insert (occurrences, track->uri, GUINT_TO_POINTER (occurrence + 1));
      position++;
      continue;
    }
    guint index = track->device_index - 1;
    tracks[next] = list->tracks->pdata[index];
    OverlayAnchor *anchor = anchors[next++] = list->anchors->pdata[index];
    if (!device) {
      g_free (anchor->after_uri);
      anchor->after_uri = g_strdup (prev);
      anchor->occurrence = occurrence;
      anchor->position = position;
      anchor->pinned = TRUE;
    }
  }
  memcpy (list->tracks->pdata, tracks, n * sizeof (gpointer));
  memcpy (list->anchors->pdata, anchors, n * sizeof (gpointer));
  schedule_save (self);
  return TRUE;
}

gboolean
spotifygtk_device_playlists_remove_at (SpotifyGtkDevicePlaylists *self,
                                        const gchar *playlist_uri, guint index,
                                        const gchar *expected_uri)
{
  DevicePlaylist *list = self && playlist_uri
    ? g_hash_table_lookup (self->lists, playlist_uri) : NULL;
  if (!list || index >= list->tracks->len) return FALSE;
  const SpotifyNativeTrack *track = g_ptr_array_index (list->tracks, index);
  if (g_strcmp0 (track->uri, expected_uri) != 0) return FALSE;
  g_ptr_array_remove_index (list->tracks, index);
  g_ptr_array_remove_index (list->anchors, index);
  self->entry_count--;
  schedule_save (self);
  return TRUE;
}

void
spotifygtk_device_playlist_info_free (SpotifyGtkDevicePlaylistInfo *info)
{
  if (!info) return;
  g_free (info->uri);
  g_free (info->name);
  g_free (info->cover_id);
  g_free (info);
}

gchar *
spotifygtk_playlist_search_terms (SpotifyGtkDevicePlaylists *self,
                                  const gchar *uri, GPtrArray *tracks)
{
  DevicePlaylist *local = self && uri ? g_hash_table_lookup (self->lists, uri) : NULL;
  if (!local && !tracks) return NULL;
  GPtrArray *sources[] = { local ? local->tracks : NULL, tracks };
  g_autoptr(GString) terms = g_string_new (NULL);
  for (guint i = 0; i < G_N_ELEMENTS (sources); i++) {
    GPtrArray *rows = sources[i];
    for (guint j = 0; rows && j < rows->len; j++) {
      const SpotifyNativeTrack *track = rows->pdata[j];
      if (!track) continue;
      const gchar *fields[] = { track->name, track->artists };
      for (guint k = 0; k < G_N_ELEMENTS (fields); k++) {
        if (!fields[k] || !*fields[k]) continue;
        if (terms->len) g_string_append_c (terms, '\n');
        g_string_append (terms, fields[k]);
      }
    }
  }
  return terms->len ? g_utf8_casefold (terms->str, terms->len) : NULL;
}

GPtrArray *
spotifygtk_device_playlists_list (SpotifyGtkDevicePlaylists *self)
{
  GPtrArray *out = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_device_playlist_info_free);
  if (!self) return out;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init (&iter, self->lists);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    DevicePlaylist *list = value;
    if (!list->name && !list->tracks->len) continue;
    SpotifyGtkDevicePlaylistInfo *info = g_new0 (SpotifyGtkDevicePlaylistInfo, 1);
    info->uri = g_strdup (list->uri);
    info->name = g_strdup (list->name ? list->name :
      list->display_name ? list->display_name : "Spotify playlist with device tracks");
    info->overlay = !list->name;
    info->added_at = list->added_at;
    if (list->artwork) info->cover_id = g_strdup (list->artwork);
    else if (list->tracks->len)
      info->cover_id = g_strdup (((SpotifyNativeTrack *)
        g_ptr_array_index (list->tracks, 0))->cover_id);
    g_ptr_array_add (out, info);
  }
  return out;
}

typedef struct { guint at, index; } Placement;

static gint
compare_placement (gconstpointer a, gconstpointer b)
{
  const Placement *pa = a, *pb = b;
  if (pa->at != pb->at) return (pa->at > pb->at) - (pa->at < pb->at);
  return (pa->index > pb->index) - (pa->index < pb->index);
}

GPtrArray *
spotifygtk_device_playlists_tracks (SpotifyGtkDevicePlaylists *self,
                                    const gchar *playlist_uri,
                                    GPtrArray *server_tracks)
{
  GPtrArray *out = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_track_free);
  DevicePlaylist *list = self && playlist_uri
    ? g_hash_table_lookup (self->lists, playlist_uri) : NULL;
  guint n = server_tracks ? server_tracks->len : 0;
  g_autoptr(GHashTable) occurrences = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr(GHashTable) positions = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  const gchar *tail = ""; guint tail_occurrence = 0;
  for (guint i = 0; i < n; i++) {
    const SpotifyNativeTrack *t = g_ptr_array_index (server_tracks, i);
    guint occurrence = GPOINTER_TO_UINT (g_hash_table_lookup (occurrences, t->uri));
    g_autofree gchar *key = g_strdup_printf ("%s#%u", t->uri, occurrence);
    g_hash_table_insert (positions, g_steal_pointer (&key), GUINT_TO_POINTER (i + 1));
    g_hash_table_replace (occurrences, g_strdup (t->uri), GUINT_TO_POINTER (occurrence + 1));
    tail = t->uri; tail_occurrence = occurrence;
  }
  g_autoptr(GArray) placements = g_array_new (FALSE, FALSE, sizeof (Placement));
  for (guint i = 0; list && i < list->tracks->len; i++) {
    OverlayAnchor *anchor = g_ptr_array_index (list->anchors, i);
    if (!list->name && server_tracks && !anchor->pinned) {
      /* Pin once against the real server sequence, not an offline empty view.
       * Appending Spotify songs later no longer moves this local insertion. */
      anchor->pinned = TRUE;
      anchor->after_uri = g_strdup (tail);
      anchor->occurrence = tail_occurrence;
      anchor->position = n;
      schedule_save (self);
    }
    guint at = n;
    if (!list->name && anchor->pinned && server_tracks) {
      g_autofree gchar *key = g_strdup_printf ("%s#%u", anchor->after_uri, anchor->occurrence);
      gpointer position = g_hash_table_lookup (positions, key);
      at = !*anchor->after_uri ? 0 : position
        ? GPOINTER_TO_UINT (position) : MIN (anchor->position, n);
    }
    Placement placement = { at, i };
    g_array_append_val (placements, placement);
  }
  g_array_sort (placements, compare_placement);
  guint next = 0;
  for (guint i = 0; i <= n; i++) {
    while (next < placements->len && g_array_index (placements, Placement, next).at == i) {
      guint index = g_array_index (placements, Placement, next++).index;
      SpotifyNativeTrack *track = spotifygtk_native_track_copy (g_ptr_array_index (list->tracks, index));
      track->device_index = index + 1;
      g_free (track->section_detail);
      track->section_detail = g_strdup ("On this device");
      g_ptr_array_add (out, track);
    }
    if (i < n) g_ptr_array_add (out, spotifygtk_native_track_copy (g_ptr_array_index (server_tracks, i)));
  }
  return out;
}

typedef struct {
  SpotifyGtkDevicePlaylists *store;
  gchar *uri, *cover_id;
  GBytes *jpeg;
  guint generation;
} ArtworkSave;

static void
artwork_save_free (gpointer data)
{
  ArtworkSave *save = data;
  store_unref (save->store);
  g_free (save->uri); g_free (save->cover_id); g_bytes_unref (save->jpeg); g_free (save);
}

static void
artwork_save_worker (GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
  ArtworkSave *save = data;
  g_autofree gchar *path = spotifygtk_device_playlists_dup_art_path (save->cover_id);
  g_autofree gchar *dir = g_path_get_dirname (path);
  g_autoptr(GError) error = NULL;
  if (g_mkdir_with_parents (dir, 0700) != 0) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not create the playlist image directory."); return;
  }
  g_autoptr(GFile) file = g_file_new_for_path (path);
  gsize size; const gchar *bytes = g_bytes_get_data (save->jpeg, &size);
  if (!g_file_replace_contents (file, bytes, size, NULL, FALSE, G_FILE_CREATE_PRIVATE, NULL, cancel, &error)) {
    g_task_return_error (task, g_steal_pointer (&error)); return;
  }
  g_task_return_boolean (task, TRUE); (void) source;
}

void
spotifygtk_device_playlists_set_artwork (SpotifyGtkDevicePlaylists *self,
                                        const gchar *uri, GBytes *jpeg,
                                        GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  GTask *task = g_task_new (NULL, cancel, callback, data);
  g_task_set_source_tag (task, spotifygtk_device_playlists_set_artwork);
  DevicePlaylist *list = self && uri ? g_hash_table_lookup (self->lists, uri) : NULL;
  gsize size = jpeg ? g_bytes_get_size (jpeg) : 0;
  const guint8 *bytes = jpeg ? g_bytes_get_data (jpeg, NULL) : NULL;
  if (!list || !list->name || size < 4 || size > 192 * 1024 || bytes[0] != 0xff || bytes[1] != 0xd8) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Choose a device playlist and a valid cropped JPEG image.");
    g_object_unref (task); return;
  }
  ArtworkSave *save = g_new0 (ArtworkSave, 1);
  g_atomic_ref_count_inc (&self->refs); save->store = self;
  save->uri = g_strdup (uri); save->jpeg = g_bytes_ref (jpeg);
  save->generation = ++list->artwork_generation;
  /* Never reuse a filename while an obsolete version may be deleting. */
  g_autofree gchar *nonce = g_uuid_string_random ();
  g_autofree gchar *hash = g_compute_checksum_for_string (G_CHECKSUM_SHA256, nonce, -1);
  save->cover_id = g_strconcat ("local:playlist-art:", hash, NULL);
  g_task_set_task_data (task, save, artwork_save_free);
  g_task_run_in_thread (task, artwork_save_worker); g_object_unref (task);
}

gboolean
spotifygtk_device_playlists_set_artwork_finish (SpotifyGtkDevicePlaylists *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, NULL), FALSE);
  if (!g_task_propagate_boolean (G_TASK (result), error)) return FALSE;
  ArtworkSave *save = g_task_get_task_data (G_TASK (result));
  g_return_val_if_fail (save->store == self, FALSE);
  DevicePlaylist *list = g_hash_table_lookup (self->lists, save->uri);
  if (!list || list->artwork_generation != save->generation) {
    remove_unused_art (self, save->cover_id);
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "The playlist changed while saving its image."); return FALSE;
  }
  g_autofree gchar *previous = g_steal_pointer (&list->artwork);
  list->artwork = g_strdup (save->cover_id);
  remove_unused_art (self, previous); schedule_save (self);
  return TRUE;
}
