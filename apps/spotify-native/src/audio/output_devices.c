#include "config.h"
#include "output.h"
#if HAVE_PULSE
#include <pulse/pulseaudio.h>
#endif
#if HAVE_ALSA
#include <alsa/asoundlib.h>
#endif

void
spotifygtk_audio_device_free (gpointer data)
{
  SpotifyAudioDevice *device = data;
  g_free (device->id);
  g_free (device->name);
  g_free (device);
}
static void
add_device (GPtrArray *devices, const gchar *backend, const gchar *id,
            const gchar *name)
{
  if ((id && (strlen (id) > 1024 || !g_utf8_validate (id, -1, NULL)))
      || devices->len >= 256)
    return;
  SpotifyAudioDevice *device = g_new0 (SpotifyAudioDevice, 1);
  device->id = backend ? g_strconcat (backend, ":", id, NULL) : g_strdup ("");
  g_autofree gchar *valid_name
      = g_utf8_make_valid (name ? name : "Unknown device", -1);
  const gchar *end
      = strlen (valid_name) > 4096
            ? g_utf8_find_prev_char (valid_name, valid_name + 4096)
            : valid_name + strlen (valid_name);
  device->name = g_strndup (valid_name, end - valid_name);
  g_ptr_array_add (devices, device);
}
#if HAVE_PULSE
typedef struct
{
  GPtrArray *devices;
  gboolean complete;
} PulseEnumeration;
static void
pulse_sink_info (pa_context *context, const pa_sink_info *info, int end,
                 void *data)
{
  PulseEnumeration *enumeration = data;
  if (end)
    enumeration->complete = TRUE;
  else if (info && info->name)
    add_device (enumeration->devices, "pulse", info->name,
                info->description ?: info->name);
  (void)context;
}
#endif
static void
enumerate_worker (GTask *task, gpointer source, gpointer data,
                  GCancellable *cancel)
{
  GPtrArray *devices
      = g_ptr_array_new_with_free_func (spotifygtk_audio_device_free);
  add_device (devices, NULL, "", "System default · automatic backend");
#if HAVE_PULSE
  pa_mainloop *loop = pa_mainloop_new ();
  pa_context *context = pa_context_new (pa_mainloop_get_api (loop),
                                        "SpotifyGTK device discovery");
  if (pa_context_connect (context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) >= 0)
    {
      gint64 deadline = g_get_monotonic_time () + 3 * G_USEC_PER_SEC;
      pa_operation *operation = NULL;
      PulseEnumeration enumeration = { devices, FALSE };
      while (g_get_monotonic_time () < deadline
             && !g_cancellable_is_cancelled (cancel))
        {
          pa_mainloop_iterate (loop, 0, NULL);
          pa_context_state_t state = pa_context_get_state (context);
          if (!PA_CONTEXT_IS_GOOD (state))
            break;
          if (state == PA_CONTEXT_READY && !operation)
            operation = pa_context_get_sink_info_list (
                context, pulse_sink_info, &enumeration);
          if (enumeration.complete)
            break;
          g_usleep (1000);
        }
      if (operation)
        {
          pa_operation_cancel (operation);
          pa_operation_unref (operation);
        }
    }
  pa_context_disconnect (context);
  pa_context_unref (context);
  pa_mainloop_free (loop);
#endif
#if HAVE_ALSA
  void **hints = NULL;
  if (snd_device_name_hint (-1, "pcm", &hints) >= 0)
    {
      for (guint i = 0; hints && hints[i] && devices->len < 256; i++)
        {
          char *name = snd_device_name_get_hint (hints[i], "NAME");
          char *description = snd_device_name_get_hint (hints[i], "DESC");
          char *direction = snd_device_name_get_hint (hints[i], "IOID");
          if (name && g_strcmp0 (direction, "Input")
              && g_strcmp0 (name, "null"))
            add_device (devices, "alsa", name, description ?: name);
          free (name);
          free (description);
          free (direction);
        }
      snd_device_name_free_hint (hints);
    }
#endif
  g_task_return_pointer (task, devices, (GDestroyNotify)g_ptr_array_unref);
  (void)source;
  (void)data;
}
void
spotifygtk_output_list_devices_async (GCancellable *cancel,
                                      GAsyncReadyCallback callback,
                                      gpointer data)
{
  GTask *task = g_task_new (NULL, cancel, callback, data);
  g_task_run_in_thread (task, enumerate_worker);
  g_object_unref (task);
}
GPtrArray *
spotifygtk_output_list_devices_finish (GAsyncResult *result, GError **error)
{
  return g_task_propagate_pointer (G_TASK (result), error);
}
