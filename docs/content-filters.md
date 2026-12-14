# Content filters

Content filters let you choose which externally maintained lists and personal
rules apply to Search, Home discovery and recommendations, and generated song
radio or Smart Shuffle recommendations. Start with **Settings → Search Settings
→ Manage filters**. The app includes no production classification lists.

## Subscriptions

Add a direct HTTPS URL to a filter list. Each subscription has an enable switch,
filtering scopes, a hide or downrank setting, and a choice between primary-artist
and any-credited-artist matching. Update intervals range from 1 to 168 hours.
Refresh subscriptions starts an update immediately.

A valid downloaded list replaces its cached version atomically. Failed downloads
and invalid replacements retain the previous valid index. Cached rules work
offline. Redirects are rejected, so use the direct HTTPS download URL.

Search and Home show a count when results are hidden. Reveal temporarily shows
those results in the current view. Hover over a matching revealed track or card
to identify the responsible list where its identifiers are available. A new
search restores filtering. Downranked results remain available near the end.

Saved playlists and Liked Songs keep their contents. Explicitly selected songs
remain playable, including songs selected after Reveal. Automatically retrieved
recommendations are filtered before their display rows and artwork requests are
created. Matching uses identifiers supplied by the backend. Cards containing
only an album identifier can match album rules, while artist rules need an
artist identifier. The app does not infer identities or genres from names.

## List format

Lists use UTF-8 text and start with the exact version header below. The IDs in
this example are synthetic placeholders. Replace them with the 22-character,
case-sensitive identifier from the corresponding Spotify URI.

```text
! SpotifyGTK Filter List 1
! Title: Example community list
! Maintainer: Example maintainer
! Description: Explain the selection criteria and review process.
! Evidence: https://example.org/list-evidence
! Updated: 2026-12-15
artist:0000000000000000000001
album:0000000000000000000002
track:0000000000000000000003
@@track:0000000000000000000004
```

An identifier blocks matching content. An `@@` rule allows it. Personal allow
rules have first priority, followed by personal blocks, subscription exceptions,
and subscription blocks. Exceptions in one enabled subscription can therefore
override another subscription's block within the selected scopes.

Metadata comments identify the maintainer, purpose, evidence, and update date.
Other `!` or `#` comments are ignored. Unsupported versions, malformed rules,
invalid UTF-8, embedded nulls, and lines longer than 4,096 bytes are rejected.
Downloaded content is treated exclusively as data.

List maintainers supply and substantiate their classifications. A list claiming
confirmed AI-generated content should provide evidence covering its entries.
Review its evidence and criteria before subscribing. The engine applies typed
identifiers and provides no automated judgment about an artist's identity.

## Personal rules

Edit Personal rules in the manager, or use Import rules to open a text file.
Imported rules are validated before entering the editor. Save personal rules
applies and persists the changes. Export rules writes the editor contents to a
chosen file. Personal lists are limited to 2 MiB.

Use a personal `@@` rule to allow an artist, album, or track blocked by a
subscription. Personal rules affect the discovery surfaces and generated queues
above and are independent of subscription availability.

## Resource limits

Each downloaded list is limited to 64 MiB after decompression and two million
rules. Enabled subscription indexes share a four-million-rule budget. Up to 64
subscriptions can be configured. Downloads are serialized and have a 30-second
deadline. Parsing and cache writes run on workers. Sorted fixed-size records
provide identifier lookup without a separate allocation for each rule.
