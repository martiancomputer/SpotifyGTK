# Stability, search, indexing, filtering, and audio overhaul

This report records implementation and validation for the December 2026
milestone. Measurements describe the stated workloads. Performance targets
requiring a different corpus or physical hardware remain separate validation
items.

## Baseline and reproduction

The starting checkout included previously prepared metadata, byte-range, and
queue-position fixes. The initial full suite passed 36 of 38 targets. Its two
failures were a synthetic CDN server missing Content-Range and a search-header
replacement that moved the vertical adjustment to 12,488 pixels.

The running application initially measured 204,520 KiB RSS, 142,997 KiB PSS,
116,972 KiB private dirty, and 16,744 KiB proportional swap. Driver fdinfo reported
45,732 KiB VRAM and 5,816 KiB GTT. That process continued running its original
binary during development. Its later RSS values are not before-and-after
measurements of the overhaul.

## Root causes and implementation

### Search

The previous aggressive comparator normalized three strings for both candidates
on every comparison. It looked for the entire query inside one field. A query
combining an artist and song title therefore tied with unrelated candidates.

The new ranking module tokenizes qualifiers and quoted values, applies Unicode
case folding and compatibility decomposition, removes punctuation for field
matching, computes coverage and scores before sorting, and uses original result
positions to break ties. Combined artist/title matches take priority. Available
credited artist names participate in matching. Standard preserves backend order,
Aggressive reranks, and Strict requires all terms. Canonical URI deduplication
preserves the first candidate.

A bounded supplemental request uses artist and track qualifiers for a two-term
query when the initial candidates lack an exact combined match. It adds at most
50 candidates. Serial checks and cancellables protect both requests. This
refinement does not attempt arbitrary artist-name segmentation for longer
unqualified queries. Explicit qualifiers cover those cases.

### Collection synchronization

Logs showed collection writes timing out on stale AP connections. The old like
handler rolled back after a timeout, while offline replay discarded its
completion callbacks. Concurrent writes could also apply an older failure to a
newer user intention. Queued operations lacked reliable account ownership.

The shared collection outbox serializes writes per entity, retains the latest
intention across transient errors, applies bounded retry backoff, and requests
session reconnection on authentication failure. Definitive rejection restores
confirmed state. Reads overlay pending intentions. The same path handles likes,
album saves, and artist follows.

Outboxes are partitioned by an account hash, loaded off-thread, and written as
sequential atomic snapshots. Logout separates account state. In-flight callbacks
carry an epoch and weak references. Normal application shutdown retains the
main loop until pending outbox persistence finishes. Snapshots are coalesced by
account path and replacements are serialized across account changes. Returning
to an account waits for its queued write before loading. The queue has a
4,096-entity limit, four concurrent requests, and 64 queued persistence snapshots. A change that cannot be queued produces
visible feedback and keeps its previous state.

The already-open Liked Songs page receives the optimistic row addition or
removal immediately. A failed follow updates the artist button only when its
URI matches the displayed page.

### Shelf positioning

A previously scrolled GtkListView retained its private anchor across replacement
queries. Directly setting the adjustment and requesting row zero still reproduced
a final offset of 11,550 pixels in the regression fixture.

A genuinely new search resets the selection-model attachment once, clearing the
old anchor and pending focus scroll. Incremental card updates retain the common
prefix of existing model objects. This preserves intentional scrolling and avoids
rebuilding those cards when results are appended. Delayed metadata updates and
resize checks cover the new leading-edge state. The vertical header replacement
uses a one-shot top-item request when replacing content that was already at the
start. These paths introduce no recurring corrective timer.

### Local media

The original index already persisted file size, timestamps, file identity,
metadata, and compressed artwork references. It still probed cold files serially
and published its startup snapshot after verification.

The index now publishes cached metadata asynchronously before verification,
uses four probe workers with at most eight outstanding jobs, and serializes full
scans and their cancellation. Unchanged files reuse cached records. Renames reuse
metadata when identity, size, timestamps, and artwork still match. Moves that
change a directory or a filename-derived title are reprobed while preserving
the inode-derived track identifier. Duplicate
identities are eliminated, symlink traversal remains bounded, and unavailable
roots retain their last successful records.

Complete PCM/FLAC headers can supply indexing metadata without packet probing.
Other or incomplete streams use FFmpeg's bounded probe path. Format/protocol
allowlists, packet limits, and a cooperative five-second interrupt callback bound
that path. Artwork remains compressed until requested for display. Grouping,
sorting, and the atomic index write occur on workers. Directory monitoring feeds
debounced incremental scans. Settings offers rescan, cancellation, and progress.

SPOTIFY_LOCAL_SCAN_STATS enables separate timings for index decoding,
enumeration/cache validation, worker waiting, metadata probing, artwork work,
grouping, and persistence. Parallel worker sums can exceed elapsed wall time.

### Content subscriptions

The new category-agnostic parser accepts versioned UTF-8 lists of typed artist,
album, and track IDs, plus explicit exceptions. Metadata carries title,
maintainer, description, evidence, and update date. No classification datasets
are bundled.

Enabled lists use sorted 24-byte records and binary lookup. Deduplication compacts
storage after parsing, so duplicate rules cannot retain a large backing array.
Personal rules and subscription exceptions have documented precedence. Scopes,
hide/downrank modes, credited-artist matching, reveal controls, counts, and list
explanations are integrated into discovery surfaces. Explicit selections and
saved collection contents retain their original playback semantics.

HTTPS downloads are serialized, capped after decompression, and limited by a
30-second deadline. Parsing and durable atomic cache writes run on workers.
Cached indexes also load serially, so startup cannot bypass that budget by
parsing every subscription concurrently. Invalid updates preserve the previous
valid list. Disabled subscriptions release
their rule indexes. A shared rule budget bounds enabled subscription memory.
Personal rules support validated import and export.

### Audio

The existing native sink, backend abstraction, sample-rate/format controls,
resamplers, and graphical equalizer are retained. No second equalizer or new
GStreamer processing pipeline was introduced.

Added controls cover Vorbis quality, 5/30/60-second read-ahead targets,
0–12-second buffered crossfade, Spotify track/album normalization, preamp,
balance, mono, channel swapping, clipping protection, and EQ headroom. Neutral
and disabled defaults preserve the existing processing path. Gain and channel
matrix changes ramp. Headroom reuses the existing EQ response calculation.

Normalization reads validated gain/peak values from the initial Spotify header
within the first range request. It uses a single gain path. Codec/source
properties and output properties are reported independently.

Linux enumeration uses the compiled PulseAudio and ALSA capabilities. Selected
outputs, optional default fallback, and writer-owned reopening integrate with the
existing backend choice. ALSA writes handle partial progress and recoverable
errors. A device failure discards the failed read-ahead checkpoint while
preserving explicit seeks, allowing a later playback attempt to resume at the
accepted playback cursor.

The diagnostics dialog samples source/output properties, current resampling,
DSP configuration, buffering, application-queue starvation, and backend latency
where available. Diagnostic sampling is enabled by the open dialog.

### Transport lifetime

Audio ranges are checked for invalid arithmetic and bounded before reading.
Valid short nonfinal ranges are accepted. Content-Range totals inform seek EOF
decisions, and an unknown total can continue until the server reports EOF.
Retiring a playback attempt cancels its owned requests and suppresses late
callbacks before its stack-backed state disappears.

## Main implementation locations

| Area | Files and principal functions |
|---|---|
| Relevance | `ui/search_relevance.c` → `spotifygtk_search_ranked`; `ui/search_page.c` → `on_tracks_loaded`, `render_filter_changes` |
| Synchronization | `ui/collection_sync.c` → `pump`, `finished`, `persist`, `maybe_load`; `ui/window.c` → collection handlers and optimistic updates |
| Shelf lifecycle | `ui/album_grid.c` → `set_card_specs`, `spotifygtk_album_grid_reset_shelf`; `ui/track_list.c` → model replacement |
| Local index | `ui/local_catalog.c` → `probe_track`, `scan_directory`, `scan_worker`, cached snapshot publication |
| Filters | `ui/filter_rules.c` → parser/lookup; `ui/content_filter.c` → `refresh_due`, `parse_worker`, matching, native manager |
| PCM and playback | `main.c` → engine controls and initial-header handling; `audio/sink.c` → `mix_handover`, `sink_writer` |
| Devices | `audio/output_devices.c`, `audio/output.c`, `audio/output_pulse.c`, `audio/output_alsa.c` |
| Audio/settings UI | `ui/settings.c`, `ui/settings_page.c`; existing `audio/dsp.c` EQ implementation is unchanged |

Paths above are relative to `apps/spotify-native/src`. The
[audio capability matrix](audio.md#compatibility-and-feature-matrix) distinguishes
shared implementations, Linux validation, and platform limitations.

## Measurements

### Indexing

The synthetic corpus contains 1,000 one-second, 8 kHz, mono 16-bit WAV files.
The files and isolated index reside on tmpfs. Cold means an empty application
index, with freshly generated file contents already in the filesystem cache.
The baseline uses the prior index implementation with the same benchmark
fixture and build options. These results measure metadata/index throughput.

Three paired trials produced the following elapsed times. The application index
was removed before each cold trial. Each unchanged check reused that trial's
index. Warm presentation is the first cached publication in a new catalog object.

| Workload | Before, seconds | After, seconds |
|---|---|---|
| Cold, three trials | 1.486, 1.281, 1.331 | 0.133, 0.102, 0.122 |
| Cold median | 1.331 | 0.122 |
| Unchanged, three trials | 0.092, 0.071, 0.061 | 0.071, 0.061, 0.061 |
| Warm cached presentation | unavailable before verification | 0.030, 0.020, 0.020 |

The median cold speedup is 10.9×. Complete WAV headers avoid unnecessary packet
probing in this corpus. Other codecs and malformed or incomplete headers retain
the bounded fallback probe, so this multiplier does not apply to every library.

The final trial's worker timings were 0.042 ms for index loading, 21.998 ms for
enumeration/cache checks, 54.375 ms waiting for parallel workers, 249.199 ms summed
metadata worker time, 18.071 ms summed artwork worker time, 2.853 ms grouping, and
22.180 ms persistence. Overall worker elapsed time was 101.448 ms, followed by
main-context delivery, with publication observed at 122 ms. Worker sums overlap
and must not be added to elapsed time.

The configured real-library roots yielded zero accessible indexed tracks on this
host. The reported 15-second user-corpus scan therefore could not be reproduced.
Disk-backed, network-mounted, and removable corpora need separate measurements.

### Search and rules

A paired workload of ten rankings of 5,000 synthetic candidates measured
0.571 seconds for the old comparator and 0.132 seconds for precomputed scores,
a 4.3× speedup.
The benchmark includes the ranking work and excludes network retrieval.

A million synthetic rules parsed in 0.260 seconds. A million lookups including
URI formatting took 0.306 seconds. Parser-process peak RSS was 71,680 KiB,
measured using the process-specific Linux VmHWM counter.
Packed rule payload occupies 24,000,000 bytes for a million unique rules, with
additional process and parsing allocations outside that payload. A seeded
libFuzzer run exercised 10,000 mutations under ASan/UBSan.

### Memory

The controlled workload populates all track-list models with the same 5,000
metadata fixtures, disables artwork, and performs ten navigation cycles across
Liked Songs, Search, Library, Settings, and Home. Both builds use the same GTK,
renderer, dimensions, source fixture, and optimization level. The baseline is
main at ab04a9b. These are metadata-only results, not a full music/artwork corpus.

| Measurement | Before, KiB | After, KiB |
|---|---:|---:|
| Peak RSS | 231008 | 233328 |
| Peak PSS | 178967 | 180769 |
| Peak private dirty | 142940 | 144064 |
| Settled RSS | 231008 | 233316 |
| Settled PSS | 178967 | 180769 |
| Proportional swap | 0 | 0 |
| Peak driver VRAM | 26952 | 25668 |
| Settled driver VRAM | 7496 | 7492 |
| Peak driver GTT | 5544 | 5544 |

The paired test processes completed in 6.864 and 5.276 seconds. This short
metadata-only workload samples retained models and driver resources. It does
not establish behavior during hours of live network playback.

The 15–25% steady-state reduction target was not achieved. Added functionality
slightly increased this workload's footprint. An experiment detaching hidden
track models was removed after it lost saved scroll positions and failed to
lower RSS. No allocator-trimming or periodic cache-purge change was retained.

A separate instrumented workload recorded 3,272,569 allocation calls and 118.32 MB
peak heap. Heaptrack attributed a 41.59 MB peak category to Radeon driver allocator
stacks. Track-item instances for the five models accounted for 4 MB, and list
nodes for 1 MB in the reported stacks. Merged category peaks can occur at different
times. The 13.11 MB retained-at-exit figure includes toolkit and driver globals
and requires owner analysis before attribution as an application leak.
Instrumented RSS includes profiler overhead and is excluded from the table.

The earlier LLVM residency investigation has a separate
[standalone reproducer and report](llvm-residency.md). It reproduces the enlarged
file-backed mapping without the application. That result does not account for
all private heap or GPU allocations in this milestone.

## Renderer validation

The Vulkan option already had its final label. The supported minimum GTK source
already provides fallback through its renderer factory. Both Wayland and X11
probes selected Vulkan successfully, OpenGL with Vulkan drivers made unavailable,
and Cairo with both GPU APIs disabled. Each renderer was unrealized and its
surface destroyed after the probe.

The fallback is a per-application preference, and Automatic continues to use
GTK's selection. Explicit environment overrides retain their precedence.

- [GTK renderer factory at the supported baseline](https://github.com/GNOME/gtk/blob/4.22.4/gsk/gskrenderer.c)
- [GTK renderer configuration](https://docs.gtk.org/gtk4/running.html)
- [Normalization header protocol reference](https://github.com/librespot-org/librespot/blob/dev/playback/src/player.rs)

## Validation coverage and limits

Focused tests cover search field combinations, Unicode, stable ordering,
deduplication, mutation ordering/account isolation/restart recovery, transient
failures and authentication expiry, local reconciliation/unavailable roots,
filter parsing and update fallback, crossfade consumption, neutral DSP and live
parameter changes, source-header decryption, range handling, and device-failure
resume checkpoints. Added settings controls are exercised through GTK widgets.
Shelf regression cases include an already-scrolled model, append, replacement,
delayed metadata, and resize. Existing tests cover multiple interface scales.

ASan/UBSan with leak detection passed all seven selected targets covering ranking,
collection synchronization, local indexing, filter parsing and subscriptions,
streaming/control processing, and crossfade. A dedicated null output also verified
the real PCM writer with two 15-second tracks at 44.1 and 48 kHz, 96 kHz/24-bit
output, and a one-second crossfade. It completed in 29.13 seconds while a
1,000-file index scan completed in 94.7 ms, with zero application-queue starvation
events. It used an explicit isolated output with default fallback disabled. The
real asynchronous discovery API also completed successfully on the Linux host.

The full Meson run passed 42 of 43 targets. The monolithic UI target remains
unstable. One run passed its first 36 cases before reaching the original
180-second timeout. A later run with twice the timeout failed the existing zoom
breakpoint assertion. Running that zoom case on the baseline checkout reproduced
the same failure. Other whole-window runs encountered frame-timing warnings and
playlist-menu fixture failures also reproduced in the baseline. These remain
validation limitations rather than a clean full-suite pass.

The focused new settings, personal-filter manager, search-shelf replacement,
and search-header tests pass
under X11/Cairo, with assertions and warnings enabled. Light, dark, and narrow
settings previews were inspected. The manager check saves personal rules, checks the persisted text and policy
decision, and clears the rules again. No assertions were removed to obtain those
results. Warnings were kept enabled. Native Windows hardware, physical DAC combinations,
Bluetooth disconnects, source relinking edge cases, and long-duration live
Spotify playback require further validation. Windows individual endpoint
enumeration is currently limited to the default endpoint.

Confirmed AI classifications remain the responsibility of evidence-backed,
independently maintained lists. The engine supplies format and matching support.
It includes no production classification claims. A card lacking artist IDs can
only match the typed identifiers present in its backend metadata.

## Reproducing the checks

```sh
meson setup build-overhaul apps/spotify-native -Dbuildtype=debugoptimized
meson compile -C build-overhaul
meson test -C build-overhaul --print-errorlogs
SPOTIFY_LOCAL_SCAN_STATS=1 build-overhaul/tests/test-local-catalog -p /local/benchmark
build-overhaul/tests/test-filter-rules -p /filters/million
SPOTIFYGTK_MEMORY_BENCH=1 build-overhaul/tests/test-ui-refinements -p /ui/performance/metadata-navigation

meson setup build-overhaul-asan apps/spotify-native -Dbuildtype=debug -Db_sanitize=address,undefined
meson compile -C build-overhaul-asan
ASAN_OPTIONS=detect_leaks=1 meson test -C build-overhaul-asan --print-errorlogs
```

GUI tests need a working display and renderer. The isolated output integration
requires SPOTIFYGTK_TEST_OUTPUT_DEVICE to name a dedicated test sink. Optional
SPOTIFYGTK_AUDIO_TEST_SECONDS and SPOTIFYGTK_TEST_INDEX_ROOT control its duration
and concurrent synthetic indexing workload. Use isolated configuration/data
folders for that test.
