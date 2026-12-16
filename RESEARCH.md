# Design notes and test results

## Problem and constraint
Games that output over ASIO talk straight to the audio interface driver, bypassing the Windows audio
stack, so Discord screen share and OBS application capture get nothing.

**Hard constraint:** the stream that reaches the ASIO device must stay **byte-identical, with no added
buffering or latency**. The copy for Discord/OBS may lag (tens of ms is fine).

## How ASIO works here
- An ASIO driver is an in-process COM object. The host reads `HKLM\SOFTWARE\ASIO\<name>\CLSID` and calls
  `CoCreateInstance(clsid, 0, CLSCTX_INPROC_SERVER, clsid, &p)`, using the CLSID as the interface ID too.
- The **driver** allocates the double buffers in `createBuffers(bufferInfos, n, size, callbacks)`.
- The driver calls `bufferSwitch(index)` or `bufferSwitchTimeInfo(...)` on its realtime thread; the host fills half `index`.
- Whoever sits between the host and the driver can hand the driver its own callbacks: call the host's callback,
  then read the buffers before returning. At that point the samples are final. Read them, never write them.

## Hosts tested
- **beatmania IIDX INFINITAS** (`bm2dx.exe`, x64): selects the ASIO driver by name in its own settings.
  Observed stream: 2 outputs, 16-frame buffers (0.36 ms), 44.1 kHz, `ASIOSTInt32LSB`.
- **OpenLR2** (`OpenLR2_x64.exe`, x64): audio through FMOD with `FMOD_OUTPUTTYPE_ASIO`. FMOD enumerates
  `HKLM\SOFTWARE\ASIO` and the game stores the chosen driver as a **list index** (`<sound><driver>` in
  `LR2files\Config\config.xml`).

## Approaches considered
| | How | Covers | Notes |
|---|---|---|---|
| **A (chosen)** | Standalone COM DLL registered as "ASIO Tap" that wraps a configured real driver | any ASIO host | No injection. Needs COM/registry registration. Uses a `__thiscall` vtable, so build with MSVC. |
| B | DLL injected into the game, hooking `CoCreateInstance` and wrapping the driver it creates | per game | Needs an injection route per game. |

Ruled out:
- Virtual ASIO mixers / routers: they put their own buffering between the game and the device.
- Polling the driver buffers from another thread: racy, since there's no way to tell when a half is complete.

## Rules for the realtime part (the callback period can be 362 µs)
1. Forward `bufferSwitch`, `bufferSwitchTimeInfo`, `asioMessage` (incl. `kAsioSupportsTimeInfo` queries) and
   `sampleRateDidChange` faithfully.
2. After the host's callback returns, memcpy the output halves into a preallocated SPSC ring, then do one atomic
   store of the write index.
3. No locks, no allocation, no logging, no system calls (not even `SetEvent`). The consumer polls.
4. If the ring is full, drop captured data. Never block.
5. Pass `outputReady()` through unchanged. Since the tap only reads, it doesn't matter.

## Step 1: per-process loopback behaviour
Question: can Discord-style capture (Windows per-process loopback, `AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK`)
pick up a process's audio when it plays to a device nobody listens to, or with its volume-mixer entry muted?

Tools: `tonegen` (sine via WASAPI from a windowed process) and `proccap` (records a process tree with per-process
loopback), run by `tools/run_tests.ps1`.

| # | tonegen plays to | Volume mixer | Captured? |
|---|---|---|---|
| 0 | default device, amp 0 | normal | silent (control OK) |
| 1 | default device | normal | yes, -33.5 dBFS (exactly as sent) |
| 2 | **non-default device** | normal | **yes, -33.5 dBFS** |
| 3 | default device | muted | no |
| 4 | default device | volume 0 | no |
| 5 | non-default device | muted | no |

Conclusions:
- Per-process loopback captures a process's streams on **any** output device, not just the default one.
- It captures **after** the volume mixer, so muting the app's mixer entry silences the capture too.
- So the copy must play at full mixer volume to a device nobody listens to (a spare output or a virtual cable).
- Confirmed in Discord Go Live: a remote viewer heard the tone; nothing played locally.

## Step 2: pass-through driver with a tap
Verified with `tools/asiohost` (a minimal STA host playing a 440/660 Hz sine, Int32LSB, 16 frames, 44.1 kHz)
going through ASIO Tap:
- **Null test is bit-identical**: the tap's WAV equals what the host wrote into the device buffers, at the same length,
  starting at the first callback. Checked with plain `bufferSwitch` and with `bufferSwitchTimeInfo`
  (`tools/compare_wav.py`).
- A sequence of repeated `canSampleRate` / `setSampleRate(44100)` / `stop()` rounds before `createBuffers` returns
  the same results through ASIO Tap as directly from the real driver.
- No callbacks dropped. The tap's own work averages about 0.07 µs per callback; the max was 1.6 µs once the ring was
  pre-faulted (touching every page at setup, so the realtime thread never takes a first-touch page fault).

In-game (7.3 min of IIDX INFINITAS, raw WAV capture): 1,203,881 callbacks, 0 dropped, tap avg 0.10 µs. The game audio
was unaffected and the WAV captures sounded right. OpenLR2 also worked.

## Step 3: live output to WASAPI
The consumer thread, inside the game process, does the following:
- Drains the ring and converts to float stereo (first two outputs).
- Runs an `AdaptiveResampler`: a FIFO with 4-point Hermite interpolation and a PI controller on the backlog. It targets
  40 ms, skips ahead above 200 ms, and plays silence then re-primes on underrun.
- Writes a WASAPI shared-mode stream at the ASIO rate to the configured device. The audio engine converts that to the
  device rate.
- Forces the stream's mixer entry unmuted at volume 1.0 when it opens the stream, because per-process loopback
  captures after the mixer.

The realtime side is unchanged apart from an empty "control" timed window, used to tell OS preemption apart from tap cost.

End-to-end test without a game (`tools/test_output.ps1`): asiohost through ASIO Tap, `proccap` recording that process
via per-process loopback, then `tools/analyze_tone.py`, over 30 s:
- CLEAN on both channels: glitch residual 1e-5 of the amplitude, 0 glitch events, 0 silent gaps, level exactly as sent.
- The backlog held at 40.2 ms (target 40), with 0 underruns and 0 skips. The two devices' clocks differed by about 25 ppm.
- The control window (empty) showed outliers up to 20 µs. That's evidence the tap's rare >2 µs readings are preemption.

**Real-world test (IIDX INFINITAS + Discord Go Live): works.** The remote viewer heard the game; local ASIO audio was
unaffected. Session of 4.6 min:
- 755,615 callbacks, 0 dropped.
- Output: 274 s rendered, 0 underruns, 0 skips. The backlog locked at 40.0 ms, and the drift converged to about +33 ppm.
- Timing outliers: the tap had 110 readings over 2 µs (about 1,500 per second of window time, max 156 µs). The empty
  control window had 17 (about 1,000 per second of window time, max 31 µs). The rates are the same order of magnitude,
  so the outliers are dominated by preemption (interrupts/DPCs during the game) rather than the memcpy. The control's
  small sample (17 events) can't resolve the remaining 1.5× difference.

Latency of the capture path is about 40 ms backlog + 30 ms WASAPI buffer + engine and Discord. That doesn't matter for
streaming.

## Gotchas
- OpenLR2 stores the ASIO driver as a list index, and the list is alphabetical. Registering "ASIO Tap" usually puts it
  first, shifting every other driver down by one, so re-check `<sound><driver>` after installing or uninstalling.
- OpenLR2 exits without calling `disposeBuffers`, so its log has no final stats line. The WAV is still valid because its
  header is rewritten every 2 s.
- The raw WAV capture grows about 350 KB/s (about 1.2 GB/hour) at 2 ch / 44.1 kHz. It's off by default (`wav=0`).

## Next steps
- 32-bit build (plus registration in the 32-bit registry view) for 32-bit hosts.
- Choosing which output pair to stream (or a downmix) for hosts with more than 2 outputs.
- Handle sample-rate changes after `createBuffers` in the streamed copy.
- Test OBS Application Audio Capture.
- Packaging: an installer/uninstaller.
