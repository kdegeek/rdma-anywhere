# Changes

## 0.2.0: the first release

- **RDMA over Thunderbolt and USB4 cables**, through rdma-core's verbs API:
  a kernel module and a provider for the distribution's `libibverbs` on
  Linux; a kernel extension and rdma-core's `libibverbs` ported to
  macOS.
- **The verbs features**: reliable and unreliable connected queue pairs,
  RDMA Write and Write with immediate, RDMA Read, atomics (fetch-and-add,
  compare-and-swap), shared receive queues, the extended work-request
  interface (`ibv_create_qp_ex`, `ibv_wr_*`), completion events, asynchronous
  events, datagram (UD) queue pairs with address handles, loopback (a queue
  pair connected to its own device, within one process), and the connection
  manager (`librdmacm`, in user space; Linux; on macOS it builds and is not
  yet validated). `docs/semantics.md` says what each does and does not do,
  and its limits: 65,533 queue pairs per device on Linux, 8 scatter entries
  per request, among others.
- **Lost or damaged frames are sent again (R2), by default on a single
  cable**: each unit carries a CRC-32C, and a damaged or missing one is
  resent instead of ending the link, for every queue pair of the link. Its
  cost on a single cable, one way on two Mac mini M1 in ring mode, against
  R2 off: +0.13 µs at 8 bytes, +0.48 µs at 4 KiB, +6 µs at 51,200 bytes, 1 %
  of throughput at 1 MiB (`docs/semantics.md` has the table). Off by
  default on two cables joined into one link (measured on 0.2.0 MPICH 5.0.2
  in ring mode between two Mac mini M1: −34 % at 4 MiB, −32 % at 1 MiB,
  −28 % at 64 KiB — 7,116 vs 4,694 MB/s explicit join, 7,435 MB/s auto-joined).
  `RDMANY_LINK_R2=1` or `=0` at both ends forces it; zero-copy receive is
  off under it.
- **A reliable queue pair whose peer left delivers the messages that had
  arrived whole before it flushes**, as on InfiniBand.
- **The engine's header carries a version** (3): an end of another version
  is refused with a line naming both.
- **A libfabric provider**, `rdmany`, for MPI through libfabric
  (`integrations/libfabric/`, two-sided only), with **cross-OS Linux x86-64 ↔
  macOS arm64 interoperability** (normalized `FI_SOCKADDR_IN` wire encoding
  in both set-up and `fi_av_insert`), and the MPI recipes for both systems
  (`integrations/mpi/`).
- **Automatic multi-cable link aggregation** (`FI_RDMANY_JOIN=auto` in the
  libfabric provider, backed by `rdmanydv_set_join_devs()` in the verbs
  provider): salted multi-cable key intersection discovers every cable shared
  between two hosts and joins them in canonical key order with zero
  configuration (7,435 MB/s over two cables between two Mac mini M1; opt out
  with `FI_RDMANY_JOIN=off` or `RDMANY_JOIN=off`).
- **Multi-rank MPI over a single cable (`rdmany-muxd`)**: pure-userspace
  per-host multiplexer built alongside `librdmany-fi.so` (`FI_RDMANY_MUX=auto`,
  zero-overhead bypass for 1 rank per host). Uses unlinked per-client POSIX
  SHM SPSC rings passed over a same-UID `0700` Unix socket (`SCM_RIGHTS`),
  an intra-host SHM fast path, a 32 MiB bounded overflow per client (a
  `SIGSTOP`ped rank never blocks active ranks), and clean idle exit
  (`FI_RDMANY_MUX_GRACE_MS`); works on Linux, macOS, and cross-OS, and
  composes automatically with multi-cable aggregation.
- **AMD USB4 host routers carry two lanes per cable**, one per ring pair, where
  the peer holds a second lane; `lanes_max` caps a position.
- **`rdmany_devinfo`**, an `ibv_devinfo` for this project's devices
  (`tools/diag/`).
- **Integrations** (`integrations/`): JACCL and MLX, exo on Macs,
  llama.cpp's RPC, perftest, and a two-box AMD inference engine (named in
  the README).
- **Guides**: installation on Linux and on macOS, troubleshooting.
