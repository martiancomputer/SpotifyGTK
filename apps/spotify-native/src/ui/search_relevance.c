#include "search_relevance.h"
#include "spotify/session.h"
#include <string.h>

typedef struct
{
  SpotifyNativeTrack *track;
  gint score;
  guint order;
} SearchCandidate;

typedef struct
{
  gchar *key;
  guint field; /* 0 any, 1 artist, 2 track, 3 album */
} SearchTerm;

static gchar *
normalized (const gchar *text)
{
  g_autofree gchar *valid = g_utf8_make_valid (text ? text : "", -1);
  g_autofree gchar *fold = g_utf8_casefold (valid, -1);
  g_autofree gchar *decomposed = g_utf8_normalize (fold, -1, G_NORMALIZE_ALL);
  GString *out = g_string_new (NULL);
  for (const gchar *p = decomposed; *p; p = g_utf8_next_char (p))
    {
      gunichar ch = g_utf8_get_char (p);
      if (g_unichar_isalnum (ch))
        g_string_append_unichar (out, ch);
    }
  return g_string_free (out, FALSE);
}

static void
term_free (gpointer data)
{
  SearchTerm *term = data;
  g_free (term->key);
  g_free (term);
}

static gint
candidate_compare (gconstpointer a, gconstpointer b)
{
  const SearchCandidate *x = a, *y = b;
  if (x->score != y->score)
    return x->score > y->score ? -1 : 1;
  return (x->order > y->order) - (x->order < y->order);
}

GPtrArray *
spotifygtk_search_ranked (GPtrArray *tracks, const gchar *query,
                          SpotifyGtkSearchMode mode)
{
  GPtrArray *out = g_ptr_array_new ();
  g_autoptr (GPtrArray) terms = g_ptr_array_new_with_free_func (term_free);
  g_auto (GStrv) words = NULL;
  g_autofree gchar *valid = g_utf8_make_valid (query ? query : "", -1);
  if (!g_shell_parse_argv (valid, NULL, &words, NULL))
    words = g_strsplit_set (valid, " \t\r\n", -1);
  GString *combined = g_string_new (NULL);
  for (guint i = 0; words[i] && terms->len < 128; i++)
    {
      const gchar *word = words[i];
      guint field = 0;
      if (g_str_has_prefix (word, "artist:"))
        {
          field = 1;
          word += 7;
        }
      else if (g_str_has_prefix (word, "track:"))
        {
          field = 2;
          word += 6;
        }
      else if (g_str_has_prefix (word, "album:"))
        {
          field = 3;
          word += 6;
        }
      SearchTerm *term = g_new0 (SearchTerm, 1);
      term->key = normalized (word);
      term->field = field;
      if (!*term->key)
        {
          term_free (term);
          continue;
        }
      g_string_append (combined, term->key);
      g_ptr_array_add (terms, term);
    }
  g_autofree gchar *query_key = g_string_free (combined, FALSE);
  g_autoptr (GArray) scored
      = g_array_new (FALSE, FALSE, sizeof (SearchCandidate));
  g_autoptr (GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);
  for (guint i = 0; tracks && i < tracks->len; i++)
    {
      SpotifyNativeTrack *track = tracks->pdata[i];
      if (!track || !track->uri || g_hash_table_contains (seen, track->uri))
        continue;
      g_hash_table_add (seen, track->uri);
      if (mode == SPOTIFYGTK_SEARCH_STANDARD)
        {
          g_ptr_array_add (out, track);
          continue;
        }
      g_autofree gchar *artist = normalized (track->artists);
      g_autofree gchar *title = normalized (track->name);
      g_autofree gchar *album = normalized (track->album);
      g_autoptr (GPtrArray) artist_keys
          = g_ptr_array_new_with_free_func (g_free);
      g_ptr_array_add (artist_keys, g_strdup (artist));
      if (track->artist_credits
          && g_variant_is_of_type (track->artist_credits,
                                   G_VARIANT_TYPE ("a(ss)")))
        {
          GVariantIter credits;
          const gchar *credit_name, *credit_uri;
          g_variant_iter_init (&credits, track->artist_credits);
          while (artist_keys->len < 64
                 && g_variant_iter_next (&credits, "(&s&s)", &credit_name,
                                         &credit_uri))
            {
              g_autofree gchar *key = normalized (credit_name);
              gboolean duplicate = FALSE;
              for (guint j = 0; j < artist_keys->len; j++)
                duplicate |= g_str_equal (key, artist_keys->pdata[j]);
              if (!duplicate && *key)
                g_ptr_array_add (artist_keys, g_steal_pointer (&key));
            }
        }
      const gchar *fields[] = { NULL, artist, title, album };
      guint covered = 0;
      gint score = 0;
      gboolean artist_hit = FALSE, title_hit = FALSE;
      for (guint j = 0; j < terms->len; j++)
        {
          SearchTerm *term = terms->pdata[j];
          gboolean hit = FALSE;
          for (guint k = 1; k < G_N_ELEMENTS (fields); k++)
            {
              if (term->field && term->field != k)
                continue;
              if (strstr (fields[k], term->key))
                {
                  hit = TRUE;
                  artist_hit |= k == 1;
                  title_hit |= k == 2;
                  score += g_str_equal (fields[k], term->key) ? 80 : 20;
                }
            }
          if (!hit && (term->field == 0 || term->field == 1))
            {
              for (guint k = 1; k < artist_keys->len; k++)
                {
                  const gchar *alias = artist_keys->pdata[k];
                  if (strstr (alias, term->key))
                    {
                      hit = TRUE;
                      artist_hit = TRUE;
                      score += g_str_equal (alias, term->key) ? 80 : 20;
                      break;
                    }
                }
            }
          covered += hit;
        }
      if (mode == SPOTIFYGTK_SEARCH_STRICT && covered < terms->len)
        continue;
      score += covered * 200;
      if (terms->len && covered == terms->len)
        score += 1000;
      if (artist_hit && title_hit)
        score += 500;
      if (*query_key)
        {
          for (guint k = 1; k < artist_keys->len; k++)
            {
              g_autofree gchar *pair
                  = g_strconcat (artist_keys->pdata[k], title, NULL);
              if (g_str_equal (query_key, pair))
                {
                  score += 10000;
                  break;
                }
            }
          g_autofree gchar *artist_title = g_strconcat (artist, title, NULL);
          g_autofree gchar *title_artist = g_strconcat (title, artist, NULL);
          g_autofree gchar *artist_album = g_strconcat (artist, album, NULL);
          if (g_str_equal (query_key, artist_title)
              || g_str_equal (query_key, title_artist))
            score += 10000;
          else if (g_str_equal (query_key, artist_album))
            score += 5000;
          else if (g_str_equal (query_key, title))
            score += 1000;
        }
      SearchCandidate candidate = { track, score, i };
      g_array_append_val (scored, candidate);
    }
  g_array_sort (scored, candidate_compare);
  for (guint i = 0; i < scored->len; i++)
    g_ptr_array_add (out, g_array_index (scored, SearchCandidate, i).track);
  return out;
}
