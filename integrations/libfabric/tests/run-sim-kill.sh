#!/bin/sh
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-sim-kill.sh - a peer killed in the middle of a stream (fi_rdm_tagged_bw,
# the client sends, the server receives), on the engine's simulated cable.
#   - the server killed: the sending client must end on its own, quickly, with
#     an error (its sends toward the peer fail with FI_ECONNRESET or
#     FI_ECANCELED), never hang and never report success. Its fabtest gets
#     --timeout 10 (WAIT below). After each window of sends has completed, the
#     client waits for the server's message on a receive that names no peer (in libfabric
#     receives belong to no peer). If the server dies after the window and before
#     that message, no error reaches that receive, and the wait used to last until
#     the time limit. Now it ends after 10 s ("10s timeout expired", status
#     FI_ENODATA: 61 on Linux, 96 on macOS), an error ending like the others.
#     The option bounds the client's waits for its send completions too, so a
#     client whose sends toward the dead peer never fail ends this way as well.
#     Repeats tell the two apart: while sends fail as they should, 104 or 125 is
#     the usual ending, and the time-out a rare one;
#   - the client killed: the server only has receives posted, and in libfabric
#     receives belong to no peer, so it may wait (as with libfabric's own RDM
#     providers; the time limit ends it), or end with an error when a message was
#     cut short; it must neither crash nor report success.
# Same environment as run-sim.sh.
#
#   FABTESTS=... LIBFABRIC_LIB=... PLUGIN_DIR=... ENGINE_LIB=... sh run-sim-kill.sh [backend ...]

set -u
: "${FABTESTS:?}" "${LIBFABRIC_LIB:?}" "${PLUGIN_DIR:?}" "${ENGINE_LIB:?}"
LOGDIR=${LOGDIR:-/tmp/rdfi-kill-logs}
LIMIT=${LIMIT:-30}
BACKENDS=${*:-shm sim}
mkdir -p "$LOGDIR"
export LD_LIBRARY_PATH="$LIBFABRIC_LIB${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export FI_PROVIDER_PATH="$PLUGIN_DIR" FI_PROVIDER=rdmany FI_RDMANY_VERBS_LIB="$ENGINE_LIB"
export RDMANY_DESIGNATED=127.0.0.1
# the simulator's two ends: ports 1 and 2 with the group 1,2 by default (SIM_ENDS, SIM_GROUP): a set-up's ends
# are 1 or 2 since set-up version 3 (the cable proof). Back end "default" leaves RDMANY_BACKEND unset.
# SIM_ADDR gives the set-up listener's address through FI_RDMANY_ADDR instead of the designated one.
[ -z "${SIM_ADDR:-}" ] || export FI_RDMANY_ADDR="$SIM_ADDR"
END1=$(echo "${SIM_ENDS:-1 2}" | cut -d' ' -f1)
END2=$(echo "${SIM_ENDS:-1 2}" | cut -d' ' -f2)
export RDMANY_SIM_GROUP="${SIM_GROUP:-1,2}"
bk() { [ "$1" = default ] || echo "RDMANY_BACKEND=$1"; }
# Portable to macOS: no /dev/shm there (SIM_TMP), and no timeout(1): perl's alarm ends the program with
# SIGALRM instead (status 142 instead of 124).
SIM_TMP=${SIM_TMP:-/dev/shm}
[ -d "$SIM_TMP" ] || SIM_TMP=/tmp
if command -v timeout > /dev/null 2>&1; then
	LIMIT_CMD=timeout
	LIMIT_RC=124
else
	LIMIT_CMD="perl -e alarm(shift);exec(@ARGV)"
	LIMIT_RC=142
fi
T="fi_rdm_tagged_bw -p rdmany -I 1000000 -S 65536 -W 16"
WAIT=10		# seconds without a completion that end the sender's wait in the "server killed" case (fabtests' --timeout)

pass=0
fail=0
n=0
# The client-killed case below passes only if the receiver's log lacks the fabtest's success text ($SUCCESS): an
# absence, which would pass whatever the receiver said if the text were not the one this fabtest prints. So it is
# first shown present: a plain run of the same program (2,000 iterations instead of a million) on the first back end,
# with no kill, must end 0 at both ends with that text in its receiver's log.
SUCCESS='GOOD\|bytes'
B1=${BACKENDS%% *}
dir=$SIM_TMP/rdfi-kill-$$-0
rm -rf "$dir"
TP=$(echo "$T" | sed 's/-I [0-9]*/-I 2000/')
# shellcheck disable=SC2086 # $TP: words
env $(bk "$B1") RDMANY_SIM="$dir:$END1" $LIMIT_CMD $((LIMIT + 10)) "$FABTESTS"/$TP > "$LOGDIR/0-$B1-plain.server" 2>&1 &
spid=$!
sleep 0.5
# shellcheck disable=SC2086
env $(bk "$B1") RDMANY_SIM="$dir:$END2" $LIMIT_CMD $((LIMIT + 10)) "$FABTESTS"/$TP 127.0.0.1 \
	> "$LOGDIR/0-$B1-plain.client" 2>&1
crc=$?
wait $spid
src=$?
rm -rf "$dir"
if [ $crc -ne 0 ] || [ $src -ne 0 ] || ! grep -q "$SUCCESS" "$LOGDIR/0-$B1-plain.server"; then
	echo "FAIL  [$B1] plain run, no kill: client $crc, server $src, or no '$SUCCESS' in its receiver's log: the"
	echo "      client-killed check below would read nothing ($LOGDIR/0-$B1-plain.*)"
	echo "SERIES FAIL"
	exit 1
fi
pass=$((pass + 1))
echo "PASS  [$B1] plain run, no kill: both ends 0, the receiver's log holds '$SUCCESS'"
for backend in $BACKENDS; do
	for victim in server client; do
		n=$((n + 1))
		dir=$SIM_TMP/rdfi-kill-$$-$n
		log="$LOGDIR/$n-$backend-kill-$victim"
		rm -rf "$dir"
		env $(bk "$backend") RDMANY_SIM="$dir:$END1" \
			$LIMIT_CMD $((LIMIT + 10)) "$FABTESTS"/$T > "$log.server" 2>&1 &
		spid=$!
		sleep 0.5
		to=
		[ $victim = server ] && to="--timeout $WAIT"
		# shellcheck disable=SC2086 # $T and $to: words
		env $(bk "$backend") RDMANY_SIM="$dir:$END2" \
			$LIMIT_CMD $((LIMIT + 10)) "$FABTESTS"/$T $to 127.0.0.1 > "$log.client" 2>&1 &
		cpid=$!
		sleep 3
		# with timeout(1) the fabtest is its child; with perl it is the process itself
		if [ $victim = server ]; then victim_pid=$spid survivor=$cpid; else victim_pid=$cpid survivor=$spid; fi
		if pgrep -P $victim_pid > /dev/null 2>&1; then
			pkill -9 -P $victim_pid
		else
			kill -9 $victim_pid 2>/dev/null
		fi
		t0=$(date +%s)
		wait $survivor
		rc=$?
		dt=$(( $(date +%s) - t0 ))
		wait 2>/dev/null
		rm -rf "$dir"
		# $LIMIT_RC: the time limit ended it (still waiting); 0: it claimed success;
		# above 128 otherwise: a crash. Any other status is an error the survivor
		# ended with: a sender may end with ECANCELED (125) as well as ECONNRESET (104),
		# so 124 and up are not taken for a time limit unless they are $LIMIT_RC. The
		# sender's own time-out (--timeout) is such an error ending: FI_ENODATA, below 124.
		if [ $victim = server ] && [ $rc -ne 0 ] && [ $rc -ne $LIMIT_RC ] && [ $rc -lt 128 ]; then
			pass=$((pass + 1))
			if grep -q 'timeout expired' "$log.client"; then
				echo "PASS  [$backend] server killed: the sender's own time-out ended a wait for a completion after ${dt}s (status $rc)"
			else
				echo "PASS  [$backend] server killed: the sender ended with status $rc after ${dt}s"
			fi
		elif [ $victim = client ] && [ $rc -ne 0 ] && { [ $rc -lt 124 ] || [ $rc -eq $LIMIT_RC ]; } && \
		     ! grep -q "$SUCCESS" "$log.server"; then
			pass=$((pass + 1))
			if [ $rc -eq $LIMIT_RC ]; then
				echo "PASS  [$backend] client killed: the receiver waited, no crash, no success (time limit)"
			else
				echo "PASS  [$backend] client killed: the receiver ended with status $rc after ${dt}s"
			fi
		else
			fail=$((fail + 1))
			echo "FAIL  [$backend] $victim killed: survivor status $rc after ${dt}s ($log.*)"
		fi
	done
done
echo "passed $pass, failed $fail"
[ $fail -eq 0 ] && { echo "SERIES PASS"; exit 0; }
echo "SERIES FAIL"
exit 1
