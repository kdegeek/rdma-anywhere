# Security

rdma-anywhere is experimental (0.x). It gives processes direct access to the
rings of a Thunderbolt/USB4 host interface, and on macOS it needs a
third-party kernel extension. Read this before installing it.

## Reporting a problem

Report a vulnerability privately through GitHub's private vulnerability
reporting: the "Report a vulnerability" button of the repository's Security
tab (https://github.com/nbald/rdma-anywhere/security/advisories/new). Please
do not open a public issue for a vulnerability.

## Who can open the device (Linux)

- The module `rdmany_tb` registers one RDMA device per cable position with
  the kernel's RDMA core. Where udev manages `/dev`, its user-access node is
  open to every local user, as RDMA devices usually are: **at trust level 0
  any local user can claim a lane and speak to the host at the other end of
  the cable.** Who holds a lane is visible (the device's `lanes` attribute,
  `rdma res`).
- A region is registered through the kernel, pinned, and counted against the
  caller's locked-memory limit; a region's key is checked against the
  context that registered it.

## Trust levels

| Level | Who writes the ring descriptors and indexes | Granted by |
|---|---|---|
| 0 (default) | the kernel, which checks every descriptor against the lane's buffers and registered regions | nothing: any process that can open the device |
| 1 | the process writes descriptors, the kernel the doorbell | root, once per device (the module parameter `trust_max` or the device's setting), and `CAP_SYS_RAWIO` where the IOMMU does not translate |
| 2 | the process writes both | the same |

At levels 1 and 2 a process can point the controller's DMA at any address
the IOMMU lets the device reach. On a host whose IOMMU does not translate
for the host interface, that is all of memory: grant them only to programs
you would trust with root.

On Linux, the rules the module keeps for every caller (the link core,
`rdmany/linkcore/linkcore.h`): a lane sends at most one frame until it has
heard its peer; nothing is deactivated over pending transmit descriptors (an
owner that leaves with frames pending is parked, and what arrives is given
back unread); the next claim of the same geometry adopts a parked lane. At
levels 1 and 2 the kernel cannot count what a process sends, so the first
rule holds only at level 0.

**The automatic reset** (the module parameter `auto_reset`, or a device's
attribute of that name set by root): at 2 the module itself unbinds the
stock Thunderbolt driver from a host interface it finds stuck, resets that
PCI function and binds the driver again, which drops every link of that
host interface, the system's own included. It is off (0) by default; 1 only
reports (a kernel line and a uevent) for an administrator's tool to act on.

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
  frames that break the sequence makes the engine give the link up.
  `RDMANY_ON_LINK_LOSS=error` fails the queue pairs instead and leaves the
  decision to the application.
- **Stale frames after a parked lane.** A lane parked with frames pending
  delivers them later, to the next process that opens the path at the other
  end. So a process can receive frames that an earlier process of its peer
  sent to an earlier process of its own. The engine drops them: before its
  hello exchange is complete it takes nothing but a hello, a stale hello is
  treated as a peer that restarts, and once a session is established a burst
  that carries another session's tag ends the link rather than being
  applied. **A program that is not this engine, sharing a cable with it,
  would see those frames as they are.**

### Writes into memory that held a receive in place (0.1; fixed in 0.1.1)

- **What a cabled peer could do in 0.1.** Once a registered memory region had
  received one message in place (a receive with one scatter entry whose
  buffer starts on 64 bytes, on a queue pair toward that cable), the peer
  could write anywhere in the whole region, not only into posted receive
  buffers. This lasted after those receives had completed, until the region
  was deregistered. `IBV_ACCESS_LOCAL_WRITE`, which every receive needs, was
  enough; no remote access flag was involved. Every queue pair of the process
  toward that cable was concerned. Host memory that a GPU reads was included
  (for example `hipHostMalloc` memory on an APU, or a shared `MTLBuffer` on a
  Mac), as was any library bookkeeping kept in the same registered pool. It
  held on every cable back end, Linux and macOS, whether zero copy was on or
  off. Nothing could be read: the wire has no read operation.
- **Any user of the peer host.** The exposure outlived the peer's process. At
  trust level 0 any local user of the peer host can claim a lane the
  legitimate process has freed, say a hello, and write into those regions. A
  long-lived process, such as a server between clients, stayed exposed to
  whoever came next on that host.
- **Fixed in 0.1.1.** A peer's write into application memory now lands only
  inside the buffer of a receive that is posted and offered to that peer, and
  only while that receive is open. It closes when its message arrives, when
  it is flushed, or when its queue pair fails or is destroyed. Everything
  offered to a peer process is withdrawn when that process stops being the
  peer (its goodbye, a new process's hello, its process found gone or silent,
  the link given up), before anything from the next process can land.
  Anything else is dropped and counted.
- **If you run 0.1.** Set `RDMANY_DIRECT=0` in every process that uses the
  library. Every message then goes through the library's own receive area and
  is copied once more, and no peer writes application memory at all. That
  area is 8 MiB by default; to receive larger messages also set
  `RDMANY_BOUNCE_LOG2` to the value of `RDMANY_LINK_WINDOW_LOG2` (25 by
  default).
- **Still not covered.** Frames a link has already steered into a receive
  buffer for zero copy (`RDMANY_LINK_ZC` receive bit) still land if that
  receive closes meanwhile. A receive posted on a queue pair whose peer has
  just been replaced, before the library notices, can be written by the new
  process; that receive is flushed next, and verbs leaves a flushed
  receive's buffer contents undefined.

## macOS

- The kernel extension needs reduced security (a third-party kernel
  extension, approved by the user, and a restart at each version).
- The extension (0.4.2) lets a process write ring descriptors only when its
  personality's trust ceiling allows it (`rdmany_tb Trust Ceiling`: 0 by
  default, kernel-mediated only; ring mode needs 2), and makes and removes
  every mapping itself: a store into a removed register page is a fault of
  the process (`phy/thunderbolt/macos/kernel/README.md`).
- Its personality property `rdmany_tb Router Access` (off by default) lets a
  process running as root reach the local router's configuration spaces and
  set up arbitrary paths: it is for a test bench; leave it off.
- On a macOS version missing from its table of tried systems (macOS 26.3
  and 26.4) it does not attach: the declarations it is built against may not
  hold there.
- Zero copy wires caller memory with no total or per-user bound (up to
  32 x 256 MiB per lane).
- Under the default failure policy a stopped process exits with status 74
  (`RDMANY_EXIT_LINK_LOST`), which leaves no crash report.
- The extension is compiled against `AppleTBFamily.h`, the project's own
  declarations of a system interface that is private to macOS and may change
  with any system version: a build is only as good as those declarations on
  the system it runs on, and a wrong one can panic the machine.

## What is not done yet

- The helper thread that keeps a link alive while the application computes
  runs on a locked stack and locks the pages it touches, as far as the
  system allows (`RDMANY_LINK_HELPER_PIN`); it has not been tried under real
  memory pressure, where a delay past the keep-alive limit makes the peers
  take the process for gone.
- A pulled cable ends both ends' processes with a message (tried between an
  Intel host and a Mac). On an AMD USB4 host router a cable pulled while
  frames were queued or a stream ran left the host interface waiting until
  it was reset (`README.md`). A damaged frame has not been injected on
  purpose.
