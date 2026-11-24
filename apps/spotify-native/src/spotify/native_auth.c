/*
 * native_auth.c — OAuth PKCE flow for the AP-level (keymaster)
 * credential, ported from apps/spotify-connect/src/auth.c's real,
 * already-working PKCE machinery. See native_auth.h for why this is
 * a separate module and where every constant came from.
 *
 * Differences from spotify-connect's auth.c, all deliberate:
 *   - Client ID, scopes, and redirect are hardcoded constants here
 *     (NATIVE_AUTH_CLIENT_ID / NATIVE_AUTH_SCOPES / NATIVE_AUTH_REDIRECT_URI),
 *     not read from an env var / dashboard registration -- there's
 *     nothing to register, this client_id is Spotify's own.
 *   - Token storage: spotify-native has no libsecret dependency
 *     (checked -- it's not in this app's meson.build; only glib/gio/
 *     soup/ogg/vorbis/openssl/audio-backends). Rather than add a new
 *     dependency for what's currently a CLI dev harness, this stores
 *     to a plaintext, chmod 600 file, same fallback path
 *     spotify-connect already uses when libsecret is unavailable
 *     there. Revisit if/when spotify-native grows a persistent
 *     background-process story where that tradeoff matters more.
 */

#include "config.h"
#include "native_auth.h"
#include "../log_file.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <errno.h>

#ifdef G_OS_WIN32
/* ShellExecuteW, used to open the browser -- see native_auth_begin for why
 * GIO's launch path cannot be used on Windows. */
#include <windows.h>
#include <shellapi.h>
#endif

#define SPOTIFY_AUTH_URL   "https://accounts.spotify.com/authorize"
#define SPOTIFY_TOKEN_URL  "https://accounts.spotify.com/api/token"

struct _NativeAuth {
  GObject parent_instance;

  gchar *code_verifier;
  gchar *state_nonce;

  gchar *access_token;
  gchar *refresh_token;
  gint64 expires_at;

  SoupSession *session;
  SoupServer  *redirect_server;
  GCancellable *token_cancel;
  guint64 generation;
  gboolean allow_browser;
};

/* A logout invalidates token requests owned by other NativeAuth instances too
 * (the session worker has its own instance). Otherwise a late refresh could
 * write a new token after the UI had signed out. */
static gint logout_epoch;
static GMutex token_file_lock;

typedef struct {
  NativeAuth *auth;
  guint64 generation;
  gint logout_epoch;
} AuthAttempt;

static AuthAttempt *
auth_attempt_new (NativeAuth *auth)
{
  AuthAttempt *attempt = g_new0 (AuthAttempt, 1);
  attempt->auth = g_object_ref (auth);
  attempt->generation = auth->generation;
  attempt->logout_epoch = g_atomic_int_get (&logout_epoch);
  return attempt;
}

static void
auth_attempt_free (gpointer data)
{
  AuthAttempt *attempt = data;
  g_object_unref (attempt->auth);
  g_free (attempt);
}

static void
cancel_attempt (NativeAuth *self)
{
  self->generation++;
  if (self->token_cancel)
    g_cancellable_cancel (self->token_cancel);
  g_clear_object (&self->token_cancel);
  if (self->redirect_server) {
    soup_server_disconnect (self->redirect_server);
    g_clear_object (&self->redirect_server);
  }
}

void
native_auth_cancel (NativeAuth *self)
{
  g_return_if_fail (NATIVEAUTH_IS_AUTH (self));
  cancel_attempt (self);
}

enum { SIG_COMPLETED, N_SIGNALS };
static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE (NativeAuth, native_auth, G_TYPE_OBJECT)

/* ── PKCE helpers -- identical logic to spotify-connect's auth.c ────────────── */

static gchar *
base64url_encode (const guchar *data, gsize len)
{
  gchar *b64 = g_base64_encode (data, len);
  for (gchar *p = b64; *p; p++) {
    if      (*p == '+') *p = '-';
    else if (*p == '/') *p = '_';
    else if (*p == '=') { *p = '\0'; break; }
  }
  return b64;
}

static gchar *
generate_random_base64url (gsize byte_count)
{
  guchar *buf = g_malloc (byte_count);
  GRand  *rand = g_rand_new ();
  for (gsize i = 0; i < byte_count; i++)
    buf[i] = (guchar) g_rand_int_range (rand, 0, 256);
  g_rand_free (rand);
  gchar *enc = base64url_encode (buf, byte_count);
  g_free (buf);
  return enc;
}

static gchar *
sha256_base64url (const gchar *input)
{
  GChecksum *cs  = g_checksum_new (G_CHECKSUM_SHA256);
  g_checksum_update (cs, (const guchar *) input, -1);

  gsize   digest_len = 32;
  guchar  digest[32];
  g_checksum_get_digest (cs, digest, &digest_len);
  g_checksum_free (cs);

  return base64url_encode (digest, digest_len);
}

/* ── Token storage -- plaintext chmod 600 file, see file header ─────────────── */

static gchar *
token_file_path (void)
{
  return g_build_filename (g_get_user_config_dir (), "spotify-native", "token", NULL);
}

void
native_auth_log_out (NativeAuth *self)
{
  g_return_if_fail (NATIVEAUTH_IS_AUTH (self));
  g_mutex_lock (&token_file_lock);
  g_atomic_int_inc (&logout_epoch);
  cancel_attempt (self);

  /* Both halves matter: clearing only the in-memory copy would leave the next
   * run signed in from disk, and deleting only the file would leave this
   * process still holding a usable token. */
  g_clear_pointer (&self->access_token, g_free);
  g_clear_pointer (&self->refresh_token, g_free);
  self->expires_at = 0;

  g_autofree gchar *path = token_file_path ();
  if (g_unlink (path) != 0 && errno != ENOENT)
    g_warning ("native-auth: could not remove stored credentials: %s",
               g_strerror (errno));
  g_mutex_unlock (&token_file_lock);
}

static void
store_tokens (NativeAuth *self)
{
  g_autofree gchar *path = token_file_path ();
  g_autofree gchar *dir  = g_path_get_dirname (path);
  g_mkdir_with_parents (dir, 0700);
  g_autofree gchar *data = g_strdup_printf ("%s\n%s\n%" G_GINT64_FORMAT "\n",
                                            self->access_token,
                                            self->refresh_token,
                                            self->expires_at);
  g_file_set_contents (path, data, -1, NULL);
  g_chmod (path, 0600);
}

static gboolean
load_tokens (NativeAuth *self)
{
  g_autofree gchar *path = token_file_path ();
  g_autofree gchar *data = NULL;
  if (!g_file_get_contents (path, &data, NULL, NULL))
    return FALSE;

  gchar **parts = g_strsplit (g_strstrip (data), "\n", 3);
  if (g_strv_length (parts) < 3) { g_strfreev (parts); return FALSE; }

  g_free (self->access_token);
  g_free (self->refresh_token);
  self->access_token  = g_strdup (parts[0]);
  self->refresh_token = g_strdup (parts[1]);
  self->expires_at    = g_ascii_strtoll (parts[2], NULL, 10);
  g_strfreev (parts);
  return TRUE;
}

/* ── Token exchange ───────────────────────────────────────────────────────── */

static void
on_token_response (GObject *source, GAsyncResult *result, gpointer user_data)
{
  AuthAttempt       *attempt = user_data;
  NativeAuth        *self = attempt->auth;
  gint               attempt_epoch = attempt->logout_epoch;
  g_autoptr(NativeAuth) keep_alive = g_object_ref (self);
  g_autoptr(GError)  err  = NULL;

  GBytes *bytes = soup_session_send_and_read_finish (SOUP_SESSION (source), result, &err);
  if (attempt->generation != self->generation ||
      attempt->logout_epoch != g_atomic_int_get (&logout_epoch)) {
    g_clear_pointer (&bytes, g_bytes_unref);
    /* A different auth object may be waiting in a nested worker loop. */
    if (attempt->generation == self->generation)
      g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
    auth_attempt_free (attempt);
    return;
  }
  g_clear_object (&self->token_cancel);
  auth_attempt_free (attempt);
  if (!bytes) {
    g_warning ("native_auth: token request failed: %s", err ? err->message : "unknown");
    g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
    return;
  }

  gsize   len  = 0;
  const gchar *body = g_bytes_get_data (bytes, &len);

  g_autoptr(JsonParser) parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, body, (gssize) len, &err)) {
    g_warning ("native_auth: JSON parse error: %s", err->message);
    g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
    g_bytes_unref (bytes);
    return;
  }

  JsonObject *root = json_node_get_object (json_parser_get_root (parser));

  if (json_object_has_member (root, "error")) {
    const gchar *desc = json_object_get_string_member_with_default (
                          root, "error_description", NULL);
    const gchar *code = json_object_get_string_member_with_default (
                          root, "error", "unknown");
    g_warning ("native_auth: Spotify token error: %s", desc ? desc : code);

    /* Only invalid_grant means the refresh token is actually dead (revoked,
     * rotated, or issued to another client). Discarding on *any* error threw
     * away a perfectly good token whenever Spotify returned a rate limit or a
     * transient 5xx, turning one blip into a full browser login. */
    if (self->refresh_token && g_strcmp0 (code, "invalid_grant") != 0) {
      g_warning ("native_auth: token refresh failed (%s); keeping the stored "
                 "refresh token and reporting failure", code);
      g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
      g_bytes_unref (bytes);
      return;
    }

    if (self->refresh_token) {
      g_mutex_lock (&token_file_lock);
      if (attempt_epoch != g_atomic_int_get (&logout_epoch)) {
        g_mutex_unlock (&token_file_lock);
        g_bytes_unref (bytes);
        g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
        return;
      }
      g_warning ("native_auth: refresh token rejected as invalid_grant; "
                 "discarding stored credentials");
      g_clear_pointer (&self->refresh_token, g_free);
      g_clear_pointer (&self->access_token, g_free);
      self->expires_at = 0;

      g_autofree gchar *path = token_file_path ();
      if (g_unlink (path) != 0 && errno != ENOENT)
        g_warning ("native_auth: could not remove stored credentials: %s",
                   g_strerror (errno));
      g_mutex_unlock (&token_file_lock);

      g_bytes_unref (bytes);
      if (self->allow_browser)
        native_auth_begin (self);
      else
        g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
      return;
    }

    g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
    g_bytes_unref (bytes);
    return;
  }

  /* Spotify does not always return a refresh_token when refreshing -- the
   * old one stays valid in that case. Overwriting it unconditionally wrote
   * a literal "(null)" into the token file, which then failed to parse as a
   * token forever after. Only replace it when one was actually sent. */
  const gchar *new_access  = json_object_get_string_member_with_default (
                               root, "access_token", NULL);
  const gchar *new_refresh = json_object_get_string_member_with_default (
                               root, "refresh_token", NULL);

  if (!new_access) {
    g_warning ("native_auth: token response contained no access_token");
    g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
    g_bytes_unref (bytes);
    return;
  }

  g_mutex_lock (&token_file_lock);
  if (attempt_epoch != g_atomic_int_get (&logout_epoch)) {
    g_mutex_unlock (&token_file_lock);
    g_bytes_unref (bytes);
    g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
    return;
  }
  g_free (self->access_token);
  self->access_token = g_strdup (new_access);

  if (new_refresh) {
    g_free (self->refresh_token);
    self->refresh_token = g_strdup (new_refresh);
  }

  gint64 expires_in   = json_object_get_int_member (root, "expires_in");
  self->expires_at    = g_get_real_time () / G_USEC_PER_SEC + expires_in - 60;

  store_tokens (self);
  g_mutex_unlock (&token_file_lock);
  g_bytes_unref (bytes);

  g_signal_emit (self, signals[SIG_COMPLETED], 0, TRUE);
}

static void
exchange_code (NativeAuth *self, const gchar *code)
{
  SoupMessage *msg = soup_message_new (SOUP_METHOD_POST, SPOTIFY_TOKEN_URL);

  g_autofree gchar *body =
    g_strdup_printf ("grant_type=authorization_code&code=%s&redirect_uri=%s"
                     "&client_id=%s&code_verifier=%s",
                     code, NATIVE_AUTH_REDIRECT_URI, NATIVE_AUTH_CLIENT_ID, self->code_verifier);

  GBytes *bytes = g_bytes_new (body, strlen (body));
  soup_message_set_request_body_from_bytes (msg, "application/x-www-form-urlencoded", bytes);
  g_bytes_unref (bytes);

  g_clear_object (&self->token_cancel);
  self->token_cancel = g_cancellable_new ();
  soup_session_send_and_read_async (self->session, msg, G_PRIORITY_DEFAULT,
                                    self->token_cancel, on_token_response,
                                    auth_attempt_new (self));
  g_object_unref (msg);
}

/* ── Local redirect listener ─────────────────────────────────────────────────
 * Path is "/login" here, not "/callback" -- must match
 * NATIVE_AUTH_REDIRECT_URI exactly, which itself must match whatever
 * is pre-registered on Spotify's side against the keymaster client_id
 * (verified against librespot-oauth's own worked example, see
 * native_auth.h). */

static void
on_callback_request (SoupServer *server, SoupServerMessage *msg, const gchar *path,
                     GHashTable *query, gpointer user_data)
{
  AuthAttempt *attempt = user_data;
  NativeAuth *self = attempt->auth;
  g_autoptr(NativeAuth) keep_alive = g_object_ref (self);
  if (g_strcmp0 (path, "/login") != 0) return;
  if (attempt->generation != self->generation ||
      attempt->logout_epoch != g_atomic_int_get (&logout_epoch)) {
    soup_server_message_set_status (msg, 410, NULL);
    return;
  }

  const gchar *code  = query ? g_hash_table_lookup (query, "code")  : NULL;
  const gchar *state = query ? g_hash_table_lookup (query, "state") : NULL;
  const gchar *error = query ? g_hash_table_lookup (query, "error") : NULL;

  const gchar *html_ok =
    "<html><body style='font-family:sans-serif;text-align:center;padding:4em'>"
    "<h2>Authenticated</h2><p>You can close this tab.</p></body></html>";
  const gchar *html_err =
    "<html><body style='font-family:sans-serif;text-align:center;padding:4em'>"
    "<h2>Authentication failed</h2><p>Check the terminal for details.</p></body></html>";

  if (error || !code) {
    g_warning ("native_auth: OAuth callback error: %s", error ? error : "no code");
    soup_server_message_set_status (msg, 400, NULL);
    soup_server_message_set_response (msg, "text/html", SOUP_MEMORY_STATIC, html_err, strlen (html_err));
    g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
    goto cleanup;
  }

  if (g_strcmp0 (state, self->state_nonce) != 0) {
    g_warning ("native_auth: OAuth state mismatch, possible CSRF attempt");
    soup_server_message_set_status (msg, 400, NULL);
    soup_server_message_set_response (msg, "text/html", SOUP_MEMORY_STATIC, html_err, strlen (html_err));
    g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
    goto cleanup;
  }

  soup_server_message_set_status (msg, 200, NULL);
  soup_server_message_set_response (msg, "text/html", SOUP_MEMORY_STATIC, html_ok, strlen (html_ok));
  exchange_code (self, code);

cleanup:
  soup_server_remove_handler (server, "/login");
  soup_server_disconnect (server);
  if (self->redirect_server == server)
    g_clear_object (&self->redirect_server);
}

/* ── Public API ───────────────────────────────────────────────────────────── */

gboolean
native_auth_has_valid_token (NativeAuth *self)
{
  g_return_val_if_fail (NATIVEAUTH_IS_AUTH (self), FALSE);
  if (!self->access_token && !load_tokens (self))
    return FALSE;
  return (g_get_real_time () / G_USEC_PER_SEC) < self->expires_at;
}

gboolean
native_auth_has_credentials (NativeAuth *self)
{
  g_return_val_if_fail (NATIVEAUTH_IS_AUTH (self), FALSE);

  /* Deliberately weaker than has_valid_token(): an *expired* access token with
   * a refresh token still beside it needs no user interaction at all, because
   * the refresh happens silently. Callers deciding whether to put a sign-in
   * screen in the user's way must ask this, not has_valid_token() -- access
   * tokens last an hour, so gating a login prompt on validity means prompting
   * roughly hourly for an account that never actually signed out. */
  if (!self->access_token && !self->refresh_token && !load_tokens (self))
    return FALSE;
  return self->access_token != NULL || self->refresh_token != NULL;
}

const gchar *
native_auth_get_token (NativeAuth *self)
{
  g_return_val_if_fail (NATIVEAUTH_IS_AUTH (self), NULL);
  return self->access_token;
}

void
native_auth_begin (NativeAuth *self)
{
  g_return_if_fail (NATIVEAUTH_IS_AUTH (self));
  self->allow_browser = TRUE;
  cancel_attempt (self);

  g_free (self->code_verifier);
  g_free (self->state_nonce);
  self->code_verifier = generate_random_base64url (64);
  self->state_nonce   = generate_random_base64url (16);

  g_autofree gchar *code_challenge = sha256_base64url (self->code_verifier);

  g_autoptr(GError) err = NULL;
  self->redirect_server = soup_server_new (NULL, NULL);
  soup_server_add_handler (self->redirect_server, "/login", on_callback_request,
                           auth_attempt_new (self), auth_attempt_free);

  if (!soup_server_listen_local (self->redirect_server, NATIVE_AUTH_REDIRECT_PORT,
                                 SOUP_SERVER_LISTEN_IPV4_ONLY, &err)) {
    g_warning ("native_auth: could not bind OAuth listener on port %d: %s",
              NATIVE_AUTH_REDIRECT_PORT, err ? err->message : "unknown");
    g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
    g_clear_object (&self->redirect_server);
    return;
  }

  g_autofree gchar *encoded_scopes = g_uri_escape_string (NATIVE_AUTH_SCOPES, NULL, FALSE);
  g_autofree gchar *encoded_redirect = g_uri_escape_string (NATIVE_AUTH_REDIRECT_URI, NULL, FALSE);

  g_autofree gchar *url =
    g_strdup_printf ("%s?response_type=code&client_id=%s&scope=%s&redirect_uri=%s"
                     "&state=%s&code_challenge_method=S256&code_challenge=%s",
                     SPOTIFY_AUTH_URL, NATIVE_AUTH_CLIENT_ID, encoded_scopes, encoded_redirect,
                     self->state_nonce, code_challenge);

  g_message ("native_auth: opening browser for Spotify authorization "
            "(keymaster client_id, port %d)...", NATIVE_AUTH_REDIRECT_PORT);
#ifdef G_OS_WIN32
  /* g_app_info_launch_default_for_uri() does not work on Windows: GIO's win32
   * GAppInfo asserts on the NULL GAppLaunchContext that is legal everywhere
   * else --
   *   g_app_launch_context_get_startup_notify_id: assertion
   *   'G_IS_APP_LAUNCH_CONTEXT (context)' failed
   * -- and the browser never opens, so sign-in cannot complete at all.
   * ShellExecuteW is the platform's own "open this with whatever handles it"
   * and needs no launch context. */
  {
    g_autofree gunichar2 *wurl = g_utf8_to_utf16 (url, -1, NULL, NULL, NULL);
    if (wurl) {
      HINSTANCE rc = ShellExecuteW (NULL, L"open", (LPCWSTR) wurl,
                                    NULL, NULL, SW_SHOWNORMAL);
      /* >32 means success; anything else is an error code. Say so loudly and
       * print the URL, so a failure here is recoverable by hand rather than
       * looking like the app simply ignored the button. */
      if ((INT_PTR) rc <= 32)
        g_warning ("native_auth: could not open a browser (ShellExecute code %d). "
                   "Open this URL manually:\n%s", (int) (INT_PTR) rc, url);
    }
  }
#else
  if (!g_app_info_launch_default_for_uri (url, NULL, &err)) {
    g_warning ("native_auth: could not open the default browser: %s",
               err ? err->message : "unknown error");
    cancel_attempt (self);
    g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
  }
#endif
}

void
native_auth_refresh (NativeAuth *self)
{
  g_return_if_fail (NATIVEAUTH_IS_AUTH (self));
  if (!self->refresh_token) { native_auth_begin (self); return; }
  cancel_attempt (self);

  SoupMessage *msg = soup_message_new (SOUP_METHOD_POST, SPOTIFY_TOKEN_URL);

  g_autofree gchar *body =
    g_strdup_printf ("grant_type=refresh_token&refresh_token=%s&client_id=%s",
                     self->refresh_token, NATIVE_AUTH_CLIENT_ID);

  GBytes *bytes = g_bytes_new (body, strlen (body));
  soup_message_set_request_body_from_bytes (msg, "application/x-www-form-urlencoded", bytes);
  g_bytes_unref (bytes);

  self->token_cancel = g_cancellable_new ();
  soup_session_send_and_read_async (self->session, msg, G_PRIORITY_DEFAULT,
                                    self->token_cancel, on_token_response,
                                    auth_attempt_new (self));
  g_object_unref (msg);
}

void
native_auth_refresh_silent (NativeAuth *self)
{
  g_return_if_fail (NATIVEAUTH_IS_AUTH (self));
  self->allow_browser = FALSE;
  if (!self->refresh_token) {
    g_signal_emit (self, signals[SIG_COMPLETED], 0, FALSE);
    return;
  }
  native_auth_refresh (self);
}

/* ── GObject ──────────────────────────────────────────────────────────────── */

static void
native_auth_dispose (GObject *object)
{
  NativeAuth *self = NATIVEAUTH_AUTH (object);
  cancel_attempt (self);
  g_clear_object (&self->session);
  g_clear_object (&self->redirect_server);
  G_OBJECT_CLASS (native_auth_parent_class)->dispose (object);
}

static void
native_auth_finalize (GObject *object)
{
  NativeAuth *self = NATIVEAUTH_AUTH (object);
  g_free (self->code_verifier);
  g_free (self->state_nonce);
  g_free (self->access_token);
  g_free (self->refresh_token);
  G_OBJECT_CLASS (native_auth_parent_class)->finalize (object);
}

static void
native_auth_class_init (NativeAuthClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->dispose  = native_auth_dispose;
  object_class->finalize = native_auth_finalize;

  signals[SIG_COMPLETED] =
    g_signal_new ("completed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_BOOLEAN);
}

static void
native_auth_init (NativeAuth *self)
{
  self->allow_browser = TRUE;
  self->session = soup_session_new_with_options ("user-agent", "spotify-native/" APP_VERSION, NULL);
  spotifygtk_soup_session_configure_tls (self->session);
}

NativeAuth *
native_auth_new (void)
{
  return g_object_new (NATIVEAUTH_TYPE_AUTH, NULL);
}
