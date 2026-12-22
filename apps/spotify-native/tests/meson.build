if get_option('tests')
  test_layout_policy = executable('test-layout-policy',
    'test_layout_policy.c',
    include_directories: [include_directories('../src')],
    dependencies: [glib_dep],
  )
  test('layout-policy', test_layout_policy, timeout: 10)
  test_track_item_lifetime = executable('test-track-item-lifetime',
    'test_track_item_lifetime.c', '../src/ui/track_item.c',
    include_directories: [include_directories('../src')],
    dependencies: [glib_dep, gio_dep, soup_dep, json_glib_dep],
  )
  test('track-item-lifetime', test_track_item_lifetime, timeout: 10)
  test_session_lifecycle = executable('test-session-lifecycle',
    'test_session_lifecycle.c', spotify_proto_support_sources, runtime_sources,
    include_directories: [config_inc, include_directories('../src')],
    dependencies: all_deps,
  )
  test('session-login-lifecycle', test_session_lifecycle, timeout: 15)
  test_collection_load = executable('test-collection-load',
    'test_collection_load.c', spotify_proto_support_sources, runtime_sources,
    include_directories: [config_inc, include_directories('../src')],
    dependencies: all_deps,
  )
  test('collection-load-lifecycle', test_collection_load, timeout: 15)
  test_lyrics_lookup = executable('test-lyrics-lookup',
    'test_lyrics_lookup.c', '../src/ui/lyrics_lookup.c',
    include_directories: [include_directories('../src')],
    dependencies: [glib_dep, json_glib_dep, m_dep],
  )
  test('lyrics-lookup', test_lyrics_lookup, timeout: 10)
  test_home_feed = executable('test-home-feed',
    'test_home_feed.c', '../src/spotify/home_feed.c', '../src/spotify/catalog_cache.c',
    include_directories: [include_directories('../src')],
    dependencies: [glib_dep, gio_dep, json_glib_dep],
  )
  test('home-feed', test_home_feed, timeout: 15)
  test_spclient_compression = executable('test-spclient-compression',
    'test_spclient_compression.c',
    '../src/spotify/protobuf_min.c', '../src/spotify/track_meta.c',
    '../src/log_file.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep, soup_dep, json_glib_dep] + (openssl_dep.found() ? [openssl_dep] : []),
  )
  test('spclient-response-compression', test_spclient_compression, timeout: 30)
  test_catalog_cache = executable('test-catalog-cache',
    'test_catalog_cache.c', '../src/spotify/catalog_cache.c',
    '../src/spotify/catalog_snapshot.c',
    include_directories: [include_directories('../src')],
    dependencies: [glib_dep, gio_dep, soup_dep, json_glib_dep],
  )
  test('catalog-cache', test_catalog_cache, timeout: 15)
  if enable_gui
    test_cover_cache = executable('test-cover-cache',
      'test_cover_cache.c', '../src/ui/settings.c',
      include_directories: [config_inc, include_directories('../src')],
      dependencies: all_deps + [gtk4_dep, adw_check],
    )
    test('artwork-disk-cache', test_cover_cache, timeout: 30)
    dialog_presentation_test_sources = files(
      '../src/ui/presentation_view.c', '../src/ui/settings.c', '../src/ui/smooth_scroll.c',
    )
    test_artwork_viewer = executable('test-artwork-viewer',
      'test_artwork_viewer.c', dialog_presentation_test_sources,
      include_directories: [config_inc, include_directories('../src')],
      dependencies: [gtk4_dep, adw_check, m_dep],
    )
    test('artwork-viewer', test_artwork_viewer, timeout: 15)
    test_ui_refinements = executable('test-ui-refinements',
      'test_ui_refinements.c', ui_component_sources,
      '../src/player_service.c', '../src/playback_probe.c', '../src/main.c',
      runtime_sources, spotify_connect_api_sources, spotify_proto_sources,
      audio_engine_sources,
      include_directories: [config_inc, include_directories('../src'), spotify_connect_inc],
      dependencies: all_deps + [gtk4_dep, adw_check],
      c_args: ['-DSPOTIFYGTK_ENGINE_LIBRARY'],
    )
    test('ui-refinements', test_ui_refinements, timeout: 180)
    test_pending_cards = executable('test-pending-cards',
      'test_pending_cards.c', '../src/ui/context_menu.c',
      '../src/ui/smooth_scroll.c', '../src/ui/settings.c', '../src/log_file.c',
      include_directories: [config_inc, include_directories('../src')],
      dependencies: [gtk4_dep, adw_check, gio_dep, soup_dep, json_glib_dep, m_dep],
    )
    test('pending-artist-playlist-cards', test_pending_cards, timeout: 10)
    test_playlist_create_dialog = executable('test-playlist-create-dialog',
      'test_playlist_create_dialog.c', dialog_presentation_test_sources,
      include_directories: [config_inc, include_directories('../src')],
      dependencies: [gtk4_dep, adw_check, m_dep],
    )
    test('playlist-create-wizard', test_playlist_create_dialog, timeout: 10)
    test_shuffle_toggle = executable('test-shuffle-toggle',
      'test_shuffle_toggle.c', '../src/ui/playback_bar.c', '../src/ui/smooth_scroll.c', '../src/ui/settings.c',
      include_directories: [config_inc, include_directories('../src')],
      dependencies: [gtk4_dep, adw_check, gio_dep, json_glib_dep, soup_dep, m_dep],
    )
    test('shuffle-toggle', test_shuffle_toggle, timeout: 10)
    test_track_row_pointer = executable('test-track-row-pointer',
      'test_track_row_pointer.c',
      include_directories: [config_inc, include_directories('../src')],
      dependencies: [gtk4_dep, adw_check, json_glib_dep, m_dep],
    )
    test('track-row-pointer-routing', test_track_row_pointer, timeout: 10)
    test_smooth_scroll = executable('test-smooth-scroll',
      'test_smooth_scroll.c', '../src/ui/settings.c',
      include_directories: [config_inc, include_directories('../src')],
      dependencies: [gtk4_dep, gio_dep, m_dep],
    )
    test('smooth-scroll-coordinates', test_smooth_scroll, timeout: 10)
    test_page_stack = executable('test-page-stack',
      'test_page_stack.c', '../src/ui/page_stack.c',
      include_directories: [include_directories('../src')],
      dependencies: [gtk4_dep],
    )
    test('page-stack-visibility', test_page_stack, timeout: 10)
  endif
  test_ap_framing = executable('test-ap-framing',
    'test_ap_framing.c',
    '../src/spotify/audio_key.c',
    '../src/spotify/apresolve.c', '../src/spotify/dh.c',
    '../src/spotify/handshake_crypto.c', '../src/spotify/protobuf_min.c',
    '../src/spotify/shannon.c', '../src/log_file.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: openssl_dep.found() ? [glib_dep, gio_dep, soup_dep, json_glib_dep, openssl_dep] : [glib_dep, gio_dep, soup_dep, json_glib_dep],
  )
  test('ap-packet-framing', test_ap_framing, timeout: 10)

  test_shannon = executable('test-shannon',
    'test_shannon.c',
    '../src/spotify/shannon.c',
    include_directories: [config_inc, include_directories('../src'), include_directories('../src/spotify')],
    dependencies: [glib_dep, gio_dep],
  )
  test('shannon-cipher', test_shannon)

  test_protobuf = executable('test-protobuf',
    'test_protobuf.c',
    '../src/spotify/protobuf_min.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep],
  )
  test('protobuf-wire-format', test_protobuf)

  test_connect_options = executable('test-connect-options',
    'test_connect_options.c',
    '../src/spotify/connect_options.c',
    '../src/spotify/protobuf_min.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep],
  )
  test('connect-shuffle-options', test_connect_options)

  test_settings = executable('test-settings',
    'test_settings.c',
    '../src/ui/settings.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep],
  )
  test('settings', test_settings)

  if enable_gui
    test_shortcuts = executable('test-shortcuts',
      'test_shortcuts.c', '../src/ui/shortcuts.c', '../src/ui/settings.c',
      '../src/ui/dialog_host.c', '../src/ui/presentation_view.c', '../src/ui/smooth_scroll.c',
      include_directories: [config_inc, include_directories('../src')],
      dependencies: [gtk4_dep, adw_check, gio_dep, m_dep],
    )
    test('shortcuts', test_shortcuts)
  endif

  test_presentation_policy = executable('test-presentation-policy',
    'test_presentation_policy.c',
    include_directories: [include_directories('../src')],
    dependencies: [glib_dep, m_dep],
  )
  test('presentation-policy', test_presentation_policy)

  if have_local_av
    test_local_catalog = executable('test-local-catalog',
      'test_local_catalog.c',
      '../src/ui/local_catalog.c',
      '../src/ui/settings.c',
      include_directories: [config_inc, include_directories('../src')],
      dependencies: [glib_dep, gio_dep, soup_dep, json_glib_dep,
                     avformat_dep, avcodec_dep,
                     avutil_dep, swresample_dep],
    )
    test('local-catalog', test_local_catalog)

    test_local_playback = executable('test-local-playback',
      'test_local_playback.c',
      '../src/audio/local_playback.c',
      include_directories: [config_inc, include_directories('../src')],
      dependencies: [glib_dep, gio_dep, avformat_dep, avcodec_dep,
                     avutil_dep, swresample_dep],
    )
    test('local-playback', test_local_playback)
  endif

  test_track_meta = executable('test-track-meta',
    'test_track_meta.c',
    '../src/spotify/protobuf_min.c',
    '../src/spotify/track_meta.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep],
  )
  test('track-display-metadata', test_track_meta)

  test_context_uri = executable('test-context-uri',
    'test_context_uri.c',
    '../src/spotify/spclient.c',
    '../src/spotify/protobuf_min.c',
    '../src/spotify/track_meta.c',
    '../src/log_file.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep, soup_dep, json_glib_dep],
  )
  test('context-uri-building', test_context_uri)

  test_apresolve = executable('test-apresolve',
    'test_apresolve.c',
    '../src/spotify/apresolve.c',
    '../src/log_file.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep, soup_dep, json_glib_dep],
  )
  test('apresolve-parsing', test_apresolve)

  test_dsp = executable('test-dsp',
    'test_dsp.c',
    '../src/audio/dsp.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, m_dep],
  )
  test('dsp-equaliser', test_dsp)

  test_collection = executable('test-collection',
    'test_collection.c',
    '../src/spotify/collection.c', '../src/spotify/playlist.c',
    '../src/spotify/protobuf_min.c',
    # The parser turns a raw 16-byte GID into a track URI, which is where the
    # base62 encoder lives.
    '../src/spotify/track_meta.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep],
  )
  test('collection-write-encoding', test_collection)

  test_local_favorites = executable('test-local-favorites',
    'test_local_favorites.c', '../src/ui/local_favorites.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep, json_glib_dep, soup_dep],
  )
  test('local-favorites', test_local_favorites)

  test_device_playlists = executable('test-device-playlists',
    'test_device_playlists.c', '../src/ui/device_playlists.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep, json_glib_dep, soup_dep],
  )
  test('device-playlists', test_device_playlists)

  test_resampler = executable('test-resampler',
    'test_resampler.c',
    '../src/audio/resampler.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, m_dep],
  )
  test('resampler', test_resampler)

  test_output_format = executable('test-output-format',
    'test_output_format.c',
    '../src/audio/output.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep],
  )
  test('output-format', test_output_format)

  test_login_encoding = executable('test-login-encoding',
    'test_login_encoding.c',
    '../src/spotify/protobuf_min.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep],
  )
  test('login-message-encoding', test_login_encoding)

  test_verbose_log = executable('test-verbose-log',
    'test_verbose_log.c',
    include_directories: include_directories('../src'),
    dependencies: [glib_dep, gio_dep, soup_dep],
    c_args: ['-DSPOTIFYGTK_VERBOSE'],
  )
  test('verbose-log', test_verbose_log)

  test_native_auth = executable('test-native-auth',
    'test_native_auth.c',
    '../src/spotify/native_auth.c',
    '../src/log_file.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep, soup_dep, json_glib_dep],
  )
  test('native-auth-constants', test_native_auth)

  recovery_vorbisenc = dependency('vorbisenc', required: false)
  test_streaming_auth = executable('test-streaming-auth',
    'test_streaming_auth.c',
    '../src/ui/settings.c', '../src/ui/local_catalog.c',
    spotify_proto_sources, audio_engine_sources, runtime_sources,
    include_directories: [config_inc, include_directories('../src')],
    dependencies: all_deps + (recovery_vorbisenc.found() ? [recovery_vorbisenc] : []),
    c_args: ['-DSPOTIFYGTK_TEST_VORBISENC=' + (recovery_vorbisenc.found() ? '1' : '0')],
  )
  test('streaming-auth-encoding', test_streaming_auth)

  test_dh = executable('test-dh',
    'test_dh.c',
    '../src/spotify/dh.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: openssl_dep.found() ? [glib_dep, gio_dep, openssl_dep] : [glib_dep, gio_dep],
  )
  if openssl_dep.found()
    test('dh-key-agreement', test_dh)
  else
    message('Skipping dh-key-agreement test -- built without OpenSSL, dh.c is a no-op')
  endif
endif

if get_option('tests')
  test_search_relevance = executable('test-search-relevance',
    'test_search_relevance.c', '../src/ui/search_relevance.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep, json_glib_dep],
  )
  test('search-relevance', test_search_relevance)

  test_collection_sync = executable('test-collection-sync',
    'test_collection_sync.c', '../src/ui/collection_sync.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep],
  )
  test('collection-sync', test_collection_sync)

  test_filter_rules = executable('test-filter-rules',
    'test_filter_rules.c', '../src/ui/filter_rules.c',
    include_directories: [config_inc, include_directories('../src')],
    dependencies: [glib_dep, gio_dep, json_glib_dep],
  )
  test('filter-rules', test_filter_rules, timeout: 30)

  if host_machine.system() == 'linux'
    test_crossfade = executable('test-crossfade',
      'test_crossfade.c', '../src/audio/resampler.c',
      include_directories: [config_inc, include_directories('../src')],
      c_args: ['-ffunction-sections', '-Wno-unused-parameter'],
      link_args: ['-Wl,--gc-sections'],
      dependencies: [glib_dep, gio_dep, m_dep],
    )
    test('crossfade', test_crossfade)
  endif

  if enable_gui and gtk4_dep.found()
    test_ui_trace = executable('test-ui-trace',
      'test_ui_trace.c',
      include_directories: include_directories('../src'),
      dependencies: [gtk4_dep, adw_check],
      c_args: ['-DSPOTIFYGTK_VERBOSE'],
    )
    test('ui-trace', test_ui_trace, timeout: 20)

    test_content_filter = executable('test-content-filter',
      'test_content_filter.c', '../src/ui/filter_rules.c', '../src/ui/dialog_host.c', dialog_presentation_test_sources,
      include_directories: [config_inc, include_directories('../src')],
      dependencies: [glib_dep, gio_dep, soup_dep, json_glib_dep, gtk4_dep, adw_check, m_dep],
      c_args: ['-Wno-unused-parameter'],
    )
    test('content-filter-subscriptions', test_content_filter, timeout: 15)
  endif

endif
