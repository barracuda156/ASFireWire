# dclprobe

A standalone probe that answers whether ASFW's audio stack can sit on
`IOFireWireFamily`'s userspace isochronous API (NuDCL, via `IOFireWireLib`)
instead of ASFW's own OHCI transport.

This is the experiment that gates the legacy-macOS port. If it comes back
clean, the upper stack (AVC, SBP-2, DICE/BeBoB/Oxford, Config ROM, CIP/AM824
framing — roughly 52k lines) can be carried across and the OHCI transport
simply left out of the build. If it comes back dirty, the port needs a
different plan.

It links nothing from ASFW and is not part of any ASFW build.

## Why this exists

On 10.6 and 10.15 the FireWire *bus* stack already works — Apple's
`IOFireWireFamily` is present and maintained-enough. What is missing on those
systems is *device* support: the vendor drivers for DICE, BeBoB and Oxford-class
interfaces are proprietary, unmaintained, absent for some OS versions, or exist
only as unbuildable binaries.

So the port should not reimplement the transport. It should implement
`ASFWDriver/Async/Interfaces/IFireWireBus{Ops,Info}.hpp` on top of
`IOFireWireLib` and keep everything above it. That interface already has one
production implementation and six independent implementations in ASFW's test
suite, so it is known-substitutable.

The one part that does **not** obviously carry across is isochronous I/O.
ASFW's timing design assumes direct descriptor-level visibility into the OHCI
DMA rings. Through NuDCL you get a per-packet timestamp and status word written
into shared memory, plus optional callbacks — similar, but not identical, and
delivered by a kext whose OHCI half (`AppleFWOHCI`) is closed source. Hence a
probe rather than an assumption.

## Building

Plain Makefile, no configure step, no third-party dependencies. Everything is
overridable on the command line, nothing is hardcoded — no prefix, no SDK path,
no `-arch`, no compiler.

```sh
make                    # build the probe (needs a macOS SDK)
make check              # host checks only — no SDK, runs on any OS
make install            # honours DESTDIR and PREFIX
```

Packager-style invocation works as expected, since command-line variables
override the makefile's `?=` defaults while the required flags are appended
separately:

```sh
make CXX=... CXXFLAGS="..." CPPFLAGS="..." LDFLAGS="..." PREFIX=...
make install DESTDIR=... PREFIX=...
```

`CXXSTD` defaults to `c++11` and `ARCHFLAGS` is empty; set either if you need
something else. The sources are C++11 and deliberately stay there — this has to
build under both MacPorts GCC and Xcode clang, and nothing here benefits from a
newer standard.

### Toolchain constraints this respects

- **No ObjC blocks, no ARC, no ObjC at all.** GCC has no blocks support.
  `IOFireWireLib` turns out to be entirely block-free — every callback is a
  plain C function pointer — so nothing here needs them. Verified two ways:
  zero block syntax across all 23 of its public headers, and both toolchains
  now compile the probe.
- **No libdispatch.** Not needed; the RT path is a pthread under
  `THREAD_TIME_CONSTRAINT_POLICY`. If a later version wants libdispatch on
  10.6, use the `dispatch_*_f` function-pointer API, not the block variants.
- **No 64-bit atomics.** Counters shared across threads are 32-bit and
  single-writer, so 32-bit PPC does not drag in libatomic.

## Running

```sh
./dclprobe --sched-only --seconds 20     # scheduling ceiling only, no FireWire
./dclprobe --seconds 30                  # full probe at 48 kHz
./dclprobe --rate 44100 --seconds 30     # 640-packet cadence period
./dclprobe --callbacks                   # compare callback delivery vs polling
./dclprobe --notify-cost 1000            # price a Notify() round trip
./dclprobe --be-headers                  # PPC: big-endian user headers
```

Start with `--sched-only`. It touches no FireWire resources, so it runs on any
Mac — including one with no FireWire controller — and answers the question that
can sink the whole approach on its own.

**`--speed 2` (S400) is mandatory on FW800-class controllers.** The default
channel-preference speed negotiates to the talker's hardware max; on FW800
hardware that is S800, and `AppleFWOHCI`'s userspace S800 IT path neither
arms nor tears down cleanly — the teardown poisons every later isoch client
until reboot. No Apple NuDCL client ever transmits above S400. See
"Resolution" below for the full story.

```sh
./dclprobe --remote-port --speed 2 --update-list --dcl-flags --seconds 15
                                          # the confirmed design: S400,
                                          # ratio ~1.0, CYCLE_TIMER stamps
```

### The AVS experiment ladder (parked-ring bisect)

The plain probe's ring is accepted end-to-end but never executes, on both
targets (`AVS_DIFF.md` has the full analysis). The ladder flags each replicate
one difference against Apple's known-good NuDCL transmitter
(`UniversalTransmitter.cpp`, FireWire SDK 26). Run in order, stop at the first
run that transmits:

```sh
./dclprobe --start-on-second             # S1: cycle-match start (prime suspect)
./dclprobe --avs-shape                   # S2: open-tail program + overrun DCL
                                         #     + notify sweep + runtime re-aim
./dclprobe --dcl-flags                   # S3: kNuDCLDynamic|kNuDCLUpdateBeforeCallback
./dclprobe --start-on-second --avs-shape --dcl-flags   # converge on a replica
./dclprobe --remote-port                 # S5: AVS-style listener on the channel
./dclprobe --no-open                     # S6: session-less local node
./dclprobe --start-on-second --avs-shape --dcl-flags --remote-port --no-open
                                         # literal-replica convergence
```

**Resolution (2026-08-11): the entire ladder is exonerated — the killer was
transmit speed, not program shape.** `dclprobe` defaulted to
`kFWSpeedMaximum` as its channel-preference speed, which negotiates to the
talker's hardware maximum — S800 on the FW800-class controllers on both
benches (G5 Shasta, FW800-era mini). No Apple NuDCL client (including the
`UniversalTransmitter.cpp` this ladder replicates) ever transmits above S400,
and `AppleFWOHCI`'s userspace S800 IT path neither arms nor tears down
cleanly — the teardown poisons every later isoch client until reboot, which
is what made the park look permanent and rig-wide. `--speed 2` pins S400;
with it, **the plain, unmodified probe (immediate start, compile-time-closed
ring, zero Notify) transmits** — S1–S7 were never the problem. Full trail:
`AVS_DIFF.md`'s "ROOT CAUSE FOUND" / "CHAPTER CLOSED" / "PROBE COMPLETE"
entries; cross-platform confirmation on 10.15/x86_64 in the "10.15 mini
confirmation" entry.

The flags are orthogonal and freely composable — that is what made the bisect
attributable, even though the true variable turned out to live in channel
allocation (`AllocatePort` speed), an axis the ladder never ranked. S4
(user-header mask shrunk to SY+TAG only, matching AVS) is not a flag: it is
the new default; `--own-header` claims speed, channel, tcode and data_length
instead, as the explicit deviation.

Notes for reading an `--avs-shape` run:

- The steady state is **not** Notify-free in this mode: each segment-end
  callback refills its segment and re-aims the virtual ring with
  `kFWNuDCLModifyNotification` / `kFWNuDCLModifyJumpNotification`, exactly as
  AVS does. It answers "does the AVS topology run", not "does the baked ring
  idle cheaply" — if it runs, peel back toward the plain probe.
- Timestamps land on segment-end DCLs only, so the expected stamp rate is
  `8000 / group` per second; the report adjusts its expectation.
- Segment size is `--group` cycles (default 6 ≈ 750 µs). AVS itself uses
  3 × 1000-cycle segments; `--group 1000 --ring 3000` replicates that geometry
  literally if the finer default behaves differently.
- The **overrun DCL firing even once proves the program executed** — in this
  bisect that is a headline result, not an error.
- A pre-start notify sweep failure is reported but not fatal (AVS also only
  logs it); an earlier probe observed `0xe00002e2` (`kIOReturnNotPermitted`)
  for a Notify on a non-running program, and whether the branches still reach
  the kernel is precisely part of what the run measures.

## Reading the output

### Scheduling

ASFW's TX geometry (`ASFWDriver/Shared/Isoch/AudioTimingGeometry.hpp`) sets the
budget this must fit inside:

| Constant | Value | Meaning |
|---|---|---|
| `kTxPacketsPerGroup` | 6 | 750 µs service cadence |
| `kTxHardwareRingPackets` | 48 | 6 ms of DMA runway |
| `kSchedulingJitterFrames` | 64 | 1.33 ms of jitter tolerance @ 48 kHz |

- **`time-constraint policy: GRANTED`** is required. If it is REFUSED, a
  userspace driver cannot meet the cadence on this machine and everything below
  is moot.
- **p99 wake lateness** must sit well inside 1.33 ms. This is the number that
  decides whether a userspace FireWire audio driver is viable at all.
- **overruns** should be zero. Non-zero means the tick could not keep up.

### Packets

- **ratio** near 1.0 means the ring transmitted continuously. The probe never
  calls `Notify()` on the hot path, so a good ratio is direct evidence that a
  cadence-baked ring runs on buffer writes alone — which is the property the
  whole port design leans on.
- **max new per tick** approaching the ring length means the RT thread nearly
  lapped the hardware: either the runway is too short or scheduling is too
  loose. It should sit near `period_us / 125`.

### Timestamp encoding

The DCL timestamp is a bare `UInt32` and the available headers do not document
its layout, so the probe does not guess. It reports both plausible decodings —
OHCI descriptor `timeStamp` (3-bit seconds + 13-bit cycle count) and full
`CYCLE_TIMER` (7/13/12) — and measures the per-slot lap delta for each.

A slot is revisited exactly once per ring lap, so **the correct decoding is
whichever row clusters tightly on the ring length.** The other will be noise.

### Cadence

The probe prints the cadence period — the smallest ring that can be pre-baked
with fixed headers and still be seamless. This is a real design input:

| Rate family | SYT_INTERVAL | Cadence period |
|---|---|---|
| 32 kHz | 8 | 2 packets (0.25 ms) |
| 44.1 / 88.2 / 176.4 kHz | 8 / 16 / 32 | **640 packets (80 ms)** |
| 48 / 96 / 192 kHz | 8 / 16 / 32 | 4 packets (0.5 ms) |

The 44.1 kHz family needs an 80 ms ring for a fully baked cadence — far longer
than ASFW's current 48-packet (6 ms) TX ring. That is a benign geometry change,
but it has to be a deliberate one.

SYT_INTERVAL values are cross-validated with Linux
`references/linux-sound-firewire-stack/amdtp-stream.c:138-147`
(`amdtp_syt_intervals[]`). Rates above 48 kHz *require* the larger interval: at
96 kHz a cycle carries 12 frames, so an 8-frame packet cannot keep up and no
valid cadence exists. The probe rejects that configuration rather than silently
drifting.

## What is verified, and what is not

`make check` covers the platform-free half — cadence arithmetic, the
SYT_INTERVAL table, header and mask construction, endian helpers, timestamp
field widths. It runs on any host and currently passes.

The Mac-only translation units were first compiled at v0.1.1 against real SDKs
on both targets (MacPorts GCC 16 / `-arch ppc` on 10.6, clang / x86_64 on
10.15). Two errors were found and fixed; both are worth knowing about because
they generalise to the wider port:

- **`NuDCLCallback` is `void (*)(void*, NuDCLRef)`** — refcon *and* the DCL that
  fired. The single-argument `IOFWDCL::Callback` at `IOFWDCL.h:103` is the
  kext-internal type and is not what the userspace pool takes. Reading the OSS
  kext drop is not a substitute for the installed SDK headers.
- **`UInt32` is `unsigned long` on 32-bit PowerPC**, but `unsigned int` on
  x86_64. Same width, distinct types, so `uint32_t*` will not convert to
  `UInt32*` and the error appears only on the PPC build. Casting would compile
  but would violate strict aliasing once the kernel writes those words as
  `unsigned long` — at `-Os` under GCC 16 that is a live hazard, not a
  formality. **Anything crossing an Apple API boundary must use the Apple
  type.** `wire_math.*` deliberately keeps `uint32_t` and stays free of both
  `MacTypes.h` and this whole problem.

The original inference list (v0.1.x) is now almost entirely resolved by the
AVS diff (`AVS_DIFF.md`, sources in `references/FireWireSDK26/`) — kept here in
answered form because each answer generalises to the wider port:

1. **`data_length`: answered by policy — don't claim it.** The known-good
   client masks the second header quadlet to zero entirely; the engine owns
   data_length (and tcode, channel, speed). The probe's default mask is now
   SY+TAG only; `--own-header` restores the old claim-everything behaviour.
2. **Header byte order: answered — host order.** AVS stores plain host-order
   `UInt32` values on both PPC and i386; the header words are numeric values,
   not wire bytes. `--be-headers` survives as an experiment flag only.
3. **`kIOFireWireDeviceInterfaceID_v6` availability on the 10.6 SDK.** Known
   good: both targets compiled against it.
4. **`SetDCLFlags`: answered — the enumerators are real and the known-good
   client sets `kNuDCLDynamic | kNuDCLUpdateBeforeCallback` on every DCL**
   (`IOFireWireFamilyCommon.h:1073-1074`; AVS compiles against stock SDKs).
   `--dcl-flags` replicates it.
5. **`IOFWDCLNotificationType` enumerators: confirmed in use** — plus
   `kFWNuDCLModifyJumpNotification` specifically for branch-only changes, and
   a ≤30-DCL-per-Notify convention (`UniversalTransmitter.cpp:81`; the kernel
   caps at 64, `IOFWUserIsochPort.cpp:1175`).
6. **Cycle-matched start: now exercised via `--start-on-second`** — and
   AVS *never* starts immediately, which promoted this from "kept out of the
   measurement" to prime suspect S1.

Both items that were still open at the end of the AVS diff are now answered:

- **Which ladder rung un-parks the ring:** none of them — S1–S7 were all
  exonerated. The real variable was transmit speed, an axis outside the
  ladder entirely: `dclprobe` defaulted to `kFWSpeedMaximum`, which
  negotiates to the talker's hardware max (S800 on both benches' FW800-class
  controllers), and `AppleFWOHCI`'s userspace S800 IT path neither arms nor
  tears down cleanly — the teardown poisons every later isoch client until
  reboot. `--speed 2` pins S400 and the plain, unmodified probe transmits.
  See "Resolution" in the AVS ladder section above, and `AVS_DIFF.md`'s
  "ROOT CAUSE FOUND" / "CHAPTER CLOSED" entries.
- **Timestamp encoding:** full `CYCLE_TIMER` (7-bit seconds / 13-bit cycle /
  12-bit offset), offset cycle-quantized to zero — confirmed by a per-slot
  lap delta clustering exactly on the ring length, on both 10.5.8/PPC and
  10.15/x86_64. The OHCI descriptor-style 3-bit-seconds decoding is the
  wrong row; it never clusters. Timestamps only land on DCLs carrying
  `kNuDCLDynamic | kNuDCLUpdateBeforeCallback` — an update list alone does
  not gate them (measured directly on both targets: `--update-list` without
  `--dcl-flags` stays dark).

The final design package — S400 pinned via `--speed 2` (never
`kFWSpeedMaximum`), immediate start, a compile-time-closed ring, zero
`Notify()` on the hot path, and the flag pair above wherever timestamps are
needed — is cross-platform confirmed: root-caused and fully characterized on
10.5.8/PPC (`AVS_DIFF.md`'s "PROBE COMPLETE" entry), then confirmed on
10.15/x86_64 (the "10.15 mini confirmation" entry). `AppleFWOHCI.kext` is
still closed source, so *why* S800 fails to arm/tear down cleanly and
*exactly* when timestamps are written relative to transmission remain
unreadable from source — measured facts, not derivations. What remains
outside this bench: an end-to-end listen test with the Weiss attached, and
integrating the design into ASFW's legacy AMDTP/audio TX path.

## Files

| File | Builds where | Contents |
|---|---|---|
| `wire_math.{hpp,cpp}` | anywhere | cadence, header/mask construction, timestamp decoding |
| `wire_math_test.cpp` | anywhere | host checks for the above (`make check`) |
| `rt_thread.{hpp,cpp}` | macOS | time-constraint thread, jitter sampling |
| `dcl_probe.{hpp,cpp}` | macOS | `IOFireWireLib` session, NuDCL ring |
| `main.cpp` | macOS | CLI and report |
