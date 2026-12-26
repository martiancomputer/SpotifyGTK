/*
 * settings.c — Persisted user preferences.
 */

#include "settings.h"
#include "presentation_policy.h"

#include <glib/gstdio.h>
#include <string.h>

#define SETTINGS_GROUP "spotify-native"

struct _SpotifyGtkSettings {
  GObject parent_instance;

  SpotifyGtkTheme      theme;
  SpotifyGtkAccent     accent;
  SpotifyGtkMediaMode  media_mode;
  SpotifyGtkSampleRate sample_rate;
  SpotifyGtkSampleFormat sample_format;
  SpotifyGtkResamplerMode resampler_mode;
  SpotifyGtkRenderer   renderer;
  guint frame_rate;
  gboolean unsynchronized_rendering;
  guint ui_scale;
  gboolean ui_scale_custom;
  guint volume;
  guint volume_save_source;
  gchar *shortcuts[SPOTIFYGTK_SHORTCUT_COUNT];

  gboolean eq_enabled;
  SpotifyAudioOptions audio_options;
  gchar *output_device;
  gboolean output_fallback;
  gboolean aggressive_filtering;
  SpotifyGtkSearchMode search_mode;
  gboolean compact_mode;
  gboolean show_playlists_separately;
  gboolean page_crossfade;
  gboolean caching_enabled;
  gboolean online_lyrics;
  gboolean local_files_enabled;
  guint    lyrics_font_size;
  guint    scroll_smoothness;
  gboolean shuffle;
  guint    repeat;
  gdouble  eq_gains[SPOTIFYGTK_SETTINGS_EQ_BANDS];  /* dB per band */

  gchar *path;

  GPtrArray *pins;   /* SpotifyGtkPin* */
  GPtrArray *local_directories; /* absolute UTF-8 paths, gchar* */
  GHashTable *unavailable;   /* track uri -> seen; the server had no file */
};

static void
pin_free (gpointer data)
{
  SpotifyGtkPin *p = data;
  g_free (p->uri);
  g_free (p->name);
  g_free (p->type);
  g_free (p->cover_id);
  g_free (p);
}

G_DEFINE_FINAL_TYPE (SpotifyGtkSettings, spotifygtk_settings, G_TYPE_OBJECT)

enum { CHANGED, LOCAL_FILES_CHANGED, N_SIGNALS };
static guint signals[N_SIGNALS];
static void save (SpotifyGtkSettings *self);

/* One metadata/default registry shared by persistence, the editor and the
 * window dispatcher. Existing INI keys and enum positions stay compatible. */
static const SpotifyGtkShortcutInfo shortcut_registry[SPOTIFYGTK_SHORTCUT_COUNT] = {
  [SPOTIFYGTK_SHORTCUT_SCALE_UP] = { "shortcut-scale-up", "<Control>plus", "Increase scale", "Increase interface scale by one step", SPOTIFYGTK_SHORTCUT_GROUP_INTERFACE, TRUE },
  [SPOTIFYGTK_SHORTCUT_SCALE_DOWN] = { "shortcut-scale-down", "<Control>minus", "Decrease scale", "Decrease interface scale by one step", SPOTIFYGTK_SHORTCUT_GROUP_INTERFACE, TRUE },
  [SPOTIFYGTK_SHORTCUT_PLAY_PAUSE] = { "shortcut-play-pause", "space", "Play / Pause", "Toggle playback on the active output", SPOTIFYGTK_SHORTCUT_GROUP_PLAYBACK },
  [SPOTIFYGTK_SHORTCUT_NEXT] = { "shortcut-next", "<Control>Right", "Next track", "Skip to the next available track", SPOTIFYGTK_SHORTCUT_GROUP_PLAYBACK },
  [SPOTIFYGTK_SHORTCUT_PREVIOUS] = { "shortcut-previous", "<Control>Left", "Previous track", "Return to the previous track", SPOTIFYGTK_SHORTCUT_GROUP_PLAYBACK },
  [SPOTIFYGTK_SHORTCUT_SEEK_FORWARD] = { "shortcut-seek-forward", "<Shift>Right", "Seek forward", "Move forward 10 seconds", SPOTIFYGTK_SHORTCUT_GROUP_PLAYBACK },
  [SPOTIFYGTK_SHORTCUT_SEEK_BACKWARD] = { "shortcut-seek-backward", "<Shift>Left", "Seek backward", "Move backward 10 seconds", SPOTIFYGTK_SHORTCUT_GROUP_PLAYBACK },
  [SPOTIFYGTK_SHORTCUT_VOLUME_UP] = { "shortcut-volume-up", "<Control>Up", "Increase volume", "Raise the active output volume by 5%", SPOTIFYGTK_SHORTCUT_GROUP_PLAYBACK },
  [SPOTIFYGTK_SHORTCUT_VOLUME_DOWN] = { "shortcut-volume-down", "<Control>Down", "Decrease volume", "Lower the active output volume by 5%", SPOTIFYGTK_SHORTCUT_GROUP_PLAYBACK },
  [SPOTIFYGTK_SHORTCUT_MUTE] = { "shortcut-mute", "<Control>m", "Mute / Unmute", "Restore the previous volume when unmuting", SPOTIFYGTK_SHORTCUT_GROUP_PLAYBACK },
  [SPOTIFYGTK_SHORTCUT_LIKE] = { "shortcut-like", "<Control><Shift>s", "Like / Unlike", "Save or unsave the current track", SPOTIFYGTK_SHORTCUT_GROUP_PLAYBACK },
  [SPOTIFYGTK_SHORTCUT_HOME] = { "shortcut-home", "<Control>1", "Home", "Open Home", SPOTIFYGTK_SHORTCUT_GROUP_NAVIGATION, TRUE },
  [SPOTIFYGTK_SHORTCUT_SEARCH] = { "shortcut-search", "<Control>2", "Search", "Open Search and start typing", SPOTIFYGTK_SHORTCUT_GROUP_NAVIGATION, TRUE },
  [SPOTIFYGTK_SHORTCUT_LIKED] = { "shortcut-liked", "<Control>3", "Liked Songs", "Open Liked Songs", SPOTIFYGTK_SHORTCUT_GROUP_NAVIGATION, TRUE },
  [SPOTIFYGTK_SHORTCUT_LIBRARY] = { "shortcut-library", "<Control>4", "Library", "Open Library", SPOTIFYGTK_SHORTCUT_GROUP_NAVIGATION, TRUE },
  [SPOTIFYGTK_SHORTCUT_SETTINGS] = { "shortcut-settings", "<Control>5", "Settings", "Open Settings", SPOTIFYGTK_SHORTCUT_GROUP_NAVIGATION, TRUE },
  [SPOTIFYGTK_SHORTCUT_BACK] = { "shortcut-back", "<Alt>Left", "Back", "Go back in navigation history", SPOTIFYGTK_SHORTCUT_GROUP_NAVIGATION },
  [SPOTIFYGTK_SHORTCUT_FORWARD] = { "shortcut-forward", "<Alt>Right", "Forward", "Go forward in navigation history", SPOTIFYGTK_SHORTCUT_GROUP_NAVIGATION },
  [SPOTIFYGTK_SHORTCUT_FOCUS_SEARCH] = { "shortcut-focus-search", "<Control>f", "Focus search / filter", "Focus this page's filter, or open Search", SPOTIFYGTK_SHORTCUT_GROUP_NAVIGATION, TRUE },
  [SPOTIFYGTK_SHORTCUT_QUEUE] = { "shortcut-queue", "<Control><Shift>q", "Toggle queue", "Show or hide the Queue panel", SPOTIFYGTK_SHORTCUT_GROUP_PANELS },
  [SPOTIFYGTK_SHORTCUT_LYRICS] = { "shortcut-lyrics", "<Control><Shift>l", "Toggle lyrics", "Show or hide Lyrics; load only when requested", SPOTIFYGTK_SHORTCUT_GROUP_PANELS },
  [SPOTIFYGTK_SHORTCUT_DEVICES] = { "shortcut-devices", "<Control><Shift>d", "Spotify Connect devices", "Open the device picker", SPOTIFYGTK_SHORTCUT_GROUP_PANELS },
  [SPOTIFYGTK_SHORTCUT_CREATE_PLAYLIST] = { "shortcut-create-playlist", "<Control>n", "Create playlist", "Open playlist creation", SPOTIFYGTK_SHORTCUT_GROUP_PANELS },
};

const SpotifyGtkShortcutInfo *
spotifygtk_shortcut_info (SpotifyGtkShortcut action)
{
  return (guint) action < SPOTIFYGTK_SHORTCUT_COUNT ? &shortcut_registry[action] : NULL;
}

static void
spotifygtk_settings_finalize (GObject *object)
{
  SpotifyGtkSettings *self = SPOTIFYGTK_SETTINGS (object);
  spotifygtk_settings_flush (self);
  for (guint i = 0; i < SPOTIFYGTK_SHORTCUT_COUNT; i++) g_free (self->shortcuts[i]);
  g_clear_pointer (&self->output_device, g_free);
  g_clear_pointer (&self->path, g_free);
  g_clear_pointer (&self->pins, g_ptr_array_unref);
  g_clear_pointer (&self->local_directories, g_ptr_array_unref);
  g_clear_pointer (&self->unavailable, g_hash_table_unref);
  G_OBJECT_CLASS (spotifygtk_settings_parent_class)->finalize (object);
}

static void
spotifygtk_settings_class_init (SpotifyGtkSettingsClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = spotifygtk_settings_finalize;
  signals[CHANGED] = g_signal_new ("changed",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 0);
  signals[LOCAL_FILES_CHANGED] = g_signal_new ("local-files-changed",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 0);
}

static void
load (SpotifyGtkSettings *self)
{
  g_autoptr(GKeyFile) kf = g_key_file_new ();

  /* Absent file is the normal first-run case, not an error worth reporting;
   * the defaults set in init() stand. */
  if (!g_key_file_load_from_file (kf, self->path, G_KEY_FILE_NONE, NULL))
    return;

  gint accent = g_key_file_get_integer (kf, SETTINGS_GROUP, "accent", NULL);
  self->accent = accent == SPOTIFYGTK_ACCENT_ORANGE ? SPOTIFYGTK_ACCENT_ORANGE : SPOTIFYGTK_ACCENT_BLUE;
  self->theme = (SpotifyGtkTheme)
    g_key_file_get_integer (kf, SETTINGS_GROUP, "theme", NULL);
  self->media_mode = (SpotifyGtkMediaMode)
    g_key_file_get_integer (kf, SETTINGS_GROUP, "media-mode", NULL);
  self->sample_rate = (SpotifyGtkSampleRate)
    g_key_file_get_integer (kf, SETTINGS_GROUP, "sample-rate", NULL);
  self->sample_format = (SpotifyGtkSampleFormat)
    g_key_file_get_integer (kf, SETTINGS_GROUP, "sample-format", NULL);
  self->resampler_mode = (SpotifyGtkResamplerMode)
    g_key_file_get_integer (kf, SETTINGS_GROUP, "resampler-mode", NULL);
  self->renderer = (SpotifyGtkRenderer)
    g_key_file_get_integer (kf, SETTINGS_GROUP, "renderer", NULL);
  gint fps = g_key_file_get_integer (kf, SETTINGS_GROUP, "frame-rate", NULL);
  if (fps >= 0 && spotifygtk_presentation_valid_fps ((guint) fps))
    self->frame_rate = (guint) fps;
  self->unsynchronized_rendering = g_key_file_get_boolean (
    kf, SETTINGS_GROUP, "unsynchronized-rendering", NULL);
  gint scale = g_key_file_get_integer (kf, SETTINGS_GROUP, "ui-scale", NULL);
  gboolean custom = g_key_file_get_boolean (kf, SETTINGS_GROUP, "ui-scale-custom", NULL);
  if (scale >= 0 && spotifygtk_presentation_valid_scale ((guint) scale, custom)) {
    self->ui_scale = (guint) scale;
    self->ui_scale_custom = custom;
  }
  if (g_key_file_has_key (kf, SETTINGS_GROUP, "volume", NULL)) {
    g_autoptr(GError) error = NULL;
    gint volume = g_key_file_get_integer (kf, SETTINGS_GROUP, "volume", &error);
    if (!error && volume >= 0 && volume <= 100) self->volume = (guint) volume;
  }
  for (guint i = 0; i < SPOTIFYGTK_SHORTCUT_COUNT; i++) {
    g_autofree gchar *shortcut = g_key_file_get_string (kf, SETTINGS_GROUP, shortcut_registry[i].key, NULL);
    if (shortcut && *shortcut && strlen (shortcut) < 128 && !strpbrk (shortcut, "\r\n")) {
      g_free (self->shortcuts[i]);
      self->shortcuts[i] = g_steal_pointer (&shortcut);
    }
  }

  if (g_key_file_has_key (kf, SETTINGS_GROUP, "streaming-quality", NULL))
    {
      guint quality = g_key_file_get_integer (kf, SETTINGS_GROUP,
                                              "streaming-quality", NULL);
      if (quality == 96 || quality == 160 || quality == 320)
        self->audio_options.quality = quality;
    }
  self->audio_options.crossfade_seconds = CLAMP (
      g_key_file_get_integer (kf, SETTINGS_GROUP, "crossfade-seconds", NULL),
      0, 12);
  self->audio_options.normalization = CLAMP (
      g_key_file_get_integer (kf, SETTINGS_GROUP, "normalization", NULL), 0,
      2);
  guint buffering
      = g_key_file_get_integer (kf, SETTINGS_GROUP, "buffer-seconds", NULL);
  if (buffering == 5 || buffering == 30 || buffering == 60)
    self->audio_options.buffer_seconds = buffering;
  self->audio_options.preamp_db = CLAMP (
      g_key_file_get_double (kf, SETTINGS_GROUP, "preamp-db", NULL), -24, 6);
  self->audio_options.balance = CLAMP (
      g_key_file_get_double (kf, SETTINGS_GROUP, "channel-balance", NULL), -1,
      1);
  if (!isfinite (self->audio_options.preamp_db))
    self->audio_options.preamp_db = 0;
  if (!isfinite (self->audio_options.balance))
    self->audio_options.balance = 0;
  self->audio_options.mono
      = g_key_file_get_boolean (kf, SETTINGS_GROUP, "mono", NULL);
  self->audio_options.swap
      = g_key_file_get_boolean (kf, SETTINGS_GROUP, "swap-channels", NULL);
  self->audio_options.clipping_protection = g_key_file_get_boolean (
      kf, SETTINGS_GROUP, "clipping-protection", NULL);
  self->audio_options.eq_headroom
      = g_key_file_get_boolean (kf, SETTINGS_GROUP, "eq-headroom", NULL);
  self->output_device
      = g_key_file_get_string (kf, SETTINGS_GROUP, "output-device", NULL);
  if (g_key_file_has_key (kf, SETTINGS_GROUP, "output-fallback", NULL))
    self->output_fallback
        = g_key_file_get_boolean (kf, SETTINGS_GROUP, "output-fallback", NULL);
  self->eq_enabled = g_key_file_get_boolean (kf, SETTINGS_GROUP, "eq-enabled", NULL);
  self->aggressive_filtering =
    g_key_file_get_boolean (kf, SETTINGS_GROUP, "aggressive-filtering", NULL);
  gint search_mode
      = g_key_file_has_key (kf, SETTINGS_GROUP, "search-mode", NULL)
            ? g_key_file_get_integer (kf, SETTINGS_GROUP, "search-mode", NULL)
            : self->aggressive_filtering;
  self->search_mode = CLAMP (search_mode, 0, 2);
  if (g_key_file_has_key (kf, SETTINGS_GROUP, "compact-mode", NULL))
    self->compact_mode =
      g_key_file_get_boolean (kf, SETTINGS_GROUP, "compact-mode", NULL);
  if (g_key_file_has_key (kf, SETTINGS_GROUP, "show-playlists-separately", NULL))
    self->show_playlists_separately = g_key_file_get_boolean (
      kf, SETTINGS_GROUP, "show-playlists-separately", NULL);
  if (g_key_file_has_key (kf, SETTINGS_GROUP, "page-crossfade", NULL))
    self->page_crossfade =
      g_key_file_get_boolean (kf, SETTINGS_GROUP, "page-crossfade", NULL);
  if (g_key_file_has_key (kf, SETTINGS_GROUP, "caching-enabled", NULL))
    self->caching_enabled =
      g_key_file_get_boolean (kf, SETTINGS_GROUP, "caching-enabled", NULL);
  if (g_key_file_has_key (kf, SETTINGS_GROUP, "online-lyrics", NULL))
    self->online_lyrics =
      g_key_file_get_boolean (kf, SETTINGS_GROUP, "online-lyrics", NULL);
  if (g_key_file_has_key (kf, SETTINGS_GROUP, "local-files-enabled", NULL))
    self->local_files_enabled =
      g_key_file_get_boolean (kf, SETTINGS_GROUP, "local-files-enabled", NULL);
  gsize n_local = 0;
  g_auto(GStrv) local_paths = g_key_file_get_string_list (
    kf, SETTINGS_GROUP, "local-directories", &n_local, NULL);
  for (gsize i = 0; local_paths && i < n_local && i < 128; i++) {
    if (!g_path_is_absolute (local_paths[i]) ||
        !g_utf8_validate (local_paths[i], -1, NULL))
      continue;
    g_autofree gchar *canonical = g_canonicalize_filename (local_paths[i], NULL);
    gboolean duplicate = FALSE;
    for (guint j = 0; j < self->local_directories->len; j++)
      duplicate |= g_strcmp0 (canonical,
                              g_ptr_array_index (self->local_directories, j)) == 0;
    if (!duplicate)
      g_ptr_array_add (self->local_directories, g_steal_pointer (&canonical));
  }
  if (g_key_file_has_key (kf, SETTINGS_GROUP, "lyrics-font-size", NULL)) {
    gint size = g_key_file_get_integer (kf, SETTINGS_GROUP,
                                        "lyrics-font-size", NULL);
    if (size == 19 || size == 20 ||
        (size >= 22 && size <= 28 && size % 2 == 0))
      self->lyrics_font_size = (guint) size;
  }
  if (g_key_file_has_key (kf, SETTINGS_GROUP, "scroll-smoothness", NULL))
    self->scroll_smoothness = CLAMP (
      g_key_file_get_integer (kf, SETTINGS_GROUP, "scroll-smoothness", NULL),
      0, 100);
  self->shuffle    = g_key_file_get_boolean (kf, SETTINGS_GROUP, "shuffle", NULL);
  self->repeat     = (guint) g_key_file_get_integer (kf, SETTINGS_GROUP, "repeat", NULL);
  gsize n = 0;
  g_autofree gdouble *g = g_key_file_get_double_list (kf, SETTINGS_GROUP,
                                                      "eq-gains", &n, NULL);
  for (gsize i = 0; g && i < n && i < SPOTIFYGTK_SETTINGS_EQ_BANDS; i++)
    self->eq_gains[i] = isfinite (g[i]) ? CLAMP (g[i], -12.0, 12.0) : 0;

  /* Pins. The three lists are written together, but a hand-edited file may
   * disagree, so this walks the shortest and drops the rest rather than
   * indexing off the end of one of them. */
  gsize nun = 0;
  g_auto(GStrv) unavail = g_key_file_get_string_list (kf, SETTINGS_GROUP,
                                                     "unavailable-uris", &nun, NULL);
  for (gsize i = 0; unavail && i < nun; i++)
    if (unavail[i] && *unavail[i])
      g_hash_table_add (self->unavailable, g_strdup (unavail[i]));

  gsize nu = 0, nn = 0, nt = 0, nc = 0;
  g_auto(GStrv) uris  = g_key_file_get_string_list (kf, SETTINGS_GROUP, "pinned-uris",  &nu, NULL);
  g_auto(GStrv) names = g_key_file_get_string_list (kf, SETTINGS_GROUP, "pinned-names", &nn, NULL);
  g_auto(GStrv) types = g_key_file_get_string_list (kf, SETTINGS_GROUP, "pinned-types", &nt, NULL);
  g_auto(GStrv) covers = g_key_file_get_string_list (kf, SETTINGS_GROUP, "pinned-covers", &nc, NULL);
  for (gsize i = 0; uris && i < nu; i++) {
    if (!uris[i] || !*uris[i])
      continue;
    SpotifyGtkPin *p = g_new0 (SpotifyGtkPin, 1);
    p->uri  = g_strdup (uris[i]);
    p->name = g_strdup ((names && i < nn) ? names[i] : uris[i]);
    p->type = g_strdup ((types && i < nt) ? types[i] : "");
    /* Empty means "pinned before covers were stored"; the row shows its
     * placeholder rather than asking the loader for nothing. */
    if (covers && i < nc && covers[i] && *covers[i])
      p->cover_id = g_strdup (covers[i]);
    g_ptr_array_add (self->pins, p);
  }

  /* A hand-edited or truncated file must not put the UI into a state its
   * own controls cannot represent, so anything out of range falls back. */
  if (self->theme > SPOTIFYGTK_THEME_DARK_PLUS)
    self->theme = SPOTIFYGTK_THEME_DARK;
  if (self->media_mode > SPOTIFYGTK_MEDIA_NONE)
    self->media_mode = SPOTIFYGTK_MEDIA_FULL;
  if (self->sample_rate > SPOTIFYGTK_SAMPLE_RATE_384000)
    self->sample_rate = SPOTIFYGTK_SAMPLE_RATE_DEFAULT;
  if (self->sample_format > SPOTIFYGTK_SAMPLE_FORMAT_32)
    self->sample_format = SPOTIFYGTK_SAMPLE_FORMAT_16;
  if (self->resampler_mode > SPOTIFYGTK_RESAMPLER_LINEAR)
    self->resampler_mode = SPOTIFYGTK_RESAMPLER_POLYPHASE;
  if (self->renderer > SPOTIFYGTK_RENDERER_CAIRO)
    self->renderer = SPOTIFYGTK_RENDERER_AUTOMATIC;
}

static void
save (SpotifyGtkSettings *self)
{
  g_autoptr(GKeyFile) kf = g_key_file_new ();

  g_key_file_set_integer (kf, SETTINGS_GROUP, "theme", self->theme);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "accent", self->accent);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "media-mode", self->media_mode);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "sample-rate", self->sample_rate);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "sample-format", self->sample_format);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "resampler-mode", self->resampler_mode);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "renderer", self->renderer);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "eq-enabled", self->eq_enabled);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "search-mode",
                          self->search_mode);
  g_key_file_set_string (kf, SETTINGS_GROUP, "output-device",
                         self->output_device ?: "");
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "output-fallback",
                          self->output_fallback);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "crossfade-seconds",
                          self->audio_options.crossfade_seconds);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "normalization",
                          self->audio_options.normalization);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "streaming-quality",
                          self->audio_options.quality);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "buffer-seconds",
                          self->audio_options.buffer_seconds);
  g_key_file_set_double (kf, SETTINGS_GROUP, "preamp-db",
                         self->audio_options.preamp_db);
  g_key_file_set_double (kf, SETTINGS_GROUP, "channel-balance",
                         self->audio_options.balance);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "mono",
                          self->audio_options.mono);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "swap-channels",
                          self->audio_options.swap);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "clipping-protection",
                          self->audio_options.clipping_protection);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "eq-headroom",
                          self->audio_options.eq_headroom);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "aggressive-filtering",
                          self->aggressive_filtering);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "compact-mode",
                          self->compact_mode);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "show-playlists-separately",
                          self->show_playlists_separately);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "page-crossfade",
                          self->page_crossfade);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "caching-enabled",
                          self->caching_enabled);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "online-lyrics",
                          self->online_lyrics);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "local-files-enabled",
                          self->local_files_enabled);
  if (self->local_directories->len > 0)
    g_key_file_set_string_list (kf, SETTINGS_GROUP, "local-directories",
      (const gchar *const *) self->local_directories->pdata,
      self->local_directories->len);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "lyrics-font-size",
                          (gint) self->lyrics_font_size);
  /* Drop the retired concurrency workaround when rewriting an older file. */
  g_key_file_remove_key (kf, SETTINGS_GROUP, "aggressive-media", NULL);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "scroll-smoothness",
                          (gint) self->scroll_smoothness);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "frame-rate", (gint) self->frame_rate);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "unsynchronized-rendering", self->unsynchronized_rendering);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "ui-scale", (gint) self->ui_scale);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "ui-scale-custom", self->ui_scale_custom);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "volume", (gint) self->volume);
  for (guint i = 0; i < SPOTIFYGTK_SHORTCUT_COUNT; i++)
    g_key_file_set_string (kf, SETTINGS_GROUP, shortcut_registry[i].key, self->shortcuts[i]);
  g_key_file_set_boolean (kf, SETTINGS_GROUP, "shuffle", self->shuffle);
  g_key_file_set_integer (kf, SETTINGS_GROUP, "repeat", (gint) self->repeat);
  g_key_file_set_double_list (kf, SETTINGS_GROUP, "eq-gains", self->eq_gains,
                              SPOTIFYGTK_SETTINGS_EQ_BANDS);

  if (self->pins && self->pins->len > 0) {
    g_autofree const gchar **uris  = g_new0 (const gchar *, self->pins->len);
    g_autofree const gchar **names = g_new0 (const gchar *, self->pins->len);
    g_autofree const gchar **types = g_new0 (const gchar *, self->pins->len);
    g_autofree const gchar **covers = g_new0 (const gchar *, self->pins->len);
    for (guint i = 0; i < self->pins->len; i++) {
      const SpotifyGtkPin *p = g_ptr_array_index (self->pins, i);
      uris[i]  = p->uri;
      names[i] = p->name ? p->name : "";
      types[i] = p->type ? p->type : "";
      covers[i] = p->cover_id ? p->cover_id : "";
    }
    g_key_file_set_string_list (kf, SETTINGS_GROUP, "pinned-uris",  uris,  self->pins->len);
    g_key_file_set_string_list (kf, SETTINGS_GROUP, "pinned-names", names, self->pins->len);
    g_key_file_set_string_list (kf, SETTINGS_GROUP, "pinned-types", types, self->pins->len);
    g_key_file_set_string_list (kf, SETTINGS_GROUP, "pinned-covers", covers, self->pins->len);
  } else {
    g_key_file_remove_key (kf, SETTINGS_GROUP, "pinned-uris",  NULL);
    g_key_file_remove_key (kf, SETTINGS_GROUP, "pinned-names", NULL);
    g_key_file_remove_key (kf, SETTINGS_GROUP, "pinned-types", NULL);
    g_key_file_remove_key (kf, SETTINGS_GROUP, "pinned-covers", NULL);
  }

  /*
   * Remembered across runs on purpose: the list metadata does not say whether
   * a track has a file -- the batch response omits the field for entities that
   * play perfectly well, measured at 605 of 4800 -- so the only reliable
   * source is having tried. Throwing that away at exit would mean rediscovering
   * each dead track by stalling on it again.
   */
  if (g_hash_table_size (self->unavailable) > 0) {
    guint n = g_hash_table_size (self->unavailable);
    g_autofree const gchar **list = g_new0 (const gchar *, n + 1);
    GHashTableIter it; gpointer k; guint i = 0;
    g_hash_table_iter_init (&it, self->unavailable);
    while (g_hash_table_iter_next (&it, &k, NULL))
      list[i++] = k;
    g_key_file_set_string_list (kf, SETTINGS_GROUP, "unavailable-uris", list, n);
  }

  g_autofree gchar *dir = g_path_get_dirname (self->path);
  g_mkdir_with_parents (dir, 0700);

  g_autoptr(GError) error = NULL;
  if (!g_key_file_save_to_file (kf, self->path, &error))
    g_warning ("settings: could not save %s: %s", self->path, error->message);
}

static void
spotifygtk_settings_init (SpotifyGtkSettings *self)
{
  self->audio_options = (SpotifyAudioOptions)SPOTIFY_AUDIO_OPTIONS_DEFAULT;
  self->output_fallback = TRUE;
  self->theme       = SPOTIFYGTK_THEME_DARK;
  self->media_mode  = SPOTIFYGTK_MEDIA_FULL;
  self->sample_rate = SPOTIFYGTK_SAMPLE_RATE_DEFAULT;
  self->renderer    = SPOTIFYGTK_RENDERER_AUTOMATIC;
  self->caching_enabled = TRUE;
  self->local_files_enabled = TRUE;
  self->compact_mode = TRUE;
  self->show_playlists_separately = TRUE;
  self->page_crossfade = TRUE;
  self->lyrics_font_size = 19;
  self->scroll_smoothness = 50;
  self->volume = 100;
  for (guint i = 0; i < SPOTIFYGTK_SHORTCUT_COUNT; i++)
    self->shortcuts[i] = g_strdup (shortcut_registry[i].accelerator);
  self->pins        = g_ptr_array_new_with_free_func (pin_free);
  self->local_directories = g_ptr_array_new_with_free_func (g_free);
  self->unavailable = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

  self->path = g_build_filename (g_get_user_config_dir (),
                                 "spotify-native", "settings.ini", NULL);
  load (self);
}

SpotifyGtkSettings *
spotifygtk_settings_get_default (void)
{
  static SpotifyGtkSettings *instance = NULL;

  if (!instance)
    instance = g_object_new (SPOTIFYGTK_TYPE_SETTINGS, NULL);

  return instance;
}

const GPtrArray *
spotifygtk_settings_get_local_directories (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), NULL);
  return self->local_directories;
}

gboolean
spotifygtk_settings_get_local_files_enabled (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), FALSE);
  return self->local_files_enabled;
}

void
spotifygtk_settings_set_local_files_enabled (SpotifyGtkSettings *self,
                                             gboolean enabled)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  enabled = !!enabled;
  if (self->local_files_enabled == enabled)
    return;
  self->local_files_enabled = enabled;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
  g_signal_emit (self, signals[LOCAL_FILES_CHANGED], 0);
}

gboolean
spotifygtk_settings_add_local_directory (SpotifyGtkSettings *self,
                                          const gchar *path)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), FALSE);
  if (!path || !g_path_is_absolute (path) ||
      !g_utf8_validate (path, -1, NULL))
    return FALSE;
  g_autofree gchar *canonical = g_canonicalize_filename (path, NULL);
  if (!g_file_test (canonical, G_FILE_TEST_IS_DIR) ||
      self->local_directories->len >= 128)
    return FALSE;
  for (guint i = 0; i < self->local_directories->len; i++)
    if (g_strcmp0 (canonical, g_ptr_array_index (self->local_directories, i)) == 0)
      return FALSE;
  g_ptr_array_add (self->local_directories, g_steal_pointer (&canonical));
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
  g_signal_emit (self, signals[LOCAL_FILES_CHANGED], 0);
  return TRUE;
}

gboolean
spotifygtk_settings_remove_local_directory (SpotifyGtkSettings *self,
                                             const gchar *path)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), FALSE);
  if (!path)
    return FALSE;
  for (guint i = 0; i < self->local_directories->len; i++) {
    if (g_strcmp0 (path, g_ptr_array_index (self->local_directories, i)) != 0)
      continue;
    g_ptr_array_remove_index (self->local_directories, i);
    save (self);
    g_signal_emit (self, signals[CHANGED], 0);
    g_signal_emit (self, signals[LOCAL_FILES_CHANGED], 0);
    return TRUE;
  }
  return FALSE;
}

/* Each setter stores, persists, then announces — in that order, so a handler
 * reading the value back during "changed" sees the new one. */
#define DEFINE_SETTING(name, type, field, max)                                \
  type                                                                        \
  spotifygtk_settings_get_##name (SpotifyGtkSettings *self)                   \
  {                                                                           \
    g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), 0);                  \
    return self->field;                                                       \
  }                                                                           \
                                                                              \
  void                                                                        \
  spotifygtk_settings_set_##name (SpotifyGtkSettings *self, type value)       \
  {                                                                           \
    g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));                         \
    if (value > (max) || self->field == value)                                \
      return;                                                                 \
    self->field = value;                                                      \
    save (self);                                                              \
    g_signal_emit (self, signals[CHANGED], 0);                                \
  }

DEFINE_SETTING (accent, SpotifyGtkAccent, accent, SPOTIFYGTK_ACCENT_ORANGE)
DEFINE_SETTING (theme,       SpotifyGtkTheme,      theme,       SPOTIFYGTK_THEME_DARK_PLUS)
DEFINE_SETTING (media_mode,  SpotifyGtkMediaMode,  media_mode,  SPOTIFYGTK_MEDIA_NONE)
DEFINE_SETTING (sample_rate, SpotifyGtkSampleRate, sample_rate, SPOTIFYGTK_SAMPLE_RATE_384000)
DEFINE_SETTING (sample_format, SpotifyGtkSampleFormat, sample_format, SPOTIFYGTK_SAMPLE_FORMAT_32)
DEFINE_SETTING (resampler_mode, SpotifyGtkResamplerMode, resampler_mode, SPOTIFYGTK_RESAMPLER_LINEAR)
DEFINE_SETTING (renderer,    SpotifyGtkRenderer,   renderer,    SPOTIFYGTK_RENDERER_CAIRO)

gboolean
spotifygtk_settings_get_unsynchronized_rendering (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), FALSE);
  return self->unsynchronized_rendering;
}

void
spotifygtk_settings_set_unsynchronized_rendering (SpotifyGtkSettings *self, gboolean enabled)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  enabled = !!enabled;
  if (self->unsynchronized_rendering == enabled) return;
  self->unsynchronized_rendering = enabled;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

guint
spotifygtk_settings_get_frame_rate (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), 0);
  return self->frame_rate;
}

void
spotifygtk_settings_set_frame_rate (SpotifyGtkSettings *self, guint fps)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  if (!spotifygtk_presentation_valid_fps (fps) || self->frame_rate == fps) return;
  self->frame_rate = fps;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

guint
spotifygtk_settings_get_ui_scale (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), 0);
  return self->ui_scale;
}

gboolean
spotifygtk_settings_get_ui_scale_custom (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), FALSE);
  return self->ui_scale_custom;
}

void
spotifygtk_settings_set_ui_scale (SpotifyGtkSettings *self, guint percent, gboolean custom)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  custom = !!custom;
  if (!spotifygtk_presentation_valid_scale (percent, custom) ||
      (self->ui_scale == percent && self->ui_scale_custom == custom)) return;
  self->ui_scale = percent;
  self->ui_scale_custom = custom;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

static gboolean
save_volume (gpointer data)
{
  SpotifyGtkSettings *self = data;
  self->volume_save_source = 0;
  save (self);
  return G_SOURCE_REMOVE;
}

void
spotifygtk_settings_flush (SpotifyGtkSettings *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  if (!self->volume_save_source) return;
  g_clear_handle_id (&self->volume_save_source, g_source_remove);
  save (self);
}

guint
spotifygtk_settings_get_volume (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), 100);
  return self->volume;
}

void
spotifygtk_settings_set_volume (SpotifyGtkSettings *self, guint percent)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  if (percent > 100 || percent == self->volume) return;
  self->volume = percent;
  /* Do not write the INI or restyle every page on every drag event. */
  g_clear_handle_id (&self->volume_save_source, g_source_remove);
  self->volume_save_source = g_timeout_add (250, save_volume, self);
}

const gchar *
spotifygtk_settings_get_shortcut (SpotifyGtkSettings *self, SpotifyGtkShortcut action)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), NULL);
  return (guint) action < SPOTIFYGTK_SHORTCUT_COUNT ? self->shortcuts[action] : NULL;
}

void
spotifygtk_settings_set_shortcut (SpotifyGtkSettings *self, SpotifyGtkShortcut action,
                                const gchar *accelerator)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  if ((guint) action >= SPOTIFYGTK_SHORTCUT_COUNT) return;
  if (!accelerator) accelerator = shortcut_registry[action].accelerator;
  if (!*accelerator || strlen (accelerator) >= 128 || strpbrk (accelerator, "\r\n") ||
      g_strcmp0 (self->shortcuts[action], accelerator) == 0) return;
  g_free (self->shortcuts[action]);
  self->shortcuts[action] = g_strdup (accelerator);
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

guint
spotifygtk_settings_get_lyrics_font_size (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), 19);
  return self->lyrics_font_size;
}

void
spotifygtk_settings_set_lyrics_font_size (SpotifyGtkSettings *self, guint pixels)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  if (!(pixels == 19 || pixels == 20 ||
        (pixels >= 22 && pixels <= 28 && pixels % 2 == 0)) ||
      self->lyrics_font_size == pixels)
    return;
  self->lyrics_font_size = pixels;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

gboolean
spotifygtk_settings_get_aggressive_filtering (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), FALSE);
  return self->search_mode != SPOTIFYGTK_SEARCH_STANDARD;
}

void
spotifygtk_settings_set_aggressive_filtering (SpotifyGtkSettings *self,
                                               gboolean enabled)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  enabled = !!enabled;
  if (self->aggressive_filtering == enabled)
    return;
  self->aggressive_filtering = enabled;
  self->search_mode
      = enabled ? SPOTIFYGTK_SEARCH_AGGRESSIVE : SPOTIFYGTK_SEARCH_STANDARD;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

gboolean
spotifygtk_settings_get_compact_mode (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), TRUE);
  return self->compact_mode;
}

void
spotifygtk_settings_set_compact_mode (SpotifyGtkSettings *self,
                                      gboolean enabled)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  enabled = !!enabled;
  if (self->compact_mode == enabled)
    return;
  self->compact_mode = enabled;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

gboolean
spotifygtk_settings_get_show_playlists_separately (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), TRUE);
  return self->show_playlists_separately;
}

void
spotifygtk_settings_set_show_playlists_separately (SpotifyGtkSettings *self,
                                                    gboolean enabled)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  enabled = !!enabled;
  if (self->show_playlists_separately == enabled)
    return;
  self->show_playlists_separately = enabled;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

gboolean
spotifygtk_settings_get_page_crossfade (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), TRUE);
  return self->page_crossfade;
}

void
spotifygtk_settings_set_page_crossfade (SpotifyGtkSettings *self,
                                         gboolean enabled)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  enabled = !!enabled;
  if (self->page_crossfade == enabled)
    return;
  self->page_crossfade = enabled;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

gboolean
spotifygtk_settings_get_caching_enabled (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), TRUE);
  return self->caching_enabled;
}

void
spotifygtk_settings_set_caching_enabled (SpotifyGtkSettings *self,
                                         gboolean            enabled)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  enabled = !!enabled;
  if (self->caching_enabled == enabled)
    return;
  self->caching_enabled = enabled;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

gboolean
spotifygtk_settings_get_online_lyrics (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), FALSE);
  return self->online_lyrics;
}

void
spotifygtk_settings_set_online_lyrics (SpotifyGtkSettings *self,
                                       gboolean enabled)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  enabled = !!enabled;
  if (self->online_lyrics == enabled)
    return;
  self->online_lyrics = enabled;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

guint
spotifygtk_settings_get_scroll_smoothness (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), 50);
  return self->scroll_smoothness;
}

void
spotifygtk_settings_set_scroll_smoothness (SpotifyGtkSettings *self,
                                           guint               value)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  value = MIN (value, 100);
  if (self->scroll_smoothness == value)
    return;
  self->scroll_smoothness = value;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

const gchar *
spotifygtk_renderer_backend (SpotifyGtkRenderer renderer)
{
  switch (renderer) {
    case SPOTIFYGTK_RENDERER_VULKAN: return "vulkan";
    case SPOTIFYGTK_RENDERER_OPENGL: return "opengl";
    case SPOTIFYGTK_RENDERER_CAIRO:  return "cairo";
    default:                         return NULL;
  }
}

const gdouble *
spotifygtk_settings_get_eq_gains (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), NULL);
  return self->eq_gains;
}

gboolean
spotifygtk_settings_get_shuffle (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), FALSE);
  return self->shuffle;
}

void
spotifygtk_settings_set_shuffle (SpotifyGtkSettings *self, gboolean on)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  if (self->shuffle == on) return;
  self->shuffle = on;
  save (self);
}

guint
spotifygtk_settings_get_repeat (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), 0);
  return self->repeat;
}

void
spotifygtk_settings_set_repeat (SpotifyGtkSettings *self, guint mode)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  if (self->repeat == mode) return;
  self->repeat = mode;
  save (self);
}

gboolean
spotifygtk_settings_get_eq_enabled (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), FALSE);
  return self->eq_enabled;
}

void
spotifygtk_settings_set_eq_band (SpotifyGtkSettings *self, guint band, gdouble gain_db)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  if (band >= SPOTIFYGTK_SETTINGS_EQ_BANDS)
    return;
  if (!isfinite (gain_db))
    return;
  gdouble v = CLAMP (gain_db, -12.0, 12.0);
  if (self->eq_gains[band] == v)
    return;
  self->eq_gains[band] = v;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

void
spotifygtk_settings_set_eq_enabled (SpotifyGtkSettings *self, gboolean enabled)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  if (self->eq_enabled == enabled)
    return;
  self->eq_enabled = enabled;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

void
spotifygtk_settings_reset_eq (SpotifyGtkSettings *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  memset (self->eq_gains, 0, sizeof self->eq_gains);
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

gint
spotifygtk_settings_sample_rate_hz (SpotifyGtkSampleRate rate)
{
  switch (rate) {
    case SPOTIFYGTK_SAMPLE_RATE_44100: return 44100;
    case SPOTIFYGTK_SAMPLE_RATE_48000: return 48000;
    case SPOTIFYGTK_SAMPLE_RATE_96000: return 96000;
    case SPOTIFYGTK_SAMPLE_RATE_192000: return 192000;
    case SPOTIFYGTK_SAMPLE_RATE_384000: return 384000;
    default:                           return 0;   /* follow the stream */
  }
}

/* ── Unavailable tracks ──────────────────────────────────────────────────
 *
 * Learned by trying to play, because nothing in the list metadata says so
 * reliably. Saved on every addition for the same reason the pins are.
 */
GHashTable *
spotifygtk_settings_get_unavailable (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), NULL);
  return self->unavailable;
}

void
spotifygtk_settings_mark_unavailable (SpotifyGtkSettings *self, const gchar *uri)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  if (!uri || !*uri || g_hash_table_contains (self->unavailable, uri))
    return;
  g_hash_table_add (self->unavailable, g_strdup (uri));
  save (self);
}

/* ── Pins ────────────────────────────────────────────────────────────────
 *
 * Kept in the order they were pinned, which is the order the sidebar shows.
 * Every mutation saves immediately: a pin that survives until the next clean
 * shutdown but not a crash is worse than no pin at all.
 */
GPtrArray *
spotifygtk_settings_get_pins (SpotifyGtkSettings *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), NULL);
  return self->pins;
}

gboolean
spotifygtk_settings_is_pinned (SpotifyGtkSettings *self, const gchar *uri)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_SETTINGS (self), FALSE);
  if (!uri)
    return FALSE;
  for (guint i = 0; i < self->pins->len; i++)
    if (g_strcmp0 (((SpotifyGtkPin *) g_ptr_array_index (self->pins, i))->uri, uri) == 0)
      return TRUE;
  return FALSE;
}

void
spotifygtk_settings_add_pin (SpotifyGtkSettings *self, const gchar *uri,
                             const gchar *name, const gchar *type,
                             const gchar *cover_id)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  if (!uri || !*uri || spotifygtk_settings_is_pinned (self, uri))
    return;

  SpotifyGtkPin *p = g_new0 (SpotifyGtkPin, 1);
  p->uri  = g_strdup (uri);
  p->name = g_strdup (name && *name ? name : uri);
  p->type = g_strdup (type ? type : "");
  p->cover_id = (cover_id && *cover_id) ? g_strdup (cover_id) : NULL;
  g_ptr_array_add (self->pins, p);

  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

void
spotifygtk_settings_update_pin_cover (SpotifyGtkSettings *self, const gchar *uri, const gchar *cover)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  for (guint i = 0; self->pins && i < self->pins->len; i++) {
    SpotifyGtkPin *pin = self->pins->pdata[i];
    if (g_strcmp0 (pin->uri, uri) != 0 || g_strcmp0 (pin->cover_id, cover) == 0) continue;
    g_free (pin->cover_id); pin->cover_id = g_strdup (cover);
    save (self);
    g_signal_emit (self, signals[CHANGED], 0);
    return;
  }
}

void
spotifygtk_settings_remove_pin (SpotifyGtkSettings *self, const gchar *uri)
{
  g_return_if_fail (SPOTIFYGTK_IS_SETTINGS (self));
  if (!uri)
    return;

  for (guint i = 0; i < self->pins->len; i++) {
    if (g_strcmp0 (((SpotifyGtkPin *) g_ptr_array_index (self->pins, i))->uri, uri) == 0) {
      /* remove_index, not remove_index_fast: the order is the order they were
       * pinned in, and that is the order the sidebar shows. */
      g_ptr_array_remove_index (self->pins, i);
      save (self);
      g_signal_emit (self, signals[CHANGED], 0);
      return;
    }
  }
}

SpotifyGtkSearchMode
spotifygtk_settings_get_search_mode (SpotifyGtkSettings *self)
{
  return self->search_mode;
}

void
spotifygtk_settings_set_search_mode (SpotifyGtkSettings *self,
                                     SpotifyGtkSearchMode mode)
{
  if (mode > SPOTIFYGTK_SEARCH_STRICT || self->search_mode == mode)
    return;
  self->search_mode = mode;
  self->aggressive_filtering = mode != SPOTIFYGTK_SEARCH_STANDARD;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

const SpotifyAudioOptions *
spotifygtk_settings_get_audio_options (SpotifyGtkSettings *self)
{
  return &self->audio_options;
}
void
spotifygtk_settings_set_audio_options (SpotifyGtkSettings *self,
                                       const SpotifyAudioOptions *options)
{
  SpotifyAudioOptions next = *options;
  if (next.normalization > 2 || next.crossfade_seconds > 12)
    return;
  if (next.quality != 96 && next.quality != 160 && next.quality != 320)
    return;
  if (next.buffer_seconds != 5 && next.buffer_seconds != 30
      && next.buffer_seconds != 60)
    return;
  if (!isfinite (next.preamp_db) || !isfinite (next.balance))
    return;
  next.preamp_db = CLAMP (next.preamp_db, -24, 6);
  next.balance = CLAMP (next.balance, -1, 1);
  const SpotifyAudioOptions *old = &self->audio_options;
  if (next.quality == old->quality
      && next.buffer_seconds == old->buffer_seconds
      && next.crossfade_seconds == old->crossfade_seconds
      && next.normalization == old->normalization
      && next.preamp_db == old->preamp_db && next.balance == old->balance
      && next.mono == old->mono && next.swap == old->swap
      && next.clipping_protection == old->clipping_protection
      && next.eq_headroom == old->eq_headroom)
    return;
  self->audio_options = next;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}

const gchar *
spotifygtk_settings_get_output_device (SpotifyGtkSettings *self)
{
  return self->output_device;
}
gboolean
spotifygtk_settings_get_output_fallback (SpotifyGtkSettings *self)
{
  return self->output_fallback;
}
void
spotifygtk_settings_set_output_device (SpotifyGtkSettings *self,
                                       const gchar *id, gboolean fallback)
{
  if (id && strlen (id) > 1024)
    return;
  if (g_strcmp0 (id, self->output_device) == 0
      && self->output_fallback == fallback)
    return;
  gchar *copy = g_strdup (id);
  g_free (self->output_device);
  self->output_device = copy;
  self->output_fallback = fallback;
  save (self);
  g_signal_emit (self, signals[CHANGED], 0);
}
