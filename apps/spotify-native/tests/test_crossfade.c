/* The real sink mixer and resampler, with inert output/control adapters.
 * No sound device or network is opened by these tests. */
#include "audio/sink.h"
struct _SpotifyNativeEngineControl
{
  SpotifyAudioOptions options;
  guint64 position;
};
void
spotifygtk_native_engine_control_get_audio_options (
    SpotifyNativeEngineControl *c, SpotifyAudioOptions *out)
{
  *out = c->options;
}
void
spotifygtk_native_engine_control_apply_volume (SpotifyNativeEngineControl *c,
                                               gint16 *s, gsize n, gint ch)
{
}
void
spotifygtk_native_engine_control_apply_eq (SpotifyNativeEngineControl *c,
                                           gint16 *s, gsize n, gint ch,
                                           gint rate)
{
}
void
spotifygtk_native_engine_control_report_position (
    SpotifyNativeEngineControl *c, guint64 frames, gint rate)
{
  c->position = frames;
}
void
pcm_frame_free (PcmFrame *f)
{
  g_free (f->samples);
  g_free (f);
}
#include "../src/audio/sink.c"
static void
overlap (void)
{
  SpotifyNativeEngineControl controls[2] = { 0 };
  controls[0].options.crossfade_seconds = 1;
  SpotifyAudioSink sink = { 0 };
  g_cond_init (&sink.cond);
  sink.tracks = g_queue_new ();
  SinkTrack old = { .control = &controls[0], .ended = TRUE },
            next = { .control = &controls[1] };
  old.frames = g_queue_new ();
  next.frames = g_queue_new ();
  g_queue_push_tail (sink.tracks, &old);
  g_queue_push_tail (sink.tracks, &next);
  PcmFrame *incoming = g_new0 (PcmFrame, 1);
  incoming->channels = 2;
  incoming->sample_rate = 44100;
  incoming->n_frames = 1000;
  incoming->samples = g_new (gint16, 2000);
  for (guint i = 0; i < 2000; i++)
    incoming->samples[i] = -10000;
  g_queue_push_tail (next.frames, incoming);
  next.queued = 1000;
  PcmFrame frame = { .channels = 2, .sample_rate = 44100, .n_frames = 500 };
  gint16 pcm[1000];
  for (guint i = 0; i < 1000; i++)
    pcm[i] = 10000;
  mix_handover (&sink, &old, &frame, pcm, 500, 44100, 0);
  g_assert_cmpint (pcm[0], ==, 10000);
  g_assert_cmpint (pcm[998], <, -9900);
  g_assert_cmpuint (next.written, ==, 500);
  g_assert_cmpuint (next.mix_offset, ==, 500);
  g_assert_cmpuint (next.mix_frames, ==, 1000);
  g_assert_cmpuint (next.queued, ==, 0);
  g_assert_cmpuint (controls[1].position, ==, 500);
  g_assert_true (g_queue_is_empty (next.frames));
  g_free (next.mix_pcm);
  g_queue_free (old.frames);
  g_queue_free (next.frames);
  g_queue_free (sink.tracks);
  g_cond_clear (&sink.cond);
}
static void
disabled (void)
{
  SpotifyNativeEngineControl control = { 0 };
  SpotifyAudioSink sink = { 0 };
  SinkTrack old = { .control = &control };
  gint16 pcm[] = { 123, -456 };
  PcmFrame frame = { .channels = 2, .sample_rate = 44100, .n_frames = 1 };
  mix_handover (&sink, &old, &frame, pcm, 1, 44100, 0);
  g_assert_cmpint (pcm[0], ==, 123);
  g_assert_cmpint (pcm[1], ==, -456);
}
static void
handover_window (void)
{
  SpotifyAudioSink sink = { .tracks = g_queue_new (), .device_rate = 96000 };
  SinkTrack current = { .frames = g_queue_new (), .seq = 71, .started = TRUE, .ended = TRUE };
  SinkTrack next = { .frames = g_queue_new (), .seq = 72, .started = TRUE, .ended = TRUE };
  PcmFrame frame = { .sample_rate = 44100 };
  g_queue_push_tail (sink.tracks, &current);
  g_queue_push_tail (sink.tracks, &next);
  g_queue_push_tail (current.frames, &frame);
  current.queued = 44100 * 9 + 1;
  g_assert_false (spotifygtk_audio_sink_handover_due (&sink, 71, 9));
  current.queued--;
  g_assert_true (spotifygtk_audio_sink_handover_due (&sink, 71, 9));
  /* A crossfaded successor may have started, but it still isn't the head. */
  g_assert_false (spotifygtk_audio_sink_handover_due (&sink, 72, 9));
  current.cancelled = TRUE;
  g_assert_false (spotifygtk_audio_sink_handover_due (&sink, 71, 9));
  g_queue_free (current.frames);
  g_queue_free (next.frames);
  g_queue_free (sink.tracks);
  g_mutex_clear (&sink.lock);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/crossfade/overlap", overlap);
  g_test_add_func ("/crossfade/disabled", disabled);
  g_test_add_func ("/crossfade/handover-window", handover_window);
  return g_test_run ();
}
