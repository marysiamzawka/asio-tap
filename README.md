# ASIO Tap

Stream the audio of ASIO games to Discord or OBS without touching what you hear.

Rhythm games such as beatmania IIDX INFINITAS and OpenLR2 can output audio over ASIO, talking
straight to the audio interface's driver for the lowest possible latency. The catch: that
audio bypasses the Windows audio stack, so Discord screen share and OBS application capture
get nothing. The usual workarounds are a loopback cable into line-in (which also picks up
voice chat), a second PC, or the interface's own loopback feature (if it has one).

ASIO Tap is a small pass-through ASIO driver that sits between the game and your real driver.
The audio going to your device is never modified and gets no extra buffering. A read-only copy
is played into Windows from inside the game's process, so Discord and OBS treat it as the
game's own audio.

## How it works

```
game ──ASIO──▶ ASIO Tap ──ASIO──▶ real driver ──▶ your interface   (unchanged, no added latency)
                  │
                  └─ copy of each finished buffer ─▶ lock-free ring
                                                      │  (normal-priority thread, inside the game process)
                                                      ▼
                                   drift-correcting resampler ─▶ WASAPI ─▶ a spare output device
                                                                              │
                                        Discord Go Live / OBS Application Audio Capture
```

- **Pass-through:** every ASIO call is forwarded to the real driver unchanged.
- **The tap:** ASIO Tap gives the real driver its own buffer-switch callbacks. Each one runs the
  game's callback first, then copies the just-finished output half into a preallocated ring buffer.
  That's one `memcpy` per channel plus one atomic store: no locks, allocation, logging or system calls
  on the realtime thread. If the ring is full, the copy is dropped; the device path never waits.
  Measured cost is about 0.1 µs per callback, against a 363 µs buffer period at 16 frames / 44.1 kHz.
- **Live output:** a background thread drains the ring, converts to float stereo and plays it through
  WASAPI shared mode on an output device you choose. An adaptive resampler holds about 40 ms of audio
  queued, correcting for clock drift between the ASIO interface and that device.
- **Why Discord picks it up:** Discord stream audio and OBS's Application Audio Capture use Windows
  per-process loopback capture. That captures a process's audio on *any* output device, including one
  nobody listens to. The stream comes from inside the game process, so it's attributed to the game.

## Requirements

- Windows 10 version 2004 (build 19041) or later, for per-process loopback capture
- A 64-bit ASIO game (32-bit hosts are not supported yet)
- A spare output device that nobody listens to, e.g. an unused USB audio device or a virtual cable
  such as VB-Cable
- To build: Visual Studio 2017 Build Tools or newer (C++), Windows SDK 10.0.19041 or newer

## Build

```bat
driver\build.bat     :: -> driver\bin\asio_tap.dll
tools\build.bat      :: -> tools\bin\{tonegen,proccap,asiohost}.exe (optional, for testing)
```

`build.bat` uses the VS2017 Build Tools `vcvars64.bat` path; edit it if your Visual Studio is elsewhere.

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
4. In the game, select **ASIO Tap** as the ASIO driver.

To uninstall: `driver\register.ps1 -Unregister`.

### Per-game notes

- **beatmania IIDX INFINITAS:** select ASIO Tap in the game's ASIO settings.
- **OpenLR2:** picks the ASIO driver by **list position** (`LR2files\Config\config.xml`, `<sound><driver>`),
  not by name. Registering ASIO Tap can shift the positions of your other drivers, so re-check this
  setting after installing or uninstalling.

## Configuration

`driver\bin\asio_tap.ini`. Changes apply the next time a game opens the driver.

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

Keep the game **unmuted at full volume in the Windows volume mixer** for the spare device:
per-process loopback captures *after* the mixer, so muting there silences the stream too.
ASIO Tap resets this whenever the game opens the driver.

## Streaming

- **Discord:** Go Live on the game window. Viewers hear the game; you don't hear anything extra.
- **OBS:** add an *Application Audio Capture* source for the game. Not tested yet, but it uses the same mechanism.

Viewers get the audio about 70–100 ms late (resampler queue, WASAPI buffer, Discord). That's normal for
streaming; the video is usually further behind.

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
- Working in **IIDX INFINITAS** with Discord Go Live, and in **OpenLR2**

Known limitations / TODO:

- x64 only (no 32-bit build yet)
- Only the first two output channels are streamed
- If a game changes sample rate after creating its buffers, the streamed copy and the WAV assume the old rate.
  Games typically recreate their buffers anyway.
- Not tested yet: OBS

## Repository layout

```
driver/   ASIO Tap driver (src/, build.bat, register.ps1, asio_tap.ini template)
tools/    test tools and scripts
RESEARCH.md  design notes and test results
```

ASIO is a trademark of Steinberg Media Technologies GmbH. This project does not use the
ASIO SDK sources; `driver/src/asio_abi.h` declares the driver interface independently.
