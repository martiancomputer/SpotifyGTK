subdir('spotify')
subdir('audio')
subdir('ui')

runtime_sources = files('log_file.c')

executable('spotify-native-harness',
  'main.c',
  runtime_sources,
  spotify_proto_sources,
  audio_engine_sources,
  include_directories: [config_inc, include_directories('.')],
  dependencies: all_deps,
  # The GTK shell supervises this executable as its reliable first playback
  # bridge, so install it beside spotify-native as well as keeping it useful
  # from a development build directory.
  install: true,
)

if enable_gui
  spotify_connect_api_sources = files(
    '../../spotify-connect/src/auth.c',
    '../../spotify-connect/src/api.c',
  )
  spotify_connect_inc = include_directories('../../spotify-connect/src')

  app_resources = []
  if is_windows
    app_ico = custom_target('spotifygtk-icon',
      input: icon_pngs,
      output: 'spotifygtk.ico',
      command: [import('python').find_installation(), files('../data/pack-icon.py'), '@OUTPUT@', '@INPUT@'],
    )
    app_resources = import('windows').compile_resources('../data/spotifygtk.rc',
      depends: app_ico,
    )
  endif

  # Check for libadwaita
  adw_dep = dependency('libadwaita-1', version: '>= 1.4', required: false)

  if adw_dep.found()
    # New libadwaita UI - needs main.c for engine functions
    executable('spotify-native',
      app_resources + ui_sources + ['gui_main_adw.c', 'playback_probe.c', 'player_service.c', 'main.c'] + runtime_sources + spotify_connect_api_sources + spotify_proto_sources + audio_engine_sources,
      include_directories: [config_inc, include_directories('.'), spotify_connect_inc],
      dependencies: all_deps + [gtk4_dep, adw_dep],
      c_args: ['-DSPOTIFYGTK_ENGINE_LIBRARY'],
      win_subsystem: 'windows',
      install: true,
    )
  else
    # Fallback to basic GTK UI
    executable('spotify-native',
      app_resources + ui_resources + ['gui_main.c', 'player_service.c', 'main.c', 'ui/smooth_scroll.c', 'ui/settings.c'] + runtime_sources + spotify_connect_api_sources + spotify_proto_sources + audio_engine_sources,
      include_directories: [config_inc, include_directories('.'), spotify_connect_inc],
      dependencies: all_deps + [gtk4_dep],
      c_args: ['-DSPOTIFYGTK_ENGINE_LIBRARY'],
      win_subsystem: 'windows',
      install: true,
    )
  endif
endif
