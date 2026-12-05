# Legacy-Port Build Wiring — Implementation Plan

Plan owner: Fable (Claude). Mechanical tasks are delegated to Sonnet-tier
sessions; every task below is tagged **[FABLE]** (judgment / design /
review) or **[SONNET]** (mechanical, with verbatim instructions). A Sonnet
session pointed at this file should work ONLY its own tagged tasks and obey
the Ground Rules at the bottom.

Goal: compile and run the ASFW *upper stack* (~30k lines: `ConfigROM/`,
`Discovery/`, `DeviceProfiles/`, later `Protocols/`) over the
runtime-verified `FireWireLibBusImpl` backend on the two legacy targets
(10.15 x86_64 clang, 10.6 PPC MacPorts GCC). The OHCI transport
(`Hardware/`, `Isoch/`, `Bus/`, `Async/` minus `Interfaces/`+`Legacy/`) is
**excluded from the build, never deleted** (see `[[exclude-dont-delete]]`).

## Milestones

- **M1 — `tools/legacyscan`:** full Config ROM scan (`ROMScanner` FSM),
  parse, `ConfigROMStore`, unit-directory discovery, `DeviceProfiles`
  match of the Weiss INT_202, on both targets. In set: `ConfigROM/`
  (minus `Local/` — local-ROM staging is OHCI shadow-register work the
  legacy OS's own kext already does), `Discovery/`, `DeviceProfiles/`,
  `Common/`, `Logging/`, `Async/Interfaces` + `Async/Legacy`, a legacy
  `ITimerScheduler`.
- **M2 — DICE control (`tools/legacydice`), REDEFINED 2026-08-09** —
  see the "M2 plan" section below. Was "AVC"; re-scoped after M1 closed,
  on two findings: (1) no AVC hardware exists on the bench (the Weiss
  INT_202 is DICE/TCAT, `unitSpecId=0x001c6a` vendor-specific, not
  `0x00A02D`; the enclosures are SBP-2; user: "no camcorders here"), so
  an AVC milestone would end review-only with no runtime rounds; (2) the
  user's stated value target is *audio devices* (Weiss / Metric Halo /
  Mytek class) — "without audio it remains a curiosity exercise" — and
  DICE control is the direct first step on that path.
- **AVC (deferred, unscheduled).** Design finding preserved for whenever
  AVC hardware appears: raw `CreatePseudoAddressSpace` FCP is **ruled
  out** — on the legacy OSes `IOFireWireAVC.kext` matches every AVC unit
  and its `IOFireWireAVCTargetSpace` owns FCP-response arbitration
  kernel-side; the designed userspace surface is `IOFireWireAVCLib`'s
  unit interface (`AVCCommand`/`AVCCommandInGeneration`,
  `references/IOFireWireAVC/IOFireWireAVCLib/IOFireWireAVCLib.h:244/258`),
  i.e. the substitution point would sit at/above ASFW's FCP layer
  (`AVCUnit` owns `FCPTransport` and implements `IAVCCommandSubmitter`,
  `AVCUnit.hpp:68`), not at raw address spaces.
- **M3 — SBP-2: stays on the roadmap, after audio** (user 2026-08-09):
  supporting FW enclosures is a natural part of a FireWire stack and
  worth doing — but the legacy OSes already drive SBP-2 disks natively,
  so it's a "nice to have" behind the audio work, not a value driver.
  Ordering: M2 (DICE control) → the audio chain M2.5–M2.9 (see
  "Audio-to-IRL roadmap" below, added 2026-08-11) → M3.
- **End goal on record (user, 2026-08-09): audio streaming.** Isoch
  transmit was parked pending a new information source; **RESOLVED
  2026-08-11** — root cause was transmit speed, not program shape (a
  default `kFWSpeedMaximum` request negotiates to S800 on FW800-class
  controllers, and `AppleFWOHCI`'s userspace S800 IT path neither arms nor
  tears down cleanly; pinning S400 with `--speed 2` runs cleanly,
  cross-platform confirmed on 10.5.8/PPC and 10.15/x86_64). Full trail
  `tools/dclprobe/AVS_DIFF.md`, design package `tools/dclprobe/README.md`,
  summary below in "Isoch un-park output". Isoch remains the acknowledged
  critical path after M2 — DICE control alone does not make sound; next
  step is legacy AMDTP/audio TX integration, then the Weiss back to PPC,
  then M3.
- **Out of scope:** `Protocols/DV` (isoch NuDCL transmit is no longer
  parked — see `tools/dclprobe/README.md` — but DV itself remains
  unscheduled and out of M1 scope regardless), `Bus/`, `Isoch/`, `Hardware/`,
  `Controller/` (except type-only headers), `UserClient/`, `Snapshot/`,
  `Diagnostics/` (M1 does not need metrics). `Audio/` is no longer
  wholesale out of scope: M2 pulls `Audio/Protocols/DICE/{Core,TCAT}`
  (control plane only — see the M2 plan's scope fence).

## Audio-to-IRL roadmap — M2.6–M2.9 (added 2026-08-11, user-directed)

M2.5 proves the wire path with a test tone. These four milestones take
it to a driver usable in real life on both legacy targets: plug the
Weiss in, system audio plays through it, the clocking is right, and a
basic control surface exists. **Each milestone opens with its own
plan-freeze (A-phase) session** — the M2/M2.5 precedent; what is
recorded here is scope, ordering, known design constraints, and what
MUST be reference-checked before implementation (wire-compat doctrine).
Ordering is strict — each rung reuses the previous rung's proven seam.
M3 (SBP-2) stays queued after M2.9.

- **M2.6 — real audio source (`legacyaudio` file playback):** play a
  PCM file (WAV 16/24-bit LE; AIFF 16/24-bit BE — the 10.6-native
  flavor; freeze decides the exact set) instead of the synthesized
  tone. No resampling: the file rate must match the session rate, else
  refuse with a clear message. The real deliverable is the **producer
  seam**: an RT-safe sample FIFO (producer thread reads and decodes
  off the hot path; the RT filler consumes) — the exact seam the M2.8
  daemon later hands to CoreAudio. Underrun policy: fill silence,
  count, report — never stall the ring. Bar: an album side plays
  gapless to the INT202 on both targets at 44.1 k and 48 k.
- **M2.7 — stream resilience + full rate matrix:** (a) **bus-reset
  recovery** — today a force-stop tears down; this rung re-arms:
  re-validate generation, re-claim OWNER (the stale-claim reassert is
  proven), restart the ring, re-enable, resume from the FIFO.
  Reference-check Linux's post-reset sequence first (`dice.c` bus-reset
  work + amdtp restart). (b) **Hot-plug** — departure = clean teardown
  (the FW-60 lesson in miniature: no view outlives its session),
  arrival = fresh session; the discovery backend already surfaces
  both. (c) **88.2/96/176.4/192 k** — SYT_INTERVAL grows to 16/32
  (`amdtp-am824.c` sfc table), ring geometry per rate, and the DICE
  dual-wire/EVT quirk territory (`dice-stream.c:163-171`) MUST be
  reference-checked; the INT202 caps claim all six rates. Bar:
  yank-and-replug mid-play recovers by itself; every capped rate plays
  clean.
- **M2.8 — CoreAudio HAL integration (the actual driver):**
  architecture = one persistent **streaming daemon** (launchd) owning
  the FireWire session, DICE session, rings, and clock discipline,
  plus thin per-OS HAL shims over shared memory + IPC:
  `AudioServerPlugIn` on 10.15 (loads inside coreaudiod's sandbox —
  treat direct IOFireWireLib access from the plugin as unproven; the
  daemon split removes the question) and the classic per-process
  `AudioHardwarePlugIn` on 10.6 (loads into every audio client — a
  second reason only a daemon may own the device). **Clocking per the
  decision-6 amendment: Strategy B, device master.** The host slaves
  its pacing and its published HAL clock (zero-timestamps) to the
  device's clock, observed via the device's TX stream SYT — which
  requires the legacy **IR ring** (`NuDclRxRing`, the receive twin of
  M2.5's TX ring); the same IR ring yields capture support (INT202 TX
  carries its S/PDIF input) as a stretch goal inside this milestone,
  not a separate one. Cadence adaptation stays blocking-mode: slew the
  SYT machine's empty-packet placement; the occasional
  `Notify(modify)` this needs is off the steady-state hot path and
  runtime-proven at S400 (the AVS-replica ModifyJump engine ran clean
  post-S8). Rate-follows-source = the proven `--toggle-rate` write +
  live ring swap on HAL format change. Reference checks before freeze:
  Apple CoreAudio SDK sample HAL plugins for BOTH API generations
  (fetch into `references/`, verify licenses first — read-only rule),
  FFADO's streaming engine for the slave-to-device clock math. Bar:
  Music/iTunes on both targets plays to the INT202, rate follows the
  source material, the conversion clock chain traces to the Weiss
  crystal (not the Mac's), survives replug, clean over an hours-long
  soak.
- **M2.9 — control surface (user-directed 2026-08-11: after HAL
  works):** basic **TUI first**, built on **FTXUI** (user pick
  2026-08-11: MIT-licensed, modern C++ in a codebase already on
  C++23, and — the real portability win — no ncurses dependency: it
  renders plain ANSI via termios, so it works over SSH and sidesteps
  legacy-ncurses versioning on 10.6/PPC entirely; a minimal Cocoa
  wrapper may still follow if wanted). **Already user-proven on
  10.6/PPC (2026-08-11): FTXUI compiles and is perfectly usable there
  — the pick is grounded on the harder target, not aspirational.**
  Remaining freeze items: vendor the library into the tree (no package
  manager exists on the legacy targets; keep its MIT license file +
  header attribution per the references rule) and a routine
  10.15/MacPorts-clang compile check (availability-inversion gate —
  expected clean given the PPC result). Known cosmetic: 16-color
  fallback in 10.6's local Terminal.app (256-color arrived in 10.7;
  moot over SSH from a modern terminal). Content: device list,
  clock/lock/slip/rate status live, nickname, rate + clock-source
  control, daemon start/stop/health, diagnostics tail (the
  anomaly-only counters). Talks to the M2.8 daemon over its existing
  IPC — no new device-facing surface. Bar: everything the bring-up
  tools print is visible live, and the two controls (rate, source)
  round-trip.

## Ground facts (surveyed 2026-08-08, do not re-derive)

- Subsystem sizes / files with DriverKit includes: Protocols 18670/18,
  ConfigROM 5025/14, Discovery 2456/3, DeviceProfiles 734/0, Common
  1453/5, Logging 1851/3, Scheduling 445/4, Service 1032/3.
- The substitution point holds: `ROMReader`/`ROMScanner` take
  `Async::IFireWireBus&` (`ROMReader.hpp:74`, `ROMScanner.hpp:74`).
- The upper stack already compiles off-DriverKit for host tests via
  `Testing/HostDriverKitStubs.hpp` (whole file inside
  `#ifdef ASFW_HOST_TEST`), which already contains the big-endian/PPC
  byte-order branch. It still includes `<DriverKit/IOReturn.h>` and
  `<DriverKit/IOLib.h>` — those two includes need the `ASFW_LEGACY_HOST`
  gate treatment (the pattern already exists in `Async/AsyncTypes.hpp`,
  `Common/FWCommon.hpp`, `Common/ASFWIOReturn.hpp`).
- DriverKit API usage in the M1 set (occurrence counts):
  IOLock family ~330, os_log family ~100, OSSharedPtr 65,
  IODispatchQueue 41, OSAction 23, IOTimerDispatchSource 23, IOSleep 15,
  IOMemoryMap 15, IOBufferMemoryDescriptor 13, OSSynchronizeIO 6.
  The memory-descriptor/map/sync users are concentrated in files already
  excluded from M1 (`ConfigROM/Local/ConfigROMStager` → `Hardware/`,
  SBP-2 `AddressSpaceManager`).
- Known boundary crossings needing triage (full list in the Phase-A
  output): `ConfigROM/Local/ConfigROMStager.cpp` → `Hardware/` (exclude);
  `ConfigROM/Remote/ROMScanSessionIRM.cpp` → `Bus/TopologyManager`+IRM
  (triage: the legacy OS's kext owns IRM); `ROMScanner.hpp` →
  `Controller/ControllerTypes.hpp` + `Bus/Role/RolePolicy.hpp`
  (types-only? verify); `Protocols/DV` → `Hardware/OHCIEventCodes.hpp`
  (excluded with DV).

## Strategy (decided; do not relitigate in sub-tasks)

1. **Third build mode `ASFW_LEGACY_HOST`**, alongside dext (DriverKit) and
   `ASFW_HOST_TEST` (CMake tests). It reuses `HostDriverKitStubs.hpp` for
   type shims where the stub is production-adequate (e.g. std::mutex-backed
   locks), and maps to real IOKit/CF primitives where it is not (timers,
   logging, sleep). Per-primitive mapping is Phase-B output — no ad-hoc
   choices in later tasks.
2. **Build system: plain Makefile + sources manifest**, same
   `?=`-everywhere packager contract as `tools/legacybus_probe/Makefile`
   (proven on both targets, MacPorts-friendly, no new toolchain deps on
   10.6). CMake stays test-only. Layout: `legacy/sources.mk` (manifest,
   committed) + `legacy/Makefile` building `libasfwlegacy.a`; tools link
   the archive.
3. **Compile loop runs on the user's hardware** — no macOS SDK exists in
   the agent sandbox on either tier. Agents edit; the user builds and
   pastes errors; round-trip via `git archive` tarballs as established.
4. **All cuts are build-level** (file not in manifest). Source deletions
   are forbidden; `#if` gates only where a file is genuinely shared
   between modes.

## Phase A — Scope lock

- **A1 [FABLE] Freeze the M1 file set.** Walk the include closure from the
  M1 roots (`ROMScanner`, `ROMReader`, `ConfigROMParser`,
  `ConfigROMStore`, `Discovery/*`, `DeviceProfiles/*`), decide every
  boundary crossing (exclude / gate / small refactor), and commit
  `legacy/sources.mk` plus an exclusion table (file → reason) appended to
  this document. Also verify how `ROMScanner::ScheduleAdvanceFSM`
  dispatches (which scheduler/queue seam it needs).
- **A2 [FABLE] Triage `ROMScanSessionIRM` and `Bus/` type dependencies.**
  Decide whether M1 scanning works without the IRM session (expected: yes
  — the legacy kext owns IRM/bus policy; wire-compat rule says we must
  NOT duplicate bus-policy actors on a bus the OS already manages).

## Phase B — Platform seam

- **B1 [FABLE] Per-primitive mapping table.** For each API in the ground
  facts list: keep-stub / map-to-IOKit / map-to-CF / forbid-in-M1-set.
  Includes the decision on how `HostDriverKitStubs.hpp` is shared between
  `ASFW_HOST_TEST` and `ASFW_LEGACY_HOST` without duplicating it, and the
  `os_log`-on-10.6 answer (no os_log before 10.12 — expected: fprintf
  sink behind the existing `Logging/` seam). Output: table appended here.
- **B2 [SONNET] Apply include gates.** Blocked by B1. Instructions:
  1. Read the three existing gates first and copy their pattern exactly:
     `Async/AsyncTypes.hpp`, `Common/FWCommon.hpp`,
     `Common/ASFWIOReturn.hpp` (search `ASFW_LEGACY_HOST` in each).
  2. For every file listed in the B1 output table as "gate", wrap its
     `<DriverKit/...>` includes in the identical `#if` structure. Do not
     invent new macros, do not reorder other includes, do not touch any
     code outside the include block.
  3. Verify with:
     `grep -rn "include <DriverKit" <M1 dirs>` — every hit must be inside
     a gate; paste the grep output into your report.
  4. Do NOT commit; deliver the diff for Fable review (Ground Rules).
- **B3 [FABLE] Legacy `ITimerScheduler` over CFRunLoop timers.** New small
  implementation next to `FireWireLibBusImpl` (same run-loop model the
  backend already uses); needed by `AVCDiscovery`/`FCPTransport` (M2) and
  possibly the ROMScanner FSM dispatch (per A1 finding).
- **B4 [SONNET] Logging legacy backend.** Blocked by B1. Instructions:
  1. Read `Logging/Logging.hpp` and its existing `ASFW_HOST_TEST` branch.
  2. Add the `ASFW_LEGACY_HOST` branch exactly per the B1 table row for
     os_log (expected: fprintf-to-stderr sink with the same message
     format; no new features, no timestamps beyond what the seam already
     prints).
  3. Report every call site the branch does not cover instead of
     improvising around it.

## Phase C — Build wiring proper

- **C1 [SONNET] Author `legacy/Makefile` + wire `legacy/sources.mk`.**
  Blocked by A1, B1. Instructions:
  1. Template: `tools/legacybus_probe/Makefile`. Preserve the contract
     comment block and every `?=` (CXX, CXXSTD=c++23, CXXFLAGS, CPPFLAGS,
     LDFLAGS, ARCHFLAGS, PREFIX, DESTDIR, INSTALL). Required-by-source
     flags stay separate and appended at use sites, exactly as the
     template does.
  2. `PROBE_CXXFLAGS` equivalent must define `-DASFW_LEGACY_HOST` and
     `-I` the repo root (sources use `../..`-relative includes; verify
     against two sample files from the manifest and note what you chose).
  3. Build `libasfwlegacy.a` from `$(LEGACY_SOURCES)` included from
     `sources.mk`; objects mirrored under `build-legacy/` (never beside
     sources); `ar rcs` + `ranlib`. Provide `all`, `clean`, `install`
     (lib + headers not required for M1 — lib only).
  4. Deliverable: the Makefile, a `make -n` transcript showing the
     command lines it would run (that is the only verification possible
     off-macOS), and a note of any manifest file whose object name would
     collide (duplicate basenames across dirs — if found, use
     path-mirrored object names, which the template does not need but
     this multi-dir build does).
- **C2 [SONNET] Point `tools/legacybus_probe` at the library.** Blocked by
  C1. Instructions: replace its direct compile of
  `FireWireLibBusImpl.cpp` with linking `libasfwlegacy.a` IF AND ONLY IF
  the archive contains that object per C1's manifest; otherwise leave the
  probe untouched and say so. Keep the standalone fallback path working
  (`make STANDALONE=1` keeping today's behavior) so the probe never
  acquires a hard dependency on the library build.

## Phase D — Compile loop (user hardware; both targets)

- **D1 [SONNET] Mechanical compile-error fixes, 10.15 then 10.6.**
  Iterative; the user pastes error logs. Allowed fixes: missing std
  includes; `ASFW_LEGACY_HOST` gate misses following the B2 pattern;
  manifest add/remove of files that A1's table already classified;
  GCC-pedantry of the trivially-safe kind (missing `typename`, explicit
  `this->` in dependent bases) — each with a one-line note. Everything
  else — template/CRTP errors, endianness, anything suggesting a layer
  crossing, any error whose fix would edit more than the erroring line's
  immediate context — STOP and hand to D2 with the log.
- **D2 [FABLE] Structural compile fixes.** Everything D1 escalates.
  Expected hot spots: GCC-16-vs-clang divergence in C++23 usage,
  `Service/DriverContext` coupling if any M1 file drags it in, and the
  `Scheduling/` seam.

## Phase E — `legacyscan` harness

- **E1 [FABLE] Design + implement `tools/legacyscan`.** Composition root:
  `FireWireLibBusImpl` + `SpeedPolicy` + `ROMScanner` + `ConfigROMStore` +
  parser + `DeviceProfiles` match; prints the full ROM/unit tree for every
  discovered node. This is where the round-8/round-10 backend gaps
  (eager-open, controller scoping) get revisited if they bite.
- **E2 [FABLE] Runtime rounds on both machines.** Same
  round/trail/tarball methodology as rounds 1–13; trail continues in this
  directory's README. **CLOSED 2026-08-09 — see "E2 output" below.**

## E2 output — runtime matrix (closed 2026-08-09)

Full round-by-round trail in this directory's README ("Runtime-verified").
Summary: 10.15 x86_64 (two-controller mini) — first run exposed the
multi-controller scoping gap (scan completed empty; target node number
collided with the other bus's local node ID), fixed by controller-scoped
discovery/resolution in `FireWireLibBusImpl` (commit `1cbf409`), then
PASS; replug/renumber-across-runs PASS; Model_Id fix (commit `3d21b44`,
found by E2 — `FWDevice::ExtractUnitDirectory` dropped key 0x17) PASS.
10.6 PPC (G5) — Open()-rewrite regression PASS, Model_Id PASS, output
byte-identical across endianness. Caveats: one device class tested
(Weiss INT_202); in-session renumber/removal paths verified by review
only (legacyscan's lifetime is too short to exercise them manually).

## E1 output — `tools/legacyscan` design (2026-08-09, not yet compile-verified)

Implemented as `tools/legacyscan/{main.cpp,Makefile}`, linking
`libasfwlegacy.a` (Makefile mirrors `legacybus_probe`'s post-C2 default
mode — no `STANDALONE` option here; this tool needs a dozen-plus
translation units, not just `FireWireLibBusImpl.cpp`, so there's no
lighter local-compile alternative worth offering).

**"parser" and "DeviceProfiles match" from the composition-root list are
satisfied transitively, not called directly:**
- `ROMScanner`'s completion callback already hands back fully-parsed
  `ConfigROM` (verified `ROMScanSession.cpp`/`ROMScanSessionDetails.cpp`
  both call into `ConfigROMParser`) — `rootDirMinimal`, `vendorName`,
  `modelName`, `unitDirectories` arrive populated.
- `DeviceRegistry::UpsertFromROM` already queries
  `DeviceProfiles::Audio::AudioProfileRegistry::LookupIdentity` +
  `LookupBestAudioProfile` internally (`DeviceRegistry.cpp:51,145`) as
  part of building each `DeviceRecord` — this is where Weiss INT_202
  gets matched, with zero extra code in `legacyscan` itself.

**No `TopologySnapshot`/`TopologyManager` instance is built.** M1
excludes `SelfIDCapture`/`TopologyManager.cpp` entirely (types-only, per
A1). `ROMScanRequest::targetNodes` is populated instead from the same
`IOFireWireDevice` → `"FireWire Node ID"` registry walk
`legacybus_probe` already uses for node discovery (rounds 1–13) —
verified against `ROMScanSession.cpp:104-133` that a non-empty
`targetNodes` bypasses `request.topology` entirely except for the
(here-irrelevant, `doIRMCheck=false`) IRM/root checks, and that the
local node is filtered out unconditionally either way (`:125`). A
default-constructed `Driver::TopologySnapshot{}` is passed and never
consulted.

**Not yet compile-verified** — no macOS SDK in the agent sandbox; every
type/signature used was cross-checked directly against the real headers
(`ROMScanner.hpp`, `ConfigROMStore.hpp`, `DeviceRegistry.hpp`,
`DeviceManager.hpp`, `FWDevice.hpp`, `FWUnit.hpp`, `SpeedPolicy.hpp`,
`FWTypes.hpp`) rather than compiled. First real build is D-loop work,
same as the rest of this session.

## Phase F — Docs and closure

- **F1 [SONNET] Doc updates.** ~~Blocked by E2~~ — **DONE 2026-08-09,
  commit `716f4c5`; reviewed and closed by F2 (see "F2 output" below).**
  Instructions: add a "Legacy build" section to this
  directory's README (build commands, targets, what M1 covers) and a
  `tools/legacyscan/README.md` following
  `tools/legacybus_probe/README.md`'s structure. Do not write claims
  about runtime behavior that the E2 trail (README "Runtime-verified"
  section) does not contain.

  **F1 content outline (Fable, 2026-08-09):**
  1. README "Legacy build" section (place it right before
     "Runtime-verified"):
     - Build commands: repo-root `make` / `make install` / `make clean`
       (umbrella over `legacy/` + both tools); per-target `make legacy`,
       `make legacybus_probe`, `make legacyscan`; every tunable is `?=`
       (CXX, CXXSTD, CXXFLAGS, CPPFLAGS, LDFLAGS, LDLIBS, ARCHFLAGS,
       PREFIX, DESTDIR) and propagates to sub-makes; the MacPorts-style
       example from the root Makefile header; note `LDLIBS=-latomic` is
       needed on the 10.6/PPC MacPorts GCC target and why it must be
       LDLIBS not LDFLAGS (link order — see the tool Makefile comments).
     - What M1 covers: `libasfwlegacy.a` = ConfigROM scan/parse/store +
       Discovery (FWDevice/FWUnit/DeviceRegistry/DeviceManager) +
       DeviceProfiles matching + Logging over the IOFireWireLib backend;
       excluded: all OHCI transport, isoch, SelfID/topology, AVC (M2),
       SBP-2 (M3). Cite this file's exclusion table rather than
       restating it.
     - The `ASFW_LEGACY_HOST` seam in one paragraph + pointer to Phase B
       of this file; tarball packaging rule: ship only
       `tests/mocks/DriverKit/` from the mock tree (the other mock
       subdirs shadow real SDK headers — see E2 trail).
  2. `tools/legacyscan/README.md` (mirror legacybus_probe README's
     section order): what it is (M1 composition root; wiring list from
     main.cpp's header comment); usage (`legacyscan`, `--settle N`);
     how discovery works (backend's controller-scoped
     DiscoveredRemoteNodes, NOT a registry walk — one paragraph, cite
     main.cpp's header comment); driver-owned devices (one paragraph:
     a device held by an in-kernel driver, e.g. a mounted SBP-2 disk,
     refuses exclusive open — expect the `exclusive open refused …
     will scan via absolute addressing` line, which is normal operation
     not an error; scans read such devices without disturbing them;
     cite the E2-addendum trail entries); multi-controller behavior
     (the `N FireWire controllers present` / OUT OF SCOPE lines: one
     run scans one controller, the first device-bearing one — to scan
     devices on another bus, run again with only those attached, or
     chain everything on one port); expected output annotated from a real
     E2 run (Weiss INT_202, either target — copy from the trail, do not
     invent); known noise: `[TempROMScan*]` lines (temporary triage
     logging pending the Saffire question, prints at all levels under
     the legacy shim) and the 10.6 `malloc_error_break` note
     (dual-libstdc++, harmless — cite the trail); runtime-verified
     matrix table (10.6/PPC + 10.15/x86_64, single device class, the
     two caveats from the E2 closure entry).
  3. Ground rules unchanged: work only this task, commit message
     `docs: F1 -- legacy-build + legacyscan docs (BUILD_PLAN.md)`, no
     code changes, no claims beyond the trail.
- **F2 [FABLE] Review, memory, CLAUDE.md pointer.** Fable reviews every
  Sonnet diff before it is committed, updates project memory, and adds a
  one-line pointer to this plan in CLAUDE.md's architecture notes if the
  build lands. **DONE 2026-08-09 — see "F2 output" below.**

## F2 output — F1 review + closure (2026-08-09)

F1 (commit `716f4c5`) reviewed against this outline, the trail, and the
sources it describes. Verified correct: build commands/tunables/MacPorts
example (verbatim vs the root `Makefile`), the `LDLIBS=-latomic` link-order
explanation (matches `tools/legacyscan/Makefile`'s link rule; the named
`std::atomic` users `Logging/LogRing.hpp` + `Discovery/DeviceManager.hpp`
are real and in `sources.mk`), all three quoted backend log lines
(byte-exact vs `FireWireLibBusImpl.cpp:451/861` incl. the OUT-OF-SCOPE
suffix), every output-shape claim vs `main.cpp`'s printfs (zero-node path
really is a clean `return 0`), `--settle` default/no-`--node`, Weiss/LaCie
facts, `clang 17`/`gcc-mp-16` toolchains, `[TempROMScan*]` and
`malloc_error_break` notes, and the matrix caveats (match the E2-output
pair; the "mixing session-path + absolute-path devices on one bus never
exercised in a single run" caveat is a true negative — the daisy-chain
round ran two absolute-path devices). **One error found and fixed in the
F2 commit:** the seam paragraph claimed `os_log` maps "to the real
platform"; per the B1 table it is a stderr shim via B4 (10.6 predates
`<os/log.h>`), and the real-platform mappings are `IOReturn` and
`mach_time`. CLAUDE.md pointer added (Architecture, after "Key entry
points"). **Phase F closed — M1 done.** Still open before merging
`tools/dclprobe` to main (tracked in project memory, not part of M1's
definition): the `./build.sh` dext regression check (include redirects +
FWDevice `0x17` + LUN masks touch production code) and the Saffire
`[TempROMScan*]` question.

## A1 output — M1 file set (frozen 2026-08-08)

Closure walk from the M1 roots (script method: resolve `#include "…"`
transitively, auto-pair each .hpp with its .cpp): **66 files, 17 .cpp** —
manifest committed as `legacy/sources.mk`. No `Scheduling/`, `Service/`,
`Testing/` (beyond the stub header), or Async-core files are reachable.

**Game-changing discovery — `tests/mocks/DriverKit/` is a complete vendored
DriverKit header tree** (22 headers, each either forwarding to
`Testing/HostDriverKitStubs.hpp` or standalone), already used by the CMake
tests via a plain include path (`tests/CMakeLists.txt:22`). `IOReturn.h`
there is a full standalone copy with **real ABI-identical error values**
(same `err_system(0x38)`/`iokit_common_err` arithmetic as IOKit);
`IOLib.h` maps IOLock→std::mutex, IORecursiveLock/IORWLock likewise,
IOLog→stderr, IOSleep→std::this_thread, OSSynchronizeIO→atomic fence, and
has both endianness branches. **Consequence: the legacy build resolves
`<DriverKit/…>` via `-I tests/mocks` and B2's gating scope collapses** to
whatever B1 identifies as needing *real* IOKit instead of the mock
(expected: only the `ASFW_LEGACY_HOST` gates that already exist, which
must not double-define against the mock — that reconciliation IS the B1
deliverable now).

**FSM dispatch seam (A1 question answered):** `ROMScanner`/`ROMReader`
take `OSSharedPtr<IODispatchQueue>` **defaulting to nullptr**
(`ROMScanner.hpp:76`, `ROMReader.hpp:75`); the stub `IODispatchQueue` has
`DispatchAsync(std::function)`/`DispatchAsyncAfter`. No `Scheduling/`
dependency exists. B1 decides: nullptr direct-dispatch vs a CFRunLoop-
pumped queue object (B3's scope shrinks accordingly — `ITimerScheduler`
is only needed for M2/AVC, not M1).

**A2 resolved (with A1's walk):** `ROMScanSessionIRM.cpp` implements
`ROMScanSession` member functions invoked from `ROMScanSession.cpp:538`
behind `params_.doIRMCheck` — it stays in the manifest for the link;
legacy composition roots pass `doIRMCheck=false` (the legacy OS's kext is
the IRM actor; ASFW must not second-guess bus policy on a bus it doesn't
own). Its `Bus/` includes pull only type headers (`TopologyManager.hpp`
declaration, `SelfIDCapture.hpp`, `IRMTypes.hpp`); `topology_` is a
by-value `Driver::TopologySnapshot` and no `TopologyManager::` symbol is
referenced from `ConfigROM/Remote/*.cpp` — `TopologyManager.cpp` is NOT
in the manifest.

**Exclusion table** (all build-level; zero source deletions):

| Excluded | Reason |
|---|---|
| `ConfigROM/Local/*` (Builder, Stager, MemoryMapView) | Local-ROM staging = OHCI shadow registers (`Hardware/`); the legacy OS's kext publishes the local ROM |
| `ConfigROM/ConfigROMBuilder.hpp`, `ConfigROM/ConfigROMStager.hpp` | Facade headers for the Local/ set |
| `ConfigROM/Local/ConfigROMBuilderUsageTest.cpp` | In-tree test file, not part of any production set |
| `Bus/*` except `Role/RolePolicy.{hpp,cpp}`, `TopologyTypes.hpp`, `TopologyManager.hpp` (decl-only), `SelfIDCapture.hpp`, `IRM/IRMTypes.hpp` | Bus policy is the legacy OS kext's job; only type headers ride along |
| `Controller/*` except `ControllerTypes.hpp` | Types only |
| `Protocols/*` | M2 (AVC needs pseudo-address-space backend surface first) |
| `Scheduling/*`, `Service/*`, `Diagnostics/*`, `Snapshot/*`, `UserClient/*`, `Hardware/*`, `Isoch/*`, `Phy/*`, `Audio/*`, Async core | Unreachable from M1 roots (verified by closure walk) |

Kept with a note: `Bus/Role/RolePolicy.{hpp,cpp}` — reachable via a
`ROMScanner.hpp:18` include whose symbols the scanner never names
(vestigial-looking); kept because it is pure logic with zero DriverKit
surface, cheaper than an include edit. Candidate for later cleanup.

**Known landmines for the D-loop** (pre-registered so D1 doesn't
improvise): (1) `tests/mocks/DriverKit/IOLib.h:~470` declares
`typedef void (^IOCallOnceBlock)(void)` — blocks syntax, unparseable by
PPC GCC; the M1 set calls `IOCallOnce` **zero** times (verified by grep),
so the fix is gating that typedef+function, not porting blocks. (2)
`mocks/IOLib.h` includes `<DriverKit/IOTypes.h>` but the mocks tree has
**no `IOTypes.h`** — on test hosts it falls through to the real SDK; on
legacy targets it will not resolve. A tiny mock `IOTypes.h` (or a gate)
is required — B1 decides which, D1 applies it.

## B1 output — platform-seam mapping (frozen 2026-08-08)

**Mode definition.** The legacy build defines `ASFW_LEGACY_HOST`, does
**not** define `ASFW_HOST_TEST`, and puts `-I tests/mocks -I .` on the
include path so `<DriverKit/…>` resolves to the vendored mock tree. The
stub master-gate is widened (edit 1 below) so the mocks' forwarding
headers produce real definitions under the legacy macro; individual
`#ifdef ASFW_HOST_TEST` sites keep their per-site meaning and are widened
ONLY where listed.

**Per-primitive table (M1 closure):**

| Primitive | Legacy resolution |
|---|---|
| `IOReturn` / error codes | **Real `<IOKit/IOReturn.h>` everywhere** — mock defers to it under the legacy macro (edit 2); matches the three pre-existing `ASFW_LEGACY_HOST` gates; no double definitions |
| `IOLock`/`IORecursiveLock`/`IORWLock` | mock IOLib std::mutex/shared_mutex shims — keep-stub (production-adequate in a userspace process) |
| `IOSleep`/`IODelay` | mock IOLib `std::this_thread` — keep-stub |
| `IOLog` | mock IOLib stderr — keep-stub |
| `OSSynchronizeIO` | atomic fence — keep-stub (no MMIO exists in the M1 set) |
| `OSSharedPtr` | stub class — keep-stub |
| `IODispatchQueue` | **nullptr in the M1 composition root**; `ScheduleNextQuadlet`'s trampoline drains inline re-entrancy-safe (edit 4); stub type exists only so the code compiles |
| `IOTimerDispatchSource`/`OSAction`/`IOBufferMemoryDescriptor`/`IOMemoryMap`/`IODMACommand` | declaration-only via mocks/stubs (reached through `SelfIDCapture.hpp` members); **forbidden as runtime primitives in M1** |
| `os_log` family | stderr shim via B4 (10.6 has no `<os/log.h>` — introduced 10.12) |
| `mach_time` | real `<mach/mach_time.h>` (present on 10.6+) |
| Blocks (`^{}`) | forbidden on PPC GCC — `__BLOCKS__`-gate typedefs, plain-lambda branch at call sites (the stub queue takes `std::function`, so lambdas are the natural form) |

**Dispatch decisions (settle the A1 open questions):** the M1 composition
root passes `dispatchQueue = nullptr` and `doIRMCheck = false`.
`DispatchDelayed`'s **non-test** nullptr branch (IOSleep-based) is kept
for legacy deliberately — the test branch drops retry-backoff delays,
and immediate stale-generation retry spins are a real hardware risk.
**B3 (timer scheduler) confirmed deferred to M2.**

**B2 edit list (complete; nothing else changes):**

1. `Testing/HostDriverKitStubs.hpp:8` — widen the master gate:
   `#ifdef ASFW_HOST_TEST` → `#if defined(ASFW_HOST_TEST) || defined(ASFW_LEGACY_HOST)`
   (and its matching `#endif` comment at :458).
2. `tests/mocks/DriverKit/IOReturn.h` — insert at top:
   `#if defined(ASFW_LEGACY_HOST) && defined(__APPLE__)` →
   `#include <IOKit/IOReturn.h>` → `#else` → existing body → `#endif`.
3. `tests/mocks/DriverKit/IOLib.h` — (a) the `<DriverKit/IOTypes.h>`
   include: legacy branch includes `<IOKit/IOTypes.h>` instead;
   (b) wrap the `IOCallOnceBlock` typedef + `IOCallOnce` function in
   `#if defined(__BLOCKS__)` … `#endif` (M1 calls it zero times —
   verified).
4. `ConfigROM/Remote/ROMReader.cpp:220` — widen the trampoline gate to
   `#if defined(ASFW_HOST_TEST) || defined(ASFW_LEGACY_HOST)` (the FSM
   depends on non-recursive dispatch; the bare `task()` in the `#else` is
   the dext-only path).
5. Block-literal call sites `ROMReader.cpp:248`,
   `ROMScanSession.cpp:179`, `ROMScanSession.cpp:216`: add
   `#if defined(ASFW_LEGACY_HOST)` → `queue->DispatchAsync([captured]{ (*captured)(); });`
   (for the :216 site keep the IOSleep/IODelay body inside the lambda) →
   `#else` → existing block literal → `#endif`. Unreachable at M1 runtime
   (queue is null) but must parse on PPC GCC.
6. Create `tests/mocks/DriverKit/IOMemoryMap.h` containing exactly
   `#pragma once` + `#include "HostDriverKitStubs.hpp"` (same one-line
   forwarding form as `mocks/DriverKit/IODispatchQueue.h`) — needed by
   `Bus/SelfIDCapture.hpp`'s `#else` branch; the mocks tree lacks it
   today (tests fall through to the real SDK, legacy targets cannot).
7. **Leave unchanged** (verified correct as-is):
   `ROMScanSession.cpp:190` (legacy takes the `#else` IOSleep branch on
   purpose), `Logging/LogRing.cpp:12` (else-branch resolves via mocks),
   the include-gates `ROMReader.hpp:14` / `ROMScanner.hpp:8` /
   `SelfIDCapture.hpp:10` (else-branches resolve via mocks once edit 1
   lands).

**B4 spec (Logging):** `Logging/Logging.hpp:3` includes `<os/log.h>`
unconditionally — gate it: `#if defined(ASFW_LEGACY_HOST)` branch defines
the shim (`typedef struct asfw_legacy_os_log_s* os_log_t;`,
`typedef uint8_t os_log_type_t;`, `#define OS_LOG_DEFAULT ((os_log_t)0)`,
and `os_log_with_type(log, type, fmt, ...)` → strip os_log
`%{…}` annotations then `fprintf(stderr, …)` — an annotation stripper
already exists, see `LogRing.hpp:374` ("%{public}s" → "%s"); reuse it,
never fprintf a raw `%{`-annotated format, printf treats `%{` as an
invalid conversion). The `OS_LOG_TYPE_*` / `os_log_info` / `os_log_error`
fallback macros already `#ifndef`-guard in `Logging.hpp:15-40` and
inherit the shim unchanged. `Logging.cpp`'s `MakeCategory` already
returns `OS_LOG_DEFAULT` (dexts have no `os_log_create`) — no edit.
Report any os_log call site the shim cannot cover; do not improvise.

## M2 plan — DICE control over the legacy backend (drafted 2026-08-09)

**Milestone:** `tools/legacydice` — controller-side DICE/TCAT control of
a real device (the Weiss INT_202) on both targets: read the global
register block (owner, clock caps/select, rate, status, nickname),
subscribe to and print device notifications, and (E-phase judgment call)
one safe mutating operation such as a clock/rate change. Control plane
only: no isoch, no stream bring-up, no AudioDriverKit.

**Ground facts already verified (2026-08-09, don't re-derive):**
- ASFW's DICE stack lives in `Audio/Protocols/DICE/{Core,TCAT}` +
  vendor extensions; protocols are constructed with `(busOps, busInfo,
  routeRegistry, …)` (`DeviceProtocolFactory.cpp:36`) — i.e. they
  consume the same `IFireWireBus` seam M1 already substitutes. The
  Weiss profile is keyed to Linux `sound/firewire/dice/dice.c`
  (`AudioDeviceIds.hpp:33`).
- DICE notifications are device-initiated FW writes to a host-published
  local address, latched via `DICENotificationMailbox`
  (`DICENotificationMailbox.hpp:13`). The legacy equivalent is
  `IOFireWireLib`'s pseudo address space at a **private** local address
  — unlike FCP-response, uncontested by any OS stack.
- References on hand: ASFW's own DICE code, Linux
  `sound/firewire/dice/`, `alsa-userspace-control-protocols-impl`
  (TCAT protocols incl. every Weiss model, `README.rst:185-189`).

**Phase M2-A [FABLE] — scope fence + file-set freeze.** **DONE
2026-08-09 — see "M2-A output" below.** Closure-walk
from a `tools/legacydice` root. Decide and record: which DICE Core files
are control-plane (`DICETransaction`, `DICETypes`,
`DICENotificationMailbox`, `DICETcatProtocol`) vs stream-coupled and
excluded (`DICEDuplexBringupController`, `DICERestartSession` — verify,
don't assume); whether `DeviceProtocolFactory`/`IDeviceProtocol` ride
along or `legacydice` wires `DICETcatProtocol` directly (M1 precedent:
compose directly, skip framework glue); what `Audio/Protocols` common
headers (`AudioTypes.hpp`, …) get pulled and whether any reaches
AudioDriverKit (hard stop if so — find the type-only cut, per the M1
`ControllerTypes.hpp` lesson). Extend `legacy/sources.mk` append-only.
- **M2-A also answers:** how the dext registers the notification
  address space + how the device learns it (OWNER register write? read
  the DICE code + Linux `dice-transaction.c`), and what timer surface
  DICE control needs (`ITimerScheduler`? plain CFRunLoop? — B3 lands
  only if actually consumed).

**Phase M2-B [FABLE] — backend surface: inbound address space.** **DONE
2026-08-10 — see "M2-B output" below.** Extend
the `IFireWireBus` seam (or add a sibling port — decide in M2-A) with a
minimal register-local-address-space primitive; implement it in
`FireWireLibBusImpl` over `CreatePseudoAddressSpace` (verify the exact
v1-interface signature against the 10.6 SDK header, not from memory —
run-loop dispatch rules from the M1 rounds apply: `TurnOnNotification`
etc.). Wire it to `DICENotificationMailbox`. New surface is Fable-only.

**Phase M2-C [SONNET] — build wiring.** **DONE 2026-08-10 — see "M2-C
output" below.** `tools/legacydice/{main.cpp,
Makefile}` mirroring `legacyscan`'s (C1/E1 pattern), umbrella Makefile
target, `sources.mk` additions from M2-A. Ground Rules unchanged.

**Phase M2-D — compile loop** on both targets (user hardware, tarball
workflow — full-repo `git archive`, canonical CMake/CTest for the test
half; expect availability-gate class issues on 10.15 per
[[ppc-toolchain-constraints]]'s inversion note). **CLOSED 2026-08-10**:
clean build on both 10.15 x86_64 and 10.6 PPC, no errors — first-ever
compile of `tools/legacydice` and the DICE control-plane sources.

**Phase M2-E — runtime rounds** against the Weiss on both rigs, trail
in `ASFWDriver/Async/Legacy/README.md` as before. Round one bar: global
register block read + decoded print. Later rounds: notification
subscription (plug/unplug clock cable, watch NOTIFY), one mutating op.
Watch item from E2: the Weiss's vendor kext may hold the device on
10.15 (round-7 history) — the absolute-fallback path does NOT cover
address-space registration, so an unopenable device is a real limit
here, not a fallback case. **ROUND ONE STARTED 2026-08-10, 10.15 —
read+print bar PASSED, OWNER-claim bar BLOCKED on a real backend bug,
NOT YET FIXED (full trail in README.md's new "M2-E round one"
section):**
- `WeissFirewireAudio` vendor kext (`tc.tctechnologies.driver.WeissFirewire`)
  confirmed as the watch-item concern materializing — it was loaded and
  held `GLOBAL_OWNER`. `sudo kextunload -b tc.tctechnologies.driver.WeissFirewire`
  released it cleanly (stayed unloaded, unlike round eight's reprobe
  caution) — `GLOBAL_OWNER` then read back as genuinely
  `kOwnerNoOwner` (`0xffff000000000000`).
- With the register confirmed free, the 64-bit `CompareSwap64BE` OWNER
  claim still failed (`kLockCompareFail`) against an expected value
  verified byte-identical to what was just read — rules out device
  contention, stale route/generation, and address mismatch. Round one's
  working theory blamed the create-32-bit-then-`SetValues64` sequence
  and proposed switching to the v4 `CreateCompareSwapCommand64` factory.
- **ROOT-CAUSED AND FIXED (2026-08-10, follow-up session, source-
  verified — README.md "M2-E round two prep" has the full citation
  chain): the round-one theory was WRONG on both counts.** `SetValues64`
  does fully re-parameterize a 32-bit-created command (userlib 4.8.3
  source), and `CreateCompareSwapCommand64` has its own value-truncating
  `(UInt32)` casts — the proposed switch would have failed differently.
  The real bug: Apple's CAS plumbing passes raw wire-order byte images
  end-to-end (proof: the in-kernel IRM pre-swaps operands to BE,
  `IOFireWireIRM.cpp:212/219/239`), but our `Lock()` decoded the BE
  operand into host-order integers — byte-reversed compare on the wire
  on little-endian x86_64, invisible on PPC. Readback had the mirror
  bug. Both fixed (memcpy raw images through); the 32-bit path had the
  same latent bugs and is fixed identically. **ROUND TWO RAN 2026-08-10:
  OWNER claim GREEN** — `claimed: 0xffc0000100000000 (was
  0xffff000000000000)`, both fix directions proven on the wire in one
  run (compare matched + readback decoded exactly), claimed value
  correctly composed from the kernel-returned address-space base. Zero
  notifications in the watch window is expected without stimulus
  (Linux `dice-interface.h:59-63`: NOTIFICATION is written only on
  events; the claim is not an event) — the inbound handler path is
  still unproven. **Round three bar: rerun to verify the exit release
  (pre-claim Owner should read `kOwnerNoOwner` again), notification
  stimulus (clock-cable plug/unplug or the mutating clock-select op —
  `NOTIFY_CLOCK_ACCEPTED` is what Linux waits on), 10.6/PPC
  byte-identical regression rerun.**

**Phase M2-F — docs + closure,** same F1/F2 split. **DONE 2026-08-10 — see
"M2-F output" below.**

## M2-A output — DICE control file set (frozen 2026-08-09)

Closure walk from a `tools/legacydice` root, every edge verified by
reading the includes (not assumed):

**One new .cpp** — `Audio/Protocols/DICE/Core/DICETransaction.cpp`
(appended to `legacy/sources.mk`). Headers riding along, all clean:
`DICETypes.hpp` (→ `Async/AsyncTypes.hpp`, already M1),
`DICENotificationMailbox.hpp` (pure `<atomic>`),
`Protocols/Ports/ProtocolRegisterIO.hpp` + `FireWireBusPort.hpp`
(→ `IFireWireBusInfo/Ops` — the exact M1-substituted seam — plus
`Discovery/DeviceRegistry.hpp`, already M1),
`Common/WireFormat.hpp` + `Common/CallbackUtils.hpp` (pure std). The
`<DriverKit/IOReturn.h>` includes resolve via the existing B1 seam.
**Zero AudioDriverKit reachability. No timer surface consumed — B3
stays deferred again.**

**Excluded (stream-coupled or framework glue):**
`DICETcatProtocol.{hpp,cpp}` (hard-includes
`DICEDuplexBringupController.hpp` + `Duplex/IDuplexDeviceControl.hpp` +
`IDeviceProtocol.hpp`), `DICEDuplexBringupController`,
`DICERestartSession`, `Backends/DiceAudioBackend`,
`DeviceProtocolFactory`. Per the M1 precedent, `legacydice` composes
`DICETransaction` over `ProtocolRegisterIO` directly.

**Owner-claim / notification design facts (for M2-B and the tool):**
- The dext claims the DICE OWNER register with a 64-bit CAS of
  `(localNodeId << 48) | NotificationMailbox::kHandlerOffset`
  (`DICEDuplexBringupController.cpp:281/470-522`) — that logic lives in
  an *excluded* file, so `legacydice` re-composes the same small
  read→CAS sequence itself; cross-check against Linux
  `dice-transaction.c` before writing it.
- `CompareSwap64BE` rides `ProtocolRegisterIO` →
  `IFireWireBusOps::Lock` (`ProtocolRegisterIO.hpp:181/197`). The M1
  backend has only runtime-proven **32-bit** CAS (E-round lock test).
  **Header-verified 2026-08-09 against the in-tree userlib source**
  (`references/IOFireWireFamily/IOFireWireLib.CFPlugInProj/IOFireWireLib.h`
  — note: `IOFireWireFamily/`, not the `.kmodproj` dir): `SetValues64`
  (:1417) and `Locked64` (:3295) live on the **base**
  `IOFireWireLibCompareSwapCommandRef` interface — no v3 needed, so the
  post-round-3 `_v2` downgrade stands. Runtime proof still owed (a
  header declaring a method doesn't prove the plugin populates it; M1
  `_v3` lesson) — make the OWNER claim the E-round's first check.
- `CreatePseudoAddressSpace` header-verified same file:
  `(self, inSize, inRefCon, inQueueBufferSize, inBackingStore, inFlags,
  iid)` → ref (:1229); the kernel-allocated address comes back via
  `GetFWAddress(ref, FWAddress*)` (:2035); inbound writes via
  `SetWriteHandler` (:1986). M1 round-one lesson applies: check whether
  the address-space interface needs its own notification turn-on beyond
  the device interface's (`NotificationIsOn` scoping bit us before).
- Inbound delivery contract to reproduce: the dext matches
  `NotificationMailbox::MatchesDestOffset(ctx.destOffset)` and calls
  `PublishWireQuadlet` (`Service/LocalRequestWiring.cpp:150-157`);
  consumers observe via `NotificationMailbox::SetObserver`
  (`DiceAudioBackend.cpp:66`). **Address caveat:**
  `kHandlerOffset` is a fixed dext-chosen offset, but IOFireWireLib's
  `CreatePseudoAddressSpace` allocates its own address — the legacy
  path must claim OWNER with the *returned* address and publish to the
  mailbox from its own handler, bypassing `MatchesDestOffset`. Decide
  the exact shape in M2-B, not ad hoc in the tool.

## M2-B output — inbound address space + 64-bit CAS (2026-08-10)

**Sibling port, not a seam extension:**
`Async/Interfaces/IInboundAddressSpacePort.hpp` —
`RegisterInboundAddressSpace(size, handler) → {handle, kernel-chosen
FWAddress}` / `UnregisterInboundAddressSpace(handle)`. Not added to
`IFireWireBusOps` because the OHCI stack's inbound path
(`Service/LocalRequestWiring`, fixed dext-chosen addresses over the AR
pipeline) has no use for a dynamic primitive — putting it on the shared
seam would grow every impl and mock for one consumer. `FireWireLibBusImpl`
implements it additionally; the tool takes it as a separate dependency
(M1 precedent: compose directly). Failure signal = invalid returned
handle (no `std::expected` — none of the proven legacy set uses it yet;
matches the backend's existing bool/handle conventions).

**Implementation facts** (details + citations in `README.md`'s "Inbound
address space" section): local-session `CreatePseudoAddressSpace(size,
refCon, queue=1024, backing=nullptr, kFWAddressSpaceNoReadAccess, base
iid)`; `SetWriteHandler` + the address space's **own**
`TurnOnNotification` (per-interface gating, the M1 lesson generalized);
`GetFWAddress` reads back the kernel-chosen base;
`ClientCommandIsComplete` unconditionally after every notification (queue
wedges otherwise). **Wire-ack caveat:** the kernel pre-acks in-bounds
writes `kFWResponseComplete` before the handler runs
(`IOFWUserPseudoAddressSpace.cpp:606`), so the handler returns `void` and
cannot send Linux's `RCODE_TYPE_ERROR` for junk writes — an accepted,
stack-imposed deviation.

**Mailbox wiring shape (decided here, not ad hoc in the tool):**
`DICENotificationMailbox::PublishInboundNotification(data, length)` —
quadlet-only (mirrors `dice_notification`, `dice-transaction.c:140-147`),
returns false without latching on anything else. The tool's composition:
`RegisterInboundAddressSpace(4, handler)` where the handler calls
`PublishInboundNotification(w.data.data(), w.data.size())` and logs on
false; consumers keep observing via `SetObserver` exactly as on the dext.
`MatchesDestOffset()` is bypassed by design — the address is
kernel-chosen, and the OWNER claim must use the *returned* address:
`CAS64(GLOBAL_OWNER: OWNER_NO_OWNER → ((0xFFC0|localNode6) << 48) |
base48)` per Linux `register_notification_address()`
(`dice-transaction.c:162-213`, incl. the already-registered idempotence
checks and EAGAIN retry).

**64-bit CAS implemented** (the OWNER claim rides
`ProtocolRegisterIO::CompareSwap64BE` → 16-byte operand →
`IFireWireBusOps::Lock`): `Lock()` now dispatches on operand size — 16
bytes → `SetValues64` before `Submit` + `Locked64` in the thunk; 8 bytes →
the existing 32-bit path. Previously a 16-byte operand silently became a
wrong 32-bit CAS from its first two quadlets. Header-verified only
(`IOFireWireLib.h:3268-3302`, base `_v2` interface); runtime proof owed —
**the OWNER claim is the M2-E round-one check** (the `_v3` lesson).

**Deferred:** unregister-while-hot hardening (README "Deferred" — call
Unregister on the run-loop thread after the OWNER release write; the
protocol needs that order anyway). No sources.mk change (all additions
header-only or in already-listed files); `project.yml` globs `ASFWDriver/`
so the new header rides along.

## M2-C output — `tools/legacydice` build wiring (2026-08-10)

**`tools/legacydice/{main.cpp,Makefile}`** added, mirroring
`legacyscan`'s C1 (Makefile-only, links `libasfwlegacy.a`) + E1
(composition-root `main.cpp`) shape exactly; root `Makefile` extended with
a third `legacydice: legacy` target (`all`/`install`/`clean` updated to
match). **No `sources.mk` change** — M2-A already appended
`DICETransaction.cpp` and M2-B's additions were header-only, so the link
set needed nothing new.

**Composition root re-uses the M1 scan pattern verbatim** (ROMScanner +
`DeviceRegistry::UpsertFromROM` + `DeviceManager::UpsertDevice`, same
`--settle` idiom and `RunLoopUntil` helper as `legacyscan`), then gates DICE
control on `FWDevice::IsAudioCandidate()` — the same DeviceProfiles
classification that already marked the Weiss `audioCandidate=1` in the M1
runtime trail — rather than inventing a new device filter.

**Per-device DICE round, composed directly from `DICETransaction` +
`ProtocolRegisterIO` (no `DeviceProtocolFactory`/`DICETcatProtocol`, per
"M2-A output"):** `RegisterInboundAddressSpace(4, handler)` wired to
`NotificationMailbox::PublishInboundNotification` exactly as specified in
"M2-B output"; `ReadGeneralSections` + `ReadGlobalState` for the round-one
global-register-block read/print (owner/clock caps/select/rate/status/
nickname — `DICETransaction`'s own `ASFW_LOG(DICE, "Global: ...")` line
already decodes this; the tool additionally prints it directly so the
result doesn't depend on log verbosity); a 64-bit `CompareSwap64BE` OWNER
claim re-composing `DICEDuplexBringupController::OwnerValue()`/
`DoClaimOwner()` (`DICEDuplexBringupController.cpp:278-282,486-511` — cited
in "M2-A output", excluded from this build as stream-coupled) with the
M2-B kernel-allocated address substituted for the dext's fixed
`kHandlerOffset`; a bounded notification-watch window via
`NotificationMailbox::SetObserver`; then release (CAS back to
`kOwnerNoOwner`) before `UnregisterInboundAddressSpace`, matching M2-B's
deferred unregister-while-hot ordering note. No mutating operation
(clock/rate change) is implemented — that stays an explicit M2-E judgment
call per the M2 plan.

**Verification performed (Ground Rule 5 — no macOS SDK in this sandbox):**
`make -n legacydice`/`all`/`install`/`clean` from the repo root all produce
the expected recursive-build/link/install/clean command sequences with no
Make errors; brace/paren balance checked; every type/signature used in
`main.cpp` was cross-read against its actual header (`ProtocolRegisterIO`,
`IInboundAddressSpacePort`, `DICETransaction`, `DICENotificationMailbox`,
`DeviceRegistry`/`DeviceRouteToken`, `FireWireLibBusImpl`) rather than
assumed. **Not verified**: an actual compile. A plain Linux `g++
-fsyntax-only` attempt confirmed the sandbox has no `IOKit`/
`CoreFoundation` headers at all (not just no DriverKit SDK), so — same as
every prior M1/M2 Sonnet task — the first real compile on 10.15 or 10.6 is
the actual test of this code (M2-D).

## M2-F output — docs closure (2026-08-10)

Same F1/F2 split M1 used, done in one session (Sonnet wrote, an independent
Fable-tier review pass checked every specific claim against `main.cpp`, the
M2-E trail, and this file before anything was committed — mirroring the
Sonnet-writes/Fable-reviews precedent from M1's F1/F2, `[[legacy-macos-port]]`
memory). New `tools/legacydice/README.md` (mirrors `tools/legacyscan/README.md`'s
structure: what it is, building, running/flags, the OWNER-claim recipe,
vendor-kext contention, notification-stimulus reasoning, reading the output,
runtime-verified matrix, one deferred item) plus a "What M2 adds" paragraph
in `ASFWDriver/Async/Legacy/README.md`'s "Legacy build" section (repo-root
`make` targets extended to include `legacydice`) — no restatement of the
round-by-round M2-E trail, which stays the authoritative source, per the
same rule F1 followed for M1's E2.

Also fixed, found stale during the review: the "Legacy build" section's
`Protocols/AVC` exclusion note still said "(M2 — needs a pseudo-address-space
backend surface first)" — true when F1/F2 wrote it (2026-08-09, before the
same-day roadmap reset that redefined M2 as DICE control and deferred AVC
indefinitely for lack of hardware). Repointed to the "AVC (deferred,
unscheduled)" milestone note above, where the ruled-out-approach finding
actually lives now.

The review pass's fixes (in `tools/legacydice/README.md`, before commit):
the worst was a vendor-kext-contention example that quoted the wrong branch
(`OWNER already claimed by ... refusing`, which only fires when a CAS
*succeeds* with an unexpected previous value — the round-four decode-bug
signature) where contention actually surfaces as a `lock_compare_fail`
CAS failure (round one's real output); also `kind=VendorAudio` (not
`VendorSpecificAudio`), "locked on its internal clock" (not "on ARX1" — r3p3
prep's correction, this device has no external clock source), the
discovery-exclusion vs. routing-refusal distinction for a stale device
(r3p2's three separate fix sites), and the 10.15/10.6 matrix rows'
compare-polarity counts (the third CAS polarity — reassert from a stale
claim — only ran on the G5; 10.15 never leaked a claim to reassert from).
No code changed; both files are docs-only. **M2 is closed end-to-end**:
A through F all done, both targets, full runtime matrix. **NEXT per
`[[legacy-macos-port]]`: isoch un-park (dclprobe AVS ladder) — RESOLVED,
see "Isoch un-park output" below.**

## Isoch un-park output (dclprobe, resolved 2026-08-11)

The NuDCL transmit park referenced throughout M1/M2 as blocking audio
streaming is resolved. Full round-by-round trail:
`tools/dclprobe/AVS_DIFF.md`; design summary and verification status:
`tools/dclprobe/README.md`.

**Root cause:** `dclprobe` requested `kFWSpeedMaximum` as its channel
preference, which the userlib negotiates to the talker's hardware maximum —
S800 on the FW800-class controllers on every bench used (G5 Shasta, FW800-era
minis). No Apple NuDCL client — including `UniversalTransmitter.cpp`, the
known-good reference this project's AVS bisect ladder replicated
byte-for-byte — ever transmits above S400, and `AppleFWOHCI`'s userspace
S800 IT path neither arms nor tears down cleanly; the teardown poisons every
subsequent isoch client until reboot. That poison is what made a speed bug
look like a permanent, rig-wide, program-shape park: the entire seven-rung
structural bisect (S1–S7: start condition, program topology, DCL flags,
header mask, remote port, session-less open, run-loop pumping) was innocent.

**Fix / confirmed design:** pin S400 (`--speed 2`) — never
`kFWSpeedMaximum` — through whatever API surface requests transmit speed.
With S400 pinned, the plain cadence-baked design runs: immediate start, a
compile-time-closed ring, zero `Notify()` on the hot path, per-packet
CYCLE_TIMER timestamps free in shared memory on DCLs carrying
`kNuDCLDynamic | kNuDCLUpdateBeforeCallback`. Root-caused and fully
characterized on 10.5.8/PPC, then cross-platform confirmed on 10.15/x86_64
(mini). For ASFW this is a design note, not a limitation — FireWire audio is
an S400 world (the Weiss INT_202 is `linkSpd=2`).

**Remaining outside this bench:** an end-to-end listen test with the Weiss
attached (device-side receive validation), and integrating the design into
ASFW's legacy AMDTP/audio TX path — the next roadmap step per
`[[legacy-macos-port]]`, ahead of moving the Weiss back to PPC and then M3.
**That step is now planned as M2.5 — see "M2.5 plan" below.**

## M2.5 plan — legacy audio TX (`tools/legacyaudio`, drafted 2026-08-10)

**Milestone:** stream host-generated stereo 24-bit audio (test tone) to the
Weiss INT202's RX stream 0 over a NuDCL ring at S400, audible on its
AES/SPDIF output, on both legacy targets. This is simultaneously the
"Weiss end-to-end listen test" still owed from the dclprobe chapter — the
first time the validated TX design faces a real receiver. Control side
reuses M2's proven DICE session; transport side reuses the dclprobe design
package verbatim. NOT in scope: capture (device TX), MIDI payload,
rates above 48 kHz (DICE dual-wire quirk territory, Linux
`dice-stream.c:163-171`), CoreAudio/HAL integration, bus-reset stream
recovery (the tool reports and tears down cleanly; recovery is
driver-tier work for later).

**Ground facts (verified this session, don't re-derive):**
- INT202 = DICE model 0x000006, RX stream 0 carries 2 PCM channels at
  every rate mode (`dice-weiss.c:26-29,69`); MIDI port count read from
  `RX_NUMBER_MIDI` at runtime (expected 0).
- Linux stream-start recipe (`dice-stream.c`): select clock rate via
  `GLOBAL_CLOCK_SELECT` + wait `NOTIFY_CLOCK_ACCEPTED` (proven by
  `--toggle-rate`) → read RX register params (`RX_NUMBER`/`RX_SIZE`) →
  allocate isoch channel+bandwidth → write `RX_ISOCHRONOUS = channel` →
  `GLOBAL_ENABLE = 1` → start packets. Stop: `RX_ISOCHRONOUS = -1`,
  clear ENABLE (`stop_streams`/`finish_session`). Linux never touches the
  clock SOURCE bits, only the rate (`select_clock`, `:60-99`).
- The CIP header is part of the isoch *payload* (our buffer), so DBC/SYT
  updates are plain buffer writes — the zero-Notify hot path holds at
  every rate without any header-periodicity constraint on ring length.
- SYT generation and the blocking data/empty pattern come from ONE
  machine: `calculate_syt_offset` (`amdtp-stream.c:410-446`; a cycle
  whose returned offset is `>= TICKS_PER_CYCLE` is an empty packet —
  `pool_blocking_data_blocks`). Per-data-packet delta is exactly
  `24576000 * SYT_INTERVAL / rate` ticks (4096 @48k, ~4458.04 @44.1k via
  the 147-phase machine). Transfer delay: `TRANSFER_DELAY_TICKS 0x2e00`
  minus one cycle, plus one SYT_INTERVAL worth of ticks in blocking mode
  (`amdtp-stream.c:29,288-292`). Blocking empty packets carry
  `FDF=0xFF, SYT=0xFFFF` and the DBC of the *next* data packet.
- All IEC61883/AM824 primitives needed are pure and legacy-clean:
  `CipHeaderBuilder` (`Audio/Wire/IEC61883/CipHeader.cpp`), `DbcCounter`,
  `SytFormatter`, header-only `AM824Encoder` (its `<DriverKit/IOLib.h>`
  include resolves via the B1 mocks seam). The dext's
  `AmdtpTxPacketizer` is NOT reused — it is coupled to the dext's
  timeline/direct-binding runtime; both packetizers compose the same
  IEC61883 primitives, which stay single-sourced.

**Frozen design decisions:**
1. **New tool `tools/legacyaudio`**, not an extension of `legacydice`
   (M2 stays closed). Discovery + owner claim + notification space +
   clock-select machinery copied from `legacydice`'s proven composition.
2. **Transport component `ASFWDriver/Isoch/Legacy/NuDclTxRing.{hpp,cpp}`**
   (mirrors the `Async/Legacy/` backend precedent), payload-opaque per
   the layer-boundary rule: it carries per-slot byte lengths, buffers,
   timestamps and lifecycle, and knows nothing of CIP/audio. Built from
   the proven dclprobe recipe: closed ring (single branch last→first),
   `kNuDCLDynamic|kNuDCLUpdateBeforeCallback` + update-list {self} +
   timestamp ptr on EVERY DCL (stamps are the hot path's progress
   oracle), group-boundary callbacks for liveness only, remote listener
   port (AVS shape, channel/speed capture), immediate start, force-stop
   handler + generation surface. **S400 pinned at `CreateIsochChannel` —
   never `kFWSpeedMaximum`** (the S8 postmortem). Shares the backend's
   device interface via a new narrow
   `FireWireLibBusImpl::DeviceInterface()` getter — guarantees the ring
   rides the same controller that discovered the device (the mini's
   two-controller lesson), and adds the isoch callback dispatcher to the
   same run loop.
3. **dext build protection:** `project.yml` ASFWDriver target gets an
   `"**/Legacy/**"` source exclude — closes the outstanding
   dext-regression concern for `Async/Legacy/` and covers
   `Isoch/Legacy/` from day one. (Legacy dirs contain only
   IOFireWireLib-backend code by construction.)
4. **Encoder is tool-local** (`tools/legacyaudio/amdtp_tx_encoder.*`),
   composing the shared IEC61883/AM824 primitives: the Linux SYT machine
   ported faithfully (cited), DBC via `DbcCounter`, CIP words via
   `CipHeaderBuilder`, samples via `AM824Encoder`, sine source. The SAME
   SYT-machine instance run at build time yields the per-slot data/empty
   pattern (hence per-slot payload sizes handed to the ring) and at run
   time yields the headers — one source of truth, no drift. Ring length
   is validated as a whole number of cadence periods by running the
   machine one ring lap and asserting state closure (abort if not).
5. **Start order (deliberate deviation from Linux, recorded):** ring
   starts BEFORE the device is enabled. Prefill carries real data with
   `SYT=NO_INFO`; after the first stamps land (≤1 ring lap), the filler
   locks the slot→cycle mapping and writes real SYT; only then
   `RX_ISOCHRONOUS` + `GLOBAL_ENABLE` are written. The device joins a
   fully-formed stream and never sees the unsynced prefill (Linux
   enables first and relies on receiver tolerance — we get the cleaner
   order for free in a single process).
6. **Clock source policy:** default leaves the source bits alone
   (Linux-faithful; INT202 idles on Internal). `--source arx1` selects
   ARX1 (sync-to-stream) for the run when
   `CLOCK_CAP_SOURCE_ARX1` (0x01000000) is capped, restoring the
   original select on exit. First E-round runs BOTH and compares
   `EXT_STATUS` lock/slip bits — the wire decides which mode this
   device wants; neither is assumed.

   **AMENDMENT (2026-08-11, runtime-driven — E rungs 1–2, 10.15 mini +
   INT202): the wire decided, and this decision is superseded in two
   places.** (a) On internal source the device free-runs its crystal
   against our bus-locked stream and its ARX FIFO recenters audibly
   (~10 s period at 44.1 k; the same mechanism at 48 k is merely slower
   than the 30 s listen window) — with **no** slip bit raised and every
   host-side counter clean. With source=ARX1 the identical 44.1 k run
   is audibly clean for 60 s. So sync-to-stream is now the **default**,
   with `--keep-source` as the opt-out (`--source-arx1` kept for
   compatibility). (b) The caps gate is a warning, not a refusal: this
   firmware UNDER-REPORTS caps (0x1000007e = internal-only) yet
   ACCEPTS source=ARX1, matching snd-firewire-ctl-services which
   documents arx1 as a real INT202/203 source cap
   (`protocols/dice/src/weiss/normal.rs`, `WeissInt203Protocol`); the
   write is attempted regardless, the readback arbitrates, and a
   refusal falls back to rate-only select. **Scope: TEMPORARY, tool
   tier only (user decision 2026-08-11).** A cycle-timer-paced sender
   has exactly one clean topology (host-master), hence the default —
   but the HAL-tier end state is **Strategy B: the device's (superior)
   clock is master and the host slaves its pacing to it** (device TX
   stream SYT / published HAL clock). Once HAL support lands, do NOT
   propagate the host's inferior clock to devices by default; the
   monitoring chain (INT202 DDC → downstream DAC on PLL) then traces
   to the Weiss crystal, not the Mac's.
7. **DICE writes** ride `ProtocolRegisterIO::WriteQuadBE` directly
   (the `--toggle-rate` pattern); RX register addresses composed from
   `GeneralSections.rxStreamFormat.offset` + `RxStreamOffset::*`
   (`DICETypes.hpp:466-473`). Teardown order: filler stopped →
   `RX_ISOCHRONOUS=-1` → `GLOBAL_ENABLE=0` → ring stop/release →
   restore clock select (if changed) → OWNER release → unregister
   notification space (the M2-B release-before-unregister rule).
8. **RT filler** reuses `tools/dclprobe/rt_thread.{hpp,cpp}` by
   reference from the legacyaudio Makefile (dclprobe stays frozen and
   standalone; legacyaudio may point at its files, not vice versa).
   750 µs cadence, fill horizon = stamps-derived hardware position +
   safety lead; 48 kHz ring 64 DCLs (8 ms), 44.1 kHz ring 640 (80 ms) —
   both geometries wire-proven on both targets.
9. **Rates:** 48 kHz is the milestone bar; 44.1 kHz is a follow-on
   E-round rung (`--rate 44100`). SFC/FDF: 48k=0x02, 44.1k=0x01.
10. **Build wiring:** `legacy/sources.mk` += `IEC61883/{CipHeader,
    DbcCounter,Syt}.cpp` + `Isoch/Legacy/NuDclTxRing.cpp`;
    `tools/legacyaudio/Makefile` mirrors `legacydice`'s (links
    `libasfwlegacy.a`); root `Makefile` gains a `legacyaudio` target;
    encoder gets a host-runnable `make check` (wire_math_test
    precedent) covering SYT deltas, cadence closure, DBC/empty-packet
    rules against Linux-derived vectors.

**Phases:** M2.5-A design freeze [FABLE] — this section, DONE. M2.5-B
transport + M2.5-C encoder + M2.5-D tool/build wiring [FABLE, same
session — the compose-directly precedent]. M2.5-E compile loop + runtime
rounds on user hardware (10.15 mini first, then 10.6/PPC; round bar:
tone audible + `EXT_STATUS` lock + zero slips over a soak; then 44.1k;
wedge-bit hygiene: record IsocHammer or repeat-run health after rounds).
M2.5-F docs closure (tool README + trail, F1/F2 split).

## M2.5-E output — runtime rounds (2026-08-11, 10.15 x86_64 mini + Weiss INT202)

**D-loop build fixes** (first on-target compile+run of the M2.5 stack):
`43a3dba` — `legacy/mockroot` (DriverKit-only symlink dir) replaces
`-I tests/mocks` on all four legacy Makefiles, closing the mock-shadowing
issue the M2.5 archive re-tripped (see the README's "Mock shadowing" note);
`ea9daf7` — `legacyaudio` links `wire_math.o` alongside `rt_thread.o`
(`MachTimebase::AbsDeltaToNanos` delegates into it; the only undefined
symbol on the first link — everything else in the M2.5 stack resolved clean
first try); `b98c355` — prints the decoded pre-claim `OWNER` value and the
`kextunload` hint up front (the first mini run hit the M2-E-round-one
classic: `WeissFirewireAudio` re-claiming ownership after a reboot).

**Rung 1 (48 kHz): PASS, tone audibly confirmed clean by the user.**
Two-controller auto-bind picked the Weiss's controller (the mini's
two-controller lesson from dclprobe, reused via `LocalDeviceInterface()`);
OWNER claim clean; RX layout read as 1 stream, 2 audio + 0 MIDI; ring built
64 slots, channel 0, S400, generation 22, stable for the run; extended
status `lock[ARX1] slip[none]` from t=2s through the end. Counters all
on-design: refills ≈8013/s (cycle rate), callbacks ≈1252/s (ring/groupSlots
× cycle rate, i.e. 64/6 arithmetic's 1250), `forceStops`/mismatches/overruns
all 0; RT filler wake lateness p50 15 µs / p99 33 µs / max 190 µs against a
750 µs budget. Clean teardown. Caveat: the time-constraint (real-time)
thread policy was **refused** by the 10.15 kernel — best-effort scheduling
sufficed at this cadence, but the refusal itself is an unexplained minor
follow-up, not yet root-caused. Device clock stayed on `internal` (`0x20c`,
source bits untouched — this predates the ARX1-default flip below) with no
observed slip over the run.

**Rung 2 (44.1 kHz): transport PASS, audibly FAILED — root-caused, fixed by
decision-6 amendment.** Every host-side signal was clean: `status=LOCKED
44100Hz`, `ext=lock[ARX1] slip[none]`, refills ≈8010/s, 0 mismatches/
forceStops/overruns — yet the device produced ~3 short audible noises
across a 30 s run, roughly 10 s apart. The TX side was exonerated by
inspection: full-rate refills rule out lap replay, per-slot SYT is constant
across laps (ring length ≡ 0 mod the cadence period), the filler's `& 0x1FFF`
cycle-counter wrap is wire-invisible (8000 ≡ 8192 ≡ 0 mod 16), and the
encoder is a verbatim host-checked port of Linux's SYT machine with nothing
in it that has multi-second periodicity. Prime suspect: the device was
still on `internal` clock source (select unchanged, `0x0c`, in both the 48k
and 44.1k runs) free-running its own crystal against our bus-locked stream —
an ARX-FIFO recenter with no slip bit raised, audible at 44.1 kHz within the
30 s window and presumably present but sub-audible at 48 kHz over the same
window (per-family clock-path ppm difference explains the asymmetry).

Cross-checked against `references/alsa-userspace-control-protocols-impl/`
(`protocols/dice/src/weiss/normal.rs`, `WeissInt203Protocol`): this device
family documents ARX1 as a real clock-source capability, but the INT202's
firmware (version `0x01000400`) reports `GLOBAL_CLOCK_CAPABILITIES =
0x1000007e` — internal-only, under-reporting the real hardware. `626260a`
changed the caps check from a refusal to a warning: `--source-arx1` now
attempts the source write regardless of advertised caps, lets the readback
arbitrate, and falls back to a rate-only select if the device actually
refuses.

**Experiment A (2026-08-11, `626260a` build): CONFIRMED.** The firmware
accepted `source=ARX1` despite the unadvertised cap (`select -> 0x00000108`,
`NOTIFY_CLOCK_ACCEPTED` observed, clean readback). The identical 44.1 kHz
session with ARX1 selected ran **60 s audibly clean, zero beeps**, counters
on-design throughout, clock-select restore accepted on exit. Rungs 1–2 both
closed. Bonus: the DICE PLL held lock to our SYT-generated stream for the
full 60 s — a real-device validation of the SYT machine beyond `make
check`'s host vectors.

**Verdict:** the beeps were the device free-running its internal crystal
against a bus-locked stream (periodic ARX-FIFO recenter — no slip bit, so
invisible to host-side monitoring); the caps register under-reports what the
firmware actually accepts, consistent with the Linux-adjacent reference.
Rig note: the monitoring chain is mini → INT202 (DDC, FireWire→AES) → an
external DAC re-locking its own PLL to the INT202's output — the downstream
DAC's re-lock behavior likely shaped the specific beep character heard, but
the root cause is INT202-side and independent of what's downstream.

**Design decision (user's call, `087ffc7`):** ARX1 sync-to-stream becomes
`legacyaudio`'s **default**, `--keep-source` opts out. Recorded as an
amendment to M2.5 decision 6 above — **scope TEMPORARY, tool-tier only**;
the HAL-tier end state (M2.8) is Strategy B, device-master, and must not
inherit this default.

**Remaining, not yet run:** the 10.6/PPC (G5) rung (no target-specific code
path exists — the flagless default is already correct there); an optional
`--keep-source` 48 kHz soak (~300 s) to see whether the internal-clock drift
that beeped at 44.1 kHz within 30 s eventually surfaces at 48 kHz over a
longer window (curiosity only — ARX1 already ships as the default regardless
of the answer).

## M2.5-F output — docs closure (2026-08-11)

New `tools/legacyaudio/README.md` (mirrors `tools/legacydice/README.md`'s
structure: what it is, building — including `make check`'s host-runnable
encoder verification, running/flags, a "Clock source" section covering the
ARX1-default story end-to-end since it is this tool's one genuinely new
runtime finding, reading the output, the runtime-verified matrix above
condensed to two rows, deferred items) plus this "M2.5-E output" section
recording the round-by-round runtime trail (D-loop build fixes, both
rungs, Experiment A, the clock-default decision) — the M2-F precedent of
keeping the authoritative trail out of the tool README and pointing to it
instead. Every specific claim (flag names/defaults, status-line format,
counter figures, commit hashes) was cross-read against `main.cpp`,
`encoder_test.cpp`'s actual `make check` output, `DICETypes.hpp`'s
`FormatExtStatus` (confirming `lock[ARX1]` reports the ARX1 receiver's
frequency lock independent of clock-source selection — worth calling out
explicitly since it reads unlike a person's first guess), and the cited
commits' real diffs and messages before anything was written. No code
changed; this task is docs-only. Session-directed to commit directly rather
than the M1/M2 two-tier F1/F2 split (Sonnet drafts, Fable reviews before
commit) — self-reviewed against the sources above in place of that second
pass.

## M2.6 plan — file playback + the producer seam (frozen 2026-08-11)

**Milestone:** `legacyaudio` plays a real PCM file (or a playlist of them) to
the device instead of the synthesized tone, at the session rate, with no
resampling. The *deliverable* is not the file support — it is the **producer
seam**: an RT-safe sample FIFO with a decoding producer thread on one side and
the AMDTP encoder's hot path on the other. M2.8's CoreAudio daemon replaces
the producer (HAL client instead of a file decoder) and keeps everything else,
so this seam is designed for that succession, not for file playback alone.

**Nothing in this milestone is wire-observable.** The CIP/AM824 framing, SYT
machine, ring geometry, start order and teardown are M2.5's, untouched; only
the *sample values* handed to the encoder change. Consequently the only
reference check that applies is the underrun/no-source behavior, and Linux
answers it directly: with no PCM substream running, `amdtp-am824.c` writes
AM824 MBLA silence (`0x40000000` per channel, `write_pcm_silence`
`:209-220`, called from `process_it_ctx_payloads` `:362`) — it keeps the
stream running rather than skipping packets. We do the same. WAV/AIFF
container parsing has no reference in `references/` and needs none (host-side
file handling, invisible on the bus).

**Frozen decisions:**

1. **Format set.** WAV: PCM 16- and 24-bit LE, `WAVE_FORMAT_PCM` and
   `WAVE_FORMAT_EXTENSIBLE` whose SubFormat is the PCM GUID. AIFF: 16/24-bit
   BE; AIFF-C compression `NONE`/`twos` (BE) and `sowt` (LE — the common
   macOS flavor). Everything else (float, 8/32-bit, µ-law, IMA4, RF64, …) is
   refused by name at open time. **No resampling and no downmix**: a file
   whose rate differs from the session rate is refused with both rates
   printed.
2. **Sample convention across the seam:** 24-bit signed, right-justified in
   `int32` (−8388608…8388607), interleaved by frame. That is exactly what
   AM824 MBLA carries and what the M2.5 tone already produced; Linux performs
   the same narrowing one step earlier (`(*src >> 8) | 0x40000000`,
   `amdtp-am824.c:167-172`). 16-bit files scale by `<<8`, 24-bit are
   sign-extended.
3. **Pull seam.** `ISampleSource::Pull(dest, frames)` returns however many
   frames it has; the encoder fills the shortfall with AM824 silence (per the
   Linux behavior above) and never stalls, skips, or shortens a packet. The
   encoder holds the source as an atomic pointer so the main thread can swap
   it while the RT filler runs. The M2.5 tone moves out of the encoder into
   `ToneSource` — the default when no file is given, so the proven bring-up
   path is bit-identical to M2.5.
4. **FIFO.** Lock-free SPSC, capacity rounded up to a power of two so the
   free-running `uint32_t` indices stay continuous across their own wrap
   (`w & mask`, never `w % capacity`). Indices and counters are
   `std::atomic<uint32_t>` only — **no 64-bit atomics anywhere near the RT
   path**, since `std::atomic<uint64_t>` is not lock-free on 32-bit PPC and
   would silently take a libstdc++ mutex on the filler thread. Default depth
   250 ms (`--fifo-ms`).
5. **Producer thread.** Own pthread (same opaque-storage idiom as
   `rt_thread`), decodes → channel-maps → pushes, tops the FIFO up and naps
   2 ms. All I/O and all allocation live here. `PumpOnce()` is public and
   thread-free so host checks can drive the entire producer deterministically
   instead of racing a thread.
6. **Channel mapping** (the device's `RX_NUMBER_AUDIO` is authoritative):
   equal counts → straight copy; mono file → replicated to every device
   channel; fewer file channels → the first N carry audio and the rest are
   silent; more file channels than the device has → refused (no downmix, same
   reasoning as no resampling).
7. **Head and tail.** The encoder's source stays silent through prefill and
   the sync lap and is switched to the FIFO exactly at `GLOBAL_ENABLE`, so
   the file starts where the device starts listening — otherwise the first
   8 ms (48 k) or 160 ms (44.1 k) of the file would be transmitted at a
   device that is not yet enabled. At EOF the producer sets the FIFO's
   end-of-stream flag, which reclassifies the shortfall as *tail* rather than
   *underrun*; main then drains and tears down in the M2.5 order.
8. **Underrun policy:** silence, counted (frames and contiguous events),
   surfaced in the 2 s heartbeat and the closing totals. Never stall the
   ring. `under=0` over a full album side is the milestone bar, not a
   nice-to-have.
9. **Duration.** `--seconds` keeps its M2.5 meaning (default 30) for the
   tone; with a playlist the default becomes "play to the end", and
   `--seconds 0` means unlimited. `--loop` repeats the playlist (soak use).
10. **Pre-flight.** The playlist is opened and validated *before the bus is
    opened*, so a typo'd path or a 96 kHz file never costs an `OWNER` claim
    on the device.
11. **Verification.** `make check` grows a second host binary, `source_test`:
    WAV/AIFF parsing from byte-level in-memory vectors (including the 80-bit
    IEEE-extended sample-rate field), both endian paths, 16/24 conversion and
    sign extension, every refusal path, FIFO wrap/underrun/EOS semantics, a
    threaded SPSC stress run, the channel maps, and an end-to-end
    producer→FIFO→`FifoSource` pass over a temp file. On-target compile and
    the album-side rungs are M2.6-E, on hardware.

**Phases:** M2.6-A freeze (this section) → M2.6-B/C/D implementation in the
same session (the M2.5 compose-directly precedent) → M2.6-E on-target rungs
(10.15 mini first, then the G5; bar: an album side at 44.1 k and 48 k with
`under=0`, audibly gapless) → M2.6-F docs closure.

## M2.6-B/C/D output — the producer seam, implemented (2026-08-11)

Same session as the freeze above (the M2.5 compose-directly precedent). Five
new tool-local files, all platform-free apart from POSIX threads, plus the
encoder rework and the composition-root wiring:

| File | Role |
|---|---|
| `sample_source.{hpp,cpp}` | `ISampleSource` (the pull seam) + `ToneSource` — the M2.5 tone, moved out of the encoder unchanged |
| `pcm_file.{hpp,cpp}` | `ByteReader`/`FileByteReader`/`MemoryByteReader` + `PcmFileReader`: WAV and AIFF/AIFF-C parsing and decode to the 24-bit-in-int32 convention |
| `sample_fifo.{hpp,cpp}` | lock-free SPSC `SampleFifo` + `FifoSource` (underrun/tail accounting) |
| `file_producer.{hpp,cpp}` | playlist, decode thread, channel mapping, pre-flight validation |
| `source_test.cpp` | the second `make check` binary |

`AmdtpTxEncoder` lost its internal sine generator and gained
`SetSource(ISampleSource*)` behind a `std::atomic` pointer (so the main thread
can swap sources while the RT filler runs) plus a fixed member staging buffer
for the pull — no allocation on the hot path. `EncoderConfig` lost its
`toneHz`/`toneAmplitude` fields; those now configure `ToneSource`, and the
flagless tone run is byte-identical to M2.5's.

Notes worth keeping:

- **What is NOT tested here.** `make check` covers the containers, the FIFO,
  the producer and the encoder's silence path on the host. It cannot cover
  `main.cpp` (CoreFoundation/IOKit) — that compiles for the first time on
  target, as every previous D-loop did. Both check binaries are green on
  Linux/g++ 13 at commit time; on-target compile and the album-side rungs are
  M2.6-E.
- **Two ordering decisions are load-bearing** and were easy to get wrong:
  `FifoSource` reads the end-of-stream flag *after* popping (so a producer
  that finishes between the two reads yields "tail", not a phantom fault at
  the end of every normal playback), and `SampleFifo::Drained()` reads the
  flag *before* the indices (the producer sets the flag after its last
  release-store, so seeing the flag guarantees seeing the final index).
- **Lifetime.** The FIFO lives in `main()` and the decode thread is stopped by
  a scope guard inside the session, so the thread can never outlive the buffer
  it pushes into and never survives a `return fail(...)`. The same class of
  bug as FW-60, one layer up.
- **Underruns fail the session** (nonzero exit, named reason) rather than
  printing a warning: the milestone bar is gapless playback and an underrun
  frame is silence the device actually received.

## M2.6-E output — mini rung (2026-08-14, G5 owed)

User-reported: WAV playback through `legacyaudio` works on the 10.15 mini, and
the legacy build compiles on **both** machines (the G5 32-bit compile was
unblocked by `1cbcd6d`, the `UInt32`-vs-`uint32_t` carve in `NuDclTxRing`).

File mode was subsequently exercised well past this bar by the 2026-08-19
M2.7-E runs: 96k and 192k files played to the end with `under=0`, and looped
file mode carried both yank/replug rungs — see "M2.7-E output" below for the
full trail; not restated here. The G5 hardware rung stays owed and decoupled
from M2.7 — it can land whenever the G5 is next warmed up.

## M2.7 plan — stream resilience + full rate matrix (frozen 2026-08-14)

**Milestone:** `legacyaudio` survives the bus and covers the device. (a) A bus
reset mid-play re-arms and resumes instead of tearing down; (b) yanking the
cable mid-play and plugging it back recovers by itself; (c) every rate the
INT202 caps advertise (44.1/48/88.2/96/176.4/192 k) plays clean. Bar (from the
roadmap): yank-and-replug mid-play recovers by itself; every capped rate plays
clean.

**Reference checks (all three the roadmap mandated, read 2026-08-14):**

- **Post-reset sequence** — `dice.c:235-244` (`.update` hook, `:485`): on a bus
  reset the DICE firmware *itself* disables streaming and forgets the owner
  ("the handler address register becomes initialized"), then is unresponsive
  for "hundreds of milliseconds" (`dice-stream.c:592-596`). Linux re-CASes
  `GLOBAL_OWNER` in the new generation (`dice-transaction.c:253-261` →
  `register_notification_address`), force-stops its packet engine and writes
  `TX/RX_ISOCHRONOUS = -1` (`dice-stream.c:587-607`), and leaves the restart
  to the application. Restart re-claims the *same* channel + bandwidth with
  the IRM in the new generation (`iso-resources.c:150-195`,
  `dice-stream.c:408-415`), rewrites `RX_ISOCHRONOUS`, re-enables. Every
  ENABLE/clear write is generation-pinned (`FW_FIXED_GENERATION |
  owner_generation`, `dice-transaction.c:96-130`) so a stale enable cannot
  land. **No clock re-select on a plain bus reset.**
- **Dual-wire** — `dice-stream.c:163-195`: above 96 k the AMDTP stream runs at
  **half** the PCM rate with **doubled** data channels; blocking mode is
  required and the buffer must align to SYT_INTERVAL. Positions are
  channel-major pairs (`:185-189`): data block = [ch0_A, ch0_B, ch1_A, ch1_B].
  The quirk is disabled *only* for M-Audio/Avid (`dice.c:172-178`) — **Weiss
  dual-wires**. FDF carries the halved SFC (`amdtp-am824.c:88-94`).
  Consequence: **SYT_INTERVAL 32 never appears on a DICE wire.**
- **SFC table** — `amdtp-stream.c:138-146`: SYT_INTERVAL 8 (32/44.1/48 k),
  16 (88.2/96 k), 32 (176.4/192 k, unused on DICE per the above). Blocking
  transfer delay `0x2E00 − ticks/cycle + ticks·interval/rate`
  (`amdtp-stream.c:29,288-292`).
- **Rate-change rule** — `dice-stream.c:265-324`: stop → clear enable →
  release resources → select clock (notify-wait ≤100 ms, timeout tolerated
  only if the register didn't change, `:92-96`) → **re-read the RX layout
  registers — they can change with the rate** (`:298-302`). Our session
  already reads the layout after CLOCK_SELECT, which complies.

**The rate-matrix gift (derived, to be locked by host checks):** ticks per
data packet at 88.2 k/SYT 16 ≡ 44.1 k/SYT 8 (24 576 000·16/88 200 =
·8/44 100 ≈ 4458.05) and at 96 k/SYT 16 ≡ 48 k/SYT 8 (= 4096 exactly). So the
two proven `SytSequence` machines, both cadence closures (441 data packets per
640 cycles / 3-of-4), and both ring lengths carry over **unchanged**. The six
PCM rates collapse onto the two proven wire families:

| PCM rate | wire SFC | SYT_INT | q/block | packet (CIP+payload) | family / ring |
|---|---|---|---|---|---|
| 44.1 k | 1 | 8 | 2 | 72 B | 44.1 / 640 (proven) |
| 48 k | 2 | 8 | 2 | 72 B | 48 / 64 (proven) |
| 88.2 k | 3 | 16 | 2 | 136 B | 44.1 / 640 |
| 96 k | 4 | 16 | 2 | 136 B | 48 / 64 |
| 176.4 k | 3 (dual-wire) | 16 | 4 | 264 B | 44.1 / 640 |
| 192 k | 4 (dual-wire) | 16 | 4 | 264 B | 48 / 64 |

**Frozen decisions:**

1. **Phase order.** M2.7-B = rate matrix (host-checkable, reference-backed) →
   M2.7-C = recovery + hot-plug → D on-target compile loop → E hardware rungs
   (mini first, then G5) → F docs. B lands first so every E recovery rung can
   be run at both a SYT-8 and a SYT-16 rate.
2. **Rate set.** The six INT202-capped rates; 32 k stays out (caps 0x7e has no
   bit 0). Tone mode: `--rate` accepts all six, caps-gated at runtime as
   today. File mode: session rate = file rate, refused if uncapped.
3. **Dual-wire is derived inside the encoder.** `EncoderConfig` keeps the PCM
   `rateHz`; the encoder derives wire rate (halved above 96 k), the dual-wire
   flag, wire SFC → FDF, and `SytInterval()` (8/16). Data-block quadlets =
   pcmChannels × (dualWire ? 2 : 1); payload layout under dual-wire is the
   channel-major pair order from `dice-stream.c:185-189`. The pull staging
   buffer grows to 32 × kMaxPcmChannels (16 blocks × 2 frames). DBC still
   advances by SYT_INTERVAL data blocks per data packet.
4. **No new SYT machines.** `SytSequence::Configure` maps wire rate to the two
   existing machines (88 200 → the 44.1 k constants, 96 000 → the 48 k
   constants) — same initial states, same fractional-phase table. Host checks
   must prove the 88.2 k/16 slot pattern is *identical* to the 44.1 k/8
   pattern and 96 k/16 to 48 k/8, plus per-rate closure at 640/64, SYT delta
   sequences, dual-wire payload bytes, FDF values, and packet sizes.
5. **Ring geometry.** Keyed by wire family: 44.1-family → 640 slots,
   48-family → 64; `slotBytes` from the encoder as today; `groupSlots = 6`
   unchanged (liveness cadence only). 264 B packets are far inside the S400
   isoch ceiling; the larger IRM bandwidth claim is verified live at the E
   rung (the IOFireWireLib channel allocation computes it from the port).
6. **Clock-select map.** Replace the hand-rolled two-case rate index
   (`main.cpp:474`) with the full `DICE` rate table. The dext-side
   `kDiceMaxSupportedRateHz = 48000` ceiling (`DICETypes.hpp:512-516`) is
   **not** raised in M2.7 — raising it is a dext decision for after this
   milestone validates 2x/4x on the wire.
7. **One recovery path.** Bus reset and yank/replug converge on a single
   `RecoverSession` routine; a plain reset is the fast case where the device
   never left. Detection edges: `ring.ForceStopCount()` (existing),
   `kStaleGeneration` register-op failures, a generation poll, and a **new
   minimal observer on `FireWireLibBusImpl`** — arrival/departure forwarded
   from the existing IOKit matching thunks (`FireWireLibBusImpl.cpp:565,607`),
   which already fire on the Open() run loop — the same thread the ring API
   requires. No new device-facing surface.
8. **Recovery sequence (Linux-mirrored).** Quiesce: stop the RT filler, stop
   and destroy the ring, swap the encoder source back to silence; the
   producer + FIFO stay untouched (underrun counters only move on RT pulls,
   so a stopped filler cannot pollute them). **No writes into a stale
   generation** — `ProtocolRegisterIO`'s route-freshness gates plus the
   backend's `kStaleGeneration` rejection are our equivalent of Linux's
   generation-pinned enable; the device has already disabled itself and
   forgotten the owner. Re-arm: re-run the ROM scan → `UpsertFromROM` → fresh
   route by GUID; **OWNER re-claim recomputes the owner value with the NEW
   local node ID** (Linux does the same, `dice-transaction.c:176-181`) and
   generalizes the stale-reassert — CAS-expected = the current owner value if
   it is either of OUR values (old or new node ID), else NO_OWNER; genuinely
   foreign owner → refuse; retry with backoff up to ~2 s (the firmware
   navel-gaze; Linux retries 3×20 ms). Then: read global state; re-apply
   CLOCK_SELECT (rate + ARX1-default source) **only if the readback differs**,
   with the notify-wait; re-read the RX layout; rebuild the ring (fresh
   object); prefill silence; Start → S400 check → timestamps → fresh filler
   context → one full valid lap → `RX_ISOCHRONOUS` = whatever channel the new
   allocation returned → `GLOBAL_ENABLE = 1` → swap source to the FIFO.
   START-BEFORE-ENABLE is preserved verbatim.
9. **Ring lifecycle hardening.** `NuDclTxRing` becomes *enforced* one-shot: a
   second `Build` on the same object is refused (today it would leak the ring
   buffer and double-add the dispatcher). Recovery constructs a fresh ring
   object per segment. The isoch-callback-dispatcher attach moves behind a
   config flag (`attachIsochDispatcher`, default true = current behavior);
   the session attaches once per process and recovery rings pass false.
10. **Audio continuity.** `FilePlayback` already outlives the session: decode
    position, open file, playlist index and FIFO contents all survive a
    segment teardown. Nothing is flushed; the wire carries silence while
    recovering; playback resumes exactly where it stopped. The per-session
    "underruns fail" policy stands unchanged. If the producer had already
    finished (post-EOF), recovery still resumes and the tail/drain semantics
    are unchanged.
11. **Hot-plug policy.** Departure (terminate notification, or a recovery
    re-scan that no longer finds the GUID) → quiesce, then wait for arrival
    **indefinitely** with a periodic status line; Ctrl-C aborts (existing
    two-stage semantics). Arrival → the same `RecoverSession`. `--no-recover`
    restores today's fail-fast for debugging. Recovery attempts are unbounded;
    each phase is internally time-bounded (claim ≤2 s, clock-accept poll as
    today, ring-start budgets as today). Recovery events are anomalies by
    definition → logged loudly with cause and phase timings; the final report
    gains `recoveries=N`.
12. **Session-state refactor.** `RunAudioSession` splits into session-scoped
    state (route, OWNER, clock select, RX layout, encoder, `FilePlayback`
    binding) vs segment-scoped state (ring, filler), as a small struct with
    SetupDevice / StartSegment / StopSegment / Recover / TeardownDevice; the
    `fail()` unwind becomes state-flag-driven with the same flags in the same
    order. Prints and counters stay byte-compatible with the proven runs
    where practical.
13. **Verification.** Host: `encoder_test` grows the four new rates per
    decision 4. The recovery logic is IOKit-bound and is proven on hardware,
    not host-mocked. E rungs (mini first, then G5): (i) tone + file at each
    of 88.2/96/176.4/192 k — lock[ARX1], slip[none], audibly clean,
    `under=0`; (ii) mid-play cable yank + replug at one SYT-8 and one SYT-16
    rate — self-recovery, playback resumes, `under=0` in the resumed segment;
    (iii) a soft bus reset mid-play (e.g. second device attach) recovers
    without a replug. G5 repeats the compile loop (expect more
    `UInt32`-family 32-bit issues per `1cbcd6d`).

**Phases:** M2.7-A freeze (this section) → M2.7-B/C/D implementation
(compose-directly precedent) → M2.7-E hardware rungs → M2.7-F docs closure.

## M2.7-B/C output — rate matrix + recovery, implemented (2026-08-14)

Same session as the freeze (compose-directly precedent). All host checks
green on Linux/g++ 13; `main.cpp`, `NuDclTxRing.cpp` and
`FireWireLibBusImpl.cpp` compile for the first time on target (M2.7-D, the
usual D-loop).

**B — rate matrix.** `amdtp_tx_encoder` now derives wire rate / dual-wire /
SYT_INTERVAL / FDF from the PCM rate (decisions 2–4); `SytSequence` gained
only the 88.2k→44.1k-machine and 96k→48k-machine mappings — Linux's own
initial-state table confirms the family constants are shared
(`amdtp-stream.c:1746-1757`: `SFC_96000 → {·,1024}`, `SFC_88200 → {·,67}`).
Dual-wire payload layout is channel-major frame pairs per
`dice-stream.c:185-189`. `encoder_test` grew five suites: derived-parameter
table, family-pattern identity (the new rates' cadences are asserted
*identical* to the proven 44.1/48 patterns), 96k stream (4096-tick deltas,
DBC +16), 88.2k stream (4458/4459 ladder, exact 640-lap tiling), and
byte-exact dual-wire layout incl. a mid-packet dry source keeping the pair
structure.

**C — recovery + hot-plug.** Three layers changed:

- `NuDclTxRing`: enforced one-shot (second `Build` refused — it would have
  leaked the ring buffer and dangled the RT-mirrored pointers), and the
  isoch-dispatcher attach moved behind `attachIsochDispatcher` (default
  true; recovery rings pass false — the dispatcher is once-per-process).
- `FireWireLibBusImpl`: new `SetBusEventObserver(onArrival, onDeparture)` —
  forwarded from the existing IOKit matching thunks, fired on the Open()
  run-loop thread outside the lock, cleared by `Close()`. No payload:
  consumers re-scan regardless.
- `legacyaudio/main.cpp`: the decision-12 split. `BringUpDevice()` =
  sections → global → OWNER claim → clock select → RX layout (one code path
  for start and recovery; on recovery the CAS accepts NO_OWNER, the old
  claim, or the new claim, recomputes the owner value with the current node
  id, keeps the session's `originalSelect` restore target, and re-reads the
  layout per the rate-change rule). `RunStreamSegment()` = one ring+filler
  life: build → prefill → start → S400 gate → stamps → lap → RX_ISO →
  ENABLE → FIFO swap → monitor (force-stop, departure, generation poll as
  belt-and-braces) → quiesce, with **no writes into a stale generation** on
  a reset/departure exit. `RunAudioSession` loops segments with the
  unbounded/phase-bounded recovery loop (rescan → re-route → re-claim →
  re-arm; 5 s status heartbeat; Ctrl-C aborts), accumulates totals
  (`recoveries=N` in the final report), and keeps one flag-gated teardown
  path (the old `fail()` unwind and the clean path are now the same code).
  The producer + FIFO survive segments: playback resumes exactly where the
  wire stopped, and recovery cannot pollute the underrun counters (the
  filler is stopped, so nothing pulls). `--no-recover` restores fail-fast.

**Known non-goals / notes for E:** up to one ring lap of already-encoded
audio (8 ms / 80 ms) dies with the old ring on a reset — accepted, a reset
glitches audio anyway; the departure edge fires for ANY device on the bound
bus (false positive = one harmless re-arm); `RescanAndRoute` aborts a
timed-out scan before the callback's captures go out of scope. The CIP SID
is refreshed on recovery (node renumbering — Linux `amdtp_stream_update`
does the same).

**Adversarial review pass (same session, stand-in for the impossible local
compile of `main.cpp`):** an agent verified every identifier/signature in
the refactored `main.cpp` against the real headers (compile surface CLEAN
— M2.7-D expected to get straight through), verified the dual-wire layout,
SYT tables, memset bounds and DBC arithmetic against Linux, and confirmed
`std::optional<ProtocolRegisterIO>` is emplace-only-safe. Fixed from its
findings: (1) OWNER-claim leak — recovery entry cleared `claimed`
unconditionally, so Ctrl-C aborting a `kStartFailed`-triggered recovery
(no reset happened, claim still live) skipped the release and left a
per-run-address claim no later run can match; now cleared only for
reset/departure. (2) `--no-recover` reset exits now clear
`claimed`/`selectChanged` so teardown doesn't write into the stale
generation. (3) `NuDclTxRing::Stop()` now does TurnOffNotification + a
0.05 s run-loop drain before releasing the channel — a queued group/
force-stop Mach message could otherwise fire into a released channel ref
or (per-segment rings) a dead ring object. (5) ownership match in the
OWNER CAS is now by the low-48-bit notification address (this-run
identity, any node id) instead of exact prior values — robust across
multi-reset recoveries. (6) the isoch-dispatcher attach moved after
Build's config validation. Noted, not fixed: the 10 s `RunLoopUntil`
sync-op timeout paths leave armed completions capturing dead frames
(pre-existing legacydice idiom, safe while IOFireWireLib's own command
timeout is shorter; heap-latch refactor deferred).

## M2.7-E output — mini rungs (2026-08-19; 88.2k + G5 owed)

10.15 x86_64 mini, Weiss INT202, tool at `77af3ee` plus the `7b15d76`
stdout-buffering fix. The full session logs live in `~/m27e/*.log` on the
mini, not in this repo — every runtime fact below is what actually ran.

**Pass-bar amendment.** The rig's DAC (Esoteric D-30, ≈1996) locks
32/44.1/48k only (PLL mode; its DSRLL mode tops out at 62 kHz), so every rate
above 48k is inaudible on this rig by construction — "audibly clean" is
amended to the register bar for >48k: `CLOCK_SELECT` accepted, `STATUS`
LOCKED at the PCM rate, `lock[ARX1] slip[none]`, `under=0` (file mode),
`mismatches=0`. Worth recording loudly: the initial ">48k = silence"
symptom cost a diagnostic pass before the DAC's rate ceiling was identified
as the cause.

**Rate matrix.** 96k tone, 15 s, clean twice (`--source-arx1` and
`--keep-source` — identical runs, since the clock select was already ARX1);
176.4k tone, 30 s, clean; 192k file (`t192.wav`, 5.9 s mono, producer-
upmixed) played to the end with `under=0`. All three: clock select accepted
(`0x408`/`0x508`/`0x608`), `STATUS` LOCKED at the full PCM rate — at 192k
the `STATUS` nominal-rate field reads 192000 while the wire itself runs at
96k, i.e. the firmware is genuinely running 4x dual-wire mode, not just
reporting the PCM rate. `lock[ARX1] slip[none]` throughout all three,
`mismatches=0`.

**Dual-wire — first hardware contact, both families.** 176.4k uses the
640-slot ring / 88.2k wire family; 192k uses the 64-slot ring / 96k wire
family; both carry 264 B packets, and the larger IRM bandwidth claim
allocated fine at S400. The RX registers at 4x still report `2 audio + 0
MIDI` ⇒ the firmware does **not** pre-double the channel count: the
encoder's internal DBS-4 derivation (Linux `keep_resources` semantics,
`dice-stream.c:163-195`) is now confirmed on real hardware, not just by host
checks. Caveat kept on record: dual-wire byte **order** (channel-major frame
pairs) remains host-proven only — a wrong pairing would still lock, and
nothing on this rig can hear or register the difference.

**Rung (ii) — yank/replug.** 48k (SYT-8): survived, audible resume,
user-confirmed — the session's own stdout record died in the unflushed
buffer (see the tooling fix below), so the stderr trail (departure flood,
same-GUID re-upsert generation 88→93, recovery bring-up re-read) stands as
the evidence for this rung. 96k (SYT-16): a full logged pass
(`r2b-96-yank.log`, live-interleaved): 16 s clean segment → yank → the
force-stop edge fired first (`bus reset -- quiesced`) → RECOVERY 1 → ~13 s
unplugged with waiting heartbeats → replug, same GUID re-upserted generation
95→100 → OWNER re-claim from `NO_OWNER` (the device forgot its owner, the
`dice.c:239-244` behavior) → the device came back with FACTORY select
`0x0000020c` (48k + Internal): the yank power-cycles the INT202 and wipes
rate/source/owner, so this rung actually proved the full-reboot recovery
variant, not just a soft departure/arrival → re-select `0x408` accepted →
re-armed in 12.9 s on attempt 1 → resumed segment LOCKED 96000 Hz
`lock[ARX1] slip[none]` `under=0`. The final totals line (`recoveries=1`) is
owed from the mini's full log copy. Bonus fact: the INT202's factory select
is 48k + Internal (`0x0C`), which also settles the earlier "lost original
source" question from M2.5 — any unplug restores it.

**Rung (iii) — soft bus reset: DEFERRED** (the M2.7 plan sanctions this).
The LaCie RAID power-on attempt was a no-op — the mini has two FireWire
controllers, the tool binds the INT202's controller, and the LaCie joined
the *other* bus; daisy-chaining is ruled out as a rig fact (the disk does
not come up through the INT202's second port), and no other FireWire
devices are at hand. Un-defer option, decision left open: a `--reset-after
N` debug flag driving `BusReset()` on the `IOFireWireLib` handle
`LocalDeviceInterface()` already returns. Note that rung (ii)'s full-reboot
variant exceeds what rung (iii) would have tested.

**Tooling fix from the rung evidence.** `7b15d76` line-buffers stdout — two
rung records died in unflushed stdio buffers (fully-buffered stdout on a
pipe, plus the second-Ctrl-C `SIG_DFL` re-raise exiting without flushing,
and the first press's own feedback being itself buffered invisible, which is
what invited the second press).

**Open.** 88.2k (the only PCM rate left untested — both of its mechanisms,
the 44.1-family ring and SYT-16, are already hardware-proven via 176.4k and
96k respectively); an optional stereo file at a 4x rate to witness a true
2-channel dual-wire payload; the `recoveries=1` totals line; the G5 repeats
(expect the `1cbcd6d` 32-bit error family); the rung (iii) un-defer
decision.

## M2.6-F + M2.7-F docs tasks — Sonnet run (drafted 2026-08-19)

One Sonnet run closes both outstanding docs debts. The M1/M2 two-tier split
applies (Sonnet drafts, Fable reviews and commits — Ground Rules below stand;
no commits, deliver diffs). **The E-rung logs live in `~/m27e/*.log` on the
mini and are NOT in this repo: every runtime fact you may state is in the
content outlines below, verbatim. Do not invent log excerpts, counter values,
or durations beyond them.** Follow the M2.5-F discipline: cross-read every
flag name, default, status-line field and commit hash against the actual
sources (`main.cpp` `ParseArgs`/`PrintUsage`, `DICETypes.hpp`
`FormatGlobalStatus`/`FormatExtStatus`, real `git log`) before writing it.

- **M26F1 [SONNET] M2.6-E closure + README file-mode currency.**
  (a) Extend the "M2.6-E interim (2026-08-14)" section above into the closure
  record — retitle to "M2.6-E output — mini rung (2026-08-14, G5 owed)" and
  add: file mode was subsequently exercised well past the original bar by the
  M2.7-E runs (96k and 192k files played to the end with `under=0`, looped
  file mode in both yank rungs) — cite the M2.7-E output section rather than
  restating; the G5 runtime rung stays owed and decoupled.
  (b) Bring `tools/legacyaudio/README.md`'s usage/flags coverage current with
  `main.cpp` as of `7b15d76`: file mode (`--file` / bare paths, WAV+AIFF
  formats, the no-resampling file-rate-must-equal-`--rate` rule), `--loop`,
  `--fifo-ms`, the M2.6 `--seconds` semantics (default 30 tone / play-to-end
  files / 0 unlimited), the pre-flight rule (playlist validated before the
  bus is opened), and the file-mode heartbeat fields `fifo=` / `under=`.
  Do NOT document recovery or rates here — that is M27F2.

- **M27F1 [SONNET] M2.7-E output section.** Add
  "## M2.7-E output — mini rungs (2026-08-19; 88.2k + G5 owed)" directly
  after the "M2.7-B/C output" section. Content outline (all facts final,
  from the 2026-08-19 mini session; tool at `77af3ee` + the `7b15d76`
  buffering fix):
  1. **Pass-bar amendment.** The rig's DAC (Esoteric D-30, ≈1996) locks
     32/44.1/48k only (PLL mode; its DSRLL mode tops at 62 kHz), so every
     rate >48k is inaudible on this rig by construction — "audibly clean" is
     amended to the register bar for >48k: CLOCK_SELECT accepted, STATUS
     LOCKED at the PCM rate, `lock[ARX1] slip[none]`, `under=0` (file mode),
     `mismatches=0`. Record this loudly: the initial ">48k = silence"
     symptom cost a diagnostic pass before the DAC ceiling was identified.
  2. **Rate matrix.** 96k tone 15 s clean twice (`--source-arx1` and
     `--keep-source` — identical runs, the select was already ARX1);
     176.4k tone 30 s clean; 192k file (5.9 s mono `t192.wav`,
     producer-upmixed) played to the end, `under=0`. All: select accepted
     (`0x408`/`0x508`/`0x608`), LOCKED at the full PCM rate — at 192k the
     STATUS nominal reads 192000 while the wire runs 96k, i.e. the firmware
     is genuinely in 4x dual-wire mode — `lock[ARX1] slip[none]`
     throughout, `mismatches=0`.
  3. **Dual-wire first hardware contact — both families.** 176.4k =
     640-slot ring / 88.2k wire; 192k = 64-slot ring / 96k wire; 264 B
     slots; the larger IRM bandwidth claim allocated fine at S400. The RX
     registers at 4x still report `2 audio + 0 MIDI` ⇒ the firmware does
     NOT pre-double: the encoder's internal DBS-4 derivation (Linux
     `keep_resources` semantics, dice-stream.c:163-195) is confirmed on
     hardware. Caveat kept on record: dual-wire byte ORDER (channel-major
     frame pairs) remains host-proven only — wrong pairing would still
     lock, and nothing on this rig can hear or register it.
  4. **Rung (ii) yank/replug.** 48k (SYT-8): survived, audible resume,
     user-confirmed — the session record died in the stdout buffer (see 6),
     the stderr trail (departure flood, same-GUID re-upsert gen 88→93,
     recovery bring-up re-read) stands as evidence. 96k (SYT-16): full
     logged pass (`r2b-96-yank.log`, live-interleaved): 16 s clean segment →
     yank → force-stop edge fired first (`bus reset -- quiesced`) →
     RECOVERY 1 → ~13 s unplugged with waiting heartbeats → replug,
     same GUID re-upserted gen 95→100 → OWNER re-claim from NO_OWNER (the
     device forgot its owner, the dice.c:239-244 behavior) → **the device
     returned with FACTORY select 0x0000020c (48k + Internal): the yank
     power-cycles the INT202 and wipes rate/source/owner, so this rung
     proved the full-reboot recovery variant** → re-select `0x408` accepted
     → re-armed in 12.9 s, attempt 1 → resumed segment LOCKED 96000Hz
     `lock[ARX1] slip[none]` `under=0`. The final totals line
     (`recoveries=1`) is owed from the mini's full log copy. Bonus fact:
     INT202 factory select = 48k + Internal (0x0C), which also settles the
     earlier "lost original source" question — any unplug restores it.
  5. **Rung (iii) soft reset: DEFERRED** (the plan sanctions it). The LaCie
     RAID power-on attempt was a no-op — the mini has two FireWire
     controllers, the tool binds the INT202's, and the LaCie joined the
     other bus; daisy-chaining is ruled out as a rig fact (the disk does not
     come up through the INT202's second port) and no other FW devices are
     at hand. Un-defer option, decision open: a `--reset-after N` debug flag
     via IOFireWireLib `BusReset()` on the handle `LocalDeviceInterface()`
     already returns. Note: rung (ii)'s full-reboot variant exceeds what
     rung (iii) tests.
  6. **Tooling fix from the rung evidence:** `7b15d76` line-buffers stdout —
     two rung records died in unflushed stdio buffers (fully-buffered
     stdout on a pipe + second-Ctrl-C SIG_DFL re-raise exits without
     flushing, and the first press's feedback was itself buffered
     invisible, inviting the second press).
  7. **Open:** 88.2k (the only untested PCM rate; both of its mechanisms —
     the 44.1-family ring and SYT-16 — are hardware-proven via 176.4k and
     96k); optional stereo file at a 4x rate to witness true 2-channel
     dual-wire payloads; the `recoveries=1` totals line; the G5 repeats
     (expect the `1cbcd6d` 32-bit error family); rung (iii) decision.

- **M27F2 [SONNET] README rate + recovery sections.** In
  `tools/legacyaudio/README.md`:
  (a) A "Rates" section: the six-rate table from the "M2.7 plan" section
  above (PCM rate / wire SFC / SYT_INTERVAL / packet bytes / ring family),
  one paragraph on dual-wire (>96k: AMDTP at half the PCM rate, two frames
  per data block, channel-major pairs — the DICE quirk, dice-stream.c:
  163-195), caps gating, and the file-rate-must-match rule.
  (b) A "Recovery" section: the default self-recovery loop (quiesce →
  rescan → re-route by GUID → re-claim → re-arm; unbounded attempts, each
  phase time-bounded; 5 s waiting heartbeat; Ctrl-C aborts), `--no-recover`
  fail-fast, the detection edges (force-stop, departure, generation poll),
  what survives a segment (producer + FIFO position; up to one ring lap of
  already-encoded audio is lost — a reset glitches audio anyway),
  `recoveries=N` in the final totals, START-BEFORE-ENABLE preserved across
  recovery.
  (c) Extend the README's runtime-verified matrix with the 2026-08-19 mini
  results condensed to rows, keeping the M2-F precedent: the authoritative
  trail lives in this file's M2.7-E output section — point to it. Phrase
  the D-30 note as a rig constraint (rates >48k verified at register
  level; inaudible on the dev rig because the DAC tops at 48k), never as a
  driver limitation.

## M2.8 plan — CoreAudio HAL integration (frozen 2026-08-20)

**Milestone (roadmap bar):** Music/iTunes on both targets plays to the
INT202, rate follows the source material, the conversion clock chain traces
to the Weiss crystal (not the Mac's), survives replug, clean over an
hours-long soak. Architecture per the roadmap: one persistent streaming
daemon (launchd) owning the FireWire session, DICE session, rings and clock
discipline, plus thin per-OS HAL shims over shared memory + IPC.

### Reference checks (roadmap-mandated set + the wire-observable extras, read 2026-08-19/20)

1. **Apple sample HAL plugins, BOTH generations** — fetched into
   `references/CoreAudio-HAL-samples/` (see its `PROVENANCE.md`; licenses
   verified: NullAudio = MIT © 2024, SampleHardwarePlugIn + CoreAudioSDK =
   Apple Sample Code License © 2007). Apple retired the AudioDriverExamples
   (SimpleAudio) archive sample — its URL 301-redirects to the NullAudio
   sample, so NullAudio is the official AudioServerPlugIn reference. The
   user supplied the Xcode-3.x-era CoreAudio SDK tree (`CoreAudioSDK/`:
   `HAL/HPBase` + `PublicUtility`) 2026-08-20, closing the gap that
   SampleHardwarePlugIn references SDK classes the sample zip lacks
   (`HP_HardwarePlugInInterface.cpp` = the COM-table mapping,
   `HP_IOThread.cpp` = the plugin-owned IO thread).
   Contract facts that shape this plan (all header/sample-verbatim):
   - **ASP (10.15):** the host drives IO purely from the plugin's
     `GetZeroTimeStamp()` — "The series of timestamps provides a mapping
     between the device's sample time and mach_absolute_time()"
     (`AudioServerPlugIn.h:79-82`); anchors are (sampleTime, hostTime,
     seed), a *seed change* tells the host "the device's clock has
     established a new time line … resynchronize" (`:983-991`); successive
     sample times advance by `kAudioDevicePropertyZeroTimeStampPeriod`
     (`:414-419`). IO operations run on a real-time deadline thread
     (`:84-89`); with input+output streams the required ops are exactly
     `ReadInput` and `WriteMix`, both in-place (`:293-325`; NullAudio opts
     into precisely these two, `NullAudio.c:4132-4144`). Anything touching
     IO or structure (rate, formats, ring size, latency, safety offset)
     must go through `RequestDeviceConfigurationChange()` → HAL stops IO →
     `PerformDeviceConfigurationChange()` (`:534-546`; NullAudio's rate
     change: `NullAudio.c:2551-2574`, `:521-565`). Host-side clock
     filtering is selectable via `kAudioDevicePropertyClockAlgorithm`
     (Raw / SimpleIIR default / 12-pt moving average, `:381-401`); drift
     compensation is the host's job and appears to the plugin only as
     variable per-cycle `inIOBufferFrameSize` (`:202-203`).
   - **ASP sandbox (the IPC question the roadmap flagged as unproven —
     answered by the header):** coreaudiod is sandboxed; the plugin may
     only read its own bundle + system frameworks and write nothing but
     cache/temp (`AudioServerPlugIn.h:38-42`). Three documented escape
     hatches, all Info.plist keys: **`AudioServerPlugIn_MachServices`**
     ("the plug-in must list the name of the mach services to be accessed",
     `:44-47`), `AudioServerPlugIn_IOKitUserClients` (`:49-53`),
     `AudioServerPlugIn_Network` (`:55-57`). So a daemon reachable via a
     declared mach service is the *sanctioned* pattern — no XPC needed
     (and XPC does not exist on 10.6 anyway).
   - **AHP (10.6/10.5):** the plugin owns the clock *and* the IO thread —
     it starts `HP_IOThread` and calls every client IOProc itself
     (`SHP_Device.cpp:510-574` CallIOProcs, `:576-632` engine start/stop);
     it implements `GetCurrentTime`/`TranslateTime` from a single anchor
     host time + nominal rate (`:705-745`, `:761-841`, `:949-971`).
     Devices/streams are published via `AudioObjectCreate` +
     `AudioObjectsPublishedAndDied` (`SHP_PlugIn.cpp:80-110`). The plugin
     instantiates in **every audio client process** (master-process
     branching for settings/controls, `SHP_PlugIn.cpp:92-99`,
     `SHP_Device.cpp:124-131`; lazy per-process teardown `Finalize()`
     paths); cross-process exclusion is hog mode. Only interface v4+
     loads into 64-bit processes (ReadMe.txt:16).
2. **FFADO streaming engine — the slave-to-device clock math** (the
   roadmap's second mandated check; `references/libffado-2.5.0/`):
   - Two independent 2nd-order DLLs, both with coefficients `b = √2·ω`,
     `c = ω²`, `ω = 2π·bw_rel`, update `t₁ += b·err + e₂; e₂ += c·err`:
     the **CTR DLL** mapping host time ↔ 1394 ticks (200 ms updates,
     0.5 Hz bandwidth; `CycleTimerHelper.cpp:63-65`, `:493-538`,
     `config.h.in:43-50`) and the **per-stream frame DLL** mapping frame
     index ↔ ticks, updated once per received packet from SYT
     (`TimestampedBuffer.cpp:100-115` coefficients, `:1025-1102` update;
     5 Hz while converging → 0.1 Hz running, `config.h.in:148-151`,
     `StreamProcessor.cpp:1644-1645`).
   - SYT (16-bit) → full tick timestamp reconstruction:
     `sytRecvToFullTicks2` (`cycletimer.h:390-441`).
   - **The period wakeup is a computed absolute sleep, not an IPC signal**:
     extrapolate the RX DLL to the next period boundary
     (`StreamProcessor.cpp:295-325`), convert ticks → host time through
     the CTR DLL, `clock_nanosleep(TIMER_ABSTIME)`
     (`StreamProcessorManager.cpp:1214-1237`). This is the direct
     precedent for HAL shims that self-pace from a shared anchor with no
     per-period IPC.
   - TX slaved to RX: the TX buffer's own DLL is fed
     `RX_period_time + ring_depth × RX_rate` per period
     (`StreamProcessorManager.cpp:1488-1509`), preset from the measured
     RX rate at start (`:830-873`); per-cycle send/empty decision against
     `presentation_time − transfer_delay` with
     `AMDTP_TRANSMIT_TRANSFER_DELAY = 8704` ticks (354 µs, AMDTP 2.1;
     `config.h.in:155-158`, `AmdtpTransmitStreamProcessor.cpp:100-262`).
   - Discontinuities re-anchor the DLL (tail re-set reloads the
     integrator, `TimestampedBuffer.cpp:854-859`,
     `StreamProcessor.cpp:531-539`) instead of slamming it; bus reset
     re-inits the CTR DLL and shuts streaming down to a full re-sync
     (`CycleTimerHelper.cpp:215-227`, `StreamProcessor.cpp:141-150`).
3. **Linux DICE duplex + media-clock recovery** (wire-observable, so
   checked although the roadmap didn't list it):
   - Duplex bring-up order (`dice-stream.c:382-468`): arm the device's TX
     (write `TX_ISOCHRONOUS` = channel, `TX_SPEED`, `:326-375`), arm RX
     (`RX_ISOCHRONOUS`), then **one** `GLOBAL_ENABLE` covers both
     directions (`:442`) — and "The device immediately starts packet
     transmission when enabled" (`:449-450`). Reserve order
     (`:265-324`): stop both + clear enable → release both channels →
     select clock ("the unit can return invalid stream formats" until
     then, `:291-294`) → **re-read BOTH TX and RX layout registers** →
     claim both channels/bandwidth. Dual-wire applies to the device's TX
     stream too (`keep_resources` `:155-195` shared by both directions,
     TX layout regs read at `:222-224`).
   - **Sequence replay ("media clock recovery") — the Strategy B
     mechanism, reference-proven on DICE:** the driver caches the device
     TX stream's per-packet (syt_offset, data_blocks) — SYT normalized
     via `compute_syt_offset(syt, cycle, transfer_delay)`, `SYT_NO_INFO`
     cached as-is (`amdtp-stream.c:506-529`) — and **replays that cadence
     verbatim as the host's transmit sequence**
     (`pool_replayed_seq`, `:542-558`), so the host paces at the device's
     clock with no control loop. Priming: the host sends skip/empty
     packets until every replay cache is more than half full, then
     content starts (`:1588-1630`). dice passes replay=true,
     on_the_fly=false (`dice-stream.c:453`); rx→tx cache association at
     `amdtp-stream.c:2007-2044`. Linux's comment on *why*: devices are
     strict about "invalid sequence of presentation time in CIP header"
     glitching their own TX (`dice-stream.c:449-452`).
4. **NuDCL receive mechanics** (AVS-42 `UniversalReceiver.{h,cpp}`, the
   receive twin of the UniversalTransmitter our TX ring was modeled on):
   per-packet isoch-header capture via
   `AllocateReceivePacket(pool, bag, /*headerBytes*/4, 1, &range)` — one
   header quadlet lands at the head of each cycle buffer, its top 16 bits
   are the packet's data_length (`UniversalReceiver.cpp:389-397`,
   `:1005-1011`; header validity requires an update first,
   `IOFireWireLibIsoch.h:683-698`); every DCL carries
   `kNuDCLDynamic | kNuDCLUpdateBeforeCallback` (`:405`) — the same flag
   pair our TX ring pins; timestamps only on segment-start DCLs
   (`:411-417`), per-cycle time synthesized +1 cycle each (`:1045`);
   segmented chain dead-ending in an overrun DCL, re-linked one segment
   behind the DMA with two `Notify(kFWNuDCLModifyJumpNotification)` per
   segment callback (`:1082-1096`); overrun/force-stop recovery =
   stop/release/re-fixup/re-allocate/restart in-callback (`:1123-1177`,
   `:1191-1194`). Host-clock correlation precedent:
   `GetBusCycleTime` + `UpTime()` read back-to-back, DCL stamp mapped to
   absolute nanoseconds at 125 000 ns/cycle (`:936-1003`). **Caveat, same
   as the TX story:** the NuDCL receive path is compiled out in shipped
   AVS (`AVCVideoServices.h:118`), so our closed-ring deviation below
   needs its own hardware burn-down, exactly like dclprobe did for TX.

### Frozen decisions

1. **Component layout.** New `tools/legacyhal/` with `daemon/`
   (`asfwaudiod`), `shim-asp/` (10.15 AudioServerPlugIn `.driver`),
   `shim-ahp/` (10.6/10.5 AudioHardwarePlugIn `.plugin`), `shared/`
   (C99 header-only shm layout + control protocol, usable by C++23 daemon
   and C++98 shim alike). The session machinery moves out of
   `tools/legacyaudio/main.cpp` into `tools/legacyaudio/audio_session.{cpp,hpp}`
   (BringUpDevice / RunStreamSegment / RunAudioSession and their state
   structs, byte-compatible behavior); `main.cpp` stays as the thin CLI
   over it and the daemon compiles those sources by reference — the
   established cross-tool pattern (legacyaudio already compiles dclprobe's
   `rt_thread.cpp`/`wire_math.cpp` by reference, `Makefile:47,94-98`).
   No forked copies, no double paths.
2. **Clocking = Strategy B, device master (the decision-6 amendment's end
   state).** The daemon leaves CLOCK_SELECT's *source* alone by default
   (INT202 factory default is Internal 0x0C — proven by the M2.7-E yank
   rung) and writes only the rate bits; an explicit config can select
   another device source. The tool-tier ARX1 sync-to-stream default
   **dies at the HAL tier** — the daemon must never put the device on
   ARX1 (user requirement: never propagate the host clock once HAL
   lands). The host slaves: TX pacing via decision 3, the published HAL
   clock via decision 6.
3. **TX cadence slaved by sequence replay (Linux mechanism).** The IR
   ring feeds a replay cache of (syt_offset, data_blocks) per device-TX
   packet; the TX filler consumes the replayed cadence instead of the
   ideal SytSequence once the cache is half-full (prime with the proven
   ideal cadence + silence until then; Linux `amdtp-stream.c:1588-1630`).
   SYT values are rebased with our transfer delay like Linux's
   `compute_syt_offset`. If B-rung observation shows the INT202 TX
   carries `SYT_NO_INFO`, the fallback is FFADO's DLL-slaved SYT
   (frame-DLL output → `TICKS_TO_SYT`); one path gets chosen at B2, the
   other is not built. Cadence flips vs the Build-time slot pattern
   (a data-slot where the pattern has empty or vice versa — the "slew"
   the roadmap sketched) are applied via `SetDCLRanges` +
   `Notify(kFWNuDCLModifyNotification)` from the run-loop thread at
   least half a ring ahead of the DMA head; expected rate ~1 flip pair
   per second at 100 ppm clock offset, less on real crystals — off the
   steady-state hot path, and the ModifyJump engine is runtime-proven at
   S400 (dclprobe S8). Unchanged slots keep the zero-Notify steady state.
4. **IR ring = `NuDclRxRing`, the closed-ring twin of `NuDclTxRing`**
   (new file `ASFWDriver/Isoch/Legacy/NuDclRxRing.cpp` + hpp, added to
   `legacy/sources.mk`). Same discipline as the proven TX ring, deviating
   from AVS's segment-relink design exactly the way TX did (document in
   `tools/dclprobe/AVS_DIFF.md`): exact-capacity pool, per-slot
   `AllocateReceivePacket(headerBytes=4)` into one contiguous allocation,
   `kNuDCLDynamic | kNuDCLUpdateBeforeCallback` on every DCL, **per-slot
   timestamps** (AVS stamps only segment heads; the API allows per-DCL),
   group liveness callbacks only, single explicit branch last→first,
   zero steady-state `Notify`, force-stop handler, one-shot Build/Start/
   Stop lifecycle, S400. Uniform slot capacity = max device-TX packet
   (+4 header bytes, 16-byte stride); actual packet length parsed from
   the captured header quadlet. Consumption = stamp-change polling from
   the RT thread (the TX filler's proven "track progress by change"
   idiom). No overrun DCL: the ring never dead-ends; consumer lag is a
   counted anomaly (clock observation tolerates gaps; the DLL re-anchors
   like FFADO on discontinuity), never a stop. The closed *receive* ring
   is wire-unproven — B1 burns it down before anything depends on it.
5. **Duplex session ordering (wire-observable, Linux-mirrored).**
   Reserve: stop both directions + clear enable → release both channels →
   select clock → re-read BOTH TX and RX layout registers → claim both
   channels + bandwidth. Start: build+start the IR ring and TX ring
   (START-BEFORE-ENABLE now covers *both* rings — the device transmits
   immediately on enable, so the listener must already be running) →
   write `TX_ISOCHRONOUS` + `TX_SPEED` → write `RX_ISOCHRONOUS` → single
   `GLOBAL_ENABLE = 1`. The M2.7 recovery loop (rescan → re-route by GUID
   → re-claim → re-arm) extends to both rings — one recovery path, as
   before. TX-side registers: `TxOffset` mirror of `RxOffset`
   (`dice-interface.h:231-283`: NUMBER/SIZE/ISOCHRONOUS/NUMBER_AUDIO/
   NUMBER_MIDI/SPEED) added to `DICETypes.hpp`.
6. **Zero-timestamp discipline (the HAL clock).** The daemon publishes
   (sampleTime, hostTime, seed) anchors advanced by exactly the published
   `ZeroTimeStampPeriod`, computed by two FFADO-form DLLs: (a) CTR↔host
   from periodic `GetBusCycleTime` + `mach_absolute_time` pairs (the AVS
   correlation precedent; FFADO CycleTimerHelper equations, 200 ms/
   0.5 Hz), (b) device-frames↔CTR fed per IR observation (accumulated
   data_blocks × (dualWire?2:1) frames against packet SYT/arrival
   cycle; FFADO TimestampedBuffer equations, wide→narrow bandwidth
   switch after convergence). Seed increments on every recovery,
   reconfigure, or daemon restart — the header's "new time line" signal.
   Discontinuity policy = FFADO's: re-anchor, reload integrator, never
   slam. The DLLs + anchor math are host-checkable: `make check` vectors
   with synthetic ppm offsets, jitter, and dropouts.
7. **Data plane = one shm segment, mach-transferred.** The daemon owns
   one shared-memory segment handed to shims as a mach memory-entry send
   right (works on 10.6 PPC and 10.15; no filesystem involvement, which
   the ASP sandbox would block). Layout in `shared/asfw_hal_shm.h`:
   C99, fixed-width types, explicit padding, arch-invariant within a
   machine (ppc/ppc64 clients of one daemon see the same layout);
   regions: control/status page (magic, version, epoch, formats, rates,
   counters), anchor seqlock (PPC needs real barriers — `__sync` /
   lwsync), output ring (shim writes, daemon's RT filler reads via the
   `ISampleSource` seam — the daemon-side FIFO source is the third
   `ISampleSource` implementation the seam was designed for,
   `sample_source.hpp:9-10`), input ring (daemon writes from IR decode,
   shim reads; capture stretch). Ring sizes are power-of-two frames,
   decoupled from wire-ring geometry; `ZeroTimeStampPeriod` = shm ring
   size. An epoch field invalidates everything across daemon restarts —
   FW-60's lesson at process scope: no view outlives its epoch.
8. **Control plane = raw Mach IPC, no steady-state traffic.** The daemon
   publishes a bootstrap service via its launchd plist `MachServices`
   key (exists on 10.6 and 10.15); the ASP shim declares the same name
   under `AudioServerPlugIn_MachServices` (the sanctioned sandbox hatch,
   `AudioServerPlugIn.h:44-47`); the AHP shim just does
   `bootstrap_look_up` (no sandbox on 10.6). Message set v1: Attach
   (→ shm memory entry + device caps + current format), StartIO / StopIO
   (refcounted), SetNominalRate (synchronous: returns after the
   reconfigure), Detach; client death via mach port death notifications.
   **No per-period IPC in either direction**: shims self-pace from the
   shm anchors (FFADO's computed-absolute-sleep precedent) — on 10.15
   coreaudiod itself paces from `GetZeroTimeStamp`, on 10.6 the shim's
   IO thread sleeps on `mach_wait_until` computed from the anchor.
9. **10.15 shim (`shim-asp`).** NullAudio-shaped `.driver` (structure may
   be adapted — MIT — with attribution; still written fresh per the
   references rule): fixed object tree (plugin/device/streams), the two
   required in-place ops (`ReadInput` reads the shm input ring at
   `mInputTime`, `WriteMix` writes the shm output ring at `mOutputTime`),
   `GetZeroTimeStamp` returns the seqlock'd anchor, formats = the six
   INT202 rates as `AudioStreamRangedDescription`s, rate change via the
   config-change dance (decision 12). Latency/safety-offset published
   from daemon-measured values (E-rung, not guessed).
10. **10.6 shim (`shim-ahp`).** AudioHardwarePlugIn interface v4 COM
    table implemented directly and fresh (reference:
    `CoreAudioSDK/HAL/HPBase`, esp. `HP_HardwarePlugInInterface.cpp` and
    `HP_IOThread.cpp` — behavioral source only); **system-toolchain-only
    (gcc 4.2 era C++98 or plain C) with zero MacPorts runtime
    dependencies**, because it loads into every audio client process on
    the machine — our C++23 code must not leak into it; `shared/` stays
    C99 for exactly this consumer. Fat ppc/ppc64 if the toolchain
    cooperates (v4 is what 64-bit clients require); ppc-only is an
    acceptable first rung. Plugin-owned IO thread paced by the shm
    anchor calls client IOProcs; `GetCurrentTime`/`TranslateTime`
    interpolate from the anchor pair (rate scalar = measured, not 1.0).
11. **10.6 multi-client policy, v1.** One IO client at a time: AHP has no
    system mixer (every process drives IO itself — the reason hog mode
    exists), so the daemon accepts one StartIO stream-writer and refuses
    the second with a clean hog-style error. Daemon-side N-client mixing
    is recorded as correct post-milestone work, not attempted now. The
    milestone bar (iTunes plays) needs one client. 10.15 is unaffected
    (coreaudiod mixes system-wide above the plugin).
12. **Rate-follows-source.** HAL nominal-rate change → shim →
    `RequestDeviceConfigurationChange` → HAL stops IO →
    `PerformDeviceConfigurationChange` sends SetNominalRate to the
    daemon, which runs the proven M2.7 restart path in Linux's reserve
    order (stop both, clear enable, release, `CLOCK_SELECT` rate write +
    notify-wait — the proven `--toggle-rate` write — re-read both
    layouts, re-claim, re-arm both rings, enable) and returns; the shim
    updates formats and bumps the seed. On 10.6 the same daemon call
    backs `TellHardwareToSetPhysicalFormat`.
13. **Capture (in-milestone stretch, per the roadmap).** The IR ring's
    payloads are AM824-decoded (dual-wire un-pairing above 96k — the
    device TX dual-wires too, decision-5 reference) into the shm input
    ring; the shims publish an input stream (INT202 TX = its S/PDIF
    input, 2 ch). Droppable without failing the milestone if TX-format
    quirks surface — the bar is playback.
14. **Daemon lifecycle.** launchd daemon on both OSes, plist restricted
    to 10.6-era keys (Label / Program(Arguments) / MachServices /
    RunAtLoad / KeepAlive). It owns the DICE OWNER for its GUID for its
    whole life; `legacyaudio`/`legacydice` runs against the same device
    are refused naturally by the OWNER CAS (clean error, no protocol
    needed). M2.9's TUI talks to the same control service — no new
    device-facing surface later.
15. **Out of scope.** MIDI; multiple devices (single-GUID binding as
    today); HAL volume/mute controls (the INT202 exposes none via
    standard DICE global registers); raising the dext-side
    `kDiceMaxSupportedRateHz` ceiling (separate dext decision); 10.5.8
    rungs (the AHP API is 10.5-compatible by construction; no rig time
    in M2.8).

### Phases

**M2.8-A** = this freeze + the reference fetches (done). Then:

- **M2.8-B — wire tier, no HAL code (the physics proof).**
  B1: `NuDclRxRing` + a dclprobe-style IR probe rung — closed receive
  ring mechanics, header capture, per-slot stamps, against the INT202's
  real TX stream (needs the duplex arming from decision 5 to make the
  device transmit at all). First hardware contact for: closed receive
  ring viability, TX SYT validity (real vs NO_INFO), TX layout registers
  at each rate, TX dual-wire at 4x.
  B2: duplex session + replay slaving inside `legacyaudio` (new mode).
  **Bar — the Strategy B proof:** device on its Internal clock (factory
  default), replay-slaved TX, file playback ≥300 s at 44.1k AND 48k,
  audibly clean, zero beeps — the exact configuration that beeped within
  30 s in M2.5 Experiment A's control run — plus the register-bar matrix
  at the four >48k rates (D-30 rig constraint applies as amended in
  M2.7-E). This closes the milestone's core risk before any HAL code
  exists.
- **M2.8-C — daemon extraction + shared plane (mostly host-checkable).**
  `audio_session.{cpp,hpp}` split (tool behavior byte-compatible);
  `asfwaudiod` skeleton (launchd both OSes); `shared/asfw_hal_shm.h` +
  seqlock + control protocol; the two DLLs + anchor publisher with
  `make check` vectors (ppm offsets, jitter, dropouts, discontinuity
  re-anchor).
- **M2.8-V — coreaudiod sandbox probe (any time after A; gates D1).**
  A NullAudio-derived logger `.driver` on the mini answering empirically:
  ad-hoc-signed plugin loads at all; `bootstrap_look_up` of the declared
  MachService from inside the sandbox; memory-entry mapping;
  `GetZeroTimeStamp` call cadence. Logs via unified log (the agent
  sandbox can't read it — hand the user the `log stream` command per the
  standing instrumentation rule).
- **M2.8-D — the shims.** D1: `shim-asp` on the mini → Music plays
  through the daemon. D2: `shim-ahp` on the G5 (reference =
  `CoreAudioSDK/HPBase`, already fetched) → iTunes plays. Mini first,
  G5 second — the M2.7-E precedent.
- **M2.8-E — hardware rungs.** Rate-follows-source from a real app's
  material; mid-play yank/replug under the daemon (recovery + seed bump +
  HAL resync); capture stretch (record the S/PDIF input on the mini);
  hours-long soak on both targets (the anchor DLL's long-horizon drift is
  the thing only a soak can test).
- **M2.8-F — docs closure.**

B/C/D compose directly (the M2.7 precedent); E is user-driven runtime;
F closes the trail. No [SONNET] tags exist for M2.8 yet — they get drafted
per-phase once B lands.

## M2.8-B1 output — IR ring + duplex probe, implemented (2026-08-20)

Composed directly per the plan's phase note; host checks green; the hardware
rung itself is owed (mini first). Everything below compiles into
`tools/legacyaudio` behind one new flag; without `--ir-observe` the tool's
behavior is byte-identical to the proven M2.5-M2.7 paths.

**New transport: `ASFWDriver/Isoch/Legacy/NuDclRxRing.{hpp,cpp}`** (added to
`legacy/sources.mk`) — the closed-ring receive twin of `NuDclTxRing`, per
freeze decision 4: exact-capacity pool, per-slot
`AllocateReceivePacket(headerBytes=4)` (one isoch-header quadlet captured
in-band, host byte order, data_length in [31:16]), `kNuDCLDynamic |
kNuDCLUpdateBeforeCallback` on every DCL, per-slot timestamp + status
pointers, single branch last→first, zero steady-state Notify, S400 pinned,
one-shot lifecycle, force-stop handler. Update lists: non-group-end DCLs
carry {itself} (the TX twin's proven shape); each group-end DCL carries its
WHOLE group's bag plus the liveness callback, so a group's headers/stamps
are guaranteed updated by its callback (the documented AVS semantics,
UniversalReceiver.cpp:425-428) whichever granularity the receive engine
actually delivers — B1 measures it (`burst=`). Channel machinery mirrors
UniversalReceiver with the roles swapped from the TX ring: local port
listening, remote port talking (the device's stand-in), AddListener before
SetTalker, `CreateIsochChannel(doIrm=true)` — the host claims channel +
bandwidth on the device's behalf exactly as Linux keep_resources does.

**New content-side observer: `tools/legacyaudio/ir_observer.{hpp,cpp}`** —
CIP parse (layout identical to `CipHeader.cpp`'s builder) + RT-safe
counters: packet classes (data / CIP-only empty / bad / oversized), DBC
continuity across data packets (reset per segment; no claim on empty-packet
DBC semantics — devices differ), SYT validity split (valid vs NO_INFO —
THE decision-3 observable), data-block accumulation (the device's sample
clock made countable), consumption burstiness, wrong-channel/wrong-DBS
gates, and a 32-entry recent-packet ring (stamp/syt/dbc/fdf/len/blocks)
dumped in the final report. Host check `ir_observer_test` round-trips the
parser through `CipHeaderBuilder` and covers classification, continuity,
oversize, and segment-reset vectors; wired into `make check` (all three
checks green on the dev box).

**`main.cpp` `--ir-observe` mode** (M2.8 freeze decision 5 ordering):
- BringUpDevice additionally reads the TX layout per bring-up (TX_NUMBER/
  TX_SIZE/TX_NUMBER_AUDIO/TX_NUMBER_MIDI — note TX offsets differ from RX:
  no SEQ_START, NUMBER_AUDIO at 0x0C; `DICETypes.hpp` TxOffset already had
  them right) and derives the expected wire DBS with the encoder's own
  dual-wire doubling (device TX dual-wires too, dice-stream.c:155-195; the
  layout registers do not pre-double — the M2.7-E RX finding applied).
- RunStreamSegment builds + starts a fresh per-segment IR ring (512 slots =
  64 ms lap — receive has no cadence-closure constraint — groups of 16,
  slot capacity = 2x the predicted packet) BEFORE any register write, then
  arms `TX_ISOCHRONOUS` + `TX_SPEED(=2)` FIRST, then `RX_ISOCHRONOUS`, then
  the single `GLOBAL_ENABLE` — START-BEFORE-ENABLE extended to both rings
  (the device transmits immediately on enable, dice-stream.c:449-450).
- The RT filler's tick walks the IR ring after the TX ring with the same
  stamp-change idiom (+ a read barrier between stamp and payload loads,
  needed on PPC), feeding the observer. Heartbeat gains
  `ir[pkts= data= empty= bad= syt=v/n dbc!= burst= est=Hz]`; `est` is the
  device PCM rate over the heartbeat window — under `--keep-source`
  (Internal clock) it shows the Weiss crystal's ppm offset against the
  host clock, the first Strategy B measurement.
- Teardown follows Linux finish_session: TX_ISOCHRONOUS=-1 first, then RX,
  then enable=0 (both segment quiesce and session teardown); reset/departure
  quiesce writes nothing into the stale generation (txChannelSet cleared
  like rxChannelSet). Recovery re-reads the TX layout every bring-up and
  refuses a changed TX layout, mirroring the RX guard. IR force-stop is a
  segment-ending reset edge alongside the TX ring's.

**The B1 rung (mini, owed):** first `--ir-observe --seconds 20` tone at 48k
(ARX1 default) — bar: IR channel allocates, stamps advance, `pkts` grows at
~8000/s, `bad=0 oversized=0 wrongCh=0 wrongDbs=0`, est≈48000. Then
`--keep-source` (device on Internal — est shows the crystal offset), then
the rate ladder incl. one 4x rate (expect DBS 4, 264 B data packets,
blocks=16). Record: TX SYT validity (valid vs NO_INFO decides decision 3's
replay-SYT vs DLL-SYT path), DBC continuity, update burstiness, and whether
the closed receive ring runs clean at all (the deviation this rung exists
to burn down). Yank/replug once with `--ir-observe` to see duplex recovery.

## M2.8-C/D output — daemon + shared plane + both shims, implemented (2026-10-28)

Composed directly (the M2.7/M2.8-B1 precedent) on top of the frozen plan,
with the user's direction to get a functional driver first and run the B1/B2
hardware rungs afterwards: everything the freeze defers to "B2 decides" is
built in its reference-mandated form and left measurable rather than
decided. Host checks green (daemon `make check`: clock DLLs, replay
planner, shm plane + IR engine, C99 header; legacyaudio `make check` still
green after the split); the C side (both shims + client library) syntax-
checked against the real 10.6 (as big-endian ppc) and 10.15 (x86_64) SDK
headers from Linux (`tools/legacyhal/check/sdk-syntax-check.sh`); the Mac-
only C++ (daemon main, control server, shm plane, ring additions) is review-
only until the first build on the mini.

**M2.8-C — session extraction + shared plane.**
- `tools/legacyaudio/audio_session.{hpp,cpp}` (decision 1): BringUpDevice /
  RunStreamSegment / RunAudioSession moved out of `main.cpp` verbatim; the
  CLI is a thin wrapper and the daemon compiles the same file by reference.
  Byte-compatible with every hook at its default (diff-reviewed against the
  M2.8-B1 `main.cpp`; the only log-order change is the geometry lines now
  printing before the FIFO line). Hooks: `interrupted`, `pollCommand`
  (stop / set-rate), `monitorPeriodSeconds`, `ringSlotsOverride`, `source`
  (a session-long ISampleSource bound at GLOBAL_ENABLE, the M2.6 decision-7
  discipline generalized from the file FIFO), `irSink` (new `IIrSink` seam
  in `ir_sink.hpp`; `IrObserver` implements it), `txPlan` (new `ITxPlan`:
  explicit per-cycle cadence + slot ownership), `onMonitor`, `onState`,
  `onDeviceInfo` (now carries the encoder's wire geometry), `onRateChangeDone`.
  Rate change (decision 12) is a new segment end `kReconfigure`: clean
  finish_session quiesce → BringUpDevice(recovery=true) with the new rate
  (CLOCK_SELECT rate write + notify wait, both layouts re-read, layout-
  change refused) → geometry rebuilt → re-arm; a refused rate restores the
  previous one. Rate stays mutable session state (`rateHz`) instead of the
  option.
- `AmdtpTxEncoder::EncodeCycleExplicit` (cadence from the caller; the ideal
  machine untouched) + `TransferDelayTicks()`; `NuDclTxRing::SetSlotBytes`
  + `NotifyModified` (runtime reshape; AVS UniversalTransmitter.cpp:804
  SetDCLRanges per packet + :1061-1075 Notify(kFWNuDCLModifyNotification) in
  batches of 30, kernel re-import at IOFWUserIsochPort.cpp:1187).
- `tools/legacyhal/shared/asfw_hal_shm.h` (decision 7): one segment, control
  page (state, rate, caps, channels, ring geometry, safety/latency, counters,
  names, GUID, client write cursor) + anchor seqlock at byte 1024 + two
  page-aligned int32 rings; every field a `uint32_t` (64-bit values and the
  double split lo/hi) so ppc32's power alignment cannot diverge from ppc64/
  x86_64 — pinned by offset assertions valid in C99, C11 and C++. Full
  `__sync_synchronize` barriers (PPC needs real `sync`).
  `asfw_hal_proto.h` (decision 8): raw Mach messages, six ops, ATTACH carries
  the client's session port (dead-name watch) and returns the memory entry.
- `daemon/`: `clock_dll` (FFADO-form second-order DLLs; **deviation from
  FFADO's 0.5 Hz CTR loop: 0.5 Hz converging / 0.05 Hz running**, because
  the HAL anchor needs ~1 ppm rate stability and the GetCycleTime bracket's
  10-20 µs phase jitter becomes tens of ppm of rate noise at 0.5 Hz — host
  check vector `TestHostDllTracksPpm`), `replay_planner` (cache_seq /
  pool_replayed_seq semantics incl. `compute_syt_offset` verbatim, priming
  at one ring lap, lead = half a lap, per-slot plan words, shape apply after
  the filler passed a slot, late / stale / fallback counters), `tx_shaper`
  (ITxPlan over the live ring + the TX clock feed: frame ↔ presentation
  ticks per data packet from the slot's own stamp), `ir_engine` (IIrSink:
  B1 counters + replay cache + AM824 capture decode with dual-wire
  un-pairing), `shm_source` (the third ISampleSource; zero-after-pull,
  underrun vs the client's write cursor; the input writer), `shm_plane`
  (vm_allocate + mach_make_memory_entry_64), `control_server` (CFMachPort on
  the session's run loop, bootstrap_check_in with bootstrap_register
  fallback, parked SET_RATE answered from onRateChangeDone, dead-name
  detach), `main.cpp` (composition: duplex always on, device-master clock,
  640-slot ring for both wire families so the shaper's lead is 40 ms at a
  10 ms monitor cadence, streams silence whenever a device is present,
  waits for the device otherwise; `--tone` bypasses the shim for a daemon-
  only listen test). launchd plist with 10.6-era keys only.
- Published timing: the sample-time domain is the **pull clock** (frame S is
  pulled at H(S)); out_latency = ring lap + transfer delay (≈81 ms at 48 k
  with 640 slots), out_safety 512, in_lead 256, in_safety 512, zero-
  timestamp period 8192. The presentation-clock alternative (large safety
  offset, zero extra latency) is a one-line change in `Derive(leadTicks)` if
  an E rung prefers it.

**M2.8-D — the shims (fresh C99, system toolchain).**
- `client/asfw_hal_client.c`: lookup/attach/detach/start/stop/set_rate over
  the reply port with timeouts, `mach_vm_map` of the entry, anchor read,
  zero-timestamp latch (one stamp per period, seed = daemon epoch + local
  fallback bumps; free-runs on a nominal host-clock map when the daemon has
  no device or is gone — a NullAudio-shaped device until it comes back),
  Float32 ↔ 24-in-32 ring access with the behind-the-pull drop counter.
- `shim-asp/asfwhal_asp.c` (decision 9): NullAudio-shaped object tree
  (plugin 1 / device 2 / streams 3-4, no box, no controls), ReadInput +
  WriteMix in place, GetZeroTimeStamp from the latch, nominal-rate / stream-
  format sets → RequestDeviceConfigurationChange → PerformDeviceConfiguration-
  Change → synchronous SET_RATE. `AudioServerPlugIn_MachServices` in the
  Info.plist. Ad-hoc signed by the Makefile.
- `shim-ahp/asfwhal_ahp.c` (decisions 10-11): interface v4 COM table
  implemented directly, device + 2 streams published in the HPBase order
  (streams under the device, then the device under the system object), IO
  thread under THREAD_TIME_CONSTRAINT_POLICY paced from the anchor map in
  HP_IOThread's anchor + frame-counter form (input = now − safety − buffer,
  output = now + safety + buffer, overload re-anchors), IOProc list with
  per-proc output lists summed into one write, GetCurrentTime/TranslateTime
  from the map with a measured rate scalar, legacy Device*/Stream* entries
  funnelled into the AudioObject dispatch, buffer frame size 32..4096. The
  10.6 header generation has no `kAudioObjectPropertyScope*`, no BaseClass,
  no plug-in DeviceList/TranslateUID, and aliases the CFString name selectors
  and `kAudioDevicePropertyStreamFormat` onto the object ones — the syntax
  check caught each; the shim is written to that generation.

**Known shape of the risk (what the E rungs decide):** the closed receive
ring (B1), the runtime reshape on a closed ring (the AVS precedent is the
open-tail shape), the one-time cadence-phase step at the replay switch
(Linux sends nothing until primed; we send the ideal cadence — flip to an
all-empty prefill if the step is audible), the SET_RATE latency inside the
10.15 configuration-change window (several seconds; coreaudiod's tolerance
unmeasured), and the 10.6 fat ppc/ppc64 build of the shim.

**Rung order:** mini first — `asfwaudiod --tone` (daemon alone, device on
Internal, listen for the M2.5 beep over ≥300 s = the B2 bar without a
shim), then the shim (`ioreg`/Audio MIDI Setup shows the device, any player
plays, rate-follows-source on a 44.1 k track, yank/replug), then the G5
with the same ladder. The B1 observation rung stays owed as its own record
(`legacyaudio --ir-observe`).

## M2.8-R — TX ring reshape after the 2026-11-29 G4 panic (2026-12-05)

**What happened.** The first `asfwaudiod` hardware run (Mac mini G4, 10.6.8,
IOFireWireFamily 4.0.4 / AppleFWOHCI 4.3.4) panicked the kernel within a
minute: NULL `fUpdateIterator` in `AppleFWOHCI_SendDCL::interrupt`. The
replay shaper changed slot lengths with `SetDCLRanges` +
`Notify(kFWNuDCLModifyNotification)` on a running closed ring. The family
re-imports the DCL on the caller's thread with no work-loop gate
(`IOFWUserIsochPort.cpp:1187-1230`); `IOFWDCL::setUpdateList` stores the new
set before it allocates the iterator (`IOFWDCL.cpp:204-231`), and a
completion of that DCL inside the window dereferences NULL. AVS never hits
it: it re-imports only a segment it has unlinked from the DMA path
(`UniversalTransmitter.cpp:1060-1096`). In a closed ring every DCL is
reachable, so **`kFWNuDCLModifyNotification` is banned on a started port**;
`NuDclTxRing` no longer has a call that issues it.

**Kernel facts this design rests on** (read from the 4.3.4/4.0.4 PPC
binaries on the G4 and the family source; AppleFWOHCI is closed source):

- `DCLProgram::notify(kFWNuDCLModifyJumpNotification)` takes the gate and
  calls `link()` per DCL. `SendDCL::link` removes the DCL from its old
  successor's predecessor table (4 entries per DCL), stores one
  branch-address word in the last descriptor, and registers with the new
  successor. No allocation, no recompile. The family side is `setBranch`
  only (`IOFWUserIsochPort.cpp:1235-1293`), at most 64 DCLs per call.
- `SendDCL::compile` sets the interrupt bits and joins the program's
  needs-interrupt array iff the DCL has a callback, an update list, a skip
  callback or a skip branch. A DCL with only a timestamp/status pointer
  gets status-update descriptors and never interrupts.
- `handleInterrupt` first calls `checkForInterrupt` on every entry of that
  array (latch + clear the descriptor status), then walks from the DCL
  after the last handled one, following current branches, to the next
  latched entry; entries the walk misses are picked up by a full scan.
- `SendDCL::update` writes the stamp from the latched status, or — for a
  DCL outside the array — from the live descriptor status. The stamp is
  the 16-bit OHCI timestamp shifted left 12: cycle in [24:12], **three**
  seconds bits in [27:25] (8 s wrap, not 128 s), bits above 27 undefined.
  A DCL that did not run rewrites its previous stamp (or zero, with zero
  status).
- `ReceiveDCL::update` byte-swaps the captured isoch header in place on
  every call, so an RX DCL must be updated exactly once per packet.

**Shape (one shape for the tool and the daemon).**

1. Two fixed send DCLs per slot — alternate 0 (empty length) and alternate
   1 (data length) — over one slot buffer, each with its own stamp and
   status cell. Every branch explicit: both alternates of slot *i* lead to
   the selected alternate of slot *i+1*. Selected alternates are allocated
   first so the program starts on slot 0's baked shape.
2. A slot changes length only by re-pointing its predecessor's two
   alternates (`SetSlotBytes` + `CommitSlots` →
   `kFWNuDCLModifyJumpNotification`, 16 slots per call). No DCL is
   re-imported after Build, so `setUpdateList` is unreachable at run time.
3. Update lists only on the two alternates of each group-end slot (the
   whole group, both alternates): one interrupt and one stamp batch per
   group (TX 8 slots = 1 ms, RX 16 = 2 ms) instead of one per packet, and
   an array of 2·ring/group entries instead of one per DCL. On the G4 the
   old shape cost about 9 M `checkForInterrupt` calls per second in duplex.
   Liveness callbacks are sparse (`callbackGroups`).
4. RX ring: only the group-end DCL carries an update list (was: every DCL
   `{itself}` plus the group bag, which double-swapped the captured header).
5. Filler stamp handshake: at refill the filler invalidates both of the
   slot's stamp cells; the slot is examined again once the planned
   alternate's cell is valid (the group was updated this lap — the twin's
   cell alone is not proof, a preempted group update can write it after
   the invalidation), and among cells with nonzero status cycle continuity
   (expected = previous + 1) picks the alternate that ran. A fresh stamp on the non-planned alternate is a
   late flip (counted); a persistent implausible stamp re-seeds continuity
   (counted). Clean runs print none of `lateFlips`/`cycleBreaks`/`resyncs`.
6. The daemon's TX clock feed extends the 8 s stamp into the 128 s
   CYCLE_TIMER domain against the latest `GetCycleTime` reading.

A late commit still sends one packet at the old length (a wire glitch,
counted), never a kernel fault. The replay planner is unchanged: it replays
the device cadence verbatim; a cadence slip re-points about half the ring
within one lap, which is cheap now that a flip is a branch store.

**Burn-down:** `legacyaudio --flip-burn` inverts every slot on every lap
with the device disabled (8000 flips/s). Bar: minutes without panic or
force stop, `lateFlips=0 resyncs=0 commitErrors=0`.

### M2.8-R output — G4 rungs (2026-12-05, Mac mini G4 10.6.8 + Weiss INT202)

All on the 1.42 GHz single-CPU G4, FW400, INT202 as bus root / cycle master.

| Run | Result |
|---|---|
| `legacyaudio --seconds 20` (tone, ARX1, 64-slot ring) | LOCKED 48 k, `lock[ARX1] slip[none]`, 8021 refills/s, stamp anomalies 0 |
| `legacyaudio --flip-burn --seconds 30` (64 slots, 8 ms lap) | 239 936 flips, no panic, no force stop, `commitErrors=0`; 256 late flips — the 8 ms lap leaves ~1 ms of margin under a 5 ms service loop; all detected, filler never stalled |
| `legacyaudio --rate 44100 --flip-burn --seconds 60` (640 slots) | 480 712 flips, `lateFlips=0 cycleBreaks=0 resyncs=0 commitErrors=0 late=0` |
| same, `--seconds 600` (the burn-down bar) | 4 800 680 flips, `lateFlips=0 cycleBreaks=0 resyncs=0 commitErrors=0 late=0`, no force stop, RT wake lateness p99 14 µs / max 51 µs |
| `legacyaudio --ir-observe --seconds 30` (**the owed B1 rung**) | 8021 pkts/s, data/empty 3:1, `bad=0 wrongDbs=0 dbcBreaks=0`, SYT valid on every data packet (`syt=180480/0`) → replay-SYT stands; est 47 98x–48 01x Hz |
| `asfwaudiod --no-control --once --tone` 45 s (the configuration that panicked) | replay on after priming (322 flips at the switch), `late=0 fallback=0`, stamp anomalies 0, clean teardown |
| `asfwaudiod --no-control --once` 50 s | clock DLL locked, device −8.7 ppm vs host, no reset across six 8 s stamp wraps |
| daemon (launchd job, root) + `asfwhal_ahp.plugin` + `halplay` | HAL publishes "Weiss INT202"; 10 s IOProc: 937 callbacks × 512 frames, 0 discontinuities, 47 999.6 Hz measured; rate 48 k → 44.1 k → 48 k through `kAudioDevicePropertyNominalSampleRate` (client measured 44 099.70 Hz); at 44.1 k the planner flips ~14 slots/s tracking the device clock, `late=0`, `lateFlips=0` |
| same chain, soak: 330 s at 48 k then 330 s at 44.1 k in one daemon run (final tree) | 0 discontinuities at either rate, client-measured 47 999.57 / 44 099.69 Hz, 512-frame buffers; daemon at 44.1 k: 4850 flips, `late=0 stale=0 lateFlips=0 cycleBreaks=0 resyncs=0`, clock −6.9 ppm, no DLL reset after start-up |

Found and fixed on the way:

- `asfwhal_ahp` deadlocked at load: it held a plain mutex across
  `AudioObjectCreate`, and the HAL calls the property handlers back on the
  same thread. The lock is recursive now (HPBase's device-mutex shape), and
  `EngineStop` no longer joins its own thread.
- The RT policy line read REFUSED on the single-CPU box because it was
  printed before the thread had run; it is reported after the first lap.
- DCL stamps wrap every 8 s (three seconds bits), not 128 s; the daemon's
  frame DLL would have re-anchored every wrap.
- First 330 s soak at 44.1 k: the client's IOProc stopped after ~100 s and
  `AudioDeviceStop` hung. The anchor seqlock reader gives up after 32
  retries; on one CPU a real-time reader that preempted the writer
  mid-publication can never see it finish, the client library read that as
  "daemon gone" and fell back to a host-clock map numbered from sample 0,
  and the IO thread slept toward a sample ~100 s away. Now: a failed read
  keeps the previous live map, the fallback map continues the live
  numbering, and the IO thread re-anchors instead of sleeping when the
  time line moves back.
- Same soak: the session's run loop stalls ~125 ms every few minutes (most
  likely a heartbeat register read riding a 1394 split timeout); at 44.1 k,
  where the planner flips ~14 slots/s, one commit landed late
  (`lateFlips=1`: one wrong-length packet). The planner is now serviced
  from the shaper's own time-constraint thread (5 ms period), off the run
  loop.

- Both 44.1 k soaks broke at the same instant, 444 s after daemon start:
  `MachTimebase` scaled with a plain 64-bit multiply, and on the G4's
  1e9/41500882 timebase `ns * denom` wraps 2^64 at 444 s, so the published
  anchor's host time (and the daemon's own host seconds) jumped. Scaling is
  now `MulDivU64` (exact, no 128-bit type needed on ppc32), host-tested
  with an hour of G4 ticks. The seqlock fallback above was a real hole but
  not this trigger.
- The planner's refill cursors were 32-bit and reduced modulo the ring
  length: 2^32 is not a multiple of 640, so after six days of one segment
  the slot mapping would have shifted. They are 64-bit now.

- First real players (2026-12-05, user at the console): BlackOmega, which
  selects its own output device, played through the Weiss. iTunes stayed on
  the built-in output although the Weiss was selected in Sound preferences.
  On 10.6 coreaudiod is the HAL master and arbitrates the default device
  (`AHS_DefaultDeviceManager`; `HALDefaultDevice::SetDefaultDevice` only
  sends it the UID): it had been running since before the plug-in was
  installed, so the UID matched nothing in its own device list. After
  `killall coreaudiod` a default-output client (`afplay`) opens the device.
  Two plug-in defects came with it: the UID depended on whether the daemon
  and the device were up when a process loaded the plug-in (now the fixed
  `ASFW-DICE`), and the device offered itself as default input and as the
  alert-sound device despite the one-client limit (now default output only).

Open after this session: iTunes itself not yet re-tried by the user; the
placeholder device stays published when the daemon has no device, so a
default pointing at it plays into silence instead of falling back to the
built-in output (wants dynamic publication); audible confirmation (nobody was listening — every
result above is register/counter evidence); x86_64/10.15 re-proof of the new
ring shape, and `shim-asp` needs the same look at locks held across host
calls that deadlocked `shim-ahp`.

## Ground Rules for Sonnet sessions

1. Work only tasks tagged [SONNET]; read this whole file first.
2. **Never** delete a source file, move code across layer boundaries, or
   edit `project.yml`/dext build settings. The transport stays excluded,
   not removed.
3. Follow the referenced existing pattern *exactly*; if the pattern does
   not cover a case you hit, stop and report — do not improvise.
4. No commits: deliver diffs + the verification output the task asks for.
   Fable reviews and commits (F2).
5. You cannot compile (no macOS SDK in the sandbox). Do not claim
   "builds"; the only acceptable verification is the one the task
   specifies (greps, `make -n`, reports).
6. Reference the task ID (A1…F2) in your report.
