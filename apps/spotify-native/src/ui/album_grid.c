/*
 * album_grid.c — A virtualised grid or shelf of album cards.
 *
 * The native stack has one catalog primitive: resolve a context URI to a flat
 * list of tracks. There is no categorised search and no album-listing
 * endpoint. But every SpotifyNativeTrack already carries the album it belongs
 * to — its uri, name and cover id — so the set of *distinct albums* present in
 * any resolved track list is real data we already hold, not something invented
 * to fill the page. This widget derives that set and shows it as cards.
 *
 * Clicking a card emits "album-activated" with the album URI, which the window
 * hands to the same /context-resolve path that "Go to Album" already uses — so
 * a card opens the real album, not a mock.
 *
 * WHY THIS IS VIRTUALISED (it was not, and that was a memory leak in effect)
 *
 * The first version built one real widget tree per album into a GtkFlowBox or
 * GtkBox. The Library page asks for every distinct album in a 1000-track
 * collection — several hundred cards — and each card's GtkImage holds its own
 * reference on the decoded cover texture. The cover cache is bounded (48
 * entries) but that bound frees nothing while a widget still references the
 * texture, so evicting simply handed ownership to the cards. At 180px a cover
 * is ~126 KB, so ~600 live cards pinned ~75 MB of texture that could never be
 * reclaimed, on top of ~3000 widgets. That is the memory that "kept piling up".
 *
 * Now the albums live in a GListStore and the view builds only the cards it can
 * actually show (plus a small buffer), recycling them as you scroll — the same
 * treatment track_list.c already had. unbind drops the texture reference, so
 * scrolled-away covers become reclaimable and the retained set is bounded by
 * the viewport rather than by the size of the collection.
 *
 * Two shapes from one widget: `wrap` TRUE is a GtkGridView (the Library grid);
 * FALSE is a horizontal GtkListView (a Home/Search shelf). Both sit in their
 * own GtkScrolledWindow, which is what gives the view a viewport to virtualise
 * against — without one it would be handed unbounded space and realise every
 * item, defeating the point.
 */

#include "album_grid.h"
#include "playback_indicator.h"
#include "content_filter.h"
#include "context_menu.h"
#include "cover_loader.h"
#include "smooth_scroll.h"
#include "widget_layout.h"
#include "spotify/track_meta.h"
#include <math.h>

#define CARD_ART_PX     176   /* on-screen card art size */
static gint
card_decode_px (GtkWidget *widget)
{
  gint scale = widget ? gtk_widget_get_scale_factor (widget) : 1;
  /* Decode for the physical pixels the card actually occupies. The old 2x
   * minimum made every 1x Library cover 352px: four times the pixels and GPU
   * upload bandwidth of its 176px allocation. A scrolling grid can introduce
   * dozens in one gesture, which pushed Vulkan into missed-vblank/30fps
   * cadence without adding visible detail at native scale. */
  return CARD_ART_PX * MAX (1, scale);
}
#define CARD_WIDTH      (CARD_ART_PX + 24)
#define CARD_TITLE_PX    24
#define CARD_SUBTITLE_PX 24
#define CARD_GAP_PX     8

/* A virtual grid must not derive row geometry from the text currently bound
 * to its recycled children. Even an absolute Pango line height can have
 * different extents when fallback fonts have different baselines. Give the
 * cover and each one-line caption their own fixed slot instead. Text remains
 * a normal GtkLabel, with ellipsization and accessibility intact. */
static void
card_column_measure (GtkWidget *widget, GtkOrientation orientation,
                     gint for_size, gint *minimum, gint *natural,
                     gint *minimum_baseline, gint *natural_baseline)
{
  *minimum = *natural = orientation == GTK_ORIENTATION_HORIZONTAL
    ? CARD_ART_PX
    : CARD_ART_PX + CARD_TITLE_PX + CARD_SUBTITLE_PX + 2 * CARD_GAP_PX;
  *minimum_baseline = *natural_baseline = -1;
  (void) widget; (void) for_size;
}

static void
card_column_allocate (GtkWidget *widget, gint width, gint height, gint baseline)
{
  const gint slots[] = {CARD_ART_PX, CARD_TITLE_PX, CARD_SUBTITLE_PX};
  GtkWidget *child = gtk_widget_get_first_child (widget);
  gint y = 0;
  for (guint i = 0; child && i < G_N_ELEMENTS (slots); i++) {
    gint minimum_width = 0, minimum_height = 0;
    gtk_widget_measure (child, GTK_ORIENTATION_HORIZONTAL, -1,
                        &minimum_width, NULL, NULL, NULL);
    /* The cell may stretch, but its image remains CARD_ART_PX wide. Allocate
     * captions and status overlays in that same centered image column. */
    gint child_width = MAX (CARD_ART_PX, minimum_width);
    spotifygtk_widget_measure_fit (child, GTK_ORIENTATION_VERTICAL, child_width,
                                    &minimum_height, NULL, NULL, NULL);
    graphene_point_t point = GRAPHENE_POINT_INIT ((width - child_width) / 2, y);
    gtk_widget_allocate (child, child_width, MAX (slots[i], minimum_height), -1,
                         gsk_transform_translate (NULL, &point));
    y += slots[i] + CARD_GAP_PX;
    child = gtk_widget_get_next_sibling (child);
  }
  (void) height; (void) baseline;
}

/* Vertical space a shelf card needs beyond the art itself: 8+8 box margins,
 * two 8px gaps, a title row and an artist row, plus the button's own padding
 * and a few pixels of clearance so the scrollbar underneath is not touching
 * the text. */
#define SHELF_TEXT_ALLOWANCE  96
/* Strip the horizontal scrollbar occupies below the cards. */
#define SHELF_BAR_ALLOWANCE   20

/* === One album in the model === */

#define SPOTIFYGTK_TYPE_ALBUM_ITEM (spotifygtk_album_item_get_type ())
G_DECLARE_FINAL_TYPE (SpotifyGtkAlbumItem, spotifygtk_album_item,
                      SPOTIFYGTK, ALBUM_ITEM, GObject)

struct _SpotifyGtkAlbumItem {
  GObject  parent_instance;
  gchar   *uri;
  gchar   *name;
  gchar   *artist;
  gchar   *cover_id;
  gchar   *search_terms;

  /* A card added URI-only, still waiting for its name and cover. See
   * spotifygtk_album_grid_add_pending_card(). */
  gboolean pending;
  gboolean resolving;   /* a request is out; do not ask again on every rebind */
};

G_DEFINE_FINAL_TYPE (SpotifyGtkAlbumItem, spotifygtk_album_item, G_TYPE_OBJECT)

static void
spotifygtk_album_item_finalize (GObject *object)
{
  SpotifyGtkAlbumItem *self = SPOTIFYGTK_ALBUM_ITEM (object);
  g_free (self->uri);
  g_free (self->name);
  g_free (self->artist);
  g_free (self->cover_id);
  g_free (self->search_terms);
  G_OBJECT_CLASS (spotifygtk_album_item_parent_class)->finalize (object);
}

static void
spotifygtk_album_item_class_init (SpotifyGtkAlbumItemClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = spotifygtk_album_item_finalize;
}

static void
spotifygtk_album_item_init (SpotifyGtkAlbumItem *self)
{
  (void) self;
}

static SpotifyGtkAlbumItem *
album_item_new (const gchar *uri, const gchar *name,
                const gchar *artist, const gchar *cover_id)
{
  SpotifyGtkAlbumItem *item = g_object_new (SPOTIFYGTK_TYPE_ALBUM_ITEM, NULL);
  item->uri      = g_strdup (uri);
  item->name     = g_strdup (name);
  item->artist   = g_strdup (artist);
  item->cover_id = g_strdup (cover_id);
  return item;
}

/* === The grid === */

struct _SpotifyGtkAlbumGrid {
  GtkBox parent_instance;

  GListStore *store;
  GtkCustomFilter *filter;
  gchar       *filter_text;
  gboolean    wrap;
  guint       geometry_idle;
  gboolean    full_card_shelf;
  gint        shelf_leading_inset;
  gboolean    home_style;
  gboolean    free_shelf_scroll;
  gint        shelf_width;
  gint        shelf_minimum;
  gint        shelf_row_minimum; /* style floor, independent of bound text */
  guint       shelf_columns;

  GtkWidget  *scroller;   /* borrowed: owned by the box */
  GtkWidget  *view;       /* borrowed: owned by the scroller */
  GWeakRef outer_viewport;
  GtkSelectionModel *outer_model;
  GtkListItemFactory *outer_factory;
  gboolean outer_suspended;
  gboolean outer_active;
  gdouble outer_saved_scroll;
  guint outer_restore_tick, outer_restore_attempts;

  /* Scroll settle detection, mirroring track_list. Without it a fling through
   * the grid fires a request for every card it passes -- each a 352px decode
   * roughly thirteen times the size of a row cover, so a few hundred of them
   * evict the entire cache and everything after misses. This is the page where
   * covers took seconds to appear after scrolling far. */
  GtkAdjustment *vadj;      /* borrowed */
  guint          settle_id;
  gint64         last_scroll_us;
  gboolean       scrolling;
  GHashTable   *playback_contexts;
  gboolean      playback_running;
  GPtrArray     *bound_cards;   /* borrowed GtkWidget*, live bindings */
  gboolean       window_valid;
  guint          window_first;  /* inclusive model positions */
  guint          window_last;   /* exclusive model positions */
  gboolean       trace;
  guint          trace_id;
  guint          trace_bind, trace_same_bind, trace_unbind, trace_reset;
  guint          trace_load, trace_release, trace_scroll, trace_reversal;
  gdouble        trace_value;
  gint           trace_direction;

  SpotifyGtkAlbumPinQuery pin_query;
  gpointer                pin_query_data;

};

G_DEFINE_FINAL_TYPE (SpotifyGtkAlbumGrid, spotifygtk_album_grid, GTK_TYPE_BOX)

enum { ALBUM_ACTIVATED, ALBUM_ADD_TO_LIKED, ALBUM_ADD_TO_QUEUE,
       ALBUM_TOGGLE_PIN, ALBUM_RENAME, PLAYLIST_ARTWORK, CARD_NEEDS_RESOLVE, N_SIGNALS };
static guint signals[N_SIGNALS];

#define GRID_SETTLE_MS 180

static void cancel_and_unref (gpointer data);
static void on_card_cover_loaded (GdkTexture *texture, gpointer user_data);
static gboolean card_near_viewport (SpotifyGtkAlbumGrid *self, GtkWidget *card);
static gboolean card_near_allocated_viewport (SpotifyGtkAlbumGrid *self,
                                               GtkWidget *card);
static gboolean on_grid_settled (gpointer user_data);

static gboolean
trace_grid (gpointer data)
{
  SpotifyGtkAlbumGrid *self = data;
  if (!gtk_widget_get_mapped (self->scroller) ||
      !(self->trace_scroll || self->trace_bind || self->trace_load))
    return G_SOURCE_CONTINUE;
  gint minima[4] = {G_MAXINT, G_MAXINT, G_MAXINT, G_MAXINT};
  gint maxima[4] = {0};
  guint painted = 0, hidden_sub = 0;
  for (guint i = 0; i < self->bound_cards->len; i++) {
    GtkWidget *card = g_ptr_array_index (self->bound_cards, i);
    GtkWidget *parts[] = {gtk_widget_get_parent (card),
      g_object_get_data (G_OBJECT (card), "art"),
      g_object_get_data (G_OBJECT (card), "title"),
      g_object_get_data (G_OBJECT (card), "sub")};
    painted += g_object_get_data (G_OBJECT (card), "cover-shown") != NULL;
    hidden_sub += !gtk_widget_get_visible (parts[3]);
    for (guint p = 0; p < G_N_ELEMENTS (parts); p++) {
      gint minimum, natural;
      spotifygtk_widget_measure_fit (parts[p], GTK_ORIENTATION_VERTICAL,
        MAX (1, gtk_widget_get_width (parts[p])), &minimum, &natural, NULL, NULL);
      minima[p] = MIN (minima[p], minimum);
      maxima[p] = MAX (maxima[p], minimum);
    }
  }
  g_message ("grid-trace: value=%.2f upper=%.0f page=%.0f bound=%u painted=%u hidden-sub=%u"
    " bind=%u same-bind=%u unbind=%u reset=%u load=%u release=%u scroll=%u reversals=%u"
    " row=%d:%d art=%d:%d title=%d:%d subtitle=%d:%d",
    gtk_adjustment_get_value (self->vadj), gtk_adjustment_get_upper (self->vadj),
    gtk_adjustment_get_page_size (self->vadj), self->bound_cards->len, painted, hidden_sub,
    self->trace_bind, self->trace_same_bind, self->trace_unbind, self->trace_reset,
    self->trace_load, self->trace_release, self->trace_scroll, self->trace_reversal,
    minima[0], maxima[0], minima[1], maxima[1], minima[2], maxima[2], minima[3], maxima[3]);
  self->trace_bind = self->trace_same_bind = self->trace_unbind = self->trace_reset = 0;
  self->trace_load = self->trace_release = self->trace_scroll = self->trace_reversal = 0;
  return G_SOURCE_CONTINUE;
}

static gint
shelf_card_width (SpotifyGtkAlbumGrid *self, guint position)
{
  if (!self->full_card_shelf || self->shelf_width <= 0 ||
      self->shelf_columns == 0)
    return CARD_WIDTH;
  gint base = self->shelf_width / (gint) self->shelf_columns;
  guint extra = self->shelf_width % (gint) self->shelf_columns;
  return base + (position % self->shelf_columns < extra);
}

static gdouble
shelf_card_offset (SpotifyGtkAlbumGrid *self, guint position)
{
  guint column = position % self->shelf_columns;
  gint base = self->shelf_width / (gint) self->shelf_columns;
  guint extra = self->shelf_width % (gint) self->shelf_columns;
  return (gdouble) (position / self->shelf_columns) * self->shelf_width +
         (gdouble) column * base + MIN (column, extra) +
         (position > 0 ? self->shelf_leading_inset : 0);
}

/* Locate the two stops bracketing the requested offset. The final stop is
 * the adjustment limit, so a partial last page remains reachable. */
static double
shelf_aligned_value (SpotifyGtkAlbumGrid *self, double target, int direction)
{
  double start = gtk_adjustment_get_lower (self->vadj);
  double end = MAX (start, gtk_adjustment_get_upper (self->vadj) -
                           gtk_adjustment_get_page_size (self->vadj));
  guint count = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  guint low = 0, high = count;
  while (low < high) {
    guint middle = low + (high - low) / 2;
    if (start + shelf_card_offset (self, middle) < target)
      low = middle + 1;
    else
      high = middle;
  }

  double before = low ? MIN (end, start + shelf_card_offset (self, low - 1)) : start;
  double after = low < count ? MIN (end, start + shelf_card_offset (self, low)) : end;
  if (direction < 0) return before;
  if (direction > 0) return after;
  return target - before < after - target ? before : after;
}

void
spotifygtk_album_grid_scroll_shelf_page (SpotifyGtkAlbumGrid *self, gboolean forward)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  if (!self->shelf_columns || !self->vadj) return;
  GtkScrolledWindow *scroller = GTK_SCROLLED_WINDOW (self->scroller);
  double value;
  if (!spotifygtk_smooth_scroll_get_target (scroller, &value))
    value = gtk_adjustment_get_value (self->vadj);
  double page = gtk_adjustment_get_page_size (self->vadj);
  double destination = shelf_aligned_value (self, value + (forward ? page : -page), 0);
  if (fabs (destination - value) < 0.75)
    destination = shelf_aligned_value (self, value + (forward ? 0.75 : -0.75),
                                       forward ? 1 : -1);
  spotifygtk_smooth_scroll_to (scroller, destination);
}

static void
update_shelf_widths (SpotifyGtkAlbumGrid *self)
{
  if (!self->full_card_shelf || !self->scroller)
    return;
  gint width = gtk_widget_get_width (self->scroller);
  if (width <= 0) return;
  gint minimum = MAX (CARD_WIDTH, self->shelf_row_minimum);
  width = MAX (width, minimum);
  if (width == self->shelf_width && minimum == self->shelf_minimum) return;
  self->shelf_width = width;
  self->shelf_minimum = minimum;
  self->shelf_columns = spotifygtk_layout_columns (width, minimum);
  /* A resize can move a stop during an arrow animation. Recompute it before
   * the next frame instead of correcting the position after settling. */
  double target = 0;
  GtkScrolledWindow *scroller = GTK_SCROLLED_WINDOW (self->scroller);
  if (!self->free_shelf_scroll && self->vadj &&
      spotifygtk_smooth_scroll_get_target (scroller, &target))
    spotifygtk_smooth_scroll_to (scroller, shelf_aligned_value (self, target, 0));
  for (guint i = 0; self->bound_cards && i < self->bound_cards->len; i++) {
    GtkWidget *card = g_ptr_array_index (self->bound_cards, i);
    gpointer encoded = g_object_get_data (G_OBJECT (card), "bound-position");
    if (encoded)
      gtk_widget_set_size_request (card,
        spotifygtk_layout_card_request (
          shelf_card_width (self, GPOINTER_TO_UINT (encoded) - 1),
          GPOINTER_TO_INT (g_object_get_data (G_OBJECT (card), "row-minimum-width")),
          CARD_WIDTH), -1);
  }
}

/* The viewport width is artwork state on both shapes: a wrapped grid changes
 * column count and a shelf changes which horizontal cards are visible. Neither
 * necessarily moves its adjustment. Coalesce intermediate allocations and
 * reconcile against the final geometry. */
static void
on_grid_geometry_changed (GtkWidget *widget, GParamSpec *pspec,
                          gpointer user_data)
{
  SpotifyGtkAlbumGrid *self = user_data;
  (void) widget;
  (void) pspec;

  update_shelf_widths (self);

  self->window_valid = FALSE;
  self->last_scroll_us = g_get_monotonic_time ();
  if (!self->settle_id)
    self->settle_id = g_timeout_add (GRID_SETTLE_MS,
                                     on_grid_settled, self);
}

/* GtkAdjustment::changed includes viewport page-size changes. GtkWidget has
 * no notifying width/height properties; listening only to notify::width left
 * existing shelf cards at their pre-resize width. */
static gboolean
reconcile_grid_geometry (gpointer data)
{
  SpotifyGtkAlbumGrid *self = data;
  self->geometry_idle = 0;
  on_grid_geometry_changed (NULL, NULL, self);
  return G_SOURCE_REMOVE;
}

static void
on_grid_viewport_changed (GtkAdjustment *adjustment, gpointer data)
{
  SpotifyGtkAlbumGrid *self = data;
  /* Adjustment changes can occur inside ListView allocation. Changing card
   * requests there invalidates measurements still in use by that allocation. */
  if (!self->geometry_idle)
    self->geometry_idle = g_idle_add (reconcile_grid_geometry, self);
  (void) adjustment;
}

guint
spotifygtk_album_grid_filtered_count (SpotifyGtkAlbumGrid *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self), 0);
  if (!self->view) return 0;
  GtkSelectionModel *selection = self->wrap
    ? gtk_grid_view_get_model (GTK_GRID_VIEW (self->view))
    : gtk_list_view_get_model (GTK_LIST_VIEW (self->view));
  return selection ? g_list_model_get_n_items (G_LIST_MODEL (selection)) : 0;
}

static gboolean
grid_model_window (SpotifyGtkAlbumGrid *self, guint *first_out, guint *last_out,
                   gboolean *smooth_out)
{
  if (!self->scroller || !self->view || !self->vadj)
    return FALSE;

  guint n = spotifygtk_album_grid_filtered_count (self);
  if (n == 0)
    return FALSE;

  gdouble page = gtk_adjustment_get_page_size (self->vadj);
  gdouble upper = gtk_adjustment_get_upper (self->vadj);
  if (page <= 0.0 || upper <= 0.0)
    return FALSE;

  gdouble value = gtk_adjustment_get_value (self->vadj);
  gdouble destination = value;
  gboolean smooth = spotifygtk_smooth_scroll_get_target (
    GTK_SCROLLED_WINDOW (self->scroller), &destination);
  destination = CLAMP (destination, gtk_adjustment_get_lower (self->vadj),
                       MAX (gtk_adjustment_get_lower (self->vadj), upper - page));

  if (self->wrap) {
    /* The scroller also includes the page gutters and scrollbar. Neither is
     * part of GridView's column allocation. Use a realised cell when possible
     * rather than guessing a different column count at a width boundary. */
    gint cell_width = CARD_WIDTH;
    gint row_minimum = CARD_ART_PX + CARD_TITLE_PX + CARD_SUBTITLE_PX +
                        2 * CARD_GAP_PX + 16;
    for (guint i = 0; i < self->bound_cards->len; i++) {
      GtkWidget *card = g_ptr_array_index (self->bound_cards, i);
      GtkWidget *cell = gtk_widget_get_parent (card);
      if (!cell || gtk_widget_get_width (cell) <= 0)
        continue;
      cell_width = gtk_widget_get_width (cell);
      spotifygtk_widget_measure_fit (cell, GTK_ORIENTATION_VERTICAL, cell_width,
                          &row_minimum, NULL, NULL, NULL);
      break;
    }
    guint columns = CLAMP ((guint) MAX (1.0,
      round ((gdouble) gtk_widget_get_width (self->view) / cell_width)), 1, 8);
    guint rows = (n + columns - 1) / columns;
    /* During the first allocation GTK temporarily reports an upper bound only
     * about one viewport high even though all model rows already exist.
     * Dividing that provisional value by row count produced a fictitious
     * 10-20px row, classified nearly all 290 albums as visible and queued 241
     * covers. Use the actual card minimum as the trust floor, not the larger
     * shelf clearance: an overestimate drifts away from visible rows farther
     * down a long Library and suppresses their artwork requests. */
    gdouble row_extent = MAX (upper / MAX (rows, 1u),
                              (gdouble) row_minimum);
    if (row_extent < 1.0)
      return FALSE;

    guint first_row = MIN ((guint) floor (destination / row_extent), rows - 1);
    guint visible_rows = MAX (1u, (guint) ceil (page / row_extent));
    guint start_row = first_row > 0 ? first_row - 1 : 0;
    guint end_row = MIN (rows, first_row + visible_rows + 1);
    *first_out = start_row * columns;
    *last_out = MIN (n, end_row * columns);
  } else {
    /* Horizontal shelves remain one-dimensional. Their item extent comes from
     * the adjustment itself, so margins and theme spacing are included. */
    gdouble item_extent = upper / n;
    if (item_extent < 1.0)
      return FALSE;
    guint first = MIN ((guint) floor (destination / item_extent), n - 1);
    guint visible = MAX (1u, (guint) ceil (page / item_extent));
    *first_out = first > 0 ? first - 1 : 0;
    *last_out = MIN (n, first + visible + 1);
  }
  if (smooth_out)
    *smooth_out = smooth;
  return TRUE;
}

static void
schedule_grid_settle (SpotifyGtkAlbumGrid *self)
{
  if (!self->settle_id) {
    self->last_scroll_us = g_get_monotonic_time ();
    self->settle_id = g_timeout_add (GRID_SETTLE_MS, on_grid_settled, self);
  }
}

static gboolean
album_item_matches_filter (gpointer item, gpointer user_data)
{
  SpotifyGtkAlbumGrid *self = user_data;
  SpotifyGtkAlbumItem *album = item;
  if (!self->filter_text || !*self->filter_text)
    return TRUE;

  /* An artist placeholder is never a match. Library resolves missing
   * names independently of which cards are currently visible. */
  if (g_str_has_prefix (album->uri, "spotify:artist:")) {
    if (album->pending && g_strcmp0 (album->name, "Artist") == 0)
      return FALSE;
    g_autofree gchar *name = g_utf8_casefold (album->name, -1);
    return strstr (name, self->filter_text) != NULL;
  }

  if (album->search_terms && strstr (album->search_terms, self->filter_text))
    return TRUE;

  g_autofree gchar *name = g_utf8_casefold (album->name ? album->name : "", -1);
  g_autofree gchar *artist = g_utf8_casefold (album->artist ? album->artist : "", -1);
  return strstr (name, self->filter_text) != NULL ||
         strstr (artist, self->filter_text) != NULL;
}

/* Re-request the cover for one card if its load was skipped while scrolling. */
static void
card_retry_cover (GtkWidget *card, gboolean settled)
{
  SpotifyGtkAlbumGrid *grid = (SpotifyGtkAlbumGrid *)
    gtk_widget_get_ancestor (card, SPOTIFYGTK_TYPE_ALBUM_GRID);
  const gchar *cover_id = g_object_get_data (G_OBJECT (card), "cover-id");
  GtkWidget   *art      = g_object_get_data (G_OBJECT (card), "art");
  if (!cover_id || !art)
    return;
  if (g_object_get_data (G_OBJECT (card), "cover-shown"))
    return;
  if (GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (card),
                                           "cover-failures")) >= 3)
    return;

  /* A map, settle and page-cover reload can all select the same card before
   * its asynchronous decode finishes. Replacing cover-cancel in that window
   * cancels the live job; its NULL callback schedules another settle, which
   * replaces the next job, creating a cancel/retry loop. In one 290-album
   * Library run this issued 8,752 requests for 24 retained covers and drove
   * transient RSS up by more than 100 MB. One card owns one request. */
  GCancellable *existing = g_object_get_data (G_OBJECT (card), "cover-cancel");
  if (existing && !g_cancellable_is_cancelled (existing))
    return;

  /* GtkGridView maps its realised overscan, not merely pixels inside the
   * viewport. Mapping alone decoded several screens of 352px art on first
   * open. Cached JPEGs are cheap to revisit; live RGBA textures are not. */
  if (grid && !(settled ? card_near_allocated_viewport (grid, card)
                        : card_near_viewport (grid, card))) {
    schedule_grid_settle (grid); /* bounds may not exist at the first map */
    return;
  }

  /* The bounded model window above applies to every input source. Waiting for
   * a scrollbar/touchpad to settle leaves newly visible cards blank throughout
   * the gesture, even when their encoded artwork is already on disk. */

  GCancellable *cancel = g_cancellable_new ();
  g_object_set_data_full (G_OBJECT (card), "cover-cancel", cancel, cancel_and_unref);
  spotifygtk_cover_load_deferrable (cover_id, card_decode_px (card), cancel,
                                    on_card_cover_loaded, art);
}

/*
 * Is this card anywhere near the viewport?
 *
 * GtkGridView keeps far more cards bound than it shows, exactly as the list
 * does with rows, and a shelf holds a hundred. Retrying art for every bound
 * card decoded 350 covers on the home page against the thirty or so on
 * screen. Card art is the expensive kind: memory goes as the square of the
 * decode size, especially at HiDPI scale factors.
 *
 * Both axes, because a shelf scrolls sideways and the page scrolls down.
 */
/* A card just came on screen: now its art is worth fetching. The handler stays
 * connected for the card's life -- cards are recycled, and each rebind sets a
 * fresh cover-id that this then picks up on the next map. */
/*
 * Cancel a card's cover the moment it starts being torn down.
 *
 * The cancellable lives in the card's qdata, which GObject frees at *finalize*
 * -- but the art child is destroyed earlier, at dispose. Between the two, a
 * cover that lands is written into a GtkImage that has already gone: an abort
 * inside gtk_image_set_from_paintable, seen twice. "destroy" runs before the
 * children go, which closes that window.
 */
static void
on_card_destroy (GtkWidget *card, gpointer user_data)
{
  (void) user_data;
  GCancellable *c = g_object_get_data (G_OBJECT (card), "cover-cancel");
  if (c)
    g_cancellable_cancel (c);
}

/* GtkGridView keeps overscan cards bound and mapped after they leave the
 * viewport, so unbind is too late to release their textures. The compressed
 * image remains on disk and can be decoded again if the card returns. */
static void
card_release_cover (GtkWidget *card)
{
  GCancellable *c = g_object_get_data (G_OBJECT (card), "cover-cancel");
  if (c)
    g_cancellable_cancel (c);
  g_object_set_data (G_OBJECT (card), "cover-cancel", NULL);

  if (!g_object_get_data (G_OBJECT (card), "cover-shown"))
    return;
  SpotifyGtkAlbumGrid *grid = (SpotifyGtkAlbumGrid *)
    gtk_widget_get_ancestor (card, SPOTIFYGTK_TYPE_ALBUM_GRID);
  if (grid && grid->trace) grid->trace_release++;

  GtkWidget *art = g_object_get_data (G_OBJECT (card), "art");
  if (art) {
    gtk_image_set_from_icon_name (GTK_IMAGE (art), "spotifygtk-missing-art-symbolic");
    gtk_image_set_pixel_size (GTK_IMAGE (art), 32);
    gtk_widget_add_css_class (art, "missing-art");
  }
  g_object_set_data (G_OBJECT (card), "cover-shown", NULL);
}

static void
on_card_mapped (GtkWidget *card, gpointer user_data)
{
  (void) user_data;
  SpotifyGtkAlbumItem *item = g_object_get_data (G_OBJECT (card), "bound-album-item");
  SpotifyGtkAlbumGrid *grid = (SpotifyGtkAlbumGrid *)
    gtk_widget_get_ancestor (card, SPOTIFYGTK_TYPE_ALBUM_GRID);
  if (grid && !card_near_viewport (grid, card)) {
    schedule_grid_settle (grid);
    return;
  }
  if (grid && item && item->pending && !item->resolving) {
    item->resolving = TRUE;
    g_signal_emit (grid, signals[CARD_NEEDS_RESOLVE], 0, item->uri);
  }
  card_retry_cover (card, FALSE);
}

static gboolean
grid_near_outer_viewport (SpotifyGtkAlbumGrid *self)
{
  g_autoptr(GtkScrolledWindow) outer = g_weak_ref_get (&self->outer_viewport);
  if (!outer) return TRUE;
  graphene_rect_t bounds;
  gint height = gtk_widget_get_height (GTK_WIDGET (outer));
  if (height <= 0 || !gtk_widget_get_mapped (GTK_WIDGET (self)) ||
      !gtk_widget_compute_bounds (GTK_WIDGET (self), GTK_WIDGET (outer), &bounds))
    return FALSE;
  /* Home scans while moving: warm the next shelf early and retain it a little
   * farther on the way out, avoiding mount/unmount churn at one boundary. */
  gdouble overscan = self->home_style ? (self->outer_suspended ? 160 : 320) : height * 0.5;
  return bounds.origin.y + bounds.size.height > -overscan &&
         bounds.origin.y < height + overscan;
}

static gboolean
restore_outer_scroll (GtkWidget *widget, GdkFrameClock *clock, gpointer data)
{
  SpotifyGtkAlbumGrid *self = data;
  if (gtk_adjustment_get_upper (self->vadj) > gtk_adjustment_get_page_size (self->vadj) ||
      ++self->outer_restore_attempts >= 8) {
    gtk_adjustment_set_value (self->vadj, self->outer_saved_scroll);
    self->outer_restore_tick = 0;
    schedule_grid_settle (self);
    return G_SOURCE_REMOVE;
  }
  (void) widget; (void) clock;
  return G_SOURCE_CONTINUE;
}

static void
set_outer_suspended (SpotifyGtkAlbumGrid *self, gboolean suspended)
{
  if (!self->outer_model || self->outer_suspended == suspended) return;
  self->outer_suspended = suspended;
  if (self->outer_restore_tick) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->outer_restore_tick);
    self->outer_restore_tick = 0;
  }
  if (suspended) {
    spotifygtk_smooth_scroll_cancel (GTK_SCROLLED_WINDOW (self->scroller));
    self->outer_saved_scroll = gtk_adjustment_get_value (self->vadj);
    spotifygtk_album_grid_release_covers (self);
    /* Horizontal virtualization cannot see the outer vertical viewport.
     * Detach both model and factory so off-page shelves release their row
     * trees and GTK render nodes, not just their artwork references. */
    gtk_list_view_set_model (GTK_LIST_VIEW (self->view), NULL);
    gtk_list_view_set_factory (GTK_LIST_VIEW (self->view), NULL);
  } else {
    gtk_list_view_set_factory (GTK_LIST_VIEW (self->view), self->outer_factory);
    gtk_list_view_set_model (GTK_LIST_VIEW (self->view), self->outer_model);
    self->outer_restore_attempts = 0;
    self->outer_restore_tick = gtk_widget_add_tick_callback (
      GTK_WIDGET (self), restore_outer_scroll, self, NULL);
  }
}

static gboolean
card_near_viewport (SpotifyGtkAlbumGrid *self, GtkWidget *card)
{
  if (!grid_near_outer_viewport (self)) return FALSE;
  if (!self->scroller)
    return TRUE;                /* nothing to measure against */

  /* Do not use widget bounds here. GtkGridView initially binds a large pool
   * of children before their final allocation, and those children temporarily
   * share plausible-looking geometry.  The old bounds test consequently
   * classified 241 of 257 bound Library cards as visible and decoded all of
   * their covers.  Position and adjustment range are stable even while GTK is
   * laying out/recycling that pool, so calculate the viewport in model space. */
  gpointer encoded_position = g_object_get_data (G_OBJECT (card),
                                                   "bound-position");
  if (!encoded_position)
    return FALSE;

  guint position = GPOINTER_TO_UINT (encoded_position) - 1;
  guint first, last;
  if (!grid_model_window (self, &first, &last, NULL))
    return FALSE;
  return position >= first && position < last;
}

/* Final allocations are the source of truth after a resize. Keep half a
 * viewport of art on each side: a reverse gesture should not immediately
 * re-decode every card that was visible a moment ago. This remains bounded by
 * viewport size rather than by the total number of results. */
static gboolean
card_near_allocated_viewport (SpotifyGtkAlbumGrid *self, GtkWidget *card)
{
  if (!grid_near_outer_viewport (self)) return FALSE;
  if (!self->scroller || !gtk_widget_get_mapped (card))
    return FALSE;

  graphene_rect_t bounds;
  if (!gtk_widget_compute_bounds (card, self->scroller, &bounds))
    return card_near_viewport (self, card);

  /* A shelf scrolls horizontally. Testing only Y considered every bound card
   * in its single row visible, so settling a search loaded all 50 covers at
   * once and kept their textures even after they moved off screen. */
  if (!self->wrap) {
    gdouble width = gtk_widget_get_width (self->scroller);
    gdouble margin = MAX (width * 0.5, bounds.size.width);
    return bounds.origin.x + bounds.size.width > -margin &&
           bounds.origin.x < width + margin;
  }

  gdouble height = gtk_widget_get_height (self->scroller);
  gdouble margin = MAX (height * 0.5, bounds.size.height);
  return bounds.origin.y + bounds.size.height > -margin &&
         bounds.origin.y < height + margin;
}

static gboolean
on_grid_settled (gpointer user_data)
{
  SpotifyGtkAlbumGrid *self = user_data;

  if (g_get_monotonic_time () - self->last_scroll_us <
      (gint64) GRID_SETTLE_MS * 1000)
    return G_SOURCE_CONTINUE;

  if (gtk_widget_get_mapped (self->scroller) && self->full_card_shelf &&
      !self->free_shelf_scroll && self->shelf_width > 0 &&
      self->shelf_columns > 0 && self->vadj) {
    gdouble smooth_target;
    if (spotifygtk_smooth_scroll_get_target (
          GTK_SCROLLED_WINDOW (self->scroller), &smooth_target))
      return G_SOURCE_CONTINUE;

    double value = gtk_adjustment_get_value (self->vadj);
    double aligned = shelf_aligned_value (self, value, 0);
    if (fabs (aligned - value) > 0.75) {
      spotifygtk_smooth_scroll_to (GTK_SCROLLED_WINDOW (self->scroller), aligned);
      return G_SOURCE_CONTINUE;
    }
  }

  self->settle_id = 0;
  self->scrolling = FALSE;

  if (self->outer_model) {
    set_outer_suspended (self, !self->outer_active || !grid_near_outer_viewport (self));
    if (self->outer_suspended) return G_SOURCE_REMOVE;
  }

  self->window_valid = grid_model_window (
    self, &self->window_first, &self->window_last, NULL);

  for (guint i = 0; i < self->bound_cards->len; i++) {
    GtkWidget *card = g_ptr_array_index (self->bound_cards, i);
    if (!card_near_allocated_viewport (self, card)) {
      card_release_cover (card);
    } else {
      SpotifyGtkAlbumItem *item = g_object_get_data (G_OBJECT (card),
                                                      "bound-album-item");
      if (item && item->pending && !item->resolving) {
        item->resolving = TRUE;
        g_signal_emit (self, signals[CARD_NEEDS_RESOLVE], 0, item->uri);
      }
      card_retry_cover (card, TRUE);
    }
  }

  return G_SOURCE_REMOVE;
}

static void
on_grid_scrolled (GtkAdjustment *adj, gpointer user_data)
{

  SpotifyGtkAlbumGrid *self = user_data;
  (void) adj;

  self->scrolling = TRUE;
  self->last_scroll_us = g_get_monotonic_time ();
  if (self->trace) {
    gdouble value = gtk_adjustment_get_value (adj);
    gdouble delta = value - self->trace_value;
    gint direction = delta > 1 ? 1 : delta < -1 ? -1 : 0;
    self->trace_scroll++;
    self->trace_reversal += direction && self->trace_direction && direction != self->trace_direction;
    if (direction) self->trace_direction = direction;
    self->trace_value = value;
  }

  /* Update only when the bounded row window changes, for wheel, touchpad and
   * scrollbar input alike. Animation frames within a row do no ownership
   * work. Retain visible covers while warming the approaching rows. */
  guint first, last;
  if (grid_model_window (self, &first, &last, NULL) &&
      (!self->window_valid || first != self->window_first ||
       last != self->window_last)) {
    self->window_valid = TRUE;
    self->window_first = first;
    self->window_last = last;
    for (guint i = 0; i < self->bound_cards->len; i++) {
      GtkWidget *card = g_ptr_array_index (self->bound_cards, i);
      gpointer encoded = g_object_get_data (G_OBJECT (card), "bound-position");
      if (!encoded)
        continue;
      guint position = GPOINTER_TO_UINT (encoded) - 1;
      if (position < first || position >= last) {
        /* Do not retain every destination crossed by a long eased gesture.
         * A final settle eventually contracted them, but by then one Library
         * fling could leave 82 textures for 25 mapped cards and saturate the
         * renderer. GTK maps its entire realised pool, including offscreen
         * cells. Preserve the allocated viewport plus its reverse-scroll
         * buffer; release everything outside that and the new landing window. */
        if (!card_near_allocated_viewport (self, card))
          card_release_cover (card);
        continue;
      }
      SpotifyGtkAlbumItem *item = g_object_get_data (G_OBJECT (card),
                                                      "bound-album-item");
      if (item && item->pending && !item->resolving) {
        item->resolving = TRUE;
        g_signal_emit (self, signals[CARD_NEEDS_RESOLVE], 0, item->uri);
      }
      card_retry_cover (card, FALSE);
    }
  }

  /* Keep one inexpensive poll alive through the gesture. Removing and
   * allocating a new GSource for every smooth-scroll frame caused hundreds of
   * main-context mutations on a single Library fling. */
  if (!self->settle_id)
    self->settle_id = g_timeout_add (50, on_grid_settled, self);
}

/* A pending cover load is cancelled when its card is recycled or destroyed, so
 * a late decode never paints onto a card now showing a different album. */
static void
cancel_and_unref (gpointer data)
{
  GCancellable *c = data;
  g_cancellable_cancel (c);
  g_object_unref (c);
}

static void
on_card_cover_loaded (GdkTexture *texture, gpointer user_data)
{
  GtkImage *art = user_data;
  GtkWidget *card = gtk_widget_get_ancestor (GTK_WIDGET (art), GTK_TYPE_BUTTON);
  if (card)
    /* The request is complete even when it produced no texture. */
    g_object_set_data (G_OBJECT (card), "cover-cancel", NULL);
  if (!texture) {
    /*
     * Keep the placeholder and ask for a retry.
     *
     * This used to just return, on the assumption that the settle pass would
     * come back for it -- but that pass is only ever armed by a scroll, so a
     * card that failed while the page sat still kept the placeholder until
     * something happened to move the list. Arming it here means the retry
     * does not depend on the user scrolling.
     */
    guint failures = card ? GPOINTER_TO_UINT (
      g_object_get_data (G_OBJECT (card), "cover-failures")) : 0;
    if (card)
      g_object_set_data (G_OBJECT (card), "cover-failures",
                         GUINT_TO_POINTER (failures + 1));
    /* Retry a transient failure, but never spin forever on unavailable art. */
    if (card && failures < 2) {
      SpotifyGtkAlbumGrid *grid = (SpotifyGtkAlbumGrid *)
        gtk_widget_get_ancestor (card, SPOTIFYGTK_TYPE_ALBUM_GRID);
      if (grid && !grid->settle_id)
        grid->settle_id = g_timeout_add (GRID_SETTLE_MS, on_grid_settled, grid);
    }
    return;
  }

  gtk_widget_remove_css_class (GTK_WIDGET (art), "missing-art");
  gtk_image_set_pixel_size (art, CARD_ART_PX);
  gtk_image_set_from_paintable (art, GDK_PAINTABLE (texture));
  SpotifyGtkAlbumGrid *grid = (SpotifyGtkAlbumGrid *)
    gtk_widget_get_ancestor (GTK_WIDGET (art), SPOTIFYGTK_TYPE_ALBUM_GRID);
  if (grid && grid->trace) grid->trace_load++;

  if (card)
    g_object_set_data (G_OBJECT (card), "cover-shown", GINT_TO_POINTER (1));
}

static void
on_card_clicked (GtkButton *button, gpointer user_data)
{
  SpotifyGtkAlbumGrid *self = user_data;
  const gchar *uri  = g_object_get_data (G_OBJECT (button), "album-uri");
  const gchar *name = g_object_get_data (G_OBJECT (button), "album-name");
  if (uri && *uri)
    g_signal_emit (self, signals[ALBUM_ACTIVATED], 0, uri, name);
}

/* Build the reusable card shell once per recycled widget, not once per album. */

/* === Right-click context menu ===
 *
 * Mirrors the track row menu so the two behave the same way. The card is a
 * GtkButton, so a secondary-click gesture has to claim the sequence or the
 * button swallows it and activates the album instead.
 *
 * The album's identity is copied into the menu's context: a card is recycled
 * as the grid scrolls, and the menu can outlive the card it came from.
 */
typedef struct {
  SpotifyGtkAlbumGrid *grid;
  gchar               *uri;
  gchar               *name;
  gchar               *cover_id;   /* so a pin can show the same art */
  gchar               *share_url;  /* snapshot: a recycled card may change URI */
} AlbumMenuCtx;

static void
album_menu_ctx_free (gpointer data)
{
  AlbumMenuCtx *ctx = data;
  g_free (ctx->uri);
  g_free (ctx->name);
  g_free (ctx->cover_id);
  g_free (ctx->share_url);
  g_free (ctx);
}

static void
album_menu_emit_and_close (GtkButton *button, guint signal_id)
{
  GtkWidget *w = GTK_WIDGET (button);
  AlbumMenuCtx *ctx = spotifygtk_context_menu_get_context (w);
  if (ctx) {
    /*
     * All three, always, whatever the signal takes.
     *
     * g_signal_emit reads exactly as many arguments as the signal was
     * declared with, so passing more than that is harmless -- while passing
     * fewer is not. This used to send three only for the pin and one for
     * everything else, which meant declaring a new three-argument signal and
     * routing it through here read one argument off the varargs and two off
     * whatever happened to be on the stack. The marshaller then took those
     * for strings and called g_strdup on them: a segfault while emitting,
     * before any handler ran.
     *
     * Pinning is why more than the URI is here at all -- the sidebar row shows
     * the name, and the window cannot look a title up from a URI, so a pin
     * made this way was labelled "spotify:album:...".
     */
    g_signal_emit (ctx->grid, signals[signal_id], 0,
                   ctx->uri, ctx->name, ctx->cover_id);
  }

  GtkPopover *popover = spotifygtk_context_menu_get_popover (w);
  if (popover)
    gtk_popover_popdown (popover);
}

static void on_album_menu_like  (GtkButton *b, gpointer d) { (void) d; album_menu_emit_and_close (b, ALBUM_ADD_TO_LIKED); }
static void on_album_menu_pin   (GtkButton *b, gpointer d) { (void) d; album_menu_emit_and_close (b, ALBUM_TOGGLE_PIN); }
static void on_album_menu_queue (GtkButton *b, gpointer d) { (void) d; album_menu_emit_and_close (b, ALBUM_ADD_TO_QUEUE); }
static void on_album_menu_rename (GtkButton *b, gpointer d) { (void) d; album_menu_emit_and_close (b, ALBUM_RENAME); }
static void on_playlist_menu_artwork (GtkButton *b, gpointer d) { (void) d; album_menu_emit_and_close (b, PLAYLIST_ARTWORK); }

static void
on_album_menu_share (GtkButton *button, gpointer user_data)
{
  (void) user_data;
  GtkWidget *widget = GTK_WIDGET (button);
  AlbumMenuCtx *ctx = spotifygtk_context_menu_get_context (widget);
  if (ctx && ctx->share_url)
    gdk_clipboard_set_text (gtk_widget_get_clipboard (widget), ctx->share_url);

  GtkPopover *popover = spotifygtk_context_menu_get_popover (widget);
  if (popover)
    gtk_popover_popdown (popover);
}

void
spotifygtk_album_grid_present_context_menu (SpotifyGtkAlbumGrid      *self,
                                            GtkWidget                *anchor,
                                            const SpotifyGtkCardSpec *card,
                                            gdouble                   x,
                                            gdouble                   y)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  g_return_if_fail (GTK_IS_WIDGET (anchor));
  if (!card || !card->uri)
    return;

  const gchar *uri = card->uri;

  AlbumMenuCtx *ctx = g_new0 (AlbumMenuCtx, 1);
  ctx->grid = self;
  ctx->uri  = g_strdup (uri);
  ctx->name = g_strdup (card->title);
  ctx->cover_id = g_strdup (card->cover_id);
  ctx->share_url = spotifygtk_context_share_url (uri);

  SpotifyGtkContextMenu *menu = spotifygtk_context_menu_new ();
  spotifygtk_context_menu_add (menu, "Add to Liked Songs", TRUE, NULL,
                               G_CALLBACK (on_album_menu_like), NULL);
  spotifygtk_context_menu_add (menu, "Add to Queue", TRUE, NULL,
                               G_CALLBACK (on_album_menu_queue), NULL);

  /* The label has to say what the click will do, so it needs the current
   * state. The window owns the pin store, so it is asked -- a plain callback
   * rather than a signal, because a signal cannot return an answer. */
  gboolean pinned = self->pin_query && self->pin_query (uri, self->pin_query_data);
  /* Only a playlist has a name of the user's own to change; an album's is the
   * release's. This grid shows both. */
  if (g_str_has_prefix (uri, "spotify:playlist:"))
    spotifygtk_context_menu_add (menu, "Rename playlist", TRUE, NULL,
                                 G_CALLBACK (on_album_menu_rename), NULL);

  if (g_str_has_prefix (uri, "spotify:playlist:") || g_str_has_prefix (uri, "local:playlist:"))
    spotifygtk_context_menu_add (menu, "Change cover", TRUE, NULL, G_CALLBACK (on_playlist_menu_artwork), NULL);

  spotifygtk_context_menu_add (menu, pinned ? "Unpin from sidebar"
                                            : "Pin to sidebar",
                               TRUE, NULL, G_CALLBACK (on_album_menu_pin), NULL);
  /* The grid model carries the artist's display name but not its URI, so
   * there is nothing to navigate to yet. */
  spotifygtk_context_menu_add (menu, "Go to Artist", FALSE,
                               "The album list does not carry an artist id yet",
                               NULL, NULL);
  spotifygtk_context_menu_add_separator (menu);
  gboolean playlist = g_str_has_prefix (uri, "spotify:playlist:");
  gboolean album = g_str_has_prefix (uri, "spotify:album:");
  if (playlist || album)
    spotifygtk_context_menu_add (menu,
                                 playlist ? "Share Playlist" : "Share Album",
                                 ctx->share_url != NULL,
                                 ctx->share_url ? NULL :
                                 "This item has no public Spotify link",
                                 G_CALLBACK (on_album_menu_share), NULL);

  spotifygtk_context_menu_present (menu, anchor, x, y, ctx, album_menu_ctx_free);
}

static void
on_card_secondary_pressed (GtkGestureClick *gesture, gint n_press,
                           gdouble x, gdouble y, gpointer user_data)
{
  SpotifyGtkAlbumGrid *self = user_data;
  GtkWidget *card = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));
  SpotifyGtkCardSpec spec = {
    g_object_get_data (G_OBJECT (card), "album-uri"),
    g_object_get_data (G_OBJECT (card), "album-name"),
    NULL,
    g_object_get_data (G_OBJECT (card), "cover-id")
  };
  if (!spec.uri)
    return;
  spotifygtk_album_grid_present_context_menu (self, card, &spec, x, y);

  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  (void) n_press;
}

static void
update_shelf_card_inset (GtkListItem *item, GParamSpec *property, SpotifyGtkAlbumGrid *self)
{
  GtkWidget *card = gtk_list_item_get_child (item);
  if (card)
    gtk_widget_set_margin_start (card, gtk_list_item_get_position (item) == 0
      ? self->shelf_leading_inset : 0);
  (void) property;
}

static void
factory_setup (GtkListItemFactory *factory, GtkListItem *list_item, gpointer user_data)
{
  SpotifyGtkAlbumGrid *self = user_data;

  if (!self->wrap)
    g_signal_connect_object (list_item, "notify::position",
                             G_CALLBACK (update_shelf_card_inset), self, 0);

  GtkWidget *card = gtk_button_new ();
  gtk_widget_add_css_class (card, "media-card");
  gtk_widget_add_css_class (card, "flat");
  gtk_button_set_has_frame (GTK_BUTTON (card), FALSE);
  gtk_widget_set_size_request (card, CARD_WIDTH, -1);
  gtk_widget_set_valign (card, GTK_ALIGN_START);
  g_signal_connect (card, "clicked", G_CALLBACK (on_card_clicked), self);
  g_signal_connect (card, "map", G_CALLBACK (on_card_mapped), NULL);

  /* Added once per pooled card; the handler reads whichever album is bound at
   * click time, so it follows the card through recycling. */
  GtkGesture *secondary = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (secondary), GDK_BUTTON_SECONDARY);
  g_signal_connect (secondary, "pressed", G_CALLBACK (on_card_secondary_pressed), self);
  gtk_widget_add_controller (card, GTK_EVENT_CONTROLLER (secondary));

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_layout_manager (box, gtk_custom_layout_new (
    NULL, card_column_measure, card_column_allocate));
  gtk_widget_set_overflow (box, GTK_OVERFLOW_HIDDEN);
  /* The button owns activation and its context menu. Its display-only
   * artwork and labels should not churn descendant hover states as cards
   * move beneath a stationary pointer. */
  gtk_widget_set_can_target (box, FALSE);
  /* Grid cells can grow wider than the cover. Keep artwork and both labels
   * in one centered cover-width column instead of stretching text to the cell
   * edges; ellipsization then uses the same width as the visible artwork. */
  gtk_widget_set_halign (box, GTK_ALIGN_CENTER);
  gtk_widget_set_size_request (box, CARD_ART_PX, -1);
  gtk_widget_set_margin_start (box, 8);
  gtk_widget_set_margin_end (box, 8);
  gtk_widget_set_margin_top (box, 8);
  gtk_widget_set_margin_bottom (box, 8);
  if (self->home_style) {
    /* Symmetric content inset inside one card; spacing between items belongs
     * outside its hover surface, not in an extra trailing rectangle. */
    gtk_widget_set_margin_end (card, 12);
  }

  /* The artwork slot stays square even when only the small glyph is visible. */
  GtkWidget *art = gtk_image_new_from_icon_name ("spotifygtk-missing-art-symbolic");
  gtk_widget_set_size_request (art, CARD_ART_PX, CARD_ART_PX);
  gtk_image_set_pixel_size (GTK_IMAGE (art), 32);
  gtk_widget_add_css_class (art, "missing-art");
  gtk_widget_add_css_class (art, "art-large");
  /* Clip the actual pixels, not just the placeholder's CSS background. */
  gtk_widget_set_halign (art, GTK_ALIGN_CENTER);
  gtk_widget_set_overflow (art, GTK_OVERFLOW_HIDDEN);
  gtk_box_append (GTK_BOX (box), art);

  GtkWidget *title = gtk_label_new ("");
  gtk_widget_add_css_class (title, "media-card-title");
  gtk_label_set_xalign (GTK_LABEL (title), 0.0);
  gtk_label_set_single_line_mode (GTK_LABEL (title), TRUE);
  gtk_label_set_ellipsize (GTK_LABEL (title), PANGO_ELLIPSIZE_END);
  gtk_label_set_max_width_chars (GTK_LABEL (title), 18);
  gtk_box_append (GTK_BOX (box), title);

  GtkWidget *sub = gtk_label_new ("");
  gtk_widget_add_css_class (sub, "media-card-subtitle");
  gtk_label_set_xalign (GTK_LABEL (sub), 0.0);
  gtk_label_set_single_line_mode (GTK_LABEL (sub), TRUE);
  gtk_label_set_ellipsize (GTK_LABEL (sub), PANGO_ELLIPSIZE_END);
  gtk_label_set_max_width_chars (GTK_LABEL (sub), 20);
  GtkWidget *status = gtk_overlay_new ();
  gtk_widget_set_margin_end (sub, 18);
  gtk_overlay_set_child (GTK_OVERLAY (status), sub);
  GtkWidget *indicator = spotifygtk_playback_indicator_new ();
  gtk_overlay_add_overlay (GTK_OVERLAY (status), indicator);
  gtk_box_append (GTK_BOX (box), status);
  g_object_set_data (G_OBJECT (card), "playback-indicator", indicator);

  g_object_set_data (G_OBJECT (card), "art",   art);
  g_signal_connect (card, "destroy", G_CALLBACK (on_card_destroy), NULL);
  g_object_set_data (G_OBJECT (card), "title", title);
  g_object_set_data (G_OBJECT (card), "sub",   sub);

  gtk_button_set_child (GTK_BUTTON (card), box);
  /* GtkNoSelection is intentional: opening a card is not selecting it. */
  gtk_list_item_set_selectable (list_item, FALSE);
  gtk_list_item_set_activatable (list_item, FALSE);
  gtk_list_item_set_child (list_item, card);
  /* Capture the real row minimum before a shelf assigns a stretched button
   * request. Measuring that stretched request again would feed yesterday's
   * slot size back into tomorrow's column count. GTK includes both widget
   * margins and CSS boxes in this baseline measurement. */
  GtkWidget *cell = gtk_widget_get_parent (card);
  gint row_minimum = CARD_WIDTH;
  gtk_widget_measure (cell ? cell : card, GTK_ORIENTATION_HORIZONTAL, -1,
                      &row_minimum, NULL, NULL, NULL);
  g_object_set_data (G_OBJECT (card), "row-minimum-width", GINT_TO_POINTER (row_minimum));
  self->shelf_row_minimum = MAX (self->shelf_row_minimum, row_minimum);
  (void) factory;
}

static void card_apply_item (SpotifyGtkAlbumGrid *self, GtkWidget *card,
                             SpotifyGtkAlbumItem *item);

static void
factory_bind (GtkListItemFactory *factory, GtkListItem *list_item, gpointer user_data)
{
  SpotifyGtkAlbumGrid *self = user_data;
  GtkWidget           *card = gtk_list_item_get_child (list_item);
  SpotifyGtkAlbumItem *item = gtk_list_item_get_item (list_item);
  if (!card || !item)
    return;
  if (self->trace) {
    self->trace_bind++;
    self->trace_same_bind += g_strcmp0 (
      g_object_get_data (G_OBJECT (card), "album-uri"), item->uri) == 0;
  }

  card_apply_item (self, card, item);
  guint position = gtk_list_item_get_position (list_item);
  g_object_set_data (G_OBJECT (card), "bound-position",
                     position == GTK_INVALID_LIST_POSITION
                       ? NULL : GUINT_TO_POINTER (position + 1));
  g_object_set_data_full (G_OBJECT (card), "bound-album-item",
                          g_object_ref (item), g_object_unref);

  if (!g_ptr_array_find (self->bound_cards, card, NULL))
    g_ptr_array_add (self->bound_cards, card);
  if (!self->wrap && position != GTK_INVALID_LIST_POSITION) {
    update_shelf_card_inset (list_item, NULL, self);
    update_shelf_widths (self);
    gint width = shelf_card_width (self, position);
    if (self->full_card_shelf)
      width = spotifygtk_layout_card_request (width,
        GPOINTER_TO_INT (g_object_get_data (G_OBJECT (card), "row-minimum-width")),
        CARD_WIDTH);
    gtk_widget_set_size_request (card, width, -1);
  }

  /* A recycled GridView child can still be mapped and carry its previous
   * allocation while bind installs the next item.  Looking at its bounds here
   * therefore classifies a large initial batch as visible before GTK has laid
   * it out.  In Library that queued 241 covers for a 24-card viewport.  Let one
   * coalesced settle pass run after allocation and select the real window. */
  schedule_grid_settle (self);
  (void) factory;
}

/* Paint one item onto one card. Shared by bind and by resolve, so a card that
 * is already on screen when its details arrive updates the same way it would
 * have on a fresh bind. */
static void
card_update_playback (SpotifyGtkAlbumGrid *self, GtkWidget *card)
{
  GtkWidget *indicator
      = g_object_get_data (G_OBJECT (card), "playback-indicator");
  const gchar *uri = g_object_get_data (G_OBJECT (card), "album-uri");
  gboolean current = uri && self->playback_contexts
                     && g_hash_table_contains (self->playback_contexts, uri);
  spotifygtk_playback_indicator_set (indicator, current,
                                     self->playback_running);
}

void
spotifygtk_album_grid_set_playback_contexts (SpotifyGtkAlbumGrid *self,
                                             GHashTable *contexts,
                                             gboolean playing)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  if (contexts == self->playback_contexts
      && self->playback_running == !!playing)
    return;
  if (contexts)
    g_hash_table_ref (contexts);
  g_clear_pointer (&self->playback_contexts, g_hash_table_unref);
  self->playback_contexts = contexts;
  self->playback_running = !!playing;
  for (guint i = 0; self->bound_cards && i < self->bound_cards->len; i++)
    card_update_playback (self, self->bound_cards->pdata[i]);
}

static void
card_apply_item (SpotifyGtkAlbumGrid *self, GtkWidget *card, SpotifyGtkAlbumItem *item)
{
  GtkWidget *art   = g_object_get_data (G_OBJECT (card), "art");
  GtkWidget *title = g_object_get_data (G_OBJECT (card), "title");
  GtkWidget *sub   = g_object_get_data (G_OBJECT (card), "sub");
  if (!art || !title || !sub)
    return;

  guint filter_scope = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (self), "content-filter-scope"));
  if (filter_scope) {
    SpotifyNativeTrack candidate = { .uri = item->uri };
    const gchar *reason = NULL;
    gboolean downrank;
    spotifygtk_content_filter_blocked (spotifygtk_content_filter_get_default (), &candidate,
      filter_scope, &reason, &downrank);
    gtk_widget_set_tooltip_text (card, reason);
  }
  gtk_label_set_text (GTK_LABEL (title), item->name ? item->name : "Unknown album");
  gtk_label_set_text (GTK_LABEL (sub), item->artist ? item->artist : "");
  /* Empty metadata must occupy the same caption slot as resolved metadata.
   * GridView estimates offscreen rows from the realised card heights. */
  gtk_widget_set_visible (sub, TRUE);

  g_object_set_data_full (G_OBJECT (card), "album-uri", g_strdup (item->uri), g_free);
  g_object_set_data_full (G_OBJECT (card), "album-name", g_strdup (item->name), g_free);

  card_update_playback (self, card);

  /* Resolving metadata is not a new artwork binding. Preserve both a displayed
   * cover and its in-flight request when the cover identity is unchanged.
   * Otherwise an innocuous title update flashes image -> placeholder -> image.
   * Cancel before installing a different identity, so a late result cannot
   * paint onto a card that now represents another cover. */
  if (g_strcmp0 (g_object_get_data (G_OBJECT (card), "cover-id"),
                 item->cover_id) != 0) {
    if (self->trace && g_object_get_data (G_OBJECT (card), "cover-shown"))
      self->trace_reset++;
    card_release_cover (card);
    g_object_set_data (G_OBJECT (card), "cover-failures", NULL);
    g_object_set_data_full (G_OBJECT (card), "cover-id",
                            g_strdup (item->cover_id), g_free);
  }

  /* Binding (and even mapping) includes a large offscreen pool. Let the
   * coalesced viewport scan select covers after GTK allocates the new cards;
   * do not eagerly decode every item or inspect a recycled card's old bounds. */
  if (item->cover_id && *item->cover_id)
    schedule_grid_settle (self);
}

static void
factory_unbind (GtkListItemFactory *factory, GtkListItem *list_item, gpointer user_data)
{
  SpotifyGtkAlbumGrid *self = user_data;
  GtkWidget *card = gtk_list_item_get_child (list_item);
  if (self->trace) self->trace_unbind++;
  if (card && self->bound_cards)
    g_ptr_array_remove_fast (self->bound_cards, card);
  if (!card)
    return;

  spotifygtk_playback_indicator_set (g_object_get_data (G_OBJECT (card), "playback-indicator"), FALSE, FALSE);
  g_object_set_data (G_OBJECT (card), "bound-album-item", NULL);
  g_object_set_data (G_OBJECT (card), "bound-position", NULL);

  /* Drop this card's reference on the texture. Without it a recycled card would
   * keep the old cover alive, and the retained set would grow with everything
   * ever scrolled past rather than with what is on screen. */
  card_release_cover (card);
  (void) factory; (void) user_data;
}

/*
 * A card that knows only its URI. Its name and cover are fetched when it first
 * scrolls into view -- see the CARD_NEEDS_RESOLVE emission in factory_bind().
 */
void
spotifygtk_album_grid_add_pending_card (SpotifyGtkAlbumGrid *self, const gchar *uri,
                                        const gchar *placeholder_title,
                                        const gchar *subtitle)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  g_return_if_fail (uri != NULL);

  g_autoptr(SpotifyGtkAlbumItem) item =
    album_item_new (uri, placeholder_title, subtitle, NULL);
  item->pending = TRUE;
  g_list_store_append (self->store, item);
}

/*
 * Fill in a pending card's details.
 *
 * Sets the fields on the item and repaints whichever card is currently showing
 * it, if any. Deliberately not a splice: replacing the item would destroy the
 * one a card is bound to and force a rebind with cover loads still in flight
 * against that card, which is what crashed when cards were patched before.
 * Updating in place touches no model structure at all.
 *
 * A card scrolled out of view has nothing to repaint, and does not need one --
 * the item holds the data, so it is correct on the next bind.
 */
static void
update_card_metadata (SpotifyGtkAlbumGrid *self, SpotifyGtkAlbumItem *item,
                      const gchar *title, const gchar *subtitle,
                      const gchar *cover_id, gboolean pending)
{
  g_free (item->name); item->name = g_strdup (title);
  g_free (item->artist); item->artist = g_strdup (subtitle);
  g_free (item->cover_id); item->cover_id = g_strdup (cover_id);
  item->pending = pending;
  if (!pending) item->resolving = FALSE;
  for (guint c = 0; c < self->bound_cards->len; c++) {
    GtkWidget *card = g_ptr_array_index (self->bound_cards, c);
    if (g_strcmp0 (g_object_get_data (G_OBJECT (card), "album-uri"), item->uri) == 0)
      card_apply_item (self, card, item);
  }
}

void
spotifygtk_album_grid_resolve_card (SpotifyGtkAlbumGrid *self, const gchar *uri,
                                    const gchar *title, const gchar *subtitle,
                                    const gchar *cover_id)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  g_return_if_fail (uri != NULL);

  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  for (guint i = 0; i < n; i++) {
    g_autoptr(SpotifyGtkAlbumItem) item =
      g_list_model_get_item (G_LIST_MODEL (self->store), i);
    if (!item || g_strcmp0 (item->uri, uri) != 0)
      continue;

    update_card_metadata (self, item, title, subtitle, cover_id, FALSE);

    /* A newly resolved artist may enter the current search results. */
    if (self->filter && self->filter_text && *self->filter_text)
      gtk_filter_changed (GTK_FILTER (self->filter), GTK_FILTER_CHANGE_DIFFERENT);

    return;
  }
}

/*
 * Drop the artwork of every bound card.
 *
 * A card holds a reference to its texture, so the cover cache cannot free one
 * that any card is still showing -- including cards on a page the user
 * navigated away from, which GTK keeps realised. Measured on a full library,
 * every cached cover sat at three references: the cache, the widget, and the
 * renderer. Clearing the widget's is what actually lets the memory go.
 *
 * The cover id is left in place, so scrolling back reloads it.
 */
void
spotifygtk_album_grid_release_covers (SpotifyGtkAlbumGrid *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  if (!self->bound_cards)
    return;

  for (guint i = 0; i < self->bound_cards->len; i++) {
    GtkWidget *card = g_ptr_array_index (self->bound_cards, i);
    /* Most overscan cards already show the placeholder. Avoid invalidating
     * their GTK images (and the whole grid) on every page switch. */
    card_release_cover (card);
  }
}

/* Ask every bound card for its artwork again; see the track list's version. */
/*
 * Render at full height inside somebody else's scroller. See the track list's
 * version -- same problem, same reason: a grid that is one section of a page
 * must not scroll independently of it.
 */
void
spotifygtk_album_grid_set_inline (SpotifyGtkAlbumGrid *self, gboolean inlined)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  if (!self->scroller)
    return;

  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (self->scroller),
                                  GTK_POLICY_NEVER,
                                  inlined ? GTK_POLICY_NEVER : GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_height (
    GTK_SCROLLED_WINDOW (self->scroller), inlined);
  gtk_widget_set_vexpand (self->scroller, !inlined);
  gtk_widget_set_vexpand (GTK_WIDGET (self), !inlined);
}

void
spotifygtk_album_grid_reload_covers (SpotifyGtkAlbumGrid *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  if (self->outer_model) {
    self->outer_active = TRUE;
    schedule_grid_settle (self);
  }
  if (!self->bound_cards)
    return;

  for (guint i = 0; i < self->bound_cards->len; i++)
    card_retry_cover (g_ptr_array_index (self->bound_cards, i), TRUE);
}

static void
on_outer_scrolled (GtkAdjustment *adjustment, gpointer data)
{
  SpotifyGtkAlbumGrid *self = data;
  schedule_grid_settle (self);
  self->last_scroll_us = g_get_monotonic_time ();
  (void) adjustment;
}

void
spotifygtk_album_grid_scan_outer_view (SpotifyGtkAlbumGrid *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  if (!self->outer_model) return;
  set_outer_suspended (self, !self->outer_active || !grid_near_outer_viewport (self));
}

void
spotifygtk_album_grid_set_outer_viewport (SpotifyGtkAlbumGrid *self, GtkScrolledWindow *outer)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  g_return_if_fail (GTK_IS_SCROLLED_WINDOW (outer));
  /* Set once when a Home shelf is constructed; callbacks disappear with it. */
  g_weak_ref_set (&self->outer_viewport, outer);
  self->outer_active = TRUE;
  if (!self->outer_model) {
    self->outer_model = g_object_ref (gtk_list_view_get_model (GTK_LIST_VIEW (self->view)));
    self->outer_factory = g_object_ref (gtk_list_view_get_factory (GTK_LIST_VIEW (self->view)));
    set_outer_suspended (self, TRUE);
  }
  /* Home owns one throttled scan for the entire page, rather than twenty
   * settle timers whose deadlines are postponed by every vertical frame. */
  if (!self->home_style) {
    g_signal_connect_object (gtk_scrolled_window_get_vadjustment (outer), "value-changed",
                            G_CALLBACK (on_outer_scrolled), self, 0);
    g_signal_connect_object (gtk_scrolled_window_get_vadjustment (outer), "changed",
                            G_CALLBACK (on_outer_scrolled), self, 0);
  }
  schedule_grid_settle (self);
}

void
spotifygtk_album_grid_suspend_outer_view (SpotifyGtkAlbumGrid *self)
{
  self->outer_active = FALSE;
  set_outer_suspended (self, TRUE);
}

gboolean
spotifygtk_album_grid_remove_uri (SpotifyGtkAlbumGrid *self, const gchar *uri)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self), FALSE);
  if (!uri || !self->store)
    return FALSE;

  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  for (guint i = 0; i < n; i++) {
    g_autoptr(SpotifyGtkAlbumItem) item =
      g_list_model_get_item (G_LIST_MODEL (self->store), i);
    if (item && g_strcmp0 (item->uri, uri) == 0) {
      g_list_store_remove (self->store, i);
      return TRUE;
    }
  }
  return FALSE;
}

void
spotifygtk_album_grid_clear (SpotifyGtkAlbumGrid *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  if (self->full_card_shelf && self->vadj) {
    spotifygtk_smooth_scroll_cancel (GTK_SCROLLED_WINDOW (self->scroller));
    gtk_adjustment_set_value (self->vadj, gtk_adjustment_get_lower (self->vadj));
  }
  g_list_store_remove_all (self->store);
}

void
spotifygtk_album_grid_reset_shelf (SpotifyGtkAlbumGrid *self)
{
  if (self->wrap)
    return;
  spotifygtk_smooth_scroll_cancel (GTK_SCROLLED_WINDOW (self->scroller));
  GtkListView *view = GTK_LIST_VIEW (self->view);
  GtkSelectionModel *selection = gtk_list_view_get_model (view);
  if (!selection)
    return;
  /* A new query has no meaningful anchor in the preceding query's rows.
   * Reattach the same selection model to clear GTK's private anchor and
   * pending focus-scroll request before it allocates the replacement. */
  g_object_ref (selection);
  gtk_list_view_set_model (view, NULL);
  if (self->vadj)
    gtk_adjustment_set_value (self->vadj,
                              gtk_adjustment_get_lower (self->vadj));
  gtk_list_view_set_model (view, selection);
  g_object_unref (selection);
  if (g_list_model_get_n_items (G_LIST_MODEL (self->store)))
    gtk_list_view_scroll_to (view, 0, GTK_LIST_SCROLL_NONE, NULL);
}

/*
 * Add one card directly, rather than deriving it from a track list.
 *
 * Playlists are not albums: they have no album URI to group by, and their
 * cover is not carried anywhere in the playlist itself, so the caller resolves
 * both separately and supplies the finished pieces.
 *
 * There is deliberately no way to patch a card after adding it. That meant
 * splicing the model, which destroys the item a bound card is showing and
 * forces a rebind while a cover load may still hold a borrowed pointer to that
 * card. It crashed when a playlist card was clicked while its art arrived.
 * Resolve first, add once.
 */
/*
 * Replace every card in one model change.
 *
 * clear() followed by add_card() in a loop is N+1 model mutations, and each
 * one destroys the items bound cards are showing and forces a rebind -- which
 * is the hazard add_card's comment below describes, and which crashed inside
 * GTK's own teardown when a cover landed during it. One splice has one
 * intermediate state instead of N.
 *
 * In-flight art is cancelled first: nothing should be holding a pointer into
 * a card that is about to be rebound.
 */
static void
set_card_specs (SpotifyGtkAlbumGrid       *self,
                const SpotifyGtkCardSpec  *cards,
                guint                      n_cards,
                gboolean                   pending)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  guint existing = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  gboolean same_order = existing == n_cards;
  for (guint i = 0; same_order && i < n_cards; i++) {
    g_autoptr(SpotifyGtkAlbumItem) item = g_list_model_get_item (G_LIST_MODEL (self->store), i);
    same_order = cards[i].uri && g_strcmp0 (cards[i].uri, item->uri) == 0;
  }
  if (same_order) {
    gboolean changed = FALSE;
    for (guint i = 0; i < n_cards; i++) {
      g_autoptr(SpotifyGtkAlbumItem) item = g_list_model_get_item (G_LIST_MODEL (self->store), i);
      changed |= g_set_str (&item->search_terms, cards[i].search_terms);
      const gchar *title = cards[i].title ? cards[i].title : cards[i].uri;
      const gchar *subtitle = cards[i].subtitle ? cards[i].subtitle : "";
      gboolean needs_metadata = pending &&
        (g_str_has_prefix (cards[i].uri, "spotify:playlist:") ||
         g_str_has_prefix (cards[i].uri, "spotify:artist:"));
      if (g_strcmp0 (item->name, title) || g_strcmp0 (item->artist, subtitle) ||
          g_strcmp0 (item->cover_id, cards[i].cover_id) || item->pending != needs_metadata) {
        update_card_metadata (self, item, title, subtitle, cards[i].cover_id, needs_metadata);
        changed = TRUE;
      }
    }
    if (changed && self->filter_text && *self->filter_text)
      gtk_filter_changed (GTK_FILTER (self->filter), GTK_FILTER_CHANGE_DIFFERENT);
    return;
  }

  guint previous_count = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  gboolean terms_changed = FALSE;
  guint common = 0;
  while (common < MIN (previous_count, n_cards))
    {
      g_autoptr (SpotifyGtkAlbumItem) existing
          = g_list_model_get_item (G_LIST_MODEL (self->store), common);
      if (g_strcmp0 (existing->uri, cards[common].uri))
        break;
      terms_changed |= g_set_str (&existing->search_terms, cards[common].search_terms);
      update_card_metadata (
          self, existing, cards[common].title ?: cards[common].uri,
          cards[common].subtitle ?: "", cards[common].cover_id,
          pending
              && (g_str_has_prefix (cards[common].uri, "spotify:playlist:")
                  || g_str_has_prefix (cards[common].uri, "spotify:artist:")));
      common++;
    }
  if (!common)
    spotifygtk_album_grid_release_covers (self);

  g_autofree gpointer *items = g_new0 (gpointer, MAX (n_cards, 1));
  guint n = 0;
  for (guint i = common; i < n_cards; i++)
    {
      if (!cards[i].uri)
        continue;
      SpotifyGtkAlbumItem *item = album_item_new (
          cards[i].uri, cards[i].title ? cards[i].title : cards[i].uri,
          cards[i].subtitle ? cards[i].subtitle : "", cards[i].cover_id);
      item->search_terms = g_strdup (cards[i].search_terms);
      item->pending
          = pending
            && (g_str_has_prefix (cards[i].uri, "spotify:playlist:")
                || g_str_has_prefix (cards[i].uri, "spotify:artist:"));
      items[n++] = item;
    }

  g_list_store_splice (self->store, common, previous_count - common, items, n);
  if (terms_changed && self->filter_text && *self->filter_text)
    gtk_filter_changed (GTK_FILTER (self->filter), GTK_FILTER_CHANGE_DIFFERENT);
  if (self->outer_model) schedule_grid_settle (self);


  for (guint i = 0; i < n; i++)
    g_object_unref (items[i]);
}

void
spotifygtk_album_grid_set_cards (SpotifyGtkAlbumGrid       *self,
                                 const SpotifyGtkCardSpec  *cards,
                                 guint                      n_cards)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  set_card_specs (self, cards, n_cards, FALSE);
}

void
spotifygtk_album_grid_replace_tail (SpotifyGtkAlbumGrid       *self,
                                    guint                      first,
                                    const SpotifyGtkCardSpec  *cards,
                                    guint                      n_cards)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  guint existing = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  g_return_if_fail (first <= existing);

  g_autofree gpointer *items = g_new0 (gpointer, MAX (n_cards, 1u));
  guint count = 0;
  for (guint i = 0; i < n_cards; i++) {
    if (cards[i].uri)
      items[count++] = album_item_new (cards[i].uri, cards[i].title,
                                       cards[i].subtitle, cards[i].cover_id);
  }
  g_list_store_splice (self->store, first, existing - first, items, count);
  for (guint i = 0; i < count; i++)
    g_object_unref (items[i]);
}

gchar *
spotifygtk_album_grid_dup_cover_id (SpotifyGtkAlbumGrid *self,
                                   const gchar *uri)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self), NULL);
  if (!uri) return NULL;
  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  for (guint i = 0; i < n; i++) {
    g_autoptr(SpotifyGtkAlbumItem) item =
      g_list_model_get_item (G_LIST_MODEL (self->store), i);
    if (g_strcmp0 (item->uri, uri) == 0)
      return g_strdup (item->cover_id);
  }
  return NULL;
}

GdkTexture *
spotifygtk_album_grid_ref_visible_cover (SpotifyGtkAlbumGrid *self,
                                          const gchar *uri)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self), NULL);
  if (!uri || !self->bound_cards)
    return NULL;

  for (guint i = 0; i < self->bound_cards->len; i++) {
    GtkWidget *card = g_ptr_array_index (self->bound_cards, i);
    if (g_strcmp0 (g_object_get_data (G_OBJECT (card), "album-uri"), uri) != 0 ||
        !g_object_get_data (G_OBJECT (card), "cover-shown"))
      continue;
    GtkImage *art = g_object_get_data (G_OBJECT (card), "art");
    GdkPaintable *paintable = art ? gtk_image_get_paintable (art) : NULL;
    if (GDK_IS_TEXTURE (paintable))
      return g_object_ref (GDK_TEXTURE (paintable));
  }
  return NULL;
}

void
spotifygtk_album_grid_set_pending_cards (SpotifyGtkAlbumGrid       *self,
                                         const SpotifyGtkCardSpec  *cards,
                                         guint                      n_cards)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  set_card_specs (self, cards, n_cards, TRUE);
}

void
spotifygtk_album_grid_add_card (SpotifyGtkAlbumGrid *self, const gchar *uri,
                                const gchar *title, const gchar *subtitle,
                                const gchar *cover_id)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  g_return_if_fail (uri != NULL);

  g_autoptr(SpotifyGtkAlbumItem) item =
    album_item_new (uri, title ? title : uri, subtitle ? subtitle : "",
                               cover_id);
  g_list_store_append (self->store, item);
}





void
spotifygtk_album_grid_set_pin_query (SpotifyGtkAlbumGrid    *self,
                                     SpotifyGtkAlbumPinQuery fn,
                                     gpointer                user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  self->pin_query      = fn;
  self->pin_query_data = user_data;
}

guint
spotifygtk_album_grid_set_from_tracks (SpotifyGtkAlbumGrid *self,
                                       GPtrArray           *tracks,
                                       guint                max_albums)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self), 0);

  g_list_store_remove_all (self->store);

  if (!tracks || tracks->len == 0)
    return 0;

  /* Distinct albums in first-seen order, so the cards line up with the order of
   * the track list they came from. Keys are borrowed from the live tracks
   * array, which outlives this call. */
  g_autoptr(GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);

  /* Collected first and spliced in one go. Appending per item emits
   * items-changed each time and the view revalidates on every one, which on a
   * library of several hundred albums is several hundred rounds of work to
   * show one list. */
  g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func (g_object_unref);

  for (guint i = 0; i < tracks->len && items->len < max_albums; i++) {
    const SpotifyNativeTrack *t = g_ptr_array_index (tracks, i);
    if (!t || !t->album_uri || !*t->album_uri)
      continue;
    if (g_hash_table_contains (seen, t->album_uri))
      continue;
    g_hash_table_add (seen, t->album_uri);

    g_ptr_array_add (items, album_item_new (t->album_uri, t->album,
                                            t->artists, t->cover_id));
  }

  guint existing = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  g_list_store_splice (self->store, 0, existing, items->pdata, items->len);

  return items->len;
}

static void
spotifygtk_album_grid_dispose (GObject *object)
{
  SpotifyGtkAlbumGrid *self = SPOTIFYGTK_ALBUM_GRID (object);

  /* Model detachment can change the adjustment; disconnect before cancelling
   * timers so teardown cannot schedule another geometry scan. */
  if (self->vadj) g_signal_handlers_disconnect_by_data (self->vadj, self);
  if (self->scroller) g_signal_handlers_disconnect_by_data (self->scroller, self);

  g_clear_handle_id (&self->geometry_idle, g_source_remove);

  /* The settle timer holds a plain pointer to this grid. */
  if (self->trace_id) {
    g_source_remove (self->trace_id);
    self->trace_id = 0;
  }
  if (self->settle_id) {
    g_source_remove (self->settle_id);
    self->settle_id = 0;
  }
  if (self->outer_restore_tick) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->outer_restore_tick);
    self->outer_restore_tick = 0;
  }
  if (self->outer_model) {
    gtk_list_view_set_model (GTK_LIST_VIEW (self->view), NULL);
    gtk_list_view_set_factory (GTK_LIST_VIEW (self->view), NULL);
  }
  g_clear_object (&self->outer_model);
  g_clear_object (&self->outer_factory);
  g_clear_pointer (&self->bound_cards, g_ptr_array_unref);
  g_clear_pointer (&self->playback_contexts, g_hash_table_unref);
  g_clear_pointer (&self->filter_text, g_free);
  g_clear_object (&self->filter);

  g_clear_object (&self->store);
  G_OBJECT_CLASS (spotifygtk_album_grid_parent_class)->dispose (object);
  self->vadj = NULL;
  self->scroller = self->view = NULL;
}

static void
spotifygtk_album_grid_finalize (GObject *object)
{
  g_weak_ref_clear (&SPOTIFYGTK_ALBUM_GRID (object)->outer_viewport);
  G_OBJECT_CLASS (spotifygtk_album_grid_parent_class)->finalize (object);
}

static void
spotifygtk_album_grid_class_init (SpotifyGtkAlbumGridClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = spotifygtk_album_grid_dispose;
  G_OBJECT_CLASS (klass)->finalize = spotifygtk_album_grid_finalize;

  signals[ALBUM_ACTIVATED] = g_signal_new (
    "album-activated", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
    NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);

  /* Both carry the album URI. Nothing is connected yet: the collection write
   * behind "Add to Liked Songs" is not implemented, and queueing an album
   * needs its track list resolved first. The menu is wired so the plumbing
   * can be exercised before either lands. */
  signals[ALBUM_ADD_TO_LIKED] = g_signal_new (
    "album-add-to-liked", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
    NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

  /* Emitted the first time a pending card is bound, i.e. scrolled into view.
   * The handler is expected to fetch its details and call resolve_card(). */
  signals[CARD_NEEDS_RESOLVE] = g_signal_new (
    "card-needs-resolve", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_FIRST, 0,
    NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

  signals[ALBUM_ADD_TO_QUEUE] = g_signal_new (
    "album-add-to-queue", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
    NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

  /* Toggle rather than pin/unpin as two signals: the menu already decided
   * which way it is going when it chose the label, and the store is the
   * authority either way. */
  signals[ALBUM_TOGGLE_PIN] = g_signal_new (
    "album-toggle-pin", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
    NULL, NULL, NULL, G_TYPE_NONE, 3,
    G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);

  /* Same three arguments as the pin, so it can share album_menu_emit_and_close;
   * only the uri and name are of any use to a rename. */
  signals[PLAYLIST_ARTWORK] = g_signal_new ("playlist-artwork", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
    NULL, NULL, NULL, G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
  signals[ALBUM_RENAME] = g_signal_new (
    "album-rename", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
    NULL, NULL, NULL, G_TYPE_NONE, 3,
    G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
}

static void
spotifygtk_album_grid_init (SpotifyGtkAlbumGrid *self)
{
  g_weak_ref_init (&self->outer_viewport, NULL);
  gtk_orientable_set_orientation (GTK_ORIENTABLE (self), GTK_ORIENTATION_VERTICAL);
  gtk_widget_set_hexpand (GTK_WIDGET (self), TRUE);
}

static SpotifyGtkAlbumGrid *
album_grid_new (gboolean wrap)
{
  SpotifyGtkAlbumGrid *self = g_object_new (SPOTIFYGTK_TYPE_ALBUM_GRID, NULL);
  self->wrap  = wrap;
  self->store = g_list_store_new (SPOTIFYGTK_TYPE_ALBUM_ITEM);
  self->filter = gtk_custom_filter_new (album_item_matches_filter, self, NULL);

  GtkListItemFactory *factory = gtk_signal_list_item_factory_new ();
  g_signal_connect (factory, "setup",  G_CALLBACK (factory_setup),  self);
  g_signal_connect (factory, "bind",   G_CALLBACK (factory_bind),   self);
  g_signal_connect (factory, "unbind", G_CALLBACK (factory_unbind), self);

  /* No-selection: cards are buttons, not a picker, so there is no selection
   * highlight to manage. */
  GtkFilterListModel *filtered = gtk_filter_list_model_new (
    G_LIST_MODEL (g_object_ref (self->store)),
    GTK_FILTER (g_object_ref (self->filter)));
  GtkNoSelection *model = gtk_no_selection_new (G_LIST_MODEL (filtered));

  GtkWidget *scroller = spotifygtk_smooth_scroll_new (
    wrap ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL);
  GtkWidget *view;

  if (wrap) {
    view = gtk_grid_view_new (GTK_SELECTION_MODEL (model), factory);
    gtk_grid_view_set_min_columns (GTK_GRID_VIEW (view), 1);
    gtk_grid_view_set_max_columns (GTK_GRID_VIEW (view), 8);
    gtk_widget_add_css_class (view, "album-gridview");

    gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroller),
                                    GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    /*
     * Non-overlay, matching every other scroller in the app. Overlay was tried
     * to reclaim the right-hand gutter and was the wrong trade: GTK draws an
     * overlay bar with a translucent trough that floats over the content, so
     * this one bar no longer looked like any of the others. The gutter is a
     * margin problem and is fixed as one -- see set_content_margins(), which
     * insets the cards while leaving the scroller itself flush right.
     */
    gtk_scrolled_window_set_overlay_scrolling (GTK_SCROLLED_WINDOW (scroller), FALSE);
    gtk_widget_set_vexpand (scroller, TRUE);
    gtk_widget_set_vexpand (GTK_WIDGET (self), TRUE);
  } else {
    view = gtk_list_view_new (GTK_SELECTION_MODEL (model), factory);
    gtk_orientable_set_orientation (GTK_ORIENTABLE (view),
                                    GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_add_css_class (view, "album-shelfview");

    gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroller),
                                    GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
    /* The bar gets its own strip under the cards rather than being drawn across
     * the artist line. */
    gtk_scrolled_window_set_overlay_scrolling (GTK_SCROLLED_WINDOW (scroller), FALSE);

    /*
     * Two things together, because natural-height propagation alone was not
     * enough: it raises the *natural* request, but a GtkBox under pressure
     * hands out minimum heights, and the minimum here is far below a card. The
     * cards stayed clipped -- title cut through its descenders, artist line
     * gone entirely, scrollbar sitting in the wound.
     *
     * min_content_height is the part a parent must honour. Sized from the art
     * plus a measured allowance for the two text rows, margins and the button's
     * padding, with SHELF_TEXT_ALLOWANCE deliberately generous: being a few
     * pixels over costs a few pixels of whitespace, being a few pixels under
     * costs a clipped title, and those are not symmetric mistakes.
     */
    gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (scroller), TRUE);
    gtk_scrolled_window_set_min_content_height (GTK_SCROLLED_WINDOW (scroller),
                                                CARD_ART_PX + SHELF_TEXT_ALLOWANCE);

    /*
     * And a hard floor on the widget itself, because the two settings above
     * were not enough on Home.
     *
     * On the scroller, not on the SpotifyGtkAlbumGrid box that wraps it. That
     * distinction is the entire bug: this widget is a vertical GtkBox, and the
     * shelf branch -- unlike the grid branch above -- never sets vexpand on its
     * scroller. A floor on the box therefore made the *box* 292px while the
     * scroller inside kept taking only its own natural height, so the dead
     * space appeared below the scrollbar and the cards stayed exactly as
     * squeezed as before. Constrain the thing whose height actually matters.
     */
    gtk_widget_set_size_request (scroller, -1,
                                 CARD_ART_PX + SHELF_TEXT_ALLOWANCE + SHELF_BAR_ALLOWANCE);

  }

  gtk_widget_set_hexpand (scroller, TRUE);
  if (GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (view),
      "gtk4-enhanced-replacement-anchor-version")) == 1)
    g_object_set_data (G_OBJECT (view), "gtk4-enhanced-replacement-anchor-v1", GUINT_TO_POINTER (1));
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroller), view);
  gtk_box_append (GTK_BOX (self), scroller);

  self->scroller = scroller;
  self->view     = view;

  /* Observe geometry on both layouts, including the horizontal shelf after
   * a sidebar resize or the first provisional ListView allocation. */
  g_signal_connect (scroller, "notify::width",
                    G_CALLBACK (on_grid_geometry_changed), self);
  g_signal_connect (scroller, "notify::height",
                    G_CALLBACK (on_grid_geometry_changed), self);

  self->bound_cards = g_ptr_array_new ();
  self->trace = wrap && g_getenv ("SPOTIFY_GRID_TRACE") != NULL;
  if (self->trace)
    self->trace_id = g_timeout_add (500, trace_grid, self);
  self->vadj = wrap
    ? gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scroller))
    : gtk_scrolled_window_get_hadjustment (GTK_SCROLLED_WINDOW (scroller));
  if (self->vadj) {
    g_signal_connect (self->vadj, "value-changed", G_CALLBACK (on_grid_scrolled), self);
    g_signal_connect (self->vadj, "changed", G_CALLBACK (on_grid_viewport_changed), self);
  }

  return self;
}

void
spotifygtk_album_grid_update_search_terms (SpotifyGtkAlbumGrid *self,
                                           const gchar *uri, const gchar *terms)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self) && uri);
  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  for (guint i = 0; i < n; i++) {
    g_autoptr(SpotifyGtkAlbumItem) item = g_list_model_get_item (G_LIST_MODEL (self->store), i);
    if (g_strcmp0 (item->uri, uri)) continue;
    gboolean matched = album_item_matches_filter (item, self);
    if (g_set_str (&item->search_terms, terms) && matched != album_item_matches_filter (item, self))
      gtk_filter_changed (GTK_FILTER (self->filter), GTK_FILTER_CHANGE_DIFFERENT);
    return;
  }
}

void
spotifygtk_album_grid_set_filter_text (SpotifyGtkAlbumGrid *self,
                                       const gchar         *text)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));

  g_autofree gchar *folded = g_utf8_casefold (text ? text : "", -1);
  g_strstrip (folded);
  if (g_strcmp0 (self->filter_text, folded) == 0)
    return;
  g_free (self->filter_text);
  self->filter_text = g_steal_pointer (&folded);
  gtk_filter_changed (GTK_FILTER (self->filter), GTK_FILTER_CHANGE_DIFFERENT);
}

/* The scrolling adjustment, so a page can react to scroll position -- the
 * Library uses it to fold its header away. NULL before the view is built. */
GtkAdjustment *
spotifygtk_album_grid_get_vadjustment (SpotifyGtkAlbumGrid *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self), NULL);
  if (!self->scroller)
    return NULL;
  return gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scroller));
}

void
spotifygtk_album_grid_log_stats (SpotifyGtkAlbumGrid *self, const gchar *context)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));

  guint mapped = 0;
  guint painted = 0;
  for (guint i = 0; self->bound_cards && i < self->bound_cards->len; i++) {
    GtkWidget *card = g_ptr_array_index (self->bound_cards, i);
    if (gtk_widget_get_mapped (card))
      mapped++;
    if (g_object_get_data (G_OBJECT (card), "cover-shown"))
      painted++;
  }
  g_message ("grid stats (%s): %u model items, %u bound cards, %u mapped, %u holding covers",
             context ? context : "",
             self->store ? g_list_model_get_n_items (G_LIST_MODEL (self->store)) : 0,
             self->bound_cards ? self->bound_cards->len : 0,
             mapped, painted);
}

/*
 * Inset the cards without insetting the scrollbar.
 *
 * A page that puts its own margin on this whole widget pushes the scrollbar
 * inward along with the content, which stacks the bar's width on top of the
 * page margin and leaves a dead gutter -- ~80px against ~35px on the other
 * side, which is what it looked like. Applying the inset to the view instead
 * keeps the bar flush with the page edge, where every other scroller in the
 * app puts it, and lets the cards sit at whatever margin the page wants.
 */
void
spotifygtk_album_grid_set_content_margins (SpotifyGtkAlbumGrid *self,
                                           int start, int end)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  if (!self->view)
    return;
  if (self->full_card_shelf) {
    self->shelf_leading_inset = start;
    for (guint i = 0; i < self->bound_cards->len; i++) {
      GtkWidget *card = self->bound_cards->pdata[i];
      gtk_widget_set_margin_start (card, GPOINTER_TO_UINT (
        g_object_get_data (G_OBJECT (card), "bound-position")) == 1 ? start : 0);
    }
  } else {
    gtk_widget_set_margin_start (self->view, start);
  }
  gtk_widget_set_margin_end (self->view, end);
}

void
spotifygtk_album_grid_set_home_style (SpotifyGtkAlbumGrid *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  self->home_style = TRUE;
  gtk_widget_add_css_class (GTK_WIDGET (self), "home-shelf");
  /* EXTERNAL hides the bar without disabling horizontal adjustment, touchpad,
   * eased wheel or keyboard scrolling (NEVER would change the viewport). */
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (self->scroller),
                                  GTK_POLICY_EXTERNAL, GTK_POLICY_NEVER);
  gtk_scrolled_window_set_min_content_height (GTK_SCROLLED_WINDOW (self->scroller),
                                              CARD_ART_PX + SHELF_TEXT_ALLOWANCE);
  gtk_widget_set_size_request (self->scroller, -1, CARD_ART_PX + SHELF_TEXT_ALLOWANCE);
  spotifygtk_album_grid_set_content_margins (self, 0, 0);
}

SpotifyGtkAlbumGrid *
spotifygtk_album_grid_new_shelf (void)
{
  return album_grid_new (FALSE);
}

SpotifyGtkAlbumGrid *
spotifygtk_album_grid_new_grid (void)
{
  return album_grid_new (TRUE);
}

GtkScrolledWindow *
spotifygtk_album_grid_get_scroller (SpotifyGtkAlbumGrid *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self), NULL);
  return GTK_SCROLLED_WINDOW (self->scroller);
}

void
spotifygtk_album_grid_set_free_shelf_scroll (SpotifyGtkAlbumGrid *self, gboolean enabled)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  self->free_shelf_scroll = !!enabled;
}

void
spotifygtk_album_grid_set_full_card_shelf (SpotifyGtkAlbumGrid *self,
                                           gboolean enabled)
{
  g_return_if_fail (SPOTIFYGTK_IS_ALBUM_GRID (self));
  g_return_if_fail (!self->wrap);
  self->full_card_shelf = !!enabled;
  if (enabled)
    gtk_widget_add_css_class (self->view, "search-album-shelf");
  else
    gtk_widget_remove_css_class (self->view, "search-album-shelf");
  /* GTK omits automatic scrollbars from the minimum request. Reserve the
   * full themed strip (including trough margins) outside the hover surface.
   * Home has an external adjustment and no visible bar. */
  if (!self->home_style) {
    GtkWidget *bar = gtk_scrolled_window_get_hscrollbar (GTK_SCROLLED_WINDOW (self->scroller));
    gint bar_height = 0;
    if (enabled)
      gtk_widget_measure (bar, GTK_ORIENTATION_VERTICAL, -1, &bar_height, NULL, NULL, NULL);
    gtk_widget_set_size_request (self->scroller, -1, CARD_ART_PX + SHELF_TEXT_ALLOWANCE +
                                 MAX (bar_height, SHELF_BAR_ALLOWANCE));
  }
  self->shelf_width = 0;
  update_shelf_widths (self);
}
