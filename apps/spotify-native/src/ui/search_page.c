/*
 * search_page.c — Catalog search page implementation.
 *
 * Typing debounces for SEARCH_DEBOUNCE_MS before hitting the network, so a
 * fast typist produces one query rather than one per keystroke. Each
 * dispatched query carries a serial and its own GCancellable: the serial
 * drops results that a newer query has superseded, and the cancellable
 * stops the older request rather than merely ignoring its answer.
 */

#include "search_page.h"
#include "notice.h"
#include "../log_file.h"
#include "album_grid.h"
#include "content_filter.h"
#include "layout_policy.h"
#include "search_relevance.h"
#include "settings.h"
#include "smooth_scroll.h"
#include "track_list.h"
#include <math.h>

#include "spotify/spclient.h"   /* build_search_uri */

#define SEARCH_DEBOUNCE_MS 350
#define SEARCH_RESULT_LIMIT SPOTIFYGTK_SESSION_MAX_TRACKS

#define SEARCH_ALBUM_LIMIT 50
#define SEARCH_PLAYLIST_LIMIT 50
#define SEARCH_ARTIST_LIMIT 50

struct _SpotifyGtkSearchPage {
  GtkBox parent_instance;

  GtkSearchEntry      *entry;
  GtkWidget           *page_header;    /* borrowed: owned by TrackList */
  GtkWidget           *scroll_overlay; /* borrowed: owned by this page */
  GtkWidget           *scrollbar;      /* borrowed: owned by overlay */
  gint                 scrollbar_top;
  gdouble              header_end;
  SpotifyGtkTrackList *results;
  SpotifyGtkAlbumGrid *albums;
  GtkWidget           *albums_section;
  GtkLabel            *message;
  SpotifyGtkNotice    *failure;
  GPtrArray           *contexts; /* owned artist, album and playlist display records */
  GPtrArray           *shown; /* borrowed tracks retained by unfiltered */
  guint                track_count;
  JsonNode            *catalog_answer;
  gchar *track_query;
  gboolean             compact;
  gboolean             aggressive;
  SpotifyGtkSearchMode search_mode;
  gboolean reveal_filters;
  GtkWidget *reveal_button;
  GPtrArray *unfiltered;

  SpotifyNativeSession *session;

  GCancellable *in_flight;
  GCancellable *catalog_request;
  guint         debounce_id;
  gboolean      searching;
  guint64       serial;
};

G_DEFINE_FINAL_TYPE (SpotifyGtkSearchPage, spotifygtk_search_page, GTK_TYPE_BOX)

enum { TRACK_ACTIVATED, LOADING_CHANGED, N_SIGNALS };
static guint signals[N_SIGNALS];
static void render_filter_changes (SpotifyGtkSearchPage *self);
static gboolean dispatch_search (gpointer user_data);

typedef struct {
  GWeakRef page;
  guint64  serial;
  gchar   *query;
  GPtrArray *initial;
} SearchClosure;

/* Case, spaces and punctuation should not prevent an artist query such as
 * "badcomputer" from matching the catalog spelling "Bad Computer". */
static gchar *
search_key (const gchar *text)
{
  g_autofree gchar *folded = g_utf8_casefold (text ? text : "", -1);
  GString *key = g_string_sized_new (strlen (folded));
  for (const gchar *p = folded; *p;) {
    gunichar ch = g_utf8_get_char (p);
    if (g_unichar_isalnum (ch))
      g_string_append_unichar (key, ch);
    p = g_utf8_next_char (p);
  }
  return g_string_free (key, FALSE);
}

static JsonObject *
object_child (JsonObject *parent, const gchar *name)
{
  JsonNode *node = parent ? json_object_get_member (parent, name) : NULL;
  return node && JSON_NODE_HOLDS_OBJECT (node) ? json_node_get_object (node) : NULL;
}

static JsonArray *
array_child (JsonObject *parent, const gchar *name)
{
  JsonNode *node = parent ? json_object_get_member (parent, name) : NULL;
  return node && JSON_NODE_HOLDS_ARRAY (node) ? json_node_get_array (node) : NULL;
}

static const gchar *
string_child (JsonObject *parent, const gchar *name)
{
  JsonNode *node = parent ? json_object_get_member (parent, name) : NULL;
  return node && JSON_NODE_HOLDS_VALUE (node) &&
    json_node_get_value_type (node) == G_TYPE_STRING
    ? json_node_get_string (node) : NULL;
}

static void
sync_result_layout (SpotifyGtkSearchPage *self)
{
  gtk_widget_set_visible (self->albums_section,
    !self->compact && self->contexts->len > 0);
  spotifygtk_track_list_set_search_contexts (self->results,
    self->compact ? self->contexts : NULL);
}

void
spotifygtk_search_page_focus_input (SpotifyGtkSearchPage *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_SEARCH_PAGE (self));
  gtk_widget_grab_focus (GTK_WIDGET (self->entry));
}

static void
show_message (SpotifyGtkSearchPage *self, const gchar *text)
{
  gtk_label_set_text (self->message, text ? text : "");
  gtk_widget_set_visible (GTK_WIDGET (self->message), text && *text);
}

static void
update_scrollbar_visibility (SpotifyGtkSearchPage *self)
{
  if (!self->scroll_overlay || !self->scrollbar)
    return;
  GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment (
    spotifygtk_track_list_get_scroller (self->results));
  gint height = gtk_widget_get_height (self->scroll_overlay);
  gboolean scrollable = height > 0 &&
    gtk_adjustment_get_upper (adj) > gtk_adjustment_get_page_size (adj) + 1 &&
    (self->header_end - gtk_adjustment_get_value (adj) < height);
  gboolean changed = gtk_widget_get_visible (self->scrollbar) != scrollable;
  if (changed)
    gtk_widget_set_visible (self->scrollbar, scrollable);
}

static gint
search_scrollbar_top (SpotifyGtkSearchPage *self)
{
  gint height = gtk_widget_get_height (self->scroll_overlay);
  GtkWidget *row = self->page_header ? gtk_widget_get_parent (self->page_header) : NULL;
  graphene_rect_t bounds;
  if (row && gtk_widget_get_mapped (row) &&
      gtk_widget_compute_bounds (row, self->scroll_overlay, &bounds) &&
      bounds.size.height > 0) {
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment (
      spotifygtk_track_list_get_scroller (self->results));
    float bottom = bounds.origin.y + bounds.size.height;
    self->header_end = bottom + gtk_adjustment_get_value (adj);
    return CLAMP ((gint) ceilf (bottom), 0, MAX (height, 0));
  }

  return 0;
}

/* GtkOverlay positions this one child without contributing to the page's
 * measured width. No per-scroll margin or size-request changes are needed:
 * the track list keeps one adjustment and the album rack keeps full width. */
static gboolean
position_search_scrollbar (GtkOverlay *overlay, GtkWidget *child,
                           GdkRectangle *allocation, gpointer user_data)
{
  SpotifyGtkSearchPage *self = user_data;
  if (child != self->scrollbar)
    return FALSE;

  gint minimum = 0, natural = 0;
  gtk_widget_measure (child, GTK_ORIENTATION_HORIZONTAL, -1,
                      &minimum, &natural, NULL, NULL);
  gint viewport_width = gtk_widget_get_width (GTK_WIDGET (overlay));
  gint viewport_height = gtk_widget_get_height (GTK_WIDGET (overlay));
  gint width = MIN (viewport_width, MAX (minimum, natural));
  gint top = search_scrollbar_top (self);
  self->scrollbar_top = top;
  *allocation = (GdkRectangle) {
    .x = MAX (viewport_width - width - SPOTIFYGTK_TRACK_GUTTER_END, 0), .y = top,
    .width = width, .height = MAX (viewport_height - top, 0)
  };
  return TRUE;
}

static void
on_search_header_layout (GObject *object, GParamSpec *pspec,
                         gpointer user_data)
{
  SpotifyGtkSearchPage *self = user_data;
  update_scrollbar_visibility (self);
  if (self->scroll_overlay) gtk_widget_queue_allocate (self->scroll_overlay);
  (void) object;
  (void) pspec;
}

static void
on_search_scroll_range (GObject *object, GParamSpec *pspec,
                        gpointer user_data)
{
  update_scrollbar_visibility (user_data);
  (void) object;
  (void) pspec;
}

static void
on_search_header_mapped (GtkWidget *widget, gpointer user_data)
{
  on_search_header_layout (G_OBJECT (widget), NULL, user_data);
}

static void
on_search_scroll_value (GtkAdjustment *adj, gpointer user_data)
{
  SpotifyGtkSearchPage *self = user_data;
  /* The scrollbar updates its own thumb from the shared adjustment. Relayout
   * the overlay only while the header boundary actually crosses the screen;
   * no extra allocation pass is needed for the long track-list scroll. */
  if (!self->scroll_overlay) return;
  gint height = gtk_widget_get_height (self->scroll_overlay);
  gint top = CLAMP ((gint) ceil (self->header_end - gtk_adjustment_get_value (adj)),
                    0, MAX (height, 0));
  if (!gtk_widget_get_visible (self->scrollbar) || top >= height)
    update_scrollbar_visibility (self);
  else if (top != self->scrollbar_top)
    gtk_widget_queue_allocate (self->scroll_overlay);
}

static JsonObject *
array_object (JsonArray *array, guint i)
{
  if (!array || i >= json_array_get_length (array)) return NULL;
  JsonNode *node = json_array_get_element (array, i);
  return JSON_NODE_HOLDS_OBJECT (node) ? json_node_get_object (node) : NULL;
}

static gchar *
context_cover (JsonObject *data, gboolean artist)
{
  JsonArray *images = artist ? NULL : array_child (object_child (data, "images"), "items");
  guint count = artist ? 1 : images ? MIN (json_array_get_length (images), 16) : 0;
  for (guint i = 0; i < count; i++) {
    JsonObject *image = artist ? object_child (object_child (data, "visuals"), "avatarImage")
                               : array_object (images, i);
    g_autofree gchar *cover = spotifygtk_card_cover_from_sources (array_child (image, "sources"));
    if (*cover)
      return g_steal_pointer (&cover);
  }
  return NULL;
}

static SpotifyNativeTrack *
exact_credit (const SpotifyNativeTrack *track, const gchar *key)
{
  if (!*key) return NULL;
  const gchar *name = track->artists, *uri = track->artist_uri;
  GVariantIter iter;
  gboolean credits = track->artist_credits &&
    g_variant_is_of_type (track->artist_credits, G_VARIANT_TYPE ("a(ss)"));
  if (credits) g_variant_iter_init (&iter, track->artist_credits);
  while (!credits || g_variant_iter_next (&iter, "(&s&s)", &name, &uri)) {
    g_autofree gchar *candidate = search_key (name);
    if (uri && g_str_has_prefix (uri, "spotify:artist:") && g_str_equal (candidate, key)) {
      SpotifyNativeTrack *artist = g_new0 (SpotifyNativeTrack, 1);
      artist->uri = g_strdup (uri);
      artist->name = g_strdup (name);
      return artist;
    }
    if (!credits) break;
  }
  return NULL;
}

/* Keep the catalog order within each type. An exact artist leads, then
 * alternate types so a large album result cannot bury every playlist. */
GPtrArray *
spotifygtk_search_contexts_new (GPtrArray *tracks, const gchar *query,
                               JsonNode *answer, gboolean strict)
{
  GPtrArray *out = g_ptr_array_new_with_free_func ((GDestroyNotify) spotifygtk_native_track_free);
  g_autoptr(GPtrArray) artists = g_ptr_array_new ();
  g_autoptr(GPtrArray) playlists = g_ptr_array_new ();
  g_autoptr(GPtrArray) albums = g_ptr_array_new ();
  g_autoptr(GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);
  g_autofree gchar *key = search_key (query);
  JsonObject *root = answer && JSON_NODE_HOLDS_OBJECT (answer) ? json_node_get_object (answer) : NULL;
  JsonObject *search = object_child (object_child (root, "data"), "searchV2");
  const gchar *groups[] = { "artists", "artistsV2", "playlists", "playlistsV2" };
  SpotifyNativeTrack *exact = NULL;
  for (guint g = 0; g < G_N_ELEMENTS (groups); g++) {
    gboolean artist = g_str_has_prefix (groups[g], "artists");
    GPtrArray *group = artist ? artists : playlists;
    JsonArray *items = array_child (object_child (search, groups[g]), "items");
    for (guint i = 0; items && i < json_array_get_length (items) &&
         group->len < (artist ? SEARCH_ARTIST_LIMIT : SEARCH_PLAYLIST_LIMIT); i++) {
      JsonObject *item = array_object (items, i);
      JsonObject *data = object_child (object_child (item, "item"), "data");
      if (!data) data = object_child (item, "data");
      if (!data) data = item;
      const gchar *uri = string_child (data, "uri");
      const gchar *name = artist ? string_child (object_child (data, "profile"), "name") : NULL;
      if (!name) name = string_child (data, "name");
      if (!uri || !name || !*name || !g_str_has_prefix (uri, artist ? "spotify:artist:" : "spotify:playlist:") ||
          g_hash_table_contains (seen, uri)) continue;
      JsonObject *owner = object_child (object_child (data, "ownerV2"), "data");
      const gchar *by = string_child (owner, "name");
      if (!by) by = string_child (owner, "username");
      g_autofree gchar *title = search_key (name);
      if (strict && !strstr (title, key)) {
        g_autofree gchar *owner_key = search_key (by);
        if (!strstr (owner_key, key)) continue;
      }
      SpotifyNativeTrack *card = g_new0 (SpotifyNativeTrack, 1);
      card->uri = g_strdup (uri);
      card->name = g_strdup (name);
      card->artists = g_strdup (by);
      card->cover_id = context_cover (data, artist);
      g_hash_table_add (seen, card->uri);
      if (artist && !exact && *key && g_str_equal (title, key))
        exact = card;
      else
        g_ptr_array_add (group, card);
    }
  }

  for (guint i = 0; tracks && i < tracks->len; i++) {
    const SpotifyNativeTrack *track = tracks->pdata[i];
    if (!exact) {
      exact = exact_credit (track, key);
      if (exact && g_hash_table_contains (seen, exact->uri)) {
        for (guint j = 0; j < artists->len; j++) {
          SpotifyNativeTrack *match = artists->pdata[j];
          if (g_str_equal (match->uri, exact->uri)) {
            spotifygtk_native_track_free (exact);
            exact = g_ptr_array_steal_index (artists, j);
            break;
          }
        }
      }
    }
    if (albums->len >= SEARCH_ALBUM_LIMIT || !track->album_uri || !*track->album_uri ||
        !g_hash_table_add (seen, track->album_uri)) continue;
    SpotifyNativeTrack *card = g_new0 (SpotifyNativeTrack, 1);
    card->uri = g_strdup (track->album_uri);
    card->name = g_strdup (track->album ?: "Album");
    card->artists = g_strdup (track->artists);
    card->cover_id = g_strdup (track->cover_id);
    card->cover_id_small = g_strdup (track->cover_id_small);
    g_ptr_array_add (albums, card);
  }
  if (exact) g_ptr_array_add (out, exact);
  for (guint i = 0; i < MAX (albums->len, MAX (artists->len, playlists->len)); i++) {
    if (i < albums->len) g_ptr_array_add (out, albums->pdata[i]);
    if (i < playlists->len) g_ptr_array_add (out, playlists->pdata[i]);
    if (i < artists->len) g_ptr_array_add (out, artists->pdata[i]);
  }
  return out;
}

/* Track credits can supply an exact artist when desktop search omits its
 * profile. Use Library's cached identity lookup for that one leading tile. */
static void
on_artist_identity (const gchar *name, const gchar *cover_id, gpointer data)
{
  SearchClosure *cl = data;
  g_autoptr(SpotifyGtkSearchPage) self = g_weak_ref_get (&cl->page);
  if (self && self->serial == cl->serial && self->contexts->len && cover_id && *cover_id) {
    SpotifyNativeTrack *first = self->contexts->pdata[0];
    if (g_str_equal (first->uri, cl->query) && !first->cover_id) {
      first->cover_id = g_strdup (cover_id);
      spotifygtk_album_grid_resolve_card (self->albums, first->uri, first->name,
                                          "Artist", first->cover_id);
      if (self->compact) sync_result_layout (self);
    }
  }
  g_weak_ref_clear (&cl->page);
  g_free (cl->query);
  g_free (cl);
  (void) name;
}

static void
render_contexts (SpotifyGtkSearchPage *self)
{
  g_ptr_array_unref (self->contexts);
  self->contexts = spotifygtk_search_contexts_new (self->shown, self->track_query,
                                                  self->in_flight ? NULL : self->catalog_answer, self->aggressive);
  guint n = self->contexts->len;
  g_autofree SpotifyGtkCardSpec *cards = g_new0 (SpotifyGtkCardSpec, n);
  g_autoptr(GPtrArray) subtitles = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; i < n; i++) {
    const SpotifyNativeTrack *card = self->contexts->pdata[i];
    const gchar *kind = g_str_has_prefix (card->uri, "spotify:artist:") ? "Artist" :
                        g_str_has_prefix (card->uri, "spotify:playlist:") ? "Playlist" : "Album";
    gchar *subtitle = card->artists && *card->artists
      ? g_strdup_printf ("%s · %s", kind, card->artists) : g_strdup (kind);
    g_ptr_array_add (subtitles, subtitle);
    cards[i] = (SpotifyGtkCardSpec) { card->uri, card->name, subtitle, card->cover_id };
  }
  spotifygtk_album_grid_set_cards (self->albums, cards, n);
  if (n && self->session && !self->catalog_request && !cards[0].cover_id &&
      g_str_has_prefix (cards[0].uri, "spotify:artist:")) {
    SearchClosure *cl = g_new0 (SearchClosure, 1);
    g_weak_ref_init (&cl->page, self);
    cl->query = g_strdup (cards[0].uri);
    cl->serial = self->serial;
    spotifygtk_native_session_get_artist_identity (self->session, cl->query, on_artist_identity, cl);
  }
}

static void
set_searching (SpotifyGtkSearchPage *self, gboolean searching)
{
  searching = !!searching;
  if (self->searching == searching)
    return;

  self->searching = searching;
  g_signal_emit (self, signals[LOADING_CHANGED], 0, searching);
}

static void
on_track_activated (SpotifyGtkTrackList *list, gpointer track, gpointer user_data)
{
  SpotifyGtkSearchPage *self = user_data;
  g_signal_emit (self, signals[TRACK_ACTIVATED], 0, track);
  (void) list;
}

static void
on_context_activated (SpotifyGtkTrackList *list,
                      const SpotifyNativeTrack *context,
                      SpotifyGtkSearchPage *self)
{
  g_signal_emit_by_name (self->albums, "album-activated",
                         context->uri, context->name);
  (void) list;
}

static void
on_context_menu (SpotifyGtkTrackList *list,
                 const SpotifyNativeTrack *context,
                 GtkWidget *anchor, gdouble x, gdouble y,
                 SpotifyGtkSearchPage *self)
{
  SpotifyGtkCardSpec card = { context->uri, context->name,
                             context->artists, context->cover_id };
  spotifygtk_album_grid_present_context_menu (self->albums, anchor,
                                               &card, x, y);
  (void) list;
}

static void
on_settings_changed (SpotifyGtkSettings *settings,
                     SpotifyGtkSearchPage *self)
{
  gboolean compact = spotifygtk_settings_get_compact_mode (settings);
  if (compact != self->compact) {
    self->compact = compact;
    sync_result_layout (self);
  }
  gboolean aggressive = spotifygtk_settings_get_aggressive_filtering (settings);
  SpotifyGtkSearchMode mode = spotifygtk_settings_get_search_mode (settings);
  if (mode != self->search_mode || aggressive != self->aggressive)
    {
      self->search_mode = mode;
      self->aggressive = aggressive;
      render_filter_changes (self);
      if (!self->unfiltered && self->catalog_answer) {
        render_contexts (self);
        sync_result_layout (self);
      }
    }
}

static void
on_catalog_loaded (GObject *source, GAsyncResult *result, gpointer user_data)
{
  SearchClosure *cl = user_data;
  g_autoptr(SpotifyGtkSearchPage) self = g_weak_ref_get (&cl->page);
  guint64 serial = cl->serial;
  g_weak_ref_clear (&cl->page);
  g_free (cl->query);
  g_free (cl);
  g_autoptr(GError) error = NULL;
  g_autoptr(JsonNode) answer = spotifygtk_native_session_search_playlists_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), result, &error);
  if (!self || serial != self->serial || !self->catalog_request) return;
  g_clear_object (&self->catalog_request);
  if (!answer) {
    if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_message ("search: optional artist and playlist results unavailable: %s",
                 error ? error->message : "empty response");
    if (!self->in_flight && self->track_count && self->contexts->len) {
      render_contexts (self);
      sync_result_layout (self);
    }
    if (!self->in_flight && self->track_count == 0 && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
      show_message (self, NULL);
      notice_show (self->failure, NOTICE_ERROR, NULL, "Artist and playlist search didn’t load",
                   "Check your connection and try again.", "Try again");
    }
    return;
  }
  g_clear_pointer (&self->catalog_answer, json_node_unref);
  self->catalog_answer = g_steal_pointer (&answer);
  if (!self->in_flight && self->track_query) {
    render_contexts (self);
    sync_result_layout (self);
    if (!self->track_count && !gtk_widget_get_visible (self->reveal_button))
      show_message (self, self->contexts->len ? NULL : "No results.");
  }
}

static void
request_catalog (SpotifyGtkSearchPage *self, const gchar *query)
{
  if (!self->session) return;
  self->catalog_request = g_cancellable_new ();
  SearchClosure *cl = g_new0 (SearchClosure, 1);
  g_weak_ref_init (&cl->page, self);
  cl->serial = self->serial;
  spotifygtk_native_session_search_playlists (self->session, query,
    self->catalog_request, on_catalog_loaded, cl);
}

static void
on_tracks_loaded (GObject *source, GAsyncResult *result, gpointer user_data)
{
  SpotifyNativeSession *session = SPOTIFYGTK_NATIVE_SESSION (source);
  SearchClosure        *cl      = user_data;
  g_autoptr(GError)     err     = NULL;

  g_autoptr(SpotifyGtkSearchPage) self = g_weak_ref_get (&cl->page);
  guint64 serial = cl->serial;
  g_autofree gchar *query = g_steal_pointer (&cl->query);
  g_autoptr (GPtrArray) initial = g_steal_pointer (&cl->initial);
  g_weak_ref_clear (&cl->page);
  g_free (cl);

  g_autoptr(GPtrArray) tracks =
    spotifygtk_native_session_load_tracks_finish (session, result, &err);
  spotifygtk_runtime_schedule_heap_trim ();

  if (!self)
    return;                       /* page went away mid-request */
  if (serial != self->serial)
    return;                       /* superseded by a newer query */

  g_clear_object (&self->in_flight);
  set_searching (self, FALSE);

  if (!tracks && initial
      && !g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    tracks = g_ptr_array_new_with_free_func (
        (GDestroyNotify)spotifygtk_native_track_free);
  if (!tracks) {
    if (g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      return;
    /* Keep a late catalog answer from mixing with the previous query. */
    if (self->catalog_request)
      g_cancellable_cancel (self->catalog_request);
    g_clear_object (&self->catalog_request);
    g_clear_pointer (&self->catalog_answer, json_node_unref);
    show_message (self, NULL);
    notice_show (self->failure, NOTICE_ERROR, NULL, "Search didn’t load",
                 self->track_count || self->contexts->len
                   ? "Previous results are still shown. Check your connection and try again."
                   : "Your search is still here. Check your connection and try again.",
                 "Try again");
    return;
  }

  if (initial)
    {
      g_autoptr (GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);
      for (guint i = 0; i < initial->len; i++)
        {
          const SpotifyNativeTrack *track = initial->pdata[i];
          if (track->uri)
            g_hash_table_add (seen, track->uri);
        }
      for (guint i = 0; i < tracks->len && initial->len < SEARCH_RESULT_LIMIT;
           i++)
        {
          const SpotifyNativeTrack *track = tracks->pdata[i];
          if (track->uri && g_hash_table_add (seen, track->uri))
            g_ptr_array_add (initial, spotifygtk_native_track_copy (track));
        }
      g_ptr_array_unref (tracks);
      tracks = g_steal_pointer (&initial);
    }
  else if (spotifygtk_settings_get_search_mode (
               spotifygtk_settings_get_default ())
               != SPOTIFYGTK_SEARCH_STANDARD
           && !strchr (query, ':'))
    {
      g_auto (GStrv) words = NULL;
      gint count = 0;
      if (g_shell_parse_argv (query, &count, &words, NULL) && count == 2)
        {
          g_autofree gchar *key = search_key (query);
          gboolean exact = FALSE;
          for (guint i = 0; i < tracks->len && !exact; i++)
            {
              const SpotifyNativeTrack *track = tracks->pdata[i];
              g_autofree gchar *pair = g_strconcat (track->artists ?: "",
                                                    track->name ?: "", NULL);
              g_autofree gchar *pair_key = search_key (pair);
              exact = g_str_equal (key, pair_key);
            }
          if (!exact)
            {
              g_strdelimit (words[0], "\"\\", ' ');
              g_strdelimit (words[1], "\"\\", ' ');
              g_autofree gchar *scoped = g_strdup_printf (
                  "artist:\"%s\" track:\"%s\"", words[0], words[1]);
              g_autofree gchar *uri
                  = spotifygtk_spclient_build_search_uri (scoped);
              SearchClosure *next = g_new0 (SearchClosure, 1);
              g_weak_ref_init (&next->page, self);
              next->serial = serial;
              next->query = g_strdup (query);
              next->initial = g_ptr_array_ref (tracks);
              self->in_flight = g_cancellable_new ();
              set_searching (self, TRUE);
              spotifygtk_native_session_load_tracks (
                  session, uri, 50, self->in_flight, on_tracks_loaded, next);
              return;
            }
        }
    }

  if (tracks->len == 0) {
    g_clear_pointer (&self->unfiltered, g_ptr_array_unref);
    g_clear_pointer (&self->track_query, g_free);
    gtk_widget_set_visible (self->reveal_button, FALSE);
    g_clear_pointer (&self->shown, g_ptr_array_unref);
    self->track_count = 0;
    spotifygtk_track_list_clear (self->results);
    spotifygtk_track_list_scroll_to_top (self->results);
    spotifygtk_track_list_set_status (self->results, NULL);
    self->track_query = g_strdup (query);
    render_contexts (self);
    spotifygtk_album_grid_reset_shelf (self->albums);
    sync_result_layout (self);
    show_message (self, self->contexts->len ? NULL :
                  self->catalog_request ? "Checking artists and playlists…" : "No results.");
    return;
  }

  /* These are already ranked catalog results from the desktop search query.
   * The old 20-track context needed a word-match filter because it contained
   * playback filler; applying that filter here would throw away Spotify's
   * fuzzy/semantic matches and make the expanded result set look small again. */
  g_clear_pointer (&self->unfiltered, g_ptr_array_unref);
  self->unfiltered = g_ptr_array_ref (tracks);
  guint hidden = 0;
  g_autoptr (GPtrArray) ranked
      = spotifygtk_search_ranked (tracks, query,
                                  spotifygtk_settings_get_search_mode (
                                      spotifygtk_settings_get_default ()));
  g_autoptr (GPtrArray) shown = spotifygtk_content_filter_tracks (
      spotifygtk_content_filter_get_default (), ranked,
      SPOTIFYGTK_FILTER_SEARCH, self->reveal_filters, &hidden);
  self->track_count = shown->len;

  if (hidden)
    {
      g_autofree gchar *message
          = g_strdup_printf ("%u results hidden by content filters", hidden);
      show_message (self, message);
    }
  else
    show_message (self, NULL);
  gtk_widget_set_visible (self->reveal_button,
                          hidden > 0 || self->reveal_filters);
  /* GtkListView anchors its first surviving track while a preceding virtual
   * header changes height. Growing the album shelf before replacing the old
   * tracks therefore moves the adjustment toward the middle of the page.
   * Empty the old rows first, settle the header's visible structure, then
   * publish the new rows in the same main-loop turn (no blank frame). */
  gboolean new_query = g_strcmp0 (self->track_query, query) != 0;
  if (new_query)
    spotifygtk_track_list_clear (self->results);
  g_free (self->track_query);
  self->track_query = g_strdup (query);
  if (new_query)
    gtk_widget_grab_focus (GTK_WIDGET (self->entry));
  g_clear_pointer (&self->shown, g_ptr_array_unref);
  self->shown = g_ptr_array_ref (shown);
  render_contexts (self);
  if (new_query)
    spotifygtk_album_grid_reset_shelf (self->albums);
  spotifygtk_track_list_set_native_tracks (self->results, shown);
  sync_result_layout (self);
  if (hidden && !shown->len)
    spotifygtk_track_list_set_status (self->results, NULL);
  if (new_query)
    spotifygtk_track_list_scroll_to_top (self->results);
}

static gboolean
dispatch_search (gpointer user_data)
{
  SpotifyGtkSearchPage *self = user_data;
  self->debounce_id = 0;
  notice_hide (self->failure);

  const gchar *query = gtk_editable_get_text (GTK_EDITABLE (self->entry));
  if (g_strcmp0 (query, self->track_query))
    {
      self->reveal_filters = FALSE;
      gtk_button_set_label (GTK_BUTTON (self->reveal_button),
                            "Reveal hidden results");
    }

  /* Any previous query is now obsolete: bump the serial so a late answer is
   * discarded, and cancel it so it stops occupying the session. */
  self->serial++;
  if (self->in_flight) {
    g_cancellable_cancel (self->in_flight);
    g_clear_object (&self->in_flight);
  }
  if (self->catalog_request) {
    g_cancellable_cancel (self->catalog_request);
    g_clear_object (&self->catalog_request);
  }
  g_clear_pointer (&self->catalog_answer, json_node_unref);

  if (!query || !*query) {
      g_clear_pointer (&self->track_query, g_free);
      g_clear_pointer (&self->unfiltered, g_ptr_array_unref);
      gtk_widget_set_visible (self->reveal_button, FALSE);
      set_searching (self, FALSE);
      g_ptr_array_set_size (self->contexts, 0);
      g_clear_pointer (&self->shown, g_ptr_array_unref);
      self->track_count = 0;
      spotifygtk_album_grid_clear (self->albums);
      spotifygtk_track_list_clear (self->results);
      spotifygtk_track_list_scroll_to_top (self->results);
      spotifygtk_track_list_set_status (self->results, NULL);
      sync_result_layout (self);
      show_message (self, NULL);
      return G_SOURCE_REMOVE;
  }

  if (!self->session ||
      spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY) {
    set_searching (self, FALSE);
    show_message (self, NULL);
    notice_show (self->failure, NOTICE_WARNING, "spotifygtk-offline-symbolic",
                 "Search is offline", "Reconnect to Spotify to search the catalog.", "Try again");
    return G_SOURCE_REMOVE;
  }

  g_autofree gchar *uri = spotifygtk_spclient_build_search_uri (query);
  if (!uri) {
    set_searching (self, FALSE);
    return G_SOURCE_REMOVE;
  }

  /* Keep any previous results in place while their replacement arrives. The
   * progress strip floats above the page, so searching neither inserts a row
   * nor makes the content jump between list and status views. */
  spotifygtk_track_list_set_status (self->results, NULL);
  show_message (self, NULL);
  set_searching (self, TRUE);

  self->in_flight = g_cancellable_new ();
  request_catalog (self, query);

  SearchClosure *cl = g_new0 (SearchClosure, 1);
  g_weak_ref_init (&cl->page, self);
  cl->serial = self->serial;
  cl->query = g_strdup (query);

  spotifygtk_native_session_load_tracks (self->session, uri, SEARCH_RESULT_LIMIT,
                                         self->in_flight, on_tracks_loaded, cl);
  return G_SOURCE_REMOVE;
}

static void
on_search_changed (GtkSearchEntry *entry, gpointer user_data)
{
  SpotifyGtkSearchPage *self = user_data;
  g_clear_handle_id (&self->debounce_id, g_source_remove);
  self->serial++;
  if (self->in_flight)
    g_cancellable_cancel (self->in_flight);
  if (self->catalog_request)
    g_cancellable_cancel (self->catalog_request);
  self->debounce_id = g_timeout_add (SEARCH_DEBOUNCE_MS, dispatch_search, self);
  (void) entry;
}

static void
on_search_activate (GtkWidget *entry, gpointer user_data)
{
  SpotifyGtkSearchPage *self = user_data;
  g_clear_handle_id (&self->debounce_id, g_source_remove);
  dispatch_search (self);
  (void) entry;
}

static void
spotifygtk_search_page_dispose (GObject *object)
{
  SpotifyGtkSearchPage *self = SPOTIFYGTK_SEARCH_PAGE (object);

  g_clear_handle_id (&self->debounce_id, g_source_remove);
  if (self->in_flight)
    g_cancellable_cancel (self->in_flight);
  g_clear_object (&self->in_flight);
  if (self->catalog_request)
    g_cancellable_cancel (self->catalog_request);
  g_clear_object (&self->catalog_request);
  g_clear_pointer (&self->catalog_answer, json_node_unref);
  g_clear_pointer (&self->contexts, g_ptr_array_unref);
  g_clear_pointer (&self->unfiltered, g_ptr_array_unref);
  g_clear_pointer (&self->shown, g_ptr_array_unref);
  g_clear_pointer (&self->track_query, g_free);
  g_signal_handlers_disconnect_by_data (spotifygtk_settings_get_default (), self);
  g_clear_object (&self->session);

  G_OBJECT_CLASS (spotifygtk_search_page_parent_class)->dispose (object);
}

static void
spotifygtk_search_page_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  SpotifyGtkSearchPage *self = SPOTIFYGTK_SEARCH_PAGE (widget);
  spotifygtk_snapshot_header_transparency (widget, self->scroll_overlay, self->results, snapshot);
}

static void
spotifygtk_search_page_class_init (SpotifyGtkSearchPageClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->dispose = spotifygtk_search_page_dispose;
  GTK_WIDGET_CLASS (klass)->snapshot = spotifygtk_search_page_snapshot;

  signals[TRACK_ACTIVATED] = g_signal_new ("track-activated",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_POINTER);
  signals[LOADING_CHANGED] = g_signal_new ("loading-changed",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_BOOLEAN);
}

static void
render_filter_changes (SpotifyGtkSearchPage *self)
{
  if (self->unfiltered)
    {
      g_autoptr (GPtrArray) shown
          = spotifygtk_search_ranked (self->unfiltered, self->track_query,
                                      spotifygtk_settings_get_search_mode (
                                          spotifygtk_settings_get_default ()));
      guint hidden;
      g_autoptr (GPtrArray) filtered = spotifygtk_content_filter_tracks (
          spotifygtk_content_filter_get_default (), shown,
          SPOTIFYGTK_FILTER_SEARCH, self->reveal_filters, &hidden);
      self->track_count = filtered->len;
      gtk_widget_set_visible (self->reveal_button,
                              hidden > 0 || self->reveal_filters);
      if (hidden)
        {
          g_autofree gchar *message = g_strdup_printf (
              "%u results hidden by content filters", hidden);
          show_message (self, message);
        }
      else
        show_message (self, NULL);
      g_clear_pointer (&self->shown, g_ptr_array_unref);
      self->shown = g_ptr_array_ref (filtered);
      render_contexts (self);
      spotifygtk_track_list_set_native_tracks (self->results, filtered);
      sync_result_layout (self);
      if (hidden && !filtered->len)
        spotifygtk_track_list_set_status (self->results, NULL);
    }
}

static void
search_filters_changed (SpotifyGtkContentFilter *filter,
                        SpotifyGtkSearchPage *self)
{
  render_filter_changes (self);
  (void)filter;
}
static void
reveal_filtered_results (GtkButton *button, gpointer data)
{
  SpotifyGtkSearchPage *self = data;
  self->reveal_filters = !self->reveal_filters;
  gtk_button_set_label (button, self->reveal_filters
                                    ? "Apply content filters"
                                    : "Reveal hidden results");
  render_filter_changes (self);
}

static void
spotifygtk_search_page_init (SpotifyGtkSearchPage *self)
{
  g_signal_connect_object (spotifygtk_content_filter_get_default (), "changed",
                           G_CALLBACK (search_filters_changed), self, 0);

  self->reveal_button = gtk_button_new_with_label ("Reveal hidden results");
  gtk_widget_set_visible (self->reveal_button, FALSE);
  g_signal_connect (self->reveal_button, "clicked",
                    G_CALLBACK (reveal_filtered_results), self);
  gtk_box_append (GTK_BOX (self), self->reveal_button);

  self->scrollbar_top = -1;
  gtk_orientable_set_orientation (GTK_ORIENTABLE (self), GTK_ORIENTATION_VERTICAL);
  gtk_widget_set_hexpand (GTK_WIDGET (self), TRUE);
  gtk_widget_set_vexpand (GTK_WIDGET (self), TRUE);
  self->contexts = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_track_free);
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  self->compact = spotifygtk_settings_get_compact_mode (settings);
  self->aggressive = spotifygtk_settings_get_aggressive_filtering (settings);
  self->search_mode = spotifygtk_settings_get_search_mode (settings);
  g_signal_connect (settings, "changed", G_CALLBACK (on_settings_changed), self);

  /* The horizontal album shelf and tracks share one virtualised vertical
   * adjustment. The shelf header is its first list item, so neither section
   * can scroll underneath the other. */
  self->results = spotifygtk_track_list_new ();
  g_object_set_data (G_OBJECT (self->results), "content-filter-search",
                     GINT_TO_POINTER (1));
  /* Inset only track rows, leaving the shelf's horizontal viewport flush
   * with the page edges. The external vertical bar does not reserve width. */
  gtk_widget_add_css_class (GTK_WIDGET (self->results), "search-tracks");
  spotifygtk_track_list_set_show_type (self->results, TRUE);
  gtk_widget_set_vexpand (GTK_WIDGET (self->results), TRUE);
  g_signal_connect (self->results, "track-activated", G_CALLBACK (on_track_activated), self);
  g_signal_connect (self->results, "context-activated",
                    G_CALLBACK (on_context_activated), self);
  g_signal_connect (self->results, "context-menu",
                    G_CALLBACK (on_context_menu), self);

  GtkWidget *header = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_hexpand (header, TRUE);
  /* Search controls stay fixed like the other collection pages. Only the
   * shelf and tracks belong to the virtual page header/list item, sharing a
   * single vertical adjustment. Keeping the entry out of GtkListView avoids
   * restyling it on every scroll and leaves its focus position stable. */
  gtk_widget_set_size_request (header, -1, 1);
  gtk_widget_set_margin_top (header, 2);
  gtk_widget_set_margin_bottom (header, 10);
  GtkWidget *controls = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_hexpand (controls, TRUE);
  gtk_widget_set_margin_top (controls, 24);
  gtk_widget_set_margin_bottom (controls, 10);

  GtkWidget *title = gtk_label_new ("Search");
  gtk_widget_add_css_class (title, "title-text");
  gtk_label_set_xalign (GTK_LABEL (title), 0.5);
  gtk_box_append (GTK_BOX (controls), title);

  self->entry = GTK_SEARCH_ENTRY (gtk_search_entry_new ());
  gtk_widget_set_size_request (GTK_WIDGET (self->entry), 460, -1);
  gtk_widget_set_halign (GTK_WIDGET (self->entry), GTK_ALIGN_CENTER);
  gtk_search_entry_set_placeholder_text (self->entry, "Songs, artists, albums, playlists");
  g_signal_connect (self->entry, "search-changed", G_CALLBACK (on_search_changed), self);
  g_signal_connect (self->entry, "activate", G_CALLBACK (on_search_activate), self);
  gtk_box_append (GTK_BOX (controls), GTK_WIDGET (self->entry));

  self->message = GTK_LABEL (gtk_label_new (NULL));
  gtk_widget_add_css_class (GTK_WIDGET (self->message), "dim-label");
  gtk_widget_set_visible (GTK_WIDGET (self->message), FALSE);
  self->failure = notice_new (G_CALLBACK (on_search_activate), self);
  gtk_widget_set_halign (self->failure->box, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (self), controls);

  self->albums_section = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_margin_top (self->albums_section, 8);
  gtk_widget_set_margin_bottom (self->albums_section, 10);
  gtk_widget_set_visible (self->albums_section, FALSE);
  self->albums = spotifygtk_album_grid_new_shelf ();
  g_object_set_data (G_OBJECT (self->albums), "content-filter-scope", GUINT_TO_POINTER (SPOTIFYGTK_FILTER_SEARCH));
  spotifygtk_album_grid_set_full_card_shelf (self->albums, TRUE);
  spotifygtk_album_grid_set_free_shelf_scroll (self->albums, TRUE);
  /* The shelf has the whole page width. Track-row insets below do not alter
   * its horizontal clip boundary or card sizing. */
  spotifygtk_album_grid_set_content_margins (self->albums, 18, 0);
  gtk_box_append (GTK_BOX (self->albums_section), GTK_WIDGET (self->albums));
  gtk_box_append (GTK_BOX (header), self->albums_section);
  gtk_box_append (GTK_BOX (header), GTK_WIDGET (self->message));
  gtk_box_append (GTK_BOX (header), self->failure->box);

  self->page_header = header;
  spotifygtk_track_list_set_page_header (self->results, header);
  spotifygtk_track_list_set_status (self->results, NULL);

  GtkScrolledWindow *scroller =
    spotifygtk_track_list_get_scroller (self->results);
  gtk_widget_add_css_class (GTK_WIDGET (scroller), "glass-scroller");
  /* EXTERNAL, unlike NEVER, preserves the viewport's independent size while
   * omitting its internal scrollbar. GTK documents it for a shared/external
   * bar. Both this overlay bar and the list use the same GtkAdjustment. */
  gtk_scrolled_window_set_policy (scroller,
                                  GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
  self->scroll_overlay = gtk_overlay_new ();
  gtk_widget_set_hexpand (self->scroll_overlay, TRUE);
  gtk_widget_set_vexpand (self->scroll_overlay, TRUE);
  gtk_overlay_set_child (GTK_OVERLAY (self->scroll_overlay),
                         GTK_WIDGET (self->results));
  GtkAdjustment *vadj = gtk_scrolled_window_get_vadjustment (scroller);
  self->scrollbar = gtk_scrollbar_new (GTK_ORIENTATION_VERTICAL, vadj);
  spotifygtk_smooth_scroll_bind_bar (scroller, GTK_SCROLLBAR (self->scrollbar));
  gtk_widget_add_css_class (self->scrollbar, "search-page-scrollbar");
  gtk_overlay_add_overlay (GTK_OVERLAY (self->scroll_overlay), self->scrollbar);
  gint scrollbar_width = 0;
  gtk_widget_measure (self->scrollbar, GTK_ORIENTATION_HORIZONTAL, -1,
                      &scrollbar_width, NULL, NULL, NULL);
  spotifygtk_track_list_set_row_margins (self->results, SPOTIFYGTK_TRACK_GUTTER_START,
                                        SPOTIFYGTK_TRACK_GUTTER_END + scrollbar_width);
  gtk_overlay_set_measure_overlay (GTK_OVERLAY (self->scroll_overlay),
                                   self->scrollbar, FALSE);
  gtk_overlay_set_clip_overlay (GTK_OVERLAY (self->scroll_overlay),
                                self->scrollbar, TRUE);
  gtk_widget_set_visible (self->scrollbar, FALSE);
  gtk_box_append (GTK_BOX (self), self->scroll_overlay);

  g_signal_connect (self->scroll_overlay, "get-child-position",
                    G_CALLBACK (position_search_scrollbar), self);
  g_signal_connect_object (vadj, "value-changed",
                           G_CALLBACK (on_search_scroll_value), self, 0);
  g_signal_connect_object (vadj, "notify::upper",
                           G_CALLBACK (on_search_scroll_range), self, 0);
  g_signal_connect_object (vadj, "notify::page-size",
                           G_CALLBACK (on_search_scroll_range), self, 0);
  g_signal_connect_object (header, "notify::height",
                           G_CALLBACK (on_search_header_layout), self, 0);
  g_signal_connect_object (header, "map",
                           G_CALLBACK (on_search_header_mapped), self, 0);
  g_signal_connect_object (self->scroll_overlay, "notify::height",
                           G_CALLBACK (on_search_header_layout), self, 0);
}

SpotifyGtkSearchPage *
spotifygtk_search_page_new (void)
{
  return g_object_new (SPOTIFYGTK_TYPE_SEARCH_PAGE, NULL);
}

void
spotifygtk_search_page_set_session (SpotifyGtkSearchPage *self, SpotifyNativeSession *session)
{
  g_return_if_fail (SPOTIFYGTK_IS_SEARCH_PAGE (self));

  g_clear_object (&self->session);
  self->session = session ? g_object_ref (session) : NULL;
}

void
spotifygtk_search_page_set_playing_uri (SpotifyGtkSearchPage *self, const gchar *uri, gboolean playing)
{
  g_return_if_fail (SPOTIFYGTK_IS_SEARCH_PAGE (self));
  spotifygtk_track_list_set_playing_uri (self->results, uri, playing);
}

SpotifyGtkTrackList *
spotifygtk_search_page_get_list (SpotifyGtkSearchPage *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SEARCH_PAGE (self), NULL);
  return self->results;
}

SpotifyGtkAlbumGrid *
spotifygtk_search_page_get_album_grid (SpotifyGtkSearchPage *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SEARCH_PAGE (self), NULL);
  return self->albums;
}
