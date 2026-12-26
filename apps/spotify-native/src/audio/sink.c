/*
 * sink.c — see sink.h.
 */

#include "sink.h"
#include <math.h>

#include "output.h"
#include "resampler.h"

/*
 * Per-track buffering ceiling.
 *
 * Per track rather than overall, because the whole point is to let the next
 * track buffer while the current one plays -- a single shared limit would let
 * a prefetching decoder starve the track actually being heard.
 *
 * Roughly ten seconds at 44.1kHz. Enough to ride out a slow CDN range, short
 * enough that a skip does not have to throw much away.
 */
/*
 * How much decoded audio one track may hold: 30 seconds at 44.1kHz.
 *
 * It was 10s, which is less than the CDN fetch deadline, so a stalled range
 * emptied this long before the fetch was given up on and retried. The buffer
 * has to outlast the deadline for a retry to be invisible rather than audible.
 *
 * 5MB of PCM per queued track, against the ~95MB of card art this process
 * stopped holding when covers moved to load-on-map. Cheap for the thing it
 * buys.
 */
#define SINK_TRACK_MAX_FRAMES 1323000u

/* One track's worth of audio, waiting its turn. */
typedef struct {
  guint64      seq;
  GQueue      *frames;         /* PcmFrame*, in decode order */
  guint64      queued;         /* frames still to be written */
  gboolean     ended;          /* producer has pushed its last frame */
  gboolean     started;        /* at least one frame has reached the device */
  gboolean     cancelled;      /* flushed away or abandoned */
  guint        generation;     /* incremented when a seek invalidates queued PCM */

  SpotifyNativeEngineControl *control;   /* referenced */
  GCancellable *cancellable;             /* referenced, may be NULL */

  guint64      written;        /* device frames written for this track */
  guint64      position_frames; /* seek origin, in position_rate frames */
  gint         position_rate;
  gint         stream_rate;    /* rate its PCM decoded to */
  gint         resampler_mode;
  gint stream_channels;
  gint16 *mix_pcm;
  gsize mix_frames, mix_offset;
  guint64 fade_total, fade_done;
  gboolean processed_prefix;
  SpotifyResampler *resampler; /* only when stream_rate != device rate */
} SinkTrack;

struct _SpotifyAudioSink {
  GMutex   lock;
  GCond    cond;               /* frame available, or space freed */

  GQueue  *tracks;             /* SinkTrack*, play order */
  guint64  next_seq;

  GThread *writer;
  gboolean running;
  gboolean failed;
  guint64 underruns;
  gboolean starved;
  gboolean diagnostics_enabled;
  gint64 last_diagnostic_us, latency_us;

  SpotifyAudioOutput *output;
  gint     device_rate;
  gint     device_channels;
  gint     configured_rate; /* 0 means the source rate was selected */
  gint     configured_bits;
  guint device_generation;

  /* An explicit track change or seek has retired PCM already submitted to
   * the backend.  Keep that small backend buffer sounding while replacement
   * audio is prepared, then flush it immediately before the first valid new
   * frame.  This avoids both the disconnected old fragment and a guaranteed
   * hole caused by flushing before replacement PCM exists. */
  gboolean flush_before_next_write;
};

static SpotifyAudioSink *the_sink = NULL;

static void
sink_track_free (SinkTrack *t)
{
  if (!t)
    return;
  if (t->frames) {
    PcmFrame *f;
    while ((f = g_queue_pop_head (t->frames)) != NULL)
      pcm_frame_free (f);
    g_queue_free (t->frames);
  }
  spotifygtk_resampler_free (t->resampler);
  g_clear_object (&t->cancellable);
  /* The reference taken in begin_track; the producer's own is separate. */
  g_free (t->mix_pcm);
  spotifygtk_native_engine_control_free (t->control);
  g_free (t);
}

/* Caller holds the lock. */
static SinkTrack *
find_track (SpotifyAudioSink *self, guint64 seq)
{
  for (GList *l = self->tracks->head; l; l = l->next) {
    SinkTrack *t = l->data;
    if (t->seq == seq)
      return t;
  }
  return NULL;
}

/*
 * The track currently being written: the head of the queue, skipping any that
 * are finished or abandoned. Caller holds the lock.
 */
static SinkTrack *
head_track (SpotifyAudioSink *self)
{
  while (self->tracks->head) {
    SinkTrack *t = self->tracks->head->data;

    /*
     * A cancelled track is abandoned outright, buffered audio included.
     *
     * Cancellation was only checked when pushing, which stopped new frames but
     * left everything already queued to play out -- so choosing another track
     * kept the old one sounding for as long as the buffer lasted. The buffer
     * is the whole point of the handover, so that is up to ten seconds of the
     * wrong song.
     */
    if (!t->cancelled && t->cancellable && g_cancellable_is_cancelled (t->cancellable)) {
      PcmFrame *f;
      while ((f = g_queue_pop_head (t->frames)) != NULL)
        pcm_frame_free (f);
      t->queued = 0;
      g_clear_pointer (&t->mix_pcm, g_free);
      t->mix_frames = t->mix_offset = 0;
      t->fade_total = t->fade_done = 0;
      t->cancelled = TRUE;

      /*
       * Drop what the device is still holding, too.
       *
       * Emptying this queue is only half of abandoning a track: a second or so
       * has already been handed to the device and plays regardless of anything
       * decided here. Heard, that is the sink going quiet mid-phrase and then
       * a disconnected fragment of the old track arriving before the new one
       * starts -- the buffer being cleared, and then a chop.
       *
       * Only when this track was actually sounding. Cancelling one that never
       * reached the device would flush audio belonging to the track ahead of
       * it, and the writer works strictly in order, so anything in the device
       * now is this track's.
       */
      if (t->started && self->output)
        spotifygtk_output_flush (self->output);

      g_cond_broadcast (&self->cond);
    }

    gboolean spent = t->cancelled
                     || (t->ended && g_queue_is_empty (t->frames)
                         && t->mix_offset == t->mix_frames);
    if (!spent)
      return t;

    g_queue_pop_head (self->tracks);
    if (t->started)
      g_message ("sink: finished track %" G_GUINT64_FORMAT
                 " (%" G_GUINT64_FORMAT " device frames)", t->seq, t->written);
    sink_track_free (t);
  }
  return NULL;
}

/*
 * Open the device from the first frame that reaches it.
 *
 * The rate is then kept across tracks to preserve gapless playback. A changed
 * user format is the one exception: reopen at a track boundary, never in the
 * middle of a sounding track. Caller holds the lock; device operations are
 * done unlocked since they can block.
 */
static void
mark_output_failed (SpotifyAudioSink *self)
{
  self->failed = TRUE;
  for (GList *entry = self->tracks->head; entry; entry = entry->next) {
    SinkTrack *track = entry->data;
    spotifygtk_native_engine_control_discard_buffered (track->control);
  }
}

static gboolean
ensure_output (SpotifyAudioSink *self, const PcmFrame *frame,
               gint requested_rate, gint requested_bits,
               gboolean new_track)
{
  /* A settings change must not tear down a sounding track. Once its last
   * frame has been submitted, drain the old format exactly once and reopen
   * for the next track. Ordinary track changes keep the device open. */
  if (self->output &&
      (self->device_channels != frame->channels ||
       (new_track && (self->configured_rate != requested_rate ||
         self->configured_bits != requested_bits ||
         self->device_generation != spotifygtk_output_device_generation ()))))
    {
      SpotifyAudioOutput *old = self->output;
      self->output = NULL;
      g_mutex_unlock (&self->lock);
      spotifygtk_output_drain (old);
      spotifygtk_output_close (old);
      g_mutex_lock (&self->lock);
    }
  if (!self->running)
    return FALSE;
  if (self->output)
    return TRUE;
  if (self->failed)
    return FALSE;

  gint rate = (requested_rate > 0) ? requested_rate : frame->sample_rate;
  gint channels = frame->channels;
  gint opened_rate = rate;

  g_mutex_unlock (&self->lock);
  SpotifyAudioOutput *out = spotifygtk_output_open (rate, channels, requested_bits);
  if (!out && requested_bits != 16) {
    g_warning ("sink: %d-bit output unavailable; trying 16-bit PCM", requested_bits);
    out = spotifygtk_output_open (rate, channels, 16);
  }
  if (!out && rate != frame->sample_rate) {
    g_warning ("sink: %d Hz output unavailable; trying source rate %d Hz",
               rate, frame->sample_rate);
    opened_rate = frame->sample_rate;
    out = spotifygtk_output_open (opened_rate, channels, 16);
  }
  g_mutex_lock (&self->lock);

  if (!out) {
    g_warning ("sink: no PCM output backend is available");
    mark_output_failed (self);
    g_cond_broadcast (&self->cond);
    return FALSE;
  }

  /* Another thread cannot have opened one -- there is a single writer -- but
   * the unlock above means the sink could have been shut down meanwhile. */
  if (!self->running) {
    spotifygtk_output_close (out);
    return FALSE;
  }

  self->output = out;
  self->device_rate = opened_rate;
  self->device_channels = channels;
  self->configured_rate = requested_rate;
  self->configured_bits = requested_bits;
  self->device_generation = spotifygtk_output_device_generation ();
  g_message ("sink: device open at %d Hz, %d-bit, %d channel(s) on %s; it stays open "
             "across tracks", opened_rate, out->format_bits, channels,
             spotifygtk_output_backend_name (out->kind));
  return TRUE;
}

/* Convert one frame to the device rate if it did not decode to it. Returns the
 * buffer to write and sets *out_frames; *scratch owns any allocation. */
static const gint16 *
to_device_rate (SinkTrack *t, gint device_rate, gint resampler_mode, PcmFrame *frame,
                gsize *out_frames, gint16 **scratch)
{
  *scratch = NULL;

  if (frame->sample_rate == device_rate) {
    *out_frames = frame->n_frames;
    return frame->samples;
  }

  if (!t->resampler || t->stream_rate != frame->sample_rate || t->stream_channels != frame->channels ||
      t->resampler_mode != resampler_mode) {
    spotifygtk_resampler_free (t->resampler);
    t->resampler = spotifygtk_resampler_new (frame->channels);
    spotifygtk_resampler_set_mode (t->resampler,
      resampler_mode == 1 ? SPOTIFY_RESAMPLER_LINEAR : SPOTIFY_RESAMPLER_POLYPHASE);
    spotifygtk_resampler_set_rates (t->resampler, frame->sample_rate, device_rate);
    t->stream_rate = frame->sample_rate;
    t->stream_channels = frame->channels;
    t->resampler_mode = resampler_mode;
    g_message ("sink: track %" G_GUINT64_FORMAT " resampling %d Hz -> %d Hz to "
               "keep the device open", t->seq, frame->sample_rate, device_rate);
  }

  *out_frames = spotifygtk_resampler_process (t->resampler, frame->samples,
                                              frame->n_frames, scratch);
  return *scratch;
}

/* Called by the sole writer after the pause gate. The queue lock protects
 * the prefetched slot while its prefix is consumed exactly once. */
static void
mix_handover (SpotifyAudioSink *self, SinkTrack *current, PcmFrame *frame,
              gint16 *pcm, gsize count, gint device_rate, gint resampler_mode)
{
  SpotifyAudioOptions options;
  spotifygtk_native_engine_control_get_audio_options (current->control,
                                                      &options);
  if (!options.crossfade_seconds || !current->ended || !frame->sample_rate)
    return;
  guint64 remaining
      = (current->queued + frame->n_frames) * device_rate / frame->sample_rate;
  if (!remaining
      || remaining > (guint64)options.crossfade_seconds * device_rate)
    return;
  GList *first = self->tracks->head;
  SinkTrack *next = first && first->next ? first->next->data : NULL;
  if (!next || next->cancelled
      || (next->cancellable && g_cancellable_is_cancelled (next->cancellable)))
    return;
  gsize offset = 0;
  while (offset < count)
    {
      if (next->mix_offset == next->mix_frames)
        {
          g_clear_pointer (&next->mix_pcm, g_free);
          next->mix_frames = next->mix_offset = 0;
          PcmFrame *input = g_queue_peek_head (next->frames);
          if (!input || input->channels != frame->channels)
            break;
          input = g_queue_pop_head (next->frames);
          next->queued -= input->n_frames;
          g_autofree gint16 *converted = NULL;
          gsize frames;
          const gint16 *source = to_device_rate (
              next, device_rate, resampler_mode, input, &frames, &converted);
          if (frames)
            {
              next->mix_pcm = converted
                                  ? g_steal_pointer (&converted)
                                  : g_memdup2 (source, frames * frame->channels
                                                           * sizeof (gint16));
              next->mix_frames = frames;
              spotifygtk_native_engine_control_apply_volume (
                  next->control, next->mix_pcm, frames, frame->channels);
              spotifygtk_native_engine_control_apply_eq (
                  next->control, next->mix_pcm, frames, frame->channels,
                  device_rate);
            }
          pcm_frame_free (input);
          if (!frames)
            continue;
        }
      if (!current->fade_total)
        current->fade_total = remaining;
      gsize use = MIN (count - offset, next->mix_frames - next->mix_offset);
      for (gsize i = 0; i < use; i++)
        {
          gdouble fraction = MIN (1.0, (gdouble)(current->fade_done + i)
                                           / current->fade_total);
          for (gint channel = 0; channel < frame->channels; channel++)
            {
              gsize out = (offset + i) * frame->channels + channel;
              gsize in = (next->mix_offset + i) * frame->channels + channel;
              pcm[out] = CLAMP (lrint (pcm[out] * (1 - fraction)
                                       + next->mix_pcm[in] * fraction),
                                -32768, 32767);
            }
        }
      next->mix_offset += use;
      next->written += use;
      current->fade_done += use;
      next->started = TRUE;
      spotifygtk_native_engine_control_report_position (
          next->control, next->written, device_rate);
      offset += use;
    }
  g_cond_broadcast (&self->cond);
}

static gpointer
sink_writer (gpointer user_data)
{
  SpotifyAudioSink *self = user_data;

  g_mutex_lock (&self->lock);
  while (self->running) {
    SinkTrack *t = head_track (self);

    if (!t || (g_queue_is_empty (t->frames) && t->mix_offset == t->mix_frames))
      {
        /*
         * Nothing to write. Deliberately does NOT drain the device: a drain
         * here would block until the buffer emptied, which is precisely the
         * silence this design removes. The device is left running with
         * whatever it still holds, and the next frame lands behind it.
         */
        if (t && t->started && !t->ended && !self->starved
            && !spotifygtk_native_engine_control_is_paused (t->control))
          {
            self->underruns++;
            self->starved = TRUE;
          }
        g_cond_wait (&self->cond, &self->lock);
        continue;
      }

    self->starved = FALSE;
    if (t->mix_offset < t->mix_frames)
      {
        /* Finish a partially consumed prefetched block before taking another.
         */
        gsize remaining_mix = t->mix_frames - t->mix_offset;
        PcmFrame *prefix = g_new0 (PcmFrame, 1);
        prefix->n_frames = remaining_mix;
        prefix->sample_rate = self->device_rate;
        prefix->channels = self->device_channels;
        prefix->samples
            = g_memdup2 (t->mix_pcm + t->mix_offset * prefix->channels,
                         remaining_mix * prefix->channels * sizeof (gint16));
        t->processed_prefix = TRUE;
        g_queue_push_head (t->frames, prefix);
        t->queued += remaining_mix;
        t->mix_offset = t->mix_frames;
      }
    if (self->failed) {
      PcmFrame *f = g_queue_pop_head (t->frames);
      t->queued -= f->n_frames;
      pcm_frame_free (f);
      g_cond_broadcast (&self->cond);
      continue;
    }

    gint requested = spotifygtk_native_engine_control_get_output_rate (t->control);
    gint bits = 16, resampler_mode = 0;
    spotifygtk_native_engine_control_get_output_format (t->control,
                                                        &bits, &resampler_mode);
    PcmFrame *frame = g_queue_peek_head (t->frames);
    if (!ensure_output (self, frame, requested, bits, !t->started))
      continue;

    /* head_track may have changed while ensure_output had the lock dropped. */
    if (head_track (self) != t)
      continue;

    frame = g_queue_pop_head (t->frames);
    t->queued -= frame->n_frames;
    gboolean processed_prefix = t->processed_prefix;
    t->processed_prefix = FALSE;
    guint frame_generation = t->generation;
    g_cond_broadcast (&self->cond);          /* a producer may be waiting on space */

    /*
     * Borrowed, not referenced. The track holds a reference for as long as it
     * exists, and only this thread ever frees a track, so these cannot go away
     * underneath the unlocked section below. Taking a reference per frame was
     * churn -- and while unref also resumed, it was the reason pause did not
     * hold.
     */
    SpotifyNativeEngineControl *control = t->control;
    GCancellable *cancel = t->cancellable;
    gint device_rate = self->device_rate;
    guint64 seq = t->seq;
    if (t->position_rate > 0) {
      t->written = (t->position_frames * device_rate + t->position_rate - 1) / t->position_rate;
      t->position_rate = 0;
    }

    g_autofree gint16 *scratch = NULL;
    gsize n_frames = 0;
    const gint16 *pcm = to_device_rate (t, device_rate, resampler_mode,
                                      frame, &n_frames, &scratch);

    if (n_frames == 0) {                     /* too short to yield a block yet */
      pcm_frame_free (frame);
      continue;
    }

    gboolean measure_latency
        = self->diagnostics_enabled
          && g_get_monotonic_time () - self->last_diagnostic_us
                 >= G_USEC_PER_SEC;
    g_mutex_unlock (&self->lock);

    /* The pause gate and the device write happen unlocked: both can block for
     * a long time, and holding the lock through them would stop producers from
     * queueing the next track. */
    gboolean go = spotifygtk_native_engine_control_wait (control, cancel);

    /* A seek or explicit replacement can happen while wait() is parked, or
     * while the previous blocking device write is returning.  Revalidate the
     * frame under the queue lock before it can reach the backend. */
    g_mutex_lock (&self->lock);
    gboolean stale = t->cancelled || t->generation != frame_generation;
    gboolean flush_before_write = go && !stale && self->flush_before_next_write;
    if (flush_before_write)
      self->flush_before_next_write = FALSE;
    g_mutex_unlock (&self->lock);

    gsize wrote = 0;
    if (go && !stale) {
        if (!processed_prefix)
          spotifygtk_native_engine_control_apply_volume (
              control, (gint16 *)pcm, n_frames, frame->channels);
        if (!processed_prefix)
          spotifygtk_native_engine_control_apply_eq (
              control, (gint16 *)pcm, n_frames, frame->channels, device_rate);

        g_mutex_lock (&self->lock);
        if (!t->cancelled && t->generation == frame_generation)
          mix_handover (self, t, frame, (gint16 *)pcm, n_frames, device_rate,
                        resampler_mode);
        g_mutex_unlock (&self->lock);

        /* The writer is the sole owner of backend operations. If an older
         * blocking write was in flight when the cutover was requested, it has
         * returned by definition before we reach this point; flushing here
         * cannot race it, and the new PCM follows immediately. */
        if (flush_before_write && self->output)
          {
            g_message ("sink: replacement PCM ready; flushing the retired "
                       "device buffer");
            spotifygtk_output_flush (self->output);
          }
      wrote = spotifygtk_output_write (self->output, pcm, n_frames);
      if (wrote == 0)
        {
          /* Device reconnection belongs to the writer, with no concurrent
           * backend calls. */
          g_mutex_lock (&self->lock);
          SpotifyAudioOutput *retired = self->output;
          self->output = NULL;
          g_mutex_unlock (&self->lock);
          spotifygtk_output_close (retired);
          SpotifyAudioOutput *replacement
              = spotifygtk_output_open (device_rate, frame->channels, bits);
          g_mutex_lock (&self->lock);
          self->output = replacement;
          g_mutex_unlock (&self->lock);
          if (self->output)
            wrote = spotifygtk_output_write (self->output, pcm, n_frames);
        }
    }

    gint64 latency = -1;
    if (measure_latency && self->output && self->output->vtable->latency_us)
      latency = self->output->vtable->latency_us (self->output);
    pcm_frame_free (frame);

    g_mutex_lock (&self->lock);
    if (measure_latency)
      {
        self->latency_us = latency;
        self->last_diagnostic_us = g_get_monotonic_time ();
      }
    gboolean current_after_write = !t->cancelled &&
                                   t->generation == frame_generation;
    if (go && !stale && current_after_write && wrote == n_frames) {
      t->started = TRUE;
      t->written += wrote;
      spotifygtk_native_engine_control_report_position (control, t->written,
                                                        device_rate);
    } else if (go && !stale && current_after_write) {
      g_warning ("sink: device took %" G_GSIZE_FORMAT " of %" G_GSIZE_FORMAT
                 " frames on track %" G_GUINT64_FORMAT, wrote, n_frames, seq);
      mark_output_failed (self);
      g_cond_broadcast (&self->cond);
    }
  }

  /* Shutting down: this is the one place a drain belongs. */
  if (self->output) {
      SpotifyAudioOutput *closing = self->output;
      self->output = NULL;
      g_mutex_unlock (&self->lock);
      spotifygtk_output_drain (closing);
      spotifygtk_output_close (closing);
      g_mutex_lock (&self->lock);
      self->output = NULL;
  }

  SinkTrack *t;
  while ((t = g_queue_pop_head (self->tracks)) != NULL)
    sink_track_free (t);

  g_mutex_unlock (&self->lock);
  return NULL;
}

SpotifyAudioSink *
spotifygtk_audio_sink_get (void)
{
  static gsize once = 0;
  if (g_once_init_enter (&once)) {
    SpotifyAudioSink *self = g_new0 (SpotifyAudioSink, 1);
    g_mutex_init (&self->lock);
    g_cond_init (&self->cond);
    self->tracks  = g_queue_new ();
    self->running = TRUE;
    self->writer  = g_thread_new ("spotify-sink", sink_writer, self);
    the_sink = self;
    g_once_init_leave (&once, 1);
  }
  return the_sink;
}

guint64
spotifygtk_audio_sink_begin_track (SpotifyAudioSink *self,
                                   SpotifyNativeEngineControl *control,
                                   GCancellable *cancellable)
{
  g_return_val_if_fail (self != NULL, 0);

  SinkTrack *t = g_new0 (SinkTrack, 1);
  t->frames      = g_queue_new ();
  t->control     = spotifygtk_native_engine_control_ref (control);
  t->cancellable = cancellable ? g_object_ref (cancellable) : NULL;

  g_mutex_lock (&self->lock);
  if (self->failed)
    {
      self->failed = FALSE;
      self->device_generation = G_MAXUINT;
    }
  t->seq = ++self->next_seq;
  g_queue_push_tail (self->tracks, t);
  guint64 seq = t->seq;
  guint depth = g_queue_get_length (self->tracks);
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);

  g_message ("sink: track %" G_GUINT64_FORMAT " queued (%u in the play order)",
             seq, depth);
  return seq;
}

gboolean
spotifygtk_audio_sink_push (SpotifyAudioSink *self, guint64 seq, PcmFrame *frame)
{
  g_return_val_if_fail (self != NULL, FALSE);
  g_return_val_if_fail (frame != NULL, FALSE);

  g_mutex_lock (&self->lock);

  SinkTrack *t = find_track (self, seq);
  SpotifyAudioOptions options;
  spotifygtk_native_engine_control_get_audio_options (t ? t->control : NULL,
                                                      &options);
  guint64 ceiling = (guint64)frame->sample_rate * options.buffer_seconds;
  while (t && !t->cancelled && !self->failed && t->queued >= ceiling
         && !(t->cancellable && g_cancellable_is_cancelled (t->cancellable)))
    {
      /* Timed, so a producer cannot be left waiting on a broadcast it missed.
       */
      g_cond_wait_until (&self->cond, &self->lock,
                         g_get_monotonic_time ()
                             + 100 * G_TIME_SPAN_MILLISECOND);
      t = find_track (self, seq);
    }

  gboolean rejected = !t || t->cancelled || self->failed ||
                      (t->cancellable && g_cancellable_is_cancelled (t->cancellable));
  gboolean rejected_missing = t == NULL;
  gboolean rejected_cancelled = t && t->cancelled;
  gboolean rejected_sink = self->failed;
  gboolean rejected_token = t && t->cancellable &&
                            g_cancellable_is_cancelled (t->cancellable);
  if (!rejected) {
    g_queue_push_tail (t->frames, frame);
    t->queued += frame->n_frames;
    g_cond_broadcast (&self->cond);
  }
  g_mutex_unlock (&self->lock);

  if (rejected) {
    g_message ("sink: rejected PCM for track %" G_GUINT64_FORMAT
               " (slot=%s cancelled=%s sink-failed=%s cancellable=%s)",
               seq, rejected_missing ? "missing" : "present",
               rejected_cancelled ? "yes" : "no",
               rejected_sink ? "yes" : "no",
               rejected_token ? "cancelled" : "live");
    pcm_frame_free (frame);
    return FALSE;
  }
  return TRUE;
}

void
spotifygtk_audio_sink_abandon_queued (SpotifyAudioSink *self)
{
  g_return_if_fail (self != NULL);

  g_mutex_lock (&self->lock);
  guint abandoned = 0;
  for (GList *l = self->tracks->head; l; l = l->next) {
    SinkTrack *t = l->data;
    if (!t->cancelled) {
      PcmFrame *f;
      while ((f = g_queue_pop_head (t->frames)) != NULL)
        pcm_frame_free (f);
      t->queued = 0;
      g_clear_pointer (&t->mix_pcm, g_free);
      t->mix_frames = t->mix_offset = 0;
      t->fade_total = t->fade_done = 0;
      t->generation++;
      t->cancelled = TRUE;
      abandoned++;
    }
  }
  /* Do not flush yet. The device buffer is a short bridge while the selected
   * track resolves and decodes. The writer consumes this flag just before it
   * submits the first frame that survived this retirement. */
  if (self->output)
    self->flush_before_next_write = TRUE;
  /* The writer owns removal and device flushing, so it cannot race a frame
   * already being written. Marking happens under the queue lock; therefore a
   * replacement slot appended after this function returns cannot accidentally
   * inherit the abandonment. */
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);

  g_message ("sink: atomically abandoned %u queued track(s)", abandoned);
}

void
spotifygtk_audio_sink_end_track (SpotifyAudioSink *self, guint64 seq)
{
  g_return_if_fail (self != NULL);

  g_mutex_lock (&self->lock);
  SinkTrack *t = find_track (self, seq);
  if (t)
    t->ended = TRUE;
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);
}

void
spotifygtk_audio_sink_flush (SpotifyAudioSink *self, guint64 seq)
{
  g_return_if_fail (self != NULL);

  g_mutex_lock (&self->lock);
  SinkTrack *t = find_track (self, seq);
  if (t) {
    PcmFrame *f;
    while ((f = g_queue_pop_head (t->frames)) != NULL)
      pcm_frame_free (f);
    t->queued = 0;
    g_clear_pointer (&t->mix_pcm, g_free);
    t->mix_frames = t->mix_offset = 0;
    t->fade_total = t->fade_done = 0;
    t->generation++;
    if (t->started && self->output)
      self->flush_before_next_write = TRUE;
  }
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);
}

void
spotifygtk_audio_sink_set_position (SpotifyAudioSink *self, guint64 seq,
                                    guint64 frames, gint rate)
{
  g_return_if_fail (self != NULL);

  g_mutex_lock (&self->lock);
  SinkTrack *t = find_track (self, seq);
  if (t) {
    t->position_frames = frames;
    t->position_rate = rate;
  }
  g_mutex_unlock (&self->lock);
}

guint64
spotifygtk_audio_sink_queued_frames (SpotifyAudioSink *self, guint64 seq)
{
  g_return_val_if_fail (self != NULL, 0);

  g_mutex_lock (&self->lock);
  SinkTrack *t = find_track (self, seq);
  guint64 n = t ? t->queued : 0;
  g_mutex_unlock (&self->lock);
  return n;
}

gboolean
spotifygtk_audio_sink_handover_due (SpotifyAudioSink *self, guint64 seq,
                                   guint lead_seconds)
{
  g_mutex_lock (&self->lock);
  SinkTrack *head = g_queue_peek_head (self->tracks);
  gboolean due = FALSE;
  if (head && head->seq == seq && head->started && head->ended && !head->cancelled) {
    /* Queued frames are in source units, even when the device resamples. */
    PcmFrame *frame = g_queue_peek_head (head->frames);
    due = !frame || head->queued <= (guint64) frame->sample_rate * lead_seconds;
  }
  g_mutex_unlock (&self->lock);
  return due;
}

guint64
spotifygtk_audio_sink_current_seq (SpotifyAudioSink *self)
{
  g_return_val_if_fail (self != NULL, 0);

  g_mutex_lock (&self->lock);
  /* The head that has actually been heard. A slot claimed but not yet started
   * is the next track buffering, not the one playing. */
  guint64 seq = 0;
  for (GList *l = self->tracks->head; l; l = l->next) {
    SinkTrack *t = l->data;
    if (t->started && !t->cancelled) { seq = t->seq; break; }
  }
  g_mutex_unlock (&self->lock);
  return seq;
}

gboolean
spotifygtk_audio_sink_track_done (SpotifyAudioSink *self, guint64 seq)
{
  g_return_val_if_fail (self != NULL, TRUE);

  g_mutex_lock (&self->lock);
  gboolean done = (find_track (self, seq) == NULL);
  g_mutex_unlock (&self->lock);
  return done;
}

gboolean
spotifygtk_audio_sink_failed (SpotifyAudioSink *self)
{
  g_return_val_if_fail (self != NULL, TRUE);

  g_mutex_lock (&self->lock);
  gboolean failed = self->failed;
  g_mutex_unlock (&self->lock);
  return failed;
}

gint
spotifygtk_audio_sink_device_rate (SpotifyAudioSink *self)
{
  g_return_val_if_fail (self != NULL, 0);

  g_mutex_lock (&self->lock);
  gint rate = self->device_rate;
  g_mutex_unlock (&self->lock);
  return rate;
}

void
spotifygtk_audio_sink_shutdown (SpotifyAudioSink *self)
{
  if (!self)
    return;

  g_mutex_lock (&self->lock);
  if (!self->running) {
    g_mutex_unlock (&self->lock);
    return;
  }
  self->running = FALSE;
  for (GList *l = self->tracks->head; l; l = l->next) {
    SinkTrack *t = l->data;
    t->cancelled = TRUE;
    /*
     * Unpark the writer if it is sitting on the pause gate.
     *
     * It waits on the control's condition, not the sink's, so broadcasting
     * below does not reach it -- and paused means paused indefinitely. Without
     * this the join never returns when the user quits while paused.
     */
    spotifygtk_native_engine_control_resume (t->control);
  }
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);

  g_thread_join (self->writer);
  self->writer = NULL;
}

void
spotifygtk_audio_sink_diagnostics (SpotifyAudioSink *self,
                                   SpotifyAudioDiagnostics *diagnostics)
{
  memset (diagnostics, 0, sizeof *diagnostics);
  g_mutex_lock (&self->lock);
  diagnostics->latency_us = self->last_diagnostic_us ? self->latency_us : -1;
  diagnostics->underruns = self->underruns;
  diagnostics->running = self->running && !self->failed;
  diagnostics->output_rate = self->device_rate;
  SinkTrack *track = self->tracks->head ? self->tracks->head->data : NULL;
  if (track)
    {
      diagnostics->queued_frames = track->queued;
      diagnostics->resampling = track->resampler != NULL && track->stream_rate != self->device_rate;
      diagnostics->resampler_mode = track->resampler_mode;
      diagnostics->source_rate = track->stream_rate;
      PcmFrame *frame = g_queue_peek_head (track->frames);
      if (frame)
        diagnostics->source_rate = frame->sample_rate;
      diagnostics->decoded_bits = 16;
      spotifygtk_native_engine_control_get_source_info (track->control,
                                                        &diagnostics->source);
      diagnostics->paused
          = spotifygtk_native_engine_control_is_paused (track->control);
      spotifygtk_native_engine_control_get_audio_options (
          track->control, &diagnostics->options);
    }
  if (self->output)
    {
      diagnostics->output_bits = self->output->format_bits;
      g_strlcpy (diagnostics->backend,
                 spotifygtk_output_backend_name (self->output->kind),
                 sizeof diagnostics->backend);
      g_strlcpy (diagnostics->device, self->output->device ?: "System default",
                 sizeof diagnostics->device);
    }
  g_mutex_unlock (&self->lock);
}

void
spotifygtk_audio_sink_enable_diagnostics (SpotifyAudioSink *self,
                                          gboolean enabled)
{
  g_mutex_lock (&self->lock);
  self->diagnostics_enabled = enabled;
  g_mutex_unlock (&self->lock);
}
