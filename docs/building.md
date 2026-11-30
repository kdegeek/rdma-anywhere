# Building and testing

Everything builds under `build/` at the top of the repository. Only the
macOS port of the verbs library has an install target; `packaging/README.md`
lists what an install still needs.

## Linux

Needs: a C compiler (gcc or clang), make, Python 3 for the tools; for the
module, the headers of the running kernel (`/lib/modules/$(uname -r)/build`);
for the provider, an rdma-core source tree of the distribution's version,
configured and built (below).

### The tests, without hardware

```sh
make check
```

runs, in this order:

1. `make -C rdmany/engine check`, about three minutes: the engine over the
   simulated links (`phy/sim/`): the verbs scenarios under several memory
   models, eager credits, the cable back end with and without zero copy,
   routed links of three to five hosts with relays, lanes; the benchmark
   with payload checks.
2. `make -C tests/rdmany/verbs check`, seconds: the provider glue's table of
   links (which lanes a lost link names), plain and under the thread
   sanitizer.
3. `make -C phy/thunderbolt/linux check`, about two minutes: the user-space
   Thunderbolt link (`phy/thunderbolt/linux/user/tb_link_linux.c`) on its
   emulation of the kernel interface and of two controllers, in its three
   doorbell modes.
4. `make -C tests/rdmany/linkcore check`, seconds: the link core (shared by
   the hosts' kernel pieces) compiled in user space, over a model of the
   software cable and of a controller that stops for good if a path is
   deactivated over pending frames.
5. `make -C tests/phy/thunderbolt/macos check`, seconds: the Mac kernel
   extension's kernel-mediated rules, and its ring-mode sequences against
   the shared link core compiled in place; plus a compile of the core
   through the Mac kernel's shim against stand-in declarations.

On macOS raise the limit of open files first (`ulimit -n 4096`): with the
default 256 one engine scenario (`scale-peer-slots`) fails;
`make check-macos` raises it itself.

No kernel module is loaded, no device is touched, no privilege is needed.
The suites use `/dev/shm` (or `/tmp`) for their simulated cables
(`RDMANY_TEST_DIR` changes it), `taskset` where present for the scenarios
that put every process on one processor, and TCP on 127.0.0.1 for the
benchmarks' rendezvous (ports 20000 to 39999, derived from the process
number; `rdmany_perf` alone defaults to 18515).

### The kernel module

```sh
make kmod                      # against the running kernel
make -C rdmany/sys/linux/kernel KDIR=<prepared kernel tree>
```

builds `build/rdmany_tb/<kernel release>/rdmany_tb.ko`. No target loads or
installs it. Loading needs root; read `SECURITY.md` first.

`modinfo build/rdmany_tb/$(uname -r)/rdmany_tb.ko` lists every parameter.
The main ones:

- `trust_max`: the trust level a process without `CAP_SYS_RAWIO` may ask; 0
  by default.
- `reg_max_mb`: the largest registration of caller memory, in MiB (1024 by
  default).
- `tb`: 0 keeps the module away from the Thunderbolt/USB4 host interfaces.
- `soft=N`: also register N software cables (4 at most), two devices each,
  joined in memory: what the provider can be tried on with no cable.
- `soft_listen`: bit i set, the software cable's position i may not send a
  lane's first frame, as on an AMD router.

Per-controller policy (each defaults to the controller's own: "auto" or -1;
each position's RDMA device shows and, for root, changes its own):

- `keep_paths`: a drained lane outlives its owner, for the next process to
  adopt (by default on AMD USB4 host routers only).
- `restart_tx`: at the adoption of a kept lane, its transmit ring is enabled
  anew where its count of frames would stall the first exchange toward a
  peer with a new receive ring (on by default on AMD routers; never toward
  a peer that says it keeps its own ring).
- `keep_one`: of the lanes one owner held, only the first is kept toward a
  peer that makes its rings anew; the others are torn down once drained (on
  by default on AMD routers).
- `stall_ms` (2000): a transmit side standing behind pending frames that
  long while the peer's frames arrive is reported (one kernel line, the
  device's `stall` attribute); nothing else is done to it.
- `auto_reset` (0, off): 1 asks for a reset of a host interface the module
  finds stuck (a kernel line and a uevent); 2 lets the module do it (the
  stock driver unbound, the PCI function reset, the driver bound again),
  never under a process's pinned pages, at most once per function per ten
  minutes.

The others (`send_first`, `drop_pending`, `revive`, `stuck_ms`,
`lost_teardown_ms`, `soft_*`) set further policy and fault trials.

### The provider, against the distribution's rdma-core

A provider is built against rdma-core's private provider interface, which
distributions do not install. So it needs the **source tree of the
distribution's rdma-core version**, configured with its static libraries and
built once, outside this repository.

1. The installed version and its provider generation:

   ```sh
   dpkg -s libibverbs1 | sed -n 's/^Version: //p'    # e.g. 61.0-2ubuntu3: release 61.0
   ls /usr/lib/$(uname -m)-linux-gnu/libibverbs/      # e.g. libmlx5-rdmav59.so: generation 59
   ```

2. That release's source: the distribution's source package
   (`apt-get source rdma-core`, which needs `deb-src` lines in the APT
   sources), or upstream's release archive. For 61.0 (the URL and checksum
   are also in `rdma-core/macos/upstream.conf`):

   ```sh
   R=$HOME/src/rdma-core; mkdir -p "$R" && cd "$R"
   curl -LO https://github.com/linux-rdma/rdma-core/releases/download/v61.0/rdma-core-61.0.tar.gz
   echo "340be509137103677ea30798d6ffe64a991148dae333b79a5bc0744e219fde2f  rdma-core-61.0.tar.gz" | sha256sum -c
   tar xzf rdma-core-61.0.tar.gz
   ```

3. Configure and build it. rdma-core needs CMake, pkg-config and libnl's
   development files (Debian/Ubuntu: `cmake pkg-config libnl-3-dev
   libnl-route-3-dev`; rdma-core's `README.md` lists the rest). Without
   libnl, add `-DENABLE_RESOLVE_NEIGH=0`: the provider does not use neighbour
   resolution. `-DENABLE_STATIC=1` is required: it makes
   `lib/statics/libibverbs.a`, which the static tool set links.

   ```sh
   cmake -S rdma-core-61.0 -B rdma-core-build -DNO_MAN_PAGES=1 -DENABLE_STATIC=1   # [-DENABLE_RESOLVE_NEIGH=0]
   cmake --build rdma-core-build -j8
   ```

4. From the top of this repository:

   ```sh
   make provider-linux RDMA_CORE_BUILD=$R/rdma-core-build RDMA_CORE_SRC=$R/rdma-core-61.0
   ```

`rdma-core/linux/build-provider.sh` then makes, in `build/provider-linux/`:

- `librdmany-rdmav<N>.so`, the plug-in that the distribution's shared
  `libibverbs` loads. `N` is the build tree's generation and must equal the
  installed providers' (step 1).
- A static set for a host that has no rdma-core installed: the stock
  examples (`ibv_devices`, `ibv_devinfo`, `ibv_uc_pingpong`,
  `ibv_rc_pingpong`, `ibv_asyncwatch`) with the provider linked in,
  `rdmany_perf`, `rdmany_devtest`, and `scenarios` (the engine's scenarios
  through the provider: "The engine's scenarios through the provider",
  below). Linker warnings about `getaddrinfo` in statically linked programs
  are expected.

No target installs the plug-in. To try it with the distribution's library
and tools (`ibverbs-utils` on Debian/Ubuntu) in one shell, give an absolute
path **without** the `-rdmav<N>.so` ending, which `libibverbs` appends
itself:

```sh
RDMAV_DRIVERS=$PWD/build/provider-linux/librdmany ibv_devices
```

An install puts the plug-in in the providers directory and a file
`rdmany.driver` containing `driver rdmany` in `/etc/libibverbs.d/`
(`packaging/README.md`).

On Linux the provider only sees the devices the kernel module registers.
Without the module loaded, `ibv_devices` lists nothing, and `RDMANY_SIM` is
ignored: the simulated cable is for the engine's own build ("A first
exchange, without hardware or root", below).

### The engine's own copy of the verbs header

`rdmany/include/infiniband/verbs.h` is the engine's own subset of
rdma-core's public header, with rdma-core's layouts. It is there so that the
engine, its tools and its tests build on a host where no rdma-core headers
are installed (and so that `make check` needs nothing but a compiler).
`make -C rdmany/engine check VERBS=system` builds against rdma-core's header
instead: the installed one (`libibverbs-dev` on Debian/Ubuntu), or a build
tree's with `CC="cc -I$R/rdma-core-build/include"`. On Linux the engine's
suite passes against rdma-core 61.0's header exactly as against the copy
(the macOS port found the two layouts identical over 281 facts). The provider
itself is always compiled against rdma-core's header.

### The engine's own library and tools

`make -C rdmany/engine` (or `make engine`) builds `librdmany-engine.a` and
`.so` (the engine with its own verbs front, for programs that load a verbs
library by name, such as JACCL with `JACCL_RDMA_LIBRARY`), `rdmany_perf`,
`rdmany_info` and `rdmany_relay`, in `build/engine/`.
`make -C rdmany/engine static` builds static tools.

## macOS

Needs: Xcode's command-line tools (clang), make, Python 3.

### The engine's suite

```sh
make -C rdmany/engine check                # against the SDK's <infiniband/verbs.h>
make -C rdmany/engine check VERBS=own      # with an SDK that has no such header
```

runs on macOS as on Linux (the scenarios that need `taskset` are skipped,
with a line).

### rdma-core's `libibverbs`, ported

```sh
python3 -I rdma-core/macos/import.py [--tarball <archive>] build/libibverbs
```

The release is named, with its SHA-256, in `rdma-core/macos/upstream.conf`;
the import script downloads that archive (or takes a local copy given with
`--tarball`), checks its checksum before reading anything, and makes a source
tree of the library in `build/libibverbs/` from it, applying
`rdma-core/macos/patches/`, adding the Darwin layer
(`rdma-core/macos/darwin/`), the stand-in headers
(`rdma-core/macos/fixup-include/`), the tests (`tests/rdma-core/macos/`), a
`config.h` and a Makefile. Then:

```sh
make -C build/libibverbs PREFIX=<prefix>               # the library and the stock examples
make -C build/libibverbs check                         # the port's own tests
sh rdma-core/macos/build-provider.sh build/libibverbs build/provider-macos
make -C build/libibverbs lib PREFIX=<prefix> PROVIDER_OBJS_EXTRA=$PWD/build/provider-macos/rdmany.o \
     PROVIDER_LDLIBS='-framework IOKit -framework CoreFoundation'
```

`make check-macos` at the top runs the macOS gate,
`rdma-core/macos/check-macos.sh` (fifteen steps, listed at its head): these
steps, the engine's suite and the glue's tests on the Mac, the provider's
tests (`tests/rdmany/sys/macos/`), upstream's ping-pongs over the simulated
cable, a lost link under the default policy, an install into its work
directory, `rdmany_perf` built against the library and run once, two
simulated cables joined into one link, and the failure policy under the
default (`tests/rdmany/verbs/policy.c` and the scenarios of a failed queue
pair); see `rdma-core/macos/README.md`.

The library is `libibverbs-rdma-anywhere.1.dylib` (it carries neither of the
system's own library names); programs find it by a run path.
`make -C build/libibverbs install PREFIX=<prefix>` (give the same `PREFIX` at
the build) installs it under `<prefix>/lib/rdma-anywhere/`, with the public
headers, the stand-in headers, the examples, an empty configuration folder
and a pkg-config file (`libibverbs-rdma-anywhere.pc`).

### The kernel extension

`phy/thunderbolt/macos/kernel/build.sh` builds the extension (0.4.2) on a
Mac with Xcode, at user level, against `AppleTBFamily.h` in the same folder:
the project's own statement of the interface of the system's Thunderbolt
family that the extension uses, published for interoperability. It holds no
text of the system vendor's, and the interface is private to the system and
may change with any system version. The build stops if the library's copy of
the interface header differs from the extension's. Its install and removal
scripts (`install.sh`, `uninstall.sh`) need root, an approval in System
Settings and a restart; its README says what each does and what the Mac's
security settings must allow.
It carries the bundle identifier `ai.maurienne.rdma-anywhere.tb`. The extension's tests run anywhere
(`make -C tests/phy/thunderbolt/macos check`, part of `make check`).

## Running

Settings are environment variables, read once (`docs/environment.md` lists
them; `docs/semantics.md` explains the user-facing ones).

### A first exchange, without hardware or root

`make check` (or `make engine`) leaves the engine's own tools in
`build/engine/`. They link the engine directly, with its own verbs front, and
do not go through `libibverbs`. They are what runs on a simulated cable at
user level on Linux. The provider, and the stock examples built with it, see
only the kernel module's devices. On macOS the ported library takes
`RDMANY_SIM` too (`rdma-core/macos/README.md`).

A simulated cable is a directory shared by two processes. Each names the
directory and its own end: `RDMANY_SIM=<directory>:<end>`. The directory is
made on first use. Its ends are 1 and 2 unless `RDMANY_SIM_GROUP` says
otherwise, and only the process that creates the directory reads it. Use a
tmpfs such as `/dev/shm`, keep the path short (under 200 characters), and
remove the directory afterwards.

`rdmany_perf` measures latency and throughput in the manner of
`ib_send_lat`/`ib_send_bw`. Without an address it is the server. With one,
it connects to the server over TCP (port 18515; `-p` to change it) to
exchange queue pair numbers, then sends over the verbs device:

```sh
rm -rf /dev/shm/cable
RDMANY_SIM=/dev/shm/cable:1 build/engine/rdmany_perf lat &
RDMANY_SIM=/dev/shm/cable:2 build/engine/rdmany_perf lat -v 127.0.0.1
wait; rm -rf /dev/shm/cable
```

The client prints one `R lat size=...` line per message size: the one-way
time (half a round trip), with `-v` checking every payload. Both processes
end with `I done` and status 0. `bw` instead of `lat` streams. The times
measure shared memory, not a cable.

`RDMANY_BACKEND` chooses what carries the frames:

| Value | What | Needs |
|---|---|---|
| `shm` (default when `RDMANY_SIM` is set) | the engine's window of stores, modelled in shared memory | `RDMANY_SIM` |
| `sim` | the cable back end over a simulated frame link: what a Thunderbolt cable runs | `RDMANY_SIM` |
| `sim-route` | routed links: several hosts on cables, relays (`RDMANY_NODE`, `RDMANY_NODES`, `rdmany_relay`) | `RDMANY_SIM` with each node's ends, `RDMANY_SIM_GROUP` |
| `sim-lanes` | one link over several lanes (`RDMANY_LANES`) | `RDMANY_SIM` |
| `tb`, `tb-route`, `tb-lanes` | real cables (`tb` is the default when `RDMANY_SIM` is not set) | the module (Linux) or the extension (macOS) |

`tests/rdmany/engine/run.sh` holds every form, including three hosts in a
triangle with `rdmany_relay` in the middle. `rdmany_info -w 2`, run on each
end, shows the two ends finding each other. `RDMANY_DEBUG=1` prints the
engine's messages on standard error.

### Trying the provider on the software cable (Linux, root, no cable)

`insmod` does not load dependencies: load the kernel's RDMA core and
Thunderbolt driver first. `tb=0` keeps the module off the host's real
controllers. On a machine with Secure Boot an unsigned module is refused
("Key was rejected by service"): sign it with an enrolled key, or use a
machine without Secure Boot.

```sh
sudo modprobe -a ib_core ib_uverbs thunderbolt
sudo insmod build/rdmany_tb/$(uname -r)/rdmany_tb.ko tb=0 soft=1
build/provider-linux/ibv_devices                    # two devices, one per end
build/provider-linux/ibv_rc_pingpong -d <first device> &
sleep 1                                             # the server must listen before the client connects
build/provider-linux/ibv_rc_pingpong -d <second device> 127.0.0.1
wait
sudo rmmod rdmany_tb                                # once no process holds a device
```

The static examples in `build/provider-linux/` carry the provider. With the
distribution's own examples, set `RDMAV_DRIVERS` as above. At trust level 0
any local user can open these devices (`SECURITY.md`).

### The engine's scenarios through the provider (Linux, root, the software cable)

The Linux gate of the provider: nineteen two-host scenarios of the engine's
suite (`tests/rdmany/engine/test_verbs.c`, unchanged) run through
the distribution's `libibverbs` and the provider over the module's software
cable, by the wrapper `tests/rdmany/verbs/scenarios.c` (its Linux section;
its Darwin section is the macOS gate's step). It needs the module loaded
with a software cable, so it is not part of `make check`:

```sh
make kmod
make provider-linux RDMA_CORE_BUILD=$R/rdma-core-build RDMA_CORE_SRC=$R/rdma-core-61.0   # builds scenarios too
sudo sh tests/rdmany/sys/linux/soft-cable.sh            # [--kept] [scenario ...]
```

The runner loads the module (`soft=1 tb=0`), refusing if it is already
loaded with real interfaces; runs each scenario in a program of its own with
the lanes torn down before it (`--kept`: then all in one program, each
adopting the lanes the previous left); checks the kernel log; unloads the
module; and ends with `SERIES PASS` or `SERIES FAIL`. Logs go to
`build/scenarios-log/`. The program itself refuses to open anything unless
`rdmany0` and `rdmany1` are the two ends of one software cable.

**Expected: all nineteen scenarios pass, `peer-restart` included** (the
fourteen two-host scenarios and five of a peer that ends or falls silent).
Over the kernel's lanes a killed peer is learnt only from the keep-alive's
silence;
the engine then takes the peer for lost and keeps the link, so the peer's
new process is served on the same context (`docs/semantics.md`, "A lost
link"). `peer-killed` and `reliable` take about 5 s more than on the
simulated cable, for that reason. On 2026-11-29 the wrapper's nineteen
scenarios passed this way (with `RDMANY_ON_LINK_LOSS=error` and
`RDMANY_TEST_BACKEND=shm`, as this runner sets them) on an Intel Thunderbolt 4
host's software cable; this runner has not yet been run on the tree as
published.

### Linux, a cable

The same without `tb=0` and `soft`: one device per cable position, which the
stock examples take with `-d`. On an AMD USB4 host router, read
`README.md` ("What does not run, or not yet") first: the maker's stated
fault, the module's rules that answer it, and what is still open there (a
cable pulled with frames pending).

### macOS, a cable

Programs linked with the ported library find the provider built in, over the
kernel extension's cables. The extension's ring mode is
`RDMANY_TB_MODE=ring` (the default is kernel-mediated); `RDMANY_DESIGNATED`
gives the IPv4 addresses that GID entries answer.

## Windows

Not started. Its places are reserved: `rdma-core/windows/`,
`rdmany/sys/windows/`, `phy/<layer>/windows/`.

## Integrations

`integrations/jaccl/` (MLX's collectives) and `integrations/llama.cpp/`
(llama.cpp's RPC) hold patches against those projects, their build scripts
and their notes; they need those projects' sources.
