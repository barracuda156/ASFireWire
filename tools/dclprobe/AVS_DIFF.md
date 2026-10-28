# dclprobe vs. Apple's known-good NuDCL transmitter

Diff of `dclprobe`'s ring construction and start sequence against
`UniversalTransmitter.cpp` from Apple's AVCVideoServices
(`references/FireWireSDK26/Examples/AVCVideoServices-42/`, the NuDCL-only
transmit client in FireWire SDK 26). This is the "new information source"
required by the un-park rule; analysis done 2026-08-09, no code changed yet.

AVS sources have CR-only line endings; all `UniversalTransmitter.cpp` line
numbers below refer to the CR→LF-converted view (`tr '\r' '\n'`). Userlib and
kext cites are `references/IOFireWireFamily/` (IOFireWireLib.CFPlugInProj and
IOFireWireFamily.kmodproj).

## The park symptom, restated

A cadence-baked NuDCL send ring is accepted end-to-end (every call succeeds,
`PrintDCL` shows the program landed, port `GetSupported` healthy) but never
executes: no packets, no timestamps, no callbacks, no error, on both 10.6/PPC
and 10.15/x86_64. Crucially, `--minimal-program` (no user headers, no
timestamp/status pointers, no callbacks) is *also* dead — so per-DCL
decorations are exonerated. Whatever kills it lives in **start conditions,
program topology, DCL flags, or port/channel wiring**. The diff below covers
exactly that space.

## Differences, ranked by likelihood of being the killer

### S1 — Start conditions: AVS never starts "immediately" (PRIME SUSPECT)

AVS constructs a cycle-match mask from `numStartupCycleMatchBits` (default
**13**, `AVSShared.h:101`, constructor `UniversalTransmitter.cpp:129-137`) and
creates the local port with:

```
startEvent = kFWDCLCycleEvent      (whenever mask != 0)
startState = 0
startMask  = 0x01FFF000            (13 bits: the full cycleCount field)
```

(`UniversalTransmitter.cpp:446-457`). The test app comment spells it out:
*"13 bits means start on any 1-second boundary"*
(`UniversalTransmitTest.cpp:156`). So the known-good client **always arms the
talker to start on a cycle match** — it never exercises immediate start.

dclprobe passes `0, 0, 0` (`dcl_probe.cpp:387-395`). Per the API contract
(`IOFireWireBus.h:228-243`) `kFWDCLImmediateEvent` is legal for "start without
waiting" — but its numeric value is only documented prose in the OSS drop (the
enum lives in installed SDK headers; **verify on the Mac that
`kFWDCLImmediateEvent == 0`**), and more importantly the immediate-start talker
path through closed `AppleFWOHCI` is exactly the corner no Apple client tests.
A silently-never-armed IT context here reproduces the park symptom perfectly.

**Experiment:** add a `--start-on-second` mode replicating AVS verbatim:
`kFWDCLCycleEvent / 0 / 0x01FFF000`. Cheapest possible bisect, highest prior.

### S2 — Program topology: AVS never compiles a closed loop

dclprobe builds a compile-time-closed ring: last DCL branches to first
(`dcl_probe.cpp:362-368`), no exit, no overrun DCL, zero `Notify()` calls.

AVS never does this — in either API generation. The NuDCL program is built
**open**: no branches at all at pool-build time (`UniversalTransmitter.cpp:
364-416`), plus one extra "overrun" DCL with a callback and no successor
(`:418-439`). Then, per start (`prepareForTransmit`, `:645-708`):

1. segment-end DCLs get branches to the next segment start, except the last,
   which branches to the **overrun DCL** (`:668-670`) — the compiled program
   always has a terminating tail;
2. every cycle buffer is filled (`:676-682`);
3. **the entire program is pushed with `Notify(kFWNuDCLModifyNotification)`
   in batches of ≤30 DCLs** (`:687-706`; `kMaxNuDCLsPerNotify = 30`, `:80-81`
   — "the maximum number of DCLs that can be passed in a Notify call");
4. only then `AllocateChannel` → `Start` (`startTransmit`, `:506-547`).

While running, each segment callback refills its segment, re-aims the *previous*
tail back into the ring with `SetDCLBranch` +
`Notify(kFWNuDCLModifyJumpNotification, 1 DCL)` (`:1061, :1084-1096`), keeping
exactly one overrun tail alive at all times. Overrun/force-stop → full
stop/re-prepare/restart (`:904-948`). The classic-DCL transmitters
(`DVTransmitter`, `MPEG2Transmitter` classic path) use the same virtual-ring
idiom with `DCLJump` re-patching — **no Apple client ever ships a
compile-time-closed ring to the DCL compiler.** If the translator/compiler
walks the program expecting a terminated chain, a pre-closed loop failing to
arm (without an error surface) is plausible.

**Experiment:** replicate the open-tail shape: build unbranched, add overrun
DCL, set branches, full-program Modify-notify sweep, then allocate/start.
Note: a branch-only change pushed later must use
`kFWNuDCLModifyJumpNotification`, not `kFWNuDCLModifyNotification`.

### S3 — DCL flags: AVS sets `kNuDCLDynamic | kNuDCLUpdateBeforeCallback` on every DCL

Every packet DCL and the overrun DCL get
`SetDCLFlags(dcl, kNuDCLDynamic | kNuDCLUpdateBeforeCallback)`
(`UniversalTransmitter.cpp:387, :433`). dclprobe deliberately calls no
`SetDCLFlags` (README inference item 4 — the enumerator wasn't in the OSS kext
drop). AVS compiles against the stock 10.4/10.5 SDKs, so **the enumerators are
in the installed SDK headers** — that availability question is now closed. If
the compiler treats flag-less DCLs as fusable/static in a way that breaks the
ring's branch, this is the third structural difference that survives the
`--minimal-program` exoneration.

**Experiment:** set both flags on every DCL, matching AVS.

### S4 — User-header mask scope: AVS claims only SY and TAG

AVS per-cycle header/mask (4 quadlets per DCL, header at +0, mask at +2,
`SetDCLUserHeaderPtr(dcl, &q[0], &q[2])`, `:393-395`):

```
header[0] = (tag << 14) | sy
mask[0]   = 0x0000C00F      // "User-control of just the SY and TAG field"
mask[1]   = 0x00000000      // "All bits in this header quad are auto-set!"
```

(`:809-813`). dclprobe's default mask claims **tcode** in quadlet 0 and
**data_length** (`0xFFFF0000`) in quadlet 1 (`wire_math.cpp BuildHeaderMask`);
`--own-full-header` additionally claims spd + channel. README inference item 1
("is data_length honoured or recomputed?") is **answered by policy**: the
known-good client doesn't claim it — leave data_length, tcode, channel, spd to
the DCL engine. (Can't explain the minimal-program failure — `--no-user-header`
was also dead — but the default mask should shrink to `0x0000C00F / 0x0` for
wire correctness. Note `--own-full-header` bakes a channel number before
`AllocateChannel` has picked one — wrong-channel hazard if ever used.)

### S5 — No remote/listener port (structurally cleared, one caveat)

AVS always creates a remote isoch port (`CreateRemoteIsochPort(nub, false, …)`,
`:343-362`) with all five handlers, adds it as **listener**, and the local port
as talker (`:483-487`). Channel and speed selection flow through the remote
port's `GetSupported` (`:824-847`) — note it returns `~1ULL` for "any channel",
i.e. **it excludes bit 0 = channel 63**, and a specific channel as bit
`(63 - chan)`.

dclprobe is talker-only. The userlib source clears this structurally:
`IsochChannel::AllocateChannel` intersects only existing ports' masks
(`IOFireWireLibIsochChannel.cpp:163-180`), calls `AllocatePort` on the talker
(`:204-205`), and `Start()` starts listeners-then-talker, talker alone fine
(`:268-269`). So the missing listener shouldn't prevent start — but with no
listener the channel comes from the talker's full hardware mask, so the chosen
channel number differs from any AVS-shaped run. Low suspicion; replicate only
if S1–S3 all fail.

### S6 — Environment / lifecycle differences (noted, low suspicion)

- **AVS never calls `Open()` on the device.** It gets the local node with the
  plain nub UUID (`kIOFireWireNubInterfaceID`) and no session
  (`AVSCommon.cpp GetFireWireLocalNodeInterface`). dclprobe Opens a v6
  interface. Open succeeding suggests harmless, but the known-good baseline is
  session-less.
- AVS allocates the DCL/data buffer with `vm_allocate` (whole-page), dclprobe
  with `posix_memalign(4096)`. Equivalent on paper.
- `CreateNuDCLPool(nub, 0, …)` — capacity hint 0 vs dclprobe's exact count.
- Timestamp pointer only on **segment-end** DCLs (`:403`); dclprobe stamps
  every DCL. AVS TX never uses `SetDCLStatusPtr` at all.
- Update list of a segment-end DCL is `{itself}` (the saveBag passed to
  `AllocateSendPacket` at `:375-378` collects only the segment-end DCL, then
  `SetDCLUpdateList(dcl, bag)` `:406`) — dclprobe's `--self-update-list`
  matches known-good practice.
- Local port gets `SetFinalizeCallback`; `stopTransmit` waits for it before
  returning (`:464-466, :583-584`). Matters for clean teardown, not start.
- Geometry: default 3 segments × 1000 cycles (`AVSShared.h:97-98`) — one
  callback per 125 ms. Apple's stack is engineered for coarse service
  granularity; ASFW's 750 µs cadence expectation rides buffer writes, not
  callbacks, which is consistent with this.

## README inference items — status after this diff

| Item | Status |
|---|---|
| 1. `data_length` honoured vs recomputed | **Answered by policy: don't claim it.** AVS masks quadlet 1 to 0 entirely; engine owns data_length (and tcode/channel/spd). |
| 2. Header byte order on PPC | **Answered: host order.** AVS stores plain host-order `UInt32` values on both PPC and i386 (`:811-813`); the header words are numeric values, not wire bytes. `--be-headers` unnecessary. |
| 3. v6 interface on 10.6 SDK | Already closed (compiles on both targets). |
| 4. `SetDCLFlags` / `kNuDCLDynamic` | **Answered: exists in installed SDK headers; known-good sets `kNuDCLDynamic \| kNuDCLUpdateBeforeCallback` on every DCL.** → S3. |
| 5. `kFWNuDCLModifyNotification` enumerators | **Confirmed in use**, plus `kFWNuDCLModifyJumpNotification` specifically for branch changes, and a ≤30-DCL-per-Notify limit. |
| 6. Cycle-matched start | **Now the prime suspect** — known-good always starts `kFWDCLCycleEvent / 0 / 0x01FFF000` (next 1-second boundary). → S1. |

## Experiment ladder for the next hardware session

**Implementation status (2026-08-10): steps 1–4 are CODED.** S1 =
`--start-on-second`, S2 = `--avs-shape` (open build + overrun DCL + pre-start
sweep + runtime per-segment re-aim, segment = `--group` cycles), S3 =
`--dcl-flags`, S4 = the new default mask (SY+TAG only; `--own-header` is the
old behaviour). Flags are orthogonal and composable; `--start-on-second
--avs-shape --dcl-flags` is the convergence run. The `kFWDCLCycleEvent` /
`kNuDCLDynamic` / `kNuDCLUpdateBeforeCallback` enumerator question is closed
from `IOFireWireFamilyCommon.h:744-746,1073-1074` (installed SDK header; AVS
compiles against stock SDKs). Step 5 is coded too after the 2026-08-10 run
killed rungs 1–4: S5 = `--remote-port`, S6 = `--no-open` (see the run-results
section below).

Each step is a small dclprobe flag; run in order, stop at first success:

1. `--start-on-second` — S1: `kFWDCLCycleEvent / 0 / 0x01FFF000` (verify the
   `kFWDCLCycleEvent` enumerator value from the installed SDK header first).
2. `--avs-shape` — S2: open-tail program + overrun DCL + pre-start
   full-program Modify-notify sweep (≤30 DCLs per call).
3. `--dcl-flags` — S3: `kNuDCLDynamic | kNuDCLUpdateBeforeCallback` on every
   DCL.
4. Shrink default mask to SY+TAG only (S4) — correctness change regardless of
   which step un-parks it.
5. If 1–3 all fail: add the remote listener port (S5), then the session-less
   local node (S6), converging on a literal AVS replica. If a literal replica
   is also dead, the rig/OS is implicated → run Apple's prebuilt IsocHammer
   (`references/FireWireSDK26/Applications/`, PPC/i386 — G5 only) to settle
   machine vs. program.

## Run results — 2026-08-10, 10.15 mini (no device attached)

**Rungs 1–4 are ALL DEAD**, alone and combined (`--start-on-second`,
`--avs-shape`, `--dcl-flags`, and the three together; S4 default active in
every run). Zero timestamps, zero callbacks, zero overrun fires, zero force
stops, generation stable across each run. Every setup call still succeeds.
Scheduling clean (p99 wake ≈ 31 µs). Note: `localNodeID=0xffc1` in all runs —
the bound bus had a second node (nothing FireWire-audio was attached; likely
an HDD on the other-controller port), IRM ops succeeded.

**New mechanism discovered — `kNuDCLDynamic` gates pre-start Notify.** The
S2-alone run's pre-start sweep failed all 3 batches with `0xe00002e2`
(`kIOReturnNotPermitted`); the S1+S2+S3 run's sweep succeeded 3/3. The only
relevant delta is the S3 flags → a pre-start `kFWNuDCLModifyNotification` is
accepted iff the DCLs carry `kNuDCLDynamic`. Consequences: (a) in the
S2-alone run the branches never reached the kernel, so the kernel-side program
was the *unbranched open chain ending at the overrun DCL* — and even that
never executed (no overrun fire), ruling out ring topology as the killer on
its own; (b) in the convergence run the virtual ring WAS correctly closed
kernel-side (sweep accepted) — still nothing.

**S1–S4 are now exonerated. What survives:** S5 (remote listener port), S6
(session-less local node — AVS never calls `Open()`; the userlib returns the
same interface object for every UUID, `IOFireWireLibDevice.cpp:174`, so the
session is the *only* difference there), and the rig/OS itself. The S5
channel-63 sub-theory is dead on source: the kernel allocator scans channels
from 0 upward (`IOFWIsochChannel.cpp:808-814`), so talker-only allocation
lands on channel 0, not 63.

**Step-5 flags now coded:** `--remote-port` (S5 — full five-handler AVS
listener; also reports the allocated channel number via the AllocatePort
handler, first direct visibility) and `--no-open` (S6). Next run: 5)
`--remote-port`, 6) `--no-open`, 7) all five ladder flags together (the
literal-replica convergence). If that is dead too, the rig/OS is implicated →
IsocHammer on the G5, or the same convergence run on 10.6/PPC.

## Run results — 2026-08-10, round two: S5/S6/convergence DEAD on BOTH targets

`--remote-port`, `--no-open`, and the five-flag literal replica are all dead
on 10.15/x86_64 AND 10.6/PPC — same signature (zero stamps/callbacks/overrun
fires/force stops, generation stable, sweep 3/3 accepted with flags in). The
S5 datum is precise: all five remote-port handlers fired exactly once in the
right order (GetSupported → AllocatePort → Start → Stop → Release) and the
kernel allocated **channel 0** — the userlib channel machinery is proven
end-to-end. The session-less path also works (every call succeeds without
Open()). **The entire ladder S1–S6 is exonerated: a byte-faithful replica of
the known-good client does not transmit on either machine, while every
observable software layer behaves correctly.**

Client-side static analysis is exhausted. Kernel-side, the open half is
gateless: `IOFWUserLocalIsochPort::start()` → `super::start()` →
`fProgram->start()` straight into closed AppleFWOHCI
(IOFWUserIsochPort.cpp:877-891, IOFWLocalIsochPort.cpp:84-93). The
thread-structure difference (AVS builds everything on a dedicated
`CFRunLoopRun()` thread, `FireWireUniversalIsoch.cpp:299-347`) cannot gate a
synchronous start call and timestamps are direct kernel writes to shared
memory — no run loop involved.

### Next: Apple-binary oracle protocol (G5, prebuilt PPC/i386 apps)

`references/FireWireSDK26/Applications/` ships the decisive instruments, and
**IsocHammer is built on the very same AVCVideoServices UniversalTransmitter
NuDCL path this ladder replicated** (its Readme says so), with a
"Callbacks per second" indicator that directly shows whether its DCL program
executes. IsocViewer is a universal isoch receiver scanning all 64 channels —
a wire-truth oracle independent of dclprobe's own liveness signals. Both are
self-contained bundles (AVCVideoServices.framework embedded). Protocol:

1. **IsocHammer alone** on the G5, start one stream. Callbacks/sec moving =
   Apple's own client transmits on this rig → a real difference from dclprobe
   still exists and is findable against a live local oracle. Flat zero =
   Apple's own client is ALSO dead → the OS/rig story is confirmed on Apple's
   own code.
2. **IsocHammer + IsocViewer together** (same machine): does the viewer see
   the hammer's channels? This validates the viewer AND answers whether a
   node receives its own transmitted isoch (self-listen) on this OHCI.
3. **IsocViewer + dclprobe** (`--remote-port` prints the channel; it is 0):
   if the viewer sees channel 0 traffic while dclprobe's own signals are
   dark, the ring RUNS and the park was an observation artifact all along.
4. If self-listen turned out impossible in (2): cable the mini to the G5,
   transmit from 10.15 dclprobe, watch on the G5 viewer — cross-node wire
   truth for the 10.15 side too.

FireBug 2.3 rides along as a bus monitor if the above needs a second angle.
Fallback beyond that: build `UniversalTransmitTest` from the SDK sources on
target with the MacPorts toolchain and bisect Apple's source toward dclprobe
(the reverse bisect — only meaningful if IsocHammer transmits).

### Oracle step 1 result (2026-08-11, G5): IsocHammer PARKS IDENTICALLY

Apple's own prebuilt IsocHammer (controller "Apple Shasta", one stream,
channel 0, S400, length 512): `UT: New stream Channel:0 ...` then, one second
later, `Warning: Stream callbacks stopped!` — Callbacks/S pinned at 0. The
IRM bandwidth claim succeeded (`BW Avail 4391 Bytes 89%`). **Apple's shipped
binary, running Apple's shipped AVCVideoServices UniversalTransmitter,
reproduces the park exactly. dclprobe and the whole ladder are exonerated —
the phenomenon is in the OS/driver/hardware layer, on both rigs.**

Interpretation fork (unresolved until the wire is observed): either (a) the
IT DMA truly never runs, or (b) the DMA transmits but the entire completion
chain (kernel-side DCL update processing → timestamps AND callbacks — both
ride the same completion path) is dark, e.g. a dead IT interrupt. Only a
receiver distinguishes these — protocol steps 2-3 (IsocViewer vs hammer,
then vs dclprobe) are now the decisive observations, with the caveat that a
silent viewer is ambiguous (no self-listen? wire empty? viewer broken?)
until a known-good transmitter exists on the bus.

Cycle-master theory checked against the open kext source and NOT supported:
`finishedBusScan` sets cycle master unconditionally when local is root
(`IOFireWireController.cpp:3366-3367`); `AssignCycleMaster` gates only on
`DelegateCycleMaster`/bad-IRM flags (`:2331-2482`), not on isoch-capable
peers. The LinkControl write itself is closed (AppleFWOHCI).

If the viewer stays silent on steps 2-3, the circle-breaker is device-side
TX: extend `tools/legacydice` with a stream-enable op (Linux
`dice-stream.c` recipe: write TX isoc channel/speed, `GLOBAL_ENABLE`=1) so
the Weiss transmits — one experiment then answers three things: viewer
validity, cycle-start liveness (devices only transmit isoch when cycle
starts flow), and whether host TX alone is dead.

### Oracle steps 2-3 (2026-08-11, G5): viewer silent for both — and a rig fact

IsocViewer detected nothing with IsocHammer running, and nothing with
`dclprobe --remote-port` — expected-but-ambiguous (no validated transmitter
exists; cannot separate empty-wire / no-self-listen / dead-viewer). **Rig
fact disclosed: the G5's "10.6 PPC" is a HACKED build** (Snow Leopard was
Intel-only), so its kernel FireWire stack is non-standard by construction —
the G5 park may be the hack's fault, and the two rigs must be interpreted
separately from here on. The genuine-macOS question now rests entirely on
the 10.15 mini, where no Apple client has ever run (prebuilts are PPC/i386).

Next instruments:
1. **`avs-utt-src.tar.gz`** — Apple's own `UniversalTransmitTest` made
   buildable on the mini (sources CR→LF converted — modern compilers treat
   CR-only files as one line; 6-file link closure; `-std=gnu++98 -w`;
   `-idirafter sdk-shims` supplying `<IOKit/avc/*.h>` if the SDK lacks
   them; two marked liveness-probe lines in the TEST APP only — a healthy
   run prints ~1333 pulls/s, a parked one freezes right after prefetch).
   Parks on the mini = genuine macOS userspace NuDCL isoch dead, proven
   with Apple's client. Runs = a findable difference exists → reverse-bisect
   Apple's source toward dclprobe on the mini.
2. The legacydice stream-enable extension (above) with the Weiss attached,
   on either rig — still the only way to validate IsocViewer and observe
   cycle-start liveness.
3. **Official 10.5.8 control (user proposal, 2026-08-11):** the user also
   has genuine Leopard 10.5.8 — the era-correct official OS this stack
   demonstrably worked on. Running the SAME prebuilts there (they target
   10.4+) separates hacked-10.6 quirks from everything else on the PPC
   side: hammer RUNS on 10.5.8 → hacked build implicated for the G5 park
   AND a live known-good transmitter exists (validate IsocViewer +
   self-listen immediately, then build dclprobe there — reverse-bisect on
   PPC becomes possible); hammer PARKS on official 10.5.8 on the same
   hardware → the hacked-build theory collapses and something
   deeper/common is implicated. dclprobe/avs_utt build there with
   `CXXSTD=gnu++98` and the system toolchain (dclprobe deliberately avoids
   C++11-only constructs; report compile errors as a normal D-loop round).

### Oracle result (2026-08-11, G5, OFFICIAL 10.5.8): IsocHammer WORKS

Callbacks flow in IsocHammer on genuine Leopard 10.5.8 on the same G5
hardware. Precisely scoped: this proves the hardware + era-correct official
OS run Apple's NuDCL transmit path; it says nothing yet about dclprobe, and
it does not yet separate "hacked 10.6 breaks DMA" from "hacked 10.6 breaks
only completion/monitoring delivery" (the user's standing caution). What it
creates is a proven-working environment with a validatable receiver.

Next experiments, in value order (10.5.8 booted):
1. IsocViewer + IsocHammer on 10.5.8 (no compiler needed) — validates the
   viewer and answers same-node self-listen on this OHCI.
2. dclprobe ON 10.5.8 — the most important dclprobe run of the whole
   investigation: our program in a proven environment. Toolchain note: the
   earlier `CXXSTD=gnu++98` suggestion was wrong — dclprobe uses <cstdint>
   and std::snprintf, which are C++11-isms; prefer MacPorts gcc if present
   (same invocation as the hacked build); if only Xcode 3.x system gcc
   exists, a small C++98/tr1 compat patch to dclprobe is needed first.
3. Cable mini -> G5: mini `dclprobe --remote-port` transmitting, validated
   IsocViewer on 10.5.8 receiving — wire truth for the genuine-10.15 side
   (complements avs_utt).
4. Back on hacked 10.6 later: hammer + the now-validated viewer. Viewer
   seeing traffic there proves TX DMA runs and only completions die
   (asymmetric: a silent viewer on 10.6 stays ambiguous, since a global
   completion break would blind RX too).

### BREAKTHROUGH observation (2026-08-11, official 10.5.8): the park is a LATCH

User-observed pattern on 10.5.8, Weiss attached+powered throughout: the FIRST
IsocHammer run after a bus event works (callbacks flow); every subsequent run
parks (callbacks 0 immediately); powering the Weiss off (= bus reset with a
topology change) restores exactly ONE more working run; repeat forever.
dclprobe run in that same session (state unknown, likely wedged) parked with
the usual signature (channel 0 allocated, all remote handlers fired,
generation stable in-run). IsocViewer saw nothing during dclprobe — expected
if wedged; note the viewer was NEVER yet confirmed against a WORKING hammer
stream, and the viewer itself is an active isoch RX client (a possible
confounder AND a possible wedge participant).

**Consequence: every prior "dead" result is suspect — the hidden variable in
the entire matrix was bus/driver STATE, not program shape.** The S1–S6
exoneration stands (those were never the variable), but "userspace NuDCL
isoch is dead on hacked-10.6/10.15" is RETRACTED to unproven: none of those
runs controlled for freshness. The park being state-dependent and
reset-clearable also finally explains why a byte-faithful replica of a
known-good client parks: the client was never the problem.

Theory-shape (unconfirmed, matches the latch pattern): the
cycle-master-disable class of OHCI failure — e.g. a cycleTooLong-style event
clears LinkControl.cycleMaster in hardware and cycle starts stop until
software re-arms it; an isoch TEARDOWN path that wedges cycle-start
generation (or the IT scheduling machinery) host-side would starve every
subsequent program silently while async and IRM stay perfect. Open puzzle
against this theory: dclprobe runs 1→2 straddled a generation bump (3→4,
probably our own Close()-triggered reset) yet run 2 still parked — so either
a same-topology reset does not clear the latch (only topology-change resets
do), or the state lives elsewhere. The experiments below discriminate.

### Fresh-state protocol (10.5.8) — run in exactly this order

1. **Fresh + dclprobe FIRST, no viewer running:** power-cycle (or unplug/
   replug) the Weiss, wait ~5 s, then `./dclprobe --remote-port --seconds 15`
   as the FIRST isoch client since the reset. If timestamps/callbacks flow →
   dclprobe is fully vindicated end-to-end and the investigation becomes
   "what does teardown latch".
2. **Immediately run dclprobe again** (no Weiss touch): parks → OUR teardown
   latches it too (wedge is teardown-generic, not hammer-specific). This pair
   is the core datum.
3. **Fresh again + IsocHammer with IsocViewer already scanning:** validates
   the viewer against a known-working stream (never yet done) and answers
   same-node self-listen.
4. Then carry the fresh-first discipline to the other OSes: hacked 10.6
   (fresh → hammer; fresh → dclprobe) and genuine 10.15 (fresh → dclprobe /
   avs_utt) — their entire result matrices need re-running under state
   control.

### REVERSAL (2026-08-11, 10.5.8, fresh-state discipline): DCLPROBE IS THE WEDGER

Controlled sequence: fresh (Weiss power-toggle) -> dclprobe --remote-port ->
DEAD even fresh. Fresh again -> IsocHammer -> works; stop/start hammer ->
STILL works (hammer runs are repeatable and clean). Then dclprobe once ->
dead -> and from that point every subsequent hammer run parks (0 callbacks)
until the next Weiss power-toggle. **dclprobe both fails intrinsically and
poisons the stack for every later isoch client.** The earlier
"hammer works once then parks" reading is superseded: the interleaved/prior
dclprobe runs were the latch source, not hammer teardown.

Matrix reinterpretation: the hacked-10.6 "hammer parks too" datum is now
suspect in the OTHER direction -- the full dclprobe ladder had run on that
boot before the hammer ever launched, so the hammer likely ran on a
dclprobe-wedged bus. The hacked build may be innocent. All 10.15 results
carry the same contamination (every dclprobe run wedges the next). dclprobe
has plausibly NEVER ONCE run against a clean bus anywhere until today.

Prime suspects, revived with a working oracle: the 10.5.8 runs used only
--remote-port -- DEFAULT shape otherwise: immediate start (0/0/0) and the
compile-time-closed ring exported to the DCL compiler. The full-replica
combo has never run on 10.5.8. A pre-closed ring is an infinite-loop DCL
program with no terminating tail; a teardown of a never-terminating context
wedging the isoch scheduler for the whole controller is exactly the
poison-until-reset shape observed (hypothesis, to be bisected).

### Bisect protocol (10.5.8; EVERY rung starts with a Weiss power-toggle +
### ~5 s wait; IsocHammer runs AFTER each rung as the wedge detector;
### IsocViewer stays closed)

A. Full replica: `./dclprobe --start-on-second --avs-shape --dcl-flags
   --remote-port --no-open --seconds 15`, then hammer.
   Transmits + hammer clean -> culprit is one of the removed defaults ->
   rounds B-E. Parks -> build avs_utt on 10.5.8 (same tarball, era
   toolchain) and diff mechanically against a source-built working client.
B. Drop --start-on-second (immediate start, AVS shape otherwise) -> hammer.
C. Drop --avs-shape (closed ring back) -> hammer.
D. Drop --dcl-flags -> hammer.
E. Drop --no-open -> hammer.
Each rung yields two bits: (transmits?, wedges-hammer?). The wedge bit may
identify the poisoner even where the transmit bit is ambiguous.

### Self-listen answered (fw_callbacks.png): NO — viewer void for same-node use

IsocHammer at 7,999.94 callbacks/s (cycle-locked, ch 0, S400) while
IsocViewer on the SAME controller ("Apple Shasta") scans all 64 channels and
finds None: this OHCI does not deliver its own transmitted isoch packets to
its IR side. Every same-node viewer silence in the record is void as
evidence. Corollary worth more than the viewer: ~8000/s callbacks prove the
kernel completion path (the one that also writes DCL timestamps) works
perfectly on 10.5.8 when a program truly executes — so dclprobe's own
timestamps/callbacks are valid oracles for the bisect, and the viewer is
dropped from the protocol entirely.

### Round A attempt (2026-08-11): parked -- but the run was not provably fresh

Full replica parked (sweep 3/3 accepted, handlers fired, ch 0, no reset
in-run) -- BUT: generation was 40-48, localNodeID CLIMBED across runs
(0xffc1 -> 0xffc2; a 2-node bus should give 0/1 -- phantom self-IDs), and
afterwards the hammer stopped recovering even across Weiss power-toggles
(600 -> 0 immediately). Two lessons: (1) a Weiss power toggle is NOT a
conclusive reset -- the wedge can survive it, and a "powered-off" DICE box
likely keeps its PHY alive on bus power, so the node never actually leaves;
(2) round A therefore ran on an unproven bus and its park is NOT yet a
verdict on the full replica.

Conclusive-reset rule from here on: FULL SHUTDOWN of the Mac (not restart --
PCI power must drop so the OHCI truly resets), FireWire cable disconnected,
then boot. Baseline gate before any experiment: IsocHammer must show ~8000
callbacks/s; no dclprobe result counts unless the hammer was healthy
immediately before AND its health immediately after is recorded (wedge bit).

The decisive triplet, once cleanly baselined: healthy hammer -> round A
(full replica) -> hammer again. If A parks between two healthy hammer runs,
flag-level bisection is over and the instrument switches to avs_utt built
on the G5 (same tarball; era toolchain), morphed stepwise toward dclprobe.
Known structural diffs NOT covered by the six flags, in morph order:
per-DCL interleaved header+mask array vs dclprobe's single shared mask
pointer; vm_allocate vs valloc/posix_memalign; dedicated CFRunLoopRun
thread vs main-thread pumped run loop; nub UUID always vs v6-first.

### CONTROLLED VERDICT (2026-08-11, clean boot, Weiss disconnected)

The triplet ran clean for the first time: hammer healthy (~8000 cb/s) ->
full-replica dclprobe DEAD (gen stable at 4, sweep 3/3, ch 0, handlers
fired) -> subsequent hammer runs wedged (immediate drop to zero). **All six
diffed axes are matched and dclprobe still fails and still poisons: the
killer is a difference the original diff did not rank.** Flag bisection
over; two known-unranked differences are next, then the avs_utt morph:

- **Rung F (zero code) -- geometry:** avs-shape ran as 12 segments x 6
  cycles (72 DCLs); real AVS is 3 x 1000 (3000 DCLs). Segment/program size
  was never controlled. `--group 1000 --ring 3000` replicates AVS geometry
  literally.
- **Rung G (`--pump-before-start`, S7, coded 2026-08-11):** AVS has no
  moment where isoch objects exist without a serviced run loop (dedicated
  CFRunLoopRun thread); dclprobe's loop is unserviced from ring build
  through Start. The flag services it for 2 s in between.
- Then: avs_utt built on the G5, morphed toward dclprobe (shared mask ptr,
  valloc vs vm_allocate, UUID, single-thread flow).

Reset discovery still owed: whether a CABLE plug/unplug (true attach/detach,
unlike a power toggle on a bus-powered PHY) clears the wedge -- if yes,
per-rung resets are cheap; if no, each rung needs a shutdown-boot.

### Hacked-10.6 cleared (2026-08-11): hammer healthy after reboot

After a reboot of the hacked 10.6-PPC build, IsocHammer runs fine (callbacks
flowing). The earlier "Apple's own hammer parks on 10.6" datum is confirmed
as dclprobe-wedge contamination -- the ladder had poisoned the bus first. No
10.6-build FireWire quirks detected. Environment scoreboard: 10.5.8 official
GOOD, hacked 10.6 GOOD, genuine 10.15 untested with an Apple client
(avs_utt queued) but now strongly presumed good. dclprobe: fails and poisons
everywhere -- the sole remaining suspect is whatever unranked difference
rungs F/G and the avs_utt morph will isolate. Both PPC benches are now valid
for the bisect (10.5.8/system gcc or hacked 10.6/MacPorts gcc).

### Rung F result + the S8 hypothesis (2026-08-11)

Rung F (exact AVS geometry, 3x1000, sweep 100/100 accepted): DEAD, and the
wedge again survived a device attach (Weiss plug-in did not restore the
hammer; reboot required). Geometry is exonerated.

**S8 -- transmit speed, the unranked difference with the highest surviving
prior:** dclprobe hardcoded kFWSpeedMaximum as the channel preference, which
negotiates to the TALKER's hardware maximum. The G5's Shasta is FW800 -> 
every dclprobe run there transmitted at S800. The working hammer runs at
S400 (visible in its UI); AVS defaults to S100. FW800-capable controllers
on the mini mean the S800 corner was likely exercised on every rig, every
run, since day one -- and no Apple NuDCL client ever transmits above S400.
A barely-tested S800 IT path that neither arms nor tears down cleanly would
explain both the universal park and the poison. Coded: `--speed N` (0..3 =
S100..S800) pins the channel preference, and the AllocatePort handler's
speed is now captured and printed in every report ("allocated channel: N at
speed Sxxx") -- so the next run confirms the negotiated speed retroactively
for the whole record, whatever its outcome.

Next rung (fresh boot): full replica + `--speed 2`. If it transmits, the
whole saga reduces to "never ask AppleFWOHCI for S800 userspace isoch" --
an ASFW design note, not a blocker. If it parks at a confirmed S400, S7
(--pump-before-start) is next, then the avs_utt morph.

### ROOT CAUSE FOUND (2026-08-11, 10.5.8): S8 -- THE RING RUNS AT S400

Full replica + `--speed 2`: **EXECUTED.** `allocated channel: 0 at speed
S400`; 19,378 callbacks / 20,000 expected (deficit ~620 = the average 0.47 s
cycle-match wait for a 1-second boundary -- i.e. effectively full rate);
timestamps advancing; overrun DCL 0; runtime notify errors 0 (the
per-segment re-aim engine ran ~19k boundaries flawlessly at 750 us
segments); generation stable.

**The killer of the entire multi-month park was the transmit speed.**
dclprobe passed kFWSpeedMaximum as the channel preference; the userlib
negotiates that to the talker's hardware maximum -- S800 on FW800
controllers (G5 Shasta; FW800-era minis) -- and AppleFWOHCI's userspace
S800 IT path silently neither arms nor tears down cleanly (the teardown
poisons all subsequent isoch clients until reboot). No Apple NuDCL client
ever transmits above S400, which is why every known-good reference worked
while a byte-faithful replica parked: the replica inherited dclprobe's
speed request, the one axis the AVS diff never ranked because it lives in
CreateIsochChannel, not in the program.

For ASFW this is the best possible shape of answer: FireWire audio is an
S400 world (the Weiss INT202 is linkSpd=2), so "never request above S400
through this API" is a design note, not a limitation.

Remaining to close the chapter:
1. Wedge bit for the S400 run: hammer immediately after (expected healthy
   -- the poison should have been the S800 teardown).
2. THE design-deciding run: default shape + `--speed 2` (+ --remote-port
   for the speed print) -- immediate start, compile-time-closed ring, no
   flags, zero Notify steady state. If the ORIGINAL cadence-baked design
   runs at S400, the whole ladder was chasing a speed bug and the
   buffer-writes-only hot path is viable as designed.
3. If default shape parks at S400: rerun rungs B-E at --speed 2 to find
   which shape element also matters.
4. Later, measurement refinements on a healthy ring: the timestamp
   lap-delta anomaly (4096-exact vs expected 72), stamp-vs-callback
   cadence, longer runs, 44.1 kHz family, S800 root-cause postmortem
   (kernel-side; optional).

### CHAPTER CLOSED (2026-08-11): the default design RUNS at S400

1. Hammer healthy after the S400 replica run -- the poison was specifically
   the S800 teardown. Wedge mystery closed.
2. **Default dclprobe (immediate start, compile-time-closed ring, no flags,
   no sweep, zero Notify) + `--speed 2`: RUNS.** 18,748 callbacks / 20,000
   (~94%, immediate start), "TRANSMITTING, BUT TIMESTAMPS ARE NOT WRITTEN"
   -- the exact anticipated healthy-ring signature: bare DCLs never get
   stamps; the AVS-shape run already proved stamps advance when DCLs carry
   an update list (+ flags). Every structural suspect (S1-S7) was innocent;
   the entire park was the S800 negotiation.

Probe verdicts:
- Q3 (cadence-baked zero-Notify ring): **YES** -- the ASFW legacy audio hot
  path (buffer writes only) is viable on the NuDCL API at S400.
- Q1 (timestamps): land only for DCLs with update machinery (update list /
  kNuDCLUpdateBeforeCallback); bare DCLs stay dark by design.
- Q2 (encoding): preliminary OHCI-style; the AVS run's 4096-exact lap
  anomaly needs a dedicated measurement run (--update-list at default
  shape, expect per-slot lap = ring length).
- Q4 (callbacks vs polling): callbacks ~94% at 1333/s via a pumped main
  loop; polling requires update lists.

Characterization queue (S400 is proven non-poisoning -- no reboots needed):
`--remote-port --speed 2 --update-list` (stamps at zero Notify + encoding
measurement), same + `--dcl-flags` if dark, 60 s soak, `--rate 44100`
(640-ring), then the 10.15 mini confirmation with `--speed 2`, then the
Weiss end-to-end. S800 kernel-side postmortem: optional curiosity.

### PROBE COMPLETE on 10.5.8 (2026-08-11): all questions answered

Four characterization runs at S400:
1. `--update-list` alone: transmits, stamps DARK -- update list alone does
   not gate timestamp writes.
2. `--update-list --dcl-flags`: **ratio 1.0000** (119,994/120,000), stamps
   on every packet, idle ticks 0, mean 6.0 new/tick. **Timestamp encoding
   ANSWERED: full CYCLE_TIMER layout** (seconds[31:25]|cycle[24:12]|
   offset[11:0]), offset zeroed (cycle-quantized) -- raw samples step by
   0x1000/cycle, CYCLE_TIMER lap row = 64 exactly (= ring length). The
   earlier AVS-run "4096-exact" anomaly was aliasing from applying the
   13-bit OHCI decoding to full-CYCLE_TIMER values.
3. 60 s soak (`--update-list`): stable, no force stops; callbacks at
   exactly 4x the 15 s figure.
4. `--rate 44100`: the 640-DCL (80 ms) cadence ring runs.

Callback-rate note: the recurring "94%" is placement arithmetic, not loss --
64 % 6 != 0 leaves the last partial group callback-less: 10 callbacks per
64-lap = exactly 1250/s (18,748 twice, 74,992 = 4x); at 44.1k, 106 per
640-lap = 1325/s (39,746 observed). Delivery is deterministic and complete.

**Design package for ASFW legacy audio TX, final:** NuDCL cadence-baked
closed ring, S400 pinned (NEVER kFWSpeedMaximum -- S800 negotiation parks
the context and poisons the controller until reboot), kNuDCLDynamic |
kNuDCLUpdateBeforeCallback on every DCL (+ update-list {self} optional for
stamps; flags are the gate), immediate start fine, zero Notify in steady
state, per-packet cycle-accurate TX timestamps free in shared memory.
Scheduling headroom: p99 wake ~15 us vs the 1.33 ms budget.

### 10.15 mini confirmation (2026-08-10/11): S400 design CONFIRMED cross-platform

Five runs on the genuine 10.15 mini (raw output: `barracuda/dclprobe_mini.txt`),
all `--speed 2` (S400 confirmed in every run's channel-health line:
`allocated channel: 0 at speed S400`):

1. `--remote-port --speed 2 --seconds 15` (default shape, no flags): 0
   packets observed, timestamps dark (raw samples all `0x00000000`),
   18,755/20,000 callbacks (93.8%). Verdict text: "TRANSMITTING, BUT
   TIMESTAMPS ARE NOT WRITTEN" — byte-identical conclusion to 10.5.8's
   default-shape run.
2. `--update-list --seconds 15`: still 0 observed, timestamps still dark,
   18,758/20,000 callbacks. Confirms update-list alone does not gate
   timestamps (10.5.8 characterization run 1, same result).
3. `--update-list --dcl-flags --seconds 15`: **ratio 1.0004**
   (120,042/120,000), timestamps land on every slot, CYCLE_TIMER cycle lap
   clusters exactly on the ring length (min=p50=p99=64, mean=65.5 — the one
   `max=256` sample is a single outlier, not a second cluster), OHCI
   descriptor-style lap flat at 0 (the wrong decoding, as expected). One bus
   reset landed mid-run (gen 6→7, unrelated device activity elsewhere on the
   bus) and did not disturb the ring — 18,756/20,000 callbacks, ratio still
   ~1.0. Matches 10.5.8's "ratio 1.0000, stamps on every packet, CYCLE_TIMER
   lap = 64 exactly" finding, on the second target.
4. `--update-list --seconds 60` (60 s soak of the dark condition, no
   `--dcl-flags`): ratio stayed low (0.0156, 7,504/480,000) with lap deltas
   that do not cluster on 64 (OHCI-style 1,024–4,097; CYCLE_TIMER 0–8,177) —
   noise, not a timestamp signal, consistent with runs 1–2's dark verdict
   extended over a longer window. 75,030/80,000 callbacks (93.8%, same ratio
   as the 15 s runs).
5. `--rate 44100 --update-list --seconds 30` (no `--dcl-flags`): the 640-DCL
   / 80 ms cadence ring runs — 39,759/40,000 callbacks (99.4%), matching
   10.5.8's corresponding 44.1 kHz run (39,746 callbacks) almost exactly.
   Packet ratio stayed low (0.0031) for the same reason as run 4 — no
   `--dcl-flags`, so timestamps are dark; this run answers "does the 640-DCL
   cadence ring transmit on the second target", not "does 44.1 kHz get
   timestamps" (that combination — `--dcl-flags` at the 44.1 kHz ring size —
   was not run on either target).

**The entire 10.5.8 design package now holds on 10.15/x86_64 too:** S400
pinned via `--speed 2`, the `kNuDCLDynamic | kNuDCLUpdateBeforeCallback`
timestamp gate, full CYCLE_TIMER encoding with ring-length-exact lap
clustering, and the 640-DCL 44.1 kHz cadence ring, all cross-platform. The
design is no longer a single-target result.

Not run on the mini (optional, non-blocking — each dimension already has
independent cross-platform confirmation): `--dcl-flags` combined with
`--rate 44100`, and a 60 s+ soak with `--dcl-flags` present.

Remaining outside this bench: Weiss end-to-end listen, optional minimal-gate
run (--dcl-flags without --update-list), the 44.1 kHz + --dcl-flags
combination, and S800 kernel postmortem. 10.15 mini confirmation: DONE
(above). Docs closure (dclprobe README verification section, BUILD_PLAN
isoch-un-park RESOLVED note): DONE, this pass.


## M2.8-C note (2026-10-28): runtime range reshape on the closed TX ring

The HAL daemon's replay-slaved cadence (BUILD_PLAN "M2.8 plan" decision 3)
changes a slot between its data and empty length while the ring runs:
`NuDclTxRing::SetSlotBytes` (SetDCLRanges on the one DCL) + `NotifyModified`
(Notify(kFWNuDCLModifyNotification), batches of 30). The precedent is
Apple's own UniversalTransmitter: per segment callback it programs new
ranges into each DCL (UniversalTransmitter.cpp:804) and notifies the
segment (:1061-1075); the kernel re-imports the DCL in place
(IOFWUserIsochPort.cpp:1187, importUserDCL). Deviation to burn down on
hardware: AVS does this on its open-tail segmented program one segment
behind the DMA; we do it on the closed ring for slots the DMA passed this
lap, at least half a lap (40 ms at 640 slots) before it returns. A late
reshape transmits the new payload at the old length once (counted
`replay_late`), never a stop.
