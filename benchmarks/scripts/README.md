# The benchmark scripts

Small wrappers around the tree's own tools. They run one end each: start the
server end on one host, then the client end on the other. They take device
names and addresses from the environment or the command line and
know nothing of any particular machine. Each prints its settings into its
output folder with the `RDMANY_*` variables in force, and stops at the first
run that does not end with status 0.

| Script | What it does | Tables |
|---|---|---|
| `benchmarks/scripts/perf-pair.sh server\|client lat\|bw [address]` | runs `rdmany_perf` `ROUNDS` times (default 5) with the sizes and counts of the tables (latency: 20,000 verified round trips per size, sizes 8, 4096, 51200 and 1048576; throughput: 2,000 messages of 52,429 and 1,048,576 bytes), a pause of `GAP` seconds (default 16) between runs | sections 1, 2 |
| `benchmarks/scripts/perf-summary.py <outputs>` | the median of the rounds' p50 (and p99) per size from the `R lat` lines, the median rate from the `R bw` lines; lines with payload errors left out | sections 1, 2 |

Examples (placeholders in angle brackets):

```sh
# a Mac and a Linux host, Mac in ring mode, one lane, five rounds
RDMANY_LANES=- DEV=<device> EXTRA='-a <server address>' sh benchmarks/scripts/perf-pair.sh server lat   # on the Linux host
RDMANY_LANES=- RDMANY_TB_MODE=ring DEV=<device> sh benchmarks/scripts/perf-pair.sh client lat <server address>   # on the Mac
python3 -I benchmarks/scripts/perf-summary.py perf-out/lat-client-*.txt

# two lanes, the server sending (-R at both ends)
RDMANY_LANES=-,11 SWAP=1 DEV=<device> EXTRA='-a <server address>' sh benchmarks/scripts/perf-pair.sh server bw
RDMANY_LANES=-,11 SWAP=1 DEV=<device> sh benchmarks/scripts/perf-pair.sh client bw <server address>
python3 -I benchmarks/scripts/perf-summary.py perf-out/bw-server-*.txt      # the sending end prints the rate
```

The server's `-a` names the address its listener binds; without it,
`rdmany_perf` binds the device's designated address, else 127.0.0.1.

## Not written, and what they would do

- **An alternated A/B script** (section 3): one session that runs two builds
  of `rdmany_perf` (the engine's own front, `build/engine/rdmany_perf`, and
  the one built against the verbs library) in turn, round after round, and
  passes when the second's median lies inside the first's spread. It needs
  both ends to switch builds in step, which takes a driver that reaches both
  hosts; the bench's driver did that over its own remote shells, which do not
  belong in a public tree. With `perf-pair.sh`, run the two builds by hand in
  alternation (`PERF=<build A>`, then `PERF=<build B>`, the same `OUT`) and
  compare with `perf-summary.py`.
- **The two-cable aggregate** (section 1.5): two `perf-pair.sh` pairs at once,
  one per cable, with large `ITERS` so that the streams overlap (the bench used
  streams of about 5.7 s); add the two rates. The joined link of the same
  section is one `perf-pair.sh` pair with `RDMANY_JOIN_DEVICES` naming both
  devices at each end.
