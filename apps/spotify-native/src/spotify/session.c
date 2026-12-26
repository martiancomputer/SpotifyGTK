/*
 * session.c — Long-lived authenticated Spotify session.
 *
 * The sign-in chain here is the one proven by the SPOTIFY_PROBE_CONTEXT
 * probe in main.c: AP connect → login → client-token → login5. The
 * difference is that it stops there and stays open, instead of continuing
 * into a playback pipeline and tearing itself down.
 */

#include "config.h"
#include "session.h"
#include "catalog_cache.h"
#include "catalog_snapshot.h"

#include "ap.h"
#include "clienttoken.h"
#include "connect_options.h"
#include "login5.h"
#include "native_auth.h"
#include "spclient.h"
#include "playlist.h"
#include "track_meta.h"
#include "../log_file.h"
#include "../log_verbose.h"

#include "protobuf_min.h"

#include <libsoup/soup.h>
#include <json-glib/json-glib.h>

#include <string.h>

typedef struct _LoadTracksOp LoadTracksOp;

struct _SpotifyNativeSession {
  GObject parent_instance;

  /* Worker thread + its private context. Created in start(), torn down in
   * dispose(). Everything protocol-related runs here. */
  GThread      *thread;
  GMainContext *context;
  GMainLoop    *loop;

  /* Context the session was created on — where signals are emitted. */
  GMainContext *caller_context;

  GCancellable *cancellable;

  /* Worker-owned protocol objects. */
  SpotifyApSession   *ap;
  SpotifyMercury     *mercury;   /* lazily built on `ap` */
  GPtrArray          *retired_mercury; /* keeps borrowed UI pointers valid */
  SpotifyClientToken *client_token_client;
  SpotifyLogin5      *login5_client;
  SpotifySpclient    *spclient;
  gchar              *device_id;
  gchar              *login_token;
  guint               connect_attempts;

  /* Worker-thread only: the refresh handshake and the requests waiting on it. */
  gboolean  refreshing;
  gboolean  reconnect_pending;
  GList    *pending_ops;
  GList    *pending_home; /* GTask references waiting for login5 refresh */
  GList    *pending_playlist_images;

  /*
   * One shared copy of the collection.
   *
   * Home, Library and Liked Songs all resolve the same collection URI, and all
   * three are handed the session at sign-in -- so the same several-thousand
   * track load ran three times concurrently, each paying its own paging round
   * trips and keeping its own copy. Cached here, on the worker thread that owns
   * every load, so the second and third callers are served from memory.
   *
   * Deliberately not a general cache: only the collection URI is shared between
   * pages, and a search or an album is per-view and short-lived.
   */
  gchar     *collection_cache_uri;    /* which URI the cache holds */
  GPtrArray *collection_cache;        /* SpotifyNativeTrack*, owned */

  /*
   * Requests waiting on a collection load already in flight.
   *
   * A cache alone was not enough: all three pages are handed the session in the
   * same breath at sign-in and ask concurrently, so every one of them missed an
   * empty cache and started its own load. Measured, before this: six paging
   * requests where two would do. Coalescing is what actually removes the
   * duplication; the cache then covers later navigations.
   */
  gchar  *collection_inflight_uri;
  LoadTracksOp *collection_owner;    /* borrowed; only this op may settle waiters */
  GList  *collection_waiters;         /* GTask*, each holding its own ref */

  /* Shared state: written by the worker, read by the main thread. */
  GMutex   lock;
  gboolean auth_failed;
  SpotifyNativeSessionState state;
  gchar   *bearer_token;
  gchar   *client_token;
  gchar   *username;
  GPtrArray *connect_devices;  /* bounded, owned Connect roster; protected by lock */
  SpotifyNativeConnectPlayback *connect_playback;
  gint remote_playback; /* atomic: local reports cannot reclaim a remote output */
  gint volume_percent; /* atomic local gain, independent of remote output gain */
  gint64   bearer_expires_at;   /* monotonic; 0 = unknown */
  gboolean stopping;            /* dispose has begun; worker must not start its loop */
  gint     auth_generation;     /* atomic; invalidates delayed sign-in callbacks */
  gint     signed_out;          /* atomic; set before logout reaches the worker */
};

/* Re-mint this far ahead of expiry, so a request issued just under the wire
 * does not land after it. */
#define BEARER_REFRESH_MARGIN_US (60 * G_USEC_PER_SEC)

G_DEFINE_FINAL_TYPE (SpotifyNativeSession, spotifygtk_native_session, G_TYPE_OBJECT)

enum { STATE_CHANGED, TRANSFER_REQUESTED, REMOTE_COMMAND, CONNECT_DEVICES_CHANGED,
       CONNECT_PLAYBACK_CHANGED,
       N_SIGNALS };
static guint signals[N_SIGNALS];

static void on_mercury_transport_timeout (SpotifyMercury *mercury,
                                          gpointer         user_data);

void
spotifygtk_native_track_free (SpotifyNativeTrack *track)
{
  if (!track)
    return;
  g_free (track->uri);
  g_free (track->name);
  g_free (track->artists);
  g_free (track->album);
  g_free (track->cover_id);
  g_free (track->cover_id_small);
  g_free (track->album_uri);
  g_free (track->artist_uri);
  g_clear_pointer (&track->artist_credits, g_variant_unref);
  g_free (track->section_title);
  g_free (track->section_detail);
  g_free (track);
}

SpotifyNativeTrack *
spotifygtk_native_track_copy (const SpotifyNativeTrack *track)
{
  if (!track)
    return NULL;

  SpotifyNativeTrack *copy = g_new0 (SpotifyNativeTrack, 1);
  copy->uri         = g_strdup (track->uri);
  copy->name        = g_strdup (track->name);
  copy->artists     = g_strdup (track->artists);
  copy->album       = g_strdup (track->album);
  copy->duration_ms = track->duration_ms;
  copy->liked_at    = track->liked_at;
  copy->device_index = track->device_index;
  copy->is_explicit = track->is_explicit;
  copy->cover_id    = g_strdup (track->cover_id);
  copy->cover_id_small = g_strdup (track->cover_id_small);
  copy->release_year = track->release_year;
  copy->album_uri   = g_strdup (track->album_uri);
  copy->artist_uri  = g_strdup (track->artist_uri);
  copy->artist_credits = track->artist_credits ? g_variant_ref (track->artist_credits) : NULL;
  copy->section_title = g_strdup (track->section_title);
  copy->section_detail = g_strdup (track->section_detail);
  return copy;
}

/*
 * A controller's instruction, on its way to the main thread.
 *
 * The dealer socket lives on the worker thread, so everything it decodes
 * arrives there. Emitting straight from that thread ran the window's handlers
 * -- and through them GTK widget code -- concurrently with the frame clock,
 * which is a data race GTK gives no protection against. It surfaced as a SEGV
 * deep inside gtk_widget_measure with no frame of ours on the stack and
 * nothing for ASan to attribute, because nothing had been freed: two threads
 * were simply in the widget tree at once.
 */
typedef struct {
  SpotifyNativeSession *session;
  gchar                *text;      /* track uri, or command endpoint */
  gchar                *context_uri;
  gchar               **track_uris;
  gint64                number;    /* position, or seek target */
  guint                 shuffle_mode;
  gboolean              flag;      /* paused */
  gboolean              is_command;
  gint                  generation;
} RemoteEvent;

static gboolean
dispatch_remote (gpointer user_data)
{
  RemoteEvent *event = user_data;

  if (event->generation != g_atomic_int_get (&event->session->auth_generation) ||
      g_atomic_int_get (&event->session->signed_out)) {
    /* A command queued before logout belongs to the old account. */
  } else if (event->is_command)
    g_signal_emit (event->session, signals[REMOTE_COMMAND], 0,
                   event->text, event->number);
  else
    g_signal_emit (event->session, signals[TRANSFER_REQUESTED], 0,
                   event->text, event->context_uri, event->track_uris,
                   event->number, event->flag, event->shuffle_mode);

  g_object_unref (event->session);
  g_free (event->text);
  g_free (event->context_uri);
  g_strfreev (event->track_uris);
  g_free (event);
  return G_SOURCE_REMOVE;
}

/* Hand a decoded instruction to the thread that owns the widgets. */
static void
emit_remote (SpotifyNativeSession *self, gboolean is_command,
             const gchar *text, gint64 number, gboolean flag)
{
  if (!self || !text)
    return;

  RemoteEvent *event = g_new0 (RemoteEvent, 1);
  event->session    = g_object_ref (self);
  event->generation = g_atomic_int_get (&self->auth_generation);
  event->text       = g_strdup (text);
  event->number     = number;
  event->flag       = flag;
  event->is_command = is_command;
  g_main_context_invoke (self->caller_context, dispatch_remote, event);
}

static void
emit_transfer (SpotifyNativeSession *self, const gchar *track_uri,
               const gchar *context_uri, GPtrArray *track_uris,
               gint64 position_ms, gboolean paused, guint shuffle_mode)
{
  if (!self || !track_uri)
    return;

  RemoteEvent *event = g_new0 (RemoteEvent, 1);
  event->session = g_object_ref (self);
  event->generation = g_atomic_int_get (&self->auth_generation);
  event->text = g_strdup (track_uri);
  event->context_uri = g_strdup (context_uri);
  event->number = position_ms;
  event->flag = paused;
  event->shuffle_mode = shuffle_mode;
  if (track_uris && track_uris->len > 0) {
    event->track_uris = g_new0 (gchar *, track_uris->len + 1);
    for (guint i = 0; i < track_uris->len; i++)
      event->track_uris[i] = g_strdup (g_ptr_array_index (track_uris, i));
  }
  g_main_context_invoke (self->caller_context, dispatch_remote, event);
}

/* ── State reporting ─────────────────────────────────────────────────────── */

typedef struct {
  SpotifyNativeSession     *session;
  SpotifyNativeSessionState state;
  gchar                    *message;
  gint                      auth_generation;
} StateEvent;

static gboolean
dispatch_state (gpointer user_data)
{
  StateEvent *event = user_data;
  if (event->auth_generation ==
      g_atomic_int_get (&event->session->auth_generation))
    g_signal_emit (event->session, signals[STATE_CHANGED], 0,
                   (gint) event->state, event->message);
  g_object_unref (event->session);
  g_free (event->message);
  g_free (event);
  return G_SOURCE_REMOVE;
}

/* Called on the worker thread. Updates shared state under the lock, then
 * marshals the signal to the caller's context. */
static void
set_state (SpotifyNativeSession *self, SpotifyNativeSessionState state,
           const gchar *message)
{
  g_mutex_lock (&self->lock);
  self->state = state;
  if (state != SPOTIFYGTK_SESSION_FAILED) self->auth_failed = FALSE;
  g_mutex_unlock (&self->lock);

  StateEvent *event = g_new0 (StateEvent, 1);
  event->session = g_object_ref (self);
  event->state   = state;
  event->message = g_strdup (message);
  event->auth_generation = g_atomic_int_get (&self->auth_generation);
  g_main_context_invoke (self->caller_context, dispatch_state, event);
}

static void
fail_session (SpotifyNativeSession *self, const gchar *message)
{
  g_warning ("session: %s", message);
  set_state (self, SPOTIFYGTK_SESSION_FAILED, message);
}

static void
fail_auth (SpotifyNativeSession *self, const gchar *message)
{
  g_mutex_lock (&self->lock);
  self->auth_failed = TRUE;
  g_mutex_unlock (&self->lock);
  fail_session (self, message);
}

gboolean
spotifygtk_native_session_auth_failed (SpotifyNativeSession *self)
{
  g_mutex_lock (&self->lock);
  gboolean failed = self->auth_failed;
  g_mutex_unlock (&self->lock);
  return failed;
}

/* ── Sign-in chain (worker thread) ───────────────────────────────────────── */

static gchar *
generate_device_id (void)
{
  /* Connect treats this as the identity of a physical client, so changing it
   * every launch leaves stale devices behind and makes controllers learn a
   * different target each time. A SHA-1 has exactly Spotify's 40-hex shape;
   * hashing the app/user/host tuple is stable without storing raw host details
   * in the protocol or adding another settings-file failure mode. */
  g_autoptr(GChecksum) checksum = g_checksum_new (G_CHECKSUM_SHA1);
  const gchar *parts[] = { APP_ID, g_get_user_name (), g_get_host_name () };
  for (guint i = 0; i < G_N_ELEMENTS (parts); i++) {
    if (parts[i])
      g_checksum_update (checksum, (const guchar *) parts[i], strlen (parts[i]));
    g_checksum_update (checksum, (const guchar *) "\0", 1);
  }
  return g_strdup (g_checksum_get_string (checksum));
}

static void flush_pending_ops (SpotifyNativeSession *self, gboolean refresh_ok);
static gboolean start_home_catalog (gpointer user_data);
static gboolean start_playlist_image (gpointer user_data);
static void on_session_ap_disconnected (SpotifyApSession *ap, GError *error,
                                        gpointer user_data);



/* This device's id, derived once and compared against the cluster's
 * active_device_id to notice a transfer. */
static gchar connect_device_id[41];
static SpotifyNativeSession *dealer_session;
static gchar *dealer_conn_id;

/* ── Connect: registering this client as a device ───────────────────────────
 *
 * Step three of research/connect.md. The connection id from the dealer goes in
 * the X-Spotify-Connection-Id header of an HTTPS PUT to spclient, carrying a
 * PutStateRequest. Mercury is not involved, which is what connect.c had wrong.
 *
 * Every field number below was read out of the descriptors embedded in the
 * shipped client rather than remembered.  The descriptor contains both
 * CONNECT_STATE and CONNECT_STATE_EXTENDED, but current Connect players
 * announce with CONNECT_STATE. DeviceInfo.name is 3 while brand and model are
 * 14 and 15. Guessing any of these gets an opaque HTTP 400 with an empty body,
 * the same failure the Windows client-token block had.
 */
#define CS_DEVINFO_CAN_PLAY        1
#define CS_DEVINFO_VOLUME          2
#define CS_DEVINFO_NAME            3
#define CS_DEVINFO_CAPABILITIES    4
#define CS_DEVINFO_SW_VERSION      6
#define CS_DEVINFO_DEVICE_TYPE     7
#define CS_DEVINFO_SPIRC_VERSION   9
#define CS_DEVINFO_DEVICE_ID      10
#define CS_DEVINFO_CLIENT_ID      13
#define CS_DEVINFO_BRAND          14
#define CS_DEVINFO_MODEL          15
#define CS_DEVINFO_DEDUP_ID       18

#define CS_CAP_CAN_BE_PLAYER      2
#define CS_CAP_GAIA_EQ_CONNECT_ID 5
#define CS_CAP_IS_OBSERVABLE      7
#define CS_CAP_VOLUME_STEPS       8
#define CS_CAP_SUPPORTED_TYPES    9
#define CS_CAP_COMMAND_ACKS      10
#define CS_CAP_PLAYLIST_V2       15
#define CS_CAP_IS_CONTROLLABLE   16
#define CS_CAP_SUPPORTS_TRANSFER 19
#define CS_CAP_SUPPORTS_COMMAND  20
#define CS_CAP_NEEDS_FULL_STATE  22
#define CS_CAP_SET_OPTIONS       25
#define CS_CAP_SMART_SHUFFLE     33

#define CS_DEVICE_DEVICE_INFO     1
#define CS_DEVICE_PLAYER_STATE    2
#define CS_DEVICE_PRIVATE_INFO    3
#define CS_PRIVATE_PLATFORM       1

/* PlayerState, from player.proto's descriptor at 0x87b920. Only the fields an
 * idle device needs: enough to say "here, and playing nothing". */
#define CS_PS_TIMESTAMP           1
#define CS_PS_CONTEXT_URL          3
#define CS_PS_PLAY_ORIGIN          5
#define CS_PO_FEATURE_IDENTIFIER   1
#define CS_PO_FEATURE_VERSION      2
#define CS_PS_PLAYBACK_SPEED      9
#define CS_PS_POSITION            10
#define CS_PS_IS_PLAYING          12
#define CS_PS_IS_PAUSED           13
#define CS_PS_IS_BUFFERING        14
#define CS_PS_IS_SYSTEM_INITIATED 15
#define CS_PS_OPTIONS             16
#define CS_PS_CONTEXT_URI          2
#define CS_PS_TRACK                7   /* ProvidedTrack */
#define CS_PROVIDEDTRACK_URI       1
#define CS_OPTIONS_SHUFFLING       1
#define CS_OPTIONS_MODES           5
#define CS_MODE_KEY                1
#define CS_MODE_VALUE              2

#define CS_PUT_DEVICE             2
#define CS_PUT_MEMBER_TYPE        3
#define CS_PUT_IS_ACTIVE          4
#define CS_PUT_REASON             5
#define CS_PUT_MESSAGE_ID         6
#define CS_PUT_LAST_CMD_DEVICE    7
#define CS_PUT_LAST_CMD_MSG_ID    8
#define CS_PUT_STARTED_PLAYING_AT  9
#define CS_PUT_HAS_BEEN_PLAYING_MS 11
#define CS_PUT_CLIENT_TIMESTAMP  12

#define CS_MEMBER_CONNECT_STATE   2   /* MemberType */
#define CS_REASON_NEW_DEVICE      3   /* PutStateReason */
#define CS_REASON_PLAYER_STATE_CHANGED 4
#define CS_DEVICE_TYPE_COMPUTER   1   /* devices.DeviceType */

/*
 * What this device is actually doing, as last reported by the window.
 *
 * An active device that reports an idle player state is a contradiction, and
 * the server resolves it by dropping the device -- which looks like connecting
 * successfully and then disappearing a few seconds later.
 */
static gchar   *connect_now_uri;
/* The context the controller handed over -- a playlist, album or station. Not
 * the track: a device reporting the track as its context is claiming to play
 * something other than what it was given. */
static gchar   *connect_now_context;
/* Whether the server's last answer named this device as the active one. */
static gint     connect_claim_won;
static gint64   connect_now_position_ms;
static gint64   connect_now_position_observed_at_ms;
static gboolean connect_now_playing;
static guint    connect_now_shuffle_mode;

/* Set while acknowledging a transfer: the command being answered, and the
 * intention to become the active device. Cleared after one put_state. */
static gboolean  connect_claim_active;
/* When this device became the active one, in ms. Zero until it claims. */
static gint64    connect_active_since;
static gchar    *connect_ack_device;
static guint64   connect_ack_msg_id;

/* Apply the cluster's single-owner rule locally as soon as Spotify names a
 * different active device. Waiting for a pause command cannot work: ownership
 * changes are cluster updates, and the newly active device is not required to
 * send the old one a separate transport command. */
static gboolean
connect_observe_active_device (const gchar *active, const gchar *source)
{
  gboolean ours = active && *active && connect_device_id[0] &&
                  g_strcmp0 (active, connect_device_id) == 0;
  g_atomic_int_set (&connect_claim_won, ours);

  if (!ours && active && *active && connect_now_playing) {
    g_message ("[connect] ownership moved to %s (%s); yielding local output",
               active, source ? source : "cluster");
    connect_claim_active = FALSE;
    connect_active_since = 0;
    connect_now_playing = FALSE;
    g_clear_pointer (&connect_ack_device, g_free);
    connect_ack_msg_id = 0;
    emit_remote (dealer_session, TRUE, "connect_ownership_lost", 0, FALSE);
  }

  return ours;
}

static GBytes *
connect_build_put_state (const gchar *device_id, const gchar *device_name,
                         const gchar *client_id)
{
  g_autoptr(GByteArray) caps = g_byte_array_new ();
  pb_write_varint_field (caps, CS_CAP_CAN_BE_PLAYER, 1);
  pb_write_varint_field (caps, CS_CAP_GAIA_EQ_CONNECT_ID, 1);
  pb_write_varint_field (caps, CS_CAP_IS_OBSERVABLE, 1);
  pb_write_varint_field (caps, CS_CAP_VOLUME_STEPS, 64);
  /* What this device will accept being handed. Audio only: no video, no
   * episodes, and nothing claimed that is not implemented. */
  pb_write_bytes_field (caps, CS_CAP_SUPPORTED_TYPES,
                        (const guint8 *) "audio/track", strlen ("audio/track"));
  pb_write_varint_field (caps, CS_CAP_COMMAND_ACKS, 1);
  pb_write_varint_field (caps, CS_CAP_PLAYLIST_V2, 1);
  pb_write_varint_field (caps, CS_CAP_IS_CONTROLLABLE, 1);
  pb_write_varint_field (caps, CS_CAP_SUPPORTS_TRANSFER, 1);
  pb_write_varint_field (caps, CS_CAP_SUPPORTS_COMMAND, 1);
  pb_write_varint_field (caps, CS_CAP_NEEDS_FULL_STATE, 1);
  pb_write_varint_field (caps, CS_CAP_SET_OPTIONS, 1);
  /* Smart Shuffle is server-side context enhancement.  Advertising this is
   * the gate that lets controllers offer the mode for this device; the actual
   * enhanced sequence still comes from Connect state, not a local recommender. */
  pb_write_varint_field (caps, CS_CAP_SMART_SHUFFLE, 1);

  g_autoptr(GByteArray) info = g_byte_array_new ();
  pb_write_varint_field (info, CS_DEVINFO_CAN_PLAY, 1);
  pb_write_varint_field (info, CS_DEVINFO_VOLUME,
    (dealer_session ? g_atomic_int_get (&dealer_session->volume_percent) : 100) * 65535 / 100);
  pb_write_bytes_field (info, CS_DEVINFO_NAME,
                        (const guint8 *) device_name, strlen (device_name));
  pb_write_message_field (info, CS_DEVINFO_CAPABILITIES, caps->data, caps->len);
  pb_write_bytes_field (info, CS_DEVINFO_SW_VERSION,
                        (const guint8 *) "spotifygtk", strlen ("spotifygtk"));
  pb_write_varint_field (info, CS_DEVINFO_DEVICE_TYPE, CS_DEVICE_TYPE_COMPUTER);
  pb_write_bytes_field (info, CS_DEVINFO_SPIRC_VERSION,
                        (const guint8 *) "3.2.6", strlen ("3.2.6"));
  pb_write_bytes_field (info, CS_DEVINFO_DEVICE_ID,
                        (const guint8 *) device_id, strlen (device_id));
  if (client_id && *client_id)
    pb_write_bytes_field (info, CS_DEVINFO_CLIENT_ID,
                          (const guint8 *) client_id, strlen (client_id));
  pb_write_bytes_field (info, CS_DEVINFO_BRAND,
                        (const guint8 *) "SpotifyGTK", strlen ("SpotifyGTK"));
  pb_write_bytes_field (info, CS_DEVINFO_MODEL,
                        (const guint8 *) "SpotifyGTK Native", strlen ("SpotifyGTK Native"));
  pb_write_bytes_field (info, CS_DEVINFO_DEDUP_ID,
                        (const guint8 *) device_id, strlen (device_id));

  /*
   * An idle player state, because a device that has never reported one may
   * simply not be listed -- device_info alone registered without appearing.
   *
   * playback_speed is a double and pb_write_varint_field cannot express it, so
   * it is left out rather than written as an integer: a wrong wire type is the
   * one thing guaranteed to be rejected, and an absent optional field is not.
   */
  g_autoptr(GByteArray) ps = g_byte_array_new ();
  pb_write_varint_field (ps, CS_PS_TIMESTAMP,
                         (guint64) (g_get_real_time () / 1000));

  /* Report the track, not silence. Claiming to be active while saying nothing
   * is playing is what made the device vanish moments after connecting. */
  if (connect_now_uri && *connect_now_uri) {
    /*
     * The context is the playlist, album or station -- not the track.
     *
     * Reporting the track uri here told the controller this device was
     * playing a context it had never handed over, so the handover never
     * completed: the phone kept playing, kept showing "Connecting...", and
     * took the active device back a few seconds later. The real context
     * arrives with the transfer and is remembered when it is decoded.
     */
    const gchar *ctx = (connect_now_context && *connect_now_context)
                         ? connect_now_context : connect_now_uri;
    pb_write_bytes_field (ps, CS_PS_CONTEXT_URI,
                          (const guint8 *) ctx, strlen (ctx));

    /*
     * The two other things the controller states about its own context.
     *
     * Read off a real PlayerState in the cluster the phone publishes, which
     * sets fields 1-7; this device was sending 1, 2 and 7 and nothing else.
     * context_url is the context uri behind a "context://" scheme, and
     * play_origin says which part of the app started playback -- a playlist
     * here, because that is what was handed over.
     */
    g_autofree gchar *ctx_url = g_strdup_printf ("context://%s", ctx);
    pb_write_bytes_field (ps, CS_PS_CONTEXT_URL,
                          (const guint8 *) ctx_url, strlen (ctx_url));

    const gchar *feature = "playlist";
    if (strstr (ctx, ":album:"))        feature = "album";
    else if (strstr (ctx, ":artist:"))  feature = "artist";
    else if (strstr (ctx, ":station:")) feature = "station";
    else if (strstr (ctx, ":track:"))   feature = "track";

    g_autoptr(GByteArray) po = g_byte_array_new ();
    pb_write_bytes_field (po, CS_PO_FEATURE_IDENTIFIER,
                          (const guint8 *) feature, strlen (feature));
    pb_write_bytes_field (po, CS_PO_FEATURE_VERSION,
                          (const guint8 *) "spotifygtk", strlen ("spotifygtk"));
    pb_write_message_field (ps, CS_PS_PLAY_ORIGIN, po->data, po->len);

    g_autoptr(GByteArray) tr = g_byte_array_new ();
    pb_write_bytes_field (tr, CS_PROVIDEDTRACK_URI,
                          (const guint8 *) connect_now_uri,
                          strlen (connect_now_uri));
    pb_write_message_field (ps, CS_PS_TRACK, tr->data, tr->len);
  }

  /* Position reports are event-driven, while this state is also published by
   * a 30-second keepalive. Pairing the last event's position with the
   * keepalive's fresh timestamp reset controllers to 0:00 every 30 seconds.
   * Advance the monotonic anchor whenever playback is running so the position
   * and timestamp continue to describe the same instant. */
  gint64 live_position_ms = spotifygtk_connect_live_position (
    connect_now_position_ms, connect_now_position_observed_at_ms,
    g_get_monotonic_time () / 1000, connect_now_playing);
  pb_write_varint_field (ps, CS_PS_POSITION, (guint64) live_position_ms);
  /* Connect models a loaded-but-paused player as playing+paused+buffering.
   * Reporting playing=false while paused makes desktop/web controllers treat
   * the device as unhealthy and leave it grey in their device picker. */
  gboolean has_track = connect_now_uri && *connect_now_uri;
  pb_write_varint_field (ps, CS_PS_IS_PLAYING, has_track ? 1 : 0);
  pb_write_varint_field (ps, CS_PS_IS_PAUSED,
                         has_track && !connect_now_playing ? 1 : 0);
  pb_write_varint_field (ps, CS_PS_IS_BUFFERING,
                         has_track && !connect_now_playing ? 1 : 0);
  pb_write_varint_field (ps, CS_PS_IS_SYSTEM_INITIATED, 1);

  /* Controllers derive their three-state shuffle button from both values.
   * Smart Shuffle is ordinary context shuffling plus a server enhancement
   * mode; omitting the map makes an active Smart session appear ordinary. */
  g_autoptr(GByteArray) options = g_byte_array_new ();
  pb_write_varint_field (options, CS_OPTIONS_SHUFFLING,
                         connect_now_shuffle_mode == 0 ? 0 : 1);
  g_autoptr(GByteArray) mode = g_byte_array_new ();
  pb_write_bytes_field (mode, CS_MODE_KEY,
                        (const guint8 *) "context_enhancement",
                        strlen ("context_enhancement"));
  const gchar *enhancement = connect_now_shuffle_mode == 2
                               ? "RECOMMENDATION" : "NONE";
  pb_write_bytes_field (mode, CS_MODE_VALUE,
                        (const guint8 *) enhancement, strlen (enhancement));
  pb_write_message_field (options, CS_OPTIONS_MODES, mode->data, mode->len);
  pb_write_message_field (ps, CS_PS_OPTIONS, options->data, options->len);

  g_autoptr(GByteArray) device = g_byte_array_new ();
  pb_write_message_field (device, CS_DEVICE_DEVICE_INFO, info->data, info->len);
  pb_write_message_field (device, CS_DEVICE_PLAYER_STATE, ps->data, ps->len);
  g_autoptr(GByteArray) private_info = g_byte_array_new ();
  pb_write_bytes_field (private_info, CS_PRIVATE_PLATFORM,
                        (const guint8 *) "linux-x86_64",
                        strlen ("linux-x86_64"));
  pb_write_message_field (device, CS_DEVICE_PRIVATE_INFO,
                          private_info->data, private_info->len);

  g_autoptr(GByteArray) put = g_byte_array_new ();
  pb_write_message_field (put, CS_PUT_DEVICE, device->data, device->len);
  pb_write_varint_field (put, CS_PUT_MEMBER_TYPE,
                         CS_MEMBER_CONNECT_STATE);
  /*
   * Announcing existence, or answering a transfer.
   *
   * A first announcement is not active: it says the device exists and can be
   * picked. Answering a transfer has to claim active and name the command it
   * is answering -- last_command_sent_by_device_id and last_command_message_id
   * are how the controller learns its command was taken, and without them the
   * phone sits on "Connecting…" waiting for an acknowledgement that never
   * comes.
   */
  pb_write_varint_field (put, CS_PUT_IS_ACTIVE, connect_claim_active ? 1 : 0);
  pb_write_varint_field (put, CS_PUT_REASON,
                         connect_claim_active ? CS_REASON_PLAYER_STATE_CHANGED
                                              : CS_REASON_NEW_DEVICE);
  /* Increments. A controller and the server both use this to tell a fresh
   * state from one they have already seen; sending 1 every time says nothing
   * has changed since the device appeared. */
  static guint64 message_id;
  pb_write_varint_field (put, CS_PUT_MESSAGE_ID, ++message_id);

  /*
   * When this device took over, and how long it has been at it.
   *
   * Both are real fields of PutStateRequest (9 and 11, read out of the
   * shipped client's descriptors) and both were missing. A device that claims
   * is_active without ever saying when it started is not promoted to
   * active_device_id: the put succeeds, the device is listed, and the
   * controller waits on "Connecting..." for an active device that never
   * arrives.
   */
  if (connect_claim_active) {
    if (connect_active_since == 0)
      connect_active_since = g_get_real_time () / 1000;
    pb_write_varint_field (put, CS_PUT_STARTED_PLAYING_AT,
                           (guint64) connect_active_since);
    pb_write_varint_field (put, CS_PUT_HAS_BEEN_PLAYING_MS,
                           (guint64) ((g_get_real_time () / 1000)
                                      - connect_active_since));
  }

  if (connect_claim_active && connect_ack_device) {
    pb_write_bytes_field (put, CS_PUT_LAST_CMD_DEVICE,
                          (const guint8 *) connect_ack_device,
                          strlen (connect_ack_device));
    pb_write_varint_field (put, CS_PUT_LAST_CMD_MSG_ID, connect_ack_msg_id);
  }
  pb_write_varint_field (put, CS_PUT_CLIENT_TIMESTAMP,
                         (guint64) (g_get_real_time () / 1000));

  return g_bytes_new (put->data, put->len);
}

#define CS_CLUSTERUPDATE_CLUSTER_FWD 1
static gchar *cluster_active_device (const guint8 *cluster, gsize len);
static void dealer_handle_cluster (const guint8 *cluster, gsize len);

/* Portable memmem equivalent for protobuf bodies. The C library shipped by
 * MSYS2 UCRT64 does not provide GNU's memmem(), while string search functions
 * stop at the first embedded NUL. */
static gboolean
bytes_contain (const guint8 *haystack, gsize haystack_len,
               const guint8 *needle, gsize needle_len)
{
  if (!haystack || !needle)
    return FALSE;
  if (needle_len == 0)
    return TRUE;
  if (haystack_len < needle_len)
    return FALSE;

  for (gsize i = 0; i <= haystack_len - needle_len; i++) {
    if (haystack[i] == needle[0] &&
        memcmp (haystack + i, needle, needle_len) == 0)
      return TRUE;
  }

  return FALSE;
}

static void
on_put_state_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr(GError) err = NULL;
  g_autoptr(GBytes) body =
    soup_session_send_and_read_finish (SOUP_SESSION (source), result, &err);
  SoupMessage *msg = user_data;
  /* A late registration response from before logout/reconnect must not
   * overwrite the replacement account's device roster or ownership. */
  if (!dealer_session || g_atomic_int_get (&dealer_session->signed_out) ||
      g_strcmp0 (g_object_get_data (G_OBJECT (msg), "connection-id"), dealer_conn_id) != 0) {
    g_object_unref (msg);
    return;
  }
  guint status = msg ? soup_message_get_status (msg) : 0;
  const gchar *dev_id = msg ? g_object_get_data (G_OBJECT (msg), "device-id") : NULL;

  gsize len = 0;
  const gchar *d = body ? g_bytes_get_data (body, &len) : NULL;

  g_message ("[connect] put_state -> HTTP %u, %" G_GSIZE_FORMAT " byte(s) back%s",
             status, len, err ? " (transport error)" : "");
  if (err) {
    g_warning ("[connect] put_state failed: %s", err->message);
  } else if (status >= 400 && d) {
    g_warning ("[connect] body: %.*s", (int) MIN (len, 300), d);
  } else if (d) {
    /*
     * A 200 only says the request parsed, and being listed only says the
     * device exists. The claim we actually make is is_active, and the only
     * answer to it is who the returned Cluster names as the active device --
     * so say that outright rather than inferring it from presence.
     */
    /* The reply is a bare Cluster; a ClusterUpdate wrapper is accepted too,
     * because which one comes back is not worth being wrong about. */
    const guint8 *cl = NULL; gsize cllen = 0;
    if (!pb_find_bytes_field ((const guint8 *) d, len,
                              CS_CLUSTERUPDATE_CLUSTER_FWD, &cl, &cllen)) {
      cl = (const guint8 *) d;
      cllen = len;
    }
    g_autofree gchar *act = cluster_active_device (cl, cllen);
    if (!act || !*act) {
      g_autofree gchar *bare = cluster_active_device ((const guint8 *) d, len);
      if (bare && *bare) { g_free (act); act = g_steal_pointer (&bare); }
    }
    connect_observe_active_device (act, "put_state response");
    g_message ("[connect] server says active=%s (%s)",
               act && *act ? act : "(none)",
               g_atomic_int_get (&connect_claim_won)
                 ? "US" : "not us");

    /*
     * A 200 only says the request parsed. The answer is a Cluster, so the
     * question worth asking is whether we are in it -- the device name is
     * plain in the protobuf, so a substring search settles it without
     * decoding the whole thing.
     */
    /* The body is protobuf: 35 KB of binary with NUL bytes throughout, and the
     * device entry is near the end of it. A string search cannot see through
     * those NULs, so use the bounded byte search above. */
    gboolean by_name = bytes_contain ((const guint8 *) d, len,
                                      (const guint8 *) "SpotifyGTK",
                                      strlen ("SpotifyGTK"));
    gboolean by_id = dev_id && *dev_id &&
      bytes_contain ((const guint8 *) d, len, (const guint8 *) dev_id,
                     strlen (dev_id));
    g_message ("[connect] our device in the returned cluster: by name %s, by id %s",
               by_name ? "yes" : "no", by_id ? "yes" : "no");

    /* A local option change often comes back only in this PUT response. The
     * dealer is not required to echo our own Cluster back to us, so dropping
     * this body also dropped the Smart Shuffle next_tracks it contained. Feed
     * both paths through the same decoder and queue-adoption logic. */
    dealer_handle_cluster (cl, cllen);

    if (g_getenv ("SPOTIFY_CLUSTER_DUMP"))
      g_file_set_contents (g_getenv ("SPOTIFY_CLUSTER_DUMP"), d, (gssize) len, NULL);

    if (g_getenv ("SPOTIFY_PROBE_CLUSTER")) {
      GString *run = g_string_new (NULL);
      guint shown = 0;
      for (gsize i = 0; i < len && shown < 30; i++) {
        if (g_ascii_isprint (d[i])) {
          g_string_append_c (run, d[i]);
        } else {
          if (run->len >= 6) { g_message ("[cluster] %s", run->str); shown++; }
          g_string_truncate (run, 0);
        }
      }
      g_string_free (run, TRUE);
    }
  }

  g_clear_object (&msg);
}

static void
connect_put_state (const gchar *bearer, const gchar *connection_id)
{
  /* 40 hex characters, which is the shape every real device id has -- the
   * first attempt used a readable string of the right length and the server
   * took the request but did not put the device in the cluster. */
  /*
   * sizeof the array, not the pointer.
   *
   * Hoisting this to file scope turned `static gchar device_id[41]` into a
   * `gchar *`, and `sizeof device_id` quietly became 8 -- so g_strlcpy wrote
   * seven hex characters and a NUL, and the client registered itself as
   * "86dc1e0". The server accepted it and echoed it back, so the check that
   * looks for our id in the returned cluster still said yes.
   */
  gchar *device_id = connect_device_id;
  if (!device_id[0]) {
    g_autoptr(GChecksum) sum = g_checksum_new (G_CHECKSUM_SHA1);
    g_checksum_update (sum, (const guchar *) bearer, 32);
    g_strlcpy (device_id, g_checksum_get_string (sum), sizeof connect_device_id);
  }
  g_autofree gchar *url =
    g_strdup_printf ("https://gae2-spclient.spotify.com/connect-state/v1/devices/%s",
                     device_id);

  /*
   * Spotify's own client id, the one sign-in already uses -- not a
   * developer-portal registration. A portal id is scoped to the Web API, which
   * is a different surface from spclient, so it would likely be refused here;
   * and requiring one would mean everybody registering an app before their
   * speakers showed up, which is not a thing this client should ask for.
   */
  g_autoptr(GBytes) body =
    connect_build_put_state (device_id, "SpotifyGTK", NATIVE_AUTH_CLIENT_ID);

  SoupMessage *msg = soup_message_new (SOUP_METHOD_PUT, url);
  SoupMessageHeaders *h = soup_message_get_request_headers (msg);
  g_autofree gchar *auth = g_strdup_printf ("Bearer %s", bearer);
  soup_message_headers_replace (h, "Authorization", auth);
  soup_message_headers_replace (h, "X-Spotify-Connection-Id", connection_id);
  soup_message_headers_replace (h, "Content-Type", "application/protobuf");
  soup_message_set_request_body_from_bytes (msg, "application/protobuf", body);

  gsize blen = 0;
  g_bytes_get_data (body, &blen);
  g_message ("[connect] PUT %s (%" G_GSIZE_FORMAT " byte PutStateRequest)",
             url, blen);

  SoupSession *s = soup_session_new ();
  spotifygtk_soup_session_configure_tls (s);
  g_object_set_data_full (G_OBJECT (msg), "device-id", g_strdup (device_id), g_free);
  g_object_set_data_full (G_OBJECT (msg), "connection-id", g_strdup (connection_id), g_free);
  soup_session_send_and_read_async (s, msg, G_PRIORITY_DEFAULT, NULL,
                                    on_put_state_done, msg);
  g_object_unref (s);  /* the async operation holds it until completion */
}

/* ── Probe: can a third-party client hold a dealer connection? ──────────────
 *
 * The gate for Spotify Connect. Registration is an HTTPS PUT carrying an
 * X-Spotify-Connection-Id header, and that id only exists if the dealer will
 * talk to us -- so whether any of the rest is worth writing is settled here
 * and nowhere else. See research/connect.md.
 *
 * Read-only: it opens a socket, reads what arrives and says so. Nothing is
 * registered, nothing is written, no device is announced.
 */
static SoupWebsocketConnection *dealer_ws;   /* probe only; see connect.md */
/* The session the dealer speaks for, so an incoming command can be turned
 * into a signal. Weak: it is a borrowed pointer, and a command arriving after
 * the session is gone must find NULL rather than free'd memory. */
static void dealer_connect (const gchar *bearer);
static gchar                   *dealer_redial_bearer;
static guint                    dealer_redial_delay = 1;
static gchar *dealer_bearer;
static guint dealer_ping_id;
static guint dealer_reput_id;
static guint dealer_redial_id;
static gboolean dealer_started;
static gchar *dealer_last_smart_sequence;

/* g_timeout_add*() always targets the global default context.  The dealer and
 * its Soup objects live on the session worker, so attaching explicitly is the
 * difference between a keepalive and another cross-thread socket race. */
static guint
dealer_attach_timeout (guint seconds, GSourceFunc callback)
{
  if (!dealer_session || !dealer_session->context)
    return 0;
  GSource *source = g_timeout_source_new_seconds (seconds);
  g_source_set_callback (source, callback, NULL, NULL);
  guint id = g_source_attach (source, dealer_session->context);
  g_source_unref (source);
  return id;
}

/*
 * The dealer's heartbeat is JSON, {"type":"ping"} and {"type":"pong"}, sitting
 * beside the string "heartbeat" in the shipped client. Nothing ever pinged us
 * across fifty seconds, so the client is the one expected to start it -- and a
 * connection the server treats as dead is a plausible reason for a device to
 * be accepted and then never listed.
 */
static gboolean
dealer_ping (gpointer user_data)
{
  (void) user_data;
  if (!dealer_ws ||
      soup_websocket_connection_get_state (dealer_ws) != SOUP_WEBSOCKET_STATE_OPEN) {
    dealer_ping_id = 0;
    return G_SOURCE_REMOVE;
  }

  soup_websocket_connection_send_text (dealer_ws, "{\"type\":\"ping\"}");
  g_message ("[dealer] ping sent");
  return G_SOURCE_CONTINUE;
}




/* ── TransferState, from transfer_state.proto (0x8a4700) and friends ────────
 *
 *   TransferState  playback=2  current_session=3
 *   Playback       timestamp=1  position_as_of_timestamp=2  is_paused=4
 *                  current_track=5 (ContextTrack)
 *   Session        context=2 (Context)
 *   Context        uri=1
 *   ContextTrack   uri=1
 *
 * Enough to answer the only three questions playback needs: which track, from
 * where, and playing or paused.
 */
#define TS_OPTIONS             1
#define TS_PLAYBACK            2
#define TS_SESSION             3
#define PB_TIMESTAMP           1
#define PB_POSITION            2
#define PB_IS_PAUSED           4
#define PB_CURRENT_TRACK       5
#define SESSION_CONTEXT        2
#define SESSION_OPTIONS        4
#define CTX_URI                1
#define CTX_PAGES              5
#define CTXPAGE_TRACKS         4
#define CTXTRACK_URI           1
#define CTXTRACK_GID           3

static gchar *
transfer_track_uri (const guint8 *data, gsize len)
{
  const guint8 *value = NULL;
  gsize value_len = 0;
  if (pb_find_bytes_field (data, len, CTXTRACK_URI, &value, &value_len) &&
      value_len > 0)
    return g_strndup ((const gchar *) value, value_len);

  if (pb_find_bytes_field (data, len, CTXTRACK_GID, &value, &value_len)) {
    g_autofree gchar *b62 = spotifygtk_gid_to_base62 (value, value_len);
    if (b62)
      return g_strdup_printf ("spotify:track:%s", b62);
  }
  return NULL;
}

static GPtrArray *
transfer_context_tracks (const guint8 *context, gsize len)
{
  GPtrArray *uris = g_ptr_array_new_with_free_func (g_free);
  gsize pos = 0;
  guint32 fn;
  PbWireType wt;
  const guint8 *field;
  gsize field_len;
  guint64 value;

  while (pb_read_field (context, len, &pos, &fn, &wt,
                        &field, &field_len, &value)) {
    if (fn != CTX_PAGES || wt != PB_WIRE_LENGTH_DELIMITED)
      continue;

    gsize page_pos = 0;
    guint32 page_fn;
    PbWireType page_wt;
    const guint8 *page_field;
    gsize page_len;
    guint64 page_value;
    while (pb_read_field (field, field_len, &page_pos, &page_fn, &page_wt,
                          &page_field, &page_len, &page_value)) {
      if (page_fn != CTXPAGE_TRACKS || page_wt != PB_WIRE_LENGTH_DELIMITED)
        continue;
      gchar *uri = transfer_track_uri (page_field, page_len);
      if (uri)
        g_ptr_array_add (uris, uri);
    }
  }
  return uris;
}

static void
dealer_handle_transfer_state (SpotifyNativeSession *self,
                              const guint8 *data, gsize len)
{
  const guint8 *v = NULL; gsize vlen = 0;
  g_autofree gchar *track_uri = NULL;
  g_autofree gchar *context_uri = NULL;
  g_autoptr(GPtrArray) context_tracks = NULL;
  gint64 position_ms = 0;
  gboolean paused = FALSE;
  guint shuffle_mode = 0;

  if (pb_find_bytes_field (data, len, TS_OPTIONS, &v, &vlen))
    shuffle_mode = spotifygtk_connect_player_shuffle_mode (
      v, vlen, shuffle_mode);

  if (pb_find_bytes_field (data, len, TS_PLAYBACK, &v, &vlen)) {
    const guint8 *t = NULL; gsize tlen = 0;
    if (pb_find_bytes_field (v, vlen, PB_CURRENT_TRACK, &t, &tlen)) {
      track_uri = transfer_track_uri (t, tlen);
    }

    gsize pos = 0; guint32 fn; PbWireType wt;
    const guint8 *fd; gsize fl; guint64 fv;
    while (pb_read_field (v, vlen, &pos, &fn, &wt, &fd, &fl, &fv)) {
      if (fn == PB_POSITION && wt == PB_WIRE_VARINT)
        position_ms = (gint64) fv;
      else if (fn == PB_IS_PAUSED && wt == PB_WIRE_VARINT)
        paused = (fv != 0);
    }
  }

  if (pb_find_bytes_field (data, len, TS_SESSION, &v, &vlen)) {
    const guint8 *ctx = NULL; gsize clen = 0;
    if (pb_find_bytes_field (v, vlen, SESSION_CONTEXT, &ctx, &clen)) {
      const guint8 *u = NULL; gsize ulen = 0;
      if (pb_find_bytes_field (ctx, clen, CTX_URI, &u, &ulen))
        context_uri = g_strndup ((const gchar *) u, ulen);
      context_tracks = transfer_context_tracks (ctx, clen);
    }
    if (pb_find_bytes_field (v, vlen, SESSION_OPTIONS, &ctx, &clen))
      shuffle_mode = spotifygtk_connect_player_shuffle_mode (
        ctx, clen, shuffle_mode);
  }

  if (context_uri && *context_uri) {
    g_free (connect_now_context);
    connect_now_context = g_strdup (context_uri);
  }
  connect_now_shuffle_mode = shuffle_mode;

  g_message ("[transfer] track=%s position=%" G_GINT64_FORMAT "ms paused=%s "
             "context=%s tracks=%u shuffle=%s",
             track_uri ? track_uri : "(none)", position_ms,
             paused ? "yes" : "no", context_uri ? context_uri : "(none)",
             context_tracks ? context_tracks->len : 0,
             shuffle_mode == 2 ? "smart" : shuffle_mode == 1 ? "on" : "off");

  /*
   * An empty transfer is normal, not a failure.
   *
   * A phone with nothing playing hands over nothing: 83 bytes, a timestamp, a
   * position of zero and no current_track at all. The device should become
   * active and wait, exactly as a speaker does when selected while idle. What
   * it must not do is treat this as an error and sit silent, because the
   * controller then has an active device that never reports anything.
   */
  if (!track_uri) {
    g_message ("[transfer] nothing was playing on the other device; taking the "
               "device idle and waiting for a play command");
    return;
  }

  if (!self) {
    g_warning ("[transfer] no session to hand the track to");
    return;
  }

  emit_transfer (self, track_uri, context_uri, context_tracks,
                 position_ms, paused, shuffle_mode);
}

/*
 * A command from a controller.
 *
 * Distinct from a cluster update, and shaped differently: "payload" singular,
 * an object rather than an array, under a message_ident of
 * hm://connect-state/v1/player/command. Tapping this device in another
 * client's picker sends endpoint "transfer".
 *
 * The reply is a put_state that claims active and names the command being
 * answered. Until that arrives the controller shows "Connecting…" and
 * eventually gives up, which is exactly what it did.
 */
static JsonObject *
connect_json_object (JsonObject *object, const gchar *member)
{
  JsonNode *node = object ? json_object_get_member (object, member) : NULL;
  return node && JSON_NODE_HOLDS_OBJECT (node) ? json_node_get_object (node) : NULL;
}

static const gchar *
connect_json_string (JsonObject *object, const gchar *member)
{
  JsonNode *node = object ? json_object_get_member (object, member) : NULL;
  return node && JSON_NODE_HOLDS_VALUE (node) &&
    json_node_get_value_type (node) == G_TYPE_STRING ? json_node_get_string (node) : NULL;
}

static gint64
connect_json_number (JsonObject *object, const gchar *member, gint64 fallback)
{
  JsonNode *node = object ? json_object_get_member (object, member) : NULL;
  return node && JSON_NODE_HOLDS_VALUE (node) &&
    (json_node_get_value_type (node) == G_TYPE_INT64 ||
     json_node_get_value_type (node) == G_TYPE_BOOLEAN)
      ? (json_node_get_value_type (node) == G_TYPE_BOOLEAN
          ? json_node_get_boolean (node) : json_node_get_int (node)) : fallback;
}

/* Both incoming command JSON and cluster protobufs may be base64+gzip.
 * Bound the encoded input and decompressed output independently. */
static GBytes *
connect_decode_payload (const gchar *encoded, gboolean gzip)
{
  if (!encoded || strlen (encoded) > 6 * 1024 * 1024) return NULL;
  gsize size = 0;
  g_autofree guint8 *raw = g_base64_decode (encoded, &size);
  if (!size || size > 4 * 1024 * 1024) return NULL;
  if (!gzip) return g_bytes_new_take (g_steal_pointer (&raw), size);
  g_autoptr(GInputStream) input = g_memory_input_stream_new_from_data (raw, size, NULL);
  g_autoptr(GZlibDecompressor) decoder = g_zlib_decompressor_new (G_ZLIB_COMPRESSOR_FORMAT_GZIP);
  g_autoptr(GInputStream) stream = g_converter_input_stream_new (input, G_CONVERTER (decoder));
  g_autoptr(GByteArray) output = g_byte_array_new ();
  guint8 chunk[8192];
  gssize count;
  while ((count = g_input_stream_read (stream, chunk, sizeof chunk, NULL, NULL)) > 0) {
    if (output->len + count > 4 * 1024 * 1024) return NULL;
    g_byte_array_append (output, chunk, count);
  }
  if (count < 0 || !output->len) return NULL;
  return g_byte_array_free_to_bytes (g_steal_pointer (&output));
}

static gboolean
connect_envelope_is_gzip (JsonObject *root)
{
  return g_strcmp0 (connect_json_string (connect_json_object (root, "headers"),
                                       "Transfer-Encoding"), "gzip") == 0;
}

typedef struct {
  SpotifyNativeSession *session;
  gint generation;
  gchar *context_uri;
  gchar *track_uri;
  guint index;
  gint64 position;
  gboolean paused;
  guint shuffle_mode;
} ConnectPlayRequest;

static void
connect_play_request_free (ConnectPlayRequest *request)
{
  g_clear_object (&request->session);
  g_free (request->context_uri);
  g_free (request->track_uri);
  g_free (request);
}

static ConnectPlayRequest *
connect_parse_play (SpotifyNativeSession *self, JsonObject *command)
{
  JsonObject *context = connect_json_object (command, "context");
  JsonObject *options = connect_json_object (command, "options");
  JsonObject *skip = connect_json_object (options, "skip_to");
  const gchar *context_uri = connect_json_string (context, "uri");
  const gchar *track_uri = connect_json_string (skip, "track_uri");
  if (!context_uri || !g_str_has_prefix (context_uri, "spotify:") ||
      strlen (context_uri) > 256) return NULL;
  ConnectPlayRequest *request = g_new0 (ConnectPlayRequest, 1);
  request->session = g_object_ref (self);
  request->generation = g_atomic_int_get (&self->auth_generation);
  request->context_uri = g_strdup (context_uri);
  request->index = (guint) CLAMP (connect_json_number (skip, "track_index", 0), 0, 100000);
  request->position = MAX (connect_json_number (options, "seek_to", 0), 0);
  request->paused = connect_json_number (options, "initially_paused", FALSE) != 0;
  JsonObject *overrides = connect_json_object (options, "player_options_override");
  request->shuffle_mode = connect_json_number (overrides, "shuffling_context",
                                               connect_now_shuffle_mode != 0) ? 1 : 0;
  if (track_uri && g_str_has_prefix (track_uri, "spotify:track:") && strlen (track_uri) <= 256)
    request->track_uri = g_strdup (track_uri);
  else if (g_str_has_prefix (context_uri, "spotify:track:"))
    request->track_uri = g_strdup (context_uri);
  return request;
}

static void
connect_play_resolved (GObject *source, GAsyncResult *result, gpointer data)
{
  ConnectPlayRequest *request = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) tracks = spotifygtk_native_session_load_tracks_finish (
    SPOTIFYGTK_NATIVE_SESSION (source), result, &error);
  if (request->generation == g_atomic_int_get (&request->session->auth_generation) &&
      !g_atomic_int_get (&request->session->signed_out) && tracks &&
      request->index < tracks->len) {
    SpotifyNativeTrack *track = g_ptr_array_index (tracks, request->index);
    emit_transfer (request->session, track->uri, request->context_uri, NULL,
                   request->position, request->paused, request->shuffle_mode);
  }
  connect_play_request_free (request);
}

static void
dealer_handle_command (JsonObject *root)
{
  JsonObject *payload = connect_json_object (root, "payload");
  if (!payload)
    return;

  g_autoptr(JsonParser) decoded_parser = NULL;
  const gchar *compressed = connect_json_string (payload, "compressed");
  if (compressed) {
    g_autoptr(GBytes) decoded = connect_decode_payload (compressed, connect_envelope_is_gzip (root));
    if (!decoded) return;
    gsize decoded_len = 0;
    const gchar *decoded_data = g_bytes_get_data (decoded, &decoded_len);
    decoded_parser = json_parser_new ();
    if (!json_parser_load_from_data (decoded_parser, decoded_data, decoded_len, NULL) ||
        !JSON_NODE_HOLDS_OBJECT (json_parser_get_root (decoded_parser))) return;
    payload = json_node_get_object (json_parser_get_root (decoded_parser));
  }

  JsonObject *cmd = connect_json_object (payload, "command");
  const gchar *endpoint = connect_json_string (cmd, "endpoint");
  if (!endpoint || !dealer_session) return;

  const gchar *from = json_object_has_member (payload, "sent_by_device_id")
                        ? json_object_get_string_member (payload, "sent_by_device_id") : NULL;
  guint64 msg_id = json_object_has_member (payload, "message_id")
                     ? (guint64) json_object_get_int_member (payload, "message_id") : 0;

  g_message ("[command] received playback command");

  if (!dealer_bearer || !dealer_conn_id) {
    g_warning ("[command] arrived with no connection id to answer on");
    return;
  }

  /*
   * Every command is acknowledged, whether or not it is understood.
   *
   * A controller that gets no answer treats the device as unresponsive and
   * takes playback back, which looks from here like connecting and then being
   * dropped. Answering an endpoint we do nothing with is still better than
   * silence -- it keeps the device alive while the rest is built.
   */
  g_free (connect_ack_device);
  connect_ack_device   = g_strdup (from);
  connect_ack_msg_id   = msg_id;
  gboolean takes_ownership = g_strcmp0 (endpoint, "transfer") == 0 ||
                             g_strcmp0 (endpoint, "play") == 0;
  connect_claim_active = takes_ownership || g_atomic_int_get (&connect_claim_won);
  /* A player command is addressed to this receiver, not a cluster report
   * about another output. Explicit transfers/plays may take ownership back. */
  if (takes_ownership)
    g_atomic_int_set (&dealer_session->remote_playback, FALSE);

  if (g_strcmp0 (endpoint, "play") == 0) {
    ConnectPlayRequest *request = connect_parse_play (dealer_session, cmd);
    if (!request) return;
    connect_put_state (dealer_bearer, dealer_conn_id);
    if (request->track_uri) {
      emit_transfer (dealer_session, request->track_uri, request->context_uri, NULL,
                     request->position, request->paused, request->shuffle_mode);
      connect_play_request_free (request);
    } else {
      spotifygtk_native_session_load_tracks (dealer_session, request->context_uri, 0,
        dealer_session->cancellable, connect_play_resolved, request);
    }
    return;
  }

  if (g_strcmp0 (endpoint, "transfer") != 0) {
    gint64 seek_to = 0;
    if (g_strcmp0 (endpoint, "seek_to") == 0)
      seek_to = MAX (connect_json_number (cmd, "value",
        connect_json_number (cmd, "position", 0)), 0);

    if (g_strcmp0 (endpoint, "set_options") == 0 ||
        g_strcmp0 (endpoint, "set_shuffling_context") == 0) {
      seek_to = connect_now_shuffle_mode;
      if (json_object_has_member (cmd, "shuffling_context"))
        seek_to = connect_json_number (cmd, "shuffling_context", seek_to != 0) ? 1 : 0;
      else if (g_strcmp0 (endpoint, "set_shuffling_context") == 0)
        seek_to = connect_json_number (cmd, "value", seek_to != 0) ? 1 : 0;
    }

    if ((g_strcmp0 (endpoint, "set_options") == 0 ||
         g_strcmp0 (endpoint, "set_shuffling_context") == 0) && cmd &&
        json_object_has_member (cmd, "data")) {
      const gchar *encoded = json_object_get_string_member (cmd, "data");
      gsize options_len = 0;
      g_autofree guchar *options = encoded
        ? g_base64_decode (encoded, &options_len) : NULL;
      if (options && options_len) {
        guint mode = spotifygtk_connect_command_shuffle_mode (
          options, options_len, connect_now_shuffle_mode);
        connect_now_shuffle_mode = mode;
        seek_to = mode;
        g_message ("[command] decoded shuffle mode: %s",
                   mode == 2 ? "smart" : mode == 1 ? "on" : "off");
      }
    }

    g_message ("[command] acknowledging %s", endpoint ? endpoint : "(none)");
    connect_put_state (dealer_bearer, dealer_conn_id);
    emit_remote (dealer_session, TRUE, endpoint, seek_to, FALSE);
    return;
  }

  g_message ("[command] answering the transfer: put_state with is_active=1");
  connect_put_state (dealer_bearer, dealer_conn_id);

  /* The command carries what to play, base64 in "data". Acknowledging without
   * this claims the device and then sits silent, which is worse than not
   * claiming it. */
  const gchar *b64 = cmd && json_object_has_member (cmd, "data")
                       ? json_object_get_string_member (cmd, "data") : NULL;
  if (!b64) {
    g_warning ("[command] transfer carried no data; claimed the device but "
               "have nothing to play");
    return;
  }

  gsize raw_len = 0;
  g_autofree guchar *raw = g_base64_decode (b64, &raw_len);
  if (raw && raw_len)
    dealer_handle_transfer_state (dealer_session, raw, raw_len);
}

/* ── Reading what the dealer pushes ─────────────────────────────────────────
 *
 * Cluster updates arrive unasked on the socket already held open: a JSON
 * envelope whose "payloads" array holds base64, which decodes to a
 * ClusterUpdate. Field numbers from research/connect.md, read out of the
 * shipped client's descriptors.
 *
 * The whole message is parsed, not the truncated copy used for the log line --
 * these run to 38 KB and the interesting part is nowhere near the front.
 */
#define CS_CLUSTERUPDATE_CLUSTER   1
#define CS_CLUSTER_ACTIVE_DEVICE   2
#define CS_CLUSTER_PLAYER_STATE    3
#define CS_PLAYERSTATE_CONTEXT_URI 2
#define CS_PLAYERSTATE_TRACK       7
#define CS_PLAYERSTATE_POSITION   10
#define CS_PLAYERSTATE_IS_PLAYING  12
#define CS_PLAYERSTATE_IS_PAUSED   13
#define CS_PLAYERSTATE_OPTIONS     16
#define CS_PLAYERSTATE_NEXT_TRACKS 20

/* Who the server says is active, read straight out of a Cluster. */
static gchar *
cluster_active_device (const guint8 *cluster, gsize len)
{
  const guint8 *v = NULL; gsize vlen = 0;
  if (pb_find_bytes_field (cluster, len, CS_CLUSTER_ACTIVE_DEVICE, &v, &vlen))
    return g_strndup ((const gchar *) v, vlen);
  return NULL;
}

static void
connect_devices_changed_free (gpointer data)
{
  RemoteEvent *event = data;
  g_object_unref (event->session);
  g_free (event);
}

static gboolean
dispatch_connect_devices_changed (gpointer data)
{
  RemoteEvent *event = data;
  if (event->generation == g_atomic_int_get (&event->session->auth_generation) &&
      !g_atomic_int_get (&event->session->signed_out))
    g_signal_emit (event->session, signals[CONNECT_DEVICES_CHANGED], 0);
  return G_SOURCE_REMOVE;
}

static gboolean
dispatch_connect_playback_changed (gpointer data)
{
  RemoteEvent *event = data;
  if (event->generation == g_atomic_int_get (&event->session->auth_generation) &&
      !g_atomic_int_get (&event->session->signed_out))
    g_signal_emit (event->session, signals[CONNECT_PLAYBACK_CHANGED], 0);
  return G_SOURCE_REMOVE;
}

static gchar *
connect_proto_string (const guint8 *data, gsize length, guint field)
{
  const guint8 *value = NULL;
  gsize size = 0;
  if (!pb_find_bytes_field (data, length, field, &value, &size) ||
      size == 0 || size > 256 || memchr (value, 0, size) ||
      !g_utf8_validate ((const gchar *) value, size, NULL))
    return NULL;
  return g_strndup ((const gchar *) value, size);
}

static gint
connect_device_compare (gconstpointer a, gconstpointer b)
{
  const SpotifyNativeConnectDevice *left = *(SpotifyNativeConnectDevice * const *) a;
  const SpotifyNativeConnectDevice *right = *(SpotifyNativeConnectDevice * const *) b;
  if (left->local != right->local) return left->local ? -1 : 1;
  return g_strcmp0 (left->id, right->id);
}

/* Cluster.device is a map<string, DeviceInfo>. Keep names/IDs only; this
 * snapshot must not retain a player state, artwork, or an unbounded roster. */
static void
connect_update_devices (SpotifyNativeSession *self, const guint8 *cluster,
                        gsize length, const gchar *active)
{
  if (!self) return;
  g_autoptr(GPtrArray) devices = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_connect_device_free);
  g_autoptr(GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);
  gsize pos = 0, field_len;
  guint32 fn;
  PbWireType wt;
  const guint8 *field;
  guint64 value;
  gboolean has_map = FALSE;
  while (pb_read_field (cluster, length, &pos, &fn, &wt, &field, &field_len, &value)) {
    if (fn != 4 || wt != PB_WIRE_LENGTH_DELIMITED) continue;
    has_map = TRUE;
    if (devices->len >= 100) break;
    const guint8 *info = NULL, *caps = NULL;
    gsize info_len = 0, caps_len = 0;
    g_autofree gchar *id = connect_proto_string (field, field_len, 1);
    if (!id || g_hash_table_contains (seen, id) ||
        !pb_find_bytes_field (field, field_len, 2, &info, &info_len)) continue;
    guint64 offline = 0, hidden = 0, can_play = 0, disabled = 0, type = 0;
    pb_find_varint_field (info, info_len, 21, &offline);
    pb_find_varint_field (info, info_len, 1, &can_play);
    pb_find_varint_field (info, info_len, 7, &type);
    if (pb_find_bytes_field (info, info_len, 4, &caps, &caps_len)) {
      pb_find_varint_field (caps, caps_len, 12, &hidden);
      pb_find_varint_field (caps, caps_len, 14, &disabled);
    }
    if (offline || hidden) continue;
    SpotifyNativeConnectDevice *device = g_new0 (SpotifyNativeConnectDevice, 1);
    device->id = g_steal_pointer (&id);
    device->name = connect_proto_string (info, info_len, 3);
    device->local = g_strcmp0 (device->id, self->device_id) == 0;
    device->active = g_strcmp0 (device->id, active) == 0;
    guint64 volume = 0;
    device->volume_percent = pb_find_varint_field (info, info_len, 2, &volume)
      ? (gint) ((MIN (volume, 65535) * 100 + 32767) / 65535) : -1;
    const guint8 *reasons = NULL; gsize reasons_len = 0;
    device->restricted = !can_play || disabled ||
      pb_find_bytes_field (info, info_len, 28, &reasons, &reasons_len);
    device->type = g_strdup (type == 1 ? "computer" : type == 2 ? "tablet" :
                            type == 3 ? "smartphone" : type == 5 ? "tv" : "speaker");
    g_hash_table_add (seen, device->id);
    g_ptr_array_add (devices, device);
  }
  g_mutex_lock (&self->lock);
  gboolean changed = !self->connect_devices;
  /* A partial player-state update need not include the roster. Preserve it
   * while updating its active flag; a full map replaces it atomically. */
  if (!has_map && self->connect_devices) {
    g_clear_pointer (&devices, g_ptr_array_unref);
    devices = g_steal_pointer (&self->connect_devices);
    for (guint i = 0; i < devices->len; i++) {
      SpotifyNativeConnectDevice *device = g_ptr_array_index (devices, i);
      gboolean is_active = g_strcmp0 (device->id, active) == 0;
      changed |= device->active != is_active;
      device->active = is_active;
    }
  }
  gboolean local_found = FALSE;
  for (guint i = 0; i < devices->len; i++)
    local_found |= ((SpotifyNativeConnectDevice *) g_ptr_array_index (devices, i))->local;
  if (!local_found) {
    SpotifyNativeConnectDevice *device = g_new0 (SpotifyNativeConnectDevice, 1);
    device->id = g_strdup (self->device_id);
    device->name = g_strdup ("SpotifyGTK");
    device->type = g_strdup ("computer");
    device->local = TRUE;
    device->volume_percent = -1;
    device->active = g_strcmp0 (device->id, active) == 0;
    g_ptr_array_add (devices, device);
  }
  g_ptr_array_sort (devices, connect_device_compare);
  if (has_map && self->connect_devices) {
    changed |= devices->len != self->connect_devices->len;
    for (guint i = 0; !changed && i < devices->len; i++) {
      SpotifyNativeConnectDevice *a = g_ptr_array_index (devices, i);
      SpotifyNativeConnectDevice *b = g_ptr_array_index (self->connect_devices, i);
      changed = g_strcmp0 (a->id, b->id) || g_strcmp0 (a->name, b->name) ||
        g_strcmp0 (a->type, b->type) || a->active != b->active ||
        a->restricted != b->restricted || a->local != b->local || a->volume_percent != b->volume_percent;
    }
  }
  g_clear_pointer (&self->connect_devices, g_ptr_array_unref);
  self->connect_devices = g_steal_pointer (&devices);
  g_mutex_unlock (&self->lock);
  if (!changed) return;
  RemoteEvent *event = g_new0 (RemoteEvent, 1);
  event->session = g_object_ref (self);
  event->generation = g_atomic_int_get (&self->auth_generation);
  g_main_context_invoke_full (self->caller_context, G_PRIORITY_DEFAULT,
    dispatch_connect_devices_changed, event, connect_devices_changed_free);
}

static void
dealer_handle_cluster (const guint8 *cluster, gsize len)
{
  g_autofree gchar *active = NULL;
  const guint8 *v = NULL; gsize vlen = 0;
  const guint8 *player_state = NULL;
  gsize player_state_len = 0;

  if (pb_find_bytes_field (cluster, len, CS_CLUSTER_ACTIVE_DEVICE, &v, &vlen))
    active = g_strndup ((const gchar *) v, vlen);

  connect_update_devices (dealer_session, cluster, len, active);

  g_autofree gchar *context = NULL;
  gboolean playing = FALSE;
  if (pb_find_bytes_field (cluster, len, CS_CLUSTER_PLAYER_STATE, &v, &vlen)) {
    player_state = v;
    player_state_len = vlen;
    const guint8 *c2 = NULL; gsize c2len = 0;
    if (pb_find_bytes_field (v, vlen, CS_PLAYERSTATE_CONTEXT_URI, &c2, &c2len))
      context = g_strndup ((const gchar *) c2, c2len);

    gsize pos = 0; guint32 fn; PbWireType wt;
    const guint8 *fd; gsize fl; guint64 fv;
    while (pb_read_field (v, vlen, &pos, &fn, &wt, &fd, &fl, &fv))
      if (fn == CS_PLAYERSTATE_IS_PLAYING && wt == PB_WIRE_VARINT)
        playing = (fv != 0);
  }

  gboolean ours = connect_observe_active_device (active, "dealer cluster");

  g_message ("[cluster] active=%s%s playing=%s context=%s",
             active ? active : "(none)", ours ? "  <-- THIS DEVICE" : "",
             playing ? "yes" : "no", context ? context : "(none)");

  if (dealer_session) {
    SpotifyNativeConnectPlayback *state = g_new0 (SpotifyNativeConnectPlayback, 1);
    state->device_id = g_strdup (active);
    state->remote = active && *active && !ours;
    state->volume_percent = -1;
    g_mutex_lock (&dealer_session->lock);
    for (guint i = 0; dealer_session->connect_devices && i < dealer_session->connect_devices->len; i++) {
      SpotifyNativeConnectDevice *device = g_ptr_array_index (dealer_session->connect_devices, i);
      if (device->active) { state->volume_percent = device->volume_percent; break; }
    }
    g_mutex_unlock (&dealer_session->lock);
    state->context_uri = g_strdup (context);
    state->observed_at_ms = g_get_monotonic_time () / 1000;
    if (player_state) {
      const guint8 *track = NULL; gsize track_len = 0;
      if (pb_find_bytes_field (player_state, player_state_len, CS_PLAYERSTATE_TRACK, &track, &track_len))
        state->track_uri = connect_proto_string (track, track_len, 1);
      guint64 position = 0, duration = 0, timestamp = 0, paused = 0;
      pb_find_varint_field (player_state, player_state_len, 10, &position);
      pb_find_varint_field (player_state, player_state_len, 11, &duration);
      pb_find_varint_field (player_state, player_state_len, 1, &timestamp);
      pb_find_varint_field (player_state, player_state_len, 13, &paused);
      state->playing = playing && !paused;
      state->duration_ms = MIN (duration, G_MAXINT64);
      state->position_ms = MIN (position, G_MAXINT64);
      gint64 age = timestamp <= G_MAXINT64 ? g_get_real_time () / 1000 - (gint64) timestamp : 0;
      if (state->playing && age > 0 && age < 60000)
        state->position_ms = spotifygtk_connect_live_position (state->position_ms, 1, age + 1, TRUE);
      if (state->duration_ms > 0) state->position_ms = MIN (state->position_ms, state->duration_ms);
    }
    g_atomic_int_set (&dealer_session->remote_playback, state->remote);
    g_mutex_lock (&dealer_session->lock);
    spotifygtk_native_connect_playback_free (dealer_session->connect_playback);
    dealer_session->connect_playback = state;
    g_mutex_unlock (&dealer_session->lock);
    RemoteEvent *event = g_new0 (RemoteEvent, 1);
    event->session = g_object_ref (dealer_session);
    event->generation = g_atomic_int_get (&dealer_session->auth_generation);
    g_main_context_invoke_full (dealer_session->caller_context, G_PRIORITY_DEFAULT,
      dispatch_connect_playback_changed, event, connect_devices_changed_free);
  }

  if (!ours || !player_state)
    return;

  /* A set_options command can turn Smart Shuffle on without another transfer.
   * In that case the enhanced queue arrives in PlayerState.next_tracks. Adopt
   * it only when its signature changes; cluster snapshots are frequent, and
   * resolving identical metadata on every one would be wasteful. */
  const guint8 *options = NULL;
  gsize options_len = 0;
  guint shuffle_mode = 0;
  if (pb_find_bytes_field (player_state, player_state_len,
                           CS_PLAYERSTATE_OPTIONS, &options, &options_len))
    shuffle_mode = spotifygtk_connect_player_shuffle_mode (
      options, options_len, 0);
  if (shuffle_mode != 2)
    return;

  const guint8 *current = NULL;
  gsize current_len = 0;
  g_autofree gchar *current_uri = NULL;
  if (pb_find_bytes_field (player_state, player_state_len,
                           CS_PLAYERSTATE_TRACK, &current, &current_len)) {
    const guint8 *uri = NULL;
    gsize uri_len = 0;
    if (pb_find_bytes_field (current, current_len, CS_PROVIDEDTRACK_URI,
                             &uri, &uri_len))
      current_uri = g_strndup ((const gchar *) uri, uri_len);
  }
  if (!current_uri || !*current_uri)
    return;

  g_autoptr(GPtrArray) sequence = g_ptr_array_new_with_free_func (g_free);
  g_ptr_array_add (sequence, g_strdup (current_uri));
  gsize pos = 0;
  guint32 fn;
  PbWireType wt;
  const guint8 *field;
  gsize field_len;
  guint64 value;
  while (pb_read_field (player_state, player_state_len, &pos, &fn, &wt,
                        &field, &field_len, &value)) {
    if (fn != CS_PLAYERSTATE_NEXT_TRACKS ||
        wt != PB_WIRE_LENGTH_DELIMITED)
      continue;
    const guint8 *uri = NULL;
    gsize uri_len = 0;
    if (pb_find_bytes_field (field, field_len, CS_PROVIDEDTRACK_URI,
                             &uri, &uri_len) && uri_len > 0)
      g_ptr_array_add (sequence, g_strndup ((const gchar *) uri, uri_len));
  }
  if (sequence->len < 2)
    return;

  g_autoptr(GChecksum) checksum = g_checksum_new (G_CHECKSUM_SHA256);
  if (context)
    g_checksum_update (checksum, (const guchar *) context, strlen (context));
  for (guint i = 0; i < sequence->len; i++) {
    const gchar *uri = g_ptr_array_index (sequence, i);
    g_checksum_update (checksum, (const guchar *) uri, strlen (uri));
  }
  const gchar *signature = g_checksum_get_string (checksum);
  if (g_strcmp0 (dealer_last_smart_sequence, signature) == 0)
    return;
  g_free (dealer_last_smart_sequence);
  dealer_last_smart_sequence = g_strdup (signature);

  guint64 position = 0, paused_value = playing ? 0 : 1;
  pb_find_varint_field (player_state, player_state_len,
                        CS_PLAYERSTATE_POSITION, &position);
  pb_find_varint_field (player_state, player_state_len,
                        CS_PLAYERSTATE_IS_PAUSED, &paused_value);
  connect_now_shuffle_mode = 2;
  if (context && *context) {
    g_free (connect_now_context);
    connect_now_context = g_strdup (context);
  }
  g_message ("[cluster] adopting Smart Shuffle sequence (%u tracks)",
             sequence->len);
  emit_transfer (dealer_session, current_uri, context, sequence,
                 (gint64) position, paused_value != 0, 2);
}

static void
dealer_handle_payloads (const gchar *body, gsize len)
{
  if (len > 8 * 1024 * 1024) return;
  g_autoptr(JsonParser) parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, body, (gssize) len, NULL))
    return;

  JsonNode *root = json_parser_get_root (parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT (root))
    return;

  JsonObject *obj = json_node_get_object (root);

  /* Commands come as "payload" (an object); cluster updates as "payloads"
   * (an array of base64). Different shapes, same socket. */
  const gchar *ident = json_object_has_member (obj, "message_ident")
                         ? json_object_get_string_member (obj, "message_ident") : NULL;
  const gchar *uri = json_object_has_member (obj, "uri")
                       ? json_object_get_string_member (obj, "uri") : NULL;
  const gchar *route = ident ? ident : uri;
  if (route && strstr (route, "player/command")) {
    dealer_handle_command (obj);
    return;
  }

  gboolean gzip = connect_envelope_is_gzip (obj);

  /* The dealer multiplexes collection, playlist, social and Connect events
   * over one socket. Several of their protobufs also have a length-delimited
   * field 1, so blindly treating every base64 payload as ClusterUpdate can
   * manufacture a bogus active-device id from unrelated bytes. Older cluster
   * envelopes have no route at all, hence the deliberately permissive NULL
   * case; an explicit non-Connect route is never cluster state. */
  if (route && !strstr (route, "connect-state"))
    return;

  if (!json_object_has_member (obj, "payloads"))
    return;

  JsonNode *pn = json_object_get_member (obj, "payloads");
  if (!JSON_NODE_HOLDS_ARRAY (pn))
    return;

  JsonArray *arr = json_node_get_array (pn);
  for (guint i = 0; i < json_array_get_length (arr); i++) {
    /* social-connect sends objects in this same array; asking those for a
     * string is a Json-CRITICAL and, before this check, a real one in the log. */
    JsonNode *el = json_array_get_element (arr, i);
    if (!el || !JSON_NODE_HOLDS_VALUE (el))
      continue;
    const gchar *b64 = json_node_get_string (el);
    if (!b64)
      continue;

    g_autoptr(GBytes) decoded = connect_decode_payload (b64, gzip);
    if (!decoded) continue;
    gsize raw_len = 0;
    const guint8 *raw = g_bytes_get_data (decoded, &raw_len);

    if (route && strstr (route, "connect/volume")) {
      guint64 volume = 0;
      if (pb_find_varint_field (raw, raw_len, 1, &volume))
        emit_remote (dealer_session, TRUE, "set_volume",
                     MIN (volume, 65535) * 100 / 65535, FALSE);
      continue;
    }

    /* ClusterUpdate.cluster, or nothing we understand yet. */
    const guint8 *cluster = NULL; gsize clen = 0;
    if (pb_find_bytes_field (raw, raw_len, CS_CLUSTERUPDATE_CLUSTER,
                             &cluster, &clen))
      dealer_handle_cluster (cluster, clen);
    else
      g_message ("[cluster] payload %u (%" G_GSIZE_FORMAT " bytes) carried no "
                 "cluster; not a ClusterUpdate", i, raw_len);
  }
}


/*
 * Self-test for the cluster parse.
 *
 * Waiting for a real update means waiting for someone to press play on another
 * device, which is a poor way to find out whether the field numbers are right.
 * This builds a ClusterUpdate with known contents, wraps it exactly as the
 * dealer does -- base64 inside a JSON payloads array -- and pushes it through
 * the same entry point a real message takes.
 */
static void
dealer_cluster_selftest (void)
{
  g_autoptr(GByteArray) ps = g_byte_array_new ();
  pb_write_bytes_field (ps, CS_PLAYERSTATE_CONTEXT_URI,
                        (const guint8 *) "spotify:playlist:selftest",
                        strlen ("spotify:playlist:selftest"));
  pb_write_varint_field (ps, CS_PLAYERSTATE_IS_PLAYING, 1);

  g_autoptr(GByteArray) cl = g_byte_array_new ();
  pb_write_varint_field (cl, 1, 1786904386515ULL);          /* changed_timestamp_ms */
  pb_write_bytes_field (cl, CS_CLUSTER_ACTIVE_DEVICE,
                        (const guint8 *) connect_device_id,
                        strlen (connect_device_id));
  pb_write_message_field (cl, CS_CLUSTER_PLAYER_STATE, ps->data, ps->len);

  g_autoptr(GByteArray) cu = g_byte_array_new ();
  pb_write_message_field (cu, CS_CLUSTERUPDATE_CLUSTER, cl->data, cl->len);

  g_autofree gchar *b64 = g_base64_encode (cu->data, cu->len);
  g_autofree gchar *json =
    g_strdup_printf ("{\"payloads\":[\"%s\"],\"type\":\"message\"}", b64);

  g_message ("[cluster-selftest] feeding a %u-byte ClusterUpdate naming this "
             "device as active", cu->len);
  dealer_handle_payloads (json, strlen (json));
}

/*
 * Keep saying we are here.
 *
 * This began as a one-shot, to find out whether a second announcement over a
 * live socket behaved differently from the first. It has to be periodic: a
 * device that registers and then stops reporting state gets dropped, and the
 * symptom is precisely a device that appears in a phone's picker, vanishes,
 * comes back once -- when the one-shot fired -- and then stays gone.
 *
 * Thirty seconds, matching the ping. A real client also puts state on every
 * change; that comes with actually having state to report.
 */
static gboolean
dealer_reput (gpointer user_data)
{
  static guint n;
  (void) user_data;

  if (!dealer_bearer || !dealer_conn_id)
  {
    dealer_reput_id = 0;
    return G_SOURCE_REMOVE;
  }

  g_message ("[connect] keepalive put_state (%u)", ++n);
  connect_put_state (dealer_bearer, dealer_conn_id);
  return G_SOURCE_CONTINUE;
}

/* Reply to a dealer request, if that is what this frame is. */
static void
dealer_reply_if_request (SoupWebsocketConnection *ws, const gchar *body,
                         gsize len)
{
  g_autoptr(JsonParser) parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, body, (gssize) len, NULL))
    return;

  JsonNode *root = json_parser_get_root (parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT (root))
    return;

  JsonObject *obj = json_node_get_object (root);
  if (!json_object_has_member (obj, "key")) {
    if (bytes_contain ((const guint8 *) body, len,
                       (const guint8 *) "player/command",
                       strlen ("player/command")))
      g_message ("[dealer] command frame carried no key; nothing to reply to");
    return;
  }

  const gchar *type = json_object_has_member (obj, "type")
                        ? json_object_get_string_member (obj, "type") : NULL;
  if (g_strcmp0 (type, "request") != 0) {
    g_message ("[dealer] frame has a key but type is %s; not replying",
               type ? type : "(absent)");
    return;
  }

  const gchar *key = json_object_get_string_member (obj, "key");
  if (!key)
    return;

  g_autoptr(JsonBuilder) builder = json_builder_new ();
  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "type");
  json_builder_add_string_value (builder, "reply");
  json_builder_set_member_name (builder, "key");
  json_builder_add_string_value (builder, key);
  json_builder_set_member_name (builder, "payload");
  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "success");
  json_builder_add_boolean_value (builder, TRUE);
  json_builder_end_object (builder);
  json_builder_end_object (builder);
  g_autoptr(JsonNode) reply_node = json_builder_get_root (builder);
  g_autofree gchar *reply = json_to_string (reply_node, FALSE);
  soup_websocket_connection_send_text (ws, reply);
  g_message ("[dealer] replied to playback request");
}

static void
on_dealer_message (SoupWebsocketConnection *ws, gint type, GBytes *message,
                   gpointer user_data)
{
  gsize len = 0;
  const gchar *d = g_bytes_get_data (message, &len);
  g_autofree gchar *text = g_strndup (d, MIN (len, 700));
  (void) ws; (void) type; (void) user_data;

  g_message ("[dealer] message (%" G_GSIZE_FORMAT " bytes): %s", len, text);

  /* Parsed from the full body; `text` above is only ever a log line. */
  if (bytes_contain ((const guint8 *) d, len,
                     (const guint8 *) "\"payload",
                     strlen ("\"payload")))
    dealer_handle_payloads (d, len);

  /*
   * Answer the request on the socket it came in on.
   *
   * A command is not a notification: the dealer sends it as a request with a
   * key and waits for a reply frame naming that key. Answering only with a
   * put_state over HTTPS -- which is a different connection, and which the
   * server has no way to match to this request -- leaves the request
   * outstanding, and the dealer drops the connection about three seconds
   * later. Every observed disconnect was 3.1-3.2s after a transfer, and runs
   * that received no command stayed up indefinitely.
   */
  dealer_reply_if_request (ws, d, len);

  /* Answer a ping if one ever arrives, whichever way round it turns out to be. */
  if (g_strstr_len (text, -1, "\"ping\"")) {
    soup_websocket_connection_send_text (ws, "{\"type\":\"pong\"}");
    g_message ("[dealer] pong sent");
  }

  /*
   * From the header, not the uri.
   *
   * Both carry it, but the uri's copy is URL-encoded -- the trailing "==" of
   * the base64 arrives as %3D%3D -- so taking it from there means decoding it
   * back before it can go in a header. The headers copy is already the value
   * the X-Spotify-Connection-Id request header wants.
   */
  const gchar *key = "\"Spotify-Connection-Id\":\"";
  const gchar *p = g_strstr_len (d, (gssize) len, key);
  if (p) {
    p += strlen (key);
    const gchar *end = memchr (p, '"', len - (gsize) (p - d));
    if (end) {
      g_autofree gchar *id = g_strndup (p, (gsize) (end - p));
      g_message ("[dealer] CONNECTION ID (%" G_GSIZE_FORMAT " chars): %s",
                 strlen (id), id);
      g_free (dealer_conn_id);
      dealer_conn_id = g_strdup (id);
      connect_put_state (dealer_bearer, dealer_conn_id);
      if (g_getenv ("SPOTIFY_CLUSTER_SELFTEST"))
        dealer_cluster_selftest ();
      if (!dealer_ping_id)
        dealer_ping_id = dealer_attach_timeout (30, dealer_ping);
      if (!dealer_reput_id)
        dealer_reput_id = dealer_attach_timeout (30, dealer_reput);
    }
  }
}

static gboolean
dealer_redial (gpointer user_data)
{
  (void) user_data;
  dealer_redial_id = 0;
  if (dealer_redial_bearer) {
    g_message ("[dealer] redialling");
    dealer_connect (dealer_redial_bearer);
  }
  return G_SOURCE_REMOVE;
}

/*
 * A closed socket is not the end of the device.
 *
 * This used to log and stop, so the first disconnect -- for any reason --
 * removed the device from every picker until the app was restarted. The
 * connection id dies with the socket, so a redial has to re-register from
 * scratch, which on_dealer_connected already does.
 */
static void
on_dealer_closed (SoupWebsocketConnection *ws, gpointer user_data)
{
  (void) user_data;
  g_message ("[dealer] closed: %d %s",
             soup_websocket_connection_get_close_code (ws),
             soup_websocket_connection_get_close_data (ws));

  /* A late close from a replaced socket must not tear the new one down. */
  if (dealer_ws != ws)
    return;

  g_clear_object (&dealer_ws);
  g_clear_pointer (&dealer_conn_id, g_free);
  g_atomic_int_set (&connect_claim_won, FALSE);

  g_message ("[dealer] reconnecting in %us", dealer_redial_delay);
  if (!dealer_redial_id)
    dealer_redial_id = dealer_attach_timeout (dealer_redial_delay, dealer_redial);
  dealer_redial_delay = MIN (dealer_redial_delay * 2, 60);
}

static void
on_dealer_connected (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr(GError) err = NULL;
  SoupWebsocketConnection *ws =
    soup_session_websocket_connect_finish (SOUP_SESSION (source), result, &err);
  (void) user_data;

  if (!ws) {
    g_warning ("[dealer] connect failed: %s", err ? err->message : "unknown");
    if (!dealer_redial_id)
      dealer_redial_id = dealer_attach_timeout (dealer_redial_delay,
                                                 dealer_redial);
    dealer_redial_delay = MIN (dealer_redial_delay * 2, 60);
    return;
  }

  g_message ("[dealer] connected -- the dealer accepted this client");
  dealer_redial_delay = 1;
  SoupWebsocketConnection *old_ws = dealer_ws;
  /* websocket_connect_finish() transfers a full reference.  Adopt it instead
   * of taking a second reference and losing the first one: the latter kept an
   * entire closed websocket alive after every dealer redial. */
  dealer_ws = ws;
  g_clear_object (&old_ws);
  g_signal_connect (ws, "message", G_CALLBACK (on_dealer_message), NULL);
  g_signal_connect (ws, "closed",  G_CALLBACK (on_dealer_closed), NULL);
}

/* Dial the dealer. Separate from dealer_probe so a dropped socket can be
 * redialled without going through the one-shot guard again. */
static void
dealer_connect (const gchar *bearer)
{
  if (!bearer)
    return;

  /* One host is enough to answer the question; apresolve returns four and
   * they are equivalent. */
  g_autofree gchar *url =
    g_strdup_printf ("wss://gae2-dealer.spotify.com/?access_token=%s", bearer);

  SoupSession *ws_session = soup_session_new ();
  spotifygtk_soup_session_configure_tls (ws_session);
  g_autoptr(SoupMessage) msg = soup_message_new (SOUP_METHOD_GET, url);
  if (!msg) {
    g_warning ("[dealer] could not build the request");
    g_object_unref (ws_session);
    return;
  }


  g_message ("[dealer] connecting to gae2-dealer.spotify.com");
  soup_session_websocket_connect_async (ws_session, msg, NULL, NULL,
                                        G_PRIORITY_DEFAULT, NULL,
                                        on_dealer_connected, NULL);
  g_object_unref (ws_session);
}

static void
dealer_probe (SpotifyNativeSession *self, const gchar *bearer)
{
  if (!bearer)
    return;

  /* A refreshed bearer is what the next redial and every put_state must use. */
  g_free (dealer_redial_bearer);
  dealer_redial_bearer = g_strdup (bearer);
  g_free (dealer_bearer);
  dealer_bearer = g_strdup (bearer);

  if (dealer_started)
    return;
  dealer_started = TRUE;

  /* Use the same stable identity sent during client-token/login5 rather than
   * deriving another one from the hourly bearer token. */
  g_strlcpy (connect_device_id, self->device_id, sizeof connect_device_id);

  /*
   * Remember who to emit on.
   *
   * Without this the pointer stayed NULL and every transfer was decoded
   * correctly and then emitted into nothing -- g_signal_emit on NULL warns and
   * returns, so the track, position and pause state were all read off the wire
   * and dropped on the floor. The device claimed playback and never played.
   */
  dealer_session = self;
  g_object_add_weak_pointer (G_OBJECT (self), (gpointer *) &dealer_session);

  dealer_connect (bearer);
}

static void
dealer_destroy_source (SpotifyNativeSession *self, guint *id)
{
  if (!*id || !self->context)
    return;
  GSource *source = g_main_context_find_source_by_id (self->context, *id);
  if (source)
    g_source_destroy (source);
  *id = 0;
}

/* Called after the worker loop stops, while its context is still the thread
 * default. Dealer objects and their timers were created there and must also
 * die there. */
static void
dealer_shutdown (SpotifyNativeSession *self)
{
  g_mutex_lock (&self->lock);
  g_clear_pointer (&self->connect_devices, g_ptr_array_unref);
  g_clear_pointer (&self->connect_playback, spotifygtk_native_connect_playback_free);
  g_atomic_int_set (&self->remote_playback, FALSE);
  g_mutex_unlock (&self->lock);
  if (dealer_session != self)
    return;

  dealer_destroy_source (self, &dealer_ping_id);
  dealer_destroy_source (self, &dealer_reput_id);
  dealer_destroy_source (self, &dealer_redial_id);

  g_object_remove_weak_pointer (G_OBJECT (self),
                                (gpointer *) &dealer_session);
  dealer_session = NULL;

  SoupWebsocketConnection *ws = g_steal_pointer (&dealer_ws);
  if (ws) {
    soup_websocket_connection_close (ws, SOUP_WEBSOCKET_CLOSE_GOING_AWAY,
                                     "session shutting down");
    g_object_unref (ws);
  }

  g_clear_pointer (&dealer_conn_id, g_free);
  g_clear_pointer (&dealer_bearer, g_free);
  g_clear_pointer (&dealer_redial_bearer, g_free);
  g_clear_pointer (&dealer_last_smart_sequence, g_free);
  g_clear_pointer (&connect_now_uri, g_free);
  g_clear_pointer (&connect_now_context, g_free);
  g_clear_pointer (&connect_ack_device, g_free);
  connect_now_position_ms = 0;
  connect_now_position_observed_at_ms = 0;
  connect_now_playing = FALSE;
  connect_now_shuffle_mode = 0;
  connect_claim_active = FALSE;
  connect_active_since = 0;
  connect_ack_msg_id = 0;
  g_atomic_int_set (&connect_claim_won, FALSE);
  dealer_redial_delay = 1;
  dealer_started = FALSE;
}

/* Every async stage of the AP/client-token/login5 chain carries the attempt
 * generation. A logout or reconnect invalidates old callbacks before the
 * worker has a chance to process them; weak refs avoid extending the session
 * lifetime if a transport never completes a cancelled request. */
typedef struct {
  GWeakRef session;
  gint generation;
} SessionAuthStep;

static SessionAuthStep *
session_auth_step_new (SpotifyNativeSession *self)
{
  SessionAuthStep *step = g_new0 (SessionAuthStep, 1);
  g_weak_ref_init (&step->session, self);
  step->generation = g_atomic_int_get (&self->auth_generation);
  return step;
}

static void
session_auth_step_free (gpointer data)
{
  SessionAuthStep *step = data;
  g_weak_ref_clear (&step->session);
  g_free (step);
}

static SpotifyNativeSession *
session_auth_step_get (SessionAuthStep *step)
{
  SpotifyNativeSession *self = g_weak_ref_get (&step->session);
  if (!self) return NULL;
  if (step->generation != g_atomic_int_get (&self->auth_generation) ||
      g_atomic_int_get (&self->signed_out) || self->stopping) {
    g_object_unref (self);
    return NULL;
  }
  return self;
}

static SpotifyNativeSession *
session_auth_step_take (SessionAuthStep *step)
{
  SpotifyNativeSession *self = session_auth_step_get (step);
  session_auth_step_free (step);
  return self;
}

static void
on_login5_result (const gchar *access_token, gint32 expires_in_seconds,
                  GError *error, gpointer user_data)
{
  g_autoptr(SpotifyNativeSession) self = session_auth_step_take (user_data);
  if (!self) return;
  gboolean was_refresh = self->refreshing;

  self->refreshing = FALSE;

  if (!access_token) {
    g_autofree gchar *msg = g_strdup_printf ("login5 failed: %s",
      error ? error->message : "unknown error");
    if (was_refresh) {
      /* A failed *refresh* is not the same as a failed sign-in: the AP
       * session is still up, so report it and let the next request retry
       * rather than tearing the whole session down. */
      g_warning ("session: bearer refresh failed: %s", msg);
      flush_pending_ops (self, FALSE);
      return;
    }
    if (error && error->domain == G_IO_ERROR && error->code != G_IO_ERROR_FAILED &&
        error->code != G_IO_ERROR_PERMISSION_DENIED)
      fail_session (self, msg);
    else
      fail_auth (self, msg);
    return;
  }

  g_mutex_lock (&self->lock);
  g_free (self->bearer_token);
  self->bearer_token = g_strdup (access_token);
  /* Track expiry so requests can re-mint before the server starts
   * rejecting them. Without this the session keeps reporting READY while
   * every call 401s -- a silent death about an hour in. */
  self->bearer_expires_at = g_get_monotonic_time ()
                          + (gint64) expires_in_seconds * G_USEC_PER_SEC;
  g_mutex_unlock (&self->lock);

  /* Connect is a product feature now, not a probe hidden behind environment
   * variables.  Keep one opt-out for headless tests and constrained networks. */
  if (!g_getenv ("SPOTIFY_DISABLE_CONNECT"))
    dealer_probe (self, access_token);

  if (was_refresh) {
    g_message ("session: bearer refreshed (expires in %ds)", expires_in_seconds);
    flush_pending_ops (self, TRUE);
    return;
  }

  /* Created on the worker thread so its SoupSession binds to the worker's
   * context, not GTK's. */
  /* Reconnect reaches this path too.  Replacing these protocol clients
   * without dropping the previous instance retained a SoupSession (and its
   * connection pools) after every AP reconnect. */
  g_clear_object (&self->spclient);
  self->spclient = spotifygtk_spclient_new ();
  spotifygtk_spclient_set_cancellable (self->spclient, self->cancellable);

  /*
   * Mercury owns the AP send cipher's request side and must therefore be born
   * on this worker context.  Lazily constructing it from get_mercury() meant
   * the first GTK page that needed the collection also became Mercury's owner;
   * replies still arrived here, leaving its sequence table and callbacks split
   * across two threads.
   */
  if (!self->mercury) {
    SpotifyMercury *mercury = spotifygtk_mercury_new (self->ap);
    g_signal_connect (mercury, "transport-timeout",
                      G_CALLBACK (on_mercury_transport_timeout), self);
    g_mutex_lock (&self->lock);
    self->mercury = mercury;
    g_mutex_unlock (&self->lock);
  }

  g_message ("session: ready (bearer expires in %ds)", expires_in_seconds);
  set_state (self, SPOTIFYGTK_SESSION_READY, "Signed in.");
}

/* Re-mint the bearer using the AP session's reusable credentials, which are
 * still held -- this is the same login5 call the initial sign-in makes, not
 * a fresh AP handshake. */
static void
start_bearer_refresh (SpotifyNativeSession *self)
{
  if (self->refreshing)
    return;

  gsize         creds_len  = 0;
  const guint8 *creds      = spotifygtk_ap_session_get_reusable_creds (self->ap, &creds_len);
  guint64       creds_type = spotifygtk_ap_session_get_reusable_creds_type (self->ap);
  const gchar  *username   = spotifygtk_ap_session_get_username (self->ap);

  if (!creds) {
    g_warning ("session: cannot refresh bearer -- no reusable credentials");
    flush_pending_ops (self, FALSE);
    return;
  }

  g_mutex_lock (&self->lock);
  g_autofree gchar *ctoken = g_strdup (self->client_token);
  g_mutex_unlock (&self->lock);

  self->refreshing = TRUE;
  g_message ("session: bearer expired or expiring, re-minting via login5");

  g_clear_object (&self->login5_client);
  self->login5_client = spotifygtk_login5_new ();
  spotifygtk_login5_set_cancellable (self->login5_client, self->cancellable);
  spotifygtk_login5_auth_token (self->login5_client,
                                NATIVE_AUTH_CLIENT_ID, self->device_id,
                                username, creds, creds_len, creds_type,
                                ctoken, on_login5_result,
                                session_auth_step_new (self));
}

static void
on_client_token_result (const gchar *token, gpointer user_data)
{
  g_autoptr(SpotifyNativeSession) self = session_auth_step_take (user_data);
  if (!self) return;

  if (token) {
    g_mutex_lock (&self->lock);
    g_free (self->client_token);
    self->client_token = g_strdup (token);
    g_mutex_unlock (&self->lock);
  } else {
    /* login5 requires one per spclient.rs; continue so the failure surfaces
     * as a login5 error rather than being masked here. */
    g_warning ("session: no client-token obtained; continuing to login5 anyway");
  }

  const gchar  *username   = spotifygtk_ap_session_get_username (self->ap);
  gsize         creds_len  = 0;
  const guint8 *creds      = spotifygtk_ap_session_get_reusable_creds (self->ap, &creds_len);
  guint64       creds_type = spotifygtk_ap_session_get_reusable_creds_type (self->ap);

  if (!creds) {
    fail_auth (self, "no reusable credentials in APWelcome; cannot reach login5");
    return;
  }

  g_mutex_lock (&self->lock);
  g_free (self->username);
  self->username = g_strdup (username);
  g_mutex_unlock (&self->lock);

  g_clear_object (&self->login5_client);
  self->login5_client = spotifygtk_login5_new ();
  spotifygtk_login5_set_cancellable (self->login5_client, self->cancellable);
  spotifygtk_login5_auth_token (self->login5_client,
                                NATIVE_AUTH_CLIENT_ID, self->device_id,
                                username, creds, creds_len, creds_type,
                                token, on_login5_result,
                                session_auth_step_new (self));
}

static void
on_ap_login_result (gboolean success, const gchar *username,
                    GError *error, gpointer user_data)
{
  g_autoptr(SpotifyNativeSession) self = session_auth_step_take (user_data);
  if (!self) return;

  if (!success) {
    g_autofree gchar *msg = g_strdup_printf ("AP login failed: %s",
      error ? error->message : "unknown error");
    if (error && error->domain == G_IO_ERROR && error->code != G_IO_ERROR_FAILED &&
        error->code != G_IO_ERROR_PERMISSION_DENIED)
      fail_session (self, msg);
    else
      fail_auth (self, msg);
    return;
  }

  g_message ("session: AP login succeeded%s", username ? "" : " (no username returned)");
  g_signal_connect (self->ap, "disconnected",
                    G_CALLBACK (on_session_ap_disconnected), self);
  set_state (self, SPOTIFYGTK_SESSION_CONNECTING, "Signed in; authorizing streaming session.");

  g_clear_object (&self->client_token_client);
  self->client_token_client = spotifygtk_client_token_new ();
  spotifygtk_client_token_set_cancellable (self->client_token_client, self->cancellable);
  spotifygtk_client_token_request (self->client_token_client,
                                   NATIVE_AUTH_CLIENT_ID, self->device_id,
                                   on_client_token_result,
                                   session_auth_step_new (self));
}

/* Spotify refuses new AP connections when a client opens them too quickly.
 * Because the playback engine still logs in per track, a listening session
 * can burn through its allowance and leave even this sign-in refused, so a
 * single "Connection refused" is not a reason to give up. */
#define AP_CONNECT_MAX_ATTEMPTS 4

static void on_ap_connected (GObject *source, GAsyncResult *result, gpointer user_data);
static gboolean begin_signin (gpointer user_data);
static gboolean reconnect_on_worker (gpointer user_data);
static void collection_drain_waiters (SpotifyNativeSession *self,
                                      GPtrArray *tracks, const gchar *message);

static gboolean
run_scheduled_reconnect (gpointer user_data)
{
  SpotifyNativeSession *self = user_data;
  if (!self->reconnect_pending || g_atomic_int_get (&self->signed_out))
    return G_SOURCE_REMOVE;
  self->reconnect_pending = FALSE;
  return reconnect_on_worker (self);
}

static void
on_session_ap_disconnected (SpotifyApSession *ap, GError *error,
                            gpointer user_data)
{
  SpotifyNativeSession *self = user_data;
  if (ap != self->ap || self->stopping || self->reconnect_pending ||
      g_atomic_int_get (&self->signed_out))
    return;

  self->reconnect_pending = TRUE;
  g_warning ("session: AP connection dropped%s%s; reconnecting",
             error ? ": " : "", error ? error->message : "");
  set_state (self, SPOTIFYGTK_SESSION_CONNECTING, "Reconnecting…");

  /* Do not clear the AP object from inside its own signal emission. */
  GSource *idle = g_idle_source_new ();
  g_source_set_callback (idle, run_scheduled_reconnect,
                         g_object_ref (self), g_object_unref);
  g_source_attach (idle, self->context);
  g_source_unref (idle);
}

/* A request deadline is positive evidence that the current AP channel is no
 * longer usable even if its receive loop has not observed EOF.  Several
 * requests may expire together, so reconnect_pending turns that burst into
 * one replacement connection.  Retired Mercury instances are ignored. */
static void
on_mercury_transport_timeout (SpotifyMercury *mercury, gpointer user_data)
{
  SpotifyNativeSession *self = user_data;

  g_mutex_lock (&self->lock);
  gboolean is_current = mercury == self->mercury;
  g_mutex_unlock (&self->lock);

  if (!is_current || self->stopping || self->reconnect_pending ||
      g_atomic_int_get (&self->signed_out))
    return;

  self->reconnect_pending = TRUE;
  g_warning ("session: Mercury timed out on the current AP channel; "
             "reconnecting the stale session");
  set_state (self, SPOTIFYGTK_SESSION_CONNECTING,
             "The Spotify session stopped responding; reconnecting…");

  /* Do not replace Mercury from inside its own timeout signal. */
  GSource *idle = g_idle_source_new ();
  g_source_set_callback (idle, run_scheduled_reconnect,
                         g_object_ref (self), g_object_unref);
  g_source_attach (idle, self->context);
  g_source_unref (idle);
}

static gboolean
retry_ap_connect (gpointer user_data)
{
  g_autoptr(SpotifyNativeSession) self = session_auth_step_get (user_data);
  if (!self) return G_SOURCE_REMOVE;

  if (g_cancellable_is_cancelled (self->cancellable))
    return G_SOURCE_REMOVE;

  spotifygtk_ap_session_connect (self->ap, NULL, on_ap_connected,
                                 session_auth_step_new (self));
  return G_SOURCE_REMOVE;
}

static void
on_ap_connected (GObject *source, GAsyncResult *result, gpointer user_data)
{
  SpotifyApSession     *ap   = SPOTIFYGTK_AP_SESSION (source);
  g_autoptr(GError)     err  = NULL;
  gboolean connected = spotifygtk_ap_session_connect_finish (ap, result, &err);
  g_autoptr(SpotifyNativeSession) self = session_auth_step_take (user_data);
  if (!self || ap != self->ap) return;

  if (!connected) {
    if (self->connect_attempts < AP_CONNECT_MAX_ATTEMPTS &&
        !g_cancellable_is_cancelled (self->cancellable)) {
      self->connect_attempts++;
      guint delay_ms = 500u * self->connect_attempts;
      g_warning ("session: AP connect failed (%s); retry %u/%u in %ums",
                 err ? err->message : "unknown error",
                 self->connect_attempts, AP_CONNECT_MAX_ATTEMPTS, delay_ms);

      /* Attach to the session's own context, not the global default one that
       * g_timeout_add() uses — otherwise the retry runs on the GTK main thread
       * and every request chained off it (client-token, login5, spclient) binds
       * to the main context, which is exactly the isolation this class exists
       * to guarantee. See the matching note in main.c. */
      GSource *retry = g_timeout_source_new (delay_ms);
      g_source_set_callback (retry, retry_ap_connect,
                             session_auth_step_new (self),
                             session_auth_step_free);
      g_source_attach (retry, self->context);
      g_source_unref (retry);
      return;
    }

    g_autofree gchar *msg = g_strdup_printf ("AP handshake failed: %s",
      err ? err->message : "unknown error");
    fail_session (self, msg);
    return;
  }

  spotifygtk_ap_session_start_receiving (ap);
  set_state (self, SPOTIFYGTK_SESSION_CONNECTING, "Secure channel established; signing in.");

  spotifygtk_ap_session_login (ap, g_getenv ("SPOTIFY_USERNAME"),
                               self->login_token, on_ap_login_result,
                               session_auth_step_new (self));
}

/* ── Worker thread ───────────────────────────────────────────────────────── */

static gboolean
begin_signin (gpointer user_data)
{
  SpotifyNativeSession *self = user_data;
  if (g_atomic_int_get (&self->signed_out)) return G_SOURCE_REMOVE;

  self->connect_attempts = 0;
  self->ap = spotifygtk_ap_session_new ();
  spotifygtk_ap_session_set_cancellable (self->ap, self->cancellable);
  spotifygtk_ap_session_connect (self->ap, NULL, on_ap_connected,
                                 session_auth_step_new (self));

  return G_SOURCE_REMOVE;
}

/*
 * Obtain a fresh access token for AP login. Must run on the session context:
 * it can block, and it drives an async refresh through a nested loop.
 *
 * Always re-reads from NativeAuth rather than trusting what is already in
 * login_token. The AP rejects an expired token with BadCredentials, and the
 * token lives an hour while a session lives as long as the window does -- so
 * on any sign-in after the first, the cached one is more likely stale than
 * good.
 */
typedef struct {
  GMainLoop *loop;
  gboolean completed;
} TokenWait;

static void
on_login_token_completed (NativeAuth *auth, gboolean success, gpointer data)
{
  TokenWait *wait = data;
  wait->completed = TRUE;
  g_main_loop_quit (wait->loop);
  (void) auth; (void) success;
}

static gboolean
acquire_login_token (SpotifyNativeSession *self)
{
  /* Token acquisition can block (it may run a browser flow), so it happens on
   * the session context rather than the caller's thread. */
  NativeAuth *auth = native_auth_new ();
  /* A failed refresh must not fall back to an old login token already held by
   * this session. Reusing it makes an expired-token failure look successful. */
  g_clear_pointer (&self->login_token, g_free);
  if (!native_auth_has_valid_token (auth)) {
    /* The worker only refreshes existing credentials. Browser approval is
     * owned by the UI; a second listener here could outlive logout or race a
     * retry. Drive the async refresh on this thread's context. */
    TokenWait wait = { .loop = g_main_loop_new (self->context, FALSE) };
    gulong handler = g_signal_connect (auth, "completed",
                                       G_CALLBACK (on_login_token_completed), &wait);
    native_auth_refresh_silent (auth);
    if (!wait.completed)
      g_main_loop_run (wait.loop);
    g_signal_handler_disconnect (auth, handler);
    g_main_loop_unref (wait.loop);
  }

  if (native_auth_has_valid_token (auth)) {
    g_clear_pointer (&self->login_token, g_free);
    self->login_token = g_strdup (native_auth_get_token (auth));
  }
  g_object_unref (auth);

  return self->login_token != NULL;
}

/* The picker uses the same authenticated Connect state transport as the
 * receiver. Device discovery is Cluster.device (connect.proto field 4), and
 * transfers use spclient's native /connect/transfer route. */
typedef enum {
  CONNECT_API_LIST_DEVICES,
  CONNECT_API_TRANSFER_DEVICE,
  CONNECT_API_COMMAND,
} ConnectApiKind;

typedef struct {
  GTask *task;
  SoupSession *http_session;
  SoupMessage *message;
  gchar *device_id;
  gchar *endpoint;
  gchar *track_uri;
  gint64 value;
  ConnectApiKind kind;
  gint auth_generation;
  guint refresh_waits;
} ConnectApiOp;

void
spotifygtk_native_connect_playback_free (SpotifyNativeConnectPlayback *state)
{
  if (!state) return;
  g_free (state->device_id);
  g_free (state->track_uri);
  g_free (state->context_uri);
  g_free (state);
}

gboolean
spotifygtk_native_session_is_remote_playback (SpotifyNativeSession *self)
{
  return self && g_atomic_int_get (&self->remote_playback);
}

SpotifyNativeConnectPlayback *
spotifygtk_native_session_dup_connect_playback (SpotifyNativeSession *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self), NULL);
  g_mutex_lock (&self->lock);
  SpotifyNativeConnectPlayback *copy = NULL;
  if (self->connect_playback) {
    copy = g_new0 (SpotifyNativeConnectPlayback, 1);
    *copy = *self->connect_playback;
    copy->device_id = g_strdup (copy->device_id);
    copy->track_uri = g_strdup (copy->track_uri);
    copy->context_uri = g_strdup (copy->context_uri);
  }
  g_mutex_unlock (&self->lock);
  return copy;
}

void
spotifygtk_native_connect_device_free (SpotifyNativeConnectDevice *device)
{
  if (!device) return;
  g_free (device->id);
  g_free (device->name);
  g_free (device->type);
  g_free (device);
}

static SpotifyNativeConnectDevice *
connect_device_copy (const SpotifyNativeConnectDevice *device)
{
  SpotifyNativeConnectDevice *copy = g_new0 (SpotifyNativeConnectDevice, 1);
  *copy = *device;
  copy->id = g_strdup (device->id);
  copy->name = g_strdup (device->name);
  copy->type = g_strdup (device->type);
  return copy;
}

GPtrArray *
spotifygtk_native_session_dup_connect_devices (SpotifyNativeSession *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self), NULL);
  GPtrArray *copy = NULL;
  g_mutex_lock (&self->lock);
  if (self->connect_devices) {
    copy = g_ptr_array_new_with_free_func (
      (GDestroyNotify) spotifygtk_native_connect_device_free);
    for (guint i = 0; i < self->connect_devices->len; i++)
      g_ptr_array_add (copy, connect_device_copy (
        g_ptr_array_index (self->connect_devices, i)));
  }
  g_mutex_unlock (&self->lock);
  return copy;
}

static void
connect_api_op_free (ConnectApiOp *op)
{
  g_clear_object (&op->message);
  g_clear_object (&op->http_session);
  g_clear_object (&op->task);
  g_free (op->device_id);
  g_free (op->endpoint);
  g_free (op->track_uri);
  g_free (op);
}

static gboolean
connect_api_current (ConnectApiOp *op)
{
  SpotifyNativeSession *self = g_task_get_source_object (op->task);
  if (op->auth_generation != g_atomic_int_get (&self->auth_generation) ||
      g_atomic_int_get (&self->signed_out)) {
    g_task_return_new_error (op->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                             "Spotify sign-in changed");
    return FALSE;
  }
  return !g_task_return_error_if_cancelled (op->task);
}

static void
connect_api_complete (GObject *source, GAsyncResult *result, gpointer data)
{
  ConnectApiOp *op = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) bytes = soup_session_send_and_read_finish (
    SOUP_SESSION (source), result, &error);
  if (!connect_api_current (op)) {
    connect_api_op_free (op);
    return;
  }
  if (!bytes) {
    g_task_return_error (op->task, g_steal_pointer (&error));
    connect_api_op_free (op);
    return;
  }
  guint status = soup_message_get_status (op->message);
  g_message ("connect-picker: %s HTTP %u",
    op->kind == CONNECT_API_LIST_DEVICES ? "devices" :
    op->kind == CONNECT_API_COMMAND ? "control" : "transfer", status);
  if (status < 200 || status >= 300) {
    g_task_return_new_error (op->task, G_IO_ERROR, G_IO_ERROR_FAILED,
      "Spotify could not %s. Try Refresh and select the device again.",
      op->kind == CONNECT_API_LIST_DEVICES ? "load available devices" : "transfer playback");
  } else if (op->kind != CONNECT_API_LIST_DEVICES) {
    g_task_return_boolean (op->task, TRUE);
  } else {
    SpotifyNativeSession *self = g_task_get_source_object (op->task);
    gsize length = 0, cluster_length = 0;
    const guint8 *body = g_bytes_get_data (bytes, &length);
    const guint8 *cluster = NULL;
    if (body && length && length <= 4 * 1024 * 1024) {
      if (!pb_find_bytes_field (body, length, CS_CLUSTERUPDATE_CLUSTER,
                                &cluster, &cluster_length)) {
        cluster = body;
        cluster_length = length;
      }
      dealer_handle_cluster (cluster, cluster_length);
    }
    GPtrArray *devices = spotifygtk_native_session_dup_connect_devices (self);
    if (devices)
      g_task_return_pointer (op->task, devices, (GDestroyNotify) g_ptr_array_unref);
    else
      g_task_return_new_error (op->task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                               "Spotify did not return available Connect devices. Try Refresh.");
  }
  connect_api_op_free (op);
}

static gboolean
start_connect_api (gpointer data)
{
  ConnectApiOp *op = data;
  SpotifyNativeSession *self = g_task_get_source_object (op->task);
  if (!connect_api_current (op)) {
    connect_api_op_free (op);
    return G_SOURCE_REMOVE;
  }
  g_mutex_lock (&self->lock);
  gboolean ready = self->state == SPOTIFYGTK_SESSION_READY;
  gint64 expiry = self->bearer_expires_at;
  g_mutex_unlock (&self->lock);
  if (!ready || dealer_session != self || !dealer_conn_id) {
    g_task_return_new_error (op->task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                             "Spotify Connect is still connecting. Try Refresh shortly.");
    connect_api_op_free (op);
    return G_SOURCE_REMOVE;
  }
  if (self->refreshing || (expiry > 0 &&
      g_get_monotonic_time () >= expiry - BEARER_REFRESH_MARGIN_US)) {
    if (++op->refresh_waits > 80) {
      g_task_return_new_error (op->task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                               "Spotify authorization is taking too long. Try Refresh.");
      connect_api_op_free (op);
      return G_SOURCE_REMOVE;
    }
    if (!self->refreshing) start_bearer_refresh (self);
    GSource *retry = g_timeout_source_new (250);
    g_source_set_callback (retry, start_connect_api, op, NULL);
    g_source_attach (retry, self->context);
    g_source_unref (retry);
    return G_SOURCE_REMOVE;
  }

  g_autofree gchar *sender = g_uri_escape_string (self->device_id, NULL, FALSE);
  g_autofree gchar *target = op->device_id
    ? g_uri_escape_string (op->device_id, NULL, FALSE) : NULL;
  g_autofree gchar *url = op->kind == CONNECT_API_LIST_DEVICES
    ? g_strdup_printf ("https://gae2-spclient.spotify.com/connect-state/v1/devices/%s", sender)
    : g_strdup_printf ("https://gae2-spclient.spotify.com/connect-state/v1/connect/transfer/from/%s/to/%s",
                       sender, target);
  if (op->kind == CONNECT_API_COMMAND) {
    g_clear_pointer (&url, g_free);
    url = g_strdup_printf ("https://gae2-spclient.spotify.com/connect-state/v1/%s/from/%s/to/%s",
      g_strcmp0 (op->endpoint, "set_volume") == 0 ? "connect/volume" : "player/command", sender, target);
  }
  op->message = soup_message_new (
    op->kind == CONNECT_API_LIST_DEVICES ? SOUP_METHOD_PUT : SOUP_METHOD_POST, url);
  SoupMessageHeaders *headers = soup_message_get_request_headers (op->message);
  g_autofree gchar *authorization = g_strdup_printf ("Bearer %s", dealer_bearer);
  soup_message_headers_replace (headers, "Authorization", authorization);
  if (self->client_token)
    soup_message_headers_replace (headers, "Client-Token", self->client_token);
  if (op->kind == CONNECT_API_LIST_DEVICES) {
    soup_message_headers_replace (headers, "X-Spotify-Connection-Id", dealer_conn_id);
    g_autoptr(GBytes) state = connect_build_put_state (
      self->device_id, "SpotifyGTK", NATIVE_AUTH_CLIENT_ID);
    soup_message_set_request_body_from_bytes (op->message, "application/protobuf", state);
  } else {
    g_autoptr(GPtrArray) devices = spotifygtk_native_session_dup_connect_devices (self);
    gboolean allowed = FALSE;
    for (guint i = 0; devices && i < devices->len; i++) {
      SpotifyNativeConnectDevice *device = g_ptr_array_index (devices, i);
      if (g_strcmp0 (device->id, op->device_id) == 0 && !device->restricted)
        allowed = TRUE;
    }
    if (!allowed) {
      g_task_return_new_error (op->task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                               "This device is no longer available. Refresh the list.");
      connect_api_op_free (op);
      return G_SOURCE_REMOVE;
    }
    if (op->kind == CONNECT_API_COMMAND) {
      g_autoptr(JsonBuilder) builder = json_builder_new ();
      json_builder_begin_object (builder);
      if (g_strcmp0 (op->endpoint, "set_volume") == 0) {
        json_builder_set_member_name (builder, "volume");
        json_builder_add_int_value (builder, CLAMP (op->value, 0, 100) * 65535 / 100);
      } else {
        json_builder_set_member_name (builder, "command");
        json_builder_begin_object (builder);
        json_builder_set_member_name (builder, "endpoint");
        json_builder_add_string_value (builder, op->endpoint);
        if (op->value >= 0) {
          json_builder_set_member_name (builder, "value");
          if (g_str_has_prefix (op->endpoint, "set_"))
            json_builder_add_boolean_value (builder, op->value != 0);
          else json_builder_add_int_value (builder, op->value);
        }
        if (op->track_uri) {
          json_builder_set_member_name (builder, "context");
          json_builder_begin_object (builder);
          json_builder_set_member_name (builder, "uri");
          json_builder_add_string_value (builder, op->track_uri);
          json_builder_end_object (builder);
          json_builder_set_member_name (builder, "options");
          json_builder_begin_object (builder);
          json_builder_set_member_name (builder, "skip_to");
          json_builder_begin_object (builder);
          json_builder_set_member_name (builder, "track_uri");
          json_builder_add_string_value (builder, op->track_uri);
          json_builder_end_object (builder);
          json_builder_end_object (builder);
        }
        json_builder_end_object (builder);
      }
      json_builder_end_object (builder);
      g_autoptr(JsonNode) node = json_builder_get_root (builder);
      g_autofree gchar *json = json_to_string (node, FALSE);
      g_autoptr(GBytes) bytes = g_bytes_new (json, strlen (json));
      soup_message_set_request_body_from_bytes (op->message, "application/json", bytes);
    }
  }
  op->http_session = soup_session_new_with_options ("timeout", 15u, NULL);
  spotifygtk_soup_session_configure_tls (op->http_session);
  soup_session_send_and_read_async (op->http_session, op->message,
    G_PRIORITY_DEFAULT, g_task_get_cancellable (op->task), connect_api_complete, op);
  return G_SOURCE_REMOVE;
}

static void
connect_api_start (SpotifyNativeSession *self, ConnectApiKind kind,
                   const gchar *device_id, GCancellable *cancel,
                   GAsyncReadyCallback callback, gpointer data, gpointer tag)
{
  GTask *task = g_task_new (self, cancel, callback, data);
  g_task_set_source_tag (task, tag);
  if (!self->context || g_atomic_int_get (&self->signed_out)) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                             "Sign in to Spotify to use Connect devices");
    g_object_unref (task);
    return;
  }
  ConnectApiOp *op = g_new0 (ConnectApiOp, 1);
  op->task = task;
  op->kind = kind;
  op->device_id = g_strdup (device_id);
  op->auth_generation = g_atomic_int_get (&self->auth_generation);
  g_main_context_invoke (self->context, start_connect_api, op);
}

void
spotifygtk_native_session_get_connect_devices (
  SpotifyNativeSession *self, GCancellable *cancel,
  GAsyncReadyCallback callback, gpointer data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));
  connect_api_start (self, CONNECT_API_LIST_DEVICES, NULL, cancel, callback, data,
                     spotifygtk_native_session_get_connect_devices);
}

GPtrArray *
spotifygtk_native_session_get_connect_devices_finish (
  SpotifyNativeSession *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

void
spotifygtk_native_session_transfer_to_device (
  SpotifyNativeSession *self, const gchar *device_id, GCancellable *cancel,
  GAsyncReadyCallback callback, gpointer data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));
  g_return_if_fail (device_id && *device_id && strlen (device_id) <= 256);
  connect_api_start (self, CONNECT_API_TRANSFER_DEVICE, device_id, cancel, callback, data,
                     spotifygtk_native_session_transfer_to_device);
}

gboolean
spotifygtk_native_session_transfer_to_device_finish (
  SpotifyNativeSession *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

void
spotifygtk_native_session_control_device (SpotifyNativeSession *self,
  const gchar *endpoint, gint64 value, const gchar *track_uri,
  GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));
  GTask *task = g_task_new (self, cancel, callback, data);
  SpotifyNativeConnectPlayback *state = spotifygtk_native_session_dup_connect_playback (self);
  if (!state || !state->remote || !state->device_id || !self->context) {
    spotifygtk_native_connect_playback_free (state);
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED, "No remote playback device is active.");
    g_object_unref (task);
    return;
  }
  ConnectApiOp *op = g_new0 (ConnectApiOp, 1);
  op->task = task;
  op->kind = CONNECT_API_COMMAND;
  op->device_id = g_strdup (state->device_id);
  op->endpoint = g_strdup (endpoint);
  op->value = value;
  op->track_uri = g_strdup (track_uri);
  op->auth_generation = g_atomic_int_get (&self->auth_generation);
  spotifygtk_native_connect_playback_free (state);
  g_main_context_invoke (self->context, start_connect_api, op);
}

gboolean
spotifygtk_native_session_control_device_finish (SpotifyNativeSession *self,
  GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

static gpointer
session_thread (gpointer user_data)
{
  SpotifyNativeSession *self = user_data;
  gint initial_generation = g_atomic_int_get (&self->auth_generation);

  g_main_context_push_thread_default (self->context);

  gboolean acquired = acquire_login_token (self);
  if (initial_generation != g_atomic_int_get (&self->auth_generation) ||
      g_atomic_int_get (&self->signed_out)) {
    g_clear_pointer (&self->login_token, g_free);
  } else if (!acquired) {
    fail_auth (self, "could not obtain an access token for AP login");
  } else {
    g_main_context_invoke (self->context, begin_signin, self);
  }

  /* Keep the worker context alive after a failed first attempt. Browser
   * approval on a retry can then use reconnect() without a process restart. */

  /* Publish the loop under the lock and re-check `stopping` in the same
   * critical section. Without this, dispose() can run between "loop is
   * still NULL, nothing to quit" and this thread entering g_main_loop_run,
   * and then g_thread_join blocks forever on a loop nobody will ever quit. */
  g_mutex_lock (&self->lock);
  if (self->stopping) {
    g_mutex_unlock (&self->lock);
    g_main_context_pop_thread_default (self->context);
    return NULL;
  }
  self->loop = g_main_loop_new (self->context, FALSE);
  GMainLoop *loop = g_main_loop_ref (self->loop);
  g_mutex_unlock (&self->lock);

  g_main_loop_run (loop);
  g_main_loop_unref (loop);

  dealer_shutdown (self);

  g_main_context_pop_thread_default (self->context);
  return NULL;
}

/*
 * Re-sign-in after a drop, with a token good at the time of use.
 *
 * Not begin_signin() directly. That reuses login_token, which was fetched when
 * the session started and is good for an hour; a session outlives that easily,
 * so a reconnect an hour in presented an expired token and the AP answered
 * BadCredentials -- which surfaced as being signed out at random, triggered by
 * whatever first needed Mercury.
 */
static gboolean
resignin (gpointer user_data)
{
  SpotifyNativeSession *self = user_data;
  gint generation = g_atomic_int_get (&self->auth_generation);

  if (!acquire_login_token (self)) {
    if (generation == g_atomic_int_get (&self->auth_generation) &&
        !g_atomic_int_get (&self->signed_out))
      fail_auth (self, "could not refresh the access token to reconnect");
    return G_SOURCE_REMOVE;
  }
  if (generation != g_atomic_int_get (&self->auth_generation) ||
      g_atomic_int_get (&self->signed_out)) {
    g_clear_pointer (&self->login_token, g_free);
    return G_SOURCE_REMOVE;
  }
  return begin_signin (self);
}

/*
 * Tear the connection down and start it again.
 *
 * The session had no path back from a dropped AP link: start() returns early
 * once a thread exists, so calling it again did nothing. Mercury is dropped
 * with the connection because it rides on it and would otherwise keep sending
 * into a closed socket.
 */
static gboolean
reconnect_on_worker (gpointer user_data)
{
  SpotifyNativeSession *self = user_data;
  if (g_atomic_int_get (&self->signed_out))
    return G_SOURCE_REMOVE;
  g_atomic_int_inc (&self->auth_generation);
  if (g_cancellable_is_cancelled (self->cancellable)) {
    g_clear_object (&self->cancellable);
    self->cancellable = g_cancellable_new ();
  }

  g_autoptr(NativeAuth) credentials = native_auth_new ();
  if (!native_auth_has_credentials (credentials)) {
    set_state (self, SPOTIFYGTK_SESSION_IDLE, "Signed out");
    return G_SOURCE_REMOVE;
  }

  g_mutex_lock (&self->lock);
  SpotifyMercury *mercury = g_steal_pointer (&self->mercury);
  g_mutex_unlock (&self->lock);
  if (mercury) {
    /* UI work may still hold this borrowed object, which is why it remains in
     * retired_mercury.  Disconnect only its health signal: request callbacks
     * already queued to GTK must still deliver their 408 so pages clear their
     * loading markers.  Cancelling all callbacks here stranded Library in an
     * in-flight state and prevented its retry after reconnect. */
    g_signal_handlers_disconnect_by_data (mercury, self);
    if (!self->retired_mercury)
      self->retired_mercury = g_ptr_array_new_with_free_func (g_object_unref);
    g_ptr_array_add (self->retired_mercury, mercury);
  }
  g_clear_object (&self->ap);

  /* Anything queued behind a load that will never finish. */
  collection_drain_waiters (self, NULL, "the connection was lost");

  return resignin (self);
}

void
spotifygtk_native_session_reconnect (SpotifyNativeSession *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));

  if (!self->context)
    return;

  g_atomic_int_set (&self->signed_out, FALSE);
  g_atomic_int_inc (&self->auth_generation);
  set_state (self, SPOTIFYGTK_SESSION_CONNECTING, "Connecting to Spotify…");

  g_main_context_invoke_full (self->context, G_PRIORITY_DEFAULT,
                              reconnect_on_worker, g_object_ref (self),
                              g_object_unref);
}

static gboolean
disconnect_on_worker (gpointer user_data)
{
  SpotifyNativeSession *self = user_data;
  self->reconnect_pending = FALSE;
  g_cancellable_cancel (self->cancellable);
  dealer_shutdown (self);
  g_mutex_lock (&self->lock);
  SpotifyMercury *mercury = g_steal_pointer (&self->mercury);
  g_mutex_unlock (&self->lock);
  if (mercury) {
    g_signal_handlers_disconnect_by_data (mercury, self);
    if (!self->retired_mercury)
      self->retired_mercury = g_ptr_array_new_with_free_func (g_object_unref);
    g_ptr_array_add (self->retired_mercury, mercury);
  }
  g_clear_object (&self->ap);
  g_clear_object (&self->client_token_client);
  g_clear_object (&self->login5_client);
  g_clear_object (&self->spclient);
  g_clear_pointer (&self->login_token, g_free);
  g_mutex_lock (&self->lock);
  g_clear_pointer (&self->bearer_token, g_free);
  g_clear_pointer (&self->client_token, g_free);
  g_clear_pointer (&self->username, g_free);
  self->bearer_expires_at = 0;
  g_mutex_unlock (&self->lock);
  self->refreshing = FALSE;
  flush_pending_ops (self, FALSE);
  collection_drain_waiters (self, NULL, "signed out");
  set_state (self, SPOTIFYGTK_SESSION_IDLE, "Signed out");
  return G_SOURCE_REMOVE;
}

void
spotifygtk_native_session_disconnect (SpotifyNativeSession *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));
  g_atomic_int_set (&self->signed_out, TRUE);
  g_atomic_int_inc (&self->auth_generation);
  if (self->context)
    g_main_context_invoke_full (self->context, G_PRIORITY_HIGH,
                                disconnect_on_worker, g_object_ref (self),
                                g_object_unref);
}

typedef struct {
  SpotifyNativeSession *session;
  gchar                *track_uri;
  gchar                *context_uri;
  gint64                position_ms;
  gboolean              playing;
  guint                 shuffle_mode;
} ConnectPlaybackReport;

static gboolean
report_playback_on_worker (gpointer user_data)
{
  ConnectPlaybackReport *report = user_data;

  /* A queued report from an old session must not overwrite a replacement
   * session's process-wide dealer state. */
  if (dealer_session == report->session &&
      !g_atomic_int_get (&report->session->remote_playback)) {
    g_free (connect_now_uri);
    connect_now_uri = g_strdup (report->track_uri);
    if (report->context_uri && *report->context_uri) {
      g_free (connect_now_context);
      connect_now_context = g_strdup (report->context_uri);
    }
    connect_now_position_ms = report->position_ms;
    connect_now_position_observed_at_ms = g_get_monotonic_time () / 1000;
    connect_now_playing = report->playing;
    connect_now_shuffle_mode = MIN (report->shuffle_mode, 2);

    /* Starting playback here must promote this device too. Previously only a
     * remote transfer set is_active, so locally played audio was advertised
     * while the returned cluster still said active=(none); official clients
     * could list the device but could not control what was actually playing. */
    if (report->track_uri && *report->track_uri) {
      if (!connect_claim_active)
        connect_active_since = g_get_real_time () / 1000;
      connect_claim_active = TRUE;
    } else {
      connect_claim_active = FALSE;
      connect_active_since = 0;
      g_clear_pointer (&connect_ack_device, g_free);
      connect_ack_msg_id = 0;
    }

    /* A controller that just handed playback over is waiting to see this
     * state; do not defer it until the periodic keepalive. */
    if (dealer_bearer && dealer_conn_id)
      connect_put_state (dealer_bearer, dealer_conn_id);
  }

  return G_SOURCE_REMOVE;
}

static void
connect_playback_report_free (gpointer user_data)
{
  ConnectPlaybackReport *report = user_data;
  g_clear_object (&report->session);
  g_free (report->track_uri);
  g_free (report->context_uri);
  g_free (report);
}

void
spotifygtk_native_session_report_playback (SpotifyNativeSession *self,
                                           const gchar *track_uri,
                                           const gchar *context_uri,
                                           gint64 position_ms,
                                           gboolean playing,
                                           guint shuffle_mode)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));

  ConnectPlaybackReport *report = g_new0 (ConnectPlaybackReport, 1);
  report->session = g_object_ref (self);
  report->track_uri = g_strdup (track_uri);
  report->context_uri = g_strdup (context_uri);
  report->position_ms = position_ms;
  report->playing = playing;
  report->shuffle_mode = shuffle_mode;

  if (self->context)
    g_main_context_invoke_full (self->context, G_PRIORITY_DEFAULT,
                                report_playback_on_worker, report,
                                connect_playback_report_free);
  else
    connect_playback_report_free (report);
}

void
spotifygtk_native_session_start (SpotifyNativeSession *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));

  if (self->thread) {
    /* Logout leaves the worker alive, but cancels its transport and returns
     * the session to IDLE. A worker existing is not evidence of a usable
     * login: browser approval must re-read the new credentials and replace
     * the cancelled transport through the normal reconnect path. */
    SpotifyNativeSessionState state = spotifygtk_native_session_get_state (self);
    if (g_atomic_int_get (&self->signed_out) ||
        state == SPOTIFYGTK_SESSION_IDLE ||
        state == SPOTIFYGTK_SESSION_FAILED)
      spotifygtk_native_session_reconnect (self);
    return;
  }

  g_atomic_int_set (&self->signed_out, FALSE);

  set_state (self, SPOTIFYGTK_SESSION_CONNECTING, "Connecting to Spotify…");

  self->context = g_main_context_new ();
  self->thread  = g_thread_new ("spotify-session", session_thread, self);
}

/* ── Catalog: context resolve + batched metadata ─────────────────────────── */

struct _LoadTracksOp {
  SpotifyNativeSession *session;   /* not owned; the GTask holds the ref */
  GTask                *task;
  gchar                *context_uri;
  guint                 max_tracks;

  /* Paging state. A context resolve hands back every track URI at once, but a
   * metadata request for all of them is refused outright once the list is big
   * enough (4773 rejected, 2000 accepted). So the URIs are kept here and walked
   * in SPOTIFYGTK_SESSION_MAX_BATCH-sized requests, accumulating into `out`. */
  GPtrArray            *uris;      /* gchar*, owned; the full list */
  guint                 next_uri;  /* start index of the request in flight */
  GPtrArray            *out;       /* SpotifyNativeTrack*, owned; accumulated */
  gint64                started_us;
  gint64                context_resolved_us;
  guint                 cache_epoch;
  gboolean              partial;
};

static gchar *tracks_cache_key (const gchar *uri, guint limit)
{
  return spotifygtk_catalog_context_key (uri, limit);
}

static gboolean cacheable_context (const gchar *uri)
{
  return uri && (g_str_has_prefix (uri, "spotify:playlist:") ||
                 g_str_has_prefix (uri, "spotify:artist:"));
}

static void
load_op_free (LoadTracksOp *op)
{
  g_free (op->context_uri);
  g_clear_pointer (&op->uris, g_ptr_array_unref);
  g_clear_pointer (&op->out, g_ptr_array_unref);
  g_free (op);
}

/*
 * Finish everyone who joined the in-flight collection load, and clear the
 * marker that made them join.
 *
 * Every completion path for a collection load has to come through here. The
 * empty-context path did not, so a collection that resolved to zero tracks
 * left collection_inflight_uri set with nobody left to clear it: from then on
 * every load of that URI joined a queue that could never be satisfied, the
 * tasks piled up unreturned, and the page they belonged to waited forever.
 *
 * `tracks` NULL means failure and `message` says why; otherwise each waiter
 * gets its own copy, since callers own what they receive and some sort it in
 * place.
 */
static void
collection_drain_waiters (SpotifyNativeSession *self, GPtrArray *tracks,
                          const gchar *message)
{
  g_clear_pointer (&self->collection_inflight_uri, g_free);
  self->collection_owner = NULL;

  GList *waiters = self->collection_waiters;
  self->collection_waiters = NULL;
  if (!waiters)
    return;

  for (GList *l = waiters; l; l = l->next) {
    GTask *waiting = l->data;
    if (tracks) {
      GPtrArray *copy = g_ptr_array_new_with_free_func (
        (GDestroyNotify) spotifygtk_native_track_free);
      for (guint i = 0; i < tracks->len; i++)
        g_ptr_array_add (copy, spotifygtk_native_track_copy (
          g_ptr_array_index (tracks, i)));
      g_task_return_pointer (waiting, copy, (GDestroyNotify) g_ptr_array_unref);
    } else {
      g_task_return_new_error (waiting, G_IO_ERROR, G_IO_ERROR_FAILED, "%s",
                               message ? message : "collection load failed");
    }
    g_object_unref (waiting);
  }

  g_message ("session: satisfied %u joined collection request(s) from the "
             "same load", g_list_length (waiters));
  g_list_free (waiters);
}

/* The URI alone cannot identify the load: reconnect may start another load
 * of the same URI before an old HTTP callback arrives. Non-collection requests
 * also use these callbacks and must never drain a collection's waiters. */
static gboolean
load_op_owns_collection (LoadTracksOp *op)
{
  return op->session->collection_owner == op;
}

static void
load_op_fail (LoadTracksOp *op, GError *error)
{
  if (load_op_owns_collection (op)) {
    g_message ("session: collection load failed (%s); releasing waiting requests",
               error->message);
    collection_drain_waiters (op->session, NULL, error->message);
  }
  g_task_return_error (op->task, error);
  g_object_unref (op->task);
  load_op_free (op);
}

/* Hand the accumulated tracks back and finish the task. */
static void
load_op_finish (LoadTracksOp *op)
{
  GPtrArray *out = g_steal_pointer (&op->out);
  if (cacheable_context (op->context_uri) && !op->partial &&
      !g_task_get_completed (op->task) &&
      !g_cancellable_is_cancelled (g_task_get_cancellable (op->task))) {
    g_autofree gchar *key = tracks_cache_key (op->context_uri, op->max_tracks);
    g_autoptr(GBytes) bytes = spotifygtk_catalog_tracks_pack (out);
    spotifygtk_catalog_cache_put (key, bytes, op->cache_epoch);
  }

  SPOTIFYGTK_DEBUG ("catalog %s: complete in %.1f ms (context %.1f ms, metadata %.1f ms, %u tracks)",
    op->context_uri ? op->context_uri : "<ordered uris>",
    (g_get_monotonic_time () - op->started_us) / 1000.0,
    op->context_resolved_us > 0
      ? (op->context_resolved_us - op->started_us) / 1000.0 : 0.0,
    op->context_resolved_us > 0
      ? (g_get_monotonic_time () - op->context_resolved_us) / 1000.0
      : (g_get_monotonic_time () - op->started_us) / 1000.0,
    out ? out->len : 0);

  /* Keep collection loads for the other pages that will ask for the same URI.
   * Only the collection: everything else is per-view. */
  if (out && load_op_owns_collection (op)) {
    SpotifyNativeSession *self = op->session;
    g_clear_pointer (&self->collection_cache, g_ptr_array_unref);
    g_free (self->collection_cache_uri);

    self->collection_cache_uri = g_strdup (op->context_uri);
    self->collection_cache = g_ptr_array_new_with_free_func (
      (GDestroyNotify) spotifygtk_native_track_free);
    for (guint i = 0; i < out->len; i++)
      g_ptr_array_add (self->collection_cache,
                       spotifygtk_native_track_copy (g_ptr_array_index (out, i)));

  }

  /*
   * Outside the cache block on purpose: a collection load that returned
   * nothing still has to release whoever joined it. Only its owning operation
   * may do that; an old response must not settle a replacement load.
   */
  if (load_op_owns_collection (op))
    collection_drain_waiters (op->session, out, NULL);

  g_task_return_pointer (op->task, out, (GDestroyNotify) g_ptr_array_unref);
  g_object_unref (op->task);
  load_op_free (op);
}

static void request_next_page (LoadTracksOp *op);

static void
on_batch_metadata (const SpclientTrackInfo *tracks, guint n_tracks,
                   GError *error, gpointer user_data)
{
  LoadTracksOp *op = user_data;

  if (error || !tracks) {
    /* A page that fails after earlier ones succeeded still leaves something
     * worth showing, and a partial collection beats an error page -- so only
     * fail the whole load when nothing at all was gathered. */
    if (op->out && op->out->len > 0) {
      op->partial = TRUE;
      g_warning ("session: metadata page starting at %u failed (%s); returning "
                 "the %u track(s) already loaded",
                 op->next_uri, error ? error->message : "no tracks returned",
                 op->out->len);
      load_op_finish (op);
      return;
    }
    load_op_fail (op, g_error_new (G_IO_ERROR, G_IO_ERROR_FAILED,
      "could not load track metadata: %s",
      error ? error->message : "no tracks returned"));
    return;
  }

  GPtrArray *out = op->out;

  /*
   * Emit in the order the URIs were *requested*, not the order they came back.
   *
   * The server is explicitly allowed to reorder or omit entries -- which is why
   * SpclientTrackInfo carries entity_uri rather than relying on position -- and
   * appending in response order silently threw the context's own ordering away.
   * On an album that is not cosmetic: the running order is part of the record,
   * and artists who cross-fade between tracks (Hybrid's "Disappear Here", say)
   * had their sequencing scrambled.
   *
   * Index this page by URI, then walk the request slice and place each track
   * where it belongs. A URI the server did not return is simply skipped.
   */
  g_autoptr(GHashTable) by_uri = g_hash_table_new (g_str_hash, g_str_equal);
  for (guint i = 0; i < n_tracks; i++) {
    if (tracks[i].entity_uri)
      g_hash_table_insert (by_uri, tracks[i].entity_uri, (gpointer) &tracks[i]);
  }

  guint page_len = MIN (op->uris->len - op->next_uri, SPOTIFYGTK_SESSION_MAX_BATCH);
  for (guint i = 0; i < page_len; i++) {
    const gchar *want = g_ptr_array_index (op->uris, op->next_uri + i);
    const SpclientTrackInfo *info = g_hash_table_lookup (by_uri, want);
    if (!info)
      continue;   /* server omitted this one; leave a gap rather than a hole */

    SpotifyNativeTrack *track = g_new0 (SpotifyNativeTrack, 1);

    track->uri         = g_strdup (info->entity_uri);
    track->name        = g_strdup (info->meta.name);
    track->artists     = g_strdup (info->meta.artist_names);
    track->album       = g_strdup (info->meta.album_name);
    track->duration_ms = info->meta.duration_ms;
    track->is_explicit = info->meta.is_explicit;
    track->cover_id    = g_strdup (info->meta.cover_id);
    track->cover_id_small = g_strdup (info->meta.cover_id_small);
    track->album_uri   = g_strdup (info->meta.album_uri);
    track->artist_uri  = g_strdup (info->meta.artist_uri);
    track->artist_credits = info->meta.artist_credits ? g_variant_ref (info->meta.artist_credits) : NULL;
    track->release_year = info->meta.release_year;

    g_ptr_array_add (out, track);
  }

  /* Advance by the page asked for, not by what came back -- otherwise an
   * omitted track would shift every later page and lose the tail. */
  op->next_uri += page_len;
  request_next_page (op);
}

/*
 * Request metadata for the next chunk, or finish if the list is exhausted.
 *
 * Sequential rather than parallel on purpose: the requests share one bearer and
 * one spclient, and a collection is three or four chunks at most, so overlapping
 * them buys little and makes cancellation and partial failure much harder to
 * reason about.
 */
static void
request_next_page (LoadTracksOp *op)
{
  if (g_cancellable_is_cancelled (g_task_get_cancellable (op->task))) {
    load_op_fail (op, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                          "collection load cancelled"));
    return;
  }
  if (!op->uris || op->next_uri >= op->uris->len) {
    load_op_finish (op);
    return;
  }

  guint remaining = op->uris->len - op->next_uri;
  guint n         = MIN (remaining, SPOTIFYGTK_SESSION_MAX_BATCH);

  g_mutex_lock (&op->session->lock);
  g_autofree gchar *bearer = g_strdup (op->session->bearer_token);
  g_autofree gchar *ctoken = g_strdup (op->session->client_token);
  g_mutex_unlock (&op->session->lock);

  if (op->uris->len > SPOTIFYGTK_SESSION_MAX_BATCH)
    g_message ("session: metadata page %u-%u of %u",
               op->next_uri, op->next_uri + n, op->uris->len);

  /* The chunk is a pointer slice into the existing array -- the URI strings are
   * borrowed for the duration of the call, not copied. */
  spotifygtk_spclient_get_tracks_metadata (op->session->spclient,
                                           (const gchar *const *) &op->uris->pdata[op->next_uri],
                                           n, bearer, ctoken,
                                           on_batch_metadata, op);
}

static void
on_context_resolved (JsonNode *context, GError *error, gpointer user_data)
{
  LoadTracksOp *op = user_data;

  op->context_resolved_us = g_get_monotonic_time ();
  SPOTIFYGTK_DEBUG ("catalog %s: context resolved in %.1f ms",
    op->context_uri, (op->context_resolved_us - op->started_us) / 1000.0);

  if (error || !context) {
    load_op_fail (op, g_error_new (G_IO_ERROR, G_IO_ERROR_FAILED,
      "could not resolve context: %s",
      error ? error->message : "no data returned"));
    return;
  }

  /* Context → flat list of track URIs. ContextTrack carries only `uri`,
   * so this is all there is to extract; display metadata is the second
   * request below. */
  GPtrArray *uris = g_ptr_array_new_with_free_func (g_free);

  if (JSON_NODE_HOLDS_OBJECT (context)) {
    JsonObject *root = json_node_get_object (context);
    if (json_object_has_member (root, "pages")) {
      JsonArray *pages = json_object_get_array_member (root, "pages");
      for (guint p = 0; pages && p < json_array_get_length (pages); p++) {
        JsonObject *page = json_array_get_object_element (pages, p);
        if (!page || !json_object_has_member (page, "tracks"))
          continue;

        JsonArray *tracks = json_object_get_array_member (page, "tracks");
        for (guint t = 0; tracks && t < json_array_get_length (tracks); t++) {
          JsonObject *entry = json_array_get_object_element (tracks, t);
          if (!entry || !json_object_has_member (entry, "uri"))
            continue;
          if (uris->len >= op->max_tracks)
            break;
          g_ptr_array_add (uris, g_strdup (json_object_get_string_member (entry, "uri")));
        }
        if (uris->len >= op->max_tracks)
          break;
      }
    }
  }

  json_node_unref (context);

  if (uris->len == 0) {
    /* An empty context is a legitimate answer (no search results, empty
     * playlist), so return an empty array rather than an error and let the
     * UI say "nothing here". */
    g_ptr_array_unref (uris);
    GPtrArray *empty = g_ptr_array_new_with_free_func (
      (GDestroyNotify) spotifygtk_native_track_free);

    /* An empty collection is still a completed collection load. Skipping this
     * is what wedged the marker and stranded every later request. */
    if (load_op_owns_collection (op))
      collection_drain_waiters (op->session, empty, NULL);

    g_task_return_pointer (op->task, empty, (GDestroyNotify) g_ptr_array_unref);
    g_object_unref (op->task);
    load_op_free (op);
    return;
  }

  /* Hand the list to the op and walk it a page at a time. No NULL terminator:
   * get_tracks_metadata() takes an explicit count, which is what lets a page be
   * a plain pointer slice into this array rather than a copy. */
  op->uris     = uris;
  op->next_uri = 0;
  op->out      = g_ptr_array_new_with_free_func (
                   (GDestroyNotify) spotifygtk_native_track_free);

  request_next_page (op);
}

/* Issue the context-resolve for an op whose bearer is known good. */
static void
run_load_op (LoadTracksOp *op)
{
  SpotifyNativeSession *self = op->session;

  /* A Connect transfer already contains the authoritative context sequence,
   * including Smart Shuffle recommendations. Resolving the context URI again
   * would replace it with the plain playlist and silently lose those tracks. */
  if (op->uris) {
    op->out = g_ptr_array_new_with_free_func (
      (GDestroyNotify) spotifygtk_native_track_free);
    op->next_uri = 0;
    request_next_page (op);
    return;
  }

  g_mutex_lock (&self->lock);
  g_autofree gchar *bearer = g_strdup (self->bearer_token);
  g_autofree gchar *ctoken = g_strdup (self->client_token);
  g_mutex_unlock (&self->lock);

  spotifygtk_spclient_get_context (self->spclient, op->context_uri,
                                   bearer, ctoken,
                                   on_context_resolved, op);
}

/* Called when a refresh settles: run everything that was waiting, or fail it
 * all if the refresh could not produce a usable bearer. */
static void
flush_pending_ops (SpotifyNativeSession *self, gboolean refresh_ok)
{
  GList *images = g_steal_pointer (&self->pending_playlist_images);
  for (GList *l = images; l; l = l->next) {
    GTask *task = l->data;
    if (refresh_ok) start_playlist_image (task);
    else {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Playlist image credentials could not be renewed.");
      g_object_unref (task);
    }
  }
  g_list_free (images);
  GList *home = self->pending_home;
  self->pending_home = NULL;
  for (GList *l = home; l; l = l->next) {
    GTask *task = l->data;
    if (refresh_ok) start_home_catalog (task);
    else {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED,
                               "Home credentials could not be renewed");
      g_object_unref (task);
    }
  }
  g_list_free (home);
  GList *ops = self->pending_ops;
  self->pending_ops = NULL;

  for (GList *l = ops; l; l = l->next) {
    LoadTracksOp *op = l->data;

    if (refresh_ok) {
      run_load_op (op);
    } else {
      load_op_fail (op, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED,
        "session credentials expired and could not be renewed"));
    }
  }

  g_list_free (ops);
}

static gboolean
start_load_tracks (gpointer user_data)
{
  LoadTracksOp *op = user_data;
  SpotifyNativeSession *self = op->session;
  op->cache_epoch = spotifygtk_catalog_cache_epoch ();
  if (g_task_return_error_if_cancelled (op->task)) {
    g_object_unref (op->task);
    load_op_free (op);
    return G_SOURCE_REMOVE;
  }
  if (cacheable_context (op->context_uri)) {
    g_autofree gchar *key = tracks_cache_key (op->context_uri, op->max_tracks);
    g_autoptr(GBytes) bytes = spotifygtk_catalog_cache_get (key, 300);
    GPtrArray *tracks = spotifygtk_catalog_tracks_unpack (bytes);
    if (tracks) {
      g_task_return_pointer (op->task, tracks, (GDestroyNotify) g_ptr_array_unref);
      g_object_unref (op->task);
      load_op_free (op);
      return G_SOURCE_REMOVE;
    }
  }

  g_mutex_lock (&self->lock);
  gboolean ready = (self->state == SPOTIFYGTK_SESSION_READY);
  gint64   expires_at = self->bearer_expires_at;
  g_mutex_unlock (&self->lock);

  if (!ready || !self->spclient) {
    g_task_return_new_error (op->task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                             "session is not signed in yet");
    g_object_unref (op->task);
    load_op_free (op);
    return G_SOURCE_REMOVE;
  }

  /* Collection cache state is worker-owned. These checks used to happen in
   * the public API on GTK's thread while metadata callbacks replaced the same
   * pointers here, which left another allocator race in the crash path. */
  if (op->context_uri && strstr (op->context_uri, ":collection")) {
    if (self->collection_inflight_uri &&
        g_strcmp0 (op->context_uri, self->collection_inflight_uri) == 0) {
      g_message ("session: joining the collection load already in flight");
      self->collection_waiters = g_list_append (self->collection_waiters,
                                                 op->task);
      op->task = NULL; /* reference transferred to the waiter list */
      load_op_free (op);
      return G_SOURCE_REMOVE;
    }

    if (self->collection_cache && self->collection_cache_uri &&
        g_strcmp0 (op->context_uri, self->collection_cache_uri) == 0) {
      GPtrArray *copy = g_ptr_array_new_with_free_func (
        (GDestroyNotify) spotifygtk_native_track_free);
      for (guint i = 0; i < self->collection_cache->len; i++)
        g_ptr_array_add (copy, spotifygtk_native_track_copy (
          g_ptr_array_index (self->collection_cache, i)));
      g_message ("session: serving %u collection track(s) from cache",
                 copy->len);
      g_task_return_pointer (op->task, copy, (GDestroyNotify) g_ptr_array_unref);
      g_object_unref (op->task);
      load_op_free (op);
      return G_SOURCE_REMOVE;
    }

    g_free (self->collection_inflight_uri);
    self->collection_inflight_uri = g_strdup (op->context_uri);
    self->collection_owner = op;
  }

  /* Re-mint before use rather than after a 401: the failure mode otherwise
   * is a session that still says READY while every request is rejected. */
  gboolean stale = expires_at > 0 &&
                   g_get_monotonic_time () > expires_at - BEARER_REFRESH_MARGIN_US;

  if (stale || self->refreshing) {
    self->pending_ops = g_list_append (self->pending_ops, op);
    if (!self->refreshing)
      start_bearer_refresh (self);
    return G_SOURCE_REMOVE;
  }

  run_load_op (op);
  return G_SOURCE_REMOVE;
}

void
spotifygtk_native_session_load_tracks (SpotifyNativeSession *self,
                                       const gchar          *context_uri,
                                       guint                 max_tracks,
                                       GCancellable         *cancellable,
                                       GAsyncReadyCallback   callback,
                                       gpointer              user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));
  g_return_if_fail (context_uri != NULL);

  GTask *task = g_task_new (self, cancellable, callback, user_data);
  g_task_set_source_tag (task, spotifygtk_native_session_load_tracks);

  if (max_tracks == 0)
    max_tracks = SPOTIFYGTK_SESSION_DEFAULT_MAX_TRACKS;
  /* Clamped to the overall ceiling, not to one request's worth: anything larger
   * than a single batch is paged rather than truncated. */
  max_tracks = MIN (max_tracks, SPOTIFYGTK_SESSION_MAX_TRACKS);

  if (!self->context) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                             "session has not been started");
    g_object_unref (task);
    return;
  }

  LoadTracksOp *op = g_new0 (LoadTracksOp, 1);
  op->session     = self;
  op->task        = task;   /* ref transferred; holds a ref on `self` too */
  op->context_uri = g_strdup (context_uri);
  op->max_tracks  = max_tracks;
  op->started_us  = g_get_monotonic_time ();

  SPOTIFYGTK_DEBUG ("catalog %s: requested (limit %u)", context_uri, max_tracks);

  /* Hop to the worker: every spclient call must run on its context. */
  g_main_context_invoke (self->context, start_load_tracks, op);
}

void
spotifygtk_native_session_load_track_uris (SpotifyNativeSession *self,
                                           const gchar *const   *track_uris,
                                           guint                n_track_uris,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));
  g_return_if_fail (track_uris != NULL || n_track_uris == 0);

  GTask *task = g_task_new (self, cancellable, callback, user_data);
  g_task_set_source_tag (task, spotifygtk_native_session_load_track_uris);

  if (!self->context) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                             "session has not been started");
    g_object_unref (task);
    return;
  }

  LoadTracksOp *op = g_new0 (LoadTracksOp, 1);
  op->session = self;
  op->task = task;
  op->uris = g_ptr_array_new_with_free_func (g_free);
  guint count = MIN (n_track_uris, SPOTIFYGTK_SESSION_MAX_TRACKS);
  for (guint i = 0; i < count; i++)
    if (track_uris[i] && *track_uris[i])
      g_ptr_array_add (op->uris, g_strdup (track_uris[i]));

  g_main_context_invoke (self->context, start_load_tracks, op);
}


/* ── Discography ─────────────────────────────────────────────────────────── */

#define DISCO_ALBUM_BATCH 300   /* well under the batch ceiling probed for tracks */

void
spotifygtk_native_release_free (SpotifyNativeRelease *release)
{
  if (!release)
    return;
  g_free (release->uri);
  g_free (release->name);
  g_free (release->cover_id);
  g_free (release->search_terms);
  g_clear_pointer (&release->track_uris, g_ptr_array_unref);
  g_clear_pointer (&release->tracks, g_ptr_array_unref);
  g_free (release);
}

typedef struct {
  SpotifyNativeSession *session;
  GTask                *task;
  gchar                *artist_uri;

  GPtrArray            *releases;    /* SpotifyNativeRelease*, the result */
  GHashTable           *by_uri;      /* album uri -> SpotifyNativeRelease* (borrowed) */

  GPtrArray            *album_uris;  /* gchar* */
  guint                 next_album;

  GPtrArray            *track_uris;  /* gchar* */
  GHashTable           *track_owner; /* track uri -> SpotifyNativeRelease* (borrowed) */
  guint                 next_track;
  guint                 cache_epoch;
} DiscoOp;

static void disco_request_albums (DiscoOp *op);
static void disco_request_tracks (DiscoOp *op);

static void
disco_op_free (DiscoOp *op)
{
  if (!op)
    return;
  g_free (op->artist_uri);
  g_clear_pointer (&op->releases, g_ptr_array_unref);
  g_clear_pointer (&op->by_uri, g_hash_table_unref);
  g_clear_pointer (&op->album_uris, g_ptr_array_unref);
  g_clear_pointer (&op->track_uris, g_ptr_array_unref);
  g_clear_pointer (&op->track_owner, g_hash_table_unref);
  g_free (op);
}

static void
disco_fail (DiscoOp *op, const gchar *what, GError *error)
{
  g_task_return_new_error (op->task, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "could not load the discography (%s): %s", what,
                           error ? error->message : "no data returned");
  g_object_unref (op->task);
  disco_op_free (op);
}

static void
disco_finish (DiscoOp *op)
{
  if (!g_cancellable_is_cancelled (g_task_get_cancellable (op->task))) {
    g_autofree gchar *key = g_strconcat ("discography:", op->artist_uri, NULL);
    g_autoptr(GBytes) bytes = spotifygtk_catalog_releases_pack (op->releases);
    spotifygtk_catalog_cache_put (key, bytes, op->cache_epoch);
  }
  g_task_return_pointer (op->task, g_steal_pointer (&op->releases),
                         (GDestroyNotify) g_ptr_array_unref);
  g_object_unref (op->task);
  disco_op_free (op);
}

/* Third leg: names and durations for the track URIs the albums listed. */
static void
on_disco_tracks (const SpclientTrackInfo *tracks, guint n_tracks,
                 GError *error, gpointer user_data)
{
  DiscoOp *op = user_data;

  if (error) {
    disco_fail (op, "track metadata", error);
    return;
  }

  g_autoptr(GHashTable) by_uri = g_hash_table_new (g_str_hash, g_str_equal);
  for (guint i = 0; i < n_tracks; i++) {
    if (tracks[i].entity_uri)
      g_hash_table_insert (by_uri, tracks[i].entity_uri, (gpointer) &tracks[i]);
  }

  /* Walk the slice that was *requested*, so each release keeps its running
   * order -- the same reason the context loader does it this way. */
  guint page = MIN (op->track_uris->len - op->next_track, SPOTIFYGTK_SESSION_MAX_BATCH);
  for (guint i = 0; i < page; i++) {
    const gchar *want = g_ptr_array_index (op->track_uris, op->next_track + i);
    const SpclientTrackInfo *info = g_hash_table_lookup (by_uri, want);
    SpotifyNativeRelease *owner = g_hash_table_lookup (op->track_owner, want);
    if (!info || !owner)
      continue;

    SpotifyNativeTrack *t = g_new0 (SpotifyNativeTrack, 1);
    t->uri            = g_strdup (info->entity_uri);
    t->name           = g_strdup (info->meta.name);
    t->artists        = g_strdup (info->meta.artist_names);
    t->album          = g_strdup (info->meta.album_name ? info->meta.album_name : owner->name);
    t->duration_ms    = info->meta.duration_ms;
    t->is_explicit    = info->meta.is_explicit;
    t->cover_id       = g_strdup (info->meta.cover_id ? info->meta.cover_id : owner->cover_id);
    t->cover_id_small = g_strdup (info->meta.cover_id_small);
    t->album_uri      = g_strdup (info->meta.album_uri ? info->meta.album_uri : owner->uri);
    t->artist_uri     = g_strdup (info->meta.artist_uri);
    t->artist_credits = info->meta.artist_credits ? g_variant_ref (info->meta.artist_credits) : NULL;
    t->release_year   = info->meta.release_year ? info->meta.release_year : owner->year;

    g_ptr_array_add (owner->tracks, t);
  }

  op->next_track += page;
  disco_request_tracks (op);
}

static void
disco_request_tracks (DiscoOp *op)
{
  if (g_task_return_error_if_cancelled (op->task)) {
    g_object_unref (op->task);
    disco_op_free (op);
    return;
  }
  if (!op->track_uris || op->next_track >= op->track_uris->len) {
    disco_finish (op);
    return;
  }

  guint n = MIN (op->track_uris->len - op->next_track, SPOTIFYGTK_SESSION_MAX_BATCH);

  g_mutex_lock (&op->session->lock);
  g_autofree gchar *bearer = g_strdup (op->session->bearer_token);
  g_autofree gchar *ctoken = g_strdup (op->session->client_token);
  g_mutex_unlock (&op->session->lock);

  spotifygtk_spclient_get_tracks_metadata (op->session->spclient,
                                           (const gchar *const *) &op->track_uris->pdata[op->next_track],
                                           n, bearer, ctoken, on_disco_tracks, op);
}

/* Second leg: name, year, type, cover and track URIs per release. */
static void
on_disco_albums (GPtrArray *albums, GError *error, gpointer user_data)
{
  DiscoOp *op = user_data;

  if (error) {
    disco_fail (op, "album metadata", error);
    return;
  }

  for (guint i = 0; albums && i < albums->len; i++) {
    const SpotifyRelease *a = g_ptr_array_index (albums, i);
    SpotifyNativeRelease *r = a->uri ? g_hash_table_lookup (op->by_uri, a->uri) : NULL;
    if (!r)
      continue;

    if (!r->name && a->name)
      r->name = g_strdup (a->name);
    if (a->year)
      r->year = a->year;
    if (a->type)
      r->type = a->type;
    if (!r->cover_id && a->cover_id)
      r->cover_id = g_strdup (a->cover_id);

    for (guint j = 0; a->track_uris && j < a->track_uris->len; j++) {
      const gchar *turi = g_ptr_array_index (a->track_uris, j);
      if (!turi || g_hash_table_contains (op->track_owner, turi))
        continue;   /* the same recording can appear on more than one release */
      gchar *owned = g_strdup (turi);
      g_ptr_array_add (op->track_uris, owned);
      g_hash_table_insert (op->track_owner, owned, r);
    }
  }

  op->next_album += MIN (op->album_uris->len - op->next_album, DISCO_ALBUM_BATCH);
  disco_request_albums (op);
}

static void
disco_request_albums (DiscoOp *op)
{
  if (g_task_return_error_if_cancelled (op->task)) {
    g_object_unref (op->task);
    disco_op_free (op);
    return;
  }
  if (!op->album_uris || op->next_album >= op->album_uris->len) {
    disco_request_tracks (op);
    return;
  }

  guint n = MIN (op->album_uris->len - op->next_album, DISCO_ALBUM_BATCH);

  g_mutex_lock (&op->session->lock);
  g_autofree gchar *bearer = g_strdup (op->session->bearer_token);
  g_autofree gchar *ctoken = g_strdup (op->session->client_token);
  g_mutex_unlock (&op->session->lock);

  spotifygtk_spclient_get_albums_metadata (op->session->spclient,
                                           (const gchar *const *) &op->album_uris->pdata[op->next_album],
                                           n, bearer, ctoken, on_disco_albums, op);
}

/*
 * Album metadata for a known list of album URIs.
 *
 * The middle leg of the discography load on its own, for callers that already
 * know which albums they want -- the library's saved albums, which come out of
 * the collection rather than out of an artist.
 */
typedef struct {
  SpotifyNativeSession *session;
  GTask                *task;
  GPtrArray            *uris;      /* gchar* */
  GPtrArray            *releases;  /* SpotifyNativeRelease*, accumulated */
  guint                 next_uri;
} AlbumsOp;

static void albums_request_next (AlbumsOp *op);

static void
albums_op_free (AlbumsOp *op)
{
  g_clear_pointer (&op->uris, g_ptr_array_unref);
  g_clear_pointer (&op->releases, g_ptr_array_unref);
  g_free (op);
}

static void
on_albums_meta (GPtrArray *albums, GError *error, gpointer user_data)
{
  AlbumsOp *op = user_data;

  if (error) {
    g_task_return_new_error (op->task, G_IO_ERROR, G_IO_ERROR_FAILED,
                             "could not load album metadata: %s", error->message);
    g_object_unref (op->task);
    albums_op_free (op);
    return;
  }

  for (guint i = 0; albums && i < albums->len; i++) {
    const SpotifyRelease *a = g_ptr_array_index (albums, i);
    if (!a->uri)
      continue;
    SpotifyNativeRelease *r = g_new0 (SpotifyNativeRelease, 1);
    r->uri      = g_strdup (a->uri);
    r->name     = g_strdup (a->name);
    r->year     = a->year;
    r->type     = a->type;
    r->cover_id = g_strdup (a->cover_id);
    r->search_terms = g_strdup (a->search_terms);
    if (a->track_uris && a->track_uris->len) {
      if (a->needs_track_metadata)
        r->track_uris = g_ptr_array_ref (a->track_uris);
      /* Credit changes also invalidate the per-release search cache. */
      r->track_signature = g_str_hash (a->search_terms ? a->search_terms : "");
      for (guint j = 0; j < a->track_uris->len; j++)
        r->track_signature = 33u * r->track_signature + g_str_hash (a->track_uris->pdata[j]);
    }
    r->tracks   = g_ptr_array_new_with_free_func (
      (GDestroyNotify) spotifygtk_native_track_free);
    g_ptr_array_add (op->releases, r);
  }

  op->next_uri += MIN (op->uris->len - op->next_uri,
                       SPOTIFYGTK_SESSION_MAX_BATCH);
  albums_request_next (op);
}

static void
albums_request_next (AlbumsOp *op)
{
  if (op->next_uri >= op->uris->len) {
    g_task_return_pointer (op->task, g_steal_pointer (&op->releases),
                           (GDestroyNotify) g_ptr_array_unref);
    g_object_unref (op->task);
    albums_op_free (op);
    return;
  }

  guint n = MIN (op->uris->len - op->next_uri,
                 SPOTIFYGTK_SESSION_MAX_BATCH);
  g_mutex_lock (&op->session->lock);
  g_autofree gchar *bearer = g_strdup (op->session->bearer_token);
  g_autofree gchar *ctoken = g_strdup (op->session->client_token);
  g_mutex_unlock (&op->session->lock);

  spotifygtk_spclient_get_albums_metadata (
    op->session->spclient,
    (const gchar *const *) &op->uris->pdata[op->next_uri], n,
    bearer, ctoken, on_albums_meta, op);
}

static gboolean
start_load_albums (gpointer user_data)
{
  AlbumsOp *op = user_data;

  if (!op->session->spclient || op->uris->len == 0) {
    g_task_return_pointer (op->task, g_steal_pointer (&op->releases),
                           (GDestroyNotify) g_ptr_array_unref);
    g_object_unref (op->task);
    albums_op_free (op);
    return G_SOURCE_REMOVE;
  }

  albums_request_next (op);
  return G_SOURCE_REMOVE;
}

void
spotifygtk_native_session_load_albums (SpotifyNativeSession *self,
                                       const gchar *const   *uris,
                                       guint                 n_uris,
                                       GCancellable         *cancellable,
                                       GAsyncReadyCallback   callback,
                                       gpointer              user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));

  GTask *task = g_task_new (self, cancellable, callback, user_data);
  g_task_set_source_tag (task, spotifygtk_native_session_load_albums);

  if (!self->context) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                             "session has not been started");
    g_object_unref (task);
    return;
  }

  AlbumsOp *op = g_new0 (AlbumsOp, 1);
  op->session = self;
  op->task    = task;
  op->uris    = g_ptr_array_new_with_free_func (g_free);
  op->releases = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_release_free);
  for (guint i = 0; i < n_uris; i++)
    if (uris[i]) g_ptr_array_add (op->uris, g_strdup (uris[i]));

  g_main_context_invoke (self->context, start_load_albums, op);
}

GPtrArray *
spotifygtk_native_session_load_albums_finish (SpotifyNativeSession *self,
                                              GAsyncResult         *result,
                                              GError              **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

typedef struct {
  gchar *key;
  guint cache_epoch;
  gint auth_generation;
} HomeOp;

static void
home_op_free (HomeOp *op)
{
  g_free (op->key); g_free (op);
}

static gchar *
home_cache_key (SpotifyNativeSession *self)
{
  g_autofree gchar *username = spotifygtk_native_session_dup_username (self);
  if (!username || !*username) return NULL;
  g_autofree gchar *account = g_compute_checksum_for_string (G_CHECKSUM_SHA256, username, -1);
  g_autoptr(GTimeZone) tz = g_time_zone_new_local ();
  return g_strdup_printf ("home-v2:%s:%s:%s", account,
                           g_time_zone_get_identifier (tz), g_get_language_names ()[0]);
}

SpotifyHomeFeed *
spotifygtk_native_session_get_cached_home (SpotifyNativeSession *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self), NULL);
  g_autofree gchar *key = home_cache_key (self);
  if (!key) return NULL;
  /* Stale-while-revalidate: keep Home browsable across restarts/offline days.
   * Freshness is checked separately by load_home; this is only display data. */
  g_autoptr(GBytes) bytes = spotifygtk_catalog_cache_get (key, SPOTIFYGTK_HOME_SAVED_SECONDS);
  /* The expanded request gets a new freshness key. Keep the previous smaller
   * snapshot as an offline display fallback, never as proof that v2 is fresh. */
  if (!bytes) {
    g_autofree gchar *legacy = g_strconcat ("home-v1:", key + strlen ("home-v2:"), NULL);
    bytes = spotifygtk_catalog_cache_get (legacy, SPOTIFYGTK_HOME_SAVED_SECONDS);
  }
  return spotifygtk_home_feed_decode (bytes);
}

static void
on_home_catalog (JsonNode *answer, GError *error, gpointer user_data)
{
  GTask *task = user_data;
  SpotifyNativeSession *self = g_task_get_source_object (task);
  HomeOp *op = g_task_get_task_data (task);
  g_autoptr(JsonNode) root = answer;
  g_autoptr(GError) parse_error = NULL;
  g_autoptr(SpotifyHomeFeed) feed = NULL;
  if (op->auth_generation != g_atomic_int_get (&self->auth_generation) ||
      g_atomic_int_get (&self->signed_out)) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Home session changed");
  } else if (!g_task_return_error_if_cancelled (task)) {
    if (error) g_task_return_error (task, g_error_copy (error));
    else {
      feed = spotifygtk_home_feed_parse (root, &parse_error);
      if (!feed) g_task_return_error (task, g_steal_pointer (&parse_error));
      else {
        g_autoptr(GBytes) snapshot = spotifygtk_home_feed_encode (feed);
        if (op->key) spotifygtk_catalog_cache_put (op->key, snapshot, op->cache_epoch);
        g_task_return_pointer (task, g_steal_pointer (&feed), (GDestroyNotify) spotifygtk_home_feed_free);
      }
    }
  }
  g_object_unref (task);
}

static gboolean
start_home_catalog (gpointer user_data)
{
  GTask *task = user_data;
  SpotifyNativeSession *self = g_task_get_source_object (task);
  HomeOp *op = g_task_get_task_data (task);
  if (g_task_return_error_if_cancelled (task)) { g_object_unref (task); return G_SOURCE_REMOVE; }
  if (op->auth_generation != g_atomic_int_get (&self->auth_generation)) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Home session changed");
    g_object_unref (task); return G_SOURCE_REMOVE;
  }
  g_mutex_lock (&self->lock);
  gboolean ready = self->state == SPOTIFYGTK_SESSION_READY;
  gint64 expires_at = self->bearer_expires_at;
  g_autofree gchar *bearer = g_strdup (self->bearer_token);
  g_autofree gchar *client = g_strdup (self->client_token);
  g_mutex_unlock (&self->lock);
  if (!ready || !self->spclient || g_atomic_int_get (&self->signed_out)) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED, "Session not ready");
    g_object_unref (task); return G_SOURCE_REMOVE;
  }
  g_free (op->key);
  op->key = home_cache_key (self);
  op->cache_epoch = spotifygtk_catalog_cache_epoch ();
  if (op->key) {
    g_autoptr(GBytes) bytes = spotifygtk_catalog_cache_get (op->key, SPOTIFYGTK_HOME_FRESH_SECONDS);
    SpotifyHomeFeed *feed = spotifygtk_home_feed_decode (bytes);
    if (feed) {
      g_task_return_pointer (task, feed, (GDestroyNotify) spotifygtk_home_feed_free);
      g_object_unref (task); return G_SOURCE_REMOVE;
    }
  }
  if (self->refreshing || (expires_at > 0 &&
      g_get_monotonic_time () > expires_at - BEARER_REFRESH_MARGIN_US)) {
    self->pending_home = g_list_append (self->pending_home, task);
    if (!self->refreshing) start_bearer_refresh (self);
    return G_SOURCE_REMOVE;
  }
  g_autoptr(GTimeZone) tz = g_time_zone_new_local ();
  spotifygtk_spclient_get_home (self->spclient, g_time_zone_get_identifier (tz), bearer, client,
    g_task_get_cancellable (task), on_home_catalog, task);
  return G_SOURCE_REMOVE;
}

void
spotifygtk_native_session_load_home (SpotifyNativeSession *self, GCancellable *cancel,
                                      GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));
  GTask *task = g_task_new (self, cancel, callback, user_data);
  g_task_set_source_tag (task, spotifygtk_native_session_load_home);
  HomeOp *op = g_new0 (HomeOp, 1);
  op->auth_generation = g_atomic_int_get (&self->auth_generation);
  g_task_set_task_data (task, op, (GDestroyNotify) home_op_free);
  if (!self->context) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED, "Session not started");
    g_object_unref (task);
  } else g_main_context_invoke (self->context, start_home_catalog, task);
}

SpotifyHomeFeed *
spotifygtk_native_session_load_home_finish (SpotifyNativeSession *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

static void
on_catalog_playlists (JsonNode *answer, GError *error, gpointer user_data)
{
  GTask *task = user_data;
  if (error) {
    if (answer)
      json_node_unref (answer);
    g_task_return_error (task, g_error_copy (error));
  } else if (answer) {
    g_task_return_pointer (task, answer, (GDestroyNotify) json_node_unref);
  } else {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED,
                             "No playlist search response");
  }
  g_object_unref (task);
}

static gboolean
start_catalog_playlists (gpointer user_data)
{
  GTask *task = user_data;
  SpotifyNativeSession *self = g_task_get_source_object (task);
  if (g_task_return_error_if_cancelled (task)) {
    g_object_unref (task);
    return G_SOURCE_REMOVE;
  }
  g_mutex_lock (&self->lock);
  gboolean ready = self->state == SPOTIFYGTK_SESSION_READY;
  g_autofree gchar *bearer = g_strdup (self->bearer_token);
  g_autofree gchar *client = g_strdup (self->client_token);
  g_mutex_unlock (&self->lock);
  if (!ready || !self->spclient) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                             "Session not ready");
    g_object_unref (task);
  } else {
    spotifygtk_spclient_search_playlists (self->spclient,
      g_task_get_task_data (task), bearer, client, g_task_get_cancellable (task),
      on_catalog_playlists, task);
  }
  return G_SOURCE_REMOVE;
}

void
spotifygtk_native_session_search_playlists (SpotifyNativeSession *self,
                                             const gchar *query,
                                             GCancellable *cancellable,
                                             GAsyncReadyCallback callback,
                                             gpointer user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));
  GTask *task = g_task_new (self, cancellable, callback, user_data);
  g_task_set_task_data (task, g_strdup (query), g_free);
  if (!self->context) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                             "Session not started");
    g_object_unref (task);
  } else {
    g_main_context_invoke (self->context, start_catalog_playlists, task);
  }
}

JsonNode *
spotifygtk_native_session_search_playlists_finish (SpotifyNativeSession *self,
                                                   GAsyncResult *result,
                                                   GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

/* First leg: every release URI the artist has, and which group it sits in. */
static void
on_disco_releases (GPtrArray *releases, GError *error, gpointer user_data)
{
  DiscoOp *op = user_data;

  if (error || !releases) {
    disco_fail (op, "release list", error);
    return;
  }

  for (guint i = 0; i < releases->len; i++) {
    const SpotifyRelease *src = g_ptr_array_index (releases, i);
    if (!src->uri || g_hash_table_contains (op->by_uri, src->uri))
      continue;

    SpotifyNativeRelease *r = g_new0 (SpotifyNativeRelease, 1);
    r->uri    = g_strdup (src->uri);
    r->group  = src->group;
    r->tracks = g_ptr_array_new_with_free_func (
      (GDestroyNotify) spotifygtk_native_track_free);

    g_ptr_array_add (op->releases, r);
    g_hash_table_insert (op->by_uri, r->uri, r);
    g_ptr_array_add (op->album_uris, r->uri);   /* borrowed; the release owns it */
  }

  g_message ("session: %u releases for %s", op->releases->len, op->artist_uri);
  disco_request_albums (op);
}

static gboolean
start_discography (gpointer user_data)
{
  DiscoOp *op = user_data;
  op->cache_epoch = spotifygtk_catalog_cache_epoch ();
  if (g_task_return_error_if_cancelled (op->task)) {
    g_object_unref (op->task);
    disco_op_free (op);
    return G_SOURCE_REMOVE;
  }
  g_autofree gchar *key = g_strconcat ("discography:", op->artist_uri, NULL);
  g_autoptr(GBytes) bytes = spotifygtk_catalog_cache_get (key, 24 * 60 * 60);
  GPtrArray *releases = spotifygtk_catalog_releases_unpack (bytes);
  if (releases) {
    g_task_return_pointer (op->task, releases, (GDestroyNotify) g_ptr_array_unref);
    g_object_unref (op->task);
    disco_op_free (op);
    return G_SOURCE_REMOVE;
  }

  if (!op->session->spclient) {
    disco_fail (op, "session", NULL);
    return G_SOURCE_REMOVE;
  }

  g_mutex_lock (&op->session->lock);
  g_autofree gchar *bearer = g_strdup (op->session->bearer_token);
  g_autofree gchar *ctoken = g_strdup (op->session->client_token);
  g_mutex_unlock (&op->session->lock);

  spotifygtk_spclient_get_artist_releases (op->session->spclient, op->artist_uri,
                                           bearer, ctoken, on_disco_releases, op);
  return G_SOURCE_REMOVE;
}

void
spotifygtk_native_session_load_discography (SpotifyNativeSession *self,
                                            const gchar          *artist_uri,
                                            GCancellable         *cancellable,
                                            GAsyncReadyCallback   callback,
                                            gpointer              user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));
  g_return_if_fail (artist_uri != NULL);

  GTask *task = g_task_new (self, cancellable, callback, user_data);
  g_task_set_source_tag (task, spotifygtk_native_session_load_discography);

  if (!self->context) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                             "session has not been started");
    g_object_unref (task);
    return;
  }

  DiscoOp *op = g_new0 (DiscoOp, 1);
  op->session     = self;
  op->task        = task;
  op->artist_uri  = g_strdup (artist_uri);
  op->releases    = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_release_free);
  op->by_uri      = g_hash_table_new (g_str_hash, g_str_equal);
  op->album_uris  = g_ptr_array_new ();               /* borrowed strings */
  op->track_uris  = g_ptr_array_new_with_free_func (g_free);
  op->track_owner = g_hash_table_new (g_str_hash, g_str_equal);

  g_main_context_invoke (self->context, start_discography, op);
}

GPtrArray *
spotifygtk_native_session_load_discography_finish (SpotifyNativeSession *self,
                                                   GAsyncResult         *result,
                                                   GError              **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}


typedef struct {
  SpotifyNativeSession        *session;
  gchar                       *uri;
  SpotifyNativeArtistImageFunc callback;
  SpotifyNativeArtistIdentityFunc identity_callback;
  gpointer                     user_data;
  gboolean                     portrait_only;
  guint                        cache_epoch;
  gboolean                     from_cache;
  GMainContext                *callback_context;
} ArtistImageOp;

typedef struct {
  SpotifyNativeArtistImageFunc callback;
  SpotifyNativeArtistIdentityFunc identity_callback;
  gpointer                     user_data;
  gchar                       *name;
  gchar                       *cover_id;
} ArtistImageDelivery;

static gboolean
deliver_artist_image (gpointer user_data)
{
  ArtistImageDelivery *delivery = user_data;
  if (delivery->identity_callback)
    delivery->identity_callback (delivery->name, delivery->cover_id,
                                 delivery->user_data);
  else if (delivery->callback)
    delivery->callback (delivery->cover_id, delivery->user_data);
  g_free (delivery->name);
  g_free (delivery->cover_id);
  g_free (delivery);
  return G_SOURCE_REMOVE;
}

/*
 * artist uri -> banner image id, for the life of the session.
 *
 * Measured cold: 858 ms to learn the id, 240 ms to fetch and decode it. All
 * of that first number is one pathfinder round trip returning the entire
 * artist overview -- discography, top tracks, related artists -- to extract a
 * single string. The query is persisted, so it cannot be narrowed. What can be
 * avoided is asking twice for an artist already visited.
 */
static GHashTable *artist_image_cache;   /* owned strings both sides */
static GHashTable *artist_portrait_cache; /* profile images; never hero ids */

/*
 * ...and on disk, so a restart does not pay for it again.
 *
 * The images themselves are already cached as files, keyed by id -- but the id
 * is what costs the round trip, so caching the art without caching the lookup
 * still meant 858 ms before a banner could even be asked for. A few hundred
 * artists is a few tens of KB, next to a cache budget measured in gigabytes.
 *
 * Stale entries are harmless: an artist who changes their banner gets the old
 * id, which either still resolves or 404s and falls back, and either way the
 * next fetch of the overview corrects it.
 */
static gchar *
artist_image_map_path (gboolean portrait)
{
  return g_build_filename (g_get_user_cache_dir (), "spotifygtk",
                           portrait ? "artist-portraits" : "artist-images", NULL);
}

static void
artist_image_map_load (gboolean portrait)
{
  GHashTable **cache = portrait ? &artist_portrait_cache : &artist_image_cache;
  if (*cache)
    return;
  *cache = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);

  g_autofree gchar *path = artist_image_map_path (portrait);
  g_autofree gchar *data = NULL;
  if (!path || !g_file_get_contents (path, &data, NULL, NULL))
    return;

  g_auto(GStrv) lines = g_strsplit (data, "\n", -1);
  for (guint i = 0; lines[i]; i++) {
    if (!*lines[i])
      continue;
    gchar *sp = strchr (lines[i], ' ');
    if (!sp)
      continue;
    *sp = '\0';
    g_hash_table_insert (*cache, g_strdup (lines[i]),
                         g_strdup (sp + 1));
  }
}

static void
artist_image_map_save (gboolean portrait)
{
  GHashTable *cache = portrait ? artist_portrait_cache : artist_image_cache;
  if (!cache)
    return;

  g_autofree gchar *path = artist_image_map_path (portrait);
  if (!path)
    return;
  g_autofree gchar *dir = g_path_get_dirname (path);
  g_mkdir_with_parents (dir, 0700);

  GString *out = g_string_new (NULL);
  GHashTableIter it;
  gpointer k, v;
  g_hash_table_iter_init (&it, cache);
  while (g_hash_table_iter_next (&it, &k, &v))
    g_string_append_printf (out, "%s %s\n", (const gchar *) k, (const gchar *) v);

  /* Nothing to handle on failure: the map is an optimisation, and an unwritten
   * one costs exactly the round trip it was there to save. */
  g_file_set_contents (path, out->str, (gssize) out->len, NULL);
  g_string_free (out, TRUE);
}

static void
artist_image_done (ArtistImageOp *op, const gchar *name, const gchar *cover_id)
{
  if (op->identity_callback && name && !op->from_cache)
    spotifygtk_catalog_card_put (op->uri, name, cover_id, op->cache_epoch);
  if (cover_id && *cover_id && op->uri) {
    artist_image_map_load (op->portrait_only);
    GHashTable *cache = op->portrait_only ? artist_portrait_cache
                                          : artist_image_cache;
    const gchar *known = g_hash_table_lookup (cache, op->uri);
    if (g_strcmp0 (known, cover_id) != 0) {
      g_hash_table_insert (cache, g_strdup (op->uri),
                           g_strdup (cover_id));
      artist_image_map_save (op->portrait_only);
    }
  }
  if (op->callback || op->identity_callback) {
    ArtistImageDelivery *delivery = g_new0 (ArtistImageDelivery, 1);
    delivery->callback  = op->callback;
    delivery->identity_callback = op->identity_callback;
    delivery->user_data = op->user_data;
    delivery->name      = g_strdup (name);
    delivery->cover_id  = g_strdup (cover_id);
    g_main_context_invoke_full (op->callback_context, G_PRIORITY_DEFAULT,
                                deliver_artist_image, delivery, NULL);
  }
  g_clear_pointer (&op->callback_context, g_main_context_unref);
  g_free (op->uri);
  g_free (op);
}

/* The avatar, asked for only when there is no header to show. */
static void
on_artist_portrait (const gchar *name, const gchar *cover_id,
                    GError *error, gpointer user_data)
{
  ArtistImageOp *op = user_data;
  if (error)
    g_message ("session: no artist portrait for %s (%s)", op->uri, error->message);
  artist_image_done (op, name, cover_id);
}

/*
 * The banner first, the avatar only if there is none.
 *
 * These are two different images and the difference is the whole point:
 * `headerImage` is the wide backdrop the artist uploads, `portrait_group` is
 * the round profile picture. Covering a panel with the second is what made
 * every artist page look broken. Plenty of artists have published no banner,
 * which is not an error -- hence the fall back, and hence the log line, since
 * a silent fallback here is exactly what hid a broken request for so long.
 */
static void
on_artist_header (const gchar *name, const gchar *cover_id,
                  GError *error, gpointer user_data)
{
  ArtistImageOp *op = user_data;

  if (cover_id && *cover_id) {
    artist_image_done (op, name, cover_id);
    return;
  }

  g_message ("session: no artist banner for %s (%s); using the avatar",
             op->uri, error ? error->message : "none published");

  SpotifyNativeSession *self = op->session;
  g_mutex_lock (&self->lock);
  g_autofree gchar *bearer = g_strdup (self->bearer_token);
  g_autofree gchar *ctoken = g_strdup (self->client_token);
  g_mutex_unlock (&self->lock);

  spotifygtk_spclient_get_artist_portrait (self->spclient, op->uri, bearer, ctoken,
                                           on_artist_portrait, op);
}

static gboolean
start_artist_image (gpointer user_data)
{
  ArtistImageOp *op = user_data;
  SpotifyNativeSession *self = op->session;
  op->cache_epoch = spotifygtk_catalog_cache_epoch ();
  if (op->identity_callback) {
    g_autofree gchar *name = NULL, *cover = NULL;
    if (spotifygtk_catalog_card_get (op->uri, &name, &cover) && cover &&
        spotifygtk_catalog_card_is_fresh (op->uri, 24 * 60 * 60)) {
      op->from_cache = TRUE;
      artist_image_done (op, name, cover);
      return G_SOURCE_REMOVE;
    }
  }

  /* Already known, from this session or an earlier one: no round trip. */
  artist_image_map_load (op->portrait_only);
  GHashTable *cache = op->portrait_only ? artist_portrait_cache
                                        : artist_image_cache;
  const gchar *known = g_hash_table_lookup (cache, op->uri);
  if (known && !op->identity_callback) {
    artist_image_done (op, NULL, known);
    return G_SOURCE_REMOVE;
  }

  g_mutex_lock (&self->lock);
  g_autofree gchar *bearer = g_strdup (self->bearer_token);
  g_autofree gchar *ctoken = g_strdup (self->client_token);
  g_mutex_unlock (&self->lock);

  if (!self->spclient) {
    artist_image_done (op, NULL, NULL);
    return G_SOURCE_REMOVE;
  }

  if (op->portrait_only)
    spotifygtk_spclient_get_artist_portrait (self->spclient, op->uri, bearer,
                                             ctoken, on_artist_portrait, op);
  else
    spotifygtk_spclient_get_artist_header (self->spclient, op->uri, bearer,
                                           ctoken, on_artist_header, op);
  return G_SOURCE_REMOVE;
}

void
spotifygtk_native_session_get_artist_image (SpotifyNativeSession *self,
                                            const gchar          *artist_uri,
                                            SpotifyNativeArtistImageFunc callback,
                                            gpointer              user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));

  if (!artist_uri || !self->context) {
    if (callback) callback (NULL, user_data);
    return;
  }

  ArtistImageOp *op = g_new0 (ArtistImageOp, 1);
  op->session   = self;
  op->uri       = g_strdup (artist_uri);
  op->callback  = callback;
  op->user_data = user_data;
  op->callback_context = g_main_context_ref_thread_default ();
  if (!op->callback_context)
    op->callback_context = g_main_context_ref (g_main_context_default ());

  /* Onto the worker: every spclient call must run on the session's context. */
  g_main_context_invoke (self->context, start_artist_image, op);
}

void
spotifygtk_native_session_get_artist_portrait (SpotifyNativeSession *self,
                                               const gchar          *artist_uri,
                                               SpotifyNativeArtistImageFunc callback,
                                               gpointer              user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));

  if (!artist_uri || !self->context) {
    if (callback) callback (NULL, user_data);
    return;
  }

  ArtistImageOp *op = g_new0 (ArtistImageOp, 1);
  op->session       = self;
  op->uri           = g_strdup (artist_uri);
  op->callback      = callback;
  op->user_data     = user_data;
  op->portrait_only = TRUE;
  op->callback_context = g_main_context_ref_thread_default ();
  if (!op->callback_context)
    op->callback_context = g_main_context_ref (g_main_context_default ());

  g_main_context_invoke (self->context, start_artist_image, op);
}

typedef struct {
  SpotifyNativeSession         *session;
  SpotifyNativeUserProfileFunc  callback;
  gpointer                      user_data;
  GMainContext                 *callback_context;
} UserProfileOp;

typedef struct {
  SpotifyNativeUserProfileFunc callback;
  gpointer user_data;
  gchar *display_name;
  gchar *canonical_id;
  gchar *product;
  gchar *avatar_id;
} UserProfileDelivery;

static gboolean
deliver_user_profile (gpointer user_data)
{
  UserProfileDelivery *d = user_data;
  d->callback (d->display_name, d->canonical_id, d->product, d->avatar_id,
               d->user_data);
  g_free (d->display_name);
  g_free (d->canonical_id);
  g_free (d->product);
  g_free (d->avatar_id);
  g_free (d);
  return G_SOURCE_REMOVE;
}

static void
on_user_profile (const SpclientUserProfile *profile, GError *error,
                 gpointer user_data)
{
  UserProfileOp *op = user_data;
  if (error)
    g_message ("session: user profile unavailable (%s)", error->message);
  if (op->callback) {
    UserProfileDelivery *d = g_new0 (UserProfileDelivery, 1);
    d->callback = op->callback;
    d->user_data = op->user_data;
    d->display_name = g_strdup (profile ? profile->display_name : NULL);
    g_mutex_lock (&op->session->lock);
    d->canonical_id = g_strdup (
      profile && profile->canonical_id ? profile->canonical_id
                                       : op->session->username);
    g_mutex_unlock (&op->session->lock);
    d->product = g_strdup (profile ? profile->product : NULL);
    d->avatar_id = g_strdup (profile ? profile->avatar_id : NULL);
    g_main_context_invoke_full (op->callback_context, G_PRIORITY_DEFAULT,
                                deliver_user_profile, d, NULL);
  }
  g_main_context_unref (op->callback_context);
  g_free (op);
}

static gboolean
start_user_profile (gpointer user_data)
{
  UserProfileOp *op = user_data;
  SpotifyNativeSession *self = op->session;
  g_mutex_lock (&self->lock);
  g_autofree gchar *bearer = g_strdup (self->bearer_token);
  g_autofree gchar *ctoken = g_strdup (self->client_token);
  g_autofree gchar *username = g_strdup (self->username);
  g_mutex_unlock (&self->lock);
  if (!self->spclient) {
    on_user_profile (NULL, NULL, op);
    return G_SOURCE_REMOVE;
  }
  spotifygtk_spclient_get_user_profile (self->spclient, username, bearer, ctoken,
                                        on_user_profile, op);
  return G_SOURCE_REMOVE;
}

void
spotifygtk_native_session_get_user_profile (
  SpotifyNativeSession *self, SpotifyNativeUserProfileFunc callback,
  gpointer user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));
  UserProfileOp *op = g_new0 (UserProfileOp, 1);
  op->session = self;
  op->callback = callback;
  op->user_data = user_data;
  op->callback_context = g_main_context_ref_thread_default ();
  if (!op->callback_context)
    op->callback_context = g_main_context_ref (g_main_context_default ());
  g_main_context_invoke (self->context, start_user_profile, op);
}

void
spotifygtk_native_session_get_artist_identity (
  SpotifyNativeSession *self, const gchar *artist_uri,
  SpotifyNativeArtistIdentityFunc callback, gpointer user_data)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));

  if (!artist_uri || !self->context) {
    if (callback) callback (NULL, NULL, user_data);
    return;
  }

  ArtistImageOp *op = g_new0 (ArtistImageOp, 1);
  op->session           = self;
  op->uri               = g_strdup (artist_uri);
  op->identity_callback = callback;
  op->user_data         = user_data;
  op->portrait_only     = TRUE;
  op->callback_context  = g_main_context_ref_thread_default ();
  if (!op->callback_context)
    op->callback_context = g_main_context_ref (g_main_context_default ());

  g_main_context_invoke (self->context, start_artist_image, op);
}

typedef struct {
  SpotifyNativeSession *session;
  gchar                *context_uri;
} InvalidateContext;

static gboolean
invalidate_context_on_worker (gpointer user_data)
{
  InvalidateContext *request = user_data;
  SpotifyNativeSession *self = request->session;

  if (cacheable_context (request->context_uri))
    spotifygtk_catalog_context_invalidate (request->context_uri);

  if (!self->collection_cache_uri)
    return G_SOURCE_REMOVE;
  if (request->context_uri &&
      g_strcmp0 (request->context_uri, self->collection_cache_uri) != 0)
    return G_SOURCE_REMOVE;

  g_message ("session: dropped the cached listing for %s",
             self->collection_cache_uri);
  g_clear_pointer (&self->collection_cache, g_ptr_array_unref);
  g_clear_pointer (&self->collection_cache_uri, g_free);
  return G_SOURCE_REMOVE;
}

static void
invalidate_context_free (gpointer user_data)
{
  InvalidateContext *request = user_data;
  g_clear_object (&request->session);
  g_free (request->context_uri);
  g_free (request);
}

void
spotifygtk_native_session_invalidate_context (SpotifyNativeSession *self,
                                              const gchar          *context_uri)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));
  if (!self->context)
    return;

  InvalidateContext *request = g_new0 (InvalidateContext, 1);
  request->session = g_object_ref (self);
  request->context_uri = g_strdup (context_uri);
  g_main_context_invoke_full (self->context, G_PRIORITY_DEFAULT,
                              invalidate_context_on_worker, request,
                              invalidate_context_free);
}

GPtrArray *
spotifygtk_native_session_load_tracks_finish (SpotifyNativeSession *self,
                                              GAsyncResult         *result,
                                              GError              **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

/* ── Accessors ───────────────────────────────────────────────────────────── */

SpotifyNativeSessionState
spotifygtk_native_session_get_state (SpotifyNativeSession *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self), SPOTIFYGTK_SESSION_FAILED);

  g_mutex_lock (&self->lock);
  SpotifyNativeSessionState state = self->state;
  g_mutex_unlock (&self->lock);
  return state;
}

gchar *
spotifygtk_native_session_dup_username (SpotifyNativeSession *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self), NULL);

  g_mutex_lock (&self->lock);
  gchar *username = g_strdup (self->username);
  g_mutex_unlock (&self->lock);
  return username;
}

SpotifyMercury *
spotifygtk_native_session_get_mercury (SpotifyNativeSession *self)
{
  g_return_val_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self), NULL);

  g_mutex_lock (&self->lock);
  SpotifyMercury *mercury = self->state == SPOTIFYGTK_SESSION_READY
                              ? self->mercury : NULL;
  g_mutex_unlock (&self->lock);
  return mercury;
}

gchar *
spotifygtk_native_session_dup_collection_uri (SpotifyNativeSession *self)
{
  g_autofree gchar *username = spotifygtk_native_session_dup_username (self);
  if (!username)
    return NULL;
  return spotifygtk_spclient_build_collection_uri (username);
}

void
spotifygtk_native_session_cancel_callbacks (SpotifyNativeSession *self)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));

  g_mutex_lock (&self->lock);
  if (self->mercury)
    spotifygtk_mercury_cancel_callbacks (self->mercury);
  if (self->retired_mercury)
    for (guint i = 0; i < self->retired_mercury->len; i++)
      spotifygtk_mercury_cancel_callbacks (
        g_ptr_array_index (self->retired_mercury, i));
  g_mutex_unlock (&self->lock);
}

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

static void
spotifygtk_native_session_dispose (GObject *object)
{
  SpotifyNativeSession *self = SPOTIFYGTK_NATIVE_SESSION (object);

  /* Responses may already be queued on GTK's context. Disable their entry
   * points before this synchronous teardown can release the window state they
   * reference; the dispatch objects still free their copied payloads. */
  g_mutex_lock (&self->lock);
  if (self->mercury)
    spotifygtk_mercury_cancel_callbacks (self->mercury);
  g_mutex_unlock (&self->lock);

  if (self->cancellable)
    g_cancellable_cancel (self->cancellable);

  /* Claim the loop under the lock so the worker cannot start one after this
   * point — see the matching comment in session_thread(). */
  g_mutex_lock (&self->lock);
  self->stopping = TRUE;
  GMainLoop *loop = self->loop ? g_main_loop_ref (self->loop) : NULL;
  g_mutex_unlock (&self->lock);

  if (loop) {
    g_main_loop_quit (loop);
    g_main_loop_unref (loop);
  }

  if (self->thread) {
    g_thread_join (self->thread);
    self->thread = NULL;
  }

  if (self->mercury)
    spotifygtk_mercury_cancel_callbacks (self->mercury);
  if (self->retired_mercury)
    for (guint i = 0; i < self->retired_mercury->len; i++)
      spotifygtk_mercury_cancel_callbacks (
        g_ptr_array_index (self->retired_mercury, i));

  /* The worker has stopped, so anything still queued behind a refresh will
   * never run. Fail those tasks rather than leaking them and leaving their
   * callers waiting forever. */
  for (GList *l = self->pending_ops; l; l = l->next) {
    LoadTracksOp *op = l->data;
    g_task_return_new_error (op->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                             "session shut down");
    g_object_unref (op->task);
    load_op_free (op);
  }
  g_clear_pointer (&self->pending_ops, g_list_free);
  for (GList *l = self->pending_home; l; l = l->next) {
    GTask *task = l->data;
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Session shut down");
    g_object_unref (task);
  }
  g_clear_pointer (&self->pending_home, g_list_free);
  for (GList *l = self->pending_playlist_images; l; l = l->next) {
    GTask *task = l->data;
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Session shut down");
    g_object_unref (task);
  }
  g_clear_pointer (&self->pending_playlist_images, g_list_free);


  g_clear_pointer (&self->loop, g_main_loop_unref);
  g_clear_pointer (&self->context, g_main_context_unref);
  g_clear_pointer (&self->caller_context, g_main_context_unref);

  /* Anything still queued behind an in-flight load would otherwise never be
   * returned, and GTask warns loudly when one is finalized unreturned. */
  collection_drain_waiters (self, NULL, "the session was shut down");

  g_clear_object (&self->mercury);
  g_clear_pointer (&self->retired_mercury, g_ptr_array_unref);
  g_clear_object (&self->ap);
  g_clear_object (&self->client_token_client);
  g_clear_object (&self->login5_client);
  g_clear_object (&self->spclient);
  g_clear_object (&self->cancellable);

  g_clear_pointer (&self->device_id, g_free);
  g_clear_pointer (&self->login_token, g_free);
  g_clear_pointer (&self->bearer_token, g_free);
  g_clear_pointer (&self->client_token, g_free);
  g_clear_pointer (&self->username, g_free);

  G_OBJECT_CLASS (spotifygtk_native_session_parent_class)->dispose (object);
}

static void
spotifygtk_native_session_finalize (GObject *object)
{
  SpotifyNativeSession *self = SPOTIFYGTK_NATIVE_SESSION (object);
  g_clear_pointer (&self->collection_cache, g_ptr_array_unref);
  g_clear_pointer (&self->collection_cache_uri, g_free);
  g_clear_pointer (&self->connect_devices, g_ptr_array_unref);
  g_clear_pointer (&self->connect_playback, spotifygtk_native_connect_playback_free);
  g_mutex_clear (&self->lock);
  G_OBJECT_CLASS (spotifygtk_native_session_parent_class)->finalize (object);
}

static void
spotifygtk_native_session_class_init (SpotifyNativeSessionClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->dispose  = spotifygtk_native_session_dispose;
  object_class->finalize = spotifygtk_native_session_finalize;

  /*
   * A controller handed playback to this device. Carries what the transfer
   * asked for: the track, where to resume, and whether it was paused.
   *
   * A signal because starting playback is the window's job -- session.c speaks
   * the protocol and owns no player -- and because the transfer arrives on a
   * socket callback rather than anywhere the UI could reach.
   */
  signals[TRANSFER_REQUESTED] = g_signal_new ("transfer-requested",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 6, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRV,
    G_TYPE_INT64, G_TYPE_BOOLEAN, G_TYPE_UINT);

  /* A controller pressed something: pause, resume, next, previous, seek. The
   * string is the endpoint as Spotify names it; the gint64 is the seek target
   * in milliseconds and is meaningless for the rest. */
  signals[REMOTE_COMMAND] = g_signal_new ("remote-command",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_INT64);

  signals[CONNECT_DEVICES_CHANGED] = g_signal_new ("connect-devices-changed",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 0);
  signals[CONNECT_PLAYBACK_CHANGED] = g_signal_new ("connect-playback-changed",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 0);

  signals[STATE_CHANGED] = g_signal_new ("state-changed",
    G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 2, G_TYPE_INT, G_TYPE_STRING);
}

static void
spotifygtk_native_session_init (SpotifyNativeSession *self)
{
  g_mutex_init (&self->lock);
  self->state       = SPOTIFYGTK_SESSION_IDLE;
  self->volume_percent = 100;
  self->cancellable = g_cancellable_new ();
  self->device_id   = generate_device_id ();

  self->caller_context = g_main_context_ref_thread_default ();
}

SpotifyNativeSession *
spotifygtk_native_session_new (void)
{
  return g_object_new (SPOTIFYGTK_TYPE_NATIVE_SESSION, NULL);
}

void
spotifygtk_native_session_set_connect_volume (SpotifyNativeSession *self, guint percent)
{
  g_return_if_fail (SPOTIFYGTK_IS_NATIVE_SESSION (self));
  g_atomic_int_set (&self->volume_percent, MIN (percent, 100));
}

gboolean
spotifygtk_native_session_connect_is_active (SpotifyNativeSession *self)
{
  (void) self;
  return g_atomic_int_get (&connect_claim_won);
}

/* Owner-checked transaction: JPEG upload, JSON registration, picture change. */
typedef struct {
  gchar *uri, *username, *bearer, *client;
  GBytes *jpeg;
  gchar *cover_id;
  gint auth_generation;
} PlaylistImageOp;
static void
playlist_image_op_free (gpointer data)
{
  PlaylistImageOp *op = data;
  g_free (op->uri); g_free (op->username); g_free (op->bearer); g_free (op->client);
  g_bytes_unref (op->jpeg); g_free (op->cover_id); g_free (op);
}
static gboolean
playlist_image_current (GTask *task)
{
  SpotifyNativeSession *self = g_task_get_source_object (task);
  PlaylistImageOp *op = g_task_get_task_data (task);
  if (g_task_return_error_if_cancelled (task)) return FALSE;
  if (op->auth_generation != g_atomic_int_get (&self->auth_generation) || g_atomic_int_get (&self->signed_out)) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Playlist image session changed."); return FALSE;
  }
  return TRUE;
}
static gboolean
playlist_image_write_guard (gpointer data)
{
  GTask *task = data;
  SpotifyNativeSession *self = g_task_get_source_object (task);
  PlaylistImageOp *op = g_task_get_task_data (task);
  GCancellable *cancel = g_task_get_cancellable (task);
  return (!cancel || !g_cancellable_is_cancelled (cancel)) &&
    !g_atomic_int_get (&self->signed_out) && op->auth_generation == g_atomic_int_get (&self->auth_generation);
}
static void
playlist_image_applied (gboolean ok, gint32 status, gpointer data)
{
  GTask *task = data; PlaylistImageOp *op = g_task_get_task_data (task);
  if (playlist_image_current (task)) {
    if (ok) g_task_return_pointer (task, g_strdup (op->cover_id ?: ""), g_free);
    else g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED,
      "The image was registered, but updating the playlist failed (status %d).", status);
  }
  g_object_unref (task);
}
static void
playlist_image_registered (GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data; SpotifyNativeSession *self = g_task_get_source_object (task);
  PlaylistImageOp *op = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) bytes = spotifygtk_spclient_playlist_image_request_finish (SPOTIFYGTK_SPCLIENT (source), result, &error);
  if (!playlist_image_current (task)) { g_object_unref (task); return; }
  if (!bytes) { g_task_return_error (task, g_steal_pointer (&error)); g_object_unref (task); return; }
  gsize size; const gchar *raw = g_bytes_get_data (bytes, &size);
  g_autoptr(JsonParser) parser = json_parser_new ();
  JsonObject *object = NULL;
  if (json_parser_load_from_data (parser, raw, size, NULL)) {
    JsonNode *root = json_parser_get_root (parser);
    if (JSON_NODE_HOLDS_OBJECT (root)) object = json_node_get_object (root);
  }
  JsonNode *node = object ? json_object_get_member (object, "picture") : NULL;
  const gchar *encoded = node && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_STRING
    ? json_node_get_string (node) : NULL;
  gboolean valid = encoded && *encoded && strlen (encoded) <= 4096;
  for (const gchar *p = encoded; valid && p && *p; p++)
    valid = g_ascii_isalnum (*p) || *p == '+' || *p == '/' || *p == '=';
  if (!valid) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The image service returned no valid picture identifier.");
    g_object_unref (task); return;
  }
  gsize picture_size = 0;
  g_autofree guchar *picture = g_base64_decode (encoded, &picture_size);
  if (!picture_size) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Empty picture identifier.");
    g_object_unref (task); return;
  }
  if (picture_size == 20) {
    op->cover_id = g_malloc (41);
    for (guint i = 0; i < 20; i++) g_snprintf (op->cover_id + i * 2, 3, "%02x", picture[i]);
  }
  SpotifyMercury *mercury = spotifygtk_native_session_get_mercury (self);
  if (!mercury) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED, "Reconnect to apply the registered playlist image.");
    g_object_unref (task); return;
  }
  g_autoptr(GBytes) value = g_bytes_new (picture, picture_size);
  spotifygtk_playlist_set_picture (mercury, op->uri, value,
    playlist_image_write_guard, playlist_image_applied, task);
}
static void
playlist_image_uploaded (GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data; SpotifyNativeSession *self = g_task_get_source_object (task);
  PlaylistImageOp *op = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) bytes = spotifygtk_spclient_playlist_image_request_finish (SPOTIFYGTK_SPCLIENT (source), result, &error);
  if (!playlist_image_current (task)) { g_object_unref (task); return; }
  if (!bytes) { g_task_return_error (task, g_steal_pointer (&error)); g_object_unref (task); return; }
  gsize size; const gchar *raw = g_bytes_get_data (bytes, &size);
  g_autoptr(JsonParser) parser = json_parser_new ();
  JsonObject *object = NULL;
  if (json_parser_load_from_data (parser, raw, size, NULL)) {
    JsonNode *root = json_parser_get_root (parser);
    if (JSON_NODE_HOLDS_OBJECT (root)) object = json_node_get_object (root);
  }
  JsonNode *node = object ? json_object_get_member (object, "uploadToken") : NULL;
  const gchar *token = node && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_STRING
    ? json_node_get_string (node) : NULL;
  if (!token || !*token || strlen (token) > 8192) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The playlist image service returned no upload token.");
    g_object_unref (task); return;
  }
  g_autoptr(JsonBuilder) builder = json_builder_new ();
  json_builder_begin_object (builder); json_builder_set_member_name (builder, "uploadToken");
  json_builder_add_string_value (builder, token); json_builder_end_object (builder);
  g_autoptr(JsonNode) root = json_builder_get_root (builder);
  g_autoptr(JsonGenerator) generator = json_generator_new ();
  json_generator_set_root (generator, root);
  gsize payload_size; g_autofree gchar *body = json_generator_to_data (generator, &payload_size);
  g_autoptr(GBytes) payload = g_bytes_new (body, payload_size);
  spotifygtk_spclient_playlist_image_request (self->spclient, op->uri, payload, op->bearer, op->client,
    g_task_get_cancellable (task), playlist_image_registered, task);
}
static void
playlist_image_owner (MercuryResponse *response, gpointer data)
{
  GTask *task = data; SpotifyNativeSession *self = g_task_get_source_object (task);
  PlaylistImageOp *op = g_task_get_task_data (task);
  if (!playlist_image_current (task)) { g_object_unref (task); return; }
  const guint8 *owner = NULL; gsize owner_size = 0, size = 0;
  const guint8 *bytes = response && response->parts && response->parts->len
    ? g_bytes_get_data (response->parts->pdata[0], &size) : NULL;
  if (!response || response->status_code < 200 || response->status_code >= 300 ||
      !bytes || !pb_find_bytes_field (bytes, size, 16, &owner, &owner_size) ||
      owner_size != strlen (op->username) || memcmp (owner, op->username, owner_size) != 0) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
      "Playlist artwork can only be changed by its owner."); g_object_unref (task); return;
  }
  spotifygtk_spclient_playlist_image_request (self->spclient, NULL, op->jpeg, op->bearer, op->client,
    g_task_get_cancellable (task), playlist_image_uploaded, task);
}
static gboolean
start_playlist_image (gpointer data)
{
  GTask *task = data; SpotifyNativeSession *self = g_task_get_source_object (task);
  PlaylistImageOp *op = g_task_get_task_data (task);
  if (!playlist_image_current (task)) { g_object_unref (task); return G_SOURCE_REMOVE; }
  g_mutex_lock (&self->lock);
  gboolean ready = self->state == SPOTIFYGTK_SESSION_READY;
  gint64 expires_at = self->bearer_expires_at;
  if (ready && (self->refreshing || (expires_at > 0 &&
      g_get_monotonic_time () > expires_at - BEARER_REFRESH_MARGIN_US))) {
    g_mutex_unlock (&self->lock);
    self->pending_playlist_images = g_list_append (self->pending_playlist_images, task);
    if (!self->refreshing) start_bearer_refresh (self);
    return G_SOURCE_REMOVE;
  }
  op->username = g_strdup (self->username); op->bearer = g_strdup (self->bearer_token);
  op->client = g_strdup (self->client_token);
  g_mutex_unlock (&self->lock);
  SpotifyMercury *mercury = ready ? spotifygtk_native_session_get_mercury (self) : NULL;
  if (!mercury || !self->spclient || !op->username || !op->bearer) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED, "Sign in to change Spotify playlist artwork.");
    g_object_unref (task); return G_SOURCE_REMOVE;
  }
  g_autofree gchar *head = g_strdup_printf ("hm://playlist/v2/playlist/%s?from=0&length=0",
    op->uri + strlen ("spotify:playlist:"));
  spotifygtk_mercury_request (mercury, MERCURY_METHOD_GET, head, NULL, playlist_image_owner, task);
  return G_SOURCE_REMOVE;
}
void
spotifygtk_native_session_set_playlist_artwork (SpotifyNativeSession *self, const gchar *uri,
  GBytes *jpeg, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  GTask *task = g_task_new (self, cancel, callback, data);
  const gchar *id = uri && g_str_has_prefix (uri, "spotify:playlist:") ? uri + strlen ("spotify:playlist:") : NULL;
  gboolean valid = id && strlen (id) == 22;
  for (const gchar *p = id; valid && p && *p; p++) valid = g_ascii_isalnum (*p);
  gsize size = jpeg ? g_bytes_get_size (jpeg) : 0;
  const guint8 *bytes = jpeg ? g_bytes_get_data (jpeg, NULL) : NULL;
  if (!valid || !self->context || size < 4 || size > 192 * 1024 || bytes[0] != 0xff || bytes[1] != 0xd8) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid cropped playlist image or unavailable session.");
    g_object_unref (task); return;
  }
  PlaylistImageOp *op = g_new0 (PlaylistImageOp, 1);
  op->uri = g_strdup (uri); op->jpeg = g_bytes_ref (jpeg);
  op->auth_generation = g_atomic_int_get (&self->auth_generation);
  g_task_set_task_data (task, op, playlist_image_op_free);
  g_main_context_invoke_full (self->context, G_PRIORITY_DEFAULT, start_playlist_image, task, NULL);
}
gchar *
spotifygtk_native_session_set_playlist_artwork_finish (SpotifyNativeSession *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}
