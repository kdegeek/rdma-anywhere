#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-returning-client.sh <rows|mustfail> [runs] - the listener's retry (2026-12-02), through our verbs provider on a
# device (the module's software cable): a sink on DEV0; client A streams to it from DEV1 and is killed with SIGKILL
# 0.7 s in; client B sends 4 KiB from DEV1 at once. Through the provider the link sends a process's hello only at
# ready-to-receive, after the client published its queue pair's number, so the sink binds B's queue pair before its
# link has learnt of B's session; that binding dies when the hello comes (the peer restarted), and the engine (F3's
# fix) says so in the queue pair's completions. Rows: the sink binds the same queue pair again toward B's (one line,
# "bound again ... done") and B is served with nothing done on its side; run with the sink's link taking hellos only
# during its own calls too (RDMANY_TB_HELPER_US=0), and without. Must-fail (FI_RDMANY_TEST_NO_LISTEN_RETRY=1 at the
# sink): B's send fails and the sink never gets it.
# Rows also hold the retry's corners, each once per run (testing switches at the sink):
#   again-fails   FI_RDMANY_TEST_REBIND_WRONG_QPN=1: the binding again goes toward a number no peer hands out and
#                 fails; the connection then fails with no second retry (exactly one "bound again" line), B's send
#                 fails, and a fresh client C is served after.
#   close-during  FI_RDMANY_TEST_REBIND_DELAY_MS=3000, the sink's life 4 s: the sink closes its endpoint while the
#                 set-up thread waits to bind again; it closes and exits (status 3, "sink: closed"), no report.
#   first-error   FI_RDMANY_TEST_FIRST_RX_ERROR=1, no client killed: a fresh client's first message is read as a
#                 failed completion (a local length error, not a flush): the sink does not bind again (no "bound
#                 again" line) and fails the connection. Binding a queue pair that carried a message again loses
#                 what its peer sends after (2026-12-02, before the flush-only rule: the client's second send
#                 completed and never arrived).
# Environment: LIBFABRIC_LIB, PLUGIN_DIR (a testing build; an ASan one preloads ASAN_LIB), RDMAV_DRIVERS (the static
# set's provider, F3's fix or later), PEER (fi_setup_peer), DEV0, DEV1 (rdmanys0, rdmanys1), PORT (9530), LOGDIR,
# ASAN_LIB. Needs an unlimited locked-memory limit (ulimit -l unlimited).
set -u
mode=${1:-rows}; N=${2:-5}
case $mode in rows|mustfail) ;; *) echo "run-returning-client.sh: rows or mustfail" >&2; exit 2 ;; esac
: "${LIBFABRIC_LIB:?}" "${PLUGIN_DIR:?}" "${RDMAV_DRIVERS:?}" "${PEER:?}"
DEV0=${DEV0:-rdmanys0} DEV1=${DEV1:-rdmanys1} PORT=${PORT:-9530} LOGDIR=${LOGDIR:-/tmp/rdfi-returning-client}
mkdir -p "$LOGDIR"
export LD_LIBRARY_PATH=$LIBFABRIC_LIB FI_PROVIDER_PATH=$PLUGIN_DIR FI_PROVIDER=rdmany RDMAV_DRIVERS
export FI_RDMANY_ADDR=127.0.0.1 FI_LOG_LEVEL=warn FI_LOG_PROV=rdmany
case $PLUGIN_DIR in *asan*) export LD_PRELOAD=${ASAN_LIB:?} ASAN_OPTIONS=detect_leaks=0:exitcode=86 ;; esac
[ "$(ulimit -l)" = unlimited ] || { echo "ulimit -l is $(ulimit -l): unlimited needed"; exit 2; }
pass=0; fail=0
one() {	# name runs server-words...
	local name=$1 n=$2 r o sp ap t0 b s secs rep lines v
	shift 2
	for ((r = 0; r < n; r++)); do
		o=$LOGDIR/$name-$r; mkdir -p "$o"
		env "$@" FI_RDMANY_DEVICES=$DEV0 timeout 120 "$PEER" sink $PORT 30 > "$o/sink.txt" 2>&1 &
		sp=$!; sleep 1
		FI_RDMANY_DEVICES=$DEV1 "$PEER" stream 127.0.0.1 $PORT 1000000 > "$o/A.txt" 2>&1 &
		ap=$!; sleep 0.7; kill -KILL $ap; wait $ap 2>/dev/null
		t0=$(date +%s.%N)
		FI_RDMANY_DEVICES=$DEV1 timeout 60 "$PEER" send 127.0.0.1 $PORT 4096 > "$o/B.txt" 2>&1; b=$?
		secs=$(echo "$(date +%s.%N) - $t0" | bc | cut -c1-5)
		wait $sp; s=$?
		rep=$(cat "$o"/*.txt | grep -c 'ERROR: AddressSanitizer')
		lines=$(grep -c 'bound again toward the peer.s queue pair [0-9]*: done' "$o/sink.txt")
		v=1
		if [ $mode = rows ]; then
			[ $b = 0 ] && [ $s = 0 ] && [ "$lines" = 1 ] && [ "$rep" = 0 ] && v=0
		else
			[ $b != 0 ] && [ $s != 0 ] && [ "$lines" = 0 ] && [ "$rep" = 0 ] && v=0
		fi
		if [ $v = 0 ]; then pass=$((pass + 1)); echo "PASS  $name run $r: B $b after ${secs}s, sink $s, bound again $lines, sanitizer $rep"
		else fail=$((fail + 1)); echo "FAIL  $name run $r: B $b after ${secs}s, sink $s, bound again $lines, sanitizer $rep ($o)"; fi
		sleep 2
	done
}
corner() {	# name: the retry's corners, one run each
	local name=$1 o=$LOGDIR/$1 sp ap b c s rep lines v=1 what
	mkdir -p "$o"
	case $name in
	again-fails)
		env RDMANY_TB_HELPER_US=0 FI_RDMANY_TEST_REBIND_WRONG_QPN=1 FI_RDMANY_DEVICES=$DEV0 timeout 120 "$PEER" sink $PORT 30 > "$o/sink.txt" 2>&1 &
		sp=$!; sleep 1
		FI_RDMANY_DEVICES=$DEV1 "$PEER" stream 127.0.0.1 $PORT 1000000 > "$o/A.txt" 2>&1 &
		ap=$!; sleep 0.7; kill -KILL $ap; wait $ap 2>/dev/null
		FI_RDMANY_DEVICES=$DEV1 timeout 60 "$PEER" send 127.0.0.1 $PORT 4096 > "$o/B.txt" 2>&1; b=$?
		sleep 1
		FI_RDMANY_DEVICES=$DEV1 timeout 60 "$PEER" send 127.0.0.1 $PORT 4096 > "$o/C.txt" 2>&1; c=$?
		wait $sp; s=$?
		lines=$(grep -c 'bound again toward' "$o/sink.txt")
		[ $b != 0 ] && [ $c = 0 ] && [ $s = 0 ] && [ "$lines" = 1 ] && v=0
		what="B $b, C $c, sink $s, bound again $lines: $(grep -m1 -o 'bound again toward[^:]*: .*' "$o/sink.txt")" ;;
	close-during)
		env RDMANY_TB_HELPER_US=0 FI_RDMANY_TEST_REBIND_DELAY_MS=3000 FI_RDMANY_DEVICES=$DEV0 timeout 30 "$PEER" sink $PORT 4 > "$o/sink.txt" 2>&1 &
		sp=$!; sleep 1
		FI_RDMANY_DEVICES=$DEV1 "$PEER" stream 127.0.0.1 $PORT 1000000 > "$o/A.txt" 2>&1 &
		ap=$!; sleep 0.7; kill -KILL $ap; wait $ap 2>/dev/null
		FI_RDMANY_DEVICES=$DEV1 timeout 20 "$PEER" send 127.0.0.1 $PORT 4096 > "$o/B.txt" 2>&1; b=$?
		wait $sp; s=$?
		lines=$(grep -c 'bound again toward' "$o/sink.txt")
		[ $s = 3 ] && grep -q '^sink: closed' "$o/sink.txt" && v=0
		what="sink $s ($(grep -c '^sink: closed' "$o/sink.txt") closed line), B $b, bound again $lines" ;;
	first-error)
		env FI_RDMANY_TEST_FIRST_RX_ERROR=1 FI_RDMANY_DEVICES=$DEV0 timeout 60 "$PEER" sink $PORT 20 > "$o/sink.txt" 2>&1 &
		sp=$!; sleep 1
		FI_RDMANY_DEVICES=$DEV1 timeout 30 "$PEER" send 127.0.0.1 $PORT 4096 4096 > "$o/B.txt" 2>&1; b=$?
		wait $sp; s=$?
		lines=$(grep -c 'bound again toward' "$o/sink.txt")
		[ "$lines" = 0 ] && grep -q 'receive completion with status local length error' "$o/sink.txt" && v=0
		what="B $b, sink $s, bound again $lines, $(grep -c 'receive completion with status local length error' "$o/sink.txt") failed-receive line(s)" ;;
	esac
	rep=$(cat "$o"/*.txt | grep -c 'ERROR: AddressSanitizer')
	[ "$rep" = 0 ] || v=1
	if [ $v = 0 ]; then pass=$((pass + 1)); echo "PASS  $name: $what, sanitizer $rep"
	else fail=$((fail + 1)); echo "FAIL  $name: $what, sanitizer $rep ($o)"; fi
	sleep 2
}
if [ $mode = rows ]; then
	one late-hello "$N" RDMANY_TB_HELPER_US=0
	one plain-order "$N"
	corner again-fails
	corner close-during
	corner first-error
else
	one no-retry "$N" RDMANY_TB_HELPER_US=0 FI_RDMANY_TEST_NO_LISTEN_RETRY=1
fi
echo "passed $pass, failed $fail ($LOGDIR)"
[ $fail = 0 ] && { echo "SERIES PASS"; exit 0; }
echo "SERIES FAIL"; exit 1
