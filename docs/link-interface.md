# The contract between `rdmany` and a physical layer

Written from the code as it is in 0.x; it may change before 1.0.

`phy/<layer>/<host>/` is what "a driver for each transport" means: each
physical layer has its folder per host. A physical layer comes in two kinds:
- a **link**, which moves frames between two hosts, and on which `rdmany`
  builds RDMA: the Thunderbolt/USB4 cable, the software cable, the simulated
  links. This document is the contract of a link;
- a **card with its own RDMA engine** (InfiniBand, RoCE), which brings its
  own provider under the same `libibverbs`, as rdma-core's drivers do on
  Linux. Its driver and that provider live together in its folder.

A physical layer provides, **per host**, up to two pieces:

| Piece | Where | Contract | Today |
|---|---|---|---|
| a user-space link driver | `phy/<layer>/<host>/user/` | `struct rdmany_link_ops` in `rdmany/include/rdmany/link.h` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c`, `phy/sim/link_sim.c` |
| a kernel back end | `phy/<layer>/<host>/kernel/` (or the layer's host folder itself when it has no user half, as `phy/soft/linux/`) | `struct lcore_hw_ops` in `rdmany/linkcore/linkcore.h` | `phy/thunderbolt/linux/kernel/hw_tb.c`, `phy/soft/linux/hw_soft.c` |
| a kernel piece (macOS) | `phy/<layer>/macos/kernel/` | its own user-client interface, used only by its link driver | `phy/thunderbolt/macos/kernel/` (`rdmany_tb-macos-abi.h`) |

Prefixes: the user-space contract is `rdmany_link_` and `RDMANY_LINK_`
(`link.h`), its layers `rdmany_route_` (routed links) and `lstripe_` (lanes, internal), the simulated link `lsim_` (internal), the wire
`rdmany_wire_` (`wire.h`); the kernel's link core is `lcore_` and `LCORE_`
(`rdmany/linkcore/linkcore.h`); the Linux module's own code is `rdmanyk_`.
`tb` in a name means Thunderbolt/USB4 and nothing else.

## 1. The user-space link driver: `struct rdmany_link_ops`

A link is one end of a cable between two hosts: an ordered stream of frames
of at most `RDMANY_LINK_FRAME` (4096) bytes in each direction. The engine's cable
back end (`rdmany/engine/backend_link.c`) builds its window of stores on it;
a link driver only moves frames.

**Calls a driver must provide**

| Call | What it does |
|---|---|
| `enumerate(specs, max)` | the cables present on this host, in an order both ends compute alike |
| `open(spec, &link)`, `close(link)` | one end of one cable; `spec` is the driver's own name, with an optional `@<tag>` that selects one of several independent links on the same cable (a ring pair) |
| `tx_get(link, &cap)` | space for one burst under construction, `RDMANY_LINK_BURST_MIN` to `RDMANY_LINK_BURST_MAX` bytes |
| `tx_put(link, burst, len)` | send the first `len` bytes of that space (a multiple of 16) as consecutive frames |
| `tx_ctl(link, data, len)` | send one frame by copy, whether a burst is under construction or not |
| `rx_next(link, &data, &len)` | the next received frame, in order: 1 if one, 0 if none, a negative errno when the link is broken |
| `peer_gone(link)` | 1 once the process at the other end is known to be gone |

**Optional calls** (announced by `caps`): zero copy (`mem_reg`,
`mem_unreg`, `tx_raw`, `tx_done`, `rx_place` with `RDMANY_LINK_CAP_RAW` and
`RDMANY_LINK_CAP_PLACE`), and `tx_plan` (a store of a given size is about to be
built into bursts).

**What the driver fills in `struct rdmany_link_end`**: `port` and `peer_port` (two
different numbers both ends agree on), `fabric` (names the cable, both ends
agree), `rx_window` (frames this end keeps readable), `speed`, `caps`, and
what keeps the path awake (`keeper`, `keep_frame_us`, `keep_warm_mbps`).

**Rules a driver follows**

- frames arrive in the order they were sent, or not at all: a driver never
  reorders and never duplicates; a frame sent before the other end listens
  may be lost;
- a burst is sent as consecutive frames, all of `RDMANY_LINK_FRAME` bytes but the
  last; bursts of one end never interleave;
- the receiver keeps `rx_window` frames at least: a frame handed out by
  `rx_next` stays readable until `rx_window` more frames have arrived. The
  engine's flow control keeps a sender inside that window; a driver does
  none, unless it says `RDMANY_LINK_CAP_HWFC` (the link itself holds a sender back);
- `RDMANY_LINK_CAP_KEEPALIVE`: the path can break while both ends live (it runs
  through other hosts): the engine then sends a frame per period and gives
  the link up when the peer falls silent;
- calls on one link are serialized by the engine;
- errors are negative errno values (the link interface and what is beneath
  it follow the kernel's convention; the verbs side follows verbs').

**Layers built on drivers, in `rdmany/engine/`**: `link_route.c` (a
virtual link to any host of a set joined by cables, through the hosts in
between) and `link_stripe.c` (one link over several lower links to the
same host: lanes).

**How a host's seam names a cable to the engine**: `rdmany/include/rdmany_sys.h`,
section "the cable" (`rdmany_sys_cable_open`, `rdmany_sys_cable_spec`,
`rdmany_sys_cable_arm`, `rdmany_sys_backend`, `rdmany_sys_route_backend`).
Adding a physical layer today also means a line in each host's
`rdmany_sys_backend` and in the engine's choice of back end
(`rdmany/engine/verbs_front.c`, `rdmany_backend_default`); a registration table
in their place is future work.

## 2. The engine's back-end interface: `struct rdmany_backend_ops`

`rdmany/include/rdmany/backend.h`. A back end gives the engine its
primitive: a window of stores into the peer's memory and a control page of
32-bit registers (`rdmany/include/rdmany/ctlpage.h`). The link back end
(`backend_link.c`) implements it over any `rdmany_link_ops` driver, so a new physical
layer normally writes a link driver, not a back end. A back end directly
under the engine is for a layer whose hardware offers stores into the
peer's memory itself; its calls are `enumerate`, `open`, `close`,
`ctl_read32`, `ctl_write32`, `map_uc`, `map_wc`, `unmap`, `rx_alloc`,
`rx_free`, and the optional ones its `caps` announce (`rx_map_user`,
`rx_unmap_user`, the store helpers, `progress`, `mem_note`, `tx_mark`,
`tx_done`).

## 3. The kernel back end: `struct lcore_hw_ops`

`rdmany/linkcore/linkcore.h`. The link core (`rdmany/linkcore/linkcore.c`)
is shared between hosts: it is compiled into the Linux module today and is
meant to be compiled into the Mac kernel extension too; it knows nothing of
the hardware and nothing of verbs. On Linux the RDMA device
(`rdmany/sys/linux/kernel/ibdev.c`) sits above it; a back end sits below
it and knows nothing of verbs.

Words: a **position** is one cable position (a host seen on one port of one
host interface); a **lane** is one transmit and one receive ring of a
position, with a wire hop each way; a lane has at most one **owner**.

**What a back end provides**

| Operation | What it does |
|---|---|
| `lane_alloc`, `lane_free` | rings (not started), wire hops, buffers; sets the lane's kernel descriptor rings |
| `rings_start`, `rings_stop` | start and stop a lane's rings |
| `paths_on`, `paths_off` | enable and disable the paths to the other host |
| `idx_read`, `idx_write` | a ring's index word (transmit: software producer in bits 31:16, controller's consumer in 15:0; receive: software consumer in 15:0, controller's producer in 31:16) |
| `slot_addr` | the bus address of a ring slot's buffer |
| `iommu` | how the position's DMA is translated |
| `mmap`, `regs_pfn`, `dma_dev` | mapping a lane's pieces into a process, the page of a ring's index word, the device that does the DMA |

**What the back end calls in the core**: `lcore_pos_init` (a position exists),
`lcore_pos_peer` (the other host came or went), `lcore_pos_destroy` (the host
interface or the module is going: nothing of any lane may outlive the call),
`lcore_pos_janitor` (the slow work), and, on the kernel side, `rdmanyk_kpos_init`,
`rdmanyk_kpos_stop`, `rdmanyk_ibdev_add`, `rdmanyk_ibdev_del` (`rdmany/sys/linux/kernel/rdmany_kernel.h`).

**What the core guarantees to every caller, whatever the back end** (the
incident rules):

- R1: a lane is quiet until a clean frame came in: the kernel alone writes
  descriptors and indexes, at most one transmit descriptor is outstanding,
  and none where the position may not send first;
- R2: nothing is deactivated over pending transmit descriptors: a lane whose
  owner leaves with frames pending is parked, its rings and paths kept, and
  what arrives is given back unread;
- R3: a parked lane is adopted by the next claim of the same geometry.

A back end must make `paths_off` and `rings_stop` safe only where the core
calls them, and must report the other host's arrival and departure through
`lcore_pos_peer`. Per-controller policy (whether a position may send a lane's
first frame, whether a drained lane outlives its owner) is set on the
position (`send_first`, `keep_paths`).

The core is also compiled in user space against a model of a controller
(`tests/rdmany/linkcore/`): a new back end's behaviours (a
controller that stops for good when a path is deactivated over pending
frames, for instance) belong in that model as scenarios.

How the two sides become two modules: `docs/kernel-module-split.md`.

## 4. The macOS kernel piece

The Mac kernel extension (`phy/thunderbolt/macos/kernel/`,
interface 4: `rdmany_tb-macos-abi.h`, with a copy for the link driver in
`phy/thunderbolt/macos/user/`, checked equal by the build and by `make check`)
compiles the link core in place (`core_build.c`) with a Mac back end
(`hw_mac.cpp`) for ring mode, and keeps kernel-mediated rules of its own
(`kmed.c`) for the mode where it submits every frame; its IOKit shell is
`rdmany_tb.cpp`, and its tests run anywhere (`tests/phy/thunderbolt/macos/`).
