/*
 * window.c — Main application window matching the mockup design.
 *
 * Dark theme layout:
 * ┌────────────────────────────────────────────────────────────────┐
 * │ Header Bar (SpotifyGTK)                                        │
 * ├──────────┬─────────────────────────────────┬──────────────────┤
 * │ Sidebar  │ Main Content                    │ Now Playing Panel│
 * │ (270px)  │                                 │ (300px)          │
 * │ Home     │ [Continue Listening cards]      │ Queue            │
 * │ Search   │                                 │ Track list       │
 * │ Liked    │ [Recently Played list]          │                  │
 * │ Library  │                                 │                  │
 * │ Downloads│                                 │                  │
 * │ ──────── │                                 │                  │
 * │ Pinned   │                                 │                  │
 * └──────────┴─────────────────────────────────┴──────────────────┘
 * │ Playback Bar (80px)                                            │
 * └────────────────────────────────────────────────────────────────┘
 */

#include "window.h"
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/wayland/gdkwayland.h>
#endif
#include "notice.h"
#include "../audio/output.h"
#include "../audio/sink.h"
#include "../spotify/connect_options.h"
#include "app_logo.h"
#include "artist_page.h"
#include "collection_sync.h"
#include "config.h"
#include "content_filter.h"
#include "context_menu.h"
#include "context_page.h"
#include "cover_loader.h"
#include "device_playlists.h"
#include "dialog_host.h"
#include "frame_policy.h"
#include "home_page.h"
#include "library_page.h"
#include "liked_songs_page.h"
#include "local_catalog.h"
#include "local_favorites.h"
#include "now_playing_panel.h"
#include "page_stack.h"
#include "playback_bar.h"
#include "playlist_create_dialog.h"
#include "presentation_policy.h"
#include "presentation_view.h"
#include "search_page.h"
#include "settings.h"
#include "settings_page.h"
#include "shortcuts.h"
#include "sidebar.h"
#include "spotify/native_auth.h"
#include "track_item.h"
#include "track_list.h"
#include "track_row.h"

#include "../player_service.h"
#include "../native_engine.h"
#include "../log_file.h"
#include "../log_verbose.h"
#include "../spotify/collection.h"
#include "../spotify/playlist.h"
#include "smooth_scroll.h"
#include "../spotify/protobuf_min.h"
#include "../spotify/session.h"
#include "../spotify/catalog_cache.h"

#include <math.h>
#include <string.h>
#include <glib/gstdio.h>

#ifdef G_OS_WIN32
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <gdk/win32/gdkwin32.h>
#ifdef SPOTIFYGTK_VERBOSE
#include <psapi.h>
#endif
#endif

#define LOADING_PROGRESS_CEILING 0.94
#define LOADING_PROGRESS_TAU_US 1600000.0
#define LOADING_PROGRESS_FINISH_US 240000.0
#define LOADING_PROGRESS_HOLD_US 100000.0
#define LOADING_PROGRESS_FADE_US 260000.0
#define MPRIS_BUS_NAME "org.mpris.MediaPlayer2.spotifygtk"
#define MPRIS_OBJECT_PATH "/org/mpris/MediaPlayer2"
#define PLAYLIST_LOAD_TIMEOUT_SECONDS 30

typedef struct _PlaylistPick PlaylistPick;
static void playlist_pick_free (gpointer data);
static void playlist_picker_invalidate (SpotifyGtkNativeWindow *self);
static void playlist_picker_seed (SpotifyGtkNativeWindow *self,
                                  SpotifyPlaylistEntry *entries, guint count);
static void playlist_picker_identity (SpotifyGtkNativeWindow *self, const gchar *uri,
                                      const gchar *name, const gchar *cover, gint access);


struct _SpotifyGtkNativeWindow {
  AdwApplicationWindow parent_instance;

  /* Layout widgets */
  GtkPaned *main_paned;       /* Sidebar | Content+Queue */
  GtkPaned *content_paned;    /* Main content | Queue panel */
  GtkBox *root_box;
  AdwBreakpoint *sidebar_breakpoint, *panel_breakpoint; /* window-owned */
  double breakpoint_scale;
  GtkProgressBar *loading_bar; /* shell overlay, outside layout measurement */
  GHashTable     *loading_sources; /* direct pointers; aggregate concurrent work */
  guint           loading_tick_id;
  gint64          loading_phase_started_us;
  gdouble         loading_phase_from;
  gdouble         loading_phase_target;
  gboolean        loading_active;
  gboolean        loading_finishing;
  gboolean        loading_fading;

  /* MPRIS is hosted by the window because this is where native playback
   * metadata, queue policy and transport state meet. */
  guint            mpris_owner_id;
  GDBusConnection *mpris_connection;
  guint            mpris_root_registration;
  guint            mpris_player_registration;

  /* Sidebar */
  SpotifyGtkSidebar *sidebar;

  /* Login gate: an opaque layer over the whole window that stays up until the
   * session actually reaches READY. */
  GtkWidget  *login_gate;
  SpotifyGtkNotice *connection_notice;
  SpotifyGtkNotice *playback_notice;
  SpotifyGtkNotice *feedback;
  gboolean offline_notice;
  gboolean output_notice;
  GtkWidget  *menu_btn;        /* app header controls, disabled while gated */
  GtkWidget  *login_button;
  GtkLabel   *login_status;
  gboolean    offline_local_mode;
  NativeAuth *auth;

  /* Header navigation, browser-style. `nav_history` holds NavEntry* in visit
   * order; `nav_pos` indexes the current one, so Back/Forward just step it. */
  GtkWidget *nav_back;
  GtkWidget *nav_fwd;
  GPtrArray *nav_history;
  gint       nav_pos;

  /* Pages */
  GtkStack *page_stack;
  GPtrArray *pending_cover_releases; /* page names; freed after first new frame */
  GdkFrameClock *cover_release_clock;
  gulong cover_release_handler;
  GtkWidget *window_title;       /* centered header label, borrowed */
  GtkWidget *presentation_base;  /* owned across live wrapper replacement */
  GtkWidget *header_handle;
  GHashTable *held_shortcuts;
  guint last_nonzero_volume;
  /* One immutable playback snapshot, shared by weakly registered card grids. */
  GPtrArray *card_grids; /* borrowed; weakly registered */
  GHashTable *card_playback_contexts;
  gboolean card_playing;

  /* Every track list wired through wire_track_list(), so a liked mark can be
   * fanned out to all of them: one track can be on screen in more than one
   * list at a time. Borrowed -- the lists belong to their pages. */
  GPtrArray *track_lists;

  /* Every liked track URI, read at sign-in. The lists keep their own copies
   * for the rows they show; this is the authority. */
  GHashTable *liked_uris;
  guint account_generation; /* invalidates collection reads across sign-out/in */
  SpotifyGtkLocalFavorites *local_favorites; /* separate device-only authority */
  SpotifyGtkDevicePlaylists *device_playlists;
  /* Followed artists. Their own collection set, unlike saved albums, which
   * share liked_uris because the catalogue keeps them in the same set. */
  GHashTable *followed_uris;
  GHashTable *followed_dates;
  gchar *playlist_action_uri;
  guint playlist_action_account;
  gboolean playlist_action_owned;
  gboolean playlist_move_pending;
  SpotifyGtkNotice *order_notice;

  /*
   * The set under construction while a read is in flight. The live set is only
   * replaced once the last page lands: clearing it up front left it empty for
   * the length of the read -- ten round trips on a large library -- during
   * which every heart read unliked and every menu offered "Add".
   */
  GHashTable *liked_building;
  gint64      last_local_write_us;

  /*
   * Likes made while the connection was down. The optimistic update already
   * happened, so dropping them would leave the UI asserting something the
   * server never heard -- which is what "it updated here but not on the web
   * player" was. Replayed when the session comes back.
   */
  SpotifyGtkCollectionSync *collection_sync;
  PlaylistPick *playlist_picker; /* account-scoped reusable metadata/model */
  SpotifyGtkAlbumGrid *playlists_grid;   /* cards for the rootlist */
  guint playlists_generation;            /* stale in-flight card lookups */
  GHashTable *playlist_card_requests;      /* URI -> borrowed outstanding lookup */
  GQueue playlist_card_pending;
  guint playlist_card_active;
  guint playlists_timeout_id;
  guint playlists_retry_count;
  guint play_intent_generation; /* latest transport action */
  guint transfer_generation;             /* stale in-flight transfer adoptions */
  guint context_generation;              /* stale search-radio resolutions */
  guint smart_generation;                /* stale Smart Shuffle resolutions */
  guint playlists_resolved;              /* cards that have asked for details */
  gboolean playlists_loading;            /* rootlist read in flight */
  guint collection_change_id;            /* coalesces change events */
  guint dev_nav_probe_id;                 /* optional one-shot development timer */
#ifdef SPOTIFYGTK_VERBOSE
  guint memory_sample_id;                 /* five-second process/page sampler */
#endif
  gboolean playlists_loaded;             /* the grid holds cards already */
  GtkWidget  *playlists_status;
  /* Recently-started tracks, so a handover can render one we no longer hold.
   * This is deliberately bounded; a player left open for days must not retain
   * metadata for every song it has ever played. */
  GHashTable *display_tracks;
  /*
   * Set when the user picks a track, cleared when the sink reaches it.
   *
   * Between those two the outgoing track is still the audible one, so the
   * player service goes on reporting its position and can still announce it as
   * now-playing. Both would overwrite what the click already put on screen.
   */
  gchar      *awaiting_uri;
  gboolean    suppress_outgoing_position; /* manual pick, not gapless read-ahead */
  guint64     collection_sub;   /* Mercury subscription for external changes */

  SpotifyGtkHomePage *home_page;
  SpotifyGtkSearchPage *search_page;
  SpotifyGtkLikedSongsPage *liked_page;
  SpotifyGtkLibraryPage *library_page;
  SpotifyGtkSettingsPage *settings_page;
  SpotifyGtkContextPage *context_page;   /* album / playlist target */
  SpotifyGtkArtistPage  *artist_page;    /* artists get their own layout */

  /* Now Playing panel (right side) */
  SpotifyGtkNowPlayingPanel *now_playing_panel;

  /* Playback bar (bottom) */
  SpotifyGtkPlaybackBar *playback_bar;

  /* Core services */
  SpotifyNativePlayerService *player;
  SpotifyNativeSession *session;
  GCancellable *connect_request;
  guint connect_request_generation;
  gboolean remote_mode;
  /* Connect borrows the player UI, never the paused local selection. */
  gchar *suspended_uri;
  gint64 suspended_position_ms;
  gboolean suspended_resume_pending;
  SpotifyNativeConnectPlayback *remote_state;
  guint remote_progress_id;
  GCancellable *remote_metadata;
  guint remote_metadata_generation;

  /* State */
  gchar *current_track_uri;
  gchar *local_player_uri; /* remote metadata must not masquerade as this engine's track */
  gint64 last_position_ms;   /* last reported position, for Connect */
  gchar *last_audible_uri;
  gboolean resume_pending; /* restored in the UI, waiting for the user to play */
  gint64 bookmark_written_us;
  /* Play state a transfer asked for, applied once that track is sounding. */
  gchar   *pending_pause_uri;
  gboolean pending_paused;
  gint64 current_track_duration_ms;   /* for the progress bar; engine reports position only */

  /* Playback ordering. `play_context` is the ordered list the current track
   * came from (a snapshot of whichever page was activated); `context_index`
   * points at the current track within it. `user_queue` holds tracks the
   * user explicitly queued, which play before the context advances. All hold
   * owned SpotifyNativeTrack copies. The engine still plays one track at a
   * time — this layer only decides which URI to hand it next. */
  GPtrArray *play_context;      /* SpotifyNativeTrack*, free func set; may be NULL */
  gint       context_index;     /* -1 when there is no context */
  GQueue    *user_queue;        /* SpotifyNativeTrack*, freed manually */
  GQueue queue_additions;        /* serialize card reads with later explicit adds */
  GCancellable *queue_read;

  /*
   * The order the context is played in, as positions into play_context.
   *
   * Shuffle is a permutation held here rather than a reordering of
   * play_context itself: the list on screen must not rearrange under the user,
   * and turning shuffle off has to restore the real order, which is only
   * possible if it was never lost. context_index stays the position of the
   * current track in play_context, so everything that reads it is unaffected.
   */
  GArray    *order;             /* guint, indices into play_context */
  gint       order_pos;         /* cursor into order; -1 when none */
  gchar     *play_context_uri;  /* playlist/album handed to Connect */
  GPtrArray *interrupted_context; /* Spotify sequence paused by local playback */
  GArray    *interrupted_order;
  gchar     *interrupted_context_uri;
  gint       interrupted_context_index;
  gint       interrupted_order_pos;
  gboolean   interrupted_server_order;
  gboolean   shuffle;
  gboolean   smart_shuffle;
  gboolean   server_order;      /* Connect supplied an already-enhanced order */

  /* Smart Shuffle only replaces the context. Explicit additions remain in the
   * client queue while recommendations arrive and while Smart is active. */
  gboolean   smart_saved_valid;
  GPtrArray *smart_saved_context;
  GArray    *smart_saved_order;
  gchar     *smart_saved_context_uri;
  gint       smart_saved_context_index;
  gint       smart_saved_order_pos;
  SpotifyGtkRepeatMode repeat;
};

G_DEFINE_FINAL_TYPE (SpotifyGtkNativeWindow, spotifygtk_native_window, ADW_TYPE_APPLICATION_WINDOW)

/* === Forward declarations === */
static void spotifygtk_native_window_show_login_gate (SpotifyGtkNativeWindow *self,
                                                      const gchar *status);
static void show_sign_in_banner (SpotifyGtkNativeWindow *self, const gchar *message);
static void navigate_to_page (SpotifyGtkNativeWindow *self, const gchar *page_name);
static void spotifygtk_native_window_reload_liked (SpotifyGtkNativeWindow *self);
static void navigate_raw (SpotifyGtkNativeWindow *self, const gchar *page_name);

#ifdef SPOTIFYGTK_VERBOSE
#ifdef __linux__
static guint64
proc_status_kib (const gchar *status, const gchar *field)
{
  const gchar *line = g_strstr_len (status, -1, field);
  if (!line)
    return 0;
  line += strlen (field);
  while (*line == ' ' || *line == '\t' || *line == ':')
    line++;
  return g_ascii_strtoull (line, NULL, 10);
}
#endif

static gboolean
sample_process_memory (gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  const gchar *page = self->page_stack
    ? gtk_stack_get_visible_child_name (self->page_stack) : NULL;
  gboolean gated = self->login_gate && gtk_widget_get_visible (self->login_gate);

#ifdef __linux__
  g_autofree gchar *status = NULL;
  if (g_file_get_contents ("/proc/self/status", &status, NULL, NULL)) {
    guint64 rss  = proc_status_kib (status, "VmRSS");
    guint64 anon = proc_status_kib (status, "RssAnon");
    guint64 file = proc_status_kib (status, "RssFile");
    guint64 swap = proc_status_kib (status, "VmSwap");
    SPOTIFYGTK_DEBUG ("memory: page=%s gate=%s rss=%.1f MB anon=%.1f MB "
                      "file=%.1f MB swap=%.1f MB",
                      page ? page : "<none>", gated ? "visible" : "hidden",
                      rss / 1024.0, anon / 1024.0, file / 1024.0, swap / 1024.0);
  } else {
    SPOTIFYGTK_DEBUG ("memory: page=%s gate=%s unavailable",
                      page ? page : "<none>", gated ? "visible" : "hidden");
  }
#elif defined(G_OS_WIN32)
  PROCESS_MEMORY_COUNTERS_EX counters = {0};
  counters.cb = sizeof counters;
  if (GetProcessMemoryInfo (GetCurrentProcess (),
                            (PROCESS_MEMORY_COUNTERS *) &counters,
                            sizeof counters)) {
    SPOTIFYGTK_DEBUG ("memory: page=%s gate=%s rss=%.1f MB private=%.1f MB",
                      page ? page : "<none>", gated ? "visible" : "hidden",
                      counters.WorkingSetSize / 1048576.0,
                      counters.PrivateUsage / 1048576.0);
  } else {
    SPOTIFYGTK_DEBUG ("memory: page=%s gate=%s unavailable (win32 error %lu)",
                      page ? page : "<none>", gated ? "visible" : "hidden",
                      (gulong) GetLastError ());
  }
#else
  SPOTIFYGTK_DEBUG ("memory: page=%s gate=%s unavailable on this platform",
                    page ? page : "<none>", gated ? "visible" : "hidden");
#endif
  return G_SOURCE_CONTINUE;
}
#endif
static gint order_pos_of (SpotifyGtkNativeWindow *self, gint ctx_index);
static void rebuild_order (SpotifyGtkNativeWindow *self, gint keep);
static void refresh_transport_and_queue (SpotifyGtkNativeWindow *self);
static void show_now_playing (SpotifyGtkNativeWindow *self, const SpotifyNativeTrack *track);
static gboolean dev_nav_probe (gpointer data);
static void navigate_to_context (SpotifyGtkNativeWindow *self, const gchar *uri,
                                 const gchar *title, const gchar *kind);
static void spotifygtk_native_window_collapse_queue (SpotifyGtkNativeWindow *self);
static void mpris_start (SpotifyGtkNativeWindow *self);
static void mpris_emit_root_changed (SpotifyGtkNativeWindow *self,
                                     const gchar *property);
static void mpris_emit_player_changed (SpotifyGtkNativeWindow *self,
                                       const gchar *property);
static void mpris_emit_seeked (SpotifyGtkNativeWindow *self);

static gboolean
advance_loading_bar (GtkWidget *widget, GdkFrameClock *clock,
                     gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  gint64 elapsed_us = MAX (g_get_monotonic_time () -
                           self->loading_phase_started_us, 0);

  if (self->loading_finishing) {
    /* Finish decisively once the answer lands. Cubic ease-out preserves the
     * bar's momentum without snapping the last visible section into place. */
    gdouble t = CLAMP ((gdouble) elapsed_us / LOADING_PROGRESS_FINISH_US,
                       0.0, 1.0);
    gdouble remaining = 1.0 - t;
    gdouble eased = 1.0 - remaining * remaining * remaining;
    gdouble fraction = self->loading_phase_from +
                       (1.0 - self->loading_phase_from) * eased;
    gtk_progress_bar_set_fraction (self->loading_bar, fraction);

    if (t >= 1.0) {
      self->loading_finishing = FALSE;
      self->loading_fading = TRUE;
      self->loading_phase_started_us = g_get_monotonic_time ();
      gtk_progress_bar_set_fraction (self->loading_bar, 1.0);
    }
  } else if (self->loading_fading) {
    /* Let the completed line register, then dissolve it instead of making it
     * blink out on the frame that reaches the right edge. */
    gdouble fade_elapsed = MAX ((gdouble) elapsed_us -
                                LOADING_PROGRESS_HOLD_US, 0.0);
    gdouble t = CLAMP (fade_elapsed / LOADING_PROGRESS_FADE_US, 0.0, 1.0);
    gdouble smooth = t * t * (3.0 - 2.0 * t);
    gtk_widget_set_opacity (GTK_WIDGET (self->loading_bar), 1.0 - smooth);

    if (fade_elapsed >= LOADING_PROGRESS_FADE_US) {
      self->loading_fading = FALSE;
      self->loading_tick_id = 0;
      gtk_widget_set_visible (GTK_WIDGET (self->loading_bar), FALSE);
      gtk_widget_set_opacity (GTK_WIDGET (self->loading_bar), 1.0);
      gtk_progress_bar_set_fraction (self->loading_bar, 0.0);
      return G_SOURCE_REMOVE;
    }
  } else if (self->loading_active) {
    /* One-way, asymptotic progress: it moves quickly at first, then loses
     * speed continuously as it approaches the ceiling. It can wait there for
     * an arbitrarily slow request without ever reversing or claiming success. */
    gdouble eased = 1.0 - exp (-((gdouble) elapsed_us /
                                 LOADING_PROGRESS_TAU_US));
    gdouble fraction = self->loading_phase_from +
                       (self->loading_phase_target - self->loading_phase_from) *
                       eased;
    gtk_progress_bar_set_fraction (self->loading_bar, fraction);

    /* Once the exponential advances by less than a visible pixel, leave the
     * bar parked without asking GTK/Vulkan for another full frame. Completion
     * restarts this callback for the finish and fade phases. */
    if (self->loading_phase_target - fraction < 0.001) {
      gtk_progress_bar_set_fraction (self->loading_bar,
                                     self->loading_phase_target);
      self->loading_tick_id = 0;
      return G_SOURCE_REMOVE;
    }
  } else {
    self->loading_tick_id = 0;
    return G_SOURCE_REMOVE;
  }

  (void) widget;
  (void) clock;
  return G_SOURCE_CONTINUE;
}

static void
set_loading (SpotifyGtkNativeWindow *self, gboolean loading)
{
  if (loading) {
    gdouble current = (gtk_widget_get_visible (GTK_WIDGET (self->loading_bar)) &&
                       !self->loading_fading)
                    ? gtk_progress_bar_get_fraction (self->loading_bar) : 0.0;

    self->loading_active = TRUE;
    self->loading_finishing = FALSE;
    self->loading_fading = FALSE;
    self->loading_phase_started_us = g_get_monotonic_time ();
    self->loading_phase_from = current;
    /* A request arriving during the tiny completion animation still moves
     * rightwards. Give it some headroom instead of jumping back to zero. */
    self->loading_phase_target = current < LOADING_PROGRESS_CEILING
                               ? LOADING_PROGRESS_CEILING
                               : current + (1.0 - current) * 0.75;
    gtk_progress_bar_set_fraction (self->loading_bar, current);
    gtk_widget_set_opacity (GTK_WIDGET (self->loading_bar), 1.0);
    gtk_widget_set_visible (GTK_WIDGET (self->loading_bar), TRUE);
    if (!self->loading_tick_id)
      self->loading_tick_id = gtk_widget_add_tick_callback (
        GTK_WIDGET (self->loading_bar), advance_loading_bar, self, NULL);
    return;
  }

  if (!self->loading_active || self->loading_finishing)
    return;

  self->loading_active = FALSE;
  self->loading_finishing = TRUE;
  self->loading_phase_started_us = g_get_monotonic_time ();
  self->loading_phase_from =
    gtk_progress_bar_get_fraction (self->loading_bar);
  if (!self->loading_tick_id)
    self->loading_tick_id = gtk_widget_add_tick_callback (
      GTK_WIDGET (self->loading_bar), advance_loading_bar, self, NULL);
}

static void
set_loading_source (SpotifyGtkNativeWindow *self, gpointer source,
                    gboolean loading)
{
  if (!source || !self->loading_sources)
    return;

  gboolean was_loading = g_hash_table_size (self->loading_sources) > 0;
  if (loading)
    g_hash_table_add (self->loading_sources, source);
  else
    g_hash_table_remove (self->loading_sources, source);

  gboolean is_loading = g_hash_table_size (self->loading_sources) > 0;
  if (was_loading != is_loading)
    set_loading (self, is_loading);
}

static void
on_page_loading_changed (GObject *page, gboolean loading, gpointer user_data)
{
  set_loading_source (SPOTIFYGTK_NATIVE_WINDOW (user_data), page, loading);
}

/* === Header navigation history === */

typedef struct {
  gchar *page;    /* stack child name */
  gchar *uri;     /* context pages only; NULL for plain pages */
  gchar *title;
  gchar *kind;
} NavEntry;

static void
nav_entry_free (gpointer data)
{
  NavEntry *e = data;
  g_free (e->page); g_free (e->uri); g_free (e->title); g_free (e->kind);
  g_free (e);
}

static void
nav_update_buttons (SpotifyGtkNativeWindow *self)
{
  if (self->nav_back)
    gtk_widget_set_sensitive (self->nav_back, self->nav_pos > 0);
  if (self->nav_fwd)
    gtk_widget_set_sensitive (self->nav_fwd,
                              self->nav_pos >= 0 &&
                              self->nav_pos < (gint) self->nav_history->len - 1);
}

/* Record a freshly-reached location, dropping any forward history (a new move
 * forks the timeline) and collapsing a repeat of the current spot. */
static void
nav_record (SpotifyGtkNativeWindow *self, const gchar *page,
            const gchar *uri, const gchar *title, const gchar *kind)
{
  while ((gint) self->nav_history->len > self->nav_pos + 1)
    g_ptr_array_remove_index (self->nav_history, self->nav_history->len - 1);

  if (self->nav_history->len > 0) {
    NavEntry *top = g_ptr_array_index (self->nav_history, self->nav_history->len - 1);
    if (g_strcmp0 (top->page, page) == 0 && g_strcmp0 (top->uri, uri) == 0)
      return;
  }

  NavEntry *e = g_new0 (NavEntry, 1);
  e->page = g_strdup (page); e->uri = g_strdup (uri);
  e->title = g_strdup (title); e->kind = g_strdup (kind);
  g_ptr_array_add (self->nav_history, e);
  self->nav_pos = (gint) self->nav_history->len - 1;
  nav_update_buttons (self);
}

static gchar *
dup_context_cover (SpotifyGtkNativeWindow *self, const gchar *uri)
{
  if (!uri) return NULL;
  if (g_str_has_prefix (uri, "local:playlist:")) {
    g_autoptr(GPtrArray) lists = spotifygtk_device_playlists_list (self->device_playlists);
    for (guint i = 0; i < lists->len; i++) {
      SpotifyGtkDevicePlaylistInfo *info = lists->pdata[i];
      if (g_strcmp0 (info->uri, uri) == 0 && info->cover_id) return g_strdup (info->cover_id);
    }
  }
  if (g_str_has_prefix (uri, "spotify:playlist:")) {
    gchar *name = NULL, *cover = NULL;
    spotifygtk_catalog_card_get (uri, &name, &cover); g_free (name);
    if (cover) return cover;
  }
  SpotifyGtkAlbumGrid *grids[] = {
    self->search_page ? spotifygtk_search_page_get_album_grid (self->search_page) : NULL,
    self->playlists_grid,
    self->library_page ? spotifygtk_library_page_get_album_grid (self->library_page) : NULL,
  };
  for (guint i = 0; i < G_N_ELEMENTS (grids); i++) {
    if (!grids[i]) continue;
    gchar *cover = spotifygtk_album_grid_dup_cover_id (grids[i], uri);
    if (cover) return cover;
  }
  GPtrArray *home_grids = self->home_page ? spotifygtk_home_page_get_grids (self->home_page) : NULL;
  for (guint i = 0; home_grids && i < home_grids->len; i++) {
    gchar *cover = spotifygtk_album_grid_dup_cover_id (g_ptr_array_index (home_grids, i), uri);
    if (cover) return cover;
  }
  GPtrArray *pins = spotifygtk_settings_get_pins (spotifygtk_settings_get_default ());
  for (guint i = 0; pins && i < pins->len; i++) {
    const SpotifyGtkPin *pin = g_ptr_array_index (pins, i);
    if (g_strcmp0 (pin->uri, uri) == 0)
      return g_strdup (pin->cover_id);
  }
  return NULL;
}

static GdkTexture *
ref_context_cover_preview (SpotifyGtkNativeWindow *self, const gchar *uri)
{
  if (!uri) return NULL;
  SpotifyGtkAlbumGrid *grids[] = {
    self->search_page ? spotifygtk_search_page_get_album_grid (self->search_page) : NULL,
    self->playlists_grid,
    self->library_page ? spotifygtk_library_page_get_album_grid (self->library_page) : NULL,
  };
  for (guint i = 0; i < G_N_ELEMENTS (grids); i++) {
    if (!grids[i]) continue;
    GdkTexture *preview = spotifygtk_album_grid_ref_visible_cover (grids[i], uri);
    if (preview) return preview;
  }
  GPtrArray *home_grids = self->home_page ? spotifygtk_home_page_get_grids (self->home_page) : NULL;
  for (guint i = 0; home_grids && i < home_grids->len; i++) {
    GdkTexture *preview = spotifygtk_album_grid_ref_visible_cover (g_ptr_array_index (home_grids, i), uri);
    if (preview) return preview;
  }
  return NULL;
}

/* Step Back (-1) or Forward (+1) without recording -- replaying history. */
static void
nav_go (SpotifyGtkNativeWindow *self, gint dir)
{
  gint target = self->nav_pos + dir;
  if (target < 0 || target >= (gint) self->nav_history->len)
    return;

  self->nav_pos = target;
  NavEntry *e = g_ptr_array_index (self->nav_history, target);
  if (e->uri) {
    /* Restoring a history entry has to pick the same page the entry was
     * recorded from, or Back would land an artist in the album view. */
    if (g_str_has_prefix (e->uri, "spotify:artist:"))
      spotifygtk_artist_page_show (self->artist_page, e->uri, e->title);
    else {
      g_autofree gchar *cover = dup_context_cover (self, e->uri);
      g_autoptr(GdkTexture) preview = ref_context_cover_preview (self, e->uri);
      spotifygtk_context_page_load (self->context_page, e->uri,
                                    e->title ? e->title : "Album",
                                    e->kind ? e->kind : "Album", cover, preview);
    }
  }
  navigate_raw (self, e->page);
  nav_update_buttons (self);
}

static void
on_nav_back_clicked (GtkButton *b, gpointer user_data)
{
  nav_go (user_data, -1);
  (void) b;
}

static void
on_nav_fwd_clicked (GtkButton *b, gpointer user_data)
{
  nav_go (user_data, +1);
  (void) b;
}

/* === Track selection, queue and play-context === */

static void
smart_saved_queue_clear (SpotifyGtkNativeWindow *self)
{
  self->smart_saved_valid = FALSE;
  g_clear_pointer (&self->smart_saved_context, g_ptr_array_unref);
  g_clear_pointer (&self->smart_saved_order, g_array_unref);
  g_clear_pointer (&self->smart_saved_context_uri, g_free);
}

static void
interrupted_context_clear (SpotifyGtkNativeWindow *self)
{
  g_clear_pointer (&self->interrupted_context, g_ptr_array_unref);
  g_clear_pointer (&self->interrupted_order, g_array_unref);
  g_clear_pointer (&self->interrupted_context_uri, g_free);
}

static void
save_spotify_context_for_local (SpotifyGtkNativeWindow *self)
{
  if (self->interrupted_context || !self->play_context ||
      !self->play_context_uri ||
      !g_str_has_prefix (self->play_context_uri, "spotify:"))
    return;
  /* Published playback sequences are read-only. rebuild_order replaces the
   * array before shuffling, so the saved sequence retains its exact order. */
  self->interrupted_context = g_ptr_array_ref (self->play_context);
  self->interrupted_order = self->order ? g_array_ref (self->order) : NULL;
  self->interrupted_context_uri = g_strdup (self->play_context_uri);
  self->interrupted_context_index = self->context_index;
  self->interrupted_order_pos = self->order_pos;
  self->interrupted_server_order = self->server_order;
}

static gboolean
resume_spotify_context_after_local (SpotifyGtkNativeWindow *self)
{
  if (!self->interrupted_context)
    return FALSE;
  g_clear_pointer (&self->play_context, g_ptr_array_unref);
  g_clear_pointer (&self->order, g_array_unref);
  g_clear_pointer (&self->play_context_uri, g_free);
  self->play_context = g_steal_pointer (&self->interrupted_context);
  self->order = g_steal_pointer (&self->interrupted_order);
  self->play_context_uri = g_steal_pointer (&self->interrupted_context_uri);
  self->context_index = self->interrupted_context_index;
  self->order_pos = self->interrupted_order_pos;
  self->server_order = self->interrupted_server_order;
  return TRUE;
}

/* Save the normal context, leaving explicit queue additions untouched.
 * The current track remains sounding while the server radio is fetched. */
static void
smart_queue_save_and_discard (SpotifyGtkNativeWindow *self)
{
  if (self->smart_saved_valid)
    return;

  guint saved_context_len = self->play_context ? self->play_context->len : 0;
  guint saved_queue_len = self->user_queue ? self->user_queue->length : 0;

  self->smart_saved_valid = TRUE;
  self->smart_saved_context = g_steal_pointer (&self->play_context);
  self->smart_saved_order = g_steal_pointer (&self->order);
  self->smart_saved_context_uri = g_strdup (self->play_context_uri);
  self->smart_saved_context_index = self->context_index;
  self->smart_saved_order_pos = self->order_pos;

  const SpotifyNativeTrack *current = NULL;
  if (self->smart_saved_context)
    for (guint i = 0; i < self->smart_saved_context->len; i++) {
      const SpotifyNativeTrack *candidate =
        g_ptr_array_index (self->smart_saved_context, i);
      if (g_strcmp0 (candidate->uri, self->current_track_uri) == 0) {
        current = candidate;
        break;
      }
    }

  self->play_context = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_track_free);
  if (current)
    g_ptr_array_add (self->play_context,
                     spotifygtk_native_track_copy (current));
  self->context_index = current ? 0 : -1;
  self->server_order = TRUE;
  rebuild_order (self, self->context_index);

  g_message ("Smart Shuffle: saved %u context tracks; retained %u explicit "
             "queue entries", saved_context_len, saved_queue_len);
}

/* Restore the context that Smart Shuffle displaced. The
 * play order itself is rebuilt for the newly selected mode: disabling shuffle
 * must return to the context's usual top-to-bottom order, not resurrect the
 * shuffled permutation that preceded Smart Shuffle. The sounding
 * recommendation may not belong to that context; in that case Next resumes
 * after the track that was current when Smart was enabled. */
static gboolean
smart_queue_restore (SpotifyGtkNativeWindow *self)
{
  if (!self->smart_saved_valid)
    return FALSE;

  self->smart_generation++;
  g_clear_pointer (&self->play_context, g_ptr_array_unref);
  g_clear_pointer (&self->order, g_array_unref);
  g_clear_pointer (&self->play_context_uri, g_free);

  self->play_context = g_steal_pointer (&self->smart_saved_context);
  g_clear_pointer (&self->smart_saved_order, g_array_unref);
  self->play_context_uri = g_steal_pointer (&self->smart_saved_context_uri);
  self->context_index = self->smart_saved_context_index;
  self->server_order = FALSE;
  self->smart_saved_valid = FALSE;

  if (self->play_context && self->current_track_uri)
    for (guint i = 0; i < self->play_context->len; i++) {
      const SpotifyNativeTrack *candidate = g_ptr_array_index (self->play_context, i);
      if (g_strcmp0 (candidate->uri, self->current_track_uri) == 0) {
        self->context_index = (gint) i;
        break;
      }
    }

  rebuild_order (self, self->context_index);

  g_message ("Smart Shuffle: restored %u context tracks and %u explicitly "
             "queued tracks",
             self->play_context ? self->play_context->len : 0,
             self->user_queue ? self->user_queue->length : 0);

  return TRUE;
}

static gchar *
track_station_uri (const gchar *track_uri)
{
  const gchar *prefix = "spotify:track:";
  if (!track_uri || !g_str_has_prefix (track_uri, prefix) ||
      !track_uri[strlen (prefix)])
    return NULL;
  return g_strdup_printf ("spotify:station:track:%s",
                          track_uri + strlen (prefix));
}

/* One station context is hard-capped by Spotify at 50 tracks (confirmed by a
 * live response, regardless of the requested max). Build a longer radio from
 * several evenly spaced recommendations in that first station. Branching one
 * level deep keeps the result close to the original seed; recursively walking
 * the tail would slowly drift into an unrelated genre. */
#define RADIO_QUEUE_TARGET 200
#define RADIO_BRANCH_COUNT 4

typedef struct {
  guint       target;
  gboolean    branches_queued;
  GPtrArray  *tracks;       /* SpotifyNativeTrack* */
  GHashTable *seen;         /* owned track URI strings */
  GQueue     *seeds;        /* owned track URI strings */
} ExpandedRadio;

static void
expanded_radio_free (ExpandedRadio *radio)
{
  g_clear_pointer (&radio->tracks, g_ptr_array_unref);
  g_clear_pointer (&radio->seen, g_hash_table_unref);
  if (radio->seeds)
    g_queue_free_full (radio->seeds, g_free);
  g_free (radio);
}

static void expanded_radio_request_next (GTask *task);

static void
expanded_radio_finish (GTask *task)
{
  ExpandedRadio *radio = g_task_get_task_data (task);
  GPtrArray *tracks = g_steal_pointer (&radio->tracks);
  if (tracks->len > 1)
    {
      g_autoptr (GPtrArray) tail = g_ptr_array_new ();
      for (guint i = 1; i < tracks->len; i++)
        g_ptr_array_add (tail, tracks->pdata[i]);
      g_autoptr (GPtrArray) allowed = spotifygtk_content_filter_tracks (
          spotifygtk_content_filter_get_default (), tail,
          SPOTIFYGTK_FILTER_QUEUE, FALSE, NULL);
      GPtrArray *ordered = g_ptr_array_new_with_free_func (
          (GDestroyNotify)spotifygtk_native_track_free);
      g_ptr_array_add (ordered, tracks->pdata[0]);
      g_autoptr (GHashTable) keep
          = g_hash_table_new (g_direct_hash, g_direct_equal);
      g_hash_table_add (keep, tracks->pdata[0]);
      for (guint i = 0; i < allowed->len; i++)
        {
          g_ptr_array_add (ordered, allowed->pdata[i]);
          g_hash_table_add (keep, allowed->pdata[i]);
        }
      for (guint i = 0; i < tracks->len; i++)
        if (!g_hash_table_contains (keep, tracks->pdata[i]))
          spotifygtk_native_track_free (tracks->pdata[i]);
      g_ptr_array_set_free_func (tracks, NULL);
      g_ptr_array_unref (tracks);
      tracks = ordered;
    }
  g_task_return_pointer (task, tracks, (GDestroyNotify) g_ptr_array_unref);
  g_object_unref (task);
}

static void
on_expanded_radio_page (GObject *source, GAsyncResult *result,
                        gpointer user_data)
{
  GTask *task = G_TASK (user_data);
  ExpandedRadio *radio = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) page = spotifygtk_native_session_load_tracks_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), result, &error);

  if (!page || page->len == 0) {
    if (radio->tracks->len == 0 && g_queue_is_empty (radio->seeds)) {
      g_task_return_error (task, error ? g_steal_pointer (&error) :
        g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                             "song radio returned no tracks"));
      g_object_unref (task);
      return;
    }
    g_warning ("song radio: one expansion branch failed: %s",
               error ? error->message : "empty station");
    expanded_radio_request_next (task);
    return;
  }

  /* Choose branches only from the seed station, before merging it. Four
   * evenly spaced points avoid over-weighting either the first or last few
   * recommendations. */
  if (!radio->branches_queued) {
    radio->branches_queued = TRUE;
    for (guint branch = 1; branch <= RADIO_BRANCH_COUNT; branch++) {
      guint index = branch * page->len / (RADIO_BRANCH_COUNT + 1);
      if (index >= page->len)
        continue;
      const SpotifyNativeTrack *track = g_ptr_array_index (page, index);
      if (track && track->uri)
        g_queue_push_tail (radio->seeds, g_strdup (track->uri));
    }
  }

  for (guint i = 0; i < page->len && radio->tracks->len < radio->target; i++) {
    const SpotifyNativeTrack *track = g_ptr_array_index (page, i);
    if (!track || !track->uri || g_hash_table_contains (radio->seen, track->uri))
      continue;
    g_hash_table_add (radio->seen, g_strdup (track->uri));
    g_ptr_array_add (radio->tracks, spotifygtk_native_track_copy (track));
  }

  if (radio->tracks->len >= radio->target || g_queue_is_empty (radio->seeds)) {
    g_message ("song radio: expanded queue to %u unique tracks",
               radio->tracks->len);
    expanded_radio_finish (task);
    return;
  }

  expanded_radio_request_next (task);
}

static void
expanded_radio_request_next (GTask *task)
{
  ExpandedRadio *radio = g_task_get_task_data (task);
  if (g_task_return_error_if_cancelled (task)) {
    g_object_unref (task);
    return;
  }

  g_autofree gchar *seed = g_queue_pop_head (radio->seeds);
  if (!seed) {
    expanded_radio_finish (task);
    return;
  }
  g_autofree gchar *station = track_station_uri (seed);
  if (!station) {
    expanded_radio_request_next (task);
    return;
  }

  spotifygtk_native_session_load_tracks (
    SPOTIFYGTK_NATIVE_SESSION (g_task_get_source_object (task)), station, 50,
    g_task_get_cancellable (task), on_expanded_radio_page, task);
}

static void
load_expanded_radio (SpotifyNativeSession *session, const gchar *seed_uri,
                     GCancellable *cancellable, GAsyncReadyCallback callback,
                     gpointer user_data)
{
  GTask *task = g_task_new (session, cancellable, callback, user_data);
  ExpandedRadio *radio = g_new0 (ExpandedRadio, 1);
  radio->target = RADIO_QUEUE_TARGET;
  radio->tracks = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_track_free);
  radio->seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  radio->seeds = g_queue_new ();
  g_queue_push_tail (radio->seeds, g_strdup (seed_uri));
  g_task_set_task_data (task, radio, (GDestroyNotify) expanded_radio_free);
  expanded_radio_request_next (task);
}

static GPtrArray *
load_expanded_radio_finish (SpotifyNativeSession *session, GAsyncResult *result,
                            GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, session), NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

typedef struct {
  GWeakRef window;
  guint generation;
  gchar *current_uri;
} SmartQueueLoad;

static void
smart_queue_load_free (SmartQueueLoad *load)
{
  g_weak_ref_clear (&load->window);
  g_free (load->current_uri);
  g_free (load);
}

static gboolean
add_unique_track_copy (GPtrArray *out, GHashTable *seen,
                       const SpotifyNativeTrack *track)
{
  if (!track || !track->uri || g_hash_table_contains (seen, track->uri))
    return FALSE;
  g_hash_table_add (seen, g_strdup (track->uri));
  g_ptr_array_add (out, spotifygtk_native_track_copy (track));
  return TRUE;
}

static void
on_smart_station_loaded (GObject *source, GAsyncResult *result,
                         gpointer user_data)
{
  SmartQueueLoad *load = user_data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) radio = load_expanded_radio_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), result, &error);
  spotifygtk_runtime_schedule_heap_trim ();
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&load->window);

  if (!self || load->generation != self->smart_generation ||
      !self->smart_shuffle) {
    smart_queue_load_free (load);
    return;
  }
  if (!radio || radio->len == 0) {
    g_warning ("Smart Shuffle: station fetch failed: %s",
               error ? error->message : "no recommendations");
    smart_queue_load_free (load);
    return;
  }

  GPtrArray *enhanced = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_track_free);
  g_autoptr(GHashTable) seen = g_hash_table_new_full (
    g_str_hash, g_str_equal, g_free, NULL);

  /* Keep the sounding track first. Prefer its normal-context metadata, then
   * the station's copy (the station always returns its seed as track zero). */
  if (self->smart_saved_context)
    for (guint i = 0; i < self->smart_saved_context->len; i++) {
      const SpotifyNativeTrack *track = g_ptr_array_index (self->smart_saved_context, i);
      if (g_strcmp0 (track->uri, load->current_uri) == 0) {
        add_unique_track_copy (enhanced, seen, track);
        break;
      }
    }
  if (enhanced->len == 0)
    for (guint i = 0; i < radio->len; i++) {
      const SpotifyNativeTrack *track = g_ptr_array_index (radio, i);
      if (g_strcmp0 (track->uri, load->current_uri) == 0) {
        add_unique_track_copy (enhanced, seen, track);
        break;
      }
    }

  guint radio_pos = 0;
  gint saved_pos = self->smart_saved_order_pos;
  if (saved_pos < 0 && self->smart_saved_order &&
      self->smart_saved_context_index >= 0)
    for (guint i = 0; i < self->smart_saved_order->len; i++)
      if ((gint) g_array_index (self->smart_saved_order, guint, i) ==
          self->smart_saved_context_index) {
        saved_pos = (gint) i;
        break;
      }
  guint originals_since_recommendation = 0;

  /* Smart Shuffle is a blend, not a local random permutation: preserve the
   * previous context order and inject one fetched recommendation after every
   * two context tracks. Explicitly queued tracks stay out until restoration. */
  if (self->smart_saved_context && self->smart_saved_order) {
    for (gint p = saved_pos + 1; p < (gint) self->smart_saved_order->len; p++) {
      guint index = g_array_index (self->smart_saved_order, guint, p);
      if (index >= self->smart_saved_context->len)
        continue;
      if (add_unique_track_copy (enhanced, seen,
            g_ptr_array_index (self->smart_saved_context, index)))
        originals_since_recommendation++;

      if (originals_since_recommendation == 2) {
        while (radio_pos < radio->len &&
               !add_unique_track_copy (enhanced, seen,
                 g_ptr_array_index (radio, radio_pos)))
          radio_pos++;
        if (radio_pos < radio->len)
          radio_pos++;
        originals_since_recommendation = 0;
      }
    }
  } else {
    for (; radio_pos < radio->len; radio_pos++)
      add_unique_track_copy (enhanced, seen,
                             g_ptr_array_index (radio, radio_pos));
  }

  /* Once the saved context is exhausted, keep the fetched radio tail. A
   * short album or playlist should not collapse Smart Shuffle back to a
   * 10-20 track queue merely because it ran out of originals to interleave. */
  for (; radio_pos < radio->len; radio_pos++)
    add_unique_track_copy (enhanced, seen,
                           g_ptr_array_index (radio, radio_pos));

  if (enhanced->len < 2) {
    g_ptr_array_unref (enhanced);
    g_warning ("Smart Shuffle: fetched station contained no usable next tracks");
    smart_queue_load_free (load);
    return;
  }

  g_clear_pointer (&self->play_context, g_ptr_array_unref);
  self->play_context = enhanced;
  self->context_index = 0;
  self->server_order = TRUE;
  rebuild_order (self, self->context_index);
  refresh_transport_and_queue (self);
  g_message ("Smart Shuffle: installed %u-track enhanced queue from song radio",
             enhanced->len);
  smart_queue_load_free (load);
}

static void
smart_queue_fetch (SpotifyGtkNativeWindow *self)
{
  if (!self->session || !self->current_track_uri)
    return;
  g_autofree gchar *station = track_station_uri (self->current_track_uri);
  if (!station)
    return;

  SmartQueueLoad *load = g_new0 (SmartQueueLoad, 1);
  g_weak_ref_init (&load->window, self);
  load->generation = ++self->smart_generation;
  load->current_uri = g_strdup (self->current_track_uri);
  load_expanded_radio (self->session, self->current_track_uri, NULL,
                       on_smart_station_loaded, load);
}

static SpotifyNativeTrack *
prepared_queue_track (SpotifyGtkNativeWindow *self)
{
  if (!self->awaiting_uri || !self->display_tracks || self->suppress_outgoing_position ||
      !g_strcmp0 (self->awaiting_uri, self->current_track_uri)) return NULL;
  return g_hash_table_lookup (self->display_tracks, self->awaiting_uri);
}

/* Rebuild the "up next" list the panel shows, and update Prev/Next
 * sensitivity, from the current queue and context. Called whenever either
 * changes. The panel list borrows the track pointers, so it must be rebuilt
 * (not retained) any time the underlying arrays are mutated. */
static void
refresh_transport_and_queue (SpotifyGtkNativeWindow *self)
{
  if (self->remote_mode) {
    spotifygtk_playback_bar_set_skip_sensitive (self->playback_bar, TRUE, TRUE);
    return;
  }
  gint opos = self->order_pos >= 0 ? self->order_pos
                                   : order_pos_of (self, self->context_index);
  gboolean can_prev = self->order && (opos > 0 ||
                      (self->repeat == SPOTIFYGTK_REPEAT_ALL && self->order->len > 0));
  SpotifyNativeTrack *prepared = prepared_queue_track (self);
  gboolean can_next = prepared || !g_queue_is_empty (self->user_queue) ||
                      (self->order && opos >= 0 &&
                       (opos + 1 < (gint) self->order->len ||
                        self->repeat != SPOTIFYGTK_REPEAT_OFF));
  spotifygtk_playback_bar_set_skip_sensitive (self->playback_bar, can_prev, can_next);
  mpris_emit_player_changed (self, "CanGoPrevious");
  mpris_emit_player_changed (self, "CanGoNext");

  /* The panel virtualizes rows. Keep the full order available for dragging. */
  GPtrArray *up_next = g_ptr_array_new ();   /* borrowed pointers, no free func */

  /* A natural handover advances the scheduling cursor while the outgoing
   * track is still audible. The newly scheduled track is therefore already
   * at `opos`, not after it, but it is still genuinely Up Next from the
   * listener's perspective. Keep it at the head until the sink announces the
   * handover; otherwise the panel appears to skip exactly one song. */
  if (prepared) g_ptr_array_add (up_next, prepared);

  for (GList *l = self->user_queue->head; l; l = l->next)
    g_ptr_array_add (up_next, l->data);
  if (self->play_context && self->order && opos >= 0) {
    /* Walks the play order, so Up Next shows what shuffle will actually
     * play rather than whatever happens to sit below in the listing. */
    for (guint i = (guint) opos + 1;
         i < self->order->len; i++)
      g_ptr_array_add (up_next,
        g_ptr_array_index (self->play_context,
                           g_array_index (self->order, guint, i)));
  }
  spotifygtk_now_playing_panel_set_native_queue (self->now_playing_panel, up_next);
  g_ptr_array_free (up_next, TRUE);
}

/* Show a track on both surfaces and hand its URI to the engine. This is the
 * one place that touches the engine and current_track_uri, so they can never
 * drift from what's on screen. It does not touch the queue or context —
 * callers own that decision. */
static void
prune_display_tracks (SpotifyGtkNativeWindow *self)
{
  enum { MAX_DISPLAY_TRACKS = 64 };
  if (!self->display_tracks)
    return;

  while (g_hash_table_size (self->display_tracks) > MAX_DISPLAY_TRACKS) {
    GHashTableIter iter;
    gpointer key;
    gboolean removed = FALSE;

    g_hash_table_iter_init (&iter, self->display_tracks);
    while (g_hash_table_iter_next (&iter, &key, NULL)) {
      const gchar *uri = key;

      /* Retain both sides of a Connect or gapless handover. */
      if (g_strcmp0 (uri, self->current_track_uri) == 0 ||
          g_strcmp0 (uri, self->last_audible_uri) == 0 ||
          g_strcmp0 (uri, self->suspended_uri) == 0 ||
          g_strcmp0 (uri, self->awaiting_uri) == 0)
        continue;

      g_hash_table_iter_remove (&iter);
      removed = TRUE;
      break;
    }

    if (!removed)
      break;
  }
}

static void
remember_display_track (SpotifyGtkNativeWindow *self,
                        const SpotifyNativeTrack *track)
{
  if (!self->display_tracks)
    self->display_tracks = g_hash_table_new_full (
      g_str_hash, g_str_equal, g_free,
      (GDestroyNotify) spotifygtk_native_track_free);

  /* Protect the new URI before pruning. A hash-table iteration can otherwise
   * evict this very entry when the 64-entry limit is reached, leaving the
   * audible handover without the metadata needed for its cover and title. */
  g_hash_table_replace (self->display_tracks, g_strdup (track->uri),
                        spotifygtk_native_track_copy (track));
}

static gboolean
local_playback_uri (const gchar *uri)
{
  return uri && g_str_has_prefix (uri, "local:track:");
}

#define PLAYBACK_BOOKMARK_GROUP "Playback"
#define PLAYBACK_BOOKMARK_LIMIT (16 * 1024)

static gchar *
playback_bookmark_account (SpotifyGtkNativeWindow *self)
{
  if (!native_auth_has_credentials (self->auth)) return NULL;
  g_autofree gchar *name = spotifygtk_native_session_dup_username (self->session);
  return name && *name ? g_compute_checksum_for_string (G_CHECKSUM_SHA256, name, -1) : NULL;
}

static gchar *
playback_bookmark_path (void)
{
  return g_build_filename (g_get_user_state_dir (), "spotifygtk", "playback.ini", NULL);
}

static GKeyFile *
read_playback_bookmark (void)
{
  g_autofree gchar *path = playback_bookmark_path ();
  g_autoptr(GFile) file = g_file_new_for_path (path);
  g_autoptr(GFileInputStream) stream = g_file_read (file, NULL, NULL);
  if (!stream) return NULL;
  gchar contents[PLAYBACK_BOOKMARK_LIMIT + 1];
  gsize size;
  if (!g_input_stream_read_all (G_INPUT_STREAM (stream), contents, sizeof contents, &size, NULL, NULL) ||
      size > PLAYBACK_BOOKMARK_LIMIT) return NULL;
  g_autoptr(GKeyFile) key = g_key_file_new ();
  return g_key_file_load_from_data (key, contents, size, G_KEY_FILE_NONE, NULL)
    ? g_steal_pointer (&key) : NULL;
}

static void
save_playback_bookmark (SpotifyGtkNativeWindow *self)
{
  if (self->remote_mode || !self->display_tracks) return;
  gint64 position = 0;
  const gchar *uri = spotifygtk_player_service_get_audible_position (self->player, &position);
  /* A drained track is still the last song, but Play should replay it. While
   * a new selection buffers, keep the preceding checkpoint instead. */
  if (!uri && spotifygtk_player_service_get_state (self->player) == SPOTIFYGTK_PLAYER_IDLE)
    uri = self->last_audible_uri;
  if (!uri) return;
  const SpotifyNativeTrack *track = g_hash_table_lookup (self->display_tracks, uri);
  if (!track) return;
  gboolean local = local_playback_uri (uri);
  g_autofree gchar *account = local ? NULL : playback_bookmark_account (self);
  if (!local && (!account || !g_str_has_prefix (uri, "spotify:track:"))) return;
  self->bookmark_written_us = g_get_monotonic_time ();

  g_autoptr(GKeyFile) key = g_key_file_new ();
  const gchar *group = PLAYBACK_BOOKMARK_GROUP;
  g_key_file_set_string (key, group, "uri", track->uri);
  if (account) g_key_file_set_string (key, group, "account", account);
  if (track->name) g_key_file_set_string (key, group, "title", track->name);
  if (track->artists) g_key_file_set_string (key, group, "artists", track->artists);
  if (track->album) g_key_file_set_string (key, group, "album", track->album);
  if (track->cover_id) g_key_file_set_string (key, group, "cover", track->cover_id);
  if (track->album_uri) g_key_file_set_string (key, group, "album-uri", track->album_uri);
  if (track->artist_uri) g_key_file_set_string (key, group, "artist-uri", track->artist_uri);
  g_key_file_set_int64 (key, group, "duration-ms", track->duration_ms);
  g_key_file_set_int64 (key, group, "position-ms",
    position > 0 && (track->duration_ms <= 0 || position < track->duration_ms) ? position : 0);
  gsize size;
  g_autofree gchar *contents = g_key_file_to_data (key, &size, NULL);
  g_autofree gchar *path = playback_bookmark_path ();
  g_autofree gchar *dir = g_path_get_dirname (path);
  if (size <= PLAYBACK_BOOKMARK_LIMIT && g_mkdir_with_parents (dir, 0700) == 0)
    g_file_set_contents_full (path, contents, size, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
}

static void
restore_playback_bookmark (SpotifyGtkNativeWindow *self, const gchar *account)
{
  if (self->current_track_uri || self->remote_mode) return;
  g_autoptr(GKeyFile) key = read_playback_bookmark ();
  if (!key) return;
  const gchar *group = PLAYBACK_BOOKMARK_GROUP;
  g_autofree gchar *uri = g_key_file_get_string (key, group, "uri", NULL);
  g_autofree gchar *owner = g_key_file_get_string (key, group, "account", NULL);
  if (!uri || strlen (uri) > 128) return;
  if (g_str_equal (uri, "local:track:")) return;
  if (!local_playback_uri (uri)) {
    g_autofree gchar *share = spotifygtk_track_share_url (uri);
    if (!share || !account || g_strcmp0 (account, owner) != 0) return;
  } else if (!spotifygtk_settings_get_local_files_enabled (spotifygtk_settings_get_default ())) {
    return;
  }
  g_autofree gchar *title = g_key_file_get_string (key, group, "title", NULL);
  g_autofree gchar *artists = g_key_file_get_string (key, group, "artists", NULL);
  g_autofree gchar *album = g_key_file_get_string (key, group, "album", NULL);
  g_autofree gchar *cover = g_key_file_get_string (key, group, "cover", NULL);
  g_autofree gchar *album_uri = g_key_file_get_string (key, group, "album-uri", NULL);
  g_autofree gchar *artist_uri = g_key_file_get_string (key, group, "artist-uri", NULL);
  SpotifyNativeTrack track = {
    .uri = uri, .name = title, .artists = artists, .album = album, .cover_id = cover,
    .album_uri = album_uri, .artist_uri = artist_uri,
    .duration_ms = CLAMP (g_key_file_get_int64 (key, group, "duration-ms", NULL), 0, G_MAXINT32),
  };
  gint64 position = CLAMP (g_key_file_get_int64 (key, group, "position-ms", NULL), 0, G_MAXINT32);
  if (track.duration_ms > 0 && position >= track.duration_ms) position = 0;
  self->resume_pending = TRUE;
  self->current_track_uri = g_strdup (uri);
  self->current_track_duration_ms = track.duration_ms;
  self->last_position_ms = position;
  remember_display_track (self, &track);
  show_now_playing (self, &track);
  spotifygtk_native_window_set_progress (self, position, track.duration_ms);
  mpris_emit_player_changed (self, "PlaybackStatus");
  mpris_emit_player_changed (self, "CanPlay");
}

static gboolean control_remote (SpotifyGtkNativeWindow *self, const gchar *endpoint,
                                gint64 value, const gchar *track_uri);

static void
display_track_start (SpotifyGtkNativeWindow *self, const SpotifyNativeTrack *track)
{
  g_free (self->current_track_uri);
  self->current_track_uri = g_strdup (track->uri);
  self->current_track_duration_ms = track->duration_ms;
  self->last_position_ms = 0;
  show_now_playing (self, track);
  spotifygtk_native_window_set_progress (self, 0, track->duration_ms);
}

static void
play_native_track (SpotifyGtkNativeWindow *self, const SpotifyNativeTrack *track,
                   gboolean handover)
{
  if (!track || !track->uri) {
    g_warning ("Track has no URI; nothing to play");
    return;
  }
  if (g_str_has_prefix (track->uri, "spotify:") &&
      control_remote (self, "play", -1, track->uri)) return;
  g_free (self->local_player_uri);
  self->local_player_uri = g_strdup (track->uri);
  if (g_str_has_prefix (track->uri, "spotify:") &&
      (!native_auth_has_credentials (self->auth) ||
       spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY)) {
    show_sign_in_banner (self, "Sign in to play Spotify tracks.");
    return;
  }
  self->resume_pending = FALSE;

  /*
   * Remember the track so the handover can render it later, then decide
   * whether "later" is now.
   *
   * Starting from silence there is nothing to wait for, so the bar updates on
   * the click as it always did. Starting while something is still sounding is
   * a gapless handover: the previous track has seconds of audio left, and
   * showing the new title over it would be a lie for those seconds. In that
   * case the render waits for now-playing-changed, which the player service
   * emits when the sink actually reaches it.
   */
  remember_display_track (self, track);
  self->suppress_outgoing_position = !handover;

  /*
   * Render now unless this is a handover.
   *
   * Deferring exists for one case: a track ending into the next while several
   * seconds of its audio are still queued, where showing the new title early
   * would be a lie. Picking a track by hand is the opposite -- the one playing
   * is cancelled at once, so waiting for the sink to reach the new one left
   * the old song's cover, title and duration on screen through the gap, which
   * read as the previous track trying to play again.
   */
  if (!handover ||
      spotifygtk_audio_sink_current_seq (spotifygtk_audio_sink_get ()) == 0) {
    /*
     * Silence: adopt the track now, exactly as before.
     *
     * current_track_uri and the progress reset move with the render rather
     * than running ahead of it. They are not bookkeeping -- the URI is what
     * every list highlights as the playing row, and the reset zeroes the
     * progress bar. Doing either at the click would, during a handover, blank
     * the progress of a track still being heard and move the equaliser to a
     * row that is not sounding yet.
     */
    display_track_start (self, track);

    /* Hold everything the outgoing track still has to say until the sink has
     * actually moved on. Only for a deliberate pick: a handover has no such
     * disagreement, the audible track is the one to believe. */
    if (handover) {
      g_clear_pointer (&self->awaiting_uri, g_free);
    } else {
      g_free (self->awaiting_uri);
      self->awaiting_uri = g_strdup (track->uri);
    }
  } else {
    /* A natural gapless transition also needs a protected destination until
     * the sink announces it. Keep the outgoing song on screen until then. */
    g_free (self->awaiting_uri);
    self->awaiting_uri = g_strdup (track->uri);
  }
  prune_display_tracks (self);

  GError *error = NULL;
  gboolean started = handover
      ? spotifygtk_player_service_prepare_next_uri (self->player, track->uri, &error)
      : spotifygtk_player_service_start_uri (self->player, track->uri, &error);
  if (!started) {
    g_warning ("Playback failed: %s", error->message);
    g_error_free (error);
  }

  refresh_transport_and_queue (self);
}

/* Where `ctx_index` sits in the current play order, or -1. */
static gint
order_pos_of (SpotifyGtkNativeWindow *self, gint ctx_index)
{
  if (!self->order || ctx_index < 0)
    return -1;
  for (guint i = 0; i < self->order->len; i++)
    if ((gint) g_array_index (self->order, guint, i) == ctx_index)
      return (gint) i;
  return -1;
}

/*
 * Rebuild the play order for the current context.
 *
 * `keep` is the context position to treat as current. In a shuffled order it
 * is moved to the front so changing modes does not change what is playing. In
 * an unshuffled order it stays at its natural index, making Up Next continue
 * top-to-bottom from that point.
 */
static void
rebuild_order (SpotifyGtkNativeWindow *self, gint keep)
{
  g_clear_pointer (&self->order, g_array_unref);
  self->order_pos = -1;

  if (!self->play_context || self->play_context->len == 0)
    return;

  guint n = self->play_context->len;
  self->order = g_array_sized_new (FALSE, FALSE, sizeof (guint), n);
  for (guint i = 0; i < n; i++)
    g_array_append_val (self->order, i);

  if (self->shuffle && !self->server_order) {
    /* Fisher-Yates, so every permutation is equally likely. Picking a random
     * track each time instead would repeat and strand tracks, which is what
     * people mean when they say a shuffle "isn't random". */
    for (guint i = n; i > 1; i--) {
      guint j = (guint) g_random_int_range (0, (gint32) i);
      guint tmp = g_array_index (self->order, guint, i - 1);
      g_array_index (self->order, guint, i - 1) = g_array_index (self->order, guint, j);
      g_array_index (self->order, guint, j) = tmp;
    }
  }

  if (keep >= 0) {
    gint at = order_pos_of (self, keep);
    if (self->shuffle && !self->server_order && at > 0) {
      guint tmp = g_array_index (self->order, guint, 0);
      g_array_index (self->order, guint, 0) = g_array_index (self->order, guint, at);
      g_array_index (self->order, guint, at) = tmp;
      at = 0;
    }
    self->order_pos = at;
  }
}

/* Play the context entry at `index`, making it the current track. */
static void
play_context_at (SpotifyGtkNativeWindow *self, gint index, gboolean handover)
{
  if (!self->play_context || index < 0 || index >= (gint) self->play_context->len)
    return;
  self->context_index = index;
  self->order_pos = order_pos_of (self, index);
  play_native_track (self, g_ptr_array_index (self->play_context, index), handover);
}

/* Resolve and play the next track: a user-queued track first, otherwise the
 * next context entry. Returns TRUE if something started. A queued track plays
 * without disturbing the context cursor, so the context resumes after it. */
/*
 * `handover` distinguishes a track ending into the next from a button press.
 * Only the first should hold the old title on screen while its remaining audio
 * plays out; a press stops the current track immediately, so the display must
 * follow immediately too.
 */
/*
 * Has this track already proved unplayable?
 *
 * Learned rather than read from the catalogue on purpose: the batch metadata
 * behind these lists leaves the file field out for entities that play fine
 * -- 605 of 4800 in one library load, two of which were then confirmed
 * playable one at a time -- so trusting it would grey out working tracks.
 */
static gboolean
context_index_is_unavailable (SpotifyGtkNativeWindow *self, guint idx)
{
  if (!self->play_context || idx >= self->play_context->len)
    return FALSE;
  const SpotifyNativeTrack *t = g_ptr_array_index (self->play_context, idx);
  if (!t || !t->uri)
    return FALSE;
  if (g_str_has_prefix (t->uri, "local:track:")) {
    g_autofree gchar *path = spotifygtk_local_catalog_dup_track_path (t->uri);
    return !path || !g_file_test (path, G_FILE_TEST_IS_REGULAR);
  }
  return g_hash_table_contains (
    spotifygtk_settings_get_unavailable (spotifygtk_settings_get_default ()), t->uri);
}

static gboolean
advance_next (SpotifyGtkNativeWindow *self, gboolean handover)
{
  if (!g_queue_is_empty (self->user_queue)) {
    const SpotifyNativeTrack *queued = g_queue_peek_head (self->user_queue);
    if (queued && queued->uri && g_str_has_prefix (queued->uri, "spotify:") &&
        (!native_auth_has_credentials (self->auth) ||
         spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY)) {
      show_sign_in_banner (self, "Sign in to play the next Spotify track.");
      return FALSE; /* keep the explicit queue addition intact */
    }
    SpotifyNativeTrack *track = g_queue_pop_head (self->user_queue);
    play_native_track (self, track, handover);
    spotifygtk_native_track_free (track);
    return TRUE;
  }

  if ((!self->play_context || self->play_context->len == 0) &&
      resume_spotify_context_after_local (self))
    return advance_next (self, handover);
  if (!self->play_context || self->play_context->len == 0)
    return FALSE;

  /* Repeat-one replays the same entry, and only when the track ended on its
   * own -- pressing Next while it is on should still move on, or the button
   * would appear broken. */
  if (self->repeat == SPOTIFYGTK_REPEAT_ONE && handover && self->context_index >= 0) {
    play_context_at (self, self->context_index, handover);
    return TRUE;
  }

  if (!self->order)
    rebuild_order (self, self->context_index);
  if (!self->order || self->order->len == 0)
    return FALSE;

  gint pos = self->order_pos >= 0 ? self->order_pos
                                  : order_pos_of (self, self->context_index);

  /*
   * Step over tracks already known to have no file. Skipping them here rather
   * than starting them and failing means the queue moves at once instead of
   * stalling on each one, which is what a run of dead tracks on one disc of a
   * release used to feel like.
   */
  for (gint next = pos + 1; next < (gint) self->order->len; next++) {
    guint idx = g_array_index (self->order, guint, next);
    if (context_index_is_unavailable (self, idx))
      continue;
    const SpotifyNativeTrack *candidate = g_ptr_array_index (self->play_context, idx);
    if (candidate && candidate->uri &&
        g_str_has_prefix (candidate->uri, "spotify:") &&
        (!native_auth_has_credentials (self->auth) ||
         spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY)) {
      show_sign_in_banner (self, "Sign in to play the next Spotify track.");
      return FALSE;
    }
    play_context_at (self, (gint) idx, handover);
    return TRUE;
  }

  if (resume_spotify_context_after_local (self))
    return advance_next (self, handover);

  /* End of the order. Repeat-all starts again -- reshuffled, so a repeated
   * context is not the same sequence twice. */
  if (self->repeat == SPOTIFYGTK_REPEAT_ALL) {
    rebuild_order (self, -1);
    for (guint i = 0; self->order && i < self->order->len; i++) {
      guint idx = g_array_index (self->order, guint, i);
      if (context_index_is_unavailable (self, idx)) continue;
      const SpotifyNativeTrack *candidate = g_ptr_array_index (self->play_context, idx);
      if (candidate && candidate->uri &&
          g_str_has_prefix (candidate->uri, "spotify:") &&
          (!native_auth_has_credentials (self->auth) ||
           spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY)) {
        show_sign_in_banner (self, "Sign in to play the next Spotify track.");
        return FALSE;
      }
      play_context_at (self, (gint) idx, handover);
      return TRUE;
    }
  }

  return FALSE;
}

/* Next Up has three parts: a possible prepared successor, explicit
 * additions, then the remaining play order. Only the order is mutable,
 * never the album, playlist, or its underlying track array. */
static void
on_queue_move (SpotifyGtkNowPlayingPanel *panel, guint from, guint to,
               SpotifyGtkNativeWindow *self)
{
  if (self->remote_mode || from == to) return;
  SpotifyNativeTrack *prepared = prepared_queue_track (self);
  guint manual = self->user_queue->length + (prepared != NULL);
  gint pos = self->order_pos >= 0 ? self->order_pos : order_pos_of (self, self->context_index);
  guint first = (guint) (pos + 1);
  guint remaining = self->order && self->play_context && pos >= 0 && first < self->order->len
    ? self->order->len - first : 0;
  if (from >= manual + remaining || to >= manual + remaining) return;

  if (MIN (from, to) >= manual) {
    guint source = first + from - manual;
    guint target = first + to - manual;
    guint index = g_array_index (self->order, guint, source);
    g_array_remove_index (self->order, source);
    g_array_insert_val (self->order, target, index);
    refresh_transport_and_queue (self);
    return;
  }

  gboolean replace_next = prepared && MIN (from, to) == 0;
  if (replace_next) {
    /* The handover may have completed between the last progress event and
     * the drop. Never cancel a slot that has already become audible. */
    gint64 position;
    const gchar *audible = spotifygtk_player_service_get_audible_position (self->player, &position);
    if (!audible || g_strcmp0 (audible, self->current_track_uri)) return;
    g_queue_push_head (self->user_queue, spotifygtk_native_track_copy (prepared));
    g_clear_pointer (&self->awaiting_uri, g_free);
  }
  /* Pulling a song forward only promotes that song. Pushing an explicit
   * entry back promotes the intervening prefix so it stays ahead of it. */
  if (MAX (from, to) >= manual) {
    gboolean forward = from >= manual;
    guint offset = forward ? first + from - manual : first;
    guint count = forward ? 1 : to - manual + 1;
    for (guint i = 0; i < count; i++) {
      guint index = g_array_index (self->order, guint, offset + i);
      g_queue_push_tail (self->user_queue,
                         spotifygtk_native_track_copy (self->play_context->pdata[index]));
    }
    g_array_remove_range (self->order, offset, count);
    if (forward) from = manual;
  }
  if (prepared && !replace_next) {
    from--;
    to--;
  }
  GList *link = g_queue_pop_nth_link (self->user_queue, from);
  g_queue_push_nth_link (self->user_queue, to, link);
  if (!replace_next || !advance_next (self, TRUE))
    refresh_transport_and_queue (self);
  (void) panel;
}

static gboolean
advance_prev (SpotifyGtkNativeWindow *self)
{
  if (!self->play_context || !self->order)
    return FALSE;

  gint pos = self->order_pos >= 0 ? self->order_pos
                                  : order_pos_of (self, self->context_index);
  if (pos > 0) {
    /* Previous is a button press, not a handover: the current track stops at
     * once, so its title should go with it. */
    play_context_at (self, (gint) g_array_index (self->order, guint, pos - 1), FALSE);
    return TRUE;
  }
  if (self->repeat == SPOTIFYGTK_REPEAT_ALL && self->order->len > 0) {
    play_context_at (self, (gint) g_array_index (self->order, guint,
                                                 self->order->len - 1), FALSE);
    return TRUE;
  }
  return FALSE;
}

typedef struct {
  GWeakRef window;
  guint generation;
  gchar *current_uri;
  gchar *station_uri;
} SearchRadioLoad;

static void
search_radio_load_free (SearchRadioLoad *load)
{
  g_weak_ref_clear (&load->window);
  g_free (load->current_uri);
  g_free (load->station_uri);
  g_free (load);
}

static void
on_search_radio_loaded (GObject *source, GAsyncResult *result,
                        gpointer user_data)
{
  SearchRadioLoad *load = user_data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) tracks = load_expanded_radio_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), result, &error);
  spotifygtk_runtime_schedule_heap_trim ();
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&load->window);

  if (!self || load->generation != self->context_generation ||
      g_strcmp0 (self->current_track_uri, load->current_uri) != 0) {
    search_radio_load_free (load);
    return;
  }
  if (!tracks || tracks->len == 0) {
    g_warning ("song radio: could not resolve %s: %s", load->station_uri,
               error ? error->message : "empty station");
    search_radio_load_free (load);
    return;
  }

  g_clear_pointer (&self->play_context, g_ptr_array_unref);
  self->play_context = g_steal_pointer (&tracks);
  self->context_index = -1;
  for (guint i = 0; i < self->play_context->len; i++) {
    const SpotifyNativeTrack *candidate = g_ptr_array_index (self->play_context, i);
    if (g_strcmp0 (candidate->uri, load->current_uri) == 0) {
      self->context_index = (gint) i;
      break;
    }
  }
  self->server_order = FALSE;
  rebuild_order (self, self->context_index);
  refresh_transport_and_queue (self);
  g_message ("song radio: installed %u-track queue for %s",
             self->play_context->len, load->current_uri);
  search_radio_load_free (load);
}

static void
play_search_track_radio (SpotifyGtkNativeWindow *self,
                         const SpotifyNativeTrack *track)
{
  g_autofree gchar *station_uri = track_station_uri (track->uri);
  if (!station_uri) {
    play_native_track (self, track, FALSE);
    return;
  }

  self->context_generation++;
  self->smart_generation++;
  smart_saved_queue_clear (self);
  self->smart_shuffle = FALSE;
  self->server_order = FALSE;

  g_clear_pointer (&self->play_context, g_ptr_array_unref);
  self->play_context = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_track_free);
  g_ptr_array_add (self->play_context, spotifygtk_native_track_copy (track));
  g_clear_pointer (&self->play_context_uri, g_free);
  self->play_context_uri = g_strdup (station_uri);
  self->context_index = 0;
  rebuild_order (self, self->context_index);
  spotifygtk_playback_bar_set_modes (
    self->playback_bar,
    self->shuffle ? SPOTIFYGTK_SHUFFLE_NORMAL : SPOTIFYGTK_SHUFFLE_OFF,
    self->repeat);
  play_context_at (self, 0, FALSE);

  SearchRadioLoad *load = g_new0 (SearchRadioLoad, 1);
  g_weak_ref_init (&load->window, self);
  load->generation = self->context_generation;
  load->current_uri = g_strdup (track->uri);
  load->station_uri = g_strdup (station_uri);
  load_expanded_radio (self->session, track->uri, NULL,
                       on_search_radio_loaded, load);
}

/* A row was activated on `list`: adopt that list's ordering as the new play
 * context and play the chosen track from within it, so Next/Previous walk the
 * same list the user is looking at. */
static void
on_list_track_activated (SpotifyGtkTrackList *list, gpointer track_ptr, gpointer user_data)
{
  SpotifyGtkNativeWindow   *self  = user_data;
  const SpotifyNativeTrack *track = track_ptr;
  if (!track || !track->uri)
    return;
  if (g_str_has_prefix (track->uri, "spotify:") &&
      (!native_auth_has_credentials (self->auth) ||
       spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY)) {
    show_sign_in_banner (self, "Sign in to play Spotify tracks.");
    return; /* preserve local playback, context and explicit queue */
  }

  const gchar *visible_page = gtk_stack_get_visible_child_name (self->page_stack);
  if (g_strcmp0 (visible_page, "search") == 0) {
    if (g_str_has_prefix (track->uri, "spotify:"))
      interrupted_context_clear (self);
    play_search_track_radio (self, track);
    return;
  }

  if (g_str_has_prefix (track->uri, "local:"))
    save_spotify_context_for_local (self);
  else
    interrupted_context_clear (self);

  self->context_generation++;
  self->smart_generation++;
  smart_saved_queue_clear (self);

  g_clear_pointer (&self->play_context, g_ptr_array_unref);
  gint selected_index;
  self->play_context = spotifygtk_track_list_snapshot_for_track (
      list, track, &selected_index);
  g_clear_pointer (&self->play_context_uri, g_free);
  const gchar *playlist_uri = spotifygtk_track_list_get_playlist_uri (list);
  if (playlist_uri) {
    self->play_context_uri = g_strdup (playlist_uri);
  } else if (self->nav_history && self->nav_pos >= 0 &&
             self->nav_pos < (gint) self->nav_history->len) {
    const NavEntry *entry = g_ptr_array_index (self->nav_history, self->nav_pos);
    self->play_context_uri = g_strdup (entry->uri);
  }
  if (!self->play_context_uri && g_strcmp0 (visible_page, "liked") == 0)
    self->play_context_uri = spotifygtk_native_session_dup_collection_uri (self->session);
  self->smart_shuffle = FALSE;
  self->server_order = FALSE;
  rebuild_order (self, -1);
  self->context_index = selected_index;

  if (self->context_index >= 0)
    play_context_at (self, self->context_index, FALSE);
  else
    play_native_track (self, track, FALSE);  /* not in the snapshot; play it alone */

  spotifygtk_playback_bar_set_modes (
    self->playback_bar,
    self->shuffle ? SPOTIFYGTK_SHUFFLE_NORMAL : SPOTIFYGTK_SHUFFLE_OFF,
    self->repeat);
}

static void
on_context_play_requested (SpotifyGtkContextPage *page, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  SpotifyGtkTrackList *list = spotifygtk_context_page_get_list (page);
  const SpotifyNativeTrack *track = spotifygtk_track_list_first_track (list);
  if (track)
    on_list_track_activated (list, (gpointer) track, self);
}




/*
 * Collection changes made anywhere else.
 *
 * Liking on a phone, the web player, or the official client leaves this one
 * showing whatever it read at sign-in -- the page keeps its list and every
 * heart keeps its state, and only a restart corrects them. Spotify publishes a
 * change event to the collection URI, so subscribing is the difference between
 * a client that reflects the account and one that reflects a snapshot of it.
 *
 * The event says something changed, not what, so the response is to re-read
 * the set and mark the page stale rather than to trust its payload.
 */
/*
 * Coalesce collection change events.
 *
 * Spotify publishes several per change -- the collection URI, its /json twin,
 * and a per-artist list -- and our own writes produce them too. Reacting to
 * each one meant re-reading the whole collection ten pages at a time, per
 * event. On a 4806-track library that is most of a minute of round trips to
 * learn something already known.
 */
#define COLLECTION_CHANGE_SETTLE_MS 2000

/* How long after our own write an incoming change is assumed to be its echo. */
#define LOCAL_WRITE_GRACE_US (8 * G_TIME_SPAN_SECOND)

static gboolean
on_collection_settled (gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  self->collection_change_id = 0;

  /*
   * Re-read the set, because a change elsewhere is the only way to learn about
   * it -- but do NOT refetch the Liked Songs page. That is thousands of tracks
   * and their art to reflect a single addition, and the page is marked stale
   * so the next visit pays for it only if there is someone to see it.
   */
  /*
   * Skip the re-read when this change was ours. Our own write already updated
   * the set and the rows, so re-reading the whole collection to learn it costs
   * ten round trips to arrive back where we started -- and every like fires
   * this, because the subscription cannot tell whose change it is.
   *
   * An external change inside the same window is missed and picked up by the
   * next event or the next sign-in, which is a fair trade against making every
   * like re-read the library.
   */
  SPOTIFYGTK_DEBUG ("collection: change event settled");
  gint64 since = g_get_monotonic_time () - self->last_local_write_us;
  if (self->last_local_write_us != 0 && since < LOCAL_WRITE_GRACE_US) {
    /* Our own echo. The set and the page were updated when the action was
     * taken, so there is nothing here to learn and nothing to invalidate. */
    return G_SOURCE_REMOVE;
  }

  /*
   * A change from somewhere else -- another device, or the web player. Only
   * here is a refetch worth its cost: the URI arrived without any metadata, so
   * a row for it cannot be built locally the way a local like can.
   */
  playlist_picker_invalidate (self);
  spotifygtk_native_window_reload_liked (self);
  if (self->liked_page)
    spotifygtk_liked_songs_page_invalidate (self->liked_page);
  return G_SOURCE_REMOVE;
}

static void
on_collection_changed (MercuryResponse *response, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) response;

  if (self->collection_change_id)
    g_source_remove (self->collection_change_id);
  self->collection_change_id =
    g_timeout_add (COLLECTION_CHANGE_SETTLE_MS, on_collection_settled, self);
}

static void
subscribe_collection_changes (SpotifyGtkNativeWindow *self)
{
  if (self->collection_sub)
    return;

  SpotifyMercury *m = spotifygtk_native_session_get_mercury (self->session);
  g_autofree gchar *user = m ? spotifygtk_native_session_dup_username (self->session)
                             : NULL;
  if (!m || !user)
    return;

  g_autofree gchar *uri =
    g_strdup_printf ("hm://collection/collection/%s/json", user);
  self->collection_sub =
    spotifygtk_mercury_subscribe (m, uri, on_collection_changed, self);
}

static void set_row_liked_for_uri (SpotifyGtkNativeWindow *self,
                                  const gchar *uri, gboolean liked);
static void note_local_write (SpotifyGtkNativeWindow *self);
static void broadcast_playing_uri (SpotifyGtkNativeWindow *self);
static void sync_card_playback (SpotifyGtkNativeWindow *self, const gchar *uri,
                                const gchar *context, gboolean playing);
static void on_playlist_artwork_edit (SpotifyGtkAlbumGrid *grid, const gchar *uri, const gchar *name,
                                      const gchar *cover_id, gpointer data);
static void on_album_rename (SpotifyGtkAlbumGrid *grid, const gchar *uri,
                             const gchar *name, const gchar *cover_id,
                             gpointer user_data);

static gboolean
collection_sync_send (const gchar *account, const gchar *set, const gchar *uri,
                      gboolean desired, SpotifyCollectionSyncDone callback,
                      gpointer callback_data, gpointer data)
{
  SpotifyGtkNativeWindow *self = data;
  SpotifyMercury *m = spotifygtk_native_session_get_mercury (self->session);
  g_autofree gchar *current
      = spotifygtk_native_session_dup_username (self->session);
  if (!m || g_strcmp0 (account, current))
    return FALSE;
  const gchar *uris[] = { uri };
  note_local_write (self);
  spotifygtk_collection_v2_write (m, account, set, uris, 1, !desired, callback,
                                  callback_data);
  return TRUE;
}

static void
collection_sync_settled (SpotifyGtkCollectionSync *sync, const gchar *set,
                         const gchar *uri, gboolean desired, gboolean success,
                         gpointer data)
{
  SpotifyGtkNativeWindow *self = data;
  if (success)
    {
      note_local_write (self);
      return;
    }
  g_warning ("A library change was rejected; restoring its confirmed state");
  if (g_strcmp0 (set, SPOTIFYGTK_COLLECTION_SET_LIKED) == 0)
    {
      if (desired)
        g_hash_table_add (self->liked_uris, g_strdup (uri));
      else
        g_hash_table_remove (self->liked_uris, uri);
      set_row_liked_for_uri (self, uri, desired);
      if (g_str_has_prefix (uri, "spotify:album:"))
        spotifygtk_library_page_set_album_saved (self->library_page, uri,
                                                 desired);
      else
        {
          spotifygtk_liked_songs_page_invalidate (self->liked_page);
          spotifygtk_liked_songs_page_refresh (self->liked_page);
        }
    }
  else
    {
      if (desired)
        g_hash_table_add (self->followed_uris, g_strdup (uri));
      else
        g_hash_table_remove (self->followed_uris, uri);
      spotifygtk_library_page_set_followed_artists (
          self->library_page, self->followed_uris, self->followed_dates);
      const gchar *shown = spotifygtk_artist_page_get_uri (self->artist_page);
      if (g_strcmp0 (shown, uri) == 0)
        spotifygtk_artist_page_set_following (self->artist_page, desired);
    }
  (void)sync;
}

static void
collection_authentication_required (SpotifyGtkCollectionSync *sync,
                                     SpotifyGtkNativeWindow *self)
{
  spotifygtk_native_session_reconnect (self->session);
  (void) sync;
}

static void
flush_pending_likes (SpotifyGtkNativeWindow *self)
{
  g_autofree gchar *account
      = spotifygtk_native_session_dup_username (self->session);
  spotifygtk_collection_sync_set_account (self->collection_sync, account);
  spotifygtk_collection_sync_set_ready (self->collection_sync, TRUE);
}

/* ── Liked Songs state ──────────────────────────────────────────────────────
 *
 * Every list shows a heart and every context menu offers "Add" or "Remove"
 * based on this. Without it, nothing is known to be liked until the user likes
 * it in this session, so the menu offered "Add" on tracks already saved and a
 * restart was the only way to see the truth.
 *
 * Read once at sign-in through collection v2, which pages -- so the whole set
 * arrives however large it is, rather than being capped by a request size.
 */
#define LIKED_PAGE_SIZE 500

static void liked_fetch_page (SpotifyGtkNativeWindow *self, const gchar *token);

static void
merge_local_favorite_uri (gpointer key, gpointer value, gpointer user_data)
{
  g_hash_table_add (user_data, g_strdup (key));
  (void) value;
}

static void
seed_local_favorite_row (gpointer key, gpointer value, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  spotifygtk_liked_songs_page_add_track (self->liked_page, value);
  (void) key;
}

typedef struct {
  GWeakRef window;
  guint generation;
  gchar *next;
  GPtrArray *uris; /* owned strings; callback may run off the UI thread */
  GHashTable *dates;
} LikedPageResult;

typedef struct {
  GWeakRef window;
  guint generation;
} LikedRead;

static gboolean
liked_page_to_ui (gpointer data)
{
  LikedPageResult *r = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&r->window);
  if (!self || r->generation != self->account_generation)
    goto done;

  for (guint i = 0; i < r->uris->len; i++)
    g_hash_table_add (self->liked_building ? self->liked_building : self->liked_uris,
                      g_strdup (g_ptr_array_index (r->uris, i)));

  spotifygtk_liked_songs_page_update_dates (self->liked_page, r->dates,
                                           !r->next || !*r->next);

  /* The set was filled as the page arrived; only what is on screen needs
   * repainting. Fanning every URI out to every list is what made a large
   * library take tens of seconds to sign in. */
  for (guint i = 0; self->track_lists && i < self->track_lists->len; i++)
    spotifygtk_track_list_refresh_liked (g_ptr_array_index (self->track_lists, i));

  if (r->next && *r->next)
    liked_fetch_page (self, r->next);
  else {
    /*
     * Swap, do not merge. A track unliked elsewhere has to disappear from the
     * set, and only a wholesale replacement expresses that -- but the old set
     * stays live until this instant, so nothing ever observes a partial one.
     */
    if (self->liked_building) {
      spotifygtk_local_favorites_foreach (self->local_favorites,
                                          merge_local_favorite_uri,
                                          self->liked_building);
      GHashTable *old = self->liked_uris;
      self->liked_uris = g_steal_pointer (&self->liked_building);
      spotifygtk_collection_sync_overlay (self->collection_sync,
                                          SPOTIFYGTK_COLLECTION_SET_LIKED,
                                          self->liked_uris);
      for (guint li = 0; self->track_lists && li < self->track_lists->len; li++)
        spotifygtk_track_list_set_liked_set (
          g_ptr_array_index (self->track_lists, li), self->liked_uris);
      g_hash_table_unref (old);
    }
    g_message ("liked: %u track(s) known", g_hash_table_size (self->liked_uris));
    /*
     * Armed only now. Before the read completes an empty set means "not yet
     * known", and filtering against it would blank the page; once the last
     * page has arrived an empty set genuinely means nothing is liked, which is
     * a state the filter has to be able to express -- removing the last track
     * is exactly when a stale refetch would otherwise put it back.
     */
    spotifygtk_liked_songs_page_set_liked_filter (self->liked_page, self->liked_uris);

    /* The bar may be showing a track whose state just arrived, or changed on
     * another device. */
    if (self->current_track_uri)
      spotifygtk_playback_bar_set_liked (self->playback_bar,
        g_hash_table_contains (self->liked_uris, self->current_track_uri));
  }

done:
  g_weak_ref_clear (&r->window);
  g_ptr_array_unref (r->uris);
  g_hash_table_unref (r->dates);
  g_free (r->next);
  g_free (r);
  return G_SOURCE_REMOVE;
}

static void
on_liked_page (gboolean ok, guint16 status, SpotifyCollectionItem *items,
               guint n_items, const gchar *next_token, gpointer user_data)
{
  LikedRead *read = user_data;
  if (!ok) {
    g_warning ("liked: page read failed (status %u)", status);
    g_weak_ref_clear (&read->window);
    g_free (read);
    return;
  }

  LikedPageResult *r = g_new0 (LikedPageResult, 1);
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&read->window);
  if (!self) {
    g_weak_ref_clear (&read->window);
    g_free (read);
    g_free (r);
    return;
  }
  g_weak_ref_init (&r->window, self);
  r->generation = read->generation;
  r->next   = g_strdup (next_token);
  r->uris = g_ptr_array_new_with_free_func (g_free);
  r->dates = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);

  for (guint i = 0; i < n_items; i++) {
    if (!items[i].uri || items[i].is_removed)
      continue;
    g_ptr_array_add (r->uris, g_strdup (items[i].uri));
    gint64 *date = g_new (gint64, 1); *date = items[i].added_at;
    g_hash_table_replace (r->dates, g_strdup (items[i].uri), date);
  }
  g_weak_ref_clear (&read->window);
  g_free (read);

  /* The read runs off the main loop; widgets are only touched from it. */
  g_idle_add (liked_page_to_ui, r);
}

static void
liked_fetch_page (SpotifyGtkNativeWindow *self, const gchar *token)
{
  SpotifyMercury *m = spotifygtk_native_session_get_mercury (self->session);
  if (!m) {
    g_message ("liked: no session yet; state will load once signed in");
    return;
  }
  g_autofree gchar *user = spotifygtk_native_session_dup_username (self->session);
  if (!user)
    return;

  LikedRead *read = g_new0 (LikedRead, 1);
  g_weak_ref_init (&read->window, self);
  read->generation = self->account_generation;
  spotifygtk_collection_v2_read_page (m, user, SPOTIFYGTK_COLLECTION_SET_LIKED,
                                      token, LIKED_PAGE_SIZE,
                                      on_liked_page, read);
}

/* The followed-artists set, for the artist page's button. Its own set, so its
 * own read; small enough that a page or two covers any real account. */
typedef struct {
  GWeakRef window;
  guint generation;
  gchar *next;
  GPtrArray *uris;
  GHashTable *dates;
} FollowedPageResult;

static void followed_fetch_page (SpotifyGtkNativeWindow *self, const gchar *token);

static gboolean
followed_page_to_ui (gpointer data)
{
  FollowedPageResult *r = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&r->window);
  if (self && r->generation == self->account_generation) {
    if (!self->followed_uris)
      self->followed_uris = g_hash_table_new_full (g_str_hash, g_str_equal,
                                                   g_free, NULL);
    if (!self->followed_dates)
      self->followed_dates = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    for (guint i = 0; i < r->uris->len; i++) {
      const gchar *uri = r->uris->pdata[i];
      g_hash_table_add (self->followed_uris, g_strdup (uri));
      g_hash_table_replace (self->followed_dates, g_strdup (uri), g_hash_table_lookup (r->dates, uri));
    }
    if (r->next && *r->next)
      followed_fetch_page (self, r->next);
    else if (self->library_page)
      {
        spotifygtk_collection_sync_overlay (self->collection_sync,
                                            SPOTIFYGTK_COLLECTION_SET_ARTISTS,
                                            self->followed_uris);
        spotifygtk_library_page_set_followed_artists (
            self->library_page, self->followed_uris, self->followed_dates);
      }
  }
  g_weak_ref_clear (&r->window);
  g_ptr_array_unref (r->uris);
  g_hash_table_unref (r->dates);
  g_free (r->next);
  g_free (r);
  return G_SOURCE_REMOVE;
}

static void
on_followed_page (gboolean ok, guint16 status, SpotifyCollectionItem *items,
                  guint n_items, const gchar *next_token, gpointer user_data)
{
  LikedRead *read = user_data;

  if (!ok) {
    g_message ("library: could not read followed artists (status %u)", status);
  } else {
    g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&read->window);
    if (self) {
      FollowedPageResult *r = g_new0 (FollowedPageResult, 1);
      g_weak_ref_init (&r->window, self);
      r->generation = read->generation;
      r->next = g_strdup (next_token);
      r->uris = g_ptr_array_new_with_free_func (g_free);
      r->dates = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
      for (guint i = 0; i < n_items; i++)
        if (items[i].uri && !items[i].is_removed) {
          g_ptr_array_add (r->uris, g_strdup (items[i].uri));
          g_hash_table_insert (r->dates, g_strdup (items[i].uri), GINT_TO_POINTER ((gint) items[i].added_at));
        }
      g_idle_add (followed_page_to_ui, r);
    }
  }
  g_weak_ref_clear (&read->window);
  g_free (read);
}

static void
followed_fetch_page (SpotifyGtkNativeWindow *self, const gchar *token)
{
  SpotifyMercury *m = spotifygtk_native_session_get_mercury (self->session);
  g_autofree gchar *user = spotifygtk_native_session_dup_username (self->session);
  if (!m || !user)
    return;
  LikedRead *read = g_new0 (LikedRead, 1);
  g_weak_ref_init (&read->window, self);
  read->generation = self->account_generation;
  spotifygtk_collection_v2_read_page (m, user, SPOTIFYGTK_COLLECTION_SET_ARTISTS,
                                      token, 500, on_followed_page, read);
}

static void
spotifygtk_native_window_reload_followed (SpotifyGtkNativeWindow *self)
{
  g_clear_pointer (&self->followed_uris, g_hash_table_unref);
  g_clear_pointer (&self->followed_dates, g_hash_table_unref);
  followed_fetch_page (self, NULL);
}

static void
spotifygtk_native_window_reload_liked (SpotifyGtkNativeWindow *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_WINDOW (self));

  g_clear_pointer (&self->liked_building, g_hash_table_unref);
  self->liked_building = g_hash_table_new_full (g_str_hash, g_str_equal,
                                                g_free, NULL);
  liked_fetch_page (self, NULL);
}

/*
 * Apply a liked mark to every list that might be showing the track. The window
 * keeps several -- album, playlist, search, liked -- and a track can appear in
 * more than one at a time, so this fans out rather than guessing which is
 * frontmost.
 */
static void
set_row_liked_for_uri (SpotifyGtkNativeWindow *self, const gchar *uri, gboolean liked)
{
  /* The shared set is the state; the lists only need their visible rows
   * repainted. Nothing here walks the collection. */
  if (liked)
    g_hash_table_add (self->liked_uris, g_strdup (uri));
  else
    g_hash_table_remove (self->liked_uris, uri);

  for (guint i = 0; self->track_lists && i < self->track_lists->len; i++)
    spotifygtk_track_list_refresh_liked (g_ptr_array_index (self->track_lists, i));
}

/*
 * Liked Songs, from the row context menu.
 *
 * The write goes over collection v2, which is additive -- it names one track
 * and leaves the rest alone. The row indicator is updated straight away rather
 * than waiting for the round trip: the write is a delta the server accepts or
 * refuses outright, and a heart that lags a click by 200ms reads as broken.
 * A refusal puts it back.
 */
static void
list_set_liked (SpotifyGtkNativeWindow *self, gpointer track_ptr, gboolean liked)
{
  const SpotifyNativeTrack *track = track_ptr;
  if (!track || !track->uri)
    return;

  gboolean local = g_str_has_prefix (track->uri, "local:track:");
  if (local && !spotifygtk_local_favorites_set (self->local_favorites,
                                                 track, liked))
    return;
  if (!local && !g_str_has_prefix (track->uri, "spotify:track:"))
    return;

  if (!local && !spotifygtk_collection_sync_set (self->collection_sync,
      SPOTIFYGTK_COLLECTION_SET_LIKED, track->uri, liked,
      g_hash_table_contains (self->liked_uris, track->uri))) {
    set_row_liked_for_uri (self, track->uri, g_hash_table_contains (self->liked_uris, track->uri));
    notice_show (self->feedback, NOTICE_ERROR, NULL, "Change not saved",
                   "Reconnect to Spotify and try again.", NULL);
    return;
  }

  set_row_liked_for_uri (self, track->uri, liked);
  if (liked)
    g_hash_table_add (self->liked_uris, g_strdup (track->uri));
  else
    g_hash_table_remove (self->liked_uris, track->uri);

  /*
   * Drive the page from the action rather than from the write callback.
   *
   * Hanging the refresh off the response meant nothing moved until a round
   * trip completed, and nothing at all if that callback never arrived. The
   * user has just said what they want; the list can say it back immediately.
   *
   * The row is added or removed outright instead of refetching, because a
   * refetch fired now races the server: the write and the read are different
   * services, and the read can still return the old set and undo it. We have
   * the whole track here, not just its URI, so the row can be built without
   * asking anyone.
   *
   * The page is deliberately not invalidated afterwards. It is already correct,
   * and invalidating would throw away the session's cached listing and make the
   * next visit refetch the whole library. Reconciliation happens on the next
   * genuine change from elsewhere, or the next sign-in.
   */
  if (self->liked_page) {
    if (liked) {
      SpotifyNativeTrack dated = *track;
      dated.liked_at = g_get_real_time () / G_USEC_PER_SEC;
      spotifygtk_liked_songs_page_add_track (self->liked_page, &dated);
    }
    else
      spotifygtk_liked_songs_page_remove_track (self->liked_page, track->uri);
  }


}


/*
 * The playback bar's heart, for whatever is playing.
 *
 * Shares list_set_liked()'s path so the bar, the rows and the context menus
 * cannot disagree: one write, one set, one fan-out.
 */
/* Shuffle keeps what is playing and changes only what follows. Smart Shuffle
 * publishes RECOMMENDATION through Connect, then keeps the current order until
 * the server returns an enhanced next_tracks sequence. */
static gboolean
play_context_has_local_tracks (SpotifyGtkNativeWindow *self)
{
  if (self->play_context_uri &&
      g_str_has_prefix (self->play_context_uri, "local:"))
    return TRUE;
  for (guint i = 0; self->play_context && i < self->play_context->len; i++) {
    const SpotifyNativeTrack *track = g_ptr_array_index (self->play_context, i);
    if (track && track->uri && g_str_has_prefix (track->uri, "local:"))
      return TRUE;
  }
  return FALSE;
}

static void
on_shuffle_mode_changed (SpotifyGtkPlaybackBar *bar, guint mode,
                         gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (control_remote (self, "set_shuffling_context", mode != 0, NULL)) return;
  (void) bar;

  SpotifyGtkShuffleMode requested = MIN (mode, SPOTIFYGTK_SHUFFLE_SMART);
  SpotifyGtkShuffleMode shuffle_mode = spotifygtk_shuffle_mode_for_context (
    requested, play_context_has_local_tracks (self));
  if (shuffle_mode != requested)
    spotifygtk_playback_bar_set_modes (bar, shuffle_mode, self->repeat);
  gboolean was_smart = self->smart_shuffle;
  self->shuffle = shuffle_mode != SPOTIFYGTK_SHUFFLE_OFF;
  self->smart_shuffle = shuffle_mode == SPOTIFYGTK_SHUFFLE_SMART;

  gboolean restored = FALSE;
  if (self->smart_shuffle && !was_smart) {
    smart_queue_save_and_discard (self);
    smart_queue_fetch (self);
  } else if (!self->smart_shuffle && was_smart) {
    restored = smart_queue_restore (self);
  }

  if (!self->smart_shuffle && !restored) {
    self->server_order = FALSE;
    rebuild_order (self, self->context_index);
  }

  spotifygtk_settings_set_shuffle (spotifygtk_settings_get_default (),
                                    self->shuffle);
  refresh_transport_and_queue (self);
  broadcast_playing_uri (self);
  mpris_emit_player_changed (self, "Shuffle");
}

static void
on_repeat_changed (SpotifyGtkPlaybackBar *bar, guint mode, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (self->remote_mode) {
    control_remote (self, "set_repeating_track", mode == SPOTIFYGTK_REPEAT_ONE, NULL);
    control_remote (self, "set_repeating_context", mode == SPOTIFYGTK_REPEAT_ALL, NULL);
    return;
  }
  (void) bar;

  self->repeat = (SpotifyGtkRepeatMode) mode;
  spotifygtk_settings_set_repeat (spotifygtk_settings_get_default (), mode);
  refresh_transport_and_queue (self);   /* repeat-all makes Next reachable at the end */
  mpris_emit_player_changed (self, "LoopStatus");
}

static void
on_playback_like_toggled (SpotifyGtkPlaybackBar *bar, gboolean liked, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) bar;

  if (!self->current_track_uri) {
    spotifygtk_playback_bar_set_liked (self->playback_bar, FALSE);
    return;
  }

  /*
   * The real track, not a URI in a bare struct.
   *
   * This used to hand list_set_liked a SpotifyNativeTrack with nothing but a
   * uri set, which is enough to write the collection but not to draw a row --
   * so liking from the bar inserted "Unknown track" into Liked Songs while the
   * context menu, which passes the row's own track, inserted it properly.
   *
   * display_tracks holds what was started, keyed by uri, for exactly this kind
   * of after-the-fact lookup.
   */
  const SpotifyNativeTrack *known =
    self->display_tracks ? g_hash_table_lookup (self->display_tracks,
                                                self->current_track_uri)
                         : NULL;
  if (known) {
    list_set_liked (self, (gpointer) known, liked);
    return;
  }

  SpotifyNativeTrack t = { 0 };
  t.uri = self->current_track_uri;
  list_set_liked (self, &t, liked);
}

static void
on_list_add_to_liked (SpotifyGtkTrackList *list, gpointer track_ptr, gpointer user_data)
{
  (void) list;
  list_set_liked (user_data, track_ptr, TRUE);
}

static void
on_list_remove_from_liked (SpotifyGtkTrackList *list, gpointer track_ptr, gpointer user_data)
{
  (void) list;
  list_set_liked (user_data, track_ptr, FALSE);
}



/* ── Playlists page ─────────────────────────────────────────────────────────
 *
 * A card is added once, complete. It was previously added immediately and then
 * patched twice -- once with its name, once with its cover -- by splicing the
 * model. That is what "the images refresh and then it crashes" was: each
 * splice destroys the item a card is bound to, so the view unbinds and rebinds
 * mid-flight while a cover load is still holding a borrowed pointer to that
 * card's image. Clicking during the churn walked a widget tree that was being
 * rebuilt underneath it.
 *
 * So the name and the cover are resolved first and the card is built from the
 * finished pieces. Cards appear one at a time as their lookups land, which
 * looks near enough the same and cannot tear anything down.
 */
typedef struct {
  GWeakRef                window;
  GWeakRef                grid;
  gchar                  *uri;
  gchar                  *name;      /* from the playlist head */
  guint                   generation;
  guint                   cache_epoch;
  gboolean                started;
  gboolean                name_resolved;
} PlaylistCard;

static void playlist_card_pump (SpotifyGtkNativeWindow *self);

static void
playlist_card_free (gpointer data)
{
  PlaylistCard *c = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&c->window);
  if (self && self->playlist_card_requests) {
    if (g_hash_table_lookup (self->playlist_card_requests, c->uri) == c)
      g_hash_table_remove (self->playlist_card_requests, c->uri);
    if (c->started && self->playlist_card_active) self->playlist_card_active--;
  }
  g_weak_ref_clear (&c->window);
  g_weak_ref_clear (&c->grid);
  g_free (c->uri);
  g_free (c->name);
  g_free (c);
  if (self && self->playlist_card_requests) playlist_card_pump (self);
}

static void playlist_card_publish (SpotifyGtkNativeWindow *self,
  const gchar *uri, const gchar *name, const gchar *cover)
{
  spotifygtk_album_grid_resolve_card (self->playlists_grid, uri, name, "Playlist", cover);
  spotifygtk_library_page_resolve_playlist (self->library_page, uri, name, cover);
  playlist_picker_identity (self, uri, name, cover, -1);
}

static void
on_playlist_card_activated (SpotifyGtkAlbumGrid *grid, const gchar *uri,
                            const gchar *name, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) grid;
  if (uri)
    navigate_to_context (self, uri, name && *name ? name : "Playlist", "Playlist");
}

/* Resolve only the playlist's own metadata. A song's album cover is
 * not a substitute for a missing playlist image. */
static void
on_playlist_card_name (MercuryResponse *response, gpointer user_data)
{
  PlaylistCard *c = user_data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&c->window);
  g_autoptr(SpotifyGtkAlbumGrid) grid = g_weak_ref_get (&c->grid);

  if (!self || !grid ||
      c->generation != self->playlists_generation) {
    playlist_card_free (c);
    return;
  }

  if (response && response->status_code >= 200 && response->status_code < 300 &&
      response->parts && response->parts->len > 0) {
    gsize len = 0;
    const guint8 *d = g_bytes_get_data (g_ptr_array_index (response->parts, 0), &len);
    g_autofree gchar *name = NULL, *cover = NULL;
    if (spotifygtk_playlist_parse_identity (d, len, &name, &cover)) {
      g_free (c->name); c->name = g_strdup (name); c->name_resolved = TRUE;
      if (cover) {
        playlist_card_publish (self, c->uri, name, cover);
        spotifygtk_catalog_card_put (c->uri, name, cover, c->cache_epoch);
        playlist_card_free (c); return;
      }
    }
  }
  if (c->name)
    spotifygtk_device_playlists_set_overlay_name (self->device_playlists,
                                                   c->uri, c->name);

  g_autofree gchar *cached_name = NULL, *cached_cover = NULL;
  spotifygtk_catalog_card_get (c->uri, &cached_name, &cached_cover);
  if (!c->name && cached_name) c->name = g_strdup (cached_name);
  playlist_card_publish (self, c->uri, c->name ? c->name : "Playlist", cached_cover);
  if (c->name_resolved)
    spotifygtk_catalog_card_put (c->uri, c->name, cached_cover, c->cache_epoch);
  playlist_card_free (c);
}

static void playlist_card_pump (SpotifyGtkNativeWindow *self)
{
  while (self->playlist_card_active < 4 && !g_queue_is_empty (&self->playlist_card_pending)) {
    PlaylistCard *c = g_queue_pop_head (&self->playlist_card_pending);
    SpotifyMercury *m = self->session
      ? spotifygtk_native_session_get_mercury (self->session) : NULL;
    if (!m || c->generation != self->playlists_generation) {
      /* Drop obsolete queued work without recursively pumping the queue. */
      g_weak_ref_set (&c->window, NULL);
      if (g_hash_table_lookup (self->playlist_card_requests, c->uri) == c)
        g_hash_table_remove (self->playlist_card_requests, c->uri);
      playlist_card_free (c);
      continue;
    }
    c->started = TRUE;
    self->playlist_card_active++;
    g_autofree gchar *url = g_strdup_printf ("hm://playlist/v2/playlist/%s",
      c->uri + strlen ("spotify:playlist:"));
    spotifygtk_mercury_request_full (m, MERCURY_METHOD_GET, "GET", url, NULL,
      on_playlist_card_name, c);
  }
}

/*
 * Set the playlists status line, hiding it when there is nothing to say.
 *
 * Blanking the text is not enough: an empty label still claims a line's
 * height, and this one sits below the grid, so the grid gave up a strip of
 * itself to a label showing nothing. The albums page already does this --
 * see library_page.c -- which is why it never showed the same gap.
 */
static void
set_playlists_status (SpotifyGtkNativeWindow *self, const gchar *message)
{
  if (!self->playlists_status)
    return;
  gboolean have = message && *message;
  gtk_label_set_text (GTK_LABEL (self->playlists_status), have ? message : "");
  gtk_widget_set_visible (self->playlists_status, have);
}

typedef struct {
  GWeakRef window;
  guint generation;
  gboolean cached;
  gchar *cache_key;
  guint cache_epoch;
} PlaylistRootLoad;

static void reload_playlists (SpotifyGtkNativeWindow *self);

static gboolean
on_playlists_timeout (gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  self->playlists_timeout_id = 0;
  if (!self->playlists_loading)
    return G_SOURCE_REMOVE;

  self->playlists_generation++; /* invalidate the uncancellable Mercury reply */
  self->playlists_loading = FALSE;
  self->playlists_loaded = FALSE;
  set_loading_source (self, self->playlists_grid, FALSE);
  if (self->playlists_retry_count++ == 0) {
    g_message ("playlists: rootlist timed out; retrying once");
    reload_playlists (self);
  } else {
    set_playlists_status (self, "Playlists took too long to load. Reopen to retry.");
  }
  return G_SOURCE_REMOVE;
}

/* Device tracks are already in memory, including local additions to Spotify
 * playlists. Search their metadata without constructing merged playback rows. */
static void
publish_library_playlists (SpotifyGtkNativeWindow *self, SpotifyGtkCardSpec *cards, guint count)
{
  for (guint i = 0; i < count; i++)
    cards[i].search_terms = spotifygtk_playlist_search_terms (self->device_playlists,
                                                             cards[i].uri, NULL);
  spotifygtk_library_page_set_playlists (self->library_page, cards, count);
  for (guint i = 0; i < count; i++) {
    g_free ((gchar *) cards[i].search_terms);
    cards[i].search_terms = NULL;
  }
}

static void
refresh_playlist_search (SpotifyGtkNativeWindow *self, const gchar *uri)
{
  g_autofree gchar *terms = spotifygtk_playlist_search_terms (self->device_playlists, uri, NULL);
  spotifygtk_library_page_playlist_changed (self->library_page, uri, terms);
}

static void
on_page_playlists_listed (gboolean ok, gint32 status, SpotifyPlaylistEntry *entries,
                          guint n_entries, gpointer user_data)
{
  PlaylistRootLoad *load = user_data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&load->window);
  guint generation = load->generation;
  gboolean cached = load->cached;
  g_autofree gchar *cache_key = g_steal_pointer (&load->cache_key);
  guint cache_epoch = load->cache_epoch;
  g_weak_ref_clear (&load->window);
  g_free (load);
  if (!self || generation != self->playlists_generation)
    return;

  if (!cached) {
    g_clear_handle_id (&self->playlists_timeout_id, g_source_remove);
    self->playlists_loading = FALSE;
    set_loading_source (self, self->playlists_grid, FALSE);
  }
  if (!self->playlists_grid)
    return;

  if (!ok) {
    g_warning ("playlists: rootlist read failed (status %d)", status);
    set_playlists_status (self, "Couldn't refresh Spotify playlists. Cached playlists remain available.");
    self->playlists_loaded = FALSE;
    return;
  }
  set_playlists_status (self, NULL);
  self->playlists_loaded = TRUE;
  self->playlists_retry_count = 0;
  if (!cached) playlist_picker_seed (self, entries, n_entries);
  if (!cached && cache_key) {
    GVariantBuilder b;
    g_variant_builder_init (&b, G_VARIANT_TYPE ("a(sx)"));
    for (guint i = 0; i < n_entries; i++)
      if (entries[i].uri && g_str_has_prefix (entries[i].uri, "spotify:playlist:"))
        g_variant_builder_add (&b, "(sx)", entries[i].uri, entries[i].added_at);
    g_autoptr(GVariant) value = g_variant_ref_sink (g_variant_builder_end (&b));
    g_autoptr(GBytes) bytes = g_variant_get_data_as_bytes (value);
    spotifygtk_catalog_cache_put (cache_key, bytes, cache_epoch);
  }

  /*
   * Cards go up straight away, knowing only their URIs; each fetches its own
   * name and cover when it is scrolled into view.
   *
   * Resolving them all here cost two round trips per playlist -- a head read
   * for the name, then a one-track context resolve for the cover -- issued for
   * all 59 at once and serialised over the AP connection. That is what made
   * this page take fifteen seconds to open, most of it for cards below the
   * fold.
   */
  g_autoptr(GPtrArray) device = spotifygtk_device_playlists_list (self->device_playlists);
  g_autofree SpotifyGtkCardSpec *cards =
    g_new0 (SpotifyGtkCardSpec, n_entries + device->len);
  guint added = 0;
  g_autoptr(GPtrArray) cached_strings = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; i < n_entries; i++) {
    if (!entries[i].uri ||
        !g_str_has_prefix (entries[i].uri, "spotify:playlist:"))
      continue;

    /* The rootlist interleaves folder markers with playlists. They are not
     * playlists, have no head to read, and resolving them produced nothing but
     * "could not find an upstream service" warnings. */
    if (!g_str_has_prefix (entries[i].uri, "spotify:playlist:"))
      continue;

    cards[added++] = (SpotifyGtkCardSpec) {
      .uri = entries[i].uri,
      .title = entries[i].name ? entries[i].name : "Playlist",
      .subtitle = "Playlist",
      .added_at = entries[i].added_at,
    };
    gchar *name = NULL, *cover = NULL;
    if (spotifygtk_catalog_card_get (entries[i].uri, &name, &cover)) {
      cards[added - 1].title = name;
      cards[added - 1].cover_id = cover;
      g_ptr_array_add (cached_strings, name);
      g_ptr_array_add (cached_strings, cover);
    }
  }
  for (guint i = 0; i < device->len; i++) {
    SpotifyGtkDevicePlaylistInfo *info = g_ptr_array_index (device, i);
    gboolean in_rootlist = FALSE;
    if (info->overlay)
      for (guint j = 0; j < n_entries; j++)
        if (g_strcmp0 (info->uri, entries[j].uri) == 0) {
          in_rootlist = TRUE;
          break;
        }
    if (in_rootlist) continue;
    cards[added++] = (SpotifyGtkCardSpec) {
      .uri = info->uri, .title = info->name,
      .subtitle = info->overlay ? "Spotify playlist · device entries" :
                  "On this device", .cover_id = info->cover_id,
      .added_at = info->added_at,
    };
  }

  /* The rootlist arrives as one snapshot. Publish it in one model mutation:
   * appending each entry makes GridView revalidate its layout N times before
   * the first frame and can leave that work running until a resize. */
  spotifygtk_album_grid_set_pending_cards (self->playlists_grid, cards, added);
  publish_library_playlists (self, cards, added);

  if (added == 0)
    set_playlists_status (self, ok ? "No playlists yet." :
                         "Couldn't load Spotify playlists. Device playlists are available.");
  spotifygtk_runtime_schedule_heap_trim ();
}

/* One card has come into view and wants its name and cover. */
static void
on_playlist_card_needs_resolve (SpotifyGtkAlbumGrid *grid, const gchar *uri,
                                gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) grid;

  if (!uri || !g_str_has_prefix (uri, "spotify:playlist:")) return;
  g_autofree gchar *name = NULL, *cover = NULL;
  if (spotifygtk_catalog_card_get (uri, &name, &cover) && cover &&
      spotifygtk_catalog_card_is_fresh (uri, 3600)) {
    playlist_card_publish (self, uri, name, cover);
    return;
  }
  SpotifyMercury *m = self->session
    ? spotifygtk_native_session_get_mercury (self->session) : NULL;
  if (!m)
    return;
  if (!self->playlist_card_requests)
    self->playlist_card_requests = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  PlaylistCard *existing = g_hash_table_lookup (self->playlist_card_requests, uri);
  if (existing && existing->generation == self->playlists_generation) return;

  self->playlists_resolved++;
  SPOTIFYGTK_DEBUG ("playlists: resolving card %u (%s)", self->playlists_resolved, uri);

  PlaylistCard *c = g_new0 (PlaylistCard, 1);
  g_weak_ref_init (&c->window, self);
  g_weak_ref_init (&c->grid, grid);
  c->uri        = g_strdup (uri);
  c->generation = self->playlists_generation;
  c->name = g_strdup (name);
  c->cache_epoch = spotifygtk_catalog_cache_epoch ();
  g_hash_table_insert (self->playlist_card_requests, g_strdup (uri), c);
  g_queue_push_tail (&self->playlist_card_pending, c);
  playlist_card_pump (self);
}

static void
reload_playlists (SpotifyGtkNativeWindow *self)
{
  playlist_picker_invalidate (self);
  /*
   * playlists_loaded is only set once the rootlist has come back, so it does
   * not stop a second call made while the first is still out -- and startup
   * makes exactly that pair, navigating to the visible page twice. Each one
   * cleared the grid and re-added every card, so every card resolved twice.
   */
  if (self->playlists_loading)
    return;

  SpotifyMercury *m = spotifygtk_native_session_get_mercury (self->session);
  g_autofree gchar *user = m ? spotifygtk_native_session_dup_username (self->session)
                             : NULL;
  if (!m || !user) {
    g_autoptr(GPtrArray) device = spotifygtk_device_playlists_list (self->device_playlists);
    g_autofree SpotifyGtkCardSpec *cards =
      g_new0 (SpotifyGtkCardSpec, device->len);
    for (guint i = 0; i < device->len; i++) {
      SpotifyGtkDevicePlaylistInfo *info = g_ptr_array_index (device, i);
      cards[i] = (SpotifyGtkCardSpec) {
        .uri = info->uri, .title = info->name,
        .subtitle = info->overlay ? "Spotify playlist · device entries" :
                    "On this device", .cover_id = info->cover_id,
        .added_at = info->added_at,
      };
    }
    if (self->playlists_grid)
      spotifygtk_album_grid_set_cards (self->playlists_grid, cards, device->len);
    publish_library_playlists (self, cards, device->len);
    set_playlists_status (self, device->len ? NULL : "No device playlists yet.");
    return;
  }

  self->playlists_generation++;
  self->playlists_loading = TRUE;
  g_autofree gchar *root_key = g_strconcat ("playlist-root:", user, NULL);
  g_autoptr(GBytes) root_bytes = spotifygtk_catalog_cache_get (root_key, 0);
  if (root_bytes) {
    g_autoptr(GVariant) value = g_variant_ref_sink (
      g_variant_new_from_bytes (G_VARIANT_TYPE ("a(sx)"), root_bytes, FALSE));
    if (g_variant_is_normal_form (value) && g_variant_n_children (value) <= 10000) {
      guint n = g_variant_n_children (value);
      g_autofree SpotifyPlaylistEntry *entries = g_new0 (SpotifyPlaylistEntry, MAX (n, 1));
      for (guint i = 0; i < n; i++) {
        g_autoptr(GVariant) item = g_variant_get_child_value (value, i);
        g_variant_get (item, "(sx)", &entries[i].uri, &entries[i].added_at);
      }
      PlaylistRootLoad *warm = g_new0 (PlaylistRootLoad, 1);
      g_weak_ref_init (&warm->window, self);
      warm->generation = self->playlists_generation;
      warm->cached = TRUE;
      on_page_playlists_listed (TRUE, 200, entries, n, warm);
      for (guint i = 0; i < n; i++) g_free (entries[i].uri);
    }
  }
  set_playlists_status (self, NULL);
  set_loading_source (self, self->playlists_grid, TRUE);
  PlaylistRootLoad *load = g_new0 (PlaylistRootLoad, 1);
  g_weak_ref_init (&load->window, self);
  load->generation = self->playlists_generation;
  load->cache_key = g_strdup (root_key);
  load->cache_epoch = spotifygtk_catalog_cache_epoch ();
  self->playlists_timeout_id = g_timeout_add_seconds (
    PLAYLIST_LOAD_TIMEOUT_SECONDS, on_playlists_timeout, self);
  spotifygtk_playlist_list (m, user, on_page_playlists_listed, load);
}

/*
 * Remove one track from the playlist being viewed.
 *
 * The row is passed through because the op is position-based and a playlist
 * may hold the same track twice; playlist.c reconciles it with what the server
 * returns and refuses if it cannot.
 */
typedef struct { GWeakRef win; gchar *playlist; gint position; guint generation; } RemoveTrackOp;

static void
on_track_removed_from_playlist (gboolean ok, gint32 status, gpointer user_data)
{
  RemoveTrackOp *op = user_data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&op->win);

  if (ok)
    spotifygtk_catalog_context_invalidate (op->playlist);
  if (self && self->account_generation == op->generation) {
    if (ok) {
      SpotifyGtkTrackList *list = spotifygtk_context_page_get_list (self->context_page);
      if (!g_strcmp0 (op->playlist, spotifygtk_track_list_get_playlist_uri (list)))
        spotifygtk_track_list_remove_position (list, (guint) op->position);
      spotifygtk_context_page_playlist_changed (self->context_page, op->playlist);
      refresh_playlist_search (self, op->playlist);
      note_local_write (self);
    } else {
      g_warning ("window: could not remove track from playlist (status %d)", status);
    }
  }
  g_weak_ref_clear (&op->win);
  g_free (op->playlist);
  g_free (op);
}

typedef struct {
  GWeakRef window;
  gchar *uri;
  guint generation, from, to;
  GPtrArray *rows;
} PlaylistMove;

static gboolean
move_current (gpointer data)
{
  PlaylistMove *op = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&op->window);
  if (!self || !self->context_page || self->account_generation != op->generation) return FALSE;
  SpotifyGtkTrackList *list = spotifygtk_context_page_get_list (self->context_page);
  if (g_strcmp0 (spotifygtk_track_list_get_playlist_uri (list), op->uri)) return FALSE;
  g_autoptr(GPtrArray) now = spotifygtk_track_list_snapshot_for_track (list, NULL, NULL);
  if (now->len != op->rows->len) return FALSE;
  for (guint i = 0; i < now->len; i++) {
    SpotifyNativeTrack *a = now->pdata[i], *b = op->rows->pdata[i];
    if (g_strcmp0 (a->uri, b->uri) || a->device_index != b->device_index) return FALSE;
  }
  return TRUE;
}

static void
move_free (gpointer data)
{
  PlaylistMove *op = data;
  g_weak_ref_clear (&op->window);
  g_free (op->uri);
  g_ptr_array_unref (op->rows);
  g_free (op);
}

static void
on_order_notice_hidden (GtkWidget *notice, GParamSpec *pspec, gpointer data)
{
  if (!gtk_widget_get_visible (notice))
    g_object_set_data (G_OBJECT (notice), "retry-move", NULL);
  (void) pspec; (void) data;
}

static void
on_order_action (GtkButton *button, SpotifyGtkNativeWindow *self)
{
  GtkWidget *box = self->order_notice->box;
  PlaylistMove *op = g_object_steal_data (G_OBJECT (box), "retry-move");
  notice_hide (self->order_notice);
  if (op && move_current (op)) {
    SpotifyGtkTrackList *list = spotifygtk_context_page_get_list (self->context_page);
    g_signal_emit_by_name (list, "move-in-playlist", op->from, op->to);
  } else {
    spotifygtk_context_page_refresh_playlist (self->context_page);
  }
  if (op) move_free (op);
  (void) button;
}

static void
move_done (gboolean ok, gint32 status, gpointer data)
{
  PlaylistMove *op = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&op->window);
  if (self) self->playlist_move_pending = FALSE;
  if (ok && g_str_has_prefix (op->uri, "spotify:")) {
    spotifygtk_catalog_context_invalidate (op->uri);
    if (self && self->context_page && self->account_generation == op->generation) {
      spotifygtk_context_page_playlist_changed (self->context_page, op->uri);
      note_local_write (self);
    }
  }
  if (move_current (op)) {
    SpotifyGtkTrackList *list = spotifygtk_context_page_get_list (self->context_page);
    if (ok && spotifygtk_device_playlists_move (self->device_playlists, op->uri,
                                                 op->rows, op->from, op->to)) {
      spotifygtk_track_list_apply_move (list, op->from, op->to);
      spotifygtk_track_list_set_status (list, NULL);
    } else {
      spotifygtk_context_page_position_notice (self->context_page, self->order_notice->box);
      gboolean conflict = status == 409 || ok;
      gboolean unknown = spotifygtk_playlist_write_uncertain (status);
      if (conflict || unknown) {
        notice_show (self->order_notice, NOTICE_WARNING, NULL,
                     conflict ? "Playlist order changed" : "Couldn’t confirm the new order",
                     "Refresh to see the latest order before moving this track.", "Refresh playlist");
      } else if (status == 403 || status == 404) {
        notice_show (self->order_notice, NOTICE_ERROR, NULL, "Couldn’t save the new order",
                     "This playlist is no longer available to edit.", NULL);
      } else {
        g_object_set_data_full (G_OBJECT (self->order_notice->box), "retry-move", op, move_free);
        notice_show (self->order_notice, NOTICE_ERROR, NULL, "Couldn’t save the new order",
                     "Your tracks are still in their previous order.", "Try again");
        return;
      }
    }
  }
  move_free (op);
}

static void
on_list_move (SpotifyGtkTrackList *list, guint from, guint to, SpotifyGtkNativeWindow *self)
{
  const gchar *uri = spotifygtk_track_list_get_playlist_uri (list);
  if (!uri || from == to || self->playlist_move_pending ||
      list != spotifygtk_context_page_get_list (self->context_page)) return;
  gboolean local = g_str_has_prefix (uri, "local:playlist:");
  if (!local && (!self->playlist_action_owned ||
      self->playlist_action_account != self->account_generation ||
      g_strcmp0 (self->playlist_action_uri, uri))) return;

  g_autoptr(GPtrArray) rows = spotifygtk_track_list_snapshot_for_track (list, NULL, NULL);
  if (from >= rows->len || to >= rows->len) return;
  g_autoptr(GPtrArray) sequence = g_ptr_array_new_with_free_func (g_free);
  guint source = 0, dest = 0;
  SpotifyNativeTrack *moving = rows->pdata[from];
  if (!local && !moving->device_index) {
    for (guint i = 0; i < rows->len; i++) {
      SpotifyNativeTrack *track = rows->pdata[i];
      if (track->device_index) continue;
      if (!track->uri || !g_str_has_prefix (track->uri, "spotify:")) return;
      if (i < from) source++;
      if (i != from && (i < to || (i == to && from < to))) dest++;
      g_ptr_array_add (sequence, g_strdup (track->uri));
    }
  }
  PlaylistMove *op = g_new0 (PlaylistMove, 1);
  g_weak_ref_init (&op->window, self);
  op->uri = g_strdup (uri);
  op->generation = self->account_generation;
  op->from = from;
  op->to = to;
  op->rows = g_steal_pointer (&rows);
  notice_hide (self->order_notice);
  self->playlist_move_pending = TRUE;
  if (source == dest)
    move_done (TRUE, 200, op);
  else
    spotifygtk_playlist_move_track (spotifygtk_native_session_get_mercury (self->session),
      uri, sequence, source, dest, move_current, move_done, op);
}

static void
on_list_remove_from_playlist (SpotifyGtkTrackList *list, gpointer track_ptr,
                              gint position, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  const SpotifyNativeTrack *track = track_ptr;

  const gchar *playlist = spotifygtk_track_list_get_playlist_uri (list);
  if (!track || !track->uri || !playlist || self->playlist_move_pending)
    return;

  if (g_str_has_prefix (playlist, "local:playlist:") ||
      g_str_has_prefix (track->uri, "local:track:")) {
    gint device_index = spotifygtk_track_list_device_index_at (list, position);
    if (device_index >= 0 && spotifygtk_device_playlists_remove_at (
          self->device_playlists, playlist, (guint) device_index, track->uri)) {
      spotifygtk_track_list_remove_position (list, (guint) position);
      refresh_playlist_search (self, playlist);
    }
    return;
  }

  SpotifyMercury *m = spotifygtk_native_session_get_mercury (self->session);
  if (!m)
    return;

  RemoveTrackOp *op = g_new0 (RemoveTrackOp, 1);
  g_weak_ref_init (&op->win, self);
  op->playlist = g_strdup (playlist);
  op->generation = self->account_generation;
  op->position = position;

  spotifygtk_playlist_remove_track (m, playlist, track->uri,
                                    position, on_track_removed_from_playlist, op);
}

/* Add to playlist uses the same creation wizard as Library and virtualized
 * native track rows for existing destinations. No per-playlist track loads. */
static void show_playlist_create_dialog_for_track (SpotifyGtkNativeWindow *self, const SpotifyNativeTrack *track);

typedef struct {
  GtkBox parent_instance;
  GtkScrolledWindow *scroller;
} PlaylistPickerList;

typedef GtkBoxClass PlaylistPickerListClass;
G_DEFINE_TYPE (PlaylistPickerList, playlist_picker_list, GTK_TYPE_BOX)

static void
playlist_picker_list_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  PlaylistPickerList *self = (PlaylistPickerList *) widget;
  spotifygtk_snapshot_menu_header_transparency (widget, self->scroller, snapshot);
}

static void
playlist_picker_list_class_init (PlaylistPickerListClass *klass)
{
  GTK_WIDGET_CLASS (klass)->snapshot = playlist_picker_list_snapshot;
}

static void
playlist_picker_list_init (PlaylistPickerList *self)
{
  gtk_orientable_set_orientation (GTK_ORIENTABLE (self), GTK_ORIENTATION_VERTICAL);
}

struct _PlaylistPick {
  SpotifyGtkNativeWindow *window;
  SpotifyNativeTrack *track;
  GtkPopover *popover; /* weak; the cache outlives this popup */
  GtkWidget *box; /* owned while detached from a popup */
  GHashTable *resolving;
  gint64 loaded_at, root_attempted;
  guint root_revision;
  GtkSearchEntry *search;
  GtkListView *view;
  GtkScrolledWindow *scroller;
  GtkAdjustment *adjustment;
  GPtrArray *bound_rows;
  guint art_scan;
  GListStore *store;
  GtkCustomFilter *filter;
  GtkLabel *empty;
  GtkLabel *status;
  gboolean adding;
  gboolean loading;
  gchar *query;
  GQueue pending;
  guint active, account_generation;
  gboolean loaded;
};

typedef struct {
  GWeakRef window;
  gchar *uri;
  guint account_generation, root_revision;
} PlaylistPickRead;

/* The write outlives its submenu. Keep its destination and account even if
 * the user dismisses the popover while the request is pending. */
typedef struct {
  GWeakRef popover;
  GWeakRef window;
  gchar *playlist_uri;
  SpotifyNativeTrack *track;
  guint account_generation;
} PlaylistPickAdd;

static void playlist_pick_pump (PlaylistPick *pick);
static void pick_clear_queued (PlaylistPick *pick);
static void pick_schedule_artwork (gpointer source, gpointer data);
static void pick_dismiss_menu (PlaylistPick *pick);
static void on_playlist_pick_map (GtkWidget *popover, PlaylistPick *pick);

static void
playlist_pick_free (gpointer data)
{
  PlaylistPick *pick = data;
  if (pick->popover) {
    pick_dismiss_menu (pick);
    g_signal_handlers_disconnect_by_data (pick->popover, pick);
    g_object_set_data (G_OBJECT (pick->popover), "pick", NULL);
    gtk_popover_set_child (pick->popover, NULL);
    g_object_remove_weak_pointer (G_OBJECT (pick->popover), (gpointer *)&pick->popover);
    pick->popover = NULL;
  }
  g_queue_clear_full (&pick->pending, g_free);
  g_clear_handle_id (&pick->art_scan, g_source_remove);
  g_clear_object (&pick->box);
  g_clear_pointer (&pick->resolving, g_hash_table_unref);
  if (pick->adjustment) g_signal_handlers_disconnect_by_data (pick->adjustment, pick);
  g_clear_object (&pick->adjustment); g_clear_pointer (&pick->bound_rows, g_ptr_array_unref);
  g_clear_object (&pick->store); g_clear_object (&pick->filter);
  spotifygtk_native_track_free (pick->track);
  if (pick->window) g_object_remove_weak_pointer (G_OBJECT (pick->window), (gpointer *) &pick->window);
  g_free (pick->query);
  g_free (pick);
}

static void
on_playlist_pick_unmap (GtkWidget *popover, PlaylistPick *pick)
{
  g_clear_handle_id (&pick->art_scan, g_source_remove);
  for (guint i = 0; i < pick->bound_rows->len; i++) {
    SpotifyGtkTrackRow *row = pick->bound_rows->pdata[i];
    spotifygtk_track_row_set_cover_hold (row, TRUE);
    spotifygtk_track_row_release_cover (row);
  }
  (void) popover;
}

static void
pick_dismiss_menu (PlaylistPick *pick)
{
  if (!pick->popover) return;
  GtkWidget *anchor = gtk_widget_get_parent (GTK_WIDGET (pick->popover));
  if (!anchor) return;
  GtkPopover *menu = spotifygtk_context_menu_get_popover (anchor);
  if (menu) gtk_popover_popdown (menu);
}

static void
pick_update_empty (GListModel *model, guint position, guint removed, guint added, gpointer data)
{
  PlaylistPick *pick = data;
  gboolean empty = g_list_model_get_n_items (model) == 0;
  gtk_widget_set_visible (GTK_WIDGET (pick->empty), empty);
  gtk_label_set_text (pick->empty, pick->loading ? "Loading playlists…" :
    pick->query && *pick->query ? "No playlists match your search." : "No editable playlists yet.");
  (void) position; (void) removed; (void) added;
}

static gboolean
pick_item_writable (PlaylistPick *pick, SpotifyGtkTrackItem *item)
{
  const gchar *uri = spotifygtk_track_item_get_uri (item);
  return g_str_has_prefix (uri, "local:playlist:") ||
         g_str_has_prefix (pick->track->uri, "local:") ||
         g_object_get_data (G_OBJECT (item), "picker-writable") != NULL;
}

static gboolean
pick_matches (gpointer item, gpointer data)
{
  PlaylistPick *pick = data;
  const SpotifyNativeTrack *track = spotifygtk_track_item_get_track (item);
  if (g_object_get_data (G_OBJECT (item), "picker-resolved") && !pick_item_writable (pick, item))
    return FALSE;
  if (!pick->query || !*pick->query) return TRUE;
  g_autofree gchar *name = g_utf8_casefold (track->name ?: "", -1);
  return strstr (name, pick->query) != NULL;
}

static void
pick_queue_details (PlaylistPick *pick, SpotifyGtkTrackItem *item)
{
  const gchar *uri = spotifygtk_track_item_get_uri (item);
  if (!g_str_has_prefix (uri, "spotify:playlist:"))
    return;
  gint64 *updated = g_object_get_data (G_OBJECT (item), "picker-updated");
  if (updated && g_get_monotonic_time () - *updated < 5 * G_TIME_SPAN_MINUTE)
    return;
  gint64 now = g_get_monotonic_time ();
  gint64 *attempted = g_object_get_data (G_OBJECT (item), "picker-attempted");
  if (attempted && now - *attempted < 5 * G_TIME_SPAN_SECOND)
    return;
  if (g_hash_table_add (pick->resolving, g_strdup (uri)))
    {
      gint64 *time = g_new (gint64, 1);
      *time = now;
      g_object_set_data_full (G_OBJECT (item), "picker-attempted", time,
                              g_free);
      g_queue_push_tail (&pick->pending, g_strdup (uri));
    }
}

static void
pick_search_changed (GtkSearchEntry *entry, gpointer data)
{
  PlaylistPick *pick = data;
  pick_clear_queued (pick);
  g_free (pick->query);
  pick->query = g_utf8_casefold (gtk_editable_get_text (GTK_EDITABLE (entry)), -1);
  gtk_filter_changed (GTK_FILTER (pick->filter), GTK_FILTER_CHANGE_DIFFERENT);
  /* Searching must include names outside the viewport, but never decode
   * their artwork. Metadata requests share the same four-request budget. */
  if (pick->query && *pick->query)
    for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (pick->store)); i++) {
      g_autoptr(SpotifyGtkTrackItem) item = g_list_model_get_item (G_LIST_MODEL (pick->store), i);
      pick_queue_details (pick, item);
    }
  playlist_pick_pump (pick);
  pick_schedule_artwork (NULL, pick);
}

static PlaylistPickAdd *
playlist_pick_add_new (PlaylistPick *pick, const gchar *uri)
{
  PlaylistPickAdd *add = g_new0 (PlaylistPickAdd, 1);
  g_weak_ref_init (&add->popover, pick->popover);
  g_weak_ref_init (&add->window, pick->window);
  add->playlist_uri = g_strdup (uri);
  add->track = spotifygtk_native_track_copy (pick->track);
  /* A source device-playlist position is not part of the server append. */
  add->track->device_index = 0;
  add->account_generation = pick->account_generation;
  return add;
}

static void
unconfirmed_add (SpotifyGtkNativeWindow *self, const gchar *uri)
{
  g_object_set_data_full (G_OBJECT (self->feedback->action), "check-playlist",
                          g_strdup (uri), g_free);
  g_object_set_data (G_OBJECT (self->feedback->action), "check-generation",
                     GUINT_TO_POINTER (self->account_generation));
  notice_show (self->feedback, NOTICE_WARNING, NULL, "Song may already be in the playlist",
               "Spotify didn’t confirm the change. Check the playlist before adding it again.",
               "Check playlist");
}

static void
on_playlist_pick_add_done (gboolean ok, gint32 status, gpointer data)
{
  PlaylistPickAdd *add = data;
  g_autoptr(SpotifyGtkNativeWindow) window = g_weak_ref_get (&add->window);
  g_autoptr(GtkPopover) popover = g_weak_ref_get (&add->popover);
  PlaylistPick *pick = popover ? g_object_get_data (G_OBJECT (popover), "pick") : NULL;
  g_message ("playlist: add song %s (status %d)", ok ? "succeeded" : "failed", status);
  /* The write remains real even if its menu has already been dismissed. */
  if (ok) {
    spotifygtk_catalog_context_invalidate (add->playlist_uri);
    if (window && window->account_generation == add->account_generation) {
      note_local_write (window);
      refresh_playlist_search (window, add->playlist_uri);
      spotifygtk_context_page_playlist_track_added (
          window->context_page, add->playlist_uri, add->track);
    }
  }
  if (!ok && window && window->account_generation == add->account_generation &&
      (status == 403 || status == 404))
    playlist_picker_identity (window, add->playlist_uri, NULL, NULL, 0);
  gboolean uncertain = !ok && spotifygtk_playlist_write_uncertain (status);
  if (window && window->account_generation == add->account_generation) {
    if (uncertain) unconfirmed_add (window, add->playlist_uri);
    else if (ok)
      notice_show (window->feedback, NOTICE_SUCCESS, NULL, "Song added to playlist", NULL, NULL);
    else
      notice_show (window->feedback, NOTICE_ERROR, NULL, "Song not added",
                   status == 403 ? "You don’t have permission to edit this playlist."
                                 : "Check the playlist and your connection.", NULL);
  }
  if (pick && pick->window) {
    pick->adding = FALSE;
    gtk_widget_set_sensitive (GTK_WIDGET (pick->view), TRUE);
    gtk_widget_set_sensitive (GTK_WIDGET (pick->search), TRUE);
    gtk_widget_set_visible (GTK_WIDGET (pick->status), FALSE);
    if (ok || uncertain || add->account_generation != pick->window->account_generation)
      pick_dismiss_menu (pick);
    else {
      gtk_label_set_text (pick->status, status == 403 ? "Playlist is read-only." : "Song not added.");
      gtk_widget_set_visible (GTK_WIDGET (pick->status), TRUE);
    }
  }
  g_weak_ref_clear (&add->popover);
  g_weak_ref_clear (&add->window);
  g_free (add->playlist_uri);
  spotifygtk_native_track_free (add->track);
  g_free (add);
}

static void
pick_add_track (PlaylistPick *pick, SpotifyGtkTrackItem *item)
{
  if (pick->adding || !pick_item_writable (pick, item)) return;
  const SpotifyNativeTrack *destination = spotifygtk_track_item_get_track (item);
  if (!pick->window || pick->account_generation != pick->window->account_generation) return;
  const gchar *uri = destination->uri;
  if (g_str_has_prefix (uri, "local:playlist:") || g_str_has_prefix (pick->track->uri, "local:track:")) {
    if (!spotifygtk_device_playlists_add (pick->window->device_playlists, uri, pick->track)) {
      gtk_label_set_text (pick->status, "Could not add this song to the device playlist.");
      gtk_widget_set_visible (GTK_WIDGET (pick->status), TRUE); return;
    }
    if (g_str_has_prefix (uri, "spotify:playlist:"))
      spotifygtk_device_playlists_set_overlay_name (pick->window->device_playlists, uri, destination->name);
    refresh_playlist_search (pick->window, uri);
    pick->window->playlists_loaded = FALSE;
    notice_show (pick->window->feedback, NOTICE_SUCCESS, NULL, "Song added to playlist", NULL, NULL);
  } else {
    SpotifyMercury *mercury = spotifygtk_native_session_get_mercury (pick->window->session);
    if (!mercury) {
      gtk_label_set_text (pick->status, "Reconnect to Spotify to add this song.");
      gtk_widget_set_visible (GTK_WIDGET (pick->status), TRUE);
      return;
    }
    const gchar *tracks[] = { pick->track->uri };
    pick->adding = TRUE;
    gtk_widget_set_sensitive (GTK_WIDGET (pick->view), FALSE);
    gtk_widget_set_sensitive (GTK_WIDGET (pick->search), FALSE);
    gtk_label_set_text (pick->status, "Adding song…");
    gtk_widget_set_visible (GTK_WIDGET (pick->status), TRUE);
    spotifygtk_playlist_add_tracks (mercury, uri, tracks, 1,
                                    on_playlist_pick_add_done,
                                    playlist_pick_add_new (pick, uri));
    return;
  }
  pick_dismiss_menu (pick);
}

static void
pick_activate (GtkListView *view, guint position, gpointer data)
{
  PlaylistPick *pick = data;
  g_autoptr(SpotifyGtkTrackItem) item = g_list_model_get_item (G_LIST_MODEL (gtk_list_view_get_model (view)), position);
  if (item) pick_add_track (pick, item);
}

static gboolean
pick_scan_artwork (gpointer data)
{
  PlaylistPick *pick = data; pick->art_scan = 0;
  if (!pick->popover || !gtk_widget_get_mapped (GTK_WIDGET (pick->popover))) return G_SOURCE_REMOVE;
  for (guint i = 0; i < pick->bound_rows->len; i++) {
    SpotifyGtkTrackRow *row = pick->bound_rows->pdata[i];
    graphene_rect_t bounds;
    gboolean within_prefetch = gtk_widget_get_mapped (GTK_WIDGET (row)) &&
      gtk_widget_compute_bounds (GTK_WIDGET (row), GTK_WIDGET (pick->scroller), &bounds) &&
      bounds.origin.y + bounds.size.height > -80 &&
      bounds.origin.y < gtk_widget_get_height (GTK_WIDGET (pick->scroller)) + 80;
    spotifygtk_track_row_set_cover_hold (row, !within_prefetch);
    if (!within_prefetch) { spotifygtk_track_row_release_cover (row); continue; }
    spotifygtk_track_row_retry_cover (row);
    SpotifyGtkTrackItem *item = g_object_get_data (G_OBJECT (row), "picker-item");
    if (item) pick_queue_details (pick, item);
  }
  playlist_pick_pump (pick);
  return G_SOURCE_REMOVE;
}
static void
pick_schedule_artwork (gpointer source, gpointer data)
{
  PlaylistPick *pick = data;
  if (pick->popover && gtk_widget_get_mapped (GTK_WIDGET (pick->popover)) && !pick->art_scan)
    pick->art_scan = g_timeout_add (32, pick_scan_artwork, pick);
  (void) source;
}

static void
pick_factory_setup (GtkListItemFactory *factory, GtkListItem *item, gpointer data)
{
  SpotifyGtkTrackRow *row = spotifygtk_track_row_new ();
  spotifygtk_track_row_set_like_visible (row, FALSE);
  spotifygtk_track_row_set_show_album (row, FALSE);
  spotifygtk_track_row_set_show_cover (row, TRUE);
  spotifygtk_track_row_set_cover_hold (row, TRUE);
  g_signal_connect (row, "map", G_CALLBACK (pick_schedule_artwork), data);
  g_signal_connect (row, "unmap", G_CALLBACK (pick_schedule_artwork), data);
  spotifygtk_track_row_hide_action (row);
  gtk_list_item_set_child (item, GTK_WIDGET (row));
  gtk_list_item_set_selectable (item, FALSE);
  (void) factory;
}

static void
pick_factory_bind (GtkListItemFactory *factory, GtkListItem *item, gpointer data)
{
  PlaylistPick *pick = data;
  SpotifyGtkTrackItem *model = gtk_list_item_get_item (item);
  SpotifyGtkTrackRow *row = SPOTIFYGTK_TRACK_ROW (gtk_list_item_get_child (item));
  const SpotifyNativeTrack *track = spotifygtk_track_item_get_track (model);
  spotifygtk_track_row_set_cover_hold (row, TRUE);
  spotifygtk_track_row_set_native_track (row, track, 0);
  gtk_widget_set_sensitive (GTK_WIDGET (row), pick_item_writable (pick, model));
  g_object_set_data_full (G_OBJECT (row), "picker-item", g_object_ref (model), g_object_unref);
  if (!g_ptr_array_find (pick->bound_rows, row, NULL)) g_ptr_array_add (pick->bound_rows, row);
  pick_schedule_artwork (NULL, pick);
  (void) factory;
}

static void
pick_factory_unbind (GtkListItemFactory *factory, GtkListItem *item, gpointer data)
{
  SpotifyGtkTrackRow *row = SPOTIFYGTK_TRACK_ROW (gtk_list_item_get_child (item));
  PlaylistPick *pick = data;
  g_ptr_array_remove_fast (pick->bound_rows, row);
  spotifygtk_track_row_release_cover (row);
  g_object_set_data (G_OBJECT (row), "picker-item", NULL);
  (void) factory; (void) data;
}

/* access: -1 preserves cached permissions, 0 clears them, 1 denies, 2 allows.
 */
static void
playlist_picker_identity (SpotifyGtkNativeWindow *self, const gchar *uri,
                          const gchar *name, const gchar *cover, gint access)
{
  PlaylistPick *pick = self->playlist_picker;
  if (!pick || pick->account_generation != self->account_generation)
    return;
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (pick->store));
       i++)
    {
      g_autoptr (SpotifyGtkTrackItem) old
          = g_list_model_get_item (G_LIST_MODEL (pick->store), i);
      const SpotifyNativeTrack *before = spotifygtk_track_item_get_track (old);
      if (g_strcmp0 (uri, before->uri))
        continue;
      gboolean was_known
          = g_object_get_data (G_OBJECT (old), "picker-resolved") != NULL;
      gboolean was_writable
          = g_object_get_data (G_OBJECT (old), "picker-writable") != NULL;
      gboolean known = access < 0 ? was_known : access > 0;
      gboolean writable = access < 0 ? was_writable : access == 2;
      SpotifyNativeTrack card = *before;
      card.name = (gchar *)(name ?: before->name);
      card.cover_id = (gchar *)(cover ?: before->cover_id);
      gboolean changed = known != was_known || writable != was_writable
                         || g_strcmp0 (card.name, before->name)
                         || g_strcmp0 (card.cover_id, before->cover_id);
      g_autoptr (SpotifyGtkTrackItem) item
          = changed ? spotifygtk_track_item_new (&card, 0)
                    : g_object_ref (old);
      g_object_set_data (G_OBJECT (item), "picker-resolved",
                         GINT_TO_POINTER (known));
      g_object_set_data (G_OBJECT (item), "picker-writable",
                         GINT_TO_POINTER (writable));
      gint64 *previous = g_object_get_data (G_OBJECT (old), "picker-updated");
      gint64 value = access > 0               ? g_get_monotonic_time ()
                     : access < 0 && previous ? *previous
                                              : 0;
      gint64 *updated = g_new (gint64, 1);
      *updated = value;
      g_object_set_data_full (G_OBJECT (item), "picker-updated", updated,
                              g_free);
      if (changed)
        {
          gpointer items[] = { item };
          g_list_store_splice (pick->store, i, 1, items, 1);
        }
      if (access == 0)
        pick_queue_details (pick, item);
      return;
    }
}

static void
pick_head_loaded (MercuryResponse *response, gpointer data)
{
  PlaylistPickRead *read = data;
  g_autoptr(SpotifyGtkNativeWindow) window = g_weak_ref_get (&read->window);
  PlaylistPick *pick = window ? window->playlist_picker : NULL;
  if (pick && read->account_generation == window->account_generation &&
      pick->account_generation == window->account_generation) {
    g_hash_table_remove (pick->resolving, read->uri);
    if (pick->active) pick->active--;
    if (read->root_revision == pick->root_revision && response && response->status_code >= 200 && response->status_code < 300 && response->parts && response->parts->len) {
      gsize len; const guint8 *bytes = g_bytes_get_data (response->parts->pdata[0], &len);
      g_autofree gchar *name = NULL, *cover = NULL;
      spotifygtk_playlist_parse_identity (bytes, len, &name, &cover);
      g_autofree gchar *username = spotifygtk_native_session_dup_username (pick->window->session);
      gboolean writable = spotifygtk_playlist_can_edit_items (bytes, len, username);
      playlist_picker_identity (window, read->uri, name, cover, writable ? 2 : 1);
      if (name) spotifygtk_catalog_card_put (read->uri, name, cover, spotifygtk_catalog_cache_epoch ());
    }
    playlist_pick_pump (pick);
    pick_schedule_artwork (NULL, pick);
  }
  g_weak_ref_clear (&read->window); g_free (read->uri); g_free (read);
}

static void
playlist_pick_pump (PlaylistPick *pick)
{
  if (!pick->window || !pick->popover || !gtk_widget_get_mapped (GTK_WIDGET (pick->popover)) ||
      pick->account_generation != pick->window->account_generation ||
      g_queue_is_empty (&pick->pending)) return;
  SpotifyMercury *mercury = spotifygtk_native_session_get_mercury (pick->window->session);
  while (mercury && pick->active < 4 && !g_queue_is_empty (&pick->pending)) {
    PlaylistPickRead *read = g_new0 (PlaylistPickRead, 1);
    read->uri = g_queue_pop_head (&pick->pending);
    g_weak_ref_init (&read->window, pick->window);
    read->account_generation = pick->account_generation;
    read->root_revision = pick->root_revision;
    g_autofree gchar *head = g_strdup_printf ("hm://playlist/v2/playlist/%s?from=0&length=0",
      read->uri + strlen ("spotify:playlist:"));
    pick->active++;
    spotifygtk_mercury_request (mercury, MERCURY_METHOD_GET, head, NULL, pick_head_loaded, read);
  }
}

static GHashTable *
pick_existing_items (PlaylistPick *pick)
{
  GHashTable *items = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                             g_object_unref);
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (pick->store));
       i++)
    {
      SpotifyGtkTrackItem *item
          = g_list_model_get_item (G_LIST_MODEL (pick->store), i);
      g_hash_table_insert (
          items, g_strdup (spotifygtk_track_item_get_uri (item)), item);
    }
  return items;
}

static void
pick_clear_queued (PlaylistPick *pick)
{
  if (g_queue_is_empty (&pick->pending)) return;
  g_autoptr(GHashTable) items = pick_existing_items (pick);
  gchar *uri;
  while ((uri = g_queue_pop_head (&pick->pending))) {
    g_hash_table_remove (pick->resolving, uri);
    SpotifyGtkTrackItem *item = g_hash_table_lookup (items, uri);
    if (item) g_object_set_data (G_OBJECT (item), "picker-attempted", NULL);
    g_free (uri);
  }
}

static SpotifyGtkTrackItem *
pick_cached_item (GHashTable *existing, const gchar *uri, const gchar *name,
                  const gchar *cover, gboolean local)
{
  SpotifyGtkTrackItem *old = g_hash_table_lookup (existing, uri);
  const SpotifyNativeTrack *before
      = old ? spotifygtk_track_item_get_track (old) : NULL;
  if (before
      && (!local
          || (g_strcmp0 (before->name, name) == 0
              && g_strcmp0 (before->cover_id, cover) == 0)))
    return g_object_ref (old);
  SpotifyNativeTrack card
      = { .uri = (gchar *)uri,
          .name = (gchar *)(name ?: "Playlist"),
          .artists = local ? "On this device" : "Spotify playlist",
          .cover_id = (gchar *)cover };
  SpotifyGtkTrackItem *item = spotifygtk_track_item_new (&card, 0);
  if (local)
    g_object_set_data (G_OBJECT (item), "picker-writable",
                       GINT_TO_POINTER (1));
  return item;
}

static void
pick_append_locals (PlaylistPick *pick, GPtrArray *items, GHashTable *existing)
{
  g_autoptr (GPtrArray) local
      = spotifygtk_device_playlists_list (pick->window->device_playlists);
  for (guint i = 0; i < local->len; i++)
    {
      SpotifyGtkDevicePlaylistInfo *info = local->pdata[i];
      if (!info->overlay)
        g_ptr_array_add (items,
                         pick_cached_item (existing, info->uri, info->name,
                                           info->cover_id, TRUE));
    }
}

static void
pick_reconcile_items (PlaylistPick *pick, GPtrArray *items)
{
  guint old_count = g_list_model_get_n_items (G_LIST_MODEL (pick->store));
  guint prefix = 0, suffix = 0;
  while (prefix < MIN (old_count, items->len))
    {
      g_autoptr (GObject) old
          = g_list_model_get_item (G_LIST_MODEL (pick->store), prefix);
      if (old != items->pdata[prefix])
        break;
      prefix++;
    }
  while (suffix < MIN (old_count, items->len) - prefix)
    {
      g_autoptr (GObject) old = g_list_model_get_item (
          G_LIST_MODEL (pick->store), old_count - suffix - 1);
      if (old != items->pdata[items->len - suffix - 1])
        break;
      suffix++;
    }
  if (old_count != items->len || prefix + suffix != old_count)
    g_list_store_splice (pick->store, prefix, old_count - prefix - suffix,
                         items->len > prefix ? items->pdata + prefix : NULL,
                         items->len - prefix - suffix);
}

static void
playlist_picker_seed (SpotifyGtkNativeWindow *self,
                      SpotifyPlaylistEntry *entries, guint count)
{
  PlaylistPick *pick = self->playlist_picker;
  if (!pick || pick->account_generation != self->account_generation)
    return;
  g_autoptr (GHashTable) existing = pick_existing_items (pick);
  g_autoptr (GPtrArray) items
      = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr (GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);
  pick_append_locals (pick, items, existing);
  for (guint i = 0; i < count; i++)
    {
      const gchar *uri = entries[i].uri;
      if (!uri || !g_str_has_prefix (uri, "spotify:playlist:")
          || !g_hash_table_add (seen, (gpointer)uri))
        continue;
      g_autofree gchar *name = NULL, *cover = NULL;
      if (!g_hash_table_contains (existing, uri))
        spotifygtk_catalog_card_get (uri, &name, &cover);
      g_ptr_array_add (items, pick_cached_item (existing, uri,
                                                name ?: entries[i].name, cover,
                                                FALSE));
    }
  for (GList *node = pick->pending.head; node;)
    {
      GList *next = node->next;
      if (!g_hash_table_contains (seen, node->data))
        {
          g_hash_table_remove (pick->resolving, node->data);
          g_free (node->data);
          g_queue_delete_link (&pick->pending, node);
        }
      node = next;
    }
  pick_reconcile_items (pick, items);
  pick->loaded = TRUE;
  pick->loaded_at = g_get_monotonic_time ();
  if (pick->query && *pick->query)
    pick_search_changed (pick->search, pick);
  pick_schedule_artwork (NULL, pick);
}

static void
playlist_picker_invalidate (SpotifyGtkNativeWindow *self)
{
  PlaylistPick *pick = self->playlist_picker;
  if (!pick)
    return;
  pick->loaded = FALSE;
  pick->root_attempted = 0;
  pick->root_revision++;
}

static void
on_playlists_listed (gboolean ok, gint32 status, SpotifyPlaylistEntry *entries,
                     guint count, gpointer data)
{
  PlaylistPickRead *read = data;
  g_autoptr (SpotifyGtkNativeWindow) window = g_weak_ref_get (&read->window);
  PlaylistPick *pick = window ? window->playlist_picker : NULL;
  if (pick && read->account_generation == window->account_generation
      && pick->account_generation == window->account_generation)
    {
      pick->loading = FALSE;
      if (read->root_revision == pick->root_revision)
        {
          if (ok)
            playlist_picker_seed (window, entries, count);
          else
            g_message ("playlist picker: rootlist refresh failed (status %d)",
                       status);
        }
      else if (pick->popover && gtk_widget_get_mapped (GTK_WIDGET (pick->popover)))
        on_playlist_pick_map (GTK_WIDGET (pick->popover), pick);
      pick_update_empty (G_LIST_MODEL (gtk_list_view_get_model (pick->view)),
                         0, 0, 0, pick);
    }
  g_weak_ref_clear (&read->window);
  g_free (read);
}

static void
pick_sync_locals (PlaylistPick *pick)
{
  g_autoptr (GHashTable) existing = pick_existing_items (pick);
  g_autoptr (GPtrArray) items
      = g_ptr_array_new_with_free_func (g_object_unref);
  pick_append_locals (pick, items, existing);
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (pick->store));
       i++)
    {
      g_autoptr (SpotifyGtkTrackItem) item
          = g_list_model_get_item (G_LIST_MODEL (pick->store), i);
      if (g_str_has_prefix (spotifygtk_track_item_get_uri (item),
                            "spotify:playlist:"))
        g_ptr_array_add (items, g_object_ref (item));
    }
  pick_reconcile_items (pick, items);
}

static void
on_playlist_pick_map (GtkWidget *popover, PlaylistPick *pick)
{
  if (!pick->window)
    return;
  pick_sync_locals (pick);
  /* Hidden read-only entries also need a freshness check so a newly granted
   * editor permission does not leave them hidden for the rest of the session. */
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (pick->store)); i++) {
    g_autoptr(SpotifyGtkTrackItem) item = g_list_model_get_item (G_LIST_MODEL (pick->store), i);
    if (g_object_get_data (G_OBJECT (item), "picker-resolved") &&
        !g_object_get_data (G_OBJECT (item), "picker-writable"))
      pick_queue_details (pick, item);
  }
  playlist_pick_pump (pick);
  pick_schedule_artwork (popover, pick);
  gint64 now = g_get_monotonic_time ();
  if (pick->loading
      || (pick->loaded && now - pick->loaded_at < 5 * G_TIME_SPAN_MINUTE)
      || (pick->root_attempted
          && now - pick->root_attempted < 5 * G_TIME_SPAN_SECOND))
    return;
  SpotifyMercury *mercury
      = spotifygtk_native_session_get_mercury (pick->window->session);
  g_autofree gchar *user
      = spotifygtk_native_session_dup_username (pick->window->session);
  if (mercury && user)
    {
      pick->loading = TRUE;
      pick->root_attempted = now;
      PlaylistPickRead *read = g_new0 (PlaylistPickRead, 1);
      g_weak_ref_init (&read->window, pick->window);
      read->account_generation = pick->account_generation;
      read->root_revision = pick->root_revision;
      spotifygtk_playlist_list (mercury, user, on_playlists_listed, read);
    }
  pick_update_empty (G_LIST_MODEL (gtk_list_view_get_model (pick->view)), 0, 0,
                     0, pick);
}

static void
pick_attach (PlaylistPick *pick, GtkPopover *popover)
{
  if (pick->popover)
    {
      g_signal_handlers_disconnect_by_data (pick->popover, pick);
      g_object_set_data (G_OBJECT (pick->popover), "pick", NULL);
      gtk_popover_set_child (pick->popover, NULL);
      g_object_remove_weak_pointer (G_OBJECT (pick->popover),
                                    (gpointer *)&pick->popover);
    }
  pick->popover = popover;
  g_object_add_weak_pointer (G_OBJECT (popover), (gpointer *)&pick->popover);
  gtk_popover_set_child (popover, pick->box);
  g_object_set_data (G_OBJECT (popover), "pick", pick);
  g_signal_connect (popover, "map", G_CALLBACK (on_playlist_pick_map), pick);
  g_signal_connect (popover, "unmap", G_CALLBACK (on_playlist_pick_unmap),
                    pick);
}

static void
pick_create (GtkButton *button, gpointer data)
{
  PlaylistPick *pick = data;
  if (!pick->window || pick->account_generation != pick->window->account_generation) return;
  g_autoptr(SpotifyGtkNativeWindow) window = g_object_ref (pick->window);
  SpotifyNativeTrack *track = spotifygtk_native_track_copy (pick->track);
  pick_dismiss_menu (pick);
  show_playlist_create_dialog_for_track (window, track);
  spotifygtk_native_track_free (track);
  (void) button;
}

static void
on_list_add_to_playlist (SpotifyGtkTrackList *list, SpotifyNativeTrack *track,
                         GtkPopover *popover, SpotifyGtkNativeWindow *self)
{
  enum {
    PICKER_WIDTH = 224,
    PICKER_INSET = 4,
    PICKER_SCROLLBAR_INSET = 8,
    PICKER_SCROLLBAR_WIDTH = 8,
    PICKER_LIST_HEIGHT = 208
  };
  if (!track || !track->uri) return;
  if (self->playlist_picker && self->playlist_picker->account_generation != self->account_generation)
    g_clear_pointer (&self->playlist_picker, playlist_pick_free);
  if (self->playlist_picker) {
    PlaylistPick *cached = self->playlist_picker;
    pick_clear_queued (cached);
    spotifygtk_native_track_free (cached->track);
    cached->track = spotifygtk_native_track_copy (track);
    cached->adding = FALSE;
    gtk_widget_set_sensitive (GTK_WIDGET (cached->view), TRUE);
    gtk_widget_set_sensitive (GTK_WIDGET (cached->search), TRUE);
    gtk_widget_set_visible (GTK_WIDGET (cached->status), FALSE);
    g_clear_pointer (&cached->query, g_free);
    gtk_editable_set_text (GTK_EDITABLE (cached->search), "");
    gtk_filter_changed (GTK_FILTER (cached->filter), GTK_FILTER_CHANGE_DIFFERENT);
    for (guint i = 0; i < cached->bound_rows->len; i++) {
      GtkWidget *row = cached->bound_rows->pdata[i];
      SpotifyGtkTrackItem *item = g_object_get_data (G_OBJECT (row), "picker-item");
      if (item) gtk_widget_set_sensitive (row, pick_item_writable (cached, item));
    }
    pick_attach (cached, popover);
    return;
  }
  PlaylistPick *pick = g_new0 (PlaylistPick, 1);
  self->playlist_picker = pick;
  pick->resolving = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  pick->window = self;
  g_object_add_weak_pointer (G_OBJECT (self), (gpointer *) &pick->window);
  pick->track = spotifygtk_native_track_copy (track);
  pick->account_generation = self->account_generation;
  pick->bound_rows = g_ptr_array_new ();
  pick->store = g_list_store_new (SPOTIFYGTK_TYPE_TRACK_ITEM);
  pick->filter = gtk_custom_filter_new (pick_matches, pick, NULL);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  pick->box = g_object_ref_sink (box);
  gtk_widget_add_css_class (box, "playlist-picker");
  gtk_widget_set_size_request (box, PICKER_WIDTH, -1);
  GtkWidget *create = gtk_button_new ();
  gtk_widget_add_css_class (create, "playlist-picker-create");
  gtk_widget_set_margin_top (create, 8);
  gtk_widget_set_margin_start (create, PICKER_INSET);
  gtk_widget_set_margin_end (create, PICKER_SCROLLBAR_INSET + PICKER_SCROLLBAR_WIDTH);
  gtk_button_set_has_frame (GTK_BUTTON (create), FALSE);
  GtkWidget *create_content = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign (create_content, GTK_ALIGN_START);
  gtk_widget_set_valign (create_content, GTK_ALIGN_CENTER);
  GtkWidget *plus = gtk_image_new_from_icon_name ("spotifygtk-add-circle-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (plus), 18);
  gtk_widget_set_valign (plus, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (create_content), plus);
  gtk_box_append (GTK_BOX (create_content), gtk_label_new ("New Playlist"));
  gtk_button_set_child (GTK_BUTTON (create), create_content);
  g_signal_connect (create, "clicked", G_CALLBACK (pick_create), pick);
  gtk_box_append (GTK_BOX (box), create);
  GtkWidget *separator = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_set_margin_start (separator, PICKER_INSET);
  gtk_widget_set_margin_end (separator, PICKER_SCROLLBAR_INSET + PICKER_SCROLLBAR_WIDTH);
  gtk_box_append (GTK_BOX (box), separator);

  GtkWidget *layout = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  PlaylistPickerList *destinations = g_object_new (playlist_picker_list_get_type (), NULL);
  gtk_widget_set_hexpand (GTK_WIDGET (destinations), TRUE);
  gtk_widget_set_margin_start (GTK_WIDGET (destinations), PICKER_INSET);
  gtk_box_append (GTK_BOX (layout), GTK_WIDGET (destinations));
  pick->search = GTK_SEARCH_ENTRY (gtk_search_entry_new ());
  gtk_search_entry_set_placeholder_text (pick->search, "Search playlists");
  gtk_editable_set_width_chars (GTK_EDITABLE (pick->search), 12);
  gtk_editable_set_max_width_chars (GTK_EDITABLE (pick->search), 12);
  gtk_widget_set_margin_bottom (GTK_WIDGET (pick->search), 4);
  g_signal_connect (pick->search, "search-changed", G_CALLBACK (pick_search_changed), pick);
  gtk_box_append (GTK_BOX (destinations), GTK_WIDGET (pick->search));

  pick->empty = GTK_LABEL (gtk_label_new ("No editable playlists yet."));
  pick->status = GTK_LABEL (gtk_label_new (NULL));
  GtkLabel *messages[] = { pick->empty, pick->status };
  for (guint i = 0; i < G_N_ELEMENTS (messages); i++) {
    gtk_label_set_wrap (messages[i], TRUE);
    gtk_widget_add_css_class (GTK_WIDGET (messages[i]), "dim-text");
    gtk_widget_set_visible (GTK_WIDGET (messages[i]), FALSE);
    gtk_box_append (GTK_BOX (destinations), GTK_WIDGET (messages[i]));
  }

  GtkFilterListModel *filtered = gtk_filter_list_model_new (
    G_LIST_MODEL (g_object_ref (pick->store)), GTK_FILTER (g_object_ref (pick->filter)));
  g_signal_connect (filtered, "items-changed", G_CALLBACK (pick_update_empty), pick);
  GtkNoSelection *selection = gtk_no_selection_new (G_LIST_MODEL (filtered));
  GtkListItemFactory *factory = gtk_signal_list_item_factory_new ();
  g_signal_connect (factory, "setup", G_CALLBACK (pick_factory_setup), pick);
  g_signal_connect (factory, "bind", G_CALLBACK (pick_factory_bind), pick);
  g_signal_connect (factory, "unbind", G_CALLBACK (pick_factory_unbind), pick);
  pick->view = GTK_LIST_VIEW (gtk_list_view_new (GTK_SELECTION_MODEL (selection), factory));
  gtk_widget_add_css_class (GTK_WIDGET (pick->view), "track-listview");
  gtk_widget_add_css_class (GTK_WIDGET (pick->view), "playlist-picker-list");
  gtk_list_view_set_single_click_activate (pick->view, TRUE);
  g_signal_connect (pick->view, "activate", G_CALLBACK (pick_activate), pick);

  GtkWidget *scroller = spotifygtk_smooth_scroll_new (GTK_ORIENTATION_VERTICAL);
  gtk_widget_add_css_class (scroller, "glass-scroller");
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroller), GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
  gtk_scrolled_window_set_min_content_height (GTK_SCROLLED_WINDOW (scroller), PICKER_LIST_HEIGHT);
  pick->scroller = destinations->scroller = GTK_SCROLLED_WINDOW (scroller);
  pick->adjustment = g_object_ref (gtk_scrolled_window_get_vadjustment (pick->scroller));
  g_signal_connect (pick->adjustment, "value-changed", G_CALLBACK (pick_schedule_artwork), pick);
  g_signal_connect (pick->adjustment, "changed", G_CALLBACK (pick_schedule_artwork), pick);
  gtk_scrolled_window_set_child (pick->scroller, GTK_WIDGET (pick->view));
  /* The glass helper replays rows above the viewport. Clip the viewport's
   * picking bounds separately so those rows cannot take clicks on Search. */
  GtkWidget *viewport = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_overflow (viewport, GTK_OVERFLOW_HIDDEN);
  gtk_box_append (GTK_BOX (viewport), scroller);
  gtk_box_append (GTK_BOX (destinations), viewport);

  GtkWidget *scrollbar = gtk_scrollbar_new (GTK_ORIENTATION_VERTICAL, pick->adjustment);
  spotifygtk_smooth_scroll_bind_bar (pick->scroller, GTK_SCROLLBAR (scrollbar));
  gtk_widget_add_css_class (scrollbar, "search-page-scrollbar");
  gtk_widget_set_valign (scrollbar, GTK_ALIGN_END);
  gtk_widget_set_margin_end (scrollbar, PICKER_SCROLLBAR_INSET);
  gtk_widget_set_size_request (scrollbar, PICKER_SCROLLBAR_WIDTH, PICKER_LIST_HEIGHT);
  gtk_box_append (GTK_BOX (layout), scrollbar);
  gtk_box_append (GTK_BOX (box), layout);

  pick_attach (pick, popover);
  (void) list;
}

typedef struct {
  gchar *uri;
  GPtrArray *tracks;
} QueueAddition;

static void
queue_addition_free (gpointer data)
{
  QueueAddition *add = data;
  g_free (add->uri);
  g_clear_pointer (&add->tracks, g_ptr_array_unref);
  g_free (add);
}

static void
cancel_queue_reads (SpotifyGtkNativeWindow *self)
{
  if (self->queue_read) g_cancellable_cancel (self->queue_read);
  g_clear_object (&self->queue_read);
  g_queue_clear_full (&self->queue_additions, queue_addition_free);
}

static void drain_queue_additions (SpotifyGtkNativeWindow *self);

static void
queue_tracks_loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  GWeakRef *owner = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (owner);
  g_weak_ref_clear (owner);
  g_free (owner);
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) tracks = spotifygtk_native_session_load_tracks_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), result, &error);
  if (!self || !self->queue_read ||
      g_task_get_cancellable (G_TASK (result)) != self->queue_read) return;
  g_clear_object (&self->queue_read);
  QueueAddition *add = g_queue_peek_head (&self->queue_additions);
  if (tracks) {
    add->tracks = g_str_has_prefix (add->uri, "spotify:playlist:")
      ? spotifygtk_device_playlists_tracks (self->device_playlists, add->uri, tracks)
      : g_steal_pointer (&tracks);
  } else {
    queue_addition_free (g_queue_pop_head (&self->queue_additions));
    notice_show (self->feedback, NOTICE_ERROR, NULL, "Couldn’t load songs for the queue",
                 "Check the connection and try again.", NULL);
  }
  drain_queue_additions (self);
}

/* Submit each album or playlist as one operation. Later additions must not
 * overtake a slower Spotify read, even when the next item is a local song. */
static void
drain_queue_additions (SpotifyGtkNativeWindow *self)
{
  if (self->queue_read) return;
  guint count = 0;
  while (!g_queue_is_empty (&self->queue_additions)) {
    QueueAddition *add = g_queue_peek_head (&self->queue_additions);
    if (!add->tracks) {
      GWeakRef *owner = g_new0 (GWeakRef, 1);
      g_weak_ref_init (owner, self);
      self->queue_read = g_cancellable_new ();
      spotifygtk_native_session_load_tracks (self->session, add->uri,
          SPOTIFYGTK_SESSION_MAX_TRACKS, self->queue_read, queue_tracks_loaded, owner);
      break;
    }
    g_queue_pop_head (&self->queue_additions);
    guint before = count;
    for (guint i = 0; i < add->tracks->len; i++) {
      SpotifyNativeTrack *track = add->tracks->pdata[i];
      if (!track || !track->uri || !(g_str_has_prefix (track->uri, "local:track:") ||
                                    g_str_has_prefix (track->uri, "spotify:track:"))) continue;
      g_queue_push_tail (self->user_queue, track);
      add->tracks->pdata[i] = NULL; /* transfer ownership to the playback queue */
      count++;
    }
    if (before == count)
      notice_show (self->feedback, NOTICE_INFO, NULL, "No songs to queue",
                   "This selection has no playable tracks.", NULL);
    queue_addition_free (add);
  }
  if (count) {
    refresh_transport_and_queue (self);
    g_autofree gchar *message = g_strdup_printf (count == 1 ? "%u song added to queue"
                                                           : "%u songs added to queue", count);
    notice_show (self->feedback, NOTICE_SUCCESS, NULL, message,
                 self->remote_mode ? "Queued for playback on this device." : NULL, NULL);
  }
}

static void
on_list_add_to_queue (SpotifyGtkTrackList *list, gpointer track_ptr, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  const SpotifyNativeTrack *track = track_ptr;
  if (!track || !track->uri) return;
  QueueAddition *add = g_new0 (QueueAddition, 1);
  add->tracks = g_ptr_array_new_with_free_func ((GDestroyNotify) spotifygtk_native_track_free);
  g_ptr_array_add (add->tracks, spotifygtk_native_track_copy (track));
  g_queue_push_tail (&self->queue_additions, add);
  drain_queue_additions (self);
  (void) list;
}

static void
on_card_add_to_queue (SpotifyGtkAlbumGrid *grid, const gchar *uri, SpotifyGtkNativeWindow *self)
{
  if (!uri) return;
  QueueAddition *add = g_new0 (QueueAddition, 1);
  if (g_str_has_prefix (uri, "local:playlist:")) {
    add->tracks = spotifygtk_device_playlists_tracks (self->device_playlists, uri, NULL);
  } else if (g_str_has_prefix (uri, "local:album:")) {
    SpotifyGtkLocalSnapshot *snapshot = spotifygtk_local_catalog_ref_snapshot ();
    const SpotifyGtkLocalAlbum *album = spotifygtk_local_snapshot_find_album (snapshot, uri);
    add->tracks = g_ptr_array_new_with_free_func ((GDestroyNotify) spotifygtk_native_track_free);
    for (guint i = 0; album && i < album->tracks->len; i++) {
      SpotifyGtkLocalTrack *track = album->tracks->pdata[i];
      g_ptr_array_add (add->tracks, spotifygtk_native_track_copy (track->display));
    }
    spotifygtk_local_snapshot_unref (snapshot);
  } else if (g_str_has_prefix (uri, "spotify:")) {
    if (spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY) {
      g_free (add);
      show_sign_in_banner (self, "Sign in to queue songs from Spotify.");
      return;
    }
    add->uri = g_strdup (uri);
    notice_show (self->feedback, NOTICE_INFO, NULL, "Loading songs for the queue…", NULL, NULL);
  } else {
    g_free (add);
    return;
  }
  g_queue_push_tail (&self->queue_additions, add);
  drain_queue_additions (self);
  (void) grid;
}

static void
on_list_go_to_album (SpotifyGtkTrackList *list, gpointer track_ptr, gpointer user_data)
{
  SpotifyGtkNativeWindow   *self  = user_data;
  const SpotifyNativeTrack *track = track_ptr;
  if (!track || !track->album_uri)
    return;

  navigate_to_context (self, track->album_uri,
                       track->album ? track->album : "Album", "Album");
  (void) list;
}

static void
on_list_go_to_artist (SpotifyGtkTrackList *list, gpointer track_ptr, gpointer user_data)
{
  SpotifyGtkNativeWindow   *self  = user_data;
  const SpotifyNativeTrack *track = track_ptr;
  if (!track || !track->artist_uri)
    return;

  /* `artists` is ", "-joined; show just the primary for the header. */
  g_autofree gchar *primary = NULL;
  if (track->artists && *track->artists) {
    const gchar *sep = strstr (track->artists, ", ");
    primary = sep ? g_strndup (track->artists, sep - track->artists)
                  : g_strdup (track->artists);
  }

  navigate_to_context (self, track->artist_uri,
                       primary ? primary : "Artist", "Artist");
  (void) list;
}

/* An album card was clicked, on any page's shelf or grid. Same destination as
 * the row menu's "Go to Album": the album URI handed to the context page. */
static void
on_panel_context_requested (SpotifyGtkNowPlayingPanel *panel, const gchar *uri,
                            const gchar *title, const gchar *kind, gpointer data)
{
  navigate_to_context (data, uri, title ?: kind, kind);
  (void) panel;
}

static void
on_album_activated (SpotifyGtkAlbumGrid *grid, const gchar *uri,
                    const gchar *name, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (!uri || !*uri)
    return;
  gboolean playlist = g_str_has_prefix (uri, "spotify:playlist:") ||
                      g_str_has_prefix (uri, "local:playlist:");
  const gchar *kind = g_str_has_prefix (uri, "spotify:artist:") ? "Artist" :
                      playlist ? "Playlist" : "Album";
  navigate_to_context (self, uri, name && *name ? name : kind, kind);
  (void) grid;
}

static void
on_artist_card_activated (SpotifyGtkAlbumGrid *grid, const gchar *uri,
                          const gchar *name, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (uri && *uri)
    navigate_to_context (self, uri, name && *name ? name : "Artist", "Artist");
  (void) grid;
}

/* ── Pinning ─────────────────────────────────────────────────────────────
 *
 * The store is the settings file; the sidebar is a view of it. So a toggle
 * writes and then the sidebar is rebuilt from what was written, rather than
 * the two being kept in step by hand and drifting apart.
 */
static void refresh_pinned_sidebar (SpotifyGtkNativeWindow *self);

static void
refresh_pinned_sidebar (SpotifyGtkNativeWindow *self)
{
  if (!self->sidebar)
    return;

  spotifygtk_sidebar_clear_pinned (self->sidebar);

  GPtrArray *pins = spotifygtk_settings_get_pins (spotifygtk_settings_get_default ());
  for (guint i = 0; pins && i < pins->len; i++) {
    const SpotifyGtkPin *p = g_ptr_array_index (pins, i);
    spotifygtk_sidebar_add_pinned (self->sidebar, p->uri, p->name, p->type,
                                   p->cover_id);
  }
}

/* "Album" or "Playlist", from the URI -- the thing being pinned always has
 * one, and it is the only part of a card that is reliably present. */
static const gchar *
pin_type_for_uri (const gchar *uri)
{
  if (!uri)
    return "";
  if (g_str_has_prefix (uri, "spotify:playlist:"))
    return "Playlist";
  if (g_str_has_prefix (uri, "spotify:album:"))
    return "Album";
  if (g_str_has_prefix (uri, "spotify:artist:"))
    return "Artist";
  return "";
}

static gboolean
window_is_pinned (const gchar *uri, gpointer user_data)
{
  (void) user_data;
  return spotifygtk_settings_is_pinned (spotifygtk_settings_get_default (), uri);
}

static void
toggle_pin (SpotifyGtkNativeWindow *self, const gchar *uri, const gchar *name,
            const gchar *cover_id)
{
  SpotifyGtkSettings *st = spotifygtk_settings_get_default ();
  if (!uri || !*uri)
    return;

  if (spotifygtk_settings_is_pinned (st, uri))
    spotifygtk_settings_remove_pin (st, uri);
  else
    spotifygtk_settings_add_pin (st, uri, name, pin_type_for_uri (uri), cover_id);

  refresh_pinned_sidebar (self);
}

/* From the pinned list's own menu, so there is nothing to toggle: the row
 * exists because the thing is pinned. */
static void
on_sidebar_unpin_requested (SpotifyGtkSidebar *sidebar, const gchar *uri,
                            gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) sidebar;
  if (!uri || !*uri)
    return;
  spotifygtk_settings_remove_pin (spotifygtk_settings_get_default (), uri);
  refresh_pinned_sidebar (self);
}

static void
on_album_toggle_pin (SpotifyGtkAlbumGrid *grid, const gchar *uri,
                     const gchar *name, const gchar *cover_id,
                     gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) grid;
  /* Name and art both come from the card itself. Looking the name up here was
   * wrong: display_tracks is keyed by *track* URI, so an album never matched
   * and every pin fell back to showing its URI. */
  toggle_pin (self, uri, name, cover_id);
}

/* The sidebar's own action: pin whatever the content area is showing. Only an
 * album or a playlist -- Liked Songs and Search have nothing to pin. */
static void
on_pin_requested (SpotifyGtkSidebar *sidebar, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) sidebar;

  const gchar *page = gtk_stack_get_visible_child_name (self->page_stack);
  if (g_strcmp0 (page, "context") != 0 || !self->nav_history ||
      self->nav_history->len == 0) {
    g_message ("pin: nothing pinnable on screen");
    return;
  }

  const NavEntry *e = g_ptr_array_index (self->nav_history,
                                         self->nav_history->len - 1);
  if (!e || !e->uri)
    return;
  if (!g_str_has_prefix (e->uri, "spotify:album:") &&
      !g_str_has_prefix (e->uri, "spotify:playlist:")) {
    g_message ("pin: %s is not an album or a playlist", e->uri);
    return;
  }

  /* The sidebar action has no card to take art from; the pin gets its cover
   * the next time it is made from a grid. */
  toggle_pin (self, e->uri, e->title, NULL);
}

static void
on_pinned_activated (SpotifyGtkSidebar *sidebar, const gchar *uri, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) sidebar;
  if (!uri)
    return;

  /* The stored name, so the page has a title. Navigating with NULL left the
   * album page headed by nothing at all. */
  const gchar *title = NULL;
  GPtrArray *pins = spotifygtk_settings_get_pins (spotifygtk_settings_get_default ());
  for (guint i = 0; pins && i < pins->len; i++) {
    const SpotifyGtkPin *p = g_ptr_array_index (pins, i);
    if (g_strcmp0 (p->uri, uri) == 0) { title = p->name; break; }
  }

  navigate_to_context (self, uri, title, pin_type_for_uri (uri));
}

/*
 * What every grid gets, whatever it is showing.
 *
 * Split out because the playlists grid is wired by hand -- it activates into a
 * playlist rather than an album, so it cannot use wire_album_grid wholesale --
 * and had therefore quietly missed everything added here since. Rename was
 * connected in one place and the menu offered it in both, so on the playlists
 * page the entry appeared, the signal was emitted, and nothing was listening.
 */
static void
on_wired_grid_gone (gpointer data, GObject *grid)
{
  SpotifyGtkNativeWindow *self = data;
  if (self->card_grids) g_ptr_array_remove_fast (self->card_grids, grid);
}

static void
wire_album_grid_common (SpotifyGtkNativeWindow *self, SpotifyGtkAlbumGrid *grid)
{
  if (!self->card_grids) self->card_grids = g_ptr_array_new ();
  if (!g_ptr_array_find (self->card_grids, grid, NULL)) {
    g_ptr_array_add (self->card_grids, grid);
    g_object_weak_ref (G_OBJECT (grid), on_wired_grid_gone, self);
    g_signal_connect_object (grid, "album-add-to-queue", G_CALLBACK (on_card_add_to_queue), self, 0);
  }
  spotifygtk_album_grid_set_playback_contexts (grid, self->card_playback_contexts,
                                               self->card_playing);
  g_signal_connect (grid, "album-toggle-pin", G_CALLBACK (on_album_toggle_pin), self);
  g_signal_connect (grid, "album-rename", G_CALLBACK (on_album_rename), self);
  g_signal_connect (grid, "playlist-artwork", G_CALLBACK (on_playlist_artwork_edit), self);
  spotifygtk_album_grid_set_pin_query (grid, window_is_pinned, self);
}

static void
wire_album_grid (SpotifyGtkNativeWindow *self, SpotifyGtkAlbumGrid *grid)
{
  if (!grid)
    return;
  g_signal_connect (grid, "album-activated", G_CALLBACK (on_album_activated), self);
  wire_album_grid_common (self, grid);
}

typedef struct { GWeakRef window; guint generation, play_intent; } HomeTrackLoad;

static void
on_home_track_loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  HomeTrackLoad *load = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&load->window);
  guint generation = load->generation;
  guint play_intent = load->play_intent;
  g_weak_ref_clear (&load->window); g_free (load);
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) tracks = spotifygtk_native_session_load_tracks_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), result, &error);
  if (!self || self->context_generation != generation ||
      play_intent != self->play_intent_generation ||
      g_strcmp0 (gtk_stack_get_visible_child_name (self->page_stack), "home") != 0)
    return;
  if (!native_auth_has_credentials (self->auth) ||
      spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY) {
    show_sign_in_banner (self, "Sign in to play Spotify tracks.");
    return;
  }
  if (tracks && tracks->len) {
    interrupted_context_clear (self);
    play_search_track_radio (self, g_ptr_array_index (tracks, 0));
  } else
    notice_show (self->feedback, NOTICE_ERROR, NULL, "Couldn’t load this track", "Check your connection and try again.", NULL);
}

static void
on_home_card_activated (SpotifyGtkAlbumGrid *grid, const gchar *uri,
                        const gchar *name, gpointer data)
{
  SpotifyGtkNativeWindow *self = data;
  if (!spotifygtk_home_uri_supported (uri)) return;
  if (g_str_equal (uri, "spotify:collection:tracks") || g_str_has_suffix (uri, ":collection")) {
    navigate_raw (self, "liked");
    nav_record (self, "liked", NULL, NULL, NULL);
  } else if (g_str_has_prefix (uri, "spotify:artist:"))
    on_artist_card_activated (grid, uri, name, self);
  else if (g_str_has_prefix (uri, "spotify:track:")) {
    if (!native_auth_has_credentials (self->auth) ||
        spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY) {
      show_sign_in_banner (self, "Sign in to play Spotify tracks.");
      return;
    }
    HomeTrackLoad *load = g_new0 (HomeTrackLoad, 1);
    g_weak_ref_init (&load->window, self);
    load->generation = ++self->context_generation;
    load->play_intent = self->play_intent_generation;
    spotifygtk_native_session_load_track_uris (self->session, &uri, 1, NULL,
                                               on_home_track_loaded, load);
  } else
    on_album_activated (grid, uri, name, self);
}

static void
on_home_grid_added (SpotifyGtkHomePage *page, SpotifyGtkAlbumGrid *grid, gpointer data)
{
  SpotifyGtkNativeWindow *self = data;
  g_signal_connect (grid, "album-activated", G_CALLBACK (on_home_card_activated), self);
  wire_album_grid_common (self, grid);
  (void) page;
}

typedef struct {
  GWeakRef window;
  guint generation, account_generation, play_intent;
  gchar *uri;
} HomePlaybackLoad;

static void
home_play_tracks (SpotifyGtkNativeWindow *self, GPtrArray *tracks, const gchar *uri)
{
  if (!tracks || !tracks->len) {
    notice_show (self->feedback, NOTICE_INFO, NULL, "No playable tracks", "Choose another song or collection.", NULL);
    return;
  }
  interrupted_context_clear (self);
  self->smart_generation++;
  smart_saved_queue_clear (self);
  self->smart_shuffle = self->server_order = FALSE;
  g_clear_pointer (&self->play_context, g_ptr_array_unref);
  self->play_context = g_ptr_array_ref (tracks);
  g_free (self->play_context_uri);
  self->play_context_uri = g_strdup (uri);
  self->context_index = 0;
  rebuild_order (self, 0);
  spotifygtk_playback_bar_set_modes (self->playback_bar,
    self->shuffle ? SPOTIFYGTK_SHUFFLE_NORMAL : SPOTIFYGTK_SHUFFLE_OFF, self->repeat);
  play_context_at (self, 0, FALSE);
}

static void
on_home_play_loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  HomePlaybackLoad *load = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&load->window);
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) tracks = spotifygtk_native_session_load_tracks_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), result, &error);
  if (self && load->generation == self->context_generation &&
      load->play_intent == self->play_intent_generation &&
      load->account_generation == self->account_generation &&
      g_strcmp0 (gtk_stack_get_visible_child_name (self->page_stack), "home") == 0 &&
      native_auth_has_credentials (self->auth) &&
      spotifygtk_native_session_get_state (self->session) == SPOTIFYGTK_SESSION_READY) {
    if (tracks && tracks->len) {
      g_autoptr(GPtrArray) mixed = g_str_has_prefix (load->uri, "spotify:playlist:")
        ? spotifygtk_device_playlists_tracks (self->device_playlists, load->uri, tracks) : NULL;
      home_play_tracks (self, mixed ?: tracks, load->uri);
    } else notice_show (self->feedback, NOTICE_ERROR, NULL, "Couldn’t load this selection", "Check your connection and try again.", NULL);
  }
  g_weak_ref_clear (&load->window); g_free (load->uri); g_free (load);
}

static void
on_home_context_requested (SpotifyGtkHomePage *page, const gchar *uri,
                            const gchar *title, gboolean play, gpointer data)
{
  SpotifyGtkNativeWindow *self = data;
  if (!spotifygtk_home_uri_supported (uri)) return;
  if (!play || g_str_has_prefix (uri, "spotify:track:")) {
    on_home_card_activated (NULL, uri, title, self);
    return;
  }
  if (!native_auth_has_credentials (self->auth) ||
      spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY) {
    show_sign_in_banner (self, "Sign in to play Spotify tracks.");
    return; /* never replace the queue or interrupt local playback on failure */
  }
  gboolean liked = g_str_equal (uri, "spotify:collection:tracks") || g_str_has_suffix (uri, ":collection");
  g_autofree gchar *context = liked ? spotifygtk_native_session_dup_collection_uri (self->session) : g_strdup (uri);
  if (!context) return;
  self->context_generation++;
  if (liked) {
    g_autoptr(GPtrArray) tracks = spotifygtk_track_list_snapshot_for_track (
      spotifygtk_liked_songs_page_get_list (self->liked_page), NULL, NULL);
    if (tracks && tracks->len) { home_play_tracks (self, tracks, context); return; }
  }
  HomePlaybackLoad *load = g_new0 (HomePlaybackLoad, 1);
  g_weak_ref_init (&load->window, self);
  load->generation = self->context_generation;
  load->play_intent = self->play_intent_generation;
  load->account_generation = self->account_generation;
  load->uri = g_steal_pointer (&context);
  spotifygtk_native_session_load_tracks (self->session, load->uri, 5000, NULL,
                                          on_home_play_loaded, load);
  (void) page;
}

static void
on_home_destination (SpotifyGtkHomePage *page, const gchar *destination, gpointer data)
{
  SpotifyGtkNativeWindow *self = data;
  if (g_str_equal (destination, "local")) {
    spotifygtk_library_page_show_local (self->library_page);
    navigate_to_page (self, "library");
  } else if (g_str_equal (destination, "library") || g_str_equal (destination, "liked")) {
    if (g_str_equal (destination, "liked")) spotifygtk_liked_songs_page_show_recent (self->liked_page);
    navigate_to_page (self, destination);
  }
  (void) page;
}

/* Connect the window to one page's inner list: activation drives play +
 * context, and the row context menu drives queue and album/artist nav. Every
 * page that shows tracks routes through the same handlers. */
/*
 * Drop a list from the registry when the list itself goes.
 *
 * track_lists holds borrowed pointers and every like repaints all of them, so
 * an entry that outlives its widget is a use-after-free waiting for the next
 * heart to be clicked. The artist page destroys and rebuilds a list per
 * release on every re-sort, so those pointers go stale routinely -- two
 * SIGSEGVs in SPOTIFYGTK_IS_TRACK_LIST, reached once from the now-playing
 * like button and once from the liked-page refresh.
 *
 * A weak ref rather than a strong one: the registry is a notice board, not an
 * owner, and holding refs here would keep destroyed pages' widgets alive.
 */
static void
on_wired_list_gone (gpointer data, GObject *where_the_list_was)
{
  SpotifyGtkNativeWindow *self = data;
  if (self->track_lists)
    g_ptr_array_remove_fast (self->track_lists, where_the_list_was);
}


/* ── Library actions ─────────────────────────────────────────────────────── */

/*
 * Saving an album and following an artist are the same collection write as
 * liking a track, with a different set -- artists have their own, albums live
 * in the liked-songs set and are told apart by the URI. Removing a playlist is
 * not a collection write at all: it is an unfollow on the rootlist.
 * See research/library-writes.md; all three are proven live.
 */
/*
 * Mark a write as ours.
 *
 * The collection subscription cannot tell whose change it is reporting, so
 * every write of ours comes back as an event. on_collection_settled() uses
 * this stamp to recognise the echo and skip re-reading the whole collection --
 * ten round trips to arrive back where it started, and a rebuilt page with it.
 *
 * Liking a track set this from the start. Saving an album and following an
 * artist did not, because they were written later and the stamp lives at the
 * call site rather than inside the write. That is why those two lagged and
 * flashed the page while liking a track did not.
 */
static void
note_local_write (SpotifyGtkNativeWindow *self)
{
  self->last_local_write_us = g_get_monotonic_time ();
}

/*
 * A library write has landed.
 *
 * Re-stamping matters: the grace window that recognises our own echo was
 * stamped when the write was *issued*, but the server only emits the change
 * once it has applied it. A write that took a few seconds therefore spent most
 * of its grace waiting, and the echo arrived after it had expired -- which is
 * a full collection re-read and a rebuilt page, for a change we made
 * ourselves. That is the "sometimes it reloads the whole page" of it, and the
 * "sometimes" was how long the write took.
 */
static gboolean album_is_saved (SpotifyGtkNativeWindow *self,
                                const gchar            *uri);
static gboolean artist_is_followed (SpotifyGtkNativeWindow *self,
                                    const gchar            *uri);
static void context_refresh_action (SpotifyGtkNativeWindow *self,
                                    const gchar            *uri,
                                    const gchar            *kind);

static gboolean
album_is_saved (SpotifyGtkNativeWindow *self, const gchar *uri)
{
  return self->liked_uris && uri && g_hash_table_contains (self->liked_uris, uri);
}

static gboolean
artist_is_followed (SpotifyGtkNativeWindow *self, const gchar *uri)
{
  return self->followed_uris && uri &&
         g_hash_table_contains (self->followed_uris, uri);
}

typedef struct {
  GWeakRef window;
  gchar *uri;
  guint account_generation;
} PlaylistOwnerRead;

static gboolean
playlist_owner_matches (const guint8 *data, gsize length, const gchar *username)
{
  /* SelectedListContent.owner_username = 16 (playlist4 protocol).
   * Schema: https://github.com/librespot-org/librespot/blob/dev/protocol/proto/playlist4_external.proto */
  const guint8 *owner = NULL;
  gsize owner_length = 0;
  return username && *username && pb_find_bytes_field (data, length, 16, &owner, &owner_length) &&
    owner_length == strlen (username) && memcmp (owner, username, owner_length) == 0;
}

static void
on_playlist_owner_read (MercuryResponse *response, gpointer data)
{
  PlaylistOwnerRead *read = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&read->window);
  if (self && read->account_generation == self->account_generation &&
      g_strcmp0 (read->uri, self->playlist_action_uri) == 0 && response &&
      response->status_code >= 200 && response->status_code < 300 &&
      response->parts && response->parts->len) {
    gsize length = 0;
    const guint8 *bytes = g_bytes_get_data (response->parts->pdata[0], &length);
    g_autofree gchar *username = spotifygtk_native_session_dup_username (self->session);
    self->playlist_action_owned = playlist_owner_matches (bytes, length, username);
    spotifygtk_track_list_allow_moves (spotifygtk_context_page_get_list (self->context_page),
                                       self->playlist_action_owned);
    spotifygtk_context_page_set_action (self->context_page,
      NULL, self->playlist_action_owned, TRUE);
  } else if (self && read->account_generation == self->account_generation &&
             g_strcmp0 (read->uri, self->playlist_action_uri) == 0) {
    /* A transient read failure must allow the next navigation to retry. */
    g_clear_pointer (&self->playlist_action_uri, g_free);
    self->playlist_action_owned = FALSE;
  }
  g_weak_ref_clear (&read->window);
  g_free (read->uri);
  g_free (read);
}

static void
context_refresh_action (SpotifyGtkNativeWindow *self, const gchar *uri,
                        const gchar *kind)
{
  if (!self->context_page)
    return;

  notice_hide (self->order_notice);
  /* The track menu needs this to offer removal from the playlist being viewed
   * rather than addition to some other one. Cleared for anything else, so an
   * album page cannot offer to remove from a playlist. */
  spotifygtk_track_list_set_playlist_uri (
    spotifygtk_context_page_get_list (self->context_page),
    (uri && (g_str_has_prefix (uri, "spotify:playlist:") ||
             g_str_has_prefix (uri, "local:playlist:"))) ? uri : NULL);

  if (g_strcmp0 (self->playlist_action_uri, uri) != 0 ||
      self->playlist_action_account != self->account_generation) {
    g_free (self->playlist_action_uri);
    self->playlist_action_uri = NULL;
    self->playlist_action_owned = FALSE;
  }
  gboolean signed_in = self->session &&
    spotifygtk_native_session_get_state (self->session) == SPOTIFYGTK_SESSION_READY;
  if (signed_in && uri && g_str_has_prefix (uri, "spotify:album:")) {
    spotifygtk_context_page_set_action (self->context_page,
      album_is_saved (self, uri) ? "Saved" : "Save", TRUE, FALSE);
  } else if (signed_in && uri &&
             g_str_has_prefix (uri, "spotify:playlist:")) {
    spotifygtk_context_page_set_action (self->context_page,
      NULL, self->playlist_action_owned, TRUE);
    spotifygtk_track_list_allow_moves (spotifygtk_context_page_get_list (self->context_page),
                                       self->playlist_action_owned);
    if (!self->playlist_action_uri) {
      SpotifyMercury *mercury = spotifygtk_native_session_get_mercury (self->session);
      if (mercury) {
        self->playlist_action_uri = g_strdup (uri);
        self->playlist_action_account = self->account_generation;
        PlaylistOwnerRead *read = g_new0 (PlaylistOwnerRead, 1);
        g_weak_ref_init (&read->window, self);
        read->uri = g_strdup (uri);
        read->account_generation = self->account_generation;
        g_autofree gchar *head = g_strdup_printf (
          "hm://playlist/v2/playlist/%s?from=0&length=0", uri + strlen ("spotify:playlist:"));
        spotifygtk_mercury_request (mercury, MERCURY_METHOD_GET, head, NULL, on_playlist_owner_read, read);
      }
    }
  } else if (uri && g_str_has_prefix (uri, "local:playlist:")) {
    spotifygtk_context_page_set_action (self->context_page,
      NULL, TRUE, TRUE);
  } else {
    spotifygtk_context_page_set_action (self->context_page, "", FALSE, FALSE);
  }
  (void) kind;
}

typedef struct {
  GWeakRef window;
  gchar *uri;
  guint generation;
  gboolean device;
} PlaylistTarget;

static PlaylistTarget *
playlist_target_new (SpotifyGtkNativeWindow *self, const gchar *uri)
{
  PlaylistTarget *op = g_new0 (PlaylistTarget, 1);
  g_weak_ref_init (&op->window, self);
  op->uri = g_strdup (uri);
  op->generation = self->account_generation;
  op->device = g_str_has_prefix (uri, "local:playlist:");
  return op;
}

static void
playlist_target_free (gpointer data)
{
  PlaylistTarget *op = data;
  g_weak_ref_clear (&op->window);
  g_free (op->uri);
  g_free (op);
}

static void
on_playlist_removed (gboolean ok, gint32 status, gpointer user_data)
{
  PlaylistTarget *op = user_data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&op->window);
  if (self && self->context_page && self->account_generation == op->generation) {
    if (ok) {
      self->playlists_loaded = FALSE;
      if (g_strcmp0 (gtk_stack_get_visible_child_name (self->page_stack), "context") == 0 &&
          !g_strcmp0 (spotifygtk_track_list_get_playlist_uri (
            spotifygtk_context_page_get_list (self->context_page)), op->uri))
        navigate_raw (self, spotifygtk_settings_get_show_playlists_separately (
          spotifygtk_settings_get_default ()) ? "playlists" : "library");
      notice_show (self->feedback, NOTICE_SUCCESS, NULL,
                   op->device ? "Device playlist deleted" : "Playlist removed from your library",
                   NULL, NULL);
    } else {
      g_warning ("library: playlist removal failed (status %d)", status);
      notice_show (self->feedback, NOTICE_ERROR, NULL,
                   op->device ? "Couldn’t delete this playlist" : "Couldn’t confirm playlist removal",
                   "Check your library before trying again.", NULL);
    }
  }
  playlist_target_free (op);
}

static void
on_remove_choice (GObject *source, GAsyncResult *result, gpointer data)
{
  PlaylistTarget *op = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&op->window);
  const gchar *choice = adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);
  if (!self || !self->context_page || self->account_generation != op->generation ||
      g_strcmp0 (choice, "remove") ||
      g_strcmp0 (spotifygtk_track_list_get_playlist_uri (
        spotifygtk_context_page_get_list (self->context_page)), op->uri)) {
    playlist_target_free (op);
    return;
  }
  if (op->device) {
    gboolean deleted = spotifygtk_device_playlists_delete (self->device_playlists, op->uri);
    on_playlist_removed (deleted, deleted ? 200 : 0, op);
    return;
  }
  SpotifyMercury *m = spotifygtk_native_session_get_mercury (self->session);
  g_autofree gchar *user = spotifygtk_native_session_dup_username (self->session);
  if (m && user && self->playlist_action_owned &&
      self->playlist_action_account == op->generation && !g_strcmp0 (self->playlist_action_uri, op->uri))
    spotifygtk_playlist_remove (m, user, op->uri, on_playlist_removed, op);
  else
    on_playlist_removed (FALSE, 403, op);
}

static void
confirm_playlist_removal (SpotifyGtkNativeWindow *self, const gchar *uri, gboolean device)
{
  const gchar *title = spotifygtk_context_page_title (self->context_page);
  g_autofree gchar *heading = g_strdup_printf (device ? "Delete “%s”?" : "Remove “%s”?",
                                               title && *title ? title : "this playlist");
  AdwAlertDialog *alert = ADW_ALERT_DIALOG (adw_alert_dialog_new (heading, device
    ? "This removes the playlist from this device. Your music files will stay where they are."
    : "This removes the playlist from your Spotify library across devices. People with the link may still have access."));
  spotifygtk_dialog_prepare (ADW_DIALOG (alert));
#if ADW_CHECK_VERSION(1,6,0)
  adw_alert_dialog_set_prefer_wide_layout (alert, TRUE);
#endif
  adw_alert_dialog_set_heading_use_markup (alert, FALSE);
  gtk_widget_add_css_class (GTK_WIDGET (alert), "playlist-removal");
  adw_alert_dialog_add_responses (alert, "cancel", "Cancel",
                                  "remove", device ? "Delete playlist" : "Remove playlist", NULL);
  adw_alert_dialog_set_response_appearance (alert, "remove", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_set_default_response (alert, "cancel");
  adw_alert_dialog_set_close_response (alert, "cancel");
  adw_alert_dialog_choose (alert, GTK_WIDGET (self), NULL, on_remove_choice,
                           playlist_target_new (self, uri));
}

static void
on_context_action (const gchar *uri, const gchar *kind, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) kind;

  if (uri && g_str_has_prefix (uri, "local:playlist:")) {
    confirm_playlist_removal (self, uri, TRUE);
    return;
  }

  SpotifyMercury *m = spotifygtk_native_session_get_mercury (self->session);
  g_autofree gchar *user = spotifygtk_native_session_dup_username (self->session);
  if (!uri) return;

  if (g_str_has_prefix (uri, "spotify:album:")) {
    gboolean saved = album_is_saved (self, uri);
    note_local_write (self);
    if (!spotifygtk_collection_sync_set (self->collection_sync,
        SPOTIFYGTK_COLLECTION_SET_ALBUMS, uri, !saved, saved)) {
      notice_show (self->feedback, NOTICE_ERROR, NULL, "Change not saved",
                   "Reconnect to Spotify and try again.", NULL);
      return;
    }
    /* Reflected immediately; the next collection read confirms it. */
    if (saved) g_hash_table_remove (self->liked_uris, uri);
    else       g_hash_table_add (self->liked_uris, g_strdup (uri));
    context_refresh_action (self, uri, kind);

    return;
  }

  if (!m || !user) return;
  if (g_str_has_prefix (uri, "spotify:playlist:") &&
      self->playlist_action_owned && self->playlist_action_account == self->account_generation &&
      g_strcmp0 (uri, self->playlist_action_uri) == 0)
    confirm_playlist_removal (self, uri, FALSE);
}

typedef enum { PLAYLIST_RENAME, PLAYLIST_COVER, PLAYLIST_REMOVE } PlaylistAction;

static gboolean
can_manage_playlist (SpotifyGtkNativeWindow *self, const gchar *uri)
{
  if (!self->context_page || !uri || g_strcmp0 (uri, spotifygtk_track_list_get_playlist_uri (
        spotifygtk_context_page_get_list (self->context_page)))) return FALSE;
  return g_str_has_prefix (uri, "local:playlist:") ||
    (self->playlist_action_owned && self->playlist_action_account == self->account_generation &&
     !g_strcmp0 (uri, self->playlist_action_uri) &&
     spotifygtk_native_session_get_state (self->session) == SPOTIFYGTK_SESSION_READY);
}

static void
playlist_menu_chosen (GtkButton *button, gpointer action)
{
  GtkWidget *entry = GTK_WIDGET (button);
  PlaylistTarget *target = spotifygtk_context_menu_get_context (entry);
  if (!target) return;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&target->window);
  gboolean valid = self && self->account_generation == target->generation &&
                   can_manage_playlist (self, target->uri);
  g_autofree gchar *uri = g_strdup (target->uri);
  gtk_popover_popdown (spotifygtk_context_menu_get_popover (entry));
  if (!valid) return;

  const gchar *name = spotifygtk_context_page_title (self->context_page);
  switch (GPOINTER_TO_INT (action)) {
    case PLAYLIST_RENAME: on_album_rename (NULL, uri, name, NULL, self); break;
    case PLAYLIST_COVER: on_playlist_artwork_edit (NULL, uri, name, NULL, self); break;
    case PLAYLIST_REMOVE: on_context_action (uri, "Playlist", self); break;
  }
}

static void
on_header_action (GtkWidget *anchor, const gchar *uri, const gchar *kind, gpointer data)
{
  SpotifyGtkNativeWindow *self = data;
  if (g_str_has_prefix (uri, "spotify:album:")) {
    on_context_action (uri, kind, self);
    return;
  }
  if (!can_manage_playlist (self, uri)) return;
  PlaylistTarget *target = playlist_target_new (self, uri);
  SpotifyGtkContextMenu *menu = spotifygtk_context_menu_new ();
  spotifygtk_context_menu_add (menu, "Rename playlist", TRUE, NULL,
                               G_CALLBACK (playlist_menu_chosen), GINT_TO_POINTER (PLAYLIST_RENAME));
  spotifygtk_context_menu_add (menu, "Change cover", TRUE, NULL,
                               G_CALLBACK (playlist_menu_chosen), GINT_TO_POINTER (PLAYLIST_COVER));
  spotifygtk_context_menu_add_separator (menu);
  spotifygtk_context_menu_add_destructive (menu,
    target->device ? "Delete playlist" : "Remove playlist",
    G_CALLBACK (playlist_menu_chosen), GINT_TO_POINTER (PLAYLIST_REMOVE));
  spotifygtk_context_menu_present (menu, anchor, gtk_widget_get_width (anchor) / 2,
                                   gtk_widget_get_height (anchor), target, playlist_target_free);
}

static gboolean
on_artist_release_action (const gchar *uri, gboolean toggle, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (toggle) on_context_action (uri, "Album", self);
  return album_is_saved (self, uri);
}

static void
on_artist_follow_toggled (const gchar *artist_uri, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;

  if (!artist_uri) return;

  if (!self->followed_uris)
    self->followed_uris = g_hash_table_new_full (g_str_hash, g_str_equal,
                                                 g_free, NULL);

  gboolean following = artist_is_followed (self, artist_uri);
  note_local_write (self);
  if (!spotifygtk_collection_sync_set (self->collection_sync,
      SPOTIFYGTK_COLLECTION_SET_ARTISTS, artist_uri, !following, following)) {
    notice_show (self->feedback, NOTICE_ERROR, NULL, "Change not saved",
                   "Reconnect to Spotify and try again.", NULL);
    return;
  }
  if (!self->followed_dates)
    self->followed_dates = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  if (following) g_hash_table_remove (self->followed_dates, artist_uri);
  else g_hash_table_replace (self->followed_dates, g_strdup (artist_uri),
    GINT_TO_POINTER ((gint) (g_get_real_time () / G_USEC_PER_SEC)));
  if (following) g_hash_table_remove (self->followed_uris, artist_uri);
  else           g_hash_table_add (self->followed_uris, g_strdup (artist_uri));

  if (self->library_page)
    spotifygtk_library_page_set_followed_artists (self->library_page,
                                                  self->followed_uris, self->followed_dates);

  spotifygtk_artist_page_set_following (self->artist_page,
                                        !following);
}

static gboolean
dev_nav_probe (gpointer data)
{
  SpotifyGtkNativeWindow *self = data;
  self->dev_nav_probe_id = 0;
  g_message ("NAVPROBE leaving the page");
  navigate_raw (self, "home");
  return G_SOURCE_REMOVE;
}

static void
wire_track_list (SpotifyGtkNativeWindow *self, SpotifyGtkTrackList *list)
{
  if (!list)
    return;
  if (!self->track_lists)
    self->track_lists = g_ptr_array_new ();
  if (!g_ptr_array_find (self->track_lists, list, NULL)) {
    g_ptr_array_add (self->track_lists, list);
    g_object_weak_ref (G_OBJECT (list), on_wired_list_gone, self);
  }

  /* Borrowed, not copied: a list consults it on every bind, so a page built
   * before or after the read finishes is equally correct. */
  spotifygtk_track_list_set_liked_set (list, self->liked_uris);
  spotifygtk_track_list_set_unavailable_set (list,
    spotifygtk_settings_get_unavailable (spotifygtk_settings_get_default ()));

  g_signal_connect (list, "track-activated", G_CALLBACK (on_list_track_activated), self);
  g_signal_connect (list, "add-to-queue",    G_CALLBACK (on_list_add_to_queue),    self);
  g_signal_connect (list, "go-to-album",     G_CALLBACK (on_list_go_to_album),     self);
  g_signal_connect (list, "go-to-artist",    G_CALLBACK (on_list_go_to_artist),    self);
  g_signal_connect (list, "add-to-liked",      G_CALLBACK (on_list_add_to_liked),      self);
  g_signal_connect (list, "remove-from-liked", G_CALLBACK (on_list_remove_from_liked), self);
  g_signal_connect (list, "add-to-playlist",   G_CALLBACK (on_list_add_to_playlist),   self);
  g_signal_connect (list, "move-in-playlist", G_CALLBACK (on_list_move), self);
  g_signal_connect (list, "remove-from-playlist",
                    G_CALLBACK (on_list_remove_from_playlist), self);
}

/* Argument order adapter for the artist page's per-release lists. */
static void
wire_track_list_for (SpotifyGtkTrackList *list, gpointer user_data)
{
  wire_track_list (user_data, list);
}

/* === Sidebar callbacks === */
static void
on_sidebar_page_activated (SpotifyGtkSidebar *sidebar,
                           const gchar *page_id,
                           gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  navigate_to_page (self, page_id);
  (void) sidebar;
}

/* === Playback bar callbacks === */
static void
on_remote_control_done (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GError) error = NULL;
  if (!spotifygtk_native_session_control_device_finish (
        SPOTIFYGTK_NATIVE_SESSION (source), result, &error) &&
      !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_warning ("connect: remote control failed; refresh the device picker and retry");
  (void) data;
}

static gboolean
control_remote (SpotifyGtkNativeWindow *self, const gchar *endpoint,
                gint64 value, const gchar *track_uri)
{
  if (!self->remote_mode && !spotifygtk_native_session_is_remote_playback (self->session))
    return FALSE;
  spotifygtk_native_session_control_device (self->session, endpoint, value, track_uri,
                                            NULL, on_remote_control_done, NULL);
  return TRUE; /* Never fall back to a local stream if a remote command fails. */
}

static void
record_transport_intent (SpotifyGtkNativeWindow *self)
{
  /* Supersede older transfers, Home play requests, and deferred play state. */
  self->transfer_generation++;
  self->play_intent_generation++;
  g_clear_pointer (&self->pending_pause_uri, g_free);
}

static void
on_play_clicked (SpotifyGtkPlaybackBar *bar, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  record_transport_intent (self);
  g_message ("window: play action from %s", bar ? "player button" : "local control");
  if (control_remote (self, "resume", -1, NULL)) return;
  if (self->current_track_uri &&
      g_str_has_prefix (self->current_track_uri, "spotify:") &&
      (!native_auth_has_credentials (self->auth) ||
       spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY)) {
    show_sign_in_banner (self, "Sign in to play Spotify tracks.");
    return;
  }

  /* Resuming a paused stream is not the same as starting one: restarting the
   * URI would re-fetch from byte zero and lose the buffered position. */
  if (spotifygtk_player_service_is_paused (self->player)) {
    spotifygtk_player_service_resume (self->player);
    broadcast_playing_uri (self);
    (void) bar;
    return;
  }

  if (!self->current_track_uri) {
    g_message ("No track selected");
    return;
  }

  if (self->resume_pending && spotifygtk_player_service_is_active (self->player))
    return;

  GError *error = NULL;
  gint64 position = self->resume_pending ? self->last_position_ms : 0;
  if (!spotifygtk_player_service_start_uri_at (self->player, self->current_track_uri,
                                              position, &error)) {
    g_warning ("Playback failed: %s", error->message);
    g_error_free (error);
  } else if (self->resume_pending) {
    g_free (self->local_player_uri);
    self->local_player_uri = g_strdup (self->current_track_uri);
  }
  (void) bar;
}

static void
on_queue_clicked (SpotifyGtkPlaybackBar *bar, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  spotifygtk_native_window_set_queue_expanded (
    self, !gtk_widget_get_visible (GTK_WIDGET (self->now_playing_panel)));
  (void) bar;
}

typedef struct {
  GWeakRef window;
  guint generation;
} ConnectPickerRequest;

static ConnectPickerRequest *
connect_picker_request_new (SpotifyGtkNativeWindow *self)
{
  ConnectPickerRequest *request = g_new0 (ConnectPickerRequest, 1);
  g_weak_ref_init (&request->window, self);
  request->generation = self->connect_request_generation;
  return request;
}

static void
connect_picker_request_free (ConnectPickerRequest *request)
{
  g_weak_ref_clear (&request->window);
  g_free (request);
}

static void
cancel_connect_request (SpotifyGtkNativeWindow *self)
{
  self->connect_request_generation++;
  if (self->connect_request) {
    g_cancellable_cancel (self->connect_request);
    g_clear_object (&self->connect_request);
  }
}

static void
on_connect_devices_loaded (GObject *source, GAsyncResult *result,
                           gpointer user_data)
{
  ConnectPickerRequest *request = user_data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&request->window);
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) devices = spotifygtk_native_session_get_connect_devices_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), result, &error);
  if (self && request->generation == self->connect_request_generation) {
    g_clear_object (&self->connect_request);
    if (error) {
      spotifygtk_playback_bar_set_connect_error (self->playback_bar,
                                                   error->message);
    } else {
      spotifygtk_playback_bar_set_connect_devices (self->playback_bar, devices);
    }
  }
  connect_picker_request_free (request);
}

static void
on_connect_devices_requested (SpotifyGtkPlaybackBar *bar, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  cancel_connect_request (self);
  if (!self->session || spotifygtk_native_session_get_state (self->session) !=
                         SPOTIFYGTK_SESSION_READY) {
    spotifygtk_playback_bar_set_connect_error (bar,
                                                "Sign in to load Connect devices.");
    return;
  }
  self->connect_request = g_cancellable_new ();
  spotifygtk_playback_bar_set_connect_status (bar, "Loading devices…", TRUE);
  spotifygtk_native_session_get_connect_devices (
    self->session, self->connect_request, on_connect_devices_loaded,
    connect_picker_request_new (self));
}

static void
on_connect_device_transferred (GObject *source, GAsyncResult *result,
                               gpointer user_data)
{
  ConnectPickerRequest *request = user_data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&request->window);
  g_autoptr(GError) error = NULL;
  gboolean transferred = spotifygtk_native_session_transfer_to_device_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), result, &error);
  if (self && request->generation == self->connect_request_generation) {
    g_clear_object (&self->connect_request);
    if (transferred)
      spotifygtk_playback_bar_close_connect_dialog (self->playback_bar);
    else
      spotifygtk_playback_bar_set_connect_error (self->playback_bar,
        error ? error->message : "Spotify could not transfer playback.");
  }
  connect_picker_request_free (request);
}

static void
on_connect_device_selected (SpotifyGtkPlaybackBar *bar, const gchar *device_id,
                           gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (!device_id || !*device_id || !self->session) return;
  cancel_connect_request (self);
  self->connect_request = g_cancellable_new ();
  spotifygtk_native_session_transfer_to_device (
    self->session, device_id, self->connect_request,
    on_connect_device_transferred, connect_picker_request_new (self));
  (void) bar;
}

static void
on_connect_picker_closed (SpotifyGtkPlaybackBar *bar, gpointer user_data)
{
  cancel_connect_request (SPOTIFYGTK_NATIVE_WINDOW (user_data));
  (void) bar;
}

static void
on_connect_devices_changed (SpotifyNativeSession *session, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (!self->playback_bar || self->connect_request) return;
  g_autoptr(GPtrArray) devices = spotifygtk_native_session_dup_connect_devices (session);
  spotifygtk_playback_bar_set_connect_devices (self->playback_bar, devices);
}

static void
sync_local_indicators (SpotifyGtkNativeWindow *self, const gchar *uri, SpotifyNativePlayerState state)
{
  gboolean is_playing = state == SPOTIFYGTK_PLAYER_PLAYING;
  spotifygtk_search_page_set_playing_uri (self->search_page, uri, is_playing);
  spotifygtk_liked_songs_page_set_playing_uri (self->liked_page, uri, is_playing);
  spotifygtk_context_page_set_playing_uri (self->context_page, uri, is_playing);
  spotifygtk_artist_page_set_playing_uri (self->artist_page, uri, is_playing);
  sync_card_playback (self, (state == SPOTIFYGTK_PLAYER_IDLE || state == SPOTIFYGTK_PLAYER_ERROR ||
                             state == SPOTIFYGTK_PLAYER_UNAVAILABLE) ? NULL : uri,
                      self->play_context_uri, is_playing);
}

static void
enter_remote_playback (SpotifyGtkNativeWindow *self)
{
  if (!self->remote_mode) {
    notice_hide (self->playback_notice);
    self->suspended_uri = g_strdup (self->current_track_uri);
    self->suspended_position_ms = self->last_position_ms;
    self->suspended_resume_pending = self->resume_pending;
    self->remote_mode = TRUE;
    self->resume_pending = FALSE;
    spotifygtk_now_playing_panel_set_native_queue (self->now_playing_panel, NULL);
    spotifygtk_playback_bar_set_queue_count (self->playback_bar, 0);
  }
  spotifygtk_player_service_pause (self->player);
}

static void
clear_remote_playback_ui (SpotifyGtkNativeWindow *self)
{
  self->remote_mode = FALSE;
  g_clear_pointer (&self->suspended_uri, g_free);
  sync_card_playback (self, NULL, NULL, FALSE);
  if (self->player && self->playback_bar)
    spotifygtk_playback_bar_set_volume (self->playback_bar,
      spotifygtk_player_service_get_volume (self->player));
  g_clear_handle_id (&self->remote_progress_id, g_source_remove);
  g_clear_pointer (&self->remote_state, spotifygtk_native_connect_playback_free);
  self->remote_metadata_generation++;
  if (self->remote_metadata) g_cancellable_cancel (self->remote_metadata);
  g_clear_object (&self->remote_metadata);
}

/* Local and remote positions belong to different timelines. Resuming the
 * existing sink slot does not emit now-playing-changed a second time. */
static void
restore_local_playback (SpotifyGtkNativeWindow *self)
{
  if (!self->remote_mode) return;
  gint64 position = 0;
  const gchar *audible = spotifygtk_player_service_get_audible_position (self->player, &position);
  const gchar *uri = audible ? audible : self->suspended_uri;
  const SpotifyNativeTrack *track = uri && self->display_tracks
    ? g_hash_table_lookup (self->display_tracks, uri) : NULL;
  if (!audible) position = self->suspended_position_ms;
  self->resume_pending = !audible && track && self->suspended_resume_pending;
  if (audible) {
    g_free (self->last_audible_uri);
    self->last_audible_uri = g_strdup (audible);
    if (!g_strcmp0 (audible, self->awaiting_uri))
      g_clear_pointer (&self->awaiting_uri, g_free);
  }
  clear_remote_playback_ui (self);
  g_free (self->current_track_uri);
  self->current_track_uri = track ? g_strdup (track->uri) : NULL;
  self->current_track_duration_ms = track ? track->duration_ms : 0;
  self->last_position_ms = track ? MAX (position, 0) : 0;
  SpotifyNativeTrack empty = { .name = "Nothing playing" };
  show_now_playing (self, track ? track : &empty);
  spotifygtk_native_window_set_progress (self, self->last_position_ms,
                                          self->current_track_duration_ms);
  refresh_transport_and_queue (self);
  gboolean playing = spotifygtk_player_service_get_state (self->player) == SPOTIFYGTK_PLAYER_PLAYING;
  spotifygtk_playback_bar_set_playing (self->playback_bar, playing);
  mpris_emit_player_changed (self, "PlaybackStatus");
  mpris_emit_player_changed (self, "CanSeek");
  mpris_emit_player_changed (self, "CanPlay");
  mpris_emit_player_changed (self, "CanPause");
  /* Do not announce playback to Connect while the old device is yielding. */
  sync_local_indicators (self, self->current_track_uri, spotifygtk_player_service_get_state (self->player));
}

static gboolean
update_remote_progress (gpointer data)
{
  SpotifyGtkNativeWindow *self = data;
  if (!self->remote_mode || !self->remote_state) {
    self->remote_progress_id = 0;
    return G_SOURCE_REMOVE;
  }
  SpotifyNativeConnectPlayback *state = self->remote_state;
  gint64 position = spotifygtk_connect_live_position (state->position_ms,
    state->observed_at_ms, g_get_monotonic_time () / 1000, state->playing);
  if (self->current_track_duration_ms > 0) position = MIN (position, self->current_track_duration_ms);
  self->last_position_ms = position;
  spotifygtk_native_window_set_progress (self, position, self->current_track_duration_ms);
  return G_SOURCE_CONTINUE;
}

typedef struct {
  GWeakRef window;
  guint generation;
  gchar *uri;
} RemoteMetadataRequest;

static void
on_remote_metadata (GObject *source, GAsyncResult *result, gpointer data)
{
  RemoteMetadataRequest *request = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&request->window);
  g_autoptr(GPtrArray) tracks = spotifygtk_native_session_load_tracks_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), result, NULL);
  if (self && self->remote_mode && request->generation == self->remote_metadata_generation &&
      g_strcmp0 (self->current_track_uri, request->uri) == 0) {
    g_clear_object (&self->remote_metadata);
    for (guint i = 0; tracks && i < tracks->len; i++) {
      SpotifyNativeTrack *track = g_ptr_array_index (tracks, i);
      if (g_strcmp0 (track->uri, request->uri) != 0) continue;
      remember_display_track (self, track);
      self->current_track_duration_ms = track->duration_ms;
      show_now_playing (self, track);
      sync_card_playback (self, request->uri, self->remote_state ? self->remote_state->context_uri : NULL,
                          self->remote_state && self->remote_state->playing);
      prune_display_tracks (self);
      break;
    }
  }
  g_weak_ref_clear (&request->window);
  g_free (request->uri);
  g_free (request);
}

static void
on_connect_playback_changed (SpotifyNativeSession *session, gpointer data)
{
  SpotifyGtkNativeWindow *self = data;
  SpotifyNativeConnectPlayback *state = spotifygtk_native_session_dup_connect_playback (session);
  if (!state || !state->remote) {
    spotifygtk_native_connect_playback_free (state);
    restore_local_playback (self);
    return;
  }
  enter_remote_playback (self);
  g_clear_pointer (&self->pending_pause_uri, g_free);
  g_clear_pointer (&self->remote_state, spotifygtk_native_connect_playback_free);
  self->remote_state = state;
  if (state->volume_percent >= 0)
    spotifygtk_playback_bar_set_volume (self->playback_bar, state->volume_percent);
  gboolean changed = g_strcmp0 (self->current_track_uri, state->track_uri) != 0;
  g_free (self->current_track_uri);
  self->current_track_uri = g_strdup (state->track_uri);
  if (changed || state->duration_ms > 0)
    self->current_track_duration_ms = MAX (state->duration_ms, 0);
  spotifygtk_playback_bar_set_playing (self->playback_bar, state->playing);
  spotifygtk_playback_bar_set_skip_sensitive (self->playback_bar, TRUE, TRUE);
  spotifygtk_search_page_set_playing_uri (self->search_page, state->track_uri, state->playing);
  spotifygtk_liked_songs_page_set_playing_uri (self->liked_page, state->track_uri, state->playing);
  spotifygtk_context_page_set_playing_uri (self->context_page, state->track_uri, state->playing);
  spotifygtk_artist_page_set_playing_uri (self->artist_page, state->track_uri, state->playing);
  sync_card_playback (self, state->track_uri, state->context_uri, state->playing);
  mpris_emit_player_changed (self, "PlaybackStatus");
  if (changed && !state->track_uri) {
    self->remote_metadata_generation++;
    if (self->remote_metadata) g_cancellable_cancel (self->remote_metadata);
    g_clear_object (&self->remote_metadata);
    SpotifyNativeTrack empty = { .name = "Nothing playing" };
    show_now_playing (self, &empty);
  } else if (changed) {
    self->remote_metadata_generation++;
    if (self->remote_metadata) g_cancellable_cancel (self->remote_metadata);
    g_clear_object (&self->remote_metadata);
    const SpotifyNativeTrack *known = self->display_tracks
      ? g_hash_table_lookup (self->display_tracks, state->track_uri) : NULL;
    if (known) {
      if (known->duration_ms > 0) self->current_track_duration_ms = known->duration_ms;
      show_now_playing (self, known);
    } else {
      SpotifyNativeTrack waiting = { .name = "Loading track…",
                                     .artists = "Playing on another device" };
      show_now_playing (self, &waiting);
      self->remote_metadata = g_cancellable_new ();
      RemoteMetadataRequest *request = g_new0 (RemoteMetadataRequest, 1);
      g_weak_ref_init (&request->window, self);
      request->generation = self->remote_metadata_generation;
      request->uri = g_strdup (state->track_uri);
      spotifygtk_native_session_load_tracks (session, state->track_uri, 1,
        self->remote_metadata, on_remote_metadata, request);
    }
  }
  update_remote_progress (self);
  if (!self->remote_progress_id)
    self->remote_progress_id = g_timeout_add (500, update_remote_progress, self);
}

/* Breakpoint setters run on crossings only. A pane reopened manually must
 * respect the same width budget until the next crossing, including zoom. */
#define TWO_PANE_BREAKPOINT 1150
static gboolean
single_side_pane (SpotifyGtkNativeWindow *self)
{
  return gtk_widget_get_width (GTK_WIDGET (self)) <= TWO_PANE_BREAKPOINT * self->breakpoint_scale;
}

/* Reachable from two places on purpose: the sidebar's own Collapse action,
 * and the header's menu button. The Collapse action disappears with the
 * sidebar, so without an entry point outside it a collapsed sidebar could
 * never be recovered. */
static void
on_sidebar_collapse_toggled (gpointer source, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  gboolean visible = gtk_widget_get_visible (GTK_WIDGET (self->sidebar));
  if (!visible && single_side_pane (self))
    gtk_widget_set_visible (GTK_WIDGET (self->now_playing_panel), FALSE);
  gtk_widget_set_visible (GTK_WIDGET (self->sidebar), !visible);
  (void) source;
}

static void
on_volume_changed (SpotifyGtkPlaybackBar *bar, gint percent, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (control_remote (self, "set_volume", percent, NULL)) return;
  spotifygtk_player_service_set_volume (self->player, percent);
  if (percent > 0) self->last_nonzero_volume = percent;
  spotifygtk_native_session_set_connect_volume (self->session, CLAMP (percent, 0, 100));
  spotifygtk_settings_set_volume (spotifygtk_settings_get_default (), (guint) CLAMP (percent, 0, 100));
  broadcast_playing_uri (self);
  mpris_emit_player_changed (self, "Volume");
  (void) bar;
}

static void
on_pause_clicked (SpotifyGtkPlaybackBar *bar, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  record_transport_intent (self);
  g_message ("window: pause action from %s", bar ? "player button" : "local control");
  if (control_remote (self, "pause", -1, NULL)) return;
  spotifygtk_player_service_pause (self->player);
  broadcast_playing_uri (self);
  (void) bar;
}

static gboolean
dispatch_shortcut (SpotifyGtkNativeWindow *self, SpotifyGtkShortcut action);

static gboolean
on_shortcut_pressed (GtkEventControllerKey *controller, guint key, guint code,
                     GdkModifierType mods, SpotifyGtkNativeWindow *self)
{
  (void) controller;
  if (g_object_get_data (G_OBJECT (self), "shortcut-recording")) return GDK_EVENT_PROPAGATE;
  if (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self)))
    return GDK_EVENT_PROPAGATE;
  /* Consume repeats too, so a held Space cannot toggle on every repeat or
   * fall through to a focused button after the first press. */
  gpointer identity = GUINT_TO_POINTER (code ? code : key);
  if (g_hash_table_contains (self->held_shortcuts, identity)) return GDK_EVENT_STOP;
  GtkWidget *focus = gtk_window_get_focus (GTK_WINDOW (self));
  if (focus && gtk_widget_get_ancestor (focus, GTK_TYPE_POPOVER)) return GDK_EVENT_PROPAGATE;
  gboolean typing = spotifygtk_shortcut_is_typing (focus);
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  for (guint action = 0; action < SPOTIFYGTK_SHORTCUT_COUNT; action++) {
    if (!spotifygtk_shortcut_matches (spotifygtk_settings_get_shortcut (settings, action), key, mods)) continue;
    if (typing && !spotifygtk_shortcut_allowed_while_typing (action, key, mods))
      return GDK_EVENT_PROPAGATE;
    g_hash_table_add (self->held_shortcuts, identity);
    dispatch_shortcut (self, action);
    return GDK_EVENT_STOP;
  }
  return GDK_EVENT_PROPAGATE;
}

static void
on_shortcut_released (GtkEventControllerKey *controller, guint key, guint code,
                      GdkModifierType mods, SpotifyGtkNativeWindow *self)
{
  (void) controller; (void) mods;
  g_hash_table_remove (self->held_shortcuts, GUINT_TO_POINTER (code ? code : key));
}

static void
on_window_active_changed (SpotifyGtkNativeWindow *self, GParamSpec *pspec, gpointer unused)
{
  (void) pspec; (void) unused;
  if (self->held_shortcuts && !gtk_window_is_active (GTK_WINDOW (self)))
    g_hash_table_remove_all (self->held_shortcuts);
}

static void
bind_shortcuts (GtkWidget *widget, SpotifyGtkNativeWindow *self)
{
  GtkEventController *keys = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (keys, GTK_PHASE_CAPTURE);
  g_signal_connect_object (keys, "key-pressed", G_CALLBACK (on_shortcut_pressed), self, 0);
  g_signal_connect_object (keys, "key-released", G_CALLBACK (on_shortcut_released), self, 0);
  gtk_widget_add_controller (widget, keys);
}

static void
on_shortcut_dialog_changed (SpotifyGtkNativeWindow *self, GParamSpec *pspec, gpointer unused)
{
  (void) pspec; (void) unused;
  if (!self->held_shortcuts) return;
  g_hash_table_remove_all (self->held_shortcuts);
  AdwDialog *dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self));
  if (!dialog || g_object_get_data (G_OBJECT (dialog), "shortcuts-bound")) return;
  g_object_set_data (G_OBJECT (dialog), "shortcuts-bound", GINT_TO_POINTER (1));
  bind_shortcuts (GTK_WIDGET (dialog), self);
}

static gint64
bounded_seek (gint64 position_ms, gint64 duration_ms)
{
  return duration_ms > 0 ? CLAMP (position_ms, (gint64) 0, duration_ms - 1)
                         : MAX (position_ms, 0);
}

static void
on_seek_requested (SpotifyGtkPlaybackBar *bar, gint64 position_ms, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  position_ms = bounded_seek (position_ms, self->current_track_duration_ms);
  if (control_remote (self, "seek_to", position_ms, NULL)) return;
  self->last_position_ms = position_ms;
  if (self->resume_pending && !spotifygtk_player_service_is_active (self->player)) {
    spotifygtk_native_window_set_progress (self, self->last_position_ms,
                                           self->current_track_duration_ms);
    mpris_emit_seeked (self);
    return;
  }
  spotifygtk_player_service_seek (self->player, self->last_position_ms);
  broadcast_playing_uri (self);
  mpris_emit_seeked (self);
  (void) bar;
}

static void
on_next_clicked (SpotifyGtkPlaybackBar *bar, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (control_remote (self, "skip_next", -1, NULL)) return;
  /* The scheduler already advanced its cursor for the buffered successor.
   * A manual Next during that overlap must not skip the first visible row. */
  SpotifyNativeTrack *prepared = prepared_queue_track (self);
  if (prepared) {
    gint64 position;
    const gchar *audible = spotifygtk_player_service_get_audible_position (self->player, &position);
    if (audible && !g_strcmp0 (audible, self->current_track_uri)) {
      SpotifyNativeTrack *copy = spotifygtk_native_track_copy (prepared);
      play_native_track (self, copy, FALSE);
      spotifygtk_native_track_free (copy);
      return;
    }
  }
  advance_next (self, FALSE);
  (void) bar;
}

static void
on_prev_clicked (SpotifyGtkPlaybackBar *bar, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (control_remote (self, "skip_prev", -1, NULL)) return;
  advance_prev (self);
  (void) bar;
}

static void show_playlist_create_dialog (SpotifyGtkNativeWindow *self);

static GtkWidget *
page_search_input (GtkWidget *widget)
{
  if (!widget || !gtk_widget_get_visible (widget)) return NULL;
  if (GTK_IS_SEARCH_ENTRY (widget)) return widget;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child;
       child = gtk_widget_get_next_sibling (child)) {
    GtkWidget *entry = page_search_input (child);
    if (entry) return entry;
  }
  return NULL;
}

static void
shortcut_volume (SpotifyGtkNativeWindow *self, gint volume)
{
  volume = CLAMP (volume, 0, 100);
  if (volume > 0) self->last_nonzero_volume = volume;
  spotifygtk_playback_bar_set_volume (self->playback_bar, volume);
  on_volume_changed (NULL, volume, self);
}

/* The only action/availability dispatcher. Keys and labels come from the
 * shared registry; these callbacks reuse mouse/MPRIS/Connect action paths. */
static gboolean
dispatch_shortcut (SpotifyGtkNativeWindow *self, SpotifyGtkShortcut action)
{
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  switch (action) {
    case SPOTIFYGTK_SHORTCUT_PLAY_PAUSE:
      if (!self->current_track_uri) return FALSE;
      if (self->remote_mode ? (self->remote_state && self->remote_state->playing) :
          spotifygtk_player_service_get_state (self->player) == SPOTIFYGTK_PLAYER_PLAYING)
        on_pause_clicked (NULL, self);
      else on_play_clicked (NULL, self);
      break;
    case SPOTIFYGTK_SHORTCUT_NEXT: on_next_clicked (NULL, self); break;
    case SPOTIFYGTK_SHORTCUT_PREVIOUS: on_prev_clicked (NULL, self); break;
    case SPOTIFYGTK_SHORTCUT_SEEK_FORWARD:
    case SPOTIFYGTK_SHORTCUT_SEEK_BACKWARD: {
      if (!self->current_track_uri || self->current_track_duration_ms <= 0 ||
          (!self->remote_mode && !spotifygtk_player_service_is_active (self->player))) return FALSE;
      gint64 position = CLAMP (self->last_position_ms, (gint64) 0, self->current_track_duration_ms);
      gint64 target = action == SPOTIFYGTK_SHORTCUT_SEEK_FORWARD
        ? position + MIN ((gint64) 10000, self->current_track_duration_ms - position)
        : MAX ((gint64) 0, position - 10000);
      on_seek_requested (NULL, target, self);
      break;
    }
    case SPOTIFYGTK_SHORTCUT_VOLUME_UP:
    case SPOTIFYGTK_SHORTCUT_VOLUME_DOWN:
      shortcut_volume (self, spotifygtk_playback_bar_get_volume (self->playback_bar) +
        (action == SPOTIFYGTK_SHORTCUT_VOLUME_UP ? 5 : -5));
      break;
    case SPOTIFYGTK_SHORTCUT_MUTE: {
      gint current = spotifygtk_playback_bar_get_volume (self->playback_bar);
      if (current > 0) self->last_nonzero_volume = current;
      shortcut_volume (self, current ? 0 : (self->last_nonzero_volume ? self->last_nonzero_volume : 100));
      break;
    }
    case SPOTIFYGTK_SHORTCUT_LIKE:
      if (!self->current_track_uri || !self->liked_uris) return FALSE;
      on_playback_like_toggled (NULL,
        !g_hash_table_contains (self->liked_uris, self->current_track_uri), self);
      break;
    case SPOTIFYGTK_SHORTCUT_HOME: navigate_to_page (self, "home"); break;
    case SPOTIFYGTK_SHORTCUT_SEARCH:
      navigate_to_page (self, "search");
      spotifygtk_search_page_focus_input (self->search_page);
      break;
    case SPOTIFYGTK_SHORTCUT_LIKED: navigate_to_page (self, "liked"); break;
    case SPOTIFYGTK_SHORTCUT_LIBRARY: navigate_to_page (self, "library"); break;
    case SPOTIFYGTK_SHORTCUT_SETTINGS: navigate_to_page (self, "settings"); break;
    case SPOTIFYGTK_SHORTCUT_BACK: nav_go (self, -1); break;
    case SPOTIFYGTK_SHORTCUT_FORWARD: nav_go (self, 1); break;
    case SPOTIFYGTK_SHORTCUT_FOCUS_SEARCH: {
      GtkWidget *entry = page_search_input (gtk_stack_get_visible_child (self->page_stack));
      if (entry) gtk_widget_grab_focus (entry);
      else {
        navigate_to_page (self, "search");
        spotifygtk_search_page_focus_input (self->search_page);
      }
      break;
    }
    case SPOTIFYGTK_SHORTCUT_QUEUE:
    case SPOTIFYGTK_SHORTCUT_LYRICS: {
      gboolean lyrics = action == SPOTIFYGTK_SHORTCUT_LYRICS;
      gboolean hide = gtk_widget_get_visible (GTK_WIDGET (self->now_playing_panel)) &&
        spotifygtk_now_playing_panel_is_lyrics (self->now_playing_panel) == lyrics;
      spotifygtk_native_window_set_queue_expanded (self, !hide);
      if (!hide) spotifygtk_now_playing_panel_show_view (self->now_playing_panel, lyrics);
      break;
    }
    case SPOTIFYGTK_SHORTCUT_DEVICES:
      if (!self->session || spotifygtk_native_session_get_state (self->session) != SPOTIFYGTK_SESSION_READY)
        return FALSE;
      spotifygtk_playback_bar_open_connect_dialog (self->playback_bar);
      break;
    case SPOTIFYGTK_SHORTCUT_CREATE_PLAYLIST: show_playlist_create_dialog (self); break;
    case SPOTIFYGTK_SHORTCUT_SCALE_UP:
    case SPOTIFYGTK_SHORTCUT_SCALE_DOWN: {
      guint percent = spotifygtk_presentation_step_scale (
        spotifygtk_settings_get_ui_scale (settings), action == SPOTIFYGTK_SHORTCUT_SCALE_UP);
      spotifygtk_settings_set_ui_scale (settings, percent,
        !spotifygtk_presentation_valid_scale (percent, FALSE));
      break;
    }
    default: return FALSE;
  }
  return TRUE;
}

/* ── MPRIS2 ───────────────────────────────────────────────────────────────
 *
 * Keep this in window.c: the window already owns the play context, current
 * display metadata, repeat/shuffle policy and player service. Exporting a
 * second state model would create exactly the drift MPRIS is meant to avoid.
 */
static const gchar mpris_xml[] =
  "<node>"
  " <interface name='org.mpris.MediaPlayer2'>"
  "  <method name='Raise'/><method name='Quit'/>"
  "  <property name='CanQuit' type='b' access='read'/>"
  "  <property name='CanRaise' type='b' access='read'/>"
  "  <property name='HasTrackList' type='b' access='read'/>"
  "  <property name='Identity' type='s' access='read'/>"
  "  <property name='DesktopEntry' type='s' access='read'/>"
  "  <property name='SupportedUriSchemes' type='as' access='read'/>"
  "  <property name='SupportedMimeTypes' type='as' access='read'/>"
  " </interface>"
  " <interface name='org.mpris.MediaPlayer2.Player'>"
  "  <method name='Next'/><method name='Previous'/><method name='Pause'/>"
  "  <method name='PlayPause'/><method name='Stop'/><method name='Play'/>"
  "  <method name='Seek'><arg direction='in' type='x' name='Offset'/></method>"
  "  <method name='SetPosition'>"
  "   <arg direction='in' type='o' name='TrackId'/>"
  "   <arg direction='in' type='x' name='Position'/>"
  "  </method>"
  "  <method name='OpenUri'><arg direction='in' type='s' name='Uri'/></method>"
  "  <signal name='Seeked'><arg type='x' name='Position'/></signal>"
  "  <property name='PlaybackStatus' type='s' access='read'/>"
  "  <property name='LoopStatus' type='s' access='readwrite'/>"
  "  <property name='Rate' type='d' access='readwrite'/>"
  "  <property name='Shuffle' type='b' access='readwrite'/>"
  "  <property name='Metadata' type='a{sv}' access='read'/>"
  "  <property name='Volume' type='d' access='readwrite'/>"
  "  <property name='Position' type='x' access='read'/>"
  "  <property name='MinimumRate' type='d' access='read'/>"
  "  <property name='MaximumRate' type='d' access='read'/>"
  "  <property name='CanGoNext' type='b' access='read'/>"
  "  <property name='CanGoPrevious' type='b' access='read'/>"
  "  <property name='CanPlay' type='b' access='read'/>"
  "  <property name='CanPause' type='b' access='read'/>"
  "  <property name='CanSeek' type='b' access='read'/>"
  "  <property name='CanControl' type='b' access='read'/>"
  " </interface>"
  "</node>";

static GDBusNodeInfo *mpris_node_info;

static const SpotifyNativeTrack *
mpris_current_track (SpotifyGtkNativeWindow *self)
{
  return self->current_track_uri && self->display_tracks
    ? g_hash_table_lookup (self->display_tracks, self->current_track_uri) : NULL;
}

static gchar *
mpris_track_path (const gchar *uri)
{
  if (!uri || !*uri)
    return g_strdup ("/org/mpris/MediaPlayer2/Track/NoTrack");
  GString *path = g_string_new ("/org/mpris/MediaPlayer2/Track/");
  for (const gchar *p = uri; *p; p++)
    g_string_append_c (path, g_ascii_isalnum (*p) ? *p : '_');
  return g_string_free (path, FALSE);
}

static GVariant *
mpris_metadata (SpotifyGtkNativeWindow *self)
{
  GVariantBuilder metadata;
  g_variant_builder_init (&metadata, G_VARIANT_TYPE ("a{sv}"));
  const SpotifyNativeTrack *track = mpris_current_track (self);
  g_autofree gchar *track_path = mpris_track_path (track ? track->uri : NULL);
  g_variant_builder_add (&metadata, "{sv}", "mpris:trackid",
                         g_variant_new_object_path (track_path));
  if (track) {
    if (track->name)
      g_variant_builder_add (&metadata, "{sv}", "xesam:title", g_variant_new_string (track->name));
    if (track->artists)
      g_variant_builder_add (&metadata, "{sv}", "xesam:artist", g_variant_new_strv (
          (const gchar *[]) { track->artists, NULL }, -1));
    g_variant_builder_add (&metadata, "{sv}", "mpris:length",
                           g_variant_new_int64 (MAX (track->duration_ms, 0) * 1000));
    g_variant_builder_add (&metadata, "{sv}", "xesam:url",
                           g_variant_new_string (track->uri ? track->uri : ""));
    if (track->album)
      g_variant_builder_add (&metadata, "{sv}", "xesam:album",
                             g_variant_new_string (track->album));
    if (track->cover_id && *track->cover_id) {
      g_autofree gchar *art = g_strdup_printf ("https://i.scdn.co/image/%s",
                                               track->cover_id);
      g_variant_builder_add (&metadata, "{sv}", "mpris:artUrl",
                             g_variant_new_string (art));
    }
  }
  return g_variant_builder_end (&metadata);
}

static gboolean
mpris_can_next (SpotifyGtkNativeWindow *self)
{
  if (self->remote_mode) return TRUE;
  gint pos = self->order_pos >= 0 ? self->order_pos
                                  : order_pos_of (self, self->context_index);
  return !g_queue_is_empty (self->user_queue) ||
    (self->order && pos >= 0 &&
     (pos + 1 < (gint) self->order->len || self->repeat != SPOTIFYGTK_REPEAT_OFF));
}

static gboolean
mpris_can_previous (SpotifyGtkNativeWindow *self)
{
  if (self->remote_mode) return TRUE;
  gint pos = self->order_pos >= 0 ? self->order_pos
                                  : order_pos_of (self, self->context_index);
  return self->order && (pos > 0 ||
    (self->repeat == SPOTIFYGTK_REPEAT_ALL && self->order->len > 0));
}

static const gchar *
mpris_playback_status (SpotifyGtkNativeWindow *self)
{
  if (self->remote_mode) return self->remote_state && self->remote_state->playing ? "Playing" : "Paused";
  SpotifyNativePlayerState state = spotifygtk_player_service_get_state (self->player);
  if (state == SPOTIFYGTK_PLAYER_PLAYING)
    return "Playing";
  if (state == SPOTIFYGTK_PLAYER_PAUSED)
    return "Paused";
  if (self->resume_pending && state == SPOTIFYGTK_PLAYER_IDLE)
    return "Paused";
  return "Stopped";
}

static GVariant *
mpris_get_property (GDBusConnection *connection, const gchar *sender,
                    const gchar *object_path, const gchar *interface_name,
                    const gchar *property_name, GError **error,
                    gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) connection; (void) sender; (void) object_path; (void) error;
  if (g_str_equal (interface_name, "org.mpris.MediaPlayer2")) {
    if (g_str_equal (property_name, "CanQuit")) return g_variant_new_boolean (TRUE);
    if (g_str_equal (property_name, "CanRaise")) return g_variant_new_boolean (TRUE);
    if (g_str_equal (property_name, "HasTrackList")) return g_variant_new_boolean (FALSE);
    if (g_str_equal (property_name, "Identity")) {
      const SpotifyNativeTrack *track = mpris_current_track (self);
      return g_variant_new_string (track && track->name && *track->name
                                    ? track->name : "SpotifyGTK");
    }
    if (g_str_equal (property_name, "DesktopEntry")) return g_variant_new_string ("com.github.spotifygtk.SpotifyNative");
    if (g_str_equal (property_name, "SupportedUriSchemes"))
      return g_variant_new_strv (NULL, 0);
    if (g_str_equal (property_name, "SupportedMimeTypes"))
      return g_variant_new_strv (NULL, 0);
  } else if (g_str_equal (interface_name, "org.mpris.MediaPlayer2.Player")) {
    if (g_str_equal (property_name, "PlaybackStatus")) return g_variant_new_string (mpris_playback_status (self));
    if (g_str_equal (property_name, "LoopStatus")) return g_variant_new_string (self->repeat == SPOTIFYGTK_REPEAT_ONE ? "Track" : self->repeat == SPOTIFYGTK_REPEAT_ALL ? "Playlist" : "None");
    if (g_str_equal (property_name, "Rate")) return g_variant_new_double (1.0);
    if (g_str_equal (property_name, "Shuffle")) return g_variant_new_boolean (self->shuffle);
    if (g_str_equal (property_name, "Metadata")) return mpris_metadata (self);
    if (g_str_equal (property_name, "Volume")) return g_variant_new_double (
      (self->remote_mode ? spotifygtk_playback_bar_get_volume (self->playback_bar) :
       spotifygtk_player_service_get_volume (self->player)) / 100.0);
    if (g_str_equal (property_name, "Position")) return g_variant_new_int64 (MAX (self->last_position_ms, 0) * 1000);
    if (g_str_equal (property_name, "MinimumRate") || g_str_equal (property_name, "MaximumRate")) return g_variant_new_double (1.0);
    if (g_str_equal (property_name, "CanGoNext")) return g_variant_new_boolean (mpris_can_next (self));
    if (g_str_equal (property_name, "CanGoPrevious")) return g_variant_new_boolean (mpris_can_previous (self));
    if (g_str_equal (property_name, "CanPlay")) return g_variant_new_boolean (self->current_track_uri != NULL);
    if (g_str_equal (property_name, "CanPause")) return g_variant_new_boolean (self->current_track_uri != NULL);
    if (g_str_equal (property_name, "CanSeek")) return g_variant_new_boolean (self->current_track_uri != NULL && self->current_track_duration_ms > 0);
    if (g_str_equal (property_name, "CanControl")) return g_variant_new_boolean (TRUE);
  }
  return NULL;
}

static gboolean
mpris_set_property (GDBusConnection *connection, const gchar *sender,
                    const gchar *object_path, const gchar *interface_name,
                    const gchar *property_name, GVariant *value, GError **error,
                    gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) connection; (void) sender; (void) object_path;
  if (!g_str_equal (interface_name, "org.mpris.MediaPlayer2.Player"))
    return FALSE;
  if (g_str_equal (property_name, "Volume")) {
    gint percent = (gint) CLAMP (g_variant_get_double (value) * 100.0, 0.0, 100.0);
    spotifygtk_playback_bar_set_volume (self->playback_bar, percent);
    on_volume_changed (NULL, percent, self);
    mpris_emit_player_changed (self, "Volume");
    return TRUE;
  }
  if (g_str_equal (property_name, "Shuffle")) {
    gboolean enabled = g_variant_get_boolean (value);
    if (control_remote (self, "set_shuffling_context", enabled, NULL)) return TRUE;
    gboolean was_smart = self->smart_shuffle;
    self->shuffle = enabled;
    self->smart_shuffle = FALSE;
    if (!was_smart || !smart_queue_restore (self)) {
      self->server_order = FALSE;
      rebuild_order (self, self->context_index);
    }
    spotifygtk_settings_set_shuffle (spotifygtk_settings_get_default (), enabled);
    spotifygtk_playback_bar_set_modes (self->playback_bar,
      enabled ? SPOTIFYGTK_SHUFFLE_NORMAL : SPOTIFYGTK_SHUFFLE_OFF, self->repeat);
    refresh_transport_and_queue (self);
    mpris_emit_player_changed (self, "Shuffle");
    return TRUE;
  }
  if (g_str_equal (property_name, "LoopStatus")) {
    const gchar *loop = g_variant_get_string (value, NULL);
    if (self->remote_mode) {
      on_repeat_changed (NULL, g_str_equal (loop, "Track") ? SPOTIFYGTK_REPEAT_ONE :
        g_str_equal (loop, "Playlist") ? SPOTIFYGTK_REPEAT_ALL : SPOTIFYGTK_REPEAT_OFF, self);
      return TRUE;
    }
    if (g_str_equal (loop, "None")) self->repeat = SPOTIFYGTK_REPEAT_OFF;
    else if (g_str_equal (loop, "Playlist")) self->repeat = SPOTIFYGTK_REPEAT_ALL;
    else if (g_str_equal (loop, "Track")) self->repeat = SPOTIFYGTK_REPEAT_ONE;
    else { g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS, "Unknown LoopStatus"); return FALSE; }
    spotifygtk_settings_set_repeat (spotifygtk_settings_get_default (), self->repeat);
    spotifygtk_playback_bar_set_modes (self->playback_bar,
      self->smart_shuffle ? SPOTIFYGTK_SHUFFLE_SMART : self->shuffle ? SPOTIFYGTK_SHUFFLE_NORMAL : SPOTIFYGTK_SHUFFLE_OFF,
      self->repeat);
    refresh_transport_and_queue (self);
    mpris_emit_player_changed (self, "LoopStatus");
    return TRUE;
  }
  if (g_str_equal (property_name, "Rate") && g_variant_get_double (value) == 1.0)
    return TRUE;
  g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_NOT_SUPPORTED,
               "Property %s cannot be changed", property_name);
  return FALSE;
}

static void
mpris_method_call (GDBusConnection *connection, const gchar *sender,
                   const gchar *object_path, const gchar *interface_name,
                   const gchar *method_name, GVariant *parameters,
                   GDBusMethodInvocation *invocation, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) connection; (void) sender; (void) object_path;
  if (g_str_equal (interface_name, "org.mpris.MediaPlayer2")) {
    if (g_str_equal (method_name, "Raise")) gtk_window_present (GTK_WINDOW (self));
    else if (g_str_equal (method_name, "Quit")) {
      save_playback_bookmark (self);
      g_application_quit (g_application_get_default ());
    }
    g_dbus_method_invocation_return_value (invocation, NULL);
    return;
  }
  if (g_str_equal (method_name, "Play") || g_str_equal (method_name, "Pause") ||
      g_str_equal (method_name, "PlayPause"))
    g_message ("window: MPRIS transport request %s", method_name);
  if (g_str_equal (method_name, "Next")) on_next_clicked (NULL, self);
  else if (g_str_equal (method_name, "Previous")) on_prev_clicked (NULL, self);
  else if (g_str_equal (method_name, "Pause")) on_pause_clicked (NULL, self);
  else if (g_str_equal (method_name, "Play")) on_play_clicked (NULL, self);
  else if (g_str_equal (method_name, "PlayPause")) {
    if (g_str_equal (mpris_playback_status (self), "Playing")) on_pause_clicked (NULL, self);
    else on_play_clicked (NULL, self);
  } else if (g_str_equal (method_name, "Stop")) {
    if (!control_remote (self, "pause", -1, NULL)) {
      save_playback_bookmark (self);
      g_clear_pointer (&self->last_audible_uri, g_free);
      spotifygtk_player_service_stop (self->player);
    }
  } else if (g_str_equal (method_name, "Seek")) {
    gint64 offset_us; g_variant_get (parameters, "(x)", &offset_us);
    self->last_position_ms = CLAMP (self->last_position_ms + offset_us / 1000,
                                    (gint64) 0, self->current_track_duration_ms);
    on_seek_requested (NULL, self->last_position_ms, self);
  } else if (g_str_equal (method_name, "SetPosition")) {
    const gchar *track_path; gint64 position_us;
    g_variant_get (parameters, "(&ox)", &track_path, &position_us);
    g_autofree gchar *current_path = mpris_track_path (self->current_track_uri);
    if (g_str_equal (track_path, current_path)) {
      self->last_position_ms = CLAMP (position_us / 1000, (gint64) 0,
                                      self->current_track_duration_ms);
      on_seek_requested (NULL, self->last_position_ms, self);
    }
  } else if (g_str_equal (method_name, "OpenUri")) {
    g_dbus_method_invocation_return_error (invocation, G_DBUS_ERROR,
      G_DBUS_ERROR_NOT_SUPPORTED, "Opening an arbitrary URI is not supported");
    return;
  }
  g_dbus_method_invocation_return_value (invocation, NULL);
}

static const GDBusInterfaceVTable mpris_vtable = {
  mpris_method_call, mpris_get_property, mpris_set_property, { 0 }
};

static void
mpris_emit_root_changed (SpotifyGtkNativeWindow *self, const gchar *property)
{
  if (!self->mpris_connection || !self->mpris_root_registration)
    return;
  GVariantBuilder changed, invalidated;
  g_variant_builder_init (&changed, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_init (&invalidated, G_VARIANT_TYPE ("as"));
  GVariant *value = mpris_get_property (self->mpris_connection, NULL,
    MPRIS_OBJECT_PATH, "org.mpris.MediaPlayer2", property, NULL, self);
  if (value)
    g_variant_builder_add (&changed, "{sv}", property, value);
  g_dbus_connection_emit_signal (self->mpris_connection, NULL, MPRIS_OBJECT_PATH,
    "org.freedesktop.DBus.Properties", "PropertiesChanged",
    g_variant_new ("(sa{sv}as)", "org.mpris.MediaPlayer2", &changed,
                   &invalidated), NULL);
}

static void
mpris_emit_player_changed (SpotifyGtkNativeWindow *self, const gchar *property)
{
  if (!self->mpris_connection || !self->mpris_player_registration)
    return;
  GVariantBuilder changed, invalidated;
  g_variant_builder_init (&changed, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_init (&invalidated, G_VARIANT_TYPE ("as"));
  GVariant *value = mpris_get_property (self->mpris_connection, NULL,
    MPRIS_OBJECT_PATH, "org.mpris.MediaPlayer2.Player", property, NULL, self);
  if (value)
    g_variant_builder_add (&changed, "{sv}", property, value);
  g_dbus_connection_emit_signal (self->mpris_connection, NULL, MPRIS_OBJECT_PATH,
    "org.freedesktop.DBus.Properties", "PropertiesChanged",
    g_variant_new ("(sa{sv}as)", "org.mpris.MediaPlayer2.Player", &changed,
                   &invalidated), NULL);
}

static void
mpris_emit_seeked (SpotifyGtkNativeWindow *self)
{
  if (self->mpris_connection && self->mpris_player_registration)
    g_dbus_connection_emit_signal (self->mpris_connection, NULL,
      MPRIS_OBJECT_PATH, "org.mpris.MediaPlayer2.Player", "Seeked",
      g_variant_new ("(x)", MAX (self->last_position_ms, 0) * 1000), NULL);
}

static void
mpris_bus_acquired (GDBusConnection *connection, const gchar *name,
                    gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  g_set_object (&self->mpris_connection, connection);
  GError *error = NULL;
  self->mpris_root_registration = g_dbus_connection_register_object (
    connection, MPRIS_OBJECT_PATH, mpris_node_info->interfaces[0],
    &mpris_vtable, self, NULL, &error);
  if (!self->mpris_root_registration) {
    g_warning ("MPRIS root registration failed: %s", error->message);
    g_clear_error (&error);
  }
  self->mpris_player_registration = g_dbus_connection_register_object (
    connection, MPRIS_OBJECT_PATH, mpris_node_info->interfaces[1],
    &mpris_vtable, self, NULL, &error);
  if (!self->mpris_player_registration) {
    g_warning ("MPRIS player registration failed: %s", error->message);
    g_clear_error (&error);
  }
  (void) name;
}

static void
mpris_start (SpotifyGtkNativeWindow *self)
{
  if (self->mpris_owner_id)
    return;
  if (!mpris_node_info) {
    GError *error = NULL;
    mpris_node_info = g_dbus_node_info_new_for_xml (mpris_xml, &error);
    if (!mpris_node_info) {
      g_warning ("MPRIS introspection parse failed: %s", error->message);
      g_clear_error (&error);
      return;
    }
  }
  self->mpris_owner_id = g_bus_own_name (G_BUS_TYPE_SESSION, MPRIS_BUS_NAME,
    G_BUS_NAME_OWNER_FLAGS_NONE, mpris_bus_acquired, NULL, NULL, self, NULL);
}

typedef struct {
  SpotifyGtkNativeWindow *window;
  gchar                  *uri;
  GtkEditable            *entry;
  gchar                  *name;
  guint                   account_generation;
  guint                   cache_epoch;
} PlaylistNameDialog;

static void
playlist_name_dialog_free (PlaylistNameDialog *dialog)
{
  g_object_unref (dialog->window);
  g_free (dialog->uri);
  g_free (dialog->name);
  g_free (dialog);
}

static void
publish_playlist_name (SpotifyGtkNativeWindow *self, const gchar *uri, const gchar *name)
{
  spotifygtk_context_page_update_title (self->context_page, uri, name);
  for (guint i = 0; i < self->nav_history->len; ++i) {
    NavEntry *entry = g_ptr_array_index (self->nav_history, i);
    if (!g_strcmp0 (entry->uri, uri)) {
      g_free (entry->title);
      entry->title = g_strdup (name);
    }
  }
}

static void
on_rename_done (gboolean ok, gint32 status, gpointer user_data)
{
  PlaylistNameDialog *rename = user_data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_object_ref (rename->window);
  g_autofree gchar *uri = g_strdup (rename->uri);
  g_autofree gchar *name = g_strdup (rename->name);
  guint generation = rename->account_generation;
  guint epoch = rename->cache_epoch;
  playlist_name_dialog_free (rename);
  if (generation != self->account_generation) return;
  if (!ok) {
    g_warning ("window: renaming the playlist failed (status %d)", status);
    return;
  }
  g_autofree gchar *old_name = NULL, *cover = NULL;
  spotifygtk_catalog_card_get (uri, &old_name, &cover);
  spotifygtk_catalog_card_put (uri, name, cover, epoch);
  playlist_card_publish (self, uri, name, cover);
  publish_playlist_name (self, uri, name);
  /* The rootlist carries no names, so the card's label comes from the
   * playlist itself and only a reload will show the new one. */
  note_local_write (self);
  reload_playlists (self);
}

static void
on_playlist_name_changed (GtkEditable *entry, gpointer user_data)
{
  AdwAlertDialog *alert = ADW_ALERT_DIALOG (user_data);
  g_autofree gchar *trimmed = g_strstrip (g_strdup (
    gtk_editable_get_text (entry)));
  adw_alert_dialog_set_response_enabled (alert, "save",
    *trimmed && strlen (trimmed) <= 256);
}

static void
on_playlist_name_chosen (GObject *source, GAsyncResult *result,
                         gpointer user_data)
{
  PlaylistNameDialog *dialog = user_data;
  const gchar *choice = adw_alert_dialog_choose_finish (
    ADW_ALERT_DIALOG (source), result);
  if (g_strcmp0 (choice, "save") == 0 && dialog->account_generation == dialog->window->account_generation) {
    g_autofree gchar *trimmed = g_strstrip (g_strdup (
      gtk_editable_get_text (dialog->entry)));
    if (!*trimmed || strlen (trimmed) > 256) {
      playlist_name_dialog_free (dialog);
      return;
    }
    if (!dialog->uri) {
      g_autofree gchar *created = spotifygtk_device_playlists_create (
        dialog->window->device_playlists, trimmed);
      if (created) {
        dialog->window->playlists_loaded = FALSE;
        reload_playlists (dialog->window);
      }
    } else if (g_str_has_prefix (dialog->uri, "local:playlist:")) {
      if (spotifygtk_device_playlists_rename (
            dialog->window->device_playlists, dialog->uri, trimmed)) {
        publish_playlist_name (dialog->window, dialog->uri, trimmed);
        dialog->window->playlists_loaded = FALSE;
        reload_playlists (dialog->window);
      }
    } else if (g_str_has_prefix (dialog->uri, "spotify:playlist:")) {
      SpotifyMercury *m = spotifygtk_native_session_get_mercury (
        dialog->window->session);
      if (m) {
        PlaylistNameDialog *rename = g_new0 (PlaylistNameDialog, 1);
        rename->window = g_object_ref (dialog->window);
        rename->uri = g_strdup (dialog->uri);
        rename->name = g_strdup (trimmed);
        rename->account_generation = dialog->window->account_generation;
        rename->cache_epoch = spotifygtk_catalog_cache_epoch ();
        spotifygtk_playlist_rename (m, dialog->uri, trimmed,
                                   on_rename_done, rename);
      }
    }
  }
  playlist_name_dialog_free (dialog);
}

static void
show_playlist_name_dialog (SpotifyGtkNativeWindow *self, const gchar *uri,
                           const gchar *name)
{
  AdwAlertDialog *alert = ADW_ALERT_DIALOG (adw_alert_dialog_new (
    uri ? "Rename playlist" : "New device playlist",
    uri && g_str_has_prefix (uri, "spotify:")
      ? "The new name will sync to Spotify."
      : "This playlist and its name stay on this device."));
  spotifygtk_dialog_prepare (ADW_DIALOG (alert));
  GtkWidget *entry = gtk_entry_new ();
  gtk_editable_set_text (GTK_EDITABLE (entry), name ? name : "");
  gtk_entry_set_placeholder_text (GTK_ENTRY (entry), "Playlist name");
  gtk_entry_set_activates_default (GTK_ENTRY (entry), TRUE);
  gtk_widget_set_margin_top (entry, 12);
  adw_alert_dialog_set_extra_child (alert, entry);
  adw_alert_dialog_add_responses (alert,
    "cancel", "Cancel", "save", uri ? "Rename" : "Create", NULL);
  adw_alert_dialog_set_default_response (alert, "save");
  adw_alert_dialog_set_close_response (alert, "cancel");
  g_signal_connect (entry, "changed",
                    G_CALLBACK (on_playlist_name_changed), alert);
  on_playlist_name_changed (GTK_EDITABLE (entry), alert);
  PlaylistNameDialog *dialog = g_new0 (PlaylistNameDialog, 1);
  dialog->window = g_object_ref (self);
  dialog->account_generation = self->account_generation;
  dialog->uri = g_strdup (uri);
  dialog->entry = GTK_EDITABLE (entry);
  adw_alert_dialog_choose (alert, GTK_WIDGET (self), NULL,
                           on_playlist_name_chosen, dialog);
  if (name && *name)
    gtk_editable_select_region (GTK_EDITABLE (entry), 0, -1);
}

static void
on_album_rename (SpotifyGtkAlbumGrid *grid, const gchar *uri, const gchar *name,
                 const gchar *cover_id, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) grid; (void) cover_id;
  if (!uri || !(g_str_has_prefix (uri, "spotify:playlist:") ||
                g_str_has_prefix (uri, "local:playlist:")))
    return;
  show_playlist_name_dialog (self, uri, name);
}

typedef struct {
  GWeakRef window, dialog;
  guint account_generation;
  gchar *uri, *name;
  GBytes *image;
  SpotifyNativeTrack *seed;
} PlaylistCreateAttempt;

static void
playlist_create_attempt_free (PlaylistCreateAttempt *attempt)
{
  g_weak_ref_clear (&attempt->window); g_weak_ref_clear (&attempt->dialog);
  g_free (attempt->uri); g_free (attempt->name);
  g_clear_pointer (&attempt->image, g_bytes_unref);
  spotifygtk_native_track_free (attempt->seed); g_free (attempt);
}

static void
playlist_attempt_complete (PlaylistCreateAttempt *attempt, const gchar *error)
{
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&attempt->window);
  g_autoptr(SpotifyGtkPlaylistCreateDialog) dialog = g_weak_ref_get (&attempt->dialog);
  gboolean current = self && self->account_generation == attempt->account_generation;
  if (dialog) spotifygtk_playlist_create_dialog_complete (dialog, current ? error : "Your sign-in changed. Close this dialog and try again.");
  if (current && attempt->uri) {
    note_local_write (self); self->playlists_loaded = FALSE; reload_playlists (self);
  }
  playlist_create_attempt_free (attempt);
}

static void
playlist_seed_added (gboolean ok, gint32 status, gpointer data)
{
  PlaylistCreateAttempt *attempt = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&attempt->window);
  if (self && self->account_generation == attempt->account_generation && !ok) {
    if (spotifygtk_playlist_write_uncertain (status))
      unconfirmed_add (self, attempt->uri);
    else
      notice_show (self->feedback, NOTICE_ERROR, NULL, "Playlist created without the song",
                   "Open the playlist to add the track again.", NULL);
  }
  /* The playlist already exists. Close the wizard so Create cannot repeat it. */
  playlist_attempt_complete (attempt, NULL);
}

static void
playlist_attempt_add_seed (PlaylistCreateAttempt *attempt)
{
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&attempt->window);
  if (!self || self->account_generation != attempt->account_generation) {
    playlist_attempt_complete (attempt, "Your sign-in changed."); return;
  }
  if (!attempt->seed) { playlist_attempt_complete (attempt, NULL); return; }
  if (g_str_has_prefix (attempt->uri, "local:") || g_str_has_prefix (attempt->seed->uri, "local:")) {
    gboolean ok = spotifygtk_device_playlists_add (self->device_playlists, attempt->uri, attempt->seed);
    playlist_attempt_complete (attempt, ok ? NULL : "The playlist exists, but the song could not be added."); return;
  }
  SpotifyMercury *mercury = spotifygtk_native_session_get_mercury (self->session);
  if (!mercury) { playlist_attempt_complete (attempt, "The playlist exists. Reconnect to add the song."); return; }
  const gchar *uris[] = { attempt->seed->uri };
  spotifygtk_playlist_add_tracks (mercury, attempt->uri, uris, 1, playlist_seed_added, attempt);
}

static void
playlist_artwork_saved (GObject *source, GAsyncResult *result, gpointer data)
{
  PlaylistCreateAttempt *attempt = data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&attempt->window);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *cover = NULL;
  gboolean local = g_str_has_prefix (attempt->uri, "local:");
  if (local) {
    if (self && spotifygtk_device_playlists_set_artwork_finish (self->device_playlists, result, &error)) {
      g_autoptr(GPtrArray) lists = spotifygtk_device_playlists_list (self->device_playlists);
      for (guint i = 0; i < lists->len; i++) {
        SpotifyGtkDevicePlaylistInfo *info = lists->pdata[i];
        if (g_strcmp0 (info->uri, attempt->uri) == 0) cover = g_strdup (info->cover_id);
      }
    }
  } else cover = spotifygtk_native_session_set_playlist_artwork_finish (SPOTIFYGTK_NATIVE_SESSION (source), result, &error);
  if (!self || self->account_generation != attempt->account_generation) {
    playlist_attempt_complete (attempt, "Your sign-in changed."); return;
  }
  if (error) {
    playlist_attempt_complete (attempt, local
      ? "Couldn’t save the cover on this device. Check available storage and try again."
      : "Couldn’t update the cover. Check your connection and try again.");
    return;
  }
  if (cover && *cover) {
    if (!local) spotifygtk_catalog_card_put (attempt->uri, attempt->name, cover, spotifygtk_catalog_cache_epoch ());
    playlist_card_publish (self, attempt->uri, attempt->name, cover);
    spotifygtk_context_page_update_artwork (self->context_page, attempt->uri, cover);
    GPtrArray *grids = spotifygtk_home_page_get_grids (self->home_page);
    for (guint i = 0; grids && i < grids->len; i++)
      spotifygtk_album_grid_resolve_card (grids->pdata[i], attempt->uri, attempt->name, "Playlist", cover);
    spotifygtk_settings_update_pin_cover (spotifygtk_settings_get_default (), attempt->uri, cover);
  }
  playlist_attempt_add_seed (attempt);
}

static void
playlist_attempt_apply_artwork (PlaylistCreateAttempt *attempt)
{
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&attempt->window);
  g_autoptr(SpotifyGtkPlaylistCreateDialog) dialog = g_weak_ref_get (&attempt->dialog);
  if (!self || self->account_generation != attempt->account_generation) {
    playlist_attempt_complete (attempt, "Your sign-in changed."); return;
  }
  /* Retrying artwork or adding a song must reuse the already-created URI. */
  if (dialog) g_object_set_data_full (G_OBJECT (dialog), "created-playlist-uri", g_strdup (attempt->uri), g_free);
  if (!attempt->image) { playlist_attempt_add_seed (attempt); return; }
  if (g_str_has_prefix (attempt->uri, "local:"))
    spotifygtk_device_playlists_set_artwork (self->device_playlists, attempt->uri,
      attempt->image, NULL, playlist_artwork_saved, attempt);
  else
    spotifygtk_native_session_set_playlist_artwork (self->session, attempt->uri,
      attempt->image, NULL, playlist_artwork_saved, attempt);
}

static void
on_playlist_created (gboolean ok, gint32 status, const gchar *uri, gpointer data)
{
  PlaylistCreateAttempt *attempt = data;
  if (!ok || !uri || !g_str_has_prefix (uri, "spotify:playlist:")) {
    g_warning ("playlist: create failed (status %d)", status);
    playlist_attempt_complete (attempt, "Couldn’t confirm playlist creation. Check your library before trying again.");
    return;
  }
  attempt->uri = g_strdup (uri); playlist_attempt_apply_artwork (attempt);
}

static PlaylistCreateAttempt *
playlist_attempt_new (SpotifyGtkNativeWindow *self, SpotifyGtkPlaylistCreateDialog *dialog, const gchar *name)
{
  PlaylistCreateAttempt *attempt = g_new0 (PlaylistCreateAttempt, 1);
  g_weak_ref_init (&attempt->window, self); g_weak_ref_init (&attempt->dialog, dialog);
  attempt->account_generation = self->account_generation; attempt->name = g_strdup (name);
  attempt->image = spotifygtk_playlist_create_dialog_dup_artwork (dialog);
  const SpotifyNativeTrack *seed = g_object_get_data (G_OBJECT (dialog), "seed-track");
  if (seed) attempt->seed = spotifygtk_native_track_copy (seed);
  return attempt;
}

static void
on_playlist_create_requested (SpotifyGtkPlaylistCreateDialog *dialog, gboolean spotify,
  const gchar *name, SpotifyGtkNativeWindow *self)
{
  if (!name || !*name || strlen (name) > 256 || !g_utf8_validate (name, -1, NULL)) {
    spotifygtk_playlist_create_dialog_complete (dialog, "Enter a valid playlist name (up to 256 bytes)."); return;
  }
  guint opened = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (dialog), "account-generation"));
  if (opened != self->account_generation) {
    spotifygtk_playlist_create_dialog_complete (dialog, "Your sign-in changed. Close this dialog and try again."); return;
  }
  PlaylistCreateAttempt *attempt = playlist_attempt_new (self, dialog, name);
  const gchar *created = g_object_get_data (G_OBJECT (dialog), "created-playlist-uri");
  if (created) { attempt->uri = g_strdup (created); playlist_attempt_apply_artwork (attempt); return; }
  if (!spotify) {
    attempt->uri = spotifygtk_device_playlists_create (self->device_playlists, name);
    if (!attempt->uri) playlist_attempt_complete (attempt, "Could not create the device playlist.");
    else playlist_attempt_apply_artwork (attempt);
    return;
  }
  SpotifyMercury *mercury = spotifygtk_native_session_get_mercury (self->session);
  g_autofree gchar *username = spotifygtk_native_session_dup_username (self->session);
  if (!mercury || !username || !*username) {
    playlist_attempt_complete (attempt, "Sign in to create a Spotify playlist, or go back to choose a device playlist."); return;
  }
  spotifygtk_playlist_create (mercury, username, name, on_playlist_created, attempt);
}

static void
on_playlist_artwork_requested (SpotifyGtkPlaylistCreateDialog *dialog, GBytes *image, gpointer data)
{
  SpotifyGtkNativeWindow *self = data;
  if (GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (dialog), "account-generation")) != self->account_generation) {
    spotifygtk_playlist_create_dialog_complete (dialog, "Your sign-in changed. Close this dialog and try again."); return;
  }
  PlaylistCreateAttempt *attempt = playlist_attempt_new (self, dialog,
    g_object_get_data (G_OBJECT (dialog), "playlist-name"));
  attempt->uri = g_strdup (g_object_get_data (G_OBJECT (dialog), "playlist-uri"));
  g_clear_pointer (&attempt->image, g_bytes_unref); attempt->image = g_bytes_ref (image);
  playlist_attempt_apply_artwork (attempt);
}

static void
on_playlist_artwork_edit (SpotifyGtkAlbumGrid *grid, const gchar *uri, const gchar *name,
  const gchar *cover_id, gpointer data)
{
  SpotifyGtkNativeWindow *self = data;
  if (!uri || !(g_str_has_prefix (uri, "spotify:playlist:") || g_str_has_prefix (uri, "local:playlist:"))) return;
  SpotifyGtkPlaylistCreateDialog *dialog = spotifygtk_playlist_artwork_dialog_new ();
  spotifygtk_dialog_prepare (ADW_DIALOG (dialog));
  g_object_set_data_full (G_OBJECT (dialog), "playlist-uri", g_strdup (uri), g_free);
  g_object_set_data_full (G_OBJECT (dialog), "playlist-name", g_strdup (name ?: "Playlist"), g_free);
  g_object_set_data (G_OBJECT (dialog), "account-generation", GUINT_TO_POINTER (self->account_generation));
  g_signal_connect_object (dialog, "artwork-requested", G_CALLBACK (on_playlist_artwork_requested), self, 0);
  adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (self)); (void) grid; (void) cover_id;
}

static void
show_playlist_create_dialog_for_track (SpotifyGtkNativeWindow *self, const SpotifyNativeTrack *track)
{
  g_autofree gchar *username = spotifygtk_native_session_dup_username (self->session);
  gboolean available = spotifygtk_native_session_get_mercury (self->session) &&
    username && *username;
  SpotifyGtkPlaylistCreateDialog *dialog = spotifygtk_playlist_create_dialog_new (available);
  spotifygtk_dialog_prepare (ADW_DIALOG (dialog));
  if (track) g_object_set_data_full (G_OBJECT (dialog), "seed-track",
    spotifygtk_native_track_copy (track), (GDestroyNotify) spotifygtk_native_track_free);
  g_object_set_data (G_OBJECT (dialog), "account-generation",
                     GUINT_TO_POINTER (self->account_generation));
  g_signal_connect_object (dialog, "create-requested",
    G_CALLBACK (on_playlist_create_requested), self, 0);
  adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (self));
}

static void
show_playlist_create_dialog (SpotifyGtkNativeWindow *self)
{
  show_playlist_create_dialog_for_track (self, NULL);
}

static void
on_new_device_playlist (GtkButton *button, gpointer user_data)
{
  show_playlist_create_dialog (user_data);
  (void) button;
}

static void
on_library_playlists_requested (SpotifyGtkLibraryPage *page, SpotifyGtkNativeWindow *self)
{
  if (!self->playlists_loaded && !self->playlists_loading)
    reload_playlists (self);
  (void) page;
}

static void
on_library_new_playlist (SpotifyGtkLibraryPage *page, gpointer user_data)
{
  show_playlist_create_dialog (user_data);
  (void) page;
}

/*
 * A controller pressed a transport button.
 *
 * The command has already been acknowledged by the protocol layer; this is
 * only the acting-on-it. Endpoints we cannot honour yet are logged rather than
 * silently dropped, because "the phone's button did nothing" is otherwise
 * indistinguishable from a broken connection.
 */
static void
on_session_remote_command (SpotifyNativeSession *session, const gchar *endpoint,
                           gint64 value, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) session;

  if (!endpoint)
    return;
  if (!native_auth_has_credentials (self->auth))
    return;

  g_message ("window: remote command %s", endpoint);

  /* A cluster naming another active device is the ownership handoff itself;
   * no separate pause command is guaranteed. Pause without publishing state,
   * because an ordinary report for the still-loaded track would immediately
   * try to reclaim ownership and recreate two simultaneous outputs. */
  if (g_strcmp0 (endpoint, "connect_ownership_lost") == 0) {
    self->transfer_generation++;
    enter_remote_playback (self);
    return;
  }

  if (g_strcmp0 (endpoint, "pause") == 0 || g_strcmp0 (endpoint, "resume") == 0)
    record_transport_intent (self);

  if (g_strcmp0 (endpoint, "pause") == 0)
    spotifygtk_player_service_pause (self->player);
  else if (g_strcmp0 (endpoint, "resume") == 0)
    spotifygtk_player_service_resume (self->player);
  else if (g_strcmp0 (endpoint, "seek_to") == 0) {
    self->last_position_ms = bounded_seek (value, self->current_track_duration_ms);
    spotifygtk_player_service_seek (self->player, self->last_position_ms);
  }
  else if (g_strcmp0 (endpoint, "skip_next") == 0)
    advance_next (self, FALSE);
  else if (g_strcmp0 (endpoint, "skip_prev") == 0)
    advance_prev (self);
  else if (g_strcmp0 (endpoint, "set_volume") == 0) {
    gint volume = CLAMP (value, 0, 100);
    spotifygtk_player_service_set_volume (self->player, volume);
    spotifygtk_native_session_set_connect_volume (self->session, volume);
    spotifygtk_playback_bar_set_volume (self->playback_bar, volume);
    spotifygtk_settings_set_volume (spotifygtk_settings_get_default (), volume);
  }
  else if (g_strcmp0 (endpoint, "set_options") == 0 ||
           g_strcmp0 (endpoint, "set_shuffling_context") == 0) {
    gboolean was_smart = self->smart_shuffle;
    self->shuffle = value != 0;
    self->smart_shuffle = value == 2 && !play_context_has_local_tracks (self);
    gboolean restored = FALSE;
    if (self->smart_shuffle && !was_smart) {
      smart_queue_save_and_discard (self);
      smart_queue_fetch (self);
    } else if (!self->smart_shuffle && was_smart) {
      restored = smart_queue_restore (self);
    }
    if (!self->smart_shuffle && !restored) {
      self->server_order = FALSE;
      rebuild_order (self, self->context_index);
    }
    spotifygtk_settings_set_shuffle (spotifygtk_settings_get_default (),
                                      self->shuffle);
    refresh_transport_and_queue (self);
    spotifygtk_playback_bar_set_modes (
      self->playback_bar,
      self->smart_shuffle ? SPOTIFYGTK_SHUFFLE_SMART :
      self->shuffle ? SPOTIFYGTK_SHUFFLE_NORMAL : SPOTIFYGTK_SHUFFLE_OFF,
      self->repeat);
  }
  else
    g_message ("window: %s is acknowledged but not acted on yet", endpoint);

  broadcast_playing_uri (self);
}

/*
 * Another client handed playback to this device.
 *
 * Arrives from the dealer, via the session, because starting playback is this
 * window's job and not the protocol layer's. Resolving the track for its
 * title and artwork is deliberately not waited on: the transfer says play,
 * and the row can catch up.
 */
/* What a transfer asked for, held while its metadata is fetched. */
typedef struct {
  SpotifyGtkNativeWindow *window;   /* weak */
  gchar                  *uri;
  gchar                  *context_uri;
  gint64                  position_ms;
  gboolean                paused;
  guint                   shuffle_mode;
  gboolean                server_order;
  guint                   generation;
} TransferAdopt;

static void
transfer_adopt_free (TransferAdopt *a)
{
  if (a->window)
    g_object_remove_weak_pointer (G_OBJECT (a->window), (gpointer *) &a->window);
  g_free (a->uri);
  g_free (a->context_uri);
  g_free (a);
}

static void
on_transfer_track_resolved (GObject *source, GAsyncResult *res, gpointer user_data)
{
  TransferAdopt *a = user_data;
  g_autoptr(GError) err = NULL;
  g_autoptr(GPtrArray) tracks = spotifygtk_native_session_load_tracks_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), res, &err);

  /* A window that went away, or a newer transfer that has already been
   * adopted: either way this answer is stale. */
  if (!a->window || a->generation != a->window->transfer_generation) {
    transfer_adopt_free (a);
    return;
  }

  SpotifyGtkNativeWindow *self = a->window;

  if (!tracks || tracks->len == 0) {
    g_warning ("window: could not resolve the transferred track %s: %s",
               a->uri, err ? err->message : "no tracks came back");
    transfer_adopt_free (a);
    return;
  }

  const SpotifyNativeTrack *track = NULL;
  for (guint i = 0; i < tracks->len; i++) {
    const SpotifyNativeTrack *candidate = g_ptr_array_index (tracks, i);
    if (g_strcmp0 (candidate->uri, a->uri) == 0) {
      track = candidate;
      break;
    }
  }
  if (!track) {
    g_warning ("window: transferred track %s was absent from its context",
               a->uri);
    transfer_adopt_free (a);
    return;
  }

  /* Adopt the sequence from the transfer itself. For Smart Shuffle it is the
   * only sequence containing the server-injected recommendations; resolving
   * the playlist again would reduce it to the user's saved tracks. */
  g_clear_pointer (&self->play_context, g_ptr_array_unref);
  self->play_context = g_steal_pointer (&tracks);
  g_clear_pointer (&self->play_context_uri, g_free);
  self->play_context_uri = g_strdup (a->context_uri);
  self->shuffle = a->shuffle_mode != 0;
  self->smart_shuffle = a->shuffle_mode == 2;
  self->server_order = a->server_order;
  self->context_index = -1;
  for (guint i = 0; i < self->play_context->len; i++) {
    const SpotifyNativeTrack *candidate = g_ptr_array_index (self->play_context, i);
    if (g_strcmp0 (candidate->uri, a->uri) == 0) {
      self->context_index = (gint) i;
      track = candidate;
      break;
    }
  }
  rebuild_order (self, self->context_index);
  spotifygtk_playback_bar_set_modes (
    self->playback_bar,
    self->smart_shuffle ? SPOTIFYGTK_SHUFFLE_SMART :
    self->shuffle ? SPOTIFYGTK_SHUFFLE_NORMAL : SPOTIFYGTK_SHUFFLE_OFF,
    self->repeat);

  /*
   * A transfer is a statement of desired state, not a "play this".
   *
   * Every button on the controller arrives here as a full transfer -- pausing
   * from a phone sends one naming the track it is already on, with paused set.
   * Starting playback unconditionally therefore restarted the track from the
   * beginning on every pause, and reported position 0 back, which the phone
   * answered with another transfer correcting us: a loop that reads as the
   * device connecting forever.
   *
   * So only start what is not already started, and otherwise just move to the
   * position and play state being asked for.
   */
  gint64 audible_position = 0;
  const gchar *audible = spotifygtk_player_service_get_audible_position (self->player, &audible_position);
  gboolean already_current =
    g_strcmp0 (audible ? audible : self->local_player_uri, track->uri) == 0 &&
    spotifygtk_player_service_is_active (self->player);

  /* Only commands addressed to this receiver (and its active Smart Shuffle
   * queue) reach this path. An explicit transfer back must work even while
   * the previously active device is still yielding its ownership. */

  if (!already_current) {
    /*
     * Go in by the same door a click uses.
     *
     * Calling the player directly plays the audio and nothing else: the title,
     * cover, progress and the uri every list highlights all stay on whatever
     * was playing before. Worse, that stale uri is what gets reported back to
     * Spotify, so the device answers a transfer by claiming to play a
     * different track than the one it was handed.
     */
    play_native_track (self, track, FALSE);
  } else {
    g_message ("window: already on %s; adopting position and play state only",
               track->uri);
  }

  /*
   * Only seek if the position being asked for is not the one already playing.
   *
   * Every controller button arrives as a transfer carrying the position it
   * believes we are at, so pausing and resuming from a phone asked for a seek
   * to where the track already was. That is not free: a seek drops the
   * buffered audio and refetches a landing window, and when that fetch stalls
   * the whole track waits on it -- 25 seconds in one observed case, after
   * which the track was abandoned and the next one started. The delay between
   * pressing pause and hearing anything was that refetch, not the pause.
   *
   * The tolerance is generous because the controller's idea of the position
   * and ours differ by however long the round trip took.
   */
  const gint64 SEEK_TOLERANCE_MS = 3000;
  a->position_ms = bounded_seek (a->position_ms, track->duration_ms);
  gint64 drift = ABS (a->position_ms - (audible && already_current
                                      ? audible_position : self->last_position_ms));

  if (a->position_ms > 0 && (!already_current || drift > SEEK_TOLERANCE_MS))
    spotifygtk_player_service_seek (self->player, a->position_ms);
  else if (a->position_ms > 0)
    g_message ("window: already within %" G_GINT64_FORMAT "ms of %"
               G_GINT64_FORMAT "ms; not seeking", drift, a->position_ms);

  /*
   * Apply the play state to the engine that ends up sounding, not the one on
   * its way out.
   *
   * Starting a track spins up a new engine, and it comes up playing. Pausing
   * before that only pauses the engine being replaced, so a transfer handing
   * over a *paused* track produced a device that was playing -- the phone saw
   * it ignore the one thing it asked for, reasserted itself, and the handover
   * never completed. The server had already made us the active device by then;
   * we lost it again three seconds later.
   *
   * When the track is already current there is no new engine coming, so act
   * now. Otherwise remember it and let the now-playing handler apply it.
   */
  if (already_current) {
    if (a->paused)
      spotifygtk_player_service_pause (self->player);
    else if (spotifygtk_player_service_is_paused (self->player))
      spotifygtk_player_service_resume (self->player);
  } else {
    self->pending_paused = a->paused;
    g_free (self->pending_pause_uri);
    self->pending_pause_uri = g_strdup (track->uri);
    g_message ("window: %s should come up %s; holding until it sounds",
               track->uri, a->paused ? "paused" : "playing");
  }

  self->last_position_ms = a->position_ms;
  broadcast_playing_uri (self);
  transfer_adopt_free (a);
}

static void
on_session_transfer_requested (SpotifyNativeSession *session, const gchar *uri,
                               const gchar *context_uri, gchar **track_uris,
                               gint64 position_ms, gboolean paused,
                               guint shuffle_mode,
                               gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  restore_local_playback (self);

  if (!uri || !*uri)
    return;

  guint n_uris = track_uris ? g_strv_length (track_uris) : 0;
  g_message ("window: transfer -> %s at %" G_GINT64_FORMAT
             " ms (%s), context=%s tracks=%u shuffle=%s",
             uri, position_ms, paused ? "paused" : "playing",
             context_uri ? context_uri : "(none)", n_uris,
             shuffle_mode == 2 ? "smart" : shuffle_mode == 1 ? "on" : "off");

  if (shuffle_mode == 2 && n_uris > 0) {
    /* The server's queue outranks the song-radio fallback. Stop an in-flight
     * fallback from replacing this authoritative sequence after it resolves. */
    self->smart_generation++;
  } else if (shuffle_mode != 2) {
    self->smart_generation++;
    smart_saved_queue_clear (self);
  }

  /* A transfer names a track and nothing else, so the metadata every other
   * play path already has has to be fetched before anything can be rendered.
   * A bare track uri resolves through context-resolve like any other context. */
  TransferAdopt *a = g_new0 (TransferAdopt, 1);
  a->window      = self;
  a->uri         = g_strdup (uri);
  a->context_uri = g_strdup (context_uri);
  a->position_ms = position_ms;
  a->paused      = paused;
  a->shuffle_mode = shuffle_mode;
  a->server_order = n_uris > 0;
  a->generation  = ++self->transfer_generation;
  g_object_add_weak_pointer (G_OBJECT (self), (gpointer *) &a->window);

  if (n_uris > 0)
    spotifygtk_native_session_load_track_uris (
      session, (const gchar *const *) track_uris, n_uris, NULL,
      on_transfer_track_resolved, a);
  else
    spotifygtk_native_session_load_tracks (
      session, context_uri && *context_uri ? context_uri : uri,
      context_uri && *context_uri ? 0 : 1, NULL,
      on_transfer_track_resolved, a);
}

static void
add_card_context (GHashTable *contexts, const gchar *uri)
{
  if (uri
      && (g_str_has_prefix (uri, "spotify:album:")
          || g_str_has_prefix (uri, "spotify:playlist:")
          || g_str_has_prefix (uri, "spotify:artist:")
          || g_str_has_prefix (uri, "local:album:")
          || g_str_has_prefix (uri, "local:playlist:")))
    g_hash_table_add (contexts, g_strdup (uri));
}

static void
sync_card_playback (SpotifyGtkNativeWindow *self, const gchar *uri,
                    const gchar *context, gboolean playing)
{
  GHashTable *contexts
      = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  /* A card identifies the playback origin, not membership of the current song.
   * Search/direct-song playback without a card context leaves cards unmarked. */
  if (uri)
    add_card_context (contexts, context);
  gboolean same = self->card_playback_contexts
                  && self->card_playing == !!playing
                  && g_hash_table_size (contexts)
                         == g_hash_table_size (self->card_playback_contexts);
  GHashTableIter keys;
  gpointer key;
  g_hash_table_iter_init (&keys, contexts);
  while (same && g_hash_table_iter_next (&keys, &key, NULL))
    same = g_hash_table_contains (self->card_playback_contexts, key);
  if (same)
    {
      g_hash_table_unref (contexts);
      return;
    }
  g_clear_pointer (&self->card_playback_contexts, g_hash_table_unref);
  self->card_playback_contexts = contexts;
  self->card_playing = !!playing;
  for (guint i = 0; self->card_grids && i < self->card_grids->len; i++)
    spotifygtk_album_grid_set_playback_contexts (self->card_grids->pdata[i],
                                                 contexts, playing);
}

/*
 * Tell every list which row is current.
 *
 * One place, because there are three moments it has to happen -- the player
 * changing state, a page rebuilding its rows, and one track handing over to
 * the next -- and the third was missing. A gapless handover changes the
 * sounding track without changing the player's state, so the equaliser stayed
 * on whichever row was current at the last state change and the list disagreed
 * with the playback bar until something else happened to refresh it.
 */
static void
broadcast_playing_uri (SpotifyGtkNativeWindow *self)
{
  if (self->remote_mode || spotifygtk_native_session_is_remote_playback (self->session)) return;
  gboolean is_playing =
    spotifygtk_player_service_get_state (self->player) == SPOTIFYGTK_PLAYER_PLAYING;
  const gchar *uri = self->current_track_uri;

  /* Spotify Connect needs the same news: a device registered as active while
   * reporting nothing playing gets dropped. */
  if (self->session && !self->resume_pending)
    spotifygtk_native_session_report_playback (
                                               self->session,
                                               uri && g_str_has_prefix (uri, "spotify:") ? uri : NULL,
                                               uri && g_str_has_prefix (uri, "spotify:")
                                                 ? self->play_context_uri : NULL,
                                               uri && g_str_has_prefix (uri, "spotify:")
                                                 ? self->last_position_ms : 0,
                                               uri && g_str_has_prefix (uri, "spotify:") && is_playing,
                                               self->smart_shuffle ? 2 :
                                               self->shuffle ? 1 : 0);

  sync_local_indicators (self, uri, spotifygtk_player_service_get_state (self->player));
}

/* === Player state === */
static void
on_prepare_next (SpotifyNativePlayerService *player, SpotifyGtkNativeWindow *self)
{
  if (!self->remote_mode && self->current_track_uri)
    advance_next (self, TRUE);
  (void) player;
}

static void
on_player_state_changed (SpotifyNativePlayerService *player,
                         gint state,
                         const gchar *message,
                         gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (self->remote_mode) return;
  if (state == SPOTIFYGTK_PLAYER_PAUSED)
    save_playback_bookmark (self);

  /* A failed handover never produces now-playing-changed. Once the outgoing
   * audio ends, target Try again at the failed selection from its own start. */
  if ((state == SPOTIFYGTK_PLAYER_ERROR || state == SPOTIFYGTK_PLAYER_UNAVAILABLE) &&
      self->awaiting_uri && !self->suppress_outgoing_position && self->display_tracks) {
    const SpotifyNativeTrack *next = g_hash_table_lookup (self->display_tracks, self->awaiting_uri);
    if (next)
      display_track_start (self, next);
  }

  /* Nothing is going to arrive to release the latch now, and leaving it set
   * would freeze the progress bar for the rest of the session. */
  if (state == SPOTIFYGTK_PLAYER_IDLE || state == SPOTIFYGTK_PLAYER_ERROR ||
      state == SPOTIFYGTK_PLAYER_UNAVAILABLE)
    g_clear_pointer (&self->awaiting_uri, g_free);

  gboolean is_playing = (state == SPOTIFYGTK_PLAYER_PLAYING);
  gboolean has_track   = (state == SPOTIFYGTK_PLAYER_PLAYING ||
                          state == SPOTIFYGTK_PLAYER_PAUSED ||
                          state == SPOTIFYGTK_PLAYER_BUFFERING ||
                          state == SPOTIFYGTK_PLAYER_CONNECTING);

  if (!has_track)
    spotifygtk_now_playing_panel_set_lyrics_track (self->now_playing_panel, NULL);

  spotifygtk_playback_bar_set_playing (self->playback_bar, is_playing);
  mpris_emit_player_changed (self, "PlaybackStatus");
  mpris_emit_player_changed (self, "CanPlay");
  mpris_emit_player_changed (self, "CanPause");
  mpris_emit_player_changed (self, "CanSeek");

  /* So the equaliser follows the track across pages rather than only appearing
   * on the one that started it. */
  const gchar *uri = has_track ? self->current_track_uri : NULL;
  sync_local_indicators (self, uri, state);

  notice_hide (self->playback_notice);
  if (state == SPOTIFYGTK_PLAYER_ERROR) {
    self->output_notice = spotifygtk_audio_sink_failed (spotifygtk_audio_sink_get ());
    if (self->output_notice)
      notice_show (self->playback_notice, NOTICE_WARNING, "spotifygtk-speaker-symbolic",
                   "Audio output unavailable", "Choose a working device, then play the track again.",
                   "Choose output");
    else if (spotifygtk_player_service_key_refused (player))
      notice_show (self->playback_notice, NOTICE_WARNING, NULL, "Spotify declined playback",
                   "Wait a moment before trying this track again.", "Try again");
    else
      notice_show (self->playback_notice, NOTICE_ERROR, NULL, "Couldn’t play this track",
                   "Try playing it again or skip to the next song.",
                   self->current_track_uri ? "Try again" : NULL);
    g_warning ("Player error: %s", message);
  }

  /*
   * An unavailable track used to stop playback dead: the click did nothing,
   * nothing said why, and the queue never moved. Spotify greys these out; we
   * only learn at play time, so the next best thing is to say so and carry on
   * down the queue the way finishing the track would have.
   */
  if (state == SPOTIFYGTK_PLAYER_UNAVAILABLE) {
    uri = self->current_track_uri;
    g_message ("player: %s unavailable, skipping to the next track",
               uri ? uri : "(no uri)");
    if (uri && g_str_has_prefix (uri, "spotify:track:")) {
      spotifygtk_settings_mark_unavailable (spotifygtk_settings_get_default (), uri);
      for (guint i = 0; self->track_lists && i < self->track_lists->len; i++)
        spotifygtk_track_list_refresh_unavailable (
          g_ptr_array_index (self->track_lists, i));
    }
    advance_next (self, FALSE);
  }

  (void) player;
}

static void
on_player_position_changed (SpotifyNativePlayerService *player,
                            gint64 position_ms, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (self->remote_mode) return;

  /* Kept, not reported: put_state is an HTTPS round trip and this fires four
   * times a second. PlayerState pairs a position with the timestamp it was
   * true at, so a controller extrapolates between our reports. */
  /* Only a manual pick has already replaced the displayed track. During
   * natural read-ahead the outgoing song is still displayed and audible, so
   * keep its position moving until the sink announces the handover. */
  if (self->awaiting_uri && self->suppress_outgoing_position)
    return;

  self->last_position_ms = position_ms;
  if (!self->resume_pending && spotifygtk_player_service_get_state (player) != SPOTIFYGTK_PLAYER_PAUSED &&
      g_get_monotonic_time () - self->bookmark_written_us >= 15 * G_TIME_SPAN_SECOND)
    save_playback_bookmark (self);
  spotifygtk_native_window_set_progress (self, position_ms,
                                         self->current_track_duration_ms);
}

/* === Login gate ===
 *
 * An opaque layer over the entire window, shown whenever there is no usable
 * session, and taken down only once the session actually reports READY —
 * "a token exists" is not the same as "the token works", and signing in is the
 * one thing that must not be half-shown. It is an overlay rather than a
 * separate page so nothing behind it can be clicked or scrolled while it is up,
 * A GtkWindow's titlebar sits outside the window child, so an overlay cannot
 * cover it. The app's own header controls (menu, Back/Forward) are therefore
 * disabled alongside the gate -- but NOT the GtkHeaderBar itself, which also
 * owns the window's close/minimize/maximize buttons: desensitising the whole
 * bar left no way to close or resize the window while signed out.
 *
 * Styled from the same @-colours as everything else — @bg_content ground,
 * @fg for the button — rather than a login-specific palette.
 */
static void
on_auth_completed (NativeAuth *auth, gboolean success, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;

  gtk_widget_set_sensitive (self->login_button, TRUE);
  if (self->connection_notice)
    gtk_widget_set_sensitive (self->connection_notice->action, TRUE);

  if (!success) {
    gtk_label_set_text (self->login_status,
                        "Sign-in was not completed. Try again.");
    if (self->offline_local_mode)
      show_sign_in_banner (self, "Sign-in was not completed. Try again.");
    return;
  }

  /* The token is stored; the session picks it up on start. The gate stays up
   * until state-changed reports READY. */
  gtk_label_set_text (self->login_status, "Signing in…");
  set_loading_source (self, self->session, TRUE);
  if (spotifygtk_native_session_get_state (self->session) ==
      SPOTIFYGTK_SESSION_READY ||
      spotifygtk_native_session_get_state (self->session) ==
      SPOTIFYGTK_SESSION_FAILED)
    spotifygtk_native_session_reconnect (self->session);
  else
    spotifygtk_native_session_start (self->session);
  (void) auth;
}

static void
on_login_clicked (GtkButton *button, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;

  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  gtk_label_set_text (self->login_status,
                      "Waiting for you to approve access in your browser…");
  if (self->offline_local_mode)
    notice_show (self->connection_notice, NOTICE_INFO, "spotifygtk-sign-in-symbolic",
                 "Waiting for approval", "Complete sign-in in your browser.", NULL);
  native_auth_begin (self->auth);
}

static void
on_settings_sign_in (SpotifyGtkSettingsPage *page, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  self->offline_local_mode = TRUE;
  on_login_clicked (GTK_BUTTON (self->login_button), self);
  (void) page;
}

static void
show_connection_issue (SpotifyGtkNativeWindow *self, gboolean online)
{
  self->offline_notice = TRUE;
  gtk_widget_set_sensitive (self->connection_notice->action, TRUE);
  notice_show (self->connection_notice, NOTICE_WARNING, "spotifygtk-offline-symbolic",
               online ? "Can’t connect to Spotify" : "You’re offline",
               "You can still play music stored on this device.", "Local files");
}

static void
show_sign_in_banner (SpotifyGtkNativeWindow *self, const gchar *message)
{
  if (!self->connection_notice) return;
  if (!g_network_monitor_get_network_available (g_network_monitor_get_default ())) {
    show_connection_issue (self, FALSE);
    return;
  }
  self->offline_notice = FALSE;
  notice_show (self->connection_notice, NOTICE_INFO, "spotifygtk-sign-in-symbolic",
               "Sign in to Spotify", message, "Sign in");
}

static void
network_changed (GNetworkMonitor *monitor, gboolean available, SpotifyGtkNativeWindow *self)
{
  if (!self->session || !self->connection_notice || !self->login_gate) return;
  if (!available) {
    if (!gtk_widget_get_visible (self->login_gate) && !self->offline_local_mode &&
        native_auth_has_credentials (self->auth))
      show_connection_issue (self, FALSE);
    return;
  }
  if (!self->offline_notice) return;
  self->offline_notice = FALSE;
  notice_hide (self->connection_notice);
  if (spotifygtk_native_session_get_state (self->session) == SPOTIFYGTK_SESSION_FAILED &&
      native_auth_has_credentials (self->auth) && !spotifygtk_native_session_auth_failed (self->session))
    spotifygtk_native_session_reconnect (self->session);
  (void) monitor;
}

static void
connection_action (GtkButton *button, SpotifyGtkNativeWindow *self)
{
  if (!self->offline_notice) {
    self->offline_local_mode = TRUE;
    on_login_clicked (button, self);
    return;
  }
  notice_hide (self->connection_notice);
  self->offline_local_mode = TRUE;
  spotifygtk_library_page_show_local (self->library_page);
  navigate_to_page (self, "library");
}

static void
playback_action (GtkButton *button, SpotifyGtkNativeWindow *self)
{
  notice_hide (self->playback_notice);
  if (self->output_notice) {
    navigate_to_page (self, "settings");
    spotifygtk_settings_page_focus_output (self->settings_page);
  } else if (!self->remote_mode && self->current_track_uri &&
             spotifygtk_player_service_get_state (self->player) == SPOTIFYGTK_PLAYER_ERROR) {
    self->resume_pending = TRUE;
    on_play_clicked (self->playback_bar, self);
  }
  (void) button;
}

static void
check_playlist_action (GtkButton *button, SpotifyGtkNativeWindow *self)
{
  const gchar *uri = g_object_get_data (G_OBJECT (button), "check-playlist");
  if (!uri || self->account_generation != GPOINTER_TO_UINT (
      g_object_get_data (G_OBJECT (button), "check-generation"))) return;
  notice_hide (self->feedback);
  spotifygtk_catalog_context_invalidate (uri);
  spotifygtk_context_page_playlist_changed (self->context_page, uri);
  refresh_playlist_search (self, uri);
  g_autofree gchar *name = NULL, *cover = NULL;
  spotifygtk_catalog_card_get (uri, &name, &cover);
  navigate_to_context (self, uri, name ? name : "Playlist", "Playlist");
}

static SpotifyGtkNotice *
overlay_notice (GtkWidget *shell, GCallback action, SpotifyGtkNativeWindow *self,
                gboolean playback)
{
  SpotifyGtkNotice *n = notice_new (action, self);
  gtk_widget_set_halign (n->box, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (n->box, playback ? GTK_ALIGN_END : GTK_ALIGN_START);
  gtk_widget_set_margin_bottom (n->box, playback ? 112 : 0);
  gtk_widget_set_margin_top (n->box, playback ? 0 : 8);
  gtk_widget_set_margin_start (n->box, 16);
  gtk_widget_set_margin_end (n->box, 16);
  if (playback) gtk_overlay_add_overlay (GTK_OVERLAY (shell), n->box);
  else gtk_box_append (GTK_BOX (shell), n->box);
  return n;
}

static void
on_use_local_files_clicked (GtkButton *button, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  self->offline_local_mode = TRUE;
  gtk_widget_set_visible (self->login_gate, FALSE);
  if (self->menu_btn) gtk_widget_set_sensitive (self->menu_btn, TRUE);
  nav_update_buttons (self);
  navigate_to_page (self, "library");
  (void) button;
}

static void
spotifygtk_native_window_show_login_gate (SpotifyGtkNativeWindow *self,
                                          const gchar *status)
{
  if (!self->login_gate)
    return;

  gtk_widget_set_sensitive (self->login_button, TRUE);
  gtk_label_set_text (self->login_status, status ? status : "");
  gtk_widget_set_visible (self->login_gate, TRUE);

  /* Window controls stay live; only navigation into a signed-out UI is barred. */
  if (self->menu_btn) gtk_widget_set_sensitive (self->menu_btn, FALSE);
  if (self->nav_back) gtk_widget_set_sensitive (self->nav_back, FALSE);
  if (self->nav_fwd)  gtk_widget_set_sensitive (self->nav_fwd,  FALSE);
}

static GtkWidget *
build_login_gate (SpotifyGtkNativeWindow *self)
{
  /* Fills the overlay and paints the ground opaque, so the UI behind it is
   * neither visible nor reachable. */
  GtkWidget *gate = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (gate, "login-gate");
  gtk_widget_set_hexpand (gate, TRUE);
  gtk_widget_set_vexpand (gate, TRUE);
  gtk_widget_set_halign (gate, GTK_ALIGN_FILL);
  gtk_widget_set_valign (gate, GTK_ALIGN_FILL);

  GtkWidget *centre = gtk_box_new (GTK_ORIENTATION_VERTICAL, 16);
  gtk_widget_set_halign (centre, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (centre, GTK_ALIGN_CENTER);
  gtk_widget_set_vexpand (centre, TRUE);

  GtkWidget *heading = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_append (GTK_BOX (heading), spotifygtk_app_logo_new (160));

  GtkWidget *title = gtk_label_new ("SpotifyGTK");
  gtk_widget_add_css_class (title, "title-text");
  gtk_box_append (GTK_BOX (heading), title);
  gtk_box_append (GTK_BOX (centre), heading);

  GtkWidget *blurb = gtk_label_new (
    "Sign in with your Spotify account to load your library and play music.");
  gtk_widget_add_css_class (blurb, "dim-text");
  gtk_label_set_justify (GTK_LABEL (blurb), GTK_JUSTIFY_CENTER);
  gtk_label_set_wrap (GTK_LABEL (blurb), TRUE);
  gtk_label_set_max_width_chars (GTK_LABEL (blurb), 44);
  gtk_box_append (GTK_BOX (centre), blurb);

  self->login_button = gtk_button_new_with_label ("Log into SpotifyGTK");
  gtk_widget_add_css_class (self->login_button, "login-button");
  gtk_widget_set_halign (self->login_button, GTK_ALIGN_CENTER);
  gtk_widget_set_margin_top (self->login_button, 8);
  g_signal_connect (self->login_button, "clicked",
                    G_CALLBACK (on_login_clicked), self);
  gtk_box_append (GTK_BOX (centre), self->login_button);

  GtkWidget *local_button = gtk_button_new_with_label ("Continue with local files");
#if !HAVE_LOCAL_AV
  gtk_widget_set_sensitive (local_button, FALSE);
  gtk_widget_set_tooltip_text (local_button,
    "This build does not include local audio decoding.");
#endif
  gtk_widget_add_css_class (local_button, "flat");
  gtk_widget_set_halign (local_button, GTK_ALIGN_CENTER);
  g_signal_connect (local_button, "clicked",
                    G_CALLBACK (on_use_local_files_clicked), self);
  gtk_box_append (GTK_BOX (centre), local_button);

  self->login_status = GTK_LABEL (gtk_label_new (""));
  gtk_widget_add_css_class (GTK_WIDGET (self->login_status), "dim-text");
  gtk_label_set_justify (self->login_status, GTK_JUSTIFY_CENTER);
  gtk_label_set_wrap (self->login_status, TRUE);
  gtk_label_set_max_width_chars (self->login_status, 44);
  gtk_box_append (GTK_BOX (centre), GTK_WIDGET (self->login_status));

  gtk_box_append (GTK_BOX (gate), centre);
  return gate;
}

static void
on_logout_cache_cleared (GObject *source, GAsyncResult *result,
                         gpointer user_data)
{
  g_autoptr(GError) error = NULL;
  if (!spotifygtk_cache_clear_finish (result, &error))
    g_warning ("Spotify cache clear failed: %s", error->message);
  (void) source;
  (void) user_data;
}

static void
on_logout_choice (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr(SpotifyGtkNativeWindow) self = user_data;
  const gchar *choice = adw_alert_dialog_choose_finish (
    ADW_ALERT_DIALOG (source), result);
  if (g_strcmp0 (choice, "sign-out") != 0)
    return;
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_WINDOW (self));
  gboolean clear_cache = gtk_check_button_get_active (GTK_CHECK_BUTTON (
    adw_alert_dialog_get_extra_child (ADW_ALERT_DIALOG (source))));

  /* Local audio and its client-owned queue remain untouched. Spotify audio
   * must stop before the account transport is disconnected. */
  if (!local_playback_uri (self->current_track_uri) && self->resume_pending) {
    self->resume_pending = FALSE;
    g_clear_pointer (&self->current_track_uri, g_free);
    self->current_track_duration_ms = self->last_position_ms = 0;
    SpotifyNativeTrack empty = { .name = "Nothing playing" };
    show_now_playing (self, &empty);
    spotifygtk_native_window_set_progress (self, 0, 0);
  }
  if (self->last_audible_uri && !local_playback_uri (self->last_audible_uri))
    g_clear_pointer (&self->last_audible_uri, g_free);
  if (clear_cache) {
    g_autofree gchar *path = playback_bookmark_path ();
    g_autoptr(GKeyFile) key = read_playback_bookmark ();
    if (key && g_key_file_has_key (key, PLAYBACK_BOOKMARK_GROUP, "account", NULL)) {
      g_autofree gchar *account = playback_bookmark_account (self);
      g_autofree gchar *owner = g_key_file_get_string (key, PLAYBACK_BOOKMARK_GROUP, "account", NULL);
      if (account && g_strcmp0 (account, owner) == 0) g_unlink (path);
    }
  }
  g_clear_pointer (&self->playlist_picker, playlist_pick_free);
  self->account_generation++;
  g_clear_pointer (&self->liked_building, g_hash_table_unref);
  if (self->player && self->current_track_uri &&
      g_str_has_prefix (self->current_track_uri, "spotify:"))
    spotifygtk_player_service_stop (self->player);

  spotifygtk_collection_sync_set_account (self->collection_sync, NULL);
  cancel_queue_reads (self);
  native_auth_log_out (self->auth);
  clear_remote_playback_ui (self);
  cancel_connect_request (self);
  spotifygtk_playback_bar_close_connect_dialog (self->playback_bar);
  spotifygtk_home_page_set_session (self->home_page, NULL);
  self->playlists_generation++;
  self->playlists_loaded = self->playlists_loading = FALSE;
  g_clear_handle_id (&self->playlists_timeout_id, g_source_remove);
  set_loading_source (self, self->playlists_grid, FALSE);
  spotifygtk_library_page_set_session (self->library_page, NULL);
  spotifygtk_native_session_disconnect (self->session);
  spotifygtk_context_page_set_session (self->context_page, NULL);
  spotifygtk_context_page_set_action (self->context_page, "", FALSE, FALSE);
  self->offline_local_mode = TRUE;
  spotifygtk_settings_page_set_account (self->settings_page, NULL);
  set_loading_source (self, self->session, FALSE);
  if (self->login_gate)
    gtk_widget_set_visible (self->login_gate, FALSE);
  self->offline_notice = FALSE;
  notice_hide (self->connection_notice);
  notice_hide (self->feedback);
  notice_hide (self->order_notice);
  notice_hide (self->playback_notice);
  if (self->menu_btn)
    gtk_widget_set_sensitive (self->menu_btn, TRUE);
  nav_update_buttons (self);

  if (clear_cache) {
    spotifygtk_home_page_clear_cache (self->home_page);
    spotifygtk_context_page_clear_spotify_cache (self->context_page);
    spotifygtk_cache_clear_async (NULL, on_logout_cache_cleared, NULL);
  }
}

void
spotifygtk_native_window_log_out (SpotifyGtkNativeWindow *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_WINDOW (self));
  AdwDialog *dialog = adw_alert_dialog_new (
    "Sign out of Spotify?",
    "Your local music, favorites and device playlists will stay on this device.");
  AdwAlertDialog *alert = ADW_ALERT_DIALOG (dialog);
  spotifygtk_dialog_prepare (dialog);
#if ADW_CHECK_VERSION(1,6,0)
  adw_alert_dialog_set_prefer_wide_layout (alert, TRUE);
#endif
  GtkWidget *clear_cache = gtk_check_button_new_with_label ("Clear the Spotify cache");
  gtk_widget_set_halign (clear_cache, GTK_ALIGN_CENTER);
  adw_alert_dialog_set_extra_child (alert, clear_cache);
  adw_alert_dialog_add_responses (alert, "cancel", "Cancel", "sign-out", "Sign out", NULL);
  adw_alert_dialog_set_default_response (alert, "cancel");
  adw_alert_dialog_set_close_response (alert, "cancel");
  adw_alert_dialog_choose (alert, GTK_WIDGET (self), NULL,
                           on_logout_choice, g_object_ref (self));
}

/* === Session === */
typedef struct { GWeakRef window; } AccountProfileLoad;

static void
on_account_profile (const gchar *display_name, const gchar *canonical_id,
                    const gchar *product, const gchar *avatar_id,
                    gpointer user_data)
{
  AccountProfileLoad *load = user_data;
  g_autoptr(SpotifyGtkNativeWindow) self = g_weak_ref_get (&load->window);
  if (self)
    spotifygtk_settings_page_set_account_profile (
      self->settings_page, display_name, canonical_id, product, avatar_id);
  g_weak_ref_clear (&load->window);
  g_free (load);
}

static void
on_session_state_changed (SpotifyNativeSession *session, gint state,
                          const gchar *message, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;

  g_message ("session: %s", message ? message : "");
  /* A queued READY from before logout must not resurrect the account UI. */
  if (state == SPOTIFYGTK_SESSION_READY &&
      !native_auth_has_credentials (self->auth))
    return;

  gboolean connect_ready = state == SPOTIFYGTK_SESSION_READY;
  spotifygtk_collection_sync_set_ready (self->collection_sync, connect_ready);
  spotifygtk_playback_bar_set_connect_enabled (self->playback_bar, connect_ready);
  if (!connect_ready) {
    cancel_connect_request (self);
    spotifygtk_playback_bar_close_connect_dialog (self->playback_bar);
  }

  if (state == SPOTIFYGTK_SESSION_READY) {
    g_clear_pointer (&self->playlist_picker, playlist_pick_free);
    self->account_generation++;
    self->offline_local_mode = FALSE;
    if (self->login_gate)
      gtk_widget_set_visible (self->login_gate, FALSE);
    notice_hide (self->connection_notice);
    self->offline_notice = FALSE;
    g_autofree gchar *bookmark_account = playback_bookmark_account (self);
    if (bookmark_account) restore_playback_bookmark (self, bookmark_account);
    /* Pages that gave up with "Not signed in yet" can load for real now. */
    spotifygtk_liked_songs_page_set_liked_filter (self->liked_page, NULL);
    spotifygtk_search_page_set_session (self->search_page, session);
    spotifygtk_liked_songs_page_set_session (self->liked_page, session);
    spotifygtk_context_page_set_session (self->context_page, session);
    spotifygtk_artist_page_set_session (self->artist_page, session);
    spotifygtk_home_page_set_session (self->home_page, session);
    if (self->nav_history && self->nav_pos >= 0 &&
        self->nav_pos < (gint) self->nav_history->len) {
      const NavEntry *nav = g_ptr_array_index (self->nav_history, self->nav_pos);
      if (g_strcmp0 (nav->page, "context") == 0)
        context_refresh_action (self, nav->uri, nav->kind);
    }

    /* Liked state for every list and every context menu. Paged, so the size of
     * the collection does not matter. */
    flush_pending_likes (self);
    spotifygtk_native_window_reload_liked (self);
    spotifygtk_native_window_reload_followed (self);

    {
      g_autofree gchar *who = spotifygtk_native_session_dup_username (self->session);
      spotifygtk_settings_page_set_account (self->settings_page, who);
    }
    AccountProfileLoad *profile = g_new0 (AccountProfileLoad, 1);
    g_weak_ref_init (&profile->window, self);
    spotifygtk_native_session_get_user_profile (self->session,
                                                on_account_profile, profile);

    subscribe_collection_changes (self);

    /*
     * Playlists are deliberately not loaded here.
     *
     * The rootlist carries no names or covers, so each entry costs a head read
     * of its own -- on a library of 59 playlists that is 59 round trips, and
     * they went out at sign-in whether or not the page was ever opened. They
     * share the AP connection with the collection load, so Liked Songs sat
     * behind all of them: measured, its metadata pages finished at 13:08:52
     * against a sign-in at 13:08:37, with the playlist reads filling the gap.
     *
     * navigate_raw() already loads them on first visit, guarded by
     * playlists_loaded, so this call only ever duplicated that work earlier and
     * at a worse moment.
     */

    /* Development aid: open straight onto a page so its load can be watched
     * without driving the UI by hand. */
    if (g_getenv ("SPOTIFY_NAV_PROBE") && !self->dev_nav_probe_id)
      self->dev_nav_probe_id =
        g_timeout_add_seconds (30, dev_nav_probe, self);
    const gchar *start = g_getenv ("SPOTIFY_DEV_START_PAGE");
    if (start && g_str_has_prefix (start, "spotify:"))
      navigate_to_context (self, start, "Dev", "artist");
    else if (start && *start)
      navigate_raw (self, start);
    spotifygtk_library_page_set_session (self->library_page, session);
    /* Warm both collections at sign-in, independently of the visible page.
     * Refresh guards share an in-flight load with an early sidebar click. */
    spotifygtk_liked_songs_page_refresh (self->liked_page);
    spotifygtk_library_page_refresh (self->library_page);

    const gchar *visible = gtk_stack_get_visible_child_name (self->page_stack);
    if (visible)
      navigate_raw (self, visible);   /* refresh in place; not a history move */

    /* Page loads started above remain in the aggregate on their own. The
     * connection itself is no longer pending once READY is reached. */
    set_loading_source (self, session, FALSE);

    /* Only now is the sign-in real, so this is the one place the gate lifts. */
    if (self->login_gate)
      gtk_widget_set_visible (self->login_gate, FALSE);
    if (self->menu_btn)
      gtk_widget_set_sensitive (self->menu_btn, TRUE);
    nav_update_buttons (self);   /* re-enable per actual history position */
  } else if (state == SPOTIFYGTK_SESSION_FAILED) {
    spotifygtk_home_page_set_session (self->home_page, NULL);
    gboolean online = g_network_monitor_get_network_available (g_network_monitor_get_default ());
    gboolean signed_in = native_auth_has_credentials (self->auth);
    if (!self->offline_local_mode && !self->current_track_uri && !signed_in)
      spotifygtk_native_window_show_login_gate (self, "Sign in to stream music from Spotify.");
    else if (!online || (signed_in && !spotifygtk_native_session_auth_failed (session))) {
      show_connection_issue (self, online);
    } else {
      self->offline_notice = FALSE;
      gtk_widget_set_sensitive (self->connection_notice->action, TRUE);
      notice_show (self->connection_notice, NOTICE_INFO, "spotifygtk-sign-in-symbolic",
                   "Sign-in required", "Sign in again to stream music from Spotify.", "Sign in");
    }
    set_loading_source (self, session, FALSE);
  }
}

/* The Now Playing panel is bounded in both directions. Below the minimum the
 * cover and track text stop being legible; above the maximum the cover keeps
 * growing until it dominates the window, which is the "logarithmic" feel of
 * dragging it wide. GtkPaned exposes no max-position, so the clamp is applied
 * whenever the position changes. */
#define NOW_PLAYING_MIN_WIDTH 280
#define NOW_PLAYING_MAX_WIDTH 420

static void
on_content_paned_position (GObject *object, GParamSpec *pspec, gpointer user_data)
{
  GtkPaned *paned = GTK_PANED (object);
  SpotifyGtkNativeWindow *self = user_data;

  gint total = gtk_widget_get_width (GTK_WIDGET (paned));
  if (total <= 0)
    return;

  gint position = gtk_paned_get_position (paned);
  gint panel_width = total - position;
  gint clamped = CLAMP (panel_width, NOW_PLAYING_MIN_WIDTH, NOW_PLAYING_MAX_WIDTH);

  if (clamped != panel_width)
    gtk_paned_set_position (paned, total - clamped);

  (void) pspec; (void) self;
}

/* === Navigation === */
/*
 * Release or reload the artwork held by one page's lists and grids.
 *
 * Always used as a pair. Releasing without a reload is what made covers
 * disappear for good: a page returning to view does not rebind its rows, so
 * nothing else was ever going to ask for them again.
 */
static void
set_page_covers_loaded (SpotifyGtkNativeWindow *self, const gchar *page_name,
                        gboolean loaded)
{
  /*
   * Clear scroll deferral before asking for anything back.
   *
   * A deferrable request made while deferral is on is not queued, it is
   * dropped -- the callback fires with NULL and that is the end of it. The
   * flag is global and set by any list that is scrolling, including the one
   * being navigated away from, so the reload landed in exactly the window
   * where its requests would be discarded. Nothing then retried, because the
   * only retry is a scroll settle on that list, and a page nobody scrolls
   * never settles. That is the fifteen seconds of blank rows.
   *
   * A page being opened is the definition of art worth loading, so deferral
   * has no business applying to it.
   */
  if (loaded)
    spotifygtk_cover_set_deferred (FALSE);

  SpotifyGtkTrackList *list = NULL;

  if (g_strcmp0 (page_name, "liked") == 0)
    list = spotifygtk_liked_songs_page_get_list (self->liked_page);
  else if (g_strcmp0 (page_name, "search") == 0)
    list = spotifygtk_search_page_get_list (self->search_page);
  else if (g_strcmp0 (page_name, "context") == 0)
    list = spotifygtk_context_page_get_list (self->context_page);
  else if (g_strcmp0 (page_name, "artist") == 0)
    list = spotifygtk_artist_page_get_list (self->artist_page);

  if (list) {
    if (loaded) spotifygtk_track_list_reload_covers (list);
    else        spotifygtk_track_list_release_covers (list);
    return;
  }

  if (g_strcmp0 (page_name, "playlists") == 0 && self->playlists_grid) {
    if (loaded) spotifygtk_album_grid_reload_covers (self->playlists_grid);
    else        spotifygtk_album_grid_release_covers (self->playlists_grid);
  } else if (g_strcmp0 (page_name, "library") == 0 && self->library_page) {
    spotifygtk_library_page_set_covers_loaded (self->library_page, loaded);
  } else if (g_strcmp0 (page_name, "home") == 0 && self->home_page) {
    spotifygtk_home_page_set_covers_loaded (self->home_page, loaded);
  }
}

/* GtkStack changes its selected child synchronously, but does not paint it
 * until control returns to GTK. Releasing a large hidden grid in navigate_raw
 * left the complete old frame on screen while that cleanup ran. Keep its art
 * only through the first destination frame (or the end of a crossfade), then
 * release it off the navigation path. */
static void
on_navigation_after_paint (GdkFrameClock *clock, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  (void) clock;

  if (gtk_stack_get_transition_running (self->page_stack))
    return;

  spotifygtk_page_stack_hide_inactive (self->page_stack);

  const gchar *visible = gtk_stack_get_visible_child_name (self->page_stack);
  for (guint i = 0; i < self->pending_cover_releases->len; i++) {
    const gchar *page = g_ptr_array_index (self->pending_cover_releases, i);
    if (g_strcmp0 (page, visible) != 0)
      set_page_covers_loaded (self, page, FALSE);
  }
  g_ptr_array_set_size (self->pending_cover_releases, 0);
  g_signal_handler_disconnect (self->cover_release_clock,
                               self->cover_release_handler);
  self->cover_release_handler = 0;
  g_clear_object (&self->cover_release_clock);
}

static void
release_page_covers_after_paint (SpotifyGtkNativeWindow *self,
                                 const gchar *page_name)
{
  GdkFrameClock *clock = gtk_widget_get_frame_clock (GTK_WIDGET (self));
  if (!clock) {
    spotifygtk_page_stack_hide_inactive (self->page_stack);
    set_page_covers_loaded (self, page_name, FALSE);
    return;
  }

  if (!self->pending_cover_releases)
    self->pending_cover_releases = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; i < self->pending_cover_releases->len; i++)
    if (g_strcmp0 (g_ptr_array_index (self->pending_cover_releases, i),
                   page_name) == 0)
      return;
  g_ptr_array_add (self->pending_cover_releases, g_strdup (page_name));

  if (!self->cover_release_handler) {
    self->cover_release_clock = g_object_ref (clock);
    self->cover_release_handler = g_signal_connect (
      clock, "after-paint", G_CALLBACK (on_navigation_after_paint), self);
  }
}

static void
navigate_raw (SpotifyGtkNativeWindow *self, const gchar *page_name)
{
  if (!gtk_stack_get_child_by_name (self->page_stack, page_name)) {
    g_warning ("No page named '%s'", page_name);
    return;
  }

  /* Keep the outgoing page intact until the destination has actually painted.
   * Releasing here stalls that paint, leaving the complete old frame visible. */
  const gchar *leaving = gtk_stack_get_visible_child_name (self->page_stack);
#ifdef SPOTIFYGTK_VERBOSE
  SPOTIFYGTK_DEBUG ("navigation: %s -> %s", leaving ? leaving : "<none>", page_name);
  spotifygtk_cover_log_stats ("before page navigation");
  if (g_strcmp0 (leaving, "library") == 0) {
    spotifygtk_album_grid_log_stats (
      spotifygtk_library_page_get_album_grid (self->library_page), "library albums before leave");
    spotifygtk_album_grid_log_stats (
      spotifygtk_library_page_get_artist_grid (self->library_page), "library artists before leave");
  }
#endif
  gboolean changed = leaving && g_strcmp0 (leaving, page_name) != 0;
  g_autofree gchar *old_page = changed ? g_strdup (leaving) : NULL;
  /* A focused card or a recycled row on the outgoing page can ask GTK to
   * reveal its focus successor after the context list is repopulated. That
   * implicit scroll races the new page's top reset. */
  if (g_strcmp0 (page_name, "context") == 0 ||
      g_strcmp0 (page_name, "search") == 0)
    gtk_root_set_focus (GTK_ROOT (self), NULL);
  spotifygtk_page_stack_show (self->page_stack, page_name);
  spotifygtk_sidebar_select_page (self->sidebar, page_name);
  if (old_page)
    release_page_covers_after_paint (self, old_page);

  /* And ask the arriving page for its artwork back. */
  set_page_covers_loaded (self, page_name, TRUE);

  /* Startup already warms these collections. Navigation also provides a retry
   * after failure; refresh no-ops for loaded or already-running requests. */
  if (g_strcmp0 (page_name, "liked") == 0)
    spotifygtk_liked_songs_page_refresh (self->liked_page);
  if (g_strcmp0 (page_name, "library") == 0) {
    spotifygtk_library_page_refresh (self->library_page);
    if (!spotifygtk_settings_get_show_playlists_separately (
          spotifygtk_settings_get_default ()) && !self->playlists_loaded)
      reload_playlists (self);
  }
  /*
   * Only if it has nothing yet. Reloading on every visit cleared the grid and
   * rebuilt it from two requests per playlist, so the page visibly emptied and
   * refilled each time it was opened -- the "playlists get unloaded" effect.
   * A playlist made elsewhere still appears, via the collection change
   * subscription and the next sign-in.
   */
  if (g_strcmp0 (page_name, "playlists") == 0 && !self->playlists_loaded)
    reload_playlists (self);

  /* A page that has just (re)built its rows does not know what is playing. */
  broadcast_playing_uri (self);
}

/* Plain-page navigation that records history (sidebar clicks, etc.). */
static void
navigate_to_page (SpotifyGtkNativeWindow *self, const gchar *page_name)
{
  navigate_raw (self, page_name);
  nav_record (self, page_name, NULL, NULL, NULL);
}

/* Open an album/artist context page and record it, so Back returns here. */
/* Render one track into the bar and the panel. Called either on the click, or
 * at the handover -- see the note in the activation path. */
static void
show_now_playing (SpotifyGtkNativeWindow *self, const SpotifyNativeTrack *track)
{
  if (!track)
    return;

  const gchar *name    = track->name    ? track->name    : "Unknown track";
  const gchar *artists = track->artists ? track->artists : "";
  const gchar *album   = track->album   ? track->album   : "";

  /* Window managers and task-manager media popups use the native window
   * title as their compact player heading. A permanent "SpotifyGTK" heading
   * duplicated the player identity and consumed the space above MPRIS
   * transport controls. Let the current song be the useful title while the
   * desktop entry continues to identify the application. */
  gtk_window_set_title (GTK_WINDOW (self), name);
  if (self->window_title) {
    gtk_label_set_text (GTK_LABEL (self->window_title), name);
    gtk_widget_set_tooltip_text (self->window_title, name);
  }

  spotifygtk_playback_bar_set_track (self->playback_bar, name, artists);
  spotifygtk_playback_bar_set_share_uri (self->playback_bar, track->uri);
  /* The bar's heart follows whatever is playing. */
  spotifygtk_playback_bar_set_liked (self->playback_bar,
    track->uri && self->liked_uris &&
    g_hash_table_contains (self->liked_uris, track->uri));
  spotifygtk_now_playing_panel_set_track (self->now_playing_panel, name, artists, album);
  spotifygtk_now_playing_panel_set_navigation_track (self->now_playing_panel, track);
  spotifygtk_now_playing_panel_set_lyrics_track (self->now_playing_panel, track);

  spotifygtk_playback_bar_set_cover (self->playback_bar, track->cover_id);
  spotifygtk_now_playing_panel_set_cover (self->now_playing_panel, track->cover_id);
  mpris_emit_root_changed (self, "Identity");
  mpris_emit_player_changed (self, "Metadata");
}

/* The sink reached a different track. Only now is it true to say so. */
static void
on_now_playing_changed (SpotifyNativePlayerService *player, const gchar *uri,
                        gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  if (self->remote_mode) return;

  if (!uri || !self->display_tracks)
    return;

  /* Still catching up to a track the user picked: anything else the sink is
   * sounding on the way there is stale by definition. */
  if (self->awaiting_uri) {
    if (g_strcmp0 (uri, self->awaiting_uri) != 0)
      return;
    g_clear_pointer (&self->awaiting_uri, g_free);
  }

  const SpotifyNativeTrack *track = g_hash_table_lookup (self->display_tracks, uri);
  if (!track)
    return;

  gint64 position = 0;
  if (g_strcmp0 (spotifygtk_player_service_get_audible_position (player, &position), uri) != 0)
    position = self->resume_pending ? self->last_position_ms : 0;
  self->resume_pending = FALSE;
  g_free (self->last_audible_uri);
  self->last_audible_uri = g_strdup (uri);
  g_free (self->current_track_uri);
  self->current_track_uri = g_strdup (uri);
  self->last_position_ms = position;
  self->current_track_duration_ms = track->duration_ms;
  show_now_playing (self, track);
  spotifygtk_native_window_set_progress (self, position, track->duration_ms);
  refresh_transport_and_queue (self);
  prune_display_tracks (self);
  save_playback_bookmark (self);

  /* The transfer that started this track said whether it should be playing.
   * This is the first moment an engine exists to be told. */
  if (self->pending_pause_uri && g_strcmp0 (self->pending_pause_uri, uri) == 0) {
    g_message ("window: %s is sounding; applying the transferred %s state",
               uri, self->pending_paused ? "paused" : "playing");
    if (self->pending_paused)
      spotifygtk_player_service_pause (self->player);
    else if (spotifygtk_player_service_is_paused (self->player))
      spotifygtk_player_service_resume (self->player);
    g_clear_pointer (&self->pending_pause_uri, g_free);
  }

  broadcast_playing_uri (self);
}

static void
navigate_to_context (SpotifyGtkNativeWindow *self, const gchar *uri,
                     const gchar *title, const gchar *kind)
{
  /* Artists have their own page -- a hero, their popular tracks and their
   * releases as cards -- rather than the bare track list an album gets. */
  if (uri && g_str_has_prefix (uri, "spotify:artist:")) {
    spotifygtk_artist_page_show (self->artist_page, uri, title);
    spotifygtk_artist_page_set_following (self->artist_page,
                                          artist_is_followed (self, uri));
    navigate_raw (self, "artist");
    nav_record (self, "artist", uri, title, kind);
    return;
  }

  g_autofree gchar *cover = dup_context_cover (self, uri);
  g_autoptr(GdkTexture) preview = ref_context_cover_preview (self, uri);
  spotifygtk_context_page_load (self->context_page, uri, title, kind, cover,
                                preview);
  context_refresh_action (self, uri, kind);
  navigate_raw (self, "context");
  nav_record (self, "context", uri, title, kind);
}

/* === Theming ===================================================== */
/*
 * All four themes share these rules. The current foreground also marks
 * saved, pinned and active controls. Shape and weight distinguish states.
 */

/* The shared rule body. Every colour is an @-name resolved by the palette
 * prepended at load time. */
static const gchar *theme_body =
  /*
   * The interface face.
   *
   * The system default here is Noto Sans, which is a text face -- narrow
   * apertures and a modest x-height. At the 11-13px the subtitles, durations
   * and captions run at, that reads as slightly-wrong rather than small, which
   * is the "uncanny" people were reporting.
   *
   * Adwaita Sans is GNOME's interface font and is derived from Inter, drawn for
   * exactly this size range. Rendered side by side at 9.75pt it has the taller
   * x-height and more open shapes the small sizes need.
   *
   * Applied to the whole window rather than only the small classes on purpose.
   * Swapping just the subtitles put two faces in one row, and because Adwaita
   * Sans is the wider of the two, the subtitle then read looser than the title
   * above it -- the mismatch was more noticeable than the problem being fixed.
   *
   * A stack, not a single name: on a system without Adwaita Sans this has to
   * land somewhere sensible rather than on whatever fontconfig picks. Inter is
   * the same design, Cantarell is what GNOME shipped before it.
   */
  "window { background-color: @bg_chrome; color: @fg;"
  "  font-family: \"Adwaita Sans\", Inter, Cantarell, sans-serif; }"
  /* Windows owns the outer frame/shadow; a GTK shadow would inflate the
   * minimum width enough to reject half-screen snap on a 1280px display. */
  "window.native-shell-frame { box-shadow: none; }"

  /* ── Structure ─────────────────────────────────────────────── */
  "headerbar { background-color: @bg_chrome; box-shadow: none;"
  "  border-bottom: 1px solid @border; min-height: 46px; }"
  "headerbar label.title { font-size: 14px; font-weight: 600; color: @fg; }"
  ".sidebar { background-color: @bg_panel;"
  "  border-right: 1px solid @border; }"
  ".main-content { background-color: @bg_content; }"
  /* Login gate: opaque so nothing shows through, and drawn from the same
   * palette as the rest of the UI rather than a sign-in-specific one. */
  ".login-gate { background-color: @bg_content; }"
  ".login-button { background-color: @fg; color: @on_accent;"
  "  font-size: 15px; font-weight: 700; border-radius: 999px;"
  "  padding: 12px 34px; min-height: 0;"
  "  transition: background-color 140ms ease; }"
  ".login-button:hover { background-color: @ctrl_fill_hover; color: @ctrl_on_fill; }"
  ".login-button:disabled { background-color: @bg_selected; color: @fg_dim; }"
  /* Frosted header on the search page. The rows scroll underneath it (see the
   * GtkOverlay in search_page.c); this gradient is what sells that -- solid at
   * the top where the title and entry sit, then fading to fully transparent at
   * its lower edge so a row sliding up dissolves into the page instead of being
   * chopped by a hard line. GTK has no backdrop blur, so a soft gradient fade
   * over the same @bg_content is the honest approximation of frosted glass. */
  ".search-glass { background-image: linear-gradient(to bottom,"
  "  @bg_content 0%, @bg_content 60%,"
  "  alpha(@bg_content, 0.75) 82%, alpha(@bg_content, 0.0) 100%); }"
  /* Network activity lives in the window's GtkOverlay, so this two-pixel strip
   * never claims vertical space. @fg_strong is the same inverse-theme colour
   * used by the seek/volume fill: light on Dark, ink on White and Milk. */
  "progressbar.loading-progress { min-height: 2px; padding: 0;"
  "  background-color: transparent; }"
  "progressbar.loading-progress trough { min-height: 2px; border-radius: 0;"
  "  background-color: transparent; }"
  "progressbar.loading-progress progress { min-height: 2px;"
  "  border-radius: 0 2px 2px 0; background-color: @fg_strong; }"
  /* libadwaita paints list, row, viewport and .view with a lighter "view"
   * fill. That is the grey slab that showed through wherever a list was
   * empty. Nothing in this UI wants a filled list surface. */
  "list, list > row, scrolledwindow, scrolledwindow > viewport, viewport, .view"
  "  { background-color: transparent; background-image: none; }"
  /* Glass already fades the content at this edge. The platform theme's
   * scroll frame and undershoot can otherwise leave a one-pixel seam through
   * the fade, especially when fractional scaling rounds the viewport edge. */
  "scrolledwindow.glass-scroller, scrolledwindow.glass-scroller > viewport"
  "  { border: none; outline: none; box-shadow: none; }"
  "scrolledwindow.glass-scroller undershoot.top"
  "  { background: none; background-image: none; box-shadow: none; border: none; }"
  /* A horizontal ListView paints its own row surface above and beside the
   * card buttons. Search shows that surface as hairlines at both clip edges. */
  "listview.search-album-shelf, listview.search-album-shelf > row"
  "  { background: transparent; border: none; box-shadow: none;"
  "    padding: 0; margin: 0; outline: none; }"
  ".search-tracks listview.track-listview > row"
  "  { background: transparent; box-shadow: none; outline: none; }"
  "listview.queue-list, listview.queue-list > row { background: transparent; padding: 0; margin: 0; }"
  ".queue-row { padding: 8px 12px; }"
  ".queue-row.insert-above, .queue-row.insert-below { border-radius: 0; }"
  ".queue-row.insert-above, .search-track-surface.insert-above { box-shadow: inset 0 2px @selection; }"
  ".queue-row.insert-below, .search-track-surface.insert-below { box-shadow: inset 0 -2px @selection; }"
  ".search-tracks listview.track-listview > row > .search-track-surface:hover"
  "  { background-color: @bg_hover_row; }"
  ".search-tracks listview.track-listview > row:selected > .search-track-surface"
  "  { background-color: @bg_selected_row; }"
  ".search-tracks listview.track-listview > row:focus-visible > .search-track-surface"
  "  { box-shadow: inset 0 0 0 2px @selection; }"
  "listview > row.page-header-row"
  "  { background: transparent; border: none; box-shadow: none;"
  "    padding: 0; margin: 0; outline: none; }"
  "scrolledwindow undershoot.top, scrolledwindow undershoot.bottom"
  "  { background: none; }"
  ".now-playing-panel { background-color: @bg_panel;"
  "  border-left: 1px solid @border; }"
  /* Padding, not widget margins — see playback_bar.c. Bottom corners are
   * rounded to follow the window's own shape instead of squaring off
   * against it. */
  ".playback-bar { background-color: @bg_chrome;"
  "  border-top: 1px solid @border;"
  "  padding: 6px 16px 8px 16px;"
  "  border-bottom-left-radius: 12px;"
  "  border-bottom-right-radius: 12px; }"
  ".connect-device-row { border-radius: 10px; padding: 12px; }"
  ".connect-device-name { font-weight: 600; }"
  ".connect-device-detail { color: @fg_dimmer; font-size: 12px; }"

  /* ── Sidebar navigation ────────────────────────────────────── */
  ".sidebar list { background-color: transparent; }"
  ".sidebar-item { border-radius: 10px; margin: 2px 10px;"
  "  transition: background-color 120ms ease; }"
  ".sidebar-item label { color: @fg_sidebar; font-size: 15px; }"
  ".sidebar-item image { color: @fg_sidebar; }"
  ".sidebar-item:hover { background-color: @bg_card; }"
  ".sidebar-item:selected { background-color: @bg_selected; }"
  ".sidebar-item:selected label { color: @fg_strong; font-weight: 600; }"
  ".sidebar-item:selected image { color: @fg; }"
  ".sidebar-heading { color: @fg_dimmer; font-size: 12px; font-weight: 700;"
  "  letter-spacing: 0.6px; }"
  ".pinned-card { background-color: transparent; border-radius: 8px;"
  "  margin: 1px 10px; }"
  ".pinned-card:hover { background-color: @bg_card; }"
  ".pin-icon { color: @fg; }"
  ".sidebar-action { color: @fg_dim; font-size: 13px; }"

  /* ── Typography ────────────────────────────────────────────── */
  ".title-text { color: @fg_strong; font-weight: 800; font-size: 30px;"
  "  letter-spacing: -0.5px; }"
  ".context-hero-title { font-size: 80px; font-weight: 900;"
  "  letter-spacing: -2.5px; line-height: 0.9; }"
  ".greeting { color: @fg_dim; font-size: 14px; }"
  ".section-heading { color: @fg_strong; font-size: 19px; font-weight: 700; }"
  ".normal-text { color: @fg; font-size: 15px; }"
  ".dim-text { color: @fg_dim; font-size: 13px; }"
  ".bar-title { color: @fg_strong; font-size: 14px; font-weight: 600; }"
  ".bar-subtitle { color: @fg_dim; font-size: 12px; }"
  ".time-label { color: @fg_dim; font-size: 11px;"
  "  font-feature-settings: \'tnum\'; }"
  ".row-number { color: @fg_dimmer; font-size: 13px;"
  "  font-feature-settings: \'tnum\'; }"
  ".row-duration { color: @fg_dim; font-size: 13px;"
  "  font-feature-settings: \'tnum\'; }"

  /* ── Cards and rows ────────────────────────────────────────── */
  ".card { background-color: @bg_card; border-radius: 10px; }"
  /* Shared by Home, Library, Search and playlist/artist card grids. The
   * containing row stays invisible; only the whole card paints on hover. */
  ".album-gridview, .album-shelfview, .album-gridview > child, .album-shelfview > row,"
  " .album-gridview > child:hover, .album-shelfview > row:hover"
  " { background: transparent; border: none; box-shadow: none; }"
  ".media-card { background: transparent; border: none; box-shadow: none; border-radius: 6px;"
  "  padding: 0px; transition: background-color 140ms ease; }"
  ".media-card:hover, .media-card:active { background-color: @bg_hover; }"
  ".media-card-title { color: @fg_strong; font-size: 14px; font-weight: 600; }"
  ".media-card-subtitle { color: @fg_dim; font-size: 12px; }"
  /* Track rows are a continuous list, not stacked cards. Giving each row a
   * solid fill plus a vertical margin banded the whole page. Flat with a
   * hover highlight; `.card` stays for things that really are cards. */
  ".list-row { background-color: transparent; border-radius: 6px;"
  "  transition: background-color 120ms ease; }"
  ".list-row:hover { background-color: @bg_hover_row; }"
  ".list-row:selected { background-color: @bg_selected_row; }"
  /* Release headings are independent non-playable items. Real tracks use
   * the ordinary list-row interaction surface, including the first track. */
  ".track-listview > row.section-header-row,"
  " .track-listview > row.section-header-row:hover,"
  " .track-listview > row.section-header-row:active,"
  " .track-listview > row.section-header-row:selected"
  " { background: transparent; border: none; box-shadow: none;"
  "   padding: 0; outline: none; }"
  ".art-thumb { background-color: @art_bg; border-radius: 6px;"
  "  color: @art_glyph; }"
  ".art-large { background-color: @art_bg; border-radius: 12px;"
  "  color: @art_glyph; }"
  ".media-card .art-large { background: transparent; border-radius: 3px; }"
  ".media-card .art-large.missing-art, image.missing-art"
  "  { background: @missing_bg; color: @missing_fg; }"
  /* The artist page's banner. A larger radius than the art tiles because it
   * spans the page rather than sitting in a row of equals, and the same
   * palette entry so it reads as the same family of surface. */
  ".artist-hero { background-color: @art_bg; border-radius: 16px;"
  "  color: @art_glyph; }"
  /* The banner image is clipped to the panel it fills, or a covering image
   * would paint over the rounded corners and square them off. */
  ".artist-hero-art { border-radius: 16px; }"
  ".pill-button { background-color: @bg_selected; border-radius: 999px;"
  "  color: @fg; font-size: 12px; font-weight: 600;"
  "  padding: 4px 14px; min-height: 0; }"
  ".pill-button:hover { background-color: @pill_hover; }"
  ".settings-action { background-color: @bg_selected; border-radius: 8px;"
  "  color: @fg; font-size: 12px; font-weight: 600; padding: 8px 16px; }"
  ".settings-action:hover { background-color: @pill_hover; }"
  /* Settings kit: supplied SVG keycaps (nine-sliced to preserve the corners)
   * with native labels, and the supplied skeletal theme panes. */
  ".settings-island { background-color: @bg_card; border: 1px solid alpha(@fg, 0.10);"
  "  border-radius: 16px; padding: 20px; }"
  ".settings-island-title { color: @fg_strong; font-size: 19px; font-weight: 700; }"
  ".settings-island separator { background-color: alpha(@fg, 0.10); min-height: 1px; }"
  ".shortcuts-editor .dim-text { font-size: 12px; }"
  "list.shortcuts-editor, list.shortcuts-editor > row { background: transparent; }"
  "list.shortcuts-editor > row { padding: 0; }"
  ".shortcut-row { padding: 4px 0; }"
  ".shortcut-name { color: @fg_strong; font-size: 14px; font-weight: 600; }"
  ".shortcut-record-status { color: @fg; font-size: 12px; }"
  "button.shortcut-binding, button.shortcut-binding:hover, button.shortcut-binding:active"
  "  { background: transparent; border: none; box-shadow: none; padding: 2px;"
  "    min-width: 0; min-height: 0; border-radius: 11px; }"
  "button.shortcut-binding:focus-visible { outline: 2px solid alpha(@fg, 0.45); outline-offset: 3px; }"
  ".keycap { background-color: @keycap_bg; background-clip: padding-box; color: @fg_strong;"
  "  border-width: 9px 6px; border-style: solid; border-color: transparent; border-radius: 15px / 18px;"
  "  border-image-slice: 20 fill; border-image-width: 16px; border-image-repeat: stretch;"
  "  min-width: 32px; min-height: 34px; padding: 0; font-size: 13px; font-weight: 600; }"
  ".keycap-modifier { min-width: 56px; }"
  ".keycap-wide { min-width: 128px; }"
  ".keycap-glyph { font-size: 16px; }"
  ".keycap-join { color: @fg_dim; font-size: 17px; }"
  "button.theme-pane { background: alpha(@fg, 0.035); color: @fg;"
  "  border: 2px solid alpha(@fg, 0.13); border-radius: 13px; box-shadow: none;"
  "  padding: 10px; min-width: 0; min-height: 0; }"
  "button.theme-pane:hover { background: alpha(@fg, 0.06); border-color: alpha(@fg, 0.30); }"
  "button.theme-pane.selected { border-color: alpha(@fg, 0.65); }"
  "button.theme-pane:focus-visible { outline: 2px solid alpha(@fg, 0.65); outline-offset: 3px; }"
  ".theme-preview { border-radius: 7px; }"
  ".theme-pane-label { font-size: 15px; font-weight: 600; margin: 2px 0 6px; }"
  ".now-playing-metadata link { color: @fg_dim; text-decoration: none; }"
  ".now-playing-metadata link:hover { color: @fg; text-decoration: underline; }"

  /* Home-specific layout; media-card styling above is shared across pages. */
  ".home-dashboard .title-text { font-size: 28px; }"
  ".home-dashboard .home-card-title { color: @fg_strong; font-size: 13px; font-weight: 700; }"
  ".home-card-subtitle { color: @fg_dim; font-size: 11px; font-weight: 400; }"
  ".home-quick-grid flowboxchild { padding: 0; margin: 0; background: transparent;"
  " border: none; box-shadow: none; }"
  /* A tile has one hover surface, not separate slabs for its two actions. */
  ".home-quick-tile { background: transparent; border-radius: 6px; }"
  ".home-quick-tile:hover, .home-quick-tile:focus-within { background: @bg_hover; }"
  ".home-quick-open, .home-quick-open:hover, .home-quick-open:active"
  " { background: transparent; padding: 3px; border: none; border-radius: 6px; box-shadow: none; }"
  ".home-quick-art { background: transparent; color: @art_glyph; border-radius: 3px; }"
  ".home-quick-play { background: transparent; border: none; color: @fg_dim; padding: 8px;"
  " min-width: 20px; min-height: 20px; margin: 0 8px; border-radius: 6px; box-shadow: none; }"
  ".home-quick-play:hover, .home-quick-play:active"
  " { color: @fg_strong; background: transparent; box-shadow: none; }"
  ".home-text-action, .home-eyebrow { background: transparent; color: @fg_dim;"
  " box-shadow: none; padding: 0; min-height: 22px; border-radius: 4px; font-size: 12px; }"
  ".home-text-action:hover, .home-eyebrow:hover { color: @fg_strong; }"
  ".home-shelf-arrow { background: transparent; color: @fg_dim; border: none;"
  " box-shadow: none; border-radius: 6px; padding: 5px; min-width: 20px; min-height: 20px; }"
  ".home-shelf-arrow:hover { background: @bg_hover; color: @fg_strong; }"
  ".home-eyebrow { font-size: 10px; font-weight: 700; letter-spacing: 1px; }"
  ".home-rotation-tile { background: @bg_card; border-radius: 12px; padding: 12px; box-shadow: none; }"
  ".home-rotation-tile:hover { background: @bg_hover; }"
  ".home-rotation-icon { border-radius: 9px; }"
  ".home-repeat-icon { background: #274152; color: #4ed4df; }"
  ".home-local-icon { background: alpha(@fg,0.12); color: @fg; }"
  ".home-liked-icon { background: #4e324c; color: #e4b9db; }"
  /* Suppress ListView's row hover/focus fill around the single card button. */
  ".home-shelf listview, .home-shelf listview > row"
  " { background: transparent; border: none; box-shadow: none; padding: 0; margin: 0; outline: none; }"

  /* ── Transport ─────────────────────────────────────────────── */
  ".transport-button { color: @fg_sidebar; min-width: 32px; min-height: 32px; }"
  ".transport-button:hover { color: @fg_strong; }"
  ".toggle-active { color: @fg; background-image: linear-gradient(@fg, @fg);"
  "  background-size: 10px 2px; background-repeat: no-repeat;"
  "  background-position: center 90%; }"
  ".like-active, .playback-indicator { color: @fg; }"
  ".playback-bar button.like-active { color: #1db954; }"
  /* The row's liked mark is an indicator inside the duration column, not a
   * control -- no padding, no hover state, nothing to click. */
  ".row-like { padding: 0; }"

  /* ── Sliders ───────────────────────────────────────────────── */
  "scale { min-height: 18px; }"
  "scale trough { background-color: @trough; min-height: 4px;"
  "  border-radius: 2px; }"
  "scale highlight { background-color: @fg_strong; border-radius: 2px; }"
  "scale:disabled highlight { background-color: @trough_muted; }"
  /* `margin: 0` is load-bearing: libadwaita puts a negative margin on scale
   * sliders, which combines with a smaller min-width to give a negative
   * computed size and a stream of GTK warnings. */
  "scale slider { background-color: @knob; min-width: 12px;"
  "  min-height: 12px; border-radius: 6px; margin: 0; }"
  "scale:disabled slider { background-color: @knob_muted; }"
  /* Hide only the seek thumb's paint; retain its geometry and drag target. */
  ".seek-scale slider, .scroll-smoothness-scale slider { opacity: 0; }"
  ".scroll-smoothness-scale highlight { border-radius: 0; }"
  ".volume-scale { padding: 8px 4px; }"
  ".volume-scale slider { min-width: 14px; min-height: 14px; border-radius: 7px;"
  " margin: -5px 0; padding: 0; border: 0; box-shadow: none; }"
  ".volume-scale:hover highlight, .volume-scale:focus highlight { background-color: @fg; }"

  /* ── Text selection ────────────────────────────────────────── */
  /* One selection colour everywhere: the search entry, and any selectable
   * label in results, playlists, liked songs or albums. */
  /* GTK4 models selection as a `selection` node, not the CSS ::selection
   * pseudo-element -- including the latter makes the whole rule fail to
   * parse ("Unknown pseudoclass"). */
  "selection, entry selection, label selection, text selection"
  "  { background-color: @selection; color: @on_accent; }"
  "entry { caret-color: @selection; }"

  /* ── Now playing indicator ─────────────────────────────────── */
  /* Three bars beside the duration on whichever row is playing. The
   * animation is driven in C (track_row.c) rather than by a CSS keyframe,
   * so the tick can be stopped outright when no row is playing instead of
   * leaving the compositor animating an offscreen widget forever. */
  ".eq-bar { background-color: @fg_dim; border-radius: 1px; }"

  /* ── Popovers / context menus ──────────────────────────────── */
  /* libadwaita draws its own popover background from the adw color scheme,
   * which did not match our surfaces — a right-click menu in dark mode came
   * up noticeably lighter than everything around it. Pin the popover chrome
   * and its menu rows to the palette so it matches. */
  "popover > contents, popover > arrow"
  "  { background-color: @bg_card; color: @fg;"
  "    border: 1px solid @border; box-shadow: 0 4px 16px rgba(0,0,0,0.5); }"
  "popover contents { padding: 4px; border-radius: 10px; }"
  "popover modelbutton, popover button.model"
  "  { color: @fg; border-radius: 6px; padding: 6px 10px; }"
  "popover modelbutton:hover, popover button.model:hover"
  "  { background-color: @bg_hover; }"
  "popover separator { background-color: @border; }"
  "button.destructive-hover:hover:not(:disabled), button.destructive-hover:focus-visible:not(:disabled)"
  "  { background: alpha(@destructive,0.18); color: mix(@destructive,@fg_strong,0.28);"
  "    box-shadow: inset 0 0 0 1px alpha(@destructive,0.26), 0 0 6px alpha(@destructive,0.14); }"
  "popover.settings-dropdown-menu contents { padding: 8px; }"
  ".settings-dropdown-menu listview > row { padding: 6px 10px; border-radius: 6px; }"
  ".settings-dropdown-menu scrollbar.vertical,"
  ".settings-dropdown-menu scrollbar.vertical > range,"
  ".settings-dropdown-menu scrollbar.vertical > range > trough"
  "  { min-width: 0; padding: 0; margin: 0; border: 0;"
  "    background: transparent; box-shadow: none; }"
  ".settings-dropdown-menu scrollbar.vertical { min-width: 8px; margin: 4px 4px 4px 6px; }"
  ".settings-dropdown-menu scrollbar.vertical > range > trough > slider"
  "  { min-width: 6px; margin: 0 1px; padding: 0; border: 0; border-radius: 0; }"
  "popover.playlist-submenu, popover.track-context-menu"
  "  { background: transparent; border: none; box-shadow: none; }"
  "popover .context-submenu button:checked { background-color: @bg_hover; }"
  ".playlist-picker-create { min-height: 24px; padding: 6px 12px; }"
  "popover .playlist-picker > separator { margin: 2px 0; }"
  ".playlist-picker-list > row { padding: 0; }"
  ".playlist-picker searchentry { min-height: 28px; padding: 0 8px;"
  "  background-color: alpha(@bg_selected, 0.58); }"
  ".playlist-picker scrollbar.search-page-scrollbar,"
  ".playlist-picker scrollbar.search-page-scrollbar > range,"
  ".playlist-picker scrollbar.search-page-scrollbar > range > trough"
  "  { min-width: 0; margin: 0; padding: 0; border: 0; }"
  ".playlist-picker scrollbar.search-page-scrollbar > range > trough > slider"
  "  { min-width: 6px; margin: 0 1px; padding: 0; border: 0; border-radius: 0; }"

  /* ── Scrollbars ────────────────────────────────────────────── */
  /* Non-overlay, so it sits in a gutter beside the list, not over it. */
  /* Greyed rather than hidden: the track is part of the release and its
   * absence would look like a gap in the tracklist. Dimmed to read as
   * unavailable at a glance, the way Spotify greys them. */
  /* Native floating dialogs keep their sizing, keyboard behavior and shape,
   * but use our palette rather than Adwaita's unrelated gray surfaces. */
  ".spotifygtk-dialog { --dialog-bg-color: @bg_card; --dialog-fg-color: @fg; }"
  ".spotifygtk-dialog sheet { background-color: @bg_card; color: @fg; }"
  ".spotifygtk-dialog entry { background-color: @bg_selected; color: @fg; }"
  ".spotifygtk-dialog .response-area button,"
  " .spotifygtk-dialog .playlist-wizard-actions button"
  "  { background-color: @bg_selected; color: @fg; }"
  ".spotifygtk-dialog .response-area button:hover,"
  " .spotifygtk-dialog .playlist-wizard-actions button:hover"
  "  { background-color: @bg_hover; color: @fg_strong; }"
  ".spotifygtk-dialog button:disabled { color: @fg_dimmer; }"
  ".artwork-open, .artwork-open:hover, .artwork-open:active"
  " { background: transparent; padding: 0; border: 0; box-shadow: none; min-width: 0; min-height: 0; }"
  ".artwork-viewer sheet { background: transparent; border: 0; border-radius: 0;"
  " padding: 0; box-shadow: none; outline: none; }"
  ".dialog-title { font-size: 15px; font-weight: 700; color: @fg_strong; }"
  ".dialog-primary { background-color: @fg_strong; color: @bg_chrome;"
  "  font-size: 13px; font-weight: 700; border-radius: 999px;"
  "  padding: 8px 22px; min-height: 0; border: none;"
  "  transition: opacity 140ms ease; }"
  ".dialog-primary:hover { opacity: 0.86; }"
  ".dialog-primary:disabled { background-color: @bg_selected; color: @fg_dim; }"
  ".dialog-secondary { background: transparent; color: @fg;"
  "  font-size: 13px; font-weight: 600; border-radius: 999px;"
  "  padding: 8px 18px; min-height: 0; border: none;"
  "  transition: background-color 140ms ease; }"
  ".dialog-secondary:hover { background-color: @bg_hover; color: @fg_strong; }"
  ".playlist-removal .message-area { padding-top: 20px; padding-bottom: 0; border-spacing: 6px; }"
  ".playlist-removal .response-area { padding-top: 14px; }"
  /* The wizard puts its own buttons in the message area. Remove the gap
   * before the empty response area, keeping Adwaita's outer padding. */
  ".playlist-wizard .message-area { padding-top: 18px; padding-bottom: 0; border-spacing: 14px; }"
  ".playlist-wizard .message-area.has-body { border-spacing: 4px; }"
  ".playlist-wizard .response-area { padding-top: 0; }"
  ".playlist-wizard:not(.cropping) .playlist-wizard-actions { margin-top: 8px; }"
  ".playlist-wizard.cropping scale { padding: 4px 8px; }"
  ".playlist-wizard-actions button { border-radius: 12px; min-height: 20px;"
  "  padding: 12px 8px; font-weight: 700; }"
  ".spotifygtk-dialog .playlist-wizard-actions button.playlist-next:disabled"
  "  { opacity: 1; color: @fg_dim; }"
  ".spotifygtk-dialog .playlist-wizard-actions button.playlist-next:not(:disabled)"
  "  { background-color: @fg; color: @bg_chrome; }"
  ".spotifygtk-dialog .playlist-wizard-actions button.playlist-next:hover:not(:disabled)"
  "  { background-color: @ctrl_fill_hover; }"
  ".playlist-image-picker .dim-text { font-weight: 400; font-size: 12px; }"
  "button.playlist-image-picker { padding: 0; background: alpha(@fg,0.045);"
  "  border: 1px dashed alpha(@fg,0.32); border-radius: 12px; color: @fg; }"
  "button.playlist-image-picker.has-image { border: 1px solid alpha(@fg,0.12); }"
  "button.playlist-image-picker:hover { background: alpha(@fg,0.09);"
  "  border-color: alpha(@fg,0.62); }"
  ".playlist-destination { border-radius: 10px; padding: 10px;"
  "  background-color: alpha(currentColor, 0.06); }"
  ".playlist-create-button { border-radius: 8px; }"
  ".notice { border-radius: 10px; padding: 11px 13px; color: @fg_strong;"
  "  border: 1px solid alpha(@fg,0.16); background-color: @bg_card; }"
  ".notice .notice-heading { font-weight: 700; font-size: 13px; }"
  ".notice .notice-detail { color: mix(@fg_strong,@bg_card,0.25); font-size: 12px; }"
  ".notice button { padding: 6px 11px; min-height: 20px; font-size: 12px;"
  "  background: alpha(@fg,0.09); border-radius: 8px; color: @fg_strong; }"
  ".notice button.flat { min-width: 16px; padding: 4px; background: transparent; color: @fg_dim; }"
  ".notice button:hover { background: alpha(@fg,0.16); }"
  ".notice.information { background-color: mix(@bg_content,@selection,0.09); border-color: alpha(@selection,0.32); }"
  ".notice.information .notice-icon { color: @selection; }"
  ".notice.caution { background-color: mix(@bg_content,@caution_color,0.08); border-color: alpha(@caution_color,0.32); }"
  ".notice.caution .notice-icon { color: @caution_color; }"
  ".notice.failure { background-color: mix(@bg_content,@destructive,0.08); border-color: alpha(@destructive,0.32); }"
  ".notice.failure .notice-icon { color: @destructive; }"
  ".notice.positive { background-color: mix(@bg_content,@fg,0.09); border-color: alpha(@fg,0.34); }"
  ".notice.positive .notice-icon { color: @fg; }"
  ".spotifygtk-dialog .response-area button.destructive-action { background: #bd2736; color: white; }"
  ".spotifygtk-dialog .response-area button.destructive-action:hover { background: #a21b28; }"
  ".dialog-section { font-size: 11px; font-weight: 700; letter-spacing: 0.6px;"
  "                  text-transform: uppercase; color: @fg_dim; }"
  ".pick-row { padding: 7px 10px; border-radius: 6px; }"
  ".pick-row:hover { background-color: @bg_hover; }"
  ".track-unavailable { opacity: 0.42; }"
  ".context-play { background-color: @fg_strong; color: @bg_content;"
  "  border-radius: 8px; font-weight: 700; padding: 5px 16px; }"
  ".context-play:hover { opacity: 0.85; }"
  ".artist-release-cover { border-radius: 8px; background-color: @bg_hover; }"

  "scrollbar { background-color: transparent; border: none; }"
  "scrollbar.search-page-scrollbar,"
  "scrollbar.search-page-scrollbar trough"
  "  { background: transparent; border: none; box-shadow: none; padding: 0; }"
  "scrollbar slider { background-color: @trough; border-radius: 6px;"
  "  min-width: 8px; margin: 2px; }"
  "scrollbar slider:hover { background-color: @scroll_hover; }";

/* One @define-color block per theme. Dark is the shipped design, verbatim. */
static const gchar *palette_dark =
  "@define-color shortcut_panel #111111;"
  ".keycap { border-image-source: url('resource:///com/github/spotifygtk/SpotifyNative/keycaps/dark.svg'); }"
  ".recording .keycap { border-image-source: url('resource:///com/github/spotifygtk/SpotifyNative/keycaps/dark-active.svg'); }"
  "@define-color keycap_bg #1d1d1d; @define-color keycap_border #595959;"
  "@define-color bg_chrome #0a0a0a;  @define-color bg_panel #0f0f0f;"
  "@define-color bg_content #121212; @define-color bg_card #1a1a1a;"
  "@define-color bg_hover #242424;   @define-color bg_hover_row #1c1c1c;"
  "@define-color bg_selected #1f1f1f;@define-color bg_selected_row #232323;"
  "@define-color border #000000;"
  "@define-color fg #e8e8e8;         @define-color fg_strong #ffffff;"
  "@define-color fg_dim #9a9a9a;     @define-color fg_dimmer #7a7a7a;"
  "@define-color fg_sidebar #b8b8b8;"
  "@define-color selection #60A5FA;"
  "@define-color destructive #e5484d; @define-color caution_color #ffbd58;"
  "@define-color on_accent #0a0a0a;"
  "@define-color ctrl_fill #ffffff;  @define-color ctrl_fill_hover #f0f0f0;"
  "@define-color ctrl_on_fill #0a0a0a;"
  "@define-color knob #ffffff;       @define-color knob_muted #6e6e6e;"
  "@define-color trough #3a3a3a;     @define-color trough_muted #4a4a4a;"
  "@define-color scroll_hover #4e4e4e;@define-color pill_hover #2c2c2c;"
  "@define-color missing_bg #191919; @define-color missing_fg #888888;"
  "@define-color art_bg #151515;     @define-color art_glyph #3e3e3e;";

/* Crisp white: dark ink on white, with a deeper blue selection
 * that stays legible on light. Play button / knob invert to near-black. */
static const gchar *palette_white =
  "@define-color shortcut_panel #ffffff;"
  ".keycap { border-image-source: url('resource:///com/github/spotifygtk/SpotifyNative/keycaps/white.svg'); }"
  ".recording .keycap { border-image-source: url('resource:///com/github/spotifygtk/SpotifyNative/keycaps/white-active.svg'); }"
  "@define-color keycap_bg #f7f7f7; @define-color keycap_border #cacaca;"
  "@define-color bg_chrome #ffffff;  @define-color bg_panel #f6f6f6;"
  "@define-color bg_content #ffffff; @define-color bg_card #eeeeee;"
  "@define-color bg_hover #e6e6e6;   @define-color bg_hover_row #f0f0f0;"
  "@define-color bg_selected #e4e4e4;@define-color bg_selected_row #e4e4e4;"
  "@define-color border #e2e2e2;"
  "@define-color fg #202020;         @define-color fg_strong #0a0a0a;"
  "@define-color fg_dim #6a6a6a;     @define-color fg_dimmer #8a8a8a;"
  "@define-color fg_sidebar #565656;"
  "@define-color selection #2f6fed;"
  "@define-color destructive #d32f2f; @define-color caution_color #925300;"
  "@define-color on_accent #ffffff;"
  "@define-color ctrl_fill #0a0a0a;  @define-color ctrl_fill_hover #2a2a2a;"
  "@define-color ctrl_on_fill #ffffff;"
  "@define-color knob #0a0a0a;       @define-color knob_muted #b4b4b4;"
  "@define-color trough #d2d2d2;     @define-color trough_muted #dedede;"
  "@define-color scroll_hover #b8b8b8;@define-color pill_hover #dcdcdc;"
  "@define-color missing_bg #eaeaea; @define-color missing_fg #777777;"
  "@define-color art_bg #e6e6e6;     @define-color art_glyph #bcbcbc;";

/* Dark+ uses the same light-center/dark-surround hierarchy as Dark, with a
 * near-black canvas and AMOLED-black side panels and chrome. Cards, hover
 * states and popovers remain distinct from both surfaces. */
static const gchar *palette_dark_plus =
  "@define-color shortcut_panel #0d0d0d;"
  ".keycap { border-image-source: url('resource:///com/github/spotifygtk/SpotifyNative/keycaps/dark-plus.svg'); }"
  ".recording .keycap { border-image-source: url('resource:///com/github/spotifygtk/SpotifyNative/keycaps/dark-plus-active.svg'); }"
  "@define-color keycap_bg #151515; @define-color keycap_border #484848;"
  "@define-color bg_chrome #000000;  @define-color bg_panel #000000;"
  "@define-color bg_content #040404; @define-color bg_card #121212;"
  "@define-color bg_hover #1a1a1a;   @define-color bg_hover_row #161616;"
  "@define-color bg_selected #202020;@define-color bg_selected_row #202020;"
  "@define-color border #242424;"
  "@define-color fg #e4e4e4;         @define-color fg_strong #f2f2f2;"
  "@define-color fg_dim #a8a8a8;     @define-color fg_dimmer #737373;"
  "@define-color fg_sidebar #b6b6b6;"
  "@define-color selection #60A5FA;"
  "@define-color destructive #e5484d; @define-color caution_color #ffbd58;"
  "@define-color on_accent #000000;"
  "@define-color ctrl_fill #f2f2f2;  @define-color ctrl_fill_hover #d8d8d8;"
  "@define-color ctrl_on_fill #000000;"
  "@define-color knob #f2f2f2;       @define-color knob_muted #606060;"
  "@define-color trough #303030;     @define-color trough_muted #242424;"
  "@define-color scroll_hover #505050;@define-color pill_hover #292929;"
  "@define-color missing_bg #191919; @define-color missing_fg #888888;"
  "@define-color art_bg #121212;     @define-color art_glyph #444444;";

/* Milk: a warm off-white. Same structure as White, cream-shifted, with warm
 * near-black ink so it reads softer than the crisp White theme. */
static const gchar *palette_milk =
  "@define-color shortcut_panel #f8f3ea;"
  ".keycap { border-image-source: url('resource:///com/github/spotifygtk/SpotifyNative/keycaps/milk.svg'); }"
  ".recording .keycap { border-image-source: url('resource:///com/github/spotifygtk/SpotifyNative/keycaps/milk-active.svg'); }"
  "@define-color keycap_bg #f2eee6; @define-color keycap_border #c8beae;"
  "@define-color bg_chrome #f5f0e6;  @define-color bg_panel #efe9db;"
  "@define-color bg_content #faf6ee; @define-color bg_card #ece5d5;"
  "@define-color bg_hover #e6ddcc;   @define-color bg_hover_row #efe9db;"
  "@define-color bg_selected #e2d8c4;@define-color bg_selected_row #e2d8c4;"
  "@define-color border #e3daca;"
  "@define-color fg #34302a;         @define-color fg_strong #1e1b15;"
  "@define-color fg_dim #75695a;     @define-color fg_dimmer #9a8d78;"
  "@define-color fg_sidebar #6a5f4f;"
  "@define-color selection #2f6fed;"
  "@define-color destructive #d32f2f; @define-color caution_color #925300;"
  "@define-color on_accent #ffffff;"
  "@define-color ctrl_fill #2a241b;  @define-color ctrl_fill_hover #43392c;"
  "@define-color ctrl_on_fill #f5f0e6;"
  "@define-color knob #2a241b;       @define-color knob_muted #b3a88f;"
  "@define-color trough #d9ceb8;     @define-color trough_muted #e2d8c4;"
  "@define-color scroll_hover #bcae97;@define-color pill_hover #ded3bd;"
  "@define-color missing_bg #eaeaea; @define-color missing_fg #777777;"
  "@define-color art_bg #e6ddcc;     @define-color art_glyph #bcae97;";

static const gchar *
palette_for (SpotifyGtkTheme theme)
{
  switch (theme) {
    case SPOTIFYGTK_THEME_LIGHT: return palette_white;
    case SPOTIFYGTK_THEME_MILK:  return palette_milk;
    case SPOTIFYGTK_THEME_DARK_PLUS: return palette_dark_plus;
    case SPOTIFYGTK_THEME_DARK:
    default:                     return palette_dark;
  }
}

/*
 * Apply a theme by reloading one provider held on the display. It is created
 * once and its contents replaced on each switch, so a theme change restyles
 * the running window with no restart. AdwStyleManager is steered alongside so
 * libadwaita's own drawing (dropdown popups, entries, the context menu) picks
 * the matching light/dark base rather than fighting the palette.
 */
static void
apply_theme (SpotifyGtkTheme theme)
{
  static GtkCssProvider *provider = NULL;
  static gint applied_theme = -1;
  static gint applied_accent = -1;
  SpotifyGtkAccent accent = spotifygtk_settings_get_accent (spotifygtk_settings_get_default ());
  /* The settings singleton emits one generic "changed" signal. A scroll or
   * audio setting must not reload the display-wide provider: that dirties
   * every CSS node and can turn the next animated scroll into a full-tree
   * style-validation pass. */
  if (provider && applied_theme == (gint) theme && applied_accent == (gint) accent)
    return;

  /* Resolve app-owned symbols consistently across desktop icon themes. */
  gtk_icon_theme_add_resource_path (
    gtk_icon_theme_get_for_display (gdk_display_get_default ()),
    "/com/github/spotifygtk/SpotifyNative/icons");

  if (!provider) {
    provider = gtk_css_provider_new ();
    gtk_style_context_add_provider_for_display (gdk_display_get_default (),
                                                GTK_STYLE_PROVIDER (provider),
                                                GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  }

  gboolean dark = theme == SPOTIFYGTK_THEME_DARK || theme == SPOTIFYGTK_THEME_DARK_PLUS;
  const gchar *color = accent == SPOTIFYGTK_ACCENT_ORANGE
    ? (dark ? "#ff9e64" : "#a94000")
    : (dark ? "#60a5fa" : "#2f6fed");
  g_autofree gchar *accent_css = g_strdup_printf (
    "@define-color accent_bg_color %s; @define-color accent_color %s;"
    "@define-color accent_fg_color %s; @define-color selection %s;"
    ".accent { color: %s; } .playback-indicator { color: #1db954; }",
    color, color, dark ? "#000000" : "#ffffff", color, color);
  g_autofree gchar *css = g_strconcat (palette_for (theme), theme_body, accent_css, NULL);
  gtk_css_provider_load_from_string (provider, css);
  applied_theme = (gint) theme;
  applied_accent = (gint) accent;
  if (g_getenv ("SPOTIFY_SCROLL_STATS"))
    g_message ("style-profile: display theme provider reloaded theme=%d",
               (gint) theme);

  adw_style_manager_set_color_scheme (
    adw_style_manager_get_default (),
    (theme == SPOTIFYGTK_THEME_DARK || theme == SPOTIFYGTK_THEME_DARK_PLUS)
      ? ADW_COLOR_SCHEME_FORCE_DARK
      : ADW_COLOR_SCHEME_FORCE_LIGHT);
}


/* Push the equaliser from settings into the player service. Called on startup
 * and whenever settings change, so a slider move applies to live audio. */
static void
apply_eq_from_settings (SpotifyGtkNativeWindow *self)
{
  SpotifyGtkSettings *s = spotifygtk_settings_get_default ();
  spotifygtk_player_service_set_eq (self->player,
                                    spotifygtk_settings_get_eq_gains (s),
                                    spotifygtk_settings_get_eq_enabled (s));

  spotifygtk_output_set_device (spotifygtk_settings_get_output_device (s),
                                spotifygtk_settings_get_output_fallback (s));
  spotifygtk_player_service_set_audio_options (
      self->player, spotifygtk_settings_get_audio_options (s));
  spotifygtk_player_service_set_output_rate (
    self->player,
    spotifygtk_settings_sample_rate_hz (
      spotifygtk_settings_get_sample_rate (spotifygtk_settings_get_default ())));
  spotifygtk_player_service_set_output_format (
    self->player,
    16 + 8 * spotifygtk_settings_get_sample_format (s),
    spotifygtk_settings_get_resampler_mode (s));
}

static void
on_settings_theme_changed (SpotifyGtkSettings *settings, gpointer user_data)
{
  SpotifyGtkNativeWindow *self = user_data;
  apply_theme (spotifygtk_settings_get_theme (settings));
  spotifygtk_catalog_cache_set_enabled (spotifygtk_settings_get_caching_enabled (settings));
  apply_eq_from_settings (self);
  if (self->sidebar) {
    gboolean separate = spotifygtk_settings_get_show_playlists_separately (settings);
    spotifygtk_sidebar_set_playlists_visible (self->sidebar, separate);
    if (!separate && self->page_stack &&
        g_strcmp0 (gtk_stack_get_visible_child_name (self->page_stack),
                   "playlists") == 0)
      navigate_to_page (self, "library");
  }
  if (self->page_stack) {
    GtkStackTransitionType transition =
      spotifygtk_settings_get_page_crossfade (settings)
        ? GTK_STACK_TRANSITION_TYPE_CROSSFADE
        : GTK_STACK_TRANSITION_TYPE_NONE;
    if (gtk_stack_get_transition_type (self->page_stack) != transition)
      gtk_stack_set_transition_type (self->page_stack, transition);
  }
}

/* === Construction === */
/*
 * Drop the icon from our own title bar.
 *
 * This desktop asks for "icon:minimize,maximize,close", and the moment the
 * window had an icon name to draw, that leading slot started drawing it --
 * putting an app icon in the header bar, which is not what the header bar is
 * for. The icon belongs in the task bar, and that comes from the desktop file
 * rather than from here.
 *
 * Only the icon token is removed. Button order, and which buttons appear at
 * all, stay whatever the desktop asked for, so this does not quietly override
 * a preference while fixing an unrelated one.
 */
static gchar *
layout_without_icon (const gchar *layout)
{
  if (!layout)
    return NULL;

  g_auto(GStrv) sides = g_strsplit (layout, ":", 2);
  GString *out = g_string_new (NULL);

  for (guint s = 0; sides[s]; s++) {
    if (s > 0)
      g_string_append_c (out, ':');

    g_auto(GStrv) items = g_strsplit (sides[s], ",", -1);
    gboolean first = TRUE;
    for (guint i = 0; items[i]; i++) {
      if (g_strcmp0 (items[i], "icon") == 0)
        continue;
      if (!first)
        g_string_append_c (out, ',');
      g_string_append (out, items[i]);
      first = FALSE;
    }
  }

  return g_string_free (out, FALSE);
}

static void
sync_decoration_layout (GtkHeaderBar *header)
{
  GtkSettings *settings = gtk_settings_get_default ();
  if (!settings)
    return;

  g_autofree gchar *layout = NULL;
  g_object_get (settings, "gtk-decoration-layout", &layout, NULL);

  g_autofree gchar *stripped = layout_without_icon (layout);
  gtk_header_bar_set_decoration_layout (header, stripped);
}

static void
on_decoration_layout_changed (GtkHeaderBar *header)
{
  sync_decoration_layout (header);
}

static void
on_presentation_scale_changed (SpotifyGtkSettings *settings, SpotifyGtkNativeWindow *self)
{
  guint percent = spotifygtk_settings_get_ui_scale (settings);
  double scale = spotifygtk_presentation_scale (percent);
  if (self->sidebar_breakpoint && self->panel_breakpoint &&
      self->breakpoint_scale != scale) {
    /* Window breakpoints use surface coordinates; the panes below the zoom
     * wrapper use logical coordinates. Compare the same available space at
     * every zoom, before their combined minimum overflows the native window. */
    g_autoptr(AdwBreakpointCondition) sidebar_condition =
      adw_breakpoint_condition_new_length (ADW_BREAKPOINT_CONDITION_MAX_WIDTH,
                                           TWO_PANE_BREAKPOINT * scale, ADW_LENGTH_UNIT_PX);
    g_autoptr(AdwBreakpointCondition) panel_condition =
      adw_breakpoint_condition_new_length (ADW_BREAKPOINT_CONDITION_MAX_WIDTH,
                                           1050 * scale, ADW_LENGTH_UNIT_PX);
    adw_breakpoint_set_condition (self->sidebar_breakpoint, sidebar_condition);
    adw_breakpoint_set_condition (self->panel_breakpoint, panel_condition);
    self->breakpoint_scale = scale;
  }
  if (!self->presentation_base) return;
  gboolean native = percent == 0 || percent == 100;
  GtkWidget *current = adw_application_window_get_content (ADW_APPLICATION_WINDOW (self));
  if (native == (current == self->presentation_base)) return;
  GtkWidget *focus = gtk_window_get_focus (GTK_WINDOW (self));
  if (focus) g_object_ref (focus);
  g_object_ref (current);
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (self), NULL);
  if (current != self->presentation_base) spotifygtk_presentation_detach (current);
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (self),
    spotifygtk_presentation_wrap (self->presentation_base));
  g_object_unref (current);
  if (focus) {
    gtk_widget_grab_focus (focus);
    g_object_unref (focus);
  }
}

static void
on_fullscreen_changed (SpotifyGtkNativeWindow *self, GParamSpec *pspec, gpointer unused)
{
  (void) pspec; (void) unused;
  if (self->header_handle)
    gtk_widget_set_visible (self->header_handle, !gtk_window_is_fullscreen (GTK_WINDOW (self)));
}

#ifdef G_OS_WIN32
static LRESULT
native_hit_result (SpotifyGtkNativeWindow *self, int hit)
{
  if (g_object_get_data (G_OBJECT (self), "native-window-trace") &&
      GPOINTER_TO_INT (g_object_get_data (G_OBJECT (self), "native-last-hit")) != hit) {
    g_message ("native-window: hit=%d", hit);
    g_object_set_data (G_OBJECT (self), "native-last-hit", GINT_TO_POINTER (hit));
  }
  return hit;
}

/* GTK's CSD move gesture uses GDK's simulated drag, which does not enter the
 * Windows shell move loop (and therefore cannot trigger Aero Snap). Keep the
 * GTK header, but expose its non-interactive region as a native caption. The
 * subclass belongs only to this HWND and is removed before the widget dies. */
static LRESULT CALLBACK
native_window_proc (HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam,
                    UINT_PTR subclass_id, DWORD_PTR data)
{
  SpotifyGtkNativeWindow *self = (SpotifyGtkNativeWindow *) data;
  gboolean trace = g_object_get_data (G_OBJECT (self), "native-window-trace") != NULL;
  if (trace && (message == WM_ENTERSIZEMOVE || message == WM_EXITSIZEMOVE ||
                message == WM_NCLBUTTONDOWN || message == WM_LBUTTONDOWN ||
                message == WM_STYLECHANGED))
    g_message ("native-window: message=0x%x hit=%u style=0x%lx",
      message, (unsigned) wparam, (unsigned long) GetWindowLongPtrW (hwnd, GWL_STYLE));
  if (message == WM_NCDESTROY) {
    RemoveWindowSubclass (hwnd, native_window_proc, subclass_id);
    return DefSubclassProc (hwnd, message, wparam, lparam);
  }
  if (message == WM_NCCALCSIZE && wparam) {
    /* Native style bits make the window eligible for shell snapping, but GTK
     * draws the frame. A maximized client must stay inside the work area. */
    if (IsZoomed (hwnd) && !gtk_window_is_fullscreen (GTK_WINDOW (self))) {
      MONITORINFO monitor = { .cbSize = sizeof (MONITORINFO) };
      if (GetMonitorInfoW (MonitorFromWindow (hwnd, MONITOR_DEFAULTTONEAREST), &monitor))
        ((NCCALCSIZE_PARAMS *) lparam)->rgrc[0] = monitor.rcWork;
    }
    return 0;
  }
  if (message == WM_NCHITTEST && !gtk_window_is_fullscreen (GTK_WINDOW (self))) {
    POINT point = { GET_X_LPARAM (lparam), GET_Y_LPARAM (lparam) };
    RECT client;
    if (ScreenToClient (hwnd, &point) && GetClientRect (hwnd, &client)) {
      int scale = gtk_widget_get_scale_factor (GTK_WIDGET (self));
      /* Let the shell own edge resizing too, rather than GDK's simulated
       * resize. Do not expose resize edges while maximized. */
      if (!IsZoomed (hwnd) && gtk_window_get_resizable (GTK_WINDOW (self))) {
        int border = MAX (1, 6 * scale);
        gboolean left = point.x < border, right = point.x >= client.right - border;
        gboolean top = point.y < border, bottom = point.y >= client.bottom - border;
        if (top) return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
        if (bottom) return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
      }
      double native_x, native_y;
      gtk_native_get_surface_transform (GTK_NATIVE (self), &native_x, &native_y);
      GtkWidget *picked = gtk_widget_pick (GTK_WIDGET (self),
        (double) point.x / scale - native_x, (double) point.y / scale - native_y,
        GTK_PICK_DEFAULT);
      /* Buttons, dialogs and text inputs must retain their GTK interaction.
       * Test ancestry rather than fixed pixels so interface zoom and DPI work. */
      for (GtkWidget *widget = picked; widget; widget = gtk_widget_get_parent (widget)) {
        if (GTK_IS_BUTTON (widget)) {
          if (gtk_widget_has_css_class (widget, "maximize") &&
              gtk_widget_is_sensitive (widget))
            return native_hit_result (self, HTMAXBUTTON);
          return native_hit_result (self, HTCLIENT);
        }
        if (GTK_IS_EDITABLE (widget)) return native_hit_result (self, HTCLIENT);
        if (widget == self->header_handle) return native_hit_result (self, HTCAPTION);
      }
      if (trace && point.y < 64 * scale)
        native_hit_result (self, HTCLIENT);
    }
  }
  /* Native caption messages must reach Windows, not GTK's gesture handlers.
   * GDK still receives position/state changes and owns rendering and pacing. */
  if ((message == WM_NCLBUTTONDOWN || message == WM_NCLBUTTONUP ||
       message == WM_NCLBUTTONDBLCLK || message == WM_NCRBUTTONUP) &&
      (wparam == HTCAPTION || wparam == HTMAXBUTTON ||
       (wparam >= HTLEFT && wparam <= HTBOTTOMRIGHT)))
    return DefWindowProcW (hwnd, message, wparam, lparam);
  LRESULT result = DefSubclassProc (hwnd, message, wparam, lparam);
  if (trace && message == WM_GETMINMAXINFO) {
    MINMAXINFO *limits = (MINMAXINFO *) lparam;
    g_message ("native-window: limits min=%ldx%ld max=%ldx%ld",
      limits->ptMinTrackSize.x, limits->ptMinTrackSize.y,
      limits->ptMaxTrackSize.x, limits->ptMaxTrackSize.y);
  }
  return result;
}

static void
on_native_window_realize (GtkWidget *widget, gpointer unused)
{
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (widget));
  if (!GDK_IS_WIN32_SURFACE (surface)) return;
  HWND hwnd = gdk_win32_surface_get_handle (surface);
  g_object_set_data (G_OBJECT (widget), "native-window-trace",
    g_getenv ("SPOTIFY_WINDOW_DIAGNOSTICS") ? GINT_TO_POINTER (1) : NULL);
  if (!SetWindowSubclass (hwnd, native_window_proc, 1, (DWORD_PTR) widget)) {
    g_warning ("Could not enable native Windows title-bar integration");
    return;
  }
  /* Update GDK's decoration model, not only the HWND bits. Otherwise its
   * next layout strips the bits again; fighting WM_STYLECHANGING instead
   * would make GDK repeatedly adjust the frame on every layout. The native
   * calculation hook above keeps our GTK header as the visible title bar. */
  gdk_toplevel_set_decorated (GDK_TOPLEVEL (surface), TRUE);
  SetWindowPos (hwnd, NULL, 0, 0, 0, 0,
    SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  if (g_object_get_data (G_OBJECT (widget), "native-window-trace"))
    g_message ("native-window: initialized style=0x%lx",
      (unsigned long) GetWindowLongPtrW (hwnd, GWL_STYLE));
  (void) unused;
}

static void
on_native_window_unrealize (GtkWidget *widget, gpointer unused)
{
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (widget));
  if (GDK_IS_WIN32_SURFACE (surface))
    RemoveWindowSubclass (gdk_win32_surface_get_handle (surface), native_window_proc, 1);
  (void) unused;
}
#endif

static void
spotifygtk_native_window_constructed (GObject *object)
{
  SpotifyGtkNativeWindow *self = SPOTIFYGTK_NATIVE_WINDOW (object);
  G_OBJECT_CLASS (spotifygtk_native_window_parent_class)->constructed (object);

  /* Apply the persisted theme now, and re-apply whenever it changes — the
   * settings page writes through the same singleton, so a dropdown change
   * restyles the running window live. */
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  apply_theme (spotifygtk_settings_get_theme (settings));
  spotifygtk_catalog_cache_set_enabled (spotifygtk_settings_get_caching_enabled (settings));
  g_signal_connect (settings, "changed",
                    G_CALLBACK (on_settings_theme_changed), self);

  gtk_window_set_title (GTK_WINDOW (self), "SpotifyGTK");
  gtk_window_set_default_size (GTK_WINDOW (self), 1800, 900);
#ifdef GDK_WINDOWING_WAYLAND
  /* Hyprland can report tiled edges for a floating, unmaximized window.
   * Its clip then starts at the buffer origin rather than GTK's inset
   * window geometry. Avoid the outer shadow before the first configure.
   * Our own GtkWindowHandle and GtkHeaderBar remain inside the surface. */
  if (GDK_IS_WAYLAND_DISPLAY (gtk_widget_get_display (GTK_WIDGET (self))) &&
      spotifygtk_presentation_uses_compositor_frame (g_getenv ("XDG_CURRENT_DESKTOP")))
    gtk_window_set_decorated (GTK_WINDOW (self), FALSE);
#endif
#ifdef G_OS_WIN32
  gtk_widget_add_css_class (GTK_WIDGET (self), "native-shell-frame");
  g_signal_connect (self, "realize", G_CALLBACK (on_native_window_realize), NULL);
  g_signal_connect (self, "unrealize", G_CALLBACK (on_native_window_unrealize), NULL);
#endif

  /* Create core services */
  self->player = spotifygtk_player_service_new ();
  spotifygtk_player_service_set_volume (self->player, (gint) spotifygtk_settings_get_volume (settings));
  spotifygtk_player_service_set_local_path_resolver (
    self->player, spotifygtk_local_catalog_dup_track_path);
  self->session = spotifygtk_native_session_new ();
  spotifygtk_native_session_set_connect_volume (self->session, spotifygtk_settings_get_volume (settings));
  self->loading_sources = g_hash_table_new (g_direct_hash, g_direct_equal);

  /* Seed the equaliser from the persisted settings now that the player
   * exists; later changes arrive via the settings "changed" handler. */
  apply_eq_from_settings (self);

  g_signal_connect (self->player, "state-changed",
                    G_CALLBACK (on_player_state_changed), self);
  g_signal_connect (self->player, "prepare-next",
                    G_CALLBACK (on_prepare_next), self);
  g_signal_connect (self->player, "now-playing-changed",
                    G_CALLBACK (on_now_playing_changed), self);
  g_signal_connect (self->player, "position-changed",
                    G_CALLBACK (on_player_position_changed), self);
  g_signal_connect (self->session, "remote-command",
                    G_CALLBACK (on_session_remote_command), self);
  g_signal_connect (self->session, "connect-devices-changed",
                    G_CALLBACK (on_connect_devices_changed), self);
  g_signal_connect (self->session, "connect-playback-changed",
                    G_CALLBACK (on_connect_playback_changed), self);
  g_signal_connect (self->session, "transfer-requested",
                    G_CALLBACK (on_session_transfer_requested), self);
  g_signal_connect (self->session, "state-changed",
                    G_CALLBACK (on_session_state_changed), self);

  /* Root vertical box: header + content + playback bar */
  self->root_box = GTK_BOX (gtk_box_new (GTK_ORIENTATION_VERTICAL, 0));
  gtk_widget_set_vexpand (GTK_WIDGET (self->root_box), TRUE);
  gtk_widget_set_hexpand (GTK_WIDGET (self->root_box), TRUE);

  /* Header bar. A real GtkHeaderBar rather than a plain box, so the window
   * controls and drag-to-move come from GTK instead of being drawn on. */
  GtkWidget *header = gtk_header_bar_new ();
  gtk_header_bar_set_show_title_buttons (GTK_HEADER_BAR (header), TRUE);
  sync_decoration_layout (GTK_HEADER_BAR (header));
  g_signal_connect_object (gtk_settings_get_default (),
                           "notify::gtk-decoration-layout",
                           G_CALLBACK (on_decoration_layout_changed),
                           header, G_CONNECT_SWAPPED);

  GtkWidget *menu_btn = gtk_button_new_from_icon_name ("spotifygtk-menu-symbolic");
  self->menu_btn = menu_btn;
  gtk_widget_add_css_class (menu_btn, "flat");
  gtk_widget_set_tooltip_text (menu_btn, "Show or hide the sidebar");
  g_signal_connect (menu_btn, "clicked",
                    G_CALLBACK (on_sidebar_collapse_toggled), self);
  gtk_header_bar_pack_start (GTK_HEADER_BAR (header), menu_btn);

  /* Browser-style Back/Forward over the page history. */
  self->nav_back = gtk_button_new_from_icon_name ("spotifygtk-back-symbolic");
  gtk_widget_add_css_class (self->nav_back, "flat");
  gtk_widget_set_tooltip_text (self->nav_back, "Back");
  gtk_widget_set_sensitive (self->nav_back, FALSE);
  g_signal_connect (self->nav_back, "clicked", G_CALLBACK (on_nav_back_clicked), self);
  gtk_header_bar_pack_start (GTK_HEADER_BAR (header), self->nav_back);

  self->nav_fwd = gtk_button_new_from_icon_name ("spotifygtk-forward-symbolic");
  gtk_widget_add_css_class (self->nav_fwd, "flat");
  gtk_widget_set_tooltip_text (self->nav_fwd, "Forward");
  gtk_widget_set_sensitive (self->nav_fwd, FALSE);
  g_signal_connect (self->nav_fwd, "clicked", G_CALLBACK (on_nav_fwd_clicked), self);
  gtk_header_bar_pack_start (GTK_HEADER_BAR (header), self->nav_fwd);

  GtkWidget *title = gtk_label_new ("SpotifyGTK");
  gtk_widget_add_css_class (title, "title");
  gtk_label_set_ellipsize (GTK_LABEL (title), PANGO_ELLIPSIZE_END);
  /* Ellipsize gives this a tiny minimum width, while the natural width remains
   * the complete title. It can therefore use every available header pixel
   * without a long song increasing the window's minimum size. */
  gtk_widget_set_hexpand (title, TRUE);
  gtk_header_bar_set_title_widget (GTK_HEADER_BAR (header), title);
  self->window_title = title;

  /* Keep the same header, but inside the native dialog host rather than
   * outside it as GtkWindow:titlebar. Only the main header is a drag handle. */
  GtkWidget *header_handle = gtk_window_handle_new ();
  self->header_handle = header_handle;
  gtk_window_handle_set_child (GTK_WINDOW_HANDLE (header_handle), header);

  /* Horizontal paned: sidebar | (content | queue) */
  self->main_paned = GTK_PANED (gtk_paned_new (GTK_ORIENTATION_HORIZONTAL));

  /* Sidebar (270px) */
  self->sidebar = spotifygtk_sidebar_new ();
  spotifygtk_sidebar_set_playlists_visible (
    self->sidebar, spotifygtk_settings_get_show_playlists_separately (
      spotifygtk_settings_get_default ()));
  gtk_widget_set_size_request (GTK_WIDGET (self->sidebar), 270, -1);
  gtk_widget_add_css_class (GTK_WIDGET (self->sidebar), "sidebar");
  g_signal_connect (self->sidebar, "page-activated",
                    G_CALLBACK (on_sidebar_page_activated), self);
  g_signal_connect (self->sidebar, "pin-requested",
                    G_CALLBACK (on_pin_requested), self);
  g_signal_connect (self->sidebar, "unpin-requested",
                    G_CALLBACK (on_sidebar_unpin_requested), self);
  g_signal_connect (self->sidebar, "pinned-activated",
                    G_CALLBACK (on_pinned_activated), self);
  g_signal_connect (self->sidebar, "collapse-toggled",
                    G_CALLBACK (on_sidebar_collapse_toggled), self);
  /* Pins outlive the session, so they are on screen before sign-in rather
   * than appearing once something has loaded. */
  refresh_pinned_sidebar (self);

  gtk_paned_set_start_child (self->main_paned, GTK_WIDGET (self->sidebar));
  gtk_paned_set_resize_start_child (self->main_paned, FALSE);
  gtk_paned_set_shrink_start_child (self->main_paned, FALSE);

  /* Content + Queue paned */
  self->content_paned = GTK_PANED (gtk_paned_new (GTK_ORIENTATION_HORIZONTAL));

  /* Main content area */
  GtkWidget *content_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_hexpand (content_box, TRUE);
  gtk_widget_set_vexpand (content_box, TRUE);
  gtk_widget_add_css_class (content_box, "main-content");

  self->page_stack = GTK_STACK (gtk_stack_new ());
  gtk_stack_set_transition_type (self->page_stack,
    spotifygtk_settings_get_page_crossfade (spotifygtk_settings_get_default ())
      ? GTK_STACK_TRANSITION_TYPE_CROSSFADE
      : GTK_STACK_TRANSITION_TYPE_NONE);
  gtk_widget_set_hexpand (GTK_WIDGET (self->page_stack), TRUE);
  gtk_widget_set_vexpand (GTK_WIDGET (self->page_stack), TRUE);

  self->home_page = spotifygtk_home_page_new ();
  g_signal_connect (self->home_page, "loading-changed",
                    G_CALLBACK (on_page_loading_changed), self);
  self->search_page = spotifygtk_search_page_new ();
  g_signal_connect (self->search_page, "loading-changed",
                    G_CALLBACK (on_page_loading_changed), self);
  self->liked_page = spotifygtk_liked_songs_page_new ();
  /* The initial set contains only device favorites, not a completed Spotify
   * collection. Arm the filter only when liked_page_to_ui finishes pagination. */
  spotifygtk_local_favorites_foreach (self->local_favorites,
                                      seed_local_favorite_row, self);
  g_signal_connect (self->liked_page, "loading-changed",
                    G_CALLBACK (on_page_loading_changed), self);
  self->library_page = spotifygtk_library_page_new ();
  g_signal_connect (self->library_page, "loading-changed",
                    G_CALLBACK (on_page_loading_changed), self);
  g_signal_connect (self->library_page, "playlists-requested",
                    G_CALLBACK (on_library_playlists_requested), self);
  g_signal_connect (self->library_page, "new-playlist-requested",
                    G_CALLBACK (on_library_new_playlist), self);
  self->settings_page = spotifygtk_settings_page_new ();
  g_signal_connect_swapped (self->settings_page, "log-out",
                            G_CALLBACK (spotifygtk_native_window_log_out), self);
  g_signal_connect (self->settings_page, "sign-in",
                    G_CALLBACK (on_settings_sign_in), self);
  spotifygtk_settings_page_set_account (self->settings_page, NULL);
  self->context_page = spotifygtk_context_page_new ();
  self->order_notice = notice_new (G_CALLBACK (on_order_action), self);
  g_signal_connect (self->order_notice->box, "notify::visible", G_CALLBACK (on_order_notice_hidden), NULL);
  gtk_widget_set_margin_start (self->order_notice->box, 35);
  gtk_widget_set_margin_end (self->order_notice->box, 35);
  gtk_widget_set_margin_top (self->order_notice->box, 12);
  gtk_box_prepend (GTK_BOX (self->context_page), self->order_notice->box);
  spotifygtk_context_page_set_device_playlists (self->context_page,
                                               self->device_playlists);
  g_signal_connect (self->context_page, "loading-changed",
                    G_CALLBACK (on_page_loading_changed), self);
  g_signal_connect (self->context_page, "play-requested",
                    G_CALLBACK (on_context_play_requested), self);
  self->artist_page  = spotifygtk_artist_page_new ();
  g_signal_connect (self->artist_page, "loading-changed",
                    G_CALLBACK (on_page_loading_changed), self);

  gtk_stack_add_named (self->page_stack, GTK_WIDGET (self->home_page), "home");
  gtk_stack_add_named (self->page_stack, GTK_WIDGET (self->search_page), "search");
  gtk_stack_add_named (self->page_stack, GTK_WIDGET (self->liked_page), "liked");
  gtk_stack_add_named (self->page_stack, GTK_WIDGET (self->library_page), "library");
  /*
   * Playlists has no data source yet, so this page exists to say so rather
   * than to hide the gap. It used to be a footer on the Library page, where it
   * permanently cost that grid a row of albums to display one sentence.
   *
   * It needs spclient's rootlist endpoint, which returns playlist4_external
   * protobuf rather than the JSON the catalog path parses. A playlist still
   * opens fine once its URI is known -- context-resolve handles
   * spotify:playlist:<id> like everything else.
   */
  {
    GtkWidget *pl = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start (pl, 35);
    gtk_widget_set_margin_end (pl, 12);
    gtk_widget_set_margin_top (pl, 24);

    GtkWidget *pl_heading = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *pl_title = gtk_label_new ("Playlists");
    gtk_widget_add_css_class (pl_title, "title-text");
    gtk_label_set_xalign (GTK_LABEL (pl_title), 0.0);
    gtk_widget_set_hexpand (pl_title, TRUE);
    gtk_box_append (GTK_BOX (pl_heading), pl_title);
    GtkWidget *new_playlist = gtk_button_new_from_icon_name ("spotifygtk-add-symbolic");
    gtk_widget_add_css_class (new_playlist, "playlist-create-button");
    gtk_widget_set_tooltip_text (new_playlist, "Create playlist");
    gtk_accessible_update_property (GTK_ACCESSIBLE (new_playlist),
      GTK_ACCESSIBLE_PROPERTY_LABEL, "Create playlist", -1);
    g_signal_connect (new_playlist, "clicked",
                      G_CALLBACK (on_new_device_playlist), self);
    gtk_box_append (GTK_BOX (pl_heading), new_playlist);
    gtk_box_append (GTK_BOX (pl), pl_heading);

    /*
     * Presented as cards, like albums. The rootlist gives only URIs, so a card
     * starts with its URI as the title and is completed as two further
     * requests land: the playlist's head for its name, and its first track for
     * a cover. Playlists carry no picture of their own -- the attributes hold
     * a name and nothing else -- so the cover is borrowed from the first track,
     * which is what an auto-generated playlist image is anyway.
     */
    self->playlists_grid = spotifygtk_album_grid_new_grid ();
    gtk_widget_set_vexpand (GTK_WIDGET (self->playlists_grid), TRUE);
    spotifygtk_album_grid_set_content_margins (self->playlists_grid, 0, 2);
    g_signal_connect (self->playlists_grid, "album-activated",
                      G_CALLBACK (on_playlist_card_activated), self);
    g_signal_connect (self->playlists_grid, "card-needs-resolve",
                      G_CALLBACK (on_playlist_card_needs_resolve), self);
    wire_album_grid_common (self, self->playlists_grid);
    gtk_box_append (GTK_BOX (pl), GTK_WIDGET (self->playlists_grid));

    self->playlists_status = gtk_label_new ("Not signed in yet.");
    gtk_widget_add_css_class (self->playlists_status, "dim-text");
    gtk_label_set_xalign (GTK_LABEL (self->playlists_status), 0.0);
    gtk_box_append (GTK_BOX (pl), self->playlists_status);

    gtk_stack_add_named (self->page_stack, pl, "playlists");
  }

  gtk_stack_add_named (self->page_stack, GTK_WIDGET (self->settings_page), "settings");
  gtk_stack_add_named (self->page_stack, GTK_WIDGET (self->context_page), "context");
  gtk_stack_add_named (self->page_stack, GTK_WIDGET (self->artist_page), "artist");
  /* GtkStack only unmaps its inactive children; their CSS nodes otherwise
   * remain visible and participate in every animated frame's validation. */
  spotifygtk_page_stack_hide_inactive (self->page_stack);

  /* Every track list — search results, liked songs, and an opened album or
   * artist — routes activation, queueing and album/artist navigation through
   * the window via the same handlers. Home and Library have no lists yet. */
  wire_track_list (self, spotifygtk_search_page_get_list (self->search_page));
  wire_track_list (self, spotifygtk_liked_songs_page_get_list (self->liked_page));
  wire_track_list (self, spotifygtk_context_page_get_list (self->context_page));
  wire_track_list (self, spotifygtk_artist_page_get_list (self->artist_page));

  /* The artist page builds a list per release after this point, so it needs
   * the same wiring applied to each as it is created. */
  spotifygtk_artist_page_set_list_wire (self->artist_page, wire_track_list_for, self);

  wire_album_grid (self, spotifygtk_search_page_get_album_grid (self->search_page));
  g_signal_connect (self->home_page, "grid-added", G_CALLBACK (on_home_grid_added), self);
  g_signal_connect (self->home_page, "context-requested", G_CALLBACK (on_home_context_requested), self);
  g_signal_connect (self->home_page, "destination-requested", G_CALLBACK (on_home_destination), self);
  wire_album_grid (self, spotifygtk_library_page_get_album_grid (self->library_page));
  wire_album_grid (self, spotifygtk_library_page_get_alt_album_grid (self->library_page));
  g_signal_connect (spotifygtk_library_page_get_album_grid (self->library_page),
                    "card-needs-resolve",
                    G_CALLBACK (on_playlist_card_needs_resolve), self);
  g_signal_connect (spotifygtk_library_page_get_alt_album_grid (self->library_page),
                    "card-needs-resolve",
                    G_CALLBACK (on_playlist_card_needs_resolve), self);
  {
    SpotifyGtkAlbumGrid *artists =
      spotifygtk_library_page_get_artist_grid (self->library_page);
    g_signal_connect (artists, "album-activated",
                      G_CALLBACK (on_artist_card_activated), self);
    wire_album_grid_common (self, artists);
  }

  gtk_box_append (GTK_BOX (content_box), GTK_WIDGET (self->page_stack));
  gtk_paned_set_start_child (self->content_paned, content_box);
  gtk_paned_set_resize_start_child (self->content_paned, TRUE);
  gtk_paned_set_shrink_start_child (self->content_paned, FALSE);

  /* Now Playing panel (300px) */
  self->now_playing_panel = spotifygtk_now_playing_panel_new ();
  g_signal_connect_object (self->now_playing_panel, "queue-move",
                           G_CALLBACK (on_queue_move), self, 0);
  g_signal_connect (self->now_playing_panel, "context-requested",
                    G_CALLBACK (on_panel_context_requested), self);
  g_signal_connect_swapped (self->now_playing_panel, "collapse-requested",
                            G_CALLBACK (spotifygtk_native_window_collapse_queue), self);
  gtk_widget_set_size_request (GTK_WIDGET (self->now_playing_panel), 300, -1);
  gtk_widget_add_css_class (GTK_WIDGET (self->now_playing_panel), "now-playing-panel");
  gtk_paned_set_end_child (self->content_paned, GTK_WIDGET (self->now_playing_panel));
  gtk_paned_set_resize_end_child (self->content_paned, FALSE);
  gtk_paned_set_shrink_end_child (self->content_paned, FALSE);

  gtk_paned_set_end_child (self->main_paned, GTK_WIDGET (self->content_paned));
  gtk_paned_set_resize_end_child (self->main_paned, TRUE);
  gtk_paned_set_shrink_end_child (self->main_paned, FALSE);

  /* Set positions */
  gtk_paned_set_position (self->main_paned, 270);

  g_signal_connect (self->content_paned, "notify::position",
                    G_CALLBACK (on_content_paned_position), self);

  /* The content/panel divider is deliberately not given a fixed position.
   * A hardcoded pixel value only lines up at one window width; at any other
   * it leaves a dead strip between the track list and the Now Playing
   * panel. With resize_end FALSE the panel takes its own size request and
   * the content absorbs the rest, at every width. */

  gtk_widget_set_vexpand (GTK_WIDGET (self->main_paned), TRUE);
  gtk_box_append (GTK_BOX (self->root_box), GTK_WIDGET (self->main_paned));

  /* Playback bar (80px) */
  self->playback_bar = spotifygtk_playback_bar_new ();
  spotifygtk_playback_bar_set_volume (self->playback_bar, (gint) spotifygtk_settings_get_volume (settings));
  /* No fixed height. The bar gained a second row (progress under the
   * transport buttons), and an 80px request clipped it against the bottom
   * of the window -- it now sizes to its content. */
  gtk_widget_add_css_class (GTK_WIDGET (self->playback_bar), "playback-bar");
  g_signal_connect (self->playback_bar, "like-toggled",
                    G_CALLBACK (on_playback_like_toggled), self);
  /* Restore the persisted modes before anything can play, and without
   * emitting -- these setters are the source of the values, not a reaction. */
  {
    SpotifyGtkSettings *st = spotifygtk_settings_get_default ();
    self->shuffle = spotifygtk_settings_get_shuffle (st);
    self->repeat  = (SpotifyGtkRepeatMode) spotifygtk_settings_get_repeat (st);
    spotifygtk_playback_bar_set_modes (
      self->playback_bar,
      self->shuffle ? SPOTIFYGTK_SHUFFLE_NORMAL : SPOTIFYGTK_SHUFFLE_OFF,
      self->repeat);
  }
  g_signal_connect (self->playback_bar, "shuffle-mode-changed",
                    G_CALLBACK (on_shuffle_mode_changed), self);
  g_signal_connect (self->playback_bar, "repeat-changed",
                    G_CALLBACK (on_repeat_changed), self);
  g_signal_connect (self->playback_bar, "play-clicked",
                    G_CALLBACK (on_play_clicked), self);
  g_signal_connect (self->playback_bar, "pause-clicked",
                    G_CALLBACK (on_pause_clicked), self);
  g_signal_connect (self->playback_bar, "next-clicked",
                    G_CALLBACK (on_next_clicked), self);
  g_signal_connect (self->playback_bar, "prev-clicked",
                    G_CALLBACK (on_prev_clicked), self);
  g_signal_connect (self->playback_bar, "volume-changed",
                    G_CALLBACK (on_volume_changed), self);
  g_signal_connect (self->playback_bar, "connect-devices-requested",
                    G_CALLBACK (on_connect_devices_requested), self);
  g_signal_connect (self->playback_bar, "connect-device-selected",
                    G_CALLBACK (on_connect_device_selected), self);
  g_signal_connect (self->playback_bar, "connect-picker-closed",
                    G_CALLBACK (on_connect_picker_closed), self);
  spotifygtk_context_page_set_action_handler (self->context_page,
                                              on_header_action, self);
  spotifygtk_artist_page_set_follow_handler (self->artist_page,
                                             on_artist_follow_toggled, self);
  spotifygtk_artist_page_set_release_action (self->artist_page,
                                              on_artist_release_action, self);

  g_signal_connect (self->playback_bar, "seek",
                    G_CALLBACK (on_seek_requested), self);
  g_signal_connect (self->playback_bar, "queue-clicked",
                    G_CALLBACK (on_queue_clicked), self);
  gtk_box_append (GTK_BOX (self->root_box), GTK_WIDGET (self->playback_bar));

  /* The whole UI sits under an overlay so the login gate can cover it. */
  GtkWidget *shell = gtk_overlay_new ();
  gtk_overlay_set_child (GTK_OVERLAY (shell), GTK_WIDGET (self->root_box));

  /* One window-wide activity line immediately below the title bar. It is an
   * overlay rather than another root-box child, so its two pixels never push
   * the sidebar, pages, Now Playing panel, or playback bar out of place. */
  self->loading_bar = GTK_PROGRESS_BAR (gtk_progress_bar_new ());
  gtk_widget_add_css_class (GTK_WIDGET (self->loading_bar), "loading-progress");
  gtk_widget_set_halign (GTK_WIDGET (self->loading_bar), GTK_ALIGN_FILL);
  gtk_widget_set_valign (GTK_WIDGET (self->loading_bar), GTK_ALIGN_START);
  gtk_widget_set_hexpand (GTK_WIDGET (self->loading_bar), TRUE);
  gtk_widget_set_can_target (GTK_WIDGET (self->loading_bar), FALSE);
  gtk_widget_set_visible (GTK_WIDGET (self->loading_bar), FALSE);
  gtk_overlay_add_overlay (GTK_OVERLAY (shell), GTK_WIDGET (self->loading_bar));

  self->login_gate = build_login_gate (self);
  gtk_overlay_add_overlay (GTK_OVERLAY (shell), self->login_gate);
  GtkWidget *notices = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_valign (notices, GTK_ALIGN_START);
  gtk_widget_set_halign (notices, GTK_ALIGN_CENTER);
  gtk_widget_set_margin_top (notices, 48);
  gtk_overlay_add_overlay (GTK_OVERLAY (shell), notices);
  self->connection_notice = overlay_notice (notices, G_CALLBACK (connection_action), self, FALSE);
  self->feedback = overlay_notice (notices, G_CALLBACK (check_playlist_action), self, FALSE);
  self->playback_notice = overlay_notice (shell, G_CALLBACK (playback_action), self, TRUE);
  g_signal_connect_object (g_network_monitor_get_default (), "network-changed",
                           G_CALLBACK (network_changed), self, 0);

  GtkWidget *window_content = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_append (GTK_BOX (window_content), header_handle);
  gtk_widget_set_vexpand (shell, TRUE);
  gtk_box_append (GTK_BOX (window_content), shell);
  self->presentation_base = g_object_ref_sink (window_content);
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (self),
    spotifygtk_presentation_wrap (window_content));
  g_signal_connect_object (settings, "changed", G_CALLBACK (on_presentation_scale_changed), self, 0);
  spotifygtk_dialog_host_bind (ADW_APPLICATION_WINDOW (self));
  self->held_shortcuts = g_hash_table_new (g_direct_hash, g_direct_equal);
  bind_shortcuts (GTK_WIDGET (self), self);
  g_signal_connect (self, "notify::is-active", G_CALLBACK (on_window_active_changed), NULL);
  g_signal_connect (self, "notify::visible-dialog", G_CALLBACK (on_shortcut_dialog_changed), NULL);
  g_signal_connect (self, "notify::fullscreened", G_CALLBACK (on_fullscreen_changed), NULL);
  /* Breakpoints negotiate a small minimum BEFORE the window manager tiles
   * the native surface. Hiding side panes only after allocation is too late:
   * the old combined minimum prevented half-screen snapping on Windows. */
  gtk_widget_set_size_request (GTK_WIDGET (self), 784, 815);
  AdwBreakpoint *sidebar_breakpoint = adw_breakpoint_new (
    adw_breakpoint_condition_parse ("max-width: 1150px"));
  self->sidebar_breakpoint = sidebar_breakpoint;
  adw_breakpoint_add_setters (sidebar_breakpoint, G_OBJECT (self->sidebar), "visible", FALSE, NULL);
  adw_application_window_add_breakpoint (ADW_APPLICATION_WINDOW (self), sidebar_breakpoint);
  AdwBreakpoint *panel_breakpoint = adw_breakpoint_new (
    adw_breakpoint_condition_parse ("max-width: 1050px"));
  self->panel_breakpoint = panel_breakpoint;
  adw_breakpoint_add_setters (panel_breakpoint,
    G_OBJECT (self->sidebar), "visible", FALSE,
    G_OBJECT (self->now_playing_panel), "visible", FALSE, NULL);
  adw_application_window_add_breakpoint (ADW_APPLICATION_WINDOW (self), panel_breakpoint);
  on_presentation_scale_changed (settings, self);
  mpris_start (self);


  /* Sign in only if there is something to sign in with. Starting the session
   * without a token would send it down the AP path just to fail, so the gate
   * goes up first and the session starts when the user comes back from the
   * browser. Everything protocol-related happens on the session's worker
   * thread; "state-changed" arrives back here on the GTK thread. */
  self->collection_sync
      = spotifygtk_collection_sync_new (collection_sync_send, self);
  g_signal_connect_object (self->collection_sync, "settled",
                           G_CALLBACK (collection_sync_settled), self, 0);
  g_signal_connect_object (self->collection_sync, "authentication-required",
                           G_CALLBACK (collection_authentication_required),
                           self, 0);
  self->auth = native_auth_new ();
  g_signal_connect (self->auth, "completed", G_CALLBACK (on_auth_completed), self);
  restore_playback_bookmark (self, NULL);

  /* has_credentials, not has_valid_token: an hour-old access token refreshes
   * silently inside the session, and gating on validity put a login screen in
   * the way every time one expired. If the refresh genuinely fails the session
   * reports FAILED and the gate comes back up. */
  if (native_auth_has_credentials (self->auth)) {
    /* Keep the opaque gate over pages until READY.  Hiding it here exposed
     * the pages during the AP/login5 handshake, so they briefly rendered
     * "Not signed in yet" even though the stored credentials were valid. */
    spotifygtk_native_window_show_login_gate (self, "Signing in…");
    gtk_widget_set_sensitive (self->login_button, FALSE);
    set_loading_source (self, self->session, TRUE);
    spotifygtk_native_session_start (self->session);
  } else {
    spotifygtk_native_window_show_login_gate (self, NULL);
  }

  /* SPOTIFY_START_PAGE opens straight onto a given page, so a specific one
   * can be exercised without clicking through the UI. Unknown names fall
   * back to Home via navigate_to_page's own guard. */
  const gchar *start_page = g_getenv ("SPOTIFY_START_PAGE");
  navigate_to_page (self, (start_page && *start_page) ? start_page : "home");

#ifdef SPOTIFYGTK_VERBOSE
  /* Capture a baseline once construction has selected its first page, then
   * keep sampling. This source and all /proc/Win32 work compile out of normal
   * builds with the rest of the verbose diagnostics. */
  sample_process_memory (self);
  self->memory_sample_id = g_timeout_add_seconds (5, sample_process_memory, self);
#endif
}

static void
spotifygtk_native_window_dispose (GObject *object)
{
  SpotifyGtkNativeWindow *self = SPOTIFYGTK_NATIVE_WINDOW (object);
  g_clear_pointer (&self->playlist_picker, playlist_pick_free);
  if (self->player) save_playback_bookmark (self);
  clear_remote_playback_ui (self);
  cancel_connect_request (self);
  if (self->playback_bar)
    spotifygtk_playback_bar_close_connect_dialog (self->playback_bar);
  g_clear_pointer (&self->playlist_card_requests, g_hash_table_unref);
  while (!g_queue_is_empty (&self->playlist_card_pending)) {
    PlaylistCard *c = g_queue_pop_head (&self->playlist_card_pending);
    g_weak_ref_set (&c->window, NULL);
    playlist_card_free (c);
  }

  if (self->cover_release_handler) {
    g_signal_handler_disconnect (self->cover_release_clock,
                                 self->cover_release_handler);
    self->cover_release_handler = 0;
  }
  g_clear_object (&self->cover_release_clock);
  g_clear_pointer (&self->pending_cover_releases, g_ptr_array_unref);

  if (self->mpris_connection && self->mpris_root_registration)
    g_dbus_connection_unregister_object (self->mpris_connection,
                                         self->mpris_root_registration);
  if (self->mpris_connection && self->mpris_player_registration)
    g_dbus_connection_unregister_object (self->mpris_connection,
                                         self->mpris_player_registration);
  self->mpris_root_registration = 0;
  self->mpris_player_registration = 0;
  if (self->mpris_owner_id) {
    g_bus_unown_name (self->mpris_owner_id);
    self->mpris_owner_id = 0;
  }
  g_clear_object (&self->mpris_connection);

  g_clear_handle_id (&self->collection_change_id, g_source_remove);
  g_clear_handle_id (&self->dev_nav_probe_id, g_source_remove);
  g_clear_handle_id (&self->playlists_timeout_id, g_source_remove);
#ifdef SPOTIFYGTK_VERBOSE
  g_clear_handle_id (&self->memory_sample_id, g_source_remove);
#endif
  if (self->loading_tick_id && self->loading_bar) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self->loading_bar),
                                     self->loading_tick_id);
    self->loading_tick_id = 0;
  }
  g_clear_pointer (&self->loading_sources, g_hash_table_unref);
  g_signal_handlers_disconnect_by_data (spotifygtk_settings_get_default (), self);
  g_clear_object (&self->presentation_base);
  self->sidebar_breakpoint = self->panel_breakpoint = NULL;
  g_clear_pointer (&self->held_shortcuts, g_hash_table_unref);
  self->header_handle = NULL;
  spotifygtk_settings_flush (spotifygtk_settings_get_default ());
  if (self->auth)
    g_signal_handlers_disconnect_by_data (self->auth, self);
  if (self->session) {
    /* StateEvent and Mercury dispatches deliberately retain the session while
     * queued. Disconnect first so those refs cannot delay session disposal
     * and then call back into a window whose widgets are already gone. */
    g_signal_handlers_disconnect_by_data (self->session, self);
    spotifygtk_native_session_cancel_callbacks (self->session);
  }
  if (self->player)
    g_signal_handlers_disconnect_by_data (self->player, self);
  g_clear_object (&self->player);
  g_clear_object (&self->session);
  g_clear_pointer (&self->current_track_uri, g_free);
  g_clear_pointer (&self->local_player_uri, g_free);
  g_clear_pointer (&self->last_audible_uri, g_free);
  g_clear_pointer (&self->play_context_uri, g_free);
  g_clear_pointer (&self->pending_pause_uri, g_free);
  g_clear_pointer (&self->play_context, g_ptr_array_unref);
  g_clear_pointer (&self->order, g_array_unref);
  smart_saved_queue_clear (self);
  interrupted_context_clear (self);
  g_clear_pointer (&self->nav_history, g_ptr_array_unref);
  if (self->collection_sync)
    spotifygtk_collection_sync_stop (self->collection_sync);
  g_clear_object (&self->collection_sync);
  g_clear_pointer (&self->display_tracks, g_hash_table_unref);
  g_clear_pointer (&self->awaiting_uri, g_free);
  g_clear_pointer (&self->liked_uris, g_hash_table_unref);
  g_clear_pointer (&self->local_favorites, spotifygtk_local_favorites_free);
  g_clear_pointer (&self->device_playlists, spotifygtk_device_playlists_free);
  g_clear_pointer (&self->playlist_action_uri, g_free);
  g_clear_pointer (&self->followed_uris, g_hash_table_unref);
  g_clear_pointer (&self->followed_dates, g_hash_table_unref);
  g_clear_pointer (&self->liked_building, g_hash_table_unref);
  /* Unhook first: a weak-ref callback firing after this point would write
   * into a window that is already going away. */
  if (self->card_grids) {
    for (guint i = 0; i < self->card_grids->len; i++)
      g_object_weak_unref (G_OBJECT (self->card_grids->pdata[i]), on_wired_grid_gone, self);
    g_clear_pointer (&self->card_grids, g_ptr_array_unref);
  }
  g_clear_pointer (&self->card_playback_contexts, g_hash_table_unref);
  if (self->track_lists) {
    for (guint i = 0; i < self->track_lists->len; i++)
      g_object_weak_unref (G_OBJECT (g_ptr_array_index (self->track_lists, i)),
                           on_wired_list_gone, self);
    g_clear_pointer (&self->track_lists, g_ptr_array_unref);
  }
  if (self->auth)
    native_auth_cancel (self->auth);
  g_clear_object (&self->auth);
  cancel_queue_reads (self);
  if (self->user_queue) {
    g_queue_free_full (self->user_queue, (GDestroyNotify) spotifygtk_native_track_free);
    self->user_queue = NULL;
  }

  G_OBJECT_CLASS (spotifygtk_native_window_parent_class)->dispose (object);
}

static gboolean
spotifygtk_native_window_close_request (GtkWindow *window)
{
  save_playback_bookmark (SPOTIFYGTK_NATIVE_WINDOW (window));
  return GTK_WINDOW_CLASS (spotifygtk_native_window_parent_class)->close_request (window);
}

static void
spotifygtk_native_window_class_init (SpotifyGtkNativeWindowClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->constructed = spotifygtk_native_window_constructed;
  object_class->dispose = spotifygtk_native_window_dispose;
  GTK_WINDOW_CLASS (klass)->close_request = spotifygtk_native_window_close_request;
}


/* Kept small enough to be worth reclaiming, large enough that restoring the
 * window does not repaint from an empty cache. */
#define COVER_SUSPENDED_BUDGET (4 * 1024 * 1024)

/*
 * GdkToplevel::suspended is true when the compositor says the surface is not
 * visible -- minimised, on another workspace, fully occluded. That is the one
 * moment cached art is provably not being looked at, so it is the one moment
 * worth dropping it: the cache otherwise holds its 48MB ceiling for the life
 * of the process.
 *
 * Deliberately not hooked to focus. Alt-tabbing away leaves the window on
 * screen, and throwing away art someone is still looking at to save a few
 * megabytes would trade a visible repaint for an invisible gain.
 */
static void
on_toplevel_suspended (GdkToplevel *toplevel, GParamSpec *pspec, gpointer user_data)
{
  (void) pspec; (void) user_data;
  if (gdk_toplevel_get_state (toplevel) & GDK_TOPLEVEL_STATE_SUSPENDED)
    spotifygtk_cover_trim_to (COVER_SUSPENDED_BUDGET);
}

static void
on_window_realize (GtkWidget *widget, gpointer user_data)
{
  (void) user_data;
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (widget));
  if (GDK_IS_TOPLEVEL (surface))
    g_signal_connect (surface, "notify::state",
                      G_CALLBACK (on_toplevel_suspended), NULL);
}

static void
spotifygtk_native_window_init (SpotifyGtkNativeWindow *self)
{
  spotifygtk_frame_policy_bind (GTK_WIDGET (self));
  g_signal_connect (self, "realize", G_CALLBACK (on_window_realize), NULL);

  self->context_index = -1;
  self->liked_uris = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->local_favorites = spotifygtk_local_favorites_new ();
  self->device_playlists = spotifygtk_device_playlists_new ();
  spotifygtk_local_favorites_foreach (self->local_favorites,
                                      merge_local_favorite_uri, self->liked_uris);
  self->user_queue = g_queue_new ();
  self->nav_history = g_ptr_array_new_with_free_func (nav_entry_free);
  self->nav_pos = -1;
}

SpotifyGtkNativeWindow *
spotifygtk_native_window_new (GtkApplication *app)
{
  return g_object_new (SPOTIFYGTK_TYPE_NATIVE_WINDOW,
                       "application", app,
                       NULL);
}

void
spotifygtk_native_window_navigate_to_settings (SpotifyGtkNativeWindow *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_WINDOW (self));
  navigate_to_page (self, "settings");
}

void
spotifygtk_native_window_navigate_to (SpotifyGtkNativeWindow *self,
                                      const gchar *page_name)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_WINDOW (self));
  navigate_to_page (self, page_name);
}

void
spotifygtk_native_window_set_playing (SpotifyGtkNativeWindow *self,
                                      gboolean is_playing)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_WINDOW (self));
  spotifygtk_playback_bar_set_playing (self->playback_bar, is_playing);
  spotifygtk_now_playing_panel_set_playing (self->now_playing_panel, is_playing);
}

void
spotifygtk_native_window_set_track_info (SpotifyGtkNativeWindow *self,
                                         const gchar *track_name,
                                         const gchar *artist,
                                         const gchar *album,
                                         const gchar *album_art_url)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_WINDOW (self));

  /* Display-only: the selected URI is owned by select_and_play_track and must
   * not be touched here. (This used to g_free it without clearing, leaving a
   * dangling pointer for the next play click and dispose to double-free.) */
  spotifygtk_playback_bar_set_track (self->playback_bar, track_name, artist);
  spotifygtk_playback_bar_set_share_uri (self->playback_bar,
                                        self->current_track_uri);
  spotifygtk_now_playing_panel_set_track (self->now_playing_panel,
                                          track_name, artist, album);
  spotifygtk_now_playing_panel_set_album_art (self->now_playing_panel, album_art_url);
  (void) album_art_url;
}

void
spotifygtk_native_window_set_progress (SpotifyGtkNativeWindow *self,
                                       gint64 position_ms,
                                       gint64 duration_ms)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_WINDOW (self));
  spotifygtk_playback_bar_set_progress (self->playback_bar, position_ms, duration_ms);
  spotifygtk_now_playing_panel_set_progress (self->now_playing_panel, position_ms, duration_ms);
}

static void
spotifygtk_native_window_collapse_queue (SpotifyGtkNativeWindow *self)
{
  spotifygtk_native_window_set_queue_expanded (self, FALSE);
}

void
spotifygtk_native_window_set_queue_expanded (SpotifyGtkNativeWindow *self,
                                             gboolean expanded)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_WINDOW (self));

  if (expanded && single_side_pane (self))
    gtk_widget_set_visible (GTK_WIDGET (self->sidebar), FALSE);
  gtk_widget_set_visible (GTK_WIDGET (self->now_playing_panel), expanded);
}
