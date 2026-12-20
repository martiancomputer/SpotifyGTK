/*
 * liked_songs_page.c — Liked Songs page implementation.
 */

#include "liked_songs_page.h"
#include "layout_policy.h"
#include "spotify/catalog_snapshot.h"
#include "track_list.h"
#include "../log_file.h"
#include "spotify/catalog_cache.h"

#include <string.h>

/* A real collection runs to thousands of tracks (4,773 on the account this
 * was developed against) and a single metadata batch that large is rejected
 * by the server in one request. The session now pages: it splits a load into
 * MAX_BATCH-sized metadata requests and concatenates them, so this asks for the
 * whole-load ceiling and lets that happen underneath. */
#define LIKED_SONGS_LIMIT SPOTIFYGTK_SESSION_MAX_TRACKS

/* After a failure, ignore refresh requests for this long, so revisiting the
 * page cannot turn one error into a stream of retries. */
#define RETRY_COOLDOWN_US (10 * G_USEC_PER_SEC)

struct _SpotifyGtkLikedSongsPage {
  GtkBox parent_instance;

  SpotifyGtkTrackList  *list;
  GtkSearchEntry       *filter_entry;
  SpotifyNativeSession *session;
  GCancellable         *in_flight;
  gboolean              loading;
  guint                 generation;

  /* The full loaded collection, kept so the filter can rebuild the visible
   * list without re-fetching. Owns one SpotifyGtkTrackItem per track. */
  GPtrArray *all_tracks;

  /* Borrowed from the window: URIs known to be liked, read from collection v2.
   * Authoritative; see set_liked_filter(). */
  GHashTable *liked_filter;
  GHashTable *liked_dates; /* owned Spotify URI -> boxed epoch seconds */
  gchar *dates_key;

  /* Lazily built indexes keyed by the item, independent of display order. */
  GHashTable *haystacks;     /* item -> casefolded title, artists and album */
  GHashTable *collate_keys;  /* item -> g_utf8_collate_key of the title */

  /* all_tracks in the current sort order, borrowed pointers. Rebuilt when the
   * sort changes, not when the filter text does -- the order does not depend on
   * the query. */
  GPtrArray *sorted_tracks;

  /* Sort controls: which key, and whether it runs the natural way round. */
  GtkWidget *sort_buttons[3];
  GtkWidget *controls;
  GdkFrameClock *align_clock;
  gulong     align_handler;
  guint      align_attempts;
  guint      sort_key;
  gboolean   dates_changed;
  gboolean   sort_desc[3];   /* remembered per key, so switching back restores it */

  gboolean loaded;
  gint64   retry_after;
};

/*
 * Sort keys.
 *
 * ADDED merges device like dates with collection-v2 dates. Original position
 * is the stable tiebreaker; undated legacy entries stay behind dated likes.
 */
enum {
  SORT_ADDED = 0,
  SORT_LENGTH,
  SORT_ALPHA,
  N_SORT_KEYS
};

static const gchar *const SORT_LABELS[N_SORT_KEYS] = {
  "Date added", "Length", "A\u2013Z"
};

G_DEFINE_FINAL_TYPE (SpotifyGtkLikedSongsPage, spotifygtk_liked_songs_page, GTK_TYPE_BOX)

enum { TRACK_ACTIVATED, LOADING_CHANGED, N_SIGNALS };
static guint signals[N_SIGNALS];

typedef struct {
  GWeakRef page;
  guint    generation;
} LikedLoad;

static void
set_loading (SpotifyGtkLikedSongsPage *self, gboolean loading)
{
  loading = !!loading;
  if (self->loading == loading)
    return;
  self->loading = loading;
  g_signal_emit (self, signals[LOADING_CHANGED], 0, loading);
}

static void
on_track_activated (SpotifyGtkTrackList *list, gpointer track, gpointer user_data)
{
  SpotifyGtkLikedSongsPage *self = user_data;
  g_signal_emit (self, signals[TRACK_ACTIVATED], 0, track);
  (void) list;
}

/* A track matches when every whitespace-separated term of the (casefolded)
 * query appears somewhere in its title, artists or album. The filter is local:
 * it narrows the already-loaded collection, so it is instant and works offline
 * of the catalog. */
static gboolean
track_matches (SpotifyGtkLikedSongsPage *self,
               SpotifyGtkTrackItem *t, const gchar *const *terms)
{
  const gchar *hay_cf = self->haystacks ? g_hash_table_lookup (self->haystacks, t) : NULL;
  if (!hay_cf)
    return FALSE;

  for (guint i = 0; terms[i]; i++)
    if (!strstr (hay_cf, terms[i]))    /* an empty term matches, which is fine */
      return FALSE;
  return TRUE;
}

/* These derived indexes are deliberately lazy. Most sessions never filter or
 * choose A-Z, so eagerly allocating two more strings for all ~5,000 tracks
 * permanently raised the page's idle footprint for work the user did not ask
 * for. */
static void
clear_track_indexes (SpotifyGtkLikedSongsPage *self)
{
  g_clear_pointer (&self->haystacks, g_hash_table_unref);
  g_clear_pointer (&self->collate_keys, g_hash_table_unref);
}

static void
index_one_track (SpotifyGtkLikedSongsPage *self, SpotifyGtkTrackItem *item)
{
  const SpotifyNativeTrack *t = spotifygtk_track_item_get_track (item);
  if (self->haystacks && !g_hash_table_contains (self->haystacks, item)) {
    g_autofree gchar *hay = g_strdup_printf ("%s\t%s\t%s",
      t->name ? t->name : "", t->artists ? t->artists : "", t->album ? t->album : "");
    g_hash_table_insert (self->haystacks, item, g_utf8_casefold (hay, -1));
  }
  if (self->collate_keys && !g_hash_table_contains (self->collate_keys, item))
    g_hash_table_insert (self->collate_keys, item,
                         g_utf8_collate_key (t->name ? t->name : "", -1));
}

static void
ensure_index (SpotifyGtkLikedSongsPage *self, GHashTable **index)
{
  if (*index) return;
  *index = g_hash_table_new_full (NULL, NULL, NULL, g_free);
  for (guint i = 0; i < self->all_tracks->len; i++)
    index_one_track (self, self->all_tracks->pdata[i]);
}

/* Resolve keys once per item, outside the sort comparator. */
typedef struct {
  SpotifyGtkTrackItem *item;
  guint index;
  gint64 value;
  const gchar *key;
} SortRow;

static SortRow
sort_row (SpotifyGtkLikedSongsPage *self, SpotifyGtkTrackItem *item, guint index)
{
  const SpotifyNativeTrack *track = spotifygtk_track_item_get_track (item);
  SortRow row = { .item = item, .index = index };
  if (self->sort_key == SORT_ALPHA)
    row.key = g_hash_table_lookup (self->collate_keys, item);
  else if (self->sort_key == SORT_LENGTH)
    row.value = track->duration_ms;
  else {
    const gint64 *date = g_hash_table_lookup (self->liked_dates, track->uri);
    row.value = date ? *date : track->liked_at;
  }
  return row;
}

static gint
compare_rows (gconstpointer a, gconstpointer b, gpointer user_data)
{
  const SortRow *ra = a, *rb = b;
  SpotifyGtkLikedSongsPage *self = user_data;
  gint cmp = self->sort_key == SORT_ALPHA ? g_strcmp0 (ra->key, rb->key)
    : (ra->value > rb->value) - (ra->value < rb->value);
  if (!cmp)
    return (ra->index > rb->index) - (ra->index < rb->index);
  if (self->sort_key == SORT_ADDED) cmp = -cmp;
  return self->sort_desc[self->sort_key] ? -cmp : cmp;
}

static void
rebuild_sorted (SpotifyGtkLikedSongsPage *self)
{
  g_clear_pointer (&self->sorted_tracks, g_ptr_array_unref);
  if (!self->all_tracks) return;
  if (self->sort_key == SORT_ALPHA)
    ensure_index (self, &self->collate_keys);

  guint n = self->all_tracks->len;
  self->sorted_tracks = g_ptr_array_sized_new (n);
  g_autofree SortRow *rows = g_new (SortRow, n);
  for (guint i = 0; i < n; i++)
    rows[i] = sort_row (self, self->all_tracks->pdata[i], i);
  if (n > 1) {
#if GLIB_CHECK_VERSION(2, 82, 0)
    g_sort_array (rows, n, sizeof *rows, compare_rows, self);
#else
    g_qsort_with_data (rows, n, sizeof *rows, compare_rows, self);
#endif
  }
  for (guint i = 0; i < n; i++)
    g_ptr_array_add (self->sorted_tracks, rows[i].item);
}

/* Coalesce alignment measurements without sampling partially allocated rows. */
static void
cancel_sort_alignment (SpotifyGtkLikedSongsPage *self)
{
  if (self->align_clock && self->align_handler)
    g_signal_handler_disconnect (self->align_clock, self->align_handler);
  self->align_handler = 0;
  g_clear_object (&self->align_clock);
}

static void
align_sort_controls (GdkFrameClock *clock, gpointer data)
{
  SpotifyGtkLikedSongsPage *self = data;
  (void) clock;
  gdouble inset = 0;
  if (spotifygtk_track_list_duration_inset (self->list, &inset)) {
    gint margin = MAX (0, (gint) (inset + 0.5));
    if (gtk_widget_get_margin_end (self->controls) != margin)
      gtk_widget_set_margin_end (self->controls, margin);
    cancel_sort_alignment (self);
    return;
  }
  /* Empty/error pages must not keep a frame clock running. A later model
   * replacement or map retries after the virtualized rows have allocated. */
  if (++self->align_attempts >= 3)
    cancel_sort_alignment (self);
  else
    gtk_widget_queue_draw (GTK_WIDGET (self));
}

static void
queue_sort_alignment (SpotifyGtkLikedSongsPage *self)
{
  if (self->align_handler || !gtk_widget_get_mapped (GTK_WIDGET (self)))
    return;
  GdkFrameClock *clock = gtk_widget_get_frame_clock (GTK_WIDGET (self));
  if (!clock) return;
  self->align_attempts = 0;
  /* Tick callbacks run in UPDATE, before recycled rows receive their new
   * allocation. A stale row edge becomes a page-sized margin and feeds back
   * into the window's minimum width. Read only after the frame was laid out. */
  self->align_clock = g_object_ref (clock);
  self->align_handler = g_signal_connect (clock, "after-paint",
                                         G_CALLBACK (align_sort_controls), self);
  gtk_widget_queue_draw (GTK_WIDGET (self));
}

static void
on_liked_page_map (GtkWidget *widget, gpointer data)
{
  (void) data;
  queue_sort_alignment (SPOTIFYGTK_LIKED_SONGS_PAGE (widget));
}

static void
on_liked_page_unmap (GtkWidget *widget, gpointer data)
{
  (void) data;
  SpotifyGtkLikedSongsPage *self = SPOTIFYGTK_LIKED_SONGS_PAGE (widget);
  cancel_sort_alignment (self);
}

static void
apply_filter (SpotifyGtkLikedSongsPage *self)
{
  if (!self->all_tracks)
    return;

  const gchar *query = gtk_editable_get_text (GTK_EDITABLE (self->filter_entry));

  if (!self->sorted_tracks)
    rebuild_sorted (self);

  if (!query || !*query) {
    spotifygtk_track_list_set_items (self->list, self->sorted_tracks);
    if (self->sorted_tracks->len == 0)
      spotifygtk_track_list_set_status (self->list, "No liked songs yet.");
    queue_sort_alignment (self);
    return;
  }

  ensure_index (self, &self->haystacks);
  g_autofree gchar *cf = g_utf8_casefold (query, -1);
  g_auto(GStrv) terms = g_strsplit (cf, " ", -1);

  /* The model refs the matching items without copying their metadata. */
  g_autoptr(GPtrArray) filtered = g_ptr_array_new ();
  for (guint i = 0; i < self->sorted_tracks->len; i++) {
    SpotifyGtkTrackItem *t = self->sorted_tracks->pdata[i];
    if (track_matches (self, t, (const gchar *const *) terms))
      g_ptr_array_add (filtered, t);
  }

  /* Already in sort order: filtering a sorted list preserves it. */
  spotifygtk_track_list_set_items (self->list, filtered);
  if (filtered->len == 0)
    spotifygtk_track_list_set_status (self->list, "No matches.");
  queue_sort_alignment (self);
}

/* Show the direction on the active button only. The inactive ones carry no
 * arrow, so the row reads as "sorted by this, that way round" at a glance
 * rather than as three independent controls. */
static void
refresh_sort_labels (SpotifyGtkLikedSongsPage *self)
{
  for (guint i = 0; i < N_SORT_KEYS; i++) {
    if (i == self->sort_key) {
      g_autofree gchar *text =
        g_strdup_printf ("%s %s", SORT_LABELS[i],
                         self->sort_desc[i] ? "\u2193" : "\u2191");
      gtk_button_set_label (GTK_BUTTON (self->sort_buttons[i]), text);
    } else {
      gtk_button_set_label (GTK_BUTTON (self->sort_buttons[i]), SORT_LABELS[i]);
    }
    gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (self->sort_buttons[i]),
                                  i == self->sort_key);
  }
}

static void
on_sort_clicked (GtkButton *button, gpointer user_data)
{
  SpotifyGtkLikedSongsPage *self = user_data;
  guint which = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (button), "sort-key"));

  /* Clicking the active key flips it; clicking another switches to it and
   * keeps whichever direction that key was last left in. */
  if (which == self->sort_key)
    self->sort_desc[which] = !self->sort_desc[which];
  else
    self->sort_key = which;

  refresh_sort_labels (self);
  rebuild_sorted (self);
  apply_filter (self);
}

static void
on_filter_changed (GtkSearchEntry *entry, gpointer user_data)
{
  apply_filter (user_data);
  (void) entry;
}

void
spotifygtk_liked_songs_page_show_recent (SpotifyGtkLikedSongsPage *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_LIKED_SONGS_PAGE (self));
  self->sort_key = SORT_ADDED;
  self->sort_desc[SORT_ADDED] = FALSE;
  gtk_editable_set_text (GTK_EDITABLE (self->filter_entry), "");
  refresh_sort_labels (self);
  rebuild_sorted (self);
  apply_filter (self);
}

static void
on_tracks_loaded (GObject *source, GAsyncResult *result, gpointer user_data)
{
  SpotifyNativeSession *session = SPOTIFYGTK_NATIVE_SESSION (source);
  LikedLoad            *cl      = user_data;
  g_autoptr(GError)     err     = NULL;

  g_autoptr(SpotifyGtkLikedSongsPage) self = g_weak_ref_get (&cl->page);
  guint generation = cl->generation;
  g_weak_ref_clear (&cl->page);
  g_free (cl);

  g_autoptr(GPtrArray) tracks =
    spotifygtk_native_session_load_tracks_finish (session, result, &err);
  spotifygtk_runtime_schedule_heap_trim ();

  if (!self)
    return;
  if (generation != self->generation)
    return;

  g_clear_object (&self->in_flight);
  set_loading (self, FALSE);

  if (!tracks) {
    if (g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      return;
    g_autofree gchar *msg = g_strdup_printf ("Couldn't load liked songs: %s", err->message);
    if (!self->all_tracks || self->all_tracks->len == 0)
      spotifygtk_track_list_set_status (self->list, msg);
    self->retry_after = g_get_monotonic_time () + RETRY_COOLDOWN_US;
    return;
  }

  self->retry_after = 0;

  /* Held across the rebuild below so rows this listing has not caught up on can
   * be carried over. See the carry-over loop. */
  g_autoptr(GPtrArray) previous = self->all_tracks;
  self->all_tracks = NULL;

  /*
   * Drop anything the liked set says is not liked. NULL until the read has
   * completed, so an empty set here means nothing is liked rather than nothing
   * is known -- which matters, because unliking the last track is precisely
   * when a stale refetch would put it back.
   */
  {
    GPtrArray *kept = g_ptr_array_new_full (tracks->len, g_object_unref);
    g_autoptr(GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);
    guint dropped = spotifygtk_catalog_tracks_filter (tracks, self->liked_filter);
    for (guint i = 0; previous && i < tracks->len; i++) {
      SpotifyNativeTrack *t = tracks->pdata[i];
      if (!t || !t->uri) continue;
      g_hash_table_add (seen, t->uri);
    }
    if (dropped)
      g_message ("liked-page: dropped %u stale row(s) the collection no longer lists",
                 dropped);

    /*
     * The mirror image of that drop: keep rows this listing has not caught up
     * on yet.
     *
     * A track liked a moment ago is in the liked set immediately but reaches
     * the listing service later, and the listing may also be served from the
     * session's cache, which predates the write entirely. Without this, a
     * just-liked row appeared, survived until the user navigated away, and
     * then vanished on the way back -- which reads as the like having failed.
     *
     * Guarded by the liked set, so this can only reinstate something still
     * genuinely liked; once the listing catches up the row is already in
     * `seen` and this does nothing.
     */
    guint carried = 0;
    for (guint i = 0; previous && i < previous->len; i++) {
      const SpotifyNativeTrack *t = spotifygtk_track_item_get_track (previous->pdata[i]);
      if (!t || !t->uri)
        continue;
      if (g_hash_table_contains (seen, t->uri))
        continue;
      /* Device favorites are independent of Spotify membership. Preserve
       * them even when metadata arrives before that membership is known. */
      gboolean liked = self->liked_filter
        ? g_hash_table_contains (self->liked_filter, t->uri)
        : g_str_has_prefix (t->uri, "local:track:");
      if (!liked)
        continue;
      /* Preserve newest-first order ahead of the server rows. */
      g_ptr_array_add (kept, g_object_ref (previous->pdata[i]));
      carried++;
    }
    if (carried)
      g_message ("liked-page: carried over %u row(s) the listing has not caught up on",
                 carried);

    for (guint i = 0; i < tracks->len; i++) {
      SpotifyNativeTrack *track = tracks->pdata[i];
      if (!track || !track->uri) continue;
      g_ptr_array_add (kept, spotifygtk_track_item_new_take (g_steal_pointer (&tracks->pdata[i])));
    }
    self->all_tracks = kept;
  }
  /* Both derived from the tracks, so they are built here and not touched again
   * until the collection reloads. */
  clear_track_indexes (self);
  rebuild_sorted (self);
  apply_filter (self);   /* honours whatever is already typed (usually nothing) */

  g_message ("liked-page: loaded %u row(s); membership=%s",
             self->all_tracks->len, self->liked_filter ? "complete" : "pending");
  self->loaded = TRUE;
}

static void
spotifygtk_liked_songs_page_dispose (GObject *object)
{
  SpotifyGtkLikedSongsPage *self = SPOTIFYGTK_LIKED_SONGS_PAGE (object);

  on_liked_page_unmap (GTK_WIDGET (self), NULL);
  if (self->in_flight)
    g_cancellable_cancel (self->in_flight);
  g_clear_object (&self->in_flight);
  g_clear_object (&self->session);
  /* Detach the rows before releasing the page's source collection. */
  spotifygtk_track_list_clear (self->list);
  g_clear_pointer (&self->all_tracks, g_ptr_array_unref);
  g_clear_pointer (&self->sorted_tracks, g_ptr_array_unref);
  g_clear_pointer (&self->haystacks, g_hash_table_unref);
  g_clear_pointer (&self->collate_keys, g_hash_table_unref);
  g_clear_pointer (&self->liked_dates, g_hash_table_unref);
  g_clear_pointer (&self->dates_key, g_free);

  G_OBJECT_CLASS (spotifygtk_liked_songs_page_parent_class)->dispose (object);
}

static void
spotifygtk_liked_songs_page_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  SpotifyGtkLikedSongsPage *self = SPOTIFYGTK_LIKED_SONGS_PAGE (widget);
  spotifygtk_snapshot_header_transparency (widget, GTK_WIDGET (self->list), self->list, snapshot);
}

static void
spotifygtk_liked_songs_page_class_init (SpotifyGtkLikedSongsPageClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->dispose = spotifygtk_liked_songs_page_dispose;
  GTK_WIDGET_CLASS (klass)->snapshot = spotifygtk_liked_songs_page_snapshot;

  signals[TRACK_ACTIVATED] = g_signal_new ("track-activated",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_POINTER);
  signals[LOADING_CHANGED] = g_signal_new ("loading-changed",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_BOOLEAN);
}

static void
spotifygtk_liked_songs_page_init (SpotifyGtkLikedSongsPage *self)
{
  self->liked_dates = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  gtk_orientable_set_orientation (GTK_ORIENTABLE (self), GTK_ORIENTATION_VERTICAL);
  gtk_box_set_spacing (GTK_BOX (self), 12);
  gtk_widget_set_margin_start (GTK_WIDGET (self), SPOTIFYGTK_TRACK_GUTTER_START);
  gtk_widget_set_margin_end (GTK_WIDGET (self), SPOTIFYGTK_TRACK_GUTTER_END);
  gtk_widget_set_margin_top (GTK_WIDGET (self), 24);
  /*
   * No bottom margin. It reads as a band of dead page above the playback bar
   * -- and worse, it shrinks the scroller's viewport, so the last row is cut
   * wherever that new edge falls and there is nothing further to scroll to.
   * The Library page sets none, which is why albums never showed either.
   */
  gtk_widget_set_hexpand (GTK_WIDGET (self), TRUE);
  gtk_widget_set_vexpand (GTK_WIDGET (self), TRUE);

  GtkWidget *title = gtk_label_new ("Liked Songs");
  gtk_widget_add_css_class (title, "title-text");
  gtk_label_set_xalign (GTK_LABEL (title), 0.0);
  gtk_box_append (GTK_BOX (self), title);

  /* Local filter over the loaded collection — narrows what's shown, does not
   * hit the catalog. */
  self->filter_entry = GTK_SEARCH_ENTRY (gtk_search_entry_new ());
  gtk_search_entry_set_placeholder_text (self->filter_entry, "Filter liked songs");
  gtk_widget_set_halign (GTK_WIDGET (self->filter_entry), GTK_ALIGN_START);
  gtk_widget_set_valign (GTK_WIDGET (self->filter_entry), GTK_ALIGN_CENTER);
  gtk_widget_set_size_request (GTK_WIDGET (self->filter_entry), 340, -1);
  g_signal_connect (self->filter_entry, "search-changed",
                    G_CALLBACK (on_filter_changed), self);

  /*
   * Filter on the left, sort on the right, one row.
   *
   * A "linked" box of toggle buttons is the stock GTK/libadwaita idiom for a
   * mutually exclusive set -- it renders as one segmented control using the
   * theme's own styling, so it inherits whatever the rest of the app is
   * wearing instead of introducing a look of its own.
   */
  GtkWidget *controls = adw_wrap_box_new ();
  adw_wrap_box_set_child_spacing (ADW_WRAP_BOX (controls), 12);
  adw_wrap_box_set_line_spacing (ADW_WRAP_BOX (controls), 8);
  self->controls = controls;
  gtk_widget_set_margin_bottom (controls, 4);
  gtk_widget_set_hexpand (GTK_WIDGET (self->filter_entry), TRUE);
  adw_wrap_box_append (ADW_WRAP_BOX (controls), GTK_WIDGET (self->filter_entry));
  GtkWidget *sort_controls = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_set_hexpand (sort_controls, TRUE);
  gtk_widget_set_halign (sort_controls, GTK_ALIGN_END);

  GtkWidget *sort_caption = gtk_label_new ("Sort by");
  gtk_widget_add_css_class (sort_caption, "dim-text");
  gtk_widget_set_valign (sort_caption, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (sort_controls), sort_caption);

  GtkWidget *sort_group = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (sort_group, "linked");
  gtk_widget_set_valign (sort_group, GTK_ALIGN_CENTER);

  for (guint i = 0; i < N_SORT_KEYS; i++) {
    GtkWidget *b = gtk_toggle_button_new_with_label (SORT_LABELS[i]);
    gtk_widget_add_css_class (b, "flat");
    g_object_set_data (G_OBJECT (b), "sort-key", GUINT_TO_POINTER (i));
    g_signal_connect (b, "clicked", G_CALLBACK (on_sort_clicked), self);
    gtk_box_append (GTK_BOX (sort_group), b);
    self->sort_buttons[i] = b;
  }
  gtk_box_append (GTK_BOX (sort_controls), sort_group);
  adw_wrap_box_append (ADW_WRAP_BOX (controls), sort_controls);
  gtk_box_append (GTK_BOX (self), controls);

  /* Newest first is what the collection already arrives as, so the default
   * state describes the list rather than re-ordering it on load. */
  self->sort_key        = SORT_ADDED;
  self->sort_desc[SORT_ADDED] = FALSE;
  refresh_sort_labels (self);

  self->list = spotifygtk_track_list_new ();
  gtk_widget_add_css_class (GTK_WIDGET (spotifygtk_track_list_get_scroller (self->list)),
                            "glass-scroller");

  /* This page IS the liked set, so a heart on every row is noise -- see
   * spotifygtk_track_list_set_show_like(). */
  spotifygtk_track_list_set_show_like (self->list, FALSE);
  spotifygtk_track_list_set_numbered (self->list, TRUE);
  g_signal_connect (self->list, "track-activated", G_CALLBACK (on_track_activated), self);
  gtk_box_append (GTK_BOX (self), GTK_WIDGET (self->list));
  g_signal_connect (self, "map", G_CALLBACK (on_liked_page_map), NULL);
  g_signal_connect (self, "unmap", G_CALLBACK (on_liked_page_unmap), NULL);
}

SpotifyGtkLikedSongsPage *
spotifygtk_liked_songs_page_new (void)
{
  return g_object_new (SPOTIFYGTK_TYPE_LIKED_SONGS_PAGE, NULL);
}

void
spotifygtk_liked_songs_page_set_session (SpotifyGtkLikedSongsPage *self,
                                         SpotifyNativeSession     *session)
{
  g_return_if_fail (SPOTIFYGTK_IS_LIKED_SONGS_PAGE (self));

  if (self->session == session)
    return;

  self->generation++;
  if (self->in_flight)
    g_cancellable_cancel (self->in_flight);
  g_clear_object (&self->in_flight);
  set_loading (self, FALSE);
  g_clear_object (&self->session);
  self->session = session ? g_object_ref (session) : NULL;
  if (session) {
    g_autofree gchar *user = spotifygtk_native_session_dup_username (session);
    g_autofree gchar *key = user ? g_strdup_printf ("liked-dates:%s", user) : NULL;
    if (g_strcmp0 (key, self->dates_key) != 0) {
      g_hash_table_remove_all (self->liked_dates);
      g_free (self->dates_key);
      self->dates_key = g_strdup (key);
      g_autoptr(GBytes) bytes = key ? spotifygtk_catalog_cache_get (key, 7 * 86400) : NULL;
      if (bytes && g_bytes_get_size (bytes) <= 2 * 1024 * 1024) {
        g_autoptr(GVariant) data = g_variant_ref_sink (
          g_variant_new_from_bytes (G_VARIANT_TYPE ("a(sx)"), bytes, FALSE));
        if (g_variant_is_normal_form (data) &&
            g_variant_n_children (data) <= LIKED_SONGS_LIMIT) {
          GVariantIter iter; const gchar *uri; gint64 date;
          g_variant_iter_init (&iter, data);
          while (g_variant_iter_loop (&iter, "(&sx)", &uri, &date)) {
            if (!g_str_has_prefix (uri, "spotify:track:") || strlen (uri) > 128 || date <= 0) continue;
            gint64 *copy = g_new (gint64, 1); *copy = date;
            g_hash_table_replace (self->liked_dates, g_strdup (uri), copy);
          }
        }
      }
    }
  }

  /* A newly-ready session is exactly what fixes an earlier failure. */
  self->loaded = FALSE;
  self->retry_after = 0;
}

/*
 * Force the next refresh to refetch.
 *
 * refresh() deliberately no-ops once the page holds data, so visiting it
 * repeatedly does not re-download the collection. That is right for
 * navigation and wrong after a like: the page kept showing the set as it was
 * at sign-in, and only a restart revealed a track added since.
 */

/*
 * The set of URIs actually liked, owned by the window and borrowed here.
 *
 * This page is populated from /context-resolve, which lags collection v2 by
 * around a second after a write -- long enough that a refetch triggered by the
 * change event returns the track that was just removed and puts the row back.
 * That is the "it vanishes then reappears" flicker.
 *
 * Filtering the fetched list through the set fixes it at the source rather
 * than by delaying the refetch, which would only make the race less likely.
 * The set comes from collection v2, is updated the moment the user acts, and
 * is never behind.
 *
 * Removal only: a track liked elsewhere is in the set but has no metadata here
 * yet, and appears on the next fetch.
 */
void
spotifygtk_liked_songs_page_set_liked_filter (SpotifyGtkLikedSongsPage *self,
                                              GHashTable *liked_uris)
{
  g_return_if_fail (SPOTIFYGTK_IS_LIKED_SONGS_PAGE (self));
  self->liked_filter = liked_uris;
  /* Metadata and membership arrive independently. If metadata won the race,
   * reconcile the retained snapshot now instead of leaving loaded=TRUE on a
   * stale or prematurely emptied page until the next app restart. */
  /* Reconcile removals in place: rebuilding the whole model discards GTK's
   * current item anchor even when only one liked song disappeared. */
  if (self->all_tracks && liked_uris)
    for (guint i = self->all_tracks->len; i > 0; i--) {
      const SpotifyNativeTrack *track = spotifygtk_track_item_get_track (self->all_tracks->pdata[i - 1]);
      if (!g_hash_table_contains (liked_uris, track->uri)) {
        g_autofree gchar *uri = g_strdup (track->uri);
        spotifygtk_liked_songs_page_remove_track (self, uri);
      }
    }
}

void
spotifygtk_liked_songs_page_invalidate (SpotifyGtkLikedSongsPage *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_LIKED_SONGS_PAGE (self));
  self->loaded      = FALSE;
  self->retry_after = 0;

  /*
   * Drop the session's cached listing too, or this promises a refetch it
   * cannot deliver: the collection is cached for the life of the session, so
   * the "refetch" was served from memory and returned the same set as before.
   * Marking the page stale then achieved nothing at all.
   */
  if (self->session) {
    g_autofree gchar *uri =
      spotifygtk_native_session_dup_collection_uri (self->session);
    if (uri)
      spotifygtk_native_session_invalidate_context (self->session, uri);
  }
}

/* Merge one collection page, then save/reorder only after pagination finishes. */
void
spotifygtk_liked_songs_page_update_dates (SpotifyGtkLikedSongsPage *self,
                                         GHashTable *dates, gboolean complete)
{
  g_return_if_fail (SPOTIFYGTK_IS_LIKED_SONGS_PAGE (self));
  gboolean changed = FALSE;
  GHashTableIter iter; gpointer uri, value;
  g_hash_table_iter_init (&iter, dates);
  while (g_hash_table_iter_next (&iter, &uri, &value)) {
    gint64 date = *(gint64 *) value;
    if (date <= 0 || !g_str_has_prefix (uri, "spotify:track:") || strlen (uri) > 128) continue;
    if (!g_hash_table_contains (self->liked_dates, uri) &&
        g_hash_table_size (self->liked_dates) >= LIKED_SONGS_LIMIT) continue;
    const gint64 *previous = g_hash_table_lookup (self->liked_dates, uri);
    if (previous && *previous == date) continue;
    changed = TRUE;
    gint64 *copy = g_new (gint64, 1); *copy = date;
    g_hash_table_replace (self->liked_dates, g_strdup (uri), copy);
  }
  self->dates_changed |= changed;
  if (complete && self->dates_key) {
    GVariantBuilder b; g_variant_builder_init (&b, G_VARIANT_TYPE ("a(sx)"));
    g_hash_table_iter_init (&iter, self->liked_dates);
    while (g_hash_table_iter_next (&iter, &uri, &value))
      g_variant_builder_add (&b, "(sx)", (gchar *) uri, *(gint64 *) value);
    g_autoptr(GVariant) data = g_variant_ref_sink (g_variant_builder_end (&b));
    g_autoptr(GBytes) bytes = g_variant_get_data_as_bytes (data);
    spotifygtk_catalog_cache_put (self->dates_key, bytes, spotifygtk_catalog_cache_epoch ());
  }
  if (complete && self->dates_changed && self->all_tracks && self->sort_key == SORT_ADDED) {
    rebuild_sorted (self);
    apply_filter (self);
  }
  if (complete) self->dates_changed = FALSE;
}

/* Position in the filtered, sorted list, or -1 when the filter hides it. */
static gint
visible_index_of (SpotifyGtkLikedSongsPage *self, SpotifyGtkTrackItem *target)
{
  if (!self->sorted_tracks)
    return -1;

  const gchar *query     = gtk_editable_get_text (GTK_EDITABLE (self->filter_entry));
  gboolean     filtering = query && *query;
  g_autofree gchar *cf   = filtering ? g_utf8_casefold (query, -1) : NULL;
  g_auto(GStrv) terms    = filtering ? g_strsplit (cf, " ", -1) : NULL;

  gint visible = 0;
  for (guint i = 0; i < self->sorted_tracks->len; i++) {
    SpotifyGtkTrackItem *t = self->sorted_tracks->pdata[i];
    if (filtering && !track_matches (self, t, (const gchar *const *) terms))
      continue;
    if (t == target)
      return visible;
    visible++;
  }
  return -1;
}

static gint
find_track_index (SpotifyGtkLikedSongsPage *self, const gchar *uri)
{
  if (!self->all_tracks || !uri)
    return -1;
  for (guint i = 0; i < self->all_tracks->len; i++) {
    const SpotifyNativeTrack *t = spotifygtk_track_item_get_track (self->all_tracks->pdata[i]);
    if (t && t->uri && g_strcmp0 (t->uri, uri) == 0)
      return (gint) i;
  }
  return -1;
}

void
spotifygtk_liked_songs_page_add_track (SpotifyGtkLikedSongsPage *self,
                                       const SpotifyNativeTrack *track)
{
  g_return_if_fail (SPOTIFYGTK_IS_LIKED_SONGS_PAGE (self));
  g_return_if_fail (track != NULL && track->uri != NULL);

  /* Device-only favorites must appear even without a Spotify session. The
   * server's rows are merged into this owned array when they arrive. */
  if (!self->all_tracks)
    self->all_tracks = g_ptr_array_new_with_free_func (g_object_unref);
  if (find_track_index (self, track->uri) >= 0)
    return;

  /* Nothing to draw. A caller that has only a uri can still write the
   * collection, but inserting the row here would put "Unknown track" on the
   * page; the next refetch brings it in with its metadata. */
  if (!track->name || !*track->name)
    return;

  /* Optimistic new likes get today's date; seeded local favorites retain
   * their persisted date (or zero for undated legacy data). */
  SpotifyNativeTrack copy = *track;
  if (copy.section_title) copy.section_title = copy.section_detail = NULL;
  if (!g_str_has_prefix (copy.uri, "local:")) {
    const gint64 *known = g_hash_table_lookup (self->liked_dates, copy.uri);
    copy.liked_at = track->liked_at > 0 ? track->liked_at : known
      ? *known : g_get_real_time () / G_USEC_PER_SEC;
    if (known || g_hash_table_size (self->liked_dates) < LIKED_SONGS_LIMIT) {
      gint64 *date = g_new (gint64, 1);
      *date = copy.liked_at;
      g_hash_table_replace (self->liked_dates, g_strdup (copy.uri), date);
    }
  }
  SpotifyGtkTrackItem *item = spotifygtk_track_item_new (&copy, 0);
  g_ptr_array_insert (self->all_tracks, 0, item);
  index_one_track (self, item);

  if (!self->sorted_tracks)
    rebuild_sorted (self);
  else if (self->dates_changed && self->sort_key == SORT_ADDED) {
    /* Pending date updates can reorder existing rows as well. */
    rebuild_sorted (self);
    apply_filter (self);
    return;
  } else {
    /* New likes precede existing ties in source order. Find their position
     * without sorting the entire collection again. */
    SortRow added = sort_row (self, item, 0);
    guint lo = 0, hi = self->sorted_tracks->len;
    while (lo < hi) {
      guint mid = lo + (hi - lo) / 2;
      SortRow other = sort_row (self, self->sorted_tracks->pdata[mid], 1);
      if (compare_rows (&added, &other, self) > 0) lo = mid + 1;
      else hi = mid;
    }
    g_ptr_array_insert (self->sorted_tracks, lo, item);
  }

  /* Then splice in just its row. A full apply_filter() here would rebuild
   * every row and lose the scroll position. -1 means the filter hides it, in
   * which case there is no row to add. */
  gint at = visible_index_of (self, item);
  if (at >= 0)
    spotifygtk_track_list_insert_item (self->list, (guint) at, item);
}

void
spotifygtk_liked_songs_page_remove_track (SpotifyGtkLikedSongsPage *self,
                                          const gchar *uri)
{
  g_return_if_fail (SPOTIFYGTK_IS_LIKED_SONGS_PAGE (self));
  g_return_if_fail (uri != NULL);

  if (!self->all_tracks)   /* see add_track() on why this is not `loaded` */
    return;

  gint at = find_track_index (self, uri);
  if (at < 0)
    return;

  SpotifyGtkTrackItem *t = self->all_tracks->pdata[at];

  /* Before anything is torn down: the lookup needs the sort order and the
   * indexes still intact, both of which are about to change. */
  gint visible = visible_index_of (self, t);

  /* remove(), not remove_fast(): the fast one swaps the last element into the
   * hole, which would silently scramble the sort order. Borrowed pointers, so
   * nothing is freed here. */
  if (self->sorted_tracks)
    g_ptr_array_remove (self->sorted_tracks, t);

  /* Index entries are keyed by the track pointer, which the removal frees. */
  if (self->haystacks)    g_hash_table_remove (self->haystacks, t);
  if (self->collate_keys) g_hash_table_remove (self->collate_keys, t);

  /* Remove the visible entry before releasing the page's source track. GTK
   * may retain the old item for focus; its metadata remains independently owned. */
  if (visible >= 0)
    spotifygtk_track_list_remove_native_track (self->list, (guint) visible);
  g_ptr_array_remove_index (self->all_tracks, at);

  /* Emptied by that removal: apply_filter is what knows which message to show,
   * and rebuilding nothing costs nothing. */
  if (self->sorted_tracks && self->sorted_tracks->len == 0)
    apply_filter (self);
}

void
spotifygtk_liked_songs_page_refresh (SpotifyGtkLikedSongsPage *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_LIKED_SONGS_PAGE (self));

  if (self->loaded || self->in_flight)
    return;
  if (self->retry_after && g_get_monotonic_time () < self->retry_after)
    return;

  if (!self->session ||
      spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY) {
    spotifygtk_track_list_set_status (self->list,
      self->all_tracks && self->all_tracks->len ? NULL : "No liked songs yet.");
    return;
  }

  g_autofree gchar *uri = spotifygtk_native_session_dup_collection_uri (self->session);
  if (!uri) {
    spotifygtk_track_list_set_status (self->list, "Username not resolved yet.");
    return;
  }

  spotifygtk_track_list_set_status (self->list, NULL);
  set_loading (self, TRUE);

  self->in_flight = g_cancellable_new ();

  LikedLoad *cl = g_new0 (LikedLoad, 1);
  g_weak_ref_init (&cl->page, self);
  cl->generation = self->generation;

  spotifygtk_native_session_load_tracks (self->session, uri, LIKED_SONGS_LIMIT,
                                         self->in_flight, on_tracks_loaded, cl);
}

void
spotifygtk_liked_songs_page_set_playing_uri (SpotifyGtkLikedSongsPage *self, const gchar *uri, gboolean playing)
{
  g_return_if_fail (SPOTIFYGTK_IS_LIKED_SONGS_PAGE (self));
  spotifygtk_track_list_set_playing_uri (self->list, uri, playing);
}

SpotifyGtkTrackList *
spotifygtk_liked_songs_page_get_list (SpotifyGtkLikedSongsPage *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_LIKED_SONGS_PAGE (self), NULL);
  return self->list;
}
