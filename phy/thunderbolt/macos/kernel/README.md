<!-- SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB -->
# rdmany_tb for macOS

A kernel extension (`rdmany_tb.kext`, bundle `ai.maurienne.rdma-anywhere.tb`, version 0.4.2) that gives a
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
- **R2** an owner that leaves with frames pending leaves its lane parked, what arrives given back unread;
- **R3** nothing is deactivated over pending frames, except at a lost link, a sleep or an administrator's teardown;
- **R4** a parked lane is adopted by the next claim of the same geometry;
- every mapping is made and removed by the extension: a store into a removed register page is a fault of the process, not of the Mac;
- no kernel address leaves the extension.

## What it needs

An Apple silicon Mac whose owner has lowered its protection against third-party kernel code. Built as it is
here, signed ad hoc, the extension loads only with the startup security set to Reduced Security with user
management of kernel extensions allowed, and with System Integrity Protection disabled; both are set in
recoveryOS by the Mac's owner and both weaken the Mac's security. A build signed with an Apple Developer ID
allowed to sign kernel extensions would need the first setting only.

## Build, install, remove

- `build.sh`, on a Mac with Xcode: the bundle and its checksum file (`rdmany_tb.sha256`).
- `sudo sh install.sh`, run by the user with the Mac's cables to other hosts unplugged: checks the bundle
  against its checksum, saves the extension installed before (once, as it is on disk, in
  `previous-installed/`), installs this one in its place, asks the system to load it. Then the approval in
  System Settings > Privacy & Security, and a restart.
- `sudo sh install.sh back`: puts the saved extension back and removes this one (approval, restart).
- `sudo sh uninstall.sh`: removes this one; the saved one is not put back. A restart completes it.

Each script refuses while a process holds a user client of either extension.

## Properties of its personality

| Property | Default | Meaning |
|---|---|---|
| `rdmany_tb Trust Ceiling` | 0 | 0: kernel-mediated only; 1: the process may write descriptors; 2: also the index words (ring mode needs 2) |
| `rdmany_tb Router Access` | off | the local router's configuration spaces and arbitrary paths (UNLOCK ROUTER) |
| `rdmany_tb Registration Limit MiB` | 1024 | bound on the memory one lane may have wired for the controller |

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

## Scope

Its declarations of the system's Thunderbolt family (`AppleTBFamily.h`) were established on one system
version only, macOS 26.3 (build 25D125) on Apple M1, and the extension is exercised there only; at start it
refuses to attach on another version unless its personality allows it.
