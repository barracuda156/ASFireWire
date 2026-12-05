# legacyhal — CoreAudio HAL integration for the legacy-macOS port (M2.8)

The actual driver: a persistent streaming daemon that owns the FireWire
session, the DICE session, both isochronous rings and the clock discipline,
plus one thin CoreAudio HAL shim per OS generation that talks to it over
shared memory and a Mach service. Frozen design: `ASFWDriver/Async/Legacy/
BUILD_PLAN.md`, "M2.8 plan" (15 decisions) and "M2.8-C/D output" (what was
built). Everything below is wiring for those decisions.

```
                 10.15 (x86_64 mini)                   10.6 (PPC G5)
   CoreAudio ──► coreaudiod ──► shim-asp/*.driver      app ──► shim-ahp/*.plugin
                                    │ AudioServerPlugIn      (loads into every
                                    │ (sandboxed)             audio client)
                                    ▼                              ▼
                      client/asfw_hal_client.c  (C99: bootstrap_look_up, Mach
                      request/reply, vm_map of the segment, zero-timestamp
                      latch, Float32 <-> 24-in-32 ring access)
                                    │  shared/asfw_hal_shm.h   (one segment:
                                    │  control page + anchor seqlock +
                                    │  output ring + input ring)
                                    │  shared/asfw_hal_proto.h (Mach msgs)
                                    ▼
                      daemon/asfwaudiod  (C++23, launchd, root)
                        ├── tools/legacyaudio/audio_session  (by reference: the
                        │   proven M2.5-M2.8-B1 session with daemon hooks)
                        ├── replay_planner + tx_shaper   (decision 3: TX cadence
                        │   replayed from the device's own TX stream, slots
                        │   switched by DCL branch changes, never re-import)
                        ├── ir_engine   (device TX -> replay cache, capture)
                        ├── clock_dll   (decision 6: FFADO-form DLLs -> anchors)
                        └── control_server + shm_plane (decisions 7-8)
                                    │
                         NuDclTxRing / NuDclRxRing over IOFireWireLib ──► INT202
```

## Layout

| Path | What |
|---|---|
| `shared/asfw_hal_shm.h` | C99 segment layout (all `uint32_t` words, arch-invariant across ppc/ppc64/x86_64), anchor seqlock, ring index math, layout pins |
| `shared/asfw_hal_proto.h` | Service name, op codes, message structs (`PING`, `ATTACH`, `DETACH`, `START_IO`, `STOP_IO`, `SET_RATE`) |
| `shared/shm_layout_c_test.c` | C99 compile + round-trip check of the header |
| `client/asfw_hal_client.{h,c}` | The shim side of the contract (both shims link it) |
| `daemon/` | `asfwaudiod` + host checks (`make check`): `clock_dll_test`, `replay_planner_test`, `shm_test` |
| `shim-asp/` | 10.15 AudioServerPlugIn bundle (`asfwhal_asp.driver`) |
| `shim-ahp/` | 10.6/10.5 AudioHardwarePlugIn bundle (`asfwhal_ahp.plugin`) |
| `check/sdk-syntax-check.sh` | Linux-side compile-surface check of the C side against the real 10.6 and 10.15 SDK headers (no Mac needed) |

## How it works (the short version)

* **Clocking is device-master (decision 2).** The daemon never touches the
  device's clock *source* (the INT202's factory default is Internal); it
  only writes the rate bits. The tool-tier ARX1 sync-to-stream default does
  not exist here.
* **TX pacing is slaved by sequence replay (decision 3, Linux's media clock
  recovery).** Every packet the device transmits is cached as
  `(syt_offset, data_blocks)` (SYT rebased exactly like Linux's
  `compute_syt_offset`); once the cache holds a ring lap's worth the host
  replays that cadence verbatim as its own transmit sequence. A replayed
  cycle that wants a different slot shape than the ring currently has is
  switched from the run-loop thread (`NuDclTxRing::SetSlotBytes` +
  `CommitSlots`): every slot has two fixed DCLs, one per packet length, and
  the switch only re-points the predecessor's branch
  (`kFWNuDCLModifyJumpNotification`) after the DMA passed the slot and half
  a lap before it comes around again. A DCL is never re-imported on a
  running port -- that panics the kernel (BUILD_PLAN.md "M2.8-R"). Until
  primed the ideal cadence runs.
* **The HAL clock is two FFADO-form DLLs (decision 6):** host↔bus ticks from
  `GetCycleTime` + `mach_absolute_time` pairs every 200 ms; frames↔ticks
  from the presentation time of every data packet the daemon sends. Their
  composition is published every 10 ms as a seqlock'd anchor
  (`sample S0 ↔ host H0`, host ticks per frame, epoch). Shims latch one
  zero timestamp per period from it; the epoch is the HAL seed. Shims
  free-run on a nominal host-clock map while the daemon has no device.
* **Sample-time domain = the daemon's pull clock.** Sample `S` is the frame
  the encoder pulls at `H(S)`; the device plays it one ring lap + transfer
  delay later (published as output latency, ~81 ms at 48 k). The HAL writes
  `out_safety` frames ahead; the daemon zeroes what it pulled, so a stopped
  client leaves silence. Capture labels the device's frames at `S + in_lead`.
* **One IO client at a time (decision 11).** `START_IO` is exclusive; a
  second process gets the hog-mode error on 10.6. coreaudiod mixes above
  the 10.15 shim, so that side is unaffected.
* **Rate follows the source (decision 12).** The HAL's nominal-rate change
  → shim → (10.15) host configuration-change dance → `SET_RATE` → the
  daemon ends the segment cleanly, re-runs the proven bring-up with the new
  rate (CLOCK_SELECT rate write, both layouts re-read, geometry rebuilt),
  re-arms both rings, then replies. Refused rates fall back to the previous
  one and the stream keeps running.
* **Recovery is the M2.7 path.** Bus reset / unplug: the segment quiesces,
  the daemon waits for the device (any time), re-claims, re-arms, bumps the
  epoch. The daemon streams silence whenever a device is present, so the
  clock is always observed and `StartIO` is instant.

## Building

All three Makefiles follow the `?=` packaging contract of the other legacy
tools. The daemon needs `libasfwlegacy.a` (built on demand) and a macOS
SDK; the shims are per-OS and need only CoreAudio + CoreFoundation.

```sh
# any OS: host checks (no SDK)
make -C tools/legacyhal check          # clock DLLs, replay planner, shm plane/IR engine, C99 header
make -C tools/legacyaudio check        # the session's own checks still pass after the split
tools/legacyhal/check/sdk-syntax-check.sh   # Linux: C sources vs the real SDK headers

# 10.15 mini (MacPorts clang for the daemon; system cc for the shim)
make legacyhal CXX=clang++-mp-17                     # -> tools/legacyhal/daemon/asfwaudiod
make -C tools/legacyhal shim-asp                     # -> shim-asp/asfwhal_asp.driver (ad-hoc signed)

# 10.6 PPC (MacPorts GCC for the daemon; SYSTEM gcc 4.2 for the shim, ppc only)
make legacyhal CXX=g++-mp-16 LDFLAGS="-static-libstdc++ -static-libgcc"
make -C tools/legacyhal shim-ahp CC=/usr/bin/gcc-4.2   # 10.5: ARCHFLAGS="-arch ppc -arch ppc64"
```

## Installing and running

Daemon (both OSes). It must run as a **LaunchDaemon** (system bootstrap
domain) for coreaudiod on 10.15 to find the service; on 10.6 a manual run
from a terminal also works for testing (the shim lives in the user's apps,
which share the terminal's bootstrap namespace).

```sh
sudo make -C tools/legacyhal install-daemon                       # /usr/local/sbin/asfwaudiod + plist
sudo cp /usr/local/share/asfw/org.asfw.legacyhal.daemon.plist /Library/LaunchDaemons/
sudo launchctl load -w /Library/LaunchDaemons/org.asfw.legacyhal.daemon.plist
tail -f /var/log/asfwaudiod.log                                   # the session record (same lines as legacyaudio)
# manual run instead (10.6 testing, or debugging on either): sudo asfwaudiod [--tone 440]
```

Shim:

```sh
# 10.15
sudo make -C tools/legacyhal install-shim-asp    # /Library/Audio/Plug-Ins/HAL/asfwhal_asp.driver
sudo killall coreaudiod                           # reload the HAL plug-ins
# 10.6
sudo make -C tools/legacyhal install-shim-ahp    # /Library/Audio/Plug-Ins/HAL/asfwhal_ahp.plugin
sudo killall coreaudiod                           # once: see below
# relaunch the audio app (each process loads the plug-in itself)
```

On 10.6 the default output device is arbitrated by coreaudiod, against the
devices of its own copy of the plug-in. A coreaudiod that was started before
the plug-in was installed does not know the device: selecting it in Sound
preferences then has no effect and players that follow the default (iTunes)
stay on the built-in output. Restart coreaudiod once after installing (launchd
brings it back), or reboot. The device can be the default output only -- not
the default input and not the alert-sound device, since one process at a
time can run IO.

The device appears in Audio MIDI Setup / Sound preferences as the DICE
nickname (e.g. "INT202"), transport FireWire, 2 in / 2 out, with the six
INT202 rates. Select it as the output device and play anything.

Check without a player (`check/halplay.c`, built with the system compiler):

```sh
make -C tools/legacyhal halplay CC=/usr/bin/gcc-4.2   # 10.15: plain `make -C tools/legacyhal halplay`
tools/legacyhal/check/halplay -l                      # devices the HAL publishes in this process
tools/legacyhal/check/halplay -s 10                   # 10 s sine through the ASFW device's IOProc
tools/legacyhal/check/halplay -r 44100 -s 10          # set the nominal rate first
```

It prints callbacks, buffer size, sample-time discontinuities and the rate
measured from the output time stamps (expect the device rate within a few
ppm of nominal). With no daemon reachable the shim still publishes a
placeholder device ("FireWire audio", same UID `ASFW-DICE`) that runs
silent on the host clock.

`asfwaudiod --help` lists the knobs (`--ring-slots`, `--out-safety`,
`--in-lead`, `--tone` for a daemon-internal tone that bypasses the shim,
`--source-arx1` for the tool-tier clocking as a debugging comparison,
`--no-control`).

## What to look at when it does not work

The daemon's log is the same session record `legacyaudio` prints, plus:

* `control: client pid N (AudioServerPlugIn|AudioHardwarePlugIn) attached`
  — the shim reached the service. Missing on 10.15 ⇒ the plist is not in
  `/Library/LaunchDaemons` (session-domain daemons are invisible to
  coreaudiod) or the `AudioServerPlugIn_MachServices` name differs.
* `control: IO started (client pid N)` / `IO stopped` — StartIO/StopIO.
  `IO refused: another client holds the device` is the 10.6 single-client
  policy in action.
* `daemon: device info published: 48000 Hz, 2 out / 2 in, caps=0x7e ...` —
  the first bring-up; the shims' formats come from this.
* The heartbeat's `ir[...]` block is the device-TX observation; `est=`
  near the nominal rate ⇒ the device transmits and the cache fills. The
  control page counters (`replay_flips`, `replay_late`, `replay_fallback`,
  `underrun_frames`, `dll_resets`) are the anomaly-only telemetry; the
  M2.9 TUI will show them live, until then read them from the log at
  teardown.
* Shim-side: the 10.15 shim logs to coreaudiod's stderr (unified log:
  `log stream --predicate 'process == "coreaudiod"' --info | grep asfwhal`),
  the 10.6 shim to syslog (`Console.app` → system.log, `asfwhal_ahp`).

## Not in this milestone

MIDI; more than one device; HAL volume/mute controls (the INT202 has none in
the standard DICE registers); 10.5.8 rungs (the AHP side is 10.5-compatible
by construction, untested); the daemon-side N-client mixer for 10.6.
