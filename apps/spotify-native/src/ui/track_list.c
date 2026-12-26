/*
 * track_list.c — Virtualised scrolling list of tracks.
 *
 * GtkListView, not GtkListBox: the old list built one widget per row, so a
 * few-hundred-track listing meant hundreds of live widgets each fetching a
 * cover, which grew memory without bound and eventually crashed. GtkListView
 * keeps a small pool of row widgets — roughly the visible count plus a
 * buffer — and recycles them as the list scrolls, so a list of any length
 * costs the same handful of widgets and covers.
 *
 * The model is a GListStore of SpotifyGtkTrackItem. Marking a different row
 * as playing updates that item, which signals only its bound row, rather
 * than rebuilding anything.
 *
 * The public API is unchanged from the GtkListBox version, so the pages did
 * not need to change.
 */

#include "track_list.h"
#include "content_filter.h"
#include "context_menu.h"
#include "cover_loader.h"
#include "frame_stats.h"
#include "layout_policy.h"
#include "smooth_scroll.h"
#include "spotify/track_meta.h"
#include "track_item.h"
#include "track_row.h"
#include <math.h>

typedef struct {
  GtkCssProvider *provider;
  guint update;
  gint extent;
} HeaderBackdropExtent;

static void
header_backdrop_extent_free (gpointer data)
{
  HeaderBackdropExtent *state = data;
  g_clear_handle_id (&state->update, g_source_remove);
  g_clear_object (&state->provider);
  g_free (state);
}

static gboolean
apply_header_backdrop_extent (gpointer data)
{
  HeaderBackdropExtent *state = data;
  state->update = 0;
  /* Equal padding and negative margin leave content coordinates, viewport
   * size and scroll range unchanged, while expanding the list's paint area
   * so GTK allocates the preceding rows needed by the whole glass band. */
  g_autofree gchar *css = g_strdup_printf (
    "listview.track-listview { padding-top: %dpx; margin-top: -%dpx; }",
    state->extent, state->extent);
  gtk_css_provider_load_from_string (state->provider, css);
  return G_SOURCE_REMOVE;
}

static void
ensure_header_backdrop_extent (GtkWidget *view, gint extent)
{
  HeaderBackdropExtent *state = g_object_get_data (G_OBJECT (view), "header-backdrop-extent");
  if (!state) {
    state = g_new0 (HeaderBackdropExtent, 1);
    state->provider = gtk_css_provider_new ();
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gtk_style_context_add_provider (gtk_widget_get_style_context (view),
      GTK_STYLE_PROVIDER (state->provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    G_GNUC_END_IGNORE_DEPRECATIONS
    g_object_set_data_full (G_OBJECT (view), "header-backdrop-extent",
                            state, header_backdrop_extent_free);
  }
  if (state->extent == extent)
    return;
  state->extent = extent;
  /* Apply after snapshot; changing CSS during drawing invalidates allocation. */
  if (!state->update)
    state->update = g_idle_add (apply_header_backdrop_extent, state);
}

static graphene_rect_t
header_backdrop_clip (GtkWidget *page, const graphene_rect_t *band)
{
  graphene_rect_t clip = *band;
  GtkNative *native = gtk_widget_get_native (page);
  graphene_point_t edge = GRAPHENE_POINT_INIT (0, band->origin.y + band->size.height);
  graphene_point_t next = GRAPHENE_POINT_INIT (0, edge.y + 1);
  graphene_point_t native_edge, native_next;
  if (native && gtk_widget_compute_point (page, GTK_WIDGET (native), &edge, &native_edge) &&
      gtk_widget_compute_point (page, GTK_WIDGET (native), &next, &native_next)) {
    double surface_x, surface_y;
    gtk_native_get_surface_transform (native, &surface_x, &surface_y);
    double scale = gdk_surface_get_scale (gtk_native_get_surface (native));
    double pixel_edge = (native_edge.y + surface_y) * scale;
    double pixels_per_unit = fabs (native_next.y - native_edge.y) * scale;
    if (pixels_per_unit > 0)
      clip.size.height += MAX (0, ceil (pixel_edge - 0.00001) - pixel_edge) / pixels_per_unit;
  }
  return clip;
}

static float
snapshot_header_backdrop (GtkWidget *page, GtkWidget *content,
                          GtkScrolledWindow *scroller, const gchar *palette_color,
                          GtkSnapshot *snapshot)
{
  graphene_rect_t content_bounds;
  if (!gtk_widget_compute_bounds (content, page, &content_bounds))
    return 0;
  float left = gtk_widget_get_margin_start (page);
  float right = gtk_widget_get_margin_end (page);
  float top = gtk_widget_get_margin_top (page);
  float height = content_bounds.origin.y + top;
  float width = gtk_widget_get_width (page) + left + right;
  if (width <= 0 || height <= 0)
    return 0;

  /* Named palette colours are still exposed through GtkStyleContext in GTK4.
   * Keep that lookup here; it neither changes CSS nor requests layout. */
  GdkRGBA tint;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  gboolean have_tint = gtk_style_context_lookup_color (
    gtk_widget_get_style_context (page), palette_color, &tint);
  G_GNUC_END_IGNORE_DEPRECATIONS
  if (!have_tint)
    return 0;
  float painted_edge = 0;
  gint64 work_started = spotifygtk_frame_stats_work_begin ();
  GskColorStop stops[] = { { 0.0f, tint }, { 1.0f, tint } };
  stops[0].color.alpha = 0.92f;
  stops[1].color.alpha = 0;
  graphene_rect_t band = GRAPHENE_RECT_INIT (-left, -top, width, height);
  graphene_point_t start = GRAPHENE_POINT_INIT (0, -top);
  graphene_point_t end = GRAPHENE_POINT_INIT (0, content_bounds.origin.y);

  /* Replay the preceding list items from the extended paint area. The visible
   * content coordinates, scroll range and scrollbar allocation stay intact. */
  GtkWidget *view = gtk_scrolled_window_get_child (scroller);
  if (GTK_IS_LIST_VIEW (view)) {
    /* Keep normal row drawing inside the original list viewport. Only the
     * separately frosted backdrop may use its expanded paint allocation. */
    gtk_widget_set_overflow (gtk_widget_get_parent (GTK_WIDGET (scroller)), GTK_OVERFLOW_HIDDEN);
    ensure_header_backdrop_extent (view, (gint) ceilf (height + 54));
  }
  graphene_point_t zero = GRAPHENE_POINT_INIT (0, 0), origin;
  if (view && gtk_widget_compute_point (view, page, &zero, &origin)) {
    GtkSnapshot *backdrop = gtk_snapshot_new ();
    graphene_rect_t sample;
    /* The strongest blur needs source pixels up to three radii away. */
    graphene_rect_inset_r (&band, -54, -54, &sample);
    gtk_snapshot_push_clip (backdrop, &sample);
    gtk_snapshot_append_color (backdrop, &tint, &sample);
    gtk_snapshot_translate (backdrop, &origin);
    for (GtkWidget *item = gtk_widget_get_first_child (view); item;
         item = gtk_widget_get_next_sibling (item)) {
      graphene_rect_t item_bounds;
      if (gtk_widget_get_mapped (item) &&
          gtk_widget_compute_bounds (item, page, &item_bounds) &&
          graphene_rect_intersection (&item_bounds, &sample, NULL))
        gtk_widget_snapshot_child (view, item, backdrop);
    }
    gtk_snapshot_pop (backdrop);
    g_autoptr(GskRenderNode) node = gtk_snapshot_free_to_node (backdrop);
    if (node) {
      const GskColorStop mask[] = {
        { 0.0f, { 1, 1, 1, 1 } }, { 1.0f, { 1, 1, 1, 0 } },
      };
      /* The sharp replay and the scroller meet at the same logical edge.
       * At fractional scale their antialiased clips leave partial coverage
       * under source-over compositing. Back the shared device pixel fully;
       * the blur and tint still fade to zero at the original header edge. */
      graphene_rect_t backing_clip = header_backdrop_clip (page, &band);
      painted_edge = backing_clip.origin.y + backing_clip.size.height;
      gtk_snapshot_push_clip (snapshot, &backing_clip);
      gtk_snapshot_append_node (snapshot, node);
      /* Both frosting and tint fade continuously to clear at the lower edge.
       * Controls are drawn afterwards and remain sharp. */
      gtk_snapshot_push_mask (snapshot, GSK_MASK_MODE_ALPHA);
      gtk_snapshot_append_linear_gradient (snapshot, &band, &start, &end,
                                            mask, G_N_ELEMENTS (mask));
      gtk_snapshot_pop (snapshot);
      gtk_snapshot_push_blur (snapshot, 18);
      gtk_snapshot_append_node (snapshot, node);
      gtk_snapshot_pop (snapshot);
      gtk_snapshot_pop (snapshot);
      gtk_snapshot_pop (snapshot);
    }
  }
  gtk_snapshot_append_linear_gradient (snapshot, &band, &start, &end,
                                        stops, G_N_ELEMENTS (stops));
  spotifygtk_frame_stats_work_end (page, SPOTIFYGTK_FRAME_WORK_GLASS, work_started);
  return painted_edge;
}

static void
snapshot_scrolled_header_transparency (GtkWidget *page, GtkWidget *content,
                                       GtkScrolledWindow *scroller, const gchar *palette_color,
                                       GtkSnapshot *snapshot)
{
  float edge = snapshot_header_backdrop (page, content, scroller, palette_color, snapshot);
  GtkWidget *content_root = content;
  while (gtk_widget_get_parent (content_root) && gtk_widget_get_parent (content_root) != page)
    content_root = gtk_widget_get_parent (content_root);
  /* Use the same device-pixel boundary for both halves. An opaque texture
   * drawn through a second fractional clip can otherwise overwrite the
   * covered edge with another partially covered pixel. */
  graphene_rect_t clip = GRAPHENE_RECT_INIT (-gtk_widget_get_margin_start (page), edge,
    gtk_widget_get_width (page) + gtk_widget_get_margin_start (page) +
      gtk_widget_get_margin_end (page),
    MAX (0, gtk_widget_get_height (page) + gtk_widget_get_margin_bottom (page) - edge));
  for (GtkWidget *child = gtk_widget_get_first_child (page); child;
       child = gtk_widget_get_next_sibling (child)) {
    gboolean clipped = child == content_root && edge > 0;
    if (clipped) gtk_snapshot_push_clip (snapshot, &clip);
    gtk_widget_snapshot_child (page, child, snapshot);
    if (clipped) gtk_snapshot_pop (snapshot);
  }
}

void
spotifygtk_snapshot_menu_header_transparency (GtkWidget *menu, GtkScrolledWindow *scroller,
                                               GtkSnapshot *snapshot)
{
  snapshot_scrolled_header_transparency (menu, GTK_WIDGET (scroller), scroller, "bg_card", snapshot);
}

void
spotifygtk_snapshot_scrolled_header_transparency (GtkWidget *page, GtkWidget *content,
                                                   GtkScrolledWindow *scroller,
                                                   GtkSnapshot *snapshot)
{
  snapshot_scrolled_header_transparency (page, content, scroller, "bg_content", snapshot);
}

void
spotifygtk_snapshot_header_transparency (GtkWidget *page, GtkWidget *content,
                                          SpotifyGtkTrackList *tracks,
                                          GtkSnapshot *snapshot)
{
  spotifygtk_snapshot_scrolled_header_transparency (page, content,
    spotifygtk_track_list_get_scroller (tracks), snapshot);
}

struct _SpotifyGtkTrackList {
  GtkBox parent_instance;

  GtkLabel    *status;
  SpotifyGtkTrackSectionFunc section_factory;
  gpointer section_data;
  gboolean sectioned;
  GtkListView *list;
  GListStore  *store;
  GtkWidget   *page_header; /* owned; first virtual item scrolls with rows */
  gdouble      page_header_height; /* last allocation, even after header unbind */

  gboolean numbered;
  gint row_margin_start;
  gint row_margin_end;
  gboolean show_type;
  gboolean show_album;
  gboolean show_cover;
  gboolean show_like;   /* hearts hidden on the Liked Songs page */

  /*
   * URIs known to be liked -- BORROWED from the window, not owned.
   *
   * Each list used to keep its own copy, filled by fanning every liked URI out
   * to every list as the collection was read. On a 4806-track library that is
   * five hash tables holding five copies of every string, built by a loop over
   * (URIs x lists x bound rows). One shared table costs one copy and no fan-out.
   */
  GHashTable *liked_set;
  GHashTable *unavailable_set;   /* borrowed, like liked_set */
  gchar      *playing_uri;
  gboolean    playing;
  gboolean allow_moves;
  SpotifyGtkTrackItem *moving;
  GtkWidget *move_hint;
  double drag_x, drag_y;
  guint move_tick;
  gint64 drag_frame_us;
  gboolean dragging;
  gchar      *playlist_uri;      /* set only while showing a playlist */

  /* Scroll settle detection. Cover loading is suppressed while the adjustment
   * is moving and resumed once it has been still for SETTLE_MS. */
  GtkAdjustment *vadj;         /* borrowed */
  GtkWidget     *scroller;     /* borrowed; NULL-safe */
  GtkWidget     *viewport_scroller; /* outer scroller for an inline list */
  guint          settle_id;
  gint64         last_scroll_us;
  gboolean       scrolling;
  GPtrArray     *bound_rows;   /* borrowed SpotifyGtkTrackRow*, live bindings */

  /* Optional velocity-aware artwork ownership, enabled on Liked Songs only. */
  gboolean       velocity_overscan;
  guint          overscan_idle_id;
  gboolean       overscan_valid;
  gboolean       overscan_reconcile; /* bindings changed within the same range */
  guint          overscan_first;
  guint          overscan_last;
  gdouble        scroll_velocity;       /* exponentially smoothed px/second */
  gdouble        velocity_last_value;
  gint64         velocity_last_us;

  /* SPOTIFY_SCROLL_STATS collects counters in hot callbacks and writes one
   * summary after a gesture. No per-frame formatting or file I/O. */
  gboolean       trace_scroll;
  gint64         trace_started_us;
  gint64         trace_last_adjustment_us;
  gint64         trace_max_adjustment_gap_us;
  gint64         trace_overscan_us;
  gint64         trace_max_overscan_us;
  gint64         trace_scan_scheduled_us;
  gint64         trace_max_scan_wait_us;
  guint          trace_adjustments;
  guint          trace_binds;
  guint          trace_unbinds;
  guint          trace_peak_bound;
  guint          trace_overscan_runs;
  guint          trace_retry_calls;
  guint          trace_release_calls;
  guint          trace_hover_enters;
  guint          trace_hover_leaves;
  guint          trace_visible_first;
  guint          trace_visible_last;
  guint          trace_window_first;
  guint          trace_window_last;
  gboolean       trace_smooth_target;
  gboolean       trace_report_pending;
};

/*
 * Long enough that an eased wheel scroll is treated as one gesture rather than
 * a run of separate ones, short enough that art appears promptly after
 * stopping. The animation itself runs ~150ms, so anything below that would
 * fire mid-scroll and defeat the purpose.
 */
#define SETTLE_MS 180

/* Rows warmed either side of the visible range once the scroll settles, in the
 * direction of travel. Bounded deliberately: this is meant to make the next
 * flick start warm, not to fetch the whole collection. */
#define PREFETCH_ROWS 24

#define OVERSCAN_BASE_AHEAD 8
#define OVERSCAN_MAX_AHEAD  32
/* Keep a viewport of recently passed covers warm. Reversing direction used
 * to request/decode them again immediately after they were released, causing
 * the pronounced bottom-to-top hitch despite a smooth downward pass. Row
 * covers are 96px; twelve extra retained textures are a small fixed cost. */
#define OVERSCAN_TRAILING   16
#define OVERSCAN_HORIZON_S  0.12
#define PAGE_HEADER_PLACEHOLDER_URI "spotifygtk:page-header"
#define SECTION_HEADER_PLACEHOLDER_URI "spotifygtk:section-header"

G_DEFINE_FINAL_TYPE (SpotifyGtkTrackList, spotifygtk_track_list, GTK_TYPE_BOX)

static gboolean update_velocity_overscan (gpointer user_data);

/* Model-position estimates are useful for prefetch but must never evict a
 * texture from a row GTK is actually showing. Keep this check to mapped rows
 * and one row of slack so it remains cheap even with ListView's large pool. */
static gboolean
row_in_allocated_viewport (SpotifyGtkTrackList *self, GtkWidget *row)
{
  GtkWidget *viewport = self->viewport_scroller ? self->viewport_scroller
                                                : self->scroller;
  if (!viewport || !gtk_widget_get_mapped (row))
    return FALSE;

  graphene_rect_t bounds;
  if (!gtk_widget_compute_bounds (row, viewport, &bounds))
    return FALSE;
  gdouble margin = MAX (bounds.size.height, 1.0);
  return bounds.origin.y + bounds.size.height > -margin &&
         bounds.origin.y < gtk_widget_get_height (viewport) + margin;
}
static void trace_scroll_end (SpotifyGtkTrackList *self);

static void
trace_scroll_begin (SpotifyGtkTrackList *self, gint64 now)
{
  if (!self->trace_scroll)
    return;
  /* A new gesture can arrive before the previous settle reconciliation gets
   * its idle turn. Do not lose its counters while resetting this sample. */
  if (self->trace_report_pending)
    trace_scroll_end (self);
  self->trace_report_pending = FALSE;
  self->trace_started_us = now;
  self->trace_last_adjustment_us = 0;
  self->trace_max_adjustment_gap_us = 0;
  self->trace_overscan_us = 0;
  self->trace_max_overscan_us = 0;
  self->trace_max_scan_wait_us = 0;
  self->trace_adjustments = 0;
  self->trace_binds = 0;
  self->trace_unbinds = 0;
  self->trace_peak_bound = self->bound_rows ? self->bound_rows->len : 0;
  self->trace_overscan_runs = 0;
  self->trace_retry_calls = 0;
  self->trace_release_calls = 0;
  self->trace_hover_enters = 0;
  self->trace_hover_leaves = 0;
  self->trace_visible_first = self->trace_visible_last = 0;
  self->trace_window_first = self->trace_window_last = 0;
  self->trace_smooth_target = FALSE;
}

static void
trace_scroll_adjustment (SpotifyGtkTrackList *self, gint64 now)
{
  if (!self->trace_scroll)
    return;
  self->trace_adjustments++;
  if (self->trace_last_adjustment_us)
    self->trace_max_adjustment_gap_us = MAX (
      self->trace_max_adjustment_gap_us, now - self->trace_last_adjustment_us);
  self->trace_last_adjustment_us = now;
}

static void
trace_overscan_end (SpotifyGtkTrackList *self, gint64 started_us)
{
  if (!self->trace_scroll || !self->trace_started_us)
    return;
  gint64 elapsed = g_get_monotonic_time () - started_us;
  self->trace_overscan_us += elapsed;
  self->trace_max_overscan_us = MAX (self->trace_max_overscan_us, elapsed);
  if (self->trace_report_pending) {
    self->trace_report_pending = FALSE;
    trace_scroll_end (self);
  }
}

static void
trace_scroll_end (SpotifyGtkTrackList *self)
{
  if (!self->trace_scroll || !self->trace_started_us)
    return;
  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  guint covers_shown = 0;
  for (guint i = 0; i < self->bound_rows->len; i++)
    covers_shown += spotifygtk_track_row_has_cover (
      g_ptr_array_index (self->bound_rows, i));
  g_message ("track-list-profile: duration=%.1fms model=%u bound=%u"
             " bound-peak=%u binds=%u unbinds=%u adjustments=%u"
             " max-adjustment-gap=%.1fms overscan-runs=%u"
             " overscan-total=%.1fms overscan-max=%.1fms scan-wait-max=%.1fms"
             " visible=%u..%u window=%u..%u smooth-target=%s"
             " cover-retry-calls=%u cover-release-calls=%u"
             " covers-shown=%u hover-in=%u hover-out=%u",
             (g_get_monotonic_time () - self->trace_started_us) / 1000.0,
             n, self->bound_rows->len, self->trace_peak_bound,
             self->trace_binds, self->trace_unbinds, self->trace_adjustments,
             self->trace_max_adjustment_gap_us / 1000.0,
             self->trace_overscan_runs, self->trace_overscan_us / 1000.0,
             self->trace_max_overscan_us / 1000.0,
             self->trace_max_scan_wait_us / 1000.0,
             self->trace_visible_first, self->trace_visible_last,
             self->trace_window_first, self->trace_window_last,
             self->trace_smooth_target ? "yes" : "no",
             self->trace_retry_calls, self->trace_release_calls,
             covers_shown,
             self->trace_hover_enters, self->trace_hover_leaves);
  self->trace_started_us = 0;
  self->trace_report_pending = FALSE;
}

static gboolean
is_page_header_placeholder (const SpotifyNativeTrack *track)
{
  return track && g_strcmp0 (track->uri, PAGE_HEADER_PLACEHOLDER_URI) == 0;
}

static gboolean
is_section_header_placeholder (const SpotifyNativeTrack *track)
{
  return track && g_strcmp0 (track->uri, SECTION_HEADER_PLACEHOLDER_URI) == 0;
}

/* Grouping belongs to this view, never to a playable track passed to another
 * page, the queue or Liked Songs. Preserve the separate device-only marker. */
static SpotifyGtkTrackItem *
playable_item_new (SpotifyGtkTrackList *self, const SpotifyNativeTrack *track, guint number)
{
  SpotifyNativeTrack playable = *track;
  playable.section_title = NULL;
  if (track->section_title)
    playable.section_detail = NULL;
  SpotifyGtkTrackItem *item = spotifygtk_track_item_new (&playable, number);
  gboolean current = track->uri && self->playing_uri &&
    g_str_equal (track->uri, self->playing_uri);
  spotifygtk_track_item_set_playing (item, current, current && !self->playing);
  return item;
}

static GtkWidget *
section_heading_new (const SpotifyNativeTrack *track)
{
  GtkWidget *header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_margin_top (header, 18);
  GtkWidget *title = gtk_label_new (track->section_title);
  gtk_widget_set_margin_start (title, 8);
  gtk_widget_add_css_class (title, "section-heading");
  gtk_label_set_xalign (GTK_LABEL (title), 0);
  gtk_label_set_ellipsize (GTK_LABEL (title), PANGO_ELLIPSIZE_END);
  gtk_widget_set_hexpand (title, TRUE);
  gtk_box_append (GTK_BOX (header), title);
  GtkWidget *detail = gtk_label_new (track->section_detail);
  gtk_widget_set_margin_end (detail, 8);
  gtk_widget_add_css_class (detail, "dim-text");
  gtk_widget_set_valign (detail, GTK_ALIGN_END);
  gtk_box_append (GTK_BOX (header), detail);
  return header;
}

static void
ensure_page_header_placeholder (SpotifyGtkTrackList *self)
{
  if (!self->page_header ||
      g_list_model_get_n_items (G_LIST_MODEL (self->store)) != 0)
    return;
  SpotifyNativeTrack placeholder = { .uri = PAGE_HEADER_PLACEHOLDER_URI };
  g_autoptr(SpotifyGtkTrackItem) item = spotifygtk_track_item_new (&placeholder, 0);
  g_list_store_append (self->store, item);
}

/* A page header occupies the first virtual item. Keep its sentinel at
 * position zero for the list's entire lifetime so model replacement does not
 * remove the entry or leave a new scroll anchor behind. */
static guint
header_prefix_len (SpotifyGtkTrackList *self)
{
  return self->page_header ? 1u : 0u;
}

static void
schedule_velocity_overscan (SpotifyGtkTrackList *self)
{
  if (self->velocity_overscan && self->overscan_idle_id == 0) {
    if (self->trace_scroll)
      self->trace_scan_scheduled_us = g_get_monotonic_time ();
    self->overscan_idle_id = g_idle_add_full (SPOTIFYGTK_ARTWORK_PRIORITY,
                                             update_velocity_overscan, self, NULL);
  }
}

static gboolean
position_in_overscan (SpotifyGtkTrackList *self, guint position)
{
  return self->overscan_valid &&
         position >= self->overscan_first && position <= self->overscan_last;
}

/*
 * Select requests by model position, not by which widgets GTK happened to
 * bind. The adjustment supplies a stable row extent even though GtkListView's
 * recycling pool is much larger than the viewport.
 */
static gboolean
update_velocity_overscan (gpointer user_data)
{
  SpotifyGtkTrackList *self = user_data;
  self->overscan_idle_id = 0;
  if (self->trace_scroll && self->trace_scan_scheduled_us) {
    self->trace_max_scan_wait_us = MAX (self->trace_max_scan_wait_us,
      g_get_monotonic_time () - self->trace_scan_scheduled_us);
    self->trace_scan_scheduled_us = 0;
  }
  gint64 started_us = self->trace_scroll && self->trace_started_us
    ? g_get_monotonic_time () : 0;
  if (started_us)
    self->trace_overscan_runs++;

  guint prefix = header_prefix_len (self);
  guint count = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  guint n = count > prefix ? count - prefix : 0;
  if (!self->velocity_overscan || !self->vadj || n == 0) {
    trace_overscan_end (self, started_us);
    return G_SOURCE_REMOVE;
  }

  gdouble upper = gtk_adjustment_get_upper (self->vadj);
  gdouble page = gtk_adjustment_get_page_size (self->vadj);
  gdouble value = gtk_adjustment_get_value (self->vadj);
  if (upper <= 0 || page <= 0) {
    trace_overscan_end (self, started_us);
    return G_SOURCE_REMOVE;
  }

  /* An inline list's adjustment belongs to the whole compound page. Convert
   * the outer scroll position into this list's own coordinates; otherwise a
   * discography below a hero/header treats those pixels as dozens of rows and
   * warms the wrong covers. */
  gdouble list_origin = 0.0;
  if (self->viewport_scroller) {
    graphene_rect_t bounds;
    if (gtk_widget_compute_bounds (GTK_WIDGET (self->list),
                                   self->viewport_scroller, &bounds)) {
      list_origin = bounds.origin.y + value;
      upper = bounds.size.height;
      value = MAX (0.0, value - list_origin);
    }
  }

  /* GtkListView's upper bound includes the section header, but the model
   * count contains only tracks. Dividing that larger height by the number of
   * tracks drifts the estimated position several rows behind by the bottom
   * of Search, releasing covers while their rows are still visible. */
  if (self->page_header) {
    gdouble header_height = gtk_widget_get_height (self->page_header);
    if (header_height > 0.0)
      self->page_header_height = header_height;
    else
      header_height = self->page_header_height;
    if (header_height > 0.0 && upper > header_height) {
      upper -= header_height;
      value = MAX (0.0, value - header_height);
      list_origin += header_height;
    }
  }

  gdouble measured_extent = upper / n;
  /* GtkListView can publish the model before measuring its rows. For a frame
   * its adjustment then reports only one viewport of height, so dividing by
   * the full model yields a fictitious 2-3px row. Treating that provisional
   * geometry as real selected hundreds of bound Search rows for artwork and
   * filled the cover queue. A track's 40px cover slot alone is taller than
   * this floor. Retain a useful first viewport while GTK finishes measuring;
   * the next adjustment-geometry notification reconciles the final range. */
  gboolean geometry_trusted = measured_extent >= 40.0;
  gdouble row_extent = MAX (measured_extent, 40.0);

  guint visible_first = MIN ((guint) (value / row_extent), n - 1);
  guint visible_last = MIN ((guint) ((value + page - 1.0) / row_extent), n - 1);
  guint velocity_rows = (guint) MIN (
    ceil (fabs (self->scroll_velocity) * OVERSCAN_HORIZON_S / row_extent),
    (gdouble) (OVERSCAN_MAX_AHEAD - OVERSCAN_BASE_AHEAD));
  guint ahead = OVERSCAN_BASE_AHEAD + velocity_rows;
  gboolean upwards = self->scroll_velocity < 0;
  guint destination_first = visible_first;

  /* Wheel scrolling is deliberately eased, so adjustment deltas describe the
   * animation's current slow frame rather than where the gesture is going.
   * Use its destination to extend bounded read-ahead from the current viewport.
   * Touchpads, scrollbar drags and keyboard scrolling have no smooth target
   * and continue through the velocity estimator above. */
  gdouble smooth_target = value;
  GtkWidget *viewport = self->viewport_scroller ? self->viewport_scroller
                                                : self->scroller;
  gboolean smooth_active = viewport &&
    spotifygtk_smooth_scroll_get_target (
      GTK_SCROLLED_WINDOW (viewport), &smooth_target);
  if (smooth_active && self->viewport_scroller)
    smooth_target = MAX (0.0, smooth_target - list_origin);
  else if (smooth_active && self->page_header)
    smooth_target = MAX (0.0, smooth_target - self->page_header_height);
  if (smooth_active) {
    gdouble target_delta = smooth_target - value;
    destination_first = MIN ((guint) (smooth_target / row_extent), n - 1);
    ahead = OVERSCAN_BASE_AHEAD;
    if (fabs (target_delta) > 0.5)
      upwards = target_delta < 0.0;
  }

  SpotifyGtkArtworkWindow window = spotifygtk_layout_artwork_window (
    n, visible_first, visible_last, destination_first, ahead,
    OVERSCAN_MAX_AHEAD, OVERSCAN_TRAILING, upwards);
  guint first = window.first;
  guint last = window.last;

  if (started_us) {
    self->trace_visible_first = visible_first + prefix;
    self->trace_visible_last = visible_last + prefix;
    self->trace_window_first = first + prefix;
    self->trace_window_last = last + prefix;
    self->trace_smooth_target = smooth_active;
  }

  if (self->overscan_valid && !self->overscan_reconcile &&
      self->overscan_first == first + prefix &&
      self->overscan_last == last + prefix) {
    trace_overscan_end (self, started_us);
    return G_SOURCE_REMOVE;
  }

  self->overscan_valid = TRUE;
  self->overscan_reconcile = FALSE;
  self->overscan_first = first + prefix;
  self->overscan_last = last + prefix;

  /* Requests belong to bound rows and are cancelled when those rows leave
   * the bounded window. The window never assumes a particular GTK pool size. */
  for (guint i = 0; i < self->bound_rows->len; i++) {
    SpotifyGtkTrackRow *row = g_ptr_array_index (self->bound_rows, i);
    guint position = GPOINTER_TO_UINT (
      g_object_get_data (G_OBJECT (row), "row-position"));
    gboolean destination = position_in_overscan (self, position);
    /* Allocated visible rows remain eligible during smooth motion too, even
     * if GTK's measured geometry differs slightly from the model estimate. */
    gboolean allocated = geometry_trusted && !destination &&
      row_in_allocated_viewport (self, GTK_WIDGET (row));
    gboolean load_visible = allocated;
    gboolean retain = destination || load_visible;
    guint previous = GPOINTER_TO_UINT (
      g_object_get_data (G_OBJECT (row), "overscan-retained"));
    if (previous == (retain ? 2u : 1u)) {
      /* Window membership and artwork state are separate facts. A request can
       * be cancelled by a page release or a GTK unbind without changing the
       * numeric overscan range. The old transition-only pass then considered
       * this row settled forever even though it had no texture. A forced
       * settle reconciliation reaches this branch; retry_cover() is safe and
       * cheap because TrackRow now knows whether a request is genuinely live. */
      if ((destination || load_visible) && !spotifygtk_track_row_has_cover (row)) {
        spotifygtk_track_row_set_cover_hold (row, FALSE);
        spotifygtk_track_row_retry_cover (row);
        if (started_us) self->trace_retry_calls++;
      }
      continue;
    }
    g_object_set_data (G_OBJECT (row), "overscan-retained",
                       GUINT_TO_POINTER (retain ? 2u : 1u));
    spotifygtk_track_row_set_cover_hold (row, !retain);
    if (destination || load_visible) {
      spotifygtk_track_row_retry_cover (row);
      if (started_us) self->trace_retry_calls++;
    } else if (!retain) {
      spotifygtk_track_row_release_cover (row);
      if (started_us) self->trace_release_calls++;
    }
  }

  trace_overscan_end (self, started_us);
  return G_SOURCE_REMOVE;
}

/*
 * Is this row anywhere near the viewport?
 *
 * GtkListView keeps far more items bound than are on screen -- measured at
 * 206 against a dozen visible -- and bound_rows follows it, so "every row we
 * hold" is not "every row being looked at". Retrying artwork for all of them
 * on every settle asked for around two hundred covers at a time, nearly all
 * of them for rows a long way off screen, which is most of the fetching a
 * scroll did.
 *
 * A viewport's worth of margin either side, so a small nudge still has its
 * art ready rather than waiting for the next settle.
 */
static gboolean
row_near_viewport (SpotifyGtkTrackList *self, GtkWidget *row)
{
  GtkWidget *viewport = self->viewport_scroller ? self->viewport_scroller
                                                : self->scroller;
  if (!viewport)
    return TRUE;   /* nothing to measure against; do not skip on a guess */

  /*
   * Unmapped is the answer, not a missing one.
   *
   * GtkListView unmaps the rows it is holding but not showing, and that is
   * most of them: 192 of 206 after a scroll. Treating unmapped as "cannot
   * tell, assume visible" -- which is what this did at first -- let every one
   * of those through, so the filter rejected nothing and the settle went on
   * asking for two hundred covers. On the first settle, before anything has
   * scrolled, every bound row is mapped, so nothing is skipped while a page
   * is filling.
   */
  if (!gtk_widget_get_mapped (row))
    return FALSE;

  graphene_rect_t bounds;
  if (!gtk_widget_compute_bounds (row, viewport, &bounds))
    return TRUE;

  gdouble view_h = gtk_widget_get_height (viewport);
  gdouble margin = view_h > 0 ? view_h : 600.0;

  return (bounds.origin.y + bounds.size.height) > -margin
      && bounds.origin.y < (view_h + margin);
}

static void
log_cover_settle_stats (SpotifyGtkTrackList *self)
{
  if (!g_getenv ("SPOTIFY_COVER_STATS"))
    return;
  guint with = 0;
  for (guint i = 0; i < self->bound_rows->len; i++)
    with += spotifygtk_track_row_has_cover (
      g_ptr_array_index (self->bound_rows, i));
  g_message ("rows: %u of %u bound rows are showing artwork",
             with, self->bound_rows->len);
  spotifygtk_cover_log_stats ("scroll settled");
}

static gboolean
on_scroll_settled (gpointer user_data)
{
  SpotifyGtkTrackList *self = user_data;

  if (self->scrolling &&
      g_get_monotonic_time () - self->last_scroll_us < SETTLE_MS * 1000)
    return G_SOURCE_CONTINUE;

  self->settle_id = 0;
  self->scrolling = FALSE;

  if (self->velocity_overscan) {
    self->scroll_velocity = 0.0;
    /* Reconcile the contents even when the final adjustment maps to the same
     * model indices as the previous animation frame. The range cache is an
     * optimisation, not proof that every row inside it still owns artwork. */
    self->overscan_valid = FALSE;
    self->trace_report_pending = self->trace_scroll && self->trace_started_us;
    schedule_velocity_overscan (self);  /* contract back to base eight */
    log_cover_settle_stats (self);
    return G_SOURCE_REMOVE;
  }

  /* Loading first, prefetch second: what is on screen must not queue behind
   * speculative work. */
  spotifygtk_cover_set_deferred (FALSE);

  for (guint i = 0; i < self->bound_rows->len; i++) {
    GtkWidget *row = g_ptr_array_index (self->bound_rows, i);
    spotifygtk_track_row_set_cover_hold (SPOTIFYGTK_TRACK_ROW (row), FALSE);
    if (row_near_viewport (self, row))
      spotifygtk_track_row_retry_cover (SPOTIFYGTK_TRACK_ROW (row));
  }

  /* Warm ahead in the direction just travelled. The visible window is derived
   * from the adjustment rather than asked of the view, which has no API for
   * it; approximate is fine for a prefetch. */
  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  if (n > 0 && self->vadj) {
    gdouble upper = gtk_adjustment_get_upper (self->vadj);
    gdouble page  = gtk_adjustment_get_page_size (self->vadj);
    gdouble value = gtk_adjustment_get_value (self->vadj);
    if (upper > page) {
      gdouble frac = value / (upper - page);
      guint   last = (guint) (frac * (gdouble) n) + (guint) (page / 56.0);
      for (guint i = last; i < MIN (last + PREFETCH_ROWS, n); i++) {
        g_autoptr(SpotifyGtkTrackItem) item =
          g_list_model_get_item (G_LIST_MODEL (self->store), i);
        const SpotifyNativeTrack *t = item ? spotifygtk_track_item_get_track (item) : NULL;
        /* The same variant a row will ask for. Prefetching the full-size art
         * instead both downloaded the 640px original for a 96px thumbnail and
         * cached it under a key no row would ever look up, so the read-ahead
         * cost the most and bought nothing. */
        if (!t || is_section_header_placeholder (t)) continue;
        const gchar *pre = t->cover_id_small ? t->cover_id_small : t->cover_id;
        if (t && pre)
          spotifygtk_cover_prefetch (pre, 96);
      }
    }
  }

  /* Snapshot once after the gesture, never from each adjustment/overscan. */
  log_cover_settle_stats (self);

  trace_scroll_end (self);

  return G_SOURCE_REMOVE;
}

static void
on_vadj_changed (GtkAdjustment *adj, gpointer user_data)
{
  SpotifyGtkTrackList *self = user_data;
  gint64 now = g_get_monotonic_time ();
  if (!self->scrolling)
    trace_scroll_begin (self, now);
  trace_scroll_adjustment (self, now);

  if (self->velocity_overscan) {
    gdouble value = gtk_adjustment_get_value (adj);
    if (self->velocity_last_us > 0 && now > self->velocity_last_us) {
      gdouble instantaneous = (value - self->velocity_last_value) * G_USEC_PER_SEC /
                              (now - self->velocity_last_us);
      self->scroll_velocity = self->scroll_velocity * 0.70 + instantaneous * 0.30;
    }
    self->velocity_last_value = value;
    self->velocity_last_us = now;
    self->last_scroll_us = now;
    self->scrolling = TRUE;
    schedule_velocity_overscan (self);
    if (!self->settle_id)
      self->settle_id = g_timeout_add (50, on_scroll_settled, self);
    return;
  }

  /* Keep one cheap polling source for the whole gesture. Removing and creating
   * a timeout on every animation frame was allocator/main-loop churn in every
   * page that contains tracks. More importantly, hold already-bound rows as
   * well as newly recycled ones: cover requests are real worker jobs now, so a
   * global "deferred" hint alone cannot stop mid-fling decoding and uploads. */
  self->last_scroll_us = now;
  self->scrolling = TRUE;
  spotifygtk_cover_set_deferred (TRUE);
  for (guint i = 0; i < self->bound_rows->len; i++)
    spotifygtk_track_row_set_cover_hold (
      SPOTIFYGTK_TRACK_ROW (g_ptr_array_index (self->bound_rows, i)), TRUE);
  if (!self->settle_id)
    self->settle_id = g_timeout_add (50, on_scroll_settled, self);
}

static void
on_vadj_geometry (GtkAdjustment *adj, GParamSpec *pspec, gpointer user_data)
{
  SpotifyGtkTrackList *self = user_data;
  /* Content/header measurement and window resize can change which bound rows
   * are visible without moving the adjustment. Do not leave the old artwork
   * window cached until the user scrolls again. */
  self->overscan_reconcile = TRUE;
  schedule_velocity_overscan (self);
  (void) adj;
  (void) pspec;
}

enum { TRACK_ACTIVATED, CONTEXT_ACTIVATED, CONTEXT_MENU,
       ADD_TO_QUEUE, GO_TO_ALBUM, GO_TO_ARTIST,
       ADD_TO_LIKED, REMOVE_FROM_LIKED, ADD_TO_PLAYLIST,
       REMOVE_FROM_PLAYLIST, MOVE_IN_PLAYLIST, N_SIGNALS };
static guint signals[N_SIGNALS];

static gboolean
is_context_result (const SpotifyNativeTrack *track)
{
  return track && track->uri &&
    (g_str_has_prefix (track->uri, "spotify:album:") ||
     g_str_has_prefix (track->uri, "spotify:artist:") ||
     g_str_has_prefix (track->uri, "spotify:playlist:"));
}

static void
activate_result (SpotifyGtkTrackList *self, const SpotifyNativeTrack *track)
{
  if (!track || is_page_header_placeholder (track) || is_section_header_placeholder (track))
    return;
  g_signal_emit (self,
    signals[is_context_result (track) ? CONTEXT_ACTIVATED : TRACK_ACTIVATED],
    0, (gpointer) track);
}

/* === Right-click context menu === */

/* One menu's worth of state: the list it belongs to and an owned copy of the
 * clicked track, so the menu survives the row being recycled while it is open.
 * Freed when the popover is destroyed. */
typedef struct {
  SpotifyGtkTrackList *list;
  SpotifyNativeTrack  *track;   /* owned copy */
  gchar               *share_url; /* public link; NULL for unshareable tracks */
  gint                 position;  /* the row it came from, for a playlist Rem */
} MenuCtx;

static void
menu_ctx_free (gpointer data)
{
  MenuCtx *ctx = data;
  spotifygtk_native_track_free (ctx->track);
  g_free (ctx->share_url);
  g_free (ctx);
}

static void
menu_emit_and_close (GtkButton *button, guint signal_id)
{
  GtkWidget *w = GTK_WIDGET (button);
  MenuCtx *ctx = spotifygtk_context_menu_get_context (w);
  if (ctx)
    g_signal_emit (ctx->list, signals[signal_id], 0, (gpointer) ctx->track);

  GtkPopover *popover = spotifygtk_context_menu_get_popover (w);
  if (popover)
    gtk_popover_popdown (popover);
}

static void on_menu_add_to_liked      (GtkButton *b, gpointer d) { (void) d; menu_emit_and_close (b, ADD_TO_LIKED); }
static void on_menu_remove_from_liked (GtkButton *b, gpointer d) { (void) d; menu_emit_and_close (b, REMOVE_FROM_LIKED); }
static void on_menu_add_to_queue (GtkButton *b, gpointer d) { (void) d; menu_emit_and_close (b, ADD_TO_QUEUE); }

static void
populate_playlist_submenu (GtkMenuButton *button, gpointer data)
{
  if (gtk_menu_button_get_popover (button)) return;
  MenuCtx *ctx = spotifygtk_context_menu_get_context (GTK_WIDGET (button));
  if (!ctx) return;
  GtkWidget *popover = gtk_popover_new ();
  gtk_widget_add_css_class (popover, "menu");
  gtk_widget_add_css_class (popover, "playlist-submenu");
  gtk_popover_set_has_arrow (GTK_POPOVER (popover), FALSE);
  gtk_widget_set_valign (popover, GTK_ALIGN_START);
  /* Align the first action with the trigger, allowing for the popover inset. */
  gtk_popover_set_offset (GTK_POPOVER (popover), 5, -5);
  g_signal_emit (ctx->list, signals[ADD_TO_PLAYLIST], 0, ctx->track, popover);
  gtk_menu_button_set_popover (button, popover);
  (void) data;
}

static void
on_menu_remove_from_playlist (GtkButton *b, gpointer d)
{
  MenuCtx *ctx = spotifygtk_context_menu_get_context (GTK_WIDGET (b));
  GtkPopover *popover = spotifygtk_context_menu_get_popover (GTK_WIDGET (b));
  (void) d;
  if (ctx && ctx->list)
    g_signal_emit (ctx->list, signals[REMOVE_FROM_PLAYLIST], 0,
                   (gpointer) ctx->track, ctx->position);
  if (popover)
    gtk_popover_popdown (popover);
}
static void on_menu_go_to_album  (GtkButton *b, gpointer d) { (void) d; menu_emit_and_close (b, GO_TO_ALBUM); }
static void on_menu_go_to_artist (GtkButton *b, gpointer d) { (void) d; menu_emit_and_close (b, GO_TO_ARTIST); }

static void
on_menu_copy_song_link (GtkButton *button, gpointer user_data)
{
  MenuCtx *ctx = spotifygtk_context_menu_get_context (GTK_WIDGET (button));
  if (ctx && ctx->share_url)
    gdk_clipboard_set_text (gtk_widget_get_clipboard (GTK_WIDGET (button)),
                            ctx->share_url);
  GtkPopover *popover = spotifygtk_context_menu_get_popover (GTK_WIDGET (button));
  if (popover)
    gtk_popover_popdown (popover);
  (void) user_data;
}

static void
on_row_secondary_pressed (GtkGestureClick *gesture, gint n_press,
                          gdouble x, gdouble y, gpointer user_data)
{
  SpotifyGtkTrackList *self = user_data;
  GtkWidget *row = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));

  SpotifyGtkTrackItem *item = g_object_get_data (G_OBJECT (row), "bound-item");
  if (!item)
    return;

  const SpotifyNativeTrack *track = spotifygtk_track_item_get_track (item);

  if (is_context_result (track)) {
    g_signal_emit (self, signals[CONTEXT_MENU], 0,
                   (gpointer) track, row, x, y);
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    return;
  }

  MenuCtx *ctx = g_new0 (MenuCtx, 1);
  ctx->list  = self;
  ctx->track = spotifygtk_native_track_copy (track);
  ctx->share_url = spotifygtk_track_share_url (ctx->track->uri);
  ctx->position = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (row), "row-position"));
  SpotifyGtkContextMenu *menu = spotifygtk_context_menu_new ();

  /*
   * One entry that names what it will do, rather than a shape the reader has
   * to interpret. This is why the row indicator can be passive: the menu says
   * "Remove" when the track is already saved.
   */
  gboolean liked = spotifygtk_track_row_get_liked (SPOTIFYGTK_TRACK_ROW (row));
  if (liked)
    spotifygtk_context_menu_add_destructive (menu, "Remove from Liked Songs",
                                             G_CALLBACK (on_menu_remove_from_liked), NULL);
  else
    spotifygtk_context_menu_add (menu, "Add to Liked Songs", TRUE, NULL,
                                 G_CALLBACK (on_menu_add_to_liked), NULL);
  /*
   * Inside a playlist the useful verb is the opposite one. Every row on this
   * page is in the playlist being viewed, by definition, so there is nothing
   * to check -- the entry swaps rather than being added alongside.
   */
  /* The window routes local entries to device storage; the network boundary
   * separately rejects local URIs even if a future caller gets this wrong. */
  if (self->playlist_uri)
    spotifygtk_context_menu_add_destructive (menu, "Remove from this Playlist",
                                             G_CALLBACK (on_menu_remove_from_playlist), NULL);
  else
    spotifygtk_context_menu_add_submenu (menu, "Add to Playlist",
                                         populate_playlist_submenu);
  spotifygtk_context_menu_add (menu, "Add to Queue", TRUE, NULL,
                               G_CALLBACK (on_menu_add_to_queue), NULL);
  spotifygtk_context_menu_add (menu, "Go to Artist",
                               ctx->track->artist_uri != NULL, NULL,
                               G_CALLBACK (on_menu_go_to_artist), NULL);
  spotifygtk_context_menu_add (menu, "Go to Album",
                               ctx->track->album_uri != NULL, NULL,
                               G_CALLBACK (on_menu_go_to_album), NULL);
  spotifygtk_context_menu_add_separator (menu);
  spotifygtk_context_menu_add (menu, "Copy Song Link",
                               ctx->share_url != NULL,
                               ctx->share_url ? NULL :
                               "This song has no public Spotify track link",
                               G_CALLBACK (on_menu_copy_song_link), NULL);

  spotifygtk_context_menu_present (menu, row, x, y, ctx, menu_ctx_free);

  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  (void) n_press;
}

/* === Factory === */

static void
on_row_hover_changed (SpotifyGtkTrackRow *row, gboolean entered,
                      SpotifyGtkTrackList *self)
{
  if (self->trace_started_us) {
    if (entered)
      self->trace_hover_enters++;
    else
      self->trace_hover_leaves++;
  }
  (void) row;
}

static void
on_list_item_position (GObject *object, GParamSpec *pspec, gpointer user_data)
{
  GtkListItem         *list_item = GTK_LIST_ITEM (object);
  SpotifyGtkTrackList *self      = user_data;
  GtkWidget           *child     = gtk_list_item_get_child (list_item);
  (void) pspec;

  if (self->numbered && SPOTIFYGTK_IS_TRACK_ROW (child))
    spotifygtk_track_row_set_number (SPOTIFYGTK_TRACK_ROW (child),
      self->sectioned && gtk_list_item_get_item (list_item)
      ? (gint) spotifygtk_track_item_get_number (gtk_list_item_get_item (list_item))
      : (gint) gtk_list_item_get_position (list_item) + 1 -
      (gint) header_prefix_len (self));
  if (SPOTIFYGTK_IS_TRACK_ROW (child))
    g_object_set_data (G_OBJECT (child), "row-position",
                       GUINT_TO_POINTER (gtk_list_item_get_position (list_item)));
  /* A position notification can precede bind, while the widget still holds
   * the previous track. Starting a cover request here would fetch that stale
   * image and immediately cancel it on bind, especially when scrolling up.
   * Bind and the adjustment pass will handle the new item. */
}

static void
on_track_row_mapped (GtkWidget *row, gpointer user_data)
{
  SpotifyGtkTrackList *self = user_data;
  /* A row outside the approximate model window can still be on screen after
   * a header/viewport resize. Repair just that row, not all ~200 bindings. */
  if (self->velocity_overscan && row_in_allocated_viewport (self, row)) {
    spotifygtk_track_row_set_cover_hold (SPOTIFYGTK_TRACK_ROW (row), FALSE);
    spotifygtk_track_row_retry_cover (SPOTIFYGTK_TRACK_ROW (row));
  }
}

void
spotifygtk_track_list_allow_moves (SpotifyGtkTrackList *self, gboolean enabled)
{
  self->allow_moves = enabled && self->playlist_uri;
}

static void
clear_hint (SpotifyGtkTrackList *self)
{
  if (!self->move_hint) return;
  gtk_widget_remove_css_class (self->move_hint, "insert-above");
  gtk_widget_remove_css_class (self->move_hint, "insert-below");
  g_clear_object (&self->move_hint);
}

static void
finish_drag (SpotifyGtkTrackList *self)
{
  clear_hint (self);
  if (self->move_tick) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self->list), self->move_tick);
    self->move_tick = 0;
  }
  if (self->dragging) gtk_widget_set_cursor (GTK_WIDGET (self->list), NULL);
  self->dragging = FALSE;
  self->drag_frame_us = 0;
  g_clear_object (&self->moving);
}

static void
drag_begin (GtkGestureDrag *gesture, double x, double y, SpotifyGtkTrackList *self)
{
  finish_drag (self);
  if (!self->allow_moves) goto deny;
  GtkWidget *row = gtk_widget_pick (GTK_WIDGET (self->list), x, y, GTK_PICK_DEFAULT);
  while (row && !SPOTIFYGTK_IS_TRACK_ROW (row)) {
    if (GTK_IS_BUTTON (row) || row == GTK_WIDGET (self->list)) goto deny;
    row = gtk_widget_get_parent (row);
  }
  if (!row) goto deny;
  guint pos = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (row), "row-position"));
  if (pos < header_prefix_len (self)) goto deny;
  self->moving = g_list_model_get_item (G_LIST_MODEL (self->store), pos);
  return;
deny:
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_DENIED);
}

/* Only inspect currently bound rows. Their positions can change while
 * scrolling, so resolve the insertion boundary again on release. */
static guint
drag_boundary (SpotifyGtkTrackList *self)
{
  GtkWidget *view = GTK_WIDGET (self->list);
  if (self->drag_x < 0 || self->drag_x >= gtk_widget_get_width (view) ||
      self->drag_y < 0 || self->drag_y >= gtk_widget_get_height (view)) {
    clear_hint (self);
    return GTK_INVALID_LIST_POSITION;
  }
  for (guint i = 0; i < self->bound_rows->len; i++) {
    GtkWidget *row = self->bound_rows->pdata[i];
    graphene_rect_t rect;
    /* Use the entire list item, including GTK's padding between tracks. */
    if (!gtk_widget_get_mapped (row) ||
        !gtk_widget_compute_bounds (gtk_widget_get_parent (row), view, &rect) ||
        self->drag_y < rect.origin.y || self->drag_y >= rect.origin.y + rect.size.height)
      continue;
    gboolean after = self->drag_y > rect.origin.y + rect.size.height / 2;
    guint at = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (row), "row-position")) + after;
    /* One insertion boundary owns one line. Always paint the leading edge
     * of the following song unless it is offscreen or we're at the end. */
    if (after) {
      for (guint j = 0; j < self->bound_rows->len; j++) {
        GtkWidget *next = self->bound_rows->pdata[j];
        if (GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (next), "row-position")) == at &&
            gtk_widget_get_mapped (next)) {
          row = next;
          after = FALSE;
          break;
        }
      }
    }
    if (self->move_hint != row) {
      clear_hint (self);
      self->move_hint = g_object_ref (row);
    }
    gtk_widget_remove_css_class (row, after ? "insert-above" : "insert-below");
    gtk_widget_add_css_class (row, after ? "insert-below" : "insert-above");
    return at;
  }
  clear_hint (self);
  return GTK_INVALID_LIST_POSITION;
}

static gboolean
drag_scroll (GtkWidget *view, GdkFrameClock *clock, gpointer data)
{
  SpotifyGtkTrackList *self = data;
  if (spotifygtk_drag_scroll_edge (view, clock, self->vadj, self->drag_y, &self->drag_frame_us))
    drag_boundary (self);
  return G_SOURCE_CONTINUE;
}

static void
drag_update (GtkGestureDrag *gesture, double dx, double dy, SpotifyGtkTrackList *self)
{
  double x, y;
  if (!self->moving || !gtk_gesture_drag_get_start_point (gesture, &x, &y)) return;
  GtkWidget *view = GTK_WIDGET (self->list);
  if (!self->dragging) {
    if (!gtk_drag_check_threshold (view, 0, 0, dx, dy)) return;
    if (!gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED)) return;
    self->dragging = TRUE;
    gtk_widget_set_cursor_from_name (view, "grabbing");
    self->move_tick = gtk_widget_add_tick_callback (view, drag_scroll, self, NULL);
  }
  self->drag_x = x + dx;
  self->drag_y = y + dy;
  drag_boundary (self);
}

static void
drag_cancel (GtkGesture *gesture, GdkEventSequence *sequence, SpotifyGtkTrackList *self)
{
  (void) gesture;
  (void) sequence;
  finish_drag (self);
}

static void
drag_end (GtkGestureDrag *gesture, double dx, double dy, SpotifyGtkTrackList *self)
{
  (void) gesture;
  (void) dx;
  (void) dy;
  guint from, prefix = header_prefix_len (self);
  guint at = self->dragging ? drag_boundary (self) : GTK_INVALID_LIST_POSITION;
  gboolean valid = self->allow_moves && at != GTK_INVALID_LIST_POSITION && at >= prefix &&
    at <= g_list_model_get_n_items (G_LIST_MODEL (self->store)) &&
    g_list_store_find (self->store, self->moving, &from) && from >= prefix;
  finish_drag (self);
  if (!valid) return;
  if (at > from) at--;
  if (at != from) g_signal_emit (self, signals[MOVE_IN_PLAYLIST], 0, from - prefix, at - prefix);
}

void
spotifygtk_track_list_apply_move (SpotifyGtkTrackList *self, guint from, guint to)
{
  guint prefix = header_prefix_len (self);
  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  if (n <= prefix || from >= n - prefix || to >= n - prefix || from == to) return;
  guint first = MIN (from, to), count = MAX (from, to) - first + 1;
  g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; i < count; i++)
    g_ptr_array_add (rows, g_list_model_get_item (G_LIST_MODEL (self->store), prefix + first + i));
  gpointer moved = g_ptr_array_steal_index (rows, from - first);
  g_ptr_array_insert (rows, to - first, moved);
  /* Storage now follows visual order, including device-only overlays. */
  guint device = 1;
  gboolean local = self->playlist_uri && g_str_has_prefix (self->playlist_uri, "local:playlist:");
  for (guint i = prefix; i < n; i++) {
    guint index = i - prefix;
    g_autoptr(SpotifyGtkTrackItem) item = index >= first && index < first + count
      ? g_object_ref (rows->pdata[index - first])
      : g_list_model_get_item (G_LIST_MODEL (self->store), i);
    SpotifyNativeTrack *track = (SpotifyNativeTrack *) spotifygtk_track_item_get_track (item);
    if (local || track->device_index) track->device_index = device++;
  }
  g_list_store_splice (self->store, prefix + first, count, rows->pdata, count);
}

static void
factory_setup (GtkListItemFactory *factory, GtkListItem *list_item, gpointer user_data)
{
  GtkWidget *row = GTK_WIDGET (spotifygtk_track_row_new ());
  SpotifyGtkTrackList *self = user_data;
  gtk_widget_add_css_class (row, "search-track-surface");
  gtk_widget_set_margin_start (row, self->row_margin_start);
  gtk_widget_set_margin_end (row, self->row_margin_end);
  g_signal_connect_object (row, "map", G_CALLBACK (on_track_row_mapped), self, 0);
  if (self->trace_scroll)
    g_signal_connect_object (row, "hover-changed",
                             G_CALLBACK (on_row_hover_changed), self, 0);

  /* Right-click anywhere on the row opens the context menu. Added once per
   * pooled row widget; the handler reads whichever item is bound at click
   * time, so it follows the row through recycling. */
  GtkGesture *click = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (click), GDK_BUTTON_SECONDARY);
  g_signal_connect_object (click, "pressed", G_CALLBACK (on_row_secondary_pressed), self, 0);
  gtk_widget_add_controller (row, GTK_EVENT_CONTROLLER (click));

  /*
   * A row whose position shifts under a splice is not re-bound by GTK -- the
   * same item is still there, just further up -- so the number has to follow
   * the property. Connected here rather than in bind: the list item is pooled,
   * so a per-bind connect would stack up a handler per recycle.
   */
  g_signal_connect_object (list_item, "notify::position",
                           G_CALLBACK (on_list_item_position), self, 0);

  gtk_list_item_set_child (list_item, row);
  /* The empty-page sentinel needs no painted row, but recycled list items
   * need to regain this same widget on their next real binding. Keep one
   * owned reference while it is temporarily detached from the list item. */
  g_object_set_data_full (G_OBJECT (list_item), "track-row",
                          g_object_ref (row), g_object_unref);
  (void) factory;
}

/* Item -> row, called each time a recycled row is pointed at a new track. */
static void
on_item_changed (SpotifyGtkTrackItem *item, gpointer user_data)
{
  SpotifyGtkTrackRow *row = user_data;
  spotifygtk_track_row_set_playing (row,
                                    spotifygtk_track_item_get_playing (item),
                                    spotifygtk_track_item_get_paused (item));
}

static void
on_row_play_clicked (SpotifyGtkTrackRow *row, gpointer user_data)
{
  SpotifyGtkTrackList *self = user_data;
  SpotifyGtkTrackItem *item = g_object_get_data (G_OBJECT (row), "bound-item");
  if (item)
    activate_result (self, spotifygtk_track_item_get_track (item));
}


static void
factory_bind (GtkListItemFactory *factory, GtkListItem *list_item, gpointer user_data)
{
  gint64 work_started = spotifygtk_frame_stats_work_begin ();
  SpotifyGtkTrackList *self = user_data;
  SpotifyGtkTrackRow  *row  = g_object_get_data (G_OBJECT (list_item), "track-row");
  SpotifyGtkTrackItem *item = gtk_list_item_get_item (list_item);

  if (is_page_header_placeholder (spotifygtk_track_item_get_track (item))) {
    /* An empty list item plus a separate GtkListHeader left a painted strip
     * below the Search entry, and the header's own bind cycle re-anchored the
     * viewport. Make the header the first real item instead. Its allocation
     * is the only allocation for this sentinel; no spare row is painted. */
    /* Only the entry/buttons inside the header may take focus. Focusing the
     * synthetic item itself draws a page-wide blue row outline. These flags
     * belong to pooled items, so restore them on the normal binding below. */
    gtk_list_item_set_focusable (list_item, FALSE);
    gtk_list_item_set_activatable (list_item, FALSE);
    gtk_list_item_set_selectable (list_item, FALSE);
    gtk_list_item_set_child (list_item, self->page_header);
    GtkWidget *header_row = gtk_widget_get_parent (self->page_header);
    if (header_row)
      gtk_widget_add_css_class (header_row, "page-header-row");
    spotifygtk_frame_stats_work_end (GTK_WIDGET (self), SPOTIFYGTK_FRAME_WORK_HEADER_BIND, work_started);
    return;
  }
  const SpotifyNativeTrack *track = spotifygtk_track_item_get_track (item);
  gboolean current = track && self->playing_uri &&
    g_strcmp0 (track->uri, self->playing_uri) == 0;
  spotifygtk_track_item_set_playing (item, current, current && !self->playing);

  if (is_section_header_placeholder (track)) {
    GtkWidget *header = self->section_factory
      ? self->section_factory (track, self->section_data) : NULL;
    if (!header) header = section_heading_new (track);
    gtk_widget_set_margin_start (header, self->row_margin_start);
    gtk_widget_set_margin_end (header, self->row_margin_end);
    gtk_list_item_set_focusable (list_item, FALSE);
    gtk_list_item_set_activatable (list_item, FALSE);
    gtk_list_item_set_selectable (list_item, FALSE);
    gtk_list_item_set_child (list_item, header);
    GtkWidget *container = gtk_widget_get_parent (header);
    if (container) gtk_widget_add_css_class (container, "section-header-row");
    spotifygtk_frame_stats_work_end (GTK_WIDGET (self), SPOTIFYGTK_FRAME_WORK_HEADER_BIND, work_started);
    return;
  }
  gtk_list_item_set_focusable (list_item, TRUE);
  gtk_list_item_set_activatable (list_item, TRUE);
  /* This view uses GtkNoSelection. In single-click mode GTK otherwise
   * attempts selection on hover and moves its selection tracker even when
   * the model rejects selection. Activation and keyboard focus are separate
   * capabilities and must remain enabled. */
  gtk_list_item_set_selectable (list_item, FALSE);
  if (gtk_list_item_get_child (list_item) != GTK_WIDGET (row))
    gtk_list_item_set_child (list_item, GTK_WIDGET (row));

  if (!g_ptr_array_find (self->bound_rows, row, NULL))
    g_ptr_array_add (self->bound_rows, row);
  if (self->trace_scroll && self->trace_started_us) {
    self->trace_binds++;
    self->trace_peak_bound = MAX (self->trace_peak_bound,
                                  self->bound_rows->len);
  }

  /*
   * Number from the position in the model, not from the item.
   *
   * The item's number is fixed when the list is built, so it only stays right
   * as long as nothing is ever inserted or removed. Deriving it here means a
   * single-row splice renumbers correctly, which is what lets an unlike remove
   * one row instead of rebuilding the whole list.
   */
  /* settle_id is live only while the view is moving, so this is exactly "the
   * user is scrolling right now". */
  guint position = gtk_list_item_get_position (list_item);
  spotifygtk_track_row_set_cover_hold (
    row, self->velocity_overscan ? !position_in_overscan (self, position)
                                 : self->scrolling);
  spotifygtk_track_row_set_show_cover (row, self->show_cover);
  if (self->velocity_overscan)
    g_object_set_data (G_OBJECT (row), "overscan-retained",
      GUINT_TO_POINTER (position_in_overscan (self, position) ? 2u : 1u));

  spotifygtk_track_row_set_native_track (row,
    spotifygtk_track_item_get_track (item), 0);
  if (g_object_get_data (G_OBJECT (self), "content-filter-search"))
    {
      const gchar *reason = NULL;
      gboolean downrank;
      spotifygtk_content_filter_blocked (
          spotifygtk_content_filter_get_default (), track,
          SPOTIFYGTK_FILTER_SEARCH, &reason, &downrank);
      gtk_widget_set_tooltip_text (GTK_WIDGET (row), reason);
    }
  spotifygtk_track_row_set_show_album (row, self->show_album);
  spotifygtk_track_row_set_show_type (row, self->show_type);
  spotifygtk_track_row_set_number (row,
    self->numbered ? (self->sectioned
      ? (gint) spotifygtk_track_item_get_number (item)
      : (gint) position + 1 - (gint) header_prefix_len (self)) : 0);

  /* Kept whether or not the list is numbered: the playlist removal needs the
   * row, and it is position-based. */
  g_object_set_data (G_OBJECT (row), "row-position",
                     GUINT_TO_POINTER (position));
  spotifygtk_track_row_set_playing (row,
    spotifygtk_track_item_get_playing (item),
    spotifygtk_track_item_get_paused (item));
  spotifygtk_track_row_set_like_visible (row, self->show_like &&
    !is_context_result (spotifygtk_track_item_get_track (item)));

  const SpotifyNativeTrack *bt = spotifygtk_track_item_get_track (item);
  spotifygtk_track_row_set_liked (row,
    self->liked_set && bt && bt->uri &&
    g_hash_table_contains (self->liked_set, bt->uri));
  spotifygtk_track_row_set_unavailable (row,
    self->unavailable_set && bt && bt->uri &&
    g_hash_table_contains (self->unavailable_set, bt->uri));

  /* Connect for the lifetime of this binding; disconnected in unbind. The
   * item ref is stashed so play-clicked knows which track it is. */
  g_object_set_data_full (G_OBJECT (row), "bound-item",
                          g_object_ref (item), g_object_unref);

  gulong changed = g_signal_connect (item, "changed",
                                     G_CALLBACK (on_item_changed), row);
  g_object_set_data (G_OBJECT (row), "changed-handler", GSIZE_TO_POINTER (changed));

  if (!g_object_get_data (G_OBJECT (row), "play-connected")) {
    g_signal_connect_object (row, "play-clicked", G_CALLBACK (on_row_play_clicked), self, 0);
    g_object_set_data (G_OBJECT (row), "play-connected", GINT_TO_POINTER (1));
  }

  /* GTK can bind after the adjustment pass. Reconcile once after the binding
   * batch, even if the numeric window is unchanged. The idle is coalesced,
   * rather than running a range scan synchronously for every recycled row. */
  if (self->velocity_overscan) {
    self->overscan_reconcile = TRUE;
    schedule_velocity_overscan (self);
  }

  (void) factory;
  spotifygtk_frame_stats_work_end (GTK_WIDGET (self), SPOTIFYGTK_FRAME_WORK_BIND, work_started);
}

static void
factory_unbind (GtkListItemFactory *factory, GtkListItem *list_item, gpointer user_data)
{
  SpotifyGtkTrackList *self = user_data;
  SpotifyGtkTrackRow  *row  = g_object_get_data (G_OBJECT (list_item), "track-row");
  SpotifyGtkTrackItem *item = gtk_list_item_get_item (list_item);

  if (item && is_section_header_placeholder (spotifygtk_track_item_get_track (item))) {
    GtkWidget *header = gtk_list_item_get_child (list_item);
    GtkWidget *container = header ? gtk_widget_get_parent (header) : NULL;
    if (container) gtk_widget_remove_css_class (container, "section-header-row");
    /* This also releases artwork and adjustment handlers owned by a release
     * header, independently of whichever track row is recycled next. */
    gtk_list_item_set_child (list_item, NULL);
    return;
  }

  if (item && is_page_header_placeholder (spotifygtk_track_item_get_track (item))) {
    GtkWidget *header_row = gtk_widget_get_parent (self->page_header);
    if (header_row)
      gtk_widget_remove_css_class (header_row, "page-header-row");
    gtk_list_item_set_child (list_item, NULL);
    return;
  }

  gulong changed = GPOINTER_TO_SIZE (g_object_get_data (G_OBJECT (row), "changed-handler"));
  if (changed && item)
    g_signal_handler_disconnect (item, changed);
  g_object_set_data (G_OBJECT (row), "changed-handler", NULL);
  g_object_set_data (G_OBJECT (row), "bound-item", NULL);
  g_object_set_data (G_OBJECT (row), "overscan-retained", NULL);
  if (self->velocity_overscan)
    spotifygtk_track_row_release_cover (row);
  if (self->move_hint == GTK_WIDGET (row)) clear_hint (self);
  g_ptr_array_remove_fast (self->bound_rows, row);
  if (self->trace_scroll && self->trace_started_us)
    self->trace_unbinds++;
  /* The scroll adjustment and model splice already schedule the window pass.
   * An unbound row has relinquished its art, so there is nothing to repair
   * here; an idle per unbind only adds work during rapid reverse scrolling. */

  (void) factory;
}

void
spotifygtk_track_list_set_section_factory (SpotifyGtkTrackList *self,
                                           SpotifyGtkTrackSectionFunc fn,
                                           gpointer user_data)
{
  self->section_factory = fn;
  self->section_data = user_data;
  self->sectioned = TRUE;
}

/* === Activation === */

static void
on_list_activate (GtkListView *list, guint position, gpointer user_data)
{
  SpotifyGtkTrackList *self = user_data;
  g_autoptr(SpotifyGtkTrackItem) item =
    g_list_model_get_item (G_LIST_MODEL (self->store), position);
  if (item)
    activate_result (self, spotifygtk_track_item_get_track (item));
  (void) list;
}

/* === Boilerplate === */

static void
spotifygtk_track_list_dispose (GObject *object)
{
  SpotifyGtkTrackList *self = SPOTIFYGTK_TRACK_LIST (object);

  /* The settle timer holds a plain pointer to this list, so it must not outlive
   * it. Clearing deferral matters just as much: left switched on, the next page
   * built would treat every cache miss as skippable and never show any art. */
  if (self->settle_id) {
    g_source_remove (self->settle_id);
    self->settle_id = 0;
  }
  g_clear_handle_id (&self->overscan_idle_id, g_source_remove);
  if (self->vadj)
    g_signal_handlers_disconnect_by_func (self->vadj,
                                          G_CALLBACK (on_vadj_changed), self);
  if (self->vadj)
    g_signal_handlers_disconnect_by_func (self->vadj,
                                          G_CALLBACK (on_vadj_geometry), self);
  self->vadj = NULL;
  self->viewport_scroller = NULL;
  spotifygtk_cover_set_deferred (FALSE);
  /* GTK can retain focused list items beyond removal from the widget tree.
   * Cancel artwork and detach the factory while our binding bookkeeping is
   * still alive. A later focus cleanup must not call into a disposed list. */
  if (self->list) {
    finish_drag (self);
    spotifygtk_track_list_release_covers (self);
    GtkListItemFactory *factory = gtk_list_view_get_factory (self->list);
    if (factory)
      g_signal_handlers_disconnect_by_data (factory, self);
    gtk_list_view_set_model (self->list, NULL);
    gtk_list_view_set_factory (self->list, NULL);
    self->list = NULL;
    self->scroller = NULL;
  }
  g_clear_pointer (&self->bound_rows, g_ptr_array_unref);

  g_clear_object (&self->page_header);

  g_clear_pointer (&self->playlist_uri, g_free);
  g_clear_pointer (&self->playing_uri, g_free);
  g_clear_object (&self->store);
  G_OBJECT_CLASS (spotifygtk_track_list_parent_class)->dispose (object);
}

static void
spotifygtk_track_list_class_init (SpotifyGtkTrackListClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = spotifygtk_track_list_dispose;

  signals[TRACK_ACTIVATED] = g_signal_new ("track-activated",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_POINTER);

  signals[CONTEXT_ACTIVATED] = g_signal_new ("context-activated",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_POINTER);
  signals[CONTEXT_MENU] = g_signal_new ("context-menu",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 4, G_TYPE_POINTER, GTK_TYPE_WIDGET, G_TYPE_DOUBLE, G_TYPE_DOUBLE);

  signals[ADD_TO_QUEUE] = g_signal_new ("add-to-queue",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_POINTER);

  signals[GO_TO_ALBUM] = g_signal_new ("go-to-album",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_POINTER);

  signals[GO_TO_ARTIST] = g_signal_new ("go-to-artist",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_POINTER);

  /* Emitted with the track; nothing is connected yet -- the collection write
   * it needs is not implemented. The menu entry is live so the plumbing can be
   * exercised, but liking a track currently does nothing. */
  signals[ADD_TO_LIKED] = g_signal_new ("add-to-liked",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_POINTER);

  signals[REMOVE_FROM_LIKED] = g_signal_new ("remove-from-liked",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_POINTER);

  signals[ADD_TO_PLAYLIST] = g_signal_new ("add-to-playlist",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 2, G_TYPE_POINTER, GTK_TYPE_POPOVER);

  /* Carries the row as well as the track: a playlist may hold the same track
   * twice, and the position is what makes the removal unambiguous. */
  signals[MOVE_IN_PLAYLIST] = g_signal_new ("move-in-playlist",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 2, G_TYPE_UINT, G_TYPE_UINT);
  signals[REMOVE_FROM_PLAYLIST] = g_signal_new ("remove-from-playlist",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 2, G_TYPE_POINTER, G_TYPE_INT);
}

static void
spotifygtk_track_list_init (SpotifyGtkTrackList *self)
{
  self->trace_scroll = g_getenv ("SPOTIFY_SCROLL_STATS") != NULL;
  self->show_like = TRUE;
  self->show_album = TRUE;
  self->show_cover = TRUE;
  gtk_orientable_set_orientation (GTK_ORIENTABLE (self), GTK_ORIENTATION_VERTICAL);
  gtk_box_set_spacing (GTK_BOX (self), 8);
  gtk_widget_set_hexpand (GTK_WIDGET (self), TRUE);
  gtk_widget_set_vexpand (GTK_WIDGET (self), TRUE);

  self->status = GTK_LABEL (gtk_label_new (""));
  gtk_widget_add_css_class (GTK_WIDGET (self->status), "dim-text");
  gtk_label_set_wrap (self->status, TRUE);
  gtk_label_set_wrap_mode (self->status, PANGO_WRAP_WORD_CHAR);
  gtk_label_set_justify (self->status, GTK_JUSTIFY_CENTER);
  gtk_widget_set_size_request (GTK_WIDGET (self->status), -1, 56);
  gtk_widget_set_visible (GTK_WIDGET (self->status), FALSE);
  gtk_box_append (GTK_BOX (self), GTK_WIDGET (self->status));

  GtkWidget *scroller = spotifygtk_smooth_scroll_new (GTK_ORIENTATION_VERTICAL);
  self->scroller = scroller;
  gtk_widget_set_vexpand (scroller, TRUE);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroller),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);

  self->vadj = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scroller));

  if (self->vadj)
    g_signal_connect (self->vadj, "value-changed", G_CALLBACK (on_vadj_changed), self);
  if (self->vadj) {
    g_signal_connect (self->vadj, "notify::upper",
                      G_CALLBACK (on_vadj_geometry), self);
    g_signal_connect (self->vadj, "notify::page-size",
                      G_CALLBACK (on_vadj_geometry), self);
  }
  gtk_scrolled_window_set_overlay_scrolling (GTK_SCROLLED_WINDOW (scroller), FALSE);

  self->store = g_list_store_new (SPOTIFYGTK_TYPE_TRACK_ITEM);

  GtkListItemFactory *factory = gtk_signal_list_item_factory_new ();
  g_signal_connect_object (factory, "setup", G_CALLBACK (factory_setup), self, 0);
  self->bound_rows = g_ptr_array_new ();
  g_signal_connect_object (factory, "bind", G_CALLBACK (factory_bind), self, 0);
  g_signal_connect_object (factory, "unbind", G_CALLBACK (factory_unbind), self, 0);

  /* No-selection: the list is a play surface, not a picker, so there is no
   * persistent selection highlight. Single-click activation makes one click
   * on a row play it, matching the old GtkListBox behaviour. */
  GtkNoSelection *model = gtk_no_selection_new (G_LIST_MODEL (g_object_ref (self->store)));
  self->list = GTK_LIST_VIEW (gtk_list_view_new (GTK_SELECTION_MODEL (model), factory));
  if (GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (self->list),
      "gtk4-enhanced-replacement-anchor-version")) == 1)
    g_object_set_data (G_OBJECT (self->list), "gtk4-enhanced-replacement-anchor-v1", GUINT_TO_POINTER (1));
  /* Optional fork capability. Keep a modest offscreen widget pool instead of
   * restyling almost a hundred rows for a dozen visible tracks. The fork
   * raises this floor to at least three viewports at dense/fractional scales;
   * stock GTK keeps its ordinary pool. Artwork overscan is independent. */
  if (GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (self->list),
        "gtk4-enhanced-list-pool-version")) == 1)
    g_object_set_data (G_OBJECT (self->list),
      "gtk4-enhanced-list-pool-budget-v1", GUINT_TO_POINTER (48));
  gtk_list_view_set_single_click_activate (self->list, TRUE);
  GtkGesture *drag = gtk_gesture_drag_new ();
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (drag), GTK_PHASE_CAPTURE);
  g_signal_connect_object (drag, "drag-begin", G_CALLBACK (drag_begin), self, 0);
  g_signal_connect_object (drag, "drag-update", G_CALLBACK (drag_update), self, 0);
  g_signal_connect_object (drag, "drag-end", G_CALLBACK (drag_end), self, 0);
  g_signal_connect_object (drag, "cancel", G_CALLBACK (drag_cancel), self, 0);
  gtk_widget_add_controller (GTK_WIDGET (self->list), GTK_EVENT_CONTROLLER (drag));

  gtk_widget_add_css_class (GTK_WIDGET (self->list), "track-listview");
  gtk_widget_set_margin_end (GTK_WIDGET (self->list), 2);
  g_signal_connect_object (self->list, "activate", G_CALLBACK (on_list_activate), self, 0);

  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroller), GTK_WIDGET (self->list));
  gtk_box_append (GTK_BOX (self), scroller);

  /* All song lists share the same bounded artwork ownership policy. Keeping
   * the default here means search, albums, playlists, artist tracks and future
   * pages cannot accidentally return to loading GTK's entire bound-row pool. */
  spotifygtk_track_list_set_velocity_overscan (self, TRUE);
}

void
spotifygtk_track_list_set_page_header (SpotifyGtkTrackList *self,
                                        GtkWidget *header)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  g_return_if_fail (GTK_IS_WIDGET (header));
  g_return_if_fail (self->page_header == NULL);
  g_return_if_fail (gtk_widget_get_parent (header) == NULL);

  /* The header is the first virtual item. Keep the message immediately
   * below it without adding a track, changing indices or taking focus. */
  self->page_header = g_object_ref_sink (gtk_box_new (GTK_ORIENTATION_VERTICAL, 0));
  gtk_box_append (GTK_BOX (self->page_header), header);
  GtkWidget *status = g_object_ref (GTK_WIDGET (self->status));
  gtk_box_remove (GTK_BOX (self), status);
  gtk_widget_set_margin_top (status, 0);
  gtk_widget_set_margin_start (status, self->row_margin_start);
  gtk_widget_set_margin_end (status, self->row_margin_end);
  gtk_box_append (GTK_BOX (self->page_header), status);
  g_object_unref (status);
  ensure_page_header_placeholder (self);
}

void
spotifygtk_track_list_set_top_inset (SpotifyGtkTrackList *self, gint px)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));

  /* Messages inside a virtual header already inherit the list insets. */
  gtk_widget_set_margin_top (GTK_WIDGET (self->list), px);
  if (!self->page_header)
    gtk_widget_set_margin_top (GTK_WIDGET (self->status), px);
}

void
spotifygtk_track_list_set_content_margins (SpotifyGtkTrackList *self,
                                           gint                 start,
                                           gint                 end)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));

  gtk_widget_set_margin_start (GTK_WIDGET (self->list), start);
  gtk_widget_set_margin_end (GTK_WIDGET (self->list), end);
  if (!self->page_header) {
    gtk_widget_set_margin_start (GTK_WIDGET (self->status), start);
    gtk_widget_set_margin_end (GTK_WIDGET (self->status), end);
  }
}

void
spotifygtk_track_list_set_row_margins (SpotifyGtkTrackList *self,
                                      gint start, gint end)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  /* The header's horizontal scroller must receive the full pane width. The
   * rows, not the ListView allocation, provide their own inset below. */
  gtk_widget_set_hexpand (GTK_WIDGET (self->list), TRUE);
  self->row_margin_start = MAX (start, 0);
  self->row_margin_end = MAX (end, 0);
  gtk_widget_set_margin_start (GTK_WIDGET (self->status), self->row_margin_start);
  gtk_widget_set_margin_end (GTK_WIDGET (self->status), self->row_margin_end);
  for (guint i = 0; i < self->bound_rows->len; i++) {
    GtkWidget *row = g_ptr_array_index (self->bound_rows, i);
    gtk_widget_set_margin_start (row, self->row_margin_start);
    gtk_widget_set_margin_end (row, self->row_margin_end);
  }
}

/*
 * Hearts are hidden on the Liked Songs page: every row there is liked by
 * definition, so a column of identical filled hearts carries no information
 * and only invites a misclick. Everywhere else -- albums, playlists, search --
 * the state varies and the control earns its place.
 */
void
spotifygtk_track_list_set_show_like (SpotifyGtkTrackList *self, gboolean show)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  self->show_like = show;

  for (guint i = 0; self->bound_rows && i < self->bound_rows->len; i++)
    spotifygtk_track_row_set_like_visible (
      SPOTIFYGTK_TRACK_ROW (g_ptr_array_index (self->bound_rows, i)), show);
}

/*
 * Borrow the window's set of liked URIs. Consulted whenever a row binds, so
 * scrolling shows the right hearts without this list holding any state of its
 * own.
 */
void
spotifygtk_track_list_set_liked_set (SpotifyGtkTrackList *self, GHashTable *set)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  self->liked_set = set;
}

void
spotifygtk_track_list_set_playlist_uri (SpotifyGtkTrackList *self, const gchar *uri)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  finish_drag (self);
  g_free (self->playlist_uri);
  self->playlist_uri = g_strdup (uri);
  self->allow_moves = uri && g_str_has_prefix (uri, "local:playlist:");
}

const gchar *
spotifygtk_track_list_get_playlist_uri (SpotifyGtkTrackList *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self), NULL);
  return self->playlist_uri;
}

void
spotifygtk_track_list_set_unavailable_set (SpotifyGtkTrackList *self, GHashTable *set)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  self->unavailable_set = set;
}

void
spotifygtk_track_list_refresh_unavailable (SpotifyGtkTrackList *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  if (!self->unavailable_set || !self->bound_rows)
    return;

  for (guint i = 0; i < self->bound_rows->len; i++) {
    GtkWidget *row = g_ptr_array_index (self->bound_rows, i);
    SpotifyGtkTrackItem *item = g_object_get_data (G_OBJECT (row), "bound-item");
    const SpotifyNativeTrack *t = item ? spotifygtk_track_item_get_track (item) : NULL;
    if (t && t->uri)
      spotifygtk_track_row_set_unavailable (SPOTIFYGTK_TRACK_ROW (row),
        g_hash_table_contains (self->unavailable_set, t->uri));
  }
}

/*
 * Repaint the hearts of rows currently on screen.
 *
 * For after the shared set changes. Touches only live bindings -- a handful of
 * rows -- rather than walking the collection, which is what made loading a
 * large library crawl.
 */
void
spotifygtk_track_list_refresh_liked (SpotifyGtkTrackList *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  if (!self->liked_set || !self->bound_rows)
    return;

  for (guint i = 0; i < self->bound_rows->len; i++) {
    GtkWidget *row = g_ptr_array_index (self->bound_rows, i);
    SpotifyGtkTrackItem *item = g_object_get_data (G_OBJECT (row), "bound-item");
    const SpotifyNativeTrack *t = item ? spotifygtk_track_item_get_track (item) : NULL;
    if (t && t->uri)
      spotifygtk_track_row_set_liked (SPOTIFYGTK_TRACK_ROW (row),
                                      g_hash_table_contains (self->liked_set, t->uri));
  }
}

/*
 * Drop every row for `uri` from the model.
 *
 * For the Liked Songs page after an unlike. Refetching instead would mean
 * pulling the whole collection again -- thousands of tracks and their art --
 * to reflect one removal, and would race the server besides: the write and the
 * read are different services, and a read issued straight after a write can
 * still return the old set.
 */

/*
 * Single-row splices, for a list whose membership changed by exactly one.
 *
 * The alternative is handing set_native_tracks() the new full listing, which
 * rebuilds every row and drops the scroll position -- on a 4800-track library
 * that throws the user from wherever they were back to the top. Row numbers
 * follow the position property, so the rows below renumber themselves.
 */
void
spotifygtk_track_list_insert_native_track (SpotifyGtkTrackList      *self,
                                           guint                     position,
                                           const SpotifyNativeTrack *track)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  g_return_if_fail (track != NULL);

  g_autoptr(SpotifyGtkTrackItem) item = playable_item_new (self, track, position + 1);
  spotifygtk_track_list_insert_item (self, position, item);
}

void
spotifygtk_track_list_insert_item (SpotifyGtkTrackList *self, guint position,
                                    SpotifyGtkTrackItem *item)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self) && SPOTIFYGTK_IS_TRACK_ITEM (item));
  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  position = MIN (position + header_prefix_len (self), n);
  g_list_store_insert (self->store, position, item);
  spotifygtk_track_list_set_status (self, NULL);
}

static void
show_empty_list (SpotifyGtkTrackList *self)
{
  const gchar *message = "Nothing here yet.";
  if (self->playlist_uri)
    message = g_str_has_prefix (self->playlist_uri, "local:playlist:")
      ? "No tracks in this device playlist yet." : "No tracks in this playlist yet.";
  spotifygtk_track_list_set_status (self, message);
}

void
spotifygtk_track_list_remove_position (SpotifyGtkTrackList *self, guint position)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));

  if (position < header_prefix_len (self) ||
      position >= g_list_model_get_n_items (G_LIST_MODEL (self->store)))
    return;
  g_autoptr(SpotifyGtkTrackItem) removed = g_list_model_get_item (G_LIST_MODEL (self->store), position);
  const SpotifyNativeTrack *removed_track = spotifygtk_track_item_get_track (removed);
  guint device_index = removed_track ? removed_track->device_index : 0;
  g_list_store_remove (self->store, position);
  if (self->playlist_uri &&
      g_list_model_get_n_items (G_LIST_MODEL (self->store)) == header_prefix_len (self))
    show_empty_list (self);
  /* Overlay anchors can put storage entries in a different visual order.
   * Keep their storage indexes accurate after deleting an earlier entry. */
  if (device_index)
    for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (self->store)); i++) {
      g_autoptr(SpotifyGtkTrackItem) item = g_list_model_get_item (G_LIST_MODEL (self->store), i);
      SpotifyNativeTrack *track = (SpotifyNativeTrack *) spotifygtk_track_item_get_track (item);
      if (track && track->device_index > device_index) track->device_index--;
    }
}

void
spotifygtk_track_list_remove_native_track (SpotifyGtkTrackList *self, guint position)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  spotifygtk_track_list_remove_position (self, position + header_prefix_len (self));
}

gint
spotifygtk_track_list_device_index_at (SpotifyGtkTrackList *self, guint position)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self), -1);
  guint len = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  if (position >= len) return -1;
  g_autoptr(SpotifyGtkTrackItem) target =
    g_list_model_get_item (G_LIST_MODEL (self->store), position);
  const SpotifyNativeTrack *target_track = spotifygtk_track_item_get_track (target);
  if (!target_track || g_strcmp0 (target_track->section_detail, "On this device") != 0)
    return -1;
  if (target_track->device_index)
    return (gint) target_track->device_index - 1;
  gint device_index = 0;
  for (guint i = 0; i <= position; i++) {
    g_autoptr(SpotifyGtkTrackItem) item =
      g_list_model_get_item (G_LIST_MODEL (self->store), i);
    const SpotifyNativeTrack *track = item ? spotifygtk_track_item_get_track (item) : NULL;
    gboolean device = track &&
      g_strcmp0 (track->section_detail, "On this device") == 0;
    if (i == position) return device ? (track->device_index
      ? (gint) track->device_index - 1 : device_index) : -1;
    if (device) device_index++;
  }
  return -1;
}

/* Release the artwork of every bound row. Touches only live bindings -- the
 * same handful refresh_liked() walks. See album_grid's release_covers. */
void
spotifygtk_track_list_release_covers (SpotifyGtkTrackList *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  if (!self->bound_rows)
    return;

  for (guint i = 0; i < self->bound_rows->len; i++)
    spotifygtk_track_row_release_cover (g_ptr_array_index (self->bound_rows, i));
}

/*
 * How far the duration column sits in from this list's own right edge.
 *
 * An inset rather than a position, and measured against the list rather than
 * against the page, because the caller uses it to set a margin on a *sibling*
 * of this list. Measured against the page, that margin changed the page's
 * width demand, which moved the durations, which changed the next
 * measurement -- the alignment chased itself and settled somewhere wrong.
 * Nothing here can be affected by what the header does.
 */
gboolean
spotifygtk_track_list_duration_inset (SpotifyGtkTrackList *self,
                                      gdouble *out_inset)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self), FALSE);
  if (!self->bound_rows)
    return FALSE;

  gint width = gtk_widget_get_width (GTK_WIDGET (self));
  if (width <= 0)
    return FALSE;

  for (guint i = 0; i < self->bound_rows->len; i++) {
    GtkWidget *row = g_ptr_array_index (self->bound_rows, i);
    gdouble edge = 0;
    gboolean current_width = TRUE;
    GtkWidget *child = row;
    /* A mapped recycling slot can still have its previous viewport width.
     * Compare allocation slots (including CSS/margins), not content widths,
     * before converting a child position into a layout-affecting inset. */
    while (child && child != GTK_WIDGET (self->list)) {
      GtkWidget *parent = gtk_widget_get_parent (child);
      if (!parent) { current_width = FALSE; break; }
      G_GNUC_BEGIN_IGNORE_DEPRECATIONS
      gint allocated = gtk_widget_get_allocated_width (child);
      G_GNUC_END_IGNORE_DEPRECATIONS
      if (ABS (allocated - gtk_widget_get_width (parent)) > 1) {
        current_width = FALSE;
        break;
      }
      child = parent;
    }
    if (current_width && child == GTK_WIDGET (self->list) &&
        row_in_allocated_viewport (self, row) &&
        spotifygtk_track_row_duration_edge (SPOTIFYGTK_TRACK_ROW (row),
                                            GTK_WIDGET (self), &edge) &&
        edge > 0) {
      *out_inset = (gdouble) width - edge;
      return TRUE;
    }
  }
  return FALSE;
}

/* Ask the rows on screen for their artwork again. The counterpart to
 * release_covers: a page returning to view does not rebind its rows, so
 * something has to say "you may load again".
 *
 * Only the ones being looked at, for the same reason the settle path filters:
 * bound_rows follows GtkListView's recycling pool, which is an order of
 * magnitude larger than the viewport, so "every bound row" meant re-fetching
 * a couple of hundred covers every time a page was returned to. */
void
spotifygtk_track_list_reload_covers (SpotifyGtkTrackList *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  if (!self->bound_rows)
    return;

  for (guint i = 0; i < self->bound_rows->len; i++) {
    GtkWidget *row = g_ptr_array_index (self->bound_rows, i);
    guint position = GPOINTER_TO_UINT (
      g_object_get_data (G_OBJECT (row), "row-position"));
    if (self->velocity_overscan ?
        (position_in_overscan (self, position) ||
         row_in_allocated_viewport (self, row)) :
        row_near_viewport (self, row))
      spotifygtk_track_row_retry_cover (SPOTIFYGTK_TRACK_ROW (row));
  }
}

void
spotifygtk_track_list_set_velocity_overscan (SpotifyGtkTrackList *self,
                                             gboolean             enabled)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  enabled = !!enabled;
  if (self->velocity_overscan == enabled)
    return;

  self->velocity_overscan = enabled;
  self->overscan_valid = FALSE;
  self->scroll_velocity = 0.0;
  self->velocity_last_us = 0;

  for (guint i = 0; i < self->bound_rows->len; i++) {
    SpotifyGtkTrackRow *row = g_ptr_array_index (self->bound_rows, i);
    g_object_set_data (G_OBJECT (row), "overscan-retained",
                       enabled ? GUINT_TO_POINTER (1u) : NULL);
    spotifygtk_track_row_set_cover_hold (row, enabled);
    if (enabled)
      spotifygtk_track_row_release_cover (row);
    else if (row_near_viewport (self, GTK_WIDGET (row)))
      spotifygtk_track_row_retry_cover (row);
  }
  if (enabled)
    schedule_velocity_overscan (self);
  else
    g_clear_handle_id (&self->overscan_idle_id, g_source_remove);
}

SpotifyGtkTrackList *
spotifygtk_track_list_new (void)
{
  return g_object_new (SPOTIFYGTK_TYPE_TRACK_LIST, NULL);
}

GtkScrolledWindow *
spotifygtk_track_list_get_scroller (SpotifyGtkTrackList *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self), NULL);
  return GTK_SCROLLED_WINDOW (self->scroller);
}

void
spotifygtk_track_list_clear (SpotifyGtkTrackList *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  self->overscan_valid = FALSE;
  ensure_page_header_placeholder (self);
  guint prefix = header_prefix_len (self);
  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  if (n > prefix)
    g_list_store_splice (self->store, prefix, n - prefix, NULL, 0);
  spotifygtk_track_list_set_status (self, NULL);
}

void
spotifygtk_track_list_scroll_to_top (SpotifyGtkTrackList *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  spotifygtk_smooth_scroll_cancel (GTK_SCROLLED_WINDOW (self->scroller));
  /* scroll_to(0) only promises to bring the item into view and can keep a
   * deferred target until this page is mapped again. That late target was
   * the apparent recenter after returning to Search/album pages. The stable
   * first item now survives model replacement, so reset the adjustment
   * directly with no queued GTK scroll request. */
  if (self->vadj)
    gtk_adjustment_set_value (self->vadj,
                              gtk_adjustment_get_lower (self->vadj));
}

void
spotifygtk_track_list_set_status (SpotifyGtkTrackList *self, const gchar *message)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));

  if (message && *message) {
    gtk_label_set_text (self->status, message);
    gtk_widget_set_visible (GTK_WIDGET (self->status), TRUE);
  } else {
    gtk_widget_set_visible (GTK_WIDGET (self->status), FALSE);
  }
}

/*
 * Render at full height inside somebody else's scroller.
 *
 * The list normally owns a scroller and expands to fill its page. On a page
 * that scrolls as a whole -- an artist, where the tracks are one section among
 * several -- that produces a scroller inside a scroller, which traps the wheel
 * and gives the inner list a scrollbar of its own halfway down the page.
 *
 * Policy NEVER plus propagate-natural-height makes it ask for exactly the
 * height of its rows and let the page do the scrolling.
 */
void
spotifygtk_track_list_set_inline (SpotifyGtkTrackList *self, gboolean inlined)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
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
spotifygtk_track_list_set_external_viewport (SpotifyGtkTrackList *self,
                                             GtkScrolledWindow  *scroller)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  g_return_if_fail (scroller == NULL || GTK_IS_SCROLLED_WINDOW (scroller));

  GtkAdjustment *next = scroller
    ? gtk_scrolled_window_get_vadjustment (scroller)
    : gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scroller));
  if (self->vadj == next && self->viewport_scroller == GTK_WIDGET (scroller))
    return;

  if (self->vadj)
    g_signal_handlers_disconnect_by_func (self->vadj,
                                          G_CALLBACK (on_vadj_changed), self);
  if (self->vadj)
    g_signal_handlers_disconnect_by_func (self->vadj,
                                          G_CALLBACK (on_vadj_geometry), self);
  self->viewport_scroller = GTK_WIDGET (scroller);
  self->vadj = next;
  if (self->vadj)
    g_signal_connect (self->vadj, "value-changed",
                      G_CALLBACK (on_vadj_changed), self);
  if (self->vadj) {
    g_signal_connect (self->vadj, "notify::upper",
                      G_CALLBACK (on_vadj_geometry), self);
    g_signal_connect (self->vadj, "notify::page-size",
                      G_CALLBACK (on_vadj_geometry), self);
  }
  self->overscan_valid = FALSE;
  schedule_velocity_overscan (self);
}

void
spotifygtk_track_list_set_numbered (SpotifyGtkTrackList *self, gboolean numbered)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  self->numbered = numbered;
}

void
spotifygtk_track_list_set_show_type (SpotifyGtkTrackList *self, gboolean show)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  self->show_type = !!show;
  for (guint i = 0; i < self->bound_rows->len; i++)
    spotifygtk_track_row_set_show_type (g_ptr_array_index (self->bound_rows, i), show);
}

void
spotifygtk_track_list_set_show_album (SpotifyGtkTrackList *self, gboolean show)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  self->show_album = !!show;
  for (guint i = 0; i < self->bound_rows->len; i++)
    spotifygtk_track_row_set_show_album (g_ptr_array_index (self->bound_rows, i), show);
}

void
spotifygtk_track_list_set_show_cover (SpotifyGtkTrackList *self, gboolean show)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  self->show_cover = !!show;
  for (guint i = 0; i < self->bound_rows->len; i++)
    spotifygtk_track_row_set_show_cover (g_ptr_array_index (self->bound_rows, i), show);
}



static void
replace_items (SpotifyGtkTrackList *self, GPtrArray *items, gint64 build_started_us)
{
  guint prefix = header_prefix_len (self);
  guint existing = g_list_model_get_n_items (G_LIST_MODEL (self->store)) - prefix;
  /* Only declare equal-height groups to runtimes that advertise this optional
   * protocol. The page header is variable; tracks and release headings have
   * separate layouts. GTK learns each group's extent from actual widgets at
   * the current width, without constructing the whole discography. */
  if (self->sectioned && prefix <= 16384 && items->len <= 16384 - prefix &&
      GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (self->list),
        "gtk4-enhanced-item-extents-groups-version")) == 1 &&
      GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (self->list),
        "gtk4-enhanced-item-extents-default-v1")) > 0) {
    guint8 *groups = g_new0 (guint8, prefix + items->len);
    for (guint i = 0; i < items->len; i++) {
      const SpotifyNativeTrack *item_track = spotifygtk_track_item_get_track (
        g_ptr_array_index (items, i));
      groups[prefix + i] = is_section_header_placeholder (item_track) ? 2 : 1;
    }
    g_object_set_data_full (G_OBJECT (self->list), "gtk4-enhanced-item-extents-groups-v1",
      g_bytes_new_take (groups, prefix + items->len), (GDestroyNotify) g_bytes_unref);
    if (self->trace_scroll)
      g_message ("track-list-profile: grouped height estimates enabled items=%u",
                 prefix + items->len);
  } else
    g_object_set_data (G_OBJECT (self->list), "gtk4-enhanced-item-extents-groups-v1", NULL);

  gint64 splice_started_us = self->trace_scroll ? g_get_monotonic_time () : 0;
  gboolean at_start = self->vadj
                      && gtk_adjustment_get_value (self->vadj)
                             <= gtk_adjustment_get_lower (self->vadj) + 1;
  g_list_store_splice (self->store, prefix, existing, items->pdata, items->len);
  if (at_start && prefix && items->len)
    gtk_list_view_scroll_to (self->list, 0, GTK_LIST_SCROLL_NONE, NULL);
  if (self->trace_scroll)
    g_message ("track-list-profile: replace old=%u new=%u build=%.1fms"
               " splice=%.1fms bound=%u",
               existing, items->len,
               (splice_started_us - build_started_us) / 1000.0,
               (g_get_monotonic_time () - splice_started_us) / 1000.0,
               self->bound_rows->len);
  self->overscan_valid = FALSE;
  schedule_velocity_overscan (self);

  guint shown = items->len;
  spotifygtk_track_list_set_status (self, shown == 0 ? "Nothing playable here." : NULL);

  /*
   * Give this list's own rows a retry shortly after they bind.
   *
   * Cover deferral is global but the retry that lifts it is not: on_scroll_settled
   * clears the flag and then re-asks only for the rows of the list whose timer
   * fired. So a list populated while some other list was scrolling had every
   * cover request dropped, and nothing ever came back for them -- an album
   * opened for the first time showed no artwork at all, while opening it again
   * (no scroll in flight, deferral off) loaded everything.
   *
   * Arming the same timer here means new content always gets one retry of its
   * own, whoever happened to be scrolling when it arrived.
   */
  if (shown > 0 && self->settle_id == 0)
    self->settle_id = g_timeout_add (SETTLE_MS, on_scroll_settled, self);
}

/* Liked Songs already owns the items. Filtering and sorting only change their
 * order and membership. Binding synchronizes the current playback state. */
void
spotifygtk_track_list_set_items (SpotifyGtkTrackList *self, GPtrArray *items)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self) && items != NULL);
  g_return_if_fail (!self->sectioned && !self->page_header);
  replace_items (self, items, self->trace_scroll ? g_get_monotonic_time () : 0);
}

void
spotifygtk_track_list_set_native_tracks (SpotifyGtkTrackList *self, GPtrArray *tracks)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));
  gint64 build_started_us = self->trace_scroll ? g_get_monotonic_time () : 0;

  ensure_page_header_placeholder (self);
  guint prefix = header_prefix_len (self);
  guint existing = g_list_model_get_n_items (G_LIST_MODEL (self->store)) - prefix;

  if (!tracks || tracks->len == 0) {
    g_object_set_data (G_OBJECT (self->list), "gtk4-enhanced-item-extents-groups-v1", NULL);
    if (existing > 0)
      g_list_store_splice (self->store, prefix, existing, NULL, 0);
    show_empty_list (self);
    return;
  }

  /*
   * Build the whole set, then splice it in as one operation.
   *
   * g_list_store_append() in a loop emits items-changed once per item, and
   * GtkListView does real work on each -- so replacing a 4800-track listing
   * meant 4800 emissions and 4800 rounds of view revalidation. That is what
   * made replacing a large listing stutter.
   *
   * A splice is one emission, whatever the size, and it also replaces the
   * separate remove_all that used to emit its own.
   */
  GPtrArray *items = g_ptr_array_new_full (tracks->len, g_object_unref);

  guint section_number = 0;
  for (guint i = 0; i < tracks->len; i++) {
    const SpotifyNativeTrack *track = g_ptr_array_index (tracks, i);
    if (!track || !track->uri)
      continue;
    if (self->sectioned && track->section_title && *track->section_title) {
      SpotifyNativeTrack header = {
        .uri = SECTION_HEADER_PLACEHOLDER_URI,
        .album_uri = track->album_uri,
        .section_title = track->section_title,
        .section_detail = track->section_detail,
      };
      g_ptr_array_add (items, spotifygtk_track_item_new (&header, 0));
      section_number = 0;
    }
    section_number++;
    guint number = self->sectioned ? section_number : items->len + 1;
    g_ptr_array_add (items, playable_item_new (self, track, number));
  }

  replace_items (self, items, build_started_us);
  g_ptr_array_unref (items);
}

static SpotifyGtkTrackItem *
context_item (const SpotifyNativeTrack *context, GHashTable *old_contexts)
{
  SpotifyGtkTrackItem *old_item = g_hash_table_lookup (old_contexts, context->uri);
  const SpotifyNativeTrack *old = old_item
    ? spotifygtk_track_item_get_track (old_item) : NULL;
  if (old && g_strcmp0 (old->name, context->name) == 0 &&
      g_strcmp0 (old->artists, context->artists) == 0 &&
      g_strcmp0 (old->cover_id, context->cover_id) == 0)
    return g_object_ref (old_item);
  return spotifygtk_track_item_new (context, 0);
}

void
spotifygtk_track_list_set_search_contexts (SpotifyGtkTrackList *self,
                                            GPtrArray *contexts)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));

  g_autoptr(GPtrArray) previous = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr(GPtrArray) desired = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr(GHashTable) available = g_hash_table_new (g_str_hash, g_str_equal);
  g_autoptr(GHashTable) old_contexts = g_hash_table_new (g_str_hash, g_str_equal);
  g_autoptr(GHashTable) used = g_hash_table_new (g_str_hash, g_str_equal);

  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  for (guint i = 0; i < n; i++) {
    SpotifyGtkTrackItem *item = g_list_model_get_item (G_LIST_MODEL (self->store), i);
    g_ptr_array_add (previous, item);
    const SpotifyNativeTrack *track = spotifygtk_track_item_get_track (item);
    if (is_context_result (track))
      g_hash_table_insert (old_contexts, track->uri, item);
  }
  /* Keep the same sentinel object at the start when Search inserts/removes
   * album or playlist results. Replacing it would unbind the page header. */
  if (self->page_header && previous->len > 0)
    g_ptr_array_add (desired, g_object_ref (g_ptr_array_index (previous, 0)));
  for (guint i = 0; contexts && i < contexts->len; i++) {
    const SpotifyNativeTrack *context = g_ptr_array_index (contexts, i);
    if (!is_context_result (context)) continue;
    if (i == 0 && g_str_has_prefix (context->uri, "spotify:artist:")) {
      g_hash_table_add (used, context->uri);
      g_ptr_array_add (desired, context_item (context, old_contexts));
    } else
      g_hash_table_insert (available, context->uri, (gpointer) context);
  }

  for (guint i = 0; i < previous->len; i++) {
    SpotifyGtkTrackItem *item = g_ptr_array_index (previous, i);
    const SpotifyNativeTrack *track = spotifygtk_track_item_get_track (item);
    if (is_context_result (track) || is_page_header_placeholder (track))
      continue;
    g_ptr_array_add (desired, g_object_ref (item));
    const SpotifyNativeTrack *album = track->album_uri
      ? g_hash_table_lookup (available, track->album_uri) : NULL;
    if (album && !g_hash_table_contains (used, album->uri)) {
      g_hash_table_add (used, album->uri);
      g_ptr_array_add (desired, context_item (album, old_contexts));
    }
  }

  /* Keep additional artist matches below songs in compact mode. */
  for (guint pass = 0; pass < 2; pass++) {
    for (guint i = 0; contexts && i < contexts->len; i++) {
      const SpotifyNativeTrack *context = g_ptr_array_index (contexts, i);
      if (!is_context_result (context) ||
          g_hash_table_contains (used, context->uri) ||
          (g_str_has_prefix (context->uri, "spotify:playlist:") != (pass == 1)))
        continue;
      g_hash_table_add (used, context->uri);
      g_ptr_array_add (desired, context_item (context, old_contexts));
    }
  }
  /* Preserve common prefix/suffix widgets when optional results arrive.
   * The song list must not flash or reload its covers for a playlist suffix. */
  guint prefix = 0, suffix = 0;
  while (prefix < previous->len && prefix < desired->len &&
         previous->pdata[prefix] == desired->pdata[prefix])
    prefix++;
  while (suffix < previous->len - prefix && suffix < desired->len - prefix &&
         previous->pdata[previous->len - suffix - 1] ==
         desired->pdata[desired->len - suffix - 1])
    suffix++;
  guint removed = previous->len - prefix - suffix;
  guint added = desired->len - prefix - suffix;
  if (removed || added) {
    g_list_store_splice (self->store, prefix, removed,
      added ? desired->pdata + prefix : NULL, added);
    self->overscan_valid = FALSE;
    schedule_velocity_overscan (self);
  }
}

const SpotifyNativeTrack *
spotifygtk_track_list_first_track (SpotifyGtkTrackList *self)
{
  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  for (guint i = 0; i < n; i++) {
    g_autoptr(SpotifyGtkTrackItem) item = g_list_model_get_item (G_LIST_MODEL (self->store), i);
    const SpotifyNativeTrack *track = spotifygtk_track_item_get_track (item);
    if (track && !is_page_header_placeholder (track) &&
        !is_section_header_placeholder (track) && !is_context_result (track))
      return track;
  }
  return NULL;
}

/* Playback keeps the immutable strings and artist credits alive through
 * their item, even after a filter or page replacement drops the model.
 * Copy the scalars so renumbering device playlist entries stays local. */
typedef struct {
  SpotifyNativeTrack track;
  SpotifyGtkTrackItem *owner;
} PlaybackEntry;

static void
playback_entry_free (gpointer data)
{
  PlaybackEntry *entry = data;
  g_object_unref (entry->owner);
  g_free (entry);
}

static GPtrArray *
snapshot_tracks (SpotifyGtkTrackList *self, gboolean for_playback,
                 const SpotifyNativeTrack *target, gint *index)
{
  if (index)
    *index = -1;
  g_return_val_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self), NULL);

  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->store));
  GPtrArray *out = g_ptr_array_new_full (n, for_playback ? playback_entry_free
    : (GDestroyNotify) spotifygtk_native_track_free);
  for (guint i = 0; i < n; i++) {
    g_autoptr(SpotifyGtkTrackItem) item =
      g_list_model_get_item (G_LIST_MODEL (self->store), i);
    const SpotifyNativeTrack *track = spotifygtk_track_item_get_track (item);
    if (!is_page_header_placeholder (track)
        && !is_section_header_placeholder (track)
        && !is_context_result (track))
      {
        if (index && track == target)
          *index = (gint)out->len;
        if (for_playback) {
          PlaybackEntry *entry = g_new (PlaybackEntry, 1);
          entry->track = *track;
          entry->owner = g_steal_pointer (&item);
          g_ptr_array_add (out, entry);
        } else
          g_ptr_array_add (out, spotifygtk_native_track_copy (track));
      }
  }

  return out;
}

GPtrArray *
spotifygtk_track_list_snapshot (SpotifyGtkTrackList *self)
{
  return snapshot_tracks (self, FALSE, NULL, NULL);
}

GPtrArray *
spotifygtk_track_list_snapshot_for_track (SpotifyGtkTrackList *self,
                                          const SpotifyNativeTrack *target,
                                          gint *index)
{
  return snapshot_tracks (self, TRUE, target, index);
}

void
spotifygtk_track_list_set_playing_uri (SpotifyGtkTrackList *self,
                                       const gchar *uri,
                                       gboolean     playing)
{
  g_return_if_fail (SPOTIFYGTK_IS_TRACK_LIST (self));

  if (g_strcmp0 (self->playing_uri, uri) != 0) {
    g_free (self->playing_uri);
    self->playing_uri = g_strdup (uri);
  }
  self->playing = playing;

  for (guint i = 0; i < self->bound_rows->len; i++) {
    SpotifyGtkTrackRow *row = g_ptr_array_index (self->bound_rows, i);
    SpotifyGtkTrackItem *item = g_object_get_data (G_OBJECT (row), "bound-item");
    const gchar *item_uri = item ? spotifygtk_track_item_get_uri (item) : NULL;
    gboolean current = uri && g_strcmp0 (uri, item_uri) == 0;
    if (item)
      spotifygtk_track_item_set_playing (item, current, current && !playing);
  }
}
