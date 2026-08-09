# legacyscan

The M1 composition root for the legacy-macOS port (10.6 PPC, 10.15 x86_64).
See `[[legacy-macos-port]]` and `ASFWDriver/Async/Legacy/README.md` for the
wider context, and `ASFWDriver/Async/Legacy/BUILD_PLAN.md` task E1 for the
design record.

## What it is

Wires `FireWireLibBusImpl` (the `IOFireWireLib`-backed `IFireWireBus`,
`ASFWDriver/Async/Legacy/`) + `SpeedPolicy` + `ROMScanner` + `ConfigROMStore`
+ `DeviceRegistry` + `DeviceManager`, and prints the full ROM/unit tree for
every FireWire node it finds. `ConfigROMParser` and `DeviceProfiles`
matching are **not** called directly — both already run transitively:
`ROMScanner`'s completion callback hands back a fully-parsed `ConfigROM`
(the parser runs inside `ROMScanSession`/`ROMScanSessionDetails` before the
callback fires), and `DeviceRegistry::UpsertFromROM` queries
`DeviceProfiles::Audio::AudioProfileRegistry` internally while building each
`DeviceRecord`. `legacyscan`'s own job is just wiring the pieces and
printing what they produce — see `main.cpp`'s header comment for the full
reasoning, including why no `TopologySnapshot`/`TopologyManager` instance is
built (M1 excludes that machinery by design; the legacy OS's own kext owns
bus policy and topology).

Always links `../../legacy/libasfwlegacy.a` (`legacy/Makefile`, task C1) —
unlike `tools/legacybus_probe` there's no lighter standalone mode, since
this tool needs the whole M1 closure (a dozen-plus translation units), not
one file.

## Building

```sh
make                    # needs a macOS SDK; builds libasfwlegacy.a first if needed
make CXX=... CXXFLAGS="..." LDFLAGS="..." PREFIX=...   # packager-style
make install DESTDIR=... PREFIX=...
```

Same `?=`-everywhere contract as every Makefile under `legacy/` and
`tools/`; see `ASFWDriver/Async/Legacy/README.md`'s "Legacy build" section
for the repo-root umbrella and the 10.6/PPC `LDLIBS=-latomic` note (this
tool links the same archive, so it needs it too).

## Running

```sh
./legacyscan                 # default 2s settle, then scan
./legacyscan --settle 5      # slower bus / more devices, wait longer first
./legacyscan --help
```

There's no `--node` flag — unlike `legacybus_probe`, `legacyscan` doesn't
target one node you name. It opens the bus, waits `--settle` seconds (same
reasoning as `legacybus_probe`'s `--settle`: `Open()` triggers a bus reset,
and the IOKit matching-notification watcher needs the run loop serviced to
populate before anything is discoverable), then scans **every** node that
watcher found.

## How discovery works

Node discovery does **not** walk the IOKit registry itself (that was
`legacybus_probe`'s original approach for finding a node number to pass via
`--node`). Instead `ROMScanRequest::targetNodes` comes straight from
`FireWireLibBusImpl::DiscoveredRemoteNodes()` — the backend's own
matching-notification map, scoped to whichever controller `Open()` bound.
This isn't cosmetic: an unscoped registry walk on a multi-controller Mac can
return a node number that collides with a *different* bus's local node ID,
which is exactly what happened the first time this ran on a two-controller
machine (the scan filtered the real device out as "local" and completed
empty). See `main.cpp`'s header comment for the full trace.

## Driver-owned devices

A device already claimed by an in-kernel driver — the common case being a
mounted SBP-2 disk enclosure the legacy OS's own storage stack is actively
using — refuses `legacyscan`'s exclusive `NodeSession::Open()`. That's
expected, not an error: `legacyscan` still scans it. When this happens the
backend logs

```
[FireWireLibBus] node N: exclusive open refused (...); will scan via absolute addressing
```

and falls back to absolute-addressed commands (`FWAddress.nodeID` +
`device=0`) issued on the local session instead of a per-device one — no
open, no disturbance to the driver that owns the device. This path is
runtime-verified end-to-end on both targets against real SBP-2 storage
enclosures (a LaCie 4big Quadra RAID and a WD My Book on 10.15/x86_64, an
Oxford-chipset "FirePen" enclosure on 10.6/PPC) — see
`ASFWDriver/Async/Legacy/README.md`'s "Runtime-verified" section, the E2
addendum entries, for the full trail.

## Multi-controller behavior

One run of `legacyscan` scans **one** FireWire controller — the first one
`Open()` finds with at least one remote device attached. On a Mac with more
than one controller (e.g. a built-in port plus a Thunderbolt dock), the
backend logs which one it picked:

```
[FireWireLibBus] N FireWire controllers present; bound the one with M remote device(s)
```

and, if any of the other controllers also have devices attached, appends
`-- devices on the other controller(s) are OUT OF SCOPE for this session`.
That's not a bug or a partial scan of the bound controller — it's a
correctly-scoped scan of exactly one bus. To reach devices on another
controller, either run `legacyscan` again with only those attached, or (for
devices meant to be seen in the same run) daisy-chain them on one port so
they share a single bus. This is runtime-verified: a real Mac mini with a
Weiss INT_202 on the built-in bus and a LaCie enclosure on the dock bus
produced exactly this selection-and-disclosure behavior.

## Reading the output

`legacyscan` isn't a pass/fail tool the way `legacybus_probe` is — it's a
dump of whatever it finds. A healthy run looks like:

- `Open() ok. localNodeID=... generation=...` — the local session opened and
  the bus responded. On a multi-controller Mac this is preceded by the
  controller-selection line above.
- `generation=..., N remote node(s) discovered on the bound bus` — how many
  nodes `DiscoveredRemoteNodes()` found. `0` means "nothing to scan, is a
  device attached?" and the tool exits cleanly without an error.
- One `== node N ==` block per discovered node, each with a `GUID:`, `BIB:`,
  optional `Text:` (vendor/model strings, when the ROM has text leaves),
  `Root dir:`/`Unit dirs:` counts, then a `Device:`/`Units:` block from
  `DeviceProfiles` matching.
- `scan complete: N ROM(s) read` and a final `ConfigROMStore: N ROM(s)
  cached for generation G` line.

Runtime-verified against a real Weiss INT_202 (both targets, byte-identical
output across endianness): GUID `0x001c6a0001800124`, text
`"Weiss_Engineering_Ltd." "INT_202"`, one unit directory
(`unitSpecId=0x001c6a unitSwVersion=0x000001 modelId=0x000006`), and a
`Device:` line reading `vendor=Weiss Engineering model=INT202
kind=VendorSpecificAudio audioCandidate=1` — DeviceProfiles matching this
GUID/model with zero `legacyscan`-side code. Storage devices scanned via the
absolute-addressing fallback come back `kind=Storage audioCandidate=0` with
an SBP-2 unit directory instead (e.g. the LaCie's `unitSpecId=0x00609e
unitSwVersion=0x010483`, one of two units on that device alongside its
vendor "button" unit).

## Known noise

- **`[TempROMScanTX]`/`[TempROMScanRX]` lines**, one pair per Config ROM
  quadlet read. These come from an unconditional diagnostic pair in
  `ConfigROM/Remote/ROMReader.cpp`, explicitly marked as temporary triage
  logging pending a separate open question (Saffire device init) and
  visible here only because the legacy `os_log` shim prints every level to
  stderr. Harmless; not specific to the legacy port. Deleting or gating those
  two lines once the Saffire question resolves would make `legacyscan`'s
  output much quieter, but that's tracked separately, not part of M1.
- **`malloc_error_break` noise on 10.6/PPC.** Cosmetic symbol duplication
  between macOS's own system libstdc++ and MacPorts GCC's libstdc++ living
  in the same process — common for C++ ports built this way, and confirmed
  harmless. Not seen on 10.15 (clang, one libstdc++). Only worth chasing if
  it's ever accompanied by an actual crash or segfault, not for this noise
  alone.

## Runtime-verified matrix

| Target | Toolchain | Result |
|---|---|---|
| 10.15 x86_64 | clang 17 (MacPorts) | PASS — controller scoping (two-controller mini), replug/renumber across runs, Model_Id fix, multi-node daisy-chain scan, absolute-addressing fallback (LaCie 4big Quadra, WD My Book), LUN masking fix |
| 10.6 PPC (G5) | MacPorts GCC 16 | PASS — `Open()`-rewrite regression check, Model_Id fix, absolute-addressing fallback ("FirePen" enclosure), byte-identical output to 10.15 on big-endian |

Caveats, kept honest (full trail: `ASFWDriver/Async/Legacy/README.md`'s
"Runtime-verified" section, E2 and the E2 addendum): only one audio device
class has been tested (Weiss INT_202) alongside three storage enclosures;
in-session renumber/removal (a device replugged or removed *while*
`legacyscan` is running, as opposed to between separate runs) is verified by
code review only — this tool's lifetime is too short to exercise that path
manually. A single run mixing an openable session-path device and an
unopenable absolute-path device on the *same* bus has not been exercised
(both paths are individually proven; nothing about combining them shares
state beyond what these rounds already covered).
