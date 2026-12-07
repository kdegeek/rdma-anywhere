# Lucebox's two-box cluster over a USB4 cable

[Lucebox](https://github.com/Luce-Org/lucebox) can split DeepSeek V4 across
two boxes, each holding half of the experts (its "cluster mode"). Each
decode step sends about a hundred small sums between the boxes as RDMA
writes; prompt-sized sums go through RCCL's InfiniBand transport. Both use
the standard verbs API, so with this project the USB4 cable between the two
boxes becomes the RDMA device the engine names (`rdmany0`, or the name
`ibv_devices` shows on that box: section 3).

The engine is used as it is: you name our device in its flags.

> **Not run between two boxes.** This project's bench has one AMD box.
> Lucebox's cluster mode has not run over this transport, and two AMD boxes
> have never been cabled to each other.
>
> What has run, on that one box: the engine's decode exchange as its own
> verbs calls make it (`integrations/lucebox/fastreduce-check`, both ends
> over the module's software cable), and RCCL's InfiniBand transport coming
> up with one 4 KiB all-reduce (the table below). Where the engine asked
> what our device did not give, this project changed (the tie-break between
> two AMD ends, section 2) or this guide says what to set (the failure
> policy, the locked-memory limit, the GID index, RCCL's fallback to
> sockets, and the forms of the device name and head address the engine
> takes).
>
> If you have two boxes, you are the first to try, in this order: the cable
> between the two AMD routers (section 2), `fastreduce-check` between the
> boxes (section 3), then the engine with `--cluster-selftest` (section 4).
> A report of each is worth sending.

## What has and has not been run

| Piece | State | Where |
|---|---|---|
| The engine's decode exchange, as its own verbs calls make it, without a GPU (`integrations/lucebox/fastreduce-check`) | passes: 133,252 exchanges with every byte checked and no flag ever ahead of its row, plus RCCL-shaped queue pairs in a second context of the same process | one Linux host, both ends over the module's software cable (no router), 2026-11-30 |
| RCCL 2.27.7's InfiniBand transport | comes up; one 4 KiB all-reduce, result checked; nothing larger | the same host and software cable, two ranks on one iGPU |
| The GPU side: the GPU waiting on a flag our library wrote, then reading the row from pinned memory | not run with this engine | |
| Two AMD USB4 hosts cabled to each other | never run | |
| Lucebox in cluster mode, end to end | not run | |
| An AMD USB4 host and an Intel Thunderbolt 4 laptop over one cable | stock ping-pongs, MPI; 3.87 µs one way at 8 bytes | 2026-11-30 |

## What you need

- **Two boxes laid out as Lucebox's cluster mode expects**: each with a
  Radeon AI PRO R9700 and a Ryzen AI MAX+, the R9700 as `hip:0` (its
  target) and the integrated GPU as `hip:1` (its expert device). A
  cluster rank needs both GPUs: the public engine refuses a rank on one GPU.
- **A model of the DeepSeek V4 family** (cluster mode serves no other),
  stored at **the same path** on both boxes: the ranks compare the path.
- **The same Lucebox commit, built with `-DLUCE_CLUSTER=ON`**, on both
  boxes: the ranks also compare their builds. Linux with ROCm 7.2 or newer,
  and the integrated GPU's memory set as Lucebox's README says.
- **RCCL**: the one ROCm ships. Each rank's communicator runs on its target,
  the R9700, for which ROCm 7.2.4's RCCL 2.27.7 has code. Only if you make
  the integrated GPU the target do you need another RCCL: 2.27.7 has no
  gfx1151 code, and builds for it only with `-DCOLLTRACE=OFF`.
- **One USB4 or Thunderbolt 4/5 data cable**, USB4 port to USB4 port, no
  dock or hub between.
- **An ordinary IP network between the boxes** (Ethernet or Wi-Fi). The
  engine's control channel, RCCL's bootstrap and the decode exchange's
  address swap are TCP; the cable carries RDMA only.
- **This project's 0.2 release** on both boxes (`modinfo -F version
  rdmany_tb` says 0.2.0).

The two boxes are called `box-a` (rank 0, it serves the API) and `box-b`
(rank 1) below; `box-a` is `192.0.2.1` on the IP network.

## 1. Install the transport on both boxes

1. Follow `docs/install-linux.md`, sections 1 to 5 and 7, on each box. The
   locked-memory limit (section 5) is not optional here: the engine
   registers 160 MiB for its decode exchange, and RCCL more.
2. Install the verbs headers too; Lucebox's build needs them:
   `sudo apt install libibverbs-dev`.
3. Keep the kernel's Thunderbolt network driver away from the cable:

   ```sh
   echo "blacklist thunderbolt_net" | sudo tee /etc/modprobe.d/rdmany-no-tbnet.conf
   sudo modprobe -r thunderbolt_net
   ```

   On an AMD USB4 host router it takes a ring pair as soon as a host is
   plugged in. Our AMD test host runs without it; IP over the same cable
   beside our module has not been tried there.

## 2. Load the module: the tie-break between two AMD ends

An AMD router's end of a cable does not send the first frame of a lane:
the module holds it back, because of a transmit fault that AMD states for
these routers. With AMD at both ends, the module's tie-break decides
(`tiebreak`, on by default): each host tells the other, among the
properties the Thunderbolt driver exchanges when two hosts discover each
other, which of its host interfaces may not send first, and the end whose
domain UUID is the lower sends the lane's first frame, and the other waits.
That end holds the first frame back for about a second after the lane
becomes quiet (`tiebreak_ms`), so the first exchange on a fresh lane starts
about a second late. There is no parameter to set for the tie-break: load
the module the same way on both boxes:

```sh
sudo insmod build/rdmany_tb/$(uname -r)/rdmany_tb.ko                # both boxes
```

**Not run between two boxes:** the tie-break has run on the module's
software cable (the link core's model and the stock tools), not between two
AMD routers. If no lane comes up between the boxes, load the module with
`send_first=1`, a load-time parameter, on one of the two boxes only, box-a
here (its host interfaces then send a lane's first frame, and it takes no
part in the tie-break):
`cat /sys/class/infiniband/<device>/position` then shows `send_first 1` on
box-a and `send_first 0` on box-b; the setting applies to every USB4 port
of box-a.

A cable between AMD routers can carry two lanes, one per ring pair (the
module puts no cap of its own on lanes there); one lane gives about
1.15 GB/s out of such a router (`docs/install-linux.md`, section 10).

## 3. Check the cable

Each box takes its device's name from `ibv_devices`: a box whose cable is
on its second USB4 host interface has `rdmany1` and no `rdmany0`.

```sh
ibv_devices
DEV=rdmany0                            # an example: the name ibv_devices showed on this box
ibv_devinfo -d $DEV                    # PORT_ACTIVE, link_layer Ethernet
cat /sys/class/infiniband/$DEV/ports/1/gids/1
```

**You should see** an address of the form `0000:...:ffff:a9fe:1a2b` at
GID index 1, the index the engine uses. Nothing needs to be set there.

Then a ping-pong across, at that index:

```sh
ibv_rc_pingpong -d $DEV -g 1                     # on box-a
ibv_rc_pingpong -d $DEV -g 1 192.0.2.1           # on box-b
```

Then the engine's own decode exchange, without a GPU
(`integrations/lucebox/README.md` builds it):

```sh
RDMANY_ON_LINK_LOSS=error ./fastreduce-check --rank 0 --dev $DEV --head 192.0.2.1 --rccl-ctx   # box-a
RDMANY_ON_LINK_LOSS=error ./fastreduce-check --rank 1 --dev $DEV --head 192.0.2.1 --rccl-ctx   # box-b
```

**You should see** on both boxes `every byte checked ... flags never early`
and `PASS`. If nothing gets across (the ping-pong waits at both ends, then
fails), check that the tie-break ran or set `send_first=1` on one box
(section 2).

## 4. Start Lucebox on both boxes

Build it with its cluster option, on both boxes from the same commit:

```sh
cmake -S server -B server/build-hip -DCMAKE_BUILD_TYPE=Release \
  -DLUCE_GPU_BACKEND=hip -DLUCE_HIP_ARCHITECTURES="gfx1201;gfx1151" -DLUCE_CLUSTER=ON
cmake --build server/build-hip --target luce_server -j"$(nproc)"
```

Then, in the shell that starts the server, on both boxes:

```sh
ulimit -l unlimited
export RDMANY_ON_LINK_LOSS=error
export NCCL_NET=IB
```

- **`RDMANY_ON_LINK_LOSS=error`**: when the other box is lost, RCCL and the
  engine see failed completions and stop on their own terms; the engine
  first releases what its GPUs wait on. Under the default, `abort`, our
  library would stop the process at once, with GPU queues still waiting:
  in our runs a process ending that way has reset an R9700, and left an
  integrated GPU taking no new work. `docs/semantics.md`, "When a queue
  pair fails".
- **`NCCL_NET=IB`** makes RCCL fail rather than fall back to sockets
  without saying so.

Start box-a first, then box-b, each with Lucebox's single-box command for
the model plus the cluster flags:

```sh
# box-a
./server/build-hip/luce_server models/ds41/DeepSeek-V4.1-Flash-1017-ROCMFP2S-IM1017.gguf \
  --draft models/ds41/DeepSeek-V4.1-Flash-1017-DSpark-draft-MXFP4-Q8.gguf \
  --cluster-size 2 --cluster-rank 0 --cluster-head 192.0.2.1:9400 \
  --cluster-ifname enp1s0 --cluster-ib-hca $DEV:1 --cluster-gid-index 1
# box-b: the same, with --cluster-rank 1 and its own interface and device names
```

This command line has not run between two boxes: Lucebox publishes none for
its cluster mode, and this one adds the flags of `luce_server --help` to the
engine README's 128 GB command.

- **`--cluster-head`: an IPv4 address of box-a**, not a host name. The
  decode exchange reads it as an IPv4 address and otherwise stays off.
- **`--cluster-ib-hca <device>:1`, with no leading `=`.** The engine hands
  it to RCCL as `NCCL_IB_HCA` and gives its decode exchange the part before
  the colon, which must be the device's exact name.
- **`--cluster-gid-index 1`.** RCCL does not find our GID by itself
  (`docs/semantics.md`, "Addresses").
- **`--cluster-ifname`**: the interface of the IP network between the
  boxes.
- **Open TCP between the boxes**: 9400 (the control channel), 9500 (the
  decode exchange's address swap, the control port plus 100), and RCCL's
  bootstrap ports on that interface.
- The engine sets the rest itself (no GPU Direct, two queue pairs per RCCL
  connection, RCCL's Simple protocol, its decode exchange on, a 15 s stall
  watchdog), and leaves alone any variable you set.
- `--cluster-selftest` on both boxes checks RCCL across the cable once the
  model is loaded (1,000 all-reduces of 64 KiB and 43 of 16 MiB, results
  checked), then exits: box-a prints `selftest PASSED`.
- Optional: `RDMANY_RMA_SPIN_US=inf` keeps our library's receiving thread
  spinning, so the first exchange after a pause lands in tens of
  microseconds instead of 112 to 199 µs (the default, in which it naps); it
  costs one processor core.

## 5. A first request, and how to see the cable carry it

```sh
curl -s http://192.0.2.1:8080/v1/chat/completions -H 'Content-Type: application/json' \
  -d '{"messages":[{"role":"user","content":"Hello"}],"max_tokens":64}'
```

**You should see**:

- in each box's log: `fast reduce up on <device> gid 1`, then
  `[fast-reduce] seq 1 delivered`. A line `fast reduce unavailable, keeping
  RCCL` means decode goes through RCCL instead: section 7;
- with `NCCL_DEBUG=INFO`: `Using network IB` and `via NET/IB/0`;
- `tx_posted` and `rx_posted` growing during the request in
  `cat /sys/class/infiniband/$DEV/stall`, and one lane whose owner reads
  `owner luce_server[<pid>]` in `cat /sys/class/infiniband/$DEV/lanes`.

## 6. What to expect

- **Lucebox over this transport: not measured.**
- The decode exchange without a GPU (`fastreduce-check`), one host over the
  module's software cable, so no router and no cable; a loaded host,
  2026-11-30:

  | Rows | From the peer's post to the flag seen |
  |---|---|
  | 61,440 bytes, 97 per step about 0.3 ms apart | median 10 to 13 µs, 99th percentile 46 to 55 µs |
  | mixed, 10 to 320 KB, back to back | median 18.5 to 22 µs |
  | the first after 2.5 s of quiet (2026-12-01, the median of each rank) | 112 to 199 µs by default (max 260 µs); 472 to 833 µs with the quiet form, `RDMANY_RMA_NAP_MS=1000` (max 3.8 ms); 52 to 64 µs with `RDMANY_RMA_SPIN_US=inf` (max 340 µs) |

- A real cable adds the routers' own time: 3.87 µs one way at 8 bytes
  between an AMD and an Intel host; AMD to AMD not measured.
- Our library's receiving thread keeps one processor core busy while the
  exchanges run, beside the engine's own progress thread and RCCL's.

## 7. When it goes wrong

**Nothing crosses the cable: the ping-pong waits at both ends, then fails.**
- *Cause:* both AMD ends held back their first frame (for example if
  `tiebreak=0` was set, or the Thunderbolt property exchange did not pick a
  winner).
- *Remedy:* keep the default `tiebreak=1`, or set `send_first=1` on exactly
  one box (section 2).

**`fast reduce unavailable, keeping RCCL` in the log.**
- *Cause:* the decode exchange could not start at one end: `--cluster-head`
  is a name rather than an IPv4 address, `--cluster-ib-hca` starts with `=`,
  TCP port 9500 is closed, or the locked-memory limit stopped a
  registration (`ibv_reg_mr failed (memlock limit?)`).
- *Remedy:* fix that one at both ends. Decode still works, more slowly.

**A rank prints `STALL`, then `GPU released, exiting` about 15 s later.**
- *Cause:* the other rank stopped, or its box was lost. After 15 s without
  the peer's row, each rank's watchdog releases its GPU waits for 15 s, then
  ends the rank.
- *Remedy:* look at the other box first. If its router reports that it
  "has stopped sending", reset the host interface (`docs/install-linux.md`,
  section 10).

**A GPU resets, or the integrated GPU takes no new work, after a rank was
killed.**
- *Cause:* a process ended while a GPU queue waited on a flag in its memory.
- *Remedy:* never `kill -9` a rank: stop it with Ctrl-C or SIGTERM, and run
  with `RDMANY_ON_LINK_LOSS=error`. The R9700 recovered from its resets; an
  integrated GPU left in that state has not come back without a restart.

**The model load starves, or runs slowly, with memory apparently free.**
- *Cause:* the amdgpu driver's page pool keeps freed GPU pages (up to half
  the RAM); swap takes the engine's own pages while a large model loads.
- *Remedy:* before loading, `echo 2 | sudo tee /proc/sys/vm/drop_caches`;
  for timed runs, turn swap off or lower `vm.swappiness`.

**Timings that make no sense.**
- Warm up for about 10 s: the integrated GPU's clock ramps up over 5 s.
- Turn the caches off for comparisons (`--prefix-cache-slots 0 --no-kv-cache`)
  and set every sampling penalty explicitly.
- Do not profile the cluster path with `rocprofv3 --kernel-trace`: under it
  the engine produced wrong tokens in our runs.

More in `docs/troubleshooting.md`.
