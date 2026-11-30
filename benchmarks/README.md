# Benchmarks

Measurements of one bench, taken on 2026-11-28 and 2026-11-29. They describe
what these machines did on those days with the development state of the code
named in each table. They are not promises: another controller, cable, system
version or load gives other figures, and none is carried from one pair of
hosts to another.

- [The bench](#the-bench)
- [How to read the tables](#how-to-read-the-tables)
- [1. Latency and throughput on one lane](#1-latency-and-throughput-on-one-lane)
- [2. Two lanes per cable on the AMD host](#2-two-lanes-per-cable-on-the-amd-host)
- [3. No-regression checks](#3-no-regression-checks)
- [4. The first message after a pause](#4-the-first-message-after-a-pause-with-and-without-the-keeper)
- [5. Copies: receiving straight into memory a Mac's GPU reads](#5-copies-receiving-straight-into-memory-a-macs-gpu-reads)
- [6. Known costs](#6-known-costs)

## The bench

| Role | Chip and Thunderbolt/USB4 controller | System |
|---|---|---|
| a Mac mini M1 (16 GiB) | Apple M1, its own Thunderbolt host routers | macOS 26.3 |
| a second Mac mini M1 (8 GiB) | Apple M1 | macOS 26.3 |
| a MacBook Pro M5 Max (128 GiB) | Apple M5 Max, three Thunderbolt 5 host routers | macOS 26.4 (25E246) |
| a Linux laptop with an Intel Thunderbolt 4 controller | Intel Thunderbolt 4 host controller | Alpine Linux 3.24.4, kernel 6.18.60-0-lts |
| a Linux desktop with two AMD USB4 host routers | AMD USB4 host routers | Ubuntu 26.04.1, kernel 7.0.0-34-generic, the distribution's rdma-core 61.0 |

Cables: 40 Gb/s Thunderbolt 4 / USB4 cables, one per pair of ports. The
Linux hosts read their links at 20 Gb/s on two lanes (read on 2026-11-28);
the link between the MacBook Pro and the second Mac mini came up at 40 Gb/s.
Link speed was not read again for every run below; where a table says
nothing, it was not recorded.

The Macs ran the project's kernel extension at the version each table gives
(0.2.0 and 0.3.0 were prototypes; 0.4.1 an earlier version and 0.4.2 the
version of this tree, `phy/thunderbolt/macos/kernel/`, whose table of tried
systems lists macOS 26.3 and 26.4). Loading it needs reduced
security on the Mac (see its README).

## How to read the tables

- **One way** is half the round trip of a ping and its pong, as `rdmany_perf
  lat` prints it; **p50** is the median of one run's samples. Where a table
  says "median of N rounds", N runs were made and the median of their p50s is
  given. p99 is given only where it was recorded.
- **MB/s** is the rate the receiver saw (`rdmany_perf bw`), 1 MB = 10^6 bytes.
  51.2 KiB is 52,429 bytes for `bw` and 51,200 bytes for most latency runs
  (the table says which where it matters).
- Every `rdmany_perf` latency run checked every payload word (`-v`); every
  run below ended with status 0 at both ends and no payload error.
- **The Mac's mode**: kernel-mediated (the default) or ring
  (`RDMANY_TB_MODE=ring`), where the process writes the controller's
  descriptors and doorbell itself.
- **The Linux trust level**: 0 is the default (`RDMANY_TB_DOORBELL=post`:
  the kernel writes every descriptor); 1 and 2 (`ioctl`, `map`) need the
  device's `trust_max` or `CAP_SYS_RAWIO` (`SECURITY.md`).
- **Lanes**: one ring pair per cable (`RDMANY_LANES=-`) or two
  (`RDMANY_LANES=-,11`), set at both ends.
- **"ported library and provider"** is rdma-core's `libibverbs` ported to
  macOS with the `rdmany` provider (`rdma-core/macos/`); on Linux the
  distribution's `libibverbs` loads the provider. **"the engine's own front"**
  is the engine's library with its own verbs front (`make -C rdmany/engine`),
  used as the reference in the A/B checks.
- **Software state**: each table names the dated development state it ran
  (the night of 2026-11-28 to 29, the day of 2026-11-29, its evening). The
  tree published here comes from the evening state or later; it has not been
  measured again as a whole.
- **Drift**: on this bench a median at 8 B moves by 1.5 µs or more from one
  series to the next. Only runs alternated in one session tell a change from
  the drift.

## 1. Latency and throughput on one lane

### 1.1 Two Mac minis M1

2026-11-29, 18:45 UTC (day state). One Mac on extension 0.4.2, the other
(the measuring end) on 0.4.1; both macOS 26.3; no other process of the
project on either Mac, the Thunderbolt Bridge carrying nothing. Median of 2
rounds, alternated between the two libraries; a round is 20,000 verified
round trips per size in ring mode, 3,000 kernel-mediated, and 2,000 messages
of 1 MiB for streaming.

| | Ring: ported library and provider | Ring: engine's own front | Kernel-mediated: ported library and provider | Kernel-mediated: engine's own front |
|---|---|---|---|---|
| one way, 8 B | 2.66 µs | 2.67 µs | 6.89 µs | 6.95 µs |
| one way, 4 KiB | 3.99 µs | 3.98 µs | 6.10 µs | 6.35 µs |
| one way, 51,200 B | 17.9 µs | 17.9 µs | 21.0 µs | 20.8 µs |
| streaming, 1 MiB messages | 4,746 MB/s | 4,375 MB/s | 4,210 MB/s | 2,893 MB/s |

The same pair at other times:

- The night before (extension 0.3.0 on both Macs, night state), ring mode:
  5.06 to 5.08 µs at 8 B, 7.60 µs at 4 KiB, 20.8 µs at 51,200 B, 4.56 GB/s
  streaming one way and 4.75 GB/s the other. The previous evening's build gave the same on that
  bench state, so the rise came with the bench, not the code; the table above
  is the later figure, on extension 0.4.x.
- Later the same evening, with one Mac under post-boot load (load average 2
  to 5.4), ring mode at 8 B read 3.8 to 8.1 µs at the median, 51,200 B 18.0
  to 20.9 µs, 1 MiB one way 290 µs.
- On 2026-11-28 the previous generation of this code (extension 0.2.0, the
  library before the rdma-core port), ring mode, quiet: 2.90 µs at 8 B (p99
  5.65), 4.17 µs at 4 KiB (p99 4.79), 228 µs for 1 MiB one way, 4.72 GB/s
  streaming. TCP over Apple's Thunderbolt Bridge on the same cable: 26 µs at
  8 B one way, 4.72 GB/s streaming.

Two lanes between two Macs gain nothing (one ring pair already carries the
cable's rate): one lane is the default between Macs.

### 1.2 A Mac mini M1 and the Linux laptop (Intel)

Night of 2026-11-28 to 29 (night state); the Mac on extension 0.3.0, the
laptop at trust level 2. One way p50, median of five rounds; two sessions
(03:59 and 05:15 UTC), both given.

| Mac's mode | 8 B | 4 KiB | 51,200 B | Streaming, 1 MiB: laptop to Mac / Mac to laptop |
|---|---|---|---|---|
| ring | 6.41 / 6.43 µs | 10.38 / 10.28 µs | 41.77 / 41.88 µs | 3.73 / 1.0 to 1.1 GB/s |
| kernel-mediated | 7.69 / 8.67 µs | 9.52 / 9.72 µs | 42.35 / 42.45 µs | 3.68 / 1.1 GB/s |

The laptop's controller receives about 1.1 GB/s per ring pair from any other
host; with two lanes the Mac sends 1.73 to 1.87 GB/s toward it and 51,200 B
takes 32.5 to 34.7 µs (ring mode).

rdma-core's own `ibv_uc_pingpong` and `ibv_rc_pingpong`, unchanged at both
ends, 4 KiB, 1,000 round trips, payload validated (`-c`), µs per round trip
at the laptop (05:15 UTC):

| | Unreliable | Reliable |
|---|---|---|
| Mac in ring mode | 28.8 | 34.1 |
| Mac kernel-mediated | 48.4 | 53.7 |

### 1.3 The Linux laptop (Intel) and the Linux desktop (AMD)

2026-11-29, 19:29 to 19:34 UTC (evening state); trust level 0 at both ends;
the desktop serving, the laptop measuring unless said; one run of 20,000
round trips per size (2,000 at 1 MiB); nothing else running on the desktop.

| One lane | 8 B | 4 KiB | 51.2 KiB (52,429 B) | 1 MiB one way |
|---|---|---|---|---|
| the laptop measuring | 3.78 µs | 7.45 µs | 47.0 µs | 782 µs |
| the desktop measuring (`-R`) | 3.77 µs | 7.45 µs | 48.6 µs | 817 µs |

| Streaming, one lane | 51.2 KiB | 1 MiB |
|---|---|---|
| desktop to laptop | 1,075 MB/s | 1,151 MB/s |
| laptop to desktop | 2,484 MB/s | 2,650 MB/s |

The same pair at other times and settings (2026-11-29):

- 11:57 UTC, the module's first run on an AMD router (day state): 3.81 µs at
  8 B, 7.25 µs at 4 KiB, 44.1 µs at 51.2 KiB. The later table above differs
  at 51.2 KiB by 3 µs; at 15:48 a quiet desktop gave 44.9 to 47.9 µs there.
- Trust levels (15:48 UTC): 8 B back to back 3.9 µs at levels 0 and 1, 3.7
  to 3.8 µs at level 2.
- After a silence (15:48 UTC, the owner polling): a lone 8 B message after
  100 µs, 1 ms or 10 ms of silence takes 4.2 to 4.8 µs with the link's keeper
  (`RDMANY_TB_KEEPAWAKE`, on by default) and 24 to 35 µs without it. An owner
  that does not poll keeps the 23 to 27 µs penalty: the keeper runs in the
  receive poll.
- A stock `ibv_uc_pingpong` round trip, 4 KiB, trust level 0 at both ends:
  14.2 µs.

### 1.4 A Mac mini M1 and the Linux desktop (AMD)

2026-11-29, 16:48 UTC (day state); the Mac on extension 0.4.1; the desktop
serving at trust level 0, the Mac measuring; one run of 3,000 round trips per
size; this router's DMA addresses are 32-bit.

| Mac's mode | 8 B | 4 KiB | 51,200 B |
|---|---|---|---|
| kernel-mediated | 3.85 µs (p90 7.35, p99 14.0) | 6.75 µs | 42.25 µs |
| ring | 2.94 µs (p99 4.0) | 6.48 µs | 41.4 µs |

Later the same evening (21:03 UTC, evening state, the Mac on 0.4.2), one
lane, the Mac measuring, 3,000 round trips: ring mode 2.90 µs at 8 B, 44.9 µs
at 51.2 KiB, 783 µs for 1 MiB one way. The later 51.2 KiB figure is 3.5 µs
above the earlier one; the extension and the library differ.

| Streaming, one lane (21:03 UTC), 2,000 messages | 51.2 KiB | 1 MiB |
|---|---|---|
| Mac to desktop, ring | 2,146 MB/s | 2,376 MB/s |
| desktop to Mac, ring | 1,078 MB/s | 1,203 MB/s |
| Mac to desktop, kernel-mediated | 2,201 MB/s | 2,513 MB/s |
| desktop to Mac, kernel-mediated | 1,028 MB/s | 1,146 MB/s |

The AMD router sends about 1.15 to 1.2 GB/s on one ring pair to any host;
section 2 doubles it.

### 1.5 The MacBook Pro M5 Max

2026-11-29, 22:54 to 23:27 UTC (evening state); the MacBook Pro on a build of
extension 0.4.2 that lists macOS 26.4.

**Toward the second Mac mini M1** (that Mac on 0.4.2; 40 Gb/s link; the
MacBook Pro measuring; median of 2 rounds unless said; load average 1.3 to
1.9 on the MacBook Pro, 1.2 on the Mac mini):

| | 8 B | 4 KiB | 51,200 B |
|---|---|---|---|
| ring, default claim (one round) | 3.21 µs | 5.35 µs | 20.0 µs |
| ring, `RDMANY_TB_OLD=1` | 3.47 µs | 4.90 µs | 19.4 µs |
| kernel-mediated, `RDMANY_TB_OLD=1` | 8.10 µs | 6.86 µs | 21.6 µs |
| for reference: the two Mac minis, kernel-mediated, `RDMANY_TB_OLD=1` (18:31 UTC) | 6.35 µs | 6.04 µs | 20.7 µs |

(Ported library and provider; 20,000 round trips per round in ring mode,
3,000 kernel-mediated. `RDMANY_TB_OLD=1` asks the extension for its older
claim behaviour.) An earlier kernel-mediated run while the MacBook Pro's
Thunderbolt Bridge was still sending read 8.67, 9.00 and 23.0 µs.

**Toward the Linux desktop** (kernel-mediated, one lane, the desktop serving
at trust level 0, the MacBook Pro measuring, one run per line; both of the
desktop's routers cabled to the MacBook Pro):

| | 8 B | 4 KiB | 51,200 B |
|---|---|---|---|
| router 0, back to back | 5.65 µs | 7.67 µs | 45.7 µs |
| router 1, back to back | 5.90 µs | 7.42 µs | 45.4 µs |

These are the later figures. Earlier runs on each cable alone: router 1
(only that cable on the MacBook Pro) 4.54, 7.52 and 45.1 µs; router 0
8.13 µs at 8 B (p90 11.3), 11.6 and 44.4 µs, a figure the later run did not
repeat.

| Streaming, 1 MiB (51.2 KiB) | One cable | Both cables at once (one process per cable) |
|---|---|---|
| MacBook Pro to desktop | 2,476 to 2,611 MB/s (2,031 to 2,040) | 5,520 MB/s (5,506) |
| desktop to MacBook Pro | 1,155 to 1,228 MB/s (1,054 to 1,125) | 2,520 MB/s (2,525) |

The two-cable figure is two links in parallel, two processes at each end
(streams of about 5.7 s ending within 0.35 s of each other), not one link
over two cables.

**One link over both cables** (2026-11-30, 01:32 to 02:36 UTC; the explicit
join, `RDMANY_JOIN_DEVICES` naming both devices at each end; the desktop on
both of its routers at trust level 0, two lanes per cable; the MacBook Pro
on each cable's first lane; every status 0, payload checked; one run per
line):

| | 64 KiB | 1 MiB | One cable alone, 1 MiB |
|---|---|---|---|
| desktop to MacBook Pro (MacBook Pro kernel-mediated) | 5,044 MB/s | 4,619 MB/s | 1,155 MB/s |
| MacBook Pro to desktop, kernel-mediated | 2,519 MB/s | 2,806 MB/s | 2,529 to 2,611 MB/s |
| MacBook Pro to desktop, ring mode | 4,751 MB/s | 4,941 MB/s | |

One way p50 over the joined link (MacBook Pro kernel-mediated): 8 B
6.25 µs, 51.2 KiB 25.3 µs (one cable: 45 µs), 1 MiB 364 µs (one cable: about
780 µs). The kernel-mediated 2.8 GB/s from the MacBook Pro was its own
sending in one process, not the desktop's receive side. In ring mode, back
to back at 8 B, each of the desktop's routers gave 5.8 µs toward the
MacBook Pro.

## 2. Two lanes per cable on the AMD host

An AMD USB4 host router has a cost per byte in its host interface: one ring
pair sends about 1.15 GB/s, and the router's ring pairs add up. Two lanes are
the default on an AMD position when the module says it applies its keep-one
policy (a second lane is torn down at its owner's release toward a peer that
does not keep its rings). Desktop at trust level 0; the peer's data stays on
its home lane by design. One lane against two, 2026-11-29 (evening state):

| | Toward the Intel laptop (19:31 UTC) | Toward a Mac mini M1, ring (21:03 UTC) | Toward a Mac mini M1, kernel-mediated |
|---|---|---|---|
| desktop sending, 1 MiB | 1,151 to 2,386 MB/s (x2.07) | 1,203 to 2,310 MB/s (x1.92) | 1,146 to 2,326 MB/s (x2.03) |
| desktop sending, 51.2 KiB | 1,075 to 1,391 MB/s (x1.29) | 1,078 to 1,066 MB/s | 1,028 to 978 MB/s |
| one way, 1 MiB | 782 to 508 µs | 783 to 510 µs | not run |
| one way, 51.2 KiB | 47.0 to 32.6 µs | 44.9 to 32.3 µs | not run |
| one way, 8 B | 3.78 to 3.80 µs | 2.90 to 3.69 µs | not run |
| one way, 4 KiB | 7.45 to 7.41 µs | not run | not run |
| peer sending, 1 MiB | 2,650 to 2,673 MB/s | 2,376 to 2,361 MB/s | 2,513 to 2,491 MB/s |

Conditions: the laptop column is one run per setting (20,000 round trips per
size, 2,000 at 1 MiB; `bw` default counts); the Mac columns are one run per
setting of 3,000 round trips or 2,000 messages, the Mac on extension 0.4.2,
the Mac measuring. A one-lane check pair followed every two-lane pair, and a
soak of 20 two-lane cycles toward the laptop ran with no stall.

Notes:

- At 51.2 KiB toward the Mac, two lanes gain nothing: the Mac's receive side
  waits for units that arrive out of order. On the Mac at 8 B two lanes cost
  0.79 µs; the laptop shows no such cost. Both are open.
- An earlier run toward the laptop (15:48 UTC, before the module's keep-one
  policy) read 1,139 to 2,408 MB/s at 1 MiB, 636 to 1,217 MB/s at 51.2 KiB
  and 50.7 to 35.2 µs one way at 51.2 KiB; the exchange after it blocked
  (the cause found and removed by the keep-one policy). The table holds the
  later figures.
- Without the end-to-end flow-control flags the desktop sends at about half
  the rate (659.5 against 1,150 MB/s at 1 MiB) and its receive side flagged
  damaged frames under a deep backlog: the flags stay on for AMD.

## 3. No-regression checks

Each check alternated the old and the new in one session (five to nine
rounds of 3,000 to 20,000 verified round trips, plus 1 MiB streaming) and
passed when the new one's difference lay inside the session's spread, with
no payload error.

- **Linux, the registered RDMA device**: the provider through the
  distribution's `libibverbs` against the module's earlier private interface
  and against the provider before each change, a Mac mini M1 as the peer
  (both Mac modes, trust levels 0 and 2, one lane and two): inside the
  spread at every size, at every step of the night. At 8 B in ring mode the
  newest build's median was the highest of the three in both of the night's
  sessions (6.41 and 6.43 against 5.8 to 6.2 µs) with ranges that overlap
  fully.
- **macOS, the ported library**: rdma-core's `libibverbs` ported with the
  provider against the engine's own front, between the two Mac minis: within
  21 ns at every size in ring mode, inside the spread kernel-mediated (night,
  0.3.0); within the gate's tolerance on 0.4.2 (section 1.1).
- **The AMD router**: the module's first run there against the module's
  previous generation the day before: 3.81 against 3.75 µs at 8 B, 44.1
  against 46.8 µs at 51.2 KiB (not alternated in one session).
- **Reliable against unreliable connected**: no difference beyond the
  scatter (51,200 B: 42.2 against 41.1 to 41.4 µs; 3.73 GB/s both; a Mac mini
  M1 and the laptop, ring mode).

## 4. The first message after a pause, with and without the keeper

2026-11-30 (measured by the Mac side's runs): one way at 8 B after 1 ms of
idle, the Mac's frame keeper off and on (on by default, 50 µs, only while the
owner polls; `docs/semantics.md`, "Keeping the path awake"):

| Pair | Mac's mode | Keeper off | Keeper on |
|---|---|---|---|
| two Mac mini M1 | ring | 4.29 µs | 2.85 µs |
| two Mac mini M1 | kernel-mediated | 10.71 µs | 4.58 µs |
| a MacBook Pro M5 Max to a Mac mini M1 | ring | 9.42 µs | 5.33 µs |
| a MacBook Pro M5 Max to a Mac mini M1 | kernel-mediated | 13.96 µs | 5.42 µs |
| a Mac toward the Linux desktop (AMD) | ring | 7.63 µs | 5.92 µs |
| a Mac toward the Linux desktop (AMD) | kernel-mediated | 7.56 µs | 5.58 µs |

The cost measured: no change in either end's processor time, about 0.6 MB/s
on the cable. For comparison, back to back with no pause the two Mac mini M1
gave 2.85 µs in ring mode and 5.21 µs kernel-mediated.

## 5. Copies: receiving straight into memory a Mac's GPU reads

2026-11-29, 23:51 to 00:02 UTC; a MacBook Pro M5 Max receiving from a Mac
mini M1 over one cable, both on extension 0.4.2, ring mode, one lane. On
Apple silicon a shared Metal buffer is host memory: registered as the
receive region (`newBufferWithBytesNoCopy` over the region's pages), it is
what the host interface writes into and what a Metal kernel reads in place.
Every message was checksummed by the GPU or the CPU and compared with the
sender's: all equal (133,700 messages over 20 runs).

**How much lands in place with zero copy** (`RDMANY_LINK_ZC=2` on the
receiver, bit 1 or 4 at the sender): the frames whose receive descriptors the
controller already holds when a message's first frame is read (about 255
with a full ring) are still copied from the extension's slots.

| Message | Bytes written by the controller straight into the Metal buffer |
|---|---|
| 64 KiB | 0 % |
| 1 MiB | 0.4 % |
| 1 MiB, a ring of 64 (`RDMANY_TB_RING=64`) | 75.4 % |
| 1 MiB, descriptors re-pointed 32 ahead (`RDMANY_TB_RESTEER=32`) | 77.6 % |
| 4 MiB | 75.1 % |

Streaming ran at 4.74 to 4.75 GB/s in every row: zero copy cost no
throughput. Without zero copy, the library's one copy (from the extension's
slot to the registered region) already writes GPU-visible memory, with no
second copy.

**What a copy costs, and what handing the data to the GPU costs** (p50, µs,
the receiver's own time from the receive completion; messages placed by the
library's one copy, no zero copy in these rows):

| Message | CPU copy into a separate buffer | GPU kernel committed after the completion | GPU kernel already running, spinning on a flag in shared memory |
|---|---|---|---|
| 4 KiB | 0.04 | 189 | 15.9 |
| 64 KiB | 0.54 | 211 | 23.6 |
| 1 MiB | 12.2 to 14.7 | 193 | 22.5 |
| 4 MiB | 50 | 521 | 36.0 |

The copy that zero copy saves is small next to the GPU's hand-over (about
150 to 200 µs per command buffer, 15 to 36 µs with a kernel already running);
a kernel that spins keeps GPU threadgroups busy while it waits.

## 6. Known costs

- **Trust level 0** (Linux's default): a command through the RDMA device's
  command path costs about 300 ns, one per burst sent and per batch of
  receives given back: 0.2 to 0.4 µs per message. Levels 1 and 2 pay nothing
  per message.
- **Completion events**: the engine's helper thread raises them; a sleeping
  consumer wakes up to about 1 ms after its completion. rdma-core's ping-pong
  with `-e` at both ends takes 3.5 to 3.6 ms per round trip (a Mac mini M1
  and the laptop; 4.0 to 5.0 ms between the two Mac minis), against tens of
  microseconds polled. A consumer that spins while busy and sleeps when idle
  does not see it.
- **The idle penalty** of the Linux controllers (section 1.3): the keeper
  removes most of it while the owner polls.

## How to reproduce

The tools are in this tree: `rdmany_perf` and rdma-core's stock examples
(Linux: `make provider-linux` puts static builds of both, with the provider,
in `build/provider-linux/`; `docs/building.md`), the kernel module and the
Mac extension. Start the server end first; the client connects to it over
TCP (port 18515, `-p` to change it) and then measures over the cable.
`benchmarks/scripts/` holds small wrappers; `benchmarks/scripts/README.md`
says what each does.

- **Section 1 and 2, latency**: server `rdmany_perf lat -d <device>`; client
  `rdmany_perf lat -d <device> -n 20000 -w 500 -v -s 8,4096,51200,1048576
  <server address>` (3,000 instead of 20,000 for the kernel-mediated Mac
  runs). `-R` on both ends swaps who measures. Repeat for rounds and take the
  median of the `p50=` values of the `R lat` lines.
- **Throughput**: server `rdmany_perf bw -d <device>`; client `rdmany_perf
  bw -d <device> -n 2000 -s 52429,1048576 <server address>`; with `-R` at
  both ends the server sends. The rate is `MBps=` in the `R bw` line, which
  the sending end prints.
- **Mac mode and lanes**: `RDMANY_TB_MODE=ring` on the Mac for ring mode;
  `RDMANY_LANES=-` or `RDMANY_LANES=-,11` at both ends; on Linux
  `RDMANY_TB_DOORBELL=post|ioctl|map` for trust levels 0, 1, 2.
- **Toward an AMD host**, read the root `README.md` ("What does not run, or
  not yet") first. The runs of sections 1.3, 1.4 and 2 left at least 15 s
  between the end of one process and the start of the next toward the AMD
  host, a rule of the bench that day, kept for comparable figures.
- **The A/B columns**: the engine's own front is `build/engine/rdmany_perf`
  (`make -C rdmany/engine`); the other column is `tools/diag/rdmany_perf.c`
  built against the verbs library (on Linux the static `build/provider-linux/
  rdmany_perf`; on macOS step 13 of the macOS gate builds it against the
  ported library, `rdma-core/macos/check-macos.sh`).
