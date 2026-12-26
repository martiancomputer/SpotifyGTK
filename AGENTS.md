# Project guide for coding agents

## Overview

SpotifyGTK is an independent native Spotify client for Linux and Windows,
written in C with GTK4 and libadwaita. The native player implements sign-in,
catalog browsing, streaming playback, Spotify Connect, and optional local-file
playback. Spotify streaming requires a Premium account. Do not bypass account,
licensing, or service access checks.

The interface includes personalised Home shelves, Search, Library, Liked Songs,
album and artist pages, playlists, a Now Playing panel, and audio settings.
Local favorites and device-only playlists are separate from Spotify's data;
local playlist overlays must not be uploaded as Spotify tracks.

## Repository map

- `apps/spotify-native/`: main Meson project and native player.
  - `src/spotify/`: authentication, protocol, catalog, session, and Connect code.
  - `src/audio/`: decoding, audio processing, and platform output backends.
  - `src/ui/`: GTK widgets, navigation, page models, artwork, and styling.
  - `tests/`: protocol, cache, audio, and UI regression tests.
  - `data/`: application resources and desktop integration.
- `apps/spotify-native-windows/`: Windows toolchain and packaging support for
  the shared native source tree; do not create a separate fork of the player.
- `apps/spotify-connect/`: separate HTTP/JSON control client, not the player.
- `research/`: protocol findings, architecture, and legal context.
- `packaging/`: distribution packaging support.
- `dependencies/gtk4-enhanced/`: optional pinned GTK fork, built into an isolated
  runtime for the Linux frame-rate experiment; never replace system libraries.
- `README.md`, `LICENSE`, and `THIRD_PARTY_LICENSES`: public project guidance,
  licensing, and upstream attribution.

## Build and verification

Run these commands from the repository root for a new stable build:

```sh
meson setup apps/spotify-native/build apps/spotify-native \
  --native-file apps/spotify-native/build-profiles/stable.ini
meson compile -C apps/spotify-native/build
meson test -C apps/spotify-native/build --print-errorlogs
```

Reuse an existing configured build directory when appropriate. Consult the
main README for dependencies, the nightly profile, and GTK version requirements.
Use `-Denable_gui=false` for an engine-only build. Windows build instructions
are in `apps/spotify-native-windows/README.md`.

Use `apps/spotify-native/build` for application development, feature work, and
experiments. Reconfigure that directory in place for diagnostic builds. Do not
create alternate application build directories or separate feature checkouts
unless the user explicitly requests one.

The optional Linux enhanced-GTK script also uses `apps/spotify-native/build`,
not a separate application output directory. It stages the fork privately and
clears cached dependencies when reconfiguring that normal build directory.

Add focused regression coverage for behavioral changes and run the relevant
tests, followed by broader coverage when feasible. UI tests need a working
display and renderer; report environmental failures separately from product
failures. Check visual changes in light and dark themes and at narrow and wide
window sizes. Do not claim live performance or memory improvements without
measurements. Documentation-only changes do not require rebuilding the app.

### Verbose development diagnostics

The existing Meson option `-Dverbose_logging=true` enables detailed application
diagnostics and timestamped UI interaction tracing. Use it when investigating
input, navigation, playback intent, scrolling, layout, or performance issues
before adding duplicate instrumentation. Reconfigure the normal build in place:

```sh
meson configure apps/spotify-native/build -Dverbose_logging=true
meson compile -C apps/spotify-native/build
```

`spotify-native.log` retains all GLib severities, including DEBUG and INFO,
without requiring `G_MESSAGES_DEBUG`. Existing cover/cache, scroll/frame,
layout, font, and native-window diagnostic summaries are enabled automatically.
GUI builds also write `spotify-native-ui.log` beside the main log. This records
GTK-delivered pointer movement, clicks, scrolling, keyboard events, focus and
control changes, button/menu activation, application actions, and window/popup/
dialog mapping. Records include microsecond timestamps with UTC offsets,
monotonic timestamps, sequence numbers, widget IDs/ancestry, and button labels
or action names when available. Programmatic changes are recorded too; correlate
semantic actions with input events rather than treating them as proof of user
input. Events coalesced before GTK delivery and native OS file choosers are
outside this capture.

Text-field/password contents, printable typing, and action parameters are
omitted or redacted. Logs can still contain private playlist labels: keep them
local and ignored, and sanitize any excerpts before sharing or committing.
Do not enable authentication dumps or record credentials to increase verbosity.
The UI trace has a background writer, an 8,192-record queue, and three rotating
files of up to 64 MiB each; queue overload is reported explicitly. Focused tests
are named `ui-trace` and `verbose-log`. See [diagnostics](docs/README.md#diagnostics)
for details.

After diagnostic work, restore `-Dverbose_logging=false` and rebuild in the same
directory unless the user requests a verbose build. Normal builds compile out
the UI trace hooks and writer. Do not use verbose builds for representative
release CPU, memory, frame-time, or latency measurements.

## Implementation principles

- Keep network requests, decoding, and expensive filesystem work off the GTK
  main thread. Preserve cancellation and stale-response guards during navigation.
- Make GLib/GObject ownership explicit. Disconnect callbacks and remove timers
  before disposing their owners; release temporary artwork when its view closes.
- Keep metadata caches account-scoped and bounded. Do not retain decoded artwork
  for every item in a collection. Preserve offscreen widget and texture eviction.
- Prefer shared media-card widgets and theme-aware styling over page-specific
  duplicates. Keep title and subtitle bounds aligned with the cover-art column.
- Smooth scrolling is required for every scrollable interaction. Use the
  shared smooth-scroll controller and the user's Scroll smoothness setting
  for pages, lists, grids, shelves, menus, dropdowns, sidebar sections, dialogs,
  lyrics, and zoom overflow. Preserve continuous touchpad input, direct dragging,
  keyboard navigation, and edge handoff to the enclosing view. Check new
  scrollable surfaces for consistent motion and avoid duplicate handlers.
- Settings dropdowns and menus must use slim, rectangular scrollbars in a
  dedicated gutter with balanced edge spacing. Do not introduce oversized
  pill-shaped scrollbar tracks or let scrollbars overlap option labels.
  Bound long labels with ellipsis, provide their full text on hover, and keep
  popup sizing and keyboard navigation consistent with the rest of the app.
- Discrete action buttons must be compact and sized to their labels. Do not
  stretch actions such as Add, Refresh, Save, Import, or Export into full-width,
  edge-to-edge bars across settings pages or dialogs. Place each action beside
  its related control or in a compact action row, normally aligned to the right;
  group related actions together and keep consistent padding and spacing.
- In playlist dialogs, use 18–24 logical pixels above the heading and match
  bottom padding to the side margins (24 px at normal size). Leave 12–16 px
  from the heading to the first control when there is no subtitle. With a
  subtitle, leave 4–8 px between the text lines and 12–16 px below the hint.
  Count libadwaita’s built-in spacing together with widget margins. Check the
  rendered gaps at every step, including create and change-cover dialogs.
- Keep related typography tightly grouped: album/playlist type labels belong
  close to their display titles. Reserve larger gaps for separate sections or
  control rows, rather than empty space inside a heading.
- Preserve playlist order, local track identities, playback queues, and the
  separation between device-only data and server-owned data.
- Keep platform differences in the shared source behind appropriate abstractions.
- Keep optional diagnostics opt-in; normal builds should not acquire recurring
  profiling overhead. Sanitize diagnostic output before sharing it.
- Preserve unrelated working-tree edits. Never use destructive Git operations
  or rewrite published history without explicit authorization.
- Retain required license notices and document upstream sources when porting code.

## Severity-based commit and push cadence

The following is standing authorization for pushes after the required
verification and privacy checks:

- Critical fixes or features: push immediately, including all queued local
  commits in that push.
- Medium fixes or features: commit locally and push the queue when four local
  commits have accumulated since the last push.
- Low fixes or features: bundle them into the next scheduled or explicit push.

An explicit request to push overrides batching. Classify severity by user
impact; a severity supplied by the user takes precedence. Keep commits coherent
and do not split work artificially to reach the four-commit threshold. Count
queued commits against the branch's upstream tracking reference. When work
spans a dependency fork and this repository, push the dependency commit before
pushing the consumer's updated submodule pin. Report the chosen severity and
whether work is queued or pushed in the handoff.

## Commit and push privacy rules

1. Never commit personally identifying or machine-specific information: real
   usernames, home-directory or workspace paths, hostnames, device names,
   account identifiers, or personally identifying email addresses. Use neutral
   placeholders such as `<user>`, `<host>`, `<workspace>`, `<device>`, and
   `<account-id>`, or runtime-derived paths.
2. Never commit secrets or credentials, including passwords, API tokens, private
   keys, cookies, authentication headers, recovery codes, secret environment
   values, or private account/project identifiers. Use secure configuration or
   ask the user to supply secrets manually.
3. Do not commit unnecessary identifying network data, including private IP
   addresses, MAC addresses, or device serial numbers. Use sanitized examples
   unless an exact value is technically required and explicitly approved.
4. Treat local notes, scratch files, logs, packet captures, authentication dumps,
   browser/session data, and machine-specific instructions as private. Keep
   appropriate local-only patterns ignored. Do not automatically ignore normal
   repository documentation such as `README.md`.
5. Before every commit, review `git diff --cached` and scan staged changes for
   sensitive values. Sanitize questionable content before committing. Stage
   only intended project files, not private investigation artifacts.
6. Before every push, inspect the entire outgoing commit range for sensitive
   content, not just the current working tree. Do not push if sensitive data is
   found; resolve it with the user before changing published history.
7. Do not commit `.env`, credential files, key files, or secret configuration
   unless explicitly instructed and confirmed safe.
8. Use sanitized examples in documentation, logs, commit messages, and notes.
   Do not copy private local paths or identifiers into public project content.

- **Optional AI model identification (non-blocking):** When an AI agent creates a commit, it is encouraged to identify its actual model in the commit message (for example, `Model: GPT-6.1`, `Model: Astra 6`, or `Model: Opus 5.5`). If the model name is unavailable, omit it; this guideline must never delay or prevent a commit.
