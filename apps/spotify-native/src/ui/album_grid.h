/*
 * album_grid.h — A grid or shelf of album cards derived from a track list.
 *
 * See album_grid.c for why the albums come from the tracks themselves rather
 * than a dedicated endpoint (there isn't one on the native stack).
 */

#pragma once

#include <gtk/gtk.h>

#include "spotify/session.h"

G_BEGIN_DECLS

static inline const gchar *
spotifygtk_card_placeholder (const gchar *uri)
{
  if (uri && (g_str_has_prefix (uri, "spotify:playlist:") ||
              g_str_has_prefix (uri, "local:playlist:")))
    return "spotifygtk-playlist-symbolic";
  if (uri && (g_str_has_prefix (uri, "spotify:artist:") ||
              g_str_has_prefix (uri, "local:artist:")))
    return "spotifygtk-artist-symbolic";
  return "spotifygtk-album-symbolic";
}

#define SPOTIFYGTK_TYPE_ALBUM_GRID (spotifygtk_album_grid_get_type ())
G_DECLARE_FINAL_TYPE (SpotifyGtkAlbumGrid, spotifygtk_album_grid,
                      SPOTIFYGTK, ALBUM_GRID, GtkBox)

/*
 * Whether a URI is currently pinned. The grid needs this only to label its
 * context menu item -- "Pin" or "Unpin" -- and the pin store lives with the
 * window, so it answers. A callback rather than a signal: a signal cannot
 * return a value, and the menu has to know before it is built.
 */
typedef gboolean (*SpotifyGtkAlbumPinQuery) (const gchar *uri, gpointer user_data);

/* A horizontal, scrolling shelf (Home/Search) or a wrapping grid (Library). */
SpotifyGtkAlbumGrid *spotifygtk_album_grid_new_shelf (void);
SpotifyGtkAlbumGrid *spotifygtk_album_grid_new_grid (void);
/* Home-only shelf spacing and hidden horizontal bar. Card visuals are shared
 * by all grids/shelves through media-card, without changing their geometry. */
void spotifygtk_album_grid_set_home_style (SpotifyGtkAlbumGrid *self);

/* Borrow the internal viewport for nested wheel routing. */
GtkScrolledWindow *spotifygtk_album_grid_get_scroller (SpotifyGtkAlbumGrid *self);
/* Home has multiple shelves in one vertical viewport. Keep artwork ownership
 * bounded to nearby shelves as well as horizontally visible cards. */
void spotifygtk_album_grid_set_outer_viewport (SpotifyGtkAlbumGrid *self,
                                               GtkScrolledWindow *outer);
/* Home-only: keep lightweight card data but release an inactive shelf's rows. */
void spotifygtk_album_grid_suspend_outer_view (SpotifyGtkAlbumGrid *self);
/* Home's single throttled vertical scan mounts nearby shelves during motion. */
void spotifygtk_album_grid_scan_outer_view (SpotifyGtkAlbumGrid *self);

/* Move by a viewport and land on a shelf stop. */
void spotifygtk_album_grid_scroll_shelf_page (SpotifyGtkAlbumGrid *self,
                                              gboolean forward);
/* Control resting alignment independently of responsive slot sizing. */
void spotifygtk_album_grid_set_free_shelf_scroll (SpotifyGtkAlbumGrid *self,
                                                 gboolean enabled);
void spotifygtk_album_grid_set_full_card_shelf (SpotifyGtkAlbumGrid *self,
                                                gboolean enabled);

/*
 * Replace the cards with the distinct albums present in `tracks` (a GPtrArray
 * of SpotifyNativeTrack*), in first-seen order, up to `max_albums`. The array
 * is only read, not kept. Returns how many cards were shown.
 */
void spotifygtk_album_grid_set_pin_query (SpotifyGtkAlbumGrid    *self,
                                          SpotifyGtkAlbumPinQuery fn,
                                          gpointer                user_data);

guint spotifygtk_album_grid_set_from_tracks (SpotifyGtkAlbumGrid *self,
                                             GPtrArray           *tracks,
                                             guint                max_albums);

/* Add one card directly. For things that are not albums -- playlists have no
 * album to group by and carry no cover of their own.
 *
 * Add each card once, complete. There is deliberately no API to patch a card
 * afterwards: doing that meant splicing the model, which destroys the item a
 * card is bound to and forces a rebind while cover loads are still in flight
 * against that card -- it crashed. Resolve first, then add. */
/* One card's worth of finished detail, for set_cards(). */
typedef struct {
  const gchar *uri;
  const gchar *title;
  const gchar *subtitle;
  const gchar *cover_id;
  gint64 added_at; /* optional seconds since epoch; Library sorts dated cards */
} SpotifyGtkCardSpec;

/*
 * Replace the whole grid in a single model change. Prefer this to clear() plus
 * a loop of add_card(): that is N+1 mutations, each destroying the items bound
 * cards are showing, and it crashes if a cover lands in the middle of one.
 */
void spotifygtk_album_grid_set_cards (SpotifyGtkAlbumGrid      *self,
                                      const SpotifyGtkCardSpec *cards,
                                      guint                     n_cards);

/* Replace only the suffix of a shelf. Search uses this when optional playlist
 * results arrive so the already visible album cards are not rebound. */
void spotifygtk_album_grid_replace_tail (SpotifyGtkAlbumGrid      *self,
                                         guint                     first,
                                         const SpotifyGtkCardSpec *cards,
                                         guint                     n_cards);

/* Borrow no card widget state: return the model's known cover ID, if any. */
gchar *spotifygtk_album_grid_dup_cover_id (SpotifyGtkAlbumGrid *self,
                                           const gchar *uri);

/* Ref the cover already painted on a bound card, if present. Navigation can
 * show this thumbnail immediately while the hero's full-size disk decode runs. */
GdkTexture *spotifygtk_album_grid_ref_visible_cover (SpotifyGtkAlbumGrid *self,
                                                      const gchar *uri);

/* Same album/playlist menu for a compact search row as for a shelf card. */
void spotifygtk_album_grid_present_context_menu (SpotifyGtkAlbumGrid      *self,
                                                 GtkWidget                *anchor,
                                                 const SpotifyGtkCardSpec *card,
                                                 gdouble                   x,
                                                 gdouble                   y);

/* Batch counterpart to add_pending_card(), so a followed-artist collection can
 * enter the virtualised model in one change and resolve only mapped cards. */
void spotifygtk_album_grid_set_pending_cards (SpotifyGtkAlbumGrid      *self,
                                              const SpotifyGtkCardSpec *cards,
                                              guint                     n_cards);

void spotifygtk_album_grid_add_card (SpotifyGtkAlbumGrid *self, const gchar *uri,
                                     const gchar *title, const gchar *subtitle,
                                     const gchar *cover_id);

/*
 * Lazy cards, for listings whose entries each cost a request to describe.
 *
 * add_pending_card() shows a card immediately from its URI alone; the grid
 * emits "card-needs-resolve" the first time that card is scrolled into view,
 * and the handler calls resolve_card() when the details arrive. On a large
 * listing this turns one request per entry into one per card actually seen.
 *
 * resolve_card() updates the item in place rather than splicing the model --
 * see its implementation for why patching cards any other way crashed.
 */
void spotifygtk_album_grid_add_pending_card (SpotifyGtkAlbumGrid *self,
                                             const gchar *uri,
                                             const gchar *placeholder_title,
                                             const gchar *subtitle);
void spotifygtk_album_grid_resolve_card (SpotifyGtkAlbumGrid *self, const gchar *uri,
                                         const gchar *title, const gchar *subtitle,
                                         const gchar *cover_id);

/* Release the artwork of every bound card, so the cover cache can actually
 * free it. For a page that is no longer visible; the ids are kept, so the art
 * reloads when it is looked at again. */
void spotifygtk_album_grid_release_covers (SpotifyGtkAlbumGrid *self);

/* Size to content and let an outer scroller do the scrolling, for a grid that
 * is one section of a longer page rather than the page itself. */
void spotifygtk_album_grid_set_inline (SpotifyGtkAlbumGrid *self, gboolean inlined);

/* Re-request artwork for every bound card, after release_covers. */
void spotifygtk_album_grid_reload_covers (SpotifyGtkAlbumGrid *self);

/*
 * Drop the card for `uri`, if it is here. Returns TRUE if one went.
 *
 * For a library that has just lost an album: the page is right except for that
 * one card, and rebuilding it from the server to learn as much costs a reload
 * and the scroll position with it.
 */
gboolean spotifygtk_album_grid_remove_uri (SpotifyGtkAlbumGrid *self, const gchar *uri);

void spotifygtk_album_grid_clear (SpotifyGtkAlbumGrid *self);
void spotifygtk_album_grid_reset_shelf (SpotifyGtkAlbumGrid *self);

/* Inset the cards while leaving the scrollbar flush with the widget edge.
 * Use this rather than a margin on the widget itself, which would push the
 * scrollbar inward too and leave a gutter beside it. */
void spotifygtk_album_grid_set_content_margins (SpotifyGtkAlbumGrid *self,
                                                int start, int end);

/* Filter cards locally by title/subtitle. Passing NULL or an empty string
 * restores the complete model without reloading it or its artwork. */
void spotifygtk_album_grid_set_filter_text (SpotifyGtkAlbumGrid *self,
                                            const gchar         *text);

/* Scrolling adjustment of the grid, for pages that react to scroll position. */
GtkAdjustment *spotifygtk_album_grid_get_vadjustment (SpotifyGtkAlbumGrid *self);

/* Compact ownership snapshot for -Dverbose_logging=true diagnostics. */
void spotifygtk_album_grid_log_stats (SpotifyGtkAlbumGrid *self,
                                      const gchar         *context);

/* Signal: album-activated (const gchar *uri, const gchar *name) */

/* Immutable shared URI set identifying the originating playback context only.
 * Paused playback retains its marker without an animation callback. */
void spotifygtk_album_grid_set_playback_contexts (SpotifyGtkAlbumGrid *self,
                                                  GHashTable *contexts,
                                                  gboolean playing);

G_END_DECLS
