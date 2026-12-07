#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-msgsize-rows.sh <rows|mustfail> - a peer's announced message size (D7, round 23): the header of a message's first
# segment says its whole size, and an unexpected message gets a buffer of that size. On the engine's simulated cable
# (no device), every process of this provider a testing build under the address sanitizer, the largest message made
# 1 MiB (FI_RDMANY_TEST_MAX_MSG=1048576) so that the rows stay small. Receiver: fi_setup_peer serve (no receive posted
# for 3 s, so that what comes is unexpected); sender: fi_setup_peer send.
#
#   rows
#     over-max  the sender's first header announces 1 MiB + 1 (FI_RDMANY_TEST_ANNOUNCE_MSG_SIZE): the receiver refuses it
#               ("bad message from a peer (Protocol error): connection dropped"), no buffer allocated, no sanitizer
#               report, and the receiver's process goes on (its receive ends at its own 15 s).
#     over-max-1tib  the same with 1 TiB announced.
#     nomem     a message of exactly 1 MiB arrives unexpected and its buffer fails to allocate
#               (FI_RDMANY_TEST_FAIL_UNEXP_ALLOC=1048576), then a message of 4 KiB: the receive that matches the first
#               fails with FI_ENOMEM ("Cannot allocate memory"), the second completes, no sanitizer report.
#   mustfail    over-max-1tib with the size clamp removed (FI_RDMANY_TEST_NO_MSG_CLAMP=1): the receiver takes the
#               announced size and asks for a buffer of 1 TiB, which the sanitizer reports (allocation-size-too-big)
#               and ends the receiver on; the row fails.
#
# Environment: as run-setup-rows.sh (FABTESTS is not used): LIBFABRIC_LIB, TESTING_PLUGIN_DIR (an ASan build with
# TESTING=1), ENGINE_LIB, ASAN_LIB, PEER, PORT (default 9470), LOGDIR (/tmp/rdfi-msgsize-rows), SIM_TMP (/dev/shm).
set -u
mode=${1:-rows}
case $mode in rows|mustfail) ;; *) echo "run-msgsize-rows.sh: rows or mustfail" >&2; exit 2 ;; esac
: "${LIBFABRIC_LIB:?}" "${TESTING_PLUGIN_DIR:?}" "${ENGINE_LIB:?}" "${ASAN_LIB:?}" "${PEER:?}"
PORT=${PORT:-9470} LOGDIR=${LOGDIR:-/tmp/rdfi-msgsize-rows} SIM_TMP=${SIM_TMP:-/dev/shm}
mkdir -p "$LOGDIR"
COMMON="LD_LIBRARY_PATH=$LIBFABRIC_LIB FI_PROVIDER_PATH=$TESTING_PLUGIN_DIR FI_PROVIDER=rdmany FI_RDMANY_VERBS_LIB=$ENGINE_LIB"
COMMON="$COMMON RDMANY_DESIGNATED=127.0.0.1 FI_RDMANY_ADDR=127.0.0.1 LD_PRELOAD=$ASAN_LIB FI_LOG_LEVEL=warn FI_LOG_PROV=rdmany"
COMMON="$COMMON ASAN_OPTIONS=detect_leaks=0:exitcode=86 RDMANY_SIM_GROUP=1,2 FI_RDMANY_TEST_MAX_MSG=1048576"
ASAN='AddressSanitizer'
pass=0; fail=0

pair() {	# name receiver-env receives sender-env sizes...
	local name=$1 renv=$2 n=$3 senv=$4 o=$LOGDIR/$1 d=$SIM_TMP/rdfi-msgsize-$$-$1
	shift 4
	rm -rf "$o" "$d"; mkdir -p "$o" "$d"
	env $COMMON $renv RDMANY_SIM="$d:1" timeout 60 "$PEER" serve "$PORT" 3000 "$n" 1048576 > "$o/receiver.txt" 2>&1 &
	local rp=$!
	sleep 1
	env $COMMON $senv RDMANY_SIM="$d:2" timeout 40 "$PEER" send 127.0.0.1 "$PORT" "$@" > "$o/sender.txt" 2>&1
	echo "sender status $?" >> "$o/sender.txt"
	wait $rp; echo "receiver status $?" >> "$o/receiver.txt"
	rm -rf "$d"
}
row() {
	if [ "$2" = 0 ]; then pass=$((pass + 1)); echo "PASS  $1: $3"; else fail=$((fail + 1)); echo "FAIL  $1: $3"; fi
}
over_max() {	# name extra-receiver-env announced-size
	pair "$1" "$2" 1 "FI_RDMANY_TEST_ANNOUNCE_MSG_SIZE=$3" 4096
	local o=$LOGDIR/$1 v=1
	local bad=$(grep -c 'bad message from a peer' "$o/receiver.txt") reports=$(cat "$o"/*.txt | grep -c "$ASAN")
	grep -q 'receiver status 0' "$o/receiver.txt" && [ "$bad" -ge 1 ] && [ "$reports" = 0 ] && v=0
	row "$1" $v "bad-message lines $bad, sanitizer reports $reports, $(grep -m1 'receive 1' "$o/receiver.txt")"
}
if [ "$mode" = rows ]; then
	over_max over-max "" 1048577
	over_max over-max-1tib "" 1099511627776
	pair nomem "FI_RDMANY_TEST_FAIL_UNEXP_ALLOC=1048576" 2 "" 1048576 4096
	o=$LOGDIR/nomem; v=1
	reports=$(cat "$o"/*.txt | grep -c "$ASAN")
	grep -q 'receive 1: error Cannot allocate memory' "$o/receiver.txt" && grep -q 'receive 2: ok' "$o/receiver.txt" &&
		[ "$reports" = 0 ] && v=0
	row nomem $v "$(grep 'receive [12]:' "$o/receiver.txt" | tr '\n' ';') sanitizer reports $reports"
	echo "passed $pass, failed $fail ($LOGDIR)"
	[ $fail = 0 ] && { echo "SERIES PASS"; exit 0; }
	echo "SERIES FAIL"; exit 1
fi
over_max mustfail-over-max-1tib "FI_RDMANY_TEST_NO_MSG_CLAMP=1" 1099511627776
big=$(grep -c 'allocation-size-too-big' "$LOGDIR/mustfail-over-max-1tib/receiver.txt")
if [ $fail = 1 ] && [ "$big" -ge 1 ]; then
	echo "MUST-FAIL PASS: with the clamp removed, a header announcing 1 TiB made the receiver ask for a 1 TiB buffer: $(grep -m1 'ERROR: AddressSanitizer' "$LOGDIR/mustfail-over-max-1tib/receiver.txt" | cut -c1-160)"
	exit 0
fi
echo "MUST-FAIL FAIL: the over-max row passed with the clamp removed"
exit 1
