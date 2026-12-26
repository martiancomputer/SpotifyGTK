/* Exercise the actual application CSS and widgets without starting playback,
 * authentication, or a window session. All persistent state is temporary. */
#include "../src/player_service.h"

/* Model an already-buffered sink slot without starting a real output. */
static const gchar *
fixture_audible_position (SpotifyNativePlayerService *player, gint64 *position)
{
  const gchar *uri = g_object_get_data (G_OBJECT (player), "fixture-audible");
  if (!uri) return spotifygtk_player_service_get_audible_position (player, position);
  *position = 25885;
  return uri;
}
#define spotifygtk_player_service_get_audible_position fixture_audible_position
#include "../src/ui/window.c"
#undef spotifygtk_player_service_get_audible_position
#include "../src/ui/layout_policy.h"
#include "../src/ui/smooth_scroll.h"
#include "../src/ui/artwork_viewer.h"
#include "../src/ui/track_row.h"
#include "../src/ui/track_item.h"
#include "../src/ui/playback_indicator.h"
#include "../src/spotify/catalog_snapshot.h"

static void
settle (void)
{
  gint64 until = g_get_monotonic_time () + 600 * 1000;
  while (g_get_monotonic_time () < until) {
    while (g_main_context_iteration (NULL, FALSE));
    g_usleep (1000);
  }
}

static GtkWidget *
find_label (GtkWidget *root, const gchar *text)
{
  if (GTK_IS_LABEL (root) &&
      g_strcmp0 (gtk_label_get_text (GTK_LABEL (root)), text) == 0)
    return root;
  for (GtkWidget *child = gtk_widget_get_first_child (root); child;
       child = gtk_widget_get_next_sibling (child)) {
    GtkWidget *found = find_label (child, text);
    if (found) return found;
  }
  return NULL;
}

static GtkWidget *
find_class (GtkWidget *root, const gchar *name)
{
  if (gtk_widget_has_css_class (root, name)) return root;
  for (GtkWidget *child = gtk_widget_get_first_child (root); child;
       child = gtk_widget_get_next_sibling (child)) {
    GtkWidget *found = find_class (child, name);
    if (found) return found;
  }
  return NULL;
}

static GtkWidget *
find_type (GtkWidget *root, GType type)
{
  if (g_type_is_a (G_OBJECT_TYPE (root), type)) return root;
  for (GtkWidget *child = gtk_widget_get_first_child (root); child;
       child = gtk_widget_get_next_sibling (child)) {
    GtkWidget *found = find_type (child, type);
    if (found) return found;
  }
  return NULL;
}

static GtkWidget *
button_for (GtkWidget *root, const gchar *text)
{
  GtkWidget *label = find_label (root, text);
  g_assert_nonnull (label);
  GtkWidget *button = gtk_widget_get_ancestor (label, GTK_TYPE_BUTTON);
  g_assert_nonnull (button);
  return button;
}

static graphene_rect_t
bounds (GtkWidget *child, GtkWidget *root)
{
  graphene_rect_t rect;
  g_assert_true (gtk_widget_compute_bounds (child, root, &rect));
  return rect;
}

static GdkTexture *
render_with_renderer (GtkWidget *window, double scale, GskRenderer *renderer)
{
  g_autoptr(GdkPaintable) paintable = gtk_widget_paintable_new (window);
  GtkSnapshot *snapshot = gtk_snapshot_new ();
  graphene_rect_t outer;
  g_assert_true (gtk_widget_compute_bounds (window, window, &outer));
  /* WidgetPaintable includes CSS padding/borders. Crop to the content
   * coordinates used by bounds(), then apply the requested device scale. */
  gtk_snapshot_scale (snapshot, scale, scale);
  gtk_snapshot_translate (snapshot, &outer.origin);
  gdk_paintable_snapshot (paintable, GDK_SNAPSHOT (snapshot),
    outer.size.width, outer.size.height);
  g_autoptr(GskRenderNode) node = gtk_snapshot_free_to_node (snapshot);
  g_assert_nonnull (node);
  graphene_rect_t viewport = GRAPHENE_RECT_INIT (0, 0,
    gtk_widget_get_width (window) * scale, gtk_widget_get_height (window) * scale);
  return gsk_renderer_render_texture (
    renderer ? renderer : gtk_native_get_renderer (GTK_NATIVE (window)), node, &viewport);
}

static GdkTexture *
render_at_scale (GtkWidget *window, double scale)
{
  return render_with_renderer (window, scale, NULL);
}

static GdkTexture *
render (GtkWidget *window)
{
  return render_at_scale (window, 1);
}

static void
save_preview (GtkWidget *window, const gchar *filename)
{
  const gchar *dir = g_getenv ("SPOTIFYGTK_TEST_PREVIEWS");
  if (!dir || !*dir) return;
  g_autoptr(GdkTexture) texture = render (window);
  g_autofree gchar *path = g_build_filename (dir, filename, NULL);
  g_assert_true (gdk_texture_save_to_png (texture, path));
}

static void
test_library_local_empty_and_create_position (void)
{
  spotifygtk_settings_set_show_playlists_separately (
    spotifygtk_settings_get_default (), FALSE);
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1280, 780);
  SpotifyGtkLibraryPage *page = spotifygtk_library_page_new ();
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *entry = find_type (GTK_WIDGET (page), GTK_TYPE_SEARCH_ENTRY);
  GtkWidget *add = find_class (GTK_WIDGET (page), "playlist-create-button");
  g_assert_true (gtk_widget_get_parent (add) == gtk_widget_get_parent (entry));
  graphene_rect_t e = bounds (entry, window), a = bounds (add, window);
  g_assert_cmpfloat (a.origin.x, >, e.origin.x + e.size.width);
  g_assert_cmpfloat (a.origin.x - e.origin.x - e.size.width, <=, 12);
  g_assert_cmpfloat (fabs ((a.origin.y + a.size.height / 2) -
                          (e.origin.y + e.size.height / 2)), <=, 1);
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "Local Files"), "clicked");
  settle ();
  GtkWidget *stack = find_type (GTK_WIDGET (page), GTK_TYPE_STACK);
  GtkWidget *current = gtk_stack_get_visible_child (GTK_STACK (stack));
  GtkWidget *state = find_class (current, "local-files-empty-state");
  g_assert_true (gtk_widget_get_mapped (state));
  GtkWidget *vinyl = find_type (state, GTK_TYPE_IMAGE);
  g_assert_cmpstr (gtk_image_get_icon_name (GTK_IMAGE (vinyl)), ==,
                   "spotifygtk-vinyl-record");
  g_assert_true (gtk_icon_theme_has_icon (
    gtk_icon_theme_get_for_display (gdk_display_get_default ()),
    "spotifygtk-vinyl-record"));
  g_assert_cmpint (gtk_widget_get_width (vinyl), ==, 228);
  g_assert_cmpint (gtk_widget_get_height (vinyl), ==, 228);
  g_assert_nonnull (find_label (state,
    "Enable Local files and add a folder to get started."));
  save_preview (window, "local-files-dark-plus.png");
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "Albums"), "clicked");
  settle ();
  current = gtk_stack_get_visible_child (GTK_STACK (stack));
  state = find_class (current, "local-files-empty-state");
  g_assert_false (gtk_widget_get_visible (state));
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "Local Files"), "clicked");
  settle ();
  g_assert_true (gtk_widget_get_mapped (find_class (
    gtk_stack_get_visible_child (GTK_STACK (stack)), "local-files-empty-state")));
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_liked_sort_alignment (void)
{
  GtkWidget *window = gtk_window_new ();
  gtk_widget_set_size_request (window, 1200, 600);
  gtk_window_set_default_size (GTK_WINDOW (window), 1200, 600);
  SpotifyGtkLikedSongsPage *page = spotifygtk_liked_songs_page_new ();
  SpotifyGtkTrackList *list = spotifygtk_liked_songs_page_get_list (page);
  g_autoptr(GPtrArray) tracks = g_ptr_array_new ();
  SpotifyNativeTrack track = { .uri = "local:track:fixture", .name = "Track fixture",
    .artists = "Artist", .album = "Album", .duration_ms = 208000 };
  g_ptr_array_add (tracks, &track);
  spotifygtk_track_list_set_native_tracks (list, tracks);
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *sort = gtk_widget_get_parent (button_for (GTK_WIDGET (page), "A–Z"));
  for (guint i = 0; i < 2; i++) {
    gdouble inset;
    g_assert_true (spotifygtk_track_list_duration_inset (list, &inset));
    graphene_rect_t s = bounds (sort, GTK_WIDGET (page));
    graphene_rect_t l = bounds (GTK_WIDGET (list), GTK_WIDGET (page));
    g_test_message ("sort right=%.1f duration edge=%.1f page-width=%d",
      s.origin.x + s.size.width, l.origin.x + l.size.width - inset,
      gtk_widget_get_width (GTK_WIDGET (page)));
    g_assert_cmpfloat (fabs (s.origin.x + s.size.width -
                            (l.origin.x + l.size.width - inset)), <=, 1);
    gtk_widget_set_size_request (window, 900, 600);
    gtk_window_set_default_size (GTK_WINDOW (window), 900, 600);
    settle ();
  }
  save_preview (window, "liked-sort-aligned.png");
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_accent_palette (void)
{
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  SpotifyGtkAccent original = spotifygtk_settings_get_accent (settings);
  GtkWidget *window = gtk_window_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  GtkWidget *title = gtk_label_new ("Playing song");
  gtk_widget_add_css_class (title, "accent");
  GtkWidget *indicator = spotifygtk_playback_indicator_new ();
  gtk_widget_set_visible (indicator, TRUE);
  gtk_box_append (GTK_BOX (box), title);
  gtk_box_append (GTK_BOX (box), indicator);
  gtk_window_set_child (GTK_WINDOW (window), box);
  gtk_window_present (GTK_WINDOW (window));
  for (guint theme = 0; theme <= SPOTIFYGTK_THEME_DARK_PLUS; theme++) {
    for (guint color = 0; color <= SPOTIFYGTK_ACCENT_ORANGE; color++) {
      spotifygtk_settings_set_accent (settings, color);
      apply_theme (theme);
      settle ();
      GdkRGBA actual, expected, green;
      gboolean dark = theme == SPOTIFYGTK_THEME_DARK || theme == SPOTIFYGTK_THEME_DARK_PLUS;
      gdk_rgba_parse (&expected, color == SPOTIFYGTK_ACCENT_ORANGE ?
                       (dark ? "#ff9e64" : "#a94000") : (dark ? "#60a5fa" : "#2f6fed"));
      gtk_widget_get_color (title, &actual);
      g_assert_true (gdk_rgba_equal (&actual, &expected));
      gtk_widget_get_color (indicator, &actual);
      gdk_rgba_parse (&green, "#1db954");
      g_assert_true (gdk_rgba_equal (&actual, &green));
    }
  }
  spotifygtk_settings_set_accent (settings, original);
  apply_theme (SPOTIFYGTK_THEME_DARK_PLUS);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_mixed_search (void)
{
  const gchar *json =
    "{\"data\":{\"searchV2\":{\"artists\":{\"items\":["
    "{\"data\":{\"uri\":\"spotify:artist:other\",\"profile\":{\"name\":\"Other\"}}},"
    "{\"data\":{\"uri\":\"spotify:artist:match\",\"profile\":{\"name\":\"BlackGummy\"},"
    "\"visuals\":{\"avatarImage\":{\"sources\":[{\"url\":\"https://i.scdn.co/image/abcdef\"}]}}}}]},"
    "\"playlistsV2\":{\"items\":[null,{\"item\":{\"data\":{\"uri\":\"spotify:playlist:one\","
    "\"name\":\"BlackGummy essentials\",\"images\":{\"items\":[null,{\"sources\":["
    "{\"url\":\"https://example.invalid/cover\"},{\"url\":\"https://pickasso.spotifycdn.com/fixture\"}]}]}}}},{\"uri\":\"spotify:playlist:one\",\"name\":\"duplicate\"}]}}}}";
  g_autoptr(JsonNode) answer = json_from_string (json, NULL);
  SpotifyNativeTrack track = { .uri = "spotify:track:test", .album_uri = "spotify:album:test",
    .album = "Album", .artists = "Other, BlackGummy" };
  g_autoptr(GVariant) credits = g_variant_ref_sink (g_variant_new_parsed (
    "[('Other', 'spotify:artist:other'), ('BlackGummy', 'spotify:artist:match')]"));
  track.artist_credits = credits;
  g_autoptr(GPtrArray) tracks = g_ptr_array_new ();
  g_ptr_array_add (tracks, &track);
  g_ptr_array_add (tracks, &track);
  g_autoptr(GPtrArray) cards = spotifygtk_search_contexts_new (tracks, "black gummy", answer, FALSE);
  g_assert_cmpuint (cards->len, ==, 4);
  SpotifyNativeTrack *first = cards->pdata[0];
  g_assert_cmpstr (first->uri, ==, "spotify:artist:match");
  g_assert_cmpstr (first->cover_id, ==, "abcdef");
  g_assert_cmpstr (((SpotifyNativeTrack *) cards->pdata[2])->uri, ==, "spotify:playlist:one");
  g_assert_cmpstr (((SpotifyNativeTrack *) cards->pdata[2])->cover_id, ==,
                   "https://pickasso.spotifycdn.com/fixture");
  g_assert_null (((SpotifyNativeTrack *) cards->pdata[3])->cover_id);
  g_autoptr(GPtrArray) fallback = spotifygtk_search_contexts_new (tracks, "blackgummy", NULL, FALSE);
  g_assert_cmpstr (((SpotifyNativeTrack *) fallback->pdata[0])->uri, ==, first->uri);
  g_autoptr(GPtrArray) only = spotifygtk_search_contexts_new (NULL, "blackgummy", answer, TRUE);
  g_assert_cmpuint (only->len, ==, 2);
  g_autoptr(SpotifyGtkTrackList) list = g_object_ref_sink (spotifygtk_track_list_new ());
  spotifygtk_track_list_set_native_tracks (list, tracks);
  spotifygtk_track_list_set_search_contexts (list, cards);
  g_assert_cmpstr (spotifygtk_track_list_first_track (list)->uri, ==, track.uri);
  g_autoptr(GPtrArray) playable = spotifygtk_track_list_snapshot (list);
  g_assert_cmpuint (playable->len, ==, tracks->len);
}

static void
test_search_shelf_clearance (void)
{
  GtkWidget *window = gtk_window_new ();
  SpotifyGtkSearchPage *page = spotifygtk_search_page_new ();
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  gtk_window_set_default_size (GTK_WINDOW (window), 1100, 720);
  SpotifyGtkAlbumGrid *grid = spotifygtk_search_page_get_album_grid (page);
  SpotifyGtkCardSpec cards[12] = { 0 };
  for (guint i = 0; i < G_N_ELEMENTS (cards); i++)
    cards[i] = (SpotifyGtkCardSpec) { "spotify:album:test", "Album", "Album · Artist" };
  spotifygtk_album_grid_set_cards (grid, cards, G_N_ELEMENTS (cards));
  gtk_widget_set_visible (gtk_widget_get_parent (GTK_WIDGET (grid)), TRUE);
  SpotifyNativeTrack track = { .uri = "local:track:geometry", .name = "Fixture" };
  g_autoptr(GPtrArray) tracks = g_ptr_array_new ();
  for (guint i = 0; i < 60; i++) g_ptr_array_add (tracks, &track);
  spotifygtk_track_list_set_native_tracks (spotifygtk_search_page_get_list (page), tracks);
  gtk_window_present (GTK_WINDOW (window));
  for (guint i = 0; i < 2; i++) {
    apply_theme (i ? SPOTIFYGTK_THEME_LIGHT : SPOTIFYGTK_THEME_DARK_PLUS);
    gtk_window_set_default_size (GTK_WINDOW (window), i ? 820 : 1320, 700);
    settle ();
    GtkWidget *card = find_class (GTK_WIDGET (grid), "media-card");
    GtkWidget *bar = gtk_scrolled_window_get_hscrollbar (spotifygtk_album_grid_get_scroller (grid));
    graphene_rect_t c = bounds (card, GTK_WIDGET (grid)), b = bounds (bar, GTK_WIDGET (grid));
    g_test_message ("width %d, card height %.1f, scrollbar top %.1f, clearance %.1f",
                    gtk_widget_get_width (window), c.size.height, b.origin.y,
                    b.origin.y - c.origin.y - c.size.height);
    g_assert_true (gtk_widget_get_mapped (bar));
    g_assert_cmpfloat (b.origin.y - c.origin.y - c.size.height, >=, 8);
    if (g_getenv ("SPOTIFYGTK_TEST_PREVIEWS")) {
      gtk_widget_set_state_flags (card, GTK_STATE_FLAG_PRELIGHT, FALSE);
      settle ();
      save_preview (window, i ? "search-clearance-light.png" : "search-clearance-dark.png");
    }
  }
  apply_theme (SPOTIFYGTK_THEME_DARK_PLUS);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_search_result_geometry (void)
{
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1100, 720);
  GtkWidget *stack = gtk_stack_new ();
  gtk_window_set_child (GTK_WINDOW (window), stack);
  SpotifyGtkSearchPage *search = spotifygtk_search_page_new ();
  SpotifyGtkLikedSongsPage *liked = spotifygtk_liked_songs_page_new ();
  gtk_stack_add_named (GTK_STACK (stack), GTK_WIDGET (search), "search");
  gtk_stack_add_named (GTK_STACK (stack), GTK_WIDGET (liked), "liked");
  SpotifyNativeTrack track = { .uri = "local:track:geometry", .name = "Fixture" };
  g_autoptr(GPtrArray) tracks = g_ptr_array_new ();
  for (guint i = 0; i < 80; i++) g_ptr_array_add (tracks, &track);
  SpotifyGtkTrackList *results = spotifygtk_search_page_get_list (search);
  spotifygtk_track_list_set_native_tracks (results, tracks);
  spotifygtk_track_list_set_native_tracks (spotifygtk_liked_songs_page_get_list (liked), tracks);
  SpotifyGtkAlbumGrid *albums = spotifygtk_search_page_get_album_grid (search);
  GtkWidget *section = gtk_widget_get_parent (GTK_WIDGET (albums));
  SpotifyGtkCardSpec cards[12] = {0};
  for (guint i = 0; i < G_N_ELEMENTS (cards); i++) {
    cards[i].uri = "spotify:album:0000000000000000000001";
    cards[i].title = "Fixture album";
  }
  spotifygtk_album_grid_set_cards (albums, cards, G_N_ELEMENTS (cards));
  gtk_widget_set_visible (section, TRUE);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *card = find_class (GTK_WIDGET (albums), "media-card");
  g_assert_nonnull (card);
  g_assert_cmpint (gtk_widget_get_margin_start (card), ==, 18);
  GtkWidget *bar = find_class (GTK_WIDGET (search), "search-page-scrollbar");
  GtkWidget *overlay = gtk_widget_get_parent (bar);
  GtkWidget *header = gtk_widget_get_parent (section);
  graphene_rect_t h = bounds (gtk_widget_get_parent (header), overlay);
  graphene_rect_t b = bounds (bar, overlay);
  g_assert_cmpfloat_with_epsilon (b.origin.y, h.origin.y + h.size.height, 1);
  g_assert_cmpfloat_with_epsilon (b.origin.y + b.size.height, gtk_widget_get_height (overlay), 1);
  GtkWidget *row = find_type (GTK_WIDGET (results), SPOTIFYGTK_TYPE_TRACK_ROW);
  graphene_rect_t search_row = bounds (row, window);
  GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (
    spotifygtk_track_list_get_scroller (results));
  gtk_adjustment_set_value (adjustment, 1800);
  settle ();
  g_assert_cmpfloat_with_epsilon (bounds (bar, overlay).origin.y, 0, 1);
  gtk_adjustment_set_value (adjustment, 0);
  settle ();
  g_assert_cmpfloat_with_epsilon (bounds (bar, overlay).origin.y, b.origin.y, 1);
  GtkAdjustment *horizontal = gtk_scrolled_window_get_hadjustment (
    spotifygtk_album_grid_get_scroller (albums));
  gtk_adjustment_set_value (horizontal, 400);
  settle ();
  g_assert_cmpfloat (gtk_adjustment_get_value (horizontal), ==, 400);
  gtk_widget_set_visible (section, FALSE);
  settle ();
  g_assert_cmpfloat (bounds (bar, overlay).origin.y, <, b.origin.y);
  gtk_widget_set_visible (section, TRUE);
  gtk_window_set_default_size (GTK_WINDOW (window), 850, 660);
  const SpotifyGtkTheme themes[] = { SPOTIFYGTK_THEME_LIGHT, SPOTIFYGTK_THEME_MILK,
    SPOTIFYGTK_THEME_DARK, SPOTIFYGTK_THEME_DARK_PLUS };
  for (guint i = 0; i < G_N_ELEMENTS (themes); i++) {
    apply_theme (themes[i]);
    settle ();
    h = bounds (gtk_widget_get_parent (header), overlay);
    b = bounds (bar, overlay);
    g_assert_cmpfloat_with_epsilon (b.origin.y, h.origin.y + h.size.height, 1);
    g_assert_cmpfloat_with_epsilon (b.origin.y + b.size.height, gtk_widget_get_height (overlay), 1);
  }
  search_row = bounds (find_type (GTK_WIDGET (results), SPOTIFYGTK_TYPE_TRACK_ROW), window);
  gtk_stack_set_visible_child_name (GTK_STACK (stack), "liked");
  settle ();
  row = find_type (GTK_WIDGET (liked), SPOTIFYGTK_TYPE_TRACK_ROW);
  graphene_rect_t liked_row = bounds (row, window);
  g_test_message ("Search %.0f..%.0f, Liked %.0f..%.0f", search_row.origin.x,
    search_row.origin.x + search_row.size.width, liked_row.origin.x,
    liked_row.origin.x + liked_row.size.width);
  g_assert_cmpfloat_with_epsilon (search_row.origin.x, liked_row.origin.x, 1);
  g_assert_cmpfloat_with_epsilon (search_row.size.width, liked_row.size.width, 1);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_header_transparency_preserves_geometry (void)
{
  const SpotifyGtkTheme themes[] = { SPOTIFYGTK_THEME_LIGHT, SPOTIFYGTK_THEME_DARK_PLUS };
  const guint scales[] = { 75, 100, 130 };
  GtkCssProvider *edge_theme = gtk_css_provider_new ();
  gtk_css_provider_load_from_string (edge_theme,
    "scrolledwindow undershoot.top { background: black; }");
  gtk_style_context_add_provider_for_display (gdk_display_get_default (),
    GTK_STYLE_PROVIDER (edge_theme), GTK_STYLE_PROVIDER_PRIORITY_THEME + 1);
  GtkCssProvider *fixture = gtk_css_provider_new ();
  gtk_css_provider_load_from_string (fixture,
    ".glass-fixture listview > row { background-color: #2040c0; }");
  gtk_style_context_add_provider_for_display (gdk_display_get_default (),
    GTK_STYLE_PROVIDER (fixture), GTK_STYLE_PROVIDER_PRIORITY_USER);
  for (guint sample = 0; sample < G_N_ELEMENTS (themes) * G_N_ELEMENTS (scales); sample++) {
    guint theme = sample / G_N_ELEMENTS (scales);
    guint scale = scales[sample % G_N_ELEMENTS (scales)];
    spotifygtk_settings_set_ui_scale (spotifygtk_settings_get_default (), scale, TRUE);
    apply_theme (themes[theme]);
    GtkWidget *window = gtk_window_new ();
    gtk_window_set_default_size (GTK_WINDOW (window), 1200, 620);
    SpotifyGtkLikedSongsPage *page = spotifygtk_liked_songs_page_new ();
    gtk_widget_add_css_class (GTK_WIDGET (page), "glass-fixture");
    SpotifyGtkTrackList *list = spotifygtk_liked_songs_page_get_list (page);
    g_autoptr(GPtrArray) tracks = g_ptr_array_new ();
    SpotifyNativeTrack track = { .uri = "local:track:glass-fixture", .name = "Glass fixture",
      .artists = "Test artist", .duration_ms = 180000 };
    for (guint i = 0; i < 40; i++) g_ptr_array_add (tracks, &track);
    spotifygtk_track_list_set_native_tracks (list, tracks);
    gtk_window_set_child (GTK_WINDOW (window), spotifygtk_presentation_wrap (GTK_WIDGET (page)));
    gtk_window_present (GTK_WINDOW (window));
    settle ();
    GtkWidget *scroller = GTK_WIDGET (spotifygtk_track_list_get_scroller (list));
    GtkWidget *bar = gtk_scrolled_window_get_vscrollbar (GTK_SCROLLED_WINDOW (scroller));
    graphene_rect_t entry_before = bounds (find_type (GTK_WIDGET (page), GTK_TYPE_SEARCH_ENTRY), window);
    graphene_rect_t scroll_before = bounds (scroller, window), bar_before = bounds (bar, window);
    GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scroller));
    gtk_adjustment_set_value (adjustment, 350);
    settle ();
    graphene_rect_t entry_after = bounds (find_type (GTK_WIDGET (page), GTK_TYPE_SEARCH_ENTRY), window);
    graphene_rect_t scroll_after = bounds (scroller, window), bar_after = bounds (bar, window);
    g_assert_true (graphene_rect_equal (&entry_before, &entry_after));
    g_assert_true (graphene_rect_equal (&scroll_before, &scroll_after));
    g_assert_true (graphene_rect_equal (&bar_before, &bar_after));
    g_autoptr(GdkTexture) image = render (window);
    gint stride = gdk_texture_get_width (image) * 4;
    g_autofree guint8 *pixels = g_malloc (stride * gdk_texture_get_height (image));
    gdk_texture_download (image, pixels, stride);
    gint x = gtk_widget_get_width (window) / 2, y = (gint) scroll_after.origin.y - 3;
    const guint8 *pixel = pixels + y * stride + x * 4;
    g_test_message ("header backdrop above viewport: B=%u G=%u R=%u", pixel[0], pixel[1], pixel[2]);
    g_assert_cmpint (pixel[0], >, pixel[2] + 60);
    gint middle_y = (gint) (scroll_after.origin.y / 2);
    const guint8 *middle = pixels + middle_y * stride + x * 4;
    g_test_message ("middle of full header: B=%u G=%u R=%u", middle[0], middle[1], middle[2]);
    g_assert_cmpint (middle[0], >, middle[2] + 10);
    const guint8 *top_pixel = pixels + 3 * stride + x * 4;
    gint top_chroma = (gint) top_pixel[0] - top_pixel[2];
    gint middle_chroma = (gint) middle[0] - middle[2];
    gint bottom_chroma = (gint) pixel[0] - pixel[2];
    g_assert_cmpint (top_chroma, >, 4);
    g_assert_cmpint (top_chroma, <, middle_chroma);
    g_assert_cmpint (middle_chroma, <, bottom_chroma);
    const guint8 *edge = pixels + ((gint) scroll_after.origin.y - 1) * stride + x * 4;
    g_assert_cmpint (abs ((gint) edge[0] - 192), <=, 6);
    g_assert_cmpint (abs ((gint) edge[2] - 32), <=, 6);
    const guint8 *below = pixels + ((gint) ceil (scroll_after.origin.y) + 2) * stride + x * 4;
    g_assert_cmpint (abs ((gint) below[0] - 192), <=, 6);
    g_assert_cmpint (abs ((gint) below[2] - 32), <=, 6);
    if (theme == 0)
      g_assert_cmpint (middle[2], >, 100);
    else
      g_assert_cmpint (middle[2], <, 32);
    g_autofree gchar *preview = g_strdup_printf ("checkpoint-glass-%s-%u.png",
      theme == 0 ? "white" : "dark", scale);
    save_preview (window, preview);
    gtk_window_destroy (GTK_WINDOW (window));
    settle ();
  }
  gtk_style_context_remove_provider_for_display (gdk_display_get_default (), GTK_STYLE_PROVIDER (fixture));
  g_object_unref (fixture);
  gtk_style_context_remove_provider_for_display (gdk_display_get_default (), GTK_STYLE_PROVIDER (edge_theme));
  g_object_unref (edge_theme);
  spotifygtk_settings_set_ui_scale (spotifygtk_settings_get_default (), 0, FALSE);
  apply_theme (SPOTIFYGTK_THEME_DARK_PLUS);
}

static void
test_liked_sort_stale_allocation (void)
{
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1600, 600);
  SpotifyGtkLikedSongsPage *page = spotifygtk_liked_songs_page_new ();
  SpotifyGtkTrackList *list = spotifygtk_liked_songs_page_get_list (page);
  SpotifyNativeTrack track = { .uri = "local:track:layout-fixture", .name = "Track",
    .artists = "Artist", .album = "Album", .duration_ms = 180000 };
  g_autoptr(GPtrArray) tracks = g_ptr_array_new ();
  g_ptr_array_add (tracks, &track);
  spotifygtk_track_list_set_native_tracks (list, tracks);
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *controls = gtk_widget_get_parent (find_type (GTK_WIDGET (page), GTK_TYPE_SEARCH_ENTRY));
  gint stable_inset = gtk_widget_get_margin_end (controls);
  g_assert_cmpint (stable_inset, <, 128);
  GtkWidget *row = find_type (GTK_WIDGET (list), SPOTIFYGTK_TYPE_TRACK_ROW);
  g_assert_nonnull (row);
  g_autoptr(GtkWidget) retained_row = g_object_ref (row);
  gint row_height = gtk_widget_get_height (row), minimum;
  gtk_widget_measure (row, GTK_ORIENTATION_HORIZONTAL, -1, &minimum, NULL, NULL, NULL);
  /* A remapped/recycled row remains mapped with its previous width until
   * LAYOUT. UPDATE callbacks must not turn that width into a header margin. */
  gtk_widget_set_visible (GTK_WIDGET (page), FALSE);
  gtk_widget_set_visible (GTK_WIDGET (page), TRUE);
  g_assert_true (gtk_widget_get_mapped (row));
  gtk_widget_allocate (row, MAX (minimum, 300), row_height, -1, NULL);
  g_signal_emit_by_name (gtk_widget_get_frame_clock (window), "update");
  g_test_message ("stable inset=%d, before-layout inset=%d", stable_inset,
                   gtk_widget_get_margin_end (controls));
  g_assert_cmpint (gtk_widget_get_margin_end (controls), ==, stable_inset);
  settle ();
  g_assert_cmpint (gtk_widget_get_margin_end (controls), <, 128);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_right_collapse_style (void)
{
  g_autoptr(SpotifyGtkNowPlayingPanel) panel =
    g_object_ref_sink (spotifygtk_now_playing_panel_new ());
  GtkWidget *button = button_for (GTK_WIDGET (panel), "Collapse");
  GtkWidget *label = find_label (button, "Collapse");
  g_assert_true (gtk_widget_has_css_class (button, "flat"));
  g_assert_true (gtk_widget_has_css_class (label, "sidebar-action"));
  GtkWidget *title = find_label (GTK_WIDGET (panel), "Now Playing");
  g_assert_true (gtk_widget_has_css_class (title, "section-heading"));
  g_assert_true (gtk_widget_get_first_child (gtk_button_get_child (GTK_BUTTON (button))) == label);
  GtkWidget *icon = gtk_widget_get_next_sibling (label);
  g_assert_true (GTK_IS_IMAGE (icon));
  g_assert_cmpstr (gtk_image_get_icon_name (GTK_IMAGE (icon)), ==, "spotifygtk-forward-symbolic");
  g_assert_cmpint (gtk_image_get_pixel_size (GTK_IMAGE (icon)), ==, 14);
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 300, 560);
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (panel));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  graphene_rect_t heading = bounds (title, window), action = bounds (button, window);
  g_assert_cmpfloat (heading.origin.x + heading.size.width, <=, action.origin.x + 1);
  g_assert_cmpfloat (bounds (label, window).origin.x, <, bounds (icon, window).origin.x);
  save_preview (window, "now-playing-header.png");
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
assert_pixel (GdkTexture *texture, gint x, gint y, guint8 gray)
{
  gint stride = gdk_texture_get_width (texture) * 4;
  g_autofree guchar *data = g_malloc (stride * gdk_texture_get_height (texture));
  gdk_texture_download (texture, data, stride);
  const guchar *pixel = data + y * stride + x * 4;
  for (guint i = 0; i < 3; i++)
    g_assert_cmpint (ABS (pixel[i] - gray), <=, 1);
}

static void
test_dialog_palette (void)
{
  const SpotifyGtkTheme themes[] = { SPOTIFYGTK_THEME_DARK_PLUS,
    SPOTIFYGTK_THEME_DARK, SPOTIFYGTK_THEME_LIGHT };
  const guint8 surfaces[] = { 0x12, 0x1a, 0xee };
  const guint8 controls[] = { 0x20, 0x1f, 0xe4 };
  GtkWidget *window = adw_application_window_new (NULL);
  gtk_window_set_default_size (GTK_WINDOW (window), 1000, 700);
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (window),
    GTK_WIDGET (spotifygtk_library_page_new ()));
  gtk_window_present (GTK_WINDOW (window));
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG (
    adw_alert_dialog_new ("Rename playlist", "The new name will sync to Spotify."));
  spotifygtk_dialog_prepare (ADW_DIALOG (dialog));
  GtkWidget *entry = gtk_entry_new ();
  gtk_editable_set_text (GTK_EDITABLE (entry), "Playlist fixture");
  adw_alert_dialog_set_extra_child (dialog, entry);
  adw_alert_dialog_add_responses (dialog, "cancel", "Cancel", "rename", "Rename", NULL);
  adw_dialog_present (ADW_DIALOG (dialog), window);
  for (guint i = 0; i < G_N_ELEMENTS (themes); i++) {
    apply_theme (themes[i]);
    settle ();
    graphene_rect_t e = bounds (entry, window);
    GtkWidget *cancel = button_for (GTK_WIDGET (dialog), "Cancel");
    graphene_rect_t c = bounds (cancel, window);
    g_autoptr(GdkTexture) texture = render (window);
    assert_pixel (texture, (gint) e.origin.x - 12,
                  (gint) (e.origin.y + e.size.height / 2), surfaces[i]);
    assert_pixel (texture, (gint) (c.origin.x + 20),
                  (gint) (c.origin.y + c.size.height / 2), controls[i]);
    const gchar *previews[] = { "rename-dark-plus.png", "rename-dark.png", "rename-light.png" };
    save_preview (window, previews[i]);
  }
  adw_dialog_close (ADW_DIALOG (dialog));
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_artwork_overlay (void)
{
  GtkWidget *window = adw_application_window_new (NULL);
  spotifygtk_dialog_host_bind (ADW_APPLICATION_WINDOW (window));
  gtk_window_set_default_size (GTK_WINDOW (window), 1200, 950);
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (window), gtk_label_new ("Background"));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  /* A missing local image never makes a network request. Install a known
   * full-size texture to inspect the actual application dialog CSS. */
  spotifygtk_artwork_viewer_present (window, "local:missing-fixture", "Artwork fixture");
  AdwDialog *dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window));
  g_assert_nonnull (dialog);
  g_object_ref (dialog);
  GtkPicture *picture = GTK_PICTURE (find_type (GTK_WIDGET (dialog), GTK_TYPE_PICTURE));
  g_assert_nonnull (picture);
  g_autofree guint8 *pixels = g_malloc (640 * 640 * 4);
  memset (pixels, 0xff, 640 * 640 * 4);
  g_autoptr(GBytes) bytes = g_bytes_new (pixels, 640 * 640 * 4);
  g_autoptr(GdkTexture) artwork = gdk_memory_texture_new (640, 640, GDK_MEMORY_R8G8B8A8, bytes, 640 * 4);
  gtk_picture_set_paintable (picture, GDK_PAINTABLE (artwork));
  GtkWidget *status = find_label (GTK_WIDGET (dialog), "Artwork could not be loaded.\nClick outside or press Escape to close.");
  g_assert_nonnull (status);
  gtk_widget_set_visible (status, FALSE);
  adw_dialog_set_content_width (dialog, 640);
  adw_dialog_set_content_height (dialog, 640);
  const SpotifyGtkTheme themes[] = { SPOTIFYGTK_THEME_LIGHT, SPOTIFYGTK_THEME_DARK_PLUS };
  for (guint i = 0; i < G_N_ELEMENTS (themes); i++) {
    apply_theme (themes[i]); settle ();
    graphene_rect_t rect = bounds (GTK_WIDGET (picture), window);
    g_assert_cmpfloat (fabs (rect.origin.x + rect.size.width / 2 - gtk_widget_get_width (window) / 2.0), <=, 1);
    g_assert_cmpfloat (fabs (rect.origin.y + rect.size.height / 2 - gtk_widget_get_height (window) / 2.0), <=, 1);
    g_autoptr(GdkTexture) snapshot = render (window);
    save_preview (window, i ? "artwork-overlay-dark-plus.png" : "artwork-overlay-light.png");
    assert_pixel (snapshot, rect.origin.x + 2, rect.origin.y + 2, 255);
    gint stride = gdk_texture_get_width (snapshot) * 4;
    g_autofree guint8 *image = g_malloc (stride * gdk_texture_get_height (snapshot));
    gdk_texture_download (snapshot, image, stride);
    gint y = rect.origin.y + rect.size.height / 2;
    /* No frame or shadow between art and backdrop. Average a short strip
     * because GL dithering varies individual near-black pixels. */
    for (guint c = 0; c < 3; c++) {
      gint near = 0, far = 0;
      for (gint dy = 0; dy < 16; dy++) {
        near += image[(y + dy) * stride + ((gint) rect.origin.x - 2) * 4 + c];
        far += image[(y + dy) * stride + ((gint) rect.origin.x - 40) * 4 + c];
      }
      g_assert_cmpint (ABS (near - far), <=, 16);
    }
  }
  adw_dialog_close (dialog);
  g_assert_null (gtk_picture_get_paintable (picture));
  settle ();
  g_object_unref (dialog);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_home_shelves (void)
{
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1200, 700);
  SpotifyGtkHomePage *page = spotifygtk_home_page_new ();
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  SpotifyHomeCard a = { "spotify:album:0000000000000000000000", "Album fixture", "Artist", "" };
  SpotifyHomeCard p = { "spotify:playlist:0000000000000000000000", "Playlist fixture", "Playlist", "" };
  g_autoptr(GPtrArray) cards = g_ptr_array_new ();
  g_ptr_array_add (cards, &a); g_ptr_array_add (cards, &p);
  SpotifyHomeSection first = { "Continue listening", "", cards };
  SpotifyHomeSection second = { "Recently played", "Fixture subtitle", cards };
  g_autoptr(GPtrArray) sections = g_ptr_array_new ();
  g_ptr_array_add (sections, &first); g_ptr_array_add (sections, &second);
  SpotifyHomeFeed feed = { "Hello fixture", sections };
  spotifygtk_home_page_set_feed (page, &feed);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  g_assert_cmpuint (spotifygtk_home_page_get_grids (page)->len, ==, 2);
  GtkWidget *heading = find_label (GTK_WIDGET (page), "Jump back in");
  GtkWidget *recent = find_label (GTK_WIDGET (page), "For you");
  g_assert_cmpfloat (bounds (recent, window).origin.y, >, bounds (heading, window).origin.y);
  SpotifyGtkAlbumGrid *grid = g_ptr_array_index (spotifygtk_home_page_get_grids (page), 0);
  SpotifyGtkAlbumGrid *retained = g_ptr_array_index (spotifygtk_home_page_get_grids (page), 1);
  GtkListView *view = GTK_LIST_VIEW (gtk_scrolled_window_get_child (
    spotifygtk_album_grid_get_scroller (retained)));
  g_assert_nonnull (gtk_list_view_get_model (view));
  g_autoptr(GObject) before = g_list_model_get_item (
    G_LIST_MODEL (gtk_list_view_get_model (view)), 0);
  /* A changed greeting must not destroy unchanged card models or artwork. */
  feed.greeting = "Updated greeting";
  spotifygtk_home_page_set_feed (page, &feed);
  settle ();
  g_autoptr(GObject) after = g_list_model_get_item (
    G_LIST_MODEL (gtk_list_view_get_model (view)), 0);
  g_assert_true (before == after);
  g_assert_true (grid == g_ptr_array_index (spotifygtk_home_page_get_grids (page), 0));
  g_ptr_array_set_size (sections, 1);
  spotifygtk_home_page_set_feed (page, &feed);
  g_assert_nonnull (find_label (GTK_WIDGET (page), "For you"));
  g_ptr_array_add (sections, &second);
  spotifygtk_home_page_set_feed (page, &feed);
  settle ();
  g_assert_nonnull (gtk_list_view_get_model (view));
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (gtk_list_view_get_model (view))), ==, 2);
  spotifygtk_home_page_set_session (page, NULL);
  g_assert_true (gtk_widget_get_visible (gtk_widget_get_parent (heading)));
  spotifygtk_home_page_clear_cache (page);
  g_assert_false (gtk_widget_get_mapped (heading));
  g_assert_nonnull (find_label (GTK_WIDGET (page),
    "Sign in to see your personalised Home. Local files are available in Library."));
  gtk_window_destroy (GTK_WINDOW (window));
}

static guint
widget_count (GtkWidget *widget)
{
  guint n = 1;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child;
       child = gtk_widget_get_next_sibling (child)) n += widget_count (child);
  return n;
}

static void
test_home_large_feed (void)
{
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1200, 700);
  SpotifyGtkHomePage *page = spotifygtk_home_page_new ();
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  SpotifyHomeCard card = { "spotify:album:0000000000000000000000", "Fixture album", "Fixture artist", "" };
  g_autoptr(GPtrArray) cards = g_ptr_array_new ();
  for (guint i = 0; i < 10; i++) g_ptr_array_add (cards, &card);
  SpotifyHomeSection section = { "Fixture shelf", "", cards };
  g_autoptr(GPtrArray) sections = g_ptr_array_new ();
  for (guint i = 0; i < 20; i++) g_ptr_array_add (sections, &section);
  SpotifyHomeFeed feed = { "Fixture greeting", sections };
  spotifygtk_home_page_set_feed (page, &feed);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  g_test_message ("20-shelf Home widget count: %u", widget_count (GTK_WIDGET (page)));
  /* Same card-row budget as before, plus 80 widgets for the 20 pairs of
   * icon buttons. The navigation controls exist even on detached shelves. */
  g_assert_cmpuint (widget_count (GTK_WIDGET (page)), <, 880);
  GtkScrolledWindow *scroller = GTK_SCROLLED_WINDOW (
    find_type (GTK_WIDGET (page), GTK_TYPE_SCROLLED_WINDOW));
  GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (scroller);
  GtkWidget *viewport = gtk_scrolled_window_get_child (scroller);
  GtkWidget *content = gtk_viewport_get_child (GTK_VIEWPORT (viewport));
  graphene_rect_t content_rect = bounds (content, GTK_WIDGET (scroller));
  graphene_rect_t scrollbar_rect = bounds (gtk_scrolled_window_get_vscrollbar (scroller),
                                           GTK_WIDGET (scroller));
  g_assert_cmpfloat_with_epsilon (content_rect.origin.x, 34, 0.5);
  g_assert_cmpfloat_with_epsilon (scrollbar_rect.origin.x -
    (content_rect.origin.x + content_rect.size.width), 2, 0.5);
  g_assert_cmpfloat_with_epsilon (scrollbar_rect.origin.x + scrollbar_rect.size.width,
    gtk_widget_get_width (GTK_WIDGET (scroller)), 0.5);
  gdouble upper = gtk_adjustment_get_upper (adjustment);
  gtk_adjustment_set_value (adjustment, 2800);
  settle ();
  /* While vertical events continue faster than the old 180ms settle delay,
   * shelves in the viewport must already have their rows, not blank space. */
  for (guint frame = 0; frame < 20; frame++) {
    gtk_adjustment_set_value (adjustment, 2800 + frame * 30);
    gint64 until = g_get_monotonic_time () + 40 * 1000;
    while (g_get_monotonic_time () < until) {
      while (g_main_context_iteration (NULL, FALSE));
      g_usleep (1000);
    }
    if (frame < 3) continue;
    guint visible = 0;
    GPtrArray *grids = spotifygtk_home_page_get_grids (page);
    for (guint i = 0; i < grids->len; i++) {
      SpotifyGtkAlbumGrid *grid = g_ptr_array_index (grids, i);
      if (!gtk_widget_get_mapped (GTK_WIDGET (grid))) continue;
      graphene_rect_t rect = bounds (GTK_WIDGET (grid), GTK_WIDGET (scroller));
      if (rect.origin.y < gtk_widget_get_height (GTK_WIDGET (scroller)) &&
          rect.origin.y + rect.size.height > 0) {
        GtkListView *view = GTK_LIST_VIEW (gtk_scrolled_window_get_child (
          spotifygtk_album_grid_get_scroller (grid)));
        g_assert_nonnull (gtk_list_view_get_model (view));
        visible++;
      }
    }
    g_assert_cmpuint (visible, >, 0);
  }
  settle ();
  g_assert_cmpfloat (fabs (gtk_adjustment_get_upper (adjustment) - upper), <=, 1);
  g_assert_cmpuint (widget_count (GTK_WIDGET (page)), <, 880);
  gdouble position = gtk_adjustment_get_value (adjustment);
  spotifygtk_home_page_set_covers_loaded (page, FALSE);
  settle ();
  g_test_message ("Inactive Home widget count: %u", widget_count (GTK_WIDGET (page)));
  /* Includes the persistent two-button navigation controls on 20 headings;
   * inactive shelves must still release their much larger card row trees. */
  g_assert_cmpuint (widget_count (GTK_WIDGET (page)), <, 580);
  spotifygtk_home_page_set_covers_loaded (page, TRUE);
  settle ();
  g_assert_cmpfloat (fabs (gtk_adjustment_get_value (adjustment) - position), <=, 1);
  g_assert_cmpuint (widget_count (GTK_WIDGET (page)), <, 880);
  gtk_window_destroy (GTK_WINDOW (window));
}

typedef struct { gchar *uri; guint contexts; gboolean play; gchar *destination; } HomeAction;

static void
capture_home_context (SpotifyGtkHomePage *page, const gchar *uri, const gchar *title,
                      gboolean play, gpointer data)
{
  HomeAction *action = data;
  g_free (action->uri); action->uri = g_strdup (uri);
  action->play = play; action->contexts++;
  (void) page; (void) title;
}

static void
capture_home_destination (SpotifyGtkHomePage *page, const gchar *destination, gpointer data)
{
  HomeAction *action = data;
  g_free (action->destination);
  action->destination = g_strdup (destination);
  (void) page;
}

/* Sample empty areas, averaging GL's near-black dithering. Nested row/button
 * fills used to produce visibly different rectangles within one Home item. */
static void
assert_same_surface (GdkTexture *texture, gint ax, gint ay, gint bx, gint by)
{
  gint stride = gdk_texture_get_width (texture) * 4;
  g_autofree guint8 *pixels = g_malloc (stride * gdk_texture_get_height (texture));
  gdk_texture_download (texture, pixels, stride);
  for (guint c = 0; c < 3; c++) {
    guint a = 0, b = 0;
    for (guint i = 0; i < 4; i++) {
      a += pixels[(ay + i) * stride + ax * 4 + c];
      b += pixels[(by + i) * stride + bx * 4 + c];
    }
    g_assert_cmpint (ABS ((gint) a - (gint) b), <=, 4);
  }
}

static void
assert_card_text_alignment (GtkWidget *card, GtkWidget *window)
{
  GtkWidget *art = g_object_get_data (G_OBJECT (card), "art");
  GtkWidget *title = g_object_get_data (G_OBJECT (card), "title");
  GtkWidget *sub = g_object_get_data (G_OBJECT (card), "sub");
  graphene_rect_t a = bounds (art, window);
  graphene_rect_t t = bounds (title, window);
  graphene_rect_t s = bounds (sub, window);
  g_assert_cmpfloat_with_epsilon (t.origin.x, a.origin.x, 0.5);
  g_assert_cmpfloat_with_epsilon (s.origin.x, a.origin.x, 0.5);
  g_assert_cmpfloat_with_epsilon (t.size.width, a.size.width, 0.5);
  /* The subtitle shares its artwork-width slot with the playback marker. */
  g_assert_cmpfloat_with_epsilon (s.size.width + gtk_widget_get_margin_end (sub),
                                 a.size.width, 0.5);
}

static void
test_shared_card_design (void)
{
  const SpotifyGtkTheme themes[] = { SPOTIFYGTK_THEME_LIGHT,
    SPOTIFYGTK_THEME_DARK, SPOTIFYGTK_THEME_DARK_PLUS };
  const gchar *previews[2][3] = {
    { "library-cards-light.png", "library-cards-dark.png", "library-cards-dark-plus.png" },
    { "search-cards-light.png", "search-cards-dark.png", "search-cards-dark-plus.png" }
  };
  /* The Library grid and Search's viewport-sized shelf use the same factory.
   * Exercise both, without changing their scrollbar or sizing policies. */
  for (guint shelf = 0; shelf < 2; shelf++) {
    GtkWidget *window = gtk_window_new ();
    gtk_window_set_default_size (GTK_WINDOW (window), 1000, 650);
    SpotifyGtkAlbumGrid *grid = shelf ? spotifygtk_album_grid_new_shelf ()
                                      : spotifygtk_album_grid_new_grid ();
    if (shelf) spotifygtk_album_grid_set_full_card_shelf (grid, TRUE);
    gtk_widget_set_margin_start (GTK_WIDGET (grid), 20);
    gtk_widget_set_margin_end (GTK_WIDGET (grid), 20);
    gtk_widget_set_margin_top (GTK_WIDGET (grid), 20);
    gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (grid));
    SpotifyGtkCardSpec cards[] = {
      { .uri = "spotify:album:0000000000000000000001", .title = "Long album fixture title that must stay within its artwork", .subtitle = "Long artist fixture name that must also stay within its artwork" },
      { .uri = "spotify:playlist:0000000000000000000002", .title = "Playlist fixture", .subtitle = "Playlist" },
      { .uri = "local:album:fixture", .title = "Local album", .subtitle = "2026" },
      { .uri = "spotify:artist:0000000000000000000003", .title = "Artist fixture", .subtitle = "Followed artist" }
    };
    spotifygtk_album_grid_set_cards (grid, cards, G_N_ELEMENTS (cards));
    gtk_window_present (GTK_WINDOW (window)); settle ();
    gtk_window_set_focus (GTK_WINDOW (window), NULL);
    GtkPolicyType horizontal, vertical;
    gtk_scrolled_window_get_policy (spotifygtk_album_grid_get_scroller (grid), &horizontal, &vertical);
    g_assert_cmpint (horizontal, ==, shelf ? GTK_POLICY_AUTOMATIC : GTK_POLICY_NEVER);
    g_assert_cmpint (vertical, ==, shelf ? GTK_POLICY_NEVER : GTK_POLICY_AUTOMATIC);
    GtkWidget *card = find_class (GTK_WIDGET (grid), "media-card");
    g_assert_nonnull (card);
    GtkWidget *row = gtk_widget_get_parent (card);
    GtkWidget *art = g_object_get_data (G_OBJECT (card), "art");
    g_assert_cmpint (gtk_widget_get_overflow (art), ==, GTK_OVERFLOW_HIDDEN);
    g_assert_cmpstr (gtk_image_get_icon_name (GTK_IMAGE (art)), ==, "spotifygtk-missing-art-symbolic");
    g_assert_cmpint (gtk_image_get_pixel_size (GTK_IMAGE (art)), ==, 32);
    g_assert_cmpint (gtk_widget_get_width (art), ==, 176);
    g_assert_cmpint (gtk_widget_get_height (art), ==, 176);
    save_preview (window, shelf ? "missing-shelf.png" : "missing-grid.png");
    /* Opaque coloured pixels reveal whether the real image is corner-clipped,
     * rather than just giving its empty placeholder a rounded background. */
    g_autofree guint8 *pixels = g_malloc (176 * 176 * 4);
    for (guint i = 0; i < 176 * 176; i++) {
      pixels[i * 4] = 255; pixels[i * 4 + 1] = 0;
      pixels[i * 4 + 2] = 255; pixels[i * 4 + 3] = 255;
    }
    g_autoptr(GBytes) bytes = g_bytes_new (pixels, 176 * 176 * 4);
    g_autoptr(GdkTexture) fixture = gdk_memory_texture_new (176, 176,
      GDK_MEMORY_R8G8B8A8, bytes, 176 * 4);
    gtk_image_set_pixel_size (GTK_IMAGE (art), 176);
    gtk_widget_remove_css_class (art, "missing-art");
    gtk_image_set_from_paintable (GTK_IMAGE (art), GDK_PAINTABLE (fixture));
    for (guint i = 0; i < G_N_ELEMENTS (themes); i++) {
      apply_theme (themes[i]);
      gtk_widget_unset_state_flags (card, GTK_STATE_FLAG_PRELIGHT);
      gtk_widget_unset_state_flags (row, GTK_STATE_FLAG_PRELIGHT);
      settle ();
      graphene_rect_t c = bounds (card, window), r = bounds (row, window), a = bounds (art, window);
      assert_card_text_alignment (card, window);
      g_autoptr(GdkTexture) idle = render (window);
      g_test_message ("%s cards, theme %u: idle surface", shelf ? "Search" : "Library", i);
      save_preview (window, previews[shelf][i]);
      assert_same_surface (idle, c.origin.x + 8, c.origin.y + c.size.height - 8,
                           10, c.origin.y + c.size.height - 8);
      gint stride = gdk_texture_get_width (idle) * 4;
      g_autofree guint8 *image = g_malloc (stride * gdk_texture_get_height (idle));
      gdk_texture_download (idle, image, stride);
      guint8 *corner = image + (gint) a.origin.y * stride + (gint) a.origin.x * 4;
      guint8 *center = image + (gint) (a.origin.y + a.size.height / 2) * stride +
                       (gint) (a.origin.x + a.size.width / 2) * 4;
      gint difference = 0;
      for (guint channel = 0; channel < 3; channel++) difference += ABS (corner[channel] - center[channel]);
      g_assert_cmpint (difference, >, 10);
      gtk_widget_set_state_flags (row, GTK_STATE_FLAG_PRELIGHT, FALSE);
      gtk_widget_set_state_flags (card, GTK_STATE_FLAG_PRELIGHT, FALSE);
      settle ();
      g_autoptr(GdkTexture) hover = render (window);
      g_test_message ("%s cards, theme %u: row surface", shelf ? "Search" : "Library", i);
      if (r.origin.x + 1 < c.origin.x)
        assert_same_surface (hover, r.origin.x + 1, c.origin.y + c.size.height - 8,
                             10, c.origin.y + c.size.height - 8);
      else
        /* Search's row has no outer padding: its bounds equal the card, so
         * compare the card's two empty insets rather than an interior pixel
         * against the unhovered page background. */
        assert_same_surface (hover, c.origin.x + 8, c.origin.y + c.size.height - 8,
                             c.origin.x + c.size.width - 8, c.origin.y + c.size.height - 8);
    }
    gtk_window_set_default_size (GTK_WINDOW (window), 640, 650);
    settle ();
    assert_card_text_alignment (card, window);
    gtk_window_destroy (GTK_WINDOW (window));
  }
}

static void
assert_home_surfaces (GtkWidget *window, GtkWidget *open, SpotifyGtkAlbumGrid *grid)
{
  GtkWidget *tile = gtk_widget_get_parent (open);
  GtkWidget *play = gtk_widget_get_last_child (tile);
  GtkWidget *card = find_class (GTK_WIDGET (grid), "media-card");
  g_assert_nonnull (card);
  assert_card_text_alignment (card, window);
  GtkWidget *row = gtk_widget_get_parent (card);
  graphene_rect_t t = bounds (tile, window), o = bounds (open, window);
  graphene_rect_t p = bounds (play, window), c = bounds (card, window);
  gint y = t.origin.y + t.size.height - 8;
  g_autoptr(GdkTexture) idle = render (window);
  assert_same_surface (idle, t.origin.x + 100, y, 10, y);
  assert_same_surface (idle, c.origin.x + 8, c.origin.y + c.size.height - 8,
                       10, c.origin.y + c.size.height - 8);
  gtk_widget_set_state_flags (tile, GTK_STATE_FLAG_PRELIGHT, FALSE);
  gtk_widget_set_state_flags (open, GTK_STATE_FLAG_PRELIGHT, FALSE);
  gtk_widget_set_state_flags (play, GTK_STATE_FLAG_PRELIGHT, FALSE);
  gtk_widget_set_state_flags (row, GTK_STATE_FLAG_PRELIGHT, FALSE);
  gtk_widget_set_state_flags (card, GTK_STATE_FLAG_PRELIGHT, FALSE);
  settle ();
  g_autoptr(GdkTexture) hover = render (window);
  assert_same_surface (hover, t.origin.x + 100, y, o.origin.x + o.size.width - 8, y);
  assert_same_surface (hover, t.origin.x + 100, y, p.origin.x + p.size.width / 2, y);
  assert_same_surface (hover, t.origin.x + 100, y,
                       p.origin.x + 4, p.origin.y + p.size.height / 2);
  /* The outer ListView row stays transparent even while its card is hovered. */
  assert_same_surface (hover, c.origin.x + c.size.width + 4,
                       c.origin.y + c.size.height - 8, 10, c.origin.y + c.size.height - 8);
  gtk_widget_unset_state_flags (tile, GTK_STATE_FLAG_PRELIGHT);
  gtk_widget_unset_state_flags (open, GTK_STATE_FLAG_PRELIGHT);
  gtk_widget_unset_state_flags (play, GTK_STATE_FLAG_PRELIGHT);
  gtk_widget_unset_state_flags (row, GTK_STATE_FLAG_PRELIGHT);
  gtk_widget_unset_state_flags (card, GTK_STATE_FLAG_PRELIGHT);
  settle ();
}

static void
test_home_dashboard (void)
{
  GtkWidget *window = adw_application_window_new (NULL);
  gtk_window_set_default_size (GTK_WINDOW (window), 1070, 850);
  SpotifyGtkHomePage *page = spotifygtk_home_page_new ();
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (window), GTK_WIDGET (page));
  HomeAction action = {0};
  g_signal_connect (page, "context-requested", G_CALLBACK (capture_home_context), &action);
  g_signal_connect (page, "destination-requested", G_CALLBACK (capture_home_destination), &action);
  SpotifyHomeCard fixtures[] = {
    { "spotify:album:0000000000000000000001", "Secret Level", "No Mana", "" },
    { "spotify:album:0000000000000000000002", "DRAIN ME", "Das Mörtal", "" },
    { "spotify:playlist:0000000000000000000003", "Playlist #6", "Your playlist", "" },
    { "spotify:album:0000000000000000000004", "We Are Friends, Vol. 10", "Various Artists", "" },
    { "spotify:album:0000000000000000000005", "Gave U My Love", "Tomas Heredia", "" },
    { "spotify:playlist:0000000000000000000006", "On Repeat", "Playlist", "" }
  };
  g_autoptr(GPtrArray) cards = g_ptr_array_new ();
  for (guint i = 0; i < G_N_ELEMENTS (fixtures); i++) g_ptr_array_add (cards, &fixtures[i]);
  SpotifyHomeSection recent = { "Continue listening", "", cards };
  SpotifyHomeSection fresh = { "New releases for you", "", cards };
  g_autoptr(GPtrArray) sections = g_ptr_array_new ();
  g_ptr_array_add (sections, &recent); g_ptr_array_add (sections, &fresh);
  SpotifyHomeFeed feed = { "Good afternoon", sections };
  spotifygtk_home_page_set_feed (page, &feed);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  g_assert_null (find_label (GTK_WIDGET (page), "Customize Home"));
  g_assert_nonnull (find_label (GTK_WIDGET (page), "Your music, right where you left it."));
  GtkWidget *jump = find_label (GTK_WIDGET (page), "Jump back in");
  GtkWidget *primary = find_label (GTK_WIDGET (page), "Fresh for you");
  GtkWidget *rotation = find_label (GTK_WIDGET (page), "Your rotation");
  g_assert_cmpfloat (bounds (primary, window).origin.y, >, bounds (jump, window).origin.y);
  g_assert_cmpfloat (bounds (rotation, window).origin.y, >, bounds (primary, window).origin.y);
  GtkWidget *first = button_for (GTK_WIDGET (page), "Secret Level");
  GtkWidget *third = button_for (GTK_WIDGET (page), "Playlist #6");
  GtkWidget *fourth = button_for (GTK_WIDGET (page), "We Are Friends, Vol. 10");
  g_assert_cmpfloat (fabs (bounds (third, window).origin.y - bounds (first, window).origin.y), <, 1);
  g_assert_cmpfloat (bounds (fourth, window).origin.y, >, bounds (first, window).origin.y);
  GtkWidget *rotation_first = button_for (GTK_WIDGET (page), "On repeat");
  GtkWidget *rotation_last = button_for (GTK_WIDGET (page), "Recently liked");
  g_assert_cmpfloat (fabs (bounds (rotation_first, window).origin.y -
                          bounds (rotation_last, window).origin.y), <, 1);
  g_signal_emit_by_name (first, "clicked");
  g_assert_cmpstr (action.uri, ==, fixtures[0].uri);
  g_assert_false (action.play);
  g_signal_emit_by_name (gtk_widget_get_last_child (gtk_widget_get_parent (first)), "clicked");
  g_assert_true (action.play);
  g_assert_cmpuint (action.contexts, ==, 2);
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "Local collection"), "clicked");
  g_assert_cmpstr (action.destination, ==, "local");
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "Recently liked"), "clicked");
  g_assert_cmpstr (action.destination, ==, "liked");
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "On repeat"), "clicked");
  g_assert_cmpstr (action.uri, ==, fixtures[5].uri);
  GtkScrolledWindow *outer = GTK_SCROLLED_WINDOW (find_type (GTK_WIDGET (page), GTK_TYPE_SCROLLED_WINDOW));
  GtkPolicyType horizontal, vertical;
  gtk_scrolled_window_get_policy (outer, &horizontal, &vertical);
  g_assert_cmpint (vertical, ==, GTK_POLICY_AUTOMATIC);
  GPtrArray *grids = spotifygtk_home_page_get_grids (page);
  guint scrolling_shelves = 0;
  for (guint i = 0; i < grids->len; i++) {
    GtkScrolledWindow *shelf = spotifygtk_album_grid_get_scroller (g_ptr_array_index (grids, i));
    gtk_scrolled_window_get_policy (shelf, &horizontal, &vertical);
    g_assert_cmpint (horizontal, ==, GTK_POLICY_EXTERNAL);
    g_assert_cmpint (vertical, ==, GTK_POLICY_NEVER);
    g_assert_false (gtk_widget_get_mapped (gtk_scrolled_window_get_hscrollbar (shelf)));
    GtkAdjustment *adjustment = gtk_scrolled_window_get_hadjustment (shelf);
    /* Off-page shelves deliberately detach their model to free row trees. */
    if (gtk_adjustment_get_upper (adjustment) == 0) continue;
    g_assert_cmpfloat (gtk_adjustment_get_upper (adjustment), >, gtk_adjustment_get_page_size (adjustment));
    scrolling_shelves++;
    GtkWidget *heading = gtk_widget_get_first_child (gtk_widget_get_parent (
      GTK_WIDGET (g_ptr_array_index (grids, i))));
    GtkWidget *next_arrow = gtk_widget_get_last_child (heading);
    GtkWidget *previous_arrow = gtk_widget_get_prev_sibling (next_arrow);
    g_assert_true (gtk_widget_has_css_class (next_arrow, "home-shelf-arrow"));
    g_assert_true (gtk_widget_get_visible (next_arrow));
    g_assert_false (gtk_widget_get_sensitive (previous_arrow));
    g_signal_emit_by_name (next_arrow, "clicked");
    settle ();
    g_assert_cmpfloat (gtk_adjustment_get_value (adjustment), >, 0);
    g_assert_true (gtk_widget_get_sensitive (previous_arrow));
    g_signal_emit_by_name (previous_arrow, "clicked");
    settle ();
    g_assert_cmpfloat (gtk_adjustment_get_value (adjustment), ==, 0);
    gtk_adjustment_set_value (adjustment, gtk_adjustment_get_page_size (adjustment) * 0.6);
    settle ();
    g_assert_cmpfloat (gtk_adjustment_get_value (adjustment), >, 0);
    gtk_adjustment_set_value (adjustment, 0);
  }
  g_assert_cmpuint (scrolling_shelves, >, 0);
  settle ();
  const SpotifyGtkTheme themes[] = { SPOTIFYGTK_THEME_LIGHT, SPOTIFYGTK_THEME_DARK, SPOTIFYGTK_THEME_DARK_PLUS };
  const gchar *previews[] = { "home-dashboard-light.png", "home-dashboard-dark.png", "home-dashboard-dark-plus.png" };
  for (guint i = 0; i < G_N_ELEMENTS (themes); i++) {
    apply_theme (themes[i]); settle ();
    assert_home_surfaces (window, first, g_ptr_array_index (grids, 1));
    save_preview (window, previews[i]);
  }
  gtk_window_set_default_size (GTK_WINDOW (window), 640, 850);
  settle ();
  g_assert_cmpint (gtk_widget_get_width (window), <=, 640);
  g_assert_cmpfloat (bounds (third, window).origin.y, >, bounds (first, window).origin.y);
  save_preview (window, "home-dashboard-narrow.png");
  g_assert_null (find_label (GTK_WIDGET (page), "See all  ›"));
  g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
  spotifygtk_home_page_clear_cache (page);
  g_assert_false (gtk_widget_get_mapped (first));
  g_assert_nonnull (find_label (GTK_WIDGET (page), "Your library"));
  g_free (action.uri);
  g_free (action.destination);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_account_and_actions (void)
{
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1200, 780);
  SpotifyGtkSettingsPage *page = spotifygtk_settings_page_new ();
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  g_assert_nonnull (find_label (GTK_WIDGET (page), "Account"));
  g_assert_null (find_label (GTK_WIDGET (page), "User"));
  GtkWidget *compact_label = find_label (GTK_WIDGET (page), "Compact mode");
  g_assert_nonnull (compact_label);
  GtkWidget *compact_switch = find_type (gtk_widget_get_parent (
    gtk_widget_get_parent (compact_label)), GTK_TYPE_SWITCH);
  g_assert_nonnull (compact_switch);
  gtk_switch_set_active (GTK_SWITCH (compact_switch), TRUE);
  g_assert_true (spotifygtk_settings_get_compact_mode (spotifygtk_settings_get_default ()));
  gtk_switch_set_active (GTK_SWITCH (compact_switch), FALSE);
  g_assert_false (spotifygtk_settings_get_compact_mode (spotifygtk_settings_get_default ()));
  g_assert_false (gtk_widget_get_sensitive (button_for (GTK_WIDGET (page), "Customize Home")));
  const gchar *actions[] = { "Log out", "Clear cache", "Reset", "Sign in" };
  for (guint i = 0; i < G_N_ELEMENTS (actions); i++) {
    GtkWidget *button = button_for (GTK_WIDGET (page), actions[i]);
    g_assert_false (gtk_widget_has_css_class (button, "pill-button"));
    g_assert_true (gtk_widget_has_css_class (button, "settings-action"));
  }
  spotifygtk_settings_page_set_account (page, "fixture-account");
  g_assert_nonnull (find_label (GTK_WIDGET (page), "Signed in"));
  g_assert_true (gtk_widget_get_visible (button_for (GTK_WIDGET (page), "Log out")));
  g_assert_false (gtk_widget_get_visible (button_for (GTK_WIDGET (page), "Sign in")));
  spotifygtk_settings_page_set_account (page, NULL);
  g_assert_false (gtk_widget_get_visible (button_for (GTK_WIDGET (page), "Log out")));
  g_assert_true (gtk_widget_get_visible (button_for (GTK_WIDGET (page), "Sign in")));
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_artist_glass_boundary (gconstpointer data)
{
  gboolean textured = GPOINTER_TO_UINT (data) != 0;
  guint mismatches = 0;
  g_autoptr(GskRenderer) renderer = NULL;
  if (textured) {
    renderer = gsk_vulkan_renderer_new ();
    g_autoptr(GError) error = NULL;
    if (!gsk_renderer_realize_for_display (renderer, gdk_display_get_default (), &error)) {
      g_test_skip (error ? error->message : "Vulkan renderer unavailable");
      return;
    }
  }
  g_autoptr(GdkTexture) artwork = NULL;
  if (textured) {
    guint8 *rgba = g_malloc (1024 * 512 * 4);
    for (guint y = 0; y < 512; y++) {
      for (guint x = 0; x < 1024; x++) {
        guint8 *pixel = rgba + (y * 1024 + x) * 4;
        pixel[0] = 160 + 40 * sin (y * 0.17);
        pixel[1] = 110 + 50 * sin (y * 0.11);
        pixel[2] = 140 + 30 * cos (y * 0.23);
        pixel[3] = 255;
      }
    }
    g_autoptr(GBytes) bytes = g_bytes_new_take (rgba, 1024 * 512 * 4);
    artwork = gdk_memory_texture_new (1024, 512, GDK_MEMORY_R8G8B8A8, bytes, 1024 * 4);
  }
  const SpotifyGtkTheme themes[] = { SPOTIFYGTK_THEME_LIGHT, SPOTIFYGTK_THEME_DARK_PLUS };
  const guint scales[] = { 75, 90, 100, 130 };
  GtkCssProvider *fixture = gtk_css_provider_new ();
  gtk_css_provider_load_from_string (fixture,
    ".glass-boundary .artist-hero { background: #d49aca; border-radius: 0; }");
  gtk_style_context_add_provider_for_display (gdk_display_get_default (),
    GTK_STYLE_PROVIDER (fixture), GTK_STYLE_PROVIDER_PRIORITY_USER);
  for (guint sample = 0; sample < G_N_ELEMENTS (themes) * G_N_ELEMENTS (scales); sample++) {
    guint theme = sample / G_N_ELEMENTS (scales);
    guint scale = scales[sample % G_N_ELEMENTS (scales)];
    spotifygtk_settings_set_ui_scale (spotifygtk_settings_get_default (), scale, TRUE);
    apply_theme (themes[theme]);
    GtkWidget *window = gtk_window_new ();
    gtk_window_set_default_size (GTK_WINDOW (window), theme ? 1200 : 901, 620);
    SpotifyGtkArtistPage *page = spotifygtk_artist_page_new ();
    spotifygtk_artist_page_set_following (page, FALSE);
    gtk_widget_add_css_class (GTK_WIDGET (page), "glass-boundary");
    gtk_widget_set_margin_start (GTK_WIDGET (page), 36);
    gtk_widget_set_margin_end (GTK_WIDGET (page), 36);
    gtk_widget_set_margin_top (GTK_WIDGET (page), 24);
    gtk_window_set_child (GTK_WINDOW (window), spotifygtk_presentation_wrap (GTK_WIDGET (page)));
    gtk_window_present (GTK_WINDOW (window));
    settle ();
    GtkWidget *hero = find_class (GTK_WIDGET (page), "artist-hero");
    if (artwork)
      gtk_picture_set_paintable (GTK_PICTURE (find_type (hero, GTK_TYPE_PICTURE)),
                                  GDK_PAINTABLE (artwork));
    GtkWidget *spacer = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_size_request (spacer, -1, 1600);
    gtk_box_append (GTK_BOX (gtk_widget_get_parent (hero)), spacer);
    settle ();
    GtkWidget *scroller = find_type (GTK_WIDGET (page), GTK_TYPE_SCROLLED_WINDOW);
    gtk_adjustment_set_value (gtk_scrolled_window_get_vadjustment (
      GTK_SCROLLED_WINDOW (scroller)), 160.25);
    settle ();
    graphene_rect_t edge = bounds (scroller, window);
    double device_scale = gdk_surface_get_scale (
      gtk_native_get_surface (GTK_NATIVE (window)));
    g_autoptr(GdkTexture) image = render_with_renderer (window, device_scale, renderer);
    gint stride = gdk_texture_get_width (image) * 4;
    g_autofree guint8 *pixels = g_malloc (stride * gdk_texture_get_height (image));
    gdk_texture_download (image, pixels, stride);
    g_autofree guint8 *reference = NULL;
    if (artwork) {
      GtkWidget *parent = gtk_widget_get_parent (hero);
      GtkSnapshot *snapshot = gtk_snapshot_new ();
      graphene_matrix_t transform;
      g_assert_true (gtk_widget_compute_transform (parent, window, &transform));
      gtk_snapshot_scale (snapshot, device_scale, device_scale);
      gtk_snapshot_transform_matrix (snapshot, &transform);
      gtk_widget_snapshot_child (parent, hero, snapshot);
      g_autoptr(GskRenderNode) node = gtk_snapshot_free_to_node (snapshot);
      graphene_rect_t viewport = GRAPHENE_RECT_INIT (0, 0,
        gtk_widget_get_width (window) * device_scale,
        gtk_widget_get_height (window) * device_scale);
      g_autoptr(GdkTexture) expected_image = gsk_renderer_render_texture (
        renderer ? renderer : gtk_native_get_renderer (GTK_NATIVE (window)), node, &viewport);
      reference = g_malloc (stride * gdk_texture_get_height (image));
      gdk_texture_download (expected_image, reference, stride);
    }
    double edge_pixel = edge.origin.y * device_scale;
    gint x = gtk_widget_get_width (window) * device_scale / 2;
    gint y = (gint) floor (edge_pixel);
    g_autofree gchar *preview = g_strdup_printf ("artist-boundary-%s-%u-%u.png",
      theme ? "dark" : "white", scale, textured);
    const gchar *dir = g_getenv ("SPOTIFYGTK_TEST_PREVIEWS");
    if (dir && *dir) {
      g_autofree gchar *path = g_build_filename (dir, preview, NULL);
      g_assert_true (gdk_texture_save_to_png (image, path));
    }
    for (gint row = y - 2; row <= y + 2; row++) {
      const guint8 *pixel = pixels + row * stride + x * 4;
      g_test_message ("theme=%u scale=%u edge=%.2f row=%d B=%u G=%u R=%u",
        theme, scale, edge_pixel, row, pixel[0], pixel[1], pixel[2]);
    }
    const guint8 solid[] = { 202, 154, 212 };
    for (gint row = y; row <= (gint) ceil (edge_pixel) + 1; row++) {
      const guint8 *pixel = pixels + row * stride + x * 4;
      const guint8 *expected = reference ? reference + row * stride + x * 4 : solid;
      g_test_message ("row=%d expected B=%u G=%u R=%u", row,
        expected[0], expected[1], expected[2]);
      for (guint channel = 0; channel < G_N_ELEMENTS (solid); channel++)
        mismatches += abs ((gint) pixel[channel] - expected[channel]) > 5;
    }
    gtk_window_destroy (GTK_WINDOW (window));
    settle ();
  }
  gtk_style_context_remove_provider_for_display (gdk_display_get_default (), GTK_STYLE_PROVIDER (fixture));
  g_object_unref (fixture);
  spotifygtk_settings_set_ui_scale (spotifygtk_settings_get_default (), 0, FALSE);
  apply_theme (SPOTIFYGTK_THEME_DARK_PLUS);
  if (renderer) gsk_renderer_unrealize (renderer);
  g_assert_cmpuint (mismatches, ==, 0);
}

static void
test_artist_follow_alignment (void)
{
  spotifygtk_settings_set_compact_mode (spotifygtk_settings_get_default (), TRUE);
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1200, 780);
  SpotifyGtkArtistPage *page = spotifygtk_artist_page_new ();
  spotifygtk_artist_page_set_following (page, FALSE);
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *follow = button_for (GTK_WIDGET (page), "Follow");
  GtkWidget *hero = find_class (GTK_WIDGET (page), "artist-hero");
  GtkWidget *spacer = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_size_request (spacer, -1, 1600);
  gtk_box_append (GTK_BOX (gtk_widget_get_parent (hero)), spacer);
  settle ();
  graphene_rect_t f = bounds (follow, window), h = bounds (hero, window);
  g_test_message ("Follow right %.1f, hero right %.1f", f.origin.x + f.size.width,
                  h.origin.x + h.size.width);
  g_assert_cmpfloat (fabs (f.origin.x + f.size.width - h.origin.x - h.size.width), <=, 1);
  GtkCssProvider *fixture = gtk_css_provider_new ();
  gtk_css_provider_load_from_string (fixture, ".artist-hero { background: #2040c0; }");
  gtk_style_context_add_provider_for_display (gdk_display_get_default (),
    GTK_STYLE_PROVIDER (fixture), GTK_STYLE_PROVIDER_PRIORITY_USER);
  GtkWidget *scroller = find_type (GTK_WIDGET (page), GTK_TYPE_SCROLLED_WINDOW);
  graphene_rect_t scroll_before = bounds (scroller, window);
  GtkWidget *bar = gtk_scrolled_window_get_vscrollbar (GTK_SCROLLED_WINDOW (scroller));
  graphene_rect_t bar_before = bounds (bar, window);
  gtk_adjustment_set_value (gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scroller)), 160);
  const SpotifyGtkTheme themes[] = { SPOTIFYGTK_THEME_LIGHT, SPOTIFYGTK_THEME_DARK_PLUS };
  for (guint theme = 0; theme < G_N_ELEMENTS (themes); theme++) {
    apply_theme (themes[theme]);
    settle ();
    graphene_rect_t scroll_after = bounds (scroller, window), bar_after = bounds (bar, window);
    graphene_rect_t follow_after = bounds (follow, window);
    g_assert_true (graphene_rect_equal (&scroll_before, &scroll_after));
    g_assert_true (graphene_rect_equal (&bar_before, &bar_after));
    g_assert_true (graphene_rect_equal (&f, &follow_after));
    g_autoptr(GdkTexture) image = render (window);
    gint stride = gdk_texture_get_width (image) * 4;
    g_autofree guint8 *pixels = g_malloc (stride * gdk_texture_get_height (image));
    gdk_texture_download (image, pixels, stride);
    gint x = gtk_widget_get_width (window) / 2, y = (gint) scroll_after.origin.y / 2;
    const guint8 *pixel = pixels + y * stride + x * 4;
    g_test_message ("artist header backdrop: B=%u G=%u R=%u", pixel[0], pixel[1], pixel[2]);
    g_assert_cmpint (pixel[0], >, pixel[2] + 20);
    save_preview (window, theme == 0 ? "artist-glass-white.png" : "artist-glass-dark.png");
  }
  gtk_style_context_remove_provider_for_display (gdk_display_get_default (), GTK_STYLE_PROVIDER (fixture));
  g_object_unref (fixture);
  gtk_window_set_default_size (GTK_WINDOW (window), 1500, 780);
  settle ();
  gtk_adjustment_set_value (gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scroller)), 0);
  settle ();
  f = bounds (follow, window); h = bounds (hero, window);
  g_assert_cmpfloat (fabs (f.origin.x + f.size.width - h.origin.x - h.size.width), <=, 1);
  gtk_box_remove (GTK_BOX (gtk_widget_get_parent (hero)), spacer);
  settle ();
  f = bounds (follow, window); h = bounds (hero, window);
  g_assert_cmpfloat (fabs (f.origin.x + f.size.width - h.origin.x - h.size.width), <=, 1);
  gtk_window_destroy (GTK_WINDOW (window));
}

static gboolean
fixture_release_action (const gchar *uri, gboolean toggle, gpointer data)
{
  gboolean *saved = data;
  g_assert_true (g_str_has_prefix (uri, "spotify:album:"));
  if (toggle) *saved = !*saved;
  return *saved;
}

static void
fixture_release_play (SpotifyGtkTrackList *list, gpointer track, gpointer data)
{
  gchar **uri = data;
  g_free (*uri);
  *uri = g_strdup (((SpotifyNativeTrack *) track)->uri);
  (void) list;
}

static void
fixture_release_wire (SpotifyGtkTrackList *list, gpointer data)
{
  g_signal_connect (list, "track-activated", G_CALLBACK (fixture_release_play), data);
}

static void
test_artist_large_discography (gconstpointer data)
{
  guint tracks_per_release = GPOINTER_TO_UINT (data);
  spotifygtk_settings_set_compact_mode (spotifygtk_settings_get_default (), FALSE);
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1100, 780);
  SpotifyGtkArtistPage *page = spotifygtk_artist_page_new ();
  g_autoptr(GPtrArray) releases = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_release_free);
  for (guint i = 0; i < 54; i++) {
    SpotifyNativeRelease *release = g_new0 (SpotifyNativeRelease, 1);
    release->uri = g_strdup_printf ("spotify:album:fixture%u", i);
    release->name = g_strdup_printf ("Fixture release %u", i);
    release->year = 2026;
    release->type = SPOTIFY_ALBUM_TYPE_ALBUM;
    release->tracks = g_ptr_array_new_with_free_func ((GDestroyNotify) spotifygtk_native_track_free);
    for (guint j = 0; j < tracks_per_release; j++) {
      SpotifyNativeTrack track = { .name = "Fixture track", .artists = "Fixture artist",
        .duration_ms = 180000, .album_uri = release->uri };
      g_autofree gchar *uri = g_strdup_printf ("local:track:fixture-%u-%u", i, j);
      track.uri = uri;
      g_ptr_array_add (release->tracks, spotifygtk_native_track_copy (&track));
    }
    g_ptr_array_add (releases, release);
  }
  spotifygtk_artist_page_set_releases (page, releases);
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *scroller = find_type (GTK_WIDGET (page), GTK_TYPE_SCROLLED_WINDOW);
  GtkWidget *header = find_class (GTK_WIDGET (page), "artist-release-header");
  g_assert_nonnull (header);
  GtkWidget *view = gtk_widget_get_ancestor (header, GTK_TYPE_LIST_VIEW);
  gboolean extent_cache = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (view),
    "gtk4-enhanced-item-extents-default-v1")) > 0;
  if (tracks_per_release == 1 && !extent_cache) {
    g_test_skip ("Stable section extents are unavailable in this GTK runtime");
    gtk_window_destroy (GTK_WINDOW (window));
    return;
  }
  guint realized = 0;
  for (GtkWidget *child = gtk_widget_get_first_child (view); child;
       child = gtk_widget_get_next_sibling (child)) realized++;
  g_test_message ("large artist: realized=%u model=%u viewport=%d list-height=%d", realized,
    g_list_model_get_n_items (G_LIST_MODEL (gtk_list_view_get_model (GTK_LIST_VIEW (view)))),
    gtk_widget_get_height (scroller), gtk_widget_get_height (view));
  g_assert_cmpuint (realized, <, 300);
  GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scroller));
  gdouble previous_upper = gtk_adjustment_get_upper (adjustment);
  gdouble initial_upper = previous_upper;
  gboolean grouped_extents = g_object_get_data (G_OBJECT (view),
    "gtk4-enhanced-item-extents-groups-v1") != NULL;
  if (GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (view),
      "gtk4-enhanced-item-extents-groups-version")) == 1)
    g_assert_true (grouped_extents);
  g_test_message ("grouped extents=%d initial scroll range=%.0f", grouped_extents, initial_upper);
  guint steps = tracks_per_release == 1 ? 40 : 8;
  for (guint step = 0; step < steps; step++) {
    guint position = step < steps / 2 ? step : steps - step;
    gtk_adjustment_set_value (adjustment, position * 280.0);
    gint64 until = g_get_monotonic_time () + 120000;
    while (g_get_monotonic_time () < until) {
      while (g_main_context_iteration (NULL, FALSE));
      g_usleep (1000);
    }
    gdouble upper = gtk_adjustment_get_upper (adjustment);
    if (grouped_extents)
      g_assert_cmpfloat (fabs (upper - initial_upper), <=, 1);
    else if (extent_cache)
      g_assert_cmpfloat (upper + 1, >=, previous_upper);
    previous_upper = upper;
  }
  gtk_window_destroy (GTK_WINDOW (window));
}

/* Exercise ordering through the page's public release and sort controls. */
static void
test_artist_release_order (void)
{
  spotifygtk_settings_set_compact_mode (spotifygtk_settings_get_default (), FALSE);
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1100, 800);
  SpotifyGtkArtistPage *page = spotifygtk_artist_page_new ();
  g_autoptr(GPtrArray) releases = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_release_free);
  const gint years[] = { 2025, 2026, 2019, 2026, 0 };
  for (guint i = 0; i < G_N_ELEMENTS (years); i++) {
    SpotifyNativeRelease *r = g_new0 (SpotifyNativeRelease, 1);
    r->uri = g_strdup_printf ("spotify:album:000000000000000000000%u", i);
    r->name = g_strdup_printf ("Fixture release %u", i);
    r->year = years[i];
    r->type = i == 0 ? SPOTIFY_ALBUM_TYPE_SINGLE : SPOTIFY_ALBUM_TYPE_ALBUM;
    r->tracks = g_ptr_array_new_with_free_func (
      (GDestroyNotify) spotifygtk_native_track_free);
    g_autofree gchar *track_uri = g_strdup_printf ("spotify:track:000000000000000000000%u", i);
    SpotifyNativeTrack track = { .uri = track_uri, .name = r->name,
      .artists = "Fixture artist", .album_uri = r->uri, .duration_ms = 180000 };
    g_ptr_array_add (r->tracks, spotifygtk_native_track_copy (&track));
    g_ptr_array_add (releases, r);
  }
  spotifygtk_artist_page_set_releases (page, releases);
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *header = find_class (GTK_WIDGET (page), "artist-release-header");
  g_assert_nonnull (header);
  SpotifyGtkTrackList *list = SPOTIFYGTK_TRACK_LIST (
    gtk_widget_get_ancestor (header, SPOTIFYGTK_TYPE_TRACK_LIST));
  const guint expected[][5] = {
    { 1, 3, 0, 2, 4 }, /* All: newest first, stable ties, unknown last. */
    { 2, 0, 1, 3, 4 }, /* Reverse All: oldest first, unknown still last. */
    { 0, 1, 3, 2, 4 }, /* Singles promoted; each group newest first. */
    { 1, 3, 2, 4, 0 }, /* Reverse Singles: other kinds promoted. */
  };
  const gchar *buttons[] = { NULL, "All ↑", "Singles", "Singles ↑" };
  for (guint step = 0; step < G_N_ELEMENTS (expected); step++) {
    if (buttons[step])
      g_signal_emit_by_name (button_for (GTK_WIDGET (page), buttons[step]), "clicked");
    g_autoptr(GPtrArray) tracks = spotifygtk_track_list_snapshot (list);
    g_assert_cmpuint (tracks->len, ==, G_N_ELEMENTS (years));
    for (guint j = 0; j < tracks->len; j++) {
      SpotifyNativeTrack *track = g_ptr_array_index (tracks, j);
      SpotifyNativeRelease *r = g_ptr_array_index (releases, expected[step][j]);
      g_assert_cmpstr (track->album_uri, ==, r->uri);
    }
  }
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_artist_release_layout (void)
{
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  spotifygtk_settings_set_compact_mode (settings, FALSE);
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1100, 800);
  SpotifyGtkArtistPage *page = spotifygtk_artist_page_new ();
  g_autofree gchar *played_uri = NULL;
  spotifygtk_artist_page_set_following (page, FALSE);
  spotifygtk_artist_page_set_list_wire (page, fixture_release_wire, &played_uri);
  gboolean saved = FALSE;
  spotifygtk_artist_page_set_release_action (page, fixture_release_action, &saved);
  g_autoptr(GPtrArray) releases = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_release_free);
  for (guint i = 0; i < 2; i++) {
    SpotifyNativeRelease *release = g_new0 (SpotifyNativeRelease, 1);
    release->uri = g_strdup_printf ("spotify:album:000000000000000000000%u", i);
    release->name = g_strdup_printf ("Fixture release %u", i);
    release->year = 2026 - i;
    release->type = SPOTIFY_ALBUM_TYPE_ALBUM;
    release->tracks = g_ptr_array_new_with_free_func ((GDestroyNotify) spotifygtk_native_track_free);
    for (guint j = 0; j < 2; j++) {
      SpotifyNativeTrack track = { .name = "Fixture track", .artists = "Fixture artist",
        .duration_ms = 180000, .album_uri = release->uri };
      g_autofree gchar *uri = g_strdup_printf ("spotify:track:00000000000000000000%u%u", i, j);
      track.uri = uri;
      g_ptr_array_add (release->tracks, spotifygtk_native_track_copy (&track));
    }
    g_ptr_array_add (releases, release);
  }
  spotifygtk_artist_page_set_releases (page, releases);
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *header = find_class (GTK_WIDGET (page), "artist-release-header");
  g_assert_nonnull (header);
  g_assert_null (gtk_widget_get_ancestor (header, SPOTIFYGTK_TYPE_TRACK_ROW));
  GtkListView *release_view = GTK_LIST_VIEW (gtk_widget_get_ancestor (header, GTK_TYPE_LIST_VIEW));
  GtkSelectionModel *model = gtk_list_view_get_model (release_view);
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 7);
  SpotifyGtkTrackList *release_list = SPOTIFYGTK_TRACK_LIST (
    gtk_widget_get_ancestor (header, SPOTIFYGTK_TYPE_TRACK_LIST));
  g_autoptr(GPtrArray) playable = spotifygtk_track_list_snapshot (release_list);
  g_assert_cmpuint (playable->len, ==, 4);
  for (guint i = 0; i < playable->len; i++) {
    const SpotifyNativeTrack *track = g_ptr_array_index (playable, i);
    g_assert_true (g_str_has_prefix (track->uri, "spotify:track:"));
    g_assert_null (track->section_title);
    g_assert_null (track->section_detail);
  }
  g_signal_emit_by_name (release_view, "activate", 0); /* Page header cannot play. */
  g_assert_null (played_uri);
  g_signal_emit_by_name (release_view, "activate", 1);
  g_assert_null (played_uri); /* Release heading cannot play. */
  g_signal_emit_by_name (release_view, "activate", 2);
  g_assert_cmpstr (played_uri, ==, "spotify:track:0000000000000000000000");
  g_assert_true (gtk_widget_get_visible (find_class (GTK_WIDGET (page), "artist-hero")));
  g_assert_true (gtk_widget_get_visible (GTK_WIDGET (spotifygtk_artist_page_get_list (page))));
  g_assert_nonnull (find_label (GTK_WIDGET (page), "Top tracks"));
  g_assert_true (gtk_widget_get_visible (button_for (GTK_WIDGET (page), "Follow")));
  /* The page header can fill the viewport. Realize the first release before
   * inspecting artwork geometry instead of relying on offscreen allocation. */
  gtk_list_view_scroll_to (release_view, 1, GTK_LIST_SCROLL_NONE, NULL);
  settle ();
  header = find_class (GTK_WIDGET (page), "artist-release-header");
  GtkWidget *cover = find_class (header, "artist-release-cover");
  graphene_rect_t rect = bounds (cover, window);
  g_assert_cmpfloat (rect.size.width, ==, 226);
  g_assert_cmpfloat (rect.size.height, ==, 226);
  g_assert_cmpint (gtk_widget_get_overflow (cover), ==, GTK_OVERFLOW_HIDDEN);
  g_signal_emit_by_name (button_for (header, "Save"), "clicked");
  g_assert_true (saved);
  g_assert_nonnull (button_for (header, "Saved"));
  g_signal_emit_by_name (button_for (header, "Play"), "clicked");
  g_assert_cmpstr (played_uri, ==, "spotify:track:0000000000000000000000");
  const SpotifyGtkTheme themes[] = { SPOTIFYGTK_THEME_LIGHT, SPOTIFYGTK_THEME_DARK_PLUS };
  for (guint i = 0; i < G_N_ELEMENTS (themes); i++) {
    apply_theme (themes[i]); settle ();
    save_preview (window, i ? "artist-releases-dark-plus.png" : "artist-releases-light.png");
  }
  /* Header and track 1 have separate GTK items and interaction surfaces. */
  GtkWidget *scroller = find_type (GTK_WIDGET (page), GTK_TYPE_SCROLLED_WINDOW);
  GtkAdjustment *vadj = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scroller));
  gtk_adjustment_set_value (vadj, gtk_adjustment_get_value (vadj) +
    bounds (header, scroller).origin.y - 20);
  settle ();
  header = find_class (GTK_WIDGET (page), "artist-release-header");
  GtkWidget *header_item = gtk_widget_get_parent (header);
  g_assert_true (gtk_widget_has_css_class (header_item, "section-header-row"));
  g_assert_null (find_type (header_item, SPOTIFYGTK_TYPE_TRACK_ROW));
  GtkWidget *item = gtk_widget_get_next_sibling (header_item);
  g_assert_nonnull (item);
  GtkWidget *first_row = find_type (item, SPOTIFYGTK_TYPE_TRACK_ROW);
  g_assert_nonnull (first_row);
  GtkWidget *second_item = gtk_widget_get_next_sibling (item);
  g_assert_nonnull (second_item);
  for (guint i = 0; i < G_N_ELEMENTS (themes); i++) {
    apply_theme (themes[i]);
    gtk_widget_set_state_flags (header_item, GTK_STATE_FLAG_PRELIGHT, FALSE);
    gtk_widget_set_state_flags (item, GTK_STATE_FLAG_PRELIGHT, FALSE);
    gtk_widget_set_state_flags (second_item, GTK_STATE_FLAG_PRELIGHT, FALSE);
    settle ();
    g_autoptr(GdkTexture) hovered = render (window);
    graphene_rect_t h = bounds (header, window), b = bounds (item, window);
    assert_pixel (hovered, h.origin.x + h.size.width - 30, h.origin.y + 25,
                  i ? 0 : 255);
    graphene_rect_t second = bounds (second_item, window);
    g_assert_cmpfloat (fabs (b.origin.x - second.origin.x), <=, 1);
    g_assert_cmpfloat (fabs (b.size.width - second.size.width), <=, 1);
    g_assert_cmpfloat (fabs (b.size.height - second.size.height), <=, 1);
    g_assert_cmpfloat (b.origin.y, >=, h.origin.y + h.size.height);
    /* First and subsequent tracks use the same ordinary row rendering. */
    gint stride = gdk_texture_get_width (hovered) * 4;
    g_autofree guint8 *pixels = g_malloc (stride * gdk_texture_get_height (hovered));
    gdk_texture_download (hovered, pixels, stride);
    const gint xs[] = { 0, 2, (gint) b.size.width - 160, (gint) b.size.width - 1 };
    const gint ys[] = { 0, 2, (gint) b.size.height / 2, (gint) b.size.height - 1 };
    for (guint x = 0; x < G_N_ELEMENTS (xs); x++)
      for (guint y = 0; y < G_N_ELEMENTS (ys); y++)
        for (guint c = 0; c < 3; c++) {
          guint8 first_pixel = pixels[((gint) b.origin.y + ys[y]) * stride +
            ((gint) b.origin.x + xs[x]) * 4 + c];
          guint8 second_pixel = pixels[((gint) second.origin.y + ys[y]) * stride +
            ((gint) second.origin.x + xs[x]) * 4 + c];
          if (ABS (first_pixel - second_pixel) > 1)
            g_test_message ("hover theme=%u x=%d y=%d channel=%u first=%u second=%u",
                            i, xs[x], ys[y], c, first_pixel, second_pixel);
          g_assert_cmpint (ABS (first_pixel - second_pixel), <=, 1);
        }
    gtk_widget_unset_state_flags (item, GTK_STATE_FLAG_PRELIGHT);
    gtk_widget_unset_state_flags (header_item, GTK_STATE_FLAG_PRELIGHT);
    gtk_widget_unset_state_flags (second_item, GTK_STATE_FLAG_PRELIGHT);
  }
  GWeakRef old_header;
  g_weak_ref_init (&old_header, header);
  GtkPicture *picture = GTK_PICTURE (find_type (header, GTK_TYPE_PICTURE));
  g_autoptr(GBytes) bytes = g_bytes_new_take (g_malloc0 (320 * 320 * 4), 320 * 320 * 4);
  GdkTexture *texture = gdk_memory_texture_new (320, 320, GDK_MEMORY_R8G8B8A8, bytes, 320 * 4);
  GWeakRef old_texture;
  g_weak_ref_init (&old_texture, texture);
  gtk_picture_set_paintable (picture, GDK_PAINTABLE (texture));
  g_object_unref (texture);
  spotifygtk_settings_set_compact_mode (settings, TRUE);
  settle ();
  g_assert_null (find_class (GTK_WIDGET (page), "artist-release-header"));
  g_assert_nonnull (find_class (GTK_WIDGET (page), "section-header-row"));
  g_assert_true (gtk_widget_get_visible (find_class (GTK_WIDGET (page), "artist-hero")));
  g_autoptr(GObject) previous = g_weak_ref_get (&old_header);
  g_assert_null (previous);
  g_weak_ref_clear (&old_header);
  g_autoptr(GObject) previous_texture = g_weak_ref_get (&old_texture);
  g_assert_null (previous_texture);
  g_weak_ref_clear (&old_texture);
  spotifygtk_settings_set_compact_mode (settings, FALSE);
  settle ();
  g_assert_nonnull (find_class (GTK_WIDGET (page), "artist-release-header"));
  gtk_window_set_default_size (GTK_WINDOW (window), 680, 600);
  settle ();
  gtk_window_destroy (GTK_WINDOW (window));
  settle ();
  spotifygtk_settings_set_compact_mode (settings, TRUE);
}

static void
test_track_list_retained_budget (void)
{
  g_autoptr(GPtrArray) tracks = g_ptr_array_new_with_free_func (
    (GDestroyNotify) spotifygtk_native_track_free);
  for (guint i = 0; i < 1000; i++) {
    g_autofree gchar *uri = g_strdup_printf ("spotify:track:fixture%u", i);
    SpotifyNativeTrack track = { .uri = uri, .name = "Fixture track",
      .artists = "Fixture artist", .duration_ms = 180000 };
    g_ptr_array_add (tracks, spotifygtk_native_track_copy (&track));
  }
  guint normal = 0;
  const gint heights[] = {700, 1800};
  for (guint i = 0; i < G_N_ELEMENTS (heights); i++) {
    GtkWidget *window = gtk_window_new ();
    gtk_widget_set_size_request (window, 900, heights[i]);
    gtk_window_set_default_size (GTK_WINDOW (window), 900, heights[i]);
    SpotifyGtkTrackList *list = spotifygtk_track_list_new ();
    spotifygtk_track_list_set_show_cover (list, FALSE);
    spotifygtk_track_list_set_numbered (list, TRUE);
    spotifygtk_track_list_set_native_tracks (list, tracks);
    gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (list));
    gtk_window_present (GTK_WINDOW (window));
    settle ();
    GtkWidget *view = find_type (GTK_WIDGET (list), GTK_TYPE_LIST_VIEW);
    if (GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (view),
          "gtk4-enhanced-list-pool-version")) == 1) {
      guint applied = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (view),
        "gtk4-enhanced-list-pool-applied-v1"));
      g_test_message ("retained row budget at viewport height %d: %u",
        gtk_widget_get_height (view), applied);
      if (i == 0) {
        normal = applied;
        g_assert_cmpuint (applied, ==, 48);
      } else {
        g_assert_cmpuint (applied, >, normal);
      }
    }
    gtk_window_destroy (GTK_WINDOW (window));
    settle ();
  }
}

static void
test_liked_mixed_dates (void)
{
  g_autoptr(SpotifyGtkLikedSongsPage) page = g_object_ref_sink (spotifygtk_liked_songs_page_new ());
  SpotifyNativeTrack local = { .uri = "local:track:fixture", .name = "Old local", .liked_at = 200 };
  SpotifyNativeTrack legacy = { .uri = "local:track:legacy", .name = "Undated local" };
  SpotifyNativeTrack newer = { .uri = "spotify:track:new", .name = "New Spotify",
    .section_title = "Artist release heading", .section_detail = "Album · 2026" };
  SpotifyNativeTrack older = { .uri = "spotify:track:old", .name = "Old Spotify" };
  spotifygtk_liked_songs_page_add_track (page, &local);
  spotifygtk_liked_songs_page_add_track (page, &legacy);
  spotifygtk_liked_songs_page_add_track (page, &newer);
  spotifygtk_liked_songs_page_add_track (page, &older);
  g_autoptr(GHashTable) dates = g_hash_table_new (g_str_hash, g_str_equal);
  gint64 new_date = 300, old_date = 100;
  g_hash_table_insert (dates, newer.uri, &new_date);
  g_hash_table_insert (dates, older.uri, &old_date);
  spotifygtk_liked_songs_page_update_dates (page, dates, TRUE);
  g_autoptr(GPtrArray) tracks = spotifygtk_track_list_snapshot (
    spotifygtk_liked_songs_page_get_list (page));
  g_assert_cmpuint (tracks->len, ==, 4);
  for (guint i = 0; i < tracks->len; i++) {
    const SpotifyNativeTrack *track = g_ptr_array_index (tracks, i);
    g_assert_null (track->section_title);
    g_assert_null (track->section_detail);
  }
  g_assert_cmpstr (((SpotifyNativeTrack *) tracks->pdata[0])->uri, ==, newer.uri);
  g_assert_cmpstr (((SpotifyNativeTrack *) tracks->pdata[1])->uri, ==, local.uri);
  g_assert_cmpstr (((SpotifyNativeTrack *) tracks->pdata[2])->uri, ==, older.uri);
  g_assert_cmpstr (((SpotifyNativeTrack *) tracks->pdata[3])->uri, ==, legacy.uri);
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "Date added ↑"), "clicked");
  g_clear_pointer (&tracks, g_ptr_array_unref);
  tracks = spotifygtk_track_list_snapshot (spotifygtk_liked_songs_page_get_list (page));
  g_assert_cmpstr (((SpotifyNativeTrack *) tracks->pdata[0])->uri, ==, legacy.uri);
}

static void
test_duplicate_track_position (void)
{
  g_autoptr(SpotifyGtkTrackList) list = g_object_ref_sink (spotifygtk_track_list_new ());
  SpotifyNativeTrack first = { .uri = "local:duplicate", .name = "First" };
  SpotifyNativeTrack middle = { .uri = "local:middle", .name = "Middle" };
  SpotifyNativeTrack last = { .uri = "local:duplicate", .name = "Last" };
  g_autoptr(GPtrArray) tracks = g_ptr_array_new ();
  g_ptr_array_add (tracks, &first);
  g_ptr_array_add (tracks, &middle);
  g_ptr_array_add (tracks, &last);
  spotifygtk_track_list_set_native_tracks (list, tracks);
  GtkListView *view = GTK_LIST_VIEW (find_type (GTK_WIDGET (list), GTK_TYPE_LIST_VIEW));
  GListModel *model = G_LIST_MODEL (gtk_list_view_get_model (view));
  g_autoptr(SpotifyGtkTrackItem) item = g_list_model_get_item (model, 2);
  const SpotifyNativeTrack *selected = spotifygtk_track_item_get_track (item);
  gint index;
  g_autoptr (GPtrArray) snapshot
      = spotifygtk_track_list_snapshot_for_track (list, selected, &index);
  g_assert_cmpuint (snapshot->len, ==, 3);
  g_assert_cmpint (index, ==, 2);
  g_assert_cmpstr (spotifygtk_track_list_first_track (list)->name, ==, "First");
}

static void
test_liked_playback_snapshot (void)
{
  g_autoptr(SpotifyGtkLikedSongsPage) page = g_object_ref_sink (spotifygtk_liked_songs_page_new ());
  SpotifyGtkTrackList *list = spotifygtk_liked_songs_page_get_list (page);
  SpotifyNativeTrack a = { .uri = "local:track:first", .name = "First", .liked_at = 8 };
  SpotifyNativeTrack b = { .uri = "local:track:second", .name = "Second", .liked_at = 8 };
  SpotifyNativeTrack c = { .uri = "local:track:third", .name = "Third", .liked_at = 2 };
  spotifygtk_liked_songs_page_add_track (page, &a);
  spotifygtk_liked_songs_page_add_track (page, &b);
  spotifygtk_liked_songs_page_add_track (page, &c);
  const SpotifyNativeTrack *first = spotifygtk_track_list_first_track (list);
  g_assert_cmpstr (first->uri, ==, b.uri);
  gint selected = -1;
  g_autoptr(GPtrArray) queue = spotifygtk_track_list_snapshot_for_track (list, first, &selected);
  g_assert_cmpint (selected, ==, 0);
  g_assert_cmpuint (queue->len, ==, 3);
  GtkWidget *entry = find_type (GTK_WIDGET (page), GTK_TYPE_SEARCH_ENTRY);
  gtk_editable_set_text (GTK_EDITABLE (entry), "thi");
  g_signal_emit_by_name (entry, "search-changed");
  g_assert_cmpstr (spotifygtk_track_list_first_track (list)->uri, ==, c.uri);
  spotifygtk_liked_songs_page_remove_track (page, b.uri);
  gtk_editable_set_text (GTK_EDITABLE (entry), "");
  g_signal_emit_by_name (entry, "search-changed");
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "A–Z"), "clicked");
  SpotifyNativeTrack d = { .uri = "local:track:fourth", .name = "Fourth" };
  spotifygtk_liked_songs_page_add_track (page, &d);
  g_autoptr(GPtrArray) visible = spotifygtk_track_list_snapshot (list);
  g_assert_cmpuint (visible->len, ==, 3);
  g_assert_cmpstr (((SpotifyNativeTrack *)visible->pdata[1])->uri, ==, d.uri);
  g_clear_object (&page);
  g_assert_cmpstr (((SpotifyNativeTrack *)queue->pdata[0])->name, ==, "Second");
  g_assert_cmpstr (((SpotifyNativeTrack *)queue->pdata[1])->uri, ==, a.uri);
  g_assert_cmpstr (((SpotifyNativeTrack *)queue->pdata[2])->uri, ==, c.uri);
}

static void
test_saved_playback_order (void)
{
  SpotifyGtkNativeWindow state = { .context_index = 1, .order_pos = 1 };
  SpotifyNativeTrack first = { .uri = "spotify:track:first", .name = "First" };
  SpotifyNativeTrack second = { .uri = "spotify:track:second", .name = "Second" };
  state.play_context_uri = g_strdup ("spotify:playlist:fixture");
  state.current_track_uri = second.uri;
  state.play_context = g_ptr_array_new_with_free_func ((GDestroyNotify) spotifygtk_native_track_free);
  g_ptr_array_add (state.play_context, spotifygtk_native_track_copy (&first));
  g_ptr_array_add (state.play_context, spotifygtk_native_track_copy (&second));
  rebuild_order (&state, 1);
  save_spotify_context_for_local (&state);
  smart_queue_save_and_discard (&state);
  g_assert_cmpuint (state.play_context->len, ==, 1);
  g_assert_true (smart_queue_restore (&state));
  g_assert_cmpuint (state.play_context->len, ==, 2);
  g_assert_cmpint (state.context_index, ==, 1);
  state.shuffle = TRUE;
  rebuild_order (&state, 1);
  g_assert_true (resume_spotify_context_after_local (&state));
  g_assert_cmpuint (state.order->len, ==, 2);
  g_assert_cmpuint (g_array_index (state.order, guint, 0), ==, 0);
  g_assert_cmpuint (g_array_index (state.order, guint, 1), ==, 1);
  g_assert_cmpstr (((SpotifyNativeTrack *)state.play_context->pdata[1])->name, ==, "Second");
  g_ptr_array_unref (state.play_context);
  g_array_unref (state.order);
  g_free (state.play_context_uri);
}

static void
test_queue_replacement (void)
{
  g_autoptr(SpotifyGtkNowPlayingPanel) panel = g_object_ref_sink (spotifygtk_now_playing_panel_new ());
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 340, 850);
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (panel));
  spotifygtk_now_playing_panel_show_view (panel, FALSE);
  gtk_window_present (GTK_WINDOW (window));
  SpotifyNativeTrack a = { .name = "First song", .artists = "First artist" };
  SpotifyNativeTrack b = { .name = "Next song" };
  g_autoptr(GPtrArray) queue = g_ptr_array_new ();
  g_ptr_array_add (queue, &a);
  g_ptr_array_add (queue, &b);
  spotifygtk_now_playing_panel_set_native_queue (panel, queue);
  settle ();
  g_assert_nonnull (find_label (GTK_WIDGET (panel), a.name));
  /* The remaining model item keeps its own row when the head is removed. */
  GtkWidget *title = find_label (GTK_WIDGET (panel), b.name);
  g_assert_nonnull (title);
  g_ptr_array_remove_index (queue, 0);
  spotifygtk_now_playing_panel_set_native_queue (panel, queue);
  settle ();
  g_assert_true (title == find_label (GTK_WIDGET (panel), b.name));
  g_assert_null (find_label (GTK_WIDGET (panel), a.artists));
  g_ptr_array_insert (queue, 0, &a);
  spotifygtk_now_playing_panel_set_native_queue (panel, queue);
  settle ();
  g_assert_true (gtk_widget_get_visible (find_label (GTK_WIDGET (panel), a.artists)));
  spotifygtk_now_playing_panel_set_native_queue (panel, NULL);
  g_assert_null (find_label (GTK_WIDGET (panel), b.name));
  g_assert_false (gtk_widget_get_visible (find_label (GTK_WIDGET (panel), "Next Up")));
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_playing_survives_model_replace (void)
{
  g_autoptr(SpotifyGtkTrackList) list = g_object_ref_sink (spotifygtk_track_list_new ());
  SpotifyNativeTrack track = { .uri = "spotify:track:0000000000000000000001", .name = "Fixture" };
  g_autoptr(GPtrArray) tracks = g_ptr_array_new ();
  g_ptr_array_add (tracks, &track);
  spotifygtk_track_list_set_playing_uri (list, track.uri, TRUE);
  for (guint i = 0; i < 3; i++) {
    spotifygtk_track_list_set_native_tracks (list, tracks);
    GtkListView *view = GTK_LIST_VIEW (find_type (GTK_WIDGET (list), GTK_TYPE_LIST_VIEW));
    g_autoptr(SpotifyGtkTrackItem) item = g_list_model_get_item (
      G_LIST_MODEL (gtk_list_view_get_model (view)), 0);
    g_assert_true (spotifygtk_track_item_get_playing (item));
    g_assert_cmpint (spotifygtk_track_item_get_paused (item), ==, i > 0);
    spotifygtk_track_list_set_playing_uri (list, track.uri, FALSE);
  }
}

static void
test_liked_remove_preserves_anchor (void)
{
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1100, 650);
  SpotifyGtkLikedSongsPage *page = spotifygtk_liked_songs_page_new ();
  SpotifyGtkTrackList *list = spotifygtk_liked_songs_page_get_list (page);
  for (guint i = 0; i < 120; i++) {
    g_autofree gchar *uri = g_strdup_printf ("local:track:fixture%03u", i);
    SpotifyNativeTrack track = { .uri = uri, .name = uri, .liked_at = 1000 - i };
    spotifygtk_liked_songs_page_add_track (page, &track);
  }
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkListView *view = GTK_LIST_VIEW (find_type (GTK_WIDGET (list), GTK_TYPE_LIST_VIEW));
  GListModel *model = G_LIST_MODEL (gtk_list_view_get_model (view));
  gtk_list_view_scroll_to (view, 61, GTK_LIST_SCROLL_FOCUS, NULL);
  settle ();
  GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment (spotifygtk_track_list_get_scroller (list));
  gdouble before = gtk_adjustment_get_value (adj);
  g_assert_cmpfloat (before, >, 500);
  g_autoptr(GObject) kept = g_list_model_get_item (model, 62);
  spotifygtk_liked_songs_page_remove_track (page, "local:track:fixture060");
  settle ();
  g_autoptr(GObject) after = g_list_model_get_item (model, 61);
  g_assert_true (kept == after);
  g_assert_cmpfloat (fabs (gtk_adjustment_get_value (adj) - before), <, 100);
  /* The first playable track is index zero even with a page-header sentinel. */
  spotifygtk_liked_songs_page_remove_track (page, "local:track:fixture000");
  g_autoptr(GPtrArray) snapshot = spotifygtk_track_list_snapshot (list);
  g_assert_cmpuint (snapshot->len, ==, 118);
  g_assert_cmpstr (((SpotifyNativeTrack *) snapshot->pdata[0])->uri, ==, "local:track:fixture001");
  /* Completing an unchanged collection date read must not replace the model. */
  g_autoptr(GObject) unchanged = g_list_model_get_item (model, 61);
  g_autoptr(GHashTable) dates = g_hash_table_new (g_str_hash, g_str_equal);
  spotifygtk_liked_songs_page_update_dates (page, dates, TRUE);
  g_autoptr(GObject) same = g_list_model_get_item (model, 61);
  g_assert_true (unchanged == same);
  gtk_window_destroy (GTK_WINDOW (window));
}

static PlaylistPickAdd *
playlist_add_result_fixture (SpotifyGtkNativeWindow *window, GtkPopover *popover,
                              const gchar *uri)
{
  SpotifyNativeTrack track = { .uri = "spotify:track:0000000000000000000002",
                               .name = "New song", .artists = "Fixture",
                               .device_index = 7 };
  PlaylistPick pick = { .window = window, .popover = popover, .track = &track,
                        .account_generation = window->account_generation };
  return playlist_pick_add_new (&pick, uri);
}

static void
test_symbolic_icons (void)
{
  GtkIconTheme *theme = gtk_icon_theme_get_for_display (gdk_display_get_default ());
  g_auto(GStrv) entries = g_resources_enumerate_children (
    "/com/github/spotifygtk/SpotifyNative/icons/scalable/actions",
    G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);
  g_assert_nonnull (entries);
  g_assert_cmpuint (g_strv_length (entries), >=, 72);
  for (guint i = 0; entries[i]; i++) {
    g_assert_true (g_str_has_suffix (entries[i], "-symbolic.svg"));
    g_autofree gchar *name = g_strndup (entries[i], strlen (entries[i]) - 4);
    g_assert_true (gtk_icon_theme_has_icon (theme, name));
    g_autoptr(GtkIconPaintable) paint = gtk_icon_theme_lookup_icon (
      theme, name, NULL, 16, 1, GTK_TEXT_DIR_LTR, GTK_ICON_LOOKUP_FORCE_SYMBOLIC);
    GFile *file = gtk_icon_paintable_get_file (paint);
    g_assert_nonnull (file);
    g_assert_true (g_file_has_uri_scheme (file, "resource"));
  }
  g_assert_true (gtk_icon_theme_has_icon (theme, "spotifygtk-library-symbolic"));
  g_assert_true (gtk_icon_theme_has_icon (theme, "spotifygtk-queue-symbolic"));
}

static void
test_uncertain_append (void)
{
  g_autoptr(GByteArray) list = g_byte_array_new ();
  g_autoptr(GByteArray) items = g_byte_array_new ();
  g_autoptr(GByteArray) item = g_byte_array_new ();
  g_autoptr(GPtrArray) expected = g_ptr_array_new ();
  const gchar *uri = "spotify:track:fixture";
  g_ptr_array_add (expected, (gpointer) uri);
  pb_write_bytes_field (item, 1, (const guint8 *) uri, strlen (uri));
  pb_write_varint_field (items, 1, 550);
  pb_write_message_field (items, 3, item->data, item->len);
  pb_write_varint_field (list, 2, 551);
  pb_write_message_field (list, 5, items->data, items->len);
  g_assert_true (spotifygtk_playlist_append_matches (list->data, list->len, 550, expected));
  g_assert_false (spotifygtk_playlist_append_matches (list->data, list->len, 551, expected));
  g_assert_false (spotifygtk_playlist_append_matches (list->data, list->len - 1, 550, expected));
  expected->pdata[0] = "spotify:track:different";
  g_assert_false (spotifygtk_playlist_append_matches (list->data, list->len, 550, expected));
  g_assert_true (spotifygtk_playlist_write_uncertain (503));
  g_assert_true (spotifygtk_playlist_write_uncertain (408));
  g_assert_false (spotifygtk_playlist_write_uncertain (403));
}

static GtkWidget *
find_mapped_icon_button (GtkWidget *root, const gchar *icon)
{
  if (GTK_IS_BUTTON (root) && gtk_widget_get_mapped (root) &&
      !g_strcmp0 (gtk_button_get_icon_name (GTK_BUTTON (root)), icon))
    return root;
  for (GtkWidget *child = gtk_widget_get_first_child (root); child;
       child = gtk_widget_get_next_sibling (child)) {
    GtkWidget *button = find_mapped_icon_button (child, icon);
    if (button) return button;
  }
  return NULL;
}

static void
assert_cover_heading_spacing (AdwDialog *dialog)
{
  GtkWidget *content = adw_dialog_get_child (dialog);
  graphene_rect_t heading = bounds (find_class (content, "heading-bin"), content);
  graphene_rect_t picker = bounds (find_class (content, "playlist-image-picker"), content);
  float gap = picker.origin.y - heading.origin.y - heading.size.height;
  g_assert_cmpfloat (heading.origin.y, >=, 18);
  g_assert_cmpfloat (heading.origin.y, <=, 24);
  g_assert_cmpfloat (gap, >=, 12);
  g_assert_cmpfloat (gap, <=, 16);
}

static void
select_playlist_option (SpotifyGtkNativeWindow *window, const gchar *choice)
{
  GtkWidget *button = find_mapped_icon_button (GTK_WIDGET (window->context_page), "spotifygtk-more-symbolic");
  g_assert_nonnull (button);
  g_signal_emit_by_name (button, "clicked");
  settle ();
  GtkWidget *popup = find_type (button, GTK_TYPE_POPOVER);
  g_assert_nonnull (popup);
  g_assert_nonnull (button_for (popup, "Rename playlist"));
  g_assert_nonnull (button_for (popup, "Change cover"));
  GtkWidget *remove = button_for (popup, "Delete playlist");
  g_assert_nonnull (remove);
  g_assert_true (gtk_widget_has_css_class (remove, "destructive-hover"));
  g_assert_false (gtk_widget_has_css_class (button_for (popup, "Rename playlist"), "destructive-hover"));
  save_preview (popup, "playlist-options.png");
  if (g_str_equal (choice, "Delete playlist")) {
    gtk_widget_set_state_flags (remove, GTK_STATE_FLAG_PRELIGHT, FALSE);
    settle ();
    GdkRGBA color;
    gtk_widget_get_color (remove, &color);
    g_assert_cmpfloat (color.red, >, color.green);
    save_preview (popup, "playlist-delete-hover.png");
    gtk_widget_unset_state_flags (remove, GTK_STATE_FLAG_PRELIGHT);
  }
  g_signal_emit_by_name (button_for (popup, choice), "clicked");
  settle ();
}

static void
test_flat_transport (void)
{
  GtkWidget *window = gtk_window_new ();
  SpotifyGtkPlaybackBar *bar = spotifygtk_playback_bar_new ();
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (bar));
  gtk_window_set_default_size (GTK_WINDOW (window), 1000, 108);
  gtk_window_present (GTK_WINDOW (window));
  gtk_window_set_focus (GTK_WINDOW (window), NULL);
  spotifygtk_playback_bar_set_skip_sensitive (bar, TRUE, TRUE);
  for (int i = 0; i < 4; i++) {
    apply_theme (i & 2 ? SPOTIFYGTK_THEME_LIGHT : SPOTIFYGTK_THEME_DARK_PLUS);
    spotifygtk_playback_bar_set_playing (bar, i & 1);
    spotifygtk_playback_bar_set_modes (bar, SPOTIFYGTK_SHUFFLE_NORMAL, SPOTIFYGTK_REPEAT_OFF);
    spotifygtk_playback_bar_set_liked (bar, TRUE);
    settle ();
    GdkRGBA fg, active;
    gtk_widget_get_color (window, &fg);
    gtk_widget_get_color (find_class (window, "toggle-active"), &active);
    g_assert_true (gdk_rgba_equal (&fg, &active));
    GtkWidget *heart = find_class (window, "like-active");
    GdkRGBA saved;
    g_assert_true (gdk_rgba_parse (&saved, "#1db954"));
    gtk_widget_get_color (heart, &active);
    g_assert_true (gdk_rgba_equal (&saved, &active));
    GtkWidget *button = find_mapped_icon_button (GTK_WIDGET (bar),
      i & 1 ? "spotifygtk-pause-symbolic" : "spotifygtk-play-symbolic");
    g_assert_nonnull (button);
    g_assert_true (gtk_widget_has_css_class (button, "transport-button"));
    g_assert_true (gtk_widget_has_css_class (button, "flat"));
    graphene_rect_t b = bounds (button, window);
    g_assert_cmpfloat (b.size.width, >=, 34);
    g_assert_cmpfloat (b.size.height, >=, 34);
    gint x = (gint) (b.origin.x + b.size.width / 2);
    gint y = (gint) (b.origin.y + b.size.height / 2);
    g_assert_cmpint (ABS (x - gtk_widget_get_width (window) / 2), <=, 1);
    g_autoptr(GdkTexture) frame = render (window);
    /* Sample inside the old disk but outside the glyph, then in the gap. */
    assert_same_surface (frame, x - 12, y - 2, b.origin.x - 4, y - 2);
    g_autofree gchar *name = g_strdup_printf ("flat-%s-%s.png",
      i & 2 ? "light" : "dark", i & 1 ? "pause" : "play");
    save_preview (window, name);
    spotifygtk_playback_bar_set_liked (bar, FALSE);
    gtk_widget_get_color (heart, &active);
    g_assert_false (gdk_rgba_equal (&saved, &active));
  }
  gtk_window_destroy (GTK_WINDOW (window));
  apply_theme (SPOTIFYGTK_THEME_DARK_PLUS);
}

static void
test_notices (void)
{
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  gboolean compact = spotifygtk_settings_get_compact_mode (settings);
  spotifygtk_settings_set_compact_mode (settings, FALSE);
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  GtkWidget *host = GTK_WIDGET (window);
  gtk_widget_set_visible (window->login_gate, FALSE);
  gtk_window_set_default_size (GTK_WINDOW (window), 1220, 830);
  g_autofree gchar *uri = spotifygtk_device_playlists_create (window->device_playlists, "Dusk Signal");
  SpotifyNativeTrack sample = { .name = "Night Ferry", .artists = "Mira Coast",
                                .uri = "local:track:fixture", .duration_ms = 246000 };
  g_assert_true (spotifygtk_device_playlists_add (window->device_playlists, uri, &sample));
  spotifygtk_context_page_load (window->context_page, uri, "Dusk Signal", "Playlist", NULL, NULL);
  context_refresh_action (window, uri, "Playlist");
  spotifygtk_page_stack_show (window->page_stack, "context");
  spotifygtk_sidebar_select_page (window->sidebar, "library");
  remember_display_track (window, &sample);
  window->current_track_uri = g_strdup (sample.uri);
  window->current_track_duration_ms = sample.duration_ms;
  show_now_playing (window, &sample);
  spotifygtk_native_window_set_progress (window, 88000, sample.duration_ms);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  SpotifyGtkTrackList *list = spotifygtk_context_page_get_list (window->context_page);
  PlaylistMove *op = g_new0 (PlaylistMove, 1);
  g_weak_ref_init (&op->window, window);
  op->uri = g_strdup (uri);
  op->generation = window->account_generation;
  op->rows = spotifygtk_track_list_snapshot_for_track (list, NULL, NULL);
  move_done (FALSE, 409, op);
  g_assert_true (gtk_widget_get_visible (window->order_notice->box));
  g_assert_nonnull (find_label (host, "Refresh playlist"));
  for (gint theme = SPOTIFYGTK_THEME_DARK; theme <= SPOTIFYGTK_THEME_DARK_PLUS; theme++) {
    apply_theme (theme);
    gtk_window_set_default_size (GTK_WINDOW (window), theme == SPOTIFYGTK_THEME_LIGHT ? 800 : 1220, 830);
    settle ();
    g_autofree gchar *name = g_strdup_printf ("notice-theme-%d.png", theme);
    save_preview (host, name);
  }
  g_signal_emit_by_name (window->order_notice->action, "clicked");
  g_assert_false (gtk_widget_get_visible (window->order_notice->box));
  select_playlist_option (window, "Delete playlist");
  AdwAlertDialog *alert = ADW_ALERT_DIALOG (adw_application_window_get_visible_dialog (
    ADW_APPLICATION_WINDOW (window)));
  g_assert_nonnull (alert);
  g_assert_nonnull (strstr (adw_alert_dialog_get_heading (alert), "Dusk Signal"));
  g_assert_cmpstr (adw_alert_dialog_get_default_response (alert), ==, "cancel");
  g_assert_null (adw_alert_dialog_get_extra_child (alert));
  GtkWidget *content = adw_dialog_get_child (ADW_DIALOG (alert));
  graphene_rect_t heading = bounds (find_class (content, "heading-bin"), content);
  graphene_rect_t body = bounds (find_class (content, "body"), content);
  graphene_rect_t action = bounds (button_for (content, "Cancel"), content);
  float text_gap = body.origin.y - heading.origin.y - heading.size.height;
  float action_gap = action.origin.y - body.origin.y - body.size.height;
  float bottom = gtk_widget_get_height (content) - action.origin.y - action.size.height;
  g_assert_cmpfloat (heading.origin.y, >=, 18);
  g_assert_cmpfloat (heading.origin.y, <=, 24);
  g_assert_cmpfloat (text_gap, >=, 4);
  g_assert_cmpfloat (text_gap, <=, 8);
  g_assert_cmpfloat (action_gap, >=, 12);
  g_assert_cmpfloat (action_gap, <=, 16);
  g_assert_cmpfloat_with_epsilon (bottom, action.origin.x, 1);
  save_preview (host, "notice-delete.png");
  adw_dialog_close (ADW_DIALOG (alert));
  settle ();
  g_autoptr(GPtrArray) kept = spotifygtk_device_playlists_tracks (window->device_playlists, uri, NULL);
  g_assert_cmpuint (kept->len, ==, 1);
  spotifygtk_native_window_log_out (window);
  settle ();
  alert = ADW_ALERT_DIALOG (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
  g_assert_cmpstr (adw_alert_dialog_get_default_response (alert), ==, "cancel");
  g_assert_false (gtk_check_button_get_active (GTK_CHECK_BUTTON (adw_alert_dialog_get_extra_child (alert))));
  save_preview (host, "notice-sign-out.png");
  adw_dialog_close (ADW_DIALOG (alert));
  settle ();
  g_test_expect_message (NULL, G_LOG_LEVEL_WARNING, "*Player error*");
  on_player_state_changed (window->player, SPOTIFYGTK_PLAYER_ERROR, "fixture", window);
  g_test_assert_expected_messages ();
  g_assert_true (gtk_widget_get_visible (window->playback_notice->box));
  g_assert_false (gtk_widget_get_visible (window->connection_notice->box));
  settle ();
  save_preview (host, "notice-playback.png");
  on_player_state_changed (window->player, SPOTIFYGTK_PLAYER_PLAYING, "", window);
  g_assert_false (gtk_widget_get_visible (window->playback_notice->box));
  spotifygtk_settings_set_compact_mode (settings, TRUE);
  settle ();
  select_playlist_option (window, "Rename playlist");
  alert = ADW_ALERT_DIALOG (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
  GtkWidget *name = adw_alert_dialog_get_extra_child (alert);
  g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (name)), ==, "Dusk Signal");
  gtk_editable_set_text (GTK_EDITABLE (name), "Updated title");
  g_signal_emit_by_name (button_for (GTK_WIDGET (alert), "Rename"), "clicked");
  settle ();
  g_assert_cmpstr (spotifygtk_context_page_title (window->context_page), ==, "Updated title");
  select_playlist_option (window, "Change cover");
  AdwDialog *editor = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window));
  g_assert_true (SPOTIFYGTK_IS_PLAYLIST_CREATE_DIALOG (editor));
  GtkWidget *tile = find_class (GTK_WIDGET (editor), "playlist-image-picker");
  g_assert_true (GTK_IS_BUTTON (tile));
  g_assert_cmpint (gtk_widget_get_width (tile), ==, gtk_widget_get_height (tile));
  g_assert_null (find_label (GTK_WIDGET (editor), "Skip image"));
  GtkWidget *cancel = button_for (GTK_WIDGET (editor), "Cancel");
  GtkWidget *next = button_for (GTK_WIDGET (editor), "Next");
  g_assert_true (gtk_widget_get_mapped (next));
  g_assert_false (gtk_widget_get_sensitive (next));
  graphene_rect_t square = bounds (tile, host);
  graphene_rect_t left = bounds (cancel, host), right = bounds (next, host);
  g_assert_cmpfloat_with_epsilon (left.origin.x, square.origin.x, 1);
  g_assert_cmpfloat_with_epsilon (right.origin.x + right.size.width,
                                 square.origin.x + square.size.width, 1);
  g_assert_cmpfloat_with_epsilon (left.size.width, right.size.width, 1);
  g_assert_cmpfloat_with_epsilon (left.origin.y, right.origin.y, 1);
  g_assert_cmpfloat (left.origin.y, >, square.origin.y + square.size.height);
  assert_cover_heading_spacing (editor);
  save_preview (host, "playlist-edit-cover.png");
  adw_dialog_close (editor);
  settle ();
  spotifygtk_settings_set_compact_mode (settings, FALSE);
  settle ();
  /* A loaded cover must not add a preview to the confirmation either. */
  g_autoptr(GBytes) pixel = g_bytes_new_static ("abcd", 4);
  g_autoptr(GdkTexture) cover = gdk_memory_texture_new (1, 1, GDK_MEMORY_R8G8B8A8, pixel, 4);
  spotifygtk_context_page_load (window->context_page, uri, "Updated title", "Playlist", NULL, cover);
  settle ();
  select_playlist_option (window, "Delete playlist");
  alert = ADW_ALERT_DIALOG (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
  g_assert_nonnull (strstr (adw_alert_dialog_get_heading (alert), "Updated title"));
  g_assert_null (adw_alert_dialog_get_extra_child (alert));
  apply_theme (SPOTIFYGTK_THEME_LIGHT);
  settle ();
  save_preview (host, "notice-delete-light.png");
  apply_theme (SPOTIFYGTK_THEME_DARK_PLUS);
  GtkWidget *confirm = button_for (GTK_WIDGET (alert), "Delete playlist");
  g_assert_nonnull (confirm);
  g_signal_emit_by_name (confirm, "clicked");
  settle ();
  g_autoptr(GPtrArray) removed = spotifygtk_device_playlists_tracks (window->device_playlists, uri, NULL);
  g_assert_cmpuint (removed->len, ==, 0);
  g_assert_true (gtk_widget_get_visible (window->feedback->box));
  g_assert_cmpstr (gtk_label_get_text (window->feedback->heading), ==, "Device playlist deleted");
  notice_hide (window->feedback);

  navigate_to_page (window, "search");
  GtkWidget *entry = find_type (GTK_WIDGET (window->search_page), GTK_TYPE_SEARCH_ENTRY);
  gtk_editable_set_text (GTK_EDITABLE (entry), "Night Ferry");
  g_signal_emit_by_name (entry, "activate");
  settle ();
  GtkWidget *retry = button_for (GTK_WIDGET (window->search_page), "Try again");
  g_assert_nonnull (retry);
  g_assert_nonnull (gtk_widget_get_ancestor (retry, GTK_TYPE_LIST_VIEW));
  g_signal_emit_by_name (retry, "clicked");
  g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (entry)), ==, "Night Ferry");
  g_assert_nonnull (find_label (GTK_WIDGET (window->search_page), "Search is offline"));
  settle ();
  save_preview (host, "notice-search.png");
  gtk_window_destroy (GTK_WINDOW (window));
  spotifygtk_settings_set_compact_mode (settings, compact);
}

static void
test_playlist_add_refreshes_cached_contents (void)
{
  const gchar *uri = "spotify:playlist:0000000000000000000001";
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  SpotifyNativeTrack first = { .uri = "spotify:track:0000000000000000000001",
                              .name = "Original song", .artists = "Fixture" };
  SpotifyNativeTrack added = { .uri = "spotify:track:0000000000000000000002",
                              .name = "New song", .artists = "Fixture" };
  g_autoptr(GPtrArray) tracks = g_ptr_array_new ();
  g_ptr_array_add (tracks, &first);
  g_autofree gchar *old_key = spotifygtk_catalog_context_key (uri, 200);
  g_autoptr(GBytes) bytes = spotifygtk_catalog_tracks_pack (tracks);
  spotifygtk_catalog_cache_put (old_key, bytes, spotifygtk_catalog_cache_epoch ());
  spotifygtk_context_page_load (window->context_page, uri, "Playlist fixture",
                                "Playlist", NULL, NULL);
  SpotifyGtkTrackList *list = spotifygtk_context_page_get_list (window->context_page);
  g_autoptr(GPtrArray) original = spotifygtk_track_list_snapshot (list);
  g_assert_cmpuint (original->len, ==, 1);
  GtkListView *view = GTK_LIST_VIEW (find_type (GTK_WIDGET (list), GTK_TYPE_LIST_VIEW));
  GListModel *model = G_LIST_MODEL (gtk_list_view_get_model (view));
  guint first_position = g_list_model_get_n_items (model) - 1;
  g_autoptr(GObject) first_item = g_list_model_get_item (model, first_position);
  const gchar *other_uri = "spotify:playlist:0000000000000000000009";
  g_autofree gchar *other_key = spotifygtk_catalog_context_key (other_uri, 200);

  g_autoptr(GtkPopover) popover = GTK_POPOVER (g_object_ref_sink (gtk_popover_new ()));
  on_list_add_to_playlist (NULL, &added, popover, window);
  PlaylistPick *pick = g_object_get_data (G_OBJECT (popover), "pick");
  pick->adding = TRUE;
  on_playlist_pick_add_done (FALSE, 503,
      playlist_add_result_fixture (window, popover, uri));
  g_assert_false (pick->adding);
  g_assert_true (gtk_widget_get_visible (window->feedback->box));
  g_assert_cmpstr (gtk_button_get_label (GTK_BUTTON (window->feedback->action)), ==, "Check playlist");
  g_assert_cmpstr (g_object_get_data (G_OBJECT (window->feedback->action), "check-playlist"), ==, uri);
  g_autofree gchar *failed_key = spotifygtk_catalog_context_key (uri, 200);
  g_assert_cmpstr (old_key, ==, failed_key);
  on_playlist_pick_add_done (TRUE, 200,
      playlist_add_result_fixture (window, popover, uri));
  g_autofree gchar *fresh_key = spotifygtk_catalog_context_key (uri, 200);
  g_assert_cmpstr (old_key, !=, fresh_key);
  g_autoptr(GPtrArray) immediately = spotifygtk_track_list_snapshot (list);
  g_assert_cmpuint (immediately->len, ==, 2);
  g_autoptr(GObject) same_item = g_list_model_get_item (model, first_position);
  g_assert_true (same_item == first_item);
  g_autofree gchar *other_after = spotifygtk_catalog_context_key (other_uri, 200);
  g_assert_cmpstr (other_key, ==, other_after);
  g_assert_cmpstr (((SpotifyNativeTrack *)immediately->pdata[1])->name, ==, "New song");
  g_assert_cmpuint (((SpotifyNativeTrack *)immediately->pdata[1])->device_index, ==, 0);
  /* Supply the post-write server snapshot, then reopen the same URI. The
   * page's repeated-navigation shortcut must not keep the old displayed row. */
  g_ptr_array_add (tracks, &added);
  g_clear_pointer (&bytes, g_bytes_unref);
  bytes = spotifygtk_catalog_tracks_pack (tracks);
  spotifygtk_catalog_cache_put (fresh_key, bytes, spotifygtk_catalog_cache_epoch ());
  spotifygtk_context_page_load (window->context_page, uri, "Playlist fixture",
                                "Playlist", NULL, NULL);
  g_autoptr(GPtrArray) refreshed = spotifygtk_track_list_snapshot (list);
  g_assert_cmpuint (refreshed->len, ==, 2);
  g_assert_cmpstr (((SpotifyNativeTrack *)refreshed->pdata[1])->name, ==, "New song");

  PlaylistPickAdd *dismissed = playlist_add_result_fixture (window, popover, uri);
  g_clear_object (&popover);
  on_playlist_pick_add_done (TRUE, 200, dismissed);
  g_autofree gchar *dismissed_key = spotifygtk_catalog_context_key (uri, 200);
  g_assert_cmpstr (fresh_key, !=, dismissed_key);
  gtk_window_destroy (GTK_WINDOW (window));
}

static guint
check_card_playback (GtkWidget *widget, GHashTable *contexts, gboolean playing)
{
  guint count = 0;
  GtkWidget *indicator
      = g_object_get_data (G_OBJECT (widget), "playback-indicator");
  const gchar *uri = g_object_get_data (G_OBJECT (widget), "album-uri");
  if (uri && indicator)
    {
      gboolean expected = g_hash_table_contains (contexts, uri);
      g_assert_cmpint (gtk_widget_get_visible (indicator), ==, expected);
      SpotifyGtkPlaybackIndicator *state
          = g_object_get_data (G_OBJECT (indicator), "playback-indicator");
      g_assert_cmpint (state->current, ==, expected);
      if (expected && gtk_widget_get_mapped (indicator)) {
        GtkWidget *root = GTK_WIDGET (gtk_widget_get_root (widget));
        graphene_rect_t art = bounds (g_object_get_data (G_OBJECT (widget), "art"), root);
        graphene_rect_t sub = bounds (g_object_get_data (G_OBJECT (widget), "sub"), root);
        graphene_rect_t marker = bounds (indicator, root);
        g_assert_cmpfloat_with_epsilon (marker.origin.x + marker.size.width,
                                       art.origin.x + art.size.width, 0.5);
        g_assert_cmpfloat_with_epsilon (marker.origin.y + marker.size.height / 2,
                                       sub.origin.y + sub.size.height / 2, 1);
      }
      if (!expected || !playing || !gtk_widget_get_mapped (indicator))
        g_assert_cmpuint (state->tick, ==, 0);
      else
        g_assert_cmpuint (state->tick, !=, 0);
      count++;
    }
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child;
       child = gtk_widget_get_next_sibling (child))
    count += check_card_playback (child, contexts, playing);
  return count;
}

static void
test_card_playback_sync (void)
{
  SpotifyGtkNativeWindow *control = spotifygtk_native_window_new (NULL);
  GtkWidget *host = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (host), 1000, 700);
  SpotifyGtkAlbumGrid *grid = spotifygtk_album_grid_new_grid ();
  wire_album_grid_common (control, grid);
  gtk_widget_set_size_request (GTK_WIDGET (grid), 900, 600);
  gtk_window_set_child (GTK_WINDOW (host), GTK_WIDGET (grid));
  SpotifyGtkCardSpec cards[] = {
    { "spotify:album:0000000000000000000001", "Album A", "Album" },
    { "spotify:playlist:0000000000000000000001", "Playlist", "Playlist" },
    { "spotify:artist:0000000000000000000001", "Artist A", "Artist" },
    { "spotify:artist:0000000000000000000002", "Credited artist", "Artist" },
    { "spotify:album:0000000000000000000002", "Album B", "Album" },
    { "spotify:artist:0000000000000000000003", "Artist B", "Artist" }
  };
  spotifygtk_album_grid_set_cards (grid, cards, G_N_ELEMENTS (cards));
  gtk_window_present (GTK_WINDOW (host));
  settle ();
  g_autoptr (GVariant) credits = g_variant_ref_sink (g_variant_new_parsed (
      "[('Artist A', 'spotify:artist:0000000000000000000001'), ('Guest', "
      "'spotify:artist:0000000000000000000002')]"));
  SpotifyNativeTrack track = { .uri = "spotify:track:0000000000000000000001",
                               .name = "Song A",
                               .album_uri = (gchar *)cards[0].uri,
                               .artist_uri = (gchar *)cards[2].uri,
                               .artist_credits = credits };
  remember_display_track (control, &track);
  control->current_track_uri = g_strdup (track.uri);
  control->play_context_uri = g_strdup (cards[1].uri);
  on_player_state_changed (control->player, SPOTIFYGTK_PLAYER_PLAYING, "",
                           control);
  settle ();
  g_assert_cmpuint (g_hash_table_size (control->card_playback_contexts), ==,
                    1);
  g_assert_cmpuint (check_card_playback (GTK_WIDGET (grid),
                                         control->card_playback_contexts,
                                         TRUE),
                    ==, 6);
  g_assert_true (
      g_hash_table_contains (control->card_playback_contexts, cards[1].uri));
  g_assert_false (
      g_hash_table_contains (control->card_playback_contexts, cards[0].uri));
  g_assert_false (
      g_hash_table_contains (control->card_playback_contexts, cards[2].uri));
  g_assert_false (
      g_hash_table_contains (control->card_playback_contexts, cards[3].uri));
  save_preview (host, "card-playback-playing.png");
  /* A wide cell must not move the marker beyond the actual cover column. */
  GtkWidget *wide_card = gtk_widget_get_ancestor (
      find_label (GTK_WIDGET (grid), "Playlist"), GTK_TYPE_BUTTON);
  gtk_widget_set_halign (gtk_button_get_child (GTK_BUTTON (wide_card)),
                         GTK_ALIGN_FILL);
  settle ();
  check_card_playback (GTK_WIDGET (grid), control->card_playback_contexts,
                       TRUE);
  on_player_state_changed (control->player, SPOTIFYGTK_PLAYER_PAUSED, "",
                           control);
  settle ();
  check_card_playback (GTK_WIDGET (grid), control->card_playback_contexts,
                       FALSE);
  /* A newly built Home shelf inherits the current paused state before bind. */
  GtkWidget *second = gtk_window_new ();
  SpotifyGtkAlbumGrid *shelf = spotifygtk_album_grid_new_shelf ();
  on_home_grid_added (control->home_page, shelf, control);
  spotifygtk_album_grid_set_cards (shelf, cards, 2);
  gtk_window_set_child (GTK_WINDOW (second), GTK_WIDGET (shelf));
  gtk_window_present (GTK_WINDOW (second));
  settle ();
  g_assert_cmpuint (check_card_playback (GTK_WIDGET (shelf),
                                         control->card_playback_contexts,
                                         FALSE),
                    ==, 2);
  on_player_state_changed (control->player, SPOTIFYGTK_PLAYER_PLAYING, "",
                           control);
  settle ();
  check_card_playback (GTK_WIDGET (shelf), control->card_playback_contexts,
                       TRUE);
  /* Reusing card widgets for a different model must remove old markers. */
  SpotifyGtkCardSpec reordered[]
      = { cards[5], cards[4], cards[3], cards[2], cards[1], cards[0] };
  spotifygtk_album_grid_set_cards (grid, reordered, G_N_ELEMENTS (reordered));
  settle ();
  check_card_playback (GTK_WIDGET (grid), control->card_playback_contexts,
                       TRUE);
  SpotifyNativeTrack next = { .uri = "spotify:track:0000000000000000000002",
                              .name = "Song B",
                              .album_uri = (gchar *)cards[4].uri,
                              .artist_uri = (gchar *)cards[5].uri };
  remember_display_track (control, &next);
  g_free (control->current_track_uri);
  control->current_track_uri = g_strdup (next.uri);
  g_free (control->play_context_uri);
  control->play_context_uri = g_strdup (cards[1].uri);
  on_player_state_changed (control->player, SPOTIFYGTK_PLAYER_PLAYING, "",
                           control);
  settle ();
  g_assert_cmpuint (g_hash_table_size (control->card_playback_contexts), ==,
                    1);
  g_assert_true (
      g_hash_table_contains (control->card_playback_contexts, cards[1].uri));
  check_card_playback (GTK_WIDGET (grid), control->card_playback_contexts,
                       TRUE);
  /* Explicitly changing the source transfers the marker to that card alone. */
  g_free (control->play_context_uri);
  control->play_context_uri = g_strdup (cards[4].uri);
  on_player_state_changed (control->player, SPOTIFYGTK_PLAYER_PLAYING, "",
                           control);
  settle ();
  g_assert_cmpuint (g_hash_table_size (control->card_playback_contexts), ==,
                    1);
  g_assert_true (
      g_hash_table_contains (control->card_playback_contexts, cards[4].uri));
  check_card_playback (GTK_WIDGET (grid), control->card_playback_contexts,
                       TRUE);
  g_free (control->play_context_uri);
  control->play_context_uri = g_strdup (cards[5].uri);
  on_player_state_changed (control->player, SPOTIFYGTK_PLAYER_PLAYING, "",
                           control);
  settle ();
  g_assert_cmpuint (g_hash_table_size (control->card_playback_contexts), ==,
                    1);
  check_card_playback (GTK_WIDGET (grid), control->card_playback_contexts,
                       TRUE);
  check_card_playback (GTK_WIDGET (shelf), control->card_playback_contexts,
                       TRUE);
  gtk_widget_set_visible (GTK_WIDGET (grid), FALSE);
  settle ();
  check_card_playback (GTK_WIDGET (grid), control->card_playback_contexts,
                       TRUE);
  gtk_widget_set_visible (GTK_WIDGET (grid), TRUE);
  settle ();
  check_card_playback (GTK_WIDGET (grid), control->card_playback_contexts,
                       TRUE);
  g_clear_pointer (&control->play_context_uri, g_free);
  on_player_state_changed (control->player, SPOTIFYGTK_PLAYER_PLAYING, "",
                           control);
  g_assert_cmpuint (g_hash_table_size (control->card_playback_contexts), ==,
                    0);
  check_card_playback (GTK_WIDGET (grid), control->card_playback_contexts,
                       TRUE);
  on_player_state_changed (control->player, SPOTIFYGTK_PLAYER_IDLE, "",
                           control);
  check_card_playback (GTK_WIDGET (grid), control->card_playback_contexts,
                       FALSE);
  gtk_window_destroy (GTK_WINDOW (second));
  gtk_window_destroy (GTK_WINDOW (host));
  gtk_window_destroy (GTK_WINDOW (control));
}

static PlaylistPickRead *
picker_read_fixture (SpotifyGtkNativeWindow *window, const gchar *uri)
{
  PlaylistPickRead *read = g_new0 (PlaylistPickRead, 1);
  g_weak_ref_init (&read->window, window);
  read->account_generation = window->account_generation;
  read->root_revision = window->playlist_picker->root_revision;
  read->uri = g_strdup (uri);
  return read;
}

static void
picker_head_fixture (SpotifyGtkNativeWindow *window, const gchar *uri,
                     const gchar *name, gboolean writable,
                     PlaylistPickRead *read)
{
  g_autoptr (GByteArray) attrs = g_byte_array_new ();
  pb_write_bytes_field (attrs, 1, (const guint8 *)name, strlen (name));
  g_autoptr (GByteArray) caps = g_byte_array_new ();
  pb_write_varint_field (caps, 5, writable);
  g_autoptr (GByteArray) head = g_byte_array_new ();
  pb_write_message_field (head, 3, attrs->data, attrs->len);
  pb_write_message_field (head, 18, caps->data, caps->len);
  g_autoptr (GPtrArray) parts
      = g_ptr_array_new_with_free_func ((GDestroyNotify)g_bytes_unref);
  g_ptr_array_add (parts, g_bytes_new (head->data, head->len));
  MercuryResponse response = { .status_code = 200, .parts = parts };
  pick_head_loaded (&response, read ?: picker_read_fixture (window, uri));
}

static void
test_playlist_picker_cache (void)
{
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  g_autofree gchar *local = spotifygtk_device_playlists_create (
      window->device_playlists, "Cached local");
  g_autoptr (GPtrArray) local_list
      = spotifygtk_device_playlists_list (window->device_playlists);
  guint local_count = 0;
  for (guint i = 0; i < local_list->len; i++)
    local_count
        += !((SpotifyGtkDevicePlaylistInfo *)local_list->pdata[i])->overlay;
  SpotifyNativeTrack song = { .uri = "spotify:track:0000000000000000000001",
                              .name = "Song",
                              .artists = "Fixture" };
  g_autoptr (GtkPopover) first
      = GTK_POPOVER (g_object_ref_sink (gtk_popover_new ()));
  on_list_add_to_playlist (NULL, &song, first, window);
  PlaylistPick *cache = window->playlist_picker;
  SpotifyPlaylistEntry entries[] = {
    { .uri = "spotify:playlist:0000000000000000000001", .name = "Editable" },
    { .uri = "spotify:playlist:0000000000000000000002", .name = "Read only" },
    { .uri = "spotify:playlist:0000000000000000000003", .name = "Pending" }
  };
  cache->loading = TRUE;
  on_playlists_listed (TRUE, 200, entries, G_N_ELEMENTS (entries),
                       picker_read_fixture (window, NULL));
  picker_head_fixture (window, entries[0].uri, "Cached editable", TRUE, NULL);
  picker_head_fixture (window, entries[1].uri, "Cached read only", FALSE,
                       NULL);
  g_autoptr (GHashTable) old = pick_existing_items (cache);
  SpotifyGtkTrackItem *editable = g_hash_table_lookup (old, entries[0].uri);
  g_assert_true (g_object_get_data (G_OBJECT (editable), "picker-resolved")
                 != NULL);
  g_assert_cmpuint (g_list_model_get_n_items (
                        G_LIST_MODEL (gtk_list_view_get_model (cache->view))),
                    ==, local_count + 2);
  /* Completing a head with the same values updates freshness without
   * rebinding. */
  picker_head_fixture (window, entries[0].uri, "Cached editable", TRUE, NULL);
  g_autoptr (GHashTable) unchanged = pick_existing_items (cache);
  g_assert_true (g_hash_table_lookup (unchanged, entries[0].uri) == editable);
  g_clear_object (&first);
  SpotifyGtkTrackItem *pending = g_hash_table_lookup (old, entries[2].uri);
  pick_queue_details (cache, editable);
  g_assert_cmpuint (g_queue_get_length (&cache->pending), ==, 0);
  pick_queue_details (cache, pending);
  pick_queue_details (cache, pending);
  g_assert_cmpuint (g_queue_get_length (&cache->pending), ==, 1);
  pick_clear_queued (cache);
  g_assert_cmpuint (g_queue_get_length (&cache->pending), ==, 0);
  pick_queue_details (cache, pending);
  g_assert_cmpuint (g_queue_get_length (&cache->pending), ==, 1);
  g_free (g_queue_pop_head (&cache->pending));
  cache->active++;
  PlaylistPickRead *late = picker_read_fixture (window, entries[2].uri);
  g_autoptr (GtkPopover) second
      = GTK_POPOVER (g_object_ref_sink (gtk_popover_new ()));
  on_list_add_to_playlist (NULL, &song, second, window);
  g_assert_true (window->playlist_picker == cache);
  /* A warm open needs no transport, including while temporarily offline. */
  SpotifyNativeSession *session = g_steal_pointer (&window->session);
  on_playlist_pick_map (GTK_WIDGET (second), cache);
  window->session = session;
  g_assert_true (cache->loaded);
  g_autoptr (GHashTable) reused = pick_existing_items (cache);
  g_assert_true (g_hash_table_lookup (reused, entries[0].uri) == editable);
  g_assert_cmpuint (g_queue_get_length (&cache->pending), ==, 0);
  /* An in-flight root read is also shared with the newly opened popup. */
  cache->loaded = FALSE;
  cache->loading = TRUE;
  session = g_steal_pointer (&window->session);
  on_playlist_pick_map (GTK_WIDGET (second), cache);
  window->session = session;
  cache->loaded = TRUE;
  cache->loading = FALSE;
  /* A request started by the dismissed menu still warms the shared model. */
  g_clear_object (&second);
  picker_head_fixture (window, entries[2].uri, "Late cached playlist", TRUE,
                       late);
  g_assert_cmpuint (cache->active, ==, 0);
  g_autoptr (GtkPopover) third
      = GTK_POPOVER (g_object_ref_sink (gtk_popover_new ()));
  on_list_add_to_playlist (NULL, &song, third, window);
  g_assert_true (window->playlist_picker == cache);
  g_assert_cmpuint (g_list_model_get_n_items (
                        G_LIST_MODEL (gtk_list_view_get_model (cache->view))),
                    ==, local_count + 2);
  SpotifyNativeTrack local_song
      = { .uri = "local:track:cache-fixture", .name = "Device song" };
  g_autoptr (GtkPopover) device
      = GTK_POPOVER (g_object_ref_sink (gtk_popover_new ()));
  on_list_add_to_playlist (NULL, &local_song, device, window);
  g_assert_cmpuint (g_list_model_get_n_items (
                        G_LIST_MODEL (gtk_list_view_get_model (cache->view))),
                    ==, local_count + 3);
  g_autoptr (GHashTable) all = pick_existing_items (cache);
  SpotifyGtkTrackItem *readonly = g_hash_table_lookup (all, entries[1].uri);
  g_assert_true (pick_item_writable (cache, readonly));
  g_assert_null (g_object_get_data (G_OBJECT (readonly), "picker-writable"));
  g_autoptr (GtkPopover) remote
      = GTK_POPOVER (g_object_ref_sink (gtk_popover_new ()));
  on_list_add_to_playlist (NULL, &song, remote, window);
  g_assert_false (pick_item_writable (cache, readonly));
  g_assert_cmpuint (g_list_model_get_n_items (
                        G_LIST_MODEL (gtk_list_view_get_model (cache->view))),
                    ==, local_count + 2);
  playlist_picker_identity (window, entries[0].uri, "Renamed playlist", NULL,
                            -1);
  g_autoptr (GHashTable) renamed = pick_existing_items (cache);
  g_assert_cmpstr (spotifygtk_track_item_get_track (
                       g_hash_table_lookup (renamed, entries[0].uri))
                       ->name,
                   ==, "Renamed playlist");
  g_autofree gchar *new_local = spotifygtk_device_playlists_create (
      window->device_playlists, "Added after warmup");
  playlist_picker_invalidate (window);
  cache->loaded = TRUE;
  cache->loaded_at = g_get_monotonic_time ();
  session = g_steal_pointer (&window->session);
  on_playlist_pick_map (GTK_WIDGET (remote), cache);
  window->session = session;
  g_assert_cmpuint (g_list_model_get_n_items (
                        G_LIST_MODEL (gtk_list_view_get_model (cache->view))),
                    ==, local_count + 3);
  PlaylistPickRead *old_root = picker_read_fixture (window, NULL);
  playlist_picker_invalidate (window);
  playlist_picker_seed (window, entries, G_N_ELEMENTS (entries));
  guint members = g_list_model_get_n_items (G_LIST_MODEL (cache->store));
  on_playlists_listed (TRUE, 200, NULL, 0, old_root);
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (cache->store)), ==, members);
  gint64 *denied_at = g_object_get_data (G_OBJECT (readonly), "picker-updated");
  *denied_at = g_get_monotonic_time () - 6 * G_TIME_SPAN_MINUTE;
  session = g_steal_pointer (&window->session);
  on_playlist_pick_map (GTK_WIDGET (remote), cache);
  window->session = session;
  g_assert_cmpuint (g_queue_get_length (&cache->pending), ==, 1);
  g_free (g_queue_pop_head (&cache->pending));
  cache->active++;
  picker_head_fixture (window, entries[1].uri, "Now editable", TRUE, NULL);
  g_autoptr(GHashTable) granted = pick_existing_items (cache);
  g_assert_nonnull (g_object_get_data (G_OBJECT (g_hash_table_lookup (granted, entries[1].uri)), "picker-writable"));
  playlist_picker_identity (window, entries[0].uri, NULL, NULL, 0);
  g_autoptr(GHashTable) invalidated = pick_existing_items (cache);
  g_assert_false (pick_item_writable (cache, g_hash_table_lookup (invalidated, entries[0].uri)));
  g_assert_cmpuint (g_queue_get_length (&cache->pending), ==, 1);
  g_free (g_queue_pop_head (&cache->pending));
  cache->active++;
  picker_head_fixture (window, entries[0].uri, "Renamed playlist", FALSE, NULL);
  g_autoptr(GHashTable) denied = pick_existing_items (cache);
  g_assert_null (g_object_get_data (G_OBJECT (g_hash_table_lookup (denied, entries[0].uri)), "picker-writable"));
  /* Generation guards reject completion from the previous signed-in account.
   */
  PlaylistPickRead *stale = picker_read_fixture (window, NULL);
  g_clear_pointer (&window->playlist_picker, playlist_pick_free);
  window->account_generation++;
  g_autoptr (GtkPopover) other
      = GTK_POPOVER (g_object_ref_sink (gtk_popover_new ()));
  on_list_add_to_playlist (NULL, &song, other, window);
  on_playlists_listed (TRUE, 200, entries, G_N_ELEMENTS (entries), stale);
  g_assert_cmpuint (
      g_list_model_get_n_items (G_LIST_MODEL (window->playlist_picker->store)),
      ==, 0);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_playlist_owner_guard (void)
{
  g_autoptr(GByteArray) bytes = g_byte_array_new ();
  const gchar *owner = "fixture-owner";
  pb_write_bytes_field (bytes, 16, (const guint8 *) owner, strlen (owner));
  g_assert_true (playlist_owner_matches (bytes->data, bytes->len, owner));
  g_assert_false (playlist_owner_matches (bytes->data, bytes->len, "another-owner"));
  g_assert_false (playlist_owner_matches (bytes->data, bytes->len, "fixture"));
  g_assert_false (playlist_owner_matches (bytes->data, bytes->len, NULL));
  g_assert_false (playlist_owner_matches (bytes->data, 0, owner));
  g_assert_true (spotifygtk_playlist_can_edit_items (bytes->data, bytes->len, owner));
  g_autoptr(GByteArray) caps = g_byte_array_new ();
  pb_write_varint_field (caps, 5, 0);
  pb_write_message_field (bytes, 18, caps->data, caps->len);
  g_assert_false (spotifygtk_playlist_can_edit_items (bytes->data, bytes->len, owner));
  g_byte_array_set_size (bytes, 0); g_byte_array_set_size (caps, 0);
  pb_write_varint_field (caps, 5, 1);
  pb_write_message_field (bytes, 18, caps->data, caps->len);
  g_assert_true (spotifygtk_playlist_can_edit_items (bytes->data, bytes->len, "collaborator"));
}

static void
move_to_widget (GtkWidget *widget, const gchar *action, const gchar *button)
{
  GtkNative *native = gtk_widget_get_native (widget);
  graphene_rect_t rect = bounds (widget, GTK_WIDGET (native));
  double x, y;
  gtk_native_get_surface_transform (native, &x, &y);
  GdkSurface *surface = gtk_native_get_surface (native);
  while (GDK_IS_POPUP (surface)) {
    x += gdk_popup_get_position_x (GDK_POPUP (surface));
    y += gdk_popup_get_position_y (GDK_POPUP (surface));
    surface = gdk_popup_get_parent (GDK_POPUP (surface));
  }
  g_autofree gchar *command = g_strdup_printf (
    "xdotool search --name '^SpotifyGTK playlist submenu fixture$' mousemove --window %%1 %d %d sleep 0.1 %s %s",
    (int) (x + rect.origin.x + rect.size.width / 2),
    (int) (y + rect.origin.y + rect.size.height / 2),
    action, button);
  g_test_message ("Pointer target %s at %d,%d", G_OBJECT_TYPE_NAME (widget),
                  (int) (x + rect.origin.x + rect.size.width / 2),
                  (int) (y + rect.origin.y + rect.size.height / 2));
  gint status;
  g_assert_true (g_spawn_command_line_sync (command, NULL, NULL, &status, NULL));
  g_assert_cmpint (status, ==, 0);
}

static void
test_queue_move (void)
{
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  gtk_widget_set_visible (window->login_gate, FALSE);
  gtk_window_set_default_size (GTK_WINDOW (window), 1280, 900);
  gtk_window_set_title (GTK_WINDOW (window), "SpotifyGTK playlist submenu fixture");
  spotifygtk_now_playing_panel_show_view (window->now_playing_panel, FALSE);
  GtkWidget *panel = GTK_WIDGET (window->now_playing_panel);
  g_autofree gchar *uri = spotifygtk_device_playlists_create (window->device_playlists, "Queue test");
  SpotifyNativeTrack a = { .uri = "local:track:repeat", .name = "First copy", .artists = "Artist A" };
  SpotifyNativeTrack b = { .uri = "spotify:track:middle", .name = "Middle song", .artists = "Artist B" };
  SpotifyNativeTrack c = { .uri = "local:track:repeat", .name = "Second copy", .artists = "Artist C" };
  g_assert_true (spotifygtk_device_playlists_add (window->device_playlists, uri, &a));
  g_assert_true (spotifygtk_device_playlists_add (window->device_playlists, uri, &b));
  g_assert_true (spotifygtk_device_playlists_add (window->device_playlists, uri, &c));
  window->current_track_uri = g_strdup ("local:track:playing");
  window->last_position_ms = 43210;
  g_signal_emit_by_name (window->playlists_grid, "album-add-to-queue", uri);
  g_assert_cmpuint (window->user_queue->length, ==, 3);
  g_assert_cmpstr (((SpotifyNativeTrack *)g_queue_peek_tail (window->user_queue))->name, ==, c.name);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *view = find_class (panel, "queue-list");
  g_assert_nonnull (view);
  GtkWidget *src = find_label (view, c.name);
  GtkWidget *dst = find_label (view, a.name);
  g_assert_nonnull (src);
  g_assert_nonnull (dst);
  if (g_getenv ("SPOTIFYGTK_TEST_REAL_POINTER")) {
    move_to_widget (src, "mousedown", "1");
    settle ();
    move_to_widget (src, "mousemove_relative --", "18 -12");
    settle ();
    move_to_widget (dst, "mousemove_relative --", "0 -4");
    settle ();
    g_assert_nonnull (find_class (view, "insert-above"));
    save_preview (GTK_WIDGET (window), "drag-next-up.png");
    g_assert_true (g_spawn_command_line_sync ("xdotool mouseup 1", NULL, NULL, NULL, NULL));
    settle ();
  } else g_signal_emit_by_name (panel, "queue-move", 2u, 0u);
  g_assert_cmpstr (((SpotifyNativeTrack *)g_queue_peek_head (window->user_queue))->name, ==, c.name);
  g_assert_null (find_class (view, "insert-above"));
  g_signal_emit_by_name (panel, "queue-move", 0u, 2u);
  g_assert_cmpstr (((SpotifyNativeTrack *)g_queue_peek_head (window->user_queue))->name, ==, a.name);
  g_autoptr(GPtrArray) source = spotifygtk_device_playlists_tracks (window->device_playlists, uri, NULL);
  g_assert_cmpstr (((SpotifyNativeTrack *)source->pdata[0])->name, ==, a.name);

  window->play_context = g_ptr_array_new_with_free_func ((GDestroyNotify)spotifygtk_native_track_free);
  for (int i = 0; i < 3; i++) {
    SpotifyNativeTrack song = { .uri = "spotify:track:context", .name = i == 0 ? "Playing" : i == 1 ? "One" : "Two" };
    g_ptr_array_add (window->play_context, spotifygtk_native_track_copy (&song));
  }
  window->context_index = 0;
  window->shuffle = FALSE;
  rebuild_order (window, 0);
  refresh_transport_and_queue (window);
  g_signal_emit_by_name (panel, "queue-move", 4u, 3u);
  g_assert_cmpuint (g_array_index (window->order, guint, 1), ==, 2);
  g_signal_emit_by_name (panel, "queue-move", 3u, 0u);
  g_assert_cmpstr (((SpotifyNativeTrack *)g_queue_peek_head (window->user_queue))->name, ==, "Two");
  g_assert_cmpuint (g_array_index (window->order, guint, 1), ==, 1);
  g_assert_cmpuint (window->play_context->len, ==, 3);
  g_assert_cmpstr (window->current_track_uri, ==, "local:track:playing");
  g_assert_cmpint (window->last_position_ms, ==, 43210);
  /* Complete a long Spotify read after another add. No display cap or
   * playlist-page limit should truncate the queue or change click order. */
  QueueAddition *add = g_new0 (QueueAddition, 1);
  add->uri = g_strdup ("spotify:playlist:fixture");
  g_queue_push_tail (&window->queue_additions, add);
  window->queue_read = g_cancellable_new ();
  on_list_add_to_queue (NULL, &c, window);
  g_autoptr(GTask) task = g_task_new (window->session, window->queue_read, NULL, NULL);
  GPtrArray *tracks = g_ptr_array_new_with_free_func ((GDestroyNotify)spotifygtk_native_track_free);
  for (int i = 0; i < 501; i++) g_ptr_array_add (tracks, spotifygtk_native_track_copy (&b));
  g_task_return_pointer (task, tracks, (GDestroyNotify)g_ptr_array_unref);
  GWeakRef *owner = g_new0 (GWeakRef, 1);
  g_weak_ref_init (owner, window);
  queue_tracks_loaded (G_OBJECT (window->session), G_ASYNC_RESULT (task), owner);
  g_assert_cmpuint (window->user_queue->length, ==, 506);
  g_assert_cmpstr (((SpotifyNativeTrack *)g_queue_peek_tail (window->user_queue))->name, ==, c.name);
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (
    gtk_list_view_get_model (GTK_LIST_VIEW (view)))), ==, 507);
  settle ();
  g_signal_emit_by_name (panel, "queue-move", 505u, 0u);
  g_assert_cmpstr (((SpotifyNativeTrack *)g_queue_peek_head (window->user_queue))->name, ==, c.name);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_playlist_drag (gconstpointer data)
{
  gint width = GPOINTER_TO_INT (data);
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  apply_theme (width < 1000 ? SPOTIFYGTK_THEME_LIGHT : SPOTIFYGTK_THEME_DARK_PLUS);
  gtk_window_set_default_size (GTK_WINDOW (window), width, 780);
  gtk_window_set_title (GTK_WINDOW (window), "SpotifyGTK playlist submenu fixture");
  gtk_widget_set_visible (window->login_gate, FALSE);
  g_autofree gchar *uri = spotifygtk_device_playlists_create (window->device_playlists, "Order");
  SpotifyNativeTrack first = { .uri = "local:track:repeat", .name = "First copy" };
  SpotifyNativeTrack middle = { .uri = "spotify:track:middle", .name = "Middle song" };
  SpotifyNativeTrack last = { .uri = "local:track:repeat", .name = "Second copy" };
  g_assert_true (spotifygtk_device_playlists_add (window->device_playlists, uri, &first));
  g_assert_true (spotifygtk_device_playlists_add (window->device_playlists, uri, &middle));
  g_assert_true (spotifygtk_device_playlists_add (window->device_playlists, uri, &last));
  spotifygtk_context_page_load (window->context_page, uri, "Order", "Playlist", NULL, NULL);
  context_refresh_action (window, uri, "Playlist");
  spotifygtk_page_stack_show (window->page_stack, "context");
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  SpotifyGtkTrackList *list = spotifygtk_context_page_get_list (window->context_page);
  if (g_getenv ("SPOTIFYGTK_TEST_REAL_POINTER")) {
    GtkWidget *src = find_label (GTK_WIDGET (list), last.name);
    GtkWidget *dst = find_label (GTK_WIDGET (list), first.name);
    g_assert_nonnull (src);
    g_assert_nonnull (dst);
    move_to_widget (src, "mousedown", "1");
    settle ();
    move_to_widget (src, "mousemove_relative --", "18 -12");
    settle ();
    /* Both halves of the gap between the first two songs must paint the
     * same edge, even as the pointer crosses the list item's padding. */
    GtkWidget *upper = gtk_widget_get_ancestor (dst, SPOTIFYGTK_TYPE_TRACK_ROW);
    GtkWidget *lower = gtk_widget_get_ancestor (find_label (GTK_WIDGET (list), middle.name),
                                                SPOTIFYGTK_TYPE_TRACK_ROW);
    move_to_widget (upper, "mousemove_relative --", "0 12");
    settle ();
    g_assert_true (find_class (GTK_WIDGET (list), "insert-above") == lower);
    g_assert_null (find_class (GTK_WIDGET (list), "insert-below"));
    move_to_widget (lower, "mousemove_relative --", "0 -12");
    settle ();
    g_assert_true (find_class (GTK_WIDGET (list), "insert-above") == lower);
    g_assert_null (find_class (GTK_WIDGET (list), "insert-below"));
    move_to_widget (dst, "mousemove_relative --", "0 -5");
    settle ();
    g_assert_true (find_class (GTK_WIDGET (list), "insert-above") == upper);
    g_assert_true (g_spawn_command_line_sync ("xdotool mouseup 1", NULL, NULL, NULL, NULL));
    settle ();
    g_assert_null (find_class (GTK_WIDGET (list), "insert-above"));
  } else {
    g_signal_emit_by_name (list, "move-in-playlist", 2u, 0u);
  }
  g_assert_cmpstr (spotifygtk_track_list_first_track (list)->name, ==, last.name);
  g_autoptr(GPtrArray) saved = spotifygtk_device_playlists_tracks (window->device_playlists, uri, NULL);
  g_assert_cmpstr (((SpotifyNativeTrack *) saved->pdata[0])->name, ==, last.name);
  if (g_getenv ("SPOTIFYGTK_TEST_REAL_POINTER")) {
    GtkWidget *src = find_label (GTK_WIDGET (list), last.name);
    GtkWidget *dst = find_label (GTK_WIDGET (list), middle.name);
    move_to_widget (src, "mousedown", "1");
    settle ();
    move_to_widget (src, "mousemove_relative --", "18 12");
    settle ();
    move_to_widget (dst, "mousemove_relative --", "0 16");
    settle ();
    g_assert_true (find_class (GTK_WIDGET (list), "insert-below") ==
                   gtk_widget_get_ancestor (dst, SPOTIFYGTK_TYPE_TRACK_ROW));
    g_assert_true (g_spawn_command_line_sync ("xdotool mouseup 1", NULL, NULL, NULL, NULL));
    settle ();
    g_assert_null (find_class (GTK_WIDGET (list), "insert-below"));
  } else {
    g_signal_emit_by_name (list, "move-in-playlist", 0u, 2u);
  }
  g_assert_cmpstr (spotifygtk_track_list_first_track (list)->name, ==, first.name);
  g_autoptr(GPtrArray) restored = spotifygtk_device_playlists_tracks (window->device_playlists, uri, NULL);
  g_assert_cmpstr (((SpotifyNativeTrack *) restored->pdata[2])->name, ==, last.name);
  gtk_window_destroy (GTK_WINDOW (window));
}

static GtkPopover *
open_playlist_menu (GtkWidget *row, gboolean real)
{
  if (real) {
    move_to_widget (row, "click", "3");
  } else {
    g_autoptr(GListModel) controllers = gtk_widget_observe_controllers (row);
    for (guint i = 0; i < g_list_model_get_n_items (controllers); i++) {
      g_autoptr(GObject) controller = g_list_model_get_item (controllers, i);
      if (GTK_IS_GESTURE_CLICK (controller) &&
          gtk_gesture_single_get_button (GTK_GESTURE_SINGLE (controller)) == GDK_BUTTON_SECONDARY) {
        g_signal_emit_by_name (controller, "pressed", 1, 100.0, 30.0);
        break;
      }
    }
  }
  settle ();
  GtkPopover *menu = GTK_POPOVER (find_type (row, GTK_TYPE_POPOVER));
  g_assert_nonnull (menu);
  return menu;
}

static PlaylistPick *
open_playlist_submenu (GtkPopover *menu, gboolean real)
{
  GtkWidget *entry = find_type (gtk_popover_get_child (menu), GTK_TYPE_MENU_BUTTON);
  g_assert_nonnull (entry);
  g_assert_null (gtk_menu_button_get_popover (GTK_MENU_BUTTON (entry)));
  if (real) {
    move_to_widget (entry, "sleep", "0.1");
  } else {
    g_autoptr(GListModel) controllers = gtk_widget_observe_controllers (entry);
    for (guint i = 0; i < g_list_model_get_n_items (controllers); i++) {
      g_autoptr(GObject) controller = g_list_model_get_item (controllers, i);
      if (GTK_IS_EVENT_CONTROLLER_MOTION (controller)) {
        g_signal_emit_by_name (controller, "enter", 10.0, 10.0);
        break;
      }
    }
  }
  settle ();
  GtkPopover *submenu = gtk_menu_button_get_popover (GTK_MENU_BUTTON (entry));
  g_assert_nonnull (submenu);
  g_assert_true (gtk_widget_get_mapped (GTK_WIDGET (submenu)));
  return g_object_get_data (G_OBJECT (submenu), "pick");
}

static double
check_title_fit (GtkWidget *title, const gchar *text)
{
  GtkWidget *slot = gtk_widget_get_parent (title);
  PangoLayout *layout = gtk_label_get_layout (GTK_LABEL (title));
  g_assert_cmpstr (gtk_label_get_text (GTK_LABEL (title)), ==, text);
  g_assert_false (pango_layout_is_ellipsized (layout));
  g_assert_cmpint (pango_layout_get_line_count (layout), <=, 3);
  graphene_rect_t rect = bounds (title, slot);
  g_assert_cmpfloat_with_epsilon (rect.size.width, gtk_widget_get_width (slot), 1);
  g_assert_cmpfloat (rect.size.height, <=, gtk_widget_get_height (slot) + 1);
  double scale = rect.size.width / gtk_widget_get_width (title);
  g_test_message ("Title width %.0f, scale %.3f, lines %d", rect.size.width, scale,
                  pango_layout_get_line_count (layout));
  return scale;
}

static void
test_context_title_fit (void)
{
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  gboolean compact = spotifygtk_settings_get_compact_mode (settings);
  spotifygtk_settings_set_compact_mode (settings, FALSE);
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1186, 650);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_window_set_child (GTK_WINDOW (window), box);
  SpotifyGtkContextPage *page = spotifygtk_context_page_new ();
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (page));
  GtkWidget *side = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_append (GTK_BOX (box), side);
  const gchar *title = "Call of Duty® Black Ops: Cold War (Official Game Soundtrack)";
  spotifygtk_context_page_load (page, "spotify:album:fixture", title, "Album", NULL, NULL);
  spotifygtk_context_page_set_action (page, "Saved", TRUE, FALSE);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *label = find_class (GTK_WIDGET (page), "context-hero-title");
  g_assert_nonnull (label);
  save_preview (window, "album-title-wide.png");
  double wide = check_title_fit (label, title);
  g_assert_cmpfloat (wide, <, 1);
  g_assert_cmpint (pango_layout_get_line_count (gtk_label_get_layout (GTK_LABEL (label))), <=, 2);

  gtk_widget_set_size_request (side, 400, -1);
  apply_theme (SPOTIFYGTK_THEME_LIGHT);
  settle ();
  save_preview (window, "album-title-narrow.png");
  g_assert_cmpfloat (check_title_fit (label, title), <, wide);
  const gchar *uri = "local:playlist:fixture";
  spotifygtk_context_page_load (page, uri, "Mix", "Playlist", NULL, NULL);
  settle ();
  g_assert_cmpfloat_with_epsilon (check_title_fit (label, "Mix"), 1, 0.001);
  spotifygtk_context_page_update_title (page, uri, title);
  settle ();
  g_assert_cmpfloat (check_title_fit (label, title), <, wide);
  gtk_widget_set_size_request (side, 0, -1);
  apply_theme (SPOTIFYGTK_THEME_DARK_PLUS);
  settle ();
  g_assert_cmpfloat_with_epsilon (check_title_fit (label, title), wide, 0.01);
  gtk_window_destroy (GTK_WINDOW (window));
  spotifygtk_settings_set_compact_mode (settings, compact);
}

static void
test_track_status_position (void)
{
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  gboolean compact = spotifygtk_settings_get_compact_mode (settings);
  spotifygtk_settings_set_compact_mode (settings, FALSE);
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  GtkWidget *host = GTK_WIDGET (window);
  gtk_widget_set_visible (window->login_gate, FALSE);
  gtk_window_set_default_size (GTK_WINDOW (window), 1100, 820);
  g_autofree gchar *uri = spotifygtk_device_playlists_create (window->device_playlists, "New playlist");
  spotifygtk_context_page_load (window->context_page, uri, "New playlist", "Playlist", NULL, NULL);
  context_refresh_action (window, uri, "Playlist");
  spotifygtk_page_stack_show (window->page_stack, "context");
  gtk_window_present (GTK_WINDOW (window));
  settle ();

  SpotifyGtkTrackList *list = spotifygtk_context_page_get_list (window->context_page);
  GtkWidget *status = find_label (GTK_WIDGET (list), "No tracks in this device playlist yet.");
  GtkWidget *cover = find_class (GTK_WIDGET (list), "art-large");
  g_assert_nonnull (status);
  g_assert_true (gtk_widget_get_mapped (status));
  g_assert_true (gtk_widget_is_ancestor (status, GTK_WIDGET (spotifygtk_track_list_get_scroller (list))));
  g_assert_null (spotifygtk_track_list_first_track (list));
  graphene_rect_t art = bounds (cover, host);
  graphene_rect_t empty = bounds (status, host);
  g_assert_cmpfloat (empty.origin.y, >, art.origin.y + art.size.height);
  save_preview (host, "playlist-empty.png");

  SpotifyNativeTrack song = { .uri = "local:track:fixture", .name = "Night Ferry" };
  spotifygtk_track_list_insert_native_track (list, 0, &song);
  settle ();
  g_assert_false (gtk_widget_get_visible (status));
  g_assert_nonnull (spotifygtk_track_list_first_track (list));
  GtkWidget *track = find_label (GTK_WIDGET (list), "Night Ferry");
  g_assert_nonnull (track);
  graphene_rect_t title = bounds (track, host);
  g_assert_cmpfloat (title.origin.y, >=, empty.origin.y - 1);
  g_assert_cmpfloat (title.origin.y, <, empty.origin.y + empty.size.height);
  spotifygtk_track_list_remove_native_track (list, 0);
  g_assert_true (gtk_widget_get_visible (status));
  spotifygtk_track_list_set_status (list, "Couldn’t load this selection.");
  settle ();
  g_assert_cmpfloat_with_epsilon (bounds (status, host).origin.y, empty.origin.y, 1);
  gtk_window_destroy (GTK_WINDOW (window));
  spotifygtk_settings_set_compact_mode (settings, compact);
}

static void
test_playlist_picker_and_shared_create (gconstpointer data)
{
  int width = GPOINTER_TO_INT (data);
  gboolean real = g_getenv ("SPOTIFYGTK_TEST_REAL_POINTER") != NULL;
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  apply_theme (width < 1000 ? SPOTIFYGTK_THEME_LIGHT : SPOTIFYGTK_THEME_DARK_PLUS);
  gtk_window_set_default_size (GTK_WINDOW (window), width, 720);
  gtk_window_set_title (GTK_WINDOW (window), "SpotifyGTK playlist submenu fixture");
  gtk_widget_set_visible (window->login_gate, FALSE);
  gtk_window_present (GTK_WINDOW (window));
  g_autofree gchar *alpha = spotifygtk_device_playlists_create (window->device_playlists, "Picker Alpha");
  g_autofree gchar *target = g_strdup_printf ("Beta %d", width);
  g_autofree gchar *beta = spotifygtk_device_playlists_create (window->device_playlists, target);
  g_autofree gchar *created_name = g_strdup_printf ("Created from song %d", width);
  for (guint i = 0; i < 20; i++) {
    g_autofree gchar *name = g_strdup_printf ("Picker library %02u", i);
    g_autofree gchar *uri = spotifygtk_device_playlists_create (window->device_playlists, name);
  }
  SpotifyNativeTrack track = { .uri = "local:track:picker-fixture", .name = "Picker song", .artists = "Fixture artist" };
  spotifygtk_page_stack_show (window->page_stack, "liked");
  spotifygtk_liked_songs_page_add_track (window->liked_page, &track);
  settle ();
  SpotifyGtkTrackList *list = spotifygtk_liked_songs_page_get_list (window->liked_page);
  GtkWidget *view = find_type (GTK_WIDGET (list), GTK_TYPE_LIST_VIEW);
  GtkWidget *row = NULL;
  for (GtkWidget *child = gtk_widget_get_first_child (view); child;
       child = gtk_widget_get_next_sibling (child)) {
    GtkWidget *candidate = find_type (child, SPOTIFYGTK_TYPE_TRACK_ROW);
    if (candidate && g_object_get_data (G_OBJECT (candidate), "bound-item")) {
      row = candidate;
      break;
    }
  }
  g_assert_nonnull (row);

  for (guint create = 0; create < 2; create++) {
    g_autoptr(GtkPopover) menu = g_object_ref (open_playlist_menu (row, real));
    PlaylistPick *pick = open_playlist_submenu (menu, real);
    g_autoptr(GtkPopover) submenu = g_object_ref (pick->popover);
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
    GtkWidget *new_playlist = button_for (GTK_WIDGET (pick->popover), "New Playlist");
    if (create) {
      if (real) move_to_widget (new_playlist, "click", "1");
      else g_signal_emit_by_name (new_playlist, "clicked");
      settle ();
      break;
    }

    GtkWidget *scrollbar = find_class (gtk_popover_get_child (pick->popover), "search-page-scrollbar");
    GtkWidget *layout = gtk_widget_get_parent (scrollbar);
    graphene_rect_t list_bounds = bounds (GTK_WIDGET (pick->scroller), layout);
    graphene_rect_t bar_bounds = bounds (scrollbar, layout);
    graphene_rect_t search_bounds = bounds (GTK_WIDGET (pick->search), layout);
    GtkWidget *icon = find_type (new_playlist, GTK_TYPE_IMAGE);
    g_assert_true (gtk_icon_theme_has_icon (gtk_icon_theme_get_for_display (
      gtk_widget_get_display (icon)), gtk_image_get_icon_name (GTK_IMAGE (icon))));
    g_assert_cmpint (gtk_widget_get_width (icon), ==, gtk_widget_get_height (icon));
    g_assert_cmpint (gtk_widget_get_width (layout), <=, 232);
    GtkWidget *picker = gtk_popover_get_child (pick->popover);
    graphene_rect_t button_bounds = bounds (new_playlist, picker);
    graphene_rect_t action_bounds = bounds (gtk_button_get_child (GTK_BUTTON (new_playlist)), picker);
    graphene_rect_t separator_bounds = bounds (find_type (picker, GTK_TYPE_SEPARATOR), picker);
    graphene_rect_t search_in_picker = bounds (GTK_WIDGET (pick->search), picker);
    g_assert_cmpfloat (action_bounds.origin.x - button_bounds.origin.x, ==, 12);
    float action_top = action_bounds.origin.y - button_bounds.origin.y;
    float action_bottom = button_bounds.size.height - action_top - action_bounds.size.height;
    g_assert_cmpfloat (fabsf (action_top - action_bottom), <=, 1);
    g_assert_cmpfloat (button_bounds.origin.x, ==, search_in_picker.origin.x);
    g_assert_cmpfloat (button_bounds.size.width, ==, search_in_picker.size.width);
    g_assert_cmpfloat (separator_bounds.origin.x, ==, search_in_picker.origin.x);
    g_assert_cmpfloat (separator_bounds.size.width, ==, search_in_picker.size.width);
    float gap_above = separator_bounds.origin.y - button_bounds.origin.y - button_bounds.size.height;
    float gap_below = search_in_picker.origin.y - separator_bounds.origin.y - separator_bounds.size.height;
    g_assert_cmpfloat (gap_above, >, 0);
    g_assert_cmpfloat (gap_above, ==, gap_below);
    g_assert_cmpfloat (list_bounds.origin.y, ==, bar_bounds.origin.y);
    g_assert_cmpfloat (search_bounds.origin.x, ==, list_bounds.origin.x);
    g_assert_cmpfloat (search_bounds.size.width, ==, list_bounds.size.width);
    g_assert_cmpfloat (list_bounds.origin.x + list_bounds.size.width, ==, bar_bounds.origin.x);
    float right_inset = gtk_widget_get_width (layout) - bar_bounds.origin.x - bar_bounds.size.width;
    g_assert_cmpfloat (right_inset, ==, list_bounds.origin.x + 4);
    if (real) {
      GtkWidget *playlist = find_type (GTK_WIDGET (pick->view), SPOTIFYGTK_TYPE_TRACK_ROW);
      move_to_widget (playlist, "click", "5");
      settle ();
      g_assert_cmpfloat (gtk_adjustment_get_value (pick->adjustment), >, 0);
      if (g_getenv ("SPOTIFYGTK_TEST_PREVIEWS")) {
        move_to_widget (new_playlist, "sleep", "0.1");
        settle ();
        g_autofree gchar *path = g_build_filename (g_getenv ("SPOTIFYGTK_TEST_PREVIEWS"),
          width < 1000 ? "playlist-submenu-light.png" : "playlist-submenu-dark.png", NULL);
        gchar *command[] = { "import", "-window", "root", path, NULL };
        g_spawn_sync (NULL, command, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
      }
      move_to_widget (GTK_WIDGET (pick->search), "click", "1");
      settle ();
      g_assert_true (gtk_widget_get_mapped (GTK_WIDGET (submenu)));
      g_assert_true (gtk_widget_has_focus (gtk_root_get_focus (GTK_ROOT (window))));
      g_autofree gchar *command = g_strdup_printf ("xdotool type 'beta %d'", width);
      g_assert_true (g_spawn_command_line_sync (command, NULL, NULL, NULL, NULL));
    } else {
      gtk_editable_set_text (GTK_EDITABLE (pick->search), target);
    }
    settle ();
    g_assert_true (gtk_widget_get_mapped (GTK_WIDGET (submenu)));
    GtkSelectionModel *model = gtk_list_view_get_model (pick->view);
    g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 1);
    if (real) move_to_widget (find_type (GTK_WIDGET (pick->view), SPOTIFYGTK_TYPE_TRACK_ROW), "click", "1");
    else g_signal_emit_by_name (pick->view, "activate", 0);
    settle ();
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
    g_autoptr(GPtrArray) beta_tracks = spotifygtk_device_playlists_tracks (window->device_playlists, beta, NULL);
    g_assert_cmpuint (beta_tracks->len, ==, 1);
    g_assert_cmpstr (((SpotifyNativeTrack *) beta_tracks->pdata[0])->uri, ==, track.uri);
  }
  AdwDialog *dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window));
  g_assert_true (SPOTIFYGTK_IS_PLAYLIST_CREATE_DIALOG (dialog));
  GtkWidget *wizard = GTK_WIDGET (dialog);
  GtkWidget *next = button_for (wizard, "Next");
  GtkWidget *back = button_for (wizard, "Cancel");
  graphene_rect_t choice = bounds (find_class (wizard, "playlist-destination"), wizard);
  graphene_rect_t left = bounds (back, wizard), right = bounds (next, wizard);
  g_assert_cmpfloat_with_epsilon (left.origin.x, choice.origin.x, 1);
  g_assert_cmpfloat_with_epsilon (right.origin.x + right.size.width,
                                 choice.origin.x + choice.size.width, 1);
  g_assert_cmpfloat_with_epsilon (left.size.width, right.size.width, 1);
  g_assert_cmpfloat (left.size.height, >=, 44);
  graphene_rect_t content = bounds (adw_dialog_get_child (dialog), wizard);
  float bottom_pad = content.origin.y + content.size.height - left.origin.y - left.size.height;
  g_assert_cmpfloat_with_epsilon (bottom_pad, left.origin.x - content.origin.x, 1);
  save_preview (GTK_WIDGET (window), width < 1000 ? "destination-light.png" : "destination-dark.png");
  g_signal_emit_by_name (next, "clicked");
  GtkWidget *name = find_type (wizard, GTK_TYPE_ENTRY);
  settle ();
  graphene_rect_t entry = bounds (name, wizard);
  g_assert_cmpfloat_with_epsilon (bounds (back, wizard).origin.x, entry.origin.x, 1);
  g_assert_cmpfloat_with_epsilon (bounds (next, wizard).size.width, right.size.width, 1);
  save_preview (GTK_WIDGET (window), "playlist-name.png");
  gtk_editable_set_text (GTK_EDITABLE (name), created_name);
  g_signal_emit_by_name (button_for (GTK_WIDGET (dialog), "Next"), "clicked");
  settle ();
  g_assert_nonnull (find_label (GTK_WIDGET (dialog), "Choose image"));
  graphene_rect_t cover = bounds (find_class (GTK_WIDGET (dialog), "playlist-image-picker"),
                                 GTK_WIDGET (dialog));
  graphene_rect_t actions = bounds (find_class (GTK_WIDGET (dialog), "playlist-wizard-actions"),
                                   GTK_WIDGET (dialog));
  g_assert_cmpfloat_with_epsilon (cover.origin.x, actions.origin.x, 1);
  g_assert_cmpfloat_with_epsilon (cover.size.width, actions.size.width, 1);
  assert_cover_heading_spacing (dialog);
  save_preview (GTK_WIDGET (window), "playlist-create-cover.png");
  g_assert_null (find_label (wizard, "Skip image"));
  g_assert_true (gtk_widget_get_sensitive (next));
  g_assert_cmpfloat_with_epsilon (bounds (back, wizard).size.width, bounds (next, wizard).size.width, 1);
  g_signal_emit_by_name (next, "clicked");
  settle ();
  g_autoptr(GPtrArray) lists = spotifygtk_device_playlists_list (window->device_playlists);
  gboolean found = FALSE;
  for (guint i = 0; i < lists->len; i++) {
    SpotifyGtkDevicePlaylistInfo *info = lists->pdata[i];
    if (g_strcmp0 (info->name, created_name) != 0) continue;
    g_autoptr(GPtrArray) tracks = spotifygtk_device_playlists_tracks (window->device_playlists, info->uri, NULL);
    g_assert_cmpuint (tracks->len, ==, 1);
    g_assert_cmpstr (((SpotifyNativeTrack *) tracks->pdata[0])->uri, ==, track.uri);
    found = TRUE;
  }
  g_assert_true (found);
  gtk_window_destroy (GTK_WINDOW (window));
}

typedef struct {
  SpotifyGtkAlbumGrid *grid;
  gint first_width;
} ShelfFirstPaint;

static void
capture_first_shelf_paint (GdkFrameClock *clock, ShelfFirstPaint *sample)
{
  if (sample->first_width) return;
  GtkWidget *label = find_label (GTK_WIDGET (sample->grid), "Fixture 0");
  if (label)
    sample->first_width = gtk_widget_get_width (gtk_widget_get_ancestor (label, GTK_TYPE_BUTTON));
  (void) clock;
}

static void
test_home_responsive_shelf (gconstpointer data)
{
  guint scale = GPOINTER_TO_UINT (data);
  spotifygtk_settings_set_ui_scale (spotifygtk_settings_get_default (), scale, TRUE);
  GtkWidget *window = gtk_window_new ();
  SpotifyGtkHomePage *page = spotifygtk_home_page_new ();
  gtk_window_set_child (GTK_WINDOW (window), spotifygtk_presentation_wrap (GTK_WIDGET (page)));
  SpotifyHomeCard fixtures[64] = {0};
  g_autoptr(GPtrArray) cards = g_ptr_array_new ();
  for (guint i = 0; i < G_N_ELEMENTS (fixtures); i++) {
    fixtures[i] = (SpotifyHomeCard) {
      g_strdup_printf ("spotify:album:%022u", i), g_strdup_printf ("Fixture %u", i), "Artist", "" };
    g_ptr_array_add (cards, &fixtures[i]);
  }
  SpotifyHomeSection section = { "Fresh for you", "", cards };
  g_autoptr(GPtrArray) sections = g_ptr_array_new ();
  g_ptr_array_add (sections, &section);
  SpotifyHomeFeed feed = { "", sections };
  spotifygtk_home_page_set_feed (page, &feed);
  gtk_window_set_default_size (GTK_WINDOW (window), 1100, 850);
  SpotifyGtkAlbumGrid *grid = spotifygtk_home_page_get_grids (page)->pdata[0];
  gtk_widget_realize (window);
  GdkFrameClock *clock = gtk_widget_get_frame_clock (window);
  ShelfFirstPaint paint = { .grid = grid };
  gulong paint_handler = g_signal_connect (clock, "after-paint",
    G_CALLBACK (capture_first_shelf_paint), &paint);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  g_signal_handler_disconnect (clock, paint_handler);
  GtkWidget *first = find_label (GTK_WIDGET (grid), "Fixture 0");
  g_assert_nonnull (first);
  gint settled_width = gtk_widget_get_width (gtk_widget_get_ancestor (first, GTK_TYPE_BUTTON));
  g_test_message ("First paint width %d, settled width %d", paint.first_width, settled_width);
  g_assert_cmpint (paint.first_width, ==, settled_width);
  GtkScrolledWindow *scroller = spotifygtk_album_grid_get_scroller (grid);
  GtkListView *view = GTK_LIST_VIEW (gtk_scrolled_window_get_child (scroller));
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (gtk_list_view_get_model (view))), ==, 64);
  g_assert_null (find_label (GTK_WIDGET (page), "See all  ›"));
  GtkAdjustment *adjustment = gtk_scrolled_window_get_hadjustment (scroller);
  GtkWidget *heading = gtk_widget_get_first_child (gtk_widget_get_parent (GTK_WIDGET (grid)));
  GtkWidget *next = gtk_widget_get_last_child (heading);
  GtkWidget *previous = gtk_widget_get_prev_sibling (next);
  g_signal_emit_by_name (next, "clicked");
  double destination = 0;
  g_assert_true (spotifygtk_smooth_scroll_get_target (scroller, &destination));
  g_assert_cmpfloat (destination, >, 0);
  g_assert_cmpfloat (gtk_adjustment_get_value (adjustment), ==, 0);
  settle ();
  double settled = gtk_adjustment_get_value (adjustment);
  g_assert_false (spotifygtk_smooth_scroll_get_target (scroller, NULL));
  g_assert_cmpfloat_with_epsilon (destination, settled, 0.75);
  g_signal_emit_by_name (previous, "clicked");
  settle ();
  g_assert_cmpfloat (gtk_adjustment_get_value (adjustment), ==, 0);
  guint last_visible = 0;
  const gint widths[] = { 1100, 760, 1400 };
  for (guint step = 0; step < G_N_ELEMENTS (widths); step++) {
    gtk_window_set_default_size (GTK_WINDOW (window), widths[step], 850);
    settle ();
    g_test_message ("scale %u width %d: resized offset %.1f", scale,
      gtk_widget_get_width (GTK_WIDGET (scroller)), gtk_adjustment_get_value (adjustment));
    if (gtk_adjustment_get_value (adjustment) != 0) {
      gtk_adjustment_set_value (adjustment, 0);
      settle ();
    }
    guint visible = 0;
    gdouble right = 0;
    for (guint i = 0; i < 12; i++) {
      g_autofree gchar *title = g_strdup_printf ("Fixture %u", i);
      GtkWidget *label = find_label (GTK_WIDGET (grid), title);
      if (!label) continue;
      GtkWidget *card = gtk_widget_get_ancestor (label, GTK_TYPE_BUTTON);
      graphene_rect_t r = bounds (card, GTK_WIDGET (scroller));
      /* Offscreen recycled widgets may still report their old coordinates.
       * Count the contiguous run of allocated cards starting at the edge. */
      if (gtk_widget_get_mapped (card) && r.size.width > 0 && r.origin.x >= right &&
          r.origin.x < gtk_widget_get_width (GTK_WIDGET (scroller))) {
        g_assert_cmpfloat (r.origin.x + r.size.width, <=,
          gtk_widget_get_width (GTK_WIDGET (scroller)) + 1);
        right = MAX (right, r.origin.x + r.size.width);
        visible++;
      }
    }
    g_assert_cmpuint (visible, >, 0);
    if (step == 1) g_assert_cmpuint (visible, <, last_visible);
    if (step == 2) g_assert_cmpuint (visible, >, last_visible);
    g_assert_cmpfloat (right, >, gtk_widget_get_width (GTK_WIDGET (scroller)) - 80);
    last_visible = visible;
  }
  for (guint i = 0; i < 64; i++) g_signal_emit_by_name (next, "clicked");
  g_assert_true (spotifygtk_smooth_scroll_get_target (scroller, &destination));
  settle ();
  double end = gtk_adjustment_get_upper (adjustment) - gtk_adjustment_get_page_size (adjustment);
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (adjustment), end, 0.75);
  g_assert_cmpfloat_with_epsilon (destination, end, 0.75);
  for (guint i = 0; i < 64; i++) g_signal_emit_by_name (previous, "clicked");
  settle ();
  g_assert_cmpfloat (gtk_adjustment_get_value (adjustment), ==, 0);

  /* The adjustment moves freely first and only aligns at rest. This
   * injects the adjustment writes used by wheel and touchpad scrolling. */
  gtk_adjustment_set_value (adjustment, 37.5);
  g_assert_cmpfloat (gtk_adjustment_get_value (adjustment), ==, 37.5);
  settle ();
  g_assert_cmpfloat (gtk_adjustment_get_value (adjustment), ==, 0);

  for (guint i = 0; i < 5; i++) {
    g_signal_emit_by_name (next, "clicked");
    g_signal_emit_by_name (previous, "clicked");
  }
  g_signal_emit_by_name (next, "clicked");
  gtk_window_set_default_size (GTK_WINDOW (window), 1177, 850);
  settle ();
  g_signal_emit_by_name (next, "clicked");
  g_assert_true (spotifygtk_smooth_scroll_get_target (scroller, &destination));
  settle ();
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (adjustment), destination, 0.75);

  GtkWidget *card = find_class (GTK_WIDGET (grid), "media-card");
  g_assert_nonnull (card);
  g_autoptr(GtkWidget) held_card = g_object_ref (card);
  gint request_before;
  gtk_widget_get_size_request (card, &request_before, NULL);
  gint width_before = gtk_widget_get_width (card);
  for (guint i = 0; i < G_N_ELEMENTS (fixtures); i++)
    spotifygtk_album_grid_resolve_card (grid, fixtures[i].uri,
      "An updated long album title received after population", "Updated artist", NULL);
  static const guint8 cover_pixels[] = { 0x40, 0x80, 0xc0, 0xff };
  g_autoptr(GBytes) cover_bytes = g_bytes_new_static (cover_pixels, sizeof cover_pixels);
  g_autoptr(GdkTexture) cover = gdk_memory_texture_new (1, 1, GDK_MEMORY_R8G8B8A8,
                                                      cover_bytes, 4);
  gtk_image_set_from_paintable (GTK_IMAGE (g_object_get_data (G_OBJECT (card), "art")),
                                GDK_PAINTABLE (cover));
  settle ();
  gint request_after;
  gtk_widget_get_size_request (held_card, &request_after, NULL);
  g_assert_cmpint (request_after, ==, request_before);
  g_assert_cmpint (gtk_widget_get_width (held_card), ==, width_before);
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (adjustment), destination, 0.75);
  gtk_window_destroy (GTK_WINDOW (window));
  spotifygtk_settings_set_ui_scale (spotifygtk_settings_get_default (), 0, FALSE);
  for (guint i = 0; i < G_N_ELEMENTS (fixtures); i++) { g_free (fixtures[i].uri); g_free (fixtures[i].title); }
}

static void
test_library_song_filter (void)
{
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1000, 760);
  SpotifyGtkLibraryPage *page = spotifygtk_library_page_new ();
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  SpotifyGtkAlbumGrid *grid = spotifygtk_library_page_get_album_grid (page);
  GtkWidget *entry = find_type (GTK_WIDGET (page), GTK_TYPE_SEARCH_ENTRY);
  SpotifyGtkCardSpec albums[] = {
    { .uri = "spotify:album:a", .title = "Morning", .subtitle = "2020" },
    { .uri = "local:album:b", .title = "Night", .search_terms = "intro\ntrouble in paradise (mix)" },
    { .uri = "spotify:album:c", .title = "Other", .search_terms = "trouble in\nparadise" }
  };
  gtk_window_present (GTK_WINDOW (window));
  settle (); /* Let the initial local snapshot finish before installing fixture cards. */
  spotifygtk_album_grid_set_pending_cards (grid, albums, G_N_ELEMENTS (albums));
  GtkWidget *view = find_type (GTK_WIDGET (grid), GTK_TYPE_GRID_VIEW);
  GListModel *model = G_LIST_MODEL (gtk_grid_view_get_model (GTK_GRID_VIEW (view)));
  g_assert_cmpuint (g_list_model_get_n_items (model), ==, 3);
  gtk_editable_set_text (GTK_EDITABLE (entry), " Trouble In Paradise ");
  g_signal_emit_by_name (entry, "search-changed");
  g_assert_cmpuint (g_list_model_get_n_items (model), ==, 1);
  /* Late metadata changes membership without replacing the query or cards. */
  albums[0].search_terms = "trouble in paradise\ntrouble in paradise (edit)";
  spotifygtk_album_grid_set_pending_cards (grid, albums, G_N_ELEMENTS (albums));
  g_assert_cmpuint (g_list_model_get_n_items (model), ==, 2);
  settle ();
  g_assert_nonnull (find_label (GTK_WIDGET (grid), "Morning"));
  g_assert_nonnull (find_label (GTK_WIDGET (grid), "Night"));
  save_preview (window, "library-song-filter.png");
  gtk_editable_set_text (GTK_EDITABLE (entry), "Morning");
  g_signal_emit_by_name (entry, "search-changed");
  g_assert_cmpuint (g_list_model_get_n_items (model), ==, 1);
  gtk_editable_set_text (GTK_EDITABLE (entry), "");
  g_signal_emit_by_name (entry, "search-changed");
  g_assert_cmpuint (g_list_model_get_n_items (model), ==, 3);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_library_playlist_filter (void)
{
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  gboolean separate = spotifygtk_settings_get_show_playlists_separately (settings);
  spotifygtk_settings_set_show_playlists_separately (settings, FALSE);
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  SpotifyGtkLibraryPage *page = window->library_page;
  gtk_widget_set_visible (window->login_gate, FALSE);
  spotifygtk_page_stack_show (window->page_stack, "library");
  gtk_window_present (GTK_WINDOW (window));
  settle ();

  g_autofree gchar *uri = spotifygtk_device_playlists_create (window->device_playlists, "Morning");
  const gchar *overlay = "spotify:playlist:fixture";
  SpotifyNativeTrack song = { .uri = "local:track:one", .name = "Trouble in Paradise",
                              .artists = "Guest, BlackGummy" };
  g_assert_true (spotifygtk_device_playlists_add (window->device_playlists, uri, &song));
  g_assert_true (spotifygtk_device_playlists_add (window->device_playlists, uri, &song));
  g_assert_true (spotifygtk_device_playlists_add (window->device_playlists, overlay, &song));
  SpotifyGtkCardSpec cards[] = {
    { .uri = uri, .title = "Morning", .subtitle = "On this device" },
    { .uri = overlay, .title = "Evening", .subtitle = "Playlist" },
    { .uri = "local:playlist:third", .title = "Other", .subtitle = "On this device" },
  };
  publish_library_playlists (window, cards, G_N_ELEMENTS (cards));
  GtkWidget *entry = find_type (GTK_WIDGET (page), GTK_TYPE_SEARCH_ENTRY);
  gtk_editable_set_text (GTK_EDITABLE (entry), "trouble IN paradise");
  g_signal_emit_by_name (entry, "search-changed");
  SpotifyGtkAlbumGrid *grid = spotifygtk_library_page_get_album_grid (page);
  g_assert_cmpuint (spotifygtk_album_grid_filtered_count (grid), ==, 2);
  gtk_editable_set_text (GTK_EDITABLE (entry), "blackgummy");
  g_signal_emit_by_name (entry, "search-changed");
  g_assert_cmpuint (spotifygtk_album_grid_filtered_count (grid), ==, 2);
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "Albums"), "clicked");
  settle ();
  g_assert_cmpuint (spotifygtk_album_grid_filtered_count (
    spotifygtk_library_page_get_album_grid (page)), ==, 0);
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "Playlists"), "clicked");
  settle ();
  grid = spotifygtk_library_page_get_album_grid (page);
  g_assert_cmpuint (spotifygtk_album_grid_filtered_count (grid), ==, 2);
  save_preview (GTK_WIDGET (window), "playlist-song-search.png");
  g_assert_true (spotifygtk_device_playlists_remove_at (window->device_playlists, overlay, 0, song.uri));
  refresh_playlist_search (window, overlay);
  g_assert_cmpuint (spotifygtk_album_grid_filtered_count (grid), ==, 1);
  g_assert_true (spotifygtk_device_playlists_add (window->device_playlists, overlay, &song));
  refresh_playlist_search (window, overlay);
  g_assert_cmpuint (spotifygtk_album_grid_filtered_count (grid), ==, 2);
  gtk_editable_set_text (GTK_EDITABLE (entry), "");
  g_signal_emit_by_name (entry, "search-changed");
  g_assert_cmpuint (spotifygtk_album_grid_filtered_count (grid), ==, 3);
  gtk_window_destroy (GTK_WINDOW (window));
  spotifygtk_settings_set_show_playlists_separately (settings, separate);
}

static void
test_library_artist_filter (void)
{
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  gboolean separate = spotifygtk_settings_get_show_playlists_separately (settings);
  spotifygtk_settings_set_show_playlists_separately (settings, FALSE);
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1100, 760);
  SpotifyGtkLibraryPage *page = spotifygtk_library_page_new ();
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  GtkWidget *entry = find_type (GTK_WIDGET (page), GTK_TYPE_SEARCH_ENTRY);
  SpotifyGtkCardSpec playlists[] = {
    { .uri = "local:playlist:one", .title = "BlackGummy picks", .subtitle = "Playlist" },
    { .uri = "local:playlist:two", .title = "Other", .subtitle = "Playlist" }
  };
  spotifygtk_library_page_set_playlists (page, playlists, G_N_ELEMENTS (playlists));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  gtk_editable_set_text (GTK_EDITABLE (entry), "blackgummy");
  g_signal_emit_by_name (entry, "search-changed");
  g_autoptr(GHashTable) artists = g_hash_table_new (g_str_hash, g_str_equal);
  const gchar *keys[] = { "spotify:artist:test-a", "spotify:artist:test-b", "spotify:artist:unresolved" };
  for (guint i = 0; i < G_N_ELEMENTS (keys); i++)
    g_hash_table_add (artists, (gpointer) keys[i]);
  spotifygtk_catalog_card_put (keys[0], "BlackGummy", NULL, spotifygtk_catalog_cache_epoch ());
  spotifygtk_catalog_card_put (keys[1], "Other artist", NULL, spotifygtk_catalog_cache_epoch ());
  spotifygtk_library_page_set_followed_artists (page, artists, NULL);
  settle ();
  SpotifyGtkAlbumGrid *grid = spotifygtk_library_page_get_album_grid (page);
  g_assert_cmpuint (spotifygtk_album_grid_filtered_count (grid), ==, 2);
  g_assert_nonnull (find_label (GTK_WIDGET (grid), "BlackGummy"));
  g_assert_nonnull (find_label (GTK_WIDGET (grid), "BlackGummy picks"));
  const gchar *tabs[] = { "Artists", "Albums", "Playlists", "All" };
  const guint expected[] = { 1, 0, 1, 2 };
  for (guint i = 0; i < G_N_ELEMENTS (tabs); i++) {
    g_signal_emit_by_name (button_for (GTK_WIDGET (page), tabs[i]), "clicked");
    settle ();
    grid = i == 0 ? spotifygtk_library_page_get_artist_grid (page)
                  : spotifygtk_library_page_get_album_grid (page);
    g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (entry)), ==, "blackgummy");
    g_assert_cmpuint (spotifygtk_album_grid_filtered_count (grid), ==, expected[i]);
  }
  gtk_editable_set_text (GTK_EDITABLE (entry), "");
  g_signal_emit_by_name (entry, "search-changed");
  g_assert_cmpuint (spotifygtk_album_grid_filtered_count (grid), ==, 2);
  gtk_window_destroy (GTK_WINDOW (window));
  spotifygtk_settings_set_show_playlists_separately (settings, separate);
}

static void
test_library_order_and_direction (void)
{
  spotifygtk_settings_set_show_playlists_separately (spotifygtk_settings_get_default (), FALSE);
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1300, 780);
  SpotifyGtkLibraryPage *page = spotifygtk_library_page_new ();
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  SpotifyGtkCardSpec cards[] = {
    { .uri = "spotify:playlist:0000000000000000000001", .title = "Oldest fixture", .subtitle = "Playlist", .added_at = 100 },
    { .uri = "spotify:playlist:0000000000000000000002", .title = "Newest fixture", .subtitle = "Playlist", .added_at = 300 },
    { .uri = "spotify:playlist:0000000000000000000003", .title = "Middle fixture", .subtitle = "Playlist", .added_at = 200 },
  };
  spotifygtk_library_page_set_playlists (page, cards, G_N_ELEMENTS (cards));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  const gchar *labels[] = { "All ↑", "Albums", "EPs", "Singles", "Playlists", "Local Files", "Artists" };
  double previous_x = -1;
  for (guint i = 0; i < G_N_ELEMENTS (labels); i++) {
    GtkWidget *button = button_for (GTK_WIDGET (page), labels[i]);
    graphene_rect_t r = bounds (button, window);
    g_assert_cmpfloat (r.origin.x, >, previous_x);
    previous_x = r.origin.x;
  }
  SpotifyGtkAlbumGrid *grid = spotifygtk_library_page_get_album_grid (page);
  g_assert_cmpfloat (bounds (find_label (GTK_WIDGET (grid), "Newest fixture"), window).origin.x,
    <, bounds (find_label (GTK_WIDGET (grid), "Oldest fixture"), window).origin.x);
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "All ↑"), "clicked");
  settle ();
  g_assert_nonnull (button_for (GTK_WIDGET (page), "All ↓"));
  g_assert_cmpfloat (bounds (find_label (GTK_WIDGET (grid), "Oldest fixture"), window).origin.x,
    <, bounds (find_label (GTK_WIDGET (grid), "Newest fixture"), window).origin.x);
  /* A category has its own direction, and switching back restores All's. */
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "Playlists"), "clicked");
  settle ();
  g_assert_nonnull (button_for (GTK_WIDGET (page), "Playlists ↑"));
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "All"), "clicked");
  settle ();
  g_assert_nonnull (button_for (GTK_WIDGET (page), "All ↓"));
  /* Artist order comes from follow timestamps, not hash-table iteration. */
  const gchar *artist_uris[] = { "spotify:artist:0000000000000000000001", "spotify:artist:0000000000000000000002" };
  g_autoptr(GHashTable) artists = g_hash_table_new (g_str_hash, g_str_equal);
  g_autoptr(GHashTable) dates = g_hash_table_new (g_str_hash, g_str_equal);
  for (guint i = 0; i < 2; i++) {
    g_hash_table_add (artists, (gpointer) artist_uris[i]);
    g_hash_table_insert (dates, (gpointer) artist_uris[i], GINT_TO_POINTER (i ? 300 : 100));
    spotifygtk_catalog_card_put (artist_uris[i], i ? "New artist fixture" : "Old artist fixture",
      "", spotifygtk_catalog_cache_epoch ());
  }
  spotifygtk_library_page_set_followed_artists (page, artists, dates);
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "Artists"), "clicked");
  settle ();
  SpotifyGtkAlbumGrid *artist_grid = spotifygtk_library_page_get_artist_grid (page);
  g_assert_cmpfloat (bounds (find_label (GTK_WIDGET (artist_grid), "New artist fixture"), window).origin.x,
    <, bounds (find_label (GTK_WIDGET (artist_grid), "Old artist fixture"), window).origin.x);
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "Artists ↑"), "clicked");
  settle ();
  g_assert_cmpfloat (bounds (find_label (GTK_WIDGET (artist_grid), "Old artist fixture"), window).origin.x,
    <, bounds (find_label (GTK_WIDGET (artist_grid), "New artist fixture"), window).origin.x);
  g_signal_emit_by_name (button_for (GTK_WIDGET (page), "All"), "clicked");
  settle ();
  apply_theme (SPOTIFYGTK_THEME_LIGHT); settle ();
  save_preview (window, "library-makeover-light.png");
  apply_theme (SPOTIFYGTK_THEME_DARK_PLUS); settle ();
  save_preview (window, "library-makeover-dark.png");
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_overlay_delete_mapping (void)
{
  g_autoptr(SpotifyGtkTrackList) list = g_object_ref_sink (spotifygtk_track_list_new ());
  SpotifyNativeTrack a = { .uri = "local:track:a", .name = "A", .section_detail = "On this device", .device_index = 1 };
  SpotifyNativeTrack b = { .uri = "local:track:b", .name = "B", .section_detail = "On this device", .device_index = 2 };
  SpotifyNativeTrack c = { .uri = "local:track:c", .name = "C", .section_detail = "On this device", .device_index = 3 };
  g_autoptr(GPtrArray) rows = g_ptr_array_new ();
  g_ptr_array_add (rows, &c); g_ptr_array_add (rows, &a); g_ptr_array_add (rows, &b);
  spotifygtk_track_list_set_native_tracks (list, rows);
  g_assert_cmpint (spotifygtk_track_list_device_index_at (list, 0), ==, 2);
  g_assert_cmpint (spotifygtk_track_list_device_index_at (list, 1), ==, 0);
  spotifygtk_track_list_remove_position (list, 1);
  g_assert_cmpint (spotifygtk_track_list_device_index_at (list, 0), ==, 1);
  g_assert_cmpint (spotifygtk_track_list_device_index_at (list, 1), ==, 0);
}

static void
capture_navigation (SpotifyGtkNowPlayingPanel *panel, const gchar *uri,
                    const gchar *title, const gchar *kind, gpointer data)
{
  gchar **last = data;
  g_free (*last); *last = g_strdup (uri);
  g_assert_nonnull (title); g_assert_nonnull (kind);
  (void) panel;
}

static void
test_panel_navigation (void)
{
  g_autoptr(SpotifyGtkNowPlayingPanel) panel = g_object_ref_sink (spotifygtk_now_playing_panel_new ());
  SpotifyNativeTrack track = { .name = "Fixture", .artists = "Artist & artist", .album = "Album <fixture>",
    .artist_uri = "spotify:artist:0000000000000000000000",
    .album_uri = "spotify:album:0000000000000000000000" };
  spotifygtk_now_playing_panel_set_track (panel, track.name, track.artists, track.album);
  spotifygtk_now_playing_panel_set_navigation_track (panel, &track);
  GtkWidget *label = find_class (GTK_WIDGET (panel), "now-playing-metadata");
  g_assert_cmpstr (gtk_label_get_text (GTK_LABEL (label)), ==, "Artist & artist • Album <fixture>");
  g_autofree gchar *last = NULL;
  g_signal_connect (panel, "context-requested", G_CALLBACK (capture_navigation), &last);
  gboolean handled = FALSE;
  g_signal_emit_by_name (label, "activate-link", "artist", &handled);
  g_assert_true (handled); g_assert_cmpstr (last, ==, track.artist_uri);
  g_signal_emit_by_name (label, "activate-link", "album", &handled);
  g_assert_cmpstr (last, ==, track.album_uri);
  track.artist_uri = "https://example.invalid";
  spotifygtk_now_playing_panel_set_navigation_track (panel, &track);
  g_clear_pointer (&last, g_free);
  g_signal_emit_by_name (label, "activate-link", "artist", &handled);
  g_assert_null (last);
  spotifygtk_now_playing_panel_set_track (panel, "Nothing playing", "", "");
  g_signal_emit_by_name (label, "activate-link", "album", &handled);
  g_assert_null (last);
}

static void
test_collection_replacement_anchor (gconstpointer data)
{
  guint kind = GPOINTER_TO_UINT (data);
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1000, 700);
  gtk_widget_set_size_request (window, 800, 700);
  GtkWidget *root = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *entry = gtk_entry_new ();
  gtk_box_append (GTK_BOX (root), entry);
  GtkWidget *body = kind == 0 ? GTK_WIDGET (spotifygtk_album_grid_new_grid ())
                              : GTK_WIDGET (spotifygtk_track_list_new ());
  if (kind == 2) {
    GtkWidget *header = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_size_request (header, -1, 100);
    spotifygtk_track_list_set_page_header (SPOTIFYGTK_TRACK_LIST (body), header);
  }
  gtk_box_append (GTK_BOX (root), body);
  gtk_window_set_child (GTK_WINDOW (window), root);
  g_autoptr(GPtrArray) tracks = g_ptr_array_new_with_free_func ((GDestroyNotify) spotifygtk_native_track_free);
  SpotifyNativeTrack old = { .uri = "local:track:provisional", .name = "Provisional", .duration_ms = 1000 };
  g_ptr_array_add (tracks, spotifygtk_native_track_copy (&old));
  g_ptr_array_add (tracks, spotifygtk_native_track_copy (&old));
  SpotifyGtkCardSpec provisional[] = {
    { .uri = "spotify:album:provisional-a", .title = "Provisional A" },
    { .uri = "spotify:album:provisional-b", .title = "Provisional B" },
  };
  if (kind == 0) spotifygtk_album_grid_set_cards (SPOTIFYGTK_ALBUM_GRID (body), provisional, 2);
  else spotifygtk_track_list_set_native_tracks (SPOTIFYGTK_TRACK_LIST (body), tracks);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *view = find_type (body, kind == 0 ? GTK_TYPE_GRID_VIEW : GTK_TYPE_LIST_VIEW);
  if (kind == 0)
    gtk_grid_view_set_max_columns (GTK_GRID_VIEW (view), 1);
  GtkScrolledWindow *scroller = GTK_SCROLLED_WINDOW (find_type (body, GTK_TYPE_SCROLLED_WINDOW));
  GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (scroller);
  gtk_widget_grab_focus (view);
  if (kind == 0) gtk_grid_view_scroll_to (GTK_GRID_VIEW (view), 1, GTK_LIST_SCROLL_FOCUS, NULL);
  else gtk_list_view_scroll_to (GTK_LIST_VIEW (view), kind == 2 ? 2 : 1, GTK_LIST_SCROLL_FOCUS, NULL);
  settle ();
  /* A viewport resize with a short provisional model re-evaluates its anchor
   * against the padded, non-scrolling page. Reproduce that native adjustment
   * notification before the asynchronous collection replaces those rows. */
  g_signal_emit_by_name (adjustment, "value-changed");
  settle ();
  g_autofree SpotifyGtkCardSpec *cards = g_new0 (SpotifyGtkCardSpec, 449);
  g_autoptr(GPtrArray) uris = g_ptr_array_new_with_free_func (g_free);
  g_ptr_array_set_size (tracks, 0);
  for (guint i = 0; i < 449; i++) {
    gchar *uri = g_strdup_printf (kind == 0 ? "spotify:album:fixture-%u" : "local:track:fixture-%u", i);
    g_ptr_array_add (uris, uri);
    cards[i] = (SpotifyGtkCardSpec) { .uri = uri, .title = "Loaded album" };
    SpotifyNativeTrack track = { .uri = uri, .name = "Loaded track", .duration_ms = 180000 };
    g_ptr_array_add (tracks, spotifygtk_native_track_copy (&track));
  }
  if (kind == 0) spotifygtk_album_grid_set_cards (SPOTIFYGTK_ALBUM_GRID (body), cards, 449);
  else spotifygtk_track_list_set_native_tracks (SPOTIFYGTK_TRACK_LIST (body), tracks);
  settle ();
  g_test_message ("initial collection position=%.0f", gtk_adjustment_get_value (adjustment));
  g_assert_cmpfloat (gtk_adjustment_get_value (adjustment), <=, 1);
  if (kind == 0) {
    gtk_grid_view_scroll_to (GTK_GRID_VIEW (view), 200, GTK_LIST_SCROLL_FOCUS, NULL);
    settle ();
    double before = gtk_adjustment_get_value (adjustment);
    g_assert_cmpfloat (before, >, 1);
    GtkSelectionModel *model = gtk_grid_view_get_model (GTK_GRID_VIEW (view));
    g_autoptr(GObject) item = g_list_model_get_item (G_LIST_MODEL (model), 200);
    cards[200].title = "Updated metadata";
    gtk_widget_grab_focus (entry);
    spotifygtk_album_grid_set_cards (SPOTIFYGTK_ALBUM_GRID (body), cards, 449);
    settle ();
    g_autoptr(GObject) same = g_list_model_get_item (G_LIST_MODEL (model), 200);
    g_assert_true (same == item);
    g_assert_cmpfloat (fabs (gtk_adjustment_get_value (adjustment) - before), <=, 1);
    GtkWidget *focus = gtk_root_get_focus (GTK_ROOT (window));
    g_assert_true (focus == entry || gtk_widget_is_ancestor (focus, entry));
  }
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_fractional_presentation_coverage (void)
{
  const guint scales[] = { 75, 90, 130, 150 };
  for (guint i = 0; i < G_N_ELEMENTS (scales); i++) {
    spotifygtk_settings_set_ui_scale (spotifygtk_settings_get_default (), scales[i], TRUE);
    GtkWidget *window = gtk_window_new ();
    gtk_window_set_default_size (GTK_WINDOW (window), 601, 403);
    GtkWidget *content = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *wrapper = spotifygtk_presentation_wrap (content);
    gtk_window_set_child (GTK_WINDOW (window), wrapper);
    gtk_window_present (GTK_WINDOW (window));
    settle ();
    graphene_rect_t area = bounds (content, window);
    g_assert_cmpfloat (area.origin.x + area.size.width, >=, gtk_widget_get_width (window));
    g_assert_cmpfloat (area.origin.y + area.size.height, >=, gtk_widget_get_height (window));
    for (GtkWidget *child = gtk_widget_get_first_child (wrapper); child;
         child = gtk_widget_get_next_sibling (child))
      if (GTK_IS_SCROLLBAR (child))
        g_assert_false (gtk_widget_get_visible (child));
    gtk_window_destroy (GTK_WINDOW (window));
  }
  spotifygtk_settings_set_ui_scale (spotifygtk_settings_get_default (), 0, FALSE);
}

static void
test_startup_logo (void)
{
  SpotifyGtkNativeWindow *s = spotifygtk_native_window_new (NULL);
  GtkWidget *window = GTK_WIDGET (s);
  GtkWidget *logo = find_type (s->login_gate, GTK_TYPE_IMAGE);
  g_assert_nonnull (logo);
  const SpotifyGtkTheme themes[] = { SPOTIFYGTK_THEME_LIGHT, SPOTIFYGTK_THEME_DARK,
                                     SPOTIFYGTK_THEME_MILK, SPOTIFYGTK_THEME_DARK_PLUS };
  const char *names[] = { "white", "dark", "milk", "dark-plus" };
  gtk_widget_set_visible (s->login_gate, FALSE);
  gtk_window_present (GTK_WINDOW (window));
  for (guint i = 0; i < G_N_ELEMENTS (themes); i++) {
    apply_theme (themes[i]);
    gtk_window_set_default_size (GTK_WINDOW (window), (i % 2) ? 784 : 1280, 820);
    spotifygtk_native_window_show_login_gate (s, (i % 2) ? "Signing in…" : NULL);
    settle ();
    g_assert_true (gtk_widget_get_mapped (logo));
    GdkPaintable *art = gtk_image_get_paintable (GTK_IMAGE (logo));
    g_assert_nonnull (art);
    g_assert_cmpint (gdk_paintable_get_intrinsic_width (art), ==, 512);
    g_assert_cmpint (gdk_paintable_get_intrinsic_height (art), ==, 512);
    g_assert_cmpint (gtk_widget_get_width (logo), ==, 160);
    g_assert_cmpint (gtk_widget_get_height (logo), ==, 160);
    g_autofree gchar *resource = NULL;
    g_object_get (logo, "resource", &resource, NULL);
    g_assert_cmpstr (resource, ==, "/com/github/spotifygtk/SpotifyNative/startup.png");
    g_autofree gchar *preview = g_strdup_printf ("startup-%s.png", names[i]);
    save_preview (window, preview);
    gtk_widget_set_visible (s->login_gate, FALSE);
    g_assert_cmpint (gtk_image_get_storage_type (GTK_IMAGE (logo)), ==, GTK_IMAGE_EMPTY);
  }
  gtk_window_destroy (GTK_WINDOW (s));
}

static void
test_startup_frame (void)
{
  SpotifyGtkNativeWindow *s = spotifygtk_native_window_new (NULL);
  GtkWidget *window = GTK_WIDGET (s);
  gboolean compositor_frame = FALSE;
#ifdef GDK_WINDOWING_WAYLAND
  compositor_frame = GDK_IS_WAYLAND_DISPLAY (gtk_widget_get_display (window)) &&
    spotifygtk_presentation_uses_compositor_frame (g_getenv ("XDG_CURRENT_DESKTOP"));
#endif
  /* The setting must be in place before the first Wayland configure. */
  g_assert_cmpint (gtk_window_get_decorated (GTK_WINDOW (s)), ==, !compositor_frame);
  gtk_window_present (GTK_WINDOW (s));
  settle ();
  GtkWidget *close = find_class (s->header_handle, "close");
  g_assert_nonnull (close);
  g_assert_true (gtk_widget_get_mapped (close));
  graphene_rect_t r = bounds (close, window);
  g_assert_cmpfloat (r.origin.x + r.size.width, <=, gtk_widget_get_width (window));
  if (compositor_frame) {
    GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (s));
    double x, y;
    gtk_native_get_surface_transform (GTK_NATIVE (s), &x, &y);
    g_assert_cmpfloat (x, ==, 0);
    g_assert_cmpfloat (y, ==, 0);
    g_assert_cmpint (gdk_surface_get_width (surface), ==, gtk_widget_get_width (window));
    g_assert_cmpint (gdk_surface_get_height (surface), ==, gtk_widget_get_height (window));
  }
  gtk_window_destroy (GTK_WINDOW (s));
}

static void
test_narrow_panes (void)
{
  SpotifyGtkNativeWindow *s = spotifygtk_native_window_new (NULL);
  GtkWidget *window = GTK_WIDGET (s);
  gtk_widget_set_visible (s->login_gate, FALSE);
  gtk_window_set_default_size (GTK_WINDOW (window), 858, 890);
  navigate_to_page (s, "home");
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  for (guint i = 0; i < 2; i++) {
    on_sidebar_collapse_toggled (NULL, s);
    settle ();
    g_assert_true (gtk_widget_get_mapped (GTK_WIDGET (s->sidebar)));
    g_assert_false (gtk_widget_get_mapped (GTK_WIDGET (s->now_playing_panel)));
    on_queue_clicked (NULL, s);
    settle ();
    g_assert_false (gtk_widget_get_mapped (GTK_WIDGET (s->sidebar)));
    g_assert_true (gtk_widget_get_mapped (GTK_WIDGET (s->now_playing_panel)));
    g_assert_cmpint (gtk_widget_get_width (s->presentation_base), ==, gtk_widget_get_width (window));
    graphene_rect_t panel = bounds (GTK_WIDGET (s->now_playing_panel), window);
    g_assert_cmpfloat_with_epsilon (panel.origin.x + panel.size.width, gtk_widget_get_width (window), 1);
    save_preview (window, "narrow-queue.png");
    gtk_window_set_default_size (GTK_WINDOW (window), 784, 890);
    settle ();
  }
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_zoom_breakpoints (void)
{
  const struct { guint scale; gint width; } cases[] = {
    { 130, 1280 }, { 75, 800 }, { 100, 1280 }
  };
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    spotifygtk_settings_set_ui_scale (spotifygtk_settings_get_default (), cases[i].scale, TRUE);
    SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
    g_autofree gchar *long_text = g_strnfill (512, 'W');
    spotifygtk_playback_bar_set_track (window->playback_bar, long_text, long_text);
    spotifygtk_now_playing_panel_set_track (window->now_playing_panel,
                                           long_text, long_text, long_text);
    gtk_window_set_default_size (GTK_WINDOW (window), cases[i].width, 752);
    gtk_widget_set_visible (window->login_gate, FALSE);
    navigate_to_page (window, "settings");
    gtk_window_present (GTK_WINDOW (window));
    /* Exercise reparenting back to native scale and into zoom again, not
     * only the initial layout of newly constructed windows. */
    for (guint pass = 0; pass < 3; pass++) {
      guint scale = pass == 1 ? 100 : cases[i].scale;
      spotifygtk_settings_set_ui_scale (spotifygtk_settings_get_default (), scale, TRUE);
      settle ();
      double logical_width = gtk_widget_get_width (GTK_WIDGET (window)) /
                             spotifygtk_presentation_scale (scale);
      g_assert_cmpint (gtk_widget_get_visible (GTK_WIDGET (window->sidebar)), ==,
                      logical_width > 1150);
      g_assert_cmpint (gtk_widget_get_visible (GTK_WIDGET (window->now_playing_panel)), ==,
                      logical_width > 1050);
      gint minimum;
      gtk_widget_measure (window->presentation_base, GTK_ORIENTATION_HORIZONTAL, -1,
                          &minimum, NULL, NULL, NULL);
      g_assert_cmpint (minimum, <=, (gint) ceil (logical_width));
    }
    gtk_window_destroy (GTK_WINDOW (window));
    settle ();
  }
  spotifygtk_settings_set_ui_scale (spotifygtk_settings_get_default (), 0, FALSE);
}

static void
test_zoom_focus_restoration (void)
{
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  spotifygtk_settings_set_ui_scale (settings, 130, TRUE);
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 601, 403);
  GtkWidget *target = gtk_button_new_with_label ("Large focus target");
  gtk_widget_set_size_request (target, 1200, 800);
  GtkWidget *wrapper = spotifygtk_presentation_wrap (target);
  gtk_window_set_child (GTK_WINDOW (window), wrapper);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkAdjustment *horizontal = NULL, *vertical = NULL;
  for (GtkWidget *child = gtk_widget_get_first_child (wrapper); child;
       child = gtk_widget_get_next_sibling (child)) {
    if (!GTK_IS_SCROLLBAR (child)) continue;
    GtkAdjustment *adjustment = gtk_scrollbar_get_adjustment (GTK_SCROLLBAR (child));
    if (gtk_orientable_get_orientation (GTK_ORIENTABLE (child)) == GTK_ORIENTATION_HORIZONTAL)
      horizontal = adjustment;
    else
      vertical = adjustment;
  }
  g_assert_nonnull (horizontal);
  g_assert_nonnull (vertical);
  gtk_adjustment_set_value (horizontal, 100);
  gtk_adjustment_set_value (vertical, 100);
  settle ();
  for (guint i = 0; i < 4; i++) {
    gtk_root_set_focus (GTK_ROOT (window), NULL);
    gtk_root_set_focus (GTK_ROOT (window), target);
    settle ();
    g_assert_cmpfloat (gtk_adjustment_get_value (horizontal), ==, 100);
    g_assert_cmpfloat (gtk_adjustment_get_value (vertical), ==, 100);
  }
  gtk_window_destroy (GTK_WINDOW (window));
  spotifygtk_settings_set_ui_scale (settings, 0, FALSE);
}

static void
test_pause_cancels_old_play_intent (void)
{
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  window->pending_pause_uri = g_strdup ("spotify:track:0000000000000000000001");
  window->pending_paused = FALSE;
  guint previous = window->transfer_generation;
  guint intent = window->play_intent_generation;
  on_pause_clicked (NULL, window);
  g_assert_cmpuint (window->transfer_generation, ==, previous + 1);
  g_assert_cmpuint (window->play_intent_generation, ==, intent + 1);
  g_assert_null (window->pending_pause_uri);
  g_assert_false (spotifygtk_player_service_is_active (window->player));
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_failed_handover (void)
{
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  SpotifyNativeTrack next = { .uri = "local:track:next", .name = "Next song",
    .artists = "Second artist", .album = "Second album", .duration_ms = 32000 };
  remember_display_track (window, &next);
  window->current_track_uri = g_strdup ("local:track:previous");
  window->last_position_ms = 73000;
  window->awaiting_uri = g_strdup (next.uri);
  g_test_expect_message (NULL, G_LOG_LEVEL_WARNING, "*Player error*");
  on_player_state_changed (window->player, SPOTIFYGTK_PLAYER_ERROR, "fixture", window);
  g_test_assert_expected_messages ();
  g_assert_null (window->awaiting_uri);
  g_assert_cmpstr (window->current_track_uri, ==, next.uri);
  g_assert_cmpint (window->last_position_ms, ==, 0);
  g_assert_cmpint (window->current_track_duration_ms, ==, next.duration_ms);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_connect_return (void)
{
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  SpotifyNativeTrack local = { .uri = "local:track:audible", .name = "Buffered song",
    .artists = "First artist", .album = "First album", .duration_ms = 180426 };
  SpotifyNativeTrack remote = { .uri = "spotify:track:remote", .name = "Remote song",
    .artists = "Other artist", .album = "Other album", .duration_ms = 231183 };
  remember_display_track (window, &local);
  remember_display_track (window, &remote);
  window->current_track_uri = g_strdup (local.uri);
  window->current_track_duration_ms = local.duration_ms;
  window->last_position_ms = 1000;
  window->awaiting_uri = g_strdup (remote.uri);
  g_object_set_data (G_OBJECT (window->player), "fixture-audible", local.uri);
  enter_remote_playback (window);
  g_free (window->current_track_uri);
  window->current_track_uri = g_strdup (remote.uri);
  window->last_position_ms = 188477;
  window->current_track_duration_ms = remote.duration_ms;
  show_now_playing (window, &remote);
  enter_remote_playback (window);
  window->remote_metadata = g_cancellable_new ();
  g_autoptr(GCancellable) lookup = g_object_ref (window->remote_metadata);
  guint generation = window->remote_metadata_generation;
  restore_local_playback (window);
  g_assert_false (window->remote_mode);
  g_assert_true (g_cancellable_is_cancelled (lookup));
  g_assert_cmpuint (window->remote_metadata_generation, >, generation);
  g_assert_cmpstr (window->current_track_uri, ==, local.uri);
  g_assert_cmpstr (window->awaiting_uri, ==, remote.uri);
  g_assert_cmpint (window->last_position_ms, ==, 25885);
  g_assert_cmpint (window->current_track_duration_ms, ==, local.duration_ms);
  g_assert_cmpstr (gtk_window_get_title (GTK_WINDOW (window)), ==, local.name);
  g_assert_nonnull (find_label (GTK_WIDGET (window->playback_bar), local.name));
  g_assert_nonnull (find_label (GTK_WIDGET (window->now_playing_panel), local.name));
  g_autoptr(GVariant) metadata = g_variant_ref_sink (mpris_metadata (window));
  const gchar *title, *album;
  gint64 length;
  g_assert_true (g_variant_lookup (metadata, "xesam:title", "&s", &title));
  g_assert_true (g_variant_lookup (metadata, "xesam:album", "&s", &album));
  g_assert_true (g_variant_lookup (metadata, "mpris:length", "x", &length));
  g_assert_cmpstr (title, ==, local.name);
  g_assert_cmpstr (album, ==, local.album);
  g_assert_cmpint (length, ==, local.duration_ms * 1000);
  on_seek_requested (NULL, 188477, window);
  g_assert_cmpint (window->last_position_ms, ==, local.duration_ms - 1);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_restore_playback_bookmark (void)
{
  g_autofree gchar *path = playback_bookmark_path ();
  g_autofree gchar *dir = g_path_get_dirname (path);
  g_assert_cmpint (g_mkdir_with_parents (dir, 0700), ==, 0);
  g_assert_true (g_file_set_contents (path,
    "[Playback]\naccount=fixture-account\nuri=spotify:track:0000000000000000000001\n"
    "title=Saved song\nduration-ms=180000\nposition-ms=73457\n", -1, NULL));
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  restore_playback_bookmark (window, "other-account");
  g_assert_null (window->current_track_uri);
  restore_playback_bookmark (window, "fixture-account");
  g_assert_cmpstr (window->current_track_uri, ==, "spotify:track:0000000000000000000001");
  g_assert_cmpint (window->last_position_ms, ==, 73457);
  g_assert_true (window->resume_pending);
  g_assert_false (spotifygtk_player_service_is_active (window->player));
  g_assert_cmpstr (mpris_playback_status (window), ==, "Paused");
  enter_remote_playback (window);
  g_clear_pointer (&window->current_track_uri, g_free);
  window->last_position_ms = 0;
  restore_local_playback (window);
  g_assert_cmpstr (window->current_track_uri, ==, "spotify:track:0000000000000000000001");
  g_assert_cmpint (window->last_position_ms, ==, 73457);
  g_assert_true (window->resume_pending);
  gtk_window_destroy (GTK_WINDOW (window));
  g_assert_cmpint (g_unlink (path), ==, 0);
}

static void
count_library_header_requests (GtkRevealer *header, GParamSpec *property, guint *requests)
{
  (*requests)++;
  g_test_message ("Header request %u: %s", *requests,
                  gtk_revealer_get_reveal_child (header) ? "show" : "hide");
  (void) property;
}

static void
library_scrollbar_request (GtkScrolledWindow *scroller, double target)
{
  GtkWidget *range = gtk_widget_get_first_child (gtk_scrolled_window_get_vscrollbar (scroller));
  g_assert_true (GTK_IS_RANGE (range));
  gboolean handled = FALSE;
  g_signal_emit_by_name (range, "change-value", GTK_SCROLL_JUMP, target, &handled);
}

static void
test_library_header_layout_feedback (void)
{
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1000, 720);
  SpotifyGtkLibraryPage *page = spotifygtk_library_page_new ();
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (page));
  SpotifyGtkAlbumGrid *grid = spotifygtk_library_page_get_album_grid (page);
  GtkScrolledWindow *scroller = spotifygtk_album_grid_get_scroller (grid);
  GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment (scroller);
  GtkRevealer *header = GTK_REVEALER (find_type (GTK_WIDGET (page), GTK_TYPE_REVEALER));
  guint requests = 0;
  g_signal_connect (header, "notify::reveal-child", G_CALLBACK (count_library_header_requests), &requests);
  SpotifyGtkCardSpec cards[80] = {0};
  g_autoptr(GPtrArray) uris = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; i < G_N_ELEMENTS (cards); i++) {
    gchar *uri = g_strdup_printf ("spotify:album:%022u", i);
    g_ptr_array_add (uris, uri);
    cards[i].uri = uri;
    cards[i].title = "Fixture album";
  }
  spotifygtk_album_grid_set_cards (grid, cards, G_N_ELEMENTS (cards));
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", TRUE, NULL);
  gtk_window_present (GTK_WINDOW (window));
  settle ();

  library_scrollbar_request (scroller, 95);
  g_assert_false (gtk_revealer_get_reveal_child (header));
  gtk_adjustment_configure (adj, 5, 0, 500, 10, 100, 490);
  settle ();
  g_assert_false (gtk_revealer_get_child_revealed (header));
  g_assert_cmpuint (requests, ==, 1);

  gtk_adjustment_configure (adj, 100, 0, 3000, 10, 100, 600);
  library_scrollbar_request (scroller, 0);
  g_assert_true (gtk_revealer_get_reveal_child (header));
  for (guint i = 0; i < 3; i++) {
    gtk_adjustment_set_value (adj, 0);
    library_scrollbar_request (scroller, 130);
    gtk_adjustment_set_value (adj, 100);
    library_scrollbar_request (scroller, 0);
  }
  settle ();
  g_assert_true (gtk_revealer_get_child_revealed (header));
  g_assert_cmpuint (requests, ==, 8);

  gtk_adjustment_set_value (adj, 0);
  library_scrollbar_request (scroller, 100);
  gtk_window_set_default_size (GTK_WINDOW (window), 860, 800);
  spotifygtk_album_grid_set_cards (grid, cards, 28);
  settle ();
  g_assert_false (gtk_revealer_get_child_revealed (header));
  g_assert_cmpuint (requests, ==, 9);
  const gchar *views[] = { "Albums", "Playlists", "Artists", "Local Files" };
  for (guint i = 0; i < G_N_ELEMENTS (views); i++) {
    GtkWidget *button = button_for (GTK_WIDGET (page), views[i]);
    g_signal_emit_by_name (button, "clicked");
    settle ();
    g_assert_true (gtk_revealer_get_child_revealed (header));
  }
  g_assert_cmpuint (requests, ==, 10);
  gtk_window_destroy (GTK_WINDOW (window));
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", FALSE, NULL);
}

static GtkWidget *
setting_control (GtkWidget *page, const gchar *name)
{
  GtkWidget *label = find_label (page, name);
  g_assert_nonnull (label);
  GtkWidget *row = gtk_widget_get_parent (gtk_widget_get_parent (label));
  return gtk_widget_get_last_child (row);
}

/* Check the actual widget trees, including GTK-owned dropdown scrollers.
 * A newly introduced bare scroller should fail this test even when closed. */
static guint
check_scrollers (GtkWidget *widget)
{
  guint count = 0;
  if (GTK_IS_SCROLLED_WINDOW (widget)) {
    g_assert_nonnull (g_object_get_data (G_OBJECT (widget), "spotifygtk-smooth-scroll"));
    count++;
  }
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child;
       child = gtk_widget_get_next_sibling (child))
    count += check_scrollers (child);
  return count;
}

static void
test_dialog_scrolling (void)
{
  GtkWidget *window = adw_application_window_new (NULL);
  gtk_window_set_default_size (GTK_WINDOW (window), 960, 720);
  spotifygtk_dialog_host_bind (ADW_APPLICATION_WINDOW (window));
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (window), box);
  GtkWidget *manager = spotifygtk_shortcuts_manager_new ();
  gtk_box_append (GTK_BOX (box), manager);
  SpotifyGtkPlaybackBar *bar = spotifygtk_playback_bar_new ();
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (bar));
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  g_signal_emit_by_name (button_for (manager, "Edit"), "clicked");
  settle ();
  AdwDialog *dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window));
  g_assert_nonnull (dialog);
  g_assert_cmpuint (check_scrollers (adw_dialog_get_child (dialog)), >, 0);
  adw_dialog_force_close (dialog);
  settle ();
  spotifygtk_playback_bar_set_connect_enabled (bar, TRUE);
  spotifygtk_playback_bar_open_connect_dialog (bar);
  settle ();
  dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window));
  g_assert_nonnull (dialog);
  g_assert_cmpuint (check_scrollers (adw_dialog_get_child (dialog)), >, 0);
  adw_dialog_force_close (dialog);
  settle ();
  gtk_window_destroy (GTK_WINDOW (window));
  g_autoptr(SpotifyGtkNowPlayingPanel) panel = g_object_ref_sink (spotifygtk_now_playing_panel_new ());
  g_assert_cmpuint (check_scrollers (GTK_WIDGET (panel)), >=, 4);
}

static void
test_overhaul_settings (void)
{
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1000, 760);
  GtkWidget *page = GTK_WIDGET (spotifygtk_settings_page_new ());
  gtk_window_set_child (GTK_WINDOW (window), page);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  g_assert_cmpuint (check_scrollers (page), >, 1);
  GtkWidget *quality = setting_control (page, "Streaming quality");
  g_assert_cmpuint (check_scrollers (quality), >, 0);
  gtk_drop_down_set_selected (GTK_DROP_DOWN (quality), 0);
  g_assert_cmpuint (spotifygtk_settings_get_audio_options (settings)->quality,
                    ==, 96);
  GtkWidget *preamp = setting_control (page, "Preamp");
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (preamp), -6);
  g_assert_cmpfloat (
      spotifygtk_settings_get_audio_options (settings)->preamp_db, ==, -6);
  GtkWidget *mode = setting_control (page, "Search relevance");
  gtk_drop_down_set_selected (GTK_DROP_DOWN (mode), 2);
  g_assert_cmpuint (spotifygtk_settings_get_search_mode (settings), ==,
                    SPOTIFYGTK_SEARCH_STRICT);
  GtkWidget *scroller
      = gtk_widget_get_ancestor (quality, GTK_TYPE_SCROLLED_WINDOW);
  g_assert_nonnull (scroller);
  GtkAdjustment *adjustment
      = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scroller));
  graphene_rect_t quality_bounds = bounds (quality, window);
  gtk_adjustment_set_value (adjustment, gtk_adjustment_get_value (adjustment)
                                            + quality_bounds.origin.y - 70);
  settle ();
  apply_theme (SPOTIFYGTK_THEME_LIGHT);
  settle ();
  save_preview (window, "overhaul-settings-light.png");
  apply_theme (SPOTIFYGTK_THEME_DARK_PLUS);
  settle ();
  save_preview (window, "overhaul-settings-dark.png");
  gtk_window_set_default_size (GTK_WINDOW (window), 800, 760);
  settle ();
  save_preview (window, "overhaul-settings-narrow.png");

  SpotifyAudioOptions defaults = SPOTIFY_AUDIO_OPTIONS_DEFAULT;
  spotifygtk_settings_set_audio_options (settings, &defaults);
  spotifygtk_settings_set_search_mode (settings, SPOTIFYGTK_SEARCH_STANDARD);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_about_card (void)
{
  GtkWidget *window = gtk_window_new ();
  GtkWidget *page = GTK_WIDGET (spotifygtk_settings_page_new ());
  gtk_window_set_child (GTK_WINDOW (window), page);
  gtk_window_set_default_size (GTK_WINDOW (window), 784, 760);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkWidget *version = find_label (page, "SpotifyGTK " APP_VERSION);
  g_assert_nonnull (version);
  GtkWidget *scroller = gtk_widget_get_ancestor (version, GTK_TYPE_SCROLLED_WINDOW);
  GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scroller));
  GtkWidget *about = gtk_widget_get_parent (gtk_widget_get_parent (version));
  GtkWidget *logo = find_type (about, GTK_TYPE_IMAGE);
  GtkWidget *repo = find_type (about, GTK_TYPE_LINK_BUTTON);
  g_assert_nonnull (logo);
  g_assert_nonnull (repo);
  g_assert_cmpint (gtk_image_get_pixel_size (GTK_IMAGE (logo)), ==, 112);
  g_autofree gchar *logo_path = NULL;
  g_object_get (logo, "resource", &logo_path, NULL);
  g_assert_cmpstr (logo_path, ==, "/com/github/spotifygtk/SpotifyNative/startup.png");
  for (guint i = 0; i < 2; i++) {
    apply_theme (i ? SPOTIFYGTK_THEME_LIGHT : SPOTIFYGTK_THEME_DARK_PLUS);
    gtk_window_set_default_size (GTK_WINDOW (window), i ? 1280 : 784, 760);
    settle ();
    gtk_adjustment_set_value (adjustment, gtk_adjustment_get_upper (adjustment));
    settle ();
    graphene_rect_t icon = bounds (logo, window);
    graphene_rect_t text = bounds (version, window);
    graphene_rect_t link = bounds (repo, window);
    g_assert_cmpfloat (icon.origin.x + icon.size.width, <=, text.origin.x);
    g_assert_cmpfloat (text.origin.x + text.size.width, <=, link.origin.x);
    g_assert_cmpfloat (link.origin.x + link.size.width, <=, gtk_widget_get_width (window));
    save_preview (window, i ? "about-light.png" : "about-dark.png");
  }
  apply_theme (SPOTIFYGTK_THEME_DARK_PLUS);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_filter_manager (void)
{
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  g_assert_true (g_signal_has_handler_pending (
      window->collection_sync,
      g_signal_lookup ("authentication-required", SPOTIFYGTK_TYPE_COLLECTION_SYNC),
      0, TRUE));
  gtk_widget_set_visible (window->login_gate, FALSE);
  gtk_window_present (GTK_WINDOW (window));
  SpotifyGtkContentFilter *filter = spotifygtk_content_filter_get_default ();
  spotifygtk_content_filter_manage (filter, window);
  settle ();
  AdwDialog *dialog = adw_application_window_get_visible_dialog (
      ADW_APPLICATION_WINDOW (window));
  g_assert_nonnull (dialog);
  g_assert_cmpuint (check_scrollers (adw_dialog_get_child (dialog)), >, 0);
  GtkWidget *editor = find_type (GTK_WIDGET (dialog), GTK_TYPE_TEXT_VIEW);
  g_assert_nonnull (editor);
  g_assert_true (gtk_widget_get_sensitive (editor));
  GtkWidget *label = find_label (GTK_WIDGET (dialog), "Save personal rules");
  GtkWidget *save = gtk_widget_get_ancestor (label, GTK_TYPE_BUTTON);
  g_assert_nonnull (save);
  const gchar *rules = "! SpotifyGTK Filter List 1\ntrack:0000000000000000000001\n";
  gtk_text_buffer_set_text (gtk_text_view_get_buffer (GTK_TEXT_VIEW (editor)), rules, -1);
  g_signal_emit_by_name (save, "clicked");
  settle ();
  g_assert_true (gtk_widget_get_sensitive (save));
  SpotifyNativeTrack track = { .uri = "spotify:track:0000000000000000000001" };
  g_assert_true (spotifygtk_content_filter_blocked (
      filter, &track, SPOTIFYGTK_FILTER_SEARCH, NULL, NULL));
  g_autofree gchar *path = g_build_filename (g_get_user_config_dir (),
      "spotify-native", "filters", "personal.txt", NULL);
  g_autofree gchar *saved = NULL;
  g_assert_true (g_file_get_contents (path, &saved, NULL, NULL));
  g_assert_cmpstr (saved, ==, rules);
  gtk_text_buffer_set_text (gtk_text_view_get_buffer (GTK_TEXT_VIEW (editor)),
                            "! SpotifyGTK Filter List 1\n", -1);
  g_signal_emit_by_name (save, "clicked");
  settle ();
  g_assert_false (spotifygtk_content_filter_blocked (
      filter, &track, SPOTIFYGTK_FILTER_SEARCH, NULL, NULL));
  adw_dialog_close (dialog);
  gtk_window_destroy (GTK_WINDOW (window));
}
static void
test_search_shelf_replacement (void)
{
  GtkWidget *window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (window), 1050, 420);
  SpotifyGtkAlbumGrid *grid = spotifygtk_album_grid_new_shelf ();
  spotifygtk_album_grid_set_full_card_shelf (grid, TRUE);
  spotifygtk_album_grid_set_free_shelf_scroll (grid, TRUE);
  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (grid));
  SpotifyGtkCardSpec cards[80] = { 0 };
  g_autoptr (GPtrArray) uris = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; i < G_N_ELEMENTS (cards); i++)
    {
      gchar *uri = g_strdup_printf ("spotify:album:%022u", i);
      g_ptr_array_add (uris, uri);
      cards[i] = (SpotifyGtkCardSpec){ .uri = uri, .title = "Album fixture" };
    }
  spotifygtk_album_grid_set_cards (grid, cards, 50);
  gtk_window_present (GTK_WINDOW (window));
  settle ();
  GtkAdjustment *adjustment = gtk_scrolled_window_get_hadjustment (
      spotifygtk_album_grid_get_scroller (grid));
  gtk_adjustment_set_value (adjustment, 1500);
  settle ();
  double before = gtk_adjustment_get_value (adjustment);
  spotifygtk_album_grid_set_cards (grid, cards, 80);
  settle ();
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (adjustment),
                                  before, 1);
  spotifygtk_album_grid_set_cards (grid, cards + 20, 60);
  spotifygtk_album_grid_reset_shelf (grid);
  settle ();
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (adjustment), 0, 1);
  spotifygtk_album_grid_resolve_card (grid, cards[20].uri, "Delayed metadata",
                                      "Artist", NULL);
  gtk_window_set_default_size (GTK_WINDOW (window), 800, 420);
  settle ();
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (adjustment), 0, 1);
  gtk_window_destroy (GTK_WINDOW (window));
}
static void
metadata_navigation_benchmark (void)
{
  if (!g_getenv ("SPOTIFYGTK_MEMORY_BENCH"))
    {
      g_test_skip ("Opt-in performance workload");
      return;
    }
  SpotifyGtkSettings *settings = spotifygtk_settings_get_default ();
  spotifygtk_settings_set_media_mode (settings, SPOTIFYGTK_MEDIA_NONE);
  SpotifyGtkNativeWindow *window = spotifygtk_native_window_new (NULL);
  gtk_window_set_default_size (GTK_WINDOW (window), 1100, 760);
  gtk_widget_set_visible (window->login_gate, FALSE);
  gtk_window_present (GTK_WINDOW (window));
  g_autoptr (GPtrArray) tracks = g_ptr_array_new_with_free_func (
      (GDestroyNotify)spotifygtk_native_track_free);
  for (guint i = 0; i < 5000; i++)
    {
      g_autofree gchar *uri = g_strdup_printf ("spotify:track:%022u", i);
      g_autofree gchar *name = g_strdup_printf ("Metadata fixture %u", i);
      g_autofree gchar *album = g_strdup_printf ("Album %u", i % 250);
      SpotifyNativeTrack record = { .uri = uri,
                                    .name = name,
                                    .album = album,
                                    .artists = "Fixture artist",
                                    .duration_ms = 180000 };
      g_ptr_array_add (tracks, spotifygtk_native_track_copy (&record));
    }
  for (guint i = 0; i < window->track_lists->len; i++)
    spotifygtk_track_list_set_native_tracks (window->track_lists->pdata[i],
                                             tracks);
  const gchar *pages[] = { "liked", "search", "library", "settings", "home" };
  for (guint cycle = 0; cycle < 10; cycle++)
    for (guint i = 0; i < G_N_ELEMENTS (pages); i++)
      {
        spotifygtk_page_stack_show (window->page_stack, pages[i]);
        gint64 end = g_get_monotonic_time () + 40000;
        while (g_get_monotonic_time () < end)
          {
            while (g_main_context_iteration (NULL, FALSE))
              ;
            g_usleep (1000);
          }
      }
  settle ();
  g_autofree gchar *rollup = NULL;
  if (g_file_get_contents ("/proc/self/smaps_rollup", &rollup, NULL, NULL))
    {
      g_auto (GStrv) lines = g_strsplit (rollup, "\n", -1);
      for (guint i = 0; lines[i]; i++)
        if (g_str_has_prefix (lines[i], "Rss:")
            || g_str_has_prefix (lines[i], "Pss:")
            || g_str_has_prefix (lines[i], "Private_Dirty:")
            || g_str_has_prefix (lines[i], "SwapPss:"))
          g_print ("BENCH %s\n", lines[i]);
    }
  gtk_window_destroy (GTK_WINDOW (window));
}
int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_autofree gchar *isolated = g_dir_make_tmp ("spotifygtk-ui-test-XXXXXX", NULL);
  g_assert_nonnull (isolated);
  g_setenv ("XDG_CONFIG_HOME", isolated, TRUE);
  g_setenv ("XDG_DATA_HOME", isolated, TRUE);
  g_setenv ("XDG_CACHE_HOME", isolated, TRUE);
  g_setenv ("XDG_STATE_HOME", isolated, TRUE);
  if (!gtk_init_check ()) return 77;
#if GTK_CHECK_VERSION(4, 24, 0)
  g_object_set (gtk_settings_get_default (), "gtk-interface-color-scheme",
                 GTK_INTERFACE_COLOR_SCHEME_DEFAULT, NULL);
#else
  g_object_set (gtk_settings_get_default (), "gtk-application-prefer-dark-theme", FALSE, NULL);
#endif
  adw_init ();
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", FALSE, NULL);
  apply_theme (SPOTIFYGTK_THEME_DARK_PLUS);
  g_test_add_func ("/ui/transport/flat", test_flat_transport);
  g_test_add_func ("/ui/feedback/icons", test_symbolic_icons);
  g_test_add_func ("/ui/feedback/append", test_uncertain_append);
  g_test_add_func ("/ui/feedback/notices", test_notices);
  g_test_add_func ("/ui/scroll/dialogs", test_dialog_scrolling);
  g_test_add_func ("/ui/overhaul/settings", test_overhaul_settings);
  g_test_add_func ("/ui/settings/about", test_about_card);
  g_test_add_func ("/ui/overhaul/filter-manager", test_filter_manager);
  g_test_add_func ("/ui/performance/metadata-navigation",
                   metadata_navigation_benchmark);
  g_test_add_func ("/ui/playback/restore-bookmark", test_restore_playback_bookmark);
  g_test_add_func ("/ui/playback/connect-return", test_connect_return);
  g_test_add_func ("/ui/playback/failed-handover", test_failed_handover);
  g_test_add_func ("/ui/playback/pause-cancels-old-intent", test_pause_cancels_old_play_intent);
  g_test_add_func ("/ui/presentation/fractional-coverage", test_fractional_presentation_coverage);
  g_test_add_func ("/ui/presentation/zoom-breakpoints", test_zoom_breakpoints);
  g_test_add_func ("/ui/presentation/focus-restoration", test_zoom_focus_restoration);
  g_test_add_data_func ("/ui/load-position/library", GUINT_TO_POINTER (0), test_collection_replacement_anchor);
  g_test_add_data_func ("/ui/load-position/liked", GUINT_TO_POINTER (1), test_collection_replacement_anchor);
  g_test_add_data_func ("/ui/load-position/search-header", GUINT_TO_POINTER (2), test_collection_replacement_anchor);
  g_test_add_func ("/ui/library/local-empty-and-create", test_library_local_empty_and_create_position);
  g_test_add_func ("/ui/search/shelf-replacement",
                   test_search_shelf_replacement);
  g_test_add_func ("/ui/appearance/accent", test_accent_palette);
  g_test_add_func ("/ui/search/mixed", test_mixed_search);
  g_test_add_func ("/ui/search/shelf-clearance", test_search_shelf_clearance);
  g_test_add_func ("/ui/search/result-geometry", test_search_result_geometry);
  g_test_add_func ("/ui/liked/sort-alignment-resize", test_liked_sort_alignment);
  g_test_add_func ("/ui/liked/header-transparency-preserves-geometry", test_header_transparency_preserves_geometry);
  g_test_add_func ("/ui/liked/sort-recycled-allocation", test_liked_sort_stale_allocation);
  g_test_add_func ("/ui/now-playing/collapse-style", test_right_collapse_style);
  g_test_add_func ("/ui/dialog/theme-palettes", test_dialog_palette);
  g_test_add_func ("/ui/artwork/borderless-centered", test_artwork_overlay);
  g_test_add_func ("/ui/home/cached-shelves", test_home_shelves);
  g_test_add_func ("/ui/home/large-feed", test_home_large_feed);
  g_test_add_func ("/ui/home/dashboard-responsive", test_home_dashboard);
  g_test_add_func ("/ui/cards/shared-library-search-design", test_shared_card_design);
  g_test_add_func ("/ui/cards/playback-sync", test_card_playback_sync);
  g_test_add_func ("/ui/settings/account-actions", test_account_and_actions);
  g_test_add_func ("/ui/artist/follow-alignment", test_artist_follow_alignment);
  g_test_add_data_func ("/ui/artist/glass-boundary", GUINT_TO_POINTER (0), test_artist_glass_boundary);
  g_test_add_data_func ("/ui/artist/glass-vulkan-boundary", GUINT_TO_POINTER (1), test_artist_glass_boundary);
  g_test_add_data_func ("/ui/home/responsive-shelf/75", GUINT_TO_POINTER (75), test_home_responsive_shelf);
  g_test_add_data_func ("/ui/home/responsive-shelf/100", GUINT_TO_POINTER (100), test_home_responsive_shelf);
  g_test_add_data_func ("/ui/home/responsive-shelf/125", GUINT_TO_POINTER (125), test_home_responsive_shelf);
  g_test_add_data_func ("/ui/home/responsive-shelf/150", GUINT_TO_POINTER (150), test_home_responsive_shelf);
  g_test_add_func ("/ui/liked/remove-anchor", test_liked_remove_preserves_anchor);
  g_test_add_func ("/ui/playback/saved-order", test_saved_playback_order);
  g_test_add_func ("/ui/liked/playback-snapshot", test_liked_playback_snapshot);
  g_test_add_func ("/ui/now-playing/queue-replacement", test_queue_replacement);
  g_test_add_func ("/ui/now-playing/queue-move", test_queue_move);
  g_test_add_func ("/ui/presentation/narrow-panes", test_narrow_panes);
  g_test_add_func ("/ui/presentation/startup-logo", test_startup_logo);
  g_test_add_func ("/ui/presentation/startup-frame", test_startup_frame);
  g_test_add_data_func ("/ui/reorder/light", GINT_TO_POINTER (880), test_playlist_drag);
  g_test_add_data_func ("/ui/reorder/dark", GINT_TO_POINTER (1300), test_playlist_drag);
  g_test_add_func ("/ui/tracks/duplicate-position", test_duplicate_track_position);
  g_test_add_func ("/ui/tracks/playing-model-replace", test_playing_survives_model_replace);
  g_test_add_func ("/ui/library/header-layout-feedback", test_library_header_layout_feedback);
  g_test_add_func ("/ui/library/playlist-filter", test_library_playlist_filter);
  g_test_add_func ("/ui/library/artist-filter", test_library_artist_filter);
  g_test_add_func ("/ui/library/song-filter", test_library_song_filter);
  g_test_add_func ("/ui/library/order-direction", test_library_order_and_direction);
  g_test_add_func ("/ui/context/title-fit", test_context_title_fit);
  g_test_add_func ("/ui/tracks/status-position", test_track_status_position);
  g_test_add_data_func ("/ui/playlists/picker-shared-create", GINT_TO_POINTER (1100),
                        test_playlist_picker_and_shared_create);
  g_test_add_data_func ("/ui/playlists/picker-narrow-light", GINT_TO_POINTER (850),
                        test_playlist_picker_and_shared_create);
  g_test_add_func ("/ui/playlists/owner-guard", test_playlist_owner_guard);
  g_test_add_func ("/ui/playlists/cached-picker", test_playlist_picker_cache);
  g_test_add_func ("/ui/playlists/add-refreshes-cached-contents", test_playlist_add_refreshes_cached_contents);
  g_test_add_func ("/ui/artist/release-order", test_artist_release_order);
  g_test_add_func ("/ui/artist/release-layout", test_artist_release_layout);
  g_test_add_data_func ("/ui/artist/large-discography", GUINT_TO_POINTER (14), test_artist_large_discography);
  g_test_add_data_func ("/ui/artist/dense-section-extents", GUINT_TO_POINTER (1), test_artist_large_discography);
  g_test_add_func ("/ui/tracks/retained-budget", test_track_list_retained_budget);
  g_test_add_func ("/ui/liked/mixed-dates", test_liked_mixed_dates);
  g_test_add_func ("/ui/playlist/overlay-delete-mapping", test_overlay_delete_mapping);
  g_test_add_func ("/ui/now-playing/navigation", test_panel_navigation);
  return g_test_run ();
}
