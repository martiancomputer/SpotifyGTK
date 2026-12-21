# Using SpotifyGTK

## Sign in and play

Open the app and complete sign-in in your browser. Spotify streaming requires
Premium. Select a song in Home, Search, Library, Liked Songs, an album, or a
playlist to start playback.

The bottom player has playback controls, seeking, shuffle, repeat, and volume.
The Now Playing panel provides the queue and lyrics. Lyrics depend on matching
data being available for the song.

Space toggles playback while you are outside a text field. Shortcuts can be
changed in Settings. The app saves the last song and playback position so you
can resume later. Pause is retained during automatic next-track preparation and
playback recovery. A queued track also respects a newer pause or resume action.

Album, playlist, and artist cards show green playback bars in their lower-right
corner. Only the album, playlist, or artist where playback started is marked.
Other albums and artists containing the song remain unmarked. Pausing freezes
the bars; changing the source or stopping playback updates them across Home,
Search, and Library.

## Library and playlists

Use Library to browse saved albums, EPs, singles, playlists, local files, and
artists. Search and sorting controls help narrow the collection.

Use a song's context menu to like it, queue it, or add it to a playlist.
Hover over Add to Playlist to search existing playlists or choose New Playlist.
Choosing an existing playlist adds the song directly. Reopening the picker reuses
its list and verified edit permissions for the current signed-in session. Fresh
cached details do not trigger another read on each open. Stale entries refresh
in the background, and playlist changes or signing out invalidate the relevant
cached state. Artwork is loaded for visible rows and released when the menu closes.

New Playlist opens the creation flow for a Spotify playlist or a device playlist.
You can choose an image, adjust its crop and zoom, or skip the image step.
For a playlist you own, Change image opens the artwork editor.

To reorder a playlist you created, drag a song by its title. The line above
or below the destination song shows where it will land. Hold near the top or
bottom of the list to scroll. Release to save the new order. Spotify playlists
require an online ownership check. Local songs stay on this device.

## Music on your computer

Add music folders in Settings. The scanner reads tags and embedded artwork in
the background. Supported local playback formats include FLAC, Opus, WAV, M4A,
and AAC when the build includes FFmpeg.

Device playlists and local favorites are stored locally. Local tracks are
available on the computer where their files are stored.

## Appearance, graphics, and audio

Settings includes themes, interface scale, shortcuts, audio output, and the
equalizer. Ctrl++ and Ctrl+- adjust interface scale.

The Renderer option offers Automatic, Vulkan, OpenGL, and Cairo. A renderer
change takes effect after restarting the app. An environment setting for
GSK_RENDERER takes precedence over the app selection.

Frame-rate controls depend on the packaged GTK runtime. The display and
compositor also affect the rate that reaches the screen. Unsynchronized
rendering can increase power use.

Caching saves artwork and media information on disk. Clear cache removes that
saved data, so subsequent browsing may need to download it again.

## Troubleshooting

If playback fails, record whether it affects one song or every song and whether
the same song plays in the official client. An audio-key denial identifies the
failed step but does not establish a rate limit or an account problem.

If the window draws incorrectly, try a different renderer and restart.
Include the renderer, interface scale, and operating system in a bug report.

Before sharing logs, remove credentials, account identifiers, device identifiers,
local file paths, and signed download URLs. Describe the action that triggered
the problem and include the relevant time.

For build dependencies and diagnostic builds, see the
[build guide](building.md) and [engineering guide](README.md).

## Search modes and content lists

Search relevance in Settings offers Standard, Aggressive, and Strict modes.
Standard keeps Spotify's order. Aggressive ranks combined artist and title or
album matches locally. Strict requires every query term to match. Search accepts
`artist:`, `track:`, and `album:` qualifiers, including quoted multiword values.

For example, `artist:"i_o" track:"Warning"` narrows the requested fields.
Unicode case, accents, and artist punctuation are normalized for local matching.
Ties retain the original result order.

Manage filters configures external subscriptions and personal exceptions.
The [content-filter guide](content-filters.md) describes the list format,
matching scopes, update controls, and temporary Reveal actions.

## More audio options

Playback settings include streaming quality, read-ahead profiles, crossfade,
and Spotify track or album normalization. Additional DSP provides preamp,
balance, mono, channel swapping, clipping protection, and equalizer headroom.
The existing equalizer and output-format controls keep their behavior.

See the [audio guide](audio.md) for supported backends, device selection,
diagnostics, and validation limits.
