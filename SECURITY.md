# Security

rdma-anywhere is experimental (0.x). It gives processes direct access to the
rings of a Thunderbolt/USB4 host interface, and on macOS it needs a
third-party kernel extension and System Integrity Protection disabled. Read
this before installing it.

## Reporting a problem

Report a vulnerability privately through GitHub's private vulnerability
reporting: the "Report a vulnerability" button of the repository's Security
tab (https://github.com/nbald/rdma-anywhere/security/advisories/new). Please
do not open a public issue for a vulnerability.

## What the defaults favour

The defaults favour performance, and each trade-off is written down here.

- A protection that costs nothing measurable (latency, throughput, start-up,
  the stability of links and routers) is always on.
- A protection that does cost something is off by default, behind one
  documented hardened setting, with its measured cost.
- The stability of links and routers ranks with performance, ahead of
  protection between the local users of one host.

| Default | What it leaves open | The hardened setting, and its cost |
|---|---|---|
| **macOS: the extension's trust ceiling is 2** (ring mode allowed) | every local user who opens the extension writes ring descriptors that the controller follows: the Mac trusts every local user with every DMA mapping of that host interface | ceiling 0, and optionally a group allowed to claim (`docs/install-macos.md`, section 4): kernel-mediated mode only, about 6.9 µs against 2.7 µs one way at 8 bytes (`rdmany_perf`; MPICH `osu_latency` 13.8 µs against 4.1 µs) on a Mac mini M1 |
| **Linux: trust level 0** (the kernel writes every descriptor) | nothing of the list below | none needed. Levels 1 and 2 measured 0.1 to 0.3 µs faster at 8 bytes between Linux hosts, and showed no difference toward a Mac |
| **Linux: the devices' nodes are open to every local user** (as RDMA devices usually are) | any local user can claim a lane and speak to the host at the other end of the cable | the udev rule below ("Who can open the device"): no cost |
| **Linux: `auto_reset` 0** | a stuck host interface waits for an administrator's reset | `auto_reset=2` lets the module reset it, which drops every link of that host interface |
| **Linux: no software cable** (`soft=0`) | nothing | `soft=N` is for tests on one host; it makes every local user a possible peer of every other local user's lanes on the `rdmanys*` devices |
| **The connection manager's list of peers is empty** (`RDMANY_CM_PEERS`) | anyone who knows a cable's key, which is not secret, passes its greeting | list the peers |
| **Receives land in place** (`RDMANY_DIRECT`, on) | the peer writes into application memory: only inside a receive buffer posted and offered to it, while that receive is open ("The peer", below) | `RDMANY_DIRECT=0` in every process: each message goes through the library's own receive area and is copied once more, and no peer writes application memory at all. That area is 8 MiB by default (`RDMANY_BOUNCE_LOG2=23`); for messages up to the 16 MiB message limit, set `RDMANY_BOUNCE_LOG2=24` or `25` (bounded by `RDMANY_LINK_WINDOW_LOG2`, 30 / 1 GiB by default). Measured cost (`RDMANY_BOUNCE_LOG2=25`): negligible at 8 B to 51.2 KiB (+0.02 µs at 8 B on two Mac mini M1 in ring mode, +0.04 µs at 8 B / +0.18 µs at 4 KiB on Linux software cable), +15 µs latency and −2.6 % throughput (4,565 vs 4,686 MB/s) at 1 MiB on two Mac mini M1. |

Kept on because their cost is nil or negligible:
- the clearing of a lane when it changes hands (about 60 µs per takeover,
  against 0.1 s for the link to start);
- a lane that may write outside its own buffers is never handed over;
- the checks at post time;
- the peer's writes held to receives open now.

Kept on for the routers' sake: the bound on read answers waiting toward an
AMD router.

## Who can open the device (Linux)

- The module `rdmany_tb` registers one RDMA device per cable position with
  the kernel's RDMA core. Its user-access node is open to every local user:
  **at trust level 0 any local user can claim a lane and speak to the host
  at the other end of the cable.** Who holds a lane is visible (the device's
  `lanes` attribute, `rdma res`).
- A region is registered through the kernel, pinned, and counted against the
  caller's locked-memory limit. Its key is checked against the context that
  registered it, under the lock its deregistration takes.
- To let only one group open the devices (as root):

  ```sh
  groupadd --system rdmany
  usermod -aG rdmany <user>          # each user who runs RDMA programs; effective at their next login
  cat > /etc/udev/rules.d/61-rdmany-uverbs.rules <<'EOF'
  # rdma-anywhere: only the group rdmany may open the user-access nodes of rdmany_tb's RDMA devices
  ACTION=="add|change", SUBSYSTEM=="infiniband_verbs", KERNEL=="uverbs*", ATTR{ibdev}=="rdmany*", GROUP="rdmany", MODE="0660"
  EOF
  udevadm control --reload-rules
  udevadm trigger --action=change --subsystem-match=infiniband_verbs
  ```

  - Each node is created open to everyone and narrowed when udev handles its
    event. So at every load of the module there is a short window in which
    any user could open it and keep the descriptor: after loading, check that
    no unexpected process holds one (`fuser -v /dev/infiniband/uverbs*`).
  - A process that opened a device before the rule keeps its open file.
  - The rule limits who can reach the module; members of the group still
    can.

## Trust levels (Linux)

| Level | Who writes the ring descriptors and indexes | Granted by |
|---|---|---|
| 0 (default) | the kernel, which checks every descriptor against the lane's buffers and registered regions | nothing: any process that can open the device |
| 1 | the process writes descriptors, the kernel the doorbell | root, once per device (the module parameter `trust_max` or the device's setting), and `CAP_SYS_RAWIO` where the IOMMU does not translate |
| 2 | the process writes both | the same |

**Grant level 1 or 2 only to programs you would trust with root, whatever
the IOMMU.**
- **What such a process can do with its descriptors.**
  - It can aim them at any address the IOMMU maps for the host interface:
    other users' regions, other lanes' buffers and the stock Thunderbolt
    driver's buffers included. Where the IOMMU does not translate for the
    host interface, that is all of memory.
  - A transmit descriptor aimed there sends that memory to the peer.
  - The module keeps no region's pages pinned for such descriptors. Where
    the IOMMU invalidates lazily (a DMA-FQ domain, the default on many
    kernels), a descriptor aimed at a region just deregistered can reach
    pages already freed.
- **At level 2 the process also writes its ring's register page.** That
  page holds the registers of other rings too, the stock driver's control
  ring among them: stopping that ring stops the whole Thunderbolt domain of
  that host interface.

On Linux, the rules the module keeps for every caller at level 0 (the link
core, `rdmany/linkcore/linkcore.h`):
- **A lane sends at most one frame until it has heard its peer.**
- **Nothing is deactivated over pending transmit descriptors.** An owner
  that leaves with frames pending is parked. What arrives meanwhile is taken
  by the kernel and never delivered.
- **The next claim of the same geometry takes a kept or parked lane over**
  once nothing of its previous owner is pending, with its buffers cleared.
  Until then the claim is refused with `EAGAIN`, and the library waits for
  up to `RDMANY_TB_ADOPT_WAIT_MS`.
- **A lane whose receive descriptors point outside its own buffers** is
  torn down instead of being taken over.

**The automatic reset** (the module parameter `auto_reset`, or a device's
attribute of that name set by root):
- At 2, the module itself unbinds the stock Thunderbolt driver from a host
  interface it finds stuck, resets that PCI function and binds the driver
  again. That drops every link of that host interface, the system's own
  included.
- A peer that wedges the host's router (an AMD router left with frames
  pending, for example) can therefore make the host do so.
- It is off (0) by default. At 1 it only reports (a kernel line and a
  uevent), for an administrator's tool to act on.

## The peer

**In 0.x the host at the other end of a cable is trusted not to be hostile.**
The engine checks what it receives (sequence, session tags, lengths) and the
library is written defensively, but no claim is made that a malicious peer
cannot crash or confuse a process that has queue pairs toward it. "The peer"
is whoever holds the far end of the cable now: at trust level 0, once the
legitimate process has freed its lane, that is **any user of the peer
host**. On a routed link, every relay can do what the peer can.

- **A peer can end a process.** By default a lost link stops every process
  that has queue pairs on it, with a message (`RDMANY_ON_LINK_LOSS=abort`): a
  peer that goes silent for the keep-alive limit (5 s by default) is taken
  for lost (the link is kept for its next process), and a peer that sends
  frames that break the transport's rules makes the engine give the link up
  (frames that are only lost or damaged are first sent again, up to a
  limit, where stage R2 is on: by default on a single cable). Under the
  same default, one one-sided request that the other end refuses stops both
  processes. `RDMANY_ON_LINK_LOSS=error` fails the queue pairs instead and
  leaves the decision to the application: **servers, and programs whose
  peers may be buggy or hostile, run with `error`.**
- **A peer reaches the memory the application exposes to it**, as on any
  RDMA card: a region registered with a remote access flag, on a queue pair
  that allows it, can be written, read or changed atomically by the peer,
  within that region and its protection domain. Keys are random (an 18-bit
  random tag beside the index), checked against the peer's current process,
  and a new process at the far end never inherits an earlier one's access.
  An unreliable queue pair fails at the 16th request of its peer that it
  refuses, so a peer guesses keys at most 16 times per such queue pair.
- **Granting remote read makes this host send without its application.**
  Toward an AMD USB4 host router, a peer that reads and then leaves can
  leave up to 32 frames waiting in this host's transmit path, which can
  wedge the router (and, with `auto_reset=2`, set off a reset that drops
  every link of that host interface). Grant remote read only to peers you
  would let do that.
- **A datagram's header is the peer's word**, except the cable it came
  over: its source queue pair, immediate data and QKey are written by the
  peer in user space, so a controlled QKey protects nothing across a cable.
- **Stale frames after a parked lane.** A lane parked with frames pending
  delivers them later, to the next process that opens the path at the other
  end. So a process can receive frames that an earlier process of its peer
  sent to an earlier process of its own. The engine drops them: before its
  hello exchange is complete it takes nothing but a hello, a stale hello is
  treated as a peer that restarts, and once a session is established a burst
  that carries another session's tag ends the link rather than being
  applied. **A program that is not this engine, sharing a cable with it,
  would see those frames as they are.**
- **A peer writes only where it is offered.** A peer's write into
  application memory lands only inside the buffer of a receive that is
  posted and offered to that peer, and only while that receive is open. It
  closes when its message arrives, when it is flushed, or when its queue
  pair fails or is destroyed. Everything offered to a peer process is
  withdrawn when that process stops being the peer (its goodbye, a new
  process's hello, its process found gone or silent, the link given up),
  before anything from the next process can land. Anything else is dropped
  and counted.
- **A receive whose region is deregistered** before it is used completes
  with a protection error and is never written, as on InfiniBand hardware:
  on a connected queue pair (which then goes to the error state), on a
  shared receive queue, and on a datagram queue pair (only that receive
  fails there). A receive posted with the key of another region over the
  same memory stays valid.
- **A change of process at the far end.** A queue pair is bound to its peer
  only after a handshake in which each end confirms the other's current
  binding. When the process at the far end changes, this host clears its
  receive memory for that peer and flushes any message of the earlier
  process not yet taken. It drops what it had not yet sent to the earlier
  process, and never sends the rest of a message begun for it.

## The cable's key (the connection manager and the libfabric provider)

The connection manager (`rdmany/cm`) and the libfabric provider (`rdmany`)
set up connections over the host network: TCP, to an address any host on
that network can reach. Before they use anything a peer sends, the two ends
prove to each other that they hold the cable's key, with an HMAC-SHA256 over
fresh nonces from both ends. Both use the same key.

**What the key is.** The two hosts' Thunderbolt domain identifiers (UUIDs),
joined: `<lower UUID>|<higher>`, as the device's `position` attribute gives
them.

**Who has it.**
- Every user of either cabled host: `position` is readable by any local
  user.
- Anyone who has seen, from either host:
  - a device listing (`rdmany_devinfo`);
  - the device's `position` attribute;
  - a kernel log: the module logs both UUIDs when it decides which end sends
    a lane's first frame.

  A pasted log or listing gives the key away.

**How strong it is** against a host that has seen none of those:
- **On a Mac**, the domain identifiers are drawn anew at each restart.
- **On a Linux USB4 router**, and under Intel's firmware connection manager,
  half of the identifier is fixed (64 bits of ones). The other half is the
  router's 64-bit unique ID, laid down by the vendor. So on a Linux-to-Linux
  cable, the key is as guessable as those vendor bits.
- **Neither the connection manager nor the libfabric provider answers an
  unproven prober with anything computed under the key.** Both use a
  client-proves-first exchange (set-up version 4 in the libfabric provider):
  the listener sends only a nonce at accept, and computes no keyed output
  until the client has proved the cable's key.
  - So a host that merely reaches the listener can test at most one guess
    per TCP connection, online, under the listener's caps.
  - Only a passive observer of a set-up (on a shared or wireless network, or
    taking over the peer's address), or a listener that a client dials, gets
    keyed material to test guesses against offline.

**What it therefore stops:**
- A host on the network that has never seen the cable's identifiers and
  cannot guess them. It can neither set up a connection nor claim a peer's
  name or identifier.
- It does not stop a user of either cabled host, nor anyone who has seen the
  identifiers as above.
- Between holders of the key, a request's network address is checked
  against where it comes from. That check trusts the network's addressing.

**The test devices have fixed keys:**
- the module's software cable (`soft=1`): `38383838-...|39393939-...`;
- the Mac's simulated cable, whose UUIDs come from its port numbers;
- the engine's own simulated cable: `rdmany-sim:0`.

These are for tests only; use none of them on a network you do not control.

## The multi-rank helper (`rdmany-muxd`)

When the libfabric provider shares a host's cable(s) across several local MPI
ranks (`FI_RDMANY_MUX=auto` with more than one local rank, or
`FI_RDMANY_MUX=on`; experimental in 0.2), the first rank spawns one
`rdmany-muxd` process under the caller's own UID. Single-rank jobs bypass it
and spawn nothing.

- **Socket location and access.** The helper prefers `$XDG_RUNTIME_DIR`
  (when owned by the caller with mode `0700`), then `$TMPDIR`, falling back to
  `/tmp`, creates a per-user `rdmany-mux-<uid>` directory checked with `lstat`
  for directory type, owner UID and mode `0700`, and binds a `0600` Unix
  domain socket inside it.
- **Same-UID authentication and non-blocking accept.** Every accepted Unix
  client is checked with `SO_PEERCRED` (Linux) or `getpeereid` (macOS) and
  refused unless its effective UID matches the helper's. Control handshakes
  run non-blocking with a 1 s deadline so a stalled connection cannot block
  active ranks. Another local account cannot connect to the socket, register a
  virtual endpoint, inject messages, or read traffic.
- **Shared memory.** Each client's SPSC ring buffer is created under a random
  name with `O_CREAT|O_EXCL` (mode `0600`), unlinked immediately, and passed
  only over the authenticated socket via `SCM_RIGHTS`. Both daemon and client
  keep their own producer/consumer indexes in private process memory and
  validate peer-written shared indexes for 64-byte alignment and ring bounds
  (reaping a rank immediately on any protocol violation).
- **Source authentication and bounds.** Cable records are checked with
  `fi_cq_readfrom` against the authenticated peer address (spoofed source
  addresses and local-address impersonation are dropped). Incoming records are
  checked for magic, chunk payload length (at most 60 KiB and within the
  completion length), total message size, and reassembly offsets; unfinished
  multi-chunk streams (64 total, 16 per source, 128 MiB unexpected bytes),
  remote transmit queuing (back-pressured into client rings above 128 entries
  or 8 MiB), and per-client overflow buffering (32 MiB, failing senders with
  `ENOBUFS` and reaping stalled ranks past the cap) are all bounded.
- **Scope.** Processes running under the **same** UID and matching mux scope
  share the helper (use `FI_RDMANY_MUX_ID` to isolate concurrent jobs of the
  same user). Between hosts, `rdmany-muxd` uses the libfabric provider's
  cable-key handshake above.

## macOS

- **The kernel extension needs System Integrity Protection disabled**, and
  the startup security set to Reduced Security with user management of
  kernel extensions. Apple does not sign it. With SIP disabled, macOS checks
  the signature of no kernel extension at all. Use dedicated Macs
  (`docs/install-macos.md`, section 1).
- **Trust ceiling 2 by default.** The extension's personality property
  `rdmany_tb Trust Ceiling` is 2, so ring mode is allowed.
  - Every local user who opens the extension can write ring descriptors that
    the controller follows. Such a Mac trusts every local user with every DMA
    mapping of that host interface.
  - On Apple silicon the register page a ring-mode client maps holds only
    that ring's own registers (checked on M1 and M5 Macs).
- **The hardened form** (`docs/install-macos.md`, section 4):
  - ceiling 0, kernel-mediated mode only, in which the extension makes and
    removes every mapping itself;
  - optionally `rdmany_tb Group`, so that only administrators and the
    members of one group may claim a lane.

  It costs about 4 µs per message at 8 bytes in raw verbs (`rdmany_perf`:
  6.9 µs against 2.7 µs one way on a Mac mini M1; MPICH `osu_latency`:
  13.8 µs against 4.1 µs).
- **Its link core** is the Linux module's (`rdmany/linkcore/`), compiled in
  place, with the same protections when a lane changes hands:
  a lane's buffers are cleared when it is parked and when it is taken over,
  and a lane that received in place is never handed over. Keeping a lane
  between processes is an administrator's decision.
- **Router Access.** The personality property `rdmany_tb Router Access`
  (off by default) lets a process running as root reach the local router's
  configuration spaces and set up arbitrary paths. It is for a test bench:
  leave it off.
- **`rdmany_tb_bridge`.** A tool the Mac's owner runs as root, once. `free`
  edits the system's network preferences (the automatic Thunderbolt
  bridge's member list, and one network service per Thunderbolt port) and
  keeps a record and a copy of the preferences file in
  `/Library/Application Support/rdma-anywhere/tb-bridge/`, owned by root
  and readable by all, as the original is; `restore` undoes the edit,
  removes both, and where the system has not done so asks the kernel to
  take the ports back into the bridge (the request `ifconfig bridge0 addm`
  makes). `private` sets one flag on the bridge's Thunderbolt members, until
  a restart.
  Nothing of the tool keeps running.
- **Untested macOS versions.** The extension is tested on macOS 26.3 and
  26.4. On another version it attaches and logs a request for a report;
  `rdmany_tb Refuse Untested System` makes it refuse instead.
  - The declarations it is built against (`AppleTBFamily.h`, the project's
    own statement of an interface private to macOS) may not hold on a new
    version.
  - A wrong declaration can panic the machine.
- **Host identifier (GID 0).** On Linux, the module draws 64 random bits once
  per load (`rdmany/sys/linux/kernel/main.c`), independent of the Thunderbolt
  domain UUIDs and the machine's DMI UUID. On macOS, the provider derives its
  host identifier from `gethostuuid()` (`rdmany/sys/macos/provider_macos.c`),
  which is stable across restarts of that Mac.
- **Zero copy** enforces a per-lane total bound of 1024 MiB by default
  (`rdmany_tb Registration Limit MiB`, up to 32 registrations of at most
  256 MiB each per lane), with no cross-lane or per-user total bound.
- Under the default failure policy, a stopped process exits with status 74
  (`RDMANY_EXIT_LINK_LOST`), which leaves no crash report.

## Known limits

- **Register page at trust level 0 (Linux).** Once the rings run, a lane's
  owner maps the register page read-only. That page shows every ring's base
  address and indexes on that controller, the stock driver's rings included:
  a small information leak to any local user who holds a lane there.
- **Device-wide tables (Linux).** Every local user of a device shares its
  4,096 region keys and its 65,533 queue pairs, so one user can exhaust them
  and deny the others.
- **One process per cable.** A process that holds a cable's lane keeps
  every other process of its host off that cable (and off its wire hop at
  the other end) while it runs. `ucx_info -d`, or any UCX program started
  with no device named, does so on every cable of the host.
- **Receive zero copy (macOS).** With receive zero copy turned on
  (`RDMANY_LINK_ZC` with its receive bit, 2; off by default), which acts
  only on a Mac's extension link in ring mode (`RDMANY_TB_MODE=ring`) and
  only for stores of at least `RDMANY_LINK_ZC_MIN` (32 KiB by default) and
  two frames:
  - the controller's receive descriptors already pointed into a receive's
    buffer stay there when that receive closes, so the next frames arriving
    on that ring land in that buffer: the rest of the store, or the peer's
    next bursts, or, after a change of peer process, its successor's first
    frames;
  - at most as many 4 KiB frames land as descriptors were steered (bounded
    by the store's length and `RDMANY_TB_RX_DEPTH`), and only inside that
    receive's registered buffer. `RDMANY_TB_RESTEER` (off by default) also
    re-points descriptors already with the controller, and those count among
    the steered.

  Linux has no receive zero copy. An end with zero copy on does not announce
  stage R2.
- **Pinned pages (Linux).** A lane released while receive descriptors still
  point into a region keeps that region's pages pinned until those
  descriptors have been used. A local user can keep pages pinned, and the
  automatic reset refused, for as long as descriptors it posted are never
  used, within its lanes per position and its locked-memory limit.
- **Refused requests end a process.** An unreliable queue pair fails at the
  16th request of the peer that it refuses. Under the default failure policy
  (`RDMANY_ON_LINK_LOSS=abort`) that stops the process.

## What is not done yet

- The helper thread that keeps a link alive while the application computes
  runs on a locked stack and locks the pages it touches, as far as the
  system allows (`RDMANY_LINK_HELPER_PIN`); it has not been tried under real
  memory pressure, where a delay past the keep-alive limit makes the peers
  take the process for gone.
- A pulled cable ends both ends' processes with a message (tried between an
  Intel host and a Mac). On an AMD USB4 host router a cable pulled while
  frames were queued or a stream ran left the host interface waiting until
  it was reset (`docs/install-linux.md`, section 10).
- Lost and damaged frames were injected on purpose by test builds of the
  library, on real cables (stage R2 carried them through). Forged requests
  and records from a peer have been tried in the engine's test suite, on
  simulated links only.
