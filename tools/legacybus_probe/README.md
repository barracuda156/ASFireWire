# legacybus_probe

Runtime smoke test for `FireWireLibBusImpl` (`ASFWDriver/Async/Legacy/`), the
`IFireWireBus`-over-`IOFireWireLib` backend for the legacy-macOS port. See
`[[legacy-macos-port]]` and `ASFWDriver/Async/Legacy/README.md` for the wider
context.

**Unlike `tools/dclprobe`, this links real ASFW driver source** —
`ASFWDriver/Async/Legacy/FireWireLibBusImpl.cpp` is compiled and linked in
directly, not reimplemented. A clean compile of that file only proved the
`IOFireWireLib` API surface exists with the right signatures. This is the
first thing that actually calls `Open()` / `ReadBlock()` / `Lock()` against
real hardware and checks the answer.

## Why this exists

`FireWireLibBusImpl.cpp` compiled clean on both 10.15 x86_64 (clang 17) and
10.6 PPC (MacPorts GCC 16) — see the "Compile-verified" section of the
`Async/Legacy` README. But two of that README's design decisions are still
inference, not fact, and neither can be settled by compiling:

1. **`FWAddress.nodeID = 0xFFC0 | node6`** — the local-bus addressing
   convention used for every `ReadBlock`/`WriteBlock`/`Lock` targeting a
   per-device session. **Resolved 2026-08-08 as moot, not confirmed:** the
   kernel routes per-device commands by the `IOFireWireDevice` nub and
   ignores `FWAddress.nodeID` entirely (`IOFWAsyncCommand.cpp:105`; only
   the absolute `device == NULL` path at `:159` consumes it) — so this test
   *cannot* validate the field, and no per-device op depends on it. See the
   `Async/Legacy` README's "verified vs. inferred" item 1.
2. **Node discovery via the `"FireWire Node ID"` registry property** — read
   straight out of kext source, not a public header. If the property name or
   its decode is wrong, `ResolveRemoteSession` never finds any node and every
   op completes with `kHardwareError`.

Reading a real node's Config ROM and checking it against the one thing every
compliant FireWire node is required to return — the `"1394"` magic at Bus
Info Block quadlet 1 — checks discovery, the device-session open, and the
read/generation plumbing end-to-end (first PASS: 2026-08-08, quadlet 0
`0x0404faa6`, quadlet 1 `0x31333934`).

**Update after real-hardware testing:** the primary read path goes through
`IOFireWireLib`'s *synchronous* `Read()` (`TrySynchronousRead()` in
`main.cpp`), not `FireWireLibBusImpl::ReadBlock()`. Historical reason: five
rounds of testing against a real device hit a crash inside IOKit's own
async-command completion dispatch. Round ten root-caused it — the backend
submitted every command with the *local* controller's `failOnReset`
generation while the device sat on this Mac's other controller, so every
async command completed `kIOFireWireBusReset` (`0xE0008020`) in-kernel
without touching the wire, and IOKit's *error*-completion dispatch
mishandles exactly that (`CFRelease` on the raw status). Round eleven
confirmed the fix: async reads complete clean with data identical to the
sync path. The sync path stays the default because it answers the
discovery/read questions with the fewest moving parts;
`FireWireLibBusImpl::ReadBlock()`/`Lock()` are exercised opt-in via
`--test-async`. IOKit's error-path bug is latent, not fixed — a genuine
bus reset racing a command can still land on it. Full trail in
`ASFWDriver/Async/Legacy/README.md`'s "Runtime-verified" section.

**The synchronous test runs *before* `FireWireLibBusImpl::Open()` — the
order is load-bearing.** `Open()` arms an `IOFireWireDevice` matching
notification and drains it immediately, eagerly taking an exclusive device
`Open()` on every `IOFireWireDevice` already in the registry and holding
those sessions until `Close()`. Any separate open of the same node later in
the process is then rejected with `kIOReturnExclusiveAccess` (`0xe00002c5`) —
which is exactly what two earlier rounds misread, first as a `GetSpeed()`
ordering bug (round 6, real but not the whole story) and then as a vendor
kext holding the device (round 7, wrong — the "external holder" was this
same process). With the sync test first, nothing of ours holds any device
when it opens; if exclusive-access still shows up there, the holder really
is external. Full trail in `ASFWDriver/Async/Legacy/README.md`'s
"Runtime-verified" section, rounds 6–8.

## Building

```sh
make                    # needs a macOS SDK
make CXX=... CXXFLAGS="..." LDFLAGS="..." PREFIX=...   # packager-style
make install DESTDIR=... PREFIX=...
```

Same `?=`-everywhere, nothing-hardcoded contract as `tools/dclprobe/Makefile`.
`CXXSTD` defaults to `c++23` (the project standard — unlike `dclprobe`, this
links real ASFWDriver source that's written to that standard).

## Running

```sh
./legacybus_probe                           # Open()/local-node only, no device needed
./legacybus_probe --node 1                  # synchronous read of node 1's Config ROM
./legacybus_probe --node 1 --settle 5       # slower bus, wait longer first
./legacybus_probe --node 1 --test-async     # also exercise the async ReadBlock() path
./legacybus_probe --node 1 --test-async --test-lock  # ...and Lock()
```

`--node` is optional. Without it, the tool only opens the bus and prints the
local node ID and generation, then stops — that alone confirms `Open()`, the
local device-interface session, and the dispatcher install all work, and
needs no FireWire device attached at all (`IOFireWireLocalNode` is the Mac's
own controller, not a remote device). It does **not** exercise `ReadBlock()`,
node discovery, or the `FWAddress.nodeID` convention — those need a real
device and `--node N`.

Don't know the node number? `system_profiler SPFireWireDataType` lists
attached devices; on a small bus (this port's dev rig is a 2-node bus per
`[[legacy-macos-port]]`) it's usually `0` or `1` — and it **moves across bus
resets** (root election renumbers the whole bus), so a node number that
worked before a reboot is not evidence it's still right after one. When the
synchronous test fails for any reason, the probe now prints every
`IOFireWireDevice` currently in the registry with its `"FireWire Node ID"`
property, so a renumbered device shows up in the same run's output.
(`FireWireLibBusImpl` itself still doesn't expose a "list discovered nodes"
method — that's a real, documented gap — see the `Async/Legacy` README's
"Deferred" section on node-appeared events.)

A `localNodeID` other than `0` with nothing knowingly attached is a sign the
bus isn't actually empty (a solo node normally self-IDs as node 0/root) —
worth checking `system_profiler` before concluding `--node` failed because
there's truly no hardware.

### `--test-async`

Off by default. Exercises `FireWireLibBusImpl::ReadBlock()` — the real
`CreateReadCommand`/`Submit`/completion-callback path, as opposed to the
synchronous `Read()` the default test uses. Confirmed working end-to-end
since round eleven (the historical crash was our own wrong-bus `failOnReset`
generation forcing error completions into IOKit's buggy error dispatch —
see the update paragraph above). A clean run prints no thunk lines at all;
any `completionStatus=` line is a real non-success completion. IOKit's
error-path bug stays latent, so a crash here is still possible if a real
bus reset races the command — the sync result above is never at risk from
it. `--test-lock` (see below) only runs when this is also given, since
`Lock()` shares the same machinery.

### `--test-lock`

Requires `--test-async` (Lock() shares ReadBlock()'s machinery). Otherwise
off by default because it issues a real `Lock()` (compare-swap) against live
hardware. It's safe **by construction**, not just by choice of address: it
reads the target quadlet first, then swaps with `compare == new`, so even a
"successful" swap changes nothing on the device. The default target
(`--lock-hi 0xFFFF --lock-lo 0xF0000400`) is the Config ROM header quadlet —
harmless to touch, but some devices reject lock requests against read-only
Config ROM space with a type-error, which is a fine result too (it means the
compare-swap wire mechanism completed round-trip and the device correctly
rejected it — not that anything is broken). Pass `--lock-hi`/`--lock-lo` to
target a real writable register (e.g. `BANDWIDTH_AVAILABLE` at
`0xFFFF` / `0xF0000220`) if you want a more representative test — the
no-op-by-construction property holds regardless of address.

## Reading the output

The **first** verdict block (synchronous `Read()`) is the one that matters
by default:

- **PASS** — quadlet 1 matched `"1394"`. Node discovery, the device-session
  open, and the synchronous read/generation plumbing are confirmed working
  end-to-end for that node, independent of the async path's crash. (Not a
  statement about `FWAddress.nodeID` — the kernel ignores that field on
  per-device reads; see "Why this exists" item 1.)
- **read succeeded, magic didn't match** — the transaction round-tripped (so
  transport works) but returned the wrong bytes. Suspect
  `addressHi`/`addressLo` or a noncompliant ROM — it cannot be
  `FWAddress.nodeID`, which the kernel ignores on this path.
- **FAIL, read never completed** — check the printed error. Most likely no
  `IOFireWireDevice` was found for `--node`; double-check the node number
  and that a device is actually attached.

If you passed `--test-async`, a **second** verdict block follows for the
`ReadBlock()` path — but if the process crashed instead of reaching it, that
crash is already tracked (see the README section above) and isn't new
information by itself unless the backtrace looks different from what's
already on file.

Whatever the synchronous answer is, update `ASFWDriver/Async/Legacy/README.md`'s
"verified vs. inferred" list to match — that's what this tool exists to
resolve.
