#include "collection_sync.h"
#include <glib/gstdio.h>
#include <string.h>

#define MAX_PENDING 4096
#define MAX_INFLIGHT 4
#define MAX_SAVES 64

typedef struct
{
  gchar *set, *uri;
  gboolean desired, confirmed, inflight;
  guint64 revision;
  guint attempts;
  gint64 retry_at;
} Mutation;

struct _SpotifyGtkCollectionSync
{
  GObject parent;
  GHashTable *pending;
  gchar *account, *path;
  guint epoch, inflight, retry;
  gboolean ready, loading, load_started;
  GQueue saves;
  SpotifyCollectionSyncSend send;
  gpointer send_data;
};
G_DEFINE_TYPE (SpotifyGtkCollectionSync, spotifygtk_collection_sync,
               G_TYPE_OBJECT)
static guint settled_signal, authentication_signal;
static void pump (SpotifyGtkCollectionSync *self);
static void persist (SpotifyGtkCollectionSync *self);
static void maybe_load (SpotifyGtkCollectionSync *self);

static void
mutation_free (gpointer data)
{
  Mutation *m = data;
  g_free (m->set);
  g_free (m->uri);
  g_free (m);
}
static gchar *
mutation_key (const gchar *set, const gchar *uri)
{
  return g_strconcat (set, "|", uri, NULL);
}
static gboolean
valid_entity (const gchar *set, const gchar *uri)
{
  if (!set || !*set || strlen (set) > 64 || strpbrk (set, "|\r\n"))
    return FALSE;
  const gchar *prefixes[]
      = { "spotify:track:", "spotify:album:", "spotify:artist:" };
  for (guint i = 0; i < G_N_ELEMENTS (prefixes); i++)
    {
      if (!uri || !g_str_has_prefix (uri, prefixes[i]))
        continue;
      const gchar *id = uri + strlen (prefixes[i]);
      if (strlen (id) != 22)
        return FALSE;
      for (guint j = 0; j < 22; j++)
        if (!g_ascii_isalnum (id[j]))
          return FALSE;
      return TRUE;
    }
  return FALSE;
}

typedef struct
{
  GWeakRef sync;
  guint epoch;
  gchar *key;
  gboolean sent;
  guint64 revision;
} Completion;
static void
completion_free (Completion *c)
{
  g_weak_ref_clear (&c->sync);
  g_free (c->key);
  g_free (c);
}
static void
finished (gboolean ok, guint16 status, gpointer data)
{
  Completion *c = data;
  g_autoptr (SpotifyGtkCollectionSync) self = g_weak_ref_get (&c->sync);
  if (!self || c->epoch != self->epoch)
    {
      completion_free (c);
      return;
    }
  self->inflight--;
  Mutation *m = g_hash_table_lookup (self->pending, c->key);
  if (m)
    {
      m->inflight = FALSE;
      if (ok)
        m->confirmed = c->sent;
      if (m->revision != c->revision)
        {
          m->attempts = 0;
          m->retry_at = 0;
        }
      else if (ok)
        {
          gchar *set = g_strdup (m->set), *uri = g_strdup (m->uri);
          gboolean desired = m->desired;
          g_hash_table_remove (self->pending, c->key);
          g_signal_emit (self, settled_signal, 0, set, uri, desired, TRUE);
          g_free (set);
          g_free (uri);
        }
      else if (status == 0 || status == 408 || status == 429 || status >= 500
               || status == 401)
        {
          guint wait = MIN (60u, 1u << MIN (m->attempts, 5u));
          m->retry_at
              = g_get_monotonic_time () + (gint64)wait * G_USEC_PER_SEC;
          if (status == 401 && self->ready)
            {
              self->ready = FALSE;
              g_signal_emit (self, authentication_signal, 0);
            }
        }
      else
        {
          gchar *set = g_strdup (m->set), *uri = g_strdup (m->uri);
          gboolean confirmed = m->confirmed;
          g_hash_table_remove (self->pending, c->key);
          g_signal_emit (self, settled_signal, 0, set, uri, confirmed, FALSE);
          g_free (set);
          g_free (uri);
        }
    }
  completion_free (c);
  persist (self);
  pump (self);
}
static gboolean
retry_ready (gpointer data)
{
  SpotifyGtkCollectionSync *self = data;
  self->retry = 0;
  pump (self);
  return G_SOURCE_REMOVE;
}
static void
pump (SpotifyGtkCollectionSync *self)
{
  if (!self->ready || self->loading || !self->account || !self->send)
    return;
  g_autoptr (GPtrArray) keys = g_ptr_array_new_with_free_func (g_free);
  GHashTableIter iter;
  gpointer key;
  g_hash_table_iter_init (&iter, self->pending);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    g_ptr_array_add (keys, g_strdup (key));
  gint64 now = g_get_monotonic_time (), soon = G_MAXINT64;
  for (guint i = 0; i < keys->len && self->inflight < MAX_INFLIGHT; i++)
    {
      Mutation *m = g_hash_table_lookup (self->pending, keys->pdata[i]);
      if (!m || m->inflight)
        continue;
      if (m->retry_at > now)
        {
          soon = MIN (soon, m->retry_at);
          continue;
        }
      Completion *c = g_new0 (Completion, 1);
      g_weak_ref_init (&c->sync, self);
      c->epoch = self->epoch;
      c->key = g_strdup (keys->pdata[i]);
      c->sent = m->desired;
      c->revision = m->revision;
      m->inflight = TRUE;
      m->attempts++;
      self->inflight++;
      if (!self->send (self->account, m->set, m->uri, m->desired, finished, c,
                       self->send_data))
        {
          m->inflight = FALSE;
          self->inflight--;
          self->ready = FALSE;
          completion_free (c);
          break;
        }
    }
  if (soon != G_MAXINT64 && !self->retry)
    self->retry = g_timeout_add (MAX (1, (soon - now + 999) / 1000),
                                 retry_ready, self);
}

/* Coalesce immutable snapshots per path and serialize every file replacement.
 * Account switching must not discard an update waiting behind an older write.
 */
typedef struct
{
  SpotifyGtkCollectionSync *sync;
  GApplication *application;
  gchar *path, *bytes;
  gsize length;
  gboolean started;
} Save;
static void save_next (SpotifyGtkCollectionSync *self);
static Save *
queued_save (SpotifyGtkCollectionSync *self)
{
  for (GList *entry = self->saves.head; entry; entry = entry->next)
    {
      Save *save = entry->data;
      if (!save->started && g_strcmp0 (save->path, self->path) == 0)
        return save;
    }
  return NULL;
}
static void
saved (GObject *source, GAsyncResult *result, gpointer data)
{
  Save *save = data;
  g_autoptr (SpotifyGtkCollectionSync) self = g_object_ref (save->sync);
  g_autoptr (GError) error = NULL;
  if (!g_file_replace_contents_finish (G_FILE (source), result, NULL, &error))
    g_warning ("Could not persist collection changes: %s", error->message);
  g_assert (g_queue_peek_head (&self->saves) == save);
  g_queue_pop_head (&self->saves);
  save_next (self);
  maybe_load (self);
  g_object_unref (save->sync);
  if (save->application)
    {
      g_application_release (save->application);
      g_object_unref (save->application);
    }
  g_free (save->path);
  g_free (save->bytes);
  g_free (save);
}
static void
save_next (SpotifyGtkCollectionSync *self)
{
  Save *save = g_queue_peek_head (&self->saves);
  if (!save || save->started)
    return;
  save->started = TRUE;
  g_autoptr (GFile) file = g_file_new_for_path (save->path);
  g_file_replace_contents_async (file, save->bytes, save->length, NULL, FALSE,
                                 G_FILE_CREATE_PRIVATE
                                     | G_FILE_CREATE_REPLACE_DESTINATION,
                                 NULL, saved, save);
}
static void
persist (SpotifyGtkCollectionSync *self)
{
  if (!self->path || self->loading)
    return;
  g_autoptr (GKeyFile) key = g_key_file_new ();
  GHashTableIter iter;
  gpointer value;
  guint n = 0;
  g_hash_table_iter_init (&iter, self->pending);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      Mutation *m = value;
      g_autofree gchar *group = g_strdup_printf ("change-%u", n++);
      g_key_file_set_string (key, group, "set", m->set);
      g_key_file_set_string (key, group, "uri", m->uri);
      g_key_file_set_boolean (key, group, "desired", m->desired);
      g_key_file_set_boolean (key, group, "confirmed", m->confirmed);
    }
  Save *save = queued_save (self);
  if (save)
    g_clear_pointer (&save->bytes, g_free);
  else
    {
      /* New edits reserve capacity before being accepted. Loading another
       * account also waits for capacity, bounding this persistence queue. */
      g_assert_cmpuint (self->saves.length, <, MAX_SAVES);
      save = g_new0 (Save, 1);
      save->sync = g_object_ref (self);
      save->path = g_strdup (self->path);
      GApplication *application = g_application_get_default ();
      if (application && g_application_get_is_registered (application))
        {
          save->application = g_object_ref (application);
          g_application_hold (application);
        }
      g_queue_push_tail (&self->saves, save);
    }
  save->bytes = g_key_file_to_data (key, &save->length, NULL);
  save_next (self);
}

static void
load_worker (GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
  g_autofree gchar *contents = NULL;
  gsize length = 0;
  g_autoptr (GFile) file = g_file_new_for_path (data);
  g_autoptr (GFileInputStream) in = g_file_read (file, cancel, NULL);
  if (in)
    {
      GByteArray *bytes = g_byte_array_new ();
      guint8 block[8192];
      gssize n;
      while ((n = g_input_stream_read (G_INPUT_STREAM (in), block,
                                       sizeof block, cancel, NULL))
             > 0)
        {
          if (bytes->len + (gsize)n > 2 * 1024 * 1024)
            {
              g_byte_array_unref (bytes);
              bytes = NULL;
              break;
            }
          g_byte_array_append (bytes, block, n);
        }
      if (bytes && n >= 0)
        {
          length = bytes->len;
          g_byte_array_append (bytes, (guint8 *)"", 1);
          contents = (gchar *)g_byte_array_free (bytes, FALSE);
        }
      else if (bytes)
        g_byte_array_unref (bytes);
    }
  g_autoptr (GKeyFile) key = g_key_file_new ();
  if (contents)
    g_key_file_load_from_data (key, contents, length, G_KEY_FILE_NONE, NULL);
  g_task_return_pointer (task, g_steal_pointer (&key),
                         (GDestroyNotify)g_key_file_unref);
  (void)source;
}
static void
load_done (GObject *source, GAsyncResult *result, gpointer data)
{
  Completion *c = data;
  SpotifyGtkCollectionSync *self = SPOTIFYGTK_COLLECTION_SYNC (source);
  g_autoptr (GKeyFile) key = g_task_propagate_pointer (G_TASK (result), NULL);
  if (c->epoch != self->epoch)
    {
      completion_free (c);
      return;
    }
  self->loading = FALSE;
  self->load_started = FALSE;
  g_auto (GStrv) groups = g_key_file_get_groups (key, NULL);
  for (guint i = 0; groups[i] && i < MAX_PENDING
                    && g_hash_table_size (self->pending) < MAX_PENDING;
       i++)
    {
      g_autofree gchar *set
          = g_key_file_get_string (key, groups[i], "set", NULL);
      g_autofree gchar *uri
          = g_key_file_get_string (key, groups[i], "uri", NULL);
      if (!valid_entity (set, uri))
        continue;
      g_autofree gchar *id = mutation_key (set, uri);
      if (g_hash_table_contains (self->pending, id))
        continue;
      Mutation *m = g_new0 (Mutation, 1);
      m->set = g_strdup (set);
      m->uri = g_strdup (uri);
      m->desired = g_key_file_get_boolean (key, groups[i], "desired", NULL);
      m->confirmed
          = g_key_file_get_boolean (key, groups[i], "confirmed", NULL);
      m->revision = 1;
      g_hash_table_insert (self->pending, g_strdup (id), m);
    }
  completion_free (c);
  persist (self);
  pump (self);
}
void
spotifygtk_collection_sync_set_account (SpotifyGtkCollectionSync *self,
                                        const gchar *account)
{
  if (g_strcmp0 (self->account, account) == 0)
    return;
  g_clear_handle_id (&self->retry, g_source_remove);
  self->epoch++;
  self->inflight = 0;
  self->ready = FALSE;
  g_hash_table_remove_all (self->pending);
  g_free (self->account);
  self->account = g_strdup (account);
  g_clear_pointer (&self->path, g_free);
  self->loading = FALSE;
  self->load_started = FALSE;
  if (!account)
    return;
  g_autofree gchar *hash
      = g_compute_checksum_for_string (G_CHECKSUM_SHA256, account, -1);
  g_autofree gchar *dir
      = g_build_filename (g_get_user_state_dir (), "spotify-native", NULL);
  if (g_mkdir_with_parents (dir, 0700) != 0)
    return;
  g_autofree gchar *name
      = g_strconcat ("collection-outbox-", hash, ".ini", NULL);
  self->path = g_build_filename (dir, name, NULL);
  self->loading = TRUE;
  maybe_load (self);
}
static void
maybe_load (SpotifyGtkCollectionSync *self)
{
  if (!self->loading || self->load_started || self->saves.length >= MAX_SAVES)
    return;
  for (GList *entry = self->saves.head; entry; entry = entry->next)
    if (g_strcmp0 (((Save *)entry->data)->path, self->path) == 0)
      return;
  self->load_started = TRUE;
  Completion *c = g_new0 (Completion, 1);
  c->epoch = self->epoch;
  g_weak_ref_init (&c->sync, self);
  GTask *task = g_task_new (self, NULL, load_done, c);
  g_task_set_task_data (task, g_strdup (self->path), g_free);
  g_task_run_in_thread (task, load_worker);
  g_object_unref (task);
}

void
spotifygtk_collection_sync_set_ready (SpotifyGtkCollectionSync *self,
                                      gboolean ready)
{
  self->ready = ready;
  pump (self);
}
gboolean
spotifygtk_collection_sync_set (SpotifyGtkCollectionSync *self,
                                const gchar *set, const gchar *uri,
                                gboolean desired, gboolean previous)
{
  if (!self->account || !self->path || self->loading
      || (self->saves.length >= MAX_SAVES && !queued_save (self))
      || !valid_entity (set, uri))
    return FALSE;
  g_autofree gchar *id = mutation_key (set, uri);
  Mutation *m = g_hash_table_lookup (self->pending, id);
  if (!m)
    {
      if (g_hash_table_size (self->pending) >= MAX_PENDING)
        {
          g_signal_emit (self, settled_signal, 0, set, uri, previous, FALSE);
          return FALSE;
        }
      m = g_new0 (Mutation, 1);
      m->set = g_strdup (set);
      m->uri = g_strdup (uri);
      m->confirmed = previous;
      g_hash_table_insert (self->pending, g_strdup (id), m);
    }
  m->desired = desired;
  m->revision++;
  m->attempts = 0;
  m->retry_at = 0;
  persist (self);
  pump (self);
  return TRUE;
}
void
spotifygtk_collection_sync_overlay (SpotifyGtkCollectionSync *self,
                                    const gchar *set, GHashTable *uris)
{
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init (&iter, self->pending);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      Mutation *m = value;
      if (g_strcmp0 (set, m->set))
        continue;
      if (m->desired)
        g_hash_table_add (uris, g_strdup (m->uri));
      else
        g_hash_table_remove (uris, m->uri);
    }
}
static void
dispose (GObject *object)
{
  SpotifyGtkCollectionSync *self = SPOTIFYGTK_COLLECTION_SYNC (object);
  g_clear_handle_id (&self->retry, g_source_remove);
  g_clear_pointer (&self->pending, g_hash_table_unref);
  g_clear_pointer (&self->account, g_free);
  g_clear_pointer (&self->path, g_free);
  G_OBJECT_CLASS (spotifygtk_collection_sync_parent_class)->dispose (object);
}
static void
spotifygtk_collection_sync_class_init (SpotifyGtkCollectionSyncClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = dispose;
  authentication_signal
      = g_signal_new ("authentication-required", G_TYPE_FROM_CLASS (klass),
                      G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  settled_signal
      = g_signal_new ("settled", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                      0, NULL, NULL, NULL, G_TYPE_NONE, 4, G_TYPE_STRING,
                      G_TYPE_STRING, G_TYPE_BOOLEAN, G_TYPE_BOOLEAN);
}
static void
spotifygtk_collection_sync_init (SpotifyGtkCollectionSync *self)
{
  self->pending
      = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, mutation_free);
}
SpotifyGtkCollectionSync *
spotifygtk_collection_sync_new (SpotifyCollectionSyncSend send, gpointer data)
{
  SpotifyGtkCollectionSync *self
      = g_object_new (SPOTIFYGTK_TYPE_COLLECTION_SYNC, NULL);
  self->send = send;
  self->send_data = data;
  return self;
}

void
spotifygtk_collection_sync_stop (SpotifyGtkCollectionSync *self)
{
  self->ready = FALSE;
  self->send = NULL;
  g_clear_handle_id (&self->retry, g_source_remove);
}
