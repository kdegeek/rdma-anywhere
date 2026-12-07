# MPI

MPI jobs run over `rdmany` by two roads, both with stock MPI libraries:

- **UCX.** Stock UCX 1.20.1 takes our device as any verbs device: its
  `rc_verbs` and `ud_verbs` transports run over the provider with UCX's own
  defaults (wire-up over datagrams, the RDMA Read rendezvous, RDMA Write and
  Read zero-copy, a shared receive queue). Open MPI uses it through
  `pml ucx` (two-sided) and `osc ucx` (MPI windows).
- **libfabric.** Our libfabric provider, also called `rdmany`
  (`librdmany-fi.so`, `integrations/libfabric/`), is loaded by a stock
  libfabric 2.7.0 as an external plug-in. Open MPI uses it through
  `pml cm` + `mtl ofi`, MPICH through `ch4:ofi`.

| Tried | Linux | macOS |
|---|---|---|
| UCX | 1.20.1 (release tarball), stock, no setting of ours | none (UCX has no macOS port) |
| libfabric | 2.7.0 (release tarball) with the plug-in `librdmany-fi.so` | 2.7.0 (release tarball, its `tcp`, `udp` and `rxm` providers only) with the plug-in `librdmany-fi.so` (the same file name as on Linux) |
| Open MPI | 5.0.10, one build with both UCX and libfabric, Fortran included | 5.0.10, `mtl ofi`, no UCX |
| MPICH | 5.0.2, `ch4:ofi` | 5.0.2, `ch4:ofi`, no Fortran |
| OSU micro-benchmarks | 7.5.3 | 7.5.3, with a stand-in for POSIX barriers (`osu-darwin-barrier.h`) |
| rdma-core | the distribution's `libibverbs` (61.0), with the provider of this tree | rdma-core 61.0's `libibverbs` as ported to macOS by this tree (`libibverbs-rdma-anywhere.1.dylib`), with the same provider linked in |

Where each figure below comes from is stated beside it: one Linux host over
the module's software cable (two devices joined inside the kernel module,
which compares software stacks, not a cable), two Linux hosts over a real
cable, and two Macs over a real cable through the libfabric road.

## Linux

### Before anything: locked memory

Every RDMA program pins the memory it registers, up to its locked-memory
limit (`ulimit -l`, `RLIMIT_MEMLOCK`). Many distributions give an ordinary
user 8 MiB. That is too little for MPI: UCX 1.20.1 alone posts a shared
receive queue of 4,096 buffers of 8 KiB (about 32 MiB) per process. The
symptom is the first registration failing with `ENOMEM` ("Cannot allocate
memory"): `ibv_reg_mr` in a test program, an error from UCX's memory domain,
or Open MPI and MPICH failing in `MPI_Init`. The provider then prints one
line, once per process, that begins:

```
rdmany: a region of <n> bytes could not be registered: the kernel refused to pin its pages
(Cannot allocate memory), most likely for this process's locked-memory limit (RLIMIT_MEMLOCK: ...
```

with the limit it found and the way to raise it.

Raise it for the users who run MPI, on every host, in a file of its own,
`/etc/security/limits.d/rdma.conf`:

```
<user>    -    memlock    unlimited
```

(`-` sets both the soft and the hard limit; `@<group>` in place of the user
name covers a group.)
`pam_limits` reads the file **at login**: open a new session (log out and in,
or a new `ssh` connection) and check that `ulimit -l` prints `unlimited`; a
shell that was already open keeps the old limit. `mpirun` and `mpiexec`
start remote ranks through `ssh`, which goes through PAM where `UsePAM yes`
(the default on Debian, Ubuntu and Fedora), so the remote ranks get the same
limit. For one shell, `ulimit -l unlimited` works where the hard limit
allows it. A systemd service needs `LimitMEMLOCK=infinity`; a container
`--ulimit memlock=-1`.

### Building

All of it builds as an ordinary user into a prefix of your choice;
`build.sh` beside this file runs the steps below in order
(`build.sh <sources> <prefix> [step...]`, the sources being the unpacked
release tarballs listed in it with their SHA-256). Keep `make -j8` or so.

1. **The provider and the module** (`docs/building.md`): the plug-in
   `librdmany-rdmav<N>.so` for the distribution's `libibverbs`, installed
   (`packaging/README.md`) or named per process with `RDMAV_DRIVERS=<path
   without -rdmav<N>.so>`; the module `rdmany_tb` loaded.
2. **UCX 1.20.1**, against the distribution's rdma-core headers
   (`libibverbs-dev` on Debian/Ubuntu), with its verbs transports; nothing
   else is needed:
   ```sh
   ./configure --prefix=$PREFIX/ucx --with-verbs --without-mlx5 --without-efa --without-rdmacm \
       --without-cuda --without-rocm --without-ze --without-gdrcopy --without-knem --without-xpmem \
       --without-java --without-go --disable-doxygen-doc --enable-mt
   make -j8 && make install
   ```
   UCX 1.20.1 lists `rc_verbs` on a device only when the device has shared
   receive queues, and its wire-up uses datagrams: both are in 0.2.
3. **libfabric 2.7.0** and **the plug-in** (`integrations/libfabric/README.md`):
   ```sh
   sh integrations/libfabric/fetch.sh <work>      # downloads, checks, builds libfabric 2.7.0 and fabtests under <work>
   make -C integrations/libfabric LIBFABRIC_SRC=<work>/src/libfabric-2.7.0 LIBFABRIC_BUILD=<work>/build/libfabric
   ```
   `fetch.sh` configures libfabric with its `tcp`, `udp`, `rxm`, `rxd` and
   `shm` providers only (`--enable-only`) and installs it in
   `<work>/install`: that is the libfabric to give Open MPI and MPICH below
   (`$PREFIX/libfabric` stands for it).
   The plug-in lands in `build/libfabric-provider/librdmany-fi.so`; programs
   find it with `FI_PROVIDER_PATH=<that directory>` and keep to it with
   `FI_PROVIDER=rdmany`. It must be loaded by a libfabric at least as new as
   the one it was built against. libfabric's own `verbs` provider takes only
   InfiniBand and iWARP devices, so it never takes ours: the plug-in is the
   way. Below, `$PREFIX/libfabric-provider` stands for the plug-in's
   directory.
4. **Open MPI 5.0.10**, one build for both roads, with its Fortran bindings:
   ```sh
   ./configure --prefix=$PREFIX/ompi --with-ucx=$PREFIX/ucx --with-ofi=$PREFIX/libfabric \
       --enable-mpi-fortran=all --with-pmix=internal --with-prrte=internal \
       --with-hwloc=internal --with-libevent=internal --disable-oshmem --without-cuda --without-rocm \
       --disable-opencl --disable-rsmi --disable-gl --disable-nvml --disable-levelzero --disable-libxml2
   make -j8 && make install
   ```
   The last line keeps the internal hwloc's GPU and OpenCL probes out (with
   `--without-rocm` alone it tries to build an OpenCL plug-in and fails).
   Build Open MPI against the UCX it will run with. An Open MPI configured
   against a newer UCX and run on 1.20.1 prints "UCP API version is
   incompatible" at start, and is not supported.
5. **MPICH 5.0.2**, `ch4:ofi`:
   ```sh
   ./configure --prefix=$PREFIX/mpich --with-device=ch4:ofi --with-libfabric=$PREFIX/libfabric \
       --with-pm=hydra --disable-fortran
   make -j8 && make install
   ```
6. **OSU micro-benchmarks 7.5.3**, once per MPI, with that MPI's compiler
   wrappers (for Open MPI; MPICH's are in `$PREFIX/mpich/bin`):
   ```sh
   ./configure --prefix=$PREFIX/osu-ompi CC=$PREFIX/ompi/bin/mpicc CXX=$PREFIX/ompi/bin/mpicxx
   make -j8 && make install
   ```

### Running between two hosts

Two Linux hosts ran the OSU tests this way (results below), with the
MPI stacks installed at different paths on each host and a small wrapper per
host. The lines below assume the same paths on both hosts, the usual
arrangement; in this exact form they have not been run. Two things the bench
met:

- Open MPI's `mpirun` gives the remote host's daemon its own install prefix
  (with `--noprefix` too): install Open MPI at the same path on every host.
- MPICH's launcher hands each rank the launching host's whole environment,
  `HOME` included: a per-host wrapper must not build paths from `$HOME`.

What a job between two hosts needs:

- **An IP path between the hosts**, besides the cable, for the launchers
  (`ssh`, then PRRTE's or Hydra's own TCP) and for the libfabric provider's
  connection set-up (a TCP connection per pair of endpoints). The data goes
  over the cable; prefer a wired network for this path, since a lossy one
  (Wi-Fi) can make the launcher's connections time out.
- **The same paths on both hosts** (prefix, programs, working directory), or
  the launcher's usual ways around it.
- **Locked memory unlimited** on both (above).
- **Which device**: the module registers one device per cable position
  (`ibv_devices` lists them), named by where the cable sits: `rdmany<n>`
  for the lowest-numbered USB4 port of a host interface, `rdmany<n>_<adapter>`
  for its other ports, n being the host interface's place in PCI order among
  those the stock `thunderbolt` driver matches at the module's load (`rdmany0`,
  `rdmany1`, ... on hosts with one port per host interface; a name never
  depends on which cable was plugged first). Each rank must name
  the device of the cable that joins it to the other host:
  `UCX_NET_DEVICES=<device>:1` for UCX, `FI_RDMANY_DEVICES=<device>` for the
  libfabric provider. `rank-env.sh` beside this file sets both from the
  rank's index. In the run lines below, `$DEV_A` and `$DEV_B` are each
  host's name from `ibv_devices` on that host; `rdmany0` on both is only the
  common case.
- **The libfabric provider's set-up address.** Its endpoints listen on the
  device's designated address: an IPv4 address of this host, written once
  per module load by root (`echo "1 <IPv4 of this host>" >
  /sys/class/infiniband/<device>/designated`), which must be an address of a
  local interface the other host can reach. Without one, set
  `FI_RDMANY_ADDR=<IPv4 of this host>` per host (`rank-env.sh --fi-addrs`).
- **One rank per host on the cable.** A device serves one process at a
  time: a second process on the same end is refused at its first connection
  (`EBUSY`). The libfabric provider also refuses a peer on the same device,
  so ranks on one host must use the MPI's own shared memory between them
  (MPICH does by default; Open MPI's `mtl ofi` has none: one rank per host).

```sh
# Open MPI over stock UCX (pml ucx); rank 0 on node1, rank 1 on node2
mpirun -np 2 -H node1,node2 --map-by node --mca pml ucx \
    ./rank-env.sh --devices $DEV_A,$DEV_B ./osu_latency

# Open MPI over the libfabric provider (pml cm + mtl ofi)
mpirun -np 2 -H node1,node2 --map-by node \
    --mca pml cm --mca mtl ofi --mca mtl_ofi_provider_include rdmany --mca osc rdma \
    -x FI_PROVIDER_PATH=$PREFIX/libfabric-provider -x FI_PROVIDER=rdmany \
    ./rank-env.sh --devices $DEV_A,$DEV_B --fi-addrs <node1 IPv4>,<node2 IPv4> ./osu_latency

# MPICH over the libfabric provider (ch4:ofi)
mpiexec -n 2 -hosts node1,node2 -ppn 1 \
    -genv MPIR_CVAR_CH4_OFI_ENABLE_RMA 0 -genv MPIR_CVAR_CH4_OFI_ENABLE_ATOMICS 0 \
    -genv MPIR_CVAR_CH4_OFI_RNDV_PROTOCOL pipeline \
    -genv FI_PROVIDER_PATH $PREFIX/libfabric-provider -genv FI_PROVIDER rdmany \
    ./rank-env.sh --devices $DEV_A,$DEV_B --fi-addrs <node1 IPv4>,<node2 IPv4> ./osu_latency
```

- `--mca pml ucx` is Open MPI's own gate: its `pml ucx` ranks a device whose
  name does not start with `mlx` below `ob1`, so it must be asked for (or
  `opal_common_ucx_devices` set in `openmpi-mca-params.conf`). Nothing else
  of UCX needs setting.
- The three MPICH settings keep RMA, atomics and the rendezvous by RDMA
  Read off the libfabric provider, which offers two-sided messages only in
  0.2 (MPI windows then run over MPICH's active messages). Open MPI's
  `osc rdma` does the same over send-capable transports.
- Without the provider installed, add `-x RDMAV_DRIVERS=...` (Open MPI) or
  `-genv RDMAV_DRIVERS ...` (MPICH).

### Running on one host, over the software cable (what ran)

The module's software cable gives two devices on one host, joined inside
the module (`docs/building.md`, `insmod ... soft=1`). Both ranks then share
the host, so shared memory must be kept out of the data path, which takes
three settings that a two-host run does not need: `UCX_TLS=^shm`, and for
Open MPI `--mca btl self --mca coll ^sm,han`; MPICH needs
`MPIR_CVAR_NOLOCAL=1`, and the libfabric provider's listener uses
`FI_RDMANY_ADDR=127.0.0.1`.

```sh
D=rdmanys0,rdmanys1        # the software cable's two ends (ibv_devices)
# stock UCX 1.20.1, Open MPI pml ucx (MPI windows: add --mca osc ucx)
mpirun -np 2 --mca pml ucx --mca btl self --mca coll ^sm,han -x UCX_TLS=^shm \
    ./rank-env.sh --devices $D ./osu_latency -m 0:4194304
# libfabric provider, Open MPI pml cm + mtl ofi
mpirun -np 2 --mca pml cm --mca mtl ofi --mca mtl_ofi_provider_include rdmany --mca osc rdma \
    --mca btl self,tcp --mca coll ^sm,han -x FI_PROVIDER_PATH=$PREFIX/libfabric-provider -x FI_PROVIDER=rdmany \
    ./rank-env.sh --devices $D --fi-addrs 127.0.0.1,127.0.0.1 ./osu_latency -m 0:4194304
# libfabric provider, MPICH ch4:ofi
mpiexec -n 2 -hosts localhost -genv MPIR_CVAR_NOLOCAL 1 -genv MPIR_CVAR_CH4_OFI_ENABLE_RMA 0 \
    -genv MPIR_CVAR_CH4_OFI_ENABLE_ATOMICS 0 -genv MPIR_CVAR_CH4_OFI_RNDV_PROTOCOL pipeline \
    -genv FI_PROVIDER_PATH $PREFIX/libfabric-provider -genv FI_PROVIDER rdmany \
    ./rank-env.sh --devices $D --fi-addrs 127.0.0.1,127.0.0.1 ./osu_latency -m 0:4194304
```

How each run was checked: the MPI reported the transport it chose (UCX's
protocol tables with `UCX_PROTO_INFO=y` named `rc_verbs` on the two ends;
Open MPI's verbose selection named `mtl:ofi:provider: rdmany` in both ranks;
MPICH's `MPIR_CVAR_DEBUG_SUMMARY=1` named the provider), and frames moved on
both ends of the cable.

## macOS

**Status.** `build-mpi-macos.sh` built all of the below, end to end, on
two Mac mini M1 on 2026-12-01, against the verbs library of the 0.2 release
candidate; the OSU runs of the results ran from that build with the lines
below, launched by hand (below). `MPICH_YIELD=nothing` was run in that form
on both Mac minis on 2026-12-01 (steps libfabric, plugin, mpich, osu; exit 0).
The `fabtests` step has not been run in that form yet.

Two Macs ran the OSU tests over a cable between them, through the
libfabric road only: UCX has no macOS port.

### What differs from Linux

- **The verbs library** is rdma-core's own `libibverbs` as ported by this
  tree, `libibverbs-rdma-anywhere.1.dylib`, with the provider linked in
  (`rdma-core/macos/README.md`). The libfabric plug-in opens it with
  `dlopen`; give it the library's full path in `FI_RDMANY_VERBS_LIB`, since
  the plug-in's default is the bare file name, which the loader finds only on
  its default search path.
- **The cable** needs this tree's kernel extension on both Macs
  (`phy/thunderbolt/macos/kernel/README.md`). Its two modes, `RDMANY_TB_MODE`:
  kernel-mediated (the default) and `ring`, where the process drives the
  controller's rings itself.
- **No locked-memory step.** On a Mac the provider pins nothing at
  registration; `RLIMIT_MEMLOCK` is not consulted.
- **The set-up address** needs no root: `FI_RDMANY_ADDR` (`rank-env.sh
  --fi-addrs`), or `RDMANY_DESIGNATED=<device>=<IPv4 of this Mac>` in each
  rank's environment, which writes the address into the device's GIDs and
  which the plug-in takes as the device's designated address.
- **The open-file limit.** macOS gives a process 256 descriptors by default;
  `rank-env.sh` raises the soft limit to 4096, as every measured run had.
- **The firewall.** The launchers and the plug-in's set-up accept TCP
  connections on the IP path between the Macs: if the macOS firewall is on,
  it must let those programs accept them (it was off on the Macs measured).
- **One rank per Mac on the cable**, as on Linux (Open MPI's `mtl ofi` has no
  shared memory of its own; ranks on one Mac would need the MPI's shared
  memory between them). Two ranks on one Mac, each on its own end of a cable
  between two of its ports: "Two ranks on one Mac, one device each", below.

### Building on macOS

Needs:

- Xcode's command-line tools (clang, make, perl), Python 3, curl, git. No
  Homebrew, no autotools: the release tarballs carry their `configure`.
- rdma-core's `libibverbs` as ported by this tree, built with the provider
  linked in (`rdma-core/macos/README.md`, "Building"): the tree that
  `rdma-core/macos/import.py` makes, `<tree>` below.
- Only for Open MPI's Fortran bindings (`FORTRAN=yes`): a Fortran compiler.
  macOS has none; conda-forge's gfortran, installed at user level with
  Miniforge, is one way (`conda create -n mpi fortran-compiler`, then
  `conda activate mpi`). With a conda environment active,
  `build-mpi-macos.sh` drops the default compiler flags its activation
  exports (`CFLAGS`, `FFLAGS`, `LDFLAGS`, ...), so that each package chooses
  its own.

`build-mpi-macos.sh` beside this file runs the steps, as an ordinary user, into
a prefix of your choice: `build-mpi-macos.sh <sources> <prefix> [step...]`,
`<sources>` holding the release tarballs unpacked (its head lists each with its
address and SHA-256).

```sh
# libfabric 2.7.0, the plug-in, MPICH and Open MPI (no Fortran), OSU for both
VERBS_TREE=<tree> sh integrations/mpi/build-mpi-macos.sh <sources> $PREFIX
# fabtests 2.7.0 too (it adds two headers its release tarball lacks on macOS)
sh integrations/mpi/build-mpi-macos.sh <sources> $PREFIX fabtests
# Open MPI with its Fortran bindings instead (in the conda environment above)
FORTRAN=yes sh integrations/mpi/build-mpi-macos.sh <sources> $PREFIX ompi
```

What lands where: libfabric (with fabtests) in `$PREFIX/libfabric`, the
plug-in in `$PREFIX/libfabric-provider/librdmany-fi.so`, MPICH in
`$PREFIX/mpich`, Open MPI in `$PREFIX/ompi`, OSU in `$PREFIX/osu-mpich` and
`$PREFIX/osu-ompi`. Each step logs to `$PREFIX/build/<step>/`.

- libfabric is configured with its `tcp`, `udp` and `rxm` providers only
  (`--enable-only`); the plug-in is built against its source and build trees
  and against the ported library's headers (`VERBS_TREE`).
- MPICH: `--with-device=ch4:ofi --with-pm=hydra --disable-fortran`.
  `MPICH_YIELD=nothing` builds it with `--enable-yield=nothing`, which keeps
  its progress loop from calling `sched_yield()` at every turn: that halves
  its small-message latency in kernel-mediated mode (Limits, below). With
  it, `osu_latency` at 8 B read 6.63 µs against 14.01 µs for the default build
  between two Mac mini M1 (2026-12-01). A waiting rank then keeps its core:
  beside eight busy threads of its own, they lose 11 to 13 %.
- Open MPI: `--with-ofi --without-ucx`, PMIx, PRRTE, hwloc and libevent
  internal, no OpenSHMEM; `FORTRAN=yes` adds `--enable-mpi-fortran=all` with
  the `gfortran` and `clang` first on `PATH`.
- OSU: macOS has no POSIX barriers, which `osu_latency_mt` uses;
  `osu-darwin-barrier.h` stands for them, forced into OSU's build.

**MPICH without its yield (optional).** MPICH can be built with
`--enable-yield=nothing` added to its configure line. Built so,
small-message latency in kernel-mediated mode halves, ring mode gains a
little, and bandwidth is unchanged; but a rank waiting in MPI then takes
about one core's share from threads that are computing beside it. Use it
when small-message latency matters and cores are to spare. The recipe's
own commands keep MPICH's default build.

Measured between two M1 Mac minis over one cable, MPICH 5.0.2 `ch4:ofi`
over this project's libfabric provider, the two builds alternated in one
session (three rounds, 2026-12-01; one rank per Mac, OSU 7.5.3, the
kernel extension and the library of this release's development line; the
link read its normal latency before and after, 2.8 µs one way at 8 B in
ring mode). `osu_latency` one way, `osu_allreduce` per call; where a range
is given, it spans the three rounds:

| | default build | `--enable-yield=nothing` |
|---|---|---|
| `osu_latency`, kernel-mediated, 8 B | 14.1 µs | 6.8 µs |
| `osu_latency`, kernel-mediated, 4 KiB | 16.6 µs | 9.0 µs |
| `osu_latency`, ring mode, 8 B | 3.9 to 4.1 µs | 3.9 µs |
| `osu_latency`, ring mode, 4 KiB | 5.3 to 5.5 µs | 5.1 µs |
| `osu_allreduce`, kernel-mediated, 8 B | 20.0 µs | 10.0 µs |
| `osu_allreduce`, ring mode, 8 B | 5.4 µs | 4.7 µs |
| `osu_bw`, 4 MiB (both modes) | unchanged | unchanged |
| a rank waiting in `MPI_Recv` beside 8 busy threads of its own | 0.09 of a core; the threads at full rate | 0.9 of a core; the threads 11 to 13 % slower |

With nothing else to run, a waiting rank takes a whole core in both builds:
MPICH polls. Open MPI was not measured this way. The default build was
re-verified on the 0.2.0 release head (2026-12-06/07: 10.13 µs kmed / 4.12 µs
ring at 8 B; 4,735 MB/s ring at 4 MiB; 7,435 MB/s over two auto-joined cables).

### Running between two Macs

What the Linux part says of two hosts holds here too: an IP path between
the Macs besides the cable, for the launchers and the plug-in's set-up (the
measurements used a direct wired 1 Gb/s Ethernet link); the same paths on
both Macs (the two Macs' home folders may differ, and MPICH hands each rank
the launching Mac's `HOME`: nothing that differs per Mac may be found
through `$HOME`; a wrapper finds its own files from its own location); one
device per cable, named per rank with `rank-env.sh
--devices`. On a Mac the device is the name `ibv_devices` shows for the
cable: `rdma_en<X>`, after the Thunderbolt port the cable is plugged into
(`rdma_en3` on the first Mac and `rdma_en2` on the second below; the two
ends of one cable may differ), or `rdmany<N>` where the port has no network
interface; `RDMANY_DEVICE_NAMES=position` gives every device its older name,
`rdmany<N>` (`rdma-core/macos/README.md`, "Devices").
On a Mac the position form numbers the cables in the order of their keys,
and a cable's key changes when either Mac restarts: with two cables,
`rdmany0` and `rdmany1` may swap at a restart; with one cable the name is
always `rdmany0`. Take the name from the device listing (`ibv_devices`) at
each run.

The measured runs were launched by hand, without ssh between the Macs
(MPICH's `-launcher manual`; Open MPI with PRRTE's ssh agent replaced by a
script that printed the daemon's command, which was then run on the other
Mac). The lines below are the ordinary form, with ssh between the Macs;
in this exact form they have not been run. `mac1` and `mac2` are the two
Macs (192.0.2.1 and 192.0.2.2 on the IP path), `<if>` the interface of that
path, `V` the library:

```sh
V=<tree>/build/lib/libibverbs-rdma-anywhere.1.dylib

# MPICH over the libfabric provider (ch4:ofi), ring mode
mpiexec -n 2 -hosts mac1,mac2 -ppn 1 -iface <if> \
    -genv MPIR_CVAR_CH4_OFI_ENABLE_RMA 0 -genv MPIR_CVAR_CH4_OFI_ENABLE_ATOMICS 0 \
    -genv MPIR_CVAR_CH4_OFI_RNDV_PROTOCOL pipeline \
    -genv FI_PROVIDER_PATH $PREFIX/libfabric-provider -genv FI_PROVIDER rdmany -genv FI_RDMANY_VERBS_LIB $V \
    -genv RDMANY_TB_MODE ring -genv RDMANY_TB_HOP 10 -genv RDMANY_TB_PEER_HOP 10 \
    ./rank-env.sh --devices rdma_en3,rdma_en2 --fi-addrs 192.0.2.1,192.0.2.2 \
    $PREFIX/osu-mpich/libexec/osu-micro-benchmarks/mpi/pt2pt/osu_latency

# Open MPI over the libfabric provider (pml cm + mtl ofi), ring mode
mpirun -np 2 -H mac1,mac2 --map-by node --prtemca prte_if_include <if> \
    --mca pml cm --mca mtl ofi --mca mtl_ofi_provider_include rdmany \
    --mca btl self,tcp --mca btl_tcp_if_include <if> \
    -x FI_PROVIDER_PATH=$PREFIX/libfabric-provider -x FI_PROVIDER=rdmany -x FI_RDMANY_VERBS_LIB=$V \
    -x RDMANY_TB_MODE=ring -x RDMANY_TB_HOP=10 -x RDMANY_TB_PEER_HOP=10 \
    ./rank-env.sh --devices rdma_en3,rdma_en2 --fi-addrs 192.0.2.1,192.0.2.2 \
    $PREFIX/osu-ompi/libexec/osu-micro-benchmarks/mpi/pt2pt/osu_latency
```

- **Kernel-mediated mode**: leave out `RDMANY_TB_MODE`.
- `RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10` put both ends on one lane at the
  same hop, as in every measured run.
- The three MPICH settings are those of the Linux part, for the same reason.
- The runs used `--fi-addrs` as written. `RDMANY_DESIGNATED=<device>=<its
  Mac's address>` in each rank's environment gives the plug-in the same
  address.
- **Two cables between the same two Macs** make one link when both ends
  name both devices: add `RDMANY_JOIN_DEVICES=<device>,<device>` to each
  rank's environment, each Mac with its own two device names, and keep
  naming one of them per rank. Each process then prints a line
  `rdmany: joined ...` naming both. A Mac's data then takes one lane on each
  cable. Not run with this build yet.
- **fabtests** run the same way, without MPI (the provider's list is that of
  `integrations/libfabric/tests/run-sim.sh`; not run with this build yet):

  ```sh
  F="FI_PROVIDER_PATH=$PREFIX/libfabric-provider FI_PROVIDER=rdmany FI_RDMANY_VERBS_LIB=$V"
  env $F FI_RDMANY_DEVICES=rdma_en3 FI_RDMANY_ADDR=192.0.2.1 $PREFIX/libfabric/bin/fi_rdm_tagged_pingpong -p rdmany -v            # mac1
  env $F FI_RDMANY_DEVICES=rdma_en2 FI_RDMANY_ADDR=192.0.2.2 $PREFIX/libfabric/bin/fi_rdm_tagged_pingpong -p rdmany -v 192.0.2.1  # mac2
  ```

### Two ranks on one Mac, one device each

A cable between two Thunderbolt ports of one Mac gives two devices, one per
port (`rdma_en1` and `rdma_en2` below, as `ibv_devices` names them). Two
ranks on that Mac, each on one of them, talk over the cable through the
libfabric road, with no other network than the loopback address: the
launcher starts both ranks itself (MPICH's `-launcher fork`, a local
`mpirun`), the plug-in's set-up uses `127.0.0.1` (`--fi-addrs`), and shared
memory is kept out of the data path as on Linux's software cable (MPICH:
`MPIR_CVAR_NOLOCAL=1`; Open MPI: `--mca btl self,tcp --mca coll ^sm,han`).
When Apple's RDMA carries the cable (not in the release's plain build — comes
in an update; requires a Mac library built with `RDMANY_APPLE_LINK=1`) on a Mac
where an extension of ours is loaded too, add `RDMANY_MAC_LINK=apple` to each
rank's environment (the release's plain build refuses `auto` and `apple`).

```sh
V=<tree>/build/lib/libibverbs-rdma-anywhere.1.dylib

# MPICH over the libfabric provider (ch4:ofi)
mpiexec -n 2 -launcher fork \
    -genv MPIR_CVAR_NOLOCAL 1 -genv MPIR_CVAR_CH4_OFI_ENABLE_RMA 0 -genv MPIR_CVAR_CH4_OFI_ENABLE_ATOMICS 0 \
    -genv MPIR_CVAR_CH4_OFI_RNDV_PROTOCOL pipeline \
    -genv FI_PROVIDER_PATH $PREFIX/libfabric-provider -genv FI_PROVIDER rdmany -genv FI_RDMANY_VERBS_LIB $V \
    ./rank-env.sh --devices rdma_en1,rdma_en2 --fi-addrs 127.0.0.1,127.0.0.1 \
    $PREFIX/osu-mpich/libexec/osu-micro-benchmarks/mpi/pt2pt/osu_latency

# Open MPI over the libfabric provider (pml cm + mtl ofi)
mpirun -np 2 --mca pml cm --mca mtl ofi --mca mtl_ofi_provider_include rdmany \
    --mca btl self,tcp --mca coll ^sm,han \
    -x FI_PROVIDER_PATH=$PREFIX/libfabric-provider -x FI_PROVIDER=rdmany -x FI_RDMANY_VERBS_LIB=$V \
    ./rank-env.sh --devices rdma_en1,rdma_en2 --fi-addrs 127.0.0.1,127.0.0.1 \
    $PREFIX/osu-ompi/libexec/osu-micro-benchmarks/mpi/pt2pt/osu_latency
```

- The two devices have the same GID 0, the host's; the plug-in names the
  other rank's device by its GID 1 by itself
  (`integrations/libfabric/README.md`).
- The same form runs with no hardware on the simulated cable: add
  `RDMANY_SIM=<folder>:1,2 RDMANY_SIM_GROUP=1,2` to every rank's
  environment (each rank's process holds both ends) and give
  `--devices rdmany0,rdmany1`.
- What ran, on 2026-12-01, with the plug-in before set-up version 2 and
  `FI_RDMANY_GID_INDEX=1` in every rank, which that plug-in needed: both
  lines on one Mac with a cable between two of its ports carried by Apple's
  RDMA (`RDMANY_MAC_LINK=apple`), `osu_latency` and `osu_bw` up to 4 MiB
  and `osu_allreduce` up to 1 MiB; in the simulated form, both lines with
  OSU's latency, bandwidth, bidirectional bandwidth and allreduce up to
  4 MiB. This plug-in, with no setting, on that cable: both lines passed
  `osu_latency` and `osu_bw` (MPICH 4.34 µs at 1 byte and 5,121 MB/s at
  4 MiB; Open MPI 4.13 µs at 1 byte and 5,174 MB/s at 4 MiB), and
  fabtests passed there and on two devices that share GID 0 on the
  engine's simulated cable, on Linux and on a Mac.

## Results (release candidate)

Each figure says where it ran: the two Linux hosts' were measured on
2026-11-30, the Macs' on 2026-12-01. OSU 7.5.3 with its default iterations;
latency is one way.

The Linux machines:

- **the desktop:** AMD Ryzen AI Max+ 395 (16 cores, 32 threads), its USB4 host
  routers, Linux 7.0;
- **the laptop:** Intel Core Ultra 7 155U (14 CPUs), Intel Thunderbolt 4
  controller, Debian 13, Linux 6.12.

Both built the versions of every MPI piece that `build.sh` builds, with the
same transports: UCX 1.20.1, libfabric 2.7.0 with the plug-in, Open MPI
5.0.10, MPICH 5.0.2, OSU 7.5.3.

### One host, the software cable (the desktop)

Both ranks on the desktop, over the module's software cable (two devices
joined inside the kernel module). These figures compare software stacks, not
a cable.

| OSU | UCX 1.20.1, Open MPI `pml ucx` | libfabric `rdmany`, Open MPI `mtl ofi` | libfabric `rdmany`, MPICH `ch4:ofi` |
|---|---|---|---|
| `osu_latency` 8 B | 3.13 µs | 3.68 µs | 3.77 µs |
| `osu_latency` 4 KiB | 3.71 µs | 4.32 µs | 4.32 µs |
| `osu_latency` 1 MiB | 73.5 µs | 116 µs | 123 µs |
| `osu_bw` 1 MiB | 18,620 MB/s | 11,700 MB/s | 10,193 MB/s |
| `osu_bw` 4 MiB | 18,820 MB/s | 11,907 MB/s | 10,086 MB/s |
| `osu_bibw` 4 MiB | 15,543 MB/s | 9,137 MB/s | 7,622 MB/s |
| `osu_allreduce` 8 B | 4.33 µs | 6.31 µs | 6.35 µs |
| `osu_allreduce` 1 MiB | 190 µs | 228 µs | 259 µs |
| load average | 3.2 | 2.9 | 2.9 |

MPI windows over stock UCX (`osc ucx`, which uses the device's RDMA Write and
Read): `osu_put_latency` 8 B 2.85 µs, `osu_get_latency` 8 B 2.95 µs.

Stock UCX, every rank sending itself 8 B to 16 MiB with every byte checked:
all correct, and `MPI_Finalize` took 0.065 s on both ranks.

### Two hosts over a real cable (the desktop and the laptop)

One rank per host, the desktop's rank on its USB4 router, the laptop's on its
Thunderbolt 4 controller, one direct cable, **one lane** (the desktop's router
served only its first ring pair toward the laptop: a fault under
investigation). The launcher, MPI's process management and the libfabric
provider's set-up ran over the hosts' shared IP network.

| OSU | libfabric `rdmany`, Open MPI `mtl ofi` | libfabric `rdmany`, MPICH `ch4:ofi` | UCX 1.20.1, Open MPI `pml ucx` |
|---|---|---|---|
| `osu_latency` 8 B | 5.08 µs | 5.52 µs | 5.13 µs |
| `osu_latency` 4 KiB | 8.28 µs | 9.21 µs | 8.94 µs |
| `osu_latency` 1 MiB | 696 µs | 688 µs | 733 µs |
| `osu_bw` 4 MiB | 1,174 MB/s | 1,180 MB/s | 1,073 MB/s |
| `osu_bibw` 4 MiB | 2,058 MB/s | 2,046 MB/s | 2,367 MB/s |
| `osu_allreduce` 8 B | 5.44 µs | 7.35 µs | 5.46 µs |

Load average at the series' start: 2.4 on the desktop, 1.6 on the laptop.

On one lane the throughput depends on which end sends. Measured with the
provider's own benchmark, `rdmany_perf` (one queue pair, 16 messages in
flight, 1 MiB messages): the desktop sending to the laptop 1,172 MB/s, the
laptop sending to the desktop 2,669 MB/s. In `osu_bw` the desktop's rank
sends, hence its figure; `osu_bibw` adds the two directions.

### Two Macs over a real cable

Verified on the 0.2.0 release head (2026-12-06/07, two Mac mini M1, extension 0.4.5/`0.2.0`): single-cable MPICH read 10.13 µs (8 B) / 2,887 MB/s (4 MiB) in kernel-mediated mode and 4.12 µs (8 B) / 4,735 MB/s (4 MiB) in ring mode (R2 on); two auto-joined cables in ring mode read 3.95 µs (8 B) / 7,435 MB/s (4 MiB) with R2 off by default (4,694 MB/s with R2 forced on).

UCX has no macOS port, so this is the libfabric road, with MPICH and with
Open MPI.

The machines: **two Mac mini M1** (Apple M1, 4 performance and 4 efficiency
cores), with 16 and 8 GiB of memory, macOS 26.3, each with its own
Thunderbolt host routers.

**OSU, one cable, the 0.2 release candidate (2026-12-01).** The MPI
stacks as `build-mpi-macos.sh` builds them with its defaults (MPICH without
`MPICH_YIELD`, Open MPI without Fortran), run with the macOS part's lines.
Latency one way, µs; bandwidth MB/s; one run each:

| OSU | MPICH `ch4:ofi`, ring | MPICH, kernel-mediated | Open MPI `mtl ofi`, ring | Open MPI `mtl ofi`, kernel-mediated |
|---|---|---|---|---|
| `osu_latency` 8 B | 4.18 | 14.13 | **3.87** | 6.65 |
| `osu_latency` 1 KiB | 4.20 | 14.71 | 3.93 | 7.30 |
| `osu_latency` 4 KiB | 5.35 | 16.55 | 5.09 | 8.78 |
| `osu_latency` 64 KiB | 23.54 | 42.71 | 23.56 | 31.34 |
| `osu_latency` 1 MiB | 235.2 | 321.1 | 234.9 | 321.7 |
| `osu_latency` 4 MiB | 899.9 | 1,204 | 899.2 | 1,216 |
| `osu_bw` 64 KiB | 4,631 | 2,919 | 4,637 | 2,914 |
| `osu_bw` 1 MiB | 4,727 | 3,643 | 4,727 | 3,677 |
| `osu_bw` 4 MiB | **4,736** | 3,697 | **4,736** | 3,729 |

4,736 MB/s is 37.9 Gb/s of payload on a 40 Gb/s link. MPICH's
kernel-mediated latency is its own `sched_yield()` ("MPICH without its
yield", above).

What such a run prints, MPICH in ring mode (the first Mac's end; OSU's
header, then the rows; the runs named the device `rdmany0` at both ends,
not the default names shown in the command):

```
$ mpiexec -n 2 -hosts mac1,mac2 -ppn 1 ... ./rank-env.sh --devices rdma_en3,rdma_en2 \
      --fi-addrs 192.0.2.1,192.0.2.2 $PREFIX/osu-mpich/libexec/osu-micro-benchmarks/mpi/pt2pt/osu_latency
# OSU MPI Latency Test v7.5.3
# Datatype: MPI_CHAR.
# Size       Avg Latency(us)
...
8                       4.18
...
4096                    5.35
...
$ mpiexec ... $PREFIX/osu-mpich/libexec/osu-micro-benchmarks/mpi/pt2pt/osu_bw
# OSU MPI Bandwidth Test v7.5.3
# Datatype: MPI_CHAR.
# Size      Bandwidth (MB/s)
...
4194304              4736.03
```

Conditions of these rows:

- one direct Thunderbolt cable, link at 40 Gb/s, one lane
  (`RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10`); the device `rdmany0` at both
  ends (the position names, which that library gave by default);
- the kernel extension 0.4.3 on both Macs; the verbs library and the
  libfabric plug-in of the 0.2 release candidate, built by
  `build-mpi-macos.sh` with Apple clang;
- the launches by hand, as described in the macOS part: MPICH with
  `-launcher manual`, Open MPI with a launch agent that printed PRRTE's
  daemon command for the other Mac; each rank through `rank-env.sh
  --devices --fi-addrs` and a three-line wrapper of each Mac that set
  `FI_PROVIDER_PATH` and `FI_RDMANY_VERBS_LIB` (the two Macs' home folders
  differ);
- the launchers, MPI's process management and the plug-in's set-up over a
  direct wired 1 Gb/s Ethernet link;
- the failure policy left at its default for Open MPI's ranks; MPICH's ranks
  inherited `RDMANY_ON_LINK_LOSS=abort` from the launching shell;
- OSU 7.5.3 with its default sizes and iterations; one run each; nothing
  else running on either Mac; 2026-12-01, 01:18 to 01:20 UTC; before and
  after each run the cable's lanes stopped with nothing pending, and no
  process left.

## Ending a job

With MPICH, a message sent to a rank that has already called `MPI_Finalize`
is not delivered. With nothing set, the queue pair goes to the error state
and its requests complete with errors (two lines say so: "…its peer closed
in order … before it took a send …, and the process goes on"). MPICH,
already finalizing, reports nothing, and the job ends with status 0. With
`RDMANY_ON_LINK_LOSS=abort` set, the sender stops instead (status 134 on
Linux, 74 on macOS). Such a program is erroneous by the MPI standard: a send
must be received before its peer finalizes. Open MPI's `MPI_Finalize` waits
for every rank and hides the case, and a transport that buffers small
messages may drop it without a word. A program ported from another transport
may do this unnoticed.

## Limits in 0.2

- **Two-sided only through libfabric.** The libfabric provider offers RDM
  messages and tagged messages (`FI_MSG`, `FI_TAGGED`), not `FI_RMA` or
  `FI_ATOMIC`: MPI windows over it run in the MPI's software (above).
  Through UCX, MPI windows use the device's RDMA Write and Read (`osc ucx`);
  UCX picks its own software atomics on verbs devices.
- **Failed queue pairs under the libfabric provider**: the plug-in marks its
  queue pairs as reading their completion statuses, so with nothing set a
  lost or departed peer gives error completions and the process goes on; an
  explicit `RDMANY_ON_LINK_LOSS` holds for them too. With a verbs provider
  that lacks `rdmanydv_qp_reads_status`, the plug-in prints one line per
  process and the default stop applies.
- **One rank per host per cable** (above).
- **UCX opens every RDMA device of the host** while it starts (its memory
  domains, with a probe queue pair that is never connected), whatever
  `UCX_NET_DEVICES` says; `ucx_info -d` even makes interfaces on all of
  them. Harmless, but visible in the module's log.
- **The first datagrams of a process wait for the link** (about 40 ms while
  the cable's path comes up); UCX's wire-up resends cover it.
- **macOS: MPICH yields in kernel-mediated mode.** MPICH 5.0.2's progress
  loop calls `sched_yield()` at every turn, which on a Mac in
  kernel-mediated mode about doubles its small-message latency (14.1 µs at
  8 B, against 6.7 µs for Open MPI on the same cable). Ring mode and Open
  MPI are not affected. The remedy is MPICH configured with
  `--enable-yield=nothing` (`MPICH_YIELD=nothing` for `build-mpi-macos.sh`),
  run on two Mac mini M1: 6.63 µs at 8 B.
- **macOS: two joined cables in kernel-mediated mode** were slower than one
  cable in an earlier measurement, with the library before the release
  candidate. Join cables in ring mode.
- **macOS: ring mode and signals.** A process in ring mode must end by
  itself: no kill, stop signal or debugger while it runs
  (`rdma-core/macos/README.md`). MPI launchers signal the remaining ranks
  when one rank of a job fails; what that leaves on a Mac in ring mode has
  not been tried. Run new jobs in kernel-mediated mode first.
- **macOS: launched by hand.** The Mac runs used manual launches (no ssh
  between the Macs) and a wrapper per Mac for its paths; the ordinary ssh
  form of the macOS part's lines has not been run.

## WRF, a validation workload (optional)

WRF, a large weather model, is the application we used to validate MPI over
`rdmany`; it is not needed to use MPI, and nothing above builds it. The case
is WRF's idealised `em_quarter_ss`, 60 simulated minutes (300 steps) unless a
row says otherwise; the figure is WRF's own mean time per step over steps 2
to 300, and every run's history file is compared byte for byte with a
reference run.

| Tried | Linux | macOS |
|---|---|---|
| WRF | 4.8.1 (its v4.8.1 tag with the physics submodules), idealised case `em_quarter_ss`, dm (MPI) and dm+sm (MPI with OpenMP) modes; NetCDF-C 4.9.3, NetCDF-Fortran 4.6.2, HDF5 1.14.6; gfortran 15.2 (the desktop) and 14.2 (the laptop); Open MPI 5.0.10 of `build.sh`, with Fortran | 4.8.1 (its v4.8.1 tag with the physics submodules), idealised case `em_quarter_ss`, dm+sm (MPI with OpenMP) mode; conda-forge's gfortran 15.3 and clang 21.1.8 with llvm-openmp, NetCDF-C 4.10.1, NetCDF-Fortran 4.6.4, HDF5 2.2.0; Open MPI 5.0.10 `mtl ofi` built with Fortran |

### Linux

**Building.** `build-wrf.sh <sources> <prefix>`, beside this file, is
optional. It builds HDF5 1.14.6, NetCDF-C 4.9.3 and NetCDF-Fortran 4.6.2 into
`<prefix>/netcdf`, then WRF 4.8.1 for `em_quarter_ss` with MPI and OpenMP
into `<prefix>/wrf`, with the Open MPI that `build.sh` built (with its
Fortran bindings) in the same prefix. It needs gcc, gfortran, make, cmake,
python3, zlib's headers (`zlib1g-dev` on Debian and Ubuntu, `zlib-devel` on
Fedora) and **m4**, which some distributions do not install by default
(package `m4`): without it NetCDF-C's configure stops with "Cannot find m4
utility". The script's head lists each source with its address and SHA-256.
WRF's release tarball ships its physics submodules empty, hence the clone:

```sh
git clone --branch v4.8.1 --depth 1 --recurse-submodules --shallow-submodules \
    https://github.com/wrf-model/WRF.git <sources>/WRF-4.8.1
sh integrations/mpi/build-wrf.sh <sources> $PREFIX              # MPI and OpenMP
OPENMP=no sh integrations/mpi/build-wrf.sh <sources> $PREFIX wrf  # MPI only, into the same place
```

The case's folder is `$PREFIX/wrf/test/em_quarter_ss`, with `ideal.exe`,
`wrf.exe` and the namelist. The figures below come from builds with the same
options; `build-wrf.sh` itself was then run end to end on the desktop, in both
forms, and its WRF wrote the same history file as the build measured, run
for run.

**Running.** Run `ideal.exe` once, on one rank, in the case's folder; its
`wrfinput_d01` serves every run. Then `wrf.exe` takes the place of the OSU
program in the lines of "Running between two hosts" (the case's folder at
the same path on both hosts, `wrfinput_d01` copied to the second) or of
"Running on one host". `rank-env.sh` raises the stack limit, which WRF
needs. For four OpenMP threads per rank the runs below added
`--map-by slot:PE=4 --bind-to core` and gave each rank `OMP_NUM_THREADS=4`,
`OMP_PROC_BIND=close` and `OMP_PLACES=cores`. As for the OSU lines, the
two-host runs used a wrapper per host and different paths on each host.

**Figures.** The machines and builds of the Results section above.

Two ranks (a 1 x 2 decomposition) on the desktop, over Open MPI's shared
memory and over the module's software cable:

| Run | Mean step, shared memory | Mean step, over `rdmany` | Load average |
|---|---|---|---|
| pure MPI, Open MPI `mtl ofi` | 15.8 ms | 18.9 ms | 2.9 to 3.2 |
| pure MPI, stock UCX (`pml ucx`) | 15.7 ms | 23.6 ms | 2.9 to 3.2 |
| 1 rank x 4 OpenMP threads per rank, `mtl ofi` | 7.7 to 8.6 ms | 9.4 and 10.4 ms | 8 to 11 |

Every history file over `rdmany` is byte-identical to its run's shared-memory
reference, and the pure-MPI and hybrid builds give the same file.

The laptop alone, over Open MPI's shared memory, as the reference for the
two-host rows (load average about 1 to 3):

| Ranks x threads | Mean step |
|---|---|
| 2 x 1 (pure MPI) | 34.1 ms |
| 2 x 4 (hybrid) | 70.3 ms |
| 1 x 4 | 56.8 ms |
| 1 x 8 | 43.0 ms |

Across the two hosts over the cable, one rank per host, 1 x 2
decomposition, the laptop's half setting the pace:

| Run | Mean step over the cable |
|---|---|
| pure MPI, Open MPI `mtl ofi` | 34.6 ms |
| 1 rank x 4 threads per host, Open MPI `mtl ofi` | 38.0 ms |
| 1 rank x 4 threads per host, stock UCX (`pml ucx`) | 39.8 ms |

Correctness: each run's history file over 10 simulated minutes is
byte-identical to the same two-host job's over TCP, with the same binaries
and the same placement, and to the desktop's own one-host file over the same
10 minutes. Over 60 minutes the three two-host runs give one file, which
differs from the desktop's one-host file: the two hosts' builds come from
different compilers (gfortran 15.2 on the desktop, 14.2 on the laptop), so a
one-host reference need not match bit for bit over a long run.

### macOS

*(Optional workload recipe: packages the 2026-11-30 hand-run WRF 4.8.1 build steps; the wrapper itself was not re-run end to end on the 0.2.0 tag.)*

`build-wrf-macos.sh <WRF source> <prefix>`, beside this file, is optional:
WRF is a large weather model we used as a validation workload, and it is not
needed to use MPI. It builds WRF 4.8.1 for `em_quarter_ss` with MPI and
OpenMP into `<prefix>/wrf`, with the Open MPI that `build-mpi-macos.sh`
built with `FORTRAN=yes` in the same prefix, and needs a Fortran compiler, a
C compiler with OpenMP (Apple's clang has none), CMake and NetCDF; its head
gives the conda-forge environment and the clone of WRF's v4.8.1 tag with its
submodules that the measured build used. A run takes the macOS part's
Open MPI line with `wrf.exe` (from its case folder) as the program, `-x OMP_NUM_THREADS=4
-x OMP_STACKSIZE=64M` and `--bind-to none` (macOS binds no thread to a
processor).

WRF across two Macs on 2026-11-30 (the library before the release candidate,
the steps run by hand) is in `benchmarks/`, dated, with the library and the
build it was taken at.
