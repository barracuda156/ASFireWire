# Async/Legacy — IFireWireBus over IOFireWireLib

Concrete `ASFW::Async::IFireWireBus` implementation for the legacy-macOS port
(10.6 PPC, 10.15 x86_64), backed by `IOFireWireLib` instead of ASFW's own OHCI
transport. See `[[legacy-macos-port]]` memory and `tools/dclprobe/README.md`
for the port's overall plan and the isoch probe that gates it.

`FireWireLibBusImpl` is a second production implementation of
`Async/Interfaces/IFireWireBus{Ops,Info}.hpp`, sitting next to the OHCI-backed
`FireWireBusImpl` (`ASFWDriver/Async/FireWireBusImpl.{hpp,cpp}`). Everything
above the interface — `Bus/`, `ConfigROM/`, `Discovery/`, `Protocols/AVC`,
`Protocols/SBP2`, `DeviceProfiles/` — is unmodified; only the object that gets
constructed at the composition root changes per target.

**This directory is not yet wired into any build.** It's Mac-only (IOKit,
CoreFoundation, `IOFireWireLib`) and cannot compile in this repo's Linux
CMake/CI environment. Per `[[exclude-dont-delete]]`, gate it in with a build
condition when the legacy target's CMake/build setup is defined — don't delete
it if that lands later than this code does.

## Why one device interface per node

`IOFireWireLib.h`'s own header doc (`IOFireWireLib.CFPlugInProj/IOFireWireLib.h:41-54`,
vendored under `references/`) says the plugin is created against
*"a reference to the IOKit registry entry of the kernel object (usually of
type `IOFireWireDevice`) representing the device of interest"* — i.e. one
`IOFireWireLibDeviceRef` per node, not one shared session for the whole bus.
`Read`/`Write`/`ReadQuadlet`/`CreateReadCommand`/etc. all take a `device`
parameter documented as *"the service used to create the device interface...
obtained by calling `GetDevice()`"* (`IOFireWireLib.h:906-1120`) — so the
target node is fixed by which service you opened against, not passed in
per-call.

`FireWireLibBusImpl` therefore keeps a session pool:

- One session opened against `IOFireWireLocalNode` (same match dclprobe uses)
  for `GetGeneration()`/`GetLocalNodeID()` (`GetBusGeneration` +
  `GetLocalNodeIDWithGeneration`, `IOFireWireLib.h:1610-1634`).
- Remote nodes: every `IOFireWireDevice` on the bound bus is *tracked* from
  an `IOServiceAddMatchingNotification` watcher, never opened by it. A
  per-device session (exclusive `Open()` against the device's service) exists
  only for a device a caller is about to drive: `AcquireDeviceSession(guid)`
  until `ReleaseDeviceSession(guid)`, `Close()` or removal. Ops on any other
  node go out absolute-addressed on the local session. See "No device opens
  on discovery" at the end for why. Node number comes from the
  `"FireWire Node ID"` registry property Apple's kext sets on each device
  (`IOFireWireFamily.kmodproj/IOFireWireDevice.cpp:686`, full 16-bit `nodeID`
  including bus bits — `fNodeID = info->fAddr.nodeID`).

`FWAddress.nodeID` for an outgoing command is built as `0xFFC0 | node6`, the
same local-bus convention already used throughout ASFW's OHCI path (see
`Controller/ControllerTypes.hpp:49`, `Protocols/SBP2/SBP2WireFormats.hpp:220-225`).
`0xFFC0` = bus `0x3FF` ("local bus", IEEE 1212 CSR convention) with the node
bits cleared.

## Op mapping

| `IFireWireBusOps` | IOFireWireLib | Notes |
|---|---|---|
| `ReadBlock` | `CreateReadCommand` (iid `kIOFireWireReadCommandInterfaceID_v2`) + `Submit` | Heap buffer sized to `length`, freed on completion. `GetTransferredBytes` handles short reads. **Downgraded from `_v3` to `_v2`** after `_v3` produced a non-deterministic IOKit-internal crash on real hardware — see "Runtime-verified" below. `speed` is currently unused as a result (`SetMaxPacketSpeed` is `_v3`-only). |
| `WriteBlock` | `CreateWriteCommand` (`..._v2`) + `Submit` | `data` is copied into a heap buffer immediately (contract only requires it survive the call), matching `IOFireWireLib.h`'s own `SetBuffer`-copies-by-default note. Same `_v3`→`_v2` downgrade as `ReadBlock`. |
| `Lock(kCompareSwap)` | `CreateCompareSwapCommand` (`kIOFireWireCompareSwapCommandInterfaceID_v2`) + `Submit`, then `Locked(cmd, &old)` — or, for a 16-byte operand, `SetValues64(cmd, cmp64, new64)` before `Submit` and `Locked64(cmd, &old64)` after | `operand` decoded as big-endian `[compare‖new]`, width selected by operand size: 8 bytes → 32-bit CAS, 16 bytes → 64-bit CAS (`ProtocolRegisterIO::CompareSwap64BE`, the DICE OWNER-claim path — before this dispatch a 16-byte operand silently became a wrong 32-bit CAS from its first two quadlets). `old` re-encoded big-endian into the response payload regardless of `DidLock()`, matching existing call sites (`Protocols/AVC/PCRSpace.cpp:176-188` infers success by comparing the returned old value itself, not by trusting a status code). `DidLock()==false` still maps to `AsyncStatus::kLockCompareFail` for callers that do check it. `DidLock`/`Locked`/`SetValues64`/`Locked64` are all documented as available in `_v2` and newer (`IOFireWireLib.h:3255-3302`), so the `_v3`→`_v2` downgrade cost nothing here — but the 64-bit path is header-verified only, runtime proof owed (M2-E first check). |
| `Lock(anything else)` | **not implemented** | IOFireWireLib's public device interface only exposes `CompareSwap` (extTcode 0x2) — no generic lock for `kMaskSwap`/`kFetchAdd`/etc. Completes with `kHardwareError`. Checked every `Lock()` call site in the tree (`grep -rn "LockOp::"`): all of them — `PCRSpace`, `CMPClient`, `ProtocolRegisterIO`, `IRMClient`, `ROMScanSessionIRM` — pass `kCompareSwap` only, so this is a real API gap, not a functional regression. |
| `Cancel` | none: marks the operation, no kernel call | The command runs its course and our callback thunk then reports `kAborted`, so the contract's "exactly once, with `kAborted`" holds. The command's own `Cancel(reason)` must never be called, see "Command `Cancel()` panics 10.6.8" below. |
| `GetSpeed` | `GetSpeedToNode` on that node's own session (`IOFireWireLib.h:1649-1660`) | Falls back to `S100` on error and for a node without a held session, per the interface's documented default. `speed` is unused by the ops on this backend, so nothing depends on it. |
| `HopCount` | **not implemented** — always `UINT32_MAX` | `IOFireWireLib`'s public API doesn't expose the self-ID tree/topology graph needed for a real BFS (that's `TopologyManager`'s job on the OHCI path, fed by ASFW's own self-ID parsing, which doesn't run on this backend). `UINT32_MAX` is the interface's own documented "unknown" value — not a guess. Deferred; see below. |
| `GetGapCount` | not overridden — inherits the interface's default `63` | Explicitly documented as the "conservative unoptimised value"; no IOFireWireLib call surfaces the live gap count. |

Generation guard: every op reads `GetBusGeneration()` on the LOCAL session up
front and completes with `kStaleGeneration` (posted via a zero-delay
`CFRunLoopTimer`, never inline) if it doesn't match the caller's generation —
same behaviour as the OHCI-backed `FireWireBusImpl`.

## Inbound address space (`IInboundAddressSpacePort`, M2-B)

The backend additionally implements `Async/Interfaces/IInboundAddressSpacePort.hpp`
— a sibling port to `IFireWireBusOps`, not part of it (the OHCI stack's
inbound path is `Service/LocalRequestWiring` at fixed dext-chosen addresses;
only this backend needs a dynamic register-a-space primitive, so it doesn't
belong on the shared seam). One consumer: DICE notifications for
`tools/legacydice` (M2).

Mechanism, all against the LOCAL node session (which `Open()` requires to
be open — `Device::CreateAddressSpace` refuses on a closed device,
`IOFireWireLibDevice.cpp:1201-1205`):

1. `CreatePseudoAddressSpace(size, refCon=InboundSpace*, queue=1024,
   backingStore=nullptr, kFWAddressSpaceNoReadAccess,
   kIOFireWirePseudoAddressSpaceInterfaceID)`. No backing store is legal
   when no `Auto*` flag is set (`IOFireWireLibDevice.cpp:1206-1212`); the
   queue buffer must be non-zero or write notifications carry no payload
   (the handler's packet pointer aims into it,
   `IOFireWireLibPseudoAddressSpace.cpp:501-505`). `NoReadAccess` makes the
   space a write-only mailbox and disables lock transactions on it,
   mirroring Linux `dice_notification`'s quadlet-write-only stance
   (`dice-transaction.c:140-147`).
2. `SetWriteHandler`, then **the address space's own `TurnOnNotification`**
   (`IOFireWireLib.h:2014`) — the M1 round-one lesson generalized:
   notification gating is per *interface*, and the device interface's
   `TurnOnNotification` (already on since `Open()`) does not cover address
   spaces.
3. `GetFWAddress` reads back the **kernel-chosen** base address — the
   caller cannot pick it. This is why the DICE OWNER claim on this backend
   must use the returned address, and why the dext's fixed
   `NotificationMailbox::kHandlerOffset` / `MatchesDestOffset()` matching
   can never apply here: the composition root's handler feeds
   `NotificationMailbox::PublishInboundNotification()` directly instead.
4. Every write notification must end in `ClientCommandIsComplete` — packets
   are delivered one at a time, in order, and the queue only advances on
   completion (`IOFireWireLib.h:2021-2029`); a missed completion wedges the
   space permanently. The thunk completes unconditionally, including on the
   defensive null-refCon path.

**Wire-ack caveat (differs from Linux):** the kernel acks an in-bounds
write `kFWResponseComplete` from `doPacket` *before* the user handler runs
(`IOFWUserPseudoAddressSpace.cpp:606` — only reads/locks return
`kFWResponsePending` and wait for the client). The handler therefore cannot
influence the response code, so `InboundWriteHandler` returns `void`, and a
junk write our handler rejects still looks successful to the device —
where Linux would send `RCODE_TYPE_ERROR` for a non-quadlet write to the
notify address. Imposed by the Apple stack, not fixable at this layer;
out-of-bounds writes are still refused kernel-side before reaching us.

## Toolchain constraints (same as `tools/dclprobe`)

No ObjC, no blocks, no libdispatch. `IOFireWireLib` is entirely block-free
(verified across all 23 public headers per the dclprobe README), so every
callback here is a plain `extern "C"` C function pointer with a heap-allocated
context passed as `refCon` — the same trampoline pattern documented in
`[[ppc-toolchain-constraints]]`. `UInt32`/`FWAddress`/`IOFWSpeed` are used at
every `IOFireWireLib` boundary (never `uint32_t*` cast through it) for the
same strict-aliasing reason dclprobe calls out.

## What's verified vs. inferred

Nothing in this directory has been compiled yet — unlike `dclprobe`, which was
built and run against real SDKs on both targets before its README was written.
Treat every row below as inference from the vendored `IOFireWireLib.h` header
doc and Apple's kext source (`references/IOFireWireFamily/`, APSL) until a
real build says otherwise:

1. **`FWAddress.nodeID` convention for a per-device session — RESOLVED
   2026-08-08, and the answer is "moot", not "confirmed".** After the first
   end-to-end PASS (round nine below), reading Apple's kext source settled
   what the wire test alone could not distinguish: for any command created
   against a device service (the non-NULL `device` param — every per-device
   path this backend uses), the kernel takes the target node from the
   `IOFireWireDevice` nub itself and **ignores `FWAddress.nodeID`** —
   `IOFWAsyncCommand::initAll` sets `fNodeID` from
   `device->getNodeIDGeneration()` (`IOFWAsyncCommand.cpp:105`, refreshed
   per generation at `:255-256`); only the absolute path (`device == 0` →
   `isAbs`, `IOFireWireUserClient.cpp:2818`) consumes `devAddress.nodeID`
   (`IOFWAsyncCommand.cpp:159`). Consequences: (a) this backend cannot get
   per-device addressing wrong, and node renumbering across bus resets is
   handled by the kext, not by our node-number bookkeeping; (b) the
   `0xFFC0 | node6` value we build is harmless but decorative on these
   paths; (c) the convention only becomes load-bearing if this backend ever
   issues *absolute* reads through the local-node session (e.g. scanning a
   node that has no `IOFireWireDevice` object) — that path is real in the
   API but still completely unexercised here.
2. **`v3` command interfaces — compiles clean on both SDKs, unreliable at
   runtime on 10.15, no longer used.** `_v3`'s UUIDs and struct layouts
   (`SetMaxPacketSpeed`, `GetAckCode`/`GetResponseCode`) are genuinely
   declared on both the 10.6 and 10.15 SDKs — a header-availability question
   that's fully resolved. But requesting `_v3` for `CreateReadCommand`
   against a real device produced a non-deterministic crash inside IOKit's
   own completion dispatch on 10.15 (see "Runtime-verified" below) —
   confirms the general lesson that a header declaring a shape says nothing
   about whether the runtime plugin implements it correctly. Downgraded to
   `_v2` everywhere (`Read`/`Write`/`CompareSwap` commands), which the
   header documents as already having everything actually used here.
   Whether `_v3` is unreliable specifically on 10.15, or on this exact
   machine, or always — not established; simply not used anymore (and
   round ten later showed the crash's real trigger was our own wrong-bus
   generation, so `_v3`'s guilt was never proven). **10.6/PPC runtime:
   verified 2026-08-08 (round thirteen)** — the v6 device interface and
   `_v2` command interfaces work end-to-end against a real device on the
   G5, with output byte-identical to 10.15.
3. **`"FireWire Node ID"`/`"GUID"` registry property names and format**,
   sourced from the kext's own `setProperty` call sites rather than a public
   header — kext-internal implementation detail, not guaranteed API, though
   stable across the kext's history in the vendored source.
4. **Thread safety of calling `Submit()` off the run loop's own
   thread.** Assumed safe (each call is a `mach_msg` round trip to the user
   client) with our own `std::mutex` protecting the session/in-flight maps;
   not confirmed against Apple docs or hardware.
5. **Pseudo address space (M2-B) — source-verified against the vendored
   userlib + kext, zero runtime rounds yet.** The creation signature, the
   address space's own notification gate, the mandatory
   `ClientCommandIsComplete`, the queue-buffer requirement, and the
   pre-acked-write behavior are all read from
   `IOFireWireLibPseudoAddressSpace.cpp` / `IOFireWireLibDevice.cpp` /
   `IOFWUserPseudoAddressSpace.cpp`, not observed on hardware. Two explicit
   inferences: (a) the write handler's `destAddressHi` is masked to its low
   16 bits — the header doc says it *is* the high 16 address bits, but the
   userlib source annotates the value "addr.nodeID, addr.addressHi"
   (`IOFireWireLibPseudoAddressSpace.cpp:505-508`), and the mask is correct
   under either reading; (b) the writer's `UInt32` return value is ignored
   by the userlib (`:500-511`), so the thunk returns 0. First M2-E round
   must confirm: a device write actually reaches the handler, and the
   returned `GetFWAddress` base is claimable in the OWNER register.
6. **64-bit compare-swap: the M2-E round-one failure is ROOT-CAUSED
   (source-verified 2026-08-10, follow-up session) — it was a byte-order
   bug in our own `Lock()`, not a width bug in Apple's `SetValues64`.**
   Round one's working theory ("`SetValues64` can't widen a
   32-bit-created command") is DISPROVED by the userlib 4.8.3 source:
   `CompareSwapCmd::SetValues(UInt64,..)` sets
   `newBufferSize = sizeof(UInt64)` and stores both values, and the
   first `Submit` still carries `kFireWireCommandStale_Buffer` from
   construction, so the kernel sizes the lock from the updated buffer
   (`IOFWUserCommand.cpp:829-830`) — the one-shot
   create-then-`SetValues64` pattern was always width-correct. The real
   contract, verified at every layer: **Apple's compare-swap plumbing
   traffics in raw wire-order byte images, not host-order numbers** —
   see "M2-E round two prep" below for the full citation chain. Our
   `Lock()` decoded the big-endian operand into host-order integers
   (`readBE32` assembly), which on little-endian x86_64 put a
   byte-reversed compare on the wire — failing against any real register
   value, including one just read back as byte-identical to the
   expected value. Exactly what round one observed. On big-endian PPC
   image == number, so the bug was invisible there. Fixed (memcpy raw
   images through, both directions); round-one's proposed
   `CreateCompareSwapCommand64` switch was REJECTED — that factory has
   its own truncation bug (see round two prep). Runtime retest = M2-E
   round two's first check.

## Deferred

- **`HopCount`** — would need the self-ID tree, either by teaching this
  backend to walk the `IOFireWireDevice` parent/child IORegistry tree the kext
  publishes, or by accepting the interface's `UINT32_MAX` "unknown" answer
  permanently on this backend. Not attempted here.
- **Node-appeared/departed events feeding ASFW's own `Discovery/`.** The
  IOKit matching-notification watcher built here is a natural future source
  for that (the kext already does self-ID discovery; ASFW's own topology
  discovery over `IFireWireBus` reads Config ROM, it doesn't need to
  rediscover *that a node exists*), but `IFireWireBus` has no such
  notification method today and this pass doesn't add one.
- **`UnregisterInboundAddressSpace()` while the writer is hot.** Unregister
  extracts the space under the mutex, then `TurnOffNotification` + `Release`
  — but a write notification already queued on the run loop when that runs
  still references the released space (same shape as the command-completion
  race below). Call it on the run-loop thread with the remote writer already
  quiet — for DICE, after the OWNER-release write has completed — which is
  the only teardown order the protocol needs anyway. Not hardened beyond
  that.
- **Commands in flight at `Close()`.** `Close()` first takes every device
  interface off the run loop, so nothing still queued reaches a thunk, and
  frees the commands whose `Submit()` had failed. Commands the kernel is still
  executing cannot be cancelled and may still be written to, so they are left
  allocated and their callers get no callback.
- **Build wiring.** No CMake/Makefile target yet. Needs a decision on how the
  ~52k lines of upper stack get built for this target at all. The
  `IFireWireBus` include chain itself needed three `<DriverKit/IOReturn.h>`
  fixes, not the one originally assumed — `Async/AsyncTypes.hpp`,
  `Common/FWCommon.hpp`, and `Common/ASFWIOReturn.hpp` each had their own
  unconditional include; all three are now gated behind `ASFW_LEGACY_HOST`.
  Found by an actual compile (clang 17 on 10.15, MacPorts GCC 16 on 10.6),
  not by reading — a static grep for "DriverKit" over the reachable chain
  would have caught it just as well and should have been done the first
  time instead of stopping at one file. The wider upper-stack subsystems
  (`Protocols/`, `ConfigROM/`, `DeviceProfiles/`, …) still haven't been
  audited for their own DriverKit includes.

## Compile-verified

As of 2026-08-08, `FireWireLibBusImpl.cpp` compiles clean with
`-DASFW_LEGACY_HOST` on **both** targets: clang 17 / MacPorts on 10.15
x86_64, and MacPorts GCC 16 on 10.6 PPC. This resolves README item 2 above
("`v3` command interfaces on the 10.6 SDK") — they're present and usable
there, not just inferred. Bugs the build attempts actually caught, beyond
the missing macro guards:
- `Impl` was `private` in the header; the .cpp's file-local `PendingRead`/
  `PendingWrite`/`PendingLock` structs (which need an `Impl*` field to
  unregister themselves on completion) couldn't name it. Now `public` —
  the type is still opaque outside the .cpp either way (incomplete).
- `constexpr CFStringRef kNodeIDPropertyName = CFSTR(...)` doesn't hold as a
  constant expression under every toolchain (MacPorts clang 17 rejected it;
  Apple's own Xcode clang has historically been more lenient about
  `__builtin___CFStringMakeConstantString`). Changed to a plain `const`.
- `Lock()` called `Submit`/`Release` through the CompareSwap-specific
  `IOFireWireLibCompareSwapCommandV3Ref`-typed pointer. Those methods are
  declared (via the shared `IOFIREWIRELIBCOMMAND_C_GUTS*` macros) with
  `self` explicitly typed as the *generic* `IOFireWireLibCommandRef` even
  when embedded in the CompareSwap-specific struct — C++ won't implicitly
  convert between the two distinct struct-pointer types the way C would.
  Fixed by routing those calls through `rawCommand` (the as-created generic
  ref) instead, reserving the cast pointer for the genuinely
  CompareSwap-specific `Locked()`/`DidLock()`. This also surfaced that
  `Lock()` was never calling `SetMaxPacketSpeed` at all (unlike
  `ReadBlock`/`WriteBlock`) — now fixed alongside it.

That fourth one is the one worth generalizing: **any call through a
version/type-specific command ref (`*CommandInterfaceID_v3`,
`CompareSwapCommandV3Ref`, etc.) needs to go through the ref whose static
type matches what the method was actually declared with** — check the
macro it came from (`IOFIREWIRELIBCOMMAND_C_GUTS*` → generic
`IOFireWireLibCommandRef`; a struct's own body → that struct's specific
ref), not just whether the call "looks like" it should work on the object
you have in hand.

## Legacy build

`BUILD_PLAN.md` Phases A–C decided and landed the build wiring. This section
is the practical how-to; `BUILD_PLAN.md` stays the authoritative record of
*why* each piece is shaped the way it is (exclusion table, per-primitive
seam mapping).

**Build commands.** A repo-root `Makefile` is the umbrella over `legacy/`
(the static archive) and both consumer tools — it's unrelated to the
DriverKit dext build (`./build.sh` / `project.yml` / Xcode, see the top-level
`CLAUDE.md`) and never touches `ASFWDriver.xcodeproj`:

```sh
make                     # build libasfwlegacy.a, legacybus_probe, legacyscan, legacydice, legacyaudio
make legacy              # just the archive
make legacybus_probe     # just that tool (builds the archive first)
make legacyscan          # just that tool (builds the archive first)
make legacydice          # just that tool (builds the archive first)
make legacyaudio         # just that tool (builds the archive first)
make install             # honours DESTDIR and PREFIX for all five
make clean               # cleans all five
```

`tools/legacyaudio` additionally has its own `make check` (run from that
directory) building and running its encoder's host checks — no macOS SDK
needed, see its README.

Every tunable is `?=` and propagates from the root Makefile into each
sub-make (`legacy/Makefile`, `tools/legacybus_probe/Makefile`,
`tools/legacyscan/Makefile`, `tools/legacydice/Makefile`,
`tools/legacyaudio/Makefile`): `CXX`, `CXXSTD`
(default `c++23`), `CXXFLAGS`, `CPPFLAGS`, `LDFLAGS`, `LDLIBS`, `ARCHFLAGS`,
`PREFIX`, `DESTDIR`. MacPorts-style example (from the root Makefile's own
header comment):

```sh
make CXX=${configure.cxx} CXXFLAGS="${configure.cxxflags}" \
     LDFLAGS="${configure.ldflags}" PREFIX=${prefix}
make install DESTDIR=${destroot} PREFIX=${prefix}
```

**10.6/PPC needs `LDLIBS=-latomic`.** `legacyscan`'s first real link on
MacPorts GCC 16 (32-bit PowerPC) failed with unresolved `std::atomic`
symbols that clang on 10.15 x86_64 never hits — the M1 set genuinely uses
`std::atomic` outside test code (e.g. `Logging/LogRing.hpp`,
`Discovery/DeviceManager.hpp`), and GCC/PPC needs libatomic linked in for
some of it. Pass it as `LDLIBS`, not `LDFLAGS`: every Makefile here links
with `$(ALL_LDFLAGS) -o $@ <objects> <libs> $(ALL_LDLIBS)` (see e.g.
`tools/legacyscan/Makefile`'s `$(SCAN)` rule) — flags meant to affect the
compile/link step go first, but a library that resolves symbols *used by*
the objects before it has to come after them on the command line, which is
what `LDLIBS` is for. Putting `-latomic` in `LDFLAGS` puts it on the wrong
side of that link line and it silently has no effect.

**What M1 covers.** `libasfwlegacy.a` = Config ROM scan/parse/store
(`ConfigROM/` minus `Local/`) + device/unit discovery (`Discovery/`) +
`DeviceProfiles` matching + `Logging`, all running over the
`FireWireLibBusImpl` (`IOFireWireLib`) backend instead of ASFW's OHCI
transport. Excluded (build-level only, nothing deleted — see
`[[exclude-dont-delete]]`): all OHCI transport (`Hardware/`, `Isoch/`,
`Bus/` bus-policy internals, `Async/` minus `Interfaces/`+`Legacy/`),
local Config ROM staging, SelfID/topology capture, `Protocols/AVC`
(deferred indefinitely — no AVC hardware on the bench; see
`BUILD_PLAN.md`'s "AVC (deferred, unscheduled)" milestone note for the
ruled-out raw-address-space approach, kept on record for whenever AVC
hardware appears) and
`Protocols/SBP2` (M3, deprioritized — the legacy OS's own storage stack
already drives SBP-2 disks natively). The full file-by-file reasoning is
`BUILD_PLAN.md`'s "A1 output" exclusion table — read that before adding or
removing anything from `legacy/sources.mk` rather than re-deriving it here.

**What M2 adds.** `tools/legacydice` — DICE/TCAT control-plane over the same
backend, control plane only (no isoch, no stream bring-up, no
AudioDriverKit). One new `.cpp`,
`Audio/Protocols/DICE/Core/DICETransaction.cpp` (appended to
`legacy/sources.mk`), composed directly over `Protocols/Ports/ProtocolRegisterIO`
and this backend's `IInboundAddressSpacePort` implementation (see "Inbound
address space" above) — `DeviceProtocolFactory`/`IDeviceProtocol` and the
stream-coupled `DICEDuplexBringupController`/`DICERestartSession` stay
excluded, same direct-composition precedent M1 set for `legacyscan`. Full
scope-fence reasoning: `BUILD_PLAN.md`'s "M2-A output". Usage, the OWNER-claim
recipe, and the runtime-verified matrix: `tools/legacydice/README.md`.

**What M2.5 adds.** `tools/legacyaudio` — reuses M2's DICE control session to
stream a host-generated AM824/CIP test tone to a device's RX stream 0 over a
`NuDclTxRing` (`ASFWDriver/Isoch/Legacy/`, the dclprobe-proven S400 NuDCL
design) at S400. Three new `.cpp` files appended to `legacy/sources.mk`
(`Audio/Wire/IEC61883/{CipHeader,DbcCounter,Syt}.cpp` +
`Isoch/Legacy/NuDclTxRing.cpp`); the AM824 encoder itself is tool-local
(`tools/legacyaudio/amdtp_tx_encoder.*`), not part of the archive, since
nothing else in the legacy build needs it. Runtime-verified end-to-end
against a real Weiss INT202 on 10.15 x86_64: 48 kHz and 44.1 kHz both stream
audibly clean once the device's clock source is synced to the incoming
stream (`--source-arx1`, the tool's default — see its README's "Clock
source" section for why). Full scope and design reasoning:
`BUILD_PLAN.md`'s "M2.5 plan"; the runtime trail: its "M2.5-E output". Usage
and flags: `tools/legacyaudio/README.md`.

**The `ASFW_LEGACY_HOST` seam.** A third build mode alongside the DriverKit
dext and the CMake-test `ASFW_HOST_TEST` mode: it defines `-DASFW_LEGACY_HOST`
and puts `-I tests/mocks -I ASFWDriver/Testing -I .` on the include path, so
every `<DriverKit/...>` include in the M1 closure resolves against the
vendored mock tree (`tests/mocks/DriverKit/`) instead of a real SDK that
doesn't exist for these targets — with the primitives the mock can't serve
production-adequately mapped elsewhere: `IOReturn` and `mach_time` to the
real platform headers, `os_log` to a stderr shim (10.6 predates
`<os/log.h>`, which appeared in 10.12). Full per-primitive table and the
reasoning behind each mapping is `BUILD_PLAN.md`'s Phase B ("B1 output").

**Mock shadowing (was: tarball packaging rule).** `tests/mocks/` contains,
besides the `DriverKit/` mock the legacy build needs, Linux-host shims
(`libkern/`, `mach/`, `os/`) built to shadow the real macOS SDK on this
repo's CI/CMake host. On an actual macOS target with `-Itests/mocks` on the
path they instead shadow the *real* SDK headers those subdirs duplicate
(first hit: `<libkern/OSByteOrder.h>` resolving to a shim lacking
`OSHostByteOrder`, breaking `CFByteOrder.h`). Found packaging the first E2
source tarball for the 10.15 run; originally handled by a packaging rule
("ship only `tests/mocks/DriverKit/`"), which the M2.5 D-loop promptly
tripped over with a full-repo archive. **Fixed structurally since then:**
every legacy Makefile now uses `-I legacy/mockroot`, a directory whose only
entry is a `DriverKit` symlink into `tests/mocks/DriverKit` — the sibling
shims are never on a legacy include path, and full-repo `git archive`
tarballs are safe to ship as-is.

## Runtime-verified

2026-08-08, `tools/legacybus_probe` against a real device (a Weiss INT_202)
on 10.15 x86_64:

- `Open()`, the local device-interface session, and node discovery via the
  `"FireWire Node ID"` registry property all confirmed working — `--node 1`
  correctly resolved a real session (no `kHardwareError`).
- The first attempted `ReadBlock()` segfaulted, **inside IOKit's own
  completion dispatch** — `IODispatchCalloutFromCFMessage` → `CFRelease` on
  a bad pointer, called from the mach-port run loop source, with no frame
  for `ReadCallbackThunk` anywhere in the backtrace. The kernel-side
  completion arrived; IOKit corrupted something routing it to us, before
  our own code ever ran.
- Root cause: `NodeSession::Open()` called `AddCallbackDispatcherToRunLoop`
  (which only installs the run loop event source — "must be called before
  callback notifications... can function", but doesn't itself turn them on)
  and never called the separate `TurnOnNotification()` needed to actually
  activate them. `NotificationIsOn`'s doc (`IOFireWireLib.h:827`) is
  explicit that this gate covers "callback notifications for this
  interface" generally — not just bus-reset or isoch-specific
  notifications, which is what `tools/dclprobe` exercises (it only ever
  calls `TurnOnNotification` on the isoch *channel* object, a separate,
  unrelated gate — it never issues async command-object reads/writes, so
  this gap was invisible there). Fixed: `NodeSession::Open()` now calls
  `TurnOnNotification()` right after `AddCallbackDispatcherToRunLoop` and
  fails `Open()` if it returns false.

**Retest, same day: the `TurnOnNotification` fix confirmed — a different,
more localized bug found next.** The IOKit-internal crash is gone; the
completion legitimately arrived through the run loop and reached our own
`ReadCallbackThunk` this time (present in the backtrace, unlike before). But
`ctx->owner` — set to `impl_.get()` (always non-null) before the command was
ever submitted — read back as exactly null inside the thunk, causing a
null-`this` crash in `Impl::UnregisterInFlight`. That means the `refcon`
IOKit handed back to the callback did not point at the `PendingRead` we
passed as `CreateReadCommand`'s `inRefCon`. Root cause not yet confirmed.

Fixed defensively in the same commit, in all three thunks: a null-`owner`
check that logs and drops the completion (leaking the one small pending-op
struct, never dereferencing further) instead of crashing — the caller now
sees a timeout instead of a segfault, whatever the underlying cause turns
out to be. Also added a temporary diagnostic print at each `Create*Command`
call site logging the refcon actually submitted, to directly cross-check
against what a future crash (or `LogUnexpectedNullOwner` call) reports —
marked `TODO(legacy-port)` for removal once the mystery is resolved.

**Third round, same day: back to the IOKit-internal crash, with a decisive
clue.** Retesting the defensive fix reproduced the *first* crash shape again
(inside `CFRelease`, no `ReadCallbackThunk` frame) — **not** the null-owner
one from the retest immediately before it, despite byte-for-byte identical
submission code between the two runs. That non-determinism, on its own, is
evidence against a deterministic bug in our own refcon plumbing and for a
race/uninitialized-read inside IOKit's own `_v3` handling. The fault address
made it conclusive: `0xE0008028`, exactly 8 bytes past the `completionStatus`
value observed in the previous run (`0xE0008020`), and the faulting
instruction was `movq 0x8(%rdi), %rcx` — `CFRelease` was called with the raw
`IOReturn` completion status **as if it were a CFTypeRef pointer**, then
dereferenced `+8` into it. IOKit's internal message dispatch is misreading a
status field as an object reference — a structural mismatch consistent with
`_v3`'s completion-message shape not being what this real 10.15 runtime's
dispatcher expects.

Downgraded `ReadBlock`/`WriteBlock`/`Lock` from `_v3` to `_v2` on this
evidence (see the op-mapping table and item 2 above). `_v2` is documented as
already providing everything actually used (`GetTransferredBytes`,
`DidLock`/`Locked`) — the only casualty is `SetMaxPacketSpeed`, so `speed` is
currently an unused parameter in all three methods. **Not yet retested** —
next real-hardware run is what tells us whether `_v2` is actually the fix or
just a different unlucky guess.

**Fourth round, same day: `_v2` moved the crash into our own code.** No
more IOKit-internal crash — the completion legitimately reached
`ReadCallbackThunk`, past the null-owner guard, through
`UnregisterInFlight`, through the user callback (`main.cpp`'s lambda ran
fine) — and then crashed (`EXC_BAD_ACCESS`/`EXC_I386_GPFLT`) on the very
last line, `(*ctx->command)->Release(ctx->command)`. First time this
codebase has ever exercised `Release()` on a real, successfully-submitted
command object from inside its own async completion callback — nothing in
`tools/dclprobe` does this (it releases isoch objects from `StopTransmit()`,
never from inside a completion callback). Leading theory: IOKit's own
completion delivery already drops its internal reference to the command by
the time our callback runs, making a second `Release()` here a
use-after-free — but this is genuinely untested against any prior
precedent in the codebase, unlike the `_v3` theory which had the smoking-gun
address-offset match.

Worth noting: `completionStatus` was `0xE0008020` in this run — **the same
exact value** seen in the second round's crash (before the `_v3`→`_v2`
change). That recurrence across different interface versions suggests this
specific read (Config ROM quadlet 0 on node 1) has never actually
*succeeded* in any attempt so far; every run has hit this same underlying
non-success completion, just crashing via different mechanisms before it
could be reported cleanly. Decoding `0xE0008020` as an `iokit_family_err`
gives `sys=iokit(0x38)`, and a subsystem/code split of roughly `(2, 0x20)`
by the bit-layout `ASFWIOReturn.hpp` itself uses — but that's arithmetic on
our own encoding scheme, not a confirmed read against the real
`IOReturn.h`/`IOKitKeys.h` subsystem table, so treat the exact meaning as
unknown rather than guessed at further.

Fixed (as an isolating experiment, not a confirmed fix): `Release()` is
commented out in all three completion thunks, each leaking one
`IOFireWireLibCommandRef` per operation — harmless for this one-shot
diagnostic process, not acceptable for the production driver long-term.
Also added a raw `completionStatus` hex print in each thunk so a plain run
(no debugger) surfaces it going forward. **Not yet retested.** If the crash
is gone, that confirms the Release-after-completion theory and the real
next question becomes *why this specific read never succeeds* — a separate
problem from any of the crashes so far, possibly a bad understanding of
what "success" looks like for this exact address/node, or a genuine
`_v2`-vs-real-plugin issue, or something about the read itself.

**Fifth round, same day: back to the original IOKit-internal crash —
`Release()` was never the cause. Strategy changed.** With `Release()`
commented out (so the thunk's own body can no longer be the culprit), the
crash reproduced *exactly* the round-1/round-3 signature again: same
address (`0xE0008028`), same stack (`CFRelease` ← `IODispatchCalloutFromCFMessage`
← the mach-port run loop source), **no `ReadCallbackThunk` frame at all** —
meaning the crash happens before our thunk is ever reached, so nothing
inside it (Release() included) could be responsible. Across five rounds
this exact failure has now recurred on builds that differ in interface
version (`_v3` vs `_v2`) and in what the completion thunk does (present,
absent, guarded) — none of which can explain a crash that happens *before*
either of those matters. That rules out every theory tried so far and
points at something more fundamental: a real, intermittent bug in this
10.15 build's `IOFireWireLib`/IOKit async-command completion path itself,
external to anything this backend controls.

**Given that, continuing to vary the async path one guess at a time stopped
being the highest-value move.** The single most important open question —
whether the `FWAddress.nodeID = 0xFFC0|node6` addressing convention is even
correct — doesn't need the async path at all. `tools/legacybus_probe` grew
a `TrySynchronousRead()` diagnostic that bypasses `FireWireLibBusImpl`
entirely: it opens a throwaway device interface directly against the
target node (the exact same open sequence `NodeSession::Open()` already
uses, which has never been where any of the five crashes happened) and
calls `IOFireWireLib`'s *synchronous* `Read()` — a completely different
code path from `CreateReadCommand`/`Submit`/the completion callback, so it
can't be affected by whatever is wrong there. `--test-async` now gates the
original `ReadBlock()`/`Lock()` path behind an explicit opt-in (default
off), so a plain run can no longer crash from this at all — the synchronous
path is now the default, primary test. **Not yet retested.** If it passes,
the addressing convention is settled independently of the async bug, which
can then be chased separately (or deferred) without blocking everything
else that depends on it.

**Sixth round, same day: the synchronous path itself has a bug — a real
finding, but not about IOKit.** First run crashed on an unrelated `FWAddress`
name collision (`main.cpp` now includes `IOFireWireLib.h` directly, which
declares its own global `FWAddress` typedef — fixed by renaming ASFW's local
alias). Second run compiled and ran without crashing at all — real progress
— but `TrySynchronousRead()` failed both quadlets with
`kIOReturnExclusiveAccess` (`0xe00002c5`, decoded via
`err_sub=0`/`sub_iokit_common`). Root cause: `legacybus_probe`'s own test
sequence called `bus.GetSpeed(targetNode)` *before* the synchronous test,
which opens the target node's device exclusively inside
`FireWireLibBusImpl` (via `ResolveRemoteSession`) and never closes it until
`bus.Close()` at the very end of `main()` — so `TrySynchronousRead()`'s own,
separate open of the same node correctly got rejected by IOKit. Two opens in
the same process colliding with each other, not a finding about the device,
`IOFireWireLib`, or the addressing convention. Fixed: `GetSpeed()` is now
only called inside the (still opt-in) `--test-async` block, after the
synchronous test has already opened, read, and closed its own handle.
**Not yet retested with this fix.**

**Seventh round, same day: the ordering fix retested clean, but the exact
same `kIOReturnExclusiveAccess` recurred — real root cause found, likely
reframing every prior crash in this section.** `kextstat`/`ioreg` showed
`WeissFirewireAudio` (bundle `tc.tctechnologies.driver.WeissFirewire`)
**loaded, matched, and active**, bound directly to node 1's
`IOFireWireUnit` — the real exclusive-access holder, not our own code.
Confirmed structurally: `TrySynchronousRead()`'s `Open()` failed with the
same code even as the very first open of the entire process (nothing else
had touched the node yet). Oddly, moments later `FireWireLibBusImpl`'s own
open of the *same* node succeeded (confirmed by `ReadBlock` reaching
`CreateReadCommand`) — two sequential opens, seconds apart, different
outcomes, implying the vendor kext's exclusive hold is intermittent rather
than constant. That would also explain the *non-determinism* across every
one of the five async crashes above: this may never have been a pure
`IOFireWireLib`/IOKit bug in isolation, but resource contention between our
process and `WeissFirewireAudio` both doing FireWire I/O against the same
node concurrently. Next step: `sudo kextunload -b
tc.tctechnologies.driver.WeissFirewire` (verify with `kextstat` it actually
stays unloaded — IOKit may reprobe and reload it immediately since the
device is still plugged in and matches) and retest uncontended. Not yet
done.

**Eighth round, same day (after reboot and kext unload): both round-7
conclusions overturned.** With `kextstat | grep -i weiss` confirming the
vendor kext gone: (1) the synchronous path still failed both quadlets with
the identical `0xe00002c5` — deterministically, in two consecutive runs;
(2) the async path still segfaulted right after `ReadBlock: submitting` —
now provably *uncontended*, refuting round 7's contention hypothesis for
the five async crashes and reinstating round 5's conclusion (a genuine
`IOFireWireLib`/IOKit completion-dispatch bug, external to this backend).
The real exclusive-access holder was **our own process all along**:
`FireWireLibBusImpl::Open()` arms its `IOFireWireDevice` matching
notification and immediately drains the initial iterator
(`DeviceAddedThunk`), which eagerly opens a `NodeSession` — an exclusive
device `Open()` — on *every* `IOFireWireDevice` already in the registry
and holds it until `Close()`. Round 6's fix removed the only *explicit*
pre-sync-test open (`GetSpeed`) but missed this implicit one. Both round-7
anomalies dissolve: "failed on the very first open of the whole process"
had a false premise (the arm-drain inside `bus.Open()` had already opened
the node), and the backend's "successful open moments later" was never a
second open at all — `ResolveRemoteSession` hit the `remotes` cache on the
very session the arm-drain created. No intermittent vendor-kext hold is
needed to explain any observation in rounds 6–8. Fix (in
`tools/legacybus_probe`, backend untouched): `TrySynchronousRead()` now
runs *before* `FireWireLibBusImpl` is even constructed, fetching its own
generation via the device interface's `GetBusGeneration()` (v4+,
`IOFireWireLib.h:1610`) — which also means the generation now always
belongs to the target device's own bus on a multi-controller Mac. If
exclusive-access recurs in this ordering, the holder really is external.
Also added: on sync-test failure the probe lists every `IOFireWireDevice`
in the registry with its `"FireWire Node ID"` — the failing runs showed
`localNodeID=1`, so node 1 may now be the Mac itself after post-reboot
renumbering, with the device at node 0; the listing settles that without
an `ioreg` round trip. **Not yet retested.** Design note this exposes,
worth revisiting: while this backend is open it exclusively holds every
`IOFireWireDevice` on the system — hostile to any coexisting FireWire
client and unscoped across controllers (see the paragraph below).

**Ninth round, same day: retest of the round-eight reorder — PASS, the
first successful end-to-end read this backend has ever completed against a
real device.** `./legacybus_probe --node 1` on the 10.15 mini, Weiss kext
still unloaded: quadlet 0 returned `0x0404faa6` (a well-formed BIB header:
`bus_info_length=4`, `crc_length=4`, `crc=0xfaa6`) and quadlet 1 returned
`0x31333934` — the `"1394"` magic, exact. This also closes the loop on
round eight's diagnosis: same machine, same node, same bus state — the
only change was running the sync test before `FireWireLibBusImpl` exists,
and the exclusive-access failure vanished. What the PASS proves: node
discovery via `"FireWire Node ID"`, the device-session open sequence, and
the synchronous read + generation plumbing, all end-to-end. What it does
*not* prove: the `FWAddress.nodeID` convention — post-PASS source reading
showed the kernel ignores that field on every per-device path (see item 1
of "What's verified vs. inferred" above for the full resolution and
citations); the wire result would have been identical for any value of the
field. Also noteworthy: `localNodeID=1` coexisting with a successfully
read `IOFireWireDevice` whose property is also node 1 means the device
almost certainly sits on the *other* of this Mac's two controllers — nub
routing is why the read worked anyway, and why the multi-controller
scoping gap (next paragraph) stayed invisible. Remaining open tracks: the
async completion-dispatch crash (external to this backend, needs a new
information source), 10.6/PPC still untested with a device attached, and
the two items below.

**Tenth round, same day: the async crash finally decoded — the recurring
completion status is `kIOFireWireBusReset`, and we were guaranteeing it on
every submit.** A sixth reproduction under `lldb` produced the identical
artifact (`EXC_BAD_ACCESS` at `0xe0008028`, `CFRelease + 15`,
`movq 0x8(%rdi), %rcx`), now provably uncontended *and* in the same run as
a sync-path PASS. Decoding the recurring status against the reference
(rounds 2/4 left it "not a verified lookup"):
`IOFireWireFamilyCommon.h` defines `iokit_fw_err(x)` =
`sys_iokit|sub_iokit_firewire|x` (line 222, CR-terminated file — `tr '\r'
'\n'` before grepping), `kIOFireWireResponseBase = iokit_fw_err(0x10)` =
`0xE0008010` (line 227), `kFWResponseBusResetError = 16` (line 317), so
`kIOFireWireBusReset = 0xE0008010 + 16 =` **`0xE0008020`** — exactly the
status every crash orbited, documented as "'checkGeneration' does not
match the current bus generation" (`IOFireWireLib.h:1633`). The causal
chain: all three ops (and `GetSpeed`) fetched their `failOnReset`
generation from `impl_->local.device` — the local node on whichever
controller `Open()` bound — while the target device sits on the *other*
controller (round nine), so every submit completed `kIOFireWireBusReset`
in-kernel without touching the wire, and IOKit's userlib dispatch then
crashed mishandling that error completion (`CFRelease` on the raw status).
This explains at once: why this read **never** succeeded via async in any
round, why the crash survived every interface-version and callback change
(rounds 1–5 varied the wrong variable — the error path was entered before
any of it mattered), why it looked non-deterministic (the two buses'
generation counters drift independently — each probe open resets only the
local bus: generations 3→5→7 across runs), and why `--test-async` printed
`negotiated speed: S100` (`GetSpeedToNode` failing on the same wrong-bus
generation and falling back). The `_v3`→`_v2` downgrade is retroactively
cast into doubt — `_v3` may have been innocent all along; unproven either
way. Fix: new `NodeSession::BusGeneration()` helper; all three command
submits and `GetSpeedToNode` now use the session device's own bus
generation (the same change that made the sync path pass in round nine).
The caller-facing staleness pre-check intentionally still uses the local
generation — that is the bus the caller's generation token refers to.
**Prediction for the retest:** async read completes with real data, magic
matches, negotiated speed shows a real value, no crash. **Honest caveat:**
the userlib `CFRelease`-on-status bug is external and still there — this
removes our guaranteed trigger, it does not fix the bug. A genuine bus
reset racing an in-flight command can still route a completion down the
same path, so the crash stays latent until that error path is understood
or guarded. **Not yet retested.**

**Eleventh round, same day: retest PASS — the round-ten chain confirmed on
every predicted point, and the async path works.** `--node 1 --test-async`:
both async quadlets completed `completionStatus=0x00000000` with data
byte-identical to the sync path (`0x0404faa6`, `0x31333934`), negotiated
speed reported a real `S400` (the silent S100 fallback gone, as
predicted), no crash — the first successful async completions this backend
has ever had. The five-crash saga closes: our wrong-bus `failOnReset`
generation guaranteed `kIOFireWireBusReset` error completions, and IOKit's
error-completion dispatch is what crashed; with the generation right,
submit → wire → callback → data all work. Cleanup applied on the strength
of this run: `Release()` restored in all three completion thunks (rounds
4–5 already exonerated it — the crash reproduced identically with it
commented out — and we own the ref `Create*Command` returns; the Lock
thunk needs an explicit cast back to the generic `IOFireWireLibCommandRef`
since `Release` is declared with that self type); `completionStatus`
prints gated anomaly-only (a clean run prints no thunk lines; any line is
a real non-success); submit-side refcon diagnostics removed — the round-2
null-owner artifact is retroactively attributed (plausibly, not provably)
to the same error-path memory corruption. **Not yet retested after this
cleanup**; the restored `Release()` is the single new variable, and a
`--test-async --test-lock` run would cover both it and the still-untested
CompareSwap path in one shot. With the error-path trigger gone, retrying
the `_v3` interfaces (for `SetMaxPacketSpeed`/speed support) is now a
live option rather than a dead end — `_v3`'s guilt was never proven.

**Twelfth round, same day: cleanup retest PASS — `Release()` confirmed
safe, anomaly-only telemetry works, and CompareSwap round-trips the wire.**
`--node 1 --test-async --test-lock`: sync and async reads both PASS with
**zero** thunk lines (`ReadCallbackThunk` ran twice and `LockCallbackThunk`
once, all with the restored `Release()` — no crash, so the round-4 theory
is conclusively dead). The lock's single anomaly line did exactly its job:
`completionStatus=0xe0008017` = `kIOFireWireResponseBase 0xE0008010 +
kFWResponseAddressError 7` — "Address not valid in target device"
(`IOFireWireFamilyCommon.h:316`). That is a *real 1394 response from the
device*: the compare-swap went out on the wire, the Weiss parsed it and
rejected a lock against its read-only Config ROM header with a proper
response code, and the completion flowed back cleanly (mapped to
`kHardwareError`, reported, no crash). The probe README had pre-registered
exactly this class of result as a pass for the mechanism (it predicted
type-error; the device chose address-error — both are legitimate
rejections, and which one a device sends is its own policy). Still never
exercised anywhere: `WriteBlock()`/`WriteCallbackThunk` (the probe has no
write test), a *successful* lock (`DidLock`/`Locked` readback — needs a
writable target, e.g. `BANDWIDTH_AVAILABLE` `0xF0000220`, meaningful only
if the device is IRM-capable per its bus-options `irmc` bit), and 10.6/PPC
with a device. With those caveats, everything this probe was built to
answer is answered: discovery, session open, sync read, async read,
generation handling, speed resolution, and the lock machinery are all
runtime-verified against real hardware.

**Thirteenth round, same day: 10.6/PPC with the same device — full PASS,
byte-identical to 10.15.** `--node 0 --test-async --test-lock` on the G5
(the Weiss is node 0 there; the G5's phantom second PHY holds node 1 and
the Mac is root at node 2): sync PASS, async PASS with zero thunk lines,
negotiated speed S400, and the lock rejected with the same on-the-wire
`0xe0008017` address-error. Identical quadlets (`0x0404faa6`,
`0x31333934`) on a big-endian PPC and a little-endian x86 machine — the
byte-order handling across IOFireWireLib, the buffer path, and the hex
reporting is consistent end-to-end. This closes the last "inferred" item's
runtime half: the v6 device interface and `_v2` command interfaces
demonstrably work on the 10.6 runtime, not just its SDK headers, and the
restored `Release()` is safe on both targets. One asymmetry to keep in
mind: the G5 is single-controller, so the wrong-bus-generation trigger
(round ten) cannot occur there — 10.6's error-completion dispatch had
therefore not been exercised by this round. (Later: a wake from sleep produces
the same status on any machine, see "A failed `Submit()` is reported twice".) The backend's full runtime matrix is otherwise green on both
targets: discovery, session open, sync+async read, generation, speed, and
lock machinery.

Also observed, real and unresolved, but not (as far as we can tell) the
cause of the above: this Mac has **two independent FireWire controllers**
(`system_profiler SPFireWireDataType` shows two separate `FireWire Bus:`
entries — built-in plus a Thunderbolt dock). `Open()` binds to whichever
`IOFireWireLocalNode` `IOServiceGetMatchingService` happens to return first,
and `ResolveRemoteSession`'s `IOServiceMatching("IOFireWireDevice")` scan
has no bus/controller scoping at all — it matches by low-6-bit node number
alone across every controller on the system. On a single-controller Mac
(the G5) this can't matter; here it means a resolved session could in
principle belong to a different physical bus than `local`, with its
generation checked against the wrong bus. Needs fixing before this backend
can be trusted on a multi-controller Mac, but is a separate issue from the
notification crash above.

2026-08-09, E2 round one (`tools/legacyscan`, 10.15 x86_64, Weiss INT_202
attached): **the multi-controller gap above finally bit, exactly as
predicted — and is now fixed.** The scan completed instantly with
`0 ROM(s) read`: `Open()` had bound the *other* controller
(`localNodeID=1`), the Weiss's registry `"FireWire Node ID"` masked to 1
on *its* bus, and `ROMScanSession::Start()`'s local-node filter
(`nodeId == localNodeId_` → skip) discarded the only target, so the
empty-target path fired the completion immediately. Diagnosis was
code-verified on both sides (the filter in `ROMScanSession.cpp`, the
unscoped walk in the old `legacyscan` discovery). Fix, in
`FireWireLibBusImpl`:

- **Controller scoping.** Both `IOFireWireLocalNode` and every
  `IOFireWireDevice` attach directly to their bus's `IOFireWireController`
  in the IOService plane (`IOFireWireFamily.kmodproj/
  IOFireWireController.cpp:1133` `localNode->attach(this)`, `:3128`
  `newDevice->attach(this)`), so "same immediate registry parent" is the
  bus-identity key — checked with `IORegistryEntryGetParentEntry` +
  `IOObjectIsEqualTo` only (both 10.0-era APIs, no class-name or
  `GetRegistryEntryID` availability assumptions). `Open()` now enumerates
  all local nodes and binds the first controller owning ≥1 remote device
  (falling back to the first local node — the old behavior — when there's
  one controller or no devices), logs the choice when several controllers
  exist, and `DeviceAddedThunk`/`ResolveRemoteSession` accept only
  devices on the bound controller.
- **Identity-based removal.** `DeviceRemovedThunk` previously erased by
  node number — wrong across buses (numbers are only unique per bus) and
  wrong after renumbering. It now matches the terminated service against
  each session's retained `io_service_t`.
- **Renumber self-healing.** Map keys are node numbers captured at
  discovery time; a bus reset can renumber (or even swap) them. Cache
  hits in `ResolveRemoteSession` are now validated against the session's
  *current* registry node number (stale → fall through to the fresh
  registry scan), and the scan re-keys an existing session for the same
  service instead of double-opening it (which could only fail with
  `kIOReturnExclusiveAccess` — the round-6/round-8 lesson). Both paths
  log anomaly-only.
- **`DiscoveredRemoteNodes()`** (new, not part of `IFireWireBus`):
  returns the current node numbers of the bound bus's discovered devices;
  `legacyscan` now uses it for `targetNodes` instead of its own unscoped
  registry walk (deleted — no double paths).

Not yet retested on hardware. Expected on the two-controller mini: an
`[FireWireLibBus] 2 FireWire controllers present...` stderr line, then a
normal scan finding the Weiss. The G5 (single controller) should behave
byte-identically to the pre-fix milestone run.

Same day, round-one retest after the scoping fix: **PASS on the
two-controller mini — open track "multi-controller scoping" is closed on
the very machine that exposed it.** Output confirmed every element of the
fix: `[FireWireLibBus] 2 FireWire controllers present; bound the one with
1 remote device(s)`, then `localNodeID=0 generation=145` (the *right*
controller this time — the Weiss sits at node 1 on that bus, no more
collision with the local node ID), a clean 36-quadlet scan at S400, and
BIB/text/unit/DeviceProfiles output byte-identical to the 10.6/PPC
milestone run (GUID `0x001c6a0001800124`, "Weiss_Engineering_Ltd." /
"INT_202", unitSpecId=0x001c6a unitSwVersion=0x000001 modelId=0x000006,
`vendor=Weiss Engineering model=INT202 kind=VendorSpecificAudio
audioCandidate=1`). G5 regression rerun still pending.

Two findings from reading that output closely:

- **Real production bug, found and fixed (not legacy-specific):** the
  unit line printed `model=0x000000` while the raw unit directory carried
  `modelId=0x000006`. `FWDevice::ExtractUnitDirectory` re-parses raw
  unit-directory quadlets but had no `case 0x17` (Model_Id), so
  `FWUnit::ParseEntries`' `CfgKey::ModelId` case was unreachable — every
  FWUnit everywhere (dext included) reported model 0. Apple's kext reads
  Model_Id from unit directories the same way
  (`IOFireWireDevice.cpp:1349`). Fixed; every *other* key ParseEntries
  handles was checked and is forwarded. Expected next run:
  `model=0x000006` on the unit line.
- **Expected-empty, not bugs:** unit `vendor=""/product=""` —
  `FWUnit::ExtractTextLeaves` is a deliberate stub in production code.
  The per-quadlet `[TempROMScanTX/RX]` chatter is an unconditional
  `ASFW_LOG` pair in `ROMReader.cpp` marked "Temporary ROM discovery
  triage log. Remove once Saffire init is understood" — visible here
  because the legacy os_log shim prints every level to stderr. Left
  alone pending the Saffire question; if it is resolved, deleting those
  two lines (or gating them V2+) makes legacyscan output nearly silent.

Same day, two more 10.15 rounds: **replug round PASS, Model_Id fix
runtime-verified.** (1) Power-cycling the Weiss renumbered the bus
(device node 1 → 0, Mac took 1, generation 145 → 149); a fresh run bound
the right controller, targeted the right node, and produced byte-identical
ROM/profile output — the "topology change between runs" case works. (The
*in-session* renumber/removal paths remain verified by review only;
legacyscan's lifetime is too short to catch a manual replug, and E2 is
not blocked on that.) (2) The first post-replug run still printed
`model=0x000000` — stale binary, not a failed fix: the run predated the
rebuild (checked via `grep -c "case 0x17"` guidance; the rebuilt binary
prints `model=0x000006` on the unit line, confirming the
ExtractUnitDirectory fix end-to-end on real hardware). Still pending:
the G5 rerun (Open() rewrite regression + Model_Id on big-endian PPC).

Same day, G5 rerun (10.6/PPC, Weiss attached): **PASS — E2's runtime
matrix is closed.** Single-controller path of the rewritten `Open()`
regression-checked (no controllers line printed, correct — it only
appears when >1 exist; `localNodeID=2` matches the rig's known
device+phantom-PHY+Mac topology), the phantom PHY at node 1 correctly
absent from discovery (no IOFireWireDevice object → 1 remote node found),
scan output byte-identical to 10.15 on big-endian PPC, and
`model=0x000006` on the unit line verifies the Model_Id fix on the
big-endian target too. Final E2 matrix: 10.15 x86_64 — controller
scoping, replug/renumber across runs, Model_Id, all PASS; 10.6 PPC —
Open()-rewrite regression, Model_Id, endian parity, all PASS. Caveats
kept honest: single device class tested (Weiss INT_202 only — a
second-device round appends here if hardware appears); in-session
renumber/removal paths verified by review only.

2026-08-09, E2 addendum round (10.6 G5, FW HDD enclosure attached, Weiss
detached): **the round-8 eager-open design flaw (open track #4) bit, and
is now fixed with an absolute-addressing fallback.** Symptom: the
enclosure mounts and works via the OS's own SBP-2 stack (Disk Utility
shows `fw/node@30e002000000cb/sbp-…`), but legacyscan reported `0 remote
node(s)` — discovery only listed a device after `NodeSession::Open()`
succeeded, and that *exclusive* open is refused for a device an
in-kernel driver owns. Worse, `DeviceAddedThunk` dropped the failure
silently (that silence cost this diagnosis a round — every drop path in
the thunk now logs). Fix, reference-validated end-to-end before
implementation:

- Passing `device=0` to the userlib's `Create*Command` sets
  `kFireWireCommandAbsolute` automatically (`IOFireWireLibCommand.cpp:211`
  — a designed contract, not an accident: `Device::CreateReadCommand`
  forwards the raw `io_object_t` unvalidated), and the kernel's
  `IOFWUserCommand::submit` routes `absFlag` commands through
  `fUserClient->create*Command(generation, target_address, …)` — the
  NULL-device path that honors `FWAddress.nodeID` and the explicit
  generation. No open of the target device is needed.
- Backend: devices whose exclusive open fails are tracked (`unopenedDevices`,
  identity-deduped, removal-aware), included in `DiscoveredRemoteNodes()`,
  and `ReadBlock`/`WriteBlock`/`Lock` fall back to absolute commands on
  the *local* session when no per-device session exists. Per-device
  sessions stay the primary path (kernel manages target/generation from
  the nub). Generation for absolute submits = the local session's live
  generation — after the controller-scoping fix the local node IS the
  target bus.
- **Round-nine's parked question is now load-bearing:** absolute commands
  are the first path where `FWAddress.nodeID = 0xFFC0|node6`
  (`LocalBusNodeID`) is actually consumed by the kernel. If absolute
  reads fail oddly, suspect that encoding first.

Not yet retested. Expected next run (G5 or mini, HDD attached): a
`[FireWireLibBus] node N: exclusive open refused (...); will scan via
absolute addressing` line, then a normal scan of the enclosure —
`kind=Storage audioCandidate=0`, SBP-2 unit dir (`unitSpecId=0x00609e
unitSwVersion=0x010483`). System Profiler's "Unknown Device" for it is
likely just a ROM without text leaves (cosmetic). A TB-dock FireWire
port is a full OHCI controller — scans through it are equally valid;
note only that with Weiss on the built-in bus and HDD on the dock bus
they sit on DIFFERENT buses, so one run scans one of them (the
device-bearing-controller rule picks; with devices on both, it binds the
first found). For the multi-node-single-bus case, daisy-chain both
devices on one port.

Same day, absolute-fallback retest (10.15 mini, LaCie 4big Quadra RAID
in active OS use): **PASS on the first try — the E2 addendum round is
green and the fallback design is runtime-proven.** The predicted
`exclusive open refused (0xe00002c5)` line appeared, then a complete
58-quadlet scan ran entirely over absolute-addressed commands on the
local session. What this single run validated: (1) **round-nine's
`FWAddress.nodeID = 0xFFC0|node6` encoding is now confirmed on the
wire** (first path where the kernel consumes it); (2) unopened-device
discovery + `DiscoveredRemoteNodes()`; (3) `kind=Storage
audioCandidate=0` classification via the SBP-2 unit
(`0x00609e/0x010483`); (4) first multi-unit-directory device — SBP-2
unit + LaCie's vendor "button" unit (`0x00d04b/0x484944`, ASCII "HID"),
both with unit-dir text leaves parsed ("4big Quadra" / "4big Quadra
(button)"), a 39-entry directory handled, and per-unit Model_Id
forwarding shown working multi-unit (0x000000 vs 0x004136, both
matching the raw dirs); (5) an S800 device (linkSpd=3, maxRec=5)
scanned cleanly at S400. One real parser bug found and fixed on the
spot: `lun=5111808` (0x4E0000) — the SBP-2 Logical_Unit_Number
immediate packs ordered/device_type flags in its upper 8 bits and the
LUN in the low 16 (Linux sbp2.c:983); both parse sites now mask.
Still untested (the one remaining scan dimension): multiple remote
nodes on a single bus — needs two devices daisy-chained on one port.

Same day, G5 (10.6/PPC) with the original enclosure ("FirePen", Oxford
OUI 0x0030e0, the very device that exposed the eager-open flaw): **PASS —
the absolute-addressing fallback is confirmed on both targets.** Same
`0xe00002c5` refusal line, full 41-quadlet scan over absolute commands
on big-endian PPC, `kind=Storage`, SBP-2 unit + "FirePen" unit-dir text
leaf parsed. GUID matches the Disk Utility device-tree path from the
diagnosing screenshot (`fw/node@30e002000000cb`). Quirks, both benign:
`crcLength=40` (CRC covering the full ROM, legal per IEEE 1212), empty
vendor name (no text leaf, OUI not in the audio-oriented name table).
`lun=5111808` expected on this pre-LUN-fix binary. Remaining scan
dimension: multiple remote nodes on one bus (daisy-chain round).

Same day, mini with devices on BOTH controllers (Weiss on built-in,
LaCie on dock): first firing of the "devices on the other controller(s)
are OUT OF SCOPE" warning — the multi-controller selection log works as
designed (both controllers device-bearing, first-found wins, skip
disclosed). LaCie output byte-identical to its earlier round on the same
pre-LUN-fix binary. Note this is NOT the multi-node-single-bus round:
two buses, one device each.

Same day, THE CLOSING ROUND — two enclosures daisy-chained on one bus
(10.15 mini, dock controller: WD My Book node 0 + LaCie 4big node 1,
rebuilt post-LUN-fix binary): **PASS — first-ever multi-remote-node
scan, and every remaining E2 dimension closed in one run.**
- `2 remote device(s)` bound, both scanned; the TX/RX interleaving in
  the log shows the two node FSMs genuinely scanning CONCURRENTLY, with
  two absolute-command streams in flight simultaneously through the one
  local session — no cross-talk, all completions routed correctly.
- Both devices driver-owned → both via the absolute fallback (two
  refusal lines), on top of the earlier single-device rounds.
- **LUN masking fix runtime-verified**: SBP-2 units now print `lun=0`,
  and the WD is a real multi-LUN device — lun=0 disk + lun=1 "SES
  Device" (SCSI Enclosure Services) — proving the mask preserves real
  nonzero LUNs, not just zeroing the field.
- New ROM shapes: WD (OUI 0x0014ee) 116-quadlet ROM with a 100-quadlet
  directory region read clean (largest yet), two SBP-2 unit dirs with
  identical spec/version distinguished by LUN + text leaf ("My Book
  111D" / "SES Device").
- Out-of-scope warning fired again correctly (Weiss still on the other
  controller).
Not exercised anywhere in E2, for the record: a MIXED session+absolute
scan in a single run (openable audio device + unopenable storage device
on one bus) — both paths are individually proven; the combination has
no shared state beyond what these rounds already exercised.

**E2 + addendum: CLOSED.** Runtime matrix across both targets: Weiss
INT_202 (audio, session path), LaCie 4big Quadra + WD My Book + Oxford
FirePen (storage, absolute path), multi-node, multi-controller
scoping/selection/disclosure, replug/renumber-across-runs, endian
parity, Model_Id + LUN parser fixes verified on the wire.

---

## M2-E round one, `tools/legacydice` (2026-08-10, 10.15 x86_64)

**Compile loop (M2-D) CLOSED first: clean build on both 10.15 and 10.6,
no errors.** First-ever compile of `tools/legacydice` and the DICE
control-plane sources (`DICETransaction.cpp`) in this build mode.

**Attempt 1: bus scan + DICE reads PASS; OWNER claim correctly refused —
but by the wrong thing.** Full run against the real Weiss INT_202:
`FireWireLibBus` bound the right controller, `ROMScanner` +
`DeviceRegistry` + `DeviceProfiles` matched it (`vendor=Weiss Engineering
model=INT202 kind=VendorAudio audioCandidate=1`), `RegisterInboundAddressSpace`
got a kernel-chosen address, and `DICETransaction::ReadGeneralSections` +
`ReadGlobalState` decoded a real, sane global block (locked 48kHz on
ARX1, clock caps for all 7 standard rates, version `0x01000400`,
nickname `"Weiss INT202"`). The `GLOBAL_OWNER` CompareSwap64BE failed
with `kLockCompareFail`, decoded pre-claim owner `0xffc0000100000000` —
nodeID field `0xFFC0|0`, address field `0x000100000000`.

That address is exactly `NotificationMailbox::kHandlerOffset`
(`DICENotificationMailbox.hpp:15`), the address the *production DriverKit
dext* uses for its own OWNER claim (`DICEDuplexBringupController.cpp:281`).
**First-pass theory (production dext left a stale claim) was WRONG** —
this rig has no macOS 26 install, so the real dext has never touched this
device. Real explanation, found by checking this rig's own prior M1
history (round seven/eight, this same README, `_v3`/exclusive-access
saga): a vendor kext, `WeissFirewireAudio`
(bundle `tc.tctechnologies.driver.WeissFirewire`), was loaded and bound
directly to this node — the actual OWNER holder. The address matching
`kHandlerOffset` is most likely two independent DICE implementations
converging on the same conventional private-space offset, not any real
connection between them. Lesson restated (see
`[[check-memory-before-hardware-claims]]`): check this rig's own
documented history before proposing a hardware explanation.

Diagnostic command (still works on 10.15/Catalina — `kmutil` is 11+):
```
kextstat | grep -i weiss
```

**Attempt 2, same session: kext unloaded cleanly (`sudo kextunload -b
tc.tctechnologies.driver.WeissFirewire`), confirmed unloaded and — unlike
round eight's caution about IOKit reprobing — it stayed unloaded across
two separate `kextstat` checks.** Rerunning `legacydice`: bus scan + DICE
reads PASS again, and this time the pre-claim `GLOBAL_OWNER` read back as
genuinely `0xffff000000000000` (`kOwnerNoOwner`) — confirms the vendor
kext really was the prior holder, and unloading it released the claim (or
at minimum the register now reports free).

**The CAS against that exact, freshly-confirmed-correct expected value
still failed with `kLockCompareFail`.** Same generation throughout (no
route/generation staleness — that would report `kStaleGeneration`, not a
compare failure), same address used for the read and the CAS
(`sections.global.offset + GlobalOffset::kOwnerHi`, `GlobalOffset::kOwnerHi`
is 0 so both resolve identically), expected value built from the same
`kOwnerNoOwner` constant the read had just confirmed present on the wire
byte-for-byte (`ff ff 00 00 00 00 00 00`). This rules out device
contention, a stale route, and an address-computation mismatch — the
CAS mechanism itself is not producing the compare it should.

**Root-cause theory, NOT YET FIXED OR VERIFIED (deferred to a following
session by request — no code changed):** `FireWireLibBusImpl::Lock()`
(`FireWireLibBusImpl.cpp:1370-1399`), in the `is64` branch, creates the
command via the 32-bit `CreateCompareSwapCommand(..., cmpVal=0, newVal=0,
...)` and then calls `SetValues64(command, compareValue64, newValue64)`,
on the assumption (stated in the code's own comment, added in M2-B) that
`SetValues64` "switches" an already-created 32-bit command to a real
64-bit compare. `IOFireWireLib.h:1562-1581` documents a separate, v4
device-interface factory, `CreateCompareSwapCommand64`, that creates the
command already populated with real 64-bit `cmpVal`/`newVal` — no later
"switch" needed. Given the runtime evidence above, the more likely
explanation is that `SetValues64` does not retroactively widen a
32-bit-created command (it more plausibly exists to update values on a
command that's already 64-bit, e.g. before resubmitting it), so the
actual on-wire compare still used the create-time `(0, 0)` rather than
our real values — which explains failing against literally any nonzero
device value, including one just read as identical to the expected value.
`Locked64`/`DidLock` themselves worked correctly at the reporting layer
in both attempts (correctly surfaced a mismatch rather than silently
succeeding or corrupting data) — the suspected defect is specifically in
which compare/new values reach the wire, not in the completion/readback
path. **Proposed fix for the next session:** in the `is64` branch, call
`CreateCompareSwapCommand64` directly with `compareValue64`/`newValue64`
instead of the create-32-bit-then-`SetValues64` sequence. The device is
currently in exactly the right state to retest immediately (kext
unloaded, `GLOBAL_OWNER` confirmed free) — check it hasn't reclaimed
itself via IOKit reprobe before assuming the state still holds.

---

## M2-E round two prep: `Lock()` CAS root cause corrected + fixed (2026-08-10, source-verified)

**Round one's theory is disproved and its proposed fix would have
failed differently. The real bug was byte order, in our code, on both
the submit and readback sides. Fixed; runtime retest is round two's
first check.**

**Theory disproved.** Userlib 4.8.3 source
(`references/IOFireWireFamily/IOFireWireLib.CFPlugInProj/`, CR line
endings — `tr '\r' '\n'` before grepping):
`CompareSwapCmd::SetValues(UInt64, UInt64)` sets
`mParams->newBufferSize = sizeof(UInt64)`, stores both values, and
marks the command stale — it fully re-parameterizes a 32-bit-created
command. The first `Submit` additionally still carries
`kFireWireCommandStale_Buffer` from the base-command constructor, so
the kernel re-sizes from the updated buffer
(`IOFWUserCommand.cpp:829-830` — `fSize = params->newBufferSize`). The
one-shot create → `SetValues64` → `Submit` pattern was always
width-correct: a 16-byte lock payload (2-quadlet compare + 2-quadlet
new) went on the wire. Round one's failure needed a different
explanation.

**Real contract (every layer source-verified): Apple's compare-swap
plumbing traffics in RAW WIRE-ORDER BYTE IMAGES boxed in integers, not
host-order numbers.**
- Userlib stores the `UInt32`/`UInt64` arguments **verbatim as memory**
  into the submit buffer (`IOFireWireLibCommand.cpp`, `CompareSwapCmd`
  ctor + both `SetValues` overloads).
- The kernel user client passes that buffer's quadlets straight through:
  `(UInt32*)(params+1)` / `(UInt32*)(params+1) + 2`, size in quadlets
  (`IOFWUserCommand.cpp:848-884`).
- `IOFWCompareAndSwapCommand::setInputVals()` copies them verbatim
  (`IOFWCompareAndSwapCommand.cpp:336-347`), and the payload memory goes
  on the wire untouched; `gotPacket()` stores the response payload
  verbatim (`:460`).
- **The convention proof:** Apple's own in-kernel IRM pre-swaps every
  operand `OSSwapHostToBigInt32` before handing it to that same command
  class (`IOFireWireIRM.cpp:212/219/239`) and swaps `BigToHost` on
  readback (`:237`). The buffer bytes ARE the wire bytes.
- The userlib completion path is verbatim too: the value-swapping branch
  in `CommandCompletionHandler` is `IF_ROSETTA()`-guarded; the native
  path stores the kernel's raw quadlets untouched, and
  `Locked64` reads them back as a `UInt64` **memory image**
  (`*(UInt64*)mSubmitResult.lockInfo.value`).

**Our bug (both directions).** `Lock()` decoded the operand span —
which `ProtocolRegisterIO::CompareSwap64BE` correctly fills with
big-endian wire bytes — into **host-order integers** via `readBE32`
assembly before handing them to `CreateCompareSwapCommand` /
`SetValues64`. Stored verbatim, on little-endian x86_64 those
host-order integers are the byte-reversed image of the intended wire
value: the on-wire compare operand for `kOwnerNoOwner`
(`ffff000000000000`) went out as `00000000 0000ffff` → mismatch against
the true register content → `kLockCompareFail`, no matter how correct
the expected value was. On big-endian PPC image == number, so the 10.6
target never could have exposed it. The readback had the mirror bug:
`LockCallbackThunk` re-encoded `Locked64`/`Locked`'s raw-image result
host→BE, byte-reversing the old-value payload handed up on LE. The
**32-bit path had both bugs too** — never caught because the only
32-bit lock ever run (probe round twelve) targeted the read-only ROM
header and died at `kFWResponseAddressError` before any value compare.

**Fix applied (`FireWireLibBusImpl.cpp`):** raw images pass through
untouched in both directions — `memcpy` operand bytes into the value
boxes (64-bit and 32-bit arms), `memcpy` the `Locked64`/`Locked`
results back out. No API change, no new interfaces; comments in
`Lock()`/`LockCallbackThunk` now document the raw-image contract with
the citation chain above.

**Round one's proposed fix (switch to `CreateCompareSwapCommand64`) is
REJECTED — it would have failed differently.** The 4.8.3 userlib's
64-bit create path truncates both values through `(UInt32)` casts
(`CompareSwapCmd` ctor, `quads != 1` branch:
`((UInt64*)(mParams+1))[0] = (UInt32)cmpVal`) — a real Apple bug that
zeroes the upper operand halves. The `kOwnerNoOwner` compare would have
gone out as all-zero and still failed. The existing v2 create +
`SetValues64` sequence (which avoids the buggy ctor path for values) is
kept deliberately.

**Not compile-verified here** (no macOS SDK in this sandbox — the
standing M1/M2 limit); traced by hand against the userlib/kernel source
and every header signature. **Round two bar:**
1. Rebuild `legacydice` on the 10.15 mini (tarball workflow), verify
   the Weiss is still free (`kextstat | grep -i weiss` — the vendor
   kext may have reloaded on reboot/reprobe; unload again if so).
2. OWNER claim should now succeed: `DidLock` true, old value readback
   `0xffff000000000000` decoded correctly (the readback fix is
   observable in the same run).
3. Release-then-reclaim (already in the tool's flow) exercises CAS with
   a nonzero expected value — the strongest single check of both fixes.
4. 10.6/PPC rerun stays worthwhile as the regression guard: PPC was
   correct before the fix and must remain byte-identical after it
   (memcpy == the old readBE path there).

---

## M2-E round two (2026-08-10, 10.15 x86_64): CAS fix runtime-VERIFIED — OWNER claim GREEN

Same rig, rebuilt from the fix tarball (`1856850`). Scan + section/global
reads pass as before; pre-claim owner read `0xffff000000000000`
(`kOwnerNoOwner` — device still free).

**`OWNER claimed: 0xffc0000100000000 (was 0xffff000000000000)` — both
directions of the byte-order fix proven on the wire in one line:** the
compare matched a real register value (submit-side raw images correct),
and the old-value readback decoded as exact `kOwnerNoOwner`
(readback-side correct). The claimed value composes `0xFFC0|node0 << 48`
with the **kernel-returned** address-space base (`0x0001:00000000`,
matching the printed registration) — the M2-B "claim with the returned
`GetFWAddress`, not `kHandlerOffset`" caveat is now verified live.

Incidental validation: the raw global dump shows the nickname bytes
per-quadlet byte-swapped on the wire (`"sieW" "NI s" "202T"`) with the
decoded print correct (`'Weiss INT202'`) — matches the DICE spec comment
"Quadlets are byte-swapped" (Linux `dice-interface.h:78`).

**0 notifications in the 5 s watch window: EXPECTED, benign — but the
inbound path stays UNPROVEN.** Cross-checked against Linux:
`GLOBAL_NOTIFICATION` is written to the owner's address only "when any
event(s) happen" (`dice-interface.h:59-63`); claiming ownership is not
an event, and Linux's identical claim recipe
(`register_notification_address`, `dice-transaction.c:162-206`) expects
no notification either. No device write has ever hit our handler, so
the address-space → mailbox path has still never fired.

**Round three bar:**
1. Plain rerun, look at the pre-claim `Owner:` line: `kOwnerNoOwner`
   again proves this run's exit release worked (the release is itself a
   CAS with a *nonzero* expected value — the strongest single CAS
   check); a leftover `0xffc0000100000000` means a release bug (and the
   subsequent claim refusal is the diagnostic signature).
2. Stimulus during the watch window: plug/unplug the external clock
   cable (`NOTIFY_EXT_STATUS`/`NOTIFY_LOCK_CHG`) or run the planned
   mutating clock-select op (`NOTIFY_CLOCK_ACCEPTED` — the bit Linux
   waits on, `dice-stream.c:92`) — proves the notification path
   end-to-end.
3. 10.6/PPC rerun as the byte-identical regression guard.

### Round three, part 1 (2026-08-10, same rig, same binary): exit release VERIFIED

Plain rerun of `legacydice` (still `1856850`, generation stayed 974 —
no bus reset between runs). Pre-claim `Owner:` read `0xffff000000000000`
(`kOwnerNoOwner`) — **run two's exit release worked.** That release is
itself a CAS whose *expected* value is the nonzero claimed owner
(`0xffc0000100000000` → `kOwnerNoOwner`), so the 64-bit CAS is now
proven on the wire in both compare polarities: NO_OWNER-expected
(claim, twice) and nonzero-expected (release). The fresh claim then
succeeded again — full claim → release → reclaim cycle green. Nothing
about the 64-bit lock path remains unverified on 10.15.

Still open: notification stimulus (`--watch 30` + external clock cable
plug/unplug during the window — 0 notifications on a stimulus-free
5 s watch is expected and proves nothing either way), and the 10.6/PPC
byte-identical regression rerun.

### Round three, part 2 (2026-08-10): device power-off segfault — root-caused + fixed

The user powered the Weiss OFF (front switch) as a notification
stimulus. Wrong stimulus — a powered-off device can't write anything,
and it takes the node off the bus — but it ran an experiment nothing
else ever had: **device removal racing a run.** Result, on the next
`legacydice --watch 30`: `node renumbered since discovery: 1 -> 63`,
generation 974→976, then **segfault** right after the discovery print.

Root cause chain, every link source-verified:
1. Power-off → bus reset → the kext KEEPS the `IOFireWireDevice`
   object and stamps its node property `kFWBadNodeID` (`0xffff`) —
   `IOFireWireDevice.cpp:679-686` (`setNodeROM`, suspend path).
2. Our `ReadNodeNumber()` masked `0xffff & 0x3F` → **63** (the
   broadcast address, never a real device) and reported it as a
   *renumber*; `DiscoveredRemoteNodes()` then counted the zombie as a
   live target.
3. The ROM scanner submitted reads against it through the still-open
   session; commands against a suspended device error-complete
   in-kernel without touching the wire.
4. That error-completion dispatch is the **round-ten latent external
   userlib bug** (`CFRelease` on raw status) — documented then as
   "trigger removed, bug still latent." A genuinely removed device is
   a new trigger that generation hygiene cannot remove: *any* submit
   against a suspended device error-completes. (Crash report, if
   still around in `~/Library/Logs/DiagnosticReports/`, should show
   the round-ten signature — `CFRelease` in the crashed frame.)

Fix (`FireWireLibBusImpl.cpp`, three sites): treat the bad-node marker
as *device absent* —
- `ReadNodeNumber()` returns false when the masked number is 63
  (kFWBadNodeID marker / broadcast — never a device), the single
  choke-point every caller shares.
- `DiscoveredRemoteNodes()` EXCLUDES an opened session whose device
  reads absent (new anomaly log), instead of silently reporting the
  stale discovery-time number. Session entry stays; if the device
  resumes, the property reads valid again and it reappears.
- `ResolveRemoteSession()` refuses to route ops through a session
  whose device reads absent (new anomaly log) — covers a device dying
  *between* discovery and an op. The registry-scan fallback can't
  match the zombie either (same choke-point), so callers take the
  absolute fallback: an on-wire request that error-completes cleanly
  (E2-exercised) instead of a doomed in-kernel completion.

NOT closed: the true removal race (device dies with commands already
in flight) still reaches the external userlib bug — same "Deferred"
status as before; we removed the *guaranteed* crash (knowingly
targeting a suspended device), not the racy one.

Retest expectations (rebuilt binary): with the Weiss OFF, `legacydice`
prints the "suspended/removed -- excluded from discovery" line and
exits with "no remote nodes found"; with the Weiss ON, output is
byte-identical to round two. **The notification stimulus for round
three remains: device ON, `--watch 30`, pull/replug the EXTERNAL CLOCK
cable (or toggle its clock source) during the watch window.**

### Round three, part 3 prep (2026-08-10): the stimulus reality check + `--toggle-rate`

User question resolved a wrong assumption in the round-three plan: the
rig has **no external clock gear**. The Weiss INT202 is a
FireWire→AES/SPDIF *output* interface running on its own internal clock
(`source=Internal` in every round's dump) — a DAC on its output would
**slave to** the Weiss, not feed it, so no cable stimulus exists on
this rig. (The "pull the clock cable" plan assumed wordclock/AES-input
studio gear.)

That leaves exactly one reachable notification stimulus, the mutating
op deliberately deferred since M2-C: **write `GLOBAL_CLOCK_SELECT`** —
the device answers by writing `NOTIFY_CLOCK_ACCEPTED` (0x20) to the
owner's notification address, the very completion Linux blocks on
before streaming (`dice-stream.c:92`, 100 ms timeout there).

Implemented as `legacydice --toggle-rate` (opt-in, default off):
after the OWNER claim, toggle the rate index 48k↔44.1k with source
bits preserved (`CLOCK_RATE_MASK`/`SHIFT`, Linux `dice-interface.h:
105-117`), wait up to 2 s for `NOTIFY_CLOCK_ACCEPTED`, verify by
read-back, then restore the original value (expecting a second
notification). Always toggles to a *different* rate: Linux treats a
value-unchanged write's missing notification as success
(`dice-stream.c:94-95`), so a same-value write would prove nothing.
Caps-checked before writing (one bit per rate index). PASS line =
notification path proven end-to-end; the plain `--watch` window stays
for any additional device-initiated traffic.

Retest command: `legacydice --toggle-rate` (Weiss ON). Expect two
`[notify] ... ClockAccepted` lines, two `read-back ... (match)` lines,
and `toggle-rate: PASS`.

### Round three, part 3 (2026-08-10, 10.15): `--toggle-rate` PASS — notification path proven end-to-end

```
  -- --toggle-rate: 2 -> 1 -> 2 (rate idx) --
  [notify] ClockAccepted (raw=0x00000020)
  toggle-rate target: wrote 0x0000010c, NOTIFY_CLOCK_ACCEPTED=yes, read-back 0x0000010c (match)
  [notify] ClockAccepted (raw=0x00000020)
  toggle-rate restore: wrote 0x0000020c, NOTIFY_CLOCK_ACCEPTED=yes, read-back 0x0000020c (match)
  toggle-rate: PASS (notification path proven end-to-end)
```

What this single run proves, all firsts:
- **First device-initiated write ever received in the M2-B inbound
  address space**: the Weiss wrote `NOTIFY_CLOCK_ACCEPTED` to the
  kernel-allocated address we claimed OWNER with — handler fired,
  mailbox published, observer decoded. The full
  register-space → `TurnOnNotification` → handler →
  `PublishInboundNotification` chain works.
- **The space did not wedge after the first notification** — the
  second `ClockAccepted` arrived and was delivered, which implicitly
  proves the per-notification `ClientCommandIsComplete` contract
  (M2-B's "mandatory or the space wedges" note) is being honored.
- **First mutating op**: `GLOBAL_CLOCK_SELECT` writes take effect on
  real hardware (both read-backs match), rate cleanly toggled
  48k → 44.1k → 48k and restored, source bits preserved.
- The device answers within the Linux-shaped timing (well under the
  2 s window; Linux budgets 100 ms).

**M2-E runtime matrix on 10.15 is now fully green**: global read +
decode (r1), OWNER claim via 64-bit CAS (r2), exit release / both CAS
polarities (r3p1), suspended-device robustness (r3p2 fix), inbound
notifications + mutating op (r3p3). Remaining in M2-E: the 10.6/PPC
regression rerun only (byte-identical bar for the non-mutating path;
`--toggle-rate` expected to pass there too). Then M2-F docs closure.

---

## M2-E round four (2026-08-10, 10.6/PPC G5): big-endian `Locked64` readback bug + claim leak — root-caused, FIXED

Three G5 runs, decoded:

**Run 1**: pre-claim owner read `0xffff000000000000` correctly (read
path ✓ on PPC), then `OWNER already claimed by 0x00000000ffff0000 --
not ours, refusing`. That branch only runs when the CAS reported
`DidLock` TRUE — **the claim had actually succeeded on the wire** and
the *readback* decoded wrong: `0x00000000ffff0000` is `kOwnerNoOwner`
with its 32-bit halves swapped. The tool, misreading the old value,
refused ownership it held and **skipped the exit release — leaking the
claim**.

**Runs 2/3** confirm both halves of that diagnosis: pre-claim owner
now reads `0xffc0000100000000` — our claim value from run 1,
**byte-perfect**, which simultaneously proves (a) the leak and (b) that
the PPC submit side wrote exactly the right 64-bit value (the CAS
byte-order fix is correct on big-endian too). The claim CAS then
correctly fails `lock_compare_fail` (register ≠ NO_OWNER), but the
tool had no recovery path, so the device stayed wedged.

**Root cause of the halves-swap — userlib VERSION divergence, visible
only on big-endian.** The kernel delivers the two response quadlets in
wire order on every version. The modern userlib (4.8.3, the 10.15
target) composes `Locked64`'s result as a memory image
(`*(UInt64*)lockInfo.value`); the PPC-era userlib composes a *number*
(`(value[1]<<32)|value[0]`). On little-endian the two formulas produce
the same bit pattern (the image cast IS that numeric composition
there), so 10.15 was correct with a plain memcpy; on big-endian —
where only the PPC-era userlib ever shipped — the memcpy'd number has
its halves swapped relative to the wire. Verified arithmetically
against the observed value: `(0x00000000<<32)|0xffff0000` stored
big-endian → `00 00 00 00 ff ff 00 00` → decodes as
`0x00000000ffff0000`. Exact match.

Fixes:
1. `FireWireLibBusImpl.cpp` LockCallbackThunk, 64-bit arm: after the
   memcpy, swap the two 4-byte halves under
   `__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__` — correct for every real
   deployment (LE any-vintage: memcpy alone; BE: only the PPC-era
   userlib exists). 32-bit arm untouched (single quadlet, no halves).
2. `legacydice`: Linux's already-registered tolerance
   (`register_notification_address`, dice-transaction.c:191-196) — if
   the pre-claim owner already equals the value we'd write (same
   node + address: it routes to us), reassert by CAS'ing from that
   value instead of `kOwnerNoOwner`. The exit release then restores
   `kOwnerNoOwner`, **un-wedging a leaked device without a power
   cycle** — including the Weiss in its current state.

G5 retest expectations (rebuilt binary, no power cycle needed): run 1
prints `pre-claim owner already routes to us -- reasserting a stale
claim`, claims, `--toggle-rate` should PASS (notification path on
big-endian), exit release restores; run 2 pre-claim owner reads
`kOwnerNoOwner` again — proving release + the readback fix in one
line. 10.15 is unaffected (the BE branch compiles out; rerun once for
form).

### Round four retest (2026-08-10, G5): PASS on all counts — M2-E CLOSED on both targets

**Run 1 (plain)**: pre-claim owner read the leaked `0xffc0000100000000`
correctly, `reasserting a stale claim` → claim succeeded with
`(was 0xffc0000100000000)` — **the BE readback fix proven with a
nonzero value** (the old bug would have printed the halves-swapped
`0x00000000ffc00001`). Exit release ran.

**Run 2 (`--toggle-rate`)**: pre-claim owner `0xffff000000000000` —
run 1's release **un-wedged the device exactly as designed** (and
proved the nonzero-expected CAS polarity on big-endian). Fresh claim
green with a correctly-decoded `kOwnerNoOwner` readback. Then:
`ClockAccepted` ×2, both `CLOCK_SELECT` writes verified by read-back
(`0x0000010c` / `0x0000020c`), rate restored, `toggle-rate: PASS`.

**The full M2-E matrix now holds on 10.6/PPC big-endian as well as
10.15 x86_64**: 64-bit CAS in all three compare polarities (claim from
NO_OWNER, reassert from a nonzero stale claim, release from our own
value), `Locked64` readback decode (trivial and nonzero values),
device-initiated notifications end-to-end through the inbound address
space, the mutating op with read-back verification, and the
stale-claim self-heal. Byte-identical decoded output across
endiannesses throughout.

Remaining before M2-F: one 10.15 form rerun of the `5d8e954` build
(the BE branch compiles out and the reassert path is dormant on a
clean device — expect byte-identical output to round three; purely a
no-regression check).

**Deferred by user decision (2026-08-10): the 10.15 form rerun of the
`5d8e954` build.** The record on both targets is clear, the risk is
minimal (the BE branch compiles out on x86_64; the reassert path is
dormant on a clean device), and re-plugging the Weiss between machines
is troublesome — it will be needed on the PPC side again after the
isoch work anyway. TODO: fold the rerun into whichever future 10.15
session next has the Weiss attached (a plain run + one `--toggle-rate`
run, expecting byte-identical output to round three).

## No device opens on discovery (2026-12-06, 10.6/PPC mini G4)

The second half of the round-8 design flaw ("while this backend is open it
exclusively holds every `IOFireWireDevice` on the system"). The E2 addendum
only handled the case where a kernel driver got to the device first.

**Symptom** (handout `docs/handout-2026-12-06-sbp2-open-race/` with the
watcher logs; local only, `docs/` is not committed): with `asfwaudiod` running, a FireWire disk (LaCie 2big, Oxford 924
bridge) that joined the bus got an `IOFireWireSBP2LUN` but no transport
driver and never mounted until the daemon was stopped and the drive
power-cycled. One failed round in two with the daemon running; it always
mounted with the daemon unloaded, and at every boot (the daemon starts
after the kernel driver has the disk, and the kernel logs `couldn't open
provider`, `IOFireWireUserClient.cpp:2675`, for our refused open).

**Mechanism** (reference sources): `DeviceAddedThunk` opened a session on
every device at its first-match notification. `IOFireWireDevice::handleOpen`
refuses a unit while a device-level client holds the device and vice versa
(`IOFireWireDevice.cpp:1880-1928`); the SBP-2 open chain ends in
`IOFireWireUnit::handleOpen` -> `fDevice->open(this)`
(`IOFireWireUnit.cpp:299-323`). Nothing tells the holder that a kernel
client wants the device: `kIOFWMessageServiceIsRequestingClose` is only sent
when the device or its controller is going away (`IOFireWireController.cpp:
1219-1237` requestTerminate, `:3950-3960` terminateDevice). The device is published
(`registerService`, `IOFireWireDevice.cpp:1425-1431`) before its units are
attached and registered (`:1722-1736`), so neither the unit list nor
settle-waiting can make an at-arrival open safe.

**Fix** (`FireWireLibBusImpl`): tracking and holding are separate.

- Every bound-bus device is tracked by service (`devices`), with its `GUID`
  registry property (set at nub creation, `IOFireWireLink.cpp:94`). Tracking
  never opens. `DiscoveredRemoteNodes()` lists all tracked devices with a
  live node number.
- `ResolveRemoteSession()` only finds a held session and never opens one. Ops
  on every other node use absolute addressing on the local session, the
  path the E2 addendum runtime-proved for ROM scans on both targets. ROM reads
  are quadlet-sized (`ROMReader.cpp:138`), so moving discovery scans of the
  audio device onto this path does not change the wire requests.
- `AcquireDeviceSession(guid)` opens a session for the device the caller is
  about to drive, refuses a device with an SBP-2 unit (`Unit_Spec_ID`
  0x00609E / `Unit_SW_Version` 0x010483 on an `IOFireWireUnit` child), and
  falls back to absolute addressing when the open is refused.
  `ReleaseDeviceSession(guid)` closes it. `ScopedDeviceSession` pairs them.
  The device's own session stays the path for the device being driven
  because there the kernel caps packets at the device's `max_rec` and
  ROM-read limits (`IOFireWireNub::maxPackLog`, `IOFireWireNub.cpp:317-330`);
  an absolute command is capped only by the link speed
  (`IOFireWireController::maxPackLog`, `IOFireWireController.cpp:7119-7148`).
  Opening a remote device's user client does not reset the bus (only
  `clientDied` does, `IOFireWireUserClient.cpp:573`), so a claim does not
  invalidate the caller's route.
- Claimed by `RunAudioSession` (legacyaudio + `asfwaudiod`) for the device
  it streams to, re-acquired after every re-route (a replug brings a new nub;
  the hold is by GUID), released at session end; and by legacydice's
  `RunDiceControl`. legacyscan and legacybus_probe claim nothing.

The handout's "a device opened earlier must be given up when a kernel driver
turns out to need it" reduces to the device being driven: no other device is
ever held. A driven device that later grew an SBP-2 unit (a ROM change) would
keep its session until the audio session ends. Not handled; no such device is
known.

**Rig result, same day: PASS** (mini G4, 10.6.8; bus mini -> INT202 ->
LaCie 2big; new `asfwaudiod` installed, the INT202 streaming throughout).
Watcher record `fwwatch-fix-2026-12-06.log` in the local handout folder, from
`fwwatch2.sh` there (the handout's watcher with the LaCie tracked by GUID
and the `IOFireWireUserClient` count under each device; its first line, at
17:29:27, still counted the `IOFireWireUserClientIniter` helpers).

- Five power cycles of the LaCie with the daemon running: MOUNTED 5, 2, 3,
  2 and 2 s after the device came back. Round 3 ran with the SBP-2
  transport and Oxford kexts unloaded beforehand (the condition the
  handout warned stalls matching).
- No `IOFireWireUserClient` under the LaCie at any point; exactly one
  under the INT202 (the claimed session). No new `couldn't open provider`
  line in `kernel.log` (10 before the install, 10 after).
- Daemon restarted with both devices present (the initial-drain case):
  `device session released` and a clean exit, then `device session held`
  for the INT202 only; the LaCie stayed mounted, untouched.
- INT202 audio over the claimed session: DICE section reads, 64-bit OWNER
  claim, both rings at S400, clock locked, `bad=0`. Each LaCie
  departure/arrival is a bus reset plus a departure event, and the session
  recovered every time (re-claim, stream restart within 0.1 s; 20
  recoveries over the run).

Not run: the handout's cold start of mini and drive together. With no open
of the disk anywhere in the backend there is no ordering left for it to
exercise. Unchanged and still true: any device's departure costs the
streaming session one quiesce and re-arm (the M2.7 observer contract).

## A failed `Submit()` is reported twice (2026-12-27, 10.6/PPC mini G4)

**Symptom** (handout `docs/handout-2026-12-25-wake-crash/`, local only):
`asfwaudiod` crashed at every wake from sleep, jumping to a garbage address
from the library's completion handler with status 0xE0008020
(`kIOFireWireBusReset`).

**Mechanism.** When the kernel refuses a command, `execute()` calls
`complete(result)` and also returns the status (`IOFWReadCommand.cpp:129-189`).
`complete()` sends the completion message to our port, so by the time
`Submit()` returns the error, a callback for the same command is queued. The
backend took the return value as final and freed command and context.

Measured on 10.6.8 with a bare `IOFireWireLib` client:

| Read | `Submit()` | Callback |
|---|---|---|
| current generation | success | once, success |
| outdated generation | 0xE0008020 | once, 0xE0008020 |
| unmapped buffer | 0xE00002BD | none |

The last row is an error raised before the kernel executes the command.

**Fix.** The caller still gets `kHardwareError` through the deferred
completion. Command and context move to `failedSubmits` and stay alive until
the thunk has run. Entries without a completion are dropped after 300 s of
awake time (checked at the next failure) or in `Close()`. The status of a
failed `Submit()` is now logged. Releasing "one run loop pass later" would not
do: after a wake the completion arrived after two more failed retries.

**Result: PASS.** The backend, with the library's `Create*Command` entries
wrapped to pass an outdated generation, crashes the old code on the first
failure. The new code completes 60 of 60 failures (read, write, lock) exactly
once. Three sleep / wake cycles with the daemon running, the third with
`afplay` looping through the HAL plug-in: every wake logged the refused submit
and its late completion, same pid throughout, no crash report, scan recovered
each time. Only a LaCie 2big was on the bus. Not run: a wake while a DICE
device is streaming; the 10.15 build.

Rounds 1-5 and 10 (10.15) had the same status and may have had this cause
rather than a bug in Apple's library. Their experiment removed `Release()` from
the thunks only, not from the path after a failed `Submit()`. Not retested.

## Command `Cancel()` panics 10.6.8 (2026-12-27)

`kCommand_Cancel_d` looks the command up in the user client's object table and
calls `IOFWCommand::cancel` on it. The object is an `IOFWUserCommand`, an
`OSObject` that is not an `IOFWCommand`. In IOFireWireFamily 4.0.4 there is no
type check: the call goes through vtable offset 0xE8, one entry past the end of
`IOFWUserReadCommand`'s vtable, where a zero word sits (the write and
compare-swap classes have one there too). The kernel jumps to 0. Seen as a panic
in `IOFireWireUserClient::externalMethod + 0xe9c` when `Close()` cancelled reads
in flight. The 4.8.3 source has an `OSDynamicCast` there
(`IOFireWireUserClient.cpp:1752-1764`), which makes every such call fail with
`kIOReturnBadArgument`. So command cancellation works in neither version, and
the backend no longer asks for it.
