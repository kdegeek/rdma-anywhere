# Troubleshooting

Each entry gives the symptom, its cause and the remedy. The install guides
are `docs/install-linux.md` and `docs/install-macos.md`.

## Connecting hosts

**The peer does not appear after I allowed the accessory (macOS).**
- *Cause:* at the first contact between two hosts, the Mac whose accessory
  security asks shows "Allow accessory to connect?". After "Allow", the link
  stays down: that Mac's port reads "No device connected", and the other
  Mac shows a generic Thunderbolt device in place of the Mac.
- *Remedy:* unplug the cable and plug it in again, with the screen unlocked.
  The link comes up at the second plug, and each Mac then names the other.

**My designated address is gone after a restart (macOS).**
A device name taken from a map of domain UUIDs
(`RDMANY_DEVICE_NAMES=<UUID>=<name>`) no longer exists once either Mac of
the cable has restarted. The map's entry then selects no cable, the device
takes its default name (`rdma_<enX>`), and `RDMANY_DESIGNATED`,
`RDMANY_CM_DEVICES` or `FI_RDMANY_DEVICES` name a device that is not there
(the provider says so in one line at the process's first listing).
Use the interface name, which does not change, or make the map again after
the restart.

<a id="thunderbolt-bridge-loop"></a>
**Macs joined by more than one Thunderbolt path: heavy traffic nobody
started, busy processors, erratic timings (macOS).**
- *Cause:* macOS puts every Thunderbolt port into one bridge (`bridge0`,
  "Thunderbolt Bridge") and forwards broadcast packets between them. Its
  bridge runs no spanning tree, so a loop of cables circulates every
  broadcast packet that enters it, without end: two cables between two
  Macs, three Macs in a triangle, or one cable between two ports of the same
  Mac. A Mac whose "Thunderbolt Bridge" service is on sends such packets by
  itself within seconds, so the storm usually starts as soon as the loop
  closes.
- *Check:* `rdmany_tb_bridge status`, or `netstat -I bridge0 -w 1`
  (thousands of packets per second while nothing is running). Programs
  built on the library print a line that begins "rdmany: macOS's
  Thunderbolt Bridge".
- *Remedy:* on each Mac, `sudo rdmany_tb_bridge free`. It stops a storm in
  progress and holds across restarts (`docs/install-macos.md`, section 7,
  says what it changes; `restore` undoes it). The install script does it
  unless it was run with `keep-bridge`.
- *Stop it now, without the tool:* `sudo ifconfig bridge0 destroy` on each
  Mac of the loop. This lasts only until that Mac restarts or until a cable
  is plugged into it.
- Removing the "Thunderbolt Bridge" service in System Settings does not
  remove the bridge. (A Mac without that service has a silent bridge, so a
  loop of such Macs can stay quiet; the first broadcast from any Mac on the
  loop starts the storm.)
- Any timing taken while packets circle is meaningless: check before a
  measurement series.

**A Mac and a Linux host are cabled, but nothing arrives.**
- *Cause:* each host programs its own end of the path, and nothing
  negotiates the wire hop. A Mac picks its first free hop, while the Linux
  module uses 10, and frames sent on the wrong hop are dropped without a
  word.
- *Remedy:* start the Mac's programs with
  `RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10`.

**Frames flagged with CRC errors, or lost, under traffic, while the link
trains at full speed.**
- *Cause:* a marginal port or cable.
- *Remedy:* read the error counters of the lane adapters at both ends, then
  try another port or cable before you suspect the software. On Linux (root;
  the stock Thunderbolt driver's debugfs; one line per lane adapter):

  ```sh
  sudo sh -c 'for f in /sys/kernel/debug/thunderbolt/*-0/port*/regs; do awk -v f="$f" '"'"'$3=="0x01"{lane=1} $1=="0x0006"{a=$5} $1=="0x0007"{b=$5} $1=="0x0008"{c=$5} END{if (lane) print f, "header-errors", a, "invalid-hop", b, "ecc-drops", c}'"'"' "$f"; done'
  ```

  The three counts are the USB4 lane adapter's packets dropped for header
  errors, packets for a hop with no path, and credit packets dropped for ECC
  errors. On a healthy cable they stay flat over a minute of traffic. A
  growing invalid-hop count also shows a hop mismatch between a Mac and a
  Linux host (above).

## Starting a program

**A program waits a few seconds at start, then runs.**
- *Cause:* the lane it claims was left by a previous process whose last
  frames have not left yet. The Linux module and the macOS extension hand a
  lane over only once they have left, cleared.
- *Remedy:* none needed; the library waits up to
  `RDMANY_TB_ADOPT_WAIT_MS` (5 s).

**It fails with "still holds frames of its previous owner that the peer has
not taken".**
- *Cause:* the peer host never takes those frames: no program runs there on
  that cable.
- *Remedy:* start the program at the other end first. Otherwise, as root:
  - on Linux, tear the lane down (the hop is in the message, and in
    `/sys/class/infiniband/<device>/lanes`); it answers
    `teardown: PASS`:

    ```sh
    sudo build/provider-linux/rdmany_devtest teardown <device> <hop>
    ```

  - on a Mac, run `sudo rtbm_tool teardown <cable> [<channel>]` (the
    extension's test tool, `phy/thunderbolt/macos/kernel/tools/rtbm_tool.c`).

  The macOS extension tears down by itself a lane whose frames have
  not moved for 2 s.

**A queue pair fails to come up because another process holds the cable.**
- *Cause:* in 0.2 one process at a time uses a cable at each end. Another
  program holds its lane: often `ucx_info -d`, or a UCX program started
  with no device named, which takes a lane on every cable of the host while
  it runs.
- *What the library says (Linux)*, at ready-to-receive, one of:
  - "rdmany: <device>: the cable is held by another process (<program>,
    pid N); this release allows one process per cable: end that process, or
    use another cable": each holder is named once, and the parenthesis is
    left out when the device's `lanes` attribute cannot be read;
  - "rdmany: <device>: a lane an earlier process left, kept for wire hops A
    out B in with N descriptors per ring, is in the way of this one's (…):
    wait for it to be freed, or root can tear it down
    (docs/troubleshooting.md)";
  - "rdmany: <device>: a lane left by an earlier process still holds frames
    for the peer; it is freed when the peer's next process opens its end of
    the cable, or root can tear it down (docs/troubleshooting.md)";
  - where none of these applies, "claim of a lane on <device>, wire hops …:
    Device or resource busy".

  A process whose peer died before its first word holds the device's lanes
  while it waits, up to 30 s (`RDMANY_PEER_WAIT_MS`), and is named like any
  holder; it ends by itself. Root tears a left lane down as in the entry
  above.
- *What the library says (macOS)*, one of:
  - "rdmany: <device>: the cable is held by another process; this release
    allows one process per cable: end that process, or use another cable":
    the same sentence as on Linux, without the holder's name, which the
    Mac's extension does not report;
  - "rdmany: <device>: a lane left by an earlier process still holds frames
    for the peer; it is freed when the peer's next process opens its end of
    the cable, or by the extension itself once they have not moved for 2 s
    (docs/troubleshooting.md)";
  - "rdmany: <device>: a lane an earlier process kept for the peer
    (RDMANY_TB_KEEP=1) is parked on this cable under another geometry or
    mode; root can tear it down: sudo rtbm_tool teardown <cable> <channel>
    (docs/troubleshooting.md)";
  - "rdmany: <device>: a lane left by an earlier process is still parked on
    this cable, with nothing pending; the extension frees it by itself
    within a few seconds: try again then (docs/troubleshooting.md)";
  - "rdmany: <device>: the cable's lane is taken, by another process or by a
    lane an earlier process left there; try again in a few seconds
    (docs/troubleshooting.md)", when the holder left between two calls.
- *Remedy:* end that program, or run the two programs on different cables.
  Give UCX programs their device (`UCX_NET_DEVICES=<device>:1`), and check an
  installation with `ibv_devinfo` or `rdmany_devinfo`, which claim nothing.
  `/sys/class/infiniband/<device>/lanes` names the process that holds a lane
  (Linux).

**Registering memory fails (Linux).**
- *Cause:* registered memory counts against the locked-memory limit
  (`RLIMIT_MEMLOCK`), 8 MiB by default for an ordinary user on Ubuntu. Most
  real programs need more: RCCL registers about 20 MB per rank, for example.
- *Remedy:* raise the limit as `docs/install-linux.md`, section 5, says:
  a line `<user> - memlock unlimited` in a file of
  `/etc/security/limits.d/`, then log in again. The provider's own message
  ("a region of ... bytes could not be registered: the kernel refused to
  pin its pages ...") gives the same remedies.

**`ibv_devices` lists nothing (Linux).**
- *Cause:* the module is not loaded, or the system's `libibverbs` does not
  load our provider.
- *Remedy:* check `lsmod | grep rdmany_tb`, then the provider's install
  (`docs/install-linux.md`, section 4).

**"Driver rdmany does not support the kernel ABI" (Linux).**
- *Cause:* the provider and the kernel module come from different releases.
- *Remedy:* build and install both from the same release.

**"Permission denied" when a program opens the device (Linux).**
- *Cause:* the host limits the RDMA devices to a group (the udev rule of
  `docs/install-linux.md`), and the user is not in it, or has not logged in
  again since being added.
- *Remedy:* add the user to that group and log in again.

## While running

**An AMD USB4 host router's second ring pair does not work (Linux).**
- *Cause:* a process holds a lane toward a host that has no lane on that
  cable (a datagram listener, or `ucx_info -d` while it runs). Until it
  exits, the router's other ring pair cannot work.
- *Remedy:* end that process. Name the device for UCX (`UCX_NET_DEVICES`),
  and check an install with `ibv_devinfo` or `rdmany_devinfo`, which hold no
  lane.

**On an AMD USB4 host router, IP over the same cable receives but nothing it
sends arrives (`thunderbolt_net` beside this module, Linux).**
- *Cause:* the router has two data ring pairs, and a drained lane is kept
  there after its owner exits (`keep_paths`, on by default on these routers).
  Such a lane, `state parked` and `owner none` in
  `/sys/class/infiniband/<device>/lanes`, still occupies a ring pair. Seen on
  one host: ping lost every packet, with no kernel error.
- *Remedy:* only if that lane shows `tx_pending 0`, tear it down as root, then
  turn the keeping off for that device:

  ```sh
  cat /sys/class/infiniband/<device>/lanes
  sudo build/provider-linux/rdmany_devtest teardown <device> <hop>
  echo 0 | sudo tee /sys/class/infiniband/<device>/keep_paths
  ```

  The write is refused (`EBUSY`) while the device holds any lane, so the
  teardown comes first. A drained lane is then torn down when its owner
  releases it. The setting lasts until the module is loaded again; the module
  parameter `keep_paths=0` sets it for every device at load. On that host, IP
  and RDMA then both worked on the cable.


**The process stops with a message about a lost link (exit status 74 on
macOS; an abort on Linux).**
- *Cause:* the peer was killed, stopped, or stayed silent for the keep-alive
  limit (5 s); or the link was given up (`docs/semantics.md`, "Limits of
  resending"), for instance after frames lost more times than the resend
  stage (R2) allows, or at the first lost frame on a link without R2 (by
  default joined cables; any link where one end has `RDMANY_LINK_R2=0`). By
  default the library then stops the process (`RDMANY_ON_LINK_LOSS=abort`).
  The message names the cause.
- *A core file after a lost peer* is that default policy (`abort`), not a
  crash. `RDMANY_ON_LINK_LOSS=error` makes the program get errors instead.
- *Remedy:* `RDMANY_ON_LINK_LOSS=error` makes such failures come back as
  error completions, for applications that handle them; RCCL needs it.
  After a lost peer the link itself stays up, and the peer's next process
  is served on it. Queue pairs made through `librdmacm` or the libfabric
  provider already fail with errors instead of stopping the process
  (`docs/semantics.md`, "When a queue pair fails").

**Throughput lower than expected.**
- *Cause:* frames that come damaged or are lost on the cable are sent
  again (the resend stage, R2, on by default on a single cable), which
  keeps the link up but costs time. A marginal cable or port does this all
  the time.
- *The marginal-link line:* on a healthy link the library prints nothing
  about it. On a marginal one it prints one line, with the rate of frames
  sent again and the counts. The line appears when more than 1 frame in
  100 was sent again, over at least five separate losses: about one frame
  lost in 7,000, where throughput first falls measurably.
  `RDMANY_QUIET=1` silences the library's advisory lines, meaning lines
  printed when nothing failed (today the marginal-link line alone); it
  never silences a line that explains a failure (a lost peer, a refused
  far end, a policy stop).
- *Check:* run the program with `RDMANY_DEBUG=1`. At a device's last close
  each link on it prints a line "stage R2: N frames came damaged, M losses
  asked to be made good (...), K rounds sent again (...)", only when one
  count is nonzero; a link over several lanes also prints a "stage R2 (both
  ends)" line with `RDMANY_LANES_STATS=1`. Nothing of this can be read while
  the program runs. The line and the debug counts come at a device's last
  close; a program that exits without closing its devices shows neither.
- *What a sound cable shows:* none. Over this transport between an AMD USB4
  Linux host and a MacBook Pro M5 Max, no frame came damaged in about 2.96
  million frames sent, and the resend rounds counted on about 294,000 of
  them were 0 (2026-12-01). Under the stock Linux driver, the AMD host's two
  ports looped by one cable showed one damaged frame in 12,000 to 33,000.
- *Remedy:* any count at all on a short run points at a marginal cable or
  port: try another cable, or another port at either end.

**Is my cable marginal?**
- The line that names a marginal link, and the counts of
  `RDMANY_DEBUG=1`, come when a program closes its device. MPI jobs and
  rdma-core's tools close their devices. The line appears when more than
  1 frame in 100 was sent again, over at least five separate losses: about
  one frame lost in 7,000, where throughput first falls measurably.
- *The reliable check:* run a stock test on the same cable,
  `ibv_rc_pingpong` (`docs/install-linux.md`, section 9;
  `docs/install-macos.md`, section 8), or perftest for a longer run. It
  closes its device, and prints the line if the cable is marginal.
- A program that is stopped rather than ending may never close its
  device, and then shows nothing: use the stock test.
- *Your own Python program with JACCL and MLX:* let it end normally. A
  handler that turns `SIGTERM` into a normal exit keeps the line.

**An AMD USB4 host router stops sending (Linux).**
- *Cause:* such a router's transmit side can stop when a path is
  deactivated over queued frames, a fault its maker states. The module
  avoids that case, but a cable pulled during traffic can still leave the
  router waiting.
- *Remedy:* reset the host interface: `docs/install-linux.md`, section 10,
  has the commands, which the kernel also prints. The module can do it by
  itself with `auto_reset=2`; that drops every link of that host interface
  (`SECURITY.md`).

**RCCL (AMD GPUs).**
- Set `RDMANY_ON_LINK_LOSS=error`.
- Never run two ranks on one GPU.
- RCCL 2.27.7 needs `-DCOLLTRACE=OFF` to build for gfx1151.

## exo on Macs

**exo's peers do not find each other ("No route to host").**
- *Cause:* macOS's Local Network privacy blocks exo's Python until it is
  allowed. A process started over ssh never gets the prompt and stays
  blocked.
- *Remedy:*
  - start the node in the Mac's graphical session, not over ssh
    (`docs/exo-on-macs.md`);
  - allow **Local Network** for that Python in **System Settings > Privacy
    & Security**;
  - restart the node: a permission granted while a process runs applies
    only to processes started afterwards.

**exo refuses to place a model: not enough memory.**
- *Cause:* exo counts the memory available now, and other applications or
  the file cache hold it.
- *Remedy:* close other applications and run `sudo purge` on each Mac, then
  ask for the placement again.

**exo refuses tensor mode on three Macs.**
- *Cause:* in tensor mode the number of nodes must divide the model's
  attention heads. For the Qwen3.5 and Qwen3.8 models tried, that means 2 or
  4 nodes, never 3.
- *Remedy:* use 2 or 4 Macs. Alternatively use pipeline mode, though over
  three nodes it cannot beat one node for a single stream; or use the
  uneven split of `docs/exo-on-macs.md`.
