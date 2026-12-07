<!-- SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB -->
# rdmany_tb for macOS

A kernel extension (`rdmany_tb.kext`, bundle `ai.maurienne.rdma-anywhere.tb`, version 0.2.0) that gives a
process a cable from a Mac to another host, a Mac or a Linux host running `rdmany_tb`, over Thunderbolt or
USB4: one service per cable and channel (two channels per cable), each holding at most one **lane**, a
transmit ring and a receive ring of the Mac's Thunderbolt host interface. Its interface with the library is
`rdmany_tb-macos-abi.h` (interface 4).

`AppleTBFamily.h` is the project's own statement of the interface of the system's Thunderbolt family that
this extension uses, published for interoperability. It holds no text of the system vendor's; the
interface is private to the system and may change with any system version. Its tests are in
`tests/phy/thunderbolt/macos/` and run anywhere, without hardware.

Two modes:
- **kernel-mediated**: the extension submits every frame through the system's Thunderbolt family;
- **ring**: once the peer has been heard, the process writes the descriptors and index words itself.

The rules it keeps, one line each:
- **R1** quiet until heard: at most one frame outstanding, and only the kernel writes descriptors, until one clean frame came in;
- **R2** an owner that leaves with frames pending leaves its lane parked, what arrives given back unread; an owner that leaves with nothing pending too, in both modes, for a grace of 1000 ms (`RTBM_RELEASE_GRACE_MS`, the Linux module's `keep_one_grace_ms`), so that the peer's frames still in flight are taken, then the lane is torn down; a claim during the grace, of any geometry, is never refused: the lane goes first and the claim makes a fresh one;
- **R3** nothing is deactivated over pending frames, except at a lost link, a sleep or an administrator's teardown;
- **R4** a parked lane is adopted by the next claim of the same geometry, once its previous owner's frames have left, with nothing of that owner left in what the new owner may map; a lane whose receive ring may still write outside its own buffer is never handed over;
- every mapping is made and removed by the extension: a store into a removed register page is a fault of the process, not of the Mac;
- no kernel address leaves the extension.

## What it needs

An Apple silicon Mac whose owner has lowered its protection against third-party kernel code. Built as it is
here, signed ad hoc, the extension loads only with the startup security set to Reduced Security with user
management of kernel extensions allowed, and with System Integrity Protection disabled; both are set in
recoveryOS by the Mac's owner and both weaken the Mac's security. A build signed with an Apple Developer ID
allowed to sign kernel extensions would need the first setting only.

## Build, install, remove

- `build.sh`, on a Mac with Xcode: the bundle and its checksum file (`rdmany_tb.sha256`), and beside them the
  tool `rdmany_tb_bridge` and its read-only companion `rdmany_bridge_state` (`tools/macos/build-tb-bridge.sh`).
- `sudo sh install.sh`, run by the user with the Mac's cables to other hosts unplugged: checks the bundle
  against its checksum, its signature and its identifier, saves the `rdmany_tb.kext` installed now (once, as it
  is on disk, with its checksum, in `previous-installed/`), installs this one in its place, asks the system to
  load it, then takes the Mac's Thunderbolt ports out of macOS's Thunderbolt Bridge (`rdmany_tb_bridge free`,
  below). Then the approval in System Settings > Privacy & Security, and a restart. A later install replaces the
  bundle the script installed last and keeps the saved one; it refuses an installed bundle that is neither.
- `sudo sh install.sh keep-bridge`: the same, leaving macOS's Thunderbolt Bridge as it is.
- `sudo sh install.sh back`: puts the saved `rdmany_tb.kext` back in place of the one installed (approval,
  restart).
- `sudo sh uninstall.sh`: removes `rdmany_tb.kext`; the saved copy stays, and `install.sh back` puts it in place.
  A restart completes it. It leaves the Thunderbolt ports out of the bridge, and says how to put them back.

**The Thunderbolt Bridge.** macOS puts every Thunderbolt port into one bridge that runs no spanning tree, so two
cables between two Macs, three Macs in a triangle or a cable between two ports of one Mac circulate broadcast
packets without end, and destroying the bridge by hand does not last. `rdmany_tb_bridge free` changes the system's
network preferences only, in one commit, with a record: the bridge's stored member list loses the Thunderbolt
ports, and each port gets a network service of its own. `sudo rdmany_tb_bridge restore` puts back exactly what it
changed; `rdmany_tb_bridge status` shows the ports and the bridge and changes nothing. The tool never touches
Wi-Fi, Ethernet or a VPN and refuses what it does not recognise; a refusal or a failure there does not undo the
extension's install. install.sh runs the tool found beside it, in `build/` or in PATH; with none, the bridge is
left as it is. The extension itself does nothing about the bridge.

Each script refuses while a process holds a user client of the extension, and `install.sh` also while a cable to
another host is up. `tests/phy/thunderbolt/macos/install-test.sh` (`make -C tests/phy/thunderbolt/macos installcheck`) runs both against a fake system, as a
user: nothing of the Mac is touched.

A lane kept between processes (`RTBM_CLAIM_KEEP`, or KEEP 1; the library's `RDMANY_TB_KEEP=1`) is an
administrator's: a client that is not one gets NotPrivileged. A parked lane whose frames do not move for
2 s is torn down, so that the next claim makes a fresh lane.

## Properties of its personality

| Property | Default | Meaning |
|---|---|---|
| `rdmany_tb Trust Ceiling` | 2 | 0: kernel-mediated only; 1: the process may write descriptors; 2: also the index words (ring mode needs 2) |
| `rdmany_tb Router Access` | off | the local router's configuration spaces and arbitrary paths (UNLOCK ROUTER) |
| `rdmany_tb Registration Limit MiB` | 1024 | bound on the memory one lane may have wired for the controller |
| `rdmany_tb Group` | unset | a group id (a number): when set, only an administrator or a member of that group may claim a lane; a value that is not a 32-bit number leaves the claim to administrators only |

**Choosing the defaults.** The published property list favours performance: trust ceiling 2, so ring mode (on the M1 Mac
minis, one way at 8 B by `rdmany_perf`: about 2.7 µs against 6.9 µs kernel-mediated) is open to any local user
who may claim a lane. At 2 such a process writes its lane's descriptors and index words itself, so the controller's DMA
reaches whatever that ring's address space maps (SECURITY.md says what that opens). The hardened form is
`rdmany_tb Trust Ceiling` 0 (kernel-mediated only) with `rdmany_tb Group` set to the group allowed to claim (a value
that is not a number leaves claims to administrators). Both are properties of the bundle's property list: set them in
the list given to build.sh (`INFO_PLIST=`) before building, then install. Editing the installed bundle's Info.plist
breaks its signature.

Who may do what:

| Who | What decides it |
|---|---|
| may open the service (INFO, no lane) | any local user |
| may claim a lane, then unlock up to the ceiling | any local user; with the personality's `rdmany_tb Group` set, an administrator or a member of that group (checked on the caller's credential at each CLAIM; NotPrivileged otherwise). Every call that needs a lane follows from the claim. What an owner may unlock is bounded by `rdmany_tb Trust Ceiling`; keeping a lane between processes needs an administrator |
| sets the ceiling and the group | the administrator, in the personalities of the property list (`Info.plist`, or build.sh's `INFO_PLIST`), at build and install: as root sets `trust_max` and the device node's group (a udev rule) on Linux |

`rdmany_tb Router Access` is for a test bench; leave it off. With it on, a process running as root can read and
write the local router's configuration spaces through the test tool's router commands (`rtbm_tool router`), which
is how a bench resets a link from software; nothing else needs it.

## The test tool

`tools/rtbm_tool.c`, built by the line in its head; each command prints one line per check and ends with
status 0 on the expected outcome.

| Command | What it checks |
|---|---|
| `list` | every lane service from the registry alone (no user client opened): the state as of its last change, the pending count as of the last update (not live; `info` is) |
| `info <cable> [ch]` | INFO, every field |
| `maps <cable> [ch] <mode>` | MAP of every type the level allows, the others refused; a second MAP and the system's own mapping call refused; UNMAP |
| `quiet <cable> [ch] <mode>` | R1 with no peer; with a peer: heard, the unlock, the kernel's view of the rings and of the index words |
| `revoke <cable> [ch]` | ring mode, with a peer: a store into a removed register page ends the process by a bad-address signal; the library's test of `link_alive` avoids it |
| `hold <cable> [ch] <mode>` | an owner that queues frames and waits to be killed or stopped (R2, R3) |
| `sink <cable> [ch] <mode>` | the peer of the others (`hold` and `sink` end, kernel-mediated, with the probe's line: where the system ran the extension's receive completions) |
| `adopt <cable> [ch] <mode>` | adoption of a parked lane, or "busy" for another geometry (R4) |
| `teardown <cable> [ch]` | the administrator's teardown (root only) |
| `router ports <cable>` | root, router access on: the adapters of the router at the cable; for each lane adapter its USB4 port capability, `PORT_CS_18` and `PORT_CS_19` (read only); the pulse line of this cable's link reset |
| `router read <cable> 0 <adapter> <space> <dword> [count]` | root: configuration dwords of the router at the cable (route 0 only) |
| `router write <cable> 0 <adapter> <space> <dword> <value> --yes` | root: one dword written, read before and after; refused without `--yes` |
| `router pulse <cable> 0 <adapter> <dword> <bit> <ms>` | root: a link reset from software (read, set the bit, wait, write the word back, read; the cable's next service read after the link returns); without `--yes` only the downstream port reset (bit 0 of `PORT_CS_19`) of the cable's own lane adapter |

## The link core

The extension is built with the shared link core (`rdmany/linkcore/linkcore.c` and `linkcore.h`, compiled in place: build.sh's
`CORE_DIR`), so that both systems build one core. The parts of the core made for AMD's routers or for the Linux
module's own interface are off on a Mac, by a setting the extension makes, or are never reached from it. Why each is
off (`NOTES.md`, section 7):

- **The last receive descriptor after the paths.** The core can hold a fresh lane's last receive descriptor back
  until its paths are up, so that the credit grant its post sends travels on an active path. The extension does this
  itself, in both claim forms; the core's setting stays off, so that the descriptor is shown once, not twice.
- **A cap on the lanes per cable** (for AMD's routers). None on a Mac: each service holds one ring pair anyway, and a
  cap would only change the answer a claim gets and break the remake of a parked lane.
- **The stall detection through another lane, and the reset that asks again** (both for AMD's routers on Linux):
  never reached on a Mac, where the extension makes no stall verdict and has no reset of the host interface.
- **Interface 2 of the Linux module** (its RDMA device's queue pair numbers and region keys): not part of the
  extension, whose interface with the library is 4.
- **R1's tie-break** (two ends that may both not send a lane's first frame): never reached on a Mac, which may send
  first.

One part made for the Linux module is on: a position that keeps no lane holds a drained lane as a sink for
`keep_one_grace_ms` after its owner, which the extension sets to `RTBM_RELEASE_GRACE_MS`: ring mode's release grace,
the same as kernel-mediated mode's (R2 above).

The interface header, `rdmany_tb-macos-abi.h`, has a copy beside the library (`phy/thunderbolt/macos/user/`) that must be the
same file byte for byte: build.sh stops if it differs.

## Scope

This extension is experimental, and is meant to be tried, at each contributor's own risk, on many Macs and macOS
versions. It binds to a private, unversioned interface of the system's Thunderbolt family (`AppleTBFamily.h`,
established on macOS 26.3, build 25D125, on Apple M1): on a system where that interface changed meaning, a load can
end in a kernel panic. Try it on a Mac you can afford to restart.

**Tested** means that the ladder (the bench's sequence of runs with `rtbm_tool` and the library) passed with the
extension on that Mac model and macOS version. Tested so far (the table `rtbm_tried_on` in `kmed.c`):

| Mac | macOS | Build | What passed, when |
|---|---|---|---|
| Mac mini (M1) | 26.3 | 25D125 | the ladder (2026-11-29) |
| MacBook Pro (M5 Max) | 26.4 | 25E246 | the short ladder 1a, 1b, 1c, 3, 4, 5, 6 (2026-11-29) |

On any other macOS version the extension attaches all the same, logs one line, `untested macOS
<version> (Darwin x.y.z): please report the result`, with the latest tested system for reference, and says so to
programs: INFO's flag `RTBM_INFO_UNTESTED_SYSTEM`, the registry property `rdmany_tb Untested System` (1), and
`rtbm_tool list`'s `untested=1`. **Please report the result**, whatever it is: the Mac's model, the macOS version and
build (`sw_vers`), the extension's version, and what ran (which rungs or programs, and how they ended; a panic
report if there was one).

A builder who wants no attach on an untested system sets `rdmany_tb Refuse Untested System` to true in each
personality of the property list (build.sh's `INFO_PLIST`).
