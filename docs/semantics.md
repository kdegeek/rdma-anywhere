# Semantics: where an rdmany device differs from a network card

What a program written for rdma-core must know about the provider `rdmany`
in 0.2, and nothing else. Each line: the rule, then the setting if there is
one. Settings are environment variables read once by the provider;
`docs/environment.md` lists them all. A figure is given with the conditions
it was measured in, never as a promise.

## What the device offers

| Feature | Queue pair types | Notes |
|---|---|---|
| Send and receive, with or without immediate data | RC, UC, UD | "Queue pairs", "Datagram queue pairs" |
| RDMA Write, Write with immediate | RC, UC | "One-sided operations" |
| RDMA Read | RC | "One-sided operations" |
| Atomics: 64-bit fetch-and-add and compare-and-swap | RC | "Atomics" |
| Shared receive queues | RC, UC | "Shared receive queues" |
| The extended work-request interface (`ibv_create_qp_ex`, `ibv_wr_*`) | RC, UC | "The extended work-request interface" |
| Completion channels, completion events, asynchronous events | all | "Completion queues and events" |
| Address handles | UD | "Datagram queue pairs" |
| Loopback: a queue pair connected to its own device | RC, UC, UD | within one process only ("Loopback") |
| The connection manager, `librdmacm` | RC, UC, UD | Linux; on macOS it builds and is not yet validated. In user space, over an IP network between the hosts ("The connection manager") |
| A libfabric provider | | `FI_EP_RDM`, two-sided only ("libfabric") |
| Resending lost or damaged frames (stage R2) | the whole link | on by default on a single cable; off by default on joined cables ("Stage R2") |

Not in 0.2: memory windows, XRC, multicast, tag matching in the device,
`ibv_create_cq_ex`, resizing a completion queue or a shared receive queue,
completion moderation, dma-buf registration, masked or 32-bit atomics, and
two processes on one host sharing a cable ("Processes and cables").

## Queue pairs

- Reliable connected (RC), unreliable connected (UC) and unreliable datagram
  (UD). `RDMANY_RC=off` refuses RC; `RDMANY_UD=0` turns datagrams off at
  this end.
- **A reliable send completes with success only when the peer's library has
  taken the message into a posted receive**: a completion means the message
  is in the peer's receive, not only on its host. A one-sided write on a
  reliable queue pair completes once the peer has applied it.
- **A send waits until the peer has posted a receive**, for ever if none
  comes (an infinite "receiver not ready" retry, whatever `rnr_retry`
  says). After that, up to two further messages may leave ahead of the
  peer's receives on eager credits (two by default over a cable), and an
  unreliable one of them completes at once. `timeout` and `rnr_retry` are
  recorded, read back, and change nothing. `retry_cnt` counts only under
  stage R2 (below; 0 stands for 7).
- "Taken" is the peer application's poll; **while the peer's receive queue
  is armed for an event it is the next pass of the peer's helper thread
  after the arrival** (every 50 µs while a queue is armed,
  `RDMANY_LINK_EVENT_US`).
- **An unreliable send completes at the post.** Under stage R2 its frames
  are sent again when lost, like every frame of the link; without R2 a lost
  frame ends the link.
- **A queue pair comes up whether its application calls the library or not**
  once it is given its peer; the peer may send to it from that moment.
- **One setting decides what a failed queue pair does to its process**,
  `RDMANY_ON_LINK_LOSS` ("When a queue pair fails", below). Under the
  default, `abort`, the process stops with a message; under `error` the
  queue pair fails, its requests complete with errors and the process goes
  on. Queue pairs made through `librdmacm` or the libfabric provider behave
  as under `error` unless the setting is given explicitly.
- **A peer that never comes**: a send or a one-sided request that has
  waited 30 s (`RDMANY_PEER_WAIT_MS`) for a peer never heard fails the
  queue pair, and under the default the process stops. A queue pair with
  only receives posted is not failed by this bound.
- **A peer that closes in order** (its queue pair destroyed, or its process
  ended normally): a send posted after the close, a send waiting for the
  peer's receives when it left, or a reliable message sent and never taken
  fails the queue pair, and under the default stops the process. A queue pair
  that has only receives posted is not stopped: "After the peer's orderly
  close", below.
- **A peer that is lost** (killed, stopped, silent for 5 s:
  `RDMANY_LINK_KEEPALIVE_TIMEOUT_MS`): the queue pairs fail and, under the
  default, the process stops. The link is kept: the peer's next process is
  served on the same context ("A lost link", below). A card would say
  nothing to an unreliable queue pair.
- A queue pair the library failed reads as failed (`ibv_query_qp`, and the
  structure once a failed completion was polled).
- **Queue pair numbers are never reused at once**: a number is a generation
  and an index, and a new queue pair at an index takes another generation,
  so a peer's stale number never names it.
- **A queue pair that one end resets and binds again**, while its peer keeps
  its own unchanged, fails at the binding's wait with a line; to connect
  again both ends reset, or destroy and recreate, as on InfiniBand, where a
  one-sided reset also breaks the connection.

## Stage R2: lost or damaged frames are sent again

**What it does.** Every frame of a unit (a hello, a burst, a goodbye) is
counted in sequence; acknowledgements, padding and requests to send again
take no place in it. Every unit but a hello carries a check of its own,
CRC-32C. The receiver applies a unit only once its check is right, so
nothing is applied in part or twice. A frame that the link reports damaged,
a frame missing from the sequence, or a unit whose check fails makes the
receiver ask the sender to send again from the first frame it lacks. A unit
not acknowledged in time is sent again too (20 ms, `RDMANY_LINK_R2_RTO_MS`,
doubling up to 640 ms).

**Where it is on by default.**
- **On a single cable**, where its cost is small: +0.13 µs at 8 bytes and
  about 1 % of the throughput at 1 MiB between two Mac mini M1 over a
  40 Gb/s cable (the table below).
- **Off on two cables joined into one link**, where it was measured to
  cost about a third of the rate of large messages (35 % at 4 MiB, 30 % at
  64 KiB). There the default leaves the link without a resend: its first
  lost or damaged frame ends it, and the queue pairs on it see a lost link
  (`RDMANY_ON_LINK_LOSS`). Turning it on there costs that share of the rate
  of large messages; small messages do not feel it.
- `RDMANY_LINK_R2=1` or `=0` at both ends forces it on any link.

- It holds between two ends that both have it on. **One end with it off
  turns it off for the link, both ways**: that link gives up at its first
  lost or damaged frame, as without R2 (below). To force it, set
  `RDMANY_LINK_R2` at both ends so that both agree.
- It holds for the whole link: every queue pair on it, unreliable ones and
  datagram queue pairs included. There is no choice per queue pair.
- It holds between any two ends of 0.2, Mac or Linux, over one cable, two
  lanes, joined cables or a routed link whose cables carry it. It was run on
  real cables between two Macs and between two Linux hosts; not yet between
  a Mac and a Linux host.
- **Zero copy and R2 exclude each other.** An end with zero copy on
  (`RDMANY_LINK_ZC`, off by default) does not announce R2, so its links run
  without it. With R2 on, no end uses zero copy.
- A loopback queue pair ("Loopback") has no wire, loses nothing, and runs
  without it.

**What it costs when nothing is lost.** Measured one way between two Mac
mini M1 in ring mode: 0.2 with R2 off and with R2 on, and, for reference, a
build of the development line without R2's code. At 8 B and 4 KiB, the
median of five interleaved rounds per variant; at 51,200 B and 1 MiB, the
median of two rounds (re-checked on the 0.2.0 release candidate, 2026-12-06:
+0.21 µs at 8 B, +0.54 µs at 4 KiB, +6.04 µs at 51,200 B, within 2 %
throughput at 1 MiB).

| Message | Without R2's code (development line) | 0.2, R2 off | 0.2, R2 on | R2 on against R2 off | R2 on against no R2 code |
|---|---|---|---|---|---|
| 8 B | 2.75 µs | 2.79 µs | 2.92 µs | +0.13 µs | +0.17 µs |
| 4 KiB | 4.35 µs | 4.31 µs | 4.79 µs | +0.48 µs | +0.44 µs |
| 51,200 B | 17.95 µs | 18.01 µs | 24.04 µs | +6.03 µs | +6.09 µs |
| throughput at 1 MiB | 4.745 GB/s | 4.745 GB/s | 4.693 GB/s | -1 % | -1 % |

With R2 off, 0.2 is within the round-to-round spread of the build without
R2's code at 8 B and 4 KiB: turning R2 off removes its cost. These figures
are from a link the cable limits (a Mac mini M1's 40 Gb/s cable), which is
why R2 is on there by default. On a link faster than the processor's copy
and check, R2 sets the rate of large messages, which is why it is off there
by default: over two cables joined into one link it costs about a third of
the rate of large messages (MPICH
`osu_bw` in ring mode between two Mac mini M1 on 0.2.0, at the stripe's default
unit: 7,116 against 4,694 MB/s at 4 MiB, 34 %; 5,885 against 4,246 MB/s at
64 KiB, 28 %; 2026-12-07; verbs `rdmany_perf` at 4 MiB: 7,767 against 6,048 MB/s).

**What a sound cable shows.** No damaged frame in about 2.96 million frames
sent between an AMD USB4 Linux host and a MacBook Pro M5 Max over this
toolkit (2026-12-01).
Most of
R2's own cost is the check and the copy that R2 needs (zero copy off). The
check runs at the processor's CRC instruction on x86-64 (SSE4.2) and on
Apple silicon, and from a table elsewhere, about twelve times slower.
`RDMANY_LINK_R2_NOCHECK=1` at both ends sends units without their check, and
each end says so in a line: **for benchmarks only**, since a frame lost
inside a unit can then go unseen. Set at one end only, the check stays on
both ways.

**What it costs when frames are lost.** A damaged frame is reported in its
place and costs a request and a resend. A frame dropped at the end of what
one side sends is found only by the sender's time-out, 20 ms, because
nothing follows it to show the gap. Example: between an AMD and an Intel
Linux host over one cable, with a test build dropping one frame in 499 at
both ends, rdma-core's `ibv_rc_pingpong` passed with its data checked.

**Throughput under random loss**, as a share of the loss-free throughput:
- at one frame lost in 10,000, long runs read 88 to 99 %;
- at one in 1,000, about a quarter: medians of 21 % at 64 KiB and 24 % at
  1 MiB;
- at three in 1,000, about 3 to 4 %.

Measured on one Linux host's software cable (AMD Zen 5), two lanes,
reliable connected queue pairs, stage R2 on, with losses injected at random
at both ends by a test build, half as damaged frames and half as dropped
ones (2026-12-01).

**Limits of resending.**
- A unit tried more than `RDMANY_LINK_R2_RETRIES` times (7) gives the link
  up, as without R2. A link that loses a frame in every round is given up
  that way.
  At one frame lost in 1,000, no link was given up in 14 runs (about 8,000
  losses), and the throughput is about a quarter of the loss-free figure.
  At three in 1,000 it falls to about 3 to 4 %, and 1 run of 8 gave the link
  up after its retries; under the default policy both processes then stop.
- A reliable queue pair whose message is not taken while frames of its
  messages were reported lost more times in a row than its `retry_cnt`
  allows fails with "retry exceeded", through the failure policy. The link
  goes on for the other queue pairs, and the message may still reach the
  peer afterwards.
- One-sided requests count against no queue pair's `retry_cnt`: beyond the
  link's own limit the link is given up, failing them all.
- A unit names the queue pairs whose messages it carries by their index
  modulo 64. Past 64 queue pairs on one link, two whose indices agree
  modulo 64 share their count of losses, so one of them may fail "retry
  exceeded" for the other's unit (one its own message waits behind
  anyway).
- At its close an end stays up to 2 s to send again what its peer still
  lacks. A goodbye that is lost is not sent again: the peer then takes the
  closing process for lost rather than closed in order.
- The frames kept for a resend: `RDMANY_LINK_R2_FRAMES` (512; 64 to 4,096).

**Without R2** (by default on joined cables; on any link where one end sets
`RDMANY_LINK_R2=0`; or zero copy on): the first
frame lost or damaged gives the link up, every queue pair on it fails, and
under the default policy the process stops. Frames flagged by their CRC
were seen on an AMD USB4 host router receiving at full rate with
end-to-end flow control off, and on links with a marginal cable or
connector.

A pulled cable under a stream ends both processes with a message naming the
cause (tried between an Intel host and a Mac); the next pair works with no
action. Drops and damage injected on purpose by a test build, at both ends,
were carried through by R2 between two Mac mini M1 and between an AMD and
an Intel Linux host; with R2 off, one drop ended the link and the process,
as it must.

## One-sided operations

`IBV_WR_RDMA_WRITE`, `IBV_WR_RDMA_WRITE_WITH_IMM` and `IBV_WR_RDMA_READ`,
between two ends that both offer them. `RDMANY_RMA=0` turns them off at an
end, and with them send with immediate on RC and UC at that end
(`EOPNOTSUPP` at the post); a datagram queue pair keeps send with
immediate. A send with immediate asks nothing of the peer: it goes as a
send whose record carries the immediate.

| Opcode | Queue pairs | The requester's completion | At the responder |
|---|---|---|---|
| `IBV_WR_RDMA_WRITE` | RC, UC | RC: once the peer applied it; UC: once its frames left | the bytes land in the region; no receive is taken |
| `IBV_WR_RDMA_WRITE_WITH_IMM` | RC, UC | as a send (RC: the peer took it) | the bytes land, then a receive (one with no buffer will do) completes `IBV_WC_RECV_RDMA_WITH_IMM` with the immediate; `byte_len` is the length applied; the receive's buffer is not touched |
| `IBV_WR_SEND_WITH_IMM` | RC, UC, UD | as a send | `IBV_WC_RECV` with `IBV_WC_WITH_IMM` |
| `IBV_WR_RDMA_READ` | RC (UC: `EINVAL`) | once all the data is here | served from the region |

- **Sizes.** A write or a read moves up to 2^31 - 1 bytes, beyond the
  port's `max_msg_sz`, which bounds sends. Up to 8 entries; writes inline up
  to 256 bytes; an empty write (no entry) is accepted. A read's local
  entries must lie in regions with `IBV_ACCESS_LOCAL_WRITE`.
- **Reads and atomics at once**: `max_rd_atomic` and `max_dest_rd_atomic`
  up to 16 each way (0 is taken as 1); the device reports
  `max_qp_rd_atom` 16.
- **Order.** A queue pair's requests are applied in the order posted, and
  complete in that order. `IBV_SEND_FENCE` makes a request wait for the
  queue pair's earlier reads and atomics. A read fences nothing by itself,
  as on InfiniBand.
- **What a program polling memory sees.** Every byte of an earlier request
  is visible before any byte of a later one, and the last bytes of a write
  (at most 8) are stored after the rest of it. A reader polling the last
  byte, or a flag of 1, 2, 4 or 8 aligned bytes written by a write of its
  own, never sees it before the data posted ahead of it.
- **Within one write**, on an x86-64 target, the bytes become visible in
  ascending address order, as a card's DMA lands them, at no measured cost
  from 64 KiB to 1 MiB (smaller writes were not measured).
  **On an arm64 target (Apple silicon) they are not**: a protocol that polls
  a flag at the end of each line of a write (NCCL's LL128) needs
  `NCCL_PROTO=^LL128` toward such a target, or `RDMANY_LINK_ORDERED=1` at the
  target, which costs about 40 % of the copy rate on an M1. The reader must
  load the flag with acquire order on arm64.
- **Protection.** A region a peer may name needs a remote access flag;
  keys are random (an index and an 18-bit random tag, never the tag the
  index had before). The responder checks, in order: the queue pair (its
  state, its peer, the peer's current process), the shape of the request,
  the queue pair's access flags, the key, the protection domain, and the
  bounds, so that no answer tells a guesser that a key was valid. A new
  process at the far end never inherits an earlier one's access.
- **A refusal fails the queue pair at both ends**: the request completes
  `IBV_WC_REM_ACCESS_ERR` (key, address, length, access or protection
  domain) or `IBV_WC_REM_INV_REQ_ERR` (a read on an unreliable queue pair,
  too many reads, a malformed request), later requests are flushed, and
  the failure policy is told at both ends, unless the target's queue pair
  was in the error state already (its application moved it there, or its
  session ended): then only the requester fails (`IBV_WC_RETRY_EXC_ERR`)
  and only its policy is told, so a target never stops for a peer that
  raced a normal teardown. An unreliable queue pair drops a refused request
  and goes on, up to its 16th refusal, which fails it at the responder
  only (no refusal reaches an unreliable requester). **Under `abort` one
  refused request on a reliable queue pair stops both processes**; a server
  whose peers may be buggy or hostile runs with `RDMANY_ON_LINK_LOSS=error`.
- A read or an atomic whose queue pair fails before its data came never
  completes as a success, and nothing sent for it afterwards lands. A read
  or an atomic whose local region is deregistered completes
  `IBV_WC_LOC_PROT_ERR`, and nothing lands in that memory.
- **A peer that does not offer them**: the request completes
  `IBV_WC_REM_INV_REQ_ERR`, the queue pair fails, and the policy is told,
  with a line naming the missing feature.
- **Writes are copied by the target's processor**; nothing one-sided is
  placed by the controller. Once `ibv_dereg_mr` has returned, nothing lands
  in the region.
- **Who lands a write when the target calls no verb.** The data path is in
  the process. While a peer may reach this end's memory (a region and a
  queue pair that allow it) and has sent a one-sided request, the link's
  helper thread applies what arrives: it spins for 20 ms after the last
  activity (`RDMANY_RMA_SPIN_US`), then naps 50 µs at a time
  (`RDMANY_RMA_NAP_US`) for as long as a peer may write. A peer that never
  sends a one-sided request costs no helper wake-ups. `RDMANY_RMA_SPIN_US=inf`
  keeps one processor busy instead, for engines that poll a flag in memory;
  the quiet form, for a host that should stay quiet, is in "Keeping the
  path awake", with what each form costs.
- **Granting remote read makes this host send without its application.**
  On an AMD USB4 host router, where a peer that leaves with frames waiting
  in this host's transmit path can wedge this host's router, the read data
  waiting there is held to 32 frames: grant remote read only to peers you
  would let wedge that router ("AMD USB4 host routers").

## Atomics

- `IBV_WR_ATOMIC_FETCH_AND_ADD` and `IBV_WR_ATOMIC_CMP_AND_SWP` on a
  reliable queue pair, with one local entry of exactly 8 bytes in a region
  with `IBV_ACCESS_LOCAL_WRITE`, not inline (`EINVAL` otherwise, and on an
  unreliable queue pair). `RDMANY_ATOMIC=0` turns them off at an end; the
  rest of one-sided stays.
- At the responder, the region and the queue pair need
  `IBV_ACCESS_REMOTE_ATOMIC`. Such a region needs local write too, and an
  iova congruent to its address modulo 8 (`ibv_reg_mr_iova2` refuses
  otherwise, `EINVAL`). An address that is not a multiple of 8 is refused,
  `IBV_WC_REM_INV_REQ_ERR`.
- Each runs at its place among the queue pair's requests, as one CPU atomic
  instruction on the word itself. Atomics count with reads against
  `max_rd_atomic`, and `IBV_SEND_FENCE` waits for them.
- `atomic_cap` is `IBV_ATOMIC_GLOB`: atomic against every other CPU atomic
  on the word, from any queue pair, link or process, and from the
  responder's own threads. Not against plain stores or RDMA writes to the
  same word, as with any card.

## Shared receive queues

- `ibv_create_srq` (and `ibv_create_srq_ex` with a protection domain only),
  `ibv_modify_srq` with `IBV_SRQ_LIMIT`, `ibv_query_srq`, `ibv_destroy_srq`
  (`EBUSY` while queue pairs are attached), `ibv_post_srq_recv`. A resize
  (`IBV_SRQ_MAX_WR`), XRC and tag matching are refused. `RDMANY_SRQ=0`
  turns them off (the device then reports `max_srq` 0).
- Up to 1,024 queues per device, 4,096 receives each, 8 entries per receive.
- Queue pairs made with `init_attr.srq`, reliable or not: their own receive
  sizes read 0, and `ibv_post_recv` on them is refused (`EINVAL`).
- Events: `IBV_EVENT_SRQ_LIMIT_REACHED` when a receive taken leaves fewer
  than the armed limit, then disarmed; `IBV_EVENT_QP_LAST_WQE_REACHED` once
  per entry of an attached queue pair into the error state.
- **An empty queue**: a message that comes while the queue has no receive
  waits where it landed, and those behind it with it. A reliable sender's
  completion waits too (the infinite "receiver not ready" rule); an
  unreliable message is delivered late, where a card would drop it.
- **Sizes**: a message to a shared queue goes through the library's receive
  area (one copy at the receiver). The largest such message is one extent
  of that area: 8 MiB with the default settings. A message
  larger than the receive it takes completes `IBV_WC_LOC_LEN_ERR` at the
  receiver. Each queue pair's offers to its peer carry the largest receive
  posted so far: post the largest receives first.
- **Order**: each queue pair's messages are taken in its order; across queue
  pairs, in the order of the takes, with each poll starting one queue pair
  further on.
- **No receive of a shared queue is ever flushed because one of its queue
  pairs failed**: its receives belong to the others. A shared queue itself
  never fails (`IBV_EVENT_SRQ_ERR` is never raised).
- A receive whose region is deregistered after its post completes
  `IBV_WC_LOC_PROT_ERR` when a message takes it, nothing is written, and the
  queue pair that took it goes to the error state.

## The extended work-request interface

- `ibv_create_qp_ex` with `IBV_QP_INIT_ATTR_PD` and
  `IBV_QP_INIT_ATTR_SEND_OPS_FLAGS`; `ibv_qp_to_qp_ex` returns rdma-core's
  `struct ibv_qp_ex`. The operations offered: send; where this end offers
  one-sided operations (`RDMANY_RMA` not 0), send with immediate, RDMA
  Write, Write with immediate and Read; and with `RDMANY_ATOMIC` not 0,
  compare-and-swap and fetch-and-add. Any other operation (memory windows,
  invalidation, TSO, flush, atomic write) and any other `comp_mask` bit is
  refused, `EOPNOTSUPP`. On a datagram queue pair, `ibv_create_qp_ex` with
  send operations is refused (`EOPNOTSUPP`); without them it makes a plain
  queue pair.
- `wr_start` .. `wr_complete` is a critical region of the queue pair, all
  or nothing: a fault in a builder or setter is kept, and `wr_complete` then
  posts nothing and returns it; otherwise every request is checked as
  `ibv_post_send` would and all are posted in order, or none. The one
  exception: an inline request that must wait behind another send keeps a
  copy of its data, and with no memory for that copy the batch stops there
  with `ENOMEM`, the requests before it posted.

## Completion queues and events

- A completion queue with a completion channel can be armed. An event means
  a completion was waiting. `solicited_only` is taken as any completion;
  `comp_vector` is ignored. No `ibv_create_cq_ex`. With the helper thread
  turned off (`RDMANY_TB_HELPER_US=0`), a queue with a channel is refused.
- While a queue is armed, the links' helper threads run every 50 µs
  (`RDMANY_LINK_EVENT_US`) instead of their period (1 ms), and keep that pace
  for 10 ms after the last arm (`RDMANY_LINK_EVENT_HOLD_MS`). A send on a
  queue pair with a channel leaves at the post. On Linux an arm also wakes
  a dozing helper at once; on a Mac the first event after a long quiet can
  be up to a helper period late. Even on Linux the first event is not
  prompt: after 300 ms of quiet the measured wake-up was 74 to 118 µs for
  an unreliable queue pair and 179 to 297 µs for a reliable one (not yet
  explained).
- Typical cost, rdma-core's ping-pongs with `-e` and 4 KiB messages on one
  Linux host's software cable (a shared machine): 74 µs per iteration (RC)
  and 71 µs (UC), against 7 to 16 µs polled in the same runs. A consumer
  that only polls pays nothing.
- **Asynchronous events.** `IBV_EVENT_QP_FATAL` once per entry of a queue
  pair into the error state when the library fails it by itself (a lost
  link, a peer ended without a word, a peer that never came, a peer that
  broke the transport's rules); `IBV_EVENT_QP_ACCESS_ERR` or
  `IBV_EVENT_QP_REQ_ERR` at a responder that refused a one-sided request;
  the shared receive queues' two events above. None is raised for the
  peer's orderly close, nor for the application's own transitions. As with
  any rdma-core device, a queue pair's destroy waits until the events the
  program has read for it are acknowledged (`ibv_ack_async_event`); events
  it never read do not hold it.

## Datagram queue pairs

- **Address handles**: `ibv_create_ah`, `ibv_destroy_ah`,
  `ibv_init_ah_from_wc`, `ibv_create_ah_from_wc`; port 1 only; 16,384 per
  device (on Linux counted over every process of the host), and at most
  16,384 in one process across all its devices. With a GRH, the source GID's entry must exist and the destination
  must not be empty (`EINVAL`). Making a handle touches nothing of the
  cable.
- **Queue pairs**: `IBV_QPT_UD`. INIT takes the port, the P_Key index (0)
  and the QKey. A controlled QKey (bit 31 set) is refused with `EPERM`, as
  the kernel refuses it to an unprivileged process on Linux; on a Mac it is
  allowed only with `RDMANY_PRIVILEGED_QKEY=1`. A remote QKey with bit 31
  set sends the queue pair's own.
- **Sends**: `IBV_WR_SEND` and `IBV_WR_SEND_WITH_IMM`, inline up to 256
  bytes, up to 8 entries, **at most 4,096 bytes** (the port's MTU). A longer
  send is not sent and completes with success, as the InfiniBand
  specification requires; it is counted and said once per queue pair.
- **Receives**: the first 40 bytes of every receive are the GRH's place,
  written when the sender's handle had a GRH (`IBV_WC_GRH`); `byte_len` is
  40 plus the payload. Completions carry `src_qp`, `slid`, `sl` and
  immediate data.
- **Dropped at the receiver**, counted and never completed: no receive
  posted, an unknown queue pair number, a queue pair not ready to receive,
  another QKey, a receive too short (it stays posted).
- **Where a datagram goes**: to the far end of the address handle's cable
  (or joined link), whatever GID or LID the handle names. A datagram to
  this device's own address is delivered inside the process ("Loopback").
  Datagram queue pairs on routed links are not served yet.
- **What the receiver can trust**: the cable a datagram came over, shown as
  its source LID and GID. `src_qp`, the immediate data, `sl`, the flow label
  and the QKey are the sender's word: a peer writes them in user space, so
  no service may rely on a controlled QKey across a cable.
- **What our links give, never promised**: datagrams from one queue pair
  over one link arrive in order and are not lost while the link lives.
- **When something is not there**: a datagram sent while its link comes up
  waits up to 2 s (`RDMANY_UD_WAIT_MS`), then is dropped with a line; one
  sent toward a peer that left is dropped and counted; one sent toward a
  peer that takes no datagrams fails its queue pair
  (`IBV_WC_REM_INV_REQ_ERR`) and the policy is told. A lost link never
  stops a process for its datagram queue pairs: they have no peer to lose.
- **Counters** (Linux): the port's `hw_counters` (`rdma statistic show
  link <device>/1`): `ud_tx`, `ud_tx_drop`, `ud_rx`, `ud_rx_drop_no_recv`,
  `ud_rx_drop_qkey`, `ud_rx_drop_no_qp`, `ud_rx_drop_other`; and
  `qkey_viol_cntr` in `ibv_devinfo -v`.
- **A datagram queue pair claims its cable** at its first receive posted
  while ready to receive or to send, at ready-to-receive with receives
  posted, or at its first send. Creation and transitions alone claim
  nothing. Its claim, like a connected queue pair's, keeps other processes
  off that cable until the process closes its last context on that device
  (or ends): destroying the queue pair does not release the lane
  ("Processes and cables"). Its lane goes with its owner if it never heard
  its peer. A device-level listener that holds no lane is not in 0.2.

## Loopback

- A reliable or unreliable connected queue pair whose destination is its
  own device is connected to another queue pair of **the same process** on
  that device, or to itself. A real card and software RoCE allow this, and
  UCX relies on it for each rank's endpoint to itself. A datagram sent to
  this device's own address is delivered inside the process.
- This device's own address: its port LID, or a GID of its own table. On
  Linux GID entry 0, the host's, names this device only when the cable's
  far end is another host: across the software cable, GID 0 names the far
  end. Another device of the same host is never "this device".
- A loopback queue pair takes the cable's path through process memory,
  with every check a peer's request meets. It is not a fast path: what goes
  through it is copied as a cable's frames are, and a second helper thread
  serves it. A loopback queue pair never counts on the cable's link: losing
  the cable does not stop a process for its sake.
- **Toward a queue pair of another process on the same device**,
  ready-to-receive fails at once with `EINVAL` and a line. Two processes on
  one host use the two ends of a cable (the software cable on Linux).
- `RDMANY_LOOPBACK=0` refuses every loopback queue pair at ready-to-receive,
  with a line.

## The connection manager

Programs written to `librdmacm` (`rdma_resolve_addr`, `rdma_listen`,
`rdma_connect`, `rdma_accept`, `rdma_get_cm_event`) run on these devices on
Linux. On macOS it builds and is not yet validated: it has not passed its
checks there.

- **What it is**: rdma-core's own `librdmacm` with one patch
  (`rdmany/cm/patches/`): its kernel commands go to a connection manager in
  user space. Nothing changes in the kernel module.
- **Using it on Linux** is an opt-in: start the program with
  `LD_LIBRARY_PATH` naming the folder that holds this project's
  `librdmacm.so.1` (`rdma-core/linux/build-rdmacm.sh`). A program started
  without it gets the distribution's library, which sees no device of ours.
  Set it per program, never in a login shell. On a Mac it builds against
  the ported `libibverbs` (`rdma-core/macos/build-rdmacm.sh`) and is not yet
  validated.
- **The hosts need an IP network they share** (Ethernet, Wi-Fi, an
  overlay). The manager's messages travel there over TCP, not over the
  cable. A connection-manager port N is TCP port N + 10000; ports above
  55535 are refused with `EADDRNOTAVAIL`.
- **Which cable**: the connection manager proves the cable with the same key
  as the libfabric provider: the two hosts' Thunderbolt domain identifiers,
  joined. Every user of either host has it, and so does anyone who has seen a
  device listing, the `position` attribute or a kernel log of either host.
  On a Mac the identifiers are drawn anew at each restart; on a Linux USB4
  router half is fixed and the rest is the vendor's unique ID. Its client
  proves first, so a host that only reaches the listener learns nothing to
  guess against. A passive observer of a set-up, or a listener a client
  dials, does. The test cables have fixed keys. See `SECURITY.md` ("The
  cable's key"). The key never crosses the network, and the manager
  authenticates no user.
  A cable's key, which the connection manager and the libfabric provider
  use to check that both ends are on the same cable, changes when either
  Mac of the cable restarts. Programs still running on the other host must
  open their device again; until they do, the connection manager and the
  libfabric path refuse their connections (verified by code inspection and
  key-rotation checks across Mac reboots on 0.2.0).
- **Settings**: `RDMANY_CM=0` (no manager: `rdma_create_event_channel` fails
  with `ENODEV`); `RDMANY_CM_LISTEN` (`designated`, the default: the
  addresses designated on this host's devices; `any`; or a list);
  `RDMANY_CM_PEERS` (the source addresses a listener takes; any by default:
  **set it** on a network with hosts you do not control);
  `RDMANY_CM_TIMEOUT_MS` (30,000); `RDMANY_CM_DEVICES` (the devices it
  opens); `RDMANY_CM_DEBUG=1`.
- **Failures** come back as InfiniBand's: `REJECTED` with reason 8 (no
  listener), 3 (a full backlog) or the application's; `UNREACHABLE` with
  `-ETIMEDOUT` or `-ECONNRESET`; `ADDR_ERROR` when no common cable is found;
  `DISCONNECTED` at both ends for an orderly disconnect or a peer's end, and
  after about 16 s when the peer's host loses the network.
- **Queue pairs made through the manager do not stop the process.** The
  library marks every queue pair it creates (`rdma_create_qp`,
  `rdma_create_ep`) with `rdmanydv_qp_reads_status()`
  (`rdmany/include/rdmanydv.h`): a lost link, a peer that never came and a
  peer that closed fail that queue pair with errors and one line, and
  `DISCONNECTED` reports the peer's end. A lost link still stops the
  process when it also carries a queue pair that is not marked. **A program
  that ignores completion statuses must set `RDMANY_ON_LINK_LOSS=abort`
  itself**; an explicit setting holds for every queue pair.
- Responder resources may go up to the device's `max_qp_rd_atom`, 16.
  Private data: 56 bytes in a request (92 with `RDMA_PS_IB`), 196 in a
  reply, 148 in a reject, as the kernel's manager allows.
- Datagram identifiers (`RDMA_PS_UDP`) are answered; multicast joins end in
  `RDMA_CM_EVENT_MULTICAST_ERROR` (no multicast in 0.2).
- Not served: native InfiniBand addresses (`AF_IB`), path records,
  `rdma_getaddrinfo` through ibacm, connecting other cards' devices through
  this library, routed peers, `fork()` without `exec`.
- Each process that uses the manager opens a query-only context on every
  device of this project (or those of `RDMANY_CM_DEVICES`); a query-only
  context claims no cable.

## libfabric

`integrations/libfabric/` holds a libfabric provider, also named `rdmany`,
for libfabric's consumers (MPICH `ch4:ofi`, Open MPI `mtl ofi` and
`btl ofi`, fabtests). libfabric's own `verbs` provider takes only InfiniBand
and iWARP devices, so it never takes ours.

- A reliable-datagram endpoint (`FI_EP_RDM`) with `FI_MSG`, `FI_TAGGED`,
  `FI_DIRECTED_RECV`, `FI_MULTI_RECV`, `FI_SOURCE`, 8 bytes of remote
  completion data and 64 tag bits. **Two-sided only in 0.2**: no RMA and no
  atomics through libfabric (MPI's one-sided operations run in software).
- Every message rides an `IBV_WR_SEND` on a reliable queue pair. Queue pair
  numbers are exchanged over TCP on the device's designated address
  (`FI_RDMANY_ADDR`), with no connection manager.
- The provider marks its queue pairs with `rdmanydv_qp_reads_status()` and
  tells a link failure from an orderly close with `rdmanydv_qp_failure()`:
  a link failure (retries spent or peer taken for lost) completes pending
  sends and directed receives with `FI_EIO`, while a peer's orderly close
  completes them with `FI_ECONNRESET`, never as a process stop, unless
  `RDMANY_ON_LINK_LOSS` is set explicitly.
- Its settings and the MPI command lines are in its README.

## A lost link

| Question | Answer |
|---|---|
| What is a lost link | **the peer ended without a word** (its process is gone, another took its place, or nothing was heard from it for the keep-alive time-out): the peer is taken for lost and the link kept; **or the engine gave the link up**: frames lost or damaged beyond what stage R2 resends, or without R2; a sender without room for too long; a malformed hello; a frame of the peer that breaks the link's rules (an unknown operation, an answer to no request of this end, a one-sided operation this end did not announce, a peer window too small); a check of this library that stopped a one-sided store outside its region; an error reported by the link itself |
| What is not | the peer's orderly close (its goodbye frame), and a peer that never came: each fails the queue pairs concerned, under the same setting ("When a queue pair fails", below) |
| Who is stopped | a process with a reliable or unreliable connected queue pair on that link, counted from the queue pair's creation (once its context is bound to the cable) to its destruction, whatever its state (one already in the error state and not destroyed counts), unless every such queue pair is marked as reading its statuses (`librdmacm` and the libfabric provider mark theirs). Datagram and loopback queue pairs never count. A link with none stops nobody |
| The setting | `RDMANY_ON_LINK_LOSS=abort` (default): a message that names the device, the reason and the setting, then the process is aborted. `error`: the queue pairs go to the error state, their requests complete with errors, and the process goes on |
| After a lost link, with `error` | a peer taken for lost: the link is kept, and a queue pair made later on the same context comes up with the peer's next process. A link given up: it is not re-established, and a queue pair made later on the same context never comes up; close every context of the process on that device (and on any device joined with it), then open it again. (With the default policy the process has stopped.) |
| How fast an end learns that its peer ended without a word | with keep-alive at both ends (a frame at least every 200 ms, `RDMANY_LINK_KEEPALIVE_MS`), after the silence limit (`RDMANY_LINK_KEEPALIVE_TIMEOUT_MS`, 5 s by default). Toward a peer that does not keep alive, a sender learns only when it finds no room for `RDMANY_LINK_STALL_MS` (30 s by default); a receiver never does |
| At the process's exit | a link whose lock another thread holds is given up after about 100 ms, and its peer then loses this end at its keep-alive limit instead of seeing an orderly close |
| The price | a process stopped as a whole for longer than the limit (a debugger, a stop signal, a suspended machine) is taken for gone by its peers. A helper thread keeps the link alive while the application computes |

**Both ends.** A link given up at one end, or a peer taken for lost, fails
every queue pair at both ends whether the peer's process lives or not. The
end that gives up does so at once; the other end does so when nothing has
been heard from its peer for the keep-alive time-out (5 s through the
provider) plus one look of its link's progress. No word from the end that
gives up is needed. A peer killed before its first word is noticed within
30 s (`RDMANY_PEER_WAIT_MS`), and later ones within the keep-alive, about
7 s.

**Servers.** A plain verbs server that must outlive its clients sets
`RDMANY_ON_LINK_LOSS=error`, and destroys or reuses the failed queue pair.
Queue pairs made through `librdmacm` or libfabric already behave so. A
persistent server does not serve a client that comes right after another
client of it was killed ("Known limits of 0.2").

## When a queue pair fails

`RDMANY_ON_LINK_LOSS` applies to every failure of a queue pair that its own
application did not cause by destroying it, moving it to the error state or
resetting it.

- **`abort`, the default, is for programs that do not check completion
  statuses** (JACCL, MLX's distributed back end). The process stops with a
  message when one of its queue pairs fails because:
  - its link is lost (given up, or the peer ended without a word);
  - its peer never came;
  - its peer closed in order before it took a send of this queue pair (a
    send posted after the close, a send waiting for the peer's receives, a
    reliable message sent and never taken);
  - its peer closed in order while its receives were still waited on (the
    queue pair polled with receives posted) when the bound of
    `RDMANY_PEER_WAIT_MS` ran out;
  - under stage R2, a reliable message of its was not taken while its frames
    were reported lost more times in a row than its `retry_cnt` allows (the
    link goes on for the other queue pairs);
  - a one-sided request was refused, at either end on a reliable queue pair
    (but a target whose queue pair was in the error state already is not
    told), and on an unreliable queue pair at the responder only, at its
    16th refusal;
  - its peer offers no datagrams, no one-sided operations or no atomics,
    and this end sent one;
  - a message was larger than the receive it took, on a reliable queue pair
    (both ends: the sender's request `IBV_WC_REM_INV_REQ_ERR`, the
    receiver's `IBV_WC_LOC_LEN_ERR`);
  - a read's or an atomic's local region was deregistered before its data
    came (`IBV_WC_LOC_PROT_ERR`);
  - its peer runs another release of the library (another header version
    or layout).

  The message names what failed and says what `error` would do. On Linux
  the stop is `abort()`; on macOS the process exits with status 74, which
  leaves no crash report.
- **`error` is for servers and programs that check every status**: the queue
  pair fails, its requests complete with errors (a flush error, or "retry
  exceeded" for a reliable message that was lost) and the process goes on.
  llama.cpp's `ggml-rpc-server` runs this way
  (`integrations/llama.cpp/README.md`). RCCL should run under it too: set
  it explicitly, since nothing makes RCCL do so by itself.
- **Queue pairs marked by their owner** with `rdmanydv_qp_reads_status()`
  (every queue pair `librdmacm` and the libfabric provider create) fail as
  under `error`, unless `RDMANY_ON_LINK_LOSS` is set explicitly.
- **Nothing stops anybody** when a peer closes in order while this end has
  nothing of its own still to be taken and its receives are not waited on
  past the bound, or when the application moves its own queue pair to the
  error state, resets or destroys it. A server whose client leaves survives
  under both settings as long as it destroys the queue pair within the bound
  rather than sending on it; under `error` it survives in any case. A server
  under `abort` that polls a shared completion queue and keeps a departed
  client's queue pair, receives posted, past the bound is stopped: servers
  run with `error`.
- Why `abort` by default: a program that never reads a completion's status
  goes on computing without the data when its requests are flushed. Wrong
  results and no word of it were seen with JACCL (a queue pair whose peer
  never came) and with MLX (a rank whose process had ended normally).
- **After the exit walk.** A request posted after the library's own handling
  of the process's exit (from an exit handler registered after it, a C++
  static object's destructor, or another thread still running) is never
  completed, one-sided as two-sided: it waits without bound, and an exit
  handler that waits on one keeps the process from ending. Finish a
  program's RDMA work before it exits.

## After the peer's orderly close

- **A send posted after the close fails at once.** Before a send takes a
  credit, the engine looks whether the peer's close has reached this host (a
  few loads, no measurable cost); if it has, the send fails and the policy
  above applies.
- **A receive posted after the close is posted all the same.** A message
  that arrived before the close, on an eager credit, fills it; what arrived
  is delivered before the close is taken.
- **The quiet rule keeps receives for a bound, not for ever**
  (`RDMANY_ON_PEER_CLOSE`, quiet by default). While they are waited on (the
  queue pair polled with receives posted), they stay posted for the bound of
  a peer that is not there (`RDMANY_PEER_WAIT_MS`, 30 s by the provider's
  default), counted from the first poll after the close that finds receives
  posted, and started over whenever none are posted. Then a line says so and
  the policy decides: under `abort` the process stops (a stock JACCL took
  such a flushed receive as done and returned a stale buffer without a
  word); under `error` the receives are flushed with an error status. A
  receive merely posted and not waited on stops nobody.
  `RDMANY_ON_PEER_CLOSE=error` flushes them at once.
- **A reliable send whose acknowledgement has come is not under way** for
  the quiet rule, even while its completion is held back: the
  acknowledgement and the peer's close can arrive in the same window.
- A queue pair attached to a shared receive queue has no receive of its own
  to keep: it fails at once after what its peer sent before the close was
  taken, and nobody is told unless a send of it was under way.

What the quiet rule protects: rdma-core's `ibv_rc_pingpong` and
`ibv_uc_pingpong` keep hundreds of receives posted until the end, poll two
completions at a time and exit with status 1 at any completion that is not a
success, even one polled with their last good one. The end that finishes
second would otherwise poll receives flushed by the other end's goodbye.
These programs stop polling within milliseconds of their last completion,
far inside the bound; `rdmany_perf` synchronises both ends before tearing
down; servers learn of a client's departure from their own connection and
destroy the queue pair.

What is left: a program already waiting on a receive posted before its
peer's close, whose last send found a credit before the close arrived, is no
longer stuck for ever: under `abort` it stops after the bound if it still
polls; under `error` its receives are flushed then.

## Addresses

- One port. Its LID names the end of the cable (2 or 3), or with routing the
  node plus one.
- **Linux**: four GID entries. Entry 0 is the host's (`fe80::` and the
  host's identifier), the same on every device of a host. Entry 1 is an
  IPv4-mapped address, made up from the cable position (`169.254.x.y`)
  until root designates one through the device's `designated` attribute;
  entries 2 and 3 take further designated addresses. A designation is kept
  on the position (host interface and route): it survives a reset of the
  host interface and a change of the host cabled there; it is lost when the
  module is unloaded.
- **macOS**: the same form, except entry 0 is derived from `gethostuuid()`
  (stable across restarts of that Mac, whereas Linux draws 64 random bits per
  module load); designated addresses come from `RDMANY_DESIGNATED`.
- **Link layer and GID types**: on both systems the port's link layer is
  Ethernet and sysfs names each GID entry `"IB/RoCE v1"` (so `ibv_devinfo`
  displays `RoCE v1`). In `ibv_query_gid_ex()`, however, Linux returns
  `IBV_GID_TYPE_IB` (the module declares `RDMA_NODE_UNSPECIFIED`), whereas
  macOS returns `IBV_GID_TYPE_ROCE_V1` (rdma-core's sysfs fallback maps
  `"IB/RoCE v1"` on an Ethernet port to RoCE v1). Consequently, a consumer
  that scans `ibv_query_gid_ex()` for a RoCE v1/v2 entry by address (such as
  unmodified llama.cpp) finds a designated entry automatically on macOS, but
  on Linux needs an explicit index (`GGML_RDMA_GID=1` or llama.cpp patch 0003).
  No entry is RoCE v2 on either system.
- On a cable of its own a queue pair's peer is the other end, whatever
  address is given, unless the address names this device itself
  ("Loopback"). With routing (several hosts joined by cables) the address
  must be a node's.

## Keeping the path awake

The path between two hosts dozes when no frame passes, and the first message
after a pause pays for it. While a process polls, its link therefore keeps
the path awake. On a Mac it sends a small frame toward the peer after
every 50 µs of silence (`RDMANY_TB_KEEP_FRAME_US`; 0 turns it off). On
Linux the link's keeper (`RDMANY_TB_KEEPAWAKE`, `auto` by default) does, on
an AMD USB4 host router, a register write every 20 µs and a frame every
400 µs; on an Intel controller, a register read every 5 µs; elsewhere
nothing. A process that does not poll (asleep on a completion channel, or
between its polls) does nothing for it; the keep-alive that tells a lost
peer is separate and unchanged.
`benchmarks/README.md` has what it saves and what it costs.

**A one-sided target's helper.** A process whose memory a peer writes or
reads keeps a helper thread that serves those requests while the
application computes. When the exchange goes quiet, the helper spins
20 ms after the last activity, then naps 50 µs at a time for as long as a
peer may write: about 20,000 wake-ups a second. A steady exchange (every
few milliseconds) stays inside the spin. For a host that should stay quiet
(a laptop on battery), the quiet form ends the naps after a second; the
first write after a longer quiet then waits up to the helper's period.
Measured with a one-sided exchange check on one AMD desktop over the
software cable (so the figures are the helper's, not the cable's), 8 quiet
periods of 2.5 s per run, both ranks, a loaded host, 2026-12-01, the median
of each rank:

| Setting | The helper's CPU while idle, per process | First exchange after quiet, median (max) |
|---|---|---|
| default (naps for as long as a peer may write) | 1.2 to 1.3 % of a core, about 20,000 wake-ups a second | 112 to 199 µs (260 µs) |
| `RDMANY_RMA_NAP_MS=1000` (the quiet form: the naps end after a second) | 0.1 % of a core | 472 to 833 µs (3.8 ms) |
| `RDMANY_RMA_SPIN_US=inf` (spins for ever) | a whole core | 52 to 64 µs (340 µs) |

(Measured on the 0.2 development line; the RMA helper code is unchanged in 0.2.0.)

## Processes and cables

- **A lane joins exactly two processes**, one at each end of a cable, on one
  wire hop. At the direct verbs layer (`libibverbs`, UCX), one process uses a
  cable at a time at each end: a second process of the same host that brings a
  queue pair up on a cable whose lane another process holds is refused at
  ready-to-receive: the claim fails with `EBUSY`, the queue pair goes to the
  error state, the library says why in a line (`docs/troubleshooting.md`), and
  on Linux the kernel log says the claim "was refused: held".
- A second process can claim another wire hop (`RDMANY_TB_HOP`), but it then
  reaches only a process that holds the same hop at the other end.
- **A child made by `fork`** does not use its parent's devices; it may exec
  or end, and neither disturbs the parent; nothing refuses or reports a
  child's use of a device it inherited: such use is undefined and not
  tested.
- **Multi-rank MPI over one or more cables (libfabric provider, experimental).**
  Through the libfabric provider (`integrations/libfabric/`, used by MPICH
  `ch4:ofi` and Open MPI `mtl ofi` / `btl ofi`), multiple ranks on the same
  host share the host's cable(s) automatically via the pure-userspace
  `rdmany-muxd` helper (`FI_RDMANY_MUX=auto`, the default):
  - **Zero-overhead single-rank bypass vs mux latency:** when only one rank
    runs on a host (and `FI_RDMANY_MUX` is `auto` or `off`), no helper is
    spawned and the process uses the cable directly at native latency (4–5 µs
    at 8 B). When `rdmany-muxd` is active for multiple local ranks, each
    message traverses the local SPSC shared-memory ring and the helper process,
    raising small-message collective latency (for example, 91.7 µs for an 8 B
    `osu_allreduce` across 8 ranks on two Mac mini M1; `benchmarks/README.md`).
  - **Automatic activation:** when a launcher advertises more than one local
    rank (`PMI_LOCAL_SIZE`, `OMPI_COMM_WORLD_LOCAL_SIZE`, `PMIX_LOCAL_SIZE`,
    `SLURM_NTASKS_PER_NODE`, `MPI_LOCALNRANKS`, or `MV2_COMM_WORLD_LOCAL_SIZE`
    > 1), or when `FI_RDMANY_MUX=on` is set explicitly, the first rank spawns
    one per-UID `rdmany-muxd` helper (which owns the real cable endpoint and
    automatically inherits multi-cable aggregation `FI_RDMANY_JOIN=auto`), and
    every local rank attaches over a same-UID `0700` Unix socket (`SO_PEERCRED`
    on Linux, `getpeereid` on macOS) and unlinked lock-free SPSC shared-memory
    rings passed via `SCM_RIGHTS`.
  - **Isolation and lifecycle:** intra-host rank pairs exchange frames directly
    through the helper's SHM rings; remote pairs traverse the shared cable(s).
    Each client has a bounded 32 MiB overflow queue so a frozen (`SIGSTOP`ped)
    rank does not block active ranks, a killed (`SIGKILL`ed) rank is reaped
    immediately without disturbing survivors, and the helper exits cleanly
    after all clients disconnect (`FI_RDMANY_MUX_GRACE_MS`, default 500 ms).
  - Direct verbs programs (and UCX) still run **one rank per host per cable**
    (with threads inside it, such as hybrid WRF), or use separate cables / wire
    hops. Two processes of one host using direct verbs can talk to each other
    only over the two ends of a cable (the software cable on Linux).
- **When a process claims its lane**: a connected queue pair at
  ready-to-receive, a loopback one included; a datagram queue pair at its
  first need ("Datagram queue pairs"). Opening a device, querying it, and
  making protection domains, regions, completion queues and address
  handles claim nothing. The lane stays the process's until it closes its
  last context on that device, or ends: destroying the queue pairs does not
  release it.
- **Listing tools**: `ibv_devices`, `ibv_devinfo` and `rdmany_devinfo` claim
  no lane, and neither do `librdmacm`'s query-only contexts. **`ucx_info -d`
  does**: it makes a datagram queue pair with receives posted on every
  device, so while it runs it holds a lane on every cable of the host and
  keeps other processes off them. Any UCX program started with no device
  named does the same. Name the device (`UCX_NET_DEVICES=<device>:1`), and
  check an installation with `ibv_devinfo` or `rdmany_devinfo`, never with
  `ucx_info -d`. Once it exits it leaves no lane behind: a lane whose far end
  was never heard is not kept.
- On an AMD USB4 host router (and on the software cable) a lane its owner
  leaves behind is kept for the next process of the same wire hop, which
  adopts it (`keep_paths`). Elsewhere a lane is kept only while frames of
  its owner are still queued, and it is torn down once they have left.
  With the module of 0.2 a lane that never heard its peer (a listing
  tool's) is not kept: it goes with its owner.

## Limits

| | Linux | macOS |
|---|---|---|
| Queue pairs | 65,533 per device, counted over every process of the host; the next is refused with `ENOMEM` | 1,024 per device in a process; the next is refused with `ENOMEM` |
| Queue pairs toward one peer, in one process | the device's limit | the device's limit |
| Work requests per queue | 4,096 | 4,096 |
| Scatter entries per request (send, receive, read, shared receive queue) | 8 | 8 |
| Inline data | 256 bytes | 256 bytes |
| Largest send (`max_msg_sz`) | 16,773,120 bytes | 16,773,120 bytes |
| Largest write or read | 2^31 - 1 bytes | 2^31 - 1 bytes |
| Largest datagram | 4,096 bytes | 4,096 bytes |
| Reads and atomics at once per queue pair, each way | 16 | 16 |
| Memory regions | 4,096 per device, counted over every process; each up to 1 GiB (the module's `reg_max_mb`) | 4,096 per device in a process; each up to 1 GiB |
| Completion queues, entries each | 4,096, 1,048,576 | 4,096, 1,048,576 |
| Protection domains | 65,536 | 65,536 |
| Address handles | 16,384 per device, counted over every process; at most 16,384 in one process | 16,384 per device; at most 16,384 in one process |
| Shared receive queues | 1,024 per device, 4,096 receives each | 1,024 per device, 4,096 receives each |

- **The memory a host receives into from one peer.** Each queue pair offers
  its peer up to 82 posted receives at a time. A receive that is not placed
  straight into the application's memory takes room in a receive area of
  8 MiB per peer (`RDMANY_BOUNCE_LOG2`), shared by the process's queue pairs
  toward that peer. Receives beyond it are offered to the peer as room
  frees, and the library says so when a queue pair has had none offered for
  a second.
- Besides that area, a host keeps for each peer a table of 2 KiB per queue
  pair index (at most 128 MiB, for 65,533 queue pairs). On Linux it is
  locked page by page as its pages are first used, best effort (within the
  locked-memory limit); a Mac does not lock it. A peer's writes into pages
  that no binding of this end has backed are dropped, so a peer cannot make
  this host back the whole table.
- On Linux, registered memory counts against the locked-memory limit
  (`RLIMIT_MEMLOCK`); when that limit stops a registration the provider says
  so once, with the remedies (`docs/install-linux.md`, section 5). On a Mac
  nothing is pinned at registration and that limit is not consulted.

## Lanes

- A cable carries one link, over one or two lanes (two ring pairs of the
  host interface). Both ends agree on the lanes in their hellos; an end that
  cannot have its second lane goes on with one, with a line, never a
  failure. `RDMANY_LANES` overrides the default.
- A second lane is held toward a peer only where it pays: where one of the
  two ends' ring pairs add up (an AMD USB4 host router, which says so in its
  hello) and the other end holds it too. Two ends whose rings do not add
  (Intel Thunderbolt 4 controllers, Macs) keep one lane each and let the
  second go before anything was sent on it; such an end sends its own data
  on its first lane (`RDMANY_LANES_SPREAD`).
- **On an AMD USB4 host router the module puts no cap of its own on
  lanes**: toward a peer that holds a second lane, a cable carries two. The
  second lane is opened only where the module keeps just one of an owner's
  lanes between processes (`keep_one`). Root may cap a position
  (`lanes_max`).
- Small messages stay on the first lane while the link is idle
  (`RDMANY_LANES_HOME`), so a ping-pong's latency is one lane's.
- On a Mac, closing a device whose stripe opened two lanes takes about 175
  to 190 ms (two lane closes of 85 to 95 ms each), since the lane it lets go
  is closed with the link.
- One device per cable position: two cables to the same host are two links,
  unless both ends ask for one link over them
  (for example `RDMANY_JOIN_DEVICES=rdmany0,rdmany1`, the devices named in either
  order). Both ends must join for the second cable to carry anything. A join
  is refused, with a line, only where the system's facts prove the positions
  face different hosts (no host cabled, a different vendor or model at the
  far ends, a device named twice, two positions on the same two domains);
  otherwise the wire decides, and a cable
  whose far end is not the peer's carries nothing. Both ends rank the cables
  alike, by the cable's key. Up to four cables. Joining by itself
  (`RDMANY_JOIN=auto`) waits for a host identifier on the wire and is
  answered with a line and separate links.

### Two cables joined into one link

Two forms of aggregation exist:

- **Two lanes on one cable**, as above: held only where the two ends agree
  that a second ring pair pays.
- **Several cables between the same two hosts, joined into one link.**
  - **Automatic in the libfabric provider (`FI_RDMANY_JOIN=auto`, the default).**
    When neither `FI_RDMANY_DEVICES` nor `RDMANY_JOIN_DEVICES` pins a single
    device, the libfabric provider proves every local cable's key (salted
    per-session HMAC tags) during its TCP set-up handshake, intersects the
    cables shared with that peer in canonical key order, binds the domain's
    verbs context through `rdmanydv_set_join_devs()`, and logs
    `rdmany: auto-joined <dev0>+<dev1> (<k> cables)`. Set `FI_RDMANY_JOIN=off`
    (or `RDMANY_JOIN=off`) to opt out and keep one cable.
  - **Explicit in verbs programs.** Give the same setting at both ends, each end
    naming its own devices, in either order:

  ```sh
  export RDMANY_JOIN_DEVICES=rdmany0,rdmany1
  ```

  On a Mac the position form numbers the cables in the order of their keys,
  and a cable's key changes when either Mac restarts: with two cables,
  `rdmany0` and `rdmany1` may swap at a restart; with one cable the name is
  always `rdmany0`. Take the name from the device listing (`ibv_devices`) at
  each run, or let libfabric auto-join them.

**Measured**:
- MPICH over the project's libfabric provider, between two Mac mini M1 in
  ring mode (OSU micro-benchmarks, 0.2.0 release runs, 2026-12-07, R2 off by default on join).
- Bandwidth at 4 MiB: 7,435 MB/s over two auto-joined cables (7,116 MB/s with
  explicit `RDMANY_JOIN_DEVICES`) against 4,725 MB/s over one cable, 1.57 times.
  With R2 forced on (`RDMANY_LINK_R2=1`), 4,694 MB/s (−34 %).
- Latency at 8 bytes: 3.95 µs over two auto-joined cables against 4.12 to 5.05 µs over one.
- Verbs `rdmany_perf` at 4 MiB: 7,767 MB/s (R2 off) / 6,048 MB/s (R2 on).

**The stripe's unit** (`RDMANY_LANES_UNIT`, 2 frames by default). A link
over several lanes or cables deals a large message to them in units of
that many frames. A larger unit helps some links and hurts others, so the
default stays 2:
- the gain: on a join of two cables between two Macs, a unit of 8 lifts
  throughput by about 20 % with R2 on (4.87 to about 5.85 GB/s at 4 MiB,
  which leaves it about 25 % below R2 off instead of 35 %), and about 5 %
  with R2 off;
- the loss: from an AMD sender to a Mac on two lanes of one cable, a unit
  of 8 costs 22 to 28 % at 64 KiB against a unit of 2, and is level at
  1 MiB (medians of three runs in two orders, 2026-12-01; stripe-unit logic unchanged in 0.2.0).

**Limits**:
- **Automatic in libfabric, opt-in in raw verbs.** In MPI / libfabric,
  `FI_RDMANY_JOIN=auto` (default) joins all cables shared with the same peer
  automatically (`FI_RDMANY_JOIN=off` disables it). In raw verbs programs,
  two cables to one host stay separate unless `RDMANY_JOIN_DEVICES` is set or
  `rdmanydv_set_join_devs()` is called before the first queue pair connects.
- **One host and one peer.** Both cables must reach the same host.
  Two cables to different hosts are never joined, because both ends must prove
  every shared cable's key and agree on the lanes.
- **No gain in latency.** Small messages go on one lane.
- **The resend stage is off by default on a multi-cable join on hosts whose rings
  do not add (such as Macs)**, where turning it on costs about a third of the
  rate of large messages (34 % at 4 MiB, 28 % at 64 KiB, two Mac mini M1): a
  lost or damaged frame ends the link. `RDMANY_LINK_R2=1` at both ends turns it
  on ("Stage R2"): set `RDMANY_LINK_R2=1` at both ends to force it on (recommended
  on AMD USB4 multi-cable joins when frame protection is needed).
- **On a Mac, use ring mode for a join.** In kernel-mediated mode a joined
  link is currently slower than one cable (2.0 against 3.7 GB/s), a known
  fault.
- **Before you plug a second cable between two Macs**, take their
  Thunderbolt ports out of macOS's Thunderbolt Bridge, which would
  circulate broadcast packets between the two ports without end. The
  install script does it unless it was run with `keep-bridge`; otherwise
  `sudo rdmany_tb_bridge free` on each Mac (`docs/install-macos.md`,
  section 7).

## AMD USB4 host routers (Linux module)

The maker states that such a router's transmit side can stop when a path is
deactivated while frames are queued. What the module and the engine do about
it, each a parameter of the module (`docs/building.md`) unless said:

- Two lanes (two ring pairs) per cable where the peer holds a second lane
  ("Lanes" above). A second ring pair once made toward an Intel host while
  the first ran was seen to receive nothing (with end-to-end flow control)
  or to wedge its transmit side (without), until the host interface was
  reset; the module tears a drained second lane down at its owner's
  release toward a peer that does not keep it (`keep_one`), and never keeps
  a lane beside an owned one.
- Nothing is deactivated over queued frames: a lane left with frames queued
  is parked, and the next process of the same geometry adopts it once those
  frames have left. Until then its claim is refused (`EAGAIN`), and the
  library tries again for 5 s (`RDMANY_TB_ADOPT_WAIT_MS`) before giving up
  with a line.
- A drained lane outlives its owner (`keep_paths`, on by default there).
- At an adoption, a kept transmit ring whose count of frames would stall the
  first exchange toward a peer with a new receive ring is enabled anew
  (`restart_tx`, on by default there; never toward a peer that says it
  keeps its ring).
- Of one owner's lanes only the first is kept toward a peer that makes its
  rings anew (`keep_one`, on by default there): a second lane kept toward a
  peer that no longer has its path wedged the host interface both ways.
- A kept lane never stands beside a lane that another process owns: it is
  torn down, drained, when another lane is claimed. A kept lane whose far
  end was gone for more than a few seconds was seen to block the router's
  other ring pair until it was torn down.
- A transmit side that stands behind queued frames for `stall_ms` (2 s)
  while the peer's frames arrive is reported (a kernel line, the device's
  `stall` attribute), and so is a receive ring that stands while its host
  is heard on another ring.
- The module can reset a host interface it finds stuck (`auto_reset`: 0,
  off, by default; 1 asks; 2 does it). Before a reset its processes are told
  their lane ended, with that reason. A reset drops every link of that host
  interface, the system's own included. `auto_reset=auto` applies a rule
  by what the host interface carries: 2 on an AMD router that carries only
  links to other hosts, 0 once it carries a device.
- An engine on a position that may not send a lane's first frame (an AMD
  router's, by the module's default) sends nothing toward a peer that has
  gone until it says hello again, so that nothing of it is left queued at
  its close. Under stage R2, a resend round lets at most 32 frames of this
  end wait in the transmit path, and so do one-sided read answers.
- End-to-end flow control stays on: without it such a router sent at half
  the rate, and received frames flagged by their CRC on a deep backlog.
- One lane's rate depends on the direction. Measured on one cable between
  such a router and an Intel Thunderbolt 4 host on 0.2.0 (2026-12-07, R2 on):
  the AMD router sending, 1.36 to 1.42 GB/s; the Intel host sending into the
  AMD router, 2.83 to 2.99 GB/s (two-lane default: 1.32 / 3.06 GB/s at 1 MiB).
- Still open: a cable pulled while frames are queued or a stream runs left
  the router waiting until its host interface was reset (unbind, function
  reset, bind); with nothing queued a pull needed nothing.
- On an AMD USB4 host router, a process that holds a lane toward a host that
  has no lane on that cable (a datagram listener, or `ucx_info -d` while it
  runs) keeps the router's other ring pair from working until it exits; name
  the device for UCX (`UCX_NET_DEVICES`) and check an install with
  `ibv_devinfo` or `rdmany_devinfo`, which hold no lane.

## Known limits of 0.2

- **A client that comes right after a killed one.** A persistent server does
  not serve a client that connects right after another client of it was
  killed: that client fails at its peer-wait bound (30 s,
  `RDMANY_PEER_WAIT_MS`), with a line that says why. A client that comes
  after another one ended in order is served.
- **A rare stall on AMD USB4 hosts.** On a host with an AMD USB4 host
  interface, the connection made right after a peer program was killed may,
  rarely, stop sending in its first second. On our bench this happened in 1
  of 167 such connections, toward a MacBook Pro (2026-12-02); no cause is
  claimed. That connection fails at both ends within a few seconds, each end
  with a line (about 2.5 s at the AMD end, 5 s at the other). The next
  connection can fail too, until the stuck frames leave, up to about 20 s
  later; a retry after that works.
- **A request posted after the exit handling is never completed** ("After
  the exit walk", in "When a queue pair fails"): finish a program's RDMA work
  before it exits.
- **Test-only names read by plain builds.**
  Ten environment names meant for the tests are read by plain builds:
  `RDMANY_TEST_RMA_BYPASS`, `RDMANY_TEST_HDR_VERSION`,
  `RDMANY_TEST_HDR_LAYOUT`, `RDMANY_TEST_NO_PAGE_WAIT`,
  `RDMANY_TEST_QPN_INDEX_BITS`, `RDMANY_TEST_NO_OPEN_BRINGUP`,
  `RDMANY_TEST_RMA_SRC`, `RDMANY_TEST_WEDGE_MS`,
  `RDMANY_TEST_GLUE_EVENT_COUNT`, `RDMANY_TEST_DEVINFO_ROOT` (the last in
  `rdmany_devinfo`). Setting one changes only the process that sets it; do not
  set them. They move under the testing build in an update.
- **One process per cable**, so one MPI rank per host ("Processes and
  cables").

## Differences between Linux and macOS

- Memory registration: on Linux the kernel refuses access bits it does not
  know, and a region whose address and I/O address differ within a page;
  macOS accepts both. Both refuse a region whose end wraps past zero.
- Queue pairs and regions: on Linux the module numbers them per device,
  over every process of the host (65,533 queue pairs, 4,096 regions); on
  macOS the library does, per device in each process (1,024 queue pairs,
  4,096 regions).
- Completion events: on Linux an arm wakes a dozing helper thread at once;
  on macOS the first event after a long quiet can be up to a helper period
  late.
- Designated addresses: on Linux root writes them to the device's
  `designated` attribute; on macOS each process reads `RDMANY_DESIGNATED`
  ("Addresses"). Both report an Ethernet link layer; `ibv_query_gid_ex()`
  reports `IBV_GID_TYPE_IB` on Linux and `IBV_GID_TYPE_ROCE_V1` on macOS.

## macOS only

- Completion events: a channel descriptor that the application closes
  itself with `close()` rather than `ibv_destroy_comp_channel()`, while
  queues are on it, is not held open as on Linux: its number may be handed
  out again, and its queues' events are lost.
- `ibv_fork_init()` answers 0 ("not needed") unless zero copy is asked
  (`RDMANY_LINK_ZC`).
- A device's default name follows its port's network interface
  (`rdma_<enX>`) and stays the same after a restart. A name given to a
  cable by its domain UUIDs (`RDMANY_DEVICE_NAMES=<UUID>=<name>`) holds only
  until either Mac of that cable restarts: a Mac's Thunderbolt domain UUIDs
  change at each restart, so such a map must be made again afterwards
  (`system_profiler SPThunderboltDataType` prints each port's domain UUID as
  `Domain UUID`).
- `RDMANY_DEVICE_NAMES=position` gives the names `rdmany<N>`. On a Mac the
  position form numbers the cables in the order of their keys, and a cable's
  key changes when either Mac restarts: with two cables, `rdmany0` and
  `rdmany1` may swap at a restart; with one cable the name is always
  `rdmany0`. Take the name from the device listing (`ibv_devices`) at each
  run.
- Which end of a cable is end 1 can change from one boot of a Mac to the
  next. Do not hard-code an end number or a LID; read them with
  `ibv_devinfo` at each run.
- Lanes follow the rule above: between two Macs one lane; toward an AMD
  host two, the AMD end's ring pairs adding up.
- Toward a Linux host, set the wire hop at the Mac's end
  (`RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10`): the Mac picks its first free
  hop and the Linux module uses 10 (`docs/troubleshooting.md`).
- MPI on a Mac goes through the libfabric provider: UCX has no macOS
  support.
- A Mac as a routing node or relay on real cables has not run through the
  ported library, and the environment rewrite routing relies on is not
  thread-safe.
- Under the default policy a stopped process exits with status 74 (no crash
  report).
- `RDMANY_BRIDGE_CHECK=0`: skip the look at the Thunderbolt Bridge made at
  the first device a process opens, and its line (`docs/install-macos.md`,
  section 7).

## Later

- Many processes per host sharing a cable, and a device-level listener so
  that a listening datagram queue pair holds no lane.
- Queue pairs of two processes on one device (loopback across processes).
- Memory windows, XRC, multicast, `ibv_create_cq_ex`, resizing completion
  queues, completion moderation, dma-buf registration.
- RMA and atomics through the libfabric provider.
- The connection manager's messages over the cable, for hosts with no IP
  network between them.
- Zero copy under stage R2, and a probe that finds a frame lost at the end
  of a burst sooner than the 20 ms time-out.
- The helper thread blocking in the kernel until the receive ring's
  interrupt, which would remove its wake-ups and the millisecond of an
  event.
