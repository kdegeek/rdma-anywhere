#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-stopped-peer.sh <rows|mustfail> [runs] [stop|damage] - a peer stopped (SIGSTOP: its process and its set-up socket stay, its
# link goes quiet) while this end waits in a receive for it alone, through our verbs provider on a device (the module's
# software cable). R (fi_two_ends dirrecv, DEV0) takes the peer's first message and posts a second receive for it;
# the peer (fi_two_ends sendfrom, DEV1, lingering 60 s) is stopped once R has the first message. R's link takes the
# peer for lost at its keep-alive time-out and fails the queue pair; its posted receives come back flushed (each
# connection posts its own receives: no shared receive queue), and the provider's query (rdmanydv_qp_failure) says
# the link failed, so R's receive for the peer fails with FI_EIO. Rows (RDMAV_DRIVERS a provider with the query): R's
# second receive ends "Input/output error" within 10 s of the stop. Must-fail (RDMAV_DRIVERS=$NOQUERY_DRIVERS, a
# provider without the query: the flush is taken for the peer's orderly close): nothing within 20 s.
# The damage form (third argument "damage"; RDMAV_DRIVERS and NOQUERY_DRIVERS then testing sets, which read the suite's
# faults): the MPI hang's own shape. R (fi_two_ends tagrecv) waits in a tagged receive (tag 1) directed at the peer;
# the peer (fi_two_ends tagstream) sends one message of tag 1 (R's first receive) and then streams messages of tag 2,
# which reach R as unexpected ones. The damage (RDMANY_TB_LINK_DAMAGE=/50) is at R's end only, on the frames R
# receives: R reports the peer's frames lost, and stage R2 gives the link up at the peer's end ("this end's frames
# were reported lost"), while R only waits. (Damage at the peer's end does not do it: what R sends back is too sparse
# for R2's count; 3 runs of 20 s with no give-up, 2026-12-02.) The peer's plug-in then fails its connection and
# closes its set-up socket, so R's receive fails by fault 1's path (FI_ECONNRESET, at the session's end, about 0.12 s
# after the stream began). Rows: R's second receive ends with FI_ECONNRESET or FI_EIO within 20 s of its posting.
# Must-fail (R_WORDS=FI_RDMANY_TEST_KEEP_DIRECTED=1, a testing build; the query kept): nothing within 20 s. R's own
# link takes the peer for lost a few seconds later, but by then its connection was closed in order and is gone, so
# that loss fails nothing; a peer that does not close (stopped) is the stop form's case, where the query decides.
# Environment: LIBFABRIC_LIB, PLUGIN_DIR (an ASan build preloads ASAN_LIB), RDMAV_DRIVERS, NOQUERY_DRIVERS, TWO
# (fi_two_ends), DEV0, DEV1 (rdmanys0, rdmanys1), PORT (9550, and PORT+1), LOGDIR. Unlimited locked memory needed.
set -u
mode=${1:-rows}; N=${2:-3}; form=${3:-stop}
case $mode in rows|mustfail) ;; *) echo "run-stopped-peer.sh: rows or mustfail" >&2; exit 2 ;; esac
: "${LIBFABRIC_LIB:?}" "${PLUGIN_DIR:?}" "${RDMAV_DRIVERS:?}" "${TWO:?}"
[ $mode = mustfail ] && [ "${3:-stop}" = stop ] && RDMAV_DRIVERS=${NOQUERY_DRIVERS:?}
DEV0=${DEV0:-rdmanys0} DEV1=${DEV1:-rdmanys1} PORT=${PORT:-9550} LOGDIR=${LOGDIR:-/tmp/rdfi-stopped-peer}
mkdir -p "$LOGDIR"
export LD_LIBRARY_PATH=$LIBFABRIC_LIB FI_PROVIDER_PATH=$PLUGIN_DIR FI_PROVIDER=rdmany RDMAV_DRIVERS
export FI_RDMANY_ADDR=127.0.0.1 FI_LOG_LEVEL=warn FI_LOG_PROV=rdmany
case $PLUGIN_DIR in *asan*) export LD_PRELOAD=${ASAN_LIB:?} ASAN_OPTIONS=detect_leaks=0:exitcode=86 ;; esac
[ "$(ulimit -l)" = unlimited ] || { echo "ulimit -l is $(ulimit -l): unlimited needed"; exit 2; }
pass=0; fail=0
for ((r = 0; r < N; r++)); do
	o=$LOGDIR/run-$r; mkdir -p "$o"
	FI_RDMANY_DEVICES=$DEV0 timeout 60 "$TWO" dirrecv $PORT $((PORT + 1)) > "$o/R.txt" 2>&1 &
	rp=$!; sleep 1
	if [ $form = damage ]; then
		kill $rp 2>/dev/null; wait $rp 2>/dev/null
		env ${R_WORDS:-} RDMANY_TB_LINK_DAMAGE=/50 FI_RDMANY_DEVICES=$DEV0 timeout 60 "$TWO" tagrecv $PORT $((PORT + 1)) > "$o/R.txt" 2>&1 &
		rp=$!; sleep 1
		FI_RDMANY_DEVICES=$DEV1 timeout 60 "$TWO" tagstream $((PORT + 1)) $PORT 30000 > "$o/peer.txt" 2>&1 &
		pp=$!
		t=$(date +%s); until grep -q '^receive 1' "$o/R.txt" || [ $(( $(date +%s) - t )) -ge 15 ]; do sleep 0.05; done
	else
		FI_RDMANY_DEVICES=$DEV1 "$TWO" sendfrom $((PORT + 1)) $PORT 60000 > "$o/peer.txt" 2>&1 &
		pp=$!
		t=$(date +%s); until grep -q '^receive 1' "$o/R.txt" || [ $(( $(date +%s) - t )) -ge 15 ]; do sleep 0.05; done
		kill -STOP $pp
	fi
	ts=$(date +%s.%N)
	wait $rp; rs=$?
	secs=$(echo "$(date +%s.%N) - $ts" | bc | cut -c1-5)
	kill -KILL $pp 2>/dev/null; wait $pp 2>/dev/null
	rep=$(cat "$o"/*.txt | grep -c 'ERROR: AddressSanitizer')
	v=1
	if [ $mode = rows ]; then
		grep -q -E '^receive 2: error (Input/output error|Connection reset by peer)' "$o/R.txt" &&
			{ [ $form = damage ] || grep -q '^receive 2: error Input/output error' "$o/R.txt"; } &&
			awk -v s="$secs" -v b=$([ $form = damage ] && echo 20 || echo 10) 'BEGIN { exit !(s + 0 < b) }' &&
			[ $rs = 0 ] && [ "$rep" = 0 ] && v=0
	else
		grep -q '^receive 2: nothing within 20 s' "$o/R.txt" && [ "$rep" = 0 ] && v=0
	fi
	what="R $rs after ${secs}s from the $form: $(grep '^receive 2' "$o/R.txt"); given up at R $(grep -c 'the link is given up' "$o/R.txt"), at the peer $(grep -c 'the link is given up' "$o/peer.txt"); R taken for lost $(grep -c 'taken for lost' "$o/R.txt"); sanitizer $rep"
	if [ $v = 0 ]; then pass=$((pass + 1)); echo "PASS  run $r: $what"; else fail=$((fail + 1)); echo "FAIL  run $r: $what ($o)"; fi
	sleep 2
done
echo "passed $pass, failed $fail ($LOGDIR)"
[ $fail = 0 ] && { echo "SERIES PASS"; exit 0; }
echo "SERIES FAIL"; exit 1
