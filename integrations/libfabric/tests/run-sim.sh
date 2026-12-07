#!/bin/sh
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-sim.sh - libfabric's fabtests over the provider `rdmany` on the engine's
# simulated cable: no hardware, no root, no kernel module. Each test runs as
# two processes, one on each end of a fresh simulated cable, over the engine's
# own verbs front (librdmany-engine.so), with the TCP side channel on 127.0.0.1
# (designated through RDMANY_DESIGNATED).
#
#   FABTESTS=<dir of fi_* programs> LIBFABRIC_LIB=<dir of libfabric.so.1> \
#   PLUGIN_DIR=<dir of librdmany-fi.so> ENGINE_LIB=<path of librdmany-engine.so> \
#   sh run-sim.sh [-k <pattern>] [backend ...]
#
# backends: shm (the engine's window modelled in shared memory, the default)
# and sim (the cable back end over a simulated frame link). Logs go to
# $LOGDIR (default /tmp/rdfi-sim-logs). Ends with SERIES PASS or SERIES FAIL.
#
# SHARED_GID0=1: the two ends' devices share their GID 0, as every device of
# one host does on a cable from that host to itself (two ports of one Mac
# joined by a cable). Needs the engine's testing copy, which reads
# RDMANY_TEST_GID0_HOST: ENGINE_LIB=<dir>/librdmany-engine-testing.so (made by
# `make -C rdmany/engine testing-shlib`; .dylib on
# macOS). Each process
# then holds both ends and uses one, by FI_RDMANY_DEVICES (SIM_DEVS, default
# "rdmany0 rdmany1": the engine's names), as two programs on that Mac do. The
# series starts with a must-fail: GID 0 offered alone at both ends
# (FI_RDMANY_GID_INDEX=0) must fail at set-up and say that two devices of this
# host share that GID; with an engine that ignores the switch it passes, and
# the series fails.

set -u
: "${FABTESTS:?give FABTESTS, the directory of the fabtests programs}"
: "${LIBFABRIC_LIB:?give LIBFABRIC_LIB, the directory of libfabric.so.1}"
: "${PLUGIN_DIR:?give PLUGIN_DIR, the directory of librdmany-fi.so}"
: "${ENGINE_LIB:?give ENGINE_LIB, the path of the engine library with its verbs front}"
LOGDIR=${LOGDIR:-/tmp/rdfi-sim-logs}
# Tests that synchronise over a socket of their own use fabtests' OOB port
# (3000 by default, often taken): @OOB in the list becomes -E=<OOB_PORT>, the
# out-of-band address exchange, which also covers fi_getname.
OOB_PORT=${OOB_PORT:-23000}
TIMEOUT=${TIMEOUT:-120}
PATTERN=
if [ "${1:-}" = "-k" ]; then
	PATTERN=$2
	shift 2
fi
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
# where each end runs: its own end of the cable, or (SHARED_GID0) both ends and one device of them
SIM1=$END1
SIM2=$END2
DEV1=
DEV2=
if [ -n "${SHARED_GID0:-}" ]; then
	export RDMANY_TEST_GID0_HOST=1234567890abcdef
	SIM1=$END1,$END2
	SIM2=$END1,$END2
	DEV1="FI_RDMANY_DEVICES=$(echo "${SIM_DEVS:-rdmany0 rdmany1}" | cut -d' ' -f1)"
	DEV2="FI_RDMANY_DEVICES=$(echo "${SIM_DEVS:-rdmany0 rdmany1}" | cut -d' ' -f2)"
fi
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

# The step-1 list: reliable-datagram messages and tagged messages.
TESTS='fi_rdm
fi_rdm -U
fi_rdm_pingpong -I 5
fi_rdm_pingpong -I 5 -v
fi_rdm_pingpong -I 5 -U
fi_rdm_pingpong -I 5 -v -U
fi_rdm_tagged_pingpong -I 5
fi_rdm_tagged_pingpong -I 5 -v
fi_rdm_tagged_pingpong -I 5 -U
fi_rdm_tagged_pingpong -I 5 -v -U
fi_rdm_tagged_bw -I 5
fi_rdm_tagged_bw -I 5 -v
fi_rdm_tagged_bw -I 5 -U
fi_rdm_tagged_bw -I 5 -v -U
fi_rdm_tagged_peek @OOB
fi_cq_data -e rdm -o senddata
fi_multi_recv -e rdm -I 5 @OOB
fi_unexpected_msg -e rdm -I 10 -v @OOB
fi_rdm_tagged_pingpong -I 5 -v @OOB
fi_rdm_pingpong -S all -I 3 -v
fi_rdm_tagged_pingpong -S all -I 3 -v
fi_rdm_tagged_bw -S all -I 3 -v'

pass=0
fail=0
n=0
run_one() {	# backend, test line
	n=$((n + 1))
	dir=$SIM_TMP/rdfi-sim-$$-$n
	log="$LOGDIR/$n-$(echo "$1 $2" | tr ' /' '__')"
	rm -rf "$dir"
	set -- "$1" $2
	backend=$1
	shift
	prog=$1
	shift
	env $(bk "$backend") RDMANY_SIM="$dir:$SIM1" $DEV1 \
		$LIMIT_CMD "$TIMEOUT" "$FABTESTS/$prog" -p rdmany "$@" > "$log.server" 2>&1 &
	spid=$!
	sleep 0.5
	env $(bk "$backend") RDMANY_SIM="$dir:$SIM2" $DEV2 \
		$LIMIT_CMD "$TIMEOUT" "$FABTESTS/$prog" -p rdmany "$@" 127.0.0.1 > "$log.client" 2>&1
	crc=$?
	wait $spid
	src=$?
	rm -rf "$dir"
	if [ $crc -eq 0 ] && [ $src -eq 0 ]; then
		pass=$((pass + 1))
		echo "PASS  [$backend] $prog $*"
	else
		fail=$((fail + 1))
		echo "FAIL  [$backend] $prog $* (client $crc, server $src; $log.*)"
	fi
}

# must fail: without a verbs library the provider offers nothing
FI_INFO=${FI_INFO:-$FABTESTS/fi_info}
if FI_RDMANY_VERBS_LIB=/nonexistent-verbs-library.so "$FI_INFO" -p rdmany \
	> "$LOGDIR/0-mustfail" 2>&1; then
	fail=$((fail + 1))
	echo "FAIL  must-fail: fi_info listed rdmany without a verbs library"
else
	pass=$((pass + 1))
	echo "PASS  must-fail: no verbs library, no rdmany"
fi

# must fail with SHARED_GID0: GID 0 offered alone at both ends names the peer by a GID its device shares with this
# one, which the verbs layer takes for the device itself; the failure must say so. The server waits for a client for
# ever: it is ended once the client has failed.
if [ -n "${SHARED_GID0:-}" ]; then
	dir=$SIM_TMP/rdfi-sim-$$-gid0
	log="$LOGDIR/0-mustfail-gid0"
	rm -rf "$dir"
	env RDMANY_SIM="$dir:$SIM1" $DEV1 FI_RDMANY_GID_INDEX=0 \
		$LIMIT_CMD "$TIMEOUT" "$FABTESTS/fi_rdm_tagged_pingpong" -p rdmany -I 5 > "$log.server" 2>&1 &
	spid=$!
	sleep 0.5
	env RDMANY_SIM="$dir:$SIM2" $DEV2 FI_RDMANY_GID_INDEX=0 \
		$LIMIT_CMD "$TIMEOUT" "$FABTESTS/fi_rdm_tagged_pingpong" -p rdmany -I 5 127.0.0.1 > "$log.client" 2>&1
	crc=$?
	kill $spid 2> /dev/null
	wait $spid 2> /dev/null
	rm -rf "$dir"
	if [ $crc -ne 0 ] && grep -q "two devices of this host share that GID" "$log.server" "$log.client"; then
		pass=$((pass + 1))
		echo "PASS  must-fail: GID 0 offered alone, shared by the two devices: refused, and said"
	else
		fail=$((fail + 1))
		echo "FAIL  must-fail: GID 0 offered alone, shared by the two devices (client $crc; $log.*)"
	fi
fi

for backend in $BACKENDS; do
	echo "$TESTS" | while IFS= read -r t; do
		[ -n "$t" ] || continue
		if [ -n "$PATTERN" ] && ! echo "$t" | grep -q -- "$PATTERN"; then
			continue
		fi
		echo "$backend|$t" | sed "s/@OOB/-E=$OOB_PORT/"
	done > "$LOGDIR/list.$backend"
	while IFS='|' read -r b t; do
		run_one "$b" "$t"
	done < "$LOGDIR/list.$backend"
done

echo "passed $pass, failed $fail"
if [ $fail -eq 0 ]; then
	echo "SERIES PASS"
	exit 0
fi
echo "SERIES FAIL"
exit 1
