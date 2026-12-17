# Building SpotifyGTK

## Linux

Source builds target GTK 4.22.4 and libadwaita 1.9.0 or newer. Ubuntu 24.04's
defaults are older; older libraries can be allowed with `-Dallow_old_gtk=true`
and `-Dallow_old_libadwaita=true`, but the layout may differ. Release packages
include the pinned GTK runtime.

Building from source also needs GLib, libsoup, JSON-GLib, Ogg/Vorbis, OpenSSL
and an audio output development package. FFmpeg development libraries enable
local-file playback. This package list is for Ubuntu 26.04 or newer:

```sh
sudo apt install build-essential meson ninja-build pkg-config \
  libglib2.0-dev libsoup-3.0-dev libjson-glib-dev libgtk-4-dev \
  libadwaita-1-dev libogg-dev libvorbis-dev libssl-dev \
  libpulse-dev libasound2-dev libavformat-dev libavcodec-dev \
  libavutil-dev libswresample-dev
```

Then, from the repository root:

```sh
meson setup apps/spotify-native/build apps/spotify-native \
  --native-file apps/spotify-native/build-profiles/stable.ini
meson compile -C apps/spotify-native/build
meson test -C apps/spotify-native/build --print-errorlogs
apps/spotify-native/build/src/spotify-native
```

`-Dlocal_playback=enabled` requires FFmpeg; `-Dlocal_playback=disabled` omits
local decoding. Release builds require FFmpeg so local playback is not silently
left out. For PipeWire, use `build-profiles/nightly.ini`. Interface shortcuts
include Ctrl++/Ctrl+- for scaling and Space for play/pause (Space is ignored
while typing in a text field).

For the optional Linux frame-rate experiment, see
[`packaging/build-enhanced-gtk.sh`](../packaging/build-enhanced-gtk.sh) and the
[performance notes](../research/internals.md).

Windows uses the same native source with its own toolchain and packaging steps;
see the [Windows build guide](../apps/spotify-native-windows/README.md). The Linux
release packages and Windows MSIX include the pinned GTK4-Enhanced runtime.

## Verbose development builds

Use `meson configure apps/spotify-native/build -Dverbose_logging=true`, then
rebuild in that same directory. The flag enables timestamped UI input/action
tracing and detailed application/performance logs automatically. See
[diagnostics](README.md#diagnostics) for the recorded events, log locations,
rotation and privacy rules. Use `-Dverbose_logging=false` and rebuild to restore
normal logging and remove the input tracing overhead.
