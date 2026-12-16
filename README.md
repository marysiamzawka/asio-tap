# ASIO Tap

Stream the audio of ASIO apps to Discord or OBS without touching what you hear.

Some apps output audio over ASIO, talking straight to the audio interface's driver for the
lowest possible latency. The catch: that audio bypasses the Windows audio stack, so Discord
screen share and OBS application capture get nothing. The usual workarounds are a loopback cable into line-in (which also picks up
voice chat), a second PC, or the interface's own loopback feature (if it has one).

ASIO Tap is a small pass-through ASIO driver that sits between the app and your real driver.
The audio going to your device is never modified and gets no extra buffering. A read-only copy
is played into Windows from inside the app's process, so Discord and OBS treat it as the
app's own audio.

## This app was entirely vibe-coded

I did not write a single line of code - this was created entirely by iterating with Claude. However I did hardware tests on my machine to confirm that this actually works.

## How it works

```
app ───ASIO──▶ ASIO Tap ──ASIO──▶ real driver ──▶ your interface   (unchanged, no added latency)
                  │
                  └─ copy of each finished buffer ─▶ lock-free ring
                                                      │  (normal-priority thread, inside the app's process)
                                                      ▼
                                   drift-correcting resampler ─▶ WASAPI ─▶ a spare output device
                                                                              │
                                        Discord Go Live / OBS Application Audio Capture
```

- **Pass-through:** every ASIO call is forwarded to the real driver unchanged.
- **The tap:** ASIO Tap gives the real driver its own buffer-switch callbacks. Each one runs the
  app's callback first, then copies the just-finished output half into a preallocated ring buffer.
  That's one `memcpy` per channel plus one atomic store: no locks, allocation, logging or system calls
  on the realtime thread. If the ring is full, the copy is dropped; the device path never waits.
  Measured cost is about 0.1 µs per callback, against a 363 µs buffer period at 16 frames / 44.1 kHz.
- **Live output:** a background thread drains the ring, converts to float stereo and plays it through
  WASAPI shared mode on an output device you choose. An adaptive resampler holds about 40 ms of audio
  queued, correcting for clock drift between the ASIO interface and that device.
- **Why Discord picks it up:** Discord stream audio and OBS's Application Audio Capture use Windows
  per-process loopback capture. That captures a process's audio on *any* output device, including one
  nobody listens to. The stream comes from inside the app's process, so it's attributed to the app.

## Requirements

- Windows 10 version 2004 (build 19041) or later, for per-process loopback capture
- A 64-bit ASIO app (32-bit hosts are not supported yet)
- A spare output device that nobody listens to, e.g. an unused USB audio device or a virtual cable
  such as VB-Cable (see [About the output device](#about-the-output-device))
- To build: Visual Studio 2017 Build Tools or newer (C++), Windows SDK 10.0.19041 or newer

## Build

```bat
driver\build.bat     :: -> driver\bin\asio_tap.dll
tools\build.bat      :: -> tools\bin\{tonegen,proccap,asiohost}.exe (optional, for testing)
```

Both scripts use `vswhere` to find the newest Visual Studio / Build Tools install that has the C++ x64
tools (see `tools\vsenv.bat`).

CI: `.github/workflows/build.yml` builds both on every push and pull request (and on demand) and uploads
two artifacts: **asio-tap-x64** (`README.md`, `driver\register.ps1`, `driver\bin\asio_tap.dll`,
`driver\bin\asio_tap.ini`, in the same layout as the repo, so `register.ps1` works straight from the
unzipped artifact) and **asio-tap-tools-x64** (the test tools and scripts).
For pushes to `main` and manual runs, it also publishes a GitHub release tagged with the UTC date
(`YYYY.MM.DD`, then `YYYY.MM.DD.2`, `.3`, ... for more releases that day), with both artifacts attached
as zips.

## Install

1. Build the driver (above).
2. Edit `driver\bin\asio_tap.ini` (created on first build from `driver\asio_tap.ini`):
   - `driver=`: the name of your real ASIO driver, as listed under `HKLM\SOFTWARE\ASIO`
   - `device=` under `[output]`: part of the name of the spare output device
3. Register it (shows a UAC prompt):
   ```powershell
   powershell -ExecutionPolicy Bypass -File driver\register.ps1
   ```
   This adds an ASIO driver named **ASIO Tap** (`HKLM\SOFTWARE\ASIO\ASIO Tap` plus its COM class
   entry) pointing at `driver\bin\asio_tap.dll`. Nothing else is changed.
4. In the app, select **ASIO Tap** as the ASIO driver.

To uninstall: `driver\register.ps1 -Unregister`.

Tips:

- **Apps that remember the driver by list position** rather than by name: registering ASIO Tap
  can shift the positions of your other drivers. Re-check the app's setting after installing or
  uninstalling.
- **Apps that only accept a specific driver name:** create a key with that name under
  `HKLM\SOFTWARE\ASIO`, with string values `CLSID` = ASIO Tap's CLSID
  `{E0CEF960-4679-406D-B832-0334BDCB04C0}` and `Description` = the same name. Back up or rename any
  existing key with that name first. Keep `driver=` in `asio_tap.ini` set to your real driver's own
  name, not the alias: ASIO Tap refuses to wrap itself.
- ASIO Tap passes your real device's sample format and rate through unchanged. If an app needs a
  particular format, your real device has to support it.

## Configuration

`driver\bin\asio_tap.ini`. Changes apply the next time an app opens the driver.

| Section | Key | Default | Meaning |
|---|---|---|---|
| `[tap]` | `driver` | `Focusrite USB ASIO` | Registry name of the real ASIO driver to wrap |
| | `enabled` | `1` | `0` = pure pass-through (for A/B comparison) |
| | `wav` | `0` | `1` = also write the raw tapped audio to a WAV per stream (~1.2 GB/hour) |
| | `output_dir` | `driver\bin\captures` | Where the log and WAVs go |
| `[output]` | `enabled` | `1` | Stream the copy live to a Windows output device |
| | `device` | | Substring of the output device name; empty = Windows default device |
| | `target_ms` | `40` | Latency the drift correction aims for on the streamed copy |
| | `max_ms` | `200` | Backlog above which the stream skips ahead |

Keep the app **unmuted at full volume in the Windows volume mixer** for the spare device:
per-process loopback captures *after* the mixer, so muting there silences the stream too.
ASIO Tap resets this whenever the app opens the driver.

## Streaming

- **Discord:** Go Live on the app window. Viewers hear the app; you don't hear anything extra.
- **OBS:** add an *Application Audio Capture* source for the app. Not tested yet, but it uses the same mechanism.

Viewers get the audio about 70–100 ms late (resampler queue, WASAPI buffer, Discord). That's normal for
streaming; the video is usually further behind.

## About the output device

Discord stream audio and OBS's Application Audio Capture only pick up audio that the app's process
plays through the Windows audio engine, so ASIO Tap's copy has to go to *some* active Windows
output device. It doesn't have to be physical hardware, but nobody should be listening to it:

- **A virtual audio cable** (e.g. VB-Cable) works and is the cleanest option if you have no spare output.
- **Any output you don't use** also works, e.g. a spare USB audio device or monitor audio over HDMI/DisplayPort.
- **Not a device you listen to:** you'd hear the copy about 70 ms after the ASIO audio, as an echo.
- **Not muted in the volume mixer:** the capture happens after the app's mixer volume, so muting
  it (or setting it to 0) silences the capture too.
- *Untested:* muting the output device itself (in Windows sound settings, rather than the app's
  mixer entry) may leave the capture working. That would let you use a device with speakers attached.
- *Possible future option:* an OBS-only setup could skip the output device entirely with an OBS plugin
  that reads ASIO Tap's copy directly. Discord can't do without one.

## Logs

`driver\bin\captures\asio_tap.log` gets a line every 10 s while a stream runs:

- `capture …`: callbacks, dropped blocks, tap timing (avg / max / count over 2 µs), and an empty
  "control" timing window for comparison. Spikes that show up in both come from Windows preempting the
  thread, not from the tap.
- `output …`: output device, queued audio (should sit at the target), learned clock drift in ppm,
  underruns and skips (should stay 0).

## Testing tools

| Tool | What it does |
|---|---|
| `tools\run_tests.ps1` | Checks which configurations per-process loopback captures (default vs non-default device, muted, volume 0) using `tonegen` + `proccap` |
| `tools\bin\asiohost.exe` | Minimal ASIO host: plays a test tone through any registered driver and writes a reference WAV of exactly what it sent |
| `tools\compare_wav.py` | Bit-exact comparison of the tap's WAV capture against `asiohost`'s reference (needs `wav=1`) |
| `tools\test_output.ps1` | End to end: `asiohost` through ASIO Tap, records the live output with process loopback, checks it for glitches with `analyze_tone.py` |

## Status

Tested with a Focusrite USB interface (16-frame buffers, 44.1 kHz):

- Bit-identical null test through the tap; no dropped callbacks
- Glitch-free live output with drift correction
- Working in two 64-bit ASIO apps, including streaming with Discord Go Live

Known limitations / TODO:

- x64 only (no 32-bit build yet)
- Only the first two output channels are streamed
- If an app changes sample rate after creating its buffers, the streamed copy and the WAV assume the old rate.
  Apps typically recreate their buffers anyway.
- Not tested yet: OBS

## Repository layout

```
driver/   ASIO Tap driver (src/, build.bat, register.ps1, asio_tap.ini template)
tools/    test tools and scripts
RESEARCH.md  design notes and test results
```

ASIO is a trademark of Steinberg Media Technologies GmbH. This project does not use the
ASIO SDK sources; `driver/src/asio_abi.h` declares the driver interface independently.
