gnome = import('gnome')

# Keep app-owned symbols available in both installed and development builds.
# Symbolic SVG strokes are expanded to filled paths for GTK mask rendering.
action_resources = gnome.compile_resources(
  'spotifygtk-actions', 'actions.gresource.xml',
  source_dir: meson.current_source_dir(),
  c_name: 'spotifygtk_actions',
)
ui_resources = action_resources + gnome.compile_resources(
  'spotifygtk-ui-resources', 'icons.gresource.xml',
  source_dir: meson.current_source_dir(),
  c_name: 'spotifygtk_ui_resources',
)

# UI module for spotify-native - matching mockup design

ui_component_sources = ui_resources + files(
  'context_menu.c',
  'dialog_host.c',
  'artwork_viewer.c',
  'page_stack.c',
  'frame_stats.c',
  'ui_trace.c',
  'frame_policy.c',
  'presentation_view.c',
  'shortcuts.c',
  'sidebar.c',
  'playback_bar.c',
  'now_playing_panel.c',
  'lyrics_lookup.c',
  'settings.c',
  'settings_page.c',
  'cover_loader.c',
  'track_item.c',
  'track_row.c',
  'track_list.c',
  'eq_graph.c',
  'smooth_scroll.c',
  'album_grid.c',
  'home_page.c',
  'search_page.c',
  'search_relevance.c',
  'collection_sync.c',
  'content_filter.c',
  'filter_rules.c',
  'liked_songs_page.c',
  'library_page.c',
  'local_catalog.c',
  'local_favorites.c',
  'device_playlists.c',
  'playlist_create_dialog.c',
  'context_page.c',
  'artist_page.c',
)

ui_sources = ui_component_sources + files('window.c')
