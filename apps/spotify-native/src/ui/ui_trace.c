#include "ui_trace.h"
#ifdef SPOTIFYGTK_VERBOSE
#include <adwaita.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <fcntl.h>
#include <string.h>

#ifndef TRACE_QUEUE_LIMIT
#define TRACE_QUEUE_LIMIT 8192
#endif
#ifndef TRACE_FILE_LIMIT
#define TRACE_FILE_LIMIT (64u * 1024u * 1024u)
#endif
typedef struct { guint signal; gulong hook; } TraceHook;
static GArray *hooks;
static GAsyncQueue *records;
static GThread *writer;
static gchar *path;
static gint active, dropped;
static guint next_widget_id;
static guint64 sequence;
static GdkEvent *last_event;

static FILE *
open_trace (gboolean rotate)
{
  if (rotate) {
    g_autofree gchar *previous = g_strconcat (path, ".prev", NULL);
    g_autofree gchar *older = g_strconcat (path, ".older", NULL);
    g_remove (older); g_rename (previous, older); g_rename (path, previous);
  }
  int fd = g_open (path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) return NULL;
  FILE *stream = fdopen (fd, "w");
  if (!stream) g_close (fd, NULL);
  else g_chmod (path, 0600);
  return stream;
}

static gpointer
write_records (gpointer data)
{
  FILE *stream = data;
  gsize bytes = 0;
  /* Sleep on the queue when idle; drain bursts before flushing. Neither
   * pointer events nor filesystem latency add synchronous I/O to GTK. */
  gpointer item = g_async_queue_pop (records);
  for (;;) {
    gboolean stop = item == GINT_TO_POINTER (1);
    if (!stop) {
      gchar *line = item;
      gsize length = strlen (line);
      if (stream && bytes + length > TRACE_FILE_LIMIT) {
        fclose (stream); stream = open_trace (TRUE); bytes = 0;
        if (!stream) g_warning ("ui-trace: cannot reopen rotated log");
      }
      if (stream && fwrite (line, 1, length, stream) == length) bytes += length;
      else {
        if (stream) { fclose (stream); stream = NULL; g_warning ("ui-trace: write failed"); }
        g_atomic_int_inc (&dropped);
      }
      g_free (line);
    }
    gint lost = g_atomic_int_exchange (&dropped, 0);
    if (stream && lost && bytes + 128 > TRACE_FILE_LIMIT) {
      fclose (stream); stream = open_trace (TRUE); bytes = 0;
      if (!stream) g_warning ("ui-trace: cannot reopen rotated log");
    }
    if (stream && lost) {
      int n = fprintf (stream, "ui-trace: dropped=%d reason=queue-or-write-overload\n", lost);
      if (n > 0) bytes += n;
    }
    if (stop) break;
    item = g_async_queue_try_pop (records);
    if (!item) {
      if (stream) fflush (stream);
      item = g_async_queue_pop (records);
    }
  }
  if (stream) { fflush (stream); fclose (stream); }
  return NULL;
}

static guint
widget_id (GtkWidget *widget)
{
  if (!widget) return 0;
  guint id = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (widget), "ui-trace-id"));
  if (!id) { id = ++next_widget_id; g_object_set_data (G_OBJECT (widget), "ui-trace-id", GUINT_TO_POINTER (id)); }
  return id;
}

static gchar *
safe_text (const gchar *text)
{
  g_autofree gchar *short_text = g_strndup (text ?: "", 160);
  g_autofree gchar *valid = g_utf8_make_valid (short_text, -1);
  g_autofree gchar *lower = g_ascii_strdown (valid, -1);
  const gchar *sensitive[] = { "password", "bearer ", "token", "secret", "authorization", "cookie" };
  for (guint i = 0; i < G_N_ELEMENTS (sensitive); i++)
    if (strstr (lower, sensitive[i])) return g_strdup ("<redacted>");
  return g_strescape (valid, NULL);
}

static const gchar *
button_caption (GtkWidget *widget, guint depth)
{
  if (!widget || depth > 4 || GTK_IS_EDITABLE (widget) || GTK_IS_TEXT_VIEW (widget)) return NULL;
  if (GTK_IS_LABEL (widget)) return gtk_label_get_text (GTK_LABEL (widget));
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child)) {
    const gchar *caption = button_caption (child, depth + 1);
    if (caption && *caption) return caption;
  }
  return NULL;
}

static gchar *
describe_widget (GtkWidget *widget)
{
  if (!widget) return g_strdup ("none");
  g_autofree gchar *name = safe_text (gtk_widget_get_name (widget));
  GtkWidget *control = widget;
  for (guint i = 0; control && !GTK_IS_BUTTON (control) && !GTK_IS_ACTIONABLE (control) && i < 5; i++)
    control = gtk_widget_get_parent (control);
  const gchar *caption = control && (GTK_IS_BUTTON (control) || GTK_IS_ACTIONABLE (control)) ? button_caption (control, 0) : NULL;
  g_autofree gchar *label = safe_text (caption);
  const gchar *action = GTK_IS_ACTIONABLE (widget) ? gtk_actionable_get_action_name (GTK_ACTIONABLE (widget)) : NULL;
  g_autofree gchar *safe_action = safe_text (action);
  GString *ancestry = g_string_new (NULL);
  GtkWidget *ancestor = gtk_widget_get_parent (widget);
  for (guint i = 0; ancestor && i < 5; i++, ancestor = gtk_widget_get_parent (ancestor))
    g_string_append_printf (ancestry, "/%s#%u", G_OBJECT_TYPE_NAME (ancestor), widget_id (ancestor));
  gchar *result = g_strdup_printf ("%s#%u name=\"%s\" label=\"%s\" action=\"%s\" ancestors=%s",
      G_OBJECT_TYPE_NAME (widget), widget_id (widget), name, label, safe_action, ancestry->str);
  g_string_free (ancestry, TRUE);
  return result;
}

static void
record (const gchar *kind, GtkWidget *widget, const gchar *details)
{
  if (!g_atomic_int_get (&active)) return;
  if (g_async_queue_length (records) >= TRACE_QUEUE_LIMIT) { g_atomic_int_inc (&dropped); return; }
  g_autoptr(GDateTime) now = g_date_time_new_now_local ();
  g_autofree gchar *stamp = g_date_time_format (now, "%Y-%m-%dT%H:%M:%S");
  g_autofree gchar *zone = g_date_time_format (now, "%z");
  g_autofree gchar *target = describe_widget (widget);
  gchar *line = g_strdup_printf ("%s.%06d%s mono_us=%" G_GINT64_FORMAT " seq=%" G_GUINT64_FORMAT
      " kind=%s target=%s %s\n", stamp, g_date_time_get_microsecond (now), zone,
      g_get_monotonic_time (), ++sequence, kind, target, details ?: "");
  g_async_queue_push (records, line);
}

static gboolean
text_focus (GtkWidget *scope)
{
  GtkWidget *focus = NULL;
  if (ADW_IS_DIALOG (scope)) focus = adw_dialog_get_focus (ADW_DIALOG (scope));
  GtkRoot *root = gtk_widget_get_root (scope);
  if (!focus && root) focus = gtk_root_get_focus (root);
  for (; focus; focus = gtk_widget_get_parent (focus))
    if (GTK_IS_EDITABLE (focus) || GTK_IS_TEXT_VIEW (focus) || GTK_IS_PASSWORD_ENTRY (focus)) return TRUE;
  return FALSE;
}

static gboolean
input_event (GtkEventControllerLegacy *controller, GdkEvent *event, gpointer data)
{
  if (!g_atomic_int_get (&active) || event == last_event) return GDK_EVENT_PROPAGATE;
  if (last_event) gdk_event_unref (last_event);
  last_event = gdk_event_ref (event);
  GtkWidget *scope = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (controller));
  GtkWidget *target = scope;
  double x = 0, y = 0;
  gboolean positioned = gdk_event_get_position (event, &x, &y);
  if (positioned) {
    GtkNative *native = gtk_widget_get_native (scope);
    if (native) {
      double dx, dy; gtk_native_get_surface_transform (native, &dx, &dy);
      graphene_point_t point = GRAPHENE_POINT_INIT (x - dx, y - dy), local;
      if (gtk_widget_compute_point (GTK_WIDGET (native), scope, &point, &local)) {
        x = local.x; y = local.y;
      }
    }
    GtkWidget *picked = gtk_widget_pick (scope, x, y, GTK_PICK_DEFAULT);
    if (picked) target = picked;
  } else {
    GtkRoot *root = gtk_widget_get_root (scope);
    if (root && gtk_root_get_focus (root)) target = gtk_root_get_focus (root);
  }
  GdkEventType type = gdk_event_get_event_type (event);
  g_autoptr(GString) details = g_string_new (NULL);
  g_string_append_printf (details, "gdk_ms=%u event_type=%d scope=%s#%u x=%.3f y=%.3f modifiers=0x%x",
      gdk_event_get_time (event), type, G_OBJECT_TYPE_NAME (scope), widget_id (scope), x, y, gdk_event_get_modifier_state (event));
  const gchar *kind = "other-input";
  switch (type) {
    case GDK_MOTION_NOTIFY: kind = "motion"; break;
    case GDK_ENTER_NOTIFY: kind = "pointer-enter"; break;
    case GDK_LEAVE_NOTIFY: kind = "pointer-leave"; break;
    case GDK_BUTTON_PRESS: case GDK_BUTTON_RELEASE:
      kind = type == GDK_BUTTON_PRESS ? "button-press" : "button-release";
      g_string_append_printf (details, " button=%u", gdk_button_event_get_button (event)); break;
    case GDK_SCROLL: {
      double dx, dy; gdk_scroll_event_get_deltas (event, &dx, &dy); kind = "scroll";
      g_string_append_printf (details, " delta_x=%.3f delta_y=%.3f direction=%d", dx, dy, gdk_scroll_event_get_direction (event)); break;
    }
    case GDK_KEY_PRESS: case GDK_KEY_RELEASE: {
      kind = type == GDK_KEY_PRESS ? "key-press" : "key-release";
      guint key = gdk_key_event_get_keyval (event);
      gunichar ch = gdk_keyval_to_unicode (key);
      gboolean shortcut = !text_focus (scope) && (gdk_event_get_modifier_state (event) & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK));
      const gchar *key_name = ch && g_unichar_isprint (ch) && !shortcut
          && !(key == GDK_KEY_space && !text_focus (scope)) ? "<text-redacted>" : gdk_keyval_name (key);
      g_string_append_printf (details, " key=%s", key_name ?: "unknown"); break;
    }
    case GDK_TOUCH_BEGIN: kind = "touch-begin"; break;
    case GDK_TOUCH_UPDATE: kind = "touch-update"; break;
    case GDK_TOUCH_END: kind = "touch-end"; break;
    case GDK_TOUCH_CANCEL: kind = "touch-cancel"; break;
    default: break;
  }
  record (kind, target, details->str);
  (void)data;
  return GDK_EVENT_PROPAGATE;
}

static void
property_changed (GObject *object, GParamSpec *pspec, gpointer data)
{
  g_autofree gchar *value = NULL;
  if (GTK_IS_SWITCH (object)) value = g_strdup_printf ("active=%d", gtk_switch_get_active (GTK_SWITCH (object)));
  else if (GTK_IS_DROP_DOWN (object)) value = g_strdup_printf ("selected=%u", gtk_drop_down_get_selected (GTK_DROP_DOWN (object)));
  else value = g_strdup_printf ("focused=%d", gtk_widget_has_focus (GTK_WIDGET (object)));
  record (pspec->name, GTK_WIDGET (object), value);
  (void)data;
}

static gboolean semantic_hook (GSignalInvocationHint *, guint, const GValue *, gpointer);
static void add_hook (GType, const gchar *, GSignalEmissionHook);

static gboolean
mapped_hook (GSignalInvocationHint *hint, guint n, const GValue *values, gpointer data)
{
  GtkWidget *widget = g_value_get_object (&values[0]);
  /* Internal menu controls need not subclass GtkButton. Discover their
   * semantic signals when mapped, once per signal ID, using public GObject. */
  add_hook (G_OBJECT_TYPE (widget), "clicked", semantic_hook);
  add_hook (G_OBJECT_TYPE (widget), "activate", semantic_hook);
  gboolean root = GTK_IS_WINDOW (widget) || GTK_IS_POPOVER (widget) || ADW_IS_DIALOG (widget);
  if (root && !g_object_get_data (G_OBJECT (widget), "ui-trace-capture")) {
    GtkEventController *controller = gtk_event_controller_legacy_new ();
    gtk_event_controller_set_propagation_phase (controller, GTK_PHASE_CAPTURE);
    g_signal_connect (controller, "event", G_CALLBACK (input_event), NULL);
    gtk_widget_add_controller (widget, controller);
    g_object_set_data (G_OBJECT (widget), "ui-trace-capture", GINT_TO_POINTER (1));
  }
  if (!g_object_get_data (G_OBJECT (widget), "ui-trace-properties")) {
    if (GTK_IS_SWITCH (widget)) g_signal_connect (widget, "notify::active", G_CALLBACK (property_changed), NULL);
    if (GTK_IS_DROP_DOWN (widget)) g_signal_connect (widget, "notify::selected", G_CALLBACK (property_changed), NULL);
    if (gtk_widget_get_focusable (widget)) g_signal_connect (widget, "notify::has-focus", G_CALLBACK (property_changed), NULL);
    g_object_set_data (G_OBJECT (widget), "ui-trace-properties", GINT_TO_POINTER (1));
  }
  if (root) record (hint->signal_id == g_signal_lookup ("map", GTK_TYPE_WIDGET) ? "map" : "unmap", widget, "");
  (void)n; (void)data;
  return TRUE;
}

static gboolean
semantic_hook (GSignalInvocationHint *hint, guint n, const GValue *values, gpointer data)
{
  GtkWidget *widget = g_value_get_object (&values[0]);
  const gchar *signal = g_signal_name (hint->signal_id);
  g_autofree gchar *details = NULL;
  if (GTK_IS_TOGGLE_BUTTON (widget)) details = g_strdup_printf ("active=%d", gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (widget)));
  else if (GTK_IS_RANGE (widget)) details = g_strdup_printf ("value=%.6f", gtk_range_get_value (GTK_RANGE (widget)));
  else if (GTK_IS_SPIN_BUTTON (widget)) details = g_strdup_printf ("value=%.6f", gtk_spin_button_get_value (GTK_SPIN_BUTTON (widget)));
  else if (n > 1 && G_VALUE_HOLDS_UINT (&values[1])) details = g_strdup_printf ("position=%u", g_value_get_uint (&values[1]));
  record (signal, widget, details);
  (void)data;
  return TRUE;
}

static void
add_hook (GType type, const gchar *name, GSignalEmissionHook callback)
{
  gpointer klass = g_type_class_ref (type);
  guint signal = g_signal_lookup (name, type);
  if (signal) {
    GSignalQuery query;
    g_signal_query (signal, &query);
    if (query.signal_flags & G_SIGNAL_NO_HOOKS) { g_type_class_unref (klass); return; }
    for (guint i = 0; i < hooks->len; i++)
      if (g_array_index (hooks, TraceHook, i).signal == signal) { g_type_class_unref (klass); return; }
    TraceHook h = { signal, g_signal_add_emission_hook (signal, 0, callback, NULL, NULL) };
    if (h.hook) g_array_append_val (hooks, h);
  }
  g_type_class_unref (klass);
}

static gboolean
action_hook (GSignalInvocationHint *hint, guint n, const GValue *values, gpointer data)
{
  GAction *action = g_value_get_object (&values[0]);
  g_autofree gchar *name = safe_text (g_action_get_name (action));
  g_autofree gchar *details = g_strdup_printf ("name=\"%s\" parameters=omitted", name);
  record (g_signal_name (hint->signal_id), NULL, details);
  (void)n; (void)data;
  return TRUE;
}

void
spotifygtk_ui_trace_init (const char *main_log_path)
{
  if (writer || !main_log_path) return;
  g_autofree gchar *directory = g_path_get_dirname (main_log_path);
  path = g_build_filename (directory, "spotify-native-ui.log", NULL);
  FILE *stream = open_trace (TRUE);
  if (!stream) { g_warning ("ui-trace: cannot open diagnostic log"); g_clear_pointer (&path, g_free); return; }
  records = g_async_queue_new ();
  hooks = g_array_new (FALSE, FALSE, sizeof (TraceHook));
  writer = g_thread_new ("ui-trace-writer", write_records, stream);
  g_atomic_int_set (&active, TRUE);
  add_hook (G_TYPE_SIMPLE_ACTION, "activate", action_hook);
  add_hook (G_TYPE_SIMPLE_ACTION, "change-state", action_hook);
  add_hook (GTK_TYPE_WIDGET, "map", mapped_hook);
  add_hook (GTK_TYPE_WIDGET, "unmap", mapped_hook);
  add_hook (GTK_TYPE_BUTTON, "clicked", semantic_hook);
  add_hook (GTK_TYPE_TOGGLE_BUTTON, "toggled", semantic_hook);
  add_hook (GTK_TYPE_RANGE, "value-changed", semantic_hook);
  add_hook (GTK_TYPE_SPIN_BUTTON, "value-changed", semantic_hook);
  add_hook (GTK_TYPE_LIST_VIEW, "activate", semantic_hook);
  add_hook (GTK_TYPE_GRID_VIEW, "activate", semantic_hook);
  add_hook (GTK_TYPE_ENTRY, "activate", semantic_hook);
  add_hook (GTK_TYPE_SEARCH_ENTRY, "activate", semantic_hook);
  record ("trace-start", NULL, "motion=all-delivered-events text=redacted queue=8192 rotation=3x64MiB");
  g_message ("ui-trace: verbose input/action capture enabled (spotify-native-ui.log)");
}

void
spotifygtk_ui_trace_shutdown (void)
{
  if (!writer) return;
  record ("trace-stop", NULL, "");
  g_atomic_int_set (&active, FALSE);
  for (guint i = 0; i < hooks->len; i++) { TraceHook *h = &g_array_index (hooks, TraceHook, i); g_signal_remove_emission_hook (h->signal, h->hook); }
  g_array_unref (hooks); hooks = NULL;
  g_async_queue_push (records, GINT_TO_POINTER (1));
  g_thread_join (writer); writer = NULL;
  g_async_queue_unref (records); records = NULL;
  if (last_event) { gdk_event_unref (last_event); last_event = NULL; }
  g_clear_pointer (&path, g_free);
}
#endif
