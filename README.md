# rdma-anywhere

RDMA between computers joined by Thunderbolt or USB4 cables, through the
verbs API that RDMA programs already speak (rdma-core's `libibverbs`), on
Linux and macOS. It was written for distributed AI inference (llama.cpp's
RPC, MLX through JACCL), and is meant for any program written for
rdma-core.

**Version 0.1.1. Status: 0.x, experimental: a first, temporary version,
shared as it is and to be improved and stabilised.** The interfaces, the wire format and the
names of settings may change in any release before 1.0. Read `SECURITY.md`
and `docs/semantics.md` before using it on a machine you care about.

**The Mac kernel extension in this tree (0.4.2, built against this tree's
link core) has been built and tested at user level, but this build has not
yet been loaded on a Mac.** The 0.4.2 builds that ran on the Macs used an
earlier link core; see "What does not run, or not yet".

## The three parts

- **The verbs library is rdma-core's**, in name and role. On Linux it is the
  distribution's own `libibverbs`, untouched. On macOS, where rdma-core does
  not exist, `rdma-core/macos/` ports it: an import script takes the
  library's files from an rdma-core release, a small patch adapts three of
  them, and a Darwin layer stands in for what the Linux kernel gives.
- **`rdmany` is our provider**: a software RDMA engine (queue pairs, credits,
  lanes, relays) loaded by `libibverbs` like any other provider. Its engine
  and its glue to the verbs API are the same on every host; a seam per host
  (`rdmany/sys/<host>/`) holds what differs. On Linux that side includes the
  kernel module that registers a real RDMA device with the kernel's RDMA
  core, while the data path stays in the process.
- **The physical layers** (`phy/`) only move frames: Thunderbolt/USB4 cables
  (a kernel piece and a user-space link driver per host), a software cable
  inside the Linux module, and simulated links for tests. The contract
  between `rdmany` and a physical layer is `docs/link-interface.md`.

## What runs today

| | Linux | macOS |
|---|---|---|
| verbs library | the distribution's rdma-core (tried with 61.0) | rdma-core 61.0's `libibverbs`, ported (`rdma-core/macos/`) |
| provider | `librdmany-rdmav<N>.so`, loaded by the stock library | linked into the ported library |
| kernel piece | module `rdmany_tb`: a device per cable position; software cables for tests | kernel extension `rdmany_tb` 0.4.2 (see below) |
| link core | `rdmany/linkcore/`, compiled into the module | `rdmany/linkcore/`, compiled into the kernel extension (ring mode) |
| controllers tried | Intel Thunderbolt 4 host controller; AMD USB4 host routers (both routers of one host) | Apple M1 (Mac mini, macOS 26.3) and Apple M5 Max (MacBook Pro, macOS 26.4), 40 Gb/s links |

On those, these ran unchanged through the stock library:

- `ibv_devices`, `ibv_devinfo` and the kernel's `rdma` tool list the devices;
  `ibv_uc_pingpong` and `ibv_rc_pingpong` run on the Linux module's software
  cable (two devices on one host), between two Macs, and **between a Mac and
  a Linux host**, unchanged at both ends;
- JACCL and MLX between Macs (JACCL built against the ported library's
  headers and pointed at it with `JACCL_RDMA_LIBRARY`; that recipe is not in
  the tree yet), and JACCL between a Linux host, through its stock library,
  and Macs (`integrations/jaccl/` builds JACCL on Linux);
- llama.cpp's RPC over RDMA: its Linux-style transport unmodified on Linux,
  and on macOS with a build patch (`integrations/llama.cpp/`), between a Mac
  and a Linux host in both directions, every RPC connection over RDMA, the
  generated text equal to the same run's over TCP;
- on AMD USB4 host routers, toward an Intel host, Mac mini M1 hosts and a
  MacBook Pro M5 Max: the stock ping-pongs, the benchmark, the
  distribution's own tools loading the plug-in through `RDMAV_DRIVERS`, two
  lanes per cable, kept lanes adopted by the next process, and the three
  trust levels.

Measured on one bench on 2026-11-28 and 29 with the engine's benchmark
(`rdmany_perf`; one way is half a round trip, median of the rounds; payload
checked), each figure for the pair and conditions named, none carried from
one pair to another (`benchmarks/README.md` has the tables, their
conditions and how to run them):

- two Mac mini M1 hosts (extension 0.4.2 at one end, 0.4.1 at the measuring
  end), one cable, ring mode (`RDMANY_TB_MODE=ring`; the default is
  kernel-mediated): 2.66 µs at 8 bytes, 3.99 µs at 4 KiB, 4.75 GB/s
  streaming; kernel-mediated 6.89 µs at 8 bytes and 4.2 GB/s;
- a Mac mini M1 in ring mode (extension 0.4.1) and a Linux host's AMD USB4
  router at trust level 0: 2.94 µs at 8 bytes (p99 4.0), 6.48 µs at 4 KiB,
  41.4 µs at 51.2 KiB;
- an AMD USB4 router sending at 1 MiB: 1.15 GB/s on one lane, 2.39 GB/s on
  two toward an Intel Thunderbolt 4 host, 2.31 GB/s on two toward a Mac mini
  M1; 8 bytes unchanged;
- a MacBook Pro M5 Max and a Linux host with two AMD USB4 routers: on one
  cable, kernel-mediated, 2.5 to 2.6 GB/s from the Mac and 1.16 GB/s from
  the AMD host; with both cables joined into one link
  (`RDMANY_JOIN_DEVICES`), 4.6 GB/s from the AMD host at 1 MiB and 4.9 GB/s
  from the Mac in ring mode, 51.2 KiB one way in 25.3 µs against 45 µs on
  one cable.

## What does not run, or not yet

- No RDMA Write or Read, no atomics, no shared receive queues, no datagrams,
  no memory windows, no connection manager (`librdmacm`).
- Reliable connected queue pairs have no retransmission: a damaged frame
  ends the link and its queue pairs. Seven queue pairs per process toward
  one peer at most. Details in `docs/semantics.md`.
- **A peer that ends without a word** (killed, stopped, silent for the
  keep-alive limit, 5 s) is taken for lost: by default the processes with
  queue pairs toward it stop with a message (`RDMANY_ON_LINK_LOSS`); the
  link itself is kept, and the peer's next process is served on it.
- **One device per cable position.** A cable carries one or two lanes (two
  ring pairs; the defaults are per controller, `docs/semantics.md`,
  "Lanes"). Several cables to one host become one link only when asked
  (`RDMANY_JOIN_DEVICES=rdmany0,rdmany1`, at both ends); joining them by
  itself waits for a host identifier on the wire.
- **AMD USB4 host routers** carry a stated fault: the transmit side can stop
  when a path is deactivated over queued frames. The module's rules answer
  it: nothing is taken down over queued frames (a lane left with frames
  queued is parked, and the next process takes it); a kept lane's transmit
  ring is restarted at its adoption where its count would stall the first
  exchange (`restart_tx`, on by default on these routers); of an owner's two
  lanes only the first is kept toward a peer that makes its rings anew
  (`keep_one`, the same); a stalled transmit side is reported
  (`stall_ms`); the module can reset a stuck host interface itself, off by
  default (`auto_reset`); and an engine on a position that may not send
  first sends nothing toward a peer that has gone. With the first of these,
  30 quick restarts toward such a router (23 of them restarted at adoption)
  and a session of 332 adoptions under llama.cpp showed no stall; one stall
  of about 5 s was seen at an adoption over frames that an older engine had
  left queued toward a departed peer, which the engine in this tree no
  longer queues. Still open there: a cable pulled while frames are pending or a stream runs left the
  router waiting until its host interface was reset (unbind, function
  reset, bind: about two minutes); the plug-in has been loaded only through
  `RDMAV_DRIVERS`, not from the distribution's providers directory.
- **The Mac kernel extension is `rdmany_tb` 0.4.2**
  (`phy/thunderbolt/macos/kernel/README.md`), run on two Mac mini M1 hosts
  under macOS 26.3 and on a MacBook Pro M5 Max under macOS 26.4 (a 40 Gb/s
  link through its Thunderbolt 5 ports). It attaches only on the macOS
  versions in its table of tried systems (26.3 and 26.4) and refuses the
  others. The extension in this tree is 0.4.2 built against this tree's link
  core (the Linux module's), whose additions since the installed builds
  (`keep_one`, the automatic reset) are inert on a Mac; built and tested at
  user level, this build has not yet been loaded on a Mac. 0.4.3 comes
  later: it attaches on an untested macOS with a warning and a request for a
  report, with a strict mode to opt in to the refusal.
  Its bundle identifier is
  `ai.maurienne.rdma-anywhere.tb`. It is compiled against
  `AppleTBFamily.h`, the project's own statement of the interface of the
  system's Thunderbolt family that the extension uses, published for
  interoperability; it holds no text of the system vendor's, and the interface
  is private to the system and may change with any system version. Loading a
  third-party kernel extension also needs reduced security on the Mac.
- On macOS: open cases in completion events;
  no routing node on real cables through the ported library yet
  (`docs/semantics.md`, "macOS only").
- No packages yet, and only the macOS port of the verbs library has an
  install target (`packaging/README.md`); nothing is signed for distribution.
- Windows is not started. Its places are reserved: `rdma-core/windows/`,
  `rdmany/sys/windows/`, `phy/<layer>/windows/`.

## Changes in 0.1.1

- **Security fix**: in 0.1 a cabled peer, and at trust level 0 any user of
  the peer host, could write anywhere in a registered region that had once
  received a message in place. A peer's write now lands only inside a
  receive that is posted and offered to it, while that receive is open.
  `SECURITY.md` has the details and the workaround for 0.1
  (`RDMANY_DIRECT=0`).
- A peer whose transport header has another version or layout is refused,
  with one line naming both, instead of being misread.
- Larger tables, each refusing with a line when full: 120 peer slots, 512
  devices and 256 routed peers per process.
- 1,024 queue pairs per device, as the Linux module and the macOS side
  report it, are now held: the 1,025th is refused with `ENOMEM`.
- `integrations/jaccl/` holds a patch that makes JACCL raise on a failed
  completion (published after 0.1).
- Known issue: on macOS the default limit of 256 open files makes one engine
  scenario (`scale-peer-slots`) fail in a plain `make check`; raise it first
  with `ulimit -n 4096` (`make check-macos` raises it itself).

## The tree

```
rdma-core/      the verbs library, per host
  linux/          how our provider is built against the distribution's rdma-core
  macos/          the port: import script, patch, Darwin layer, stand-in headers
rdmany/         our provider, common to every host
  engine/         the transport engine
  verbs/          the glue to the verbs API
  include/        the engine's entry points, the seam header, the link contract header
  linkcore/       the link core shared by the hosts' kernel pieces: lanes, their states, the incident rules
  sys/linux/      the Linux side of the seam, and the kernel's RDMA device
  sys/macos/      the Mac side of the seam
phy/            one directory per physical layer
  thunderbolt/    linux/ (kernel back end, user-space link driver), macos/ (kernel extension, link driver)
  soft/           linux/: the software cable inside the kernel module
  sim/            simulated links (no host)
integrations/   llama.cpp and JACCL patches and notes
benchmarks/     measured tables of one bench, their conditions, and how to run them
tests/          tests, by module and host
tools/          diagnostics (tools/diag/) and the repository's commit hooks
docs/           semantics, wire, link interface, building, the module split
packaging/      what an install still needs
```

## Building

`docs/building.md` has every step. In short:

```sh
make check            # Linux: the engine's suite, the glue's table of links, the Linux link's suite,
                      # the link core's model, the Mac extension's tests
                      # (simulated links only: no hardware, no kernel module loaded)
make kmod             # Linux: the kernel module against the running kernel (built, not loaded)
make provider-linux RDMA_CORE_BUILD=<rdma-core build tree> RDMA_CORE_SRC=<its source tree>
```

On macOS: `make check` runs the engine's suite, the glue's table of links and
the extension's tests, and `make check-macos` runs the macOS gate
(`rdma-core/macos/check-macos.sh`): it makes the ported library from the
rdma-core release, runs its tests, builds the provider into it, runs the
provider's tests and upstream's ping-pongs on the simulated cable, and
installs into its work directory.

## Licences, security, contributing

`COPYING.md` (rdma-core's dual licence by default, GPL-2.0-only for the Linux
kernel module's own code), `SECURITY.md`, `CONTRIBUTING.md`, `MAINTAINERS`.

The repository is https://github.com/nbald/rdma-anywhere: bugs in its issues,
questions and results on other hardware in its discussions.
