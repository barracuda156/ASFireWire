# legacyaudio

The M2.5/M2.6 composition root for the legacy-macOS port (10.6 PPC, 10.15
x86_64): streams audio — a host-generated test tone, or a WAV/AIFF playlist —
to a DICE audio device's RX stream 0 over a NuDCL isochronous ring at S400,
audible on the device's analog/digital output. M2.5 was the "Weiss end-to-end
listen test" owed since the dclprobe isoch-unpark chapter — the first time the
S400 NuDCL design (`tools/dclprobe`, `ASFWDriver/Isoch/Legacy/NuDclTxRing`)
faced a real receiver instead of a bus analyzer. M2.6 replaced the tone
generator with a real producer seam (see "File playback" below). See
`[[legacy-macos-port]]`, `ASFWDriver/Async/Legacy/BUILD_PLAN.md`'s "M2.5 plan"
and "M2.6 plan" for the frozen designs this file wires together, and its
"M2.5-E output" / "M2.6 output" sections for the runtime trail.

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
  header-only `AM824Encoder`), pulling samples from an `ISampleSource`
  (`sample_source.hpp`) — the tone, or the file FIFO;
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
not a mixer. Not in scope (per the M2.5/M2.6 plans): capture, MIDI payload,
rates above 48 kHz, resampling or downmixing, CoreAudio/HAL integration,
bus-reset stream recovery (a reset force-stops the ring; the tool reports and
tears down cleanly — recovery is M2.7).

Since M2.8-C the session machinery (`BringUpDevice` / `RunStreamSegment` /
`RunAudioSession`) lives in `audio_session.{hpp,cpp}`; `main.cpp` is the CLI
over it, and `tools/legacyhal/daemon` compiles the same file by reference with
its hooks installed (see `tools/legacyhal/README.md`). With every hook at its
default the tool behaves exactly as before.

Always links `../../legacy/libasfwlegacy.a` plus `tools/dclprobe/rt_thread.{hpp,cpp}`
and `wire_math.{hpp,cpp}` **by reference** (compiled here from dclprobe's own
files, not copied — dclprobe stays frozen and standalone; this tool may point
at its files, never the other way around).

## Building

```sh
make                    # needs a macOS SDK; builds libasfwlegacy.a first if needed
make check              # host checks -- no SDK, runs on any OS
make CXX=... CXXFLAGS="..." LDFLAGS="..." PREFIX=...   # packager-style
make install DESTDIR=... PREFIX=...
```

Same `?=`-everywhere contract as every Makefile under `legacy/` and `tools/`.
`make check` builds and runs two host binaries directly from the sources (no
mocks, no frameworks — everything they cover is platform-free):

- **`encoder_test`** — 48 kHz's exact 4096-tick SYT deltas, 44.1 kHz's
  441-in-640 blocking data/empty tiling (the 147-phase machine) landing
  exactly on a whole ring lap, DBC/no-data-packet rules, `BuildSlotPattern`
  rejecting a ring length that doesn't close the cadence, and the M2.6 source
  seam: an unbound source and a source that runs dry mid-packet both produce
  AM824 MBLA silence (`0x40000000`) for the shortfall while the packet keeps
  its full blocking-mode length, negative samples keep their 24-bit two's
  complement under the label, and a source of the wrong width is refused.
- **`source_test`** — the M2.6 producer seam: WAV/AIFF/AIFF-C parsing from
  byte-level containers built in memory (including the 80-bit IEEE-extended
  sample rate against the spec's own golden encodings), 16/24-bit conversion
  and sign extension on both endian paths, every refusal path, the SPSC
  FIFO's wrap integrity over thousands of laps, underrun-vs-tail accounting,
  a threaded producer/consumer stress run, the channel maps, and the producer
  end to end over real temp files (gapless file-to-file continuity, looping,
  rate/downmix refusals).

Both print `all checks passed` (or a failure count) — run them after any
change to the encoder or the producer seam, before touching real hardware.

## Running

```sh
./legacyaudio                       # 30s, 48kHz, 440Hz tone, ARX1 sync (default)
./legacyaudio --rate 44100          # 44.1kHz session
./legacyaudio --seconds 60          # longer soak
./legacyaudio --tone 1000 --amp 0.05
./legacyaudio side-a.wav            # play a file until it ends
./legacyaudio --rate 44100 track*.aiff   # a playlist, gapless, one session
./legacyaudio --loop --seconds 3600 loop.wav   # hour-long soak off a short file
./legacyaudio --keep-source         # leave device clock SOURCE alone (Linux snd-dice behavior)
./legacyaudio --settle 5            # slower bus / more devices, wait longer before scanning
./legacyaudio --help
```

`--settle` matches `legacyscan`/`legacydice`. There's no `--node`: like those
tools, it runs against the first device `DeviceProfiles` classifies as an
audio candidate.

## File playback (M2.6)

Files come from `--file PATH` (repeatable) or bare paths; with none, the tool
plays the M2.5 test tone exactly as it always did. What plays:

| Container | Accepted |
|---|---|
| WAV | PCM 16/24-bit LE, `WAVE_FORMAT_PCM` or `WAVE_FORMAT_EXTENSIBLE` with the PCM SubFormat GUID |
| AIFF | 16/24-bit BE |
| AIFF-C | compression `NONE`/`twos` (BE) or `sowt` (LE — what macOS writes) |

Everything else is refused **by name** at open time (IEEE float, 8/32-bit,
`ima4` and friends, RF64). **No resampling and no downmixing**: a file whose
rate differs from `--rate` is refused with both rates printed, and a file with
more channels than the device accepts is refused rather than folded down. The
whole playlist is validated *before the bus is opened*, so a typo'd path never
costs an `OWNER` claim on the device.

Channel mapping follows the device's `RX_NUMBER_AUDIO`: equal counts copy
straight through, a mono file is replicated to every device channel, and a
file narrower than the device fills the first N channels and silences the
rest.

The seam itself is the point of the milestone (`BUILD_PLAN.md`, "M2.6 plan"):
a decoding thread (`file_producer`) pushes into a lock-free SPSC FIFO
(`sample_fifo`, `--fifo-ms`, default 250 ms) that the RT filler pulls from —
all I/O and all allocation on the producer side, nothing but a `memcpy` on the
RT side. M2.8's CoreAudio daemon replaces the producer and keeps everything
else. Two behaviors are worth knowing:

- **Underruns never stall the ring.** Whatever the FIFO cannot supply is sent
  as AM824 silence (the same thing Linux transmits with no PCM substream
  running, `amdtp-am824.c:209-220`), counted in frames and in contiguous
  events, and reported. A run with any underrun frames **fails** — the bar is
  gapless playback, and every underrun frame is silence the device actually
  received.
- **Playback starts where the device starts listening.** The encoder is left
  on silence through prefill and the sync lap, and switched to the FIFO at
  `GLOBAL_ENABLE`; otherwise the first 8 ms (48 k) or 160 ms (44.1 k) of the
  album would have been transmitted at a device that was not yet enabled. At
  the end, the shortfall after the last frame is counted as *tail*, not
  underrun, and the tool waits two ring laps before tearing down so the last
  frames actually leave.

`--seconds` keeps its tone meaning (default 30); with a playlist the default
is "until the audio ends", and an explicit `--seconds` only shortens it.
`--loop` repeats the playlist, which is what makes an hours-long soak possible
from a short file.

**Ctrl-C is a clean stop, in every mode**: the first `SIGINT` breaks the
monitor loop and runs the full teardown (filler → `RX_ISOCHRONOUS=-1` →
`GLOBAL_ENABLE=0` → ring → clock restore → `OWNER` release), so the device is
left the way it was found; a second one takes the default action and kills the
process. Killing an unbounded run any other way leaves `OWNER` claimed and the
device enabled, which the next run then has to fight.

## Rates (M2.7)

`--rate` accepts all six INT202-capped PCM rates (32k stays out — the caps
register has no bit 0); tone mode requests any of them, caps-gated at run
time exactly as today (`device caps lack the requested rate` if not). File
mode has no rate flag: the session rate is the file's rate, refused if the
device doesn't cap it (see "File playback" above) — no resampling, no
downmixing, ever.

The six rates collapse onto two proven wire families — 44.1 and 48 — so the
ring geometry, `SytSequence` cadence and NuDCL slot pattern only ever exist
in two proven shapes, never six (`BUILD_PLAN.md`'s "M2.7 plan", "the
rate-matrix gift"):

| PCM rate | wire SFC | SYT_INTERVAL | q/block | packet (CIP+payload) | family / ring |
|---|---|---|---|---|---|
| 44.1 k | 1 | 8 | 2 | 72 B | 44.1 / 640 |
| 48 k | 2 | 8 | 2 | 72 B | 48 / 64 |
| 88.2 k | 3 | 16 | 2 | 136 B | 44.1 / 640 |
| 96 k | 4 | 16 | 2 | 136 B | 48 / 64 |
| 176.4 k | 3 (dual-wire) | 16 | 4 | 264 B | 44.1 / 640 |
| 192 k | 4 (dual-wire) | 16 | 4 | 264 B | 48 / 64 |

Above 96k the DICE firmware runs AMDTP **dual-wire**: the wire carries the
stream at half the PCM rate, packed two frames per data block instead of
one, in channel-major pairs (`[ch0_A, ch0_B, ch1_A, ch1_B, ...]`) — a DICE
family quirk (Linux `dice-stream.c:163-195`; disabled only for M-Audio/Avid,
which this device is not). The encoder derives wire rate, the dual-wire
flag, FDF and `SYT_INTERVAL` from the PCM rate you pass — there's no
separate dual-wire flag to set. `SYT_INTERVAL` 32 never appears on a DICE
wire: the classic SFC table's "176.4/192k → interval 32" row is unreachable
here by construction.

## Recovery (M2.7)

The default is self-recovery: a bus reset or a cable yank/replug mid-play is
survived, not fatal. `--no-recover` restores the old fail-fast behavior for
debugging.

Detection is three edges, any of which triggers recovery: the ring's
force-stop counter moving (a bus reset the OHCI hardware already reacted
to), a stale-generation register-op failure, and a hot-plug observer on the
bus's IOKit matching thunks (device departure/arrival, forwarded on the same
run-loop thread the ring API requires — a false-positive departure, e.g. any
other device on the bound bus leaving, just costs one harmless re-arm).

On any of these the tool quiesces (stop the RT filler, stop and destroy the
ring, swap the encoder back to silence — no writes land in the old bus
generation) and then loops, unbounded, with each phase internally
time-bounded: rescan → re-route the device by GUID → OWNER re-claim (accepts
the prior claim, `NO_OWNER`, or refuses a genuinely foreign claim) →
re-apply `CLOCK_SELECT` only if the readback differs → re-read the RX layout
→ rebuild the ring → resume. A `waiting for the device (Ns) -- replug is
fine, Ctrl-C aborts` line prints every 5 s while waiting for the device to
come back; Ctrl-C aborts the wait, same two-stage semantics as everywhere
else in the tool.

What survives a segment: the file producer and its FIFO position are
untouched by a segment teardown (the filler is stopped, so nothing pulls, so
recovery cannot pollute the underrun counters) — playback resumes exactly
where the wire stopped. Up to one ring lap of already-encoded audio (8 ms at
48k / 80 ms at 44.1k) is lost with the old ring; accepted, because a reset
glitches audio at the device regardless. START-BEFORE-ENABLE (see "What it
is" above) is preserved verbatim across every recovery: a recovery ring is
prefilled and observes real timestamps before `RX_ISOCHRONOUS` +
`GLOBAL_ENABLE` are rewritten, exactly like session start.

The closing totals line gains `recoveries=N` — zero on a clean run, nonzero
whenever the stream survived a reset or replug.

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

- In file mode, first the playlist pre-flight: `playlist: N file(s), S s at R
  Hz`, then one line per file (`path: WAV 24-bit LE, 2 ch, NNN frames`). A
  refusal here exits before the bus is even opened.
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
- Every 2 s: `t=Ns refills=... callbacks=... forceStops=... gen=... status=LOCKED/UNLOCKED NNNNHz ext=lock[...] slip[...]`,
  plus `fifo=readable/capacity under=N` in file mode.
  Steady state: `refills` tracks the cycle rate (≈8000/s), `callbacks` is a
  sparse liveness count (125/s), `forceStops` and slip bits stay 0, no
  `tx[lateFlips=... cycleBreaks=... resyncs=...]` group appears (it prints
  only when a stamp anomaly was counted), `fifo` sits near capacity and `under` stays 0 —
  anything else means the stream isn't healthy. A `fifo` figure that sags
  toward zero is the producer losing the race, which is the one thing that
  turns into audible silence.
- On exit: RT scheduling report (`ticks=... overruns=... wake lateness
  p50/p99/max`, the dclprobe format), stream totals, and in file mode a
  `source: decoded=... played=... underruns=... tail=... files=...` line, then
  `== ...: session completed cleanly ==` or `session FAILED: <reason>`.

## Runtime-verified

The M2.6 file path ran on the 10.15 mini on 2026-08-14 (WAV playback,
user-confirmed) and was exercised well past the original album-side bar by
the 2026-08-19 M2.7-E runs: 96k and 192k files played to the end with
`under=0`, and looped file mode carried both yank/replug rungs — see
`BUILD_PLAN.md`'s "M2.6-E output" and "M2.7-E output" sections for the full
trail. The G5 rung stays owed. The M2.5 tone path below is unchanged by M2.6
and stays the reference for what the transport does.

Both M2.5 rungs against a real Weiss INT202, 10.15 x86_64 (mini), 2026-08-11:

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

**Deferred, not yet run:** the M2.6 file-playback rung on the 10.6/PPC (G5)
(see "Runtime-verified" above — the mini side ran; the flagless default is
correct on the G5 too, per the same amendment — no G5-specific code path
exists) and an optional extended soak (`--keep-source`, 48 kHz, ~300 s) to
see whether the internal-clock drift that beeped at 44.1 kHz within 30 s
eventually surfaces at 48 kHz over a longer window (pure curiosity — ARX1 is
already the shipped default regardless of the answer).

### M2.7 — mini, 2026-08-19 (rates + recovery)

The full trail (counters, log names, generation numbers) lives in
`BUILD_PLAN.md`'s "M2.7-E output" section — summarized here as rows, not
restated.

| Rung | Result |
|---|---|
| 88.2 k | Open — the only capped PCM rate not yet run; both of its mechanisms (the 44.1-family ring, SYT-16) are hardware-proven via the 176.4k and 96k rungs below |
| 96 k | PASS — tone, 15 s clean (run twice); `lock[ARX1] slip[none]`, `mismatches=0` |
| 176.4 k | PASS — tone, 30 s clean, dual-wire; `lock[ARX1] slip[none]`, `mismatches=0` |
| 192 k | PASS — file to EOF, `under=0`, dual-wire; `lock[ARX1] slip[none]`, `mismatches=0` |
| yank/replug, 48 k (SYT-8) | PASS — audible resume, user-confirmed |
| yank/replug, 96 k (SYT-16) | PASS — full-reboot recovery variant (the INT202 power-cycles on unplug and forgets rate/source/owner); resumed segment LOCKED 96000 Hz `under=0` |
| soft bus reset | DEFERRED — no second FireWire device available on the INT202's own bus at this rig |

**Rig constraint, not a driver limitation:** rates above 48k are verified at
the register level only — `CLOCK_SELECT` accepted, `STATUS` LOCKED at the
full PCM rate, `lock[ARX1] slip[none]`, `under=0`. The mini's DAC (Esoteric
D-30) locks 32/44.1/48k only, so nothing above 48k is audible on this rig
regardless of what the wire is doing.
