# legacyaudio

The M2.5 composition root for the legacy-macOS port (10.6 PPC, 10.15 x86_64):
streams a host-generated stereo test tone to a DICE audio device's RX stream 0
over a NuDCL isochronous ring at S400, audible on the device's analog/digital
output. This is the "Weiss end-to-end listen test" owed since the dclprobe
isoch-unpark chapter — the first time the S400 NuDCL design (`tools/dclprobe`,
`ASFWDriver/Isoch/Legacy/NuDclTxRing`) faced a real receiver instead of a bus
analyzer. See `[[legacy-macos-port]]`, `ASFWDriver/Async/Legacy/BUILD_PLAN.md`'s
"M2.5 plan" for the frozen design this file wires together, and its
"M2.5-E output" section for the runtime trail summarized below.

## What it is

Discovery + DICE control exactly as `tools/legacydice` (`ROMScanner` +
`DeviceRegistry` + `DeviceManager`, audio-candidate gate, `GLOBAL_OWNER`
64-bit compare-swap claim, kernel-allocated notification address space) —
see that tool's README for the claim recipe and vendor-kext-contention notes,
not repeated here. On top of that control session, `legacyaudio` additionally:

- selects the requested sample rate (and, by default, the ARX1 clock source —
  see "Clock source" below) via `GLOBAL_CLOCK_SELECT`, the same
  `--toggle-rate` recipe `legacydice` proved;
- reads RX stream 0's register layout (`RX_NUMBER`/`RX_SIZE`/
  `RX_NUMBER_AUDIO`/`RX_NUMBER_MIDI`) per Linux `dice-stream.c`'s
  `get_register_params`;
- builds a `NuDclTxRing` (the dclprobe-proven S400 closed-ring design,
  `ASFWDriver/Isoch/Legacy/NuDclTxRing.{hpp,cpp}`) sized for the session rate
  (48 kHz: 64 slots / 8 ms; 44.1 kHz: 640 slots / 80 ms — both wire-proven on
  both targets, see `BUILD_PLAN.md`'s M2.5 decision 8);
- encodes a blocking-mode AM824/CIP stream (`amdtp_tx_encoder.{hpp,cpp}`, a
  tool-local port of Linux's `calculate_syt_offset` SYT machine over the
  shared `Audio/Wire/IEC61883` primitives — `CipHeaderBuilder`, `DbcCounter`,
  header-only `AM824Encoder`);
- starts the ring **before** pointing the device at the channel (`BUILD_PLAN.md`
  decision 5: prefill carries `SYT_NO_INFO`, real timestamps land once the RT
  filler observes the first hardware stamps, only then is `RX_ISOCHRONOUS` +
  `GLOBAL_ENABLE` written — the device never sees the unsynced prefill);
- prints a 2-second status heartbeat (`GLOBAL_STATUS` lock/rate,
  `GLOBAL_EXTENDED_STATUS` per-source lock/slip bits, filler/ring counters),
  then tears everything down in reverse (filler stop → `RX_ISOCHRONOUS=-1` →
  `GLOBAL_ENABLE=0` → ring stop → restore clock select if changed → OWNER
  release → unregister notification space — `BUILD_PLAN.md` decision 7).

One device per run (the first DICE audio candidate found) — a bring-up tool,
not a mixer. Not in scope (per the M2.5 plan): capture, MIDI payload, rates
above 48 kHz, CoreAudio/HAL integration, bus-reset stream recovery (a reset
force-stops the ring; the tool reports and tears down cleanly — recovery is
M2.7).

Always links `../../legacy/libasfwlegacy.a` plus `tools/dclprobe/rt_thread.{hpp,cpp}`
and `wire_math.{hpp,cpp}` **by reference** (compiled here from dclprobe's own
files, not copied — dclprobe stays frozen and standalone; this tool may point
at its files, never the other way around).

## Building

```sh
make                    # needs a macOS SDK; builds libasfwlegacy.a first if needed
make check              # encoder host checks -- no SDK, runs on any OS
make CXX=... CXXFLAGS="..." LDFLAGS="..." PREFIX=...   # packager-style
make install DESTDIR=... PREFIX=...
```

Same `?=`-everywhere contract as every Makefile under `legacy/` and `tools/`.
`make check` builds `encoder_test` against `amdtp_tx_encoder.cpp` and the
shared `IEC61883/{CipHeader,DbcCounter}.cpp` sources directly (no mocks, no
frameworks — the encoder and its dependencies are platform-free) and
verifies: 48 kHz's exact 4096-tick SYT deltas, 44.1 kHz's 441-in-640 blocking
data/empty tiling (the 147-phase machine) lands exactly on a whole ring lap,
DBC/no-data-packet rules, and that `BuildSlotPattern` rejects a ring length
that doesn't close the SYT machine's cadence. `./encoder_test` on its own
prints `encoder_test: all checks passed` (or a failure count) — run it after
any encoder change before touching real hardware.

## Running

```sh
./legacyaudio                       # 30s, 48kHz, 440Hz tone, ARX1 sync (default)
./legacyaudio --rate 44100          # 44.1kHz session
./legacyaudio --seconds 60          # longer soak
./legacyaudio --tone 1000 --amp 0.05
./legacyaudio --keep-source         # leave device clock SOURCE alone (Linux snd-dice behavior)
./legacyaudio --settle 5            # slower bus / more devices, wait longer before scanning
./legacyaudio --help
```

`--settle` matches `legacyscan`/`legacydice`. There's no `--node`: like those
tools, it runs against the first device `DeviceProfiles` classifies as an
audio candidate.

## Clock source: ARX1 sync-to-stream is the default

A cycle-timer-paced sender (this tool) has exactly one topology where its
timing is authoritative: the device slaving to the stream it receives. Every
other topology has the device's own crystal racing the host's, and something
has to give. `--source-arx1` selects the device's ARX1 input (its receiver
for *our* incoming stream) as its `GLOBAL_CLOCK_SELECT` source; the write is
attempted **even when `GLOBAL_CLOCK_CAPABILITIES` doesn't advertise the bit**
(`0x01000000`) — the INT202's firmware under-reports its caps
(`0x1000007e` = internal-only) but accepts the write anyway, matching
snd-firewire-ctl-services' documented behavior for this device family
(`protocols/dice/src/weiss/normal.rs`, `WeissInt203Protocol`). The readback
arbitrates: if the device refuses, the tool falls back to a rate-only select
and prints why. The original select is always restored on exit.

**This is now the default**, with `--keep-source` as the opt-out
(`--source-arx1` is accepted for compatibility, now a no-op). See
`BUILD_PLAN.md`'s M2.5 decision-6 amendment for the full runtime evidence —
briefly: on the device's internal clock, a bus-locked stream at 44.1 kHz
produced audible periodic noise (~3 times in 30 s) with every host-side
counter clean and no slip bit raised (an ARX-FIFO recenter, inaudible at
48 kHz only because it happens more slowly there); with ARX1 selected the
identical run was audibly clean for 60 s. **Scope: this default is TEMPORARY,
tool-tier only** — the HAL-tier end state (M2.8, Strategy B) is the reverse:
the device's clock is master and the host slaves its pacing to it. Do not
carry this default into HAL code once that milestone lands.

Note the distinction in the status heartbeat: `GLOBAL_EXTENDED_STATUS`'s
`lock[ARX1]` bit means the device's ARX1 *receiver* is frequency-locked to
our incoming stream — it is set whenever our TX is running cleanly,
independent of whether `GLOBAL_CLOCK_SELECT`'s *source* field actually points
at ARX1. A run can show `lock[ARX1] slip[none]` while the device is still
clocking itself from `internal` (source bits unchanged) — that combination is
exactly what the pre-default-flip 44.1 kHz beep run looked like.

## Reading the output

- `Open() ok. localNodeID=... generation=...`, then the same settle +
  discovery + scan lines as `legacydice`.
- Per session: pre-claim owner/caps/select line (same as `legacydice`, plus
  the vendor-kext hint if already claimed), `OWNER claimed (...)`, the clock
  select transition line (`clock select 0x... -> 0x... (accepted=yes/NO)`,
  or a `--source-arx1: caps ... do not advertise ARX1 -- attempting anyway`
  note first if applicable, or a `device refused ARX1 source (...) --
  continuing on the original source` fallback note), RX stream layout
  (`RX: N stream(s) (stride Q quadlets), stream 0: A audio + M MIDI`), ring
  start (`ring started: N slots, channel C at speed S400 (generation G)`;
  the tool refuses and aborts if the negotiated speed isn't S400 — the S8
  lesson), `device enabled -- streaming ...`.
- Every 2 s: `t=Ns refills=... callbacks=... forceStops=... gen=... status=LOCKED/UNLOCKED NNNNHz ext=lock[...] slip[...]`.
  Steady state: `refills` tracks the cycle rate (≈8000/s), `callbacks` tracks
  the ring's group-boundary count (ring/groupSlots × cycle rate), `forceStops`
  and slip bits stay 0 — anything else means the stream isn't healthy.
- On exit: RT scheduling report (`ticks=... overruns=... wake lateness
  p50/p99/max`, the dclprobe format) and stream totals, then
  `== ...: session completed cleanly ==` or `session FAILED: <reason>`.

## Runtime-verified

Both rungs against a real Weiss INT202, 10.15 x86_64 (mini), 2026-08-11:

| Rung | Result |
|---|---|
| 48 kHz | PASS — ring 64 slots, channel 0, S400, generation 22 stable; `lock[ARX1] slip[none]` throughout a run; refills/callbacks/forceStops/mismatches/overruns all on-design (0 anomalies); wake lateness p50 15 µs / p99 33 µs / max 190 µs (750 µs budget); clean teardown. **Tone audibly confirmed clean** (user-verified). |
| 44.1 kHz | Transport PASS on every host-side counter (`LOCKED 44100`, `lock[ARX1] slip[none]`, refills ≈8010/s, 0 mismatches/forceStops/overruns) but **audibly beeped** (~3 short noises in 30 s, ~10 s apart) with the device on its internal clock. Root-caused to the device's ARX-FIFO periodically recentering against our bus-locked stream (no slip bit — inaudible at the same mechanism's slower period at 48 kHz). Fix: default to `--source-arx1` (see "Clock source" above). **Re-run with ARX1 selected: 60 s audibly clean, zero beeps** — rung closed. |

Bonus finding: the DICE PLL held lock to our SYT stream for the full 60 s
ARX1 run — a real-device validation of the SYT-generation machine beyond the
host-side `make check` vectors.

Caveat carried forward: the time-constraint (real-time) thread policy for the
RT filler was **refused** by the 10.15 kernel in these runs (`RT filler:
time-constraint policy REFUSED (running best-effort)`) — best-effort
scheduling was sufficient at these ring sizes/cadences (wake lateness well
inside budget), but this is a minor follow-up, not yet root-caused. The
device's clock stayed on `internal` (`0x20c`) for the un-flagged 48 kHz runs
without an observed slip in a 30 s window; the 44.1 kHz result above is why
long unattended soaks should not rely on that.

**Rig note:** the mini's monitoring chain is mini → INT202 (DDC, FireWire →
AES) → an external DAC that locks its own PLL to the INT202's AES output —
downstream DAC re-lock behavior likely shaped the specific beep character
heard, though the root cause (device-side ARX-FIFO recenter) is INT202-side
and independent of what's downstream.

**Deferred, not yet run:** the 10.6/PPC (G5) rung (the flagless default is
now correct there too, per the same amendment — no G5-specific code path
exists) and an optional extended soak (`--keep-source`, 48 kHz, ~300 s) to
see whether the internal-clock drift that beeped at 44.1 kHz within 30 s
eventually surfaces at 48 kHz over a longer window (pure curiosity — ARX1 is
already the shipped default regardless of the answer).
