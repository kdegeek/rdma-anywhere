#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# run.sh <build directory> - tests of librdmany-engine on the simulation backend.
#
# The scenarios of test_verbs are repeated under several host models:
#   default   write-combining model, bus addresses chosen, caller memory mapped in place
#   nodirect  no mapping of caller memory: every message through the bounce arena
#   nochoose  the system chooses bus addresses (as on macOS): bounce only
#   none      plain shared memory, no write-combining model
#   wire      stores delivered by a wire thread after 2.5 us, at 2.5 GB/s
#   mac1      macOS, driver ABI 1: one DMA buffer per endpoint placed by the
#             system, cut into one aligned area per peer slot (rxpool)
#   mac2      macOS, driver ABI 2: one DMA buffer per area, aligned by the driver
# Some scenarios set their own model for one port (mesh-mac-and-linux,
# two-uplinks*: the Mac on port 1 of a three-port fabric).
# Then the two benchmarks run for a short time, with payload checks.
# Last, the direct-cable backend (the write window emulated over a frame link,
# docs section 14) on its simulated link: the two-host scenarios, plain and with
# eager credits, and the two benchmarks. The scenarios with three ports are not
# run there: a cable has two ends.
# Then the routed links (backend sim-route): the same two-host scenarios on a virtual
# link, and the fabrics of three to five nodes with relays (see below).
# Last, striped links (backend sim-lanes): one link over several lanes (see below).
# RDMANY_TEST_DIR: where the simulated fabrics live (default /dev/shm, else /tmp).
set -u
OUT="${1:?build directory}"
fail=0
run() { echo "== $1"; shift; "$@" || fail=1; }

run "layouts and encodings" "$OUT/test_layout"
# shared state that several threads of one process touch (the races themselves: make races, under ThreadSanitizer)
run "races between threads of one process" "$OUT/test_races"
run "scenarios, default model" "$OUT/test_verbs"
# a refused queue pair gives back what it took, with per-stage accounting on (the scenario sets RDMANY_PROF=1)
run "an eighth queue pair refused 2000 times keeps no memory" "$OUT/test_verbs" eighth-qp-no-leak
# The same with a Mac's long sleeps (a timer slack of 50 ms; Linux only, elsewhere the variable is ignored), twenty
# times, the binding's wait shortened to 3 s: its two ends must not part before both have bound their seven queue
# pairs. Without that, a run in four or five failed here as one in thirteen did on a Mac.
e8_slack() {
  for i in $(seq 1 20); do
    env RDMANY_TEST_TIMER_SLACK_NS=50000000 RDMANY_CONNECT_TIMEOUT_MS=3000 "$OUT/test_verbs" eighth-qp-no-leak \
      > "$OUT/e8-slack.log" 2>&1 || { echo "run $i of 20 failed:"; cat "$OUT/e8-slack.log"; return 1; }
  done
  echo "20 runs ok"
}
run "an eighth queue pair refused, with a Mac's timer slack, 20 runs" e8_slack
# Scale: limits that must hold, or fail loudly, never silently (the scale- scenarios, engine only)
run "scale: forty nodes left open are all detached at exit" "$OUT/test_verbs" scale-nodes-detached-at-exit
run "scale: forty members in RDMANY_NODES all listed; a bad entry refused" "$OUT/test_verbs" scale-route-nodes
run "scale: nineteen peer slots on one endpoint, nineteen devices in one process" "$OUT/test_verbs" scale-peer-slots
run "scale: nineteen peer slots, bounce placement only" env RDMANY_SIM_CAPS=nodirect "$OUT/test_verbs" scale-peer-slots
run "scale: a glue's devices past 288, and a full table refuses" "$OUT/test_verbs" scale-devices
run "scale: max_qp queue pairs made, the next refused (ENOMEM)" "$OUT/test_verbs" scale-max-qp
run "scale: max_qp on the simulated cable" env RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" scale-max-qp
# A peer of another release (its header's version or layout word differs): refused at both ends, never misread, the
# policy told once; on the write window, the simulated cable, a routed link and a striped one, under no policy
# (the engine alone) and the provider's two
for be in sim sim sim-route sim-lanes; do
  for pol in none error abort; do
    run "scale: a peer of another release refused, backend $be, policy $pol" \
      env RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=$([ $pol = none ] || echo $pol) "$OUT/test_verbs" \
      scale-header-version scale-header-layout
  done
done
run "scenarios, nodirect" env RDMANY_SIM_CAPS=nodirect "$OUT/test_verbs"
run "scenarios, nochoose" env RDMANY_SIM_CAPS=nochoose "$OUT/test_verbs"
run "scenarios, no write-combining model" env RDMANY_SIM_MODEL=none "$OUT/test_verbs"
run "scenarios, macOS model, driver ABI 1 (one buffer cut into areas)" env RDMANY_SIM_CAPS=mac1 "$OUT/test_verbs"
run "scenarios, macOS model, driver ABI 2 (one buffer per area)" env RDMANY_SIM_CAPS=mac2 "$OUT/test_verbs"
run "scenarios, wire delay" env RDMANY_SIM_WIRE=2500:2500000000 "$OUT/test_verbs" order backpressure wrap limits peer-killed mesh-of-three two-uplinks
# Bounce extents that walk the arena (the macOS models do it by default; here on the default
# model with every message through the arena, over the whole arena and over a short span).
run "scenarios, rotating placement" env RDMANY_BOUNCE_ROTATE=-1 RDMANY_SIM_CAPS=nodirect "$OUT/test_verbs"
run "scenarios, rotating placement over 64 KiB, wire delay" env RDMANY_BOUNCE_ROTATE=65536 RDMANY_SIM_CAPS=nodirect RDMANY_SIM_WIRE=2500:2500000000 "$OUT/test_verbs" order backpressure wrap limits mesh-of-three two-uplinks
# Eager credits (RDMANY_EAGER, docs section 6.2). Some scenarios are left out because they
# pin the behaviour eager credits give up: a send that waits for the posted receive
# (peer-closes, peer-killed and the peer-restart ones expect it flushed) and an oversized
# send refused at the sender (limits).
EAGER_OK="order backpressure wrap wrap-small-arena seven-queue-pairs two-threads mesh-of-three mesh-mac-and-linux two-uplinks two-uplinks-abi2"
run "scenarios, eager credits" env RDMANY_EAGER=2 "$OUT/test_verbs" $EAGER_OK
run "scenarios, eager credits, macOS model" env RDMANY_EAGER=2 RDMANY_SIM_CAPS=mac2 "$OUT/test_verbs" $EAGER_OK
run "scenarios, eager credits, wire delay" env RDMANY_EAGER=2 RDMANY_SIM_WIRE=2500:2500000000 "$OUT/test_verbs" order backpressure wrap mesh-of-three two-uplinks

perf() {
  mode="$1"; shift
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-perf-$$"; rm -rf "$dir"
  port=$((20000 + $$ % 20000))
  RDMANY_BACKEND="${PERF_BACKEND:-shm}" RDMANY_SIM="$dir:1" "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  RDMANY_BACKEND="${PERF_BACKEND:-shm}" RDMANY_SIM="$dir:2" "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1; rc=$?
  wait "$spid" || rc=1
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode failed"; cat "$dir.server"; }
  rm -rf "$dir" "$dir.server"
  return "$rc"
}
run "ping-pong, payload checked" perf lat -n 2000 -v -s 8,4096,16384,524288,1048576
run "streaming" perf bw -n 4000 -s 4096,65536,1048576
perf_env() { e="$1"; shift; ( export $e; perf "$@" ); }
run "ping-pong with eager credits, payload checked" perf_env "RDMANY_EAGER=2 RDMANY_PROF=1" lat -n 2000 -v -s 8,4096,16384,524288
run "streaming with eager credits" perf_env RDMANY_EAGER=2 bw -n 4000 -s 4096,65536

LINK_RESTART="peer-restart peer-restart-late peer-restart-reconnect-first"
LINK_ALL="order backpressure wrap wrap-small-arena limits peer-closes peer-closes-quiet peer-killed $LINK_RESTART reliable reliable-old-peer peer-never-comes peer-never-comes-unreliable seven-queue-pairs two-threads"
LINK_EAGER="order backpressure wrap wrap-small-arena seven-queue-pairs two-threads"
# Eager credits are on by default on the cable backend (transport.c); the scenarios
# that pin the base behaviour (limits, peer-*) run with RDMANY_EAGER=0.
run "cable backend on a simulated link: scenarios, base behaviour" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
# A queue pair that fails for its peer's sake (verbs_front.c, rdmany_qp_failed_hook), under the provider's two policies
# (RDMANY_TEST_ON_LINK_LOSS stands for RDMANY_ON_LINK_LOSS; provider.c, rdmany_qp_failed): its peer never came, or
# a send was still to leave when its peer closed in order (posted after, or waiting). abort: the process stops
# there; error: the hook is told once and the requests fail as without it. A peer that closes in order while this end
# sends nothing (a server's client that leaves): no stop under either. On the write-window simulation and on the
# simulated cable, the cable also under the quiet rule (RDMANY_QUIET_CLOSE=1, the provider's default); and the close
# scenarios once with no policy (the engine alone; the never-came ones run so above).
POLICY="peer-never-comes peer-never-comes-unreliable"
CLOSES="peer-closes-send-after peer-closes-send-after-reliable peer-closes-send-waiting peer-closes-sent-not-taken peer-closes-no-send peer-destroys-qp-then-send peer-destroys-qp-ends-then-send peer-destroys-qp-then-send-reliable peer-destroys-qp-then-recv peer-destroys-qp-ends-then-recv peer-sends-eager-destroys-qp pingpong-end-reliable pingpong-end-reliable-no-repost pingpong-end-unreliable peer-closes-while-recv-waited"
for pol in abort error; do
  run "a queue pair failed for its peer's sake, policy $pol" env RDMANY_EAGER=0 RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $POLICY $CLOSES
  run "cable backend: a queue pair failed for its peer's sake, policy $pol" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 \
    RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $POLICY $CLOSES
  run "cable backend, quiet rule: a peer that closed in order and this end's sends, policy $pol" env RDMANY_TEST_BACKEND=sim \
    RDMANY_EAGER=0 RDMANY_QUIET_CLOSE=1 RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $CLOSES
done
run "cable backend: a peer that closed in order and this end's sends, no policy" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 \
  "$OUT/test_verbs" $CLOSES
# The same after a peer destroyed its queue pair, with the cable's eager credits on (its default): a send that
# finds an eager credit of the peer's after its close is refused at the post as one on a posted receive's
# (transport.c, chan_closed_at_post)
QPC="peer-destroys-qp-then-send peer-destroys-qp-ends-then-send peer-destroys-qp-then-send-reliable peer-destroys-qp-then-recv peer-destroys-qp-ends-then-recv peer-sends-eager-destroys-qp pingpong-end-reliable pingpong-end-reliable-no-repost pingpong-end-unreliable peer-closes-while-recv-waited"
for pol in abort error; do
  run "cable backend, its defaults, quiet rule: a send or a receive after the peer destroyed its queue pair, policy $pol" \
    env RDMANY_TEST_BACKEND=sim RDMANY_QUIET_CLOSE=1 RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $QPC
done
# A peer's restart with all the scenario's processes on one processor (ISS-067): the new
# process's open looks at its link before the survivor has answered, the order a busy
# machine gives. peer-restart failed every time here before the fix. No taskset (macOS):
# skipped, with a line.
one_cpu() {
  if ! command -v taskset > /dev/null 2>&1; then
    echo "== $1: skipped (no taskset on this system)"; return 0
  fi
  cpu=$(taskset -cp $$ 2>/dev/null | sed -n 's/.*: *\([0-9][0-9]*\).*/\1/p')
  [ -n "$cpu" ] || { echo "== $1: skipped (this process's processors could not be read)"; return 0; }
  t="$1"; shift
  run "$t, processor $cpu" taskset -c "$cpu" "$@"
}
one_cpu "cable backend: peer restarts, all processes on one processor" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_RESTART
# Keep-alive on the cable (what the provider asks for on every link), its time-out shortened to one second: a peer
# stopped as a whole for longer than that is taken for lost, the link kept (backend_link.c, tb_silence), and once it
# goes on both ends make new queue pairs on their contexts. On the simulated cable, the striped one and a routed
# link. (peer-lost-silent needs a link that cannot tell that the peer's process is gone: tests/phy/thunderbolt/linux/run.sh.)
KA="RDMANY_LINK_KEEPALIVE_DIRECT=1 RDMANY_LINK_KEEPALIVE_TIMEOUT_MS=1000 RDMANY_EAGER=0"
for be in sim sim-lanes sim-route; do
  run "cable backend $be, keep-alive: a peer stopped longer than its time-out, and the restarts" env $KA RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" peer-stopped-silent peer-killed $LINK_RESTART
done
# A raw store whose last frame is as long as a hello and reads as one, of another session: data, never a hello
# (backend_link.c, tb_frame). Raw operations copied at both ends (the scenario sets RDMANY_LINK_ZC=4).
for be in sim sim-route sim-lanes; do
  run "cable backend $be: a raw store that ends in a hello's look-alike" env RDMANY_TEST_BACKEND=$be RDMANY_EAGER=0 "$OUT/test_verbs" raw-hello-lookalike
done
run "cable backend: scenarios, its defaults" env RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" $LINK_EAGER
run "cable backend: scenarios, eager credits" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=2 "$OUT/test_verbs" $LINK_EAGER
run "cable backend: scenarios, small window" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 RDMANY_LINK_WINDOW_LOG2=22 "$OUT/test_verbs" order backpressure wrap $LINK_RESTART
run "cable backend: ping-pong, payload checked" perf_env "PERF_BACKEND=sim RDMANY_EAGER=0" lat -n 2000 -v -s 8,4096,16384,524288,1048576,8000000
run "cable backend: streaming" perf_env PERF_BACKEND=sim bw -n 4000 -s 4096,65536,1048576
# A pair killed with SIGTERM in the middle of a stream, twenty times at moments that vary: each process must be gone
# within 5 s, with its signal's status (143), or 1 when it saw its peer's close first. rdmany_perf used to call exit()
# from its signal handler: a quarter of such pairs then spun for ever in the library's walk at exit, on a lock the
# interrupted thread held.
# A process ended by a signal in the middle of its run keeps its device open: the library detaches at exit and frees
# nothing. Under AddressSanitizer (rdmany/tools/sanitize.sh asan) its leak check would count the open device's memory
# (the backend keeps its pointers in memory LeakSanitizer does not scan), so these processes run without it.
NOLEAKS="ASAN_OPTIONS=${ASAN_OPTIONS:-} detect_leaks=0"
perf_sigterm() {
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  bad=0
  for i in $(seq 1 20); do
    dir="$base/rdmany-sigterm-$$-$i"
    port=$((20000 + ($$ + i) % 20000))
    env "$NOLEAKS" RDMANY_BACKEND=sim RDMANY_SIM="$dir:1" "$OUT/rdmany_perf" bw -p "$port" > "$dir.server" 2>&1 &
    s=$!
    env "$NOLEAKS" RDMANY_BACKEND=sim RDMANY_SIM="$dir:2" "$OUT/rdmany_perf" bw -p "$port" -n 100000000 -s 4096,65536 127.0.0.1 > "$dir.client" 2>&1 &
    c=$!
    sleep "0.$(( (i * 37) % 9 + 1 ))"
    kill -TERM "$c" "$s" 2> /dev/null
    t=0
    while { kill -0 "$c" 2> /dev/null || kill -0 "$s" 2> /dev/null; } && [ $t -lt 50 ]; do sleep 0.1; t=$((t + 1)); done
    if kill -0 "$c" 2> /dev/null || kill -0 "$s" 2> /dev/null; then
      echo "run $i: still there 5 s after SIGTERM"; bad=1
      kill -9 "$c" "$s" 2> /dev/null; wait "$c" "$s" 2> /dev/null
    else
      wait "$c"; rc=$?; wait "$s"; rs=$?
      case "$rc/$rs" in 143/143|143/1|1/143) ;; *) echo "run $i: exit statuses $rc / $rs"; bad=1 ;; esac
    fi
    rm -rf "$dir" "$dir.server" "$dir.client"
  done
  [ "$bad" = 0 ] && echo "20 pairs gone promptly"
  return "$bad"
}
run "cable backend: a pair killed with SIGTERM in the middle of a stream leaves promptly, 20 times" perf_sigterm
run "cable backend: ping-pong, its defaults, large messages" perf_env PERF_BACKEND=sim lat -n 2000 -v -s 8,4096,65536,1048576,8000000
run "cable backend: ping-pong with eager credits, payload checked" perf_env "PERF_BACKEND=sim RDMANY_EAGER=2" lat -n 2000 -v -s 8,4096,16384,524288
# Zero copy on the cable backend (docs, section 14.5): raw operations, sent
# straight from caller memory and received straight into it (the simulated
# link models both), with the link's own flow control and with the window.
ZC="RDMANY_LINK_ZC=7 RDMANY_SIM_HWFC=1"
run "cable backend, zero copy: scenarios, base behaviour" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 $ZC "$OUT/test_verbs" $LINK_ALL
run "cable backend, zero copy: scenarios, eager credits" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=2 $ZC "$OUT/test_verbs" $LINK_EAGER
run "cable backend, zero copy: scenarios, window kept" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 RDMANY_LINK_ZC=7 "$OUT/test_verbs" $LINK_ALL
run "cable backend, zero copy: ping-pong, payload checked" perf_env "PERF_BACKEND=sim RDMANY_EAGER=0 $ZC" lat -n 2000 -v -s 8,4096,16384,40000,65536,524288,1048576,8000000
run "cable backend, zero copy: buffers off the page boundary" perf_env "PERF_BACKEND=sim RDMANY_EAGER=0 $ZC RDMANY_PERF_SKEW=1234 RDMANY_SIM_POSTED=3" lat -n 2000 -v -s 65536,1000000,8000000
run "cable backend, zero copy: ping-pong, window kept" perf_env "PERF_BACKEND=sim RDMANY_LINK_ZC=7" lat -n 2000 -v -s 16384,65536,1048576,8000000
run "cable backend, zero copy: every frame steered, small stores too" perf_env "PERF_BACKEND=sim $ZC RDMANY_SIM_POSTED=0 RDMANY_LINK_ZC_MIN=8192" lat -n 2000 -v -s 8192,12288,20000,1048576
run "cable backend, zero copy: raw frames copied at both ends" perf_env "PERF_BACKEND=sim RDMANY_LINK_ZC=4" lat -n 2000 -v -s 65536,1048576,8000000
run "cable backend, zero copy: streaming" perf_env "PERF_BACKEND=sim $ZC" bw -n 4000 -s 4096,65536,1048576
run "cable backend, zero copy: ping-pong with eager credits" perf_env "PERF_BACKEND=sim RDMANY_EAGER=2 $ZC" lat -n 2000 -v -s 8,4096,16384,524288

# What a peer may write (backend_link.c, "What a peer may write"; docs, section 14.8). win-session*: a later process of
# the peer's, after the first one left in order or was killed, writes into a region the first one was offered receives
# in (the place of one completed, of one still posted, elsewhere, a large store): nothing lands, each write is counted.
# win-stray: the same peer, after its receive completed, into that place, elsewhere, across the end of the receive
# open, a large store: nothing lands, each write is counted, the first is said under RDMANY_DEBUG. win-legit: two
# queue pairs, two sending threads, each message in two stores, receives in place in one region: every message whole,
# nothing dropped. On the simulated cable, the striped one and a routed link; with raw frames copied, with zero copy,
# and with every frame steered into place. With the rule off (RDMANY_TEST_WIN_KEEP_PEER=1, RDMANY_TEST_WIN_ANYWHERE=1:
# 0.1's behaviour back) the scenarios of a hostile peer must fail, each on a write that landed. Those switches exist
# only in test_verbs's own copy of the library (rdmany/engine/Makefile, RDMANY_TESTING): test_verbs_plain, the same program on
# the library as built to be used, must ignore them, the writes dropped as without them.
WIN="win-session win-session-killed win-stray win-legit"
win_must_fail() {
  n="$1"; shift
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  log="$base/rdmany-winfail-$$.log"
  if "$@" > "$log" 2>&1; then echo "the scenarios passed with the rule off"; cat "$log"; rm -f "$log"; return 1; fi
  got=$(grep -c "a write landed where this end offered nothing" "$log")
  if [ "$got" -lt "$n" ]; then
    echo "$got of the $n scenarios failed on a write that landed:"; cat "$log"; rm -f "$log"; return 1
  fi
  echo "the $n scenarios failed, as they must, each on a write that landed"; rm -f "$log"
}
for be in sim sim-lanes sim-route; do
  run "cable backend $be: what a peer may write" env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $WIN
  run "cable backend $be: what a peer may write, kept open past the peer's process: must fail" \
    win_must_fail 2 env RDMANY_TEST_WIN_KEEP_PEER=1 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" win-session win-session-killed
  run "cable backend $be: what a peer may write, anywhere in a mapping: must fail" \
    win_must_fail 1 env RDMANY_TEST_WIN_ANYWHERE=1 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" win-stray
done
run "cable backend: what a peer may write, raw frames copied" env RDMANY_TEST_BACKEND=sim RDMANY_LINK_ZC=4 "$OUT/test_verbs" $WIN
run "cable backend, zero copy: what a peer may write" env RDMANY_TEST_BACKEND=sim $ZC "$OUT/test_verbs" $WIN
run "cable backend, zero copy: what a peer may write, every frame steered" \
  env RDMANY_TEST_BACKEND=sim $ZC RDMANY_SIM_POSTED=0 RDMANY_LINK_ZC_MIN=8192 "$OUT/test_verbs" win-stray win-legit
run "striped link, raw operations: what a peer may write" env RDMANY_TEST_BACKEND=sim-lanes RDMANY_LINK_ZC=4 "$OUT/test_verbs" $WIN
run "cable backend: the library as built to be used has no switch that puts 0.1's rule back" \
  env RDMANY_TEST_WIN_KEEP_PEER=1 RDMANY_TEST_WIN_ANYWHERE=1 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs_plain" win-session win-stray

# Routed links (docs, section 15): several hosts on cables, a device per (cable, far
# node), bursts passed on by the hosts in between (backend sim-route: link_route.c
# over the simulated cable). First the two-host scenarios on a virtual link whose far
# node is at the other end of the cable; then triangles and rings of three, four and
# five nodes with every kind of path (ring-*: test_verbs runs them only when named),
# a node with one cable asked to pass a burst on, the nodes finding each other by
# their beacons, and a relay killed in mid-stream and started again; then the
# benchmarks through a relay process (rdmany_relay).
RING="ring3-all-paths ring4-opposite ring5-two-hop ring-order-relayed ring-one-cable ring-beacons ring-relay-killed"
RING_FLOW="ring3-all-paths ring4-opposite ring5-two-hop ring-order-relayed"
run "routed links: two-host scenarios on a virtual link, base behaviour" env RDMANY_TEST_BACKEND=sim-route RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "routed links: two-host scenarios, its defaults" env RDMANY_TEST_BACKEND=sim-route "$OUT/test_verbs" $LINK_EAGER
run "routed links: rings and relays, base behaviour" env RDMANY_EAGER=0 "$OUT/test_verbs" $RING
run "routed links: rings and relays, defaults (eager credits)" "$OUT/test_verbs" $RING
run "routed links: raw frames wrapped through the relays" env RDMANY_LINK_ZC=4 "$OUT/test_verbs" $RING
run "routed links: raw frames, base behaviour" env RDMANY_LINK_ZC=4 RDMANY_EAGER=0 "$OUT/test_verbs" $RING_FLOW
run "routed links: a relay thread in every node" env RDMANY_ROUTE_RELAY=0 "$OUT/test_verbs" $RING_FLOW
run "routed links: the smallest window" env RDMANY_ROUTE_WINDOW=32 RDMANY_EAGER=0 "$OUT/test_verbs" $RING_FLOW
run "routed links: cables with their own flow control" env RDMANY_SIM_HWFC=1 RDMANY_EAGER=0 "$OUT/test_verbs" $RING_FLOW

# rdmany_perf between nodes 1 and 3 of a triangle: "direct" on their own cable, "relay"
# through node 2, which is a rdmany_relay process. Devices as rdmany_info -l lists them:
# node 1 has rdmany1 = (cable 0, node 3) and rdmany3 = (cable 1, node 3: through node 2);
# node 3 has rdmany2 = (cable 1, node 1) and rdmany0 = (cable 0, node 1: through node 2).
perf_route() {
  path="$1"; mode="$2"; shift 2
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-rperf-$$"; rm -rf "$dir"
  port=$((20000 + $$ % 20000))
  if [ "$path" = relay ]; then d1=rdmany3; d3=rdmany0; else d1=rdmany1; d3=rdmany2; fi
  (
    export RDMANY_BACKEND=sim-route RDMANY_SIM_GROUP=11,20,21,30,31,10 RDMANY_NODES=1,2,3
    RDMANY_SIM="$dir:20,21" RDMANY_NODE=2 "$OUT/rdmany_relay" > "$dir.relay" 2>&1 &
    rpid=$!
    RDMANY_SIM="$dir:10,11" RDMANY_NODE=1 "$OUT/rdmany_perf" "$mode" -d "$d1" -p "$port" > "$dir.server" 2>&1 &
    spid=$!
    RDMANY_SIM="$dir:30,31" RDMANY_NODE=3 "$OUT/rdmany_perf" "$mode" -d "$d3" -p "$port" "$@" 127.0.0.1; rc=$?
    wait "$spid" || rc=1
    kill -TERM "$rpid" 2>/dev/null; wait "$rpid" || rc=1
    # the relay must have carried the traffic, on both cables, and dropped nothing
    if [ "$path" = relay ]; then
      [ "$(grep -c 'passed_bursts=[1-9]' "$dir.relay")" = 2 ] || { echo "the relay passed nothing on"; rc=1; }
      grep -q 'drop_pool=[1-9]\|resync=[1-9]\|dead=1' "$dir.relay" && { echo "the relay dropped bursts"; rc=1; }
    fi
    exit "$rc"
  ); rc=$?
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode over a routed link ($path) failed"; cat "$dir.server" "$dir.relay"; }
  rm -rf "$dir" "$dir.server" "$dir.relay"
  return "$rc"
}
perf_route_env() { e="$1"; shift; ( export $e; perf_route "$@" ); }
run "routed links: ping-pong on the direct cable, payload checked" perf_route_env RDMANY_EAGER=0 direct lat -n 2000 -v -s 8,4096,16384,524288,1048576
run "routed links: ping-pong through a relay process, payload checked" perf_route_env RDMANY_EAGER=0 relay lat -n 2000 -v -s 8,4096,16384,524288,1048576,8000000
run "routed links: ping-pong through a relay, its defaults" perf_route relay lat -n 2000 -v -s 8,4096,65536,1048576
run "routed links: streaming through a relay process" perf_route relay bw -n 4000 -s 4096,65536,1048576
run "routed links: ping-pong through a relay, raw frames wrapped" perf_route_env RDMANY_LINK_ZC=4 relay lat -n 2000 -v -s 65536,1048576,8000000

# Striped links (docs, section 16): one link over several lanes (backend sim-lanes:
# link_stripe.c over simulated links "<port>@<tag>"), each burst whole on one lane
# and the bursts delivered in the order of their frame sequence. The two-host
# scenarios on two lanes (with a peer closing, killed and started again), on four,
# with the smallest units, with lanes that hold frames back themselves, with raw
# operations (each whole on its lane), and on one lane (the driver then hands out
# the lower link itself); the benchmarks with the sizes of the two-box engine's
# rows; and two cables to the same host joined into one link of four lanes.
ST="RDMANY_TEST_BACKEND=sim-lanes"
run "striped link, two lanes: scenarios, base behaviour" env $ST RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "striped link: scenarios, its defaults" env $ST "$OUT/test_verbs" $LINK_EAGER
run "striped link: scenarios, small window" env $ST RDMANY_EAGER=0 RDMANY_LINK_WINDOW_LOG2=22 "$OUT/test_verbs" order backpressure wrap $LINK_RESTART
run "striped link: lanes with their own flow control" env $ST RDMANY_SIM_HWFC=1 RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "striped link: four lanes" env $ST RDMANY_LANES=1,2,3,4 RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "striped link: the smallest units" env $ST RDMANY_LANES_UNIT=2 RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "striped link: raw operations" env $ST RDMANY_LINK_ZC=4 RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "striped link: one lane (the lower link itself)" env $ST RDMANY_LANES=7 RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "striped link: ping-pong, payload checked" perf_env "PERF_BACKEND=sim-lanes RDMANY_EAGER=0" lat -n 2000 -v -s 8,4096,16384,40000,51000,100000,524288,1048576,8000000
run "striped link: ping-pong, its defaults" perf_env PERF_BACKEND=sim-lanes lat -n 2000 -v -s 8,4096,40000,51000,100000,1048576,8000000
run "striped link: streaming" perf_env PERF_BACKEND=sim-lanes bw -n 4000 -s 4096,51000,65536,1048576
run "striped link: streaming, lanes with their own flow control" perf_env "PERF_BACKEND=sim-lanes RDMANY_SIM_HWFC=1" bw -n 4000 -s 4096,51000,65536,1048576
run "striped link: ping-pong, the smallest units, three lanes" perf_env "PERF_BACKEND=sim-lanes RDMANY_LANES_UNIT=2 RDMANY_LANES=a,b,c" lat -n 2000 -v -s 8,4096,51000,1048576
run "striped link: ping-pong, raw operations" perf_env "PERF_BACKEND=sim-lanes RDMANY_LINK_ZC=4" lat -n 2000 -v -s 65536,1048576,8000000
# two cables between the same two hosts (ports 1 and 4 with 2 and 5), two lanes each
perf_join() {
  mode="$1"; shift
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-jperf-$$"; rm -rf "$dir"
  port=$((20000 + $$ % 20000))
  (
    export RDMANY_BACKEND=sim-lanes RDMANY_SIM_GROUP=1,2,4,5 RDMANY_LANES_JOIN=1 RDMANY_LANES_STATS=1
    RDMANY_SIM="$dir:1,4" "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
    spid=$!
    RDMANY_SIM="$dir:2,5" "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1 2> "$dir.client"; crc=$?
    wait "$spid"; src=$?
    rc=0
    [ "$crc" = 0 ] && [ "$src" = 0 ] || { echo "rdmany_perf $mode over two joined cables failed (client exit $crc, server exit $src)"; rc=1; }
    # Each of the four lanes, by its name, carried units of the client's. A lane both ends hold is heard within
    # tens of milliseconds (link_stripe.c, the probes), and every store of 51000 bytes or more is spread over
    # every lane heard, so each lane carries units of every size from there up. The lane's own line says how
    # it stood at the close when it carried none.
    missing=""
    for l in 2 2@11 5 5@11; do
      grep -q "stripe 2+5: lane $l: sent units=[1-9]" "$dir.client" || missing="$missing $l"
    done
    [ -z "$missing" ] || { echo "lanes of the client that carried no units:$missing"; rc=1; }
    [ "$rc" = 0 ] || { echo "-- client"; cat "$dir.client"; echo "-- server"; cat "$dir.server"; }
    exit "$rc"
  ); rc=$?
  rm -rf "$dir" "$dir.server" "$dir.client"
  return "$rc"
}
run "striped link: two cables joined, four lanes, ping-pong, payload checked" perf_join lat -n 2000 -v -s 8,4096,51000,100000,1048576
run "striped link: two cables joined, streaming" perf_join bw -n 4000 -s 4096,65536,1048576

# Lanes by default: the lane list unset ("-,11"), what the two ends
# say of their lanes in the hello, and the ends that cannot have, or do not know, a second lane. Each run gives
# the two ends their own settings and then reads the lanes' counts both print at close (RDMANY_LANES_STATS=1):
# "lane <name>: sent units=U frames=F, ..." (units: data and single frames; frames: copies of hellos too).
# The simulated link's faults: RDMANY_SIM_REFUSE (a lane that does not open), RDMANY_SIM_MUTE (a lane whose
# frames from that end are lost, for ever or for its first milliseconds).
# Every run has a time limit (a watchdog sends both ends SIGTERM): 300 s, a failure; 20 s for a run that must fail
# (must_fail), where reaching it is that failure (below).
perf_lanes() {
  senv="$1"; cenv="$2"; check="$3"; mode="$4"; shift 4
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-lperf-$$"; rm -rf "$dir" "$dir.limit"
  port=$((20000 + $$ % 20000))
  limit=300; leaks=; [ "$check" = must_fail ] && { limit=20; leaks=$NOLEAKS; }       # (NOLEAKS: see perf_sigterm)
  env ${leaks:+"$leaks"} RDMANY_SIM="$dir:1" RDMANY_LANES_STATS=1 $senv "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  env ${leaks:+"$leaks"} RDMANY_SIM="$dir:2" RDMANY_LANES_STATS=1 $cenv "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1 > "$dir.client" 2>&1 &
  cpid=$!
  # (its sleep is ended with it, and it holds none of the suite's output: nothing waits for it afterwards)
  ( sleep "$limit" & sl=$!; trap 'kill $sl 2> /dev/null; exit 0' TERM; wait $sl
    : > "$dir.limit"; kill -TERM "$cpid" "$spid" 2> /dev/null ) > /dev/null 2>&1 &
  wd=$!
  wait "$cpid"; rc=$?
  wait "$spid" || rc=1
  kill "$wd" 2> /dev/null
  S="$dir.server"; C="$dir.client"
  if [ -f "$dir.limit" ] && [ "$check" != must_fail ]; then
    echo "stopped after ${limit} s"; rc=1
  elif [ "$check" = must_fail ]; then
    # The run must fail, for the reason given in $LANES_WHY, or by reaching its time limit. The older striped link
    # (RDMANY_LANES_LEGACY=1) learns that a lane lost a unit only from a later unit on another lane; its units take
    # the lanes strictly in turn, so when the lost unit is the last one an end sends before both ends wait for
    # each other (as a ping-pong may, depending on how its stores fell into bursts), nothing ever follows it and
    # both ends wait for ever. That is the older link's known limit, and as much a failure on that fault as the
    # message (5 runs in 118 at rdmany-engine-next 94f1c5c; the step used to hang the suite then).
    if [ -f "$dir.limit" ]; then
      echo "no word from the older striped link within ${limit} s: both ends waited (its known limit), a failure as expected"
      rc=0
    elif [ "$rc" != 0 ] && grep -q "$LANES_WHY" "$C" "$S"; then rc=0; else echo "expected a failure ($LANES_WHY)"; rc=1; fi
  elif [ "$rc" = 0 ]; then
    $check || { echo "the lanes' counts are not the expected ones"; rc=1; }
  fi
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode, lanes ($senv / $cenv) failed"; echo "-- server"; cat "$S"; echo "-- client"; cat "$C"; }
  rm -rf "$dir" "$dir.server" "$dir.client" "$dir.limit"
  return "$rc"
}
has() { grep -q "$2" "$1" || { echo "missing in $(basename "$1"): $2"; return 1; }; }
TS="RDMANY_BACKEND=sim-lanes"
ck_both_spread() { has "$C" 'lane 2@11: sent units=[1-9][0-9]*.*heard by the peer' && has "$S" 'lane 1@11: sent units=[1-9][0-9]*.*heard by the peer'; }
ck_home_only() { has "$C" 'lane 2@11: sent units=0 ' && has "$S" 'lane 1@11: sent units=0 '; }
ck_nothing_on_11() { has "$C" 'lane 2@11: sent units=0 frames=0,'; }
ck_old_striped() { ck_nothing_on_11 && has "$S" 'lane 1@11: sent units=[1-9]'; }
ck_refused() { has "$C" 'one lane left' && has "$S" 'lane 1@11: sent units=0 frames=0,'; }
ck_refused_of3() { has "$S" 'lane 1@11: sent units=0 frames=0,' && has "$S" 'lane 1@12: sent units=[1-9]' && has "$C" 'lane 2@12: sent units=[1-9]'; }
ck_muted() { has "$S" 'lane 1@11: sent units=0 .*held by the peer, not heard by it' && has "$C" 'lane 2@11: sent units=[1-9]'; }
ck_late() { has "$S" 'lane 1@11: sent units=[1-9].*heard by the peer' && has "$S" 'frames dropped (RDMANY_SIM_MUTE)'; }
ck_no_spread() { has "$C" 'lane 2@11: sent units=0 ' && has "$S" 'lane 1@11: sent units=[1-9]'; }
run "lanes by default: both ends at two lanes, both spread a store, payload checked" \
  perf_lanes "$TS" "$TS" ck_both_spread lat -n 2000 -v -s 8,4096,51000,1048576
run "lanes by default: a ping-pong of small messages stays on the home lane" \
  perf_lanes "$TS" "$TS" ck_home_only lat -n 2000 -v -s 8,4096
run "lanes by default: streaming" perf_lanes "$TS" "$TS" true bw -n 4000 -s 4096,51000,1048576
run "lanes by default: a peer on an older build (a plain link): nothing on the second lane" \
  perf_lanes "RDMANY_BACKEND=sim" "$TS" ck_nothing_on_11 lat -n 2000 -v -s 8,4096,51000,1048576
run "lanes by default: a peer with the older striped link on two lanes: it sends on both, this end on one" \
  perf_lanes "$TS RDMANY_LANES_LEGACY=1 RDMANY_LANES=-,11" "$TS" ck_old_striped lat -n 2000 -v -s 8,4096,51000,1048576
run "lanes by default: the second lane cannot be had at one end: one lane, with a line" \
  perf_lanes "$TS" "$TS RDMANY_SIM_REFUSE=11" ck_refused lat -n 2000 -v -s 8,4096,51000,1048576
run "lanes: three lanes, the middle one cannot be had at one end: the two others" \
  perf_lanes "$TS RDMANY_LANES=-,11,12" "$TS RDMANY_LANES=-,11,12 RDMANY_SIM_REFUSE=11" ck_refused_of3 \
  lat -n 2000 -v -s 8,4096,51000,1048576
run "lanes by default: a second lane that carries nothing from one end: never used that way" \
  perf_lanes "$TS RDMANY_SIM_MUTE=11" "$TS" ck_muted lat -n 2000 -v -s 8,4096,51000,1048576
run "lanes by default: a second lane silent for its first 300 ms: used once heard" \
  perf_lanes "$TS RDMANY_SIM_MUTE=11:300" "$TS" ck_late lat -n 20000 -v -s 51000
LANES_WHY="a lane lost frames or stopped"
run "lanes: the older striped link on that same fault fails (the test sees the difference)" \
  perf_lanes "$TS RDMANY_LANES_LEGACY=1 RDMANY_LANES=-,11 RDMANY_SIM_MUTE=11" "$TS RDMANY_LANES_LEGACY=1 RDMANY_LANES=-,11" \
  must_fail lat -n 2000 -v -s 8,4096,51000
run "lanes by default: an end whose rate is its host interface's (Intel): its data on one lane, the peer's on two" \
  perf_lanes "$TS" "$TS RDMANY_LANES_SPREAD=0" ck_no_spread lat -n 2000 -v -s 8,4096,51000,1048576
run "lanes: units in turn whatever the backlog (RDMANY_LANES_HOME=0): scenarios" env $ST RDMANY_LANES_HOME=0 RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "lanes: an end whose data stays on one lane: scenarios" env $ST RDMANY_LANES_SPREAD=0 RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
# The receive side's polling and copies (link_stripe.c: RDMANY_LANES_POLL, RDMANY_LANES_AHEAD; the Mac link advises
# 8 and 256, the other links nothing) and a lane behind the other (RDMANY_SIM_LAG: what an end sends on lane 11
# reaches the peer that many microseconds late, so that units come early on the plain lane).
ck_quiet() { ck_home_only && has "$C" 'polls of quiet lanes left out=[1-9]'; }
ck_ahead() { has "$C" 'frames copied out ahead of their turn=[1-9]' && has "$S" 'frames copied out ahead of their turn=[1-9]'; }
ck_ahead_c() { has "$C" 'units that came early=[1-9]' && has "$C" 'frames copied out ahead of their turn=[1-9]'; }
ck_waits() { has "$C" 'units that came early=[1-9]' && has "$C" 'frames copied out ahead of their turn=0 '; }
run "lanes: the quiet lane polled at one empty call in 8: a ping-pong of small messages leaves it out" \
  perf_lanes "$TS RDMANY_LANES_POLL=8" "$TS RDMANY_LANES_POLL=8" ck_quiet lat -n 2000 -v -s 8,4096
run "lanes: polled at one empty call in 8, copies ahead on: small messages, then stores spread, payload checked" \
  perf_lanes "$TS RDMANY_LANES_POLL=8 RDMANY_LANES_AHEAD=64" "$TS RDMANY_LANES_POLL=8 RDMANY_LANES_AHEAD=64" ck_both_spread \
  lat -n 2000 -v -s 8,51000,8,1048576
run "lanes: a lane 150 us behind, frames copied out ahead, payload checked" \
  perf_lanes "$TS RDMANY_SIM_LAG=11:150 RDMANY_LANES_AHEAD=64 RDMANY_LANES_POLL=8" \
  "$TS RDMANY_SIM_LAG=11:150 RDMANY_LANES_AHEAD=64 RDMANY_LANES_POLL=8" ck_ahead lat -n 1000 -v -s 8,4096,51000,100000,1048576
run "lanes: a lane 150 us behind, no copies (the lane waits with its frames), payload checked" \
  perf_lanes "$TS RDMANY_SIM_LAG=11:150 RDMANY_LANES_AHEAD=0" "$TS RDMANY_LANES_AHEAD=0" ck_waits lat -n 1000 -v -s 51000,1048576
run "lanes: streaming from a lane 200 us behind into lanes with their own flow control, copies ahead" \
  perf_lanes "$TS RDMANY_SIM_LAG=11:200 RDMANY_SIM_HWFC=1 RDMANY_LANES_AHEAD=256" "$TS RDMANY_SIM_HWFC=1 RDMANY_LANES_AHEAD=256" \
  ck_ahead_c bw -R -n 4000 -s 4096,51000,1048576
run "lanes: polled as before these words (RDMANY_LANES_POLL=0): scenarios" env $ST RDMANY_LANES_POLL=0 RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "lanes: quiet lanes at one empty call in 8, copies ahead: scenarios" \
  env $ST RDMANY_LANES_POLL=8 RDMANY_LANES_AHEAD=64 RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "lanes: a lane 100 us behind, copies ahead, quiet lanes at one call in 8: scenarios" \
  env $ST RDMANY_SIM_LAG=11:100 RDMANY_LANES_POLL=8 RDMANY_LANES_AHEAD=64 RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "lanes: a lane 100 us behind, lanes with their own flow control, raw operations, copies ahead: scenarios" \
  env $ST RDMANY_SIM_LAG=11:100 RDMANY_SIM_HWFC=1 RDMANY_LINK_ZC=4 RDMANY_LANES_AHEAD=16 RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "lanes: a lane 100 us behind, copies ahead, eager credits: scenarios" \
  env $ST RDMANY_SIM_LAG=11:100 RDMANY_LANES_AHEAD=64 RDMANY_LANES_POLL=8 "$OUT/test_verbs" $LINK_EAGER
# two cables joined at each end, the second one going to different places (a stand-in for a cable to another
# host): the lane word names each cable, and nothing goes on the one that is not the peer's
perf_misjoin() {
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-mjperf-$$"; rm -rf "$dir"
  port=$((20000 + $$ % 20000))
  (
    export RDMANY_BACKEND=sim-lanes RDMANY_SIM_GROUP=1,2,4,5,26,30 RDMANY_LANES_JOIN=1 RDMANY_LANES_STATS=1
    RDMANY_SIM="$dir:1,4" "$OUT/rdmany_perf" "$@" -p "$port" > "$dir.server" 2>&1 &
    spid=$!
    RDMANY_SIM="$dir:2,30" "$OUT/rdmany_perf" "$@" -p "$port" -n 2000 -v -s 8,4096,51000,1048576 127.0.0.1 > "$dir.client" 2>&1; rc=$?
    wait "$spid" || rc=1
    S="$dir.server"; C="$dir.client"
    [ "$rc" = 0 ] && { has "$S" 'goes to another host' && has "$S" 'lane 4: sent units=0 frames=0,' &&
      has "$S" 'lane 4@11: sent units=0 frames=0,' && has "$C" 'lane 30: sent units=0 frames=0,' &&
      has "$S" 'lane 1@11: sent units=[1-9]' || rc=1; }
    exit "$rc"
  ); rc=$?
  [ "$rc" = 0 ] || { echo "rdmany_perf over two joined cables, one of them elsewhere, failed"; cat "$dir.server" "$dir.client"; }
  rm -rf "$dir" "$dir.server" "$dir.client"
  return "$rc"
}
run "lanes: two cables joined, the second going elsewhere at each end: never bonded" perf_misjoin lat
[ "$fail" = 0 ] && echo "ALL OK" || echo "FAILURES"
exit "$fail"
