# Audio settings and diagnostics

SpotifyGTK uses its native PCM pipeline for Spotify streams and local playback.
Its existing 15-band equalizer, sample-rate choices, sample-format choices, and
resampler controls remain the foundation of that path.

## Playback

Streaming quality selects 96, 160, or 320 kbps Ogg Vorbis when Spotify supplies
the corresponding files. Lower available formats can be selected as a fallback.
The choice applies when a stream is opened, including any prefetched next song.

Gapless playback keeps the output device open across tracks. Crossfade can add
0–12 seconds of overlap when the next song is buffered and the channel layouts
match. The effective overlap is limited by the available tail and next-song
buffer. Zero uses the existing gapless handover. Crossfade consumes the next
song's prefix once, so that prefix is not played again after the handover.

Spotify normalization has Off, Track gain, and Album gain modes. The gain and
peak values come from Spotify's audio header. They are validated and applied
with peak-based gain limiting. Enabling normalization fetches that header as
part of the initial audio range. The source metadata may be unavailable, which
is shown in diagnostics. Local files retain their original gain. ReplayGain is
not applied as a second gain path.

The read-ahead profiles cap decoded audio per track at 5, 30, or 60 seconds.
These limits describe the app's read-ahead queue. Backend and hardware latency
are separate. Shorter queues use less memory and tolerate less network delay.

SpotifyGTK prepares one upcoming song when the playing song has about five
seconds left plus the configured crossfade. Pressing Next during preparation
reuses that work. During rapid skips the player briefly waits for the latest
selection before sending another playback request. Time spent looking up the
track counts toward this wait.

If Spotify declines a background request, the current song can finish.
**Try again** then targets the song that failed. An explicit refusal is never
retried automatically. Response code 2 gives no reason or retry interval.
SpotifyGTK waits 3, 6, then up to 12 seconds after successive refusals on the
same connection, including late replies to cancelled requests.

## Output

System default uses the available backend selection order. Linux builds probe
PipeWire where compiled, then PulseAudio and ALSA. Windows uses WASAPI.

Linux device discovery enumerates PulseAudio sinks and ALSA playback hints on a
worker. Refresh devices updates the choices after hardware changes. Direct ALSA
hardware endpoints can provide exclusive access when the device and driver
permit it. A direct endpoint can be busy or reject the selected rate or format.

Device selection changes apply at a track boundary. Fallback to system default
allows opening the default backend when the selected endpoint is unavailable.
The writer attempts to reopen an output after a failed write. A later playback
attempt can recover after a device returns. Recovery through a disconnect can
produce an audible interruption.

The system-default path follows the sound server's routing and hotplug policy.
Device lists are refreshed on first presentation and by the Refresh button.
Windows device enumeration currently provides the system-default endpoint.
Individual Windows endpoint selection remains a limitation of this milestone.

Sample rate, sample format, and resampler use the existing controls. Widening
16-bit decoded PCM into a 24-bit or 32-bit output container does not restore
source precision. Upsampling changes the output rate and does not add source
detail.

## Equalizer and additional DSP

The existing graphical equalizer retains its interface and processing code.
Additional DSP provides preamp gain from −24 to +6 dB, stereo balance, mono
mixing, channel swapping, clipping protection, and automatic equalizer headroom.
These additions default to their neutral or disabled values.

Gain and channel-matrix changes ramp through PCM blocks. Headroom uses the
existing equalizer response calculation and a safety margin. Clipping protection
limits gain against the current block's peak. Extreme settings and transients
remain constrained by the pipeline's 16-bit decoded PCM representation.

## Diagnostics

Open Settings → Audio → Advanced and diagnostics → Audio diagnostics to inspect
the current path.
The view reports source codec, nominal bitrate and source properties where known,
decoded PCM depth, negotiated output rate and depth, backend, selected output,
resampler selection, additional DSP configuration, read-ahead utilization,
buffer-starvation events, backend latency where measurable, and running state.

Source bit depth is shown as unreported for lossy Spotify audio. Backend latency
is an estimate supplied by the backend and does not establish end-to-end DAC or
Bluetooth latency. PulseAudio supplies this estimate. Backends without a latency
query show it as unavailable. Diagnostic sampling runs while its dialog is open.
The app makes no bit-perfect claim about the complete output path.

## Validation coverage

Linux offline tests cover PCM processing, gain defaults, crossfade consumption,
normalization-header decryption, retry behavior, and settings controls. Physical
DAC combinations, Bluetooth disconnects, and Windows hardware require additional
validation. See the [engineering report](overhaul-validation.md) for measured
results and remaining limitations.

## Compatibility and feature matrix

| Capability | Linux | Windows | Validation and boundary |
|---|---|---|---|
| Quality, read-ahead, preamp, balance, mono, swap | Shared native pipeline | Shared native pipeline | Linux control/PCM tests pass; Windows hardware unverified |
| Existing EQ, rate, format, resamplers | Preserved | Preserved | DSP tests and Linux 96 kHz/24-bit null output pass |
| Gapless and buffered crossfade | Shared sink | Shared sink | Real Linux writer tested; overlap requires compatible channels and buffered next audio |
| Spotify track/album normalization | Header gain path | Shared header gain path | Synthetic encrypted-header integration passes; local ReplayGain is inactive |
| Individual output selection | PulseAudio sinks and ALSA hints | System default only | Windows endpoint enumeration remains unavailable |
| Native PipeWire output | Automatic/default path where compiled | Unavailable | Individual PipeWire endpoints use Pulse compatibility where available; native path was not hardware tested |
| Device changes and hotplug | Server routing, manual list refresh, failed-write reopen and optional fallback | Default endpoint and shared reopen/fallback path | Physical disconnect tests remain outstanding; there is no automatic device-list subscription |
| Direct or exclusive device access | ALSA hardware endpoints where supported | Shared WASAPI path | No new Windows exclusive-mode control is exposed |
| Backend latency estimate | PulseAudio | Unreported | ALSA and native PipeWire also report unavailable |

The defaults add no normalization, crossfade, or additional DSP. These controls
make no claim that the entire path is bit-perfect.
