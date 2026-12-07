# perftest

perftest's `ib_*` benchmarks (https://github.com/linux-rdma/perftest), built
against this tree's verbs library and run over `rdmany` devices, unchanged:

- on macOS, `build-perftest-macos.sh` with the stand-ins in `darwin/`
  (this document);
- on Linux, `integrations/perftest/build-perftest.sh`: static programs with the provider and
  the connection manager in user space linked in, for a host where neither is
  installed (its head says how to call it).

Neither runs perftest's own build system: its sources are compiled directly,
unchanged, with a hand-written `config.h`. So no autotools are needed, which
macOS does not have.

## Which perftest

perftest's default branch at commit
`9ced63795a71849b80c134d79d3238ee3e291b60` (2026-11-22; its `configure.ac`
says 6.31). It is the source the Linux build of this project used too, so the
figures of both systems come from one program. Its `config.h` entries were
read from what perftest's configure finds with rdma-core 61.0 and no vendor
library. Another commit of perftest needs a new reading if its sources ask for
new `HAVE_*` entries; a release tarball of the same code would build the same
way (not tried).

## Building on macOS

Needs:

- an Apple silicon Mac (the stand-ins assume a little-endian arm64 Mac; an
  Intel Mac was not tried);
- Xcode's command-line tools (clang, make), Python 3 and git;
- rdma-core's `libibverbs` as ported by this tree, built with the provider
  linked in (`rdma-core/macos/README.md`): `rdma-core/macos/import.py` makes the tree
  (`<tree>` below), `rdma-core/macos/build-provider.sh` the provider, and the tree's
  `make lib` with `PROVIDER_OBJS_EXTRA` and `PROVIDER_EXPORTS` the library.
  The library need not be installed: the build reads the tree.

```sh
git clone https://github.com/linux-rdma/perftest.git <perftest>
git -C <perftest> checkout 9ced63795a71849b80c134d79d3238ee3e291b60
sh integrations/perftest/build-perftest-macos.sh <perftest> <tree> <output>
```

From `<tree>` it reads the library (`<tree>/build/lib/libibverbs-rdma-anywhere.1.dylib`),
the headers (`<tree>/include`, `<tree>/compat/darwin`), and two of upstream's
own headers that the release archive holds, `<tree>/librdmacm/rdma_cma.h` and
`<tree>/libibumad/umad.h`, which it copies unchanged into `<output>`. It writes
nothing outside `<output>`. The programs, `<output>/ib_write_lat`,
`ib_write_bw`, `ib_read_lat`, `ib_read_bw`, `ib_send_lat`, `ib_send_bw`,
`ib_atomic_lat` and `ib_atomic_bw`, find the library by a run path to
`<tree>/build/lib`: keep the tree in place, or rebuild after moving it. Built
with Apple clang 15 and 21.

What macOS lacks is in `darwin/`, each file saying why:

| perftest needs | Where | On macOS |
|---|---|---|
| librdmacm (`rdma_cma.h`, 21 calls) | only with `-R` | `darwin/darwin_stubs.c`: every call fails with `ENOSYS`, and the first says "run without -R"; perftest's own TCP exchange is used |
| libibumad (`umad.h`, 12 calls) | InfiniBand multicast joins of the send tests | `darwin/darwin_stubs.c`: the calls fail; an `rdmany` port's link layer is Ethernet, where perftest never asks |
| `/proc/cpuinfo` and a calibration against `gettimeofday` | its clock (`get_clock.c`) | replaced by `darwin/darwin_compat.c`: the counter's frequency from `CNTFRQ_EL0`, checked against the Mach timebase; when the two disagree (an M5 Max: 1,000 MHz against the timebase's 24 MHz units), the counter is measured against the clock for 50 ms and the frequency it keeps is used. Checked against the wall clock over the simulated cable, 100,000 `ib_write_lat` round trips of 8 B: on a MacBook Pro M5 Max (macOS 26.4) 1.01 µs on average printed (0.202 s in all) in 0.29 s of wall time, where the build before this check printed 40.73 µs; on a Mac mini M1 (macOS 26.3) 1.04 µs (0.208 s) in 0.28 s, as before |
| `cpu_set_t`, `sched_setaffinity`, `pthread_setaffinity_np`, `sched_getcpu` | `--cpu_affinity`, the validators | `darwin/sched.h` declares them; the calls fail (`ENOTSUP`, `ENOSYS`): macOS binds no thread to a processor |
| `<byteswap.h>`, `<sys/vfs.h>`, `<asm/byteorder.h>` | communication, host memory, raw Ethernet headers | `darwin/byteswap.h`, `darwin/sys/vfs.h`, `darwin/asm/byteorder.h` |
| `sysconf(_SC_LEVEL1_DCACHE_LINESIZE)` | buffer alignment | answered from `hw.cachelinesize` (128 on an M1) |
| `pthread_condattr_setclock` | `--run_infinitely`'s reporter | fails with `ENOTSUP`: perftest refuses `--run_infinitely` with its own line |
| `MAP_HUGETLB` | huge pages for `--data_validation` | 0: ordinary mappings |

Left out: the raw Ethernet programs, GPU memory, the vendor libraries
(mlx5dv, efadv, hnsdv) and relaxed ordering (its check needs libpci). perftest
looks for libnuma with `dlopen`, does not find it, and goes on. `HAVE_NEON`
is set on arm64, as perftest's configure does, for `--data_validation`.

## Running a pair over one cable

Both Macs need this tree's kernel extension
(`phy/thunderbolt/macos/kernel/README.md`), one cable between them, and an IP path
between them for perftest's own TCP exchange (the measurements below used
wired Ethernet for it). The device is the name `ibv_devices` shows for the
cable on that Mac: `rdma_en<X>`, after the Mac's Thunderbolt port the cable is
plugged into (`rdma_en3` on the first Mac and `rdma_en2` on the second
below; the two ends of one cable may differ), or `rdmany<N>` where the port
has no network interface (`rdma-core/macos/README.md`, "Devices").

The 8-byte RDMA Write latency, ring mode, the server on the first Mac
(192.0.2.1) and the client on the second (192.0.2.2):

```sh
# first Mac (server)
RDMANY_TB_MODE=ring RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10 RDMANY_DESIGNATED=rdma_en3=192.0.2.1 \
    <output>/ib_write_lat -d rdma_en3 -x 1 --use_old_post_send -F -s 8 -n 5000
# second Mac (client)
RDMANY_TB_MODE=ring RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10 RDMANY_DESIGNATED=rdma_en2=192.0.2.2 \
    <output>/ib_write_lat -d rdma_en2 -x 1 --use_old_post_send -F -s 8 -n 5000 192.0.2.1
```

- **Kernel-mediated mode**, the default, is the same lines without
  `RDMANY_TB_MODE=ring`. In ring mode a process must end by itself: no kill,
  stop signal or debugger while it runs (`rdma-core/macos/README.md`).
- `RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10` put both ends on one lane at the
  same hop, as in every figure below.
- `RDMANY_DESIGNATED` writes each Mac's own address into GIDs 1 to 3 of the
  device; `-x 1` is the GID index perftest sends to its peer. (perftest's
  `-g` is the multicast group count, not the GID index.)
- `--use_old_post_send` was given to every program in the figures below,
  which were taken before the provider offered `ibv_wr_*`. The provider of
  0.2 offers it (`ibv_create_qp_ex`), and perftest's `ib_send_lat` and
  `ib_send_bw` run with it, without that option, on Linux over the software
  cable; on macOS without that option perftest has not been run.
- `-F` (`--CPU-freq`) turns off perftest's check of the processor's
  frequency scaling.
- The other programs take the same arguments: `ib_read_lat`, `ib_send_lat`,
  `ib_atomic_lat -A FETCH_AND_ADD` (or `CMP_AND_SWAP`), and the `_bw` forms
  with `-s <size>` and `-D 6` or `-n <iterations>`. `--data_validation` on
  `ib_write_bw` and `ib_read_bw` checks every byte (at the target for a
  write, at the requester for a read).

**Latency runs use `-n`, not `-D`.** In perftest's duration mode the two ends
of `ib_write_lat` stop on their own timers and destroy their queue pairs at
once, with no closing exchange, while the last Write of a ping-pong may still
be on its way toward an end that has already closed. That Write then fails,
and under the default failure policy (`RDMANY_ON_LINK_LOSS=abort`) its end
stops (status 74) before printing its result; with
`RDMANY_ON_LINK_LOSS=error` its end still fails on the completion. Seen once
in 150 runs over the cable (ring mode). InfiniBand hides the same race only
because it reports such a Write after its retry time-out, when perftest has
already gone. Use `-n <iterations>` for latency; `-D` serves bandwidth, where
perftest measures between two margins of 2 s.

## Figures (two Mac mini M1, one cable)

*(Re-verified on the 0.2.0 release head, 2026-12-06, with `build-perftest-macos.sh` on clang 21 and 15: all 8 `ib_*` programs built; ring-mode live runs read `ib_send_lat` 6.46 µs, `ib_write_lat` 6.62 µs, `ib_read_lat` 10.29 µs, `ib_write_bw` 4,494 MB/s, `ib_send_bw` 4,505 MB/s, `ib_read_bw` 3,689 MB/s.)*

Measured on 2026-11-30 between two Mac mini M1 (16 and 8 GiB of memory),
macOS 26.3, over one direct Thunderbolt cable (link at 40 Gb/s), with:

- the kernel extension 0.4.2 at both ends, and the verbs library and provider
  of the development line just before the 0.2 release candidate;
- one lane (`RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10`), the failure policy
  `RDMANY_ON_LINK_LOSS=abort`, `-x 1 --use_old_post_send -F`;
- perftest built by `build-perftest-macos.sh` with Apple clang 21 (server)
  and 15 (client), `-O2`;
- perftest's TCP exchange over wired Ethernet; no other benchmark on either
  Mac.

perftest's clock on these Macs ticks every 41.67 ns (24 MHz), so each
latency is a whole number of ticks before averaging. On an M5 Max the counter
runs at 1,000 MHz; before `darwin_compat.c` measured it there, perftest divided
its ticks by 24 MHz on that Mac and printed every latency 41.67 times too long
and every rate as much too low. No figure here comes from such a Mac.

**Latency**, µs, `-n 5000`, the median over three runs of perftest's
`t_typical`. `ib_write_lat` and `ib_send_lat` report half a round trip;
`ib_read_lat` and `ib_atomic_lat` the whole operation as the requester sees it.

| Program | Bytes | Kernel-mediated | Ring |
|---|---:|---:|---:|
| `ib_write_lat` | 8 | 8.33 | **3.19** |
| `ib_write_lat` | 64 | 8.42 | 3.15 |
| `ib_write_lat` | 4096 | 9.77 | 4.42 |
| `ib_write_lat` | 65536 | 26.15 | 18.06 |
| `ib_read_lat` | 8 | 12.46 | **7.54** |
| `ib_read_lat` | 4096 | 13.75 | 8.75 |
| `ib_read_lat` | 65536 | 29.62 | 23.00 |
| `ib_send_lat` | 8 | 7.12 | 5.42 |
| `ib_send_lat` | 4096 | 7.85 | 6.92 |
| `ib_send_lat` | 65536 | 25.75 | 18.79 |
| `ib_atomic_lat -A FETCH_AND_ADD` | 8 | 12.46 | 7.58 |
| `ib_atomic_lat -A CMP_AND_SWAP` | 8 | 12.17 | 7.54 |

The three runs of each row agree within a few percent. In ring mode the 99th
percentile of `ib_write_lat` at 8 B is 7.21 µs and the 99.9th 7.96 µs; the
slowest single iterations of the one-sided programs reach 0.3 to 1.6 ms, a
few of 5,000 per run.

**Bandwidth**, MiB/s, perftest's duration mode (`-D 6`), one run each; Read
with 16 requests outstanding (the device's `max_qp_rd_atom`), the others with
perftest's transmit depth of 128.

| Program | Bytes | Kernel-mediated | Ring | Ring, Gb/s |
|---|---:|---:|---:|---:|
| `ib_write_bw` | 4096 | 1,071 | 4,056 | 34.0 |
| `ib_write_bw` | 65536 | 3,830 | 4,520 | 37.9 |
| `ib_write_bw` | 1048576 | 4,264 | **4,526** | 38.0 |
| `ib_read_bw` | 4096 | 955 | 3,119 | 26.2 |
| `ib_read_bw` | 65536 | 4,402 | 4,519 | 37.9 |
| `ib_read_bw` | 1048576 | 4,486 | **4,527** | 38.0 |
| `ib_send_bw` | 4096 | 1,222 | 4,024 | 33.8 |
| `ib_send_bw` | 1048576 | 4,483 | 4,527 | 38.0 |
| `ib_atomic_bw -A FETCH_AND_ADD` | 8 | 0.317 million/s | 1.077 million/s | |

4,526 MiB/s is 4.75 GB/s. 4 KiB Writes ran at 1.04 million per second in ring
mode.

- **Data validation.** `--data_validation` passed in both modes for
  `ib_write_bw` (checked at the target) and `ib_read_bw` (checked at the
  requester) at 4 KiB, 64 KiB and 1 MiB, 5,000 messages each (5.2 GB checked
  at 1 MiB).
- **The target's processor.** One-sided Writes, Reads and atomics are served
  at the target by the library's progress thread, without the program
  calling the library: one core at the target while they run. `ib_write_lat`'s
  ends are both targets and both spin on their buffers: two cores at each end.
  Ring mode spent no system time; kernel-mediated mode 1.7 to 4.9 s of each 6 s.
- **The start of a run is slow.** Bandwidth runs with a fixed count (`-n`)
  come out lower than duration runs, sends included: ring mode, `ib_write_bw`
  1 MiB 3,608 MiB/s at `-n 2000` and 4,317 at `-n 10000`, against 4,526 in
  duration mode; about 80 ms are lost at the start of a ring-mode run and
  about 180 ms in kernel-mediated mode. Where they go is not known yet. Quote
  duration-mode figures.

## What does not work on macOS, and why

- **`-R`** (the connection manager): this build links no librdmacm; its
  calls fail with `ENOSYS`. This tree also builds rdma-core's librdmacm for
  macOS with the manager in user space (`rdma-core/macos/build-rdmacm.sh`); linking
  perftest to it instead of the stand-ins has not been tried.
- **Processor binding** (`--cpu_affinity`, the validators' binding): macOS
  binds no thread to a processor; the calls fail and perftest says so.
- **`--run_infinitely`**: macOS's condition variables wait on the realtime
  clock only; perftest refuses the option with its own line.
- **CPU utilisation and counters** (`/proc/stat`, sysfs counters): the
  files do not exist; perftest reports nothing for them.
- **Raw Ethernet programs, GPU memory, vendor extensions**: not built.
- **`-D` on latency programs**: see above; use `-n`.
