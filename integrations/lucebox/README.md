# Lucebox's cluster mode

The guide is `docs/lucebox-cluster.md`. This folder holds one check.

## `fastreduce-check`

Lucebox's two-box cluster mode moves each decode-step sum with an RDMA
write of the row into the peer's pinned memory, chained on the same queue
pair to a 4-byte write of a sequence number into the peer's flag word, which
the peer's GPU waits on. `fastreduce-check` issues exactly that, from host
threads and with no GPU: the engine's queue pair attributes, region layout
(160 MiB, 256 slots), chained work requests, completion polling and address
exchange over TCP. A thread standing in for the GPU waits for each flag in
memory and then checks every byte of the peer's row.

With `--rccl-ctx`, a second device context in the same process also holds
queue pairs shaped as RCCL's network transport makes them for Lucebox (two
per connection, relaxed-ordering registrations, the ECE query, writes with
immediate data), and exchanges checked data on them during the run.

**What a pass shows**: the device serves the engine's decode exchange as the
engine issues it, the row whole before its flag, and how long the flag
takes. **What it does not show**: the GPU's side (the flag seen by the GPU,
a kernel reading pinned memory), RCCL itself, the engine's prompt traffic.

### Build

```sh
sudo apt install libibverbs-dev
cc -O2 -pthread -o fastreduce-check fastreduce-check.c -libverbs
```

### Run

Rank 0 first, then rank 1, each naming its own device and rank 0's IPv4
address on the network between the boxes:

```sh
ulimit -l unlimited
DEV=rdmany0          # an example: the name ibv_devices shows on each box
RDMANY_ON_LINK_LOSS=error ./fastreduce-check --rank 0 --dev $DEV --head 192.0.2.1 --rccl-ctx   # box-a
RDMANY_ON_LINK_LOSS=error ./fastreduce-check --rank 1 --dev $DEV --head 192.0.2.1 --rccl-ctx   # box-b
```

On one host over the module's software cable (`soft=1`), use `--dev
rdmanys0` and `--dev rdmanys1` with `--head 127.0.0.1`.

It uses TCP ports 9500 (the engine's own, set with `--port`) and the next
one. A run takes about 15 s: 20,000 rows back to back, 40 steps of 97 rows
about 0.3 ms apart, then 3 rows each after 2 s of quiet. Any unknown
option prints the others.

**You should see**, at each end, a line `... every byte checked (... MiB
of peer rows), flags never early`, the latencies of each phase, and `PASS`;
exit status 0. A row found incomplete when its flag arrived prints `the flag
came before its row` and fails the run.

`--must-fail-flag-first` posts each flag before its row. That run must
fail: it shows that the checker sees a flag that overtakes its row.

### Measured

One host, the module's software cable (no router, no cable), the 0.2
candidate, a loaded host (load average 6 to 9), 2026-11-30: three runs,
133,252 rows from 10 to 320 KB with every byte checked and no flag early;
path MTUs 4096, 2048 and 1024; the second context's 8 queue pairs passing
alongside. From the peer's post to its flag seen, 61,440-byte rows at the
decode rhythm: median 10 to 13 µs, 99th percentile 46 to 55 µs. The
must-fail run failed at its first row, as it must.

Not run between two boxes over a real cable: that run, `fastreduce-check`
between the two boxes (`docs/lucebox-cluster.md`, section 3), is the first
step for a reader who has them.
