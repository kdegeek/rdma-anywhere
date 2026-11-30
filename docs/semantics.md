# Semantics: where an rdmany device differs from a network card

What a program written for rdma-core must know, and nothing else. Each line:
the rule, then the setting if there is one. Settings are environment
variables read once by the provider; `docs/environment.md` lists them all.

## Queue pairs

- Unreliable connected (UC) and reliable connected (RC) only. No RDMA Write
  or Read, no atomics, no shared receive queue, no datagrams, no memory
  windows.
- **Reliable connected is a first stage**: a send completes with success
  only when the peer's library has taken the message into a posted receive.
  Nothing is retransmitted: a damaged frame ends the link and the queue pair
  fails ("retry exceeded" for what was sent and not taken). `timeout`,
  `retry_cnt`, `rnr_retry` and the atomics depths are recorded and read
  back, and change nothing. `RDMANY_RC=off` refuses the type.
- "Taken" is the peer application's poll; **while the peer's receive queue
  is armed for an event it is the message's arrival**, as on a card.
- **A send with no receive posted at the peer waits**, for ever (an
  infinite "receiver not ready" retry, whatever value is set).
- **A queue pair comes up whether its application calls the library or not**
  once it is given its peer; the peer may send to it from that moment.
- **One setting decides what a failed queue pair does to its process**,
  `RDMANY_ON_LINK_LOSS` ("When a queue pair fails", below). Under the
  default, `abort`, the process stops with a message; under `error` the
  queue pair fails, its requests complete with errors and the process goes
  on. The three cases below say when it applies.
- **A peer that never comes**: after 30 s with nothing heard from it
  (`RDMANY_PEER_WAIT_MS`) the queue pair fails, and under the default the
  process stops.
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

## The reliable stage and its limits

- In order, no silent loss, success only once the peer has taken the
  message; the queue pair fails at the first damaged frame.
- What a damaged frame costs: the link is given up, every queue pair on it
  fails, and with the default setting the process stops (seen once on an
  AMD USB4 host router receiving at full rate with end-to-end flow control
  off: a frame flagged by its CRC). A retransmitting stage is not in this
  tree.
- A pulled cable under a stream ends both processes with a message naming
  the cause (tried between an Intel host and a Mac); the next pair works
  with no action. Not tried yet: a damaged frame injected on purpose.

## A lost link

| Question | Answer |
|---|---|
| What is a lost link | **the peer ended without a word** (its process is gone, another took its place, or nothing was heard from it for the keep-alive time-out): the peer is taken for lost and the link kept; **or the engine gave the link up** (frames lost or damaged, a sender without room for too long, a malformed hello, an error reported by the link itself) |
| What is not | the peer's orderly close (its goodbye frame), and a peer that never came: each fails the queue pairs concerned, under the same setting ("When a queue pair fails", below) |
| Who is stopped | a process that has queue pairs on that link at that moment. A link with none stops nobody |
| The setting | `RDMANY_ON_LINK_LOSS=abort` (default): a message that names the device, the reason and the setting, then the process is aborted. `error`: the queue pairs go to the error state, their requests complete with errors, and the process goes on |
| After a lost link, with `error` | a peer taken for lost: the link is kept, and a queue pair made later on the same context comes up with the peer's next process. A link given up: it is not re-established, and a queue pair made later on the same context never comes up; close and reopen the device. (With the default policy the process has stopped.) |
| How fast an end learns that its peer ended without a word | with keep-alive at both ends (a frame at least every 200 ms, `RDMANY_LINK_KEEPALIVE_MS`), after the silence limit (`RDMANY_LINK_KEEPALIVE_TIMEOUT_MS`, 5 s by default). Toward a peer that does not keep alive, a sender learns only when it finds no room for `RDMANY_LINK_STALL_MS` (30 s by default); a receiver never does |
| The price | a process stopped as a whole for longer than the limit (a debugger, a stop signal, a suspended machine) is taken for gone by its peers. A helper thread keeps the link alive while the application computes |

## When a queue pair fails

`RDMANY_ON_LINK_LOSS` applies to every failure of a queue pair that its own
application did not cause by destroying it, moving it to the error state or
resetting it.

- **`abort`, the default, is for programs that do not check completion
  statuses** (JACCL, MLX's distributed back end). The process stops with a
  message when one of its queue pairs fails because its link is lost (given
  up, or the peer ended without a word), because its peer never came,
  because its peer closed in order before it took a send of this queue pair
  (a send posted after the close, a send waiting for the peer's receives, a
  reliable message sent and never taken), or because its peer closed in
  order while its receives were still waited on (the queue pair polled with
  receives posted) when the bound of `RDMANY_PEER_WAIT_MS` ran out. The message names what failed and
  says what `error` would do. On Linux the stop is `abort()`; on macOS the
  process exits with status 74, which leaves no crash report.
- **`error` is for servers and programs that check every status**: the queue
  pair fails, its requests complete with errors (a flush error, or "retry
  exceeded" for a reliable message that was lost) and the process goes on.
  llama.cpp's `ggml-rpc-server` runs this way
  (`integrations/llama.cpp/README.md`).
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
  the policy decides: under `abort` the
  process stops (a stock JACCL took such a flushed receive as done and
  returned a stale buffer without a word); under `error` the receives are
  flushed with an error status. A receive merely posted and not waited on
  stops nobody. `RDMANY_ON_PEER_CLOSE=error` flushes them at once.
- **A reliable send whose acknowledgement has come is not under way** for
  the quiet rule, even while its completion is held back: the
  acknowledgement and the peer's close can arrive in the same window.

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

## Completion queues and events

- A queue with a completion channel can be armed. An event means a
  completion was waiting; it comes within the link's helper period (1 ms,
  `RDMANY_TB_HELPER_US`) of the completion; a consumer that only polls pays
  nothing. `solicited_only` is taken as any completion; `comp_vector` is
  ignored. No `ibv_create_cq_ex`. With the helper thread turned off, a queue
  with a channel is refused.
- A sleeping consumer therefore wakes up to about 1 ms late: a ping-pong that
  waits on events costs milliseconds per round trip, where polling costs
  microseconds.

## Addresses

- One port.
- **Linux**: GID entries are typed as InfiniBand's, never RoCE: a consumer
  that searches for a RoCE entry by address finds none and must be given the
  index (index 1; root can designate an IPv4 address there through the
  device's `designated` attribute).
- **macOS**: `ibv_query_gid_ex()` types the link-local entry and each
  designated entry RoCE v1 (designated addresses come from
  `RDMANY_DESIGNATED`), so a consumer's automatic match by address (llama.cpp's
  for instance) finds them.
- On a cable of its own a queue pair's peer is the other end, whatever
  address is given. With routing (several hosts joined by cables) the
  address must be a node's.

## Keeping the path awake

The path between two hosts dozes when no frame passes, and the first message
after a pause pays for it. While a process polls, its link therefore sends a
small frame toward the peer when nothing else has left for a while: on a Mac
every 50 µs of silence (`RDMANY_TB_KEEP_FRAME_US`; 0 turns it off), on Linux
the link's keeper (`RDMANY_TB_KEEPAWAKE`, on by default). A process that does
not poll (asleep on a completion channel, or between its polls) sends nothing
for it; the keep-alive that tells a lost peer is separate and unchanged.
`benchmarks/README.md` has what it saves and what it costs.

## Limits

- Seven queue pairs connected to one peer per process; the eighth fails at
  ready-to-receive with a message.
- The memory a host receives into from one peer is 32 MiB by default, shared
  by the queue pairs of a process toward that peer
  (`RDMANY_LINK_WINDOW_LOG2`); receives posted beyond it are offered to the
  peer as room frees, and the library says so when a queue pair has none
  offered.
- Largest message 16,773,120 bytes; 256 bytes inline; 4 scatter entries;
  4096 work requests per queue; 1,024 queue pairs per device (the 1,025th is
  refused with `ENOMEM`).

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
  on its first lane (`RDMANY_LANES_SPREAD`). On an AMD router the second
  lane is opened only where the module keeps just one of an owner's lanes
  between processes (`keep_one`).
- Small messages stay on the first lane while the link is idle
  (`RDMANY_LANES_HOME`), so a ping-pong's latency is one lane's.
- One device per cable position: two cables to the same host are two links,
  unless both ends ask for one link over them
  (`RDMANY_JOIN_DEVICES=rdmany0,rdmany1`, the devices named in either
  order). Both ends must join for the second cable to carry anything. A join
  is refused, with a line, only where the system's facts prove the positions
  face different hosts (no host cabled, a different vendor or model at the
  far ends, a device named twice); otherwise the wire decides, and a cable
  whose far end is not the peer's carries nothing. Both ends rank the cables
  alike, by the cable's key. Up to four cables. Joining by itself
  (`RDMANY_JOIN=auto`) waits for a host identifier on the wire and is
  answered with a line and separate links.

## AMD USB4 host routers (Linux module)

The maker states that such a router's transmit side can stop when a path is
deactivated while frames are queued. What the module and the engine do about
it, each a parameter of the module (`docs/building.md`) unless said:

- Nothing is deactivated over queued frames: a lane left with frames queued
  is parked, and the next process of the same geometry adopts it.
- A drained lane outlives its owner (`keep_paths`, on by default there).
- At an adoption, a kept transmit ring whose count of frames would stall the
  first exchange toward a peer with a new receive ring is enabled anew
  (`restart_tx`, on by default there; never toward a peer that says it
  keeps its ring). Measured: 30 quick restarts (2 to 5 s apart), 23 of them
  restarted at adoption, no stall; 332 adoptions under llama.cpp's
  connections, no stall.
- Of one owner's lanes only the first is kept toward a peer that makes its
  rings anew (`keep_one`, on by default there): a second lane kept toward a
  peer that no longer has its path wedged the host interface both ways.
- A transmit side that stands behind queued frames for `stall_ms` (2 s)
  while the peer's frames arrive is reported (a kernel line, the device's
  `stall` attribute); nothing else is done to it.
- The module can reset a host interface it finds stuck (`auto_reset`: 0,
  off, by default; 1 asks; 2 does it). Before a reset its processes are told
  their lane ended, with that reason.
- An engine on a position that may not send a lane's first frame (an AMD
  router's, by the module's default) sends nothing toward a peer that has
  gone until it says hello again, so that nothing of it is left queued at
  its close.
- End-to-end flow control stays on: without it such a router sent at half
  the rate, and received frames flagged by their CRC on a deep backlog.
- Still open: a cable pulled while frames are queued or a stream runs left
  the router waiting until its host interface was reset (unbind, function
  reset, bind); with nothing queued a pull needed nothing.

## Differences between Linux and macOS

- Memory registration: on Linux the kernel refuses access bits it does not
  know, and a region whose address and I/O address differ within a page;
  macOS accepts both.
- Region keys: on Linux at most 4,096 per device; on macOS up to 16,383 per
  process. Both report `max_mr` 4096.

## macOS only

- Completion events: an event for a queue then destroyed, destruction that
  does not wait for the acknowledgements, and a channel descriptor that the
  application closes and that may then be handed out again, are open cases.
- `ibv_fork_init()` answers 0 ("not needed") unless zero copy is asked
  (`RDMANY_LINK_ZC`).
- Lanes follow the rule above: between two Macs one lane; toward an AMD
  host a Mac holds the second lane and sends on its first.
- A Mac as a routing node or relay on real cables has not run through the
  ported library, and the environment rewrite routing relies on is not
  thread-safe.
- Under the default policy a stopped process exits with status 74 (no crash
  report).

## Later

- The helper thread blocking in the kernel until the receive ring's
  interrupt, which would remove its thousand wake-ups a second and the
  millisecond of an event.
- Retransmission; one-sided operations; a connection manager.
