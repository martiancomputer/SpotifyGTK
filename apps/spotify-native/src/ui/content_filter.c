#include "smooth_scroll.h"
#include "content_filter.h"
#include "dialog_host.h"
#include "filter_rules.h"
#include <adwaita.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <stdlib.h>
#include <string.h>

#define MAX_LIST_BYTES (64u * 1024u * 1024u)
#define MAX_RULES 2000000u
#define MAX_SUBSCRIPTIONS 64u

typedef struct
{
  gchar *url, *id, *error;
  SpotifyGtkFilterList *list;
  guint scope;
  gboolean enabled, any_artist, downrank, fetching, cache_pending;
  gint64 refreshed;
} Subscription;
struct _SpotifyGtkContentFilter
{
  GObject parent;
  GPtrArray *subscriptions;
  SpotifyGtkFilterList *personal;
  SoupSession *session;
  guint timer, interval_hours;
  guint revision;
  gboolean config_saving, personal_loading, personal_saving;
  GBytes *config_pending;
  gchar *directory;
  gchar *personal_text;
};
G_DEFINE_TYPE (SpotifyGtkContentFilter, spotifygtk_content_filter,
               G_TYPE_OBJECT)
static guint changed_signal;
static void refresh_one (SpotifyGtkContentFilter *self, Subscription *sub);
static void
subscription_free (gpointer data)
{
  Subscription *s = data;
  g_free (s->url);
  g_free (s->id);
  g_free (s->error);
  spotifygtk_filter_list_free (s->list);
  g_free (s);
}
static gchar *
cache_path (SpotifyGtkContentFilter *self, const gchar *id)
{
  return g_build_filename (self->directory, id, NULL);
}
typedef struct
{
  SpotifyGtkContentFilter *filter;
  GApplication *application;
} ConfigSave;
static void flush_config (SpotifyGtkContentFilter *self);

static void
config_saved (GObject *source, GAsyncResult *result, gpointer data)
{
  ConfigSave *save = data;
  g_autoptr (GError) error = NULL;
  if (!g_file_replace_contents_finish (G_FILE (source), result, NULL, &error))
    g_warning ("Could not save subscription configuration: %s",
               error->message);
  save->filter->config_saving = FALSE;
  flush_config (save->filter);
  if (save->application)
    {
      g_application_release (save->application);
      g_object_unref (save->application);
    }
  g_object_unref (save->filter);
  g_free (save);
}

static void
flush_config (SpotifyGtkContentFilter *self)
{
  if (self->config_saving || !self->config_pending)
    return;
  g_autoptr (GBytes) bytes = g_steal_pointer (&self->config_pending);
  g_autofree gchar *path = cache_path (self, "subscriptions.ini");
  g_autoptr (GFile) file = g_file_new_for_path (path);
  ConfigSave *save = g_new0 (ConfigSave, 1);
  save->filter = g_object_ref (self);
  GApplication *application = g_application_get_default ();
  if (application && g_application_get_is_registered (application))
    {
      save->application = g_object_ref (application);
      g_application_hold (application);
    }
  self->config_saving = TRUE;
  g_file_replace_contents_bytes_async (file, bytes, NULL, FALSE,
                                       G_FILE_CREATE_PRIVATE
                                           | G_FILE_CREATE_REPLACE_DESTINATION,
                                       NULL, config_saved, save);
}

static void
save_config (SpotifyGtkContentFilter *self)
{
  g_autoptr (GKeyFile) key = g_key_file_new ();
  g_key_file_set_integer (key, "settings", "interval-hours",
                          self->interval_hours);
  for (guint i = 0; i < self->subscriptions->len; i++)
    {
      Subscription *s = self->subscriptions->pdata[i];
      g_key_file_set_string (key, s->id, "url", s->url);
      g_key_file_set_boolean (key, s->id, "enabled", s->enabled);
      g_key_file_set_boolean (key, s->id, "any-artist", s->any_artist);
      g_key_file_set_boolean (key, s->id, "downrank", s->downrank);
      g_key_file_set_integer (key, s->id, "scope", s->scope);
    }
  gsize length;
  gchar *data = g_key_file_to_data (key, &length, NULL);
  g_clear_pointer (&self->config_pending, g_bytes_unref);
  self->config_pending = g_bytes_new_take (data, length);
  flush_config (self);
}
static gint
match_track (SpotifyGtkFilterList *list, const SpotifyNativeTrack *track,
             gboolean any)
{
  gint decision = 0;
  const gchar *uris[] = { track->uri, track->album_uri, track->artist_uri };
  for (guint i = 0; i < 3; i++)
    {
      gint found = spotifygtk_filter_list_lookup (list, uris[i]);
      if (found < 0)
        return -1;
      decision |= found;
    }
  if (any && track->artist_credits
      && g_variant_is_of_type (track->artist_credits,
                               G_VARIANT_TYPE ("a(ss)")))
    {
      GVariantIter iter;
      const gchar *name, *uri;
      g_variant_iter_init (&iter, track->artist_credits);
      while (g_variant_iter_next (&iter, "(&s&s)", &name, &uri))
        {
          gint found = spotifygtk_filter_list_lookup (list, uri);
          if (found < 0)
            return -1;
          decision |= found;
        }
    }
  return decision;
}
gboolean
spotifygtk_content_filter_blocked (SpotifyGtkContentFilter *self,
                                   const SpotifyNativeTrack *track,
                                   SpotifyGtkFilterScope scope,
                                   const gchar **reason, gboolean *downrank)
{
  if (reason)
    *reason = NULL;
  if (downrank)
    *downrank = FALSE;
  if (!track)
    return FALSE;
  gint personal = match_track (self->personal, track, TRUE);
  if (personal < 0)
    return FALSE;
  if (personal > 0)
    {
      if (reason)
        *reason = "Personal rules";
      return TRUE;
    }
  gboolean blocked = personal > 0, lower = TRUE;
  const gchar *responsible = blocked ? "Personal rules" : NULL;
  if (blocked)
    lower = FALSE;
  for (guint i = 0; i < self->subscriptions->len; i++)
    {
      Subscription *s = self->subscriptions->pdata[i];
      if (!s->enabled || !(s->scope & scope))
        continue;
      gint found = match_track (s->list, track, s->any_artist);
      if (found < 0)
        return FALSE;
      if (found > 0)
        {
          if (!blocked || !s->downrank)
            responsible = spotifygtk_filter_list_title (s->list);
          blocked = TRUE;
          lower &= s->downrank;
        }
    }
  if (reason)
    *reason = responsible;
  if (downrank)
    *downrank = lower;
  return blocked;
}
GPtrArray *
spotifygtk_content_filter_tracks (SpotifyGtkContentFilter *self,
                                  GPtrArray *tracks,
                                  SpotifyGtkFilterScope scope, gboolean reveal,
                                  guint *hidden)
{
  GPtrArray *out = g_ptr_array_new ();
  g_autoptr (GPtrArray) lower = g_ptr_array_new ();
  guint count = 0;
  for (guint i = 0; tracks && i < tracks->len; i++)
    {
      gboolean downrank = FALSE;
      gboolean block = spotifygtk_content_filter_blocked (
          self, tracks->pdata[i], scope, NULL, &downrank);
      if (block && !reveal)
        {
          if (downrank)
            g_ptr_array_add (lower, tracks->pdata[i]);
          else
            count++;
        }
      else
        g_ptr_array_add (out, tracks->pdata[i]);
    }
  for (guint i = 0; i < lower->len; i++)
    g_ptr_array_add (out, lower->pdata[i]);
  if (hidden)
    *hidden = count;
  return out;
}

typedef struct
{
  SpotifyGtkContentFilter *self;
  Subscription *sub;
  SoupMessage *message;
  GInputStream *stream;
  GByteArray *bytes;
  gboolean cache;
  gint64 cache_timestamp;
  guint rule_budget;
  GCancellable *cancel;
  guint deadline;
} Download;
static void
download_free (Download *d)
{
  g_clear_handle_id (&d->deadline, g_source_remove);
  g_clear_object (&d->cancel);
  g_clear_object (&d->message);
  g_clear_object (&d->stream);
  g_clear_pointer (&d->bytes, g_byte_array_unref);
  g_object_unref (d->self);
  g_free (d);
}
static void refresh_due (SpotifyGtkContentFilter *self);
static void
parsed (GObject *source, GAsyncResult *result, gpointer data)
{
  Download *d = data;
  g_autoptr (GError) error = NULL;
  SpotifyGtkFilterList *list
      = g_task_propagate_pointer (G_TASK (result), &error);
  g_free (d->sub->error);
  d->sub->error = NULL;
  if (list)
    {
      guint64 total = list->rules->len;
      for (guint i = 0; i < d->self->subscriptions->len; i++)
        {
          Subscription *sub = d->self->subscriptions->pdata[i];
          if (sub != d->sub && sub->list)
            total += sub->list->rules->len;
        }
      if (total <= 4000000)
        {
          spotifygtk_filter_list_free (d->sub->list);
          if (!d->sub->enabled)
            {
              spotifygtk_filter_list_free (list);
              list = NULL;
            }
          d->sub->list = list;
          if (d->cache)
            d->sub->refreshed = d->cache_timestamp;
          d->self->revision++;
        }
      else
        {
          spotifygtk_filter_list_free (list);
          d->sub->error = g_strdup ("Total rule budget exceeded");
        }
    }
  else
    d->sub->error = g_strdup (error ? error->message : "Invalid filter list");
  d->sub->fetching = FALSE;
  g_signal_emit (d->self, changed_signal, 0);
  refresh_due (d->self);
  download_free (d);
  (void)source;
}
static void
parse_worker (GTask *task, gpointer source, gpointer task_data,
              GCancellable *cancel)
{
  Download *d = task_data;
  g_autoptr (GError) error = NULL;
  if (d->cache)
    {
      g_autofree gchar *path = cache_path (d->self, d->sub->id);
      g_autoptr (GFile) file = g_file_new_for_path (path);
      g_autoptr (GFileInputStream) stream = g_file_read (file, cancel, &error);
      if (stream)
        {
          g_autoptr (GFileInfo) info = g_file_input_stream_query_info (
              stream, G_FILE_ATTRIBUTE_TIME_MODIFIED, cancel, NULL);
          if (info)
            d->cache_timestamp = g_file_info_get_attribute_uint64 (
                info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
          d->bytes = g_byte_array_new ();
          guint8 block[16384];
          gssize n;
          while ((n = g_input_stream_read (G_INPUT_STREAM (stream), block,
                                           sizeof block, cancel, &error))
                 > 0)
            {
              if (d->bytes->len + (gsize)n > MAX_LIST_BYTES)
                {
                  g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                                       "Cached list too large");
                  break;
                }
              g_byte_array_append (d->bytes, block, n);
            }
        }
    }
  if (error || !d->bytes)
    {
      if (!error)
        g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                             "Empty list");
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  SpotifyGtkFilterList *list = spotifygtk_filter_list_parse (
      (gchar *)d->bytes->data, d->bytes->len, &error);
  if (list && list->rules->len > d->rule_budget)
    {
      spotifygtk_filter_list_free (list);
      list = NULL;
      g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                           "Total rule budget exceeded");
    }
  if (list && !d->cache)
    {
      g_autofree gchar *path = cache_path (d->self, d->sub->id);
      if (!g_file_set_contents_full (
              path, (gchar *)d->bytes->data, d->bytes->len,
              G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE,
              0600, &error))
        {
          spotifygtk_filter_list_free (list);
          list = NULL;
        }
    }
  if (list)
    g_task_return_pointer (task, list,
                           (GDestroyNotify)spotifygtk_filter_list_free);
  else
    g_task_return_error (task, g_steal_pointer (&error));
  (void)source;
}
static void
parse_download (Download *d)
{
  guint used = 0;
  for (guint i = 0; i < d->self->subscriptions->len; i++)
    {
      Subscription *other = d->self->subscriptions->pdata[i];
      if (other != d->sub && other->list)
        used += other->list->rules->len;
    }
  d->rule_budget = 4000000u - MIN (used, 4000000u);
  GTask *task = g_task_new (d->self, NULL, parsed, d);
  g_task_set_task_data (task, d, NULL);
  g_task_run_in_thread (task, parse_worker);
  g_object_unref (task);
}
static void
failed_download (Download *d, const gchar *message)
{
  g_free (d->sub->error);
  d->sub->error = g_strdup (message);
  d->sub->fetching = FALSE;
  g_signal_emit (d->self, changed_signal, 0);
  refresh_due (d->self);
  download_free (d);
}
static void
received_piece (GObject *source, GAsyncResult *result, gpointer data)
{
  Download *d = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GBytes) bytes = g_input_stream_read_bytes_finish (
      G_INPUT_STREAM (source), result, &error);
  if (error)
    {
      failed_download (d, error->message);
      return;
    }
  gsize size = g_bytes_get_size (bytes);
  if (size > MAX_LIST_BYTES - d->bytes->len)
    {
      failed_download (d, "List exceeds 64 MiB decoded limit");
      return;
    }
  if (!size)
    {
      g_clear_handle_id (&d->deadline, g_source_remove);
      g_clear_object (&d->stream);
      parse_download (d);
      return;
    }
  g_byte_array_append (d->bytes, g_bytes_get_data (bytes, NULL), size);
  g_input_stream_read_bytes_async (d->stream, 16384, G_PRIORITY_DEFAULT,
                                   d->cancel, received_piece, d);
}
static void
received_headers (GObject *source, GAsyncResult *result, gpointer data)
{
  Download *d = data;
  g_autoptr (GError) error = NULL;
  d->stream = soup_session_send_finish (SOUP_SESSION (source), result, &error);
  if (error)
    {
      failed_download (d, error->message);
      return;
    }
  if (soup_message_get_status (d->message) != 200)
    {
      failed_download (d, "Subscription returned a non-200 response");
      return;
    }
  d->bytes = g_byte_array_new ();
  g_input_stream_read_bytes_async (d->stream, 16384, G_PRIORITY_DEFAULT,
                                   d->cancel, received_piece, d);
}
static gboolean
subscription_deadline (gpointer data)
{
  Download *d = data;
  d->deadline = 0;
  g_cancellable_cancel (d->cancel);
  return G_SOURCE_REMOVE;
}

static void
refresh_one (SpotifyGtkContentFilter *self, Subscription *sub)
{
  if (sub->fetching)
    return;
  sub->fetching = TRUE;
  sub->refreshed = g_get_real_time () / G_USEC_PER_SEC;
  Download *d = g_new0 (Download, 1);
  d->self = g_object_ref (self);
  d->sub = sub;
  d->cancel = g_cancellable_new ();
  d->deadline = g_timeout_add_seconds (30, subscription_deadline, d);
  d->message = soup_message_new ("GET", sub->url);
  soup_message_add_flags (d->message, SOUP_MESSAGE_NO_REDIRECT);
  soup_session_send_async (self->session, d->message, G_PRIORITY_DEFAULT,
                           d->cancel, received_headers, d);
}
static void
refresh_due (SpotifyGtkContentFilter *self)
{
  gint64 now = g_get_real_time () / G_USEC_PER_SEC;
  for (guint i = 0; i < self->subscriptions->len; i++)
    if (((Subscription *)self->subscriptions->pdata[i])->fetching)
      return;
  /* Cached indexes share the same single-worker admission path as updates.
   * Starting every enabled cache at once could exceed the shared rule budget
   * transiently before publication, even though each individual list is
   * bounded. */
  for (guint i = 0; i < self->subscriptions->len; i++)
    {
      Subscription *s = self->subscriptions->pdata[i];
      if (!s->enabled || !s->cache_pending)
        continue;
      s->cache_pending = FALSE;
      s->fetching = TRUE;
      Download *d = g_new0 (Download, 1);
      d->self = g_object_ref (self);
      d->sub = s;
      d->cache = TRUE;
      parse_download (d);
      return;
    }
  for (guint i = 0; i < self->subscriptions->len; i++)
    {
      Subscription *s = self->subscriptions->pdata[i];
      if (s->enabled
          && now - s->refreshed >= (gint64)self->interval_hours * 3600)
        {
          refresh_one (self, s);
          return;
        }
    }
}
static gboolean
update_timer (gpointer data)
{
  refresh_due (data);
  return G_SOURCE_CONTINUE;
}
void
spotifygtk_content_filter_refresh (SpotifyGtkContentFilter *self)
{
  for (guint i = 0; i < self->subscriptions->len; i++)
    ((Subscription *)self->subscriptions->pdata[i])->refreshed = 0;
  refresh_due (self);
}
gboolean
spotifygtk_content_filter_add (SpotifyGtkContentFilter *self, const gchar *url,
                               GError **error)
{
  g_autoptr (GUri) uri
      = url ? g_uri_parse (url, G_URI_FLAGS_NONE, NULL) : NULL;
  if (!uri || g_strcmp0 (g_uri_get_scheme (uri), "https")
      || !g_uri_get_host (uri) || g_uri_get_userinfo (uri)
      || g_uri_get_fragment (uri) || strlen (url) > 2048)
    {
      g_set_error_literal (
          error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
          "Use an HTTPS subscription URL without credentials or fragment");
      return FALSE;
    }
  g_autofree gchar *id
      = g_compute_checksum_for_string (G_CHECKSUM_SHA256, url, -1);
  for (guint i = 0; i < self->subscriptions->len; i++)
    if (g_str_equal (((Subscription *)self->subscriptions->pdata[i])->id, id))
      return TRUE;
  if (self->subscriptions->len >= MAX_SUBSCRIPTIONS)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                           "Subscription limit reached");
      return FALSE;
    }
  Subscription *s = g_new0 (Subscription, 1);
  s->url = g_strdup (url);
  s->id = g_strdup (id);
  s->scope = 15;
  s->enabled = TRUE;
  s->any_artist = TRUE;
  g_ptr_array_add (self->subscriptions, s);
  save_config (self);
  refresh_due (self);
  return TRUE;
}

static void
dispose_filter (GObject *object)
{
  SpotifyGtkContentFilter *self = SPOTIFYGTK_CONTENT_FILTER (object);
  g_clear_handle_id (&self->timer, g_source_remove);
  g_clear_pointer (&self->config_pending, g_bytes_unref);
  g_clear_object (&self->session);
  g_clear_pointer (&self->subscriptions, g_ptr_array_unref);
  g_clear_pointer (&self->personal, spotifygtk_filter_list_free);
  g_clear_pointer (&self->personal_text, g_free);
  g_clear_pointer (&self->directory, g_free);
  G_OBJECT_CLASS (spotifygtk_content_filter_parent_class)->dispose (object);
}
static void
spotifygtk_content_filter_class_init (SpotifyGtkContentFilterClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = dispose_filter;
  changed_signal
      = g_signal_new ("changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                      0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}
static void import_rules_worker (GTask *task, gpointer source, gpointer data,
                                 GCancellable *cancel);

static void
personal_loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  SpotifyGtkContentFilter *self = data;
  g_autofree gchar *contents
      = g_task_propagate_pointer (G_TASK (result), NULL);
  if (contents)
    {
      SpotifyGtkFilterList *list
          = spotifygtk_filter_list_parse (contents, strlen (contents), NULL);
      if (list)
        {
          spotifygtk_filter_list_free (self->personal);
          self->personal = list;
          g_free (self->personal_text);
          self->personal_text = g_steal_pointer (&contents);
          self->revision++;
        }
    }
  self->personal_loading = FALSE;
  g_signal_emit (self, changed_signal, 0);
  g_object_unref (self);
  (void)source;
}
static void
spotifygtk_content_filter_init (SpotifyGtkContentFilter *self)
{
  self->subscriptions = g_ptr_array_new_with_free_func (subscription_free);
  self->interval_hours = 24;
  self->directory = g_build_filename (g_get_user_config_dir (),
                                      "spotify-native", "filters", NULL);
  g_mkdir_with_parents (self->directory, 0700);
  self->session = soup_session_new_with_options (
      "timeout", 30, "max-conns", 2, "max-conns-per-host", 1, NULL);
  self->personal_text
      = g_strdup ("! SpotifyGTK Filter List 1\n! Title: Personal rules\n");
  self->personal = spotifygtk_filter_list_parse (
      self->personal_text, strlen (self->personal_text), NULL);
  g_autofree gchar *path = cache_path (self, "subscriptions.ini");
  g_autoptr (GKeyFile) key = g_key_file_new ();
  if (g_key_file_load_from_file (key, path, G_KEY_FILE_NONE, NULL))
    {
      self->interval_hours = CLAMP (
          g_key_file_get_integer (key, "settings", "interval-hours", NULL), 1,
          168);
      g_auto (GStrv) groups = g_key_file_get_groups (key, NULL);
      for (guint i = 0;
           groups[i] && self->subscriptions->len < MAX_SUBSCRIPTIONS; i++)
        {
          if (strlen (groups[i]) != 64)
            continue;
          g_autofree gchar *url
              = g_key_file_get_string (key, groups[i], "url", NULL);
          g_autoptr (GUri) uri
              = url ? g_uri_parse (url, G_URI_FLAGS_NONE, NULL) : NULL;
          if (!uri || g_strcmp0 (g_uri_get_scheme (uri), "https")
              || !g_uri_get_host (uri) || g_uri_get_userinfo (uri)
              || g_uri_get_fragment (uri) || strlen (url) > 2048)
            continue;
          Subscription *s = g_new0 (Subscription, 1);
          s->url = g_strdup (url);
          s->id = g_compute_checksum_for_string (G_CHECKSUM_SHA256, url, -1);
          s->enabled
              = g_key_file_get_boolean (key, groups[i], "enabled", NULL);
          s->any_artist
              = g_key_file_get_boolean (key, groups[i], "any-artist", NULL);
          s->downrank
              = g_key_file_get_boolean (key, groups[i], "downrank", NULL);
          s->scope
              = g_key_file_get_integer (key, groups[i], "scope", NULL) & 15;
          g_ptr_array_add (self->subscriptions, s);
          s->cache_pending = s->enabled;
        }
    }
  refresh_due (self);
  g_autofree gchar *personal_path = cache_path (self, "personal.txt");
  g_autoptr (GFile) personal = g_file_new_for_path (personal_path);
  self->personal_loading = TRUE;
  GTask *personal_task
      = g_task_new (self, NULL, personal_loaded, g_object_ref (self));
  g_task_set_task_data (personal_task, g_object_ref (personal),
                        g_object_unref);
  g_task_run_in_thread (personal_task, import_rules_worker);
  g_object_unref (personal_task);
  self->timer = g_timeout_add_seconds (3600, update_timer, self);
}
SpotifyGtkContentFilter *
spotifygtk_content_filter_get_default (void)
{
  static SpotifyGtkContentFilter *self;
  if (!self)
    self = g_object_new (SPOTIFYGTK_TYPE_CONTENT_FILTER, NULL);
  return self;
}

typedef struct
{
  SpotifyGtkContentFilter *filter;
  AdwDialog *dialog;
  GtkBox *lists;
  GtkEntry *url;
  GtkTextView *rules;
  GtkLabel *status;
  GtkWidget *save_button;
  gboolean editor_initialized;
} Manager;
static void
manager_free (gpointer data)
{
  Manager *m = data;
  g_object_unref (m->filter);
  g_free (m);
}
static void rebuild_manager (AdwDialog *dialog);
static void
subscription_option (GObject *control, GParamSpec *pspec, gpointer data)
{
  Manager *m = data;
  Subscription *s = g_object_get_data (control, "subscription");
  const gchar *option = g_object_get_data (control, "option");
  if (g_str_equal (option, "enabled"))
    s->enabled = gtk_switch_get_active (GTK_SWITCH (control));
  else if (g_str_equal (option, "downrank"))
    s->downrank = gtk_switch_get_active (GTK_SWITCH (control));
  else if (g_str_equal (option, "any-artist"))
    s->any_artist = gtk_switch_get_active (GTK_SWITCH (control));
  else
    {
      guint bit = GPOINTER_TO_UINT (g_object_get_data (control, "scope"));
      if (gtk_check_button_get_active (GTK_CHECK_BUTTON (control)))
        s->scope |= bit;
      else
        s->scope &= ~bit;
    }
  m->filter->revision++;
  if (g_str_equal (option, "enabled") && !s->enabled && !s->fetching)
    {
      spotifygtk_filter_list_free (s->list);
      s->list = NULL;
    }
  if (g_str_equal (option, "enabled") && s->enabled && !s->list
      && !s->fetching)
    {
      s->cache_pending = TRUE;
    }
  save_config (m->filter);
  g_signal_emit (m->filter, changed_signal, 0);
  refresh_due (m->filter);
  (void)pspec;
}
static GtkWidget *
option_switch (Manager *m, Subscription *s, const gchar *label,
               const gchar *option, gboolean active)
{
  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  GtkWidget *text = gtk_label_new (label);
  gtk_label_set_xalign (GTK_LABEL (text), 0);
  gtk_widget_set_hexpand (text, TRUE);
  gtk_box_append (GTK_BOX (row), text);
  GtkWidget *toggle = gtk_switch_new ();
  gtk_switch_set_active (GTK_SWITCH (toggle), active);
  gtk_box_append (GTK_BOX (row), toggle);
  g_object_set_data (G_OBJECT (toggle), "subscription", s);
  g_object_set_data (G_OBJECT (toggle), "option", (gpointer)option);
  g_signal_connect (toggle, "notify::active", G_CALLBACK (subscription_option),
                    m);
  return row;
}
static void
remove_subscription (GtkButton *button, gpointer data)
{
  Manager *m = data;
  Subscription *s = g_object_get_data (G_OBJECT (button), "subscription");
  if (s->fetching)
    return;
  g_ptr_array_remove (m->filter->subscriptions, s);
  m->filter->revision++;
  save_config (m->filter);
  g_signal_emit (m->filter, changed_signal, 0);
}
static void
rebuild_manager (AdwDialog *dialog)
{
  Manager *m = g_object_get_data (G_OBJECT (dialog), "manager");
  gtk_widget_set_sensitive (GTK_WIDGET (m->rules),
                            !m->filter->personal_loading);
  gtk_widget_set_sensitive (m->save_button,
                            !m->filter->personal_loading
                                && !m->filter->personal_saving);
  if (!m->filter->personal_loading && !m->editor_initialized)
    {
      gtk_text_buffer_set_text (gtk_text_view_get_buffer (m->rules),
                                m->filter->personal_text, -1);
      m->editor_initialized = TRUE;
    }
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (GTK_WIDGET (m->lists))))
    gtk_box_remove (m->lists, child);
  for (guint i = 0; i < m->filter->subscriptions->len; i++)
    {
      Subscription *s = m->filter->subscriptions->pdata[i];
      GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
      gtk_widget_add_css_class (box, "card");
      gtk_widget_set_margin_top (box, 4);
      gtk_widget_set_margin_bottom (box, 4);
      gtk_box_append (m->lists, box);
      GtkWidget *heading = gtk_label_new (s->list ? s->list->title : s->url);
      gtk_label_set_wrap (GTK_LABEL (heading), TRUE);
      gtk_label_set_xalign (GTK_LABEL (heading), 0);
      gtk_widget_add_css_class (heading, "heading");
      gtk_box_append (GTK_BOX (box), heading);
      g_autofree gchar *status = g_strdup_printf (
          "%u rules · %s%s%s", spotifygtk_filter_list_rule_count (s->list),
          s->fetching ? "Updating…" : s->url, s->error ? "\n" : "",
          s->error ? s->error : "");
      GtkWidget *details = gtk_label_new (status);
      gtk_label_set_wrap (GTK_LABEL (details), TRUE);
      gtk_label_set_xalign (GTK_LABEL (details), 0);
      gtk_box_append (GTK_BOX (box), details);
      if (s->list)
        {
          const gchar *fields[] = { s->list->maintainer, s->list->description,
                                    s->list->evidence, s->list->updated };
          for (guint j = 0; j < G_N_ELEMENTS (fields); j++)
            if (fields[j])
              {
                GtkWidget *label = gtk_label_new (fields[j]);
                gtk_label_set_wrap (GTK_LABEL (label), TRUE);
                gtk_label_set_xalign (GTK_LABEL (label), 0);
                gtk_box_append (GTK_BOX (box), label);
              }
        }
      gtk_box_append (GTK_BOX (box),
                      option_switch (m, s, "Enabled", "enabled", s->enabled));
      gtk_box_append (GTK_BOX (box),
                      option_switch (m, s, "Downrank matching results",
                                     "downrank", s->downrank));
      gtk_box_append (GTK_BOX (box),
                      option_switch (m, s, "Match any credited artist",
                                     "any-artist", s->any_artist));
      GtkWidget *scopes = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
      const gchar *names[]
          = { "Search", "Discovery", "Recommendations", "Auto queue" };
      for (guint j = 0; j < 4; j++)
        {
          GtkWidget *check = gtk_check_button_new_with_label (names[j]);
          gtk_check_button_set_active (GTK_CHECK_BUTTON (check),
                                       !!(s->scope & (1u << j)));
          g_object_set_data (G_OBJECT (check), "subscription", s);
          g_object_set_data (G_OBJECT (check), "option", "scope");
          g_object_set_data (G_OBJECT (check), "scope",
                             GUINT_TO_POINTER (1u << j));
          g_signal_connect (check, "notify::active",
                            G_CALLBACK (subscription_option), m);
          gtk_box_append (GTK_BOX (scopes), check);
        }
      gtk_box_append (GTK_BOX (box), scopes);
      GtkWidget *remove = gtk_button_new_with_label ("Remove subscription");
      gtk_widget_add_css_class (remove, "destructive-hover");
      gtk_widget_set_halign (remove, GTK_ALIGN_END);
      gtk_widget_set_sensitive (remove, !s->fetching);
      g_object_set_data (G_OBJECT (remove), "subscription", s);
      g_signal_connect (remove, "clicked", G_CALLBACK (remove_subscription),
                        m);
      gtk_box_append (GTK_BOX (box), remove);
    }
}
static void
add_subscription (GtkButton *button, gpointer data)
{
  Manager *m = data;
  g_autoptr (GError) error = NULL;
  if (!spotifygtk_content_filter_add (
          m->filter, gtk_editable_get_text (GTK_EDITABLE (m->url)), &error))
    gtk_label_set_text (m->status, error->message);
  else
    {
      gtk_editable_set_text (GTK_EDITABLE (m->url), "");
      gtk_label_set_text (m->status, "Subscription added");
      rebuild_manager (m->dialog);
    }
  (void)button;
}
static void
refresh_subscriptions (GtkButton *button, gpointer data)
{
  spotifygtk_content_filter_refresh (((Manager *)data)->filter);
  (void)button;
}
static void
interval_changed (GtkSpinButton *spin, gpointer data)
{
  Manager *m = data;
  m->filter->interval_hours = gtk_spin_button_get_value_as_int (spin);
  save_config (m->filter);
}
static void
personal_saved (GObject *source, GAsyncResult *result, gpointer data)
{
  AdwDialog *dialog = data;
  Manager *m = g_object_get_data (G_OBJECT (dialog), "manager");
  g_autoptr (GError) error = NULL;
  if (!g_file_replace_contents_finish (G_FILE (source), result, NULL, &error))
    gtk_label_set_text (m->status, error->message);
  else
    gtk_label_set_text (m->status, "Personal rules saved");
  m->filter->personal_saving = FALSE;
  g_signal_emit (m->filter, changed_signal, 0);
  g_object_unref (dialog);
}
static void
save_personal (GtkButton *button, gpointer data)
{
  Manager *m = data;
  if (m->filter->personal_loading || m->filter->personal_saving)
    return;
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (m->rules);
  GtkTextIter a, b;
  gtk_text_buffer_get_bounds (buffer, &a, &b);
  g_autofree gchar *text = gtk_text_buffer_get_text (buffer, &a, &b, FALSE);
  g_autoptr (GError) error = NULL;
  if (strlen (text) > 2 * 1024 * 1024)
    {
      gtk_label_set_text (m->status, "Personal rules are limited to 2 MiB");
      return;
    }
  SpotifyGtkFilterList *list
      = spotifygtk_filter_list_parse (text, strlen (text), &error);
  if (!list)
    {
      gtk_label_set_text (m->status, error->message);
      return;
    }
  spotifygtk_filter_list_free (m->filter->personal);
  m->filter->personal = list;
  m->filter->revision++;
  g_free (m->filter->personal_text);
  m->filter->personal_text = g_steal_pointer (&text);
  g_autofree gchar *path = cache_path (m->filter, "personal.txt");
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GBytes) bytes = g_bytes_new (m->filter->personal_text,
                                          strlen (m->filter->personal_text));
  m->filter->personal_saving = TRUE;
  gtk_widget_set_sensitive (m->save_button, FALSE);
  g_file_replace_contents_bytes_async (
      file, bytes, NULL, FALSE,
      G_FILE_CREATE_PRIVATE | G_FILE_CREATE_REPLACE_DESTINATION, NULL,
      personal_saved, g_object_ref (m->dialog));
  g_signal_emit (m->filter, changed_signal, 0);
  (void)button;
}
static void
import_rules_worker (GTask *task, gpointer source, gpointer data,
                     GCancellable *cancel)
{
  GFile *file = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GFileInputStream) stream = g_file_read (file, cancel, &error);
  if (!stream)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  gsize capacity = 2 * 1024 * 1024 + 1, size = 0;
  gchar *bytes = g_malloc (capacity + 1);
  if (!g_input_stream_read_all (G_INPUT_STREAM (stream), bytes, capacity,
                                &size, cancel, &error))
    {
      g_free (bytes);
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  if (size >= capacity)
    {
      g_free (bytes);
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                               "Personal rules exceed 2 MiB");
      return;
    }
  g_autoptr (SpotifyGtkFilterList) parsed
      = spotifygtk_filter_list_parse (bytes, size, &error);
  if (!parsed)
    {
      g_free (bytes);
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  bytes[size] = 0;
  g_task_return_pointer (task, bytes, g_free);
  (void)source;
}
static void
import_rules_loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  AdwDialog *dialog = data;
  Manager *m = g_object_get_data (G_OBJECT (dialog), "manager");
  g_autoptr (GError) error = NULL;
  g_autofree gchar *text = g_task_propagate_pointer (G_TASK (result), &error);
  if (text)
    {
      gtk_text_buffer_set_text (gtk_text_view_get_buffer (m->rules), text, -1);
      gtk_label_set_text (
          m->status, "Rules imported. Save personal rules to apply them.");
    }
  else
    gtk_label_set_text (m->status, error->message);
  g_object_unref (dialog);
  (void)source;
}
static void
personal_import_selected (GObject *source, GAsyncResult *result, gpointer data)
{
  AdwDialog *dialog = data;
  g_autoptr (GFile) file
      = gtk_file_dialog_open_finish (GTK_FILE_DIALOG (source), result, NULL);
  if (!file)
    {
      g_object_unref (dialog);
      return;
    }
  GTask *task = g_task_new (NULL, NULL, import_rules_loaded, dialog);
  g_task_set_task_data (task, g_steal_pointer (&file), g_object_unref);
  g_task_run_in_thread (task, import_rules_worker);
  g_object_unref (task);
}
static void
personal_exported (GObject *source, GAsyncResult *result, gpointer data)
{
  AdwDialog *dialog = data;
  Manager *m = g_object_get_data (G_OBJECT (dialog), "manager");
  g_autoptr (GError) error = NULL;
  if (!g_file_replace_contents_finish (G_FILE (source), result, NULL, &error))
    gtk_label_set_text (m->status, error->message);
  else
    gtk_label_set_text (m->status, "Personal rules exported");
  g_object_unref (dialog);
}
static void
personal_export_selected (GObject *source, GAsyncResult *result, gpointer data)
{
  AdwDialog *dialog = data;
  Manager *m = g_object_get_data (G_OBJECT (dialog), "manager");
  g_autoptr (GFile) file
      = gtk_file_dialog_save_finish (GTK_FILE_DIALOG (source), result, NULL);
  if (!file)
    {
      g_object_unref (dialog);
      return;
    }
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (m->rules);
  GtkTextIter start, end;
  gtk_text_buffer_get_bounds (buffer, &start, &end);
  g_autofree gchar *text
      = gtk_text_buffer_get_text (buffer, &start, &end, FALSE);
  g_autoptr (GBytes) bytes = g_bytes_new (text, strlen (text));
  g_file_replace_contents_bytes_async (file, bytes, NULL, FALSE,
                                       G_FILE_CREATE_PRIVATE
                                           | G_FILE_CREATE_REPLACE_DESTINATION,
                                       NULL, personal_exported, dialog);
}
static void
transfer_personal_rules (GtkButton *button, gpointer data)
{
  Manager *m = data;
  if (m->filter->personal_loading)
    {
      gtk_label_set_text (m->status, "Loading personal rules…");
      return;
    }
  g_autoptr (GtkFileDialog) chooser = gtk_file_dialog_new ();
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (m->dialog));
  if (GPOINTER_TO_INT (g_object_get_data (G_OBJECT (button), "export")))
    {
      gtk_file_dialog_set_initial_name (chooser,
                                        "spotifygtk-personal-rules.txt");
      gtk_file_dialog_save (chooser, GTK_WINDOW (root), NULL,
                            personal_export_selected,
                            g_object_ref (m->dialog));
    }
  else
    gtk_file_dialog_open (chooser, GTK_WINDOW (root), NULL,
                          personal_import_selected, g_object_ref (m->dialog));
}

static void
status_visibility_changed (GtkLabel *label, GParamSpec *pspec, gpointer data)
{
  gtk_widget_set_visible (GTK_WIDGET (label), *gtk_label_get_text (label) != '\0');
  (void)pspec;
  (void)data;
}

void
spotifygtk_content_filter_manage (SpotifyGtkContentFilter *self,
                                  gpointer parent_window)
{
  AdwDialog *dialog = adw_dialog_new ();
  spotifygtk_dialog_prepare (dialog);
  adw_dialog_set_title (dialog, "Content filters");
  adw_dialog_set_content_width (dialog, 660);
  adw_dialog_set_content_height (dialog, -1);
  GtkWidget *outer = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_box_append (GTK_BOX (outer), adw_header_bar_new ());
  GtkWidget *scroll = spotifygtk_smooth_scroll_new (GTK_ORIENTATION_VERTICAL);
  gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (scroll), 600);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_overlay_scrolling (GTK_SCROLLED_WINDOW (scroll),
                                             FALSE);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_start (box, 16);
  gtk_widget_set_margin_end (box, 16);
  gtk_widget_set_margin_bottom (box, 16);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), box);
  gtk_box_append (GTK_BOX (outer), scroll);
  Manager *m = g_new0 (Manager, 1);
  m->filter = g_object_ref (self);
  m->dialog = dialog;
  g_object_set_data_full (G_OBJECT (dialog), "manager", m, manager_free);
  GtkWidget *url = gtk_entry_new ();
  m->url = GTK_ENTRY (url);
  gtk_entry_set_placeholder_text (m->url, "HTTPS filter subscription URL");
  gtk_box_append (GTK_BOX (box), url);
  GtkWidget *subscription_actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign (subscription_actions, GTK_ALIGN_END);
  GtkWidget *add = gtk_button_new_with_label ("Add subscription");
  g_signal_connect (add, "clicked", G_CALLBACK (add_subscription), m);
  gtk_box_append (GTK_BOX (subscription_actions), add);
  GtkWidget *refresh = gtk_button_new_with_label ("Refresh subscriptions");
  g_signal_connect (refresh, "clicked", G_CALLBACK (refresh_subscriptions), m);
  gtk_box_append (GTK_BOX (subscription_actions), refresh);
  gtk_box_append (GTK_BOX (box), subscription_actions);
  GtkWidget *interval_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  GtkWidget *interval = gtk_spin_button_new_with_range (1, 168, 1);
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (interval), self->interval_hours);
  GtkWidget *label = gtk_label_new ("Update interval in hours");
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_widget_set_hexpand (label, TRUE);
  gtk_box_append (GTK_BOX (interval_row), label);
  gtk_box_append (GTK_BOX (interval_row), interval);
  gtk_box_append (GTK_BOX (box), interval_row);
  g_signal_connect (interval, "value-changed", G_CALLBACK (interval_changed),
                    m);
  m->lists = GTK_BOX (gtk_box_new (GTK_ORIENTATION_VERTICAL, 12));
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (m->lists));
  label = gtk_label_new (
      "Personal rules · @@ exceptions override matching blocks");
  gtk_label_set_wrap (GTK_LABEL (label), TRUE);
  gtk_box_append (GTK_BOX (box), label);
  m->rules = GTK_TEXT_VIEW (gtk_text_view_new ());
  gtk_text_view_set_monospace (m->rules, TRUE);
  gtk_text_view_set_wrap_mode (m->rules, GTK_WRAP_WORD_CHAR);
  gtk_text_buffer_set_text (gtk_text_view_get_buffer (m->rules),
                            self->personal_text, -1);
  gtk_widget_set_size_request (GTK_WIDGET (m->rules), -1, 180);
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (m->rules));
  GtkWidget *save = gtk_button_new_with_label ("Save personal rules");
  m->save_button = save;
  g_signal_connect (save, "clicked", G_CALLBACK (save_personal), m);
  GtkWidget *transfer = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign (transfer, GTK_ALIGN_END);
  GtkWidget *import = gtk_button_new_with_label ("Import rules");
  GtkWidget *export = gtk_button_new_with_label ("Export rules");
  g_object_set_data (G_OBJECT (export), "export", GINT_TO_POINTER (1));
  g_signal_connect (import, "clicked", G_CALLBACK (transfer_personal_rules),
                    m);
  g_signal_connect (export, "clicked", G_CALLBACK (transfer_personal_rules),
                    m);
  gtk_box_append (GTK_BOX (transfer), import);
  gtk_box_append (GTK_BOX (transfer), export);
  gtk_box_append (GTK_BOX (transfer), save);
  gtk_box_append (GTK_BOX (box), transfer);
  m->status = GTK_LABEL (gtk_label_new (""));
  gtk_label_set_wrap (m->status, TRUE);
  gtk_widget_set_visible (GTK_WIDGET (m->status), FALSE);
  g_signal_connect (m->status, "notify::label",
                    G_CALLBACK (status_visibility_changed), NULL);
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (m->status));
  adw_dialog_set_child (dialog, outer);
  rebuild_manager (dialog);
  g_signal_connect_object (self, "changed", G_CALLBACK (rebuild_manager),
                           dialog, G_CONNECT_SWAPPED);
  adw_dialog_present (dialog, GTK_WIDGET (parent_window));
}

guint
spotifygtk_content_filter_revision (SpotifyGtkContentFilter *self)
{
  return self->revision;
}

gboolean
spotifygtk_content_filter_active (SpotifyGtkContentFilter *self,
                                  SpotifyGtkFilterScope scope)
{
  if (self->personal && self->personal->rules->len)
    return TRUE;
  for (guint i = 0; i < self->subscriptions->len; i++)
    {
      Subscription *subscription = self->subscriptions->pdata[i];
      if (subscription->enabled && (subscription->scope & scope)
          && subscription->list && subscription->list->rules->len)
        return TRUE;
    }
  return FALSE;
}
