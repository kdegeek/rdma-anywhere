#!/bin/sh
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-inject-cancel.sh - fi_inject_cancel.c on the engine's simulated cable: a client injects messages toward a server
# that posts no receive and does not progress, closes its endpoint with them waiting, and must find no FI_ECANCELED
# error entry without a context in its CQ (rdmany_ep.c, op_report(): fi_cancel(3) takes a context, and MPICH 5.0.2
# dereferences the op_context of every FI_ECANCELED entry), while its counter counts the failed sends. Builds the
# program with the compiler against LIBFABRIC_LIB's install (its include directory beside it), runs it REPEAT times (3)
# on each back end.
#
#   LIBFABRIC_LIB=... PLUGIN_DIR=... ENGINE_LIB=... sh run-inject-cancel.sh [backend ...]

set -u
: "${LIBFABRIC_LIB:?}" "${PLUGIN_DIR:?}" "${ENGINE_LIB:?}"
BACKENDS=${*:-shm sim}
REPEAT=${REPEAT:-3}
LIMIT=${LIMIT:-60}
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${OUT:-${TMPDIR:-/tmp}/rdfi-inject-cancel-$$}
mkdir -p "$OUT"
cc -O1 -g -Wall -Wextra -I"$LIBFABRIC_LIB/../include" -o "$OUT/fi_inject_cancel" "$HERE/fi_inject_cancel.c" \
	-L"$LIBFABRIC_LIB" -lfabric || { echo "SERIES FAIL (build)"; exit 1; }
export LD_LIBRARY_PATH="$LIBFABRIC_LIB${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export FI_PROVIDER_PATH="$PLUGIN_DIR" FI_PROVIDER=rdmany FI_RDMANY_VERBS_LIB="$ENGINE_LIB"
export RDMANY_DESIGNATED=127.0.0.1
SIM_TMP=${SIM_TMP:-/dev/shm}
[ -d "$SIM_TMP" ] || SIM_TMP=/tmp
pass=0
fail=0
n=0
for backend in $BACKENDS; do
	i=0
	while [ $i -lt "$REPEAT" ]; do
		i=$((i + 1))
		n=$((n + 1))
		dir=$SIM_TMP/rdfi-icancel-$$-$n
		rm -rf "$dir"
		mkdir -p "$dir"
		RDMANY_BACKEND=$backend RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$dir/sim:1" timeout "$LIMIT" "$OUT/fi_inject_cancel" server "$dir" \
			> "$OUT/$n.server" 2>&1 &
		spid=$!
		RDMANY_BACKEND=$backend RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$dir/sim:2" timeout "$LIMIT" "$OUT/fi_inject_cancel" client "$dir" \
			> "$OUT/$n.client" 2>&1
		rc=$?
		wait $spid
		rm -rf "$dir"
		line=$(grep -m1 '^fi_inject_cancel: [0-9]' "$OUT/$n.client")
		if [ $rc -eq 0 ]; then
			pass=$((pass + 1))
			echo "PASS  [$backend] #$i: $line"
		else
			fail=$((fail + 1))
			echo "FAIL  [$backend] #$i: status $rc (1: an FI_ECANCELED entry without a context; 2: nothing was cancelled): $line ($OUT/$n.*)"
		fi
	done
done
echo "passed $pass, failed $fail"
[ $fail -eq 0 ] && { echo "SERIES PASS"; exit 0; }
echo "SERIES FAIL"
exit 1
