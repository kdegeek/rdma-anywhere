#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-setup-rows.sh <rows|mustfail-a> - the set-up listener and the send path against a peer that does not play by
# the rules, on the engine's simulated cable (no device; ports 1 and 2, RDMANY_SIM_GROUP=1,2: a set-up's ends are 1
# or 2), every process of this provider under the address sanitizer (PLUGIN_DIR an ASan build: make CFLAGS="-O1 -g
# -fsanitize=address -fno-omit-frame-pointer"; ASAN_LIB preloaded). Since the cable proof the forger is
# tests/proof_forger.py (set-up version 4: CHALLENGE, HELLO, SPROOF, REQUEST, REP); the rows on a request's fields hold
# the simulated cable's key ("rdmany-sim:0"), so that their request passes the proof and reaches the field checks
# (run-proof-rows.sh has the rows without the key).
#
#   rows        each row must pass:
#     req-*     a forged request to a server (fi_rdm -B $PORT), in a whole version 4 exchange under the key: buffer
#               size 0, 16, 31, 32, 33; a truncated REQUEST, an oversized one, a REQUEST of random bytes, a reply where
#               a REQUEST is due, queue pair number 0, 99 GIDs, an unterminated device name, a name that is not IPv4;
#               and, in place of a HELLO, random bytes and a message of set-up version 1, 2 or 3 (refused with the
#               version line). The server refuses it with one line ("incoming set-up refused"), then serves a good
#               client (fi_rdm -P $PORT): both exit 0, and no sanitizer report.
#     rep-16    a server of this provider that announces buffer size 16 in its reply (a testing build's
#               FI_RDMANY_TEST_ANNOUNCE_BUF_SIZE), and a client that sends it 8 MiB (fi_setup_peer send): the
#               client refuses the reply ("malformed reply"), the send fails, no sanitizer report.
#     rep-16-noset, rep-32-noset   the same with the set-up check removed (FI_RDMANY_TEST_NO_SETUP_CHECK=1, a testing
#               build): the send path's own guard refuses ("no room for a payload": FI_EPROTO), no sanitizer report.
#               32 is the case whose room is exactly 0 (the old loop posted empty segments for ever).
#     hold-silent, hold-half, hold-trickle, hold-hello   a client that connects and sends nothing, half a HELLO, a
#               HELLO one byte every 80 ms (47 of its 48 bytes would take about 3.8 s), or a whole HELLO under the key
#               and then nothing (the listener's proof read), and holds its socket: the server drops it 2 s after
#               accept (no whole REQUEST by then, RDFI_CM_PROOF_MS) with one line ("no whole request within 2 s"),
#               then serves a good client.
#     busy-port a server whose listening port another process holds: it fails to open, status below 128, no report.
#     open-close an endpoint opened and closed without its enable (fi_setup_peer open-close): status 0, no report.
#     rep-16-noroom the same with the room guard removed (FI_RDMANY_TEST_NO_ROOM_GUARD=1): the set-up check refuses.
#   mustfail-a  rep-16 and rep-32 (announced 16 and 32) with both guards removed (FI_RDMANY_TEST_NO_SETUP_CHECK=1 FI_RDMANY_TEST_NO_ROOM_GUARD=1,
#               a testing ASan build): the buffer size taken as before 2026-12-01. It must fail: with 16 the sanitizer's
#               "heap-buffer-overflow" in the client, with 32 a send that never completes (empty segments posted for
#               ever).
#
# Environment: FABTESTS (the fabtests' bin), LIBFABRIC_LIB, PLUGIN_DIR, TESTING_PLUGIN_DIR (an ASan build with
# TESTING=1, for the rows and the run with the switches), ENGINE_LIB (the engine's own verbs front,
# librdmany-engine.so), ASAN_LIB (gcc -print-file-name=libasan.so), PEER (fi_setup_peer, built from fi_setup_peer.c against
# LIBFABRIC_LIB), PORT (two ports from it, default 9460), PYTHON (python3), LOGDIR (/tmp/rdfi-setup-rows), SIM_TMP
# (/dev/shm). proof_forger.py beside this script.
set -u
mode=${1:-rows}
case $mode in rows|mustfail-a) ;; *) echo "run-setup-rows.sh: rows or mustfail-a" >&2; exit 2 ;; esac
: "${FABTESTS:?}" "${LIBFABRIC_LIB:?}" "${PLUGIN_DIR:?}" "${TESTING_PLUGIN_DIR:?}" "${ENGINE_LIB:?}" "${ASAN_LIB:?}" "${PEER:?}"
PORT=${PORT:-9460} PYTHON=${PYTHON:-python3} LOGDIR=${LOGDIR:-/tmp/rdfi-setup-rows} SIM_TMP=${SIM_TMP:-/dev/shm}
mkdir -p "$LOGDIR"
P2=$((PORT + 1))
COMMON="LD_LIBRARY_PATH=$LIBFABRIC_LIB FI_PROVIDER_PATH=$PLUGIN_DIR FI_PROVIDER=rdmany FI_RDMANY_VERBS_LIB=$ENGINE_LIB"
COMMON="$COMMON RDMANY_DESIGNATED=127.0.0.1 FI_RDMANY_ADDR=127.0.0.1 LD_PRELOAD=$ASAN_LIB FI_LOG_LEVEL=warn FI_LOG_PROV=rdmany"
COMMON="$COMMON ASAN_OPTIONS=detect_leaks=0:exitcode=86 RDMANY_SIM_GROUP=1,2"
FORGER="$PYTHON -I $(cd "$(dirname "$0")" && pwd)/proof_forger.py" KEY=rdmany-sim:0
ASAN='AddressSanitizer'
pass=0; fail=0

# a client that connects and holds its socket: nothing at all, half a REQ, a REQ trickled, or a whole REQ and then no
# PROOF; the server must drop it 2 s after accept with one line, and then serve a good client
hold_row() {	# name forger-mode
	local name=$1 mode=$2 o=$LOGDIR/$1 d=$SIM_TMP/rdfi-rows-$$-$1 src crc
	rm -rf "$o" "$d"; mkdir -p "$o" "$d"
	env $COMMON RDMANY_SIM="$d:1" timeout 60 "$FABTESTS/fi_rdm" -p rdmany -B "$PORT" > "$o/server.txt" 2>&1 &
	local sp=$!
	sleep 1
	$FORGER hold "$PORT" "$mode" 6 --key $KEY > "$o/holder.txt" 2>&1 &
	local hp=$!
	local t0=$(date +%s.%N)
	until grep -q 'no whole request within' "$o/server.txt" || [ "$(echo "$(date +%s.%N) - $t0 >= 10" | bc)" = 1 ]; do sleep 0.1; done
	local dt=$(echo "$(date +%s.%N) - $t0" | bc | cut -c1-4)
	env $COMMON RDMANY_SIM="$d:2" timeout 30 "$FABTESTS/fi_rdm" -p rdmany -P "$PORT" 127.0.0.1 > "$o/client.txt" 2>&1
	crc=$?
	wait $sp; src=$?
	kill $hp 2>/dev/null; wait $hp 2>/dev/null
	rm -rf "$d"
	local lines=$(grep -c 'no whole request within 2 s' "$o/server.txt") reports=$(cat "$o"/*.txt | grep -c "$ASAN") v=1
	[ $src = 0 ] && [ $crc = 0 ] && [ "$lines" = 1 ] && [ "$(echo "$dt <= 4" | bc)" = 1 ] && [ "$reports" = 0 ] && v=0
	row "$name" $v "dropped after about ${dt}s ($(cat "$o/holder.txt")); server $src, client $crc, sanitizer reports $reports: $(grep -m1 'no whole request within' "$o/server.txt" | cut -c1-160)"
}

row() {	# name verdict(0 pass) detail
	if [ "$2" = 0 ]; then pass=$((pass + 1)); echo "PASS  $1: $3"; else fail=$((fail + 1)); echo "FAIL  $1: $3"; fi
}

req_row() {	# kind
	local k=$1 o=$LOGDIR/req-$1 d=$SIM_TMP/rdfi-rows-$$-$1 src crc
	rm -rf "$o" "$d"; mkdir -p "$o" "$d"
	env $COMMON RDMANY_SIM="$d:1" timeout 40 "$FABTESTS/fi_rdm" -p rdmany -B "$PORT" > "$o/server.txt" 2>&1 &
	local sp=$!
	sleep 1
	case $k in
	random|v1|v2|v3) $FORGER hello "$PORT" "$k" > "$o/forger.txt" 2>&1 ;;
	*) $FORGER exchange "$PORT" "$k" --key $KEY > "$o/forger.txt" 2>&1 ;;
	esac
	sleep 0.5
	env $COMMON RDMANY_SIM="$d:2" timeout 30 "$FABTESTS/fi_rdm" -p rdmany -P "$PORT" 127.0.0.1 > "$o/client.txt" 2>&1
	crc=$?
	wait $sp; src=$?
	rm -rf "$d"
	local lines=$(grep -c 'incoming set-up refused' "$o/server.txt")
	local reports=$(cat "$o"/*.txt | grep -c "$ASAN")
	local v=1
	[ $src = 0 ] && [ $crc = 0 ] && [ "$lines" -ge 1 ] && grep -q -E 'reply of 0 bytes|after the hello: 0 bytes' "$o/forger.txt" && \
		[ "$reports" = 0 ] && v=0
	row "req-$k" $v "server $src, client $crc, refusal lines $lines, sanitizer reports $reports: $(grep -m1 'incoming set-up refused' "$o/server.txt" | cut -c1-160)"
}

rep_row() {	# name announced-size client-env expect(refused|overflow|spin)
	# a real server of this provider (fi_rdm, a testing build) that announces a small buffer size in its reply
	# (FI_RDMANY_TEST_ANNOUNCE_BUF_SIZE), and a client (fi_setup_peer) that sends it 8 MiB: more than its 64 send buffers
	# of 64 KiB (4 MiB, one allocation), so that a copy that overruns one buffer leaves the allocation, where the
	# sanitizer sees it
	local name=$1 n=$2 extra=$3 expect=$4 o=$LOGDIR/$1 d=$SIM_TMP/rdfi-rows-$$-$1 rc
	rm -rf "$o" "$d"; mkdir -p "$o" "$d"
	env $COMMON FI_PROVIDER_PATH="$TESTING_PLUGIN_DIR" FI_RDMANY_TEST_ANNOUNCE_BUF_SIZE="$n" RDMANY_SIM="$d:1" \
		timeout 30 "$FABTESTS/fi_rdm" -p rdmany -B "$P2" > "$o/server.txt" 2>&1 &
	local sp=$!
	sleep 1
	env $COMMON $extra RDMANY_SIM="$d:2" timeout 40 "$PEER" send 127.0.0.1 "$P2" 8388608 > "$o/client.txt" 2>&1
	rc=$?
	kill $sp 2>/dev/null; wait $sp 2>/dev/null
	rm -rf "$d"
	local reports=$(grep -c "$ASAN" "$o/client.txt") overflow=$(grep -c 'heap-buffer-overflow' "$o/client.txt") v=1
	case $expect in
	refused) [ $rc = 1 ] && [ "$reports" = 0 ] && v=0 ;;
	overflow) [ "$overflow" -ge 1 ] && v=0 ;;
	spin) [ $rc = 2 ] && grep -q 'nothing within 15 s' "$o/client.txt" && [ "$reports" = 0 ] && v=0 ;;
	esac
	row "$name" $v "client $rc, sanitizer reports $reports ($overflow heap-buffer-overflow): $(grep -m1 -E 'malformed reply|no room for a payload|ERROR: AddressSanitizer|send:' "$o/client.txt" | cut -c1-170)"
}

if [ "$mode" = rows ]; then
	for k in buf0 buf16 buf31 buf32 buf33 truncated oversized randomreq random v1 v2 v3 wrongtype qpn0 ngids99 devnoend notipv4; do
		req_row $k
	done
	hold_row hold-silent silent
	hold_row hold-half half
	hold_row hold-trickle trickle
	hold_row hold-hello hello
	rep_row rep-16 16 "" refused
	rep_row rep-16-noset 16 "FI_PROVIDER_PATH=$TESTING_PLUGIN_DIR FI_RDMANY_TEST_NO_SETUP_CHECK=1 FI_LOG_LEVEL=warn" refused
	rep_row rep-32-noset 32 "FI_PROVIDER_PATH=$TESTING_PLUGIN_DIR FI_RDMANY_TEST_NO_SETUP_CHECK=1 FI_LOG_LEVEL=warn" refused
	rep_row rep-16-noroom 16 "FI_PROVIDER_PATH=$TESTING_PLUGIN_DIR FI_RDMANY_TEST_NO_ROOM_GUARD=1" refused
	# a server whose listening port is held
	o=$LOGDIR/busy-port; d=$SIM_TMP/rdfi-rows-$$-busy; rm -rf "$o" "$d"; mkdir -p "$o" "$d"
	"$PYTHON" -I -c '
import socket, sys, time
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", int(sys.argv[1]))); s.listen(1); time.sleep(8)' "$PORT" &
	hp=$!
	sleep 0.5
	env $COMMON RDMANY_SIM="$d:1" timeout 20 "$FABTESTS/fi_rdm" -p rdmany -B "$PORT" > "$o/server.txt" 2>&1
	rc=$?
	kill $hp 2>/dev/null; wait $hp 2>/dev/null; rm -rf "$d"
	reports=$(grep -c "$ASAN" "$o/server.txt")
	v=1; [ $rc -gt 0 ] && [ $rc -lt 128 ] && [ "$reports" = 0 ] && v=0
	row busy-port $v "server $rc, sanitizer reports $reports"
	# an endpoint opened and closed without its enable
	o=$LOGDIR/open-close; d=$SIM_TMP/rdfi-rows-$$-oc; rm -rf "$o" "$d"; mkdir -p "$o" "$d"
	env $COMMON RDMANY_SIM="$d:1" timeout 20 "$PEER" open-close > "$o/out.txt" 2>&1
	rc=$?; rm -rf "$d"
	reports=$(grep -c "$ASAN" "$o/out.txt")
	v=1; [ $rc = 0 ] && [ "$reports" = 0 ] && grep -q 'open-close: ok' "$o/out.txt" && v=0
	row open-close $v "status $rc, sanitizer reports $reports"
	echo "passed $pass, failed $fail ($LOGDIR)"
	[ $fail = 0 ] && { echo "SERIES PASS"; exit 0; }
	echo "SERIES FAIL"; exit 1
fi

# mustfail-a: the old clamp, both guards removed: buffer size 16 overruns a send buffer, 32 spins
rep_row mustfail-a-16 16 "FI_PROVIDER_PATH=$TESTING_PLUGIN_DIR FI_RDMANY_TEST_NO_SETUP_CHECK=1 FI_RDMANY_TEST_NO_ROOM_GUARD=1" overflow
rep_row mustfail-a-32 32 "FI_PROVIDER_PATH=$TESTING_PLUGIN_DIR FI_RDMANY_TEST_NO_SETUP_CHECK=1 FI_RDMANY_TEST_NO_ROOM_GUARD=1" spin
if [ $pass = 2 ]; then
	echo "MUST-FAIL PASS: with both guards removed, a forged reply with buffer size 16 overran a send buffer (the sanitizer's heap-buffer-overflow), and one with 32 never completed its send"
	exit 0
fi
echo "MUST-FAIL FAIL: expected a heap-buffer-overflow at 16 and a send that never completes at 32"
exit 1
