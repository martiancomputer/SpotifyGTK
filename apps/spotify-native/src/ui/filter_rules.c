#include "filter_rules.h"
#include <stdlib.h>
#include <string.h>
#define MAX_LIST_BYTES (64u * 1024u * 1024u)
#define MAX_RULES 2000000u
static gint
rule_compare (gconstpointer a, gconstpointer b)
{
  const Rule *x = a, *y = b;
  if (x->kind != y->kind)
    return x->kind < y->kind ? -1 : 1;
  return memcmp (x->id, y->id, 22);
}
static gboolean
parse_identifier (const gchar *line, Rule *rule)
{
  const gchar *names[] = { "artist:", "album:", "track:" };
  memset (rule, 0, sizeof *rule);
  if (g_str_has_prefix (line, "@@"))
    {
      rule->exception = 1;
      line += 2;
    }
  for (guint i = 0; i < 3; i++)
    {
      if (!g_str_has_prefix (line, names[i]))
        continue;
      const gchar *id = line + strlen (names[i]);
      if (strlen (id) != 22)
        return FALSE;
      for (guint j = 0; j < 22; j++)
        if (!g_ascii_isalnum (id[j]))
          return FALSE;
      rule->kind = i;
      memcpy (rule->id, id, 22);
      return TRUE;
    }
  return FALSE;
}
static void
metadata (gchar **field, const gchar *value)
{
  g_free (*field);
  *field = g_strdup (g_strstrip ((gchar *)value));
}
SpotifyGtkFilterList *
spotifygtk_filter_list_parse (const gchar *text, gsize length, GError **error)
{
  if (!text || length > MAX_LIST_BYTES || memchr (text, 0, length)
      || !g_utf8_validate (text, length, NULL))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                           "Invalid or oversized filter list");
      return NULL;
    }
  SpotifyGtkFilterList *list = g_new0 (SpotifyGtkFilterList, 1);
  list->rules = g_array_new (FALSE, FALSE, sizeof (Rule));
  gboolean version = FALSE;
  const gchar *cursor = text, *end = text + length;
  while (cursor < end)
    {
      const gchar *newline = memchr (cursor, '\n', end - cursor);
      gsize size = newline ? (gsize)(newline - cursor) : (gsize)(end - cursor);
      if (size > 4096)
        goto invalid;
      g_autofree gchar *line = g_strndup (cursor, size);
      g_strstrip (line);
      cursor = newline ? newline + 1 : end;
      if (!*line)
        continue;
      if (!version)
        {
          if (g_strcmp0 (line, "! SpotifyGTK Filter List 1"))
            goto invalid;
          version = TRUE;
          continue;
        }
      if (line[0] == '!' || line[0] == '#')
        {
          if (g_str_has_prefix (line, "! Title:"))
            metadata (&list->title, line + 8);
          else if (g_str_has_prefix (line, "! Maintainer:"))
            metadata (&list->maintainer, line + 13);
          else if (g_str_has_prefix (line, "! Description:"))
            metadata (&list->description, line + 14);
          else if (g_str_has_prefix (line, "! Evidence:"))
            metadata (&list->evidence, line + 11);
          else if (g_str_has_prefix (line, "! Updated:"))
            metadata (&list->updated, line + 10);
          continue;
        }
      Rule rule;
      if (!parse_identifier (line, &rule) || list->rules->len >= MAX_RULES)
        goto invalid;
      g_array_append_val (list->rules, rule);
    }
  if (!version)
    goto invalid;
  g_array_sort (list->rules, rule_compare);
  guint used = 0;
  for (guint i = 0; i < list->rules->len; i++)
    {
      Rule rule = g_array_index (list->rules, Rule, i);
      if (used
          && rule_compare (&g_array_index (list->rules, Rule, used - 1), &rule)
                 == 0)
        g_array_index (list->rules, Rule, used - 1).exception
            |= rule.exception;
      else
        g_array_index (list->rules, Rule, used++) = rule;
    }
  Rule *compact = (Rule *)g_array_free (list->rules, FALSE);
  if (used)
    {
      compact = g_realloc_n (compact, used, sizeof (Rule));
      list->rules = g_array_new_take (compact, used, FALSE, sizeof (Rule));
    }
  else
    {
      g_free (compact);
      list->rules = g_array_new (FALSE, FALSE, sizeof (Rule));
    }
  if (!list->title)
    list->title = g_strdup ("Untitled subscription");
  return list;
invalid:
  spotifygtk_filter_list_free (list);
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                       "Invalid rule or unsupported list format");
  return NULL;
}
void
spotifygtk_filter_list_free (SpotifyGtkFilterList *list)
{
  if (!list)
    return;
  g_array_unref (list->rules);
  g_free (list->title);
  g_free (list->maintainer);
  g_free (list->description);
  g_free (list->evidence);
  g_free (list->updated);
  g_free (list);
}
guint
spotifygtk_filter_list_rule_count (SpotifyGtkFilterList *list)
{
  return list ? list->rules->len : 0;
}
const gchar *
spotifygtk_filter_list_title (SpotifyGtkFilterList *list)
{
  return list ? list->title : "";
}
gint
spotifygtk_filter_list_lookup (SpotifyGtkFilterList *list, const gchar *uri)
{
  if (!list || !list->rules->len || !uri
      || !g_str_has_prefix (uri, "spotify:"))
    return 0;
  Rule key;
  if (!parse_identifier (uri + 8, &key))
    return 0;
  Rule *found = bsearch (&key, list->rules->data, list->rules->len,
                         sizeof (Rule), rule_compare);
  return found ? (found->exception ? -1 : 1) : 0;
}
