# Using SpotifyGTK

## Sign in and play

Open the app and complete sign-in in your browser. Spotify streaming requires
Premium. Select a song in Home, Search, Library, Liked Songs, an album, or a
playlist to start playback.

The bottom player has playback controls, seeking, shuffle, repeat, and volume.
The heart beside the song turns green when the song is liked.
The Now Playing panel provides the queue and lyrics. Lyrics depend on matching
data being available for the song.

Space toggles playback while you are outside a text field. Shortcuts can be
changed in Settings. The app saves the last song and playback position so you
can resume later. Pause is retained during automatic next-track preparation and
playback recovery. A queued track also respects a newer pause or resume action.

Album, playlist, and artist cards show playback bars in the theme’s text color in their lower-right
corner. Only the album, playlist, or artist where playback started is marked.
Other albums and artists containing the song remain unmarked. Pausing freezes
the bars; changing the source or stopping playback updates them across Home,
Search, and Library.

## Next Up

Right-click a playlist or album and choose **Add to Queue** to append its
songs in order, including repeated tracks. This adds them to SpotifyGTK’s
local queue without starting playback. Open **Queue** and drag a row to
move it. The line marks its new position. Hold near the top or bottom to
scroll. Reordering Next Up leaves the source playlist unchanged.

At narrow window sizes the sidebar and Now Playing share the available
space. Opening one hides the other. The menu and queue buttons reopen them.

## Library and playlists

Use Library to browse saved albums, EPs, singles, playlists, local files, and
artists. In **Filter library**, enter a song title or artist name to find
releases and playlists containing that song or credit, including collaborations.
**All** also matches followed artists and playlist names. **Playlists** searches
Spotify and device playlists, including local songs added to Spotify playlists.
Spotify playlists are checked one at a time, so matches can appear as the
contents load. Each playlist appears once. Select **Albums**,
**EPs**, **Singles**, **Local Files**, **Playlists** or **Artists** to narrow
the same query. SpotifyGTK looks up missing metadata in the background
and reuses it on later searches when caching is enabled.

Use a song's context menu to like it, queue it, or add it to a playlist.
Hover over Add to Playlist to search existing playlists or choose New Playlist.
Choosing an existing playlist adds the song directly. Reopening the picker reuses
its list and verified edit permissions for the current signed-in session. Fresh
cached details do not trigger another read on each open. Stale entries refresh
in the background, and playlist changes or signing out invalidate the relevant
cached state. Artwork is loaded for visible rows and released when the menu closes.

New Playlist opens the creation flow for a Spotify playlist or a device playlist.
Click the square to preview a JPEG or PNG. Click it again to replace the image,
or choose **Next** to crop and zoom. To create a playlist without a cover, click
**Next** with the square empty.
Open a playlist you own and select **…** for **Rename playlist** or
**Change cover**. The same options are available on device playlists.

To reorder a playlist you created, drag a song by its title. The line above
or below the destination song shows where it will land. Hold near the top or
bottom of the list to scroll. Release to save the new order. Spotify playlists
require an online ownership check. Local songs stay on this device.

If Spotify does not confirm an addition, SpotifyGTK checks for the requested
songs at the end of the playlist when it knows the previous length. If the
result is still uncertain, choose **Check playlist** before adding the song
again. For an order conflict, choose **Refresh playlist** to load the current
order before moving the song.

In the **…** menu, choose **Delete playlist** or **Remove playlist**.
Check the playlist name before confirming. Deleting a device playlist keeps
your music files. Removing a Spotify playlist takes it out of your library
across devices. Other people with its link may still have access.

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

When signing out, select **Clear the Spotify cache** if you also want to
remove cached Spotify data. Local music and device playlists stay on the
device either way.

## Troubleshooting

Playback errors appear above the player. **Choose output** takes you to
the audio device setting. A search failure leaves the query intact so you
can use **Try again**. When offline, **Local files** opens your device library.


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
