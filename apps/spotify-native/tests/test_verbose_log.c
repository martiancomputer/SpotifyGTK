/* Verify compile-time verbosity without depending on shell log filtering. */
#include <string.h>
#include "../src/log_file.c"

int
main (void)
{
  g_unsetenv ("G_MESSAGES_DEBUG");
  log_stream = tmpfile ();
  g_assert_nonnull (log_stream);
  g_log_set_writer_func (log_writer, NULL, NULL);
  g_debug ("fixture-debug-record");
  g_info ("fixture-info-record");
  rewind (log_stream);
  gchar contents[2048] = { 0 };
  gsize length = fread (contents, 1, sizeof contents - 1, log_stream);
  g_assert_cmpuint (length, >, 0);
  g_assert_nonnull (strstr (contents, "fixture-debug-record"));
  g_assert_nonnull (strstr (contents, "fixture-info-record"));
  fclose (log_stream); log_stream = NULL;
  return 0;
}
