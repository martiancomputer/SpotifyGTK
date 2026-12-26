# SpotifyGTK 2.0.0

Choose Blue or Orange in Settings → Interface → Accent color. The choice
applies across the app and is saved between launches. Now Playing indicators
remain green.

This release brings the white Sleeve app icon, broader Search results, improved
playlist editing, and fixes across playback, artwork, and window layout.

## Search and Library

- Search now includes artists and playlists, with an exact artist match first
  and the same artist cards used in Library.
- Playlist artwork supports Spotify's approved alternative image hosts and uses
  the shared artwork cache.
- Library filtering finds albums and playlists containing matching songs or
  artists, while respecting the selected category.
- Album shelves keep the complete hover highlight clear of the scrollbar.

## Playback and playlists

- Prepare one upcoming song near the audible end of the current track, reuse
  prepared audio on Next, and coalesce rapid track selections.
- Preserve pause intent through track changes and synchronize the displayed
  song, progress, and artwork with audible playback.
- Refresh playlists after additions, add complete playlist contents to the
  queue, and reorder queue entries and editable playlists by dragging.
- Refine playlist creation, image preview and cropping, and playlist actions.

## Appearance and performance

- Introduce the white Sleeve icon across desktop integration and startup.
- Use a larger Now Playing heading, mirrored Collapse control, and prominent
  album and playlist titles that adapt to available space.
- Improve startup window bounds on Hyprland, compact dialogs and audio settings,
  and consistent smooth scrolling.
- Reuse metadata, artwork and queue rows, improve incremental local indexing,
  and provide bounded content filters and optional development diagnostics.

The Debian package also preserves execute permissions for the application and
its bundled browser-launch helper.

## Downloads

- `spotifygtk-2.0.0-release-linux-debian-x86-64.deb` includes the pinned GTK
  runtime. Other system libraries are supplied by the distribution.
- `spotifygtk-2.0.0-release-linux-arch-x86-64.appimage` bundles the pinned GTK
  runtime.
- `spotifygtk-2.0.0-release-windows-x86-64.msix` is signed with the SpotifyGTK
  publisher certificate.
- `spotifygtk-2.0.0-release-windows-x86-64.cer` is the public certificate needed
  for MSIX installation. Follow the Windows installation guide.

Spotify streaming requires a Premium account. Spotify's explicit playback
refusals remain subject to the service's access decisions.
