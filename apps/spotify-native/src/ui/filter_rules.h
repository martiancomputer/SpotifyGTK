#pragma once
#include "content_filter.h"
typedef struct
{
  guint8 kind, exception;
  gchar id[22];
} Rule;
struct _SpotifyGtkFilterList
{
  GArray *rules;
  gchar *title, *maintainer, *description, *evidence, *updated;
};
