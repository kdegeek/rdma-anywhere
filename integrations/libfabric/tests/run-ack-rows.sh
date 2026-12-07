#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-ack-rows.sh <rows|mustfail> - D4 and the middle option (the reviewer's round 23): an acknowledgement completes an
# operation only of its own connection; two connections are one peer's only with one identifier and one name; a
# set-up message's name is held to the address it comes from; a set-up is dialled from the endpoint's own address. On
# the engine's simulated cable (ports 1 and 2), every process of the provider a testing build under the address
# sanitizer.
#
#   ack-forged    Y (fi_two_ends serve2 P1 P2 6000) has two endpoints and posts no receive for 6 s; its endpoint on
#                 P2 forges acknowledgements (FI_RDMANY_TEST_FORGE_ACKS=P2) on the connection X opens to it. X
#                 (fi_two_ends ackpair P1 P2) sends 4 KiB to P1 with FI_MATCH_COMPLETE, then 64 B to P2. Pass: X's
#                 first send completes only once Y's P1 endpoint has matched it (3 s or more), and X says it dropped
#                 an acknowledgement for an operation of another connection. Must-fail (FI_RDMANY_TEST_ACK_ANY_CONN=1
#                 at X): the forged acknowledgement completes it within 2 s.
#   twin-names    a process with two endpoints, X and A, that claim one identifier (FI_RDMANY_TEST_EP_ID) under two
#                 names, each sends to S (fi_two_ends echo2, its log at FI_LOG_LEVEL=info), which answers "for X" to
#                 X's name and "for A" to A's. Pass: each receives its own, and S never takes the two for one peer
#                 (no "two connections to one peer" line). Must-fail (FI_RDMANY_TEST_DEDUP_ID_ONLY=1 at S): S takes
#                 them for one peer (the line appears). The must-fail shows the merge itself: in this program's order
#                 the answers still reach their endpoints, because S looks each address up after the merge.
#   req-name      a request that names 10.0.0.1 but comes from 127.0.0.1 (forged by tests/proof_forger.py in a whole
#                 version 3 exchange under the simulated cable's key, so that it passes the proof and meets the name
#                 check, otherwise valid): refused before any queue pair ("it names 10.0.0.1 but comes from
#                 127.0.0.1"), no reply; a good client is served after. Must-fail (FI_RDMANY_TEST_NO_PEER_CHECK=1 at
#                 the server): the request is answered. (Without the key it is refused at the proof already:
#                 run-proof-rows.sh, name-claim.)
#   rep-name      a server whose messages name 10.0.0.1 (FI_RDMANY_TEST_ANNOUNCE_ADDR): the client refuses its reply
#                 ("reply refused: it names 10.0.0.1 but comes from 127.0.0.1") and its send fails. Must-fail
#                 (FI_RDMANY_TEST_NO_PEER_CHECK=1 at the client): the send completes.
#   two-addrs     a client whose endpoint's address is 127.0.0.2 (FI_RDMANY_ADDR) toward a server on 127.0.0.1: the
#                 route's own source would be 127.0.0.1, the address the request names is 127.0.0.2; the set-up is
#                 dialled from 127.0.0.2 and served. Must-fail (FI_RDMANY_TEST_NO_SRC_BIND=1 at the client): the
#                 server refuses it ("it names 127.0.0.2 but comes from 127.0.0.1").
#   switches      the plain and plain-ASan builds name none of the FI_RDMANY_TEST_ switches (strings in
#                 librdmany-fi.so), the testing build names them (PLAIN_PLUGIN_DIR, ASAN_PLUGIN_DIR; rows only).
#
# Environment: LIBFABRIC_LIB, TESTING_PLUGIN_DIR (ASan, TESTING=1), ENGINE_LIB, ASAN_LIB, PEER (fi_setup_peer), TWO
# (fi_two_ends), PORT (default 9520; uses PORT to PORT+3), LOGDIR (/tmp/rdfi-ack-rows), SIM_TMP (/dev/shm), PYTHON.
set -u
mode=${1:-rows}
case $mode in rows|mustfail) ;; *) echo "run-ack-rows.sh: rows or mustfail" >&2; exit 2 ;; esac
: "${LIBFABRIC_LIB:?}" "${TESTING_PLUGIN_DIR:?}" "${ENGINE_LIB:?}" "${ASAN_LIB:?}" "${PEER:?}" "${TWO:?}"
PORT=${PORT:-9520} LOGDIR=${LOGDIR:-/tmp/rdfi-ack-rows} SIM_TMP=${SIM_TMP:-/dev/shm} PYTHON=${PYTHON:-python3}
mkdir -p "$LOGDIR"
COMMON="LD_LIBRARY_PATH=$LIBFABRIC_LIB FI_PROVIDER_PATH=$TESTING_PLUGIN_DIR FI_PROVIDER=rdmany FI_RDMANY_VERBS_LIB=$ENGINE_LIB"
COMMON="$COMMON RDMANY_DESIGNATED=127.0.0.1 LD_PRELOAD=$ASAN_LIB FI_LOG_LEVEL=warn FI_LOG_PROV=rdmany"
COMMON="$COMMON ASAN_OPTIONS=detect_leaks=0:exitcode=86 RDMANY_SIM_GROUP=1,2"
FORGER="$PYTHON -I $(cd "$(dirname "$0")" && pwd)/proof_forger.py"
P1=$PORT P2=$((PORT + 1)) P3=$((PORT + 2))
pass=0; fail=0
M() { [ $mode = mustfail ] && echo "$1"; }	# a must-fail's switch, in mustfail mode only
row() {	# name verdict(0 = the row's pass) detail
	if [ $mode = rows ]; then
		if [ "$2" = 0 ]; then pass=$((pass + 1)); echo "PASS  $1: $3"; else fail=$((fail + 1)); echo "FAIL  $1: $3"; fi
	else	# a must-fail passes when the row fails
		if [ "$2" != 0 ]; then pass=$((pass + 1)); echo "PASS  must-fail $1: the row failed as it must: $3"
		else fail=$((fail + 1)); echo "FAIL  must-fail $1: the row passed with its check removed: $3"; fi
	fi
}
reports() { cat "$@" 2>/dev/null | grep -c 'ERROR: AddressSanitizer'; }
fresh() { local d=$SIM_TMP/rdfi-ack-$$-$1; rm -rf "$d" "$LOGDIR/$1"; mkdir -p "$d" "$LOGDIR/$1"; echo "$d"; }

# ack-forged
d=$(fresh ack-forged); o=$LOGDIR/ack-forged
env $COMMON FI_RDMANY_ADDR=127.0.0.1 FI_RDMANY_TEST_FORGE_ACKS=$P2 RDMANY_SIM="$d:1" timeout 60 "$TWO" serve2 $P1 $P2 6000 > "$o/Y.txt" 2>&1 &
yp=$!; sleep 1
env $COMMON FI_RDMANY_ADDR=127.0.0.1 $(M FI_RDMANY_TEST_ACK_ANY_CONN=1) RDMANY_SIM="$d:2" timeout 60 "$TWO" ackpair $P1 $P2 > "$o/X.txt" 2>&1
wait $yp; rm -rf "$d"
ms=$(sed -n 's/^send 1: completed after \([0-9]*\) ms.*/\1/p' "$o/X.txt" | head -1)
drops=$(grep -c 'an acknowledgement for an operation of another connection, dropped' "$o/X.txt")
r=$(reports "$o"/*.txt); v=1
[ -n "$ms" ] && [ "$ms" -ge 3000 ] && [ "$drops" -ge 1 ] && [ "$r" = 0 ] && v=0
row ack-forged $v "send 1 after ${ms:-?} ms, $drops dropped acknowledgement(s), sanitizer $r; $(grep 'receive on' "$o/Y.txt" | tr '\n' ' ')"

# twin-names
d=$(fresh twin-names); o=$LOGDIR/twin-names
env $COMMON FI_LOG_LEVEL=info FI_RDMANY_ADDR=127.0.0.1 $(M FI_RDMANY_TEST_DEDUP_ID_ONLY=1) RDMANY_SIM="$d:1" timeout 60 "$TWO" echo2 $P1 $P2 $P3 > "$o/S.txt" 2>&1 &
sp=$!; sleep 1
env $COMMON FI_RDMANY_ADDR=127.0.0.1 FI_RDMANY_TEST_EP_ID=4660 RDMANY_SIM="$d:2" timeout 60 "$TWO" twin $P1 $P2 $P3 > "$o/T.txt" 2>&1
wait $sp; rm -rf "$d"
r=$(reports "$o"/*.txt); v=1
merged=$(grep -c 'two connections to one peer' "$o/S.txt")
grep -q '^X received: for X' "$o/T.txt" && grep -q '^A received: for A' "$o/T.txt" && [ "$merged" = 0 ] && [ "$r" = 0 ] && v=0
row twin-names $v "$(grep 'received' "$o/T.txt" | tr '\n' ';') S merged them $merged time(s), sanitizer $r"

# req-name
d=$(fresh req-name); o=$LOGDIR/req-name
env $COMMON FI_RDMANY_ADDR=127.0.0.1 $(M FI_RDMANY_TEST_NO_PEER_CHECK=1) RDMANY_SIM="$d:1" timeout 60 "$PEER" sink $P1 30 > "$o/server.txt" 2>&1 &
sp=$!; sleep 1
$FORGER exchange $P1 name10 --key rdmany-sim:0 > "$o/forger.txt" 2>&1
env $COMMON FI_RDMANY_ADDR=127.0.0.1 RDMANY_SIM="$d:2" timeout 60 "$PEER" send 127.0.0.1 $P1 4096 > "$o/good.txt" 2>&1; g=$?
wait $sp; rm -rf "$d"
lines=$(grep -c 'incoming set-up refused: it names 10.0.0.1 but comes from 127.0.0.1' "$o/server.txt")
r=$(reports "$o"/*.txt); v=1
[ "$lines" = 1 ] && grep -q 'reply of 0 bytes' "$o/forger.txt" && [ $g = 0 ] && [ "$r" = 0 ] && v=0
row req-name $v "$lines refusal line(s), $(cat "$o/forger.txt"), good client $g, sanitizer $r"

# rep-name
d=$(fresh rep-name); o=$LOGDIR/rep-name
env $COMMON FI_RDMANY_ADDR=127.0.0.1 FI_RDMANY_TEST_ANNOUNCE_ADDR=10.0.0.1 RDMANY_SIM="$d:1" timeout 40 "$PEER" sink $P1 20 > "$o/server.txt" 2>&1 &
sp=$!; sleep 1
env $COMMON FI_RDMANY_ADDR=127.0.0.1 $(M FI_RDMANY_TEST_NO_PEER_CHECK=1) RDMANY_SIM="$d:2" timeout 30 "$PEER" send 127.0.0.1 $P1 4096 > "$o/client.txt" 2>&1; c=$?
wait $sp; rm -rf "$d"
lines=$(grep -c 'reply refused: it names 10.0.0.1 but comes from 127.0.0.1' "$o/client.txt")
r=$(reports "$o"/*.txt); v=1
[ "$lines" -ge 1 ] && [ $c = 1 ] && [ "$r" = 0 ] && v=0
row rep-name $v "client $c, $lines refusal line(s), sanitizer $r; $(grep -m1 '^send' "$o/client.txt")"

# two-addrs
d=$(fresh two-addrs); o=$LOGDIR/two-addrs
env $COMMON FI_RDMANY_ADDR=127.0.0.1 RDMANY_SIM="$d:1" timeout 40 "$PEER" sink $P1 20 > "$o/server.txt" 2>&1 &
sp=$!; sleep 1
env $COMMON FI_RDMANY_ADDR=127.0.0.2 $(M FI_RDMANY_TEST_NO_SRC_BIND=1) RDMANY_SIM="$d:2" timeout 30 "$PEER" send 127.0.0.1 $P1 4096 > "$o/client.txt" 2>&1; c=$?
wait $sp; rm -rf "$d"
lines=$(grep -c 'it names 127.0.0.2 but comes from 127.0.0.1' "$o/server.txt")
r=$(reports "$o"/*.txt); v=1
[ $c = 0 ] && [ "$lines" = 0 ] && [ "$r" = 0 ] && v=0
row two-addrs $v "client $c, $lines refusal line(s), sanitizer $r"

if [ $mode = rows ]; then
	if [ -n "${PLAIN_PLUGIN_DIR:-}" ] && [ -n "${ASAN_PLUGIN_DIR:-}" ]; then
		np=$(strings "$PLAIN_PLUGIN_DIR/librdmany-fi.so" | grep -c FI_RDMANY_TEST_)
		na=$(strings "$ASAN_PLUGIN_DIR/librdmany-fi.so" | grep -c FI_RDMANY_TEST_)
		nt=$(strings "$TESTING_PLUGIN_DIR/librdmany-fi.so" | grep -c FI_RDMANY_TEST_)
		v=1; [ "$np" = 0 ] && [ "$na" = 0 ] && [ "$nt" -gt 0 ] && v=0
		row switches $v "FI_RDMANY_TEST_ strings: plain $np, plain ASan $na, testing $nt"
	else
		fail=$((fail + 1)); echo "FAIL  switches: give PLAIN_PLUGIN_DIR and ASAN_PLUGIN_DIR"
	fi
fi
echo "passed $pass, failed $fail ($LOGDIR)"
[ $fail = 0 ] && { echo "SERIES PASS"; exit 0; }
echo "SERIES FAIL"; exit 1
