/*
 * settings.h — Persisted user preferences.
 *
 * A process-wide singleton backed by a key file at
 * ~/.config/spotify-native/settings.ini. GSettings would mean shipping and
 * installing a schema before the app can start, which is a poor trade while
 * the option set is still moving; a key file has no install step and is
 * inspectable by hand.
 *
 * Only the options that actually do something today are read by anything.
 * The rest are stored so the UI can round-trip them, and are marked in the
 * settings page as not yet implemented rather than silently ignored.
 */

#pragma once

#include "audio/options.h"
#include "search_relevance.h"
#include <glib-object.h>

G_BEGIN_DECLS

typedef enum {
  SPOTIFYGTK_THEME_DARK,
  SPOTIFYGTK_THEME_LIGHT,
  SPOTIFYGTK_THEME_MILK,
  /* Appended to preserve the persisted numeric values of existing themes. */
  SPOTIFYGTK_THEME_DARK_PLUS,
} SpotifyGtkTheme;

typedef enum {
  SPOTIFYGTK_ACCENT_BLUE,
  SPOTIFYGTK_ACCENT_ORANGE,
} SpotifyGtkAccent;

/*
 * Persisted values 0 and 1 predate the third mode, so their numeric order is
 * intentionally preserved. PLAYBACK_ONLY keeps art solely in the Now Playing
 * panel and playback bar; NONE prevents even those images from loading.
 */
typedef enum {
  SPOTIFYGTK_MEDIA_PLAYBACK_ONLY,
  SPOTIFYGTK_MEDIA_FULL,
  SPOTIFYGTK_MEDIA_NONE,
} SpotifyGtkMediaMode;

typedef enum {
  SPOTIFYGTK_SAMPLE_RATE_DEFAULT,
  SPOTIFYGTK_SAMPLE_RATE_44100,
  SPOTIFYGTK_SAMPLE_RATE_48000,
  SPOTIFYGTK_SAMPLE_RATE_96000,
  SPOTIFYGTK_SAMPLE_RATE_192000,
  SPOTIFYGTK_SAMPLE_RATE_384000,
} SpotifyGtkSampleRate;

typedef enum {
  SPOTIFYGTK_SAMPLE_FORMAT_16,
  SPOTIFYGTK_SAMPLE_FORMAT_24,
  SPOTIFYGTK_SAMPLE_FORMAT_32,
} SpotifyGtkSampleFormat;

typedef enum {
  SPOTIFYGTK_RESAMPLER_POLYPHASE,
  SPOTIFYGTK_RESAMPLER_LINEAR,
} SpotifyGtkResamplerMode;

/* GSK selects one renderer for the lifetime of the process. AUTOMATIC leaves
 * that choice to GTK; the other values are applied before GTK initializes and
 * therefore take effect on the next launch. */
typedef enum {
  SPOTIFYGTK_RENDERER_AUTOMATIC,
  SPOTIFYGTK_RENDERER_VULKAN,
  SPOTIFYGTK_RENDERER_OPENGL,
  SPOTIFYGTK_RENDERER_CAIRO,
} SpotifyGtkRenderer;

#define SPOTIFYGTK_TYPE_SETTINGS (spotifygtk_settings_get_type ())
G_DECLARE_FINAL_TYPE (SpotifyGtkSettings, spotifygtk_settings,
                      SPOTIFYGTK, SETTINGS, GObject)

/* Shared instance; loads from disk on first use. */
SpotifyGtkSettings *spotifygtk_settings_get_default (void);

/* Borrowed, immutable-until-the-next-setting-change directory list. Callers
 * needing it across an async task must copy each path before dispatch. */
const GPtrArray *spotifygtk_settings_get_local_directories (SpotifyGtkSettings *self);
gboolean spotifygtk_settings_add_local_directory (SpotifyGtkSettings *self,
                                                   const gchar *path);
gboolean spotifygtk_settings_remove_local_directory (SpotifyGtkSettings *self,
                                                      const gchar *path);
gboolean spotifygtk_settings_get_local_files_enabled (SpotifyGtkSettings *self);
void spotifygtk_settings_set_local_files_enabled (SpotifyGtkSettings *self,
                                                  gboolean enabled);

SpotifyGtkMediaMode spotifygtk_settings_get_media_mode (SpotifyGtkSettings *self);
void                spotifygtk_settings_set_media_mode (SpotifyGtkSettings *self,
                                                        SpotifyGtkMediaMode mode);

SpotifyGtkAccent spotifygtk_settings_get_accent (SpotifyGtkSettings *self);
void spotifygtk_settings_set_accent (SpotifyGtkSettings *self, SpotifyGtkAccent value);
SpotifyGtkTheme spotifygtk_settings_get_theme (SpotifyGtkSettings *self);
void            spotifygtk_settings_set_theme (SpotifyGtkSettings *self,
                                               SpotifyGtkTheme theme);

SpotifyGtkSampleRate spotifygtk_settings_get_sample_rate (SpotifyGtkSettings *self);
void                 spotifygtk_settings_set_sample_rate (SpotifyGtkSettings *self,
                                                          SpotifyGtkSampleRate rate);
SpotifyGtkSampleFormat spotifygtk_settings_get_sample_format (SpotifyGtkSettings *self);
void spotifygtk_settings_set_sample_format (SpotifyGtkSettings *self,
                                            SpotifyGtkSampleFormat format);
SpotifyGtkResamplerMode spotifygtk_settings_get_resampler_mode (SpotifyGtkSettings *self);
void spotifygtk_settings_set_resampler_mode (SpotifyGtkSettings *self,
                                             SpotifyGtkResamplerMode mode);

SpotifyGtkRenderer spotifygtk_settings_get_renderer (SpotifyGtkSettings *self);
void               spotifygtk_settings_set_renderer (SpotifyGtkSettings *self,
                                                      SpotifyGtkRenderer renderer);

/* Optional enhanced GDK frame-clock ceiling. Stock GTK retains native pacing
 * regardless of this saved value; zero means Default. */
guint spotifygtk_settings_get_frame_rate (SpotifyGtkSettings *self);
void  spotifygtk_settings_set_frame_rate (SpotifyGtkSettings *self, guint fps);
/* Default-off experimental Wayland/Vulkan throughput mode. */
gboolean spotifygtk_settings_get_unsynchronized_rendering (SpotifyGtkSettings *self);
void spotifygtk_settings_set_unsynchronized_rendering (SpotifyGtkSettings *self, gboolean enabled);
guint spotifygtk_settings_get_ui_scale (SpotifyGtkSettings *self);
gboolean spotifygtk_settings_get_ui_scale_custom (SpotifyGtkSettings *self);
/* Percent relative to the desktop scale, 25..300, or 0 for Default.
 * Custom is persisted separately so Custom 100% stays Custom after restart. */
void spotifygtk_settings_set_ui_scale (SpotifyGtkSettings *self,
                                       guint percent, gboolean custom);

typedef enum {
  SPOTIFYGTK_SHORTCUT_SCALE_UP,
  SPOTIFYGTK_SHORTCUT_SCALE_DOWN,
  SPOTIFYGTK_SHORTCUT_PLAY_PAUSE,
  SPOTIFYGTK_SHORTCUT_NEXT,
  SPOTIFYGTK_SHORTCUT_PREVIOUS,
  SPOTIFYGTK_SHORTCUT_SEEK_FORWARD,
  SPOTIFYGTK_SHORTCUT_SEEK_BACKWARD,
  SPOTIFYGTK_SHORTCUT_VOLUME_UP,
  SPOTIFYGTK_SHORTCUT_VOLUME_DOWN,
  SPOTIFYGTK_SHORTCUT_MUTE,
  SPOTIFYGTK_SHORTCUT_LIKE,
  SPOTIFYGTK_SHORTCUT_HOME,
  SPOTIFYGTK_SHORTCUT_SEARCH,
  SPOTIFYGTK_SHORTCUT_LIKED,
  SPOTIFYGTK_SHORTCUT_LIBRARY,
  SPOTIFYGTK_SHORTCUT_SETTINGS,
  SPOTIFYGTK_SHORTCUT_BACK,
  SPOTIFYGTK_SHORTCUT_FORWARD,
  SPOTIFYGTK_SHORTCUT_FOCUS_SEARCH,
  SPOTIFYGTK_SHORTCUT_QUEUE,
  SPOTIFYGTK_SHORTCUT_LYRICS,
  SPOTIFYGTK_SHORTCUT_DEVICES,
  SPOTIFYGTK_SHORTCUT_CREATE_PLAYLIST,
  SPOTIFYGTK_SHORTCUT_COUNT
} SpotifyGtkShortcut;
typedef enum {
  SPOTIFYGTK_SHORTCUT_GROUP_PLAYBACK,
  SPOTIFYGTK_SHORTCUT_GROUP_NAVIGATION,
  SPOTIFYGTK_SHORTCUT_GROUP_PANELS,
  SPOTIFYGTK_SHORTCUT_GROUP_INTERFACE,
  SPOTIFYGTK_SHORTCUT_GROUP_COUNT
} SpotifyGtkShortcutGroup;
typedef struct {
  const gchar *key; /* Stable INI key, including for the original three actions. */
  const gchar *accelerator;
  const gchar *label;
  const gchar *description;
  SpotifyGtkShortcutGroup group;
  gboolean allow_typing;
} SpotifyGtkShortcutInfo;
const SpotifyGtkShortcutInfo *spotifygtk_shortcut_info (SpotifyGtkShortcut action);
const gchar *spotifygtk_settings_get_shortcut (SpotifyGtkSettings *self, SpotifyGtkShortcut action);
/* NULL restores the action's default. Callers validate GTK accelerators. */
void spotifygtk_settings_set_shortcut (SpotifyGtkSettings *self, SpotifyGtkShortcut action,
                                      const gchar *accelerator);
guint spotifygtk_settings_get_volume (SpotifyGtkSettings *self);
void spotifygtk_settings_set_volume (SpotifyGtkSettings *self, guint percent);
void spotifygtk_settings_flush (SpotifyGtkSettings *self);

SpotifyGtkSearchMode
spotifygtk_settings_get_search_mode (SpotifyGtkSettings *self);
void spotifygtk_settings_set_search_mode (SpotifyGtkSettings *self,
                                          SpotifyGtkSearchMode mode);

gboolean spotifygtk_settings_get_aggressive_filtering (SpotifyGtkSettings *self);
void     spotifygtk_settings_set_aggressive_filtering (SpotifyGtkSettings *self,
                                                       gboolean enabled);

/* Compact mode keeps the original detail layouts by default. Turning it off
 * adds large release artwork above album, playlist, and artist track lists. */
gboolean spotifygtk_settings_get_compact_mode (SpotifyGtkSettings *self);
void     spotifygtk_settings_set_compact_mode (SpotifyGtkSettings *self,
                                               gboolean enabled);

gboolean spotifygtk_settings_get_show_playlists_separately (SpotifyGtkSettings *self);
void spotifygtk_settings_set_show_playlists_separately (SpotifyGtkSettings *self,
                                                        gboolean enabled);

/* Animate page navigation; enabled by default. */
gboolean spotifygtk_settings_get_page_crossfade (SpotifyGtkSettings *self);
void     spotifygtk_settings_set_page_crossfade (SpotifyGtkSettings *self,
                                                 gboolean enabled);

gboolean spotifygtk_settings_get_caching_enabled (SpotifyGtkSettings *self);
void     spotifygtk_settings_set_caching_enabled (SpotifyGtkSettings *self,
                                                  gboolean enabled);

/* Third-party LRCLIB lookup. Off by default; local LRC files work regardless. */
gboolean spotifygtk_settings_get_online_lyrics (SpotifyGtkSettings *self);
void     spotifygtk_settings_set_online_lyrics (SpotifyGtkSettings *self,
                                                gboolean enabled);

/* Highlighted lyric size in pixels. The UI offers 19 (current), 20, 22,
 * 24, 26 and 28; invalid persisted values fall back to 19. */
guint spotifygtk_settings_get_lyrics_font_size (SpotifyGtkSettings *self);
void  spotifygtk_settings_set_lyrics_font_size (SpotifyGtkSettings *self,
                                                guint pixels);

/* Mouse-wheel animation character, 0 (short and responsive) through 100
 * (longer, softer glide). Touchpad scrolling remains native. */
guint spotifygtk_settings_get_scroll_smoothness (SpotifyGtkSettings *self);
void  spotifygtk_settings_set_scroll_smoothness (SpotifyGtkSettings *self,
                                                 guint value);

/* Value understood by GSK_RENDERER, or NULL for AUTOMATIC/invalid values. */
const gchar *spotifygtk_renderer_backend (SpotifyGtkRenderer renderer);

#define SPOTIFYGTK_SETTINGS_EQ_BANDS 15

const gdouble *spotifygtk_settings_get_eq_gains   (SpotifyGtkSettings *self);
/* Shuffle, and repeat as SpotifyGtkRepeatMode. Persisted like the rest: the
 * modes are a standing preference, not per-session state. */
gboolean spotifygtk_settings_get_shuffle (SpotifyGtkSettings *self);
void     spotifygtk_settings_set_shuffle (SpotifyGtkSettings *self, gboolean on);
guint    spotifygtk_settings_get_repeat  (SpotifyGtkSettings *self);
void     spotifygtk_settings_set_repeat  (SpotifyGtkSettings *self, guint mode);

gboolean       spotifygtk_settings_get_eq_enabled (SpotifyGtkSettings *self);
void           spotifygtk_settings_set_eq_band    (SpotifyGtkSettings *self,
                                                   guint band, gdouble gain_db);
void           spotifygtk_settings_set_eq_enabled (SpotifyGtkSettings *self,
                                                   gboolean enabled);
void           spotifygtk_settings_reset_eq       (SpotifyGtkSettings *self);

const gchar *spotifygtk_settings_get_output_device (SpotifyGtkSettings *self);
gboolean spotifygtk_settings_get_output_fallback (SpotifyGtkSettings *self);
void spotifygtk_settings_set_output_device (SpotifyGtkSettings *self,
                                            const gchar *id,
                                            gboolean fallback);

const SpotifyAudioOptions *
spotifygtk_settings_get_audio_options (SpotifyGtkSettings *self);
void
spotifygtk_settings_set_audio_options (SpotifyGtkSettings *self,
                                       const SpotifyAudioOptions *options);

/* Signal: changed () — emitted after any setter, once the value is stored. */

/* Hz for a SpotifyGtkSampleRate; 0 for DEFAULT, meaning "follow the stream"
 * (no conversion). */
gint spotifygtk_settings_sample_rate_hz (SpotifyGtkSampleRate rate);

/* ── Pinned albums and playlists ──────────────────────────────────────────
 *
 * A pin is a URI, the name to show, and the type line under it. Stored as
 * three parallel lists rather than one delimited string: a name can contain
 * anything, and inventing a separator that album titles are guaranteed not to
 * use is the kind of assumption that breaks on one record in a thousand.
 *
 * Order is the order they were pinned. Pinning something already pinned is a
 * no-op rather than a duplicate.
 */
typedef struct {
  gchar *uri;
  gchar *name;
  gchar *type;      /* "Album" / "Playlist", for the row's second line */
  gchar *cover_id;  /* may be NULL: pinned before art was known */
} SpotifyGtkPin;

/* The pins, in order. Owned by the settings object; valid until it changes. */
GPtrArray *spotifygtk_settings_get_pins (SpotifyGtkSettings *self);

/* Tracks the server refused to give a file for, learned by trying. The table
 * is owned by the settings object and borrowed by the lists. */
GHashTable *spotifygtk_settings_get_unavailable (SpotifyGtkSettings *self);
void        spotifygtk_settings_mark_unavailable (SpotifyGtkSettings *self,
                                                  const gchar        *uri);

gboolean spotifygtk_settings_is_pinned (SpotifyGtkSettings *self,
                                        const gchar *uri);

/* Both persist immediately and emit "changed". Adding something already
 * pinned, or removing something that is not, does nothing. */
void spotifygtk_settings_add_pin (SpotifyGtkSettings *self, const gchar *uri,
                                  const gchar *name, const gchar *type,
                                  const gchar *cover_id);
void spotifygtk_settings_remove_pin (SpotifyGtkSettings *self, const gchar *uri);

void spotifygtk_settings_update_pin_cover (SpotifyGtkSettings *self, const gchar *uri, const gchar *cover);

G_END_DECLS
