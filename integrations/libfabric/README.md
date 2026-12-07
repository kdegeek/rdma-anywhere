# libfabric provider `rdmany`

A libfabric provider for rdma-anywhere's devices, so that libfabric's
consumers (MPICH `ch4:ofi`, Open MPI `mtl ofi` and `btl ofi`, aws-ofi-nccl,
fabtests) can run over Thunderbolt/USB4 cables. libfabric's own `verbs`
provider takes only devices whose transport is InfiniBand or iWARP, so it
never takes ours.

**Status: step 1, two-sided only.** A reliable-datagram endpoint
(`FI_EP_RDM`) with `FI_MSG`, `FI_TAGGED`, `FI_DIRECTED_RECV`,
`FI_MULTI_RECV`, `FI_SOURCE`, 8 bytes of remote CQ data and 64 tag bits;
no RMA and no atomics yet. Validated on Linux and macOS over real and simulated cables.

## How it works

- It **rides the verbs API**: every message is an `IBV_WR_SEND` on an RC
  queue pair, with a 32-byte header of the provider's own at the head of the
  payload (`prov/rdmany/src/rdmany_fi.h`). It uses no number of the engine's
  wire. The verbs library is opened with `dlopen`
  (`FI_RDMANY_VERBS_LIB`): the distribution's `libibverbs` with our verbs
  provider on Linux, the ported `libibverbs-rdma-anywhere` on macOS, or the
  engine's own verbs front for the simulated cable.
- **Messages** up to one buffer (`FI_RDMANY_BUF_SIZE`, 64 KiB by default,
  header included) go in one SEND, inline up to 224 bytes; larger ones go as
  consecutive SENDs of one buffer each. Each connection keeps its own
  registered receive buffers (`FI_RDMANY_RX_DEPTH`, 32 by default); a message
  is copied into the application's buffer, or into a buffer of its own when it
  arrives before its receive is posted. A message is at most 1 GiB
  (`max_msg_size`): a larger send is refused with `FI_EMSGSIZE`, and a peer
  whose header announces more is dropped, so no buffer larger than that is
  allocated for a peer. When the buffer of an early message cannot be had,
  that message alone fails, with `FI_ENOMEM` on the receive that matches it.
- **Matching** (tags, directed receive, multi-receive, peek and claim) is
  libfabric's util code (`util_srx`), compiled into the plug-in, with the util
  AV, CQ and counters.
- **Addressing without a connection manager**: an endpoint's name is the
  address of its own TCP listener (`FI_SOCKADDR_IN`), bound by default to the
  verbs device's first designated address (Linux: root writes
  `1 <IPv4 address>` to the device's `designated` attribute; macOS and the
  simulator: `RDMANY_DESIGNATED`), or to `FI_RDMANY_ADDR`. On the first send
  to a peer, a thread of the endpoint exchanges queue pair numbers and GIDs
  over TCP and brings both queue pairs up. The socket stays open for the
  connection's life: when the peer's process closes its endpoint or ends, the
  provider tears its queue pair down.
- **Which GID names a peer**: each end offers the GIDs of its device, in
  index order, and names the peer by the first one the peer offered that its
  own device does not have. The verbs provider takes a GID of its own device
  for the device itself, and on a real cable every device of one host has the
  same GID 0, the host's; GID 1 is the cable position's. So two devices of
  one host (the two ends of a cable between two ports of one Mac) name each
  other by GID 1, with no setting, and everywhere else (two hosts, the
  simulated cable, whose ends differ from GID 0 on) by GID 0, as before.
  `FI_RDMANY_GID_INDEX` makes an end offer that one GID only. The set-up
  messages are of version 4 (the cable proof, below), which an older
  plug-in does not take: both ends need this one (a message of another
  version is refused at once, with a line that names both versions, and
  this end never falls back to an older one).
- **Completions**, in the words of libfabric's `fi_cq(3)`:
  - `FI_TRANSMIT_COMPLETE` (the default), "delivered to the peer endpoint
    ... the state of the operation at the peer endpoint is not defined": the
    send's RC completion, which on these devices means the peer's library
    took the message into a posted receive, here one of the provider's own
    receive buffers, before matching;
  - `FI_DELIVERY_COMPLETE`, "processed by the destination endpoint ... an
    application may need to provide a receive buffer in order to retrieve
    messages that were buffered by the provider": an acknowledgement the peer
    sends once the message is in the application's buffer, or buffered whole
    by the provider when no receive was posted;
  - `FI_MATCH_COMPLETE`, "only after the operation has been matched with an
    application specified buffer": an acknowledgement sent at the match.

  Only the operations that ask for one of the last two pay the extra message.
- **Failures**: libfabric's consumers read their completion statuses, so the
  provider marks every queue pair it creates with
  `rdmanydv_qp_reads_status()` (our verbs provider's version node
  `RDMANYDV_1`, `rdmany/include/rdmanydv.h`): that queue pair's failures
  become failed completions, never a process stop. An explicit
  `RDMANY_ON_LINK_LOSS` still wins. The function is found with `dlsym`
  (in the verbs library opened, else in `librdmany-rdmav<N>.so` already
  loaded by `libibverbs`, else anywhere in the process); with a verbs
  library that lacks it (the engine's own front on the simulated cable,
  `FI_RDMANY_VERBS_LIB`), one line is logged and the queue pairs follow
  `RDMANY_ON_LINK_LOSS` (`abort` by default). No operation completes as a
  success after its connection failed. For a program that reads every
  completion status (MPI over OFI: MPICH and Open MPI do),
  `RDMANY_ON_LINK_LOSS=error` is the right setting wherever one is given
  explicitly: `abort` would stop it at a peer's loss instead of letting it
  see the failed completions.
- **A link failure and a peer's close**: when our verbs provider gives a
  link up (stage R2's retries spent) or takes the peer for lost (the
  keep-alive), it fails the queue pairs on that link, and their requests
  come back flushed, as after a peer's orderly close. The provider tells
  the two apart by asking our verbs provider why the queue pair failed,
  at the connection's first failed completion
  (`rdmanydv_qp_failure()`, `rdmany/include/rdmanydv.h`, version node
  `RDMANYDV_1`, found as `rdmanydv_qp_reads_status()` is):
  - a **link failure** (`FI_EIO`): the link was given up or the peer taken
    for lost while its process may still live (stopped, stuck, or giving
    up on its side). Every send and receive pending toward that peer
    completes with `FI_EIO` and its context, receives posted for that peer
    (`FI_DIRECTED_RECV`) included; later sends to it and receives for it
    fail at once with `FI_EIO`. A peer that only went quiet is taken for
    lost at the link's keep-alive time-out (about 5 s on the module's
    software cable), and this end's queue pair's posted receives come back
    flushed even when this end only waits, so a waiting rank gets the
    error too. `FI_EIO` is what libfabric's verbs provider gives for every
    failed work request but a flush. What an application does: take the
    peer as gone; MPICH and Open MPI end the job with an error;
  - a **peer's orderly close** (`FI_ECONNRESET`): the peer's set-up socket
    closed (its process ended, or it closed its endpoint; a peer whose own
    side gave the link up closes it too). What was pending toward it fails
    with `FI_ECONNRESET` when that close is seen first, else with the
    status of the work request that found the queue pair failed
    (`FI_ETIMEDOUT` for the first send after the peer left, `FI_ECANCELED`
    for a flushed one). When no other live connection to that peer
    remains, receives posted for it alone (`FI_DIRECTED_RECV`) complete
    with `FI_ECONNRESET`: nothing from it can match them any more. What an
    application does: take the peer as gone; a later receive for that peer
    is not refused (a new process may take its address). A receive posted
    for any source stays posted (another peer may match it), as in
    libfabric's own RDM providers: an application that waits for one
    bounds its own wait (fabtests' `--timeout`); MPICH posts receives for a
    peer.
  With a verbs library that lacks `rdmanydv_qp_failure()` (the engine's
  own front on the simulated cable), one line says so and every flush is
  taken for the second case.
- **A client that comes back**: through our verbs provider a process's link
  sends its hello only at ready-to-receive, after the process published its
  queue pair's number, so a listener may bind a returning client's queue
  pair while its link still knows the client's earlier process; that
  binding dies when the hello comes, and the engine says so in the queue
  pair's completions. The listener then binds the same queue pair again
  toward the client's, once, and the client needs to do nothing. Only a
  connection this end accepted on which nothing completed successfully and
  nothing was posted to send, within the link's keep-alive time (1 s) of
  its set-up, and only for flushed receives: nothing is delivered twice.
  (That is not "never up": an idle binding that failed within that time
  qualifies too. A first message that completed with another error status
  fails the connection.)
- **The set-up listener**: it binds the application's source address, else
  `FI_RDMANY_ADDR`, else the device's first designated address (never
  every interface). The designated address is the host's network address,
  not the cable's, so any host on that network can connect to it: hence
  the cable proof below, before which a connection gets nothing but a small
  record. Every message has a fixed size per type; every field of a set-up
  message is checked before use: magic, version, type, status, queue pair
  number (24 bits, above 0), buffer size (256 to 16 MiB), receive depth,
  GID count, the name (an IPv4 address and port) and the device name's end.
  A short, oversized or otherwise wrong message is refused with one line (at
  most one a second for each cause, so that a flood of one cause hides no
  other's line), and the listener goes on serving; so is a connection
  that has not sent a whole request within 2 s of its accept (the deadline
  is checked whatever comes, so trickled bytes do not extend it), and a
  client gives up an exchange that has not ended within 10 s. The 2 s bite a
  client whose set-up thread is held longer than that before its request
  goes: another of its connections whose queue pair waits for a peer that
  does not come holds the thread up to `RDMANY_CONNECT_TIMEOUT_MS` (30 s by
  default). That set-up then fails with `FI_ECONNRESET` and a line ("the
  listener closed before its proof", or "... before its reply"); the
  listener's other set-ups are not held by it. A send's room is
  checked where it is computed too.
- **The cable proof** (set-up version 4, the client proves first;
  `prov/rdmany/src/rdmany_cm.c`): before anything of a request is used, the
  two ends prove to each other that they hold the key of the cable between
  their devices, the key the connection manager uses (`rdmany/cm`): through
  rdma-core, from the device's `position` attribute, `<lower domain
  UUID>|<higher>`, this end being 1 for the lower UUID and 2 for the higher;
  on the engine's own simulated cable only, `rdmany-sim:<fabric>`, this end
  being its port (so the simulator runs on ports 1 and 2). A `position` that
  names an all-zero domain UUID at either end (the module's form for a peer
  that gave no identity) or the same UUID at both ends gives no key. A
  device without a key rule (another vendor's adapter, a `position` that
  cannot be read or gives no key) is not offered by `fi_getinfo`, so that a
  program that takes the first entry never takes a device `fi_domain` would
  refuse; one line says so when `FI_RDMANY_DEVICES` names it. A device whose
  key cannot be had at domain open, or whose end is not 1 or 2, is refused
  there with one line. The rule is never taken from anything a peer sends,
  nor one rule as a fallback for the other. A domain reads its key once, at
  open: a cable plugged into another host fails every set-up until the
  domain is opened again.

  The exchange: at accept the listener sends a CHALLENGE (its nonce and its
  end, nothing computed under the key) and keeps only a small record for
  the connection (no connection slot, no queue pair). The client answers a
  HELLO: its nonce, its end, and an HMAC-SHA256 under the key over both
  nonces and both ends; no field of its request. The listener checks the
  HELLO and computes and compares that MAC; a HELLO that does not hold the
  key closes the connection, so each connection tests one guess of the key.
  Then the listener proves the key in turn (SPROOF), and only once the
  client has checked that proof does it send its request (REQUEST), under a
  MAC over both nonces, its end and the request. The listener checks that
  MAC, then the request's fields and its name, and only then takes a
  connection slot and makes the queue pair; its reply (REP) goes under a MAC
  that the client checks before it uses any field. Five messages, one more
  than version 3, and half a round trip more. MACs are compared in constant
  time, and every refusal before the request is taken ends the same way:
  the socket closed, no reply, one local line. The two ends must be on
  different ends of the cable. A version 4 client facing a listener of
  version 2 or 3 gets no answer, since each waits for the other to speak
  first; its line says that the listener may speak an older version. An
  older client facing a version 4 listener is refused at once, at both
  ends, with a line that names both versions.

  The listener takes every connection waiting in its queue (up to its
  backlog, 128) in each pass of its set-up thread, so that a host
  connecting fast does not keep the queue full against a real client. At
  most 64 unproven set-ups are held, at most 8 from one address; a new one
  from an address that holds 8 is refused. When 64 are held, one is given
  up for the new one: one still waiting for its HELLO, of the address that
  holds the most of those, the oldest first; a set-up whose HELLO proved the
  key only when no other is held. A real client is unproven for one round
  trip, from its accept to its HELLO: a flood from 63 or more addresses can
  give it up then; from its HELLO on, no host without the key can. The 2 s
  deadline, from accept to a whole request, bounds every hold. Nonces come
  from `getrandom` (then `/dev/urandom`; `arc4random_buf` on macOS); with no
  random source the set-up is refused, never made on anything predictable.

  What the proof does not cover:
  - **The key** is the two hosts' Thunderbolt domain identifiers, joined,
    as the device's `position` gives them. Every user of either host has
    it, and so does anyone who has seen a device listing, that attribute or
    a kernel log of either host.
  - **Its strength:** on a Mac the identifiers are drawn anew at each
    restart. On a Linux USB4 router half of the identifier is fixed and the
    rest is the vendor's unique ID, so on a Linux-to-Linux cable the key is
    as guessable as those vendor bits.
  - **What a host can test guesses against:** a host that merely reaches
    the listener gets nothing computed under the key; it can test one
    guess per TCP connection, online, under the listener's caps. A host on
    the path of a set-up (a capture on a shared or wireless network, or a
    takeover of the peer's address by ARP), or a listener a client dials,
    gets keyed outputs and can test guesses offline, as with the connection
    manager.
  - **So the proof stops a host on the network that has never seen the
    identifiers and cannot guess them.** It does not stop a user of either
    host.
  - **The test cables have fixed keys:** the module's software cable, the
    Mac's simulated cable and the engine's simulated cable
    (`rdmany-sim:0`).
- **Who a set-up message speaks for**: a request or a reply names its
  sender's endpoint (address and port). The address must be the one its
  connection comes from, or it is refused before any queue pair is made;
  each end dials from its own endpoint's address so that the two agree. Two
  connections are taken for one peer's (MPI's simultaneous dials) only when
  both the endpoint identifier and the name match. Since set-up version 3
  this holds under the cable proof: a host without the cable cannot claim a
  name or an identifier at all; between holders of the key it still trusts
  the network's addressing (a host that can take over another's address is
  not stopped by it). An acknowledgement completes an operation only on the
  connection the operation went over.
- **Errors without a context**: a failed injected send (or one already
  reported as inject complete) is written to the transmit CQ with a NULL
  `op_context`, as `fi_cq(3)` and `fi_msg(3)` (`fi_inject`) ask, `FI_EIO`
  after a link failure included, except a cancellation (`FI_ECANCELED`: a
  work request flushed when its queue pair failed after the peer's close,
  or the endpoint's own close): `fi_cancel(3)` takes a context, so an
  operation without one has no cancellation to report, and MPICH 5.0.2
  dereferences the context of every `FI_ECANCELED` entry. Such a
  cancellation is counted on a bound counter only. The same holds on the
  receive side.

## Parameters

| Variable | Meaning | Default |
|---|---|---|
| `FI_RDMANY_VERBS_LIB` | verbs library to open | `libibverbs.so.1` (Linux), `libibverbs-rdma-anywhere.1.dylib` (macOS) |
| `FI_RDMANY_DEVICES` | verbs devices offered as domains, comma-separated | all |
| `FI_RDMANY_ADDR` | IPv4 address the set-up listener binds to | the device's first designated address |
| `FI_RDMANY_GID_INDEX` | GID index this end sends from, and the only GID it offers to peers | sends from 0, offers every GID of its device |
| `FI_RDMANY_BUF_SIZE` | buffer size: eager limit and segment size | 65536 |
| `FI_RDMANY_RX_DEPTH` | receive buffers per connection | 32 |
| `FI_RDMANY_JOIN` | automatic multi-cable link aggregation (`auto` or `off`) | `auto` |
| `FI_RDMANY_MUX` | pure-userspace multi-rank cable mux via `rdmany-muxd` (`auto`, `on`, or `off`) | `auto` |
| `FI_RDMANY_MUX_PORT` | `rdmany-muxd` RDMA listen port | `19488` |
| `FI_RDMANY_MUX_BIN` | explicit path to the `rdmany-muxd` binary | beside `librdmany-fi.so` |
| `FI_RDMANY_MUX_ID` | optional socket scope tag isolating concurrent mux instances | unset |
| `FI_RDMANY_MUX_GRACE_MS` | idle exit timeout in milliseconds after last client disconnects | `500` |

## Building

```sh
sh integrations/libfabric/fetch.sh <work>        # libfabric and fabtests, checked and built under <work>
make -C integrations/libfabric LIBFABRIC_SRC=<work>/src/libfabric-2.7.0 \
     LIBFABRIC_BUILD=<work>/build/libfabric               # build/libfabric-provider/librdmany-fi.so and rdmany-muxd
```

The release is pinned in `upstream.conf`. The plug-in must be loaded by a
libfabric at least as new as that release (it refuses to register with an
older one). It contains libfabric's util code: whoever distributes a built
`librdmany-fi.so` must ship libfabric's `COPYING` with it (its BSD licence).

## Running

```sh
FI_PROVIDER_PATH=<dir of librdmany-fi.so> FI_PROVIDER=rdmany <program>
```

The simulated cable (no hardware, no root), one process per end:

```sh
make engine
export FI_PROVIDER_PATH=$PWD/build/libfabric-provider FI_RDMANY_VERBS_LIB=$PWD/build/engine/librdmany-engine.so
export RDMANY_DESIGNATED=127.0.0.1 RDMANY_SIM_GROUP=1,2 LD_LIBRARY_PATH=<work>/install/lib
RDMANY_SIM=/dev/shm/rfi:1 <work>/install/bin/fi_rdm_tagged_pingpong -p rdmany -v &
RDMANY_SIM=/dev/shm/rfi:2 <work>/install/bin/fi_rdm_tagged_pingpong -p rdmany -v 127.0.0.1
```

The simulated cable's ends are its ports 1 and 2: a set-up's ends must be 1
or 2 (the cable proof), and a device on another port is refused at domain
open with a line that says so.

`tests/run-sim.sh` runs the step-1 list of fabtests that way on both
simulated back ends and ends with `SERIES PASS` or `SERIES FAIL`.
`tests/run-proof-rows.sh` holds the cable proof's rows: on the simulated
cable (`sim`: a host without the key, no keyed answer to a prober, one
guess per connection, a claimed name or identifier, another cable's key, an
any-source receive, a request whose MAC fails, a replay, a rogue listener,
a reply with a wrong MAC, older set-up versions with no fallback, the
HELLO's and the CHALLENGE's checks, no random source, the caps and the
eviction order, a relay, the simulated rule, the accept queue, the lines
per cause, a held client), on the module's
software cable through rdma-core (`soft`: a client served, the plug-in's key
byte for byte the connection manager's, the simulated rule never taken
there, a `position` that cannot be read), and their must-fails, each with
one check removed in a testing build (`make TESTING=1`). Its forger is
`tests/proof_forger.py`; its head lists the environment it needs.

With `SHARED_GID0=1` and the engine's testing copy as `ENGINE_LIB` (a
shared build of the engine with its testing switches), the two ends'
devices share their GID 0, as two devices of one host do on a cable from
that host to itself, and each program holds both ends and uses one: the
same list must pass, after a must-fail in which GID 0 offered alone at both
ends (`FI_RDMANY_GID_INDEX=0`) is refused with a line naming the shared GID.

`tests/run-linkfail.sh` runs MPICH (`ch4:ofi`) on a Linux host's software
cable, two ranks, one per end, with a testing static set (`rdma-core/linux/build-provider.sh`
with `RDMANY_ENGINE_CFLAGS=-DRDMANY_TESTING`) whose links damage the
frames they receive (`RDMANY_TB_LINK_DAMAGE=/50`) until stage R2 gives the
link up: `linkfail` wants every job ended within `BOUND` seconds with MPICH's
`FI_EIO` error, `orderly` (no damage) every job ended with status 0, and
`mustfail`, with a testing build of this provider (`make TESTING=1`) and
`FI_RDMANY_TEST_LINKFAIL_CANCELED=1`, which reports a link failure as a flush
again, must fail with "the job did not end within `LIMIT` s". Its head
lists the environment it needs.

On a Mac (below, `$PREFIX` holds the builds of
`integrations/mpi/build-mpi-macos.sh` and `<tree>` is the ported library's
tree) the ported library is the verbs library, the simulator's ends are 1
and 2, the set-up listener needs an address, and there is no `/dev/shm`
(without `SIM_TMP` and `LOGDIR` the runner writes under `/tmp`):

```sh
FABTESTS=$PREFIX/libfabric/bin LIBFABRIC_LIB=$PREFIX/libfabric/lib PLUGIN_DIR=$PREFIX/libfabric-provider \
ENGINE_LIB=<tree>/build/lib/libibverbs-rdma-anywhere.1.dylib SIM_ENDS="1 2" SIM_GROUP=1,2 SIM_ADDR=127.0.0.1 \
SIM_TMP=$HOME/rfi-sim LOGDIR=$HOME/rfi-sim/logs sh tests/run-sim.sh default
```

### Two programs on one Mac, one device each

A cable between two Thunderbolt ports of one Mac, carried by Apple's RDMA
(not in the release's plain build — comes in an update; requires a Mac library
built with `RDMANY_APPLE_LINK=1`), gives two devices, one per port, which
`ibv_devices` names after the ports' interfaces (`rdma_en1` and `rdma_en2`
below). Each program uses one of them, and the set-up goes over `127.0.0.1`.
On a Mac where a kernel extension of ours is loaded too, add
`RDMANY_MAC_LINK=apple` in such a build (the release's plain build refuses
`auto` and `apple` with a line). The server first:

```sh
F="FI_PROVIDER_PATH=$PREFIX/libfabric-provider FI_PROVIDER=rdmany FI_RDMANY_ADDR=127.0.0.1"
F="$F FI_RDMANY_VERBS_LIB=<tree>/build/lib/libibverbs-rdma-anywhere.1.dylib"
env $F FI_RDMANY_DEVICES=rdma_en1 $PREFIX/libfabric/bin/fi_rdm_tagged_pingpong -p rdmany -v             # server
env $F FI_RDMANY_DEVICES=rdma_en2 $PREFIX/libfabric/bin/fi_rdm_tagged_pingpong -p rdmany -v 127.0.0.1   # client
```

The two devices have the same GID 0, the host's, and the plug-in names the
other end by its GID 1 by itself. The same form runs with no hardware on
the simulated cable: each program holds both of its ends
(`RDMANY_SIM=<folder>:1,2 RDMANY_SIM_GROUP=1,2`) and uses `rdmany0` or
`rdmany1`.

What ran, on 2026-12-01, with the plug-in before set-up version 2: on one
Mac cabled that way, the provider's list of fabtests in this form, 14
programs of 14, with `FI_RDMANY_GID_INDEX=1` at both ends, which that
plug-in needed; four of them in the simulated form on a Mac. This plug-in,
with no setting: the same 14 programs of 14 on one Mac cabled that way,
each end naming the other by the second GID it offered (its GID 1), where
the older plug-in without the setting was still refused at set-up; and the
simulated cable with two devices that share GID 0 (`SHARED_GID0`), on Linux
and on a Mac.

## MPI

Two-sided MPI runs over the provider with MPICH (`ch4:ofi`) and Open MPI
(`mtl ofi`, and `btl ofi` in mode 1), each built against the same libfabric
(tried: MPICH 5.0.2 and Open MPI 5.0.10 against libfabric 2.7.0, OSU
latency, bandwidth, bidirectional bandwidth and allreduce on the simulated
cable). MPI one-sided runs in software (MPICH's active messages, Open MPI's
`osc rdma` over send-capable transports) until the provider offers RMA.

```sh
export FI_PROVIDER_PATH=<dir of librdmany-fi.so> FI_PROVIDER=rdmany
# MPICH: no RMA or atomics through the provider, the pipeline rendezvous
mpiexec -n 2 -hosts hostA,hostB -genv MPIR_CVAR_CH4_OFI_ENABLE_RMA 0 \
    -genv MPIR_CVAR_CH4_OFI_ENABLE_ATOMICS 0 -genv MPIR_CVAR_CH4_OFI_RNDV_PROTOCOL pipeline ./program
# Open MPI, matching transport layer
mpirun -np 2 -H hostA,hostB --mca pml cm --mca mtl ofi --mca mtl_ofi_provider_include rdmany \
    --mca osc rdma -x FI_PROVIDER_PATH -x FI_PROVIDER ./program
# Open MPI, byte transfer layer, two-sided mode
mpirun -np 2 -H hostA,hostB --mca pml ob1 --mca btl self,sm,ofi --mca btl_ofi_mode 1 \
    --mca btl_ofi_provider_include rdmany -x FI_PROVIDER_PATH -x FI_PROVIDER ./program
```

Ranks on one host reach each other through the provider only over two
devices whose cable joins them (the software cable, the simulator, a cable
between two ports of the host: one device per rank, `rank-env.sh
--devices`); over a real cable, whose far end is another host, the provider
refuses a peer on the same device with a line, so such ranks need MPI's own
shared memory (MPICH does it by default; Open MPI: `btl sm` with `btl ofi`,
or one rank per host with `mtl ofi`). With every rank on one host, MPICH
needs `MPIR_CVAR_NOLOCAL=1` to use the provider at all (the lines for two
ranks on one Mac: `integrations/mpi/README.md`, macOS).

## Layout

`prov/rdmany/` is laid out as libfabric lays out its providers, so that it
could be built inside libfabric's tree later; the `Makefile` here builds it
outside.
