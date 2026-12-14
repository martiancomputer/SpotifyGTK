#pragma once
#include <glib.h>

typedef struct
{
  guint crossfade_seconds; /* 0..12, natural handovers only */
  guint normalization;  /* 0 off, 1 track, 2 album; Spotify header gain only */
  guint quality;        /* 96, 160, or 320 kbps */
  guint buffer_seconds; /* 5, 30, or 60 seconds per track */
  gdouble preamp_db;
  gdouble balance; /* -1 left, +1 right */
  gboolean mono, swap, clipping_protection, eq_headroom;
} SpotifyAudioOptions;

#define SPOTIFY_AUDIO_OPTIONS_DEFAULT { .quality = 320, .buffer_seconds = 30 }
