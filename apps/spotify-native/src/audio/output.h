/*
 * output.h — Abstract audio output interface.
 *
 * Every platform/backend (PulseAudio, ALSA, PipeWire, WASAPI) hides
 * behind this one vtable-style interface. The public write entry point accepts
 * the current 16-bit decoder output and widens it to the selected signed PCM
 * container before it reaches a backend; widening does not add resolution.
 * player.c and decoder.c
 * never touch a backend directly — they call these functions, and
 * the backend is selected once at startup via runtime probing
 * (see spotifygtk_output_open()).
 *
 * This is the same "probe at runtime, not compile time" principle
 * used in image_cache.c — the binary works everywhere, it just picks
 * the best available path silently.
 */

#pragma once

#include <gio/gio.h>
#include <glib.h>

G_BEGIN_DECLS

typedef struct _SpotifyAudioOutput SpotifyAudioOutput;

typedef enum {
  AUDIO_BACKEND_PIPEWIRE,
  AUDIO_BACKEND_PULSE,
  AUDIO_BACKEND_ALSA,
  AUDIO_BACKEND_WASAPI,
  AUDIO_BACKEND_NONE,
} AudioBackendKind;

typedef struct {
  gsize    (*write)   (SpotifyAudioOutput *self, const void *samples, gsize n_frames);
  void     (*set_volume) (SpotifyAudioOutput *self, gdouble volume_0_to_1);
  void     (*drain)   (SpotifyAudioOutput *self);
  /* Throw away audio the device still holds. Optional; NULL means the backend
   * cannot, and the caller lives with the tail playing out. */
  void     (*flush)   (SpotifyAudioOutput *self);
  void     (*close)   (SpotifyAudioOutput *self);
  gint64 (*latency_us) (SpotifyAudioOutput *self);
} AudioBackendVtable;

struct _SpotifyAudioOutput {
  AudioBackendKind          kind;
  const AudioBackendVtable *vtable;
  gpointer                  backend_data;   /* backend-private state */
  gchar *device;
  gint                      channels;
  gint                      format_bits;    /* signed little-endian PCM */
  guint8                   *pack_buffer;    /* reused for 24/32-bit widening */
  gsize                     pack_capacity;
};

/* Probes available backends in priority order and opens the first
 * one that actually works at runtime:
 *   nightly: PipeWire -> PulseAudio -> ALSA
 *   stable:  PulseAudio -> ALSA
 * (Windows build substitutes WASAPI as the sole candidate.)
 */
SpotifyAudioOutput *spotifygtk_output_open (gint sample_rate, gint channels, gint format_bits);

gsize spotifygtk_output_write      (SpotifyAudioOutput *self, const gint16 *samples, gsize n_frames);
void  spotifygtk_output_set_volume (SpotifyAudioOutput *self, gdouble volume_0_to_1);
void  spotifygtk_output_drain      (SpotifyAudioOutput *self);

/*
 * Discard whatever the device has buffered but has not yet sounded.
 *
 * For abandoning a track: the sink dropping its own queue is not enough,
 * because a second or so has already been handed to the device and will play
 * regardless -- heard as a fragment of the old track between it and the next.
 */
void  spotifygtk_output_flush      (SpotifyAudioOutput *self);
void  spotifygtk_output_close      (SpotifyAudioOutput *self);

const gchar *spotifygtk_output_backend_name (AudioBackendKind kind);

/* Backend constructors — only called internally by output.c's probe
 * logic, declared here so each backend file stays self-contained. */
gboolean output_pipewire_try_open (SpotifyAudioOutput *self, gint rate, gint channels);
gboolean output_pulse_try_open    (SpotifyAudioOutput *self, gint rate, gint channels);
gboolean output_alsa_try_open     (SpotifyAudioOutput *self, gint rate, gint channels);
gboolean output_wasapi_try_open   (SpotifyAudioOutput *self, gint rate, gint channels);

typedef struct
{
  gchar *id;
  gchar *name;
} SpotifyAudioDevice;
void spotifygtk_audio_device_free (gpointer device);
void spotifygtk_output_list_devices_async (GCancellable *cancel,
                                           GAsyncReadyCallback callback,
                                           gpointer data);
GPtrArray *spotifygtk_output_list_devices_finish (GAsyncResult *result,
                                                  GError **error);
void spotifygtk_output_set_device (const gchar *id, gboolean fallback);
guint spotifygtk_output_device_generation (void);

G_END_DECLS
