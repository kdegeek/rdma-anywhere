#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# run.sh <build directory> - the library's cable scenarios and benchmark over
# phy/thunderbolt/linux/user/tb_link_linux.c, on the emulation of the rdmany_tb kernel module and of
# the two host interfaces (RDMANY_TB_EMU=1): no hardware, no kernel module.
#
# What this covers: the driver's descriptors, ring indexes, slot bookkeeping,
# address checks and its three doorbell modes (post: descriptors mapped
# read-only and written by the "kernel"; ioctl: written by the process, index
# by the "kernel"; map: both by the process), with and without the
# controller's end-to-end flow control as the emulation models it.
# What it does not cover: the kernel module itself and the controllers.
set -u
OUT="${1:?build directory}"
fail=0
run() { echo "== $1"; shift; "$@" || fail=1; }

LINK_RESTART="peer-restart peer-restart-late peer-restart-reconnect-first"
LINK_ALL="order backpressure wrap wrap-small-arena limits peer-closes peer-closes-quiet peer-killed $LINK_RESTART reliable reliable-old-peer peer-never-comes peer-never-comes-unreliable seven-queue-pairs two-threads"
LINK_EAGER="order backpressure wrap wrap-small-arena seven-queue-pairs two-threads"
# all the processes of a scenario on one processor (taskset; skipped, with a line, where there is none)
one_cpu() {
  if ! command -v taskset > /dev/null 2>&1; then
    echo "== $1: skipped (no taskset on this system)"; return 0
  fi
  cpu=$(taskset -cp $$ 2>/dev/null | sed -n 's/.*: *\([0-9][0-9]*\).*/\1/p')
  [ -n "$cpu" ] || { echo "== $1: skipped (this process's processors could not be read)"; return 0; }
  t="$1"; shift
  run "$t, processor $cpu" taskset -c "$cpu" "$@"
}

perf() {
  mode="$1"; shift
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-tblinux-perf-$$"; rm -rf "$dir"
  port=$((20000 + $$ % 20000))
  RDMANY_BACKEND=sim RDMANY_SIM="$dir:1" "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  RDMANY_BACKEND=sim RDMANY_SIM="$dir:2" "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1; rc=$?
  wait "$spid" || rc=1
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode failed"; cat "$dir.server"; }
  rm -rf "$dir" "$dir.server"
  return "$rc"
}
perf_env() { e="$1"; shift; ( export $e; perf "$@" ); }

# the device path's armed flag between the arming thread and a sender (the race itself: make races)
run "linux link, device path: the armed flag between two threads" "$OUT/test_armed"

for bell in post ioctl map; do
  E="RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim"
  run "linux link, doorbell $bell: scenarios, base behaviour" env $E RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
  run "linux link, doorbell $bell: scenarios, the backend's defaults" env $E "$OUT/test_verbs" $LINK_EAGER
  run "linux link, doorbell $bell: scenarios, small window" env $E RDMANY_EAGER=0 RDMANY_LINK_WINDOW_LOG2=22 "$OUT/test_verbs" order backpressure wrap $LINK_RESTART
  run "linux link, doorbell $bell: ping-pong, payload checked" perf_env "RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_EAGER=0" lat -n 2000 -v -s 8,4096,16384,524288,1048576,8000000
  run "linux link, doorbell $bell: streaming" perf_env "RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell" bw -n 4000 -s 4096,65536,1048576
done
# A peer's restart with all the scenario's processes on one processor (ISS-067): the new process's open looks at
# its link before the survivor has answered, the order a busy machine gives
one_cpu "linux link: peer restarts, all processes on one processor" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_RESTART
# As mute as the kernel's lanes: the emulation tells nothing of the peer's process (RDMANY_TB_EMU_PEER_GONE=0;
# tbx_rc has no peer_gone), keep-alive on every link (what the provider asks for), its time-out shortened to one
# second. A lost peer is then found only by the keep-alive's silence, and the link is kept for the peer's next
# process (backend_link.c, tb_silence): the scenarios of the base behaviour and the two of a peer lost in silence,
# plain and striped, under both policies of the provider (RDMANY_TEST_ON_LINK_LOSS stands for RDMANY_ON_LINK_LOSS;
# peer-stopped-silent is for the policy error only). Before tb_silence, peer-restart-reconnect-first and the two
# failed here as the provider's peer-restart failed on the module's software cable. peer-mute-pending: toward a
# peer that is not there, then one killed, never more than one frame of this end left waiting in the link (per
# lane over a stripe; backend_link.c, tb_tx_clear): 16 hellos waited there before.
M="RDMANY_TB_EMU=1 RDMANY_TB_EMU_PEER_GONE=0 RDMANY_LINK_KEEPALIVE_DIRECT=1 RDMANY_LINK_KEEPALIVE_TIMEOUT_MS=1000 RDMANY_EAGER=0"
SILENT="peer-lost-silent peer-stopped-silent peer-mute-pending"
POLICY="peer-never-comes peer-never-comes-unreliable"
CLOSES="peer-closes-send-after peer-closes-send-after-reliable peer-closes-send-waiting peer-closes-sent-not-taken peer-closes-no-send peer-destroys-qp-then-send peer-destroys-qp-ends-then-send peer-destroys-qp-then-send-reliable peer-destroys-qp-then-recv peer-destroys-qp-ends-then-recv peer-sends-eager-destroys-qp pingpong-end-reliable pingpong-end-reliable-no-repost pingpong-end-unreliable peer-closes-while-recv-waited"
for be in sim sim-lanes; do
  run "linux link as mute as the kernel's lanes, $be: scenarios, policy error" env $M RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=error "$OUT/test_verbs" $LINK_ALL $SILENT $CLOSES
  run "linux link as mute as the kernel's lanes, $be: a peer lost in silence, policy abort" env $M RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=abort "$OUT/test_verbs" peer-lost-silent
  # a queue pair that fails for its peer's sake (verbs_front.c, rdmany_qp_failed_hook): its peer never came, or a send was
  # still to leave when its peer closed in order; the process stops, and a peer that closes in order while this end
  # sends nothing stops nothing (the runs under the policy error above see the hook told once, or never, and the
  # requests fail as before); and the same close scenarios under the quiet rule, the provider's default
  run "linux link as mute as the kernel's lanes, $be: a queue pair failed for its peer's sake, policy abort" env $M RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=abort "$OUT/test_verbs" $POLICY $CLOSES
  for pol in abort error; do
    run "linux link as mute as the kernel's lanes, $be, quiet rule: a peer that closed in order and this end's sends, policy $pol" env $M RDMANY_QUIET_CLOSE=1 RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $CLOSES
  done
done
for bell in ioctl map; do
  run "linux link as mute as the kernel's lanes, doorbell $bell: a peer lost in silence" env $M RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" $SILENT
done
one_cpu "linux link as mute as the kernel's lanes: restarts and silences, all processes on one processor" env $M RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" $LINK_RESTART $SILENT
# A position that may not send first (port 1, the scenarios set RDMANY_TB_EMU_SEND_FIRST=0: an AMD router's by the
# module's default) against one that may (port 2). After the peer's goodbye, or once it is taken for lost, nothing
# toward it until it says hello (backend_link.c, tb_rx), so that nothing of this end is left in the link at its close: an
# AMD router's next adoption of the lane cannot restart its transmit ring over frames pending (the Linux device note,
# 31.17). quiet-after-bye-send-first: an end that may send first is as it was, one hello at a time. Plain and striped,
# and the plain link in the two other doorbell modes.
QUIET="quiet-after-bye quiet-after-bye-send-first quiet-after-kill quiet-after-silence"
for be in sim sim-lanes; do
  run "linux link as mute as the kernel's lanes, $be: a position that may not send first" env $M RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $QUIET
done
for bell in ioctl map; do
  run "linux link as mute as the kernel's lanes, doorbell $bell: a position that may not send first" env $M RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" $QUIET
done
# a peer of another release (its header's version or layout word differs): refused at both ends, never misread, the
# policy told once (transport.c, peer_header_ours), plain and striped, under the provider's two policies
for be in sim sim-lanes; do
  for pol in error abort; do
    run "linux link, $be: a peer of another release refused, policy $pol" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" scale-header-version scale-header-layout
  done
done
# a raw store whose last frame reads as a hello of another session: data (backend_link.c, tb_frame)
for bell in post ioctl map; do
  run "linux link, doorbell $bell: a raw store that ends in a hello's look-alike" env RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" raw-hello-lookalike
done
run "striped linux link: a raw store that ends in a hello's look-alike" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim-lanes RDMANY_EAGER=0 "$OUT/test_verbs" raw-hello-lookalike
# What a peer may write (backend_link.c; tests/rdmany/engine/run.sh says what each scenario does): plain and striped, and as mute
# as the kernel's lanes (a peer killed is then seen only at the next process's hello, or after the keep-alive's silence)
WIN="win-session win-session-killed win-stray win-legit"
for be in sim sim-lanes; do
  run "linux link, $be: what a peer may write" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $WIN
  run "linux link as mute as the kernel's lanes, $be: what a peer may write" env $M RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $WIN
done
# the backend's own window instead of the controller's flow control (no flow control on the transmit ring:
# a frame that finds no receive descriptor is lost, and the tests then fail on any window mistake)
run "linux link, no end-to-end flow control: scenarios" env RDMANY_TB_EMU=1 RDMANY_TB_E2E=0 RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "linux link, no end-to-end flow control: streaming" perf_env "RDMANY_TB_EMU=1 RDMANY_TB_E2E=0" bw -n 4000 -s 4096,65536,1048576
# a shallower receive ring
run "linux link, 64 receive descriptors: ping-pong, payload checked" perf_env "RDMANY_TB_EMU=1 RDMANY_TB_RX_DEPTH=64 RDMANY_EAGER=0" lat -n 2000 -v -s 8,65536,1048576
# Striped links (src/link_stripe.c, "sim-lanes" in this build) over emulated ring pairs "<port>@<tag>": the
# same driver code under the stripe as on a real cable's two ring pairs, in the three doorbell modes.
perf_s() {
  mode="$1"; shift
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-tblinux-sperf-$$"; rm -rf "$dir"
  port=$((20000 + $$ % 20000))
  RDMANY_BACKEND=sim-lanes RDMANY_SIM="$dir:1" "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  RDMANY_BACKEND=sim-lanes RDMANY_SIM="$dir:2" "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1; rc=$?
  wait "$spid" || rc=1
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode failed"; cat "$dir.server"; }
  rm -rf "$dir" "$dir.server"
  return "$rc"
}
perf_s_env() { e="$1"; shift; ( export $e; perf_s "$@" ); }
for bell in post ioctl map; do
  E="RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim-lanes"
  run "striped linux link, doorbell $bell: scenarios, base behaviour" env $E RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
  run "striped linux link, doorbell $bell: scenarios, the backend's defaults" env $E "$OUT/test_verbs" $LINK_EAGER
  run "striped linux link, doorbell $bell: ping-pong, payload checked" perf_s_env "RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_EAGER=0" lat -n 2000 -v -s 8,4096,40000,51000,100000,1048576,8000000
  run "striped linux link, doorbell $bell: streaming" perf_s_env "RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell" bw -n 4000 -s 4096,51000,65536,1048576
done
run "striped linux link, no end-to-end flow control: scenarios" env RDMANY_TB_EMU=1 RDMANY_TB_E2E=0 RDMANY_TEST_BACKEND=sim-lanes RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "striped linux link, no end-to-end flow control: streaming" perf_s_env "RDMANY_TB_EMU=1 RDMANY_TB_E2E=0" bw -n 4000 -s 4096,65536,1048576
run "striped linux link, one lane (the lower link itself): ping-pong" perf_s_env "RDMANY_TB_EMU=1 RDMANY_LANES=10 RDMANY_EAGER=0" lat -n 2000 -v -s 8,4096,65536
# Lanes by default over the emulated module: an end at one lane (an
# older build, or one that could not have a second ring pair) against an end at two, which then sends nothing
# on its second; and an end whose data stays on one lane against one that spreads.
perf_s2() {
  senv="$1"; cenv="$2"; want="$3"; mode="$4"; shift 4
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-tblinux-s2perf-$$"; rm -rf "$dir"
  port=$((20000 + $$ % 20000))
  env RDMANY_BACKEND=sim-lanes RDMANY_TB_EMU=1 RDMANY_SIM="$dir:1" RDMANY_LANES_STATS=1 $senv "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  env RDMANY_BACKEND=sim-lanes RDMANY_TB_EMU=1 RDMANY_SIM="$dir:2" RDMANY_LANES_STATS=1 $cenv "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1 > "$dir.client" 2>&1; rc=$?
  wait "$spid" || rc=1
  [ "$rc" = 0 ] && ! grep -q "$want" "$dir.client" && { echo "missing in the client's counts: $want"; rc=1; }
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode ($senv / $cenv) failed"; cat "$dir.server" "$dir.client"; }
  rm -rf "$dir" "$dir.server" "$dir.client"
  return "$rc"
}
run "striped linux link, default lanes against an end at one lane: nothing on the second" \
  perf_s2 "RDMANY_LANES=-" "" 'lane 2@11: sent units=0 frames=0,' lat -n 2000 -v -s 8,4096,51000,1048576
run "striped linux link, default lanes, an end that keeps its data on one lane" \
  perf_s2 "" "RDMANY_LANES_SPREAD=0" 'lane 2@11: sent units=0 .*received units=[1-9]' lat -n 2000 -v -s 8,4096,51000,1048576
# the lanes' default on an AMD host interface follows the module's word (RDMANY_TB_FEAT_KEEP_ONE): two ring
# pairs where it says keep_one, one where it does not (the emulation's vendor and word, for that choice only)
run "striped linux link, AMD, the module says keep_one: two ring pairs by default" \
  perf_s2 "RDMANY_TB_EMU_VENDOR=0x1022 RDMANY_TB_EMU_KEEP_ONE=1" "RDMANY_TB_EMU_VENDOR=0x1022 RDMANY_TB_EMU_KEEP_ONE=1" 'lane 2@11: sent units=' lat -n 2000 -v -s 8,4096,51000
run "striped linux link, AMD, the module does not say keep_one: one ring pair by default" \
  perf_s2 "RDMANY_TB_EMU_VENDOR=0x1022" "RDMANY_TB_EMU_VENDOR=0x1022" 'one ring pair per cable by default' lat -n 2000 -v -s 8,4096,51000
# How many lanes toward a peer, from the peer's word (link_stripe.c, "How many lanes toward this peer"): a lane after
# the first is held only where one of the two ends' rings add (the hello's TB_F_RINGS_ADD), and an end whose rings do
# not add sends on its first. The ends stand for hosts by the emulation's vendor: AMD (0x1022, its module saying
# keep_one), Intel (0x8086), a Mac's end (0x106b: two ring pairs opened, rings that do not add). Each run reads both
# ends' lines (the one that says how many lanes and why) and their lanes' counts at close.
perf_pair() {
  senv="$1"; cenv="$2"; check="$3"; mode="$4"; shift 4
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-tblinux-pair-$$"; rm -rf "$dir"
  port=$((20000 + $$ % 20000))
  env RDMANY_BACKEND=sim-lanes RDMANY_TB_EMU=1 RDMANY_SIM="$dir:1" RDMANY_LANES_STATS=1 $senv "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  env RDMANY_BACKEND=sim-lanes RDMANY_TB_EMU=1 RDMANY_SIM="$dir:2" RDMANY_LANES_STATS=1 $cenv "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1 > "$dir.client" 2>&1; rc=$?
  wait "$spid" || rc=1
  S="$dir.server"; C="$dir.client"
  [ "$rc" = 0 ] && { $check || { echo "the lanes are not the expected ones"; rc=1; }; }
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode ($senv / $cenv) failed"; echo "-- server"; cat "$S"; echo "-- client"; cat "$C"; }
  rm -rf "$dir" "$dir.server" "$dir.client"
  return "$rc"
}
has() { grep -q "$2" "$1" || { echo "missing in $(basename "$1"): $2"; return 1; }; }
hasnt() { ! grep -q "$2" "$1" || { echo "unexpected in $(basename "$1"): $2"; return 1; }; }
AMD="RDMANY_TB_EMU_VENDOR=0x1022 RDMANY_TB_EMU_KEEP_ONE=1"
INTEL="RDMANY_TB_EMU_VENDOR=0x8086"
MAC="RDMANY_TB_EMU_VENDOR=0x106b"
PAIR_SIZES="-n 2000 -v -s 8,4096,51000,1048576"
# the end on port 2 holds the second lane because its peer's rings add, sends on its first, and receives on both; the
# AMD end on port 1 sends on both
ck_toward_amd() {
  has "$C" 'two lanes toward this peer: the peer holds two and its rings add' &&
  has "$C" 'lane 2@11: sent units=0 .*received units=[1-9]' &&
  has "$S" 'two lanes toward this peer: this end.s rings add and the peer holds two' &&
  has "$S" 'lane 1@11: sent units=[1-9]'
}
# both ends hold one lane, their second let go before it carried anything
ck_mac_mac() {
  has "$C" 'one lane toward this peer: the peer.s rings do not add, nor do this end.s' && hasnt "$C" 'lane 2@11:' &&
  has "$C" 'lanes let go=1' &&
  has "$S" 'one lane toward this peer: the peer.s rings do not add, nor do this end.s' && hasnt "$S" 'lane 1@11:' &&
  has "$S" 'lanes let go=1'
}
# both ends asked for two: both held and heard, a Mac's data on its first all the same
ck_asked_both() {
  has "$C" 'two lanes toward this peer: RDMANY_LANES asks for them' &&
  has "$S" 'two lanes toward this peer: RDMANY_LANES asks for them' &&
  has "$C" 'lane 2@11: sent units=0 .*heard by the peer' && has "$S" 'lane 1@11: sent units=0 .*heard by the peer'
}
# one end asked for two, the other decides: one lane between them
ck_asked_one_end() {
  has "$S" 'two lanes toward this peer: RDMANY_LANES asks for them' &&
  has "$S" 'lane 1@11: sent units=0 frames=0,.*not held by the peer' &&
  has "$C" 'one lane toward this peer: the peer.s rings do not add' && hasnt "$C" 'lane 2@11:'
}
# a peer whose hello carries no lane word: nothing decided, nothing sent on the second lane, which stays listened on
ck_old_plain() {
  has "$C" 'two lanes held toward this peer, one used: its hello carries no lane word' &&
  has "$C" 'lane 2@11: sent units=0 frames=0,'
}
ck_old_striped() {
  has "$C" 'two lanes held toward this peer, one used: its hello carries no lane word' &&
  has "$C" 'lane 2@11: sent units=0 frames=0,.*received units=[1-9]'
}
run "lanes toward the peer, AMD and a Mac: the Mac holds two (the AMD end's rings add) and sends on one, the AMD end on both" \
  perf_pair "$AMD" "$MAC" ck_toward_amd lat $PAIR_SIZES
run "lanes toward the peer, two Macs: one lane each" perf_pair "$MAC" "$MAC" ck_mac_mac lat $PAIR_SIZES
run "lanes toward the peer, AMD and Intel: the Intel end holds two and sends on one, the AMD end on both" \
  perf_pair "$AMD" "$INTEL" ck_toward_amd lat $PAIR_SIZES
run "lanes toward the peer, two Macs, RDMANY_LANES=-,11 at both ends: two lanes" \
  perf_pair "$MAC RDMANY_LANES=-,11" "$MAC RDMANY_LANES=-,11" ck_asked_both lat $PAIR_SIZES
run "lanes toward the peer, two Macs, RDMANY_LANES=-,11 at one end: that end holds two, the other one" \
  perf_pair "$MAC RDMANY_LANES=-,11" "$MAC" ck_asked_one_end lat $PAIR_SIZES
run "lanes toward the peer, a Mac and an older peer at one lane (no lane word): the plain link" \
  perf_pair "$AMD RDMANY_BACKEND=sim" "$MAC" ck_old_plain lat $PAIR_SIZES
run "lanes toward the peer, a Mac and an older striped peer on two lanes (no lane word): it sends on both, the Mac on one" \
  perf_pair "$AMD RDMANY_LANES_LEGACY=1 RDMANY_LANES=-,11" "$MAC" ck_old_striped lat $PAIR_SIZES
# the scenarios between ends of different kinds (the vendor by emulated port): the lanes kept, probed and let go
# through peers that close, are killed and start again
for kinds in "1:0x1022,2:0x106b" "1:0x8086,2:0x1022" "0x106b"; do
  run "lanes toward the peer, ends $kinds: scenarios" env RDMANY_TB_EMU=1 RDMANY_TB_EMU_VENDOR=$kinds RDMANY_TB_EMU_KEEP_ONE=1 \
    RDMANY_TEST_BACKEND=sim-lanes RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
done
# One link over two cables to one host: the link the provider opens for RDMANY_JOIN_DEVICES (its cables' names joined
# by "+"), here through RDMANY_LANES_JOIN over the emulated module. Two emulated positions at each end: ports 1 and 25
# of one host cabled to 2 and 29 of the other (RDMANY_SIM_GROUP=1,2,25,29). The end on 2 and 29 is the client,
# which sends in bw. Both ends' lines and their lanes' counts at close are read.
perf_jn() {
  group="$1"; sports="$2"; cports="$3"; senv="$4"; cenv="$5"; check="$6"; mode="$7"; shift 7
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-tblinux-join-$$"; rm -rf "$dir"
  port=$((20000 + $$ % 20000))
  env RDMANY_BACKEND=sim-lanes RDMANY_TB_EMU=1 RDMANY_SIM_GROUP="$group" RDMANY_LANES_JOIN=1 RDMANY_LANES_STATS=1 \
    RDMANY_SIM="$dir:$sports" $senv "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  env RDMANY_BACKEND=sim-lanes RDMANY_TB_EMU=1 RDMANY_SIM_GROUP="$group" RDMANY_LANES_JOIN=1 RDMANY_LANES_STATS=1 \
    RDMANY_SIM="$dir:$cports" $cenv "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1 > "$dir.client" 2>&1; rc=$?
  wait "$spid" || rc=1
  S="$dir.server"; C="$dir.client"
  [ "$rc" = 0 ] && { $check || { echo "the lanes are not the expected ones"; rc=1; }; }
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode over joined cables ($senv / $cenv) failed"; echo "-- server"; cat "$S"; echo "-- client"; cat "$C"; }
  rm -rf "$dir" "$dir.server" "$dir.client"
  return "$rc"
}
J2="1,2,25,29"
# both ends hold the four lanes; the client sent on the lanes of both cables
ck_join_both() {
  has "$C" 'stripe 2+29: four lanes toward this peer' && has "$S" 'stripe 1+25: four lanes toward this peer' &&
  has "$C" 'lane 2: sent units=[1-9]' && has "$C" 'lane 2@11: sent units=[1-9]' &&
  has "$C" 'lane 29: sent units=[1-9]' && has "$C" 'lane 29@11: sent units=[1-9]'
}
ck_join_lat() {
  has "$C" 'stripe 2+29: four lanes toward this peer' && has "$S" 'stripe 1+25: four lanes toward this peer'
}
# a Mac's end (its ring pairs do not add) joined toward an AMD end (its rings add), a MacBook Pro M5 Max on an AMD host's two routers:
# the Mac's end holds the four lanes and sends on each cable's first, both cables carrying its data; the AMD end sends
# on all four
ck_join_mac_sends() {
  has "$C" "stripe 2+29: four lanes toward this peer: the peer holds four and its rings add; this end sends on each cable's first" &&
  has "$C" 'lane 2: sent units=[1-9]' && has "$C" 'lane 29: sent units=[1-9]' &&
  has "$C" 'lane 2@11: sent units=0 ' && has "$C" 'lane 29@11: sent units=0 '
}
ck_join_amd_sends() {
  has "$C" 'lane 2: sent units=[1-9]' && has "$C" 'lane 2@11: sent units=[1-9]' &&
  has "$C" 'lane 29: sent units=[1-9]' && has "$C" 'lane 29@11: sent units=[1-9]' &&
  has "$S" "this end sends on each cable's first"
}
# a join whose second cable goes to another host at each end (ports 25 and 30 face 29 and 26, where nobody is): the lane
# word names each cable, each end says the cable of rank 1 goes to another host, and nothing goes on it
ck_join_wrong() {
  has "$S" 'stripe 1+25: lane 25: its cable is named 1 here and 2 by the peer: it goes to another host' &&
  has "$C" 'stripe 2+30: lane 30: its cable is named 2 here and 1 by the peer: it goes to another host' &&
  has "$S" 'lane 25: sent units=0 frames=0,' && has "$S" 'lane 25@11: sent units=0 frames=0,' &&
  has "$C" 'lane 30: sent units=0 frames=0,' && has "$C" 'lane 30@11: sent units=0 frames=0,' &&
  has "$S" 'lane 1@11: sent units=[1-9]'
}
run "joined cables: two positions facing one host, streaming: units on the lanes of both cables" \
  perf_jn "$J2" 1,25 2,29 "" "" ck_join_both bw -n 4000 -s 4096,65536,1048576
run "joined cables: two positions facing one host, ping-pong, payload checked" \
  perf_jn "$J2" 1,25 2,29 "" "" ck_join_lat lat -n 2000 -v -s 8,4096,51000,100000,1048576
run "joined cables: a Mac's end toward an AMD end, the Mac streaming: its data on both cables, one lane each" \
  perf_jn "$J2" 1,25 2,29 "$AMD" "$MAC" ck_join_mac_sends bw -n 4000 -s 4096,65536,1048576
run "joined cables: an AMD end toward a Mac's end, the AMD end streaming: its data on all four lanes" \
  perf_jn "$J2" 1,25 2,29 "$MAC" "$AMD" ck_join_amd_sends bw -n 4000 -s 4096,65536,1048576
run "joined cables: the second cable going to another host at each end: the link says so and never sends on it" \
  perf_jn "1,2,25,29,26,30" 1,25 2,30 "" "" ck_join_wrong lat -n 2000 -v -s 8,4096,51000,1048576
[ "$fail" = 0 ] && echo "ALL OK" || echo "FAILURES"
exit "$fail"
