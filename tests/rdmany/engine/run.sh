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
# run <title> <command...>: a step; a test_verbs step must give one verdict line per scenario it asks for
. "$(dirname "$0")/verdicts.sh"
# the sanitizer witnesses' outcomes (verdicts.sh, witness), counted at the end: none of them is a verdict
WITNESS_FILE=$(mktemp "${TMPDIR:-/tmp}/rdmany-witnesses.XXXXXX") || WITNESS_FILE=

run "layouts and encodings" "$OUT/test_layout"
# shared state that several threads of one process touch (the races themselves: make races, under ThreadSanitizer)
run "races between threads of one process" "$OUT/test_races"
run "scenarios, default model" "$OUT/test_verbs"
# FAIL lines of processes that fail at once (test_verbs.c, fline_check). Every run that must fail is judged by a text on
# a FAIL line (must_fail, .fails_with), so a FAIL line is written in one piece: two processes failing at once onto one
# output must not cut into each other's lines. fail-lines-crossed fails on purpose: port 2 writes a line right after
# the first output of each of port 1's first 20 lines, then both write theirs at once; each port's text must stand
# whole on its 220 FAIL lines, each a line of its own (fail_lines_whole, verdicts.sh). With each line in its three
# pieces again (RDMANY_TEST_FAIL_LINE_PIECES=1, test_verbs's switch, the suite's build only) it must fail for that
# reason, a text split off its FAIL line; test_verbs_plain, built without the suite's switches, ignores it.
FLX_N=220
FLX_WORDS="fails while the other process fails too, and its long message stays whole on the FAIL line it began: one two three four five six seven eight nine ten eleven twelve;"
FLX_T24="port 1 $FLX_WORDS port 1's line ends here"
FLX_T28="port 2 $FLX_WORDS port 2's line ends here"
run "FAIL lines of two processes failing at once: each whole, on a line of its own" \
  fail_lines_whole $FLX_N "$FLX_T24" "$FLX_T28" -- "$OUT/test_verbs" fail-lines-crossed
run "FAIL lines of two processes failing at once, written in three pieces: must fail, a text split off its line" \
  must_fail "a text split off its FAIL line" fail_lines_whole $FLX_N "$FLX_T24" "$FLX_T28" -- \
  env RDMANY_TEST_FAIL_LINE_PIECES=1 "$OUT/test_verbs" fail-lines-crossed
run "FAIL lines of two processes failing at once, test_verbs_plain: RDMANY_TEST_FAIL_LINE_PIECES=1 does nothing" \
  fail_lines_whole $FLX_N "$FLX_T24" "$FLX_T28" -- env RDMANY_TEST_FAIL_LINE_PIECES=1 "$OUT/test_verbs_plain" \
  fail-lines-crossed
# the connection manager in user space (rdmany/cm, tests/test_cm.h); cm-off (RDMANY_CM=0) and cm-devices-none
# (RDMANY_CM_DEVICES naming no device) must fail, and fail
CM_ALL="cm-connect cm-uc cm-reject cm-nolistener cm-backlog cm-garbage cm-designated cm-off cm-devices cm-devices-none cm-routed cm-nomarker cm-rogue cm-chanclose cm-rtu cm-keepalive cm-limits cm-crypto cm-handshake cm-version cm-peers cm-peers-named cm-relisten cm-parser cm-masks cm-nocable cm-destroy-signalled cm-destroy-unread cm-destroy-nonblock cm-destroy-late-taker cm-destroy-off cm-destroy-default cm-chanclose-blocked cm-destroy-dreq-rcvd cm-devices-line-absent cm-devices-line-present cm-devices-line-absent-must-fail"
run "connection manager (rdmany/cm)" "$OUT/test_verbs" $CM_ALL
run "connection manager, over the simulated cable" env RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" cm-connect cm-uc cm-reject
# RDMANY_CM_DEVICES that selects none of this project's devices here: one line, once per process, naming the devices
# asked for, those here and the names that change (a Mac's UUID-map names at a restart, a Linux device's at a module
# reload); nothing when it names one device here among others; on the simulated cable, and under RDMANY_QUIET=1,
# which does not silence it (what the user asked for did not happen). Its run that must fail takes the line away
# (RDMANY_TEST_CM_NO_DEVICES_LINE=1, a testing build's switch): cm-devices-line-absent-must-fail, above.
run "connection manager, RDMANY_CM_DEVICES selecting nothing here, over the simulated cable" \
  env RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" cm-devices-line-absent cm-devices-line-present \
  cm-devices-line-absent-must-fail
run "connection manager, RDMANY_CM_DEVICES selecting nothing here, RDMANY_QUIET=1: the line all the same" \
  env RDMANY_QUIET=1 "$OUT/test_verbs" cm-devices-line-absent
# The simulated key rule (rcm_sys_engine.c: any device of the engine's front is an end of the simulation's one key)
# proves no cable: it compiles only in a testing build. A release build of it stops at the compiler with its line;
# with RDMANY_TESTING it compiles (the guard, not another error, is what stops the other).
sim_key_release() {
  sk_h=$(cd "$(dirname "$0")/../../.." && pwd)
  sk_cc="${CC:-cc} -std=gnu11 -fsyntax-only -I$sk_h/rdmany/include -I$sk_h/rdmany/cm $sk_h/rdmany/cm/rcm_sys_engine.c"
  sk_out=$($sk_cc 2>&1) && { echo "rcm_sys_engine.c compiled without RDMANY_TESTING: a release build reaches the simulated key rule"; return 1; }
  echo "$sk_out" | grep -qF "the simulated key rule is for testing builds only (RDMANY_TESTING): it proves no cable" ||
    { echo "rcm_sys_engine.c refused without RDMANY_TESTING, but not for its guard:"; echo "$sk_out"; return 1; }
  echo "a release build of rcm_sys_engine.c is refused: $(echo "$sk_out" | grep -F 'testing builds only' | head -n 1)"
  sk_out=$($sk_cc -DRDMANY_TESTING 2>&1) || { echo "rcm_sys_engine.c does not compile with RDMANY_TESTING:"; echo "$sk_out"; return 1; }
  echo "with RDMANY_TESTING it compiles"
}
run "connection manager: the simulated key rule refused in a release build" sim_key_release
# a refused queue pair gives back what it took, with per-stage accounting on (the scenario sets RDMANY_PROF=1)
run "a second queue pair toward one peer queue pair refused 2000 times keeps no memory" "$OUT/test_verbs" eighth-qp-no-leak
# The same with a Mac's long sleeps (a timer slack of 50 ms; Linux only, elsewhere the variable is ignored), twenty
# times, the binding's wait shortened to 3 s: its two ends must not part before both have bound their seven queue
# pairs. Without that, a run in four or five failed here as one in thirteen did on a Mac.
e8_slack() {
  for i in $(seq 1 20); do
    env RDMANY_TEST_TIMER_SLACK_NS=50000000 RDMANY_CONNECT_TIMEOUT_MS=3000 "$OUT/test_verbs" eighth-qp-no-leak \
      > "$OUT/e8-slack.log" 2>&1 || { echo "run $i of 20 failed:"; cat "$OUT/e8-slack.log"; return 1; }
    verdict_check "$OUT/e8-slack.log" eighth-qp-no-leak || { echo "run $i of 20:"; cat "$OUT/e8-slack.log"; return 1; }
  done
  echo "20 runs ok"
}
run "a second queue pair toward one peer queue pair refused, with a Mac's timer slack, 20 runs" e8_slack
# Descriptors. A simulated device holds one per peer slot (its areas' files), and the scale scenarios open many devices
# (scale-peer-slots: 19 devices of 19 slots in one process), past macOS's default soft limit of 256: the soft limit is
# raised to the hard one, at most 10,240 (macOS refuses more than kern.maxfilesperproc, 10,240 by default).
nofile_raise() {
  hard=$(ulimit -Hn 2>/dev/null) || return 0
  case "$hard" in
    unlimited|'') want=10240 ;;
    *) want=$hard; [ "$want" -gt 10240 ] && want=10240 ;;
  esac
  soft=$(ulimit -Sn 2>/dev/null) || return 0
  [ "$soft" = unlimited ] && return 0
  [ "$soft" -lt "$want" ] 2>/dev/null && { ulimit -Sn "$want" 2>/dev/null || ulimit -n 4096 2>/dev/null || true; }
  return 0
}
nofile_raise
# Scale: limits that must hold, or fail loudly, never silently (the scale- scenarios, engine only)
run "scale: forty nodes left open are all detached at exit" "$OUT/test_verbs" scale-nodes-detached-at-exit
run "scale: forty members in RDMANY_NODES all listed; a bad entry refused" "$OUT/test_verbs" scale-route-nodes
run "scale: nineteen peer slots on one endpoint, nineteen devices in one process" "$OUT/test_verbs" scale-peer-slots
run "scale: nineteen peer slots, bounce placement only" env RDMANY_SIM_CAPS=nodirect "$OUT/test_verbs" scale-peer-slots
run "scale: a glue's devices past 288, and a full table refuses" "$OUT/test_verbs" scale-devices
run "scale: descriptors run out while devices open: EMFILE and a line, not EIO" "$OUT/test_verbs" scale-fd-limit
run "scale: max_qp queue pairs made, the next refused (ENOMEM)" "$OUT/test_verbs" scale-max-qp
run "scale: max_qp on the simulated cable" env RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" scale-max-qp
run "scale: queue pair numbers are generation and index" "$OUT/test_verbs" scale-qpn-form
run "scale: queue pair numbers on the simulated cable" env RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" scale-qpn-form
run "scale: queue pair numbers unique on a device" "$OUT/test_verbs" scale-qpn-unique
run "scale: eager credits of 64 queue pairs within the pair's budget" "$OUT/test_verbs" scale-eager-budget
run "scale: the eager budget on the simulated cable" env RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" scale-eager-budget
# The indexed format: 256 queue pairs toward one peer, a stale number that never reaches the queue pair that took its
# index, numbers of no index refused at the binding; on the write window, the simulated cable, routed and striped
for be in sim sim sim-route sim-lanes; do
  run "scale: 256 queue pairs, a stale number, numbers of no index, backend $be" env RDMANY_TEST_BACKEND=$be \
    "$OUT/test_verbs" scale-256-qps scale-stale-qpn scale-index-range
done
# A peer of another release (its header's version or layout word differs): refused at both ends, never misread, the
# policy told once; on the write window, the simulated cable, a routed link and a striped one, under no policy
# (the engine alone) and the provider's two
for be in sim sim sim-route sim-lanes; do
  for pol in none error abort; do
    run "scale: a peer of another release refused, backend $be, policy $pol" \
      env RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=$([ $pol = none ] || echo $pol) "$OUT/test_verbs" \
      scale-header-version scale-header-layout scale-header-v1 scale-header-v2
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
  port=$(free_port)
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
# rdmany_perf's listener reads the test's parameters from the network (bench/rdmany_perf.c, params_bad): a client whose count of
# sizes runs past the 32 of the struct, whose size is 4 GiB, whose sends in flight are four billion, or who sends random
# bytes is refused and closed, and the listener serves the good client that comes next. Under AddressSanitizer
# (rdmany_perf_asan), clean. Its run that must fail: with the count of sizes unchecked (RDMANY_TEST_PERF_NO_NSIZES_CLAMP=1,
# the testing build only), the bad count makes AddressSanitizer report the read past the sizes.
perf_badclients() {
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  rc=0
  for kind in nsizes size depth random; do
    dir="$base/rdmany-perfbad-$$-$kind"; rm -rf "$dir"
    port=$(free_port)
    env ASAN_OPTIONS="${ASAN_OPTIONS:-} detect_leaks=0" RDMANY_BACKEND=shm RDMANY_SIM="$dir:1" "$OUT/rdmany_perf_asan" lat -p "$port" \
      > "$dir.server" 2>&1 &
    spid=$!
    "$OUT/perf_badclient" "$port" "$kind" > "$dir.bad" 2>&1 || { echo "$kind: $(cat "$dir.bad")"; rc=1; }
    RDMANY_BACKEND=shm RDMANY_SIM="$dir:2" "$OUT/rdmany_perf" lat -p "$port" -n 200 -s 8,4096 127.0.0.1 > "$dir.client" 2>&1 \
      || { echo "$kind: the good client after it failed: $(tail -3 "$dir.client" | tr '\n' ';')"; rc=1; }
    wait "$spid" || { echo "$kind: the listener ended $?"; rc=1; }
    grep -q "refused: " "$dir.server" || { echo "$kind: the listener said no refusal"; rc=1; }
    if grep -q "Sanitizer" "$dir.server"; then echo "$kind: $(grep -m1 Sanitizer "$dir.server")"; rc=1; fi
    grep -h "refused: \|^R lat size=8 " "$dir.server" "$dir.client" | sed "s/^/    $kind: /"
    rm -rf "$dir" "$dir.server" "$dir.client" "$dir.bad"
  done
  return "$rc"
}
perf_badnsizes_unchecked() {
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-perfbad-$$-nc"; rm -rf "$dir"
  port=$(free_port)
  # abort_on_error=0: macOS's AddressSanitizer otherwise ends with SIGABRT, which must_fail takes for a crash
  env ASAN_OPTIONS="${ASAN_OPTIONS:-} detect_leaks=0 abort_on_error=0" RDMANY_TEST_PERF_NO_NSIZES_CLAMP=1 \
    RDMANY_BACKEND=shm RDMANY_SIM="$dir:1" "$OUT/rdmany_perf_asan" lat -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  "$OUT/perf_badclient" "$port" nsizes > /dev/null 2>&1
  wait "$spid"; src=$?
  cat "$dir.server"
  rm -rf "$dir" "$dir.server"
  return "$src"
}
run "rdmany_perf: clients with parameters out of range are refused, and the next good client served (AddressSanitizer)" \
  perf_badclients
run "rdmany_perf: with the count of sizes unchecked (RDMANY_TEST_PERF_NO_NSIZES_CLAMP=1) the bad count must fail" \
  must_fail --sanitizer "stack-buffer-overflow" perf_badnsizes_unchecked
run "ping-pong with eager credits, payload checked" perf_env "RDMANY_EAGER=2 RDMANY_PROF=1" lat -n 2000 -v -s 8,4096,16384,524288
run "streaming with eager credits" perf_env RDMANY_EAGER=2 bw -n 4000 -s 4096,65536

LINK_RESTART="peer-restart peer-restart-late peer-restart-reconnect-first"
LINK_ALL="order backpressure wrap wrap-small-arena limits peer-closes peer-closes-quiet peer-killed $LINK_RESTART reliable peer-never-comes peer-never-comes-unreliable seven-queue-pairs two-threads os-sge8 os-recv-zero-sge os-keys os-prot-recv-noflag os-prot-sge-wrap os-prot-recv-dereg os-prot-recv-dereg-reuse os-prot-recv-dereg-alias"
LINK_EAGER="order backpressure wrap wrap-small-arena seven-queue-pairs two-threads os-sge8 os-recv-zero-sge"
# Eager credits are on by default on the cable backend (transport.c); the scenarios
# that pin the base behaviour (limits, peer-*) run with RDMANY_EAGER=0.
run "cable backend on a simulated link: scenarios, base behaviour" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
# Datagrams (docs, section 1): address handles (the write window's runs above have them among the default
# scenarios), then datagram queue pairs, which only a cable's link carries, on each cable back end: unicast both ways
# by GID and by LID, a ping-pong answered through ibv_create_ah_from_wc, every drop at the receiver and its count, a
# peer that left, a peer that never came, a peer that takes none (under the provider's two policies and with none),
# a queue pair only made (UCX's reserved number), datagrams beside a connected queue pair on one link, a queue pair
# destroyed under traffic, a device closed with a datagram waiting in a queue pair left alive (its link must close
# with that close; its must-fail run keeps the datagram), and the must-fail run (datagrams switched off at both
# ends). Then the smallest window of
# a routed link (a datagram that finds the peer's window full waits), and the base behaviour of eager credits.
UD="ud-ah ud-unicast ud-pingpong ud-drops ud-peer-left ud-never-came ud-peer-without ud-dummy-qp ud-with-rc ud-destroy-busy ud-win-stray ud-other-cable ud-forged-source ud-reply-gid ud-off-drop ud-recv-readonly ud-prot-recv-dereg ud-prot-recv-dereg-alias ud-loopback ud-close-waiting ud-close-waiting-must-fail ud-off-must-fail"
for be in sim sim-lanes sim-route; do
  run "cable backend $be: datagrams" env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $UD
  for pol in abort error; do
    run "cable backend $be: datagrams toward a peer that takes none, that left, that never came, policy $pol" \
      env RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" ud-peer-without ud-peer-left ud-never-came
  done
done
run "routed links: datagrams, the smallest window" env RDMANY_TEST_BACKEND=sim-route RDMANY_ROUTE_WINDOW=32 "$OUT/test_verbs" ud-unicast ud-drops ud-with-rc
run "cable backend: datagrams beside a connected queue pair, no eager credits" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" ud-with-rc
# A queue pair that fails for its peer's sake (verbs_front.c, rdmany_qp_failed_hook), under the provider's two policies
# (RDMANY_TEST_ON_LINK_LOSS stands for RDMANY_ON_LINK_LOSS; provider.c, rdmany_qp_failed): its peer never came, or
# a send was still to leave when its peer closed in order (posted after, or waiting). abort: the process stops
# there; error: the hook is told once and the requests fail as without it. A peer that closes in order while this end
# sends nothing (a server's client that leaves): no stop under either. On the write-window simulation and on the
# simulated cable, the cable also under the quiet rule (RDMANY_QUIET_CLOSE=1, the provider's default); and the close
# scenarios once with no policy (the engine alone; the never-came ones run so above).
POLICY="peer-never-comes peer-never-comes-unreliable len-error-reliable peer-unheard-recv peer-unheard-recv-unreliable peer-unheard-recv-killed peer-unheard-recv-srq peer-unheard-recv-armed"
CLOSES="peer-closes-send-after peer-closes-send-after-reliable peer-closes-send-waiting peer-closes-sent-not-taken peer-closes-no-send peer-destroys-qp-then-send peer-destroys-qp-ends-then-send peer-destroys-qp-then-send-reliable peer-destroys-qp-then-recv peer-destroys-qp-ends-then-recv peer-sends-eager-destroys-qp pingpong-end-reliable pingpong-end-reliable-no-repost pingpong-end-unreliable pingpong-end-reliable-event peer-closes-while-recv-waited"
for pol in abort error; do
  run "a queue pair failed for its peer's sake, policy $pol" env RDMANY_EAGER=0 RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $POLICY $CLOSES
  run "cable backend: a queue pair failed for its peer's sake, policy $pol" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 \
    RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $POLICY $CLOSES
  run "cable backend, quiet rule: a peer that closed in order and this end's sends, policy $pol" env RDMANY_TEST_BACKEND=sim \
    RDMANY_EAGER=0 RDMANY_QUIET_CLOSE=1 RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $CLOSES
done
run "cable backend: a peer that closed in order and this end's sends, no policy" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 \
  "$OUT/test_verbs" $CLOSES
# Receives waited on toward a peer that is never heard (test_verbs.c, unheard_a: the stock ping-pong's server once its
# client is killed at its first lane): they fail at the bound of a peer that never came (verbs_front.c, recv_never_came).
# The peer never attaches (peer-unheard-recv*, in POLICY above), or attaches, binds and never says a word
# (peer-mute-recv*: RDMANY_TEST_TB_MUTE, cables only), this end polling, asleep on its queue (-armed) or on a shared
# receive queue (-srq), plain (one lane) and striped (two lanes), under both policies and none; and the runs that must
# fail with the bound off for receives (RDMANY_TEST_RECV_UNHEARD_WAITS=1): nothing comes back by the scenario's own
# limit. The absent peer's must-fail runs on the write-window simulation and the three simulated cables.
MUTE="peer-mute-recv peer-mute-recv-armed peer-mute-recv-srq"
for be in sim sim-lanes; do
  for pol in abort error none; do
    run "cable backend $be: receives toward a peer that binds and never speaks, policy $pol" env RDMANY_TEST_BACKEND=$be \
      RDMANY_EAGER=0 $([ $pol = none ] || echo RDMANY_TEST_ON_LINK_LOSS=$pol) "$OUT/test_verbs" $MUTE
  done
  run "cable backend $be: receives toward a peer that binds and never speaks, the bound off: must fail" \
    env RDMANY_TEST_BACKEND=$be RDMANY_EAGER=0 "$OUT/test_verbs" peer-mute-recv-must-fail peer-mute-recv-armed-must-fail \
    peer-mute-recv-srq-must-fail
done
for be in "" sim sim-lanes sim-route; do
  run "${be:-window}: receives toward a peer never heard: peer-unheard-recv-must-fail, peer-unheard-recv-srq-must-fail" \
    env ${be:+RDMANY_TEST_BACKEND=$be} RDMANY_EAGER=0 "$OUT/test_verbs" peer-unheard-recv-must-fail peer-unheard-recv-srq-must-fail
done
# The end of ibv_rc_pingpong -e (pingpong-end-reliable-event): the helper's pass completes the last send, which the peer
# took before it left in order, and the queue pair must not fail for that leave (verbs_front.c, held_progress). Must fail
# with that send's queue pair failed as before (RDMANY_TEST_HELD_TAKEN_FAILS=1): its receives are flushed and polled
# with the send's completion. On the write-window simulation and the three simulated cables.
for be in "" sim sim-lanes sim-route; do
  run "${be:-window}: the end of the rc ping-pong with completion events: pingpong-end-reliable-event-must-fail" \
    env ${be:+RDMANY_TEST_BACKEND=$be} "$OUT/test_verbs" pingpong-end-reliable-event-must-fail
done
# The same order with stage R2 (r2-pingpong-end-reliable-event: the last message damaged twice and sent again before the
# peer takes it, its word coming after the resends): must fail with the old rule as the plain form does.
for be in sim sim-lanes; do
  run "cable backend $be: the end of the rc ping-pong with completion events, stage R2: r2-pingpong-end-reliable-event must fail" \
    must_fail "the ping-pong would end with status 1 here" env RDMANY_TEST_BACKEND=$be RDMANY_QUIET_CLOSE=1 \
    RDMANY_TEST_HELD_TAKEN_FAILS=1 "$OUT/test_verbs" r2-pingpong-end-reliable-event
done
# A receive whose region the application deregistered dies with it (verbs_front.c, recv_forget): its peer's message is
# never stored there, it completes IBV_WC_LOC_PROT_ERR and its queue pair goes to the error state; the application's
# own doing, so no policy is told and neither process stops. On the three simulated cables under both policies.
for be in sim sim-lanes sim-route; do
  for pol in abort error; do
    run "cable backend $be: receives whose regions were deregistered, policy $pol" env RDMANY_TEST_BACKEND=$be \
      RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" os-prot-recv-dereg
  done
done
# The same after a peer destroyed its queue pair, with the cable's eager credits on (its default): a send that
# finds an eager credit of the peer's after its close is refused at the post as one on a posted receive's
# (transport.c, chan_closed_at_post)
QPC="peer-destroys-qp-then-send peer-destroys-qp-ends-then-send peer-destroys-qp-then-send-reliable peer-destroys-qp-then-recv peer-destroys-qp-ends-then-recv peer-sends-eager-destroys-qp pingpong-end-reliable pingpong-end-reliable-no-repost pingpong-end-unreliable pingpong-end-reliable-event peer-closes-while-recv-waited"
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
# Sends queued for want of room go on whatever the program polls, as on a host channel adapter (verbs_front.c, g_queued):
# two ends that poll their pairs in different orders (cross-cq-progress, cmatose-pattern: librdmacm's cmatose with four
# connections), and, on the cables, a sender that calls nothing after its posts (queued-sends-idle: the helper's pass)
for be in sim sim sim-lanes sim-route; do
  run "backend $be: queued sends go on whatever queue the program polls" env RDMANY_TEST_BACKEND=$be \
    "$OUT/test_verbs" cross-cq-progress cmatose-pattern queued-sends-idle
done
# A peer killed (SIGKILL, from a thread of its own, at a random moment) while reliable sends of 64 KiB stream toward
# it, sixteen outstanding, the survivor polling two completion queues as a libfabric provider keeps them: an error
# completion within seconds, never a wait for ever; and with the queue pair destroyed by a second thread as soon as
# the death is known elsewhere, the destroy returns and no poll waits on it. On the write window and every cable
# back end, with no keep-alive (the libfabric plug-in's runs on the simulator open the engine's front directly).
for be in sim sim sim-lanes sim-route; do
  run "backend $be: a peer killed in the middle of a stream of reliable sends" env RDMANY_TEST_BACKEND=$be \
    "$OUT/test_verbs" peer-killed-stream peer-killed-stream-destroy
done
# A link given up at one end (stage R2 out of tries) while both processes live on, keep-alive at one second: the end
# that did not give up hears nothing more, takes its peer for lost by its own rule (backend_link.c, tb_silence) and,
# within the time-out and 3 s, fails every request of its queue pairs or stops by its policy; one queue pair, two on
# the link, one on a shared receive queue. lost-peer-gives-up: the end that gives up gets its own requests back within
# 500 ms (tb_die voids the peer's header). lost-peer-alive-stream: the shape of the libfabric plug-in under MPI (two
# queue pairs, split completion queues, a stream of 1 MiB messages, a send waiting for credit), the peer taken for lost
# while a resend is still owed to this end, on one lane (sim) and two (sim-lanes). lost-peer-alive-keeps-is-caught must
# fail: a peer taken for lost only said lost (RDMANY_TEST_SILENCE_KEEPS_PEER, the suite's build only), its queue pairs
# left waiting.
LP="lost-peer-alive lost-peer-alive-two lost-peer-alive-srq lost-peer-gives-up lost-peer-alive-stream"
for be in sim sim-lanes; do
  for pol in none error abort; do
    run "cable backend $be: a link given up at one end, both processes alive, policy $pol" env $KA RDMANY_TEST_BACKEND=$be \
      RDMANY_TEST_ON_LINK_LOSS=$([ $pol = none ] || echo $pol) "$OUT/test_verbs" $LP
  done
done
run "cable backend: a peer taken for lost and only said lost: lost-peer-alive-keeps-is-caught must fail" \
  env $KA RDMANY_TEST_BACKEND=sim RDMANY_TEST_ON_LINK_LOSS=error "$OUT/test_verbs" lost-peer-alive-keeps-is-caught
run "striped cable backend: the same under a resend owed, lost-peer-alive-stream-keeps-is-caught must fail" \
  env $KA RDMANY_TEST_BACKEND=sim-lanes RDMANY_TEST_ON_LINK_LOSS=error "$OUT/test_verbs" lost-peer-alive-stream-keeps-is-caught
# Stage R2 (backend_link.c, "Reliable link, stage R2"): between two ends that both announce it, a frame the link reports
# damaged, or one that never arrives, costs a resend instead of the link (faults: include/rdmany/link_fault.h). A
# reliable queue pair survives as many damaged sends of its message as its retry count allows and fails beyond (3,
# then the default 7), the link going on for a second queue pair; streams both ways, unreliable and reliable, lose
# nothing on a link that damages and drops frames at both ends; an end without stage R2 keeps stage R1's fail-stop.
# On the simulated cable and over two and four lanes; then with stage R2 off at both ends, where each of the first
# scenarios must fail (the difference they are there to see); then the benchmarks on a link with faults at both ends.
# Stage R2 is on by default (backend_link.c, TB_R2_DEFAULT). The r2- scenarios still turn it on at both ends
# themselves (test_verbs.c's runner, RDMANY_LINK_R2=1 unless the environment sets it) and the benchmarks below set it,
# so that they hold whatever the default; stage R1 keeps runs of its own (RDMANY_LINK_R2=0: the runs that must fail
# below, and every scenario that relies on a frame ending its link). (Routed links carry it too: a damaged frame on a relay's cable still gives that cable up,
# link_route.c.) A queue pair failed beyond its retry count while the link
# goes on is the provider's policy's (verbs_front.c, rc_retries_failed): r2-rc-retries-policy under abort (a stop) and error
# (the hook told once), and with no policy among the others; r2-rc-two-queue-pairs the same with a second queue pair
# whose messages wait behind the failing one's unit, which must not fail. And the rules after the peer's orderly close: a reliable
# message sent again, then taken, counts as done (r2-pingpong-end-reliable, no stop); one still sent again when the
# peer closes counts as under way (r2-peer-closes-sent-lost: the receives flushed, "retry exceeded", the policy told).
# r2-resent-closed: units sent again after the receives they filled completed (their places in caller memory closed:
# "What a peer may write") are let pass, never applied and never counted as stray writes.
# r2-waiting-link-lost: a queue pair still waiting for its peer when the link is given up (a damaged frame toward an end
# without stage R2) fails its receives instead of waiting for ever (transport.c, chan_open_gone). r2-close-resent: an
# end that closes while its last unit is lost stays, before its goodbye, to send it again until it is acknowledged
# (backend_link.c, tb_r2_drain); with stage R2 off it must fail. What a peer can make this end send again is bounded
# (the protection review, L17 and N5): r2-one-unit-per-round and r2-one-unit-per-round-given-up, a receiver that takes
# one unit per round, gets at most a window per time-out and the link given up after the retry count; r2-drain-deaf-peer,
# a close toward a peer that reads nothing returns in the drain's 2 s, and so does that peer's own close once its peer
# has departed; r2-round-amd-cap, rounds at a position that may
# not send first let at most 32 frames wait in the transmit path (checked where the link says so: the Linux link's
# emulation, tests/phy/thunderbolt/linux/run.sh). Each of the four fails on a2d0c0a (the engine's design notes, section 21).
# r2-stripe-one-lane: frames lost on a stripe that carries everything on one lane (the Macs) are made good: the stripe
# reports the loss and drops what it holds out of turn, instead of giving the link up after 2 s (fails on a2d0c0a).
# r2-loss-answered: losses made good by the answers to their requests, well inside the time-out and the stripe's bound
# on a unit out of turn, and no loss reported that no damage made; it must fail without the sender's answer to a
# request, without the stripe's rewind, and without its fast path for frames outside the sequence (scratch mutations,
# counted over twenty runs: the base's review, round 18).
R2="r2-rc-retries r2-rc-retries-default r2-rc-retries-policy r2-rc-two-queue-pairs r2-uc-faults r2-rc-faults r2-peer-without r2-pingpong-end-reliable r2-pingpong-end-reliable-event r2-peer-closes-sent-lost r2-resent-closed r2-waiting-link-lost r2-close-resent r2-one-unit-per-round r2-one-unit-per-round-given-up r2-drain-deaf-peer r2-round-amd-cap r2-stripe-one-lane r2-loss-answered"
for be in sim sim-lanes; do
  run "cable backend $be, stage R2: lost and damaged frames sent again" env RDMANY_TEST_BACKEND=$be RDMANY_EAGER=0 "$OUT/test_verbs" $R2
  for pol in abort error; do
    run "cable backend $be, stage R2: a reliable message lost beyond its retry count, and the peer's close, policy $pol" \
      env RDMANY_TEST_BACKEND=$be RDMANY_EAGER=0 RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" r2-rc-retries-policy \
      r2-rc-two-queue-pairs r2-pingpong-end-reliable r2-peer-closes-sent-lost
  done
done
# The marginal link's line (src/verbs.c, "the line of a marginal link"): above 1 frame in 100 sent again over at least
# five separate losses, the line once with the link's own counts; below it, at zero, under RDMANY_QUIET=1, and for one
# loss above 1 in 100 (r2-marginal-one-loss), nothing; five losses, the line. The runs that must fail:
# r2-marginal-below-any-is-caught (RDMANY_TEST_MARGINAL_ANY=1: the line at any count) fails "below", and
# r2-marginal-one-loss-no-floor-is-caught (RDMANY_TEST_MARGINAL_NO_FLOOR=1: no floor of losses) fails "one loss", each
# for its reason (the suite's build only); the library as built to be used ignores both switches. r2-marginal-open-at-exit's process ends with its device open and says nothing
# (there is no handler at exit); the leak check is off under AddressSanitizer, as for perf_sigterm's processes below.
MG="r2-marginal-above r2-marginal-below r2-marginal-zero r2-marginal-quiet r2-marginal-below-any-is-caught r2-marginal-one-loss
  r2-marginal-five-losses r2-marginal-one-loss-no-floor-is-caught"
for be in sim sim-lanes; do
  run "cable backend $be, stage R2: the marginal link's line" env RDMANY_TEST_BACKEND=$be RDMANY_EAGER=0 "$OUT/test_verbs" $MG
  run "cable backend $be, stage R2: no marginal line at the process's exit, the device open" \
    env "ASAN_OPTIONS=${ASAN_OPTIONS:-} detect_leaks=0" RDMANY_TEST_BACKEND=$be RDMANY_EAGER=0 "$OUT/test_verbs" r2-marginal-open-at-exit
done
run "cable backend, the library as built to be used: RDMANY_TEST_MARGINAL_ANY=1 does nothing" \
  env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 RDMANY_LINK_R2_RTO_MS=2000 RDMANY_TEST_MARGINAL_ANY=1 \
  "$OUT/test_verbs_plain" r2-marginal-below
# The transport's walk at exit (transport.c, nodes_detach_at_exit): a child made by fork that ends with exit(), without
# exec, leaves its parent's links alone (fork-child-exit; with the walk over every node, RDMANY_TEST_EXIT_ANY_PID=1,
# it must fail: the peer sees a close), and a link whose lock another thread holds at exit is left as it is within
# 100 ms, the exit's status unchanged (exit-lock-held; with the lock waited for, RDMANY_TEST_EXIT_LOCK_UNBOUNDED=1, it
# must reach the scenario's limit of 5 s). Their processes end with devices open: the leak check off under
# AddressSanitizer, as for perf_sigterm's processes below. The library as built to be used ignores both switches.
EXIT_NOLEAKS="ASAN_OPTIONS=${ASAN_OPTIONS:-} detect_leaks=0"
run "the walk at exit: a child made by fork" env "$EXIT_NOLEAKS" "$OUT/test_verbs" fork-child-exit fork-child-exit-any-pid-is-caught
for be in sim sim-lanes; do
  run "cable backend $be, the walk at exit: a child made by fork" env "$EXIT_NOLEAKS" RDMANY_TEST_BACKEND=$be \
    "$OUT/test_verbs" fork-child-exit fork-child-exit-any-pid-is-caught
  run "cable backend $be, the walk at exit: a link's lock held by another thread" env "$EXIT_NOLEAKS" \
    RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" exit-lock-held exit-lock-held-unbounded-is-caught
  # a link whose lock is free and whose burst has nowhere to go at exit, its peer stopped: the peer's window used up
  # (exit-window-full), or the link's ring full under the link's own flow control (exit-ring-full); the exit ends
  # within about 100 ms a link, its status unchanged (test_verbs.c says what each row sets up)
  run "cable backend $be, the walk at exit: a link with no room toward a peer that takes nothing" env "$EXIT_NOLEAKS" \
    RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" exit-window-full exit-ring-full
done
run "the library as built to be used: RDMANY_TEST_EXIT_ANY_PID=1 does nothing" env "$EXIT_NOLEAKS" \
  RDMANY_TEST_EXIT_ANY_PID=1 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs_plain" fork-child-exit
run "cable backend, the library as built to be used: RDMANY_TEST_MARGINAL_NO_FLOOR=1 does nothing" \
  env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 RDMANY_TEST_MARGINAL_NO_FLOOR=1 "$OUT/test_verbs_plain" r2-marginal-one-loss
run "cable backend, stage R2, the backend's defaults (eager credits)" env RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" r2-uc-faults r2-rc-faults
run "cable backend, stage R2, four lanes" env RDMANY_TEST_BACKEND=sim-lanes RDMANY_LANES=1,2,3,4 RDMANY_EAGER=0 "$OUT/test_verbs" r2-uc-faults r2-rc-faults
# the receive side's copies and polling (RDMANY_LANES_AHEAD, RDMANY_LANES_POLL) under stage R2: a damaged frame copied out
# ahead of its turn is reported in its place, and acknowledgements outside the sequence keep their lane active
run "cable backend, stage R2, a lane 100 us behind, copies ahead, quiet lanes at one call in 8" env RDMANY_TEST_BACKEND=sim-lanes \
  RDMANY_SIM_LAG=11:100 RDMANY_LANES_POLL=8 RDMANY_LANES_AHEAD=64 RDMANY_EAGER=0 "$OUT/test_verbs" r2-uc-faults r2-rc-faults r2-rc-retries
# lane-stats-departed: the stripe's counts at the close when the peer's goodbye comes during this end's drain (stage
# R2): the second lane, heard all along, still reads "heard by the peer", and "the peer has departed since"; with stage
# R1 this end closes first and its counts say nothing of it (link_stripe.c, lstripe_close). Before, the lane read "not
# held by the peer", which failed the lane verdicts below at times once stage R2 was on by default.
run "striped cable backend, stage R2: the lanes' counts at a close the peer's goodbye interrupts" \
  env RDMANY_TEST_BACKEND=sim-lanes "$OUT/test_verbs" lane-stats-departed
run "striped cable backend, stage R1: the lanes' counts at a close before the peer's goodbye" \
  env RDMANY_TEST_BACKEND=sim-lanes RDMANY_LINK_R2=0 "$OUT/test_verbs" lane-stats-departed
# stripe-report-lost: the report a stripe owes when it first hears its peer on a later lane is one frame on lane 0, and
# under stage R2 it can come damaged; a probe of the peer's on that lane now asks for it again (link_stripe.c,
# lstripe_fill). 60 sessions, every 11th frame damaged at both ends. Without that (RDMANY_TEST_TBS_NO_REPORT_AGAIN=1, a
# switch of the suite's build) a session's lane stays out of the peer's data, and the peer's line says so after 8 probes.
run "striped cable backend, stage R2: a report lost to a damaged frame, sent again on the peer's next probe" \
  env RDMANY_TEST_BACKEND=sim-lanes "$OUT/test_verbs" stripe-report-lost stripe-report-lost-is-caught
# stripe-closing-hello-r1: the report is sent again under stage R2 at both ends only; under stage R1 the peer's closing
# hello, copied on a later lane, raised one, a frame left with this end's controller after the peer released its lane
# (on an end that may not send first, what the quiet rule exists to avoid). With the earlier rule
# (RDMANY_TEST_TBS_REPORT_R1=1) the row that must fail fails for that reason.
run "striped cable backend, stage R1: the peer's closing hello raises no report" \
  env RDMANY_TEST_BACKEND=sim-lanes "$OUT/test_verbs" stripe-closing-hello-r1 stripe-closing-hello-r1-is-caught
# The runs that must fail with stage R2 off at both ends (must_fail, verdicts.sh): each for its reason. The first six's
# FAIL lines say only what followed (a completion flushed, or a retry count exceeded, once the link was given up); the
# engine's own line says why, the link given up for a damaged frame: they name that line (--line). r2-resent-closed:
# the link given up for frames lost. r2-peer-closes-sent-lost and r2-close-resent: their own checks.
R2_OFF="RDMANY_LINK_R2=0 RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0"
R2_DAMAGE="the link reported a damaged frame: frames are not sent again on this link (RDMANY_LINK_R2=0 is set here)"
for s in r2-rc-retries r2-rc-retries-policy r2-rc-two-queue-pairs r2-uc-faults r2-rc-faults r2-pingpong-end-reliable; do
  run "cable backend, stage R2 off at both ends: $s must fail" must_fail --line "$R2_DAMAGE" env $R2_OFF "$OUT/test_verbs" $s
done
run "cable backend, stage R2 off at both ends: r2-peer-closes-sent-lost must fail" \
  must_fail "the message was not sent again within" env $R2_OFF "$OUT/test_verbs" r2-peer-closes-sent-lost
run "cable backend, stage R2 off at both ends: r2-resent-closed must fail" \
  must_fail --line "the link is given up: frames lost (burst out of sequence)" env $R2_OFF "$OUT/test_verbs" r2-resent-closed
run "cable backend, stage R2 off at both ends: r2-close-resent must fail" \
  must_fail "(lost with its close)" env $R2_OFF "$OUT/test_verbs" r2-close-resent
r2_perf() { ( export PERF_BACKEND="$1" RDMANY_LINK_R2=1 RDMANY_EAGER=0 RDMANY_SIM_DAMAGE="$2" RDMANY_SIM_DROP="$3"; shift 3; perf "$@" ); }
# RDMANY_LINK_R2_NOCHECK=1, for benchmarks only: units go without their check only where both ends set it, and each
# end says so in a line; set at one end only, the check stays on both ways and nothing is said. Ping-pong, payload
# checked, no faults (without the check a frame lost inside a unit would go unseen).
r2_nocheck() {
  senv="$1"; cenv="$2"; want="$3"; shift 3
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-nocheck-$$"; rm -rf "$dir"
  port=$(free_port)
  env RDMANY_BACKEND=sim RDMANY_SIM="$dir:1" RDMANY_LINK_R2=1 RDMANY_EAGER=0 $senv "$OUT/rdmany_perf" lat -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  env RDMANY_BACKEND=sim RDMANY_SIM="$dir:2" RDMANY_LINK_R2=1 RDMANY_EAGER=0 $cenv "$OUT/rdmany_perf" lat -p "$port" "$@" 127.0.0.1 > "$dir.client" 2>&1; rc=$?
  wait "$spid" || rc=1
  n=$(cat "$dir.server" "$dir.client" | grep -c 'stage R2 without its unit check')
  [ "$rc" = 0 ] && [ "$n" = "$want" ] || { echo "rdmany_perf lat: status $rc, $n lines saying the check is off ($want expected)"; cat "$dir.server" "$dir.client"; rc=1; }
  rm -rf "$dir" "$dir.server" "$dir.client"
  return "$rc"
}
run "cable backend, stage R2 without its unit check at both ends (benchmarks only): ping-pong, payload checked" \
  r2_nocheck RDMANY_LINK_R2_NOCHECK=1 RDMANY_LINK_R2_NOCHECK=1 2 -n 2000 -v -s 8,4096,65536
run "cable backend, RDMANY_LINK_R2_NOCHECK=1 at one end only: the check stays on" \
  r2_nocheck RDMANY_LINK_R2_NOCHECK=1 "" 0 -n 2000 -v -s 8,4096,65536
run "cable backend, stage R2: ping-pong with frames damaged and dropped at both ends, payload checked" \
  r2_perf sim /397 /541 lat -n 2000 -v -s 8,4096,65536,1048576
run "cable backend, stage R2: streaming with frames damaged and dropped at both ends" r2_perf sim /397 /541 bw -n 2000 -s 4096,65536,1048576
run "striped link, stage R2: ping-pong with frames damaged and dropped at both ends, payload checked" \
  r2_perf sim-lanes /397 /541 lat -n 2000 -v -s 8,4096,51000,1048576
# A frame lost inside a unit that only the unit's check finds (r2-drop-mid-unit: the next frame takes its place with
# the length due), on a plain link; with the check off at both ends (RDMANY_LINK_R2_NOCHECK=1) it must fail
run "cable backend, stage R2: a frame lost inside a unit, found by the unit's check" env RDMANY_TEST_BACKEND=sim \
  "$OUT/test_verbs" r2-drop-mid-unit
run "cable backend, stage R2 without its check at both ends: r2-drop-mid-unit must fail" \
  must_fail "arrived with a frame missing or out of its place" env RDMANY_TEST_BACKEND=sim RDMANY_LINK_R2_NOCHECK=1 \
  "$OUT/test_verbs" r2-drop-mid-unit

# Stage R2's default by link (backend_link.c, TB_R2_DEFAULT and tb_r2_settled; link.h, RDMANY_LINK_CAP_R2_COSTS): on by default
# on one cable, one lane or two; off by default where it was measured to cost, a join of cables (the stripe sets the
# bit) and Apple's Thunderbolt 5 link (on the Mac line), and here the simulated link with RDMANY_SIM_R2_COSTS=1; it
# holds only where both ends announce it, and RDMANY_LINK_R2=1 or 0 forces it at an end. link-r2-made-good: a frame
# damaged once is made good; link-r2-ends-link: the link ends there. Each run reads the ends' lines: under
# RDMANY_DEBUG the one at each peer that says whether frames are sent again and why, and by default the lines of an
# end that asked for it (RDMANY_LINK_R2=1) and did not get it, and the reason given when a damaged frame ends the link.
# with_lines [N:]<text>... -- <command...>: the command's output shown; it fails unless the command exits 0 and each
# text is in at least N lines of its output (1 when not given)
with_lines() {
  wl_n=0
  while [ "$1" != "--" ]; do wl_n=$((wl_n + 1)); eval "wl_t$wl_n=\$1"; shift; done
  shift
  wl_log=$(mktemp "${TMPDIR:-/tmp}/rdmany-lines.XXXXXX") || { echo "with_lines: no temporary file"; return 1; }
  "$@" > "$wl_log" 2>&1
  wl_rc=$?
  cat "$wl_log"
  wl_i=1
  while [ "$wl_i" -le "$wl_n" ]; do
    eval "wl_x=\$wl_t$wl_i"
    wl_min=1
    case "$wl_x" in [0-9]:*) wl_min=${wl_x%%:*}; wl_x=${wl_x#*:} ;; esac
    wl_c=$(grep -cF -- "$wl_x" "$wl_log")
    [ "$wl_c" -ge "$wl_min" ] || { echo "with_lines: $wl_c line(s) hold \"$wl_x\", $wl_min expected"; wl_rc=1; }
    wl_i=$((wl_i + 1))
  done
  rm -f "$wl_log"
  return "$wl_rc"
}
LR2_ON="frames are sent again on this link (stage R2): on by default"
LR2_FORCED_ON="frames are sent again on this link (stage R2): forced on here (RDMANY_LINK_R2=1)"
LR2_OFF_LINK="frames are not sent again on this link (stage R1): this kind of link has it off by default"
LR2_OFF_HERE="frames are not sent again on this link (stage R1): RDMANY_LINK_R2=0 is set here"
LR2_OFF_PEER="frames are not sent again on this link (stage R1): the peer does not send frames again"
LR2_ASKED="RDMANY_LINK_R2=1 is set here, but the peer does not send frames again (it set RDMANY_LINK_R2=0, or its link has it off by default): nothing is sent again toward it"
LR2_CANNOT="RDMANY_LINK_R2=1 is set here, but this link cannot send frames again (zero copy is on (RDMANY_LINK_ZC)): nothing is sent again on it"
LR2_DIE_PEER="the link reported a damaged frame: the peer does not send frames again on this link (it set RDMANY_LINK_R2=0, or its link has it off by default)"
LR2_DIE_LINK="the link reported a damaged frame: frames are not sent again on this link (this kind of link has it off by default"
for be in sim sim-lanes; do
  run "stage R2 by link, $be (one cable): on by default, a damaged frame made good" \
    with_lines "2:$LR2_ON" -- env RDMANY_TEST_BACKEND=$be RDMANY_DEBUG=1 "$OUT/test_verbs" link-r2-made-good
done
run "stage R2 by link, a link that has it off by default at both ends: the link ends at a damaged frame" \
  with_lines "2:$LR2_OFF_LINK" "$LR2_DIE_LINK" -- env RDMANY_TEST_BACKEND=sim RDMANY_SIM_R2_COSTS=1 RDMANY_DEBUG=1 \
  "$OUT/test_verbs" link-r2-ends-link
run "stage R2 by link, the same forced on at both ends (RDMANY_LINK_R2=1): made good" \
  with_lines "2:$LR2_FORCED_ON" -- env RDMANY_TEST_BACKEND=sim RDMANY_SIM_R2_COSTS=1 RDMANY_LINK_R2=1 RDMANY_DEBUG=1 \
  "$OUT/test_verbs" link-r2-made-good
run "stage R2 by link, one cable forced off at both ends (RDMANY_LINK_R2=0): the link ends at a damaged frame" \
  with_lines "2:$LR2_OFF_HERE" -- env RDMANY_TEST_BACKEND=sim RDMANY_LINK_R2=0 RDMANY_DEBUG=1 "$OUT/test_verbs" link-r2-ends-link
# one end forced on (port 1, the receiver), the other's link has it off by default (port 2): with no debug, port 1's
# line that it asked and did not get it, and its reason when the damaged frame ends the link; then the same under
# RDMANY_DEBUG, for the two ends' opening lines
run "stage R2 by link, one end forced on and the other off by its link: the asking end's lines" \
  with_lines "$LR2_ASKED" "$LR2_DIE_PEER" -- env RDMANY_TEST_BACKEND=sim RDMANY_TEST_ENV_1=RDMANY_LINK_R2=1 \
  RDMANY_TEST_ENV_2=RDMANY_SIM_R2_COSTS=1 "$OUT/test_verbs" link-r2-ends-link
run "stage R2 by link, one end forced on and the other off by its link, under RDMANY_DEBUG: the opening lines" \
  with_lines "$LR2_OFF_PEER" "$LR2_OFF_LINK" -- env RDMANY_TEST_BACKEND=sim RDMANY_TEST_ENV_1=RDMANY_LINK_R2=1 \
  RDMANY_TEST_ENV_2=RDMANY_SIM_R2_COSTS=1 RDMANY_DEBUG=1 "$OUT/test_verbs" link-r2-ends-link
run "stage R2 by link, forced on where the link cannot carry it (zero copy on): the line at its open" \
  with_lines "2:$LR2_CANNOT" -- env RDMANY_TEST_BACKEND=sim RDMANY_LINK_R2=1 RDMANY_LINK_ZC=4 "$OUT/test_verbs" link-r2-ends-link
# A join of two cables (link_stripe.c sets RDMANY_LINK_CAP_R2_COSTS): ping-pong with frames damaged one in 397 at both ends.
# By default frames are not sent again, and the first damaged frame ends the link with the join's reason; forced on at
# both ends (RDMANY_LINK_R2=1) every payload arrives. Each rdmany_perf is bounded at 120 s by perl's alarm: timeout(1) is
# GNU's, and a Mac has none.
r2_join() {
  want="$1"; shift
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-r2join-$$"; rm -rf "$dir"
  port=$(free_port)
  (
    export RDMANY_BACKEND=sim-lanes RDMANY_SIM_GROUP=1,2,4,5 RDMANY_LANES_JOIN=1 RDMANY_DEBUG=1 RDMANY_SIM_DAMAGE=/397
    for e in "$@"; do export "$e"; done
    RDMANY_SIM="$dir:1,4" perl -e 'alarm shift; exec @ARGV' 120 "$OUT/rdmany_perf" lat -p "$port" \
      > "$dir.server" 2>&1 &
    spid=$!
    RDMANY_SIM="$dir:2,5" perl -e 'alarm shift; exec @ARGV' 120 "$OUT/rdmany_perf" lat -p "$port" -n 4000 -v -s 4096,65536 \
      127.0.0.1 > "$dir.client" 2>&1
    crc=$?
    wait "$spid"; src=$?
    rc=0
    if [ "$want" = good ]; then
      [ "$crc" = 0 ] && [ "$src" = 0 ] || { echo "rdmany_perf over two joined cables, frames sent again: client exit $crc, server exit $src"; rc=1; }
      n=$(cat "$dir.server" "$dir.client" | grep -cF "$LR2_FORCED_ON")
      [ "$n" -ge 2 ] || { echo "$n lines say frames are sent again (forced on), 2 expected"; rc=1; }
    else
      [ "$crc" != 0 ] || [ "$src" != 0 ] || { echo "rdmany_perf over two joined cables with damaged frames passed: frames were sent again"; rc=1; }
      n=$(cat "$dir.server" "$dir.client" | grep -cF "$LR2_OFF_LINK")
      [ "$n" -ge 2 ] || { echo "$n lines say the join has it off by default, 2 expected"; rc=1; }
      cat "$dir.server" "$dir.client" | grep -qF "$LR2_DIE_LINK" || { echo "no line gives the join's reason at the damaged frame"; rc=1; }
    fi
    [ "$rc" = 0 ] || { echo "-- client"; cat "$dir.client"; echo "-- server"; cat "$dir.server"; }
    exit "$rc"
  ); rc=$?
  rm -rf "$dir" "$dir.server" "$dir.client"
  return "$rc"
}
run "stage R2 by link, two cables joined: off by default, a damaged frame ends the link" r2_join ends
run "stage R2 by link, two cables joined, forced on at both ends: every payload with frames damaged" r2_join good RDMANY_LINK_R2=1

# A raw store whose last frame is as long as a hello and reads as one, of another session: data, never a hello
# (backend_link.c, tb_frame). Raw operations copied at both ends (the scenario sets RDMANY_LINK_ZC=4).
for be in sim sim-route sim-lanes; do
  run "cable backend $be: a raw store that ends in a hello's look-alike" env RDMANY_TEST_BACKEND=$be RDMANY_EAGER=0 "$OUT/test_verbs" raw-hello-lookalike
done
# One-sided operations (the engine's design notes, section 22): write, write with immediate, send with immediate, read,
# FastReduce's exchange with targets that call no verb, and the protection checks; on the three simulated cables with
# the cable's defaults, and with eager credits off. Their failure policy (a peer without them, refusals) under abort
# (both ends stop) and error. Must fail: the feature switched off at both ends (RDMANY_RMA=0: the requests are
# refused at the post), and FastReduce with no progress thread and no helper (a target that calls no verb never sees
# a write land).
OS="os-write os-write-uc os-imm os-imm-uc os-reset-held os-read os-read-rd1 os-read-rd0 os-order os-read-fence os-refusals os-switch-off os-peer-without os-prot-key os-prot-stale os-prot-tag os-prot-before os-prot-after os-prot-wrap os-prot-noflag-mr os-prot-noflag-qp os-prot-pd os-prot-read-noflag os-prot-shape os-prot-session os-prot-tail os-dereg-race os-two-threads os-peer-leaves-reads os-uc-drop os-arm-lazy os-write-nostray os-qp-index-clash os-prot-qp-err os-dereg-bind-race os-imm-forged-len os-imm-forged-side os-imm-forged-flag os-imm-forged-noflag os-imm-forged-zero os-imm-ring-wrap os-imm-forged-session os-imm-forged-reset os-imm-forged-partial os-prot-uc-cut os-read-budget os-read-budget-edge os-prot-uc-budget os-prot-late-read os-prot-engine-err os-prot-dereg-queued os-prot-shape-dropped os-ll128-order os-post-before-up os-prot-read-dereg-alias"
OSPOL="os-peer-without os-prot-key os-prot-noflag-qp os-prot-read-noflag os-prot-shape os-prot-qp-err os-prot-uc-budget os-prot-engine-err os-prot-dereg-queued"
for be in sim sim-lanes sim-route; do
  run "cable backend $be: one-sided operations" env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $OS os-fastreduce
done
run "cable backend: one-sided operations, eager credits off" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" $OS
for pol in abort error; do
  run "cable backend: one-sided refusals, policy $pol" env RDMANY_TEST_BACKEND=sim RDMANY_TEST_ON_LINK_LOSS=$pol \
    "$OUT/test_verbs" $OSPOL
done
run "one-sided operations switched off at both ends: os-write must fail" \
  must_fail "bytes: Operation not supported" env RDMANY_TEST_BACKEND=sim RDMANY_RMA=0 "$OUT/test_verbs" os-write
# The op_dst guard (backend_link.c, tb_frame): a two-sided operation's destination is cleared at its end and at a
# one-sided operation's start, and the suite's builds give the link up when a frame would land at a destination that
# its operation did not set (nothing is applied). A guard: the review's Round 30 found no path that reaches it in
# 0.2-base-3 or in 0.1.1. Its four shapes, the check on: a burst cut short (a sender killed in the middle of its
# stream), an operation abandoned in the middle of its payload (its region deregistered under it), the peer's session
# changed between two frames (a peer restarted), and links that release their lock between two frames of a burst (stage
# R1, and the routed link) with one-sided payloads of several frames. Must fail: the guard taken away and a one-sided
# payload sent down the two-sided branch (RDMANY_TEST_STALE_OP_DST, the suite's build only), at the check: the link
# given up with its line.
GUARD_CUT="peer-killed os-peer-leaves-reads"
GUARD_ABANDON="os-dereg-race os-prot-dereg-queued os-prot-recv-dereg os-dereg-bind-race"
GUARD_SESSION="$LINK_RESTART os-prot-session os-imm-forged-session"
GUARD_LOCK="os-write os-read os-imm os-order os-ll128-order"
for be in sim sim-route; do
  run "cable backend $be, the op_dst guard: a stream cut, a payload abandoned, a session changed" env $KA \
    RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $GUARD_CUT $GUARD_ABANDON $GUARD_SESSION
  run "cable backend $be, the op_dst guard: stage R1, one-sided payloads of several frames" env RDMANY_LINK_R2=0 \
    RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $GUARD_LOCK
done
# A one-sided request waiting at a program that polls only its send queue fails when its entry's session ends (verbs_front.c,
# held_progress): a read, a signalled write and a fetch-and-add, never answered, their peer's process replaced; each
# completes in error within 2000 ms of the new process being up. Before, they waited without bound for a look of their
# channel. Must fail: the wait as before (RDMANY_TEST_RMA_END_WAITS, the suite's build only), at the row's own limit
RW="rma-wait-sendcq-read rma-wait-sendcq-write rma-wait-sendcq-atomic rma-wait-sendcq-read-waits-is-caught"
# The answer of a read or an atomic that comes after its request completed in error is not stored (the protection
# review's M3, backend_link.c, tb_rma_data): a canary in the request's buffer stays intact; must fail with M3's check taken
# away (RDMANY_TEST_RMA_DATA_AFTER_FAIL, the suite's build only)
RW="$RW rma-late-answer-read rma-late-answer-atomic rma-late-answer-read-stored-is-caught"
RW="$RW rma-late-answer-atomic-stored-is-caught"
# The same after the peer's header read closed while it lives on (candidate 1, the review's Round 30 D3): its request
# completes in error at a poll, and its answer, which comes after, is not stored; must fail with M3's check taken away
RW="$RW rma-closed-late-answer-read rma-closed-late-answer-atomic rma-closed-late-answer-read-stored-is-caught"
RW="$RW rma-closed-late-answer-atomic-stored-is-caught"
# A read, a signalled write and a fetch-and-add posted on a queue pair whose peer session ended (its peer's process
# replaced; rma-after-closed-read: its header read closed): flushed at its post within 100 ms, one line that says why
# (verbs_front.c, rma_post_refused), the cause as a glue reads it, and a new queue pair toward the new process served. Must
# fail: no line (RDMANY_TEST_RMA_POST_SILENT, the suite's build only)
RW="$RW rma-after-end-read rma-after-end-write rma-after-end-atomic rma-after-closed-read rma-after-end-read-silent-is-caught"
for be in sim sim-lanes sim-route; do
  run "cable backend $be: one-sided requests waiting at a send-queue-only poller, the peer's process replaced" \
    env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $RW
done
# The next client after one that ended in order without closing its device (closed-next, closed-next-shared,
# closed-race: the transport tells the back end of a closed header, rdmany_rma_ops.peer_closed). On these simulated cables
# the link hears the first client's process end (lsim_peer_gone), so its session ends at once and the rows hold with or
# without the trigger: guards here, serving the next client only; the runs that must fail, the first client's waiting
# read and its failure's class, and the client after a killed one (closed-next-killed) are on the Linux link's mute
# emulation (tests/phy/thunderbolt/linux/run.sh), whose lanes, like the kernel's, say nothing of a process gone
for be in sim sim-lanes sim-route; do
  run "cable backend $be: the next client after one that ended in order" env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" \
    closed-next closed-next-shared closed-race
done
# A peer's header read closed between two frames of a one-sided payload (closed-split; the review's Round 30 D2 and
# Round 32 M3), on links that drop their lock between frames (stage R1, and the routed link), under the address
# sanitizer: the write's body lands in its target, its last 8 bytes do not, nothing completes it, and nothing lands
# outside it (a canary over the header page's bytes from 0x14 to 0x1014, the payload looked for in the first 64 MiB of
# the receive area). Must fail: the first design (the full end of the session in the op,
# RDMANY_TEST_CLOSED_FULL_END), at the body's count; and with the op_dst guard taken away whole too
# (RDMANY_TEST_NO_OP_DST_GUARD), at the canary: Round 30's corruption, 2,128 bytes from 0x14
for be in sim sim-route; do
  run "cable backend $be, stage R1, under the address sanitizer: a closed header between two frames of a payload" \
    env ASAN_OPTIONS=detect_leaks=0 RDMANY_LINK_R2=0 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs_asan" closed-split \
    closed-split-full-end-is-caught closed-split-full-end-no-guard-is-caught
done
run "cable backend sim, stage R2: a closed header between two frames of a payload" env RDMANY_TEST_BACKEND=sim \
  "$OUT/test_verbs" closed-split
run "the op_dst guard taken away: os-write must fail at its check" \
  must_fail --line "a destination that its operation did not set" env $KA RDMANY_TEST_BACKEND=sim RDMANY_TEST_STALE_OP_DST=1 \
  "$OUT/test_verbs" os-write
# r2-one-unit-per-round-given-up counts the rounds that are tries apart from the probes toward its silent peer (their
# number follows how long the peer stays silent), at most the tries allowed for each loss made good and the last one:
# with that silence made long (a host that runs the peer late) it passes; with the tries starting again at each unit
# acknowledged (the rule before L17, tests only) it must fail
run "cable backend, stage R2: a receiver one unit per round, silent 400 ms first" \
  env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 RDMANY_TEST_R2_GREEDY_FILL_MS=400 "$OUT/test_verbs" r2-one-unit-per-round-given-up
run "stage R2 with the tries started again at each unit acknowledged: r2-one-unit-per-round-given-up must fail" \
  must_fail "set the tries back at each unit" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 RDMANY_TEST_R2_TRIES_RESTART=1 \
  "$OUT/test_verbs" r2-one-unit-per-round-given-up
run "FastReduce with no progress thread and no helper: it must fail" \
  must_fail "the peer's flag never came" env RDMANY_TEST_BACKEND=sim RDMANY_RMA_PROGRESS=off RDMANY_TB_HELPER_US=0 \
  "$OUT/test_verbs" os-fastreduce
# os-read-budget checks what the code guarantees (the read data one answer pass sends, the processor time of a post),
# and prints the wall-clock time as a figure; with the answer passes' budget removed (tests only) it must fail
run "the peer's reads answered with no budget per pass: os-read-budget must fail" \
  must_fail "one answer pass sent" env RDMANY_TEST_BACKEND=sim RDMANY_TEST_RMA_SERVE_UNBOUNDED=1 "$OUT/test_verbs" \
  os-read-budget
# Atomics (section 22): fetch-and-add and compare-and-swap, against the target's own CPU atomics, toward a peer without
# them, and their protection checks, on the three simulated cables; the refusals under both policies. Must fail:
# atomics switched off at both ends (RDMANY_ATOMIC=0: the device says IBV_ATOMIC_NONE and refuses them at the post).
AT="atom-basic atom-concurrent atom-peer-without atom-prot-align atom-prot-noflag-mr atom-prot-noflag-qp atom-prot-after"
ATPOL="atom-peer-without atom-prot-align atom-prot-noflag-qp"
for be in sim sim-lanes sim-route; do
  run "cable backend $be: atomics" env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $AT
done
for pol in abort error; do
  run "cable backend: atomic refusals, policy $pol" env RDMANY_TEST_BACKEND=sim RDMANY_TEST_ON_LINK_LOSS=$pol \
    "$OUT/test_verbs" $ATPOL
done
# A frame the peer held for an earlier process of this end, landing in a fresh lane of the next one (a Mac's lane in
# its release's grace is made anew at the next claim): before the hello exchange (dropped and counted, pre_hello),
# after the peer's first frame, in the middle of a stream, and every frame the earlier process took, the peer's hello
# to it first. Dropped and counted, no link given up, no resend, every message intact, both lanes kept (link_sim.c:
# RDMANY_SIM_RECORD and RDMANY_SIM_STALE). The other direction: a burst of the peer's dead process (its session)
# reaching this end on the second lane after its successor's units (two lanes are not ordered against each other):
# dropped by the stripe as a stray, the link kept (sim-lanes); and the same on one lane, which hardware does not make
# (sim: one stage R2 resend, the link kept). On one lane the cases after the hello exchange (stale-lane-after-hello,
# -stream, -peer-burst-one-lane) rely on stage R2, the default: under stage R1 (RDMANY_LINK_R2=0, or zero copy on) the
# burst's sequence check gives the link up there, never data (the review's round 10). A lane delivers in order, so
# what the peer held reaches a fresh lane before its hello answer, where both stages drop and count it.
# The burst of the peer's dead process checks only on two lanes (stale-lane-peer-burst, sim-lanes), its form on one lane
# only on one (stale-lane-peer-burst-one-lane, sim): elsewhere each says "nothing checked" and passes, so each runs
# only where it checks.
STALE="stale-lane-before-hello stale-lane-after-hello stale-lane-stream stale-lane-all-before-hello"
run "cable backend sim: a stale frame of the peer's in a fresh lane" env RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" \
  $STALE stale-lane-peer-burst-one-lane
run "cable backend sim-lanes: a stale frame of the peer's in a fresh lane" env RDMANY_TEST_BACKEND=sim-lanes "$OUT/test_verbs" \
  $STALE stale-lane-peer-burst
# Two lanes under stage R1 too (stage R2's default may end up off for joined cables): the stripe drops the dead
# process's units as strays and the link lives.
run "cable backend sim-lanes, stage R1: a burst of the peer's dead process on the second lane" env RDMANY_TEST_BACKEND=sim-lanes \
  RDMANY_LINK_R2=0 "$OUT/test_verbs" stale-lane-peer-burst
# One-sided operations on many queue pairs of one link (the back end's entries by the number's low 16 bits, made on
# demand): 7 queue pairs toward one peer until M1's indexed slots are on this line, 300 then (the scenario's default).
for be in sim sim-lanes; do
  run "cable backend $be: one-sided operations on many queue pairs of a link" env RDMANY_TEST_BACKEND=$be \
    RDMANY_TEST_MANY_QPS=7 "$OUT/test_verbs" os-many-qps
done
# Request numbers near 2^31 and 2^32 (the suite's build starts them there, RDMANY_TEST_RSEQ_START, and holds the
# target's read data back, RDMANY_TEST_RMA_DELAY_READS_MS): a read never completes before its data.
for be in sim sim-lanes sim-route; do
  for pol in abort error; do
    run "cable backend $be: one-sided request numbers at 2^31 and 2^32, policy $pol" env RDMANY_TEST_BACKEND=$be \
      RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" os-rseq-2g os-rseq-4g
  done
done
# A progress thread that never backs off (RDMANY_RMA_SPIN_US=inf, or -1, or RDMANY_RMA_PROGRESS=spin): after 2 s of
# quiet a write lands within a spinning thread's latency, and the thread spun all the time it was armed; and one with
# no spin window whose naps never end (os-hold-naps sets RDMANY_RMA_SPIN_US=0 RDMANY_RMA_NAP_MS=inf). Must fail: the
# defaults, whose thread backs off to naps and then to the helper's period.
for be in sim sim-lanes sim-route; do
  run "cable backend $be: a progress thread that never backs off (RDMANY_RMA_SPIN_US=inf), or naps for ever" \
    env RDMANY_TEST_BACKEND=$be RDMANY_RMA_SPIN_US=inf "$OUT/test_verbs" os-hold-forever os-hold-naps
done
run "cable backend: a progress thread that never backs off (RDMANY_RMA_SPIN_US=-1)" env RDMANY_TEST_BACKEND=sim \
  RDMANY_RMA_SPIN_US=-1 "$OUT/test_verbs" os-hold-forever
run "cable backend: a progress thread that never backs off (RDMANY_RMA_PROGRESS=spin)" env RDMANY_TEST_BACKEND=sim \
  RDMANY_RMA_PROGRESS=spin "$OUT/test_verbs" os-hold-forever
run "the progress thread's defaults back off after a quiet spell: os-hold-forever must fail" \
  must_fail "it backed off" env RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" os-hold-forever
# The naps go on for ever by default (os-hold-naps-default leaves RDMANY_RMA_NAP_MS unset); must fail with the naps
# ended after a second (RDMANY_RMA_NAP_MS=1000): the progress thread goes back to the helper's period during the
# quiet, which the suite's build counts (backend_link.c, rdmany_debug_prog_period_naps). Where the write lands does not
# tell: a thread back at its period wakes wherever the period's phase falls, which nothing ties to the quiet.
for be in sim sim-lanes; do
  run "cable backend $be: the progress thread naps for ever by default" env RDMANY_TEST_BACKEND=$be \
    "$OUT/test_verbs" os-hold-naps-default
done
run "the naps ended after a second (RDMANY_RMA_NAP_MS=1000): os-hold-naps-default must fail" \
  must_fail "the progress thread went back to the helper's period" env RDMANY_TEST_BACKEND=sim \
  RDMANY_RMA_NAP_MS=1000 "$OUT/test_verbs" os-hold-naps-default
# Keep-alive with the application calling nothing and the sender's helper at 100 ms: each helper pass looks at the
# keep-alive's clock, so neither end takes the other for lost over 2 s of quiet (it used to look every 64th call)
for be in sim sim-lanes sim-route; do
  run "cable backend $be: keep-alive with a slow helper" env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" keepalive-slow-helper
done
run "atomics switched off at both ends: atom-basic must fail" \
  must_fail "post of fetch-and-add 0: Operation not supported" env RDMANY_TEST_BACKEND=sim RDMANY_ATOMIC=0 \
  "$OUT/test_verbs" atom-basic
# Loopback (the engine's design notes, section 5): queue pairs connected to queue pairs of their own device through the
# device's own GID or LID, on its loop node (the cable back end over link_loop.c): sends both ways, writes, writes
# with immediate, reads, atomics and a refused key, up to 4 MiB; a pair by LID; a queue pair connected to itself; a
# destination that is no queue pair of this process refused at ready-to-receive, at once. The write window's
# simulation runs them with every plain scenario run above; here the three simulated cables, eager credits off, raw
# operations, and the provider's two policies. Must fail: loopback switched off (RDMANY_LOOPBACK=0: refused at
# ready-to-receive, with a line).
LOOP="rc-loopback uc-loopback loopback-other"
for be in sim sim-lanes sim-route; do
  run "loopback: queue pairs toward their own device, backend $be" env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $LOOP
done
run "loopback: eager credits off" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" $LOOP
run "loopback: raw operations (zero copy asked; the loop link copies them)" env RDMANY_TEST_BACKEND=sim RDMANY_LINK_ZC=7 \
  "$OUT/test_verbs" $LOOP
for pol in abort error; do
  run "loopback: policy $pol" env RDMANY_TEST_BACKEND=sim RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $LOOP
done
run "loopback switched off: rc-loopback must fail" \
  must_fail --line "and loopback is off (RDMANY_LOOPBACK=0): refused" env RDMANY_TEST_BACKEND=sim RDMANY_LOOPBACK=0 \
  "$OUT/test_verbs" rc-loopback
# loopback-other with the other process's queue pair numbered as this one's first on purpose (the engine's own
# numbering draws that once in 256; the scenario otherwise avoids it): the number names this device's own queue pair,
# and ready-to-receive toward it is that queue pair connected to itself, accepted
run "loopback: the other process's number equal to one of this device's own, the window's simulation" \
  env RDMANY_TEST_LBO_SAME_QPN=1 "$OUT/test_verbs" loopback-other
for be in sim sim-route; do
  run "loopback: the other process's number equal to one of this device's own, backend $be" \
    env RDMANY_TEST_BACKEND=$be RDMANY_TEST_LBO_SAME_QPN=1 "$OUT/test_verbs" loopback-other
done
# os-prot-shape-dropped's target answers nothing after a refusal only in test_verbs's own copy of the library
# (RDMANY_TEST_RMA_DROP_ANSWERS, RDMANY_TESTING): the library as built to be used serves the first read's data, which
# the scenario does not expect, so there it must fail
run "the library as built to be used ignores RDMANY_TEST_RMA_DROP_ANSWERS: os-prot-shape-dropped must fail there" \
  must_fail "whose data the target never sent before refusing the next request: success" env RDMANY_TEST_BACKEND=sim \
  "$OUT/test_verbs_plain" os-prot-shape-dropped
# The forgeries exist only in test_verbs's own copy of the library (RDMANY_TESTING): records that lie
# (RDMANY_TEST_IMM_FORGE: os-imm-forged-len, -side, -flag; a write with immediate without its record: -session,
# -reset), a segment naming another key (RDMANY_TEST_RMA_SEGKEY: -partial, os-prot-uc-cut) and a write cut by its
# region's removal (RDMANY_TEST_RMA_CUT_AT: os-prot-uc-cut). The library as built to be used sends what its
# application asked, which these scenarios do not expect: each must fail there
# (each with the words of its FAIL line: the forgery the scenario expected refused was taken, as a library that
# forges nothing sends nothing forged: forged_reason)
for sc in os-imm-forged-len os-imm-forged-side os-imm-forged-flag os-imm-forged-session os-imm-forged-reset \
    os-imm-forged-partial os-prot-uc-cut; do
  run "the library as built to be used forges nothing: $sc must fail there" \
    must_fail "$(forged_reason $sc)" env RDMANY_TEST_BACKEND=sim "$OUT/test_verbs_plain" $sc
done
run "the library as built to be used names no forging switch" \
  no_forging_names "$OUT/librdmany-engine-testing.a" "$OUT/librdmany-engine.a" "$OUT/librdmany-engine.so" "$OUT/librdmany-engine.dylib"
# A queue pair reset and bound again, with the same numbers at both ends, while the close of the peer's earlier channel
# has not left the peer's host (a slow helper, no call): the new channel waits for the peer's slot that echoes the new
# binding (transport.c, RDMANY_CH_ECHO_GEN), never taking the earlier one still open in its memory. It came up on it and
# died with the late close (os-reset-held and os-imm-forged-reset on a Mac), or delivered the earlier life's message as
# the new one; -target-first is the mirror. One end reset alone (-oneside-*): a peer whose channel is not up takes the
# new binding (-unbound, -bound); a peer that was up and never binds again makes the reset end fail loudly once its
# send has waited RDMANY_PEER_WAIT_MS, with the reason (-up; docs, section 26.2). The independent review's (rv-*): both
# ends reset, the requester first and fast; a server bound again toward a second client process, the first having
# ended without closing (its slot left open, a message in its ring). The helper's pass that settles queue pairs not
# yet up, against destroys and resets (qp-settle-destroy), and an end with no helper that never calls after its peer
# bound (qp-passive-no-helper: a named failure). A new process of the peer's finds nothing of the earlier one's in this
# end's receive area (rv-peer-restart-arena), and a message being taken while the area is cleared is flushed, never
# completed with other bytes (rv-arena-clear-race); and nothing built for the earlier process leaves toward the next
# (rv-held-burst), not even the rest of a send cut by the change (rv-send-split-session). Not on a routed link: a slow
# helper starves its keep-alive.
RB="qp-reset-rebind qp-reset-rebind-unbound qp-reset-rebind-target-first qp-reset-oneside-unbound qp-reset-oneside-bound
  qp-reset-oneside-up rv-reset-late-peer rv-reset-late-peer-unbound rv-peer-restart-stale rv-peer-restart-stale-honest
  qp-settle-destroy qp-passive-no-helper rv-peer-restart-arena rv-arena-clear-race rv-held-burst
  rv-send-split-session"
for be in sim sim-lanes; do
  run "cable backend $be: a queue pair bound again before the peer's close of the earlier channel arrived" \
    env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $RB
done
# qp-settle-destroy's run that must fail: a destroy that leaves its pair on the list of pairs not yet up
# (RDMANY_TEST_SETTLE_NO_FORGET, the suite's build only), which the helper's next pass then walks into freed memory.
# The run that decides is the detector's (RDMANY_TEST_KEEP_FREED=1, the suite's build only: a destroyed pair is marked
# and kept, the walk that reaches it counts it and leaves it, and the scenario fails with its own line), the same every
# time whatever the allocator does with freed memory. Built without either switch the walk may spin for ever. Under
# AddressSanitizer (test_verbs_asan) the same fault is a witness only (verdicts.sh, witness: it says whether it held and
# never fails the step; the detector's run is the verdict on every system), with a quarantine of 1 GiB so that freed
# memory is not handed out again before the read: its report reads in unsettled_progress, or, when the helper's read
# races the destroy's free of the pair's channel, as a wild SEGV (a bus error on macOS) in rdmany_chan_ep (seen once in 20
# runs even with that quarantine): the same fault, hence its two texts (witness --sanitizer2). Both functions keep their
# frames in the sanitizer's build (backend.h, RDMANY_SAN_NOINLINE): Apple's clang inlined unsettled_progress into
# verbs_pass at -O1, and the report named verbs_pass. abort_on_error=0: macOS's AddressSanitizer otherwise ends with
# SIGABRT, which must_fail takes for a crash. The scenario passes without the switches.
# close-qp-queued and close-qp-queued-rc: a device closed with a connected queue pair left alive and a send of it
# waiting, then opened again. The close destroys the queue pair (verbs_front.c, close_destroy_qps); a close that leaves it
# (RDMANY_TEST_CLOSE_KEEPS_QPS, the suite's build only) frees the link's node under the pair's channel, and the next
# walk (the new link's helper's pass, a poll: queued_progress, unsettled_progress) reaches it. The run that decides
# is the detector's (RDMANY_TEST_KEEP_FREED=1: the closed node is marked and kept, and the scenario fails with its own
# line); AddressSanitizer is a witness only (verdicts.sh, witness), its quarantine at 1 GiB: a node handed out again
# would be read with no report at all, and a reused allocation can turn the read into a wild SEGV at the same place
# (the same fault). Its text names rdmany_chan_ep, a function of transport.c that verbs_front.c cannot inline (no link-time
# optimisation in test_verbs_asan's rule), kept a frame in the sanitizer's build all the same (RDMANY_SAN_NOINLINE).
for be in sim sim-lanes sim-route; do
  run "AddressSanitizer, cable backend $be: queue pairs left at a device's close, the device opened again" \
    env ASAN_OPTIONS=detect_leaks=0 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs_asan" close-qp-queued close-qp-queued-rc
done
for qs in close-qp-queued close-qp-queued-rc; do
  run "cable backend sim: a close that leaves its queue pairs: $qs must fail (the detector)" \
    must_fail "a walk of the engine reached a queue pair whose link's node was closed" env RDMANY_TEST_CLOSE_KEEPS_QPS=1 \
    RDMANY_TEST_KEEP_FREED=1 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" $qs
  run "AddressSanitizer, cable backend sim: a close that leaves its queue pairs: $qs, its witness" \
    witness --sanitizer "in rdmany_chan_ep" env ASAN_OPTIONS=detect_leaks=0:quarantine_size_mb=1024:abort_on_error=0 \
    RDMANY_TEST_CLOSE_KEEPS_QPS=1 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs_asan" $qs
done
# rv-close-qp-busy (independent review): a context closed with a UC pair with sends waiting and an RC pair on a shared
# receive queue left, 40 times, while another context's thread polls without a pause: the close's destroys free no pair
# under a walk (queued_forget, unsettled_forget, the unlink under the queues' locks). Its run that must fail: a destroy
# that leaves its pair on the list of pairs not yet up (RDMANY_TEST_SETTLE_NO_FORGET), which the helper's next pass
# reads freed (unsettled_progress). The detector's run decides (RDMANY_TEST_KEEP_FREED=1: the scenario's own line);
# AddressSanitizer is a witness only (verdicts.sh, witness), its quarantine at 1 GiB (a reused allocation can turn the
# read into a wild SEGV at the same place: the same fault).
for be in sim sim-lanes sim-route; do
  run "AddressSanitizer, cable backend $be: a context closed while another thread walks its queue pairs" \
    env ASAN_OPTIONS=detect_leaks=0 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs_asan" rv-close-qp-busy
done
run "cable backend sim: a destroy that leaves its pair on the list: rv-close-qp-busy must fail (the detector)" \
  must_fail "a helper's pass reached a queue pair that was destroyed" env RDMANY_TEST_SETTLE_NO_FORGET=1 \
  RDMANY_TEST_KEEP_FREED=1 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" rv-close-qp-busy
run "AddressSanitizer, cable backend sim: a destroy that leaves its pair on the list: rv-close-qp-busy, its witness" \
  witness --sanitizer "in unsettled_progress" env ASAN_OPTIONS=detect_leaks=0:quarantine_size_mb=1024:abort_on_error=0 \
  RDMANY_TEST_SETTLE_NO_FORGET=1 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs_asan" rv-close-qp-busy
for be in sim sim-lanes; do
  run "AddressSanitizer, cable backend $be: queue pairs destroyed while the helper settles them" \
    env ASAN_OPTIONS=detect_leaks=0 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs_asan" qp-settle-destroy
  run "cable backend $be: a destroy that leaves its pair on the list: qp-settle-destroy must fail (the detector)" \
    must_fail "a helper's pass reached a queue pair that was destroyed" env RDMANY_TEST_SETTLE_NO_FORGET=1 \
    RDMANY_TEST_KEEP_FREED=1 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" qp-settle-destroy
  run "AddressSanitizer, cable backend $be: a destroy that leaves its pair on the list: qp-settle-destroy, its witness" \
    witness --sanitizer2 "in unsettled_progress" "in rdmany_chan_ep" \
    env ASAN_OPTIONS=detect_leaks=0:quarantine_size_mb=1024:abort_on_error=0 \
    RDMANY_TEST_SETTLE_NO_FORGET=1 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs_asan" qp-settle-destroy
done
# rv-peer-restart-arena with the second client's queue pair numbered as the first's every time (the engine's own
# numbering draws that once in 256): the server binds toward it only once the first process is seen gone, never while
# its channel toward that number is alive (one slot cannot serve two)
for be in sim sim-lanes; do
  run "cable backend $be: a server's new client numbered as its earlier one (rv-peer-restart-arena)" \
    env RDMANY_TEST_BACKEND=$be RDMANY_TEST_AR_SAME_QPN=1 "$OUT/test_verbs" rv-peer-restart-arena
done
# A link's helper does the verbs layer's work for its own link's queue pairs only (verbs_front.c, pass_skips): two processes
# on two cables, a send far larger than a window each, queued, crosswise, nothing called while the helpers send
# (helper-own-link). With every pass made to take the other links' pairs (RDMANY_TEST_PASS_OTHER_LINKS: what a pass
# could do before) the scenario must fail, at its check of the rule itself: the suite's build counts the times a pass
# worked on another link's pair (verbs_front.c, rdmany_verbs_debug_pass_foreign), which must be 0; its FAIL line says "a link's
# helper worked on queue pairs of another link in its passes", whether or not the crosswise deadlock also formed (it
# forms only by chance: another pass may serve the link its own helper leaves).
for be in sim sim-lanes; do
  run "cable backend $be: a link's helper sends its own link's queued messages only" \
    env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" helper-own-link
done
run "a pass that sends another link's queued messages: helper-own-link must fail" \
  must_fail "a link's helper worked on queue pairs of another link in its passes" env RDMANY_TEST_BACKEND=sim RDMANY_TEST_PASS_OTHER_LINKS=1 "$OUT/test_verbs" helper-own-link
# The same with a glue's pass in every helper, as the provider's (rdmany_verbs_qp_settle until settled, rdmany_verbs_cq_pending on every
# queue, as for queues armed by programs asleep on a completion channel): in a pass the glue's calls leave another
# link's queue pairs to that link's helper and only try a lock (helper-own-link-glue); its must-fail fails at the same
# check (the deadlock alone did not form once in a verify: a glue's receive look on the other link served it)
for be in sim sim-lanes; do
  run "cable backend $be: a glue's pass leaves another link's queue pairs to that link's helper" \
    env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" helper-own-link-glue
done
run "a glue's pass that takes another link's queue pairs: helper-own-link-glue must fail" \
  must_fail "a link's helper worked on queue pairs of another link in its passes" env RDMANY_TEST_BACKEND=sim RDMANY_TEST_PASS_OTHER_LINKS=1 "$OUT/test_verbs" \
  helper-own-link-glue
# What had arrived whole is delivered before anything is flushed (docs, section 20): a peer's message in this end's
# memory, then its close or its death, then a send of this end before it polls; stage R2 on and off, with no policy
# and under error.
DR="drain-closed-send-first drain-killed-send-first drain-pingpong-end drain-never-up rv-srq-drain-lastwqe rv-drain-never-up-wimm-err"
# A peer's orderly leave on a plain stripe whose receiver copies units ahead of their turn while one lane lags: every
# message arrives in order and whole, none lost in the copy store at the goodbye (rv-ahead-orderly-leave; the goodbye
# travels in the sequence, so the store is empty when the departure is taken), under stage R1 and R2
for r2 in 0 1; do
  run "cable backend sim-lanes: an orderly leave with units in the copy store, stage R2 $r2" env RDMANY_TEST_BACKEND=sim-lanes \
    RDMANY_SIM_LAG=11:50000 RDMANY_LANES_AHEAD=256 RDMANY_LANES_POLL=8 RDMANY_LINK_R2=$r2 "$OUT/test_verbs" rv-ahead-orderly-leave
done
# A peer's death is told once to the policy (rdmany_link_lost_hook), however often its sender meets it (link-lost-once)
for be in sim sim-lanes sim-route; do
  run "cable backend $be: a peer's death told once" env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" link-lost-once
done
for be in sim sim-lanes; do
  for r2 in 0 1; do
    for pol in none error; do
      run "cable backend $be, stage R2 $r2, policy $pol: what had arrived is delivered before the flush" \
        env RDMANY_TEST_BACKEND=$be RDMANY_LINK_R2=$r2 RDMANY_TEST_ON_LINK_LOSS=$([ $pol = none ] || echo $pol) \
        "$OUT/test_verbs" $DR
    done
  done
done
run "cable backend: scenarios, its defaults" env RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" $LINK_EAGER
run "cable backend: scenarios, eager credits" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=2 "$OUT/test_verbs" $LINK_EAGER
run "cable backend: scenarios, small window" env RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 RDMANY_LINK_WINDOW_LOG2=22 "$OUT/test_verbs" order backpressure wrap $LINK_RESTART
run "cable backend: ping-pong, payload checked" perf_env "PERF_BACKEND=sim RDMANY_EAGER=0" lat -n 2000 -v -s 8,4096,16384,524288,1048576,8000000
run "cable backend: streaming" perf_env PERF_BACKEND=sim bw -n 4000 -s 4096,65536,1048576
# A pair killed with SIGTERM in the middle of a stream, twenty times at moments that vary: each process must be gone
# within 5 s, by its own signal (status 143) or by its peer's departure (status 1, its peer's close seen first). Each
# end is judged alone: both ends may see the other leave before their own signal is taken (seen on a Mac, 2026-12-02),
# and that is a prompt end too. Any other status (a crash, a hang ended here) fails. rdmany_perf used to call exit()
# from its signal handler: a quarter of such pairs then spun for ever in the library's walk at exit, on a lock the
# interrupted thread held.
# A process ended by a signal in the middle of its run keeps its device open: the library detaches at exit and frees
# nothing. Under AddressSanitizer (a build with -fsanitize=address) its leak check would count the open device's memory
# (the backend keeps its pointers in memory LeakSanitizer does not scan), so these processes run without it.
NOLEAKS="ASAN_OPTIONS=${ASAN_OPTIONS:-} detect_leaks=0"
perf_sigterm() {
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  bad=0
  for i in $(seq 1 20); do
    dir="$base/rdmany-sigterm-$$-$i"
    port=$(free_port)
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
      for st in "$rc" "$rs"; do
        case "$st" in
        143|1) ;;
        *) echo "run $i: exit statuses $rc / $rs (each must be 143, its signal, or 1, its peer gone)"; bad=1 ;;
        esac
      done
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
# open, a large store: nothing lands, each write is counted, the first is said under RDMANY_DEBUG. win-table: the
# same peer into pages of this end's table that no binding backed (a peer must not make this host back and lock the
# whole table): nothing lands, each write is counted. win-raw-table: with zero copy on, a raw store into a table page
# this end bound: dropped, and nothing below the bounce arena registered with the link. win-legit: two
# queue pairs, two sending threads, each message in two stores, receives in place in one region: every message whole,
# nothing dropped. On the simulated cable, the striped one and a routed link; with raw frames copied, with zero copy,
# and with every frame steered into place. With the rule off (RDMANY_TEST_WIN_KEEP_PEER=1, RDMANY_TEST_WIN_ANYWHERE=1:
# the receive-window checks off) the scenarios of a hostile peer must fail, each on a write that landed. Those switches, and the
# entry the hostile writer stores through (rdmany_debug_qp_store), exist only in test_verbs's own copy of the library
# (rdmany/engine/Makefile, RDMANY_TESTING): the library as built to be used names none of them (no_forging_names, above), and
# test_verbs_plain, which has no writer to be hostile with, skips those scenarios.
# rv-peer-restart-place-*: a receive of a binding whose peer's process was just replaced, offered before this end has
# looked (at a post; at a poll whose look is held), is placed for no process: the next process finds no credit of it
# and its write into that receive's place does not land; the receive completes flushed at the look. With
# RDMANY_TEST_PLACE_ANY_SESSION=1 (a receive placed and offered whatever the peer's session is now) both must fail,
# each on a write that landed.
RW="rv-peer-restart-place-post rv-peer-restart-place-poll"
WIN="win-session win-session-killed win-stray win-table win-raw-table win-legit $RW"
WIN_LANDED="a write landed where this end offered nothing"
for be in sim sim-lanes sim-route; do
  run "cable backend $be: what a peer may write" env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $WIN
  for s in win-session win-session-killed; do
    run "cable backend $be: what a peer may write, kept open past the peer's process: $s must fail" \
      must_fail "$WIN_LANDED" env RDMANY_TEST_WIN_KEEP_PEER=1 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $s
  done
  for s in win-stray win-table win-raw-table; do
    run "cable backend $be: what a peer may write, anywhere in a mapping: $s must fail" \
      must_fail "$WIN_LANDED" env RDMANY_TEST_WIN_ANYWHERE=1 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $s
  done
  for s in $RW; do
    run "cable backend $be: what a peer may write, a receive placed whatever the peer's session: $s must fail" \
      must_fail "$WIN_LANDED" env RDMANY_TEST_PLACE_ANY_SESSION=1 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $s
  done
done
run "cable backend: what a peer may write, raw frames copied" env RDMANY_TEST_BACKEND=sim RDMANY_LINK_ZC=4 "$OUT/test_verbs" $WIN
run "cable backend, zero copy: what a peer may write" env RDMANY_TEST_BACKEND=sim $ZC "$OUT/test_verbs" $WIN
run "cable backend, zero copy: what a peer may write, every frame steered" \
  env RDMANY_TEST_BACKEND=sim $ZC RDMANY_SIM_POSTED=0 RDMANY_LINK_ZC_MIN=8192 "$OUT/test_verbs" win-stray win-legit
run "striped link, raw operations: what a peer may write" env RDMANY_TEST_BACKEND=sim-lanes RDMANY_LINK_ZC=4 "$OUT/test_verbs" $WIN
run "cable backend: the library as built to be used skips the scenarios of a hostile writer, and keeps win-legit" \
  env RDMANY_TEST_WIN_KEEP_PEER=1 RDMANY_TEST_WIN_ANYWHERE=1 RDMANY_TEST_PLACE_ANY_SESSION=1 RDMANY_TEST_BACKEND=sim \
  "$OUT/test_verbs_plain" win-session win-stray win-table win-raw-table win-legit $RW
# nor one that sends datagrams toward a peer that takes none (RDMANY_TEST_UD_ANYWAY: ud-off-drop's sender): the send
# toward such a peer still fails there
run "cable backend: the library as built to be used sends no datagram toward a peer that takes none" \
  env RDMANY_TEST_UD_ANYWAY=1 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs_plain" ud-peer-without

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
  port=$(free_port)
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
  port=$(free_port)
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
# Every run has a time limit (a watchdog sends both ends SIGTERM): 300 s, a failure.
perf_lanes() {
  senv="$1"; cenv="$2"; check="$3"; mode="$4"; shift 4
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-lperf-$$"; rm -rf "$dir" "$dir.limit"
  port=$(free_port)
  limit=300
  env RDMANY_SIM="$dir:1" RDMANY_LANES_STATS=1 $senv "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  env RDMANY_SIM="$dir:2" RDMANY_LANES_STATS=1 $cenv "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1 > "$dir.client" 2>&1 &
  cpid=$!
  # (its sleep is ended with it, and it holds none of the suite's output: nothing waits for it afterwards)
  ( sleep "$limit" & sl=$!; trap 'kill $sl 2> /dev/null; exit 0' TERM; wait $sl
    : > "$dir.limit"; kill -TERM "$cpid" "$spid" 2> /dev/null ) > /dev/null 2>&1 &
  wd=$!
  wait "$cpid"; rc=$?
  wait "$spid" || rc=1
  kill "$wd" 2> /dev/null
  S="$dir.server"; C="$dir.client"
  if [ -f "$dir.limit" ]; then
    echo "stopped after ${limit} s"; rc=1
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
run "lanes by default: a peer at one lane (a plain link): nothing on the second lane" \
  perf_lanes "RDMANY_BACKEND=sim" "$TS" ck_nothing_on_11 lat -n 2000 -v -s 8,4096,51000,1048576
run "lanes by default: the second lane cannot be had at one end: one lane, with a line" \
  perf_lanes "$TS" "$TS RDMANY_SIM_REFUSE=11" ck_refused lat -n 2000 -v -s 8,4096,51000,1048576
run "lanes: three lanes, the middle one cannot be had at one end: the two others" \
  perf_lanes "$TS RDMANY_LANES=-,11,12" "$TS RDMANY_LANES=-,11,12 RDMANY_SIM_REFUSE=11" ck_refused_of3 \
  lat -n 2000 -v -s 8,4096,51000,1048576
run "lanes by default: a second lane that carries nothing from one end: never used that way" \
  perf_lanes "$TS RDMANY_SIM_MUTE=11" "$TS" ck_muted lat -n 2000 -v -s 8,4096,51000,1048576
run "lanes by default: a second lane silent for its first 300 ms: used once heard" \
  perf_lanes "$TS RDMANY_SIM_MUTE=11:300" "$TS" ck_late lat -n 20000 -v -s 51000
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
run "lanes: the last unit's lane polled twice per empty call (RDMANY_LANES_POLL=0): scenarios" env $ST RDMANY_LANES_POLL=0 RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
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
  port=$(free_port)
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

# Shared receive queues (docs, section 23). The srq-* scenarios run above under every host model of the write-window
# simulation (they are in the default list); here on the cable back ends (plain, striped, routed), with zero copy, a
# small window, one credit per queue pair and a wire delay; then a peer that leaves under both policies and both
# rules for its orderly close, a peer killed under the policy error; and the runs that must fail: the feature off at
# the receiver (RDMANY_SRQ=0), a shared queue flushed at a peer's close, a limit that never fires.
SRQ="srq-many-qps srq-many-qps-reliable srq-empty-rnr srq-empty-rnr-reliable srq-limit srq-last-wqe srq-peer-leaves srq-peer-sends-then-closes srq-peer-killed srq-len-error srq-refusals srq-fair srq-large srq-mixed srq-pingpong-end-reliable srq-prot-recv-noflag srq-prot-recv-dereg srq-prot-recv-dereg-alias"
SRQ_LEAVE="srq-peer-leaves srq-peer-sends-then-closes srq-pingpong-end-reliable srq-last-wqe"
SRQ_FAIL="srq-off-is-caught srq-flush-on-close-is-caught srq-no-limit-is-caught"
for be in sim sim-lanes sim-route; do
  run "shared receive queues, cable backend $be" env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $SRQ
done
run "shared receive queues, cable backend, zero copy" env RDMANY_TEST_BACKEND=sim $ZC "$OUT/test_verbs" $SRQ
run "shared receive queues, cable backend, small window" env RDMANY_TEST_BACKEND=sim RDMANY_LINK_WINDOW_LOG2=22 "$OUT/test_verbs" $SRQ
run "shared receive queues, one credit per queue pair" env RDMANY_SRQ_CREDITS=1 "$OUT/test_verbs" $SRQ
run "shared receive queues, cable backend, one credit per queue pair" env RDMANY_TEST_BACKEND=sim RDMANY_SRQ_CREDITS=1 "$OUT/test_verbs" $SRQ
run "shared receive queues, wire delay" env RDMANY_SIM_WIRE=2500:2500000000 "$OUT/test_verbs" $SRQ
for pol in abort error; do
  for q in 0 1; do
    run "shared receive queues: a peer that leaves, policy $pol, quiet rule $q" env RDMANY_TEST_ON_LINK_LOSS=$pol \
      RDMANY_QUIET_CLOSE=$q "$OUT/test_verbs" $SRQ_LEAVE
    run "shared receive queues, cable backend: a peer that leaves, policy $pol, quiet rule $q" env RDMANY_TEST_BACKEND=sim \
      RDMANY_TEST_ON_LINK_LOSS=$pol RDMANY_QUIET_CLOSE=$q "$OUT/test_verbs" $SRQ_LEAVE
  done
done
for be in sim sim; do
  run "shared receive queues, backend $be: a peer killed, policy error" env RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=error \
    "$OUT/test_verbs" srq-peer-killed
  run "shared receive queues, backend $be: the runs that must fail" env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $SRQ_FAIL
done
# the two switches of the runs that must fail exist only in test_verbs's own copy of the library (RDMANY_TESTING):
# test_verbs_plain, the library as built to be used, ignores them and the scenarios pass
run "shared receive queues: the library as built to be used has no switch that flushes a shared queue or silences its limit" \
  env RDMANY_TEST_SRQ_FLUSH_ON_CLOSE=1 RDMANY_TEST_SRQ_NO_LIMIT=1 "$OUT/test_verbs_plain" srq-peer-leaves srq-limit
# The extended queue pair (docs, section 27): its qpex-* scenarios run above under every host model of the write-window
# simulation; here on the cable back ends. Then the two that need the scenarios' own build of the library
# (RDMANY_TESTING, rdmany/engine/Makefile): a batch stopped part-way by an inline copy with no memory
# (RDMANY_TEST_INLINE_NOMEM_AT, set by the scenario), and the all-or-nothing switched off (RDMANY_TEST_QRDMANY_PARTIAL=1),
# which must fail. test_verbs_plain, on the library as built to be used, must ignore both switches: the faults scenario
# passes there with the first set, and a ping-pong with the second.
QPEX="qpex-pingpong qpex-pingpong-reliable qpex-faults qpex-onesided"
for be in sim sim-lanes sim-route; do
  run "extended queue pair, cable backend $be" env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $QPEX
done
for be in sim sim; do
  run "extended queue pair, backend $be: a batch stopped by an inline copy with no memory, and the run that must fail" \
    env RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" qpex-inline-nomem qpex-partial-is-caught
  run "extended queue pair, backend $be, the library as built to be used: the test switches do nothing" \
    env RDMANY_TEST_BACKEND=$be RDMANY_TEST_QRDMANY_PARTIAL=1 RDMANY_TEST_INLINE_NOMEM_AT=1 "$OUT/test_verbs_plain" \
    qpex-faults qpex-pingpong
done
# A link over unreliable connected queue pairs of an RDMA device that is not ours (src/tblink_uc.c; docs, "Apple's RDMA
# as a link"): Apple's own RDMA over Thunderbolt 5 on macOS. Here on the simulated device (src/ucdev_sim.c, back end
# tbucsim), whose defaults are the rules read on Apple's device: a send waits for a posted receive, a receive takes
# only a message of its own count of frames, 1,023 receive frames, queue pair numbers small, regular and used again,
# a queue pair given its peer by an address only. First the link alone (tests/test_uclink.c: frames in order and
# readable for the window, nothing before both ends are armed, one queue pair per restart of the other end, a sender
# that outruns its receiver, an address that does not resolve, a peer set to another link, a record left by a process
# that is gone, a lane held, a killed peer). Then the cable back end's scenarios over it, as on the simulated cable:
# base behaviour, eager credits, datagrams, one-sided operations, atomics, shared receive queues, the window's
# protections, the extended queue pair API, loopback, the closes under both policies and under none. Then the device's
# rules one at a time: a device that drops what finds no receive posted (the link must not lean on the device to hold
# a sender back: the back end's window alone keeps every frame), a device that takes a peer by number alone and any
# count of frames, and an IP interface that is down (the open must fail: such a device connects nothing). Last the
# two benchmarks with payload checks.
# the meeting by datagrams over the loopback address, on ports of this run's own (512 of them from a base chosen by
# this script's process id): two suites on one host do not meet each other's ends, nor fight over a port. The base
# is 20000 + (pid % 1) * 512, so that the highest port, 32287, stays below the ephemeral ports of Linux (32768 on) and
# of macOS (49152 on), which any program may hold for a moment (verdicts.sh's free_port, one TCP port, does not fit
# a window of 512 datagram ports)
if [ -x "$OUT/test_uclink" ]; then
UCUDP="RDMANY_UC_MEET=udp:=::1 RDMANY_UC_MEET_PORT=$((20000 + ($$ % 1) * 512))"
run "link over a device's queue pairs: the link alone" "$OUT/test_uclink"
run "link over a device's queue pairs: the link alone, the two ends meeting by datagrams" env $UCUDP "$OUT/test_uclink"
run "link over a device that takes one request a call: the link alone" env RDMANY_UCSIM_BATCH=0 "$OUT/test_uclink"
UC="RDMANY_TEST_BACKEND=tbucsim"
run "link over a device's queue pairs: scenarios, base behaviour" env $UC RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "link over a device's queue pairs: scenarios, eager credits" env $UC "$OUT/test_verbs" $LINK_EAGER
run "link over a device's queue pairs: datagrams" env $UC "$OUT/test_verbs" $UD
run "link over a device's queue pairs: one-sided operations, atomics" env $UC "$OUT/test_verbs" $OS $AT
run "link over a device's queue pairs: shared receive queues" env $UC "$OUT/test_verbs" $SRQ
run "link over a device's queue pairs: the window's protections, the extended API, loopback" env $UC "$OUT/test_verbs" $WIN $QPEX $LOOP
for pol in abort error; do
  run "link over a device's queue pairs: a queue pair failed for its peer's sake, policy $pol" env $UC RDMANY_EAGER=0 \
    RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $POLICY $CLOSES
  run "link over a device's queue pairs, quiet rule: a peer that closed in order, policy $pol" env $UC RDMANY_EAGER=0 \
    RDMANY_QUIET_CLOSE=1 RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $CLOSES
  run "link over a device's queue pairs, its defaults, quiet rule: after the peer destroyed its queue pair, policy $pol" \
    env $UC RDMANY_QUIET_CLOSE=1 RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $QPC
done
run "link over a device's queue pairs: a peer that closed in order, no policy" env $UC RDMANY_EAGER=0 "$OUT/test_verbs" $CLOSES
run "link over a device that drops what finds no receive posted: base behaviour" env $UC RDMANY_EAGER=0 RDMANY_UCSIM_HWFC=0 \
  "$OUT/test_verbs" $LINK_ALL
run "link over a device that drops what finds no receive posted: eager credits, one-sided operations" env $UC RDMANY_UCSIM_HWFC=0 \
  "$OUT/test_verbs" $LINK_EAGER $OS
run "link over a device that takes a peer by number alone and any count of frames" env $UC RDMANY_EAGER=0 RDMANY_UCSIM_GRH=0 \
  RDMANY_UCSIM_FRAMES=0 "$OUT/test_verbs" $LINK_ALL
run "link over a device that takes one request a call: base behaviour, one-sided operations" env $UC RDMANY_EAGER=0 \
  RDMANY_UCSIM_BATCH=0 "$OUT/test_verbs" $LINK_ALL $OS
# zero copy, sends only (the link registers caller regions with the device and hands their frames over in place;
# receives land in its own slots): with the device's flow control, and without it (raw data in pieces)
UCZC="RDMANY_LINK_ZC=7"
run "link over a device's queue pairs, zero copy: base behaviour, the window's protections" env $UC RDMANY_EAGER=0 $UCZC \
  "$OUT/test_verbs" $LINK_ALL $WIN
run "link over a device's queue pairs, zero copy: eager credits" env $UC RDMANY_EAGER=2 $UCZC "$OUT/test_verbs" $LINK_EAGER
run "link over a device that drops, zero copy in pieces: base behaviour, one-sided operations" env $UC RDMANY_EAGER=0 $UCZC \
  RDMANY_UCSIM_HWFC=0 "$OUT/test_verbs" $LINK_ALL $OS
run "link over a device's queue pairs, zero copy: ping-pong, payload checked" perf_env "PERF_BACKEND=tbucsim RDMANY_EAGER=0 $UCZC" \
  lat -n 2000 -v -s 8,4096,16384,40000,65536,524288,1048576,8000000
run "link over a device's queue pairs, zero copy: buffers off the page boundary" perf_env \
  "PERF_BACKEND=tbucsim RDMANY_EAGER=0 $UCZC RDMANY_PERF_SKEW=1234" lat -n 2000 -v -s 65536,1000000,8000000
run "link over a device that drops, zero copy in pieces: ping-pong and streaming" perf_env \
  "PERF_BACKEND=tbucsim $UCZC RDMANY_UCSIM_HWFC=0" lat -n 2000 -v -s 16384,65536,1048576,8000000
run "link over a device's queue pairs, zero copy: streaming" perf_env "PERF_BACKEND=tbucsim $UCZC" bw -n 4000 -s 4096,65536,1048576
# a peer stopped longer than the keep-alive's time-out, killed, and the restarts, as the cable back ends run them
# above ($KA): over this link by files, by datagrams, and with a slow helper
run "link over a device's queue pairs, keep-alive: a peer stopped longer than its time-out, killed, and the restarts" env $KA $UC \
  "$OUT/test_verbs" peer-stopped-silent peer-killed $LINK_RESTART
run "link over a device's queue pairs, keep-alive: the same, the two ends meeting by datagrams" env $KA $UC $UCUDP \
  "$OUT/test_verbs" peer-stopped-silent peer-killed $LINK_RESTART
run "link over a device's queue pairs: keep-alive with a slow helper" env $UC "$OUT/test_verbs" keepalive-slow-helper
# the meeting's key (RDMANY_UC_MEET_KEY, or the job's RDMANY_JOB_KEY): records signed and checked, by files and by
# datagrams; the scenario "keyed" of the link's own test (run above without one) holds what a key refuses
run "link over a device's queue pairs, the meeting keyed: the link alone" env RDMANY_UC_MEET_KEY=suite-key "$OUT/test_uclink"
run "link over a device's queue pairs, the meeting keyed: the link alone, by datagrams" env RDMANY_UC_MEET_KEY=suite-key \
  $UCUDP "$OUT/test_uclink"
run "link over a device's queue pairs, the meeting keyed with the job's key: base behaviour, restarts" env $UC RDMANY_EAGER=0 \
  RDMANY_JOB_KEY=suite-job "$OUT/test_verbs" $LINK_ALL
# the two ends of a cable with the same LID and the same queue pair numbers, as two Macs would show (each has a
# first port and a first queue pair; a Mac cabled to itself does not: its two ports differ): nothing of the link or
# above it may tell the ends apart by those numbers
run "link over a device whose two ends say the same LID and numbers: the link alone" env RDMANY_UCSIM_LID=1 "$OUT/test_uclink"
run "link over a device whose two ends say the same LID and numbers: the link alone, by datagrams" env RDMANY_UCSIM_LID=1 \
  $UCUDP "$OUT/test_uclink"
run "link over a device whose two ends say the same LID and numbers: base behaviour, one-sided operations" env $UC \
  RDMANY_EAGER=0 RDMANY_UCSIM_LID=1 "$OUT/test_verbs" $LINK_ALL $OS
run "link over a device whose two ends say the same LID and numbers: ping-pong, payload checked" perf_env \
  "PERF_BACKEND=tbucsim RDMANY_UCSIM_LID=1" lat -n 2000 -v -s 8,65536,1048576
# a device whose queue pairs use only the regions registered before them (Apple's): the link offers no zero copy, and
# with zero copy asked every store is copied as without it
run "link over a device that takes no region on the way: the link alone" env RDMANY_UCSIM_REGFIRST=1 "$OUT/test_uclink"
run "link over a device that takes no region on the way, zero copy asked: base behaviour" env $UC RDMANY_EAGER=0 $UCZC \
  RDMANY_UCSIM_REGFIRST=1 "$OUT/test_verbs" $LINK_ALL
run "link over a device that takes no region on the way, zero copy asked: ping-pong, payload checked" perf_env \
  "PERF_BACKEND=tbucsim RDMANY_EAGER=0 $UCZC RDMANY_UCSIM_REGFIRST=1" lat -n 2000 -v -s 8,65536,1048576,8000000
run "link over a device whose IP interface is down: the open must fail" \
  must_fail "open: Network is down" env $UC RDMANY_EAGER=0 RDMANY_UCSIM_IFDOWN=1 "$OUT/test_verbs" order
run "link over a device's queue pairs: ping-pong, payload checked" perf_env "PERF_BACKEND=tbucsim RDMANY_EAGER=0" lat -n 2000 -v \
  -s 8,4096,16384,524288,1048576,8000000
run "link over a device's queue pairs: ping-pong, its defaults" perf_env PERF_BACKEND=tbucsim lat -n 2000 -v -s 8,4096,65536,1048576
run "link over a device's queue pairs: streaming" perf_env PERF_BACKEND=tbucsim bw -n 4000 -s 4096,65536,1048576
run "link over a device that drops: streaming" perf_env "PERF_BACKEND=tbucsim RDMANY_UCSIM_HWFC=0" bw -n 4000 -s 4096,65536,1048576
fi
# Completion events (docs, section 14.9): the link helper naps RDMANY_LINK_EVENT_US while a queue is armed and for
# RDMANY_LINK_EVENT_HOLD_MS after, its period otherwise (no short nap when nothing is armed); on Linux an arm cuts a nap
# of the period short; a queue pair marked for it commits at each post; each with the run that must fail without it
# (events-arm-wakes-off-is-caught: the arm's wake taken away, RDMANY_TEST_NO_ARM_WAKE, the suite's build only).
# On the simulated cable and a routed link (a helper runs there).
EV_WAKE=""
[ "$(uname -s)" = Linux ] && EV_WAKE="events-arm-wakes events-arm-wakes-off-is-caught"
for be in sim sim-route; do
  run "completion events, cable backend $be: the helper while a queue is armed, commit at post" env RDMANY_TEST_BACKEND=$be \
    "$OUT/test_verbs" events-short-naps events-short-naps-off-is-caught events-hold-off-is-caught events-commit-at-post events-commit-at-post-late-peer events-commit-off-is-caught events-first-message-late-echo events-first-message-late-echo-off-is-caught $EV_WAKE
done
# the library as built to be used has no switch that takes the arm's wake away: events-arm-wakes passes there with it
[ "$(uname -s)" = Linux ] && run "completion events: the library as built to be used ignores RDMANY_TEST_NO_ARM_WAKE" \
  env RDMANY_TEST_BACKEND=sim RDMANY_LINK_EVENT_HOLD_MS=1 RDMANY_TEST_NO_ARM_WAKE=1 "$OUT/test_verbs_plain" events-arm-wakes
if [ -n "$WITNESS_FILE" ]; then
  echo "sanitizer witnesses: $(grep -c '^held' "$WITNESS_FILE") held, $(grep -c '^not held' "$WITNESS_FILE") did not hold" \
    "(witnesses only: the detectors' runs are the verdicts)"
  rm -f "$WITNESS_FILE"
fi
[ "$fail" = 0 ] && echo "ALL OK" || echo "FAILURES"
exit "$fail"
