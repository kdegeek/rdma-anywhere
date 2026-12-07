#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-session-end-rows.sh <rows|mustfail> [runs] - fault 1 of the MPI hang (2026-12-01): a receive posted for one
# peer alone (FI_DIRECTED_RECV) when that peer's set-up session ends. On the engine's simulated cable, every process
# of the provider a testing build under the address sanitizer. R (fi_two_ends dirrecv P1 P2) posts a receive for the
# peer at P2, takes its message, posts a second one for it; the peer (fi_two_ends sendfrom P2 P1 1000) sends one
# message, waits 1 s (R's second receive is posted by then) and closes its endpoint. Rows: R's second receive fails
# with "Connection reset by peer" within 5 s of its posting, at the peer's close (about 1 s). Must-fail
# (FI_RDMANY_TEST_KEEP_DIRECTED=1 at R): it stays posted (nothing within 20 s).
# Environment: LIBFABRIC_LIB, TESTING_PLUGIN_DIR, ENGINE_LIB, ASAN_LIB, TWO (fi_two_ends), PORT (9540, and PORT+1),
# LOGDIR (/tmp/rdfi-session-end), SIM_TMP (/dev/shm).
set -u
mode=${1:-rows}; N=${2:-5}
case $mode in rows|mustfail) ;; *) echo "run-session-end-rows.sh: rows or mustfail" >&2; exit 2 ;; esac
: "${LIBFABRIC_LIB:?}" "${TESTING_PLUGIN_DIR:?}" "${ENGINE_LIB:?}" "${ASAN_LIB:?}" "${TWO:?}"
PORT=${PORT:-9540} LOGDIR=${LOGDIR:-/tmp/rdfi-session-end} SIM_TMP=${SIM_TMP:-/dev/shm}
mkdir -p "$LOGDIR"
COMMON="LD_LIBRARY_PATH=$LIBFABRIC_LIB FI_PROVIDER_PATH=$TESTING_PLUGIN_DIR FI_PROVIDER=rdmany FI_RDMANY_VERBS_LIB=$ENGINE_LIB"
COMMON="$COMMON RDMANY_DESIGNATED=127.0.0.1 FI_RDMANY_ADDR=127.0.0.1 LD_PRELOAD=$ASAN_LIB FI_LOG_LEVEL=warn FI_LOG_PROV=rdmany"
COMMON="$COMMON ASAN_OPTIONS=detect_leaks=0:exitcode=86 RDMANY_SIM_GROUP=1,2"
SW=; [ $mode = mustfail ] && SW=FI_RDMANY_TEST_KEEP_DIRECTED=1
pass=0; fail=0
for ((r = 0; r < N; r++)); do
	o=$LOGDIR/run-$r d=$SIM_TMP/rdfi-se-$$-$r
	rm -rf "$o" "$d"; mkdir -p "$o" "$d"
	env $COMMON $SW RDMANY_SIM="$d:1" timeout 60 "$TWO" dirrecv $PORT $((PORT + 1)) > "$o/R.txt" 2>&1 &
	rp=$!; sleep 1
	env $COMMON RDMANY_SIM="$d:2" timeout 30 "$TWO" sendfrom $((PORT + 1)) $PORT 1000 > "$o/peer.txt" 2>&1
	wait $rp; rs=$?
	rm -rf "$d"
	rep=$(cat "$o"/*.txt | grep -c 'ERROR: AddressSanitizer')
	ms=$(sed -n 's/^receive 2: error Connection reset by peer after \([0-9]*\) ms/\1/p' "$o/R.txt")
	v=1
	if [ $mode = rows ]; then
		grep -q '^receive 1: ok' "$o/R.txt" && [ -n "$ms" ] && [ "$ms" -ge 300 ] && [ "$ms" -le 5000 ] && [ $rs = 0 ] && [ "$rep" = 0 ] && v=0
	else
		grep -q '^receive 1: ok' "$o/R.txt" && grep -q '^receive 2: nothing within 20 s' "$o/R.txt" && [ "$rep" = 0 ] && v=0
	fi
	what="$(grep '^receive\|^sendfrom' "$o"/R.txt "$o"/peer.txt | sed 's|.*/||' | tr '\n' ';') sanitizer $rep"
	if [ $v = 0 ]; then pass=$((pass + 1)); echo "PASS  run $r: $what"; else fail=$((fail + 1)); echo "FAIL  run $r: $what ($o)"; fi
done
echo "passed $pass, failed $fail ($LOGDIR)"
[ $fail = 0 ] && { echo "SERIES PASS"; exit 0; }
echo "SERIES FAIL"; exit 1
