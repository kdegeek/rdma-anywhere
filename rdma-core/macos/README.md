# rdma-core's libibverbs on macOS

## What this is

rdma-core's own `libibverbs`, release 61.0, built as a macOS library (arm64,
Apple clang). `import.py` gets upstream's release archive, checks it, unpacks
it into a new directory, applies two patches and adds what stands where Linux
has a kernel. Programs written for rdma-core build against the result and run
unchanged, upstream's examples among them. The provider `rdmany`
(`rdmany/`) is linked into the library and gives it its
devices: Thunderbolt cables to other hosts, or a simulated cable for tests.

Figures, as `import.py` prints them:

| What | Figures |
|---|---|
| The release archive | 1,381 files, all unpacked; 1,377 untouched, 4 patched |
| What the build uses of it | 80 files (the Makefile's sources, every header they reach, the symbol map, the licence texts): 43 in `libibverbs/`, 7 in `libibverbs/examples/`, 14 in `ccan/`, 5 in `kernel-headers/rdma/`, 4 in `util/`, 3 of upstream's stand-ins in `buildlib/fixup-include/`, 4 licence texts |
| `patches/0001-libibverbs-no-kernel-rdma-core.patch` | 3 files, 7 hunks, 35 lines added, none removed: `cmd_fallback.c` (3 hunks, +14) and `cmd_ioctl.c` (2, +9) send the command layer's write and ioctl to the Darwin layer; `driver.h` (2, +12) drops the alias of `PROVIDER_DRIVER()`, which Mach-O cannot express |
| `patches/0002-libibverbs-darwin-comp-event-reader.patch` | 1 file, 2 hunks, 9 lines added, none removed: `verbs.c`, `ibv_get_cq_event()` reads a completion channel through the Darwin layer |
| Both patches | 4 files, 9 hunks, 44 lines added, none removed; every change under `#ifdef __APPLE__` |
| Ours, added to the tree | 30 files: the Darwin layer (8), stand-in headers (10), tests (8), the two patches, `config.h`, the Makefile; 36 symbolic links publish headers under `include/` as upstream's build does |
| Generated | the export list and the list of what it leaves out; `include/kernel-abi/ib_user_verbs.h` (upstream's `make_abi_structs.py` transform, rewritten); `UPSTREAM`; `MANIFEST.sha256` (each file's hash and origin) |
| Exported symbols | 158: the 155 names of upstream's symbol map (79 public, 76 private; `ibv_devinfo` needs a private one) less `ibv_register_driver`, plus the 4 entry points of `darwin.h` |

Not compiled: `compat-1_0.c` (the first ABI, reachable only through ELF
symbol versions); `ibdev_nl.c`, `sysfs.c`, `memory.c`, `neigh.c`,
`util/open_cdev.c` and `util/rdma_nl.c`, which the Darwin layer replaces;
`kernel-headers/rdma/rdma_netlink.h` (GPL-2.0 only) is unpacked but never
reached: a stand-in of seven constants comes first.

| Darwin layer (`rdma-core/macos/darwin/`) | Stands for |
|---|---|
| `darwin.h` | the interface a provider gives the library in the kernel's place: its devices, their sysfs "files", fork safety, completion events |
| `ibdev.c` | netlink's device list (`ibdev_nl.c`, `util/rdma_nl.c`): devices come from the providers' reports |
| `sysfs.c` | sysfs: a path under a device is answered by its provider |
| `cmd.c` | the uverbs commands and the kernel's event files: ioctls answer `ENOTTY`, so upstream falls back to its own paths; completion channels and asynchronous events are datagram socket pairs |
| `cdev.c` | the character device (`util/open_cdev.c`): the provider's, or an inert descriptor |
| `memory.c` | `memory.c`: the fork answers; the range calls do nothing |
| `neigh.c` | RoCE neighbour resolution over netlink: fails as upstream's does without netlink |
| `darwin_priv.h` | the layer's private declarations, for the patched files |

The ten stand-ins (`fixup-include/`, first on the include path) supply what
macOS lacks: `linux/{types,if_ether,ioctl,ip}.h`, `endian.h`, `malloc.h`,
`sys/sysmacros.h`, `rdma/rdma_netlink.h`, `darwin-compat.h` (glibc names) and
`util/symver.h` (each function under its plain name: no symbol versions).

The library is `libibverbs-rdma-anywhere.1.dylib` (install name `@rpath/...`,
versions 1 and 1.15.61, upstream's). Recent macOS ships Apple's verbs library,
`/usr/lib/rdma/libibverbs.dylib` under `/usr/lib/librdma.dylib`, and the
loader matches by leaf name: a file named like Apple's, in a folder on its
search path, is loaded even where a program names Apple's by full path, so it
would stand for Apple's in every program there. Hence a name of its own.

## Upstream and ours

Upstream's: everything in the release archive. Ours: `upstream.conf`,
`patches/`, `import.py`, the Darwin layer, the stand-ins, `config.h`, the
Makefile and the tests. Nothing of upstream's is stored in this repository:
`upstream.conf` names the release, where its archive is published and the
archive's SHA-256, and `import.py` fetches it (or takes `--tarball <file>`)
and uses it only with that checksum. To move to a newer release: run
`import.py --check-against <its archive>` (it writes nothing, lists what
changed among the files the build uses and says whether each patch applies),
then change `upstream.conf` and the two numbers derived from it, `config.h`'s
`PACKAGE_VERSION` and the Makefile's `LIB_CURRENT` (`import.py` checks them),
then the patches, then run the gate. On Linux none of this is used: the
provider builds against the distribution's own rdma-core.

## Building

Needs the Command Line Tools and `python3`; no CMake, no pkg-config. Built
with Apple clang 15 and 21, every warning an error (three classes clang 21
warns of are off for upstream's files only).

```sh
python3 -I rdma-core/macos/import.py <tree>        # fetches the archive
python3 -I rdma-core/macos/import.py --tarball rdma-core-61.0.tar.gz <tree>
make -C <tree> -j8 WERROR=-Werror PREFIX=<prefix> all      # library and examples
make -C <tree> PREFIX=<prefix> check                       # the library's tests
sh rdma-core/macos/build-provider.sh <tree> <prov>               # the provider, one object
P="PROVIDER_OBJS_EXTRA=<prov>/rdmany.o"
make -C <tree> PREFIX=<prefix> "$P" PROVIDER_LDLIBS='-framework IOKit -framework CoreFoundation' lib
make -C <tree> PREFIX=<prefix> "$P" PROVIDER_LDLIBS='-framework IOKit -framework CoreFoundation' install
```

The archive's SHA-256 is pinned in `upstream.conf`: that of the source
archive of a distribution's package of 61.0 (`rdma-core_61.0.orig.tar.gz`),
whose packaging names upstream's release page as its source. Any copy with
that checksum will do; any other is refused. `make check` runs five tests
over a test provider held in memory, then `ibv_devices` and `ibv_devinfo -v`.

| Variable | Meaning |
|---|---|
| `PREFIX` | where `make install` puts everything (`/usr/local`); compiled into the library (its configuration folder): give the same at build and at install |
| `DESTDIR` | put before every path `make install` writes, in none of the files |
| `WERROR` | `-Werror` makes warnings errors (empty by default) |
| `PROVIDER_OBJS_EXTRA` | objects linked into the library: the provider made by `rdma-core/macos/build-provider.sh` |
| `PROVIDER_LDLIBS` | added to the library's link line: what the provider needs |

`make install` writes `lib/rdma-anywhere/` (the library and its link
without a number), upstream's public headers in `include/infiniband/` and
`include/rdma/`, three stand-ins in `include/rdma-anywhere/compat/`, the five
examples in `bin/`, and `lib/pkgconfig/libibverbs-rdma-anywhere.pc`.

The engine's own build (`rdmany/engine/Makefile`) uses the SDK's
`<infiniband/verbs.h>` on macOS (`VERBS=system`). An SDK without that header
needs `make -C rdmany/engine VERBS=own`: the engine's own copy, with rdma-core's
layouts, as `rdma-core/macos/build-provider.sh` uses it.

## The gate

```sh
sh rdma-core/macos/check-macos.sh [--tarball <archive>] [--work <new directory>] [--keep]
```

Fifteen steps, listed at the script's head: the import, the builds,
`make check`, the engine's own suite (`make check` of `rdmany/engine/`) and the
glue's, the provider's tests and the engine's scenarios through the library,
upstream's ping-pongs over the simulated cable, the fork answers, a peer
killed under the default policy, the install, the benchmark, two
simulated cables to one peer joined into one link (`RDMANY_JOIN_DEVICES`),
and the failure policy under its default (`RDMANY_ON_LINK_LOSS=abort`): a
queue pair that fails for its peer's sake stops the process with
`RDMANY_EXIT_LINK_LOST`, checked alone (`policy`, the glue compiled in) and
in the engine's scenarios of a peer that never came or closed in order. The
benchmark `rdmany_perf` (the engine's `tools/diag/rdmany_perf.c`, compiled
unchanged against the stock header) is left built against the library in the
work directory's `bin/` (keep it with `--keep`): `rdmany_perf lat|bw -d
rdmany<N> ...` measures one way latency (p50 to p999, with pauses: `-g`) and
throughput over a real cable, as the bench's figures were taken. The provider's steps run with
two lanes (the striped link, the provider's default) and with one
(`RDMANY_LANES=-`), and once with the second lane refused at one end.
One line per step and a summary; the status is the result (77 off macOS). No
privilege; it writes only in its work directory and bounds every process.
Nothing opens a real cable. The provider's test steps take a few minutes; the
engine's suite takes the longest.

## Running

**Devices.** Each is `rdmany<N>`, one port, an Ethernet link layer. GID 0 is
the host's link-local address, GID 1 an IPv4-mapped address in 169.254/16,
GIDs 2 and 3 empty. Listing and querying open nothing; a cable is opened when
a queue pair is given its peer.

**The simulated cable** is a pair of files in a directory, shared by two
processes or held whole by one. `RDMANY_SIM=<directory>:<end>[,<end>]` names
the ends a process holds (and hides real cables); `RDMANY_SIM_GROUP=1,2`
joins ends 1 and 2. Keep the directory's path short (under 200 characters).

```sh
mkdir /tmp/cable
RDMANY_SIM=/tmp/cable:1,2 RDMANY_SIM_GROUP=1,2 <tree>/build/bin/ibv_devices
RDMANY_SIM=/tmp/cable:1 RDMANY_SIM_GROUP=1,2 <tree>/build/bin/ibv_rc_pingpong -c &
RDMANY_SIM=/tmp/cable:2 RDMANY_SIM_GROUP=1,2 <tree>/build/bin/ibv_rc_pingpong -c 127.0.0.1
```

**A real cable** needs this repository's Mac kernel extension loaded and the
provider at the other end (a Mac, or a Linux host with its module). `N` is the
cable's place in an order both ends compute; it moves when another cable of
the Mac gains or loses its peer, so check which cable a name holds before
opening it. One process holds a lane at a time. Two modes,
`RDMANY_TB_MODE`:

- `kernel` (the default): the extension moves the frames, one call per burst
  of sends. A process may be interrupted or killed at any time.
- `ring`: the process drives the controller's rings itself, with no call per
  message, and zero copy becomes possible (`RDMANY_LINK_ZC`, off by default).
  With the present extension a process in this mode must end by itself: no
  kill, stop signal or debugger while it runs, and its peer host must not be
  restarted meanwhile.

`RDMANY_LANES=10,11`, at both ends, runs the cable's two ring pairs as
one link. Toward a Linux host with one lane, give the Mac
`RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10`, the Linux side's default hop.

```sh
RDMANY_TB_MODE=ring <tree>/build/bin/ibv_rc_pingpong -d rdmany0 -c              # one host
RDMANY_TB_MODE=ring <tree>/build/bin/ibv_rc_pingpong -d rdmany0 -c 192.0.2.1    # the other
```

**Two cables to one host** stay two devices with a link each, unless
`RDMANY_JOIN_DEVICES=rdmany1,rdmany2` names them, at both ends (each end with
its own device names): their cables then make one link, which a context on
either device uses, while each device keeps its GIDs and name. Both ends rank
the cables by the pair of domain UUIDs; the line
`rdmany: joined rdmany1+rdmany2: ...` names them in that order. A Mac sends
its data on each cable's first lane (two host interfaces add, its ring pairs
on one cable do not). A join that cannot hold is refused with a line, and the
devices keep separate links.

**A designated address** puts an IPv4 address of the host into a device's GID
table, for programs that pick their device by the local address of a TCP
connection (llama.cpp's Linux-style RPC transport).
`RDMANY_DESIGNATED=[<device>=]<a.b.c.d>[,...]` fills GIDs 1 to 3, in order,
as `::ffff:a.b.c.d`; an entry with no device is for every device.

```sh
RDMANY_DESIGNATED=rdmany0=192.0.2.10 <tree>/build/bin/ibv_devinfo -v -d rdmany0
```

**A lost link** (the peer ended without a word, or the cable went) stops, by
default, a process that has queue pairs on it, with a message: on a Mac by
`_exit()` with status 74 (`RDMANY_EXIT_LINK_LOST`, sysexits' `EX_IOERR`),
which leaves no crash report; on Linux by `abort()`. With
`RDMANY_ON_LINK_LOSS=error` the queue pairs go to the error state, their
requests complete with errors and the process goes on. The same policy holds
for a queue pair whose peer never came, for one that sends after its peer
closed in order, and for a reliable message the peer never took before
closing: an application that does not look at a completion's status (MLX's
JACCL does not) would otherwise go on with wrong data. After a peer's orderly
close, receives the process still waits on (it polls them) are kept for
`RDMANY_PEER_WAIT_MS` (30 s), in case a late message was on its way; then,
under the default, the process stops, and under `RDMANY_ON_LINK_LOSS=error`
they are flushed. Receives merely posted, on a queue pair nobody polls, never
stop it: a server keeps its clients' queue pairs and survives their leaving.

**Keeping the path awake.** The path between two hosts dozes when no frame
passes, and the first message after a pause pays for it: 8 B one way after
1 ms idle took 4.29 us against 2.85 back to back between two M1 Mac minis in
ring mode, 10.71 against 5.21 in kernel mode, 13.96 against 6.44 from a
MacBook Pro M5 Max to an M1 in kernel mode, and 7.56 toward an AMD Linux host
(measured 2026-11-30). While a process polls, the library therefore sends a
32-byte frame toward the peer when nothing else has left for 50 us, which
brought those to 2.85, 4.58, 5.42 and 5.58 us. A process that does not poll
(asleep on a completion channel, or sleeping between its polls) sends
nothing for it. Measured cost: no change in either end's CPU time, about
0.6 MB/s on the cable. `RDMANY_TB_KEEP_FRAME_US=<us>` sets another period;
`RDMANY_TB_KEEP_FRAME_US=0` turns it off.

**Finding the library.** Its install name starts with `@rpath`, so a program
carries a run path to its folder; the examples carry
`@loader_path/../lib/rdma-anywhere`, and the pkg-config file gives the flags:

```sh
cc -I<prefix>/include/rdma-anywhere/compat -I<prefix>/include prog.c -o prog \
  -L<prefix>/lib/rdma-anywhere -libverbs-rdma-anywhere -Wl,-rpath,<prefix>/lib/rdma-anywhere
```

`DYLD_LIBRARY_PATH` is not the way: with System Integrity Protection on,
macOS drops it when a protected program (`/bin/sh`, `/usr/bin/env`) starts
the process, hardened programs ignore it, and a folder on it acts on every
library of the same leaf name. A program that insists on Apple's name gets a
folder holding a link of that name, for it alone. The library is signed ad
hoc by the linker; a program with the hardened runtime refuses that unless
it turns library validation off (not tried).

## What differs from Linux, and limits

- **No kernel behind the library.** The provider lists the devices, answers
  their sysfs files, makes every object in the process, checks queue pair
  transitions as the kernel's core does, and bounds registrations. What a
  process holds of a cable, the kernel extension undoes when it ends.
  `ibv_cmd_*()` calls fail on these devices: rdma-core's providers for
  kernel drivers (`rxe`, `siw`, `mlx5`) do not run as they are.
- **Completion events.** No interrupt: the provider's helper thread, about
  once a millisecond, queues an event for an armed queue that holds a
  completion, so a wake-up costs up to a millisecond. `ibv_create_comp_channel()`
  fails with `ENOSYS` on a device whose provider raises no events. A
  destroyed queue's unread events are dropped and its destruction waits for
  those read to be acknowledged, as on Linux. Left: a channel descriptor the
  application closes itself, with `close()` while queues are on it, is not
  held open as the kernel's event file is; its number may be handed out
  again, and events for those queues are lost.
- **`ibv_fork_init()`** returns 0 and `ibv_is_fork_initialized()` says
  `IBV_FORK_UNNEEDED` when every provider says fork needs no advice. `rdmany`
  says so unless zero copy is asked (`RDMANY_LINK_ZC`); then they answer
  `ENOSYS` and `IBV_FORK_DISABLED`. The extension's mappings never reach a
  child; a child must not use its parent's verbs objects, as on Linux.
- **GID types.** No kernel types the entries, so rdma-core's own fallback
  does: each reads `IB/RoCE v1` on an Ethernet port, and
  `ibv_query_gid_ex()` says RoCE v1. On Linux the kernel types the same
  device's entries InfiniBand. A program that scans for a RoCE entry finds one
  on a Mac and needs an explicit index on Linux (llama.cpp: `GGML_RDMA_GID`).
  Nothing in the provider acts on the type.
- **`EOPNOTSUPP`, not `ENOTSUP`.** On macOS they are two values (102 and 45),
  on Linux one. The library answers `EOPNOTSUPP`, so a comparison with
  `ENOTSUP` no longer matches; a provider must answer `EOPNOTSUPP`, which
  upstream's fallbacks look for.
- **Pinned memory.** Nothing is pinned at registration: a region is a record
  (at most 1 GiB, keys below 16,384) and the process copies to and from it;
  `RLIMIT_MEMLOCK` is not consulted. Zero copy in ring mode has the extension
  wire the caller's pages: up to 256 MiB per registration and 32 per lane,
  with no total or per-user bound today.
- **Not run through this library yet:** routing with a Mac as a node or relay
  on real cables (it runs on the simulated cable); the Mac side gives the
  route layer its cables through an environment variable, which is not safe
  while other threads read the environment.
- Seven connected queue pairs toward one peer, the engine's limit. Providers
  are linked in; none is loaded by name.

## Files

| Path | What |
|---|---|
| `rdma-core/macos/` | `import.py`, `upstream.conf`, `patches/`, the tree's `Makefile` and `config.h`, the stand-ins (`fixup-include/`) |
| `rdma-core/macos/darwin/` | the Darwin layer |
| `tests/rdma-core/macos/` | the library's tests and their test provider (`make check`) |
| `tests/rdmany/sys/macos/` | the provider's tests: `test_objects.c`, `scenarios.c`, `fork_check.c` |
| `rdmany/sys/macos/provider_macos.c` | the provider's macOS side |
| `rdma-core/macos/` | `rdma-core/macos/build-provider.sh` (the provider as one object), `check-macos.sh` (the gate) |
| `integrations/llama.cpp/` | llama.cpp's Linux-style transport on macOS |
