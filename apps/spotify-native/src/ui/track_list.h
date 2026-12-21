/*
 * track_list.h — Reusable scrolling list of TrackRows.
 *
 * Every page that shows tracks (liked songs, playlist contents, search
 * results) needs the same three things: a scroller, rows built from a
 * JsonArray, and a status line for empty/error/loading states. This is that,
 * so the pages themselves only deal with which endpoint to call.
 */

#pragma once

#include <adwaita.h>
#include <json-glib/json-glib.h>

#include "spotify/session.h"
#include "track_item.h"

G_BEGIN_DECLS

#define SPOTIFYGTK_TYPE_TRACK_LIST (spotifygtk_track_list_get_type ())
G_DECLARE_FINAL_TYPE (SpotifyGtkTrackList, spotifygtk_track_list,
                      SPOTIFYGTK, TRACK_LIST, GtkBox)

/* Snapshot the glass and page children; retain existing allocation/scrolling. */
void spotifygtk_snapshot_header_transparency (GtkWidget *page,
                                               GtkWidget *content,
                                               SpotifyGtkTrackList *tracks,
                                               GtkSnapshot *snapshot);
void spotifygtk_snapshot_scrolled_header_transparency (GtkWidget *page,
                                                        GtkWidget *content,
                                                        GtkScrolledWindow *scroller,
                                                        GtkSnapshot *snapshot);
void spotifygtk_snapshot_menu_header_transparency (GtkWidget *menu,
                                                    GtkScrolledWindow *scroller,
                                                    GtkSnapshot *snapshot);

/* Borrow the shared set of liked URIs. Not copied -- consulted on bind. */
typedef GtkWidget *(*SpotifyGtkTrackSectionFunc) (const SpotifyNativeTrack *track,
                                                   gpointer user_data);
/* Enable section headings before replacing the model. Each heading is its own
 * non-playable virtual item; NULL uses a compact text heading. Custom widgets
 * exist only while their header item is bound, never inside a track row. */
void spotifygtk_track_list_set_section_factory (SpotifyGtkTrackList *self,
                                                SpotifyGtkTrackSectionFunc fn,
                                                gpointer user_data);

void spotifygtk_track_list_set_liked_set (SpotifyGtkTrackList *self, GHashTable *set);

/* Repaint hearts for rows currently on screen, after the shared set changes. */
void spotifygtk_track_list_refresh_liked (SpotifyGtkTrackList *self);

/*
 * The playlist this list is showing, or NULL for anything else. Only the track
 * context menu reads it, to offer removal from that playlist instead of
 * addition to some other one.
 */
void spotifygtk_track_list_set_playlist_uri (SpotifyGtkTrackList *self, const gchar *uri);
const gchar *spotifygtk_track_list_get_playlist_uri (SpotifyGtkTrackList *self);

/* Same borrowed-set arrangement as the liked set above. */
void spotifygtk_track_list_set_unavailable_set (SpotifyGtkTrackList *self, GHashTable *set);
void spotifygtk_track_list_refresh_unavailable (SpotifyGtkTrackList *self);

/* Show or hide the per-row like control. Hidden on the Liked Songs page. */
void spotifygtk_track_list_set_show_like (SpotifyGtkTrackList *self, gboolean show);

/* Reuse existing items for unsectioned lists. The store takes its own refs. */
void spotifygtk_track_list_set_items (SpotifyGtkTrackList *self, GPtrArray *items);
void spotifygtk_track_list_insert_item (SpotifyGtkTrackList *self, guint position,
                                        SpotifyGtkTrackItem *item);

/*
 * Splice one row in or out, leaving the rest of the list alone.
 *
 * For a membership change of exactly one row -- a like or an unlike. Handing
 * set_native_tracks() the new listing instead rebuilds every row and loses the
 * scroll position, which on a large library is a jump from wherever the user
 * was back to the top. Numbering follows automatically.
 *
 * The caller is responsible for the position matching its own model.
 */
void spotifygtk_track_list_insert_native_track (SpotifyGtkTrackList      *self,
                                                guint                     position,
                                                const SpotifyNativeTrack *track);
/* Playable position, matching insert_native_track; excludes the page header. */
void spotifygtk_track_list_remove_native_track (SpotifyGtkTrackList *self, guint position);
/* Raw model position, including page/section headers (playlist row actions). */
void spotifygtk_track_list_remove_position (SpotifyGtkTrackList *self, guint position);
/* Index within device-only playlist entries before a visible row; -1 if the
 * row is not device-only. Includes the virtual page header in position. */
gint spotifygtk_track_list_device_index_at (SpotifyGtkTrackList *self, guint position);

/* Release the artwork of every bound row, for a page that is no longer
 * visible. Ids are kept, so the art returns when the page does. */
void spotifygtk_track_list_release_covers (SpotifyGtkTrackList *self);

/* Re-request artwork for every bound row, after release_covers. */
void spotifygtk_track_list_reload_covers (SpotifyGtkTrackList *self);

/* Enable or disable the velocity-aware visible/overscan artwork window.
 * Track lists enable it by default; this remains available for specialized
 * embedded lists that may need to opt out. */
void spotifygtk_track_list_set_velocity_overscan (SpotifyGtkTrackList *self,
                                                  gboolean             enabled);

SpotifyGtkTrackList *spotifygtk_track_list_new (void);
/* Borrow the list's scroll viewport for nested scroll routing. */
GtkScrolledWindow *spotifygtk_track_list_get_scroller (SpotifyGtkTrackList *self);
/* Own a page header as the list's single scrollable GTK section header.
 * The widget must be unparented when passed and is used for this list's life. */
void spotifygtk_track_list_set_page_header (SpotifyGtkTrackList *self,
                                            GtkWidget *header);


/*
 * Populate from the native session. `tracks` is a GPtrArray of
 * SpotifyNativeTrack* as returned by
 * spotifygtk_native_session_load_tracks_finish(); the list takes its own
 * copies, so the caller may unref it immediately.
 *
 * Emits "track-activated" with a SpotifyNativeTrack* (not a JsonObject)
 * when a row from this path is activated — see the signal note below.
 */
void spotifygtk_track_list_set_native_tracks (SpotifyGtkTrackList *self,
                                              GPtrArray           *tracks);

/* Search-only album and playlist rows in the same virtual list as songs.
 * NULL removes them; snapshot() continues to return playable tracks only. */
void spotifygtk_track_list_set_search_contexts (SpotifyGtkTrackList *self,
                                                GPtrArray *contexts);
void spotifygtk_track_list_set_show_type (SpotifyGtkTrackList *self,
                                          gboolean show);
void spotifygtk_track_list_set_show_album (SpotifyGtkTrackList *self,
                                           gboolean show);
void spotifygtk_track_list_set_show_cover (SpotifyGtkTrackList *self,
                                           gboolean show);

/* Show a message instead of rows (loading, empty, error). */
void spotifygtk_track_list_set_status (SpotifyGtkTrackList *self, const gchar *message);

void spotifygtk_track_list_clear (SpotifyGtkTrackList *self);
/* Reset a reused detail page before and after replacing its track model. */
void spotifygtk_track_list_scroll_to_top (SpotifyGtkTrackList *self);

/* Number rows 1..n rather than showing per-row art. */
/* Size to content and let an outer scroller do the scrolling, for a list that
 * is one section of a longer page rather than the page itself. */
/* How far the duration column sits in from this list's right edge, for a
 * header that wants to line up with it. An inset rather than a position, so a
 * margin set from it cannot move what it measured. FALSE until a row is laid
 * out. */
gboolean spotifygtk_track_list_duration_inset (SpotifyGtkTrackList *self,
                                               gdouble *out_inset);

void spotifygtk_track_list_set_inline (SpotifyGtkTrackList *self, gboolean inlined);

/* Use an enclosing scroller as the artwork viewport for an inline list. The
 * list still sizes into the outer page, but overscan follows what the user can
 * actually see instead of treating its entire natural height as visible. */
void spotifygtk_track_list_set_external_viewport (SpotifyGtkTrackList *self,
                                                  GtkScrolledWindow  *scroller);

void spotifygtk_track_list_set_numbered (SpotifyGtkTrackList *self, gboolean numbered);

/*
 * Reserve `px` of empty space above the first row, inside the scrollable area
 * so it scrolls away with the content. The search page uses this to float a
 * translucent header over the list: rows start below the header but slide up
 * underneath it as you scroll.
 */
void spotifygtk_track_list_set_top_inset (SpotifyGtkTrackList *self, gint px);

/* Indent the actual rows and status text without shrinking the full-height
 * list container. Useful beneath overlay headers, where an outer margin would
 * otherwise appear as a page-height background strip. */
void spotifygtk_track_list_set_content_margins (SpotifyGtkTrackList *self,
                                                gint                 start,
                                                gint                 end);

/* Keep a section header full-width while insetting only its track rows.
 * Search uses this so its album shelf clips at the pane edge, as in b2e74f2. */
void spotifygtk_track_list_set_row_margins (SpotifyGtkTrackList *self,
                                            gint start, gint end);

/* Mark whichever row matches `uri` as the current track. Pass NULL to clear.
 * `playing` false with a non-NULL uri means paused: the row keeps its
 * indicator but stops animating. */
void spotifygtk_track_list_set_playing_uri (SpotifyGtkTrackList *self,
                                            const gchar *uri,
                                            gboolean     playing);

/*
 * Snapshot the list's current tracks, in display order, as a fresh GPtrArray
 * of SpotifyNativeTrack* (deep copies, free func set). Used as the play
 * context so Next/Previous can walk the same ordering the user is looking at,
 * independent of the list being later cleared or refilled. Returns an empty
 * array (never NULL) for an empty list; unref when done.
 */
GPtrArray *spotifygtk_track_list_snapshot (SpotifyGtkTrackList *self);

/* Signals:
 * - track-activated (gpointer track)
 * - context-activated (gpointer album_or_playlist)
 * - context-menu (gpointer context, GtkWidget *anchor, gdouble x, gdouble y)
 *
 *   The payload type follows whichever setter populated the list:
 *   JsonObject* after set_tracks(), SpotifyNativeTrack* after
 *   set_native_tracks(). A given list is only ever filled by one of them,
 *   so a page always knows which it is receiving.
 *
 * - add-to-liked (gpointer track)   — SpotifyNativeTrack*, right-click menu
 * - remove-from-liked (gpointer track) — the same entry when already saved
 * - add-to-playlist (gpointer track, GtkPopover *submenu) — populates the side menu
 * - add-to-queue (gpointer track)   — SpotifyNativeTrack*, right-click menu
 * - go-to-album  (gpointer track)   — SpotifyNativeTrack*, right-click menu
 * - go-to-artist (gpointer track)   — SpotifyNativeTrack*, right-click menu
 *
 *   For all three the payload is a SpotifyNativeTrack* that is only valid for
 *   the duration of the emission; a handler that needs to keep it must copy.
 */


const SpotifyNativeTrack *spotifygtk_track_list_first_track (SpotifyGtkTrackList *self);
/* Read-only playback snapshot. Unref the array to release its metadata.
 * The selected index is by item identity, even for duplicate track URIs. */
GPtrArray *spotifygtk_track_list_snapshot_for_track (
    SpotifyGtkTrackList *self, const SpotifyNativeTrack *target, gint *index);

void spotifygtk_track_list_allow_moves (SpotifyGtkTrackList *self, gboolean enabled);
void spotifygtk_track_list_apply_move (SpotifyGtkTrackList *self, guint from, guint to);

G_END_DECLS
