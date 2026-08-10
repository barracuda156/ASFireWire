# legacydice

The M2 composition root for the legacy-macOS port (10.6 PPC, 10.15 x86_64):
controller-side DICE/TCAT control of a real device over the same
`IOFireWireLib`-backed `IFireWireBus` `legacyscan` uses. See
`[[legacy-macos-port]]`, `ASFWDriver/Async/Legacy/README.md` (its "What M2
adds" and "Inbound address space" sections) for the wider context, and
`ASFWDriver/Async/Legacy/BUILD_PLAN.md`'s "M2 plan" + "M2-A/B/C output" for
the design record this file wires together.

## What it is

Scans the bus exactly like `legacyscan` (`ROMScanner` + `DeviceRegistry` +
`DeviceManager`), then for every discovered device `DeviceProfiles` already
classifies as an audio candidate: registers a kernel-allocated inbound
address space (`IInboundAddressSpacePort`) for DICE notification quadlets,
claims the DICE `GLOBAL_OWNER` register with a 64-bit compare-swap at the
*returned* address, reads and prints the decoded global register block
(owner / clock caps / clock select / rate / status / nickname), watches for
device-initiated notifications for a bounded window, then releases ownership
and unregisters the address space. Control plane only, per the M2 scope
fence: no isoch, no stream bring-up, no AudioDriverKit.

The OWNER-claim recipe re-composes `DICEDuplexBringupController::
OwnerValue()`/`DoClaimOwner()` (excluded from this build as stream-coupled)
directly against `ProtocolRegisterIO`/`DICETransaction`, substituting the
kernel-allocated address space's returned address for the dext's fixed
`NotificationMailbox::kHandlerOffset` — see `main.cpp`'s header comment for
the full recipe reasoning. The `DeviceProtocolFactory`/`IDeviceProtocol`
glue stays excluded per `BUILD_PLAN.md`'s "M2-A output" (same
direct-composition precedent M1 set for `legacyscan`).

Always links `../../legacy/libasfwlegacy.a` (`legacy/Makefile`) — like
`legacyscan`, this tool needs the whole M1+M2 closure, not one file.

## Building

```sh
make                    # needs a macOS SDK; builds libasfwlegacy.a first if needed
make CXX=... CXXFLAGS="..." LDFLAGS="..." PREFIX=...   # packager-style
make install DESTDIR=... PREFIX=...
```

Same `?=`-everywhere contract as every Makefile under `legacy/` and `tools/`;
see `ASFWDriver/Async/Legacy/README.md`'s "Legacy build" section for the
repo-root umbrella and the 10.6/PPC `LDLIBS=-latomic` note (this tool links
the same archive, so it needs it too).

## Running

```sh
./legacydice                    # default 2s settle + 5s notification watch
./legacydice --settle 5         # slower bus / more devices, wait longer first
./legacydice --watch 30         # longer notification watch (0 skips it)
./legacydice --toggle-rate      # MUTATING: also exercise a clock-select round-trip
./legacydice --help
```

`--settle` matches `legacyscan`'s flag exactly (same reasoning: opening the
local node's user client provokes a bus reset, and remote-node discovery
needs the run loop serviced to populate). There's no `--node` — like
`legacyscan`, it runs DICE control against every discovered device
`DeviceProfiles` classifies as an audio candidate, not one node you name.

`--toggle-rate` is opt-in and off by default because it writes to the
device (`GLOBAL_CLOCK_SELECT`): after the OWNER claim it toggles the sample
rate index 48k↔44.1k with the clock-source bits preserved, waits up to 2s
for the device's `NOTIFY_CLOCK_ACCEPTED` response each way, verifies by
read-back, and always restores the original rate before the watch phase —
recipe mirrors Linux `dice-stream.c:60-99`. It always targets a *different*
rate than the one currently selected (a same-value write may not trigger a
notification — `dice-stream.c:94-95` — so it would prove nothing), and is
skipped with a message if the device's clock-caps register doesn't support
the target rate index.

## How the OWNER claim works

`GLOBAL_OWNER` is a 64-bit register: `(nodeID << 48) | notification-address`.
The expected pre-claim value is normally `kOwnerNoOwner`
(`0xffff000000000000`) — CAS from that to our own `((0xFFC0|localNode6) <<
48) | (kernel-allocated address)`. One extra case, the Linux
already-registered tolerance (`dice-transaction.c:191-196`): if the register
already reads *our own* value (same node, same address — e.g. a prior run
that claimed successfully but exited without releasing), `legacydice` prints
`pre-claim owner already routes to us -- reasserting a stale claim` and
CAS's from that value instead, so the normal exit release still restores
`kOwnerNoOwner` and un-wedges the device without a power cycle. See
`ASFWDriver/Async/Legacy/README.md`'s "M2-E round four" entry for the real
big-endian bug this recovery path was built to survive.

## Vendor-kext contention

A device's `GLOBAL_OWNER` can be held by something other than a leaked
`legacydice` run: on 10.15, Apple's own FireWire audio stack is gone, but a
third-party vendor kext for the device (e.g. `WeissFirewireAudio`,
`tc.tctechnologies.driver.WeissFirewire`) may still be loaded and bound to
the node, claiming ownership itself. `legacydice`'s claim then fails
cleanly — the pre-claim `Owner:` line shows the holder's value and the CAS
reports `status=lock_compare_fail` — correct behavior, not a bug. (The
separate `OWNER already claimed by 0x... -- not ours, refusing` line is a
different branch: it fires only when the CAS itself succeeds but reads back
an unexpected previous owner — the round-four decode-bug signature, not
contention.) Check for the kext and release it before retrying:

```sh
kextstat | grep -i weiss          # or the relevant vendor string; kmutil is 11+, this works through 10.15
sudo kextunload -b tc.tctechnologies.driver.WeissFirewire
```

Runtime-verified: unloading the kext released the Weiss's claim cleanly and
it stayed unloaded across the session (see the README's "M2-E round one"
entry for the full diagnostic trail, including why a stale claim from
ASFW's own production dext was ruled out on this rig).

## Notification stimulus

DICE notifications are device-initiated, so a clean run with nothing
stimulating the device is expected to observe zero of them in the watch
window — that proves nothing either way (Linux `dice-interface.h:59-63`:
NOTIFICATION is written only on events, and claiming ownership is not one).
On a rig with no external clock gear to plug/unplug (the case this tool was
verified against — the Weiss INT202 is an output interface on its own
internal clock, so nothing here can stimulate it externally), `--toggle-rate`
is the only reachable stimulus: it is a real device write your own claim
provokes, and the device answers with `NOTIFY_CLOCK_ACCEPTED` on the address
you registered.

## Reading the output

- `Open() ok. localNodeID=... generation=...`, then the same settle +
  discovery + scan lines as `legacyscan`.
- Per audio-candidate device: `== node N (Model): GUID=... vendor=... --
  running DICE control ==`, then the notification address space, the
  pre-claim global register block, the OWNER claim result, optionally the
  `--toggle-rate` step lines, `watching for DICE notifications for N s...` /
  `watch complete: N notification(s) observed`, and the exit release
  (silent unless it fails).
- Non-audio-candidate devices are listed and skipped (`not an audio
  candidate, skipping DICE control`) — same `DeviceProfiles` classification
  `legacyscan` prints, zero `legacydice`-side matching logic.
- A suspended or removed device (powered off — the kext stamps its node
  `kFWBadNodeID`) is excluded from discovery rather than crashing the scan,
  and one that goes stale between discovery and the DICE round is refused
  at routing time; see the README's "M2-E round three, part 2" entry for
  the root-caused segfault this replaced.

Runtime-verified against a real Weiss INT_202 (both targets, byte-identical
decoded output across endianness): `vendor=Weiss Engineering model=INT202
kind=VendorAudio audioCandidate=1`, locked 48kHz on its internal clock,
full 7-rate clock caps, nickname `"Weiss INT202"`, `OWNER claimed:
0xffc0000100000000 (was 0xffff000000000000)`.

## Runtime-verified matrix

| Target | Toolchain | Result |
|---|---|---|
| 10.15 x86_64 | clang 17 (MacPorts) | PASS — global read+decode, 64-bit CAS both compare polarities (claim/release/reclaim cycle), notification path + mutating clock-select op (`--toggle-rate`) end-to-end, suspended/removed-device discovery robustness |
| 10.6 PPC (G5) | MacPorts GCC 16 | PASS — same matrix (the suspended-device scenario ran on 10.15 only), plus the third CAS polarity (reassert from a stale claim), after a real big-endian `Locked64` readback bug (halves-swapped result from a userlib version divergence) was found, fixed, and retested; the stale-claim self-heal was exercised for real after the bug leaked a claim |

Full round-by-round trail (what failed, why, the exact fix): `ASFWDriver/
Async/Legacy/README.md`'s "M2-E round one" through "round four retest"
entries — this file only summarizes the closed state, per the same
don't-restate-the-trail rule `legacyscan/README.md` follows for M1's E2.

**Deferred (not a gap in the matrix above, a form check):** a plain rerun +
one `--toggle-rate` run on 10.15 to confirm the round-four big-endian fix
(`5d8e954`) is byte-identical there too — the fixed branch only compiles in
under `__ORDER_BIG_ENDIAN__`, so this is expected to be a no-op on x86_64,
deferred purely because re-plugging the Weiss between machines is
logistically troublesome. Fold it into whichever future 10.15 session next
has the Weiss attached.
