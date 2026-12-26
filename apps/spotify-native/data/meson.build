# Desktop integration for spotify-native.
#
# Without these the binary installs but the app does not exist as far as a
# desktop is concerned: no launcher entry, no icon, nothing for a software
# centre to describe. Both the deb and the AppImage need all three, so they
# live here rather than in either packaging script.

desktop_file = configure_file(
  input:  'com.github.spotifygtk.SpotifyNative.desktop.in',
  output: 'com.github.spotifygtk.SpotifyNative.desktop',
  configuration: conf,
)
install_data(desktop_file,
  install_dir: join_paths(get_option('datadir'), 'applications'))

install_data('com.github.spotifygtk.SpotifyNative.metainfo.xml',
  install_dir: join_paths(get_option('datadir'), 'metainfo'))

# Sleeve has simplified artwork at small sizes. Keep the scalable master
# for larger launchers and use the same raster sizes for Windows Explorer.
icon_dir = join_paths(get_option('datadir'), 'icons', 'hicolor')
app_icon = 'com.github.spotifygtk.SpotifyNative'
install_data(app_icon + '.svg', install_dir: join_paths(icon_dir, 'scalable', 'apps'))
icon_pngs = []
foreach size : ['16', '24', '32', '48', '64', '128', '256']
  icon_png = files('icons/' + size + '.png')
  icon_pngs += icon_png
  install_data(icon_png, rename: app_icon + '.png',
    install_dir: join_paths(icon_dir, size + 'x' + size, 'apps'))
endforeach
# The startup logo also serves large desktop launchers. ICO stops at 256.
install_data('icons/512.png', rename: app_icon + '.png',
  install_dir: join_paths(icon_dir, '512x512', 'apps'))
