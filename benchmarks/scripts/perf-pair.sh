#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
#
# perf-pair.sh - one end of the latency and throughput runs of benchmarks/README.md.
#
# Run it on both hosts of a cable, the server first. It runs rdmany_perf ROUNDS times
# and keeps every run's output in OUT; perf-summary.py then prints the medians.
#
#   perf-pair.sh server lat|bw                    on the host that listens
#   perf-pair.sh client lat|bw <server address>   on the host that connects
#
# Settings (environment):
#   PERF       the rdmany_perf binary (default: rdmany_perf on PATH)
#   DEV        the verbs device of this end of the cable (rdmany_perf -d); required
#   PORT       TCP port of rdmany_perf's control connection (default 18515)
#   ROUNDS     runs (default 5)
#   GAP        client: seconds between the end of one run and the start of the next
#              (default 16: toward an AMD USB4 host, read the root README.md first)
#   WAIT       client: seconds before each run, so that the server listens (default 2)
#   SIZES      message sizes (default: lat 8,4096,51200,1048576; bw 52429,1048576)
#   ITERS      -n (default: lat 20000, bw 2000)
#   SWAP=1     -R at this end (give it at both ends): the server sends in bw, the
#              connecting end echoes in lat
#   OUT        folder for the outputs (default perf-out)
#   EXTRA      more rdmany_perf options, given as they are (client and server)
#
# Settings that rdmany_perf's library reads, given in the environment as they are:
#   RDMANY_TB_MODE=ring       Mac: ring mode (default kernel-mediated)
#   RDMANY_LANES=- | -,11     one ring pair per cable, or two (set at both ends)
#   RDMANY_TB_DOORBELL=post|ioctl|map   Linux: trust levels 0 (default), 1, 2
#
# Every latency run checks every payload word (-v). The script stops at the first run
# that does not end with status 0.

set -u

role=${1:-}
test=${2:-}
case "$role:$test" in
server:lat|server:bw|client:lat|client:bw) ;;
*) echo "usage: $0 server lat|bw | client lat|bw <server address>" >&2; exit 2 ;;
esac
addr=
if [ "$role" = client ]; then
	addr=${3:-}
	[ -n "$addr" ] || { echo "$0: the client needs the server's address" >&2; exit 2; }
fi

PERF=${PERF:-rdmany_perf}
DEV=${DEV:-}
PORT=${PORT:-18515}
ROUNDS=${ROUNDS:-5}
GAP=${GAP:-16}
WAIT=${WAIT:-2}
OUT=${OUT:-perf-out}
EXTRA=${EXTRA:-}
SWAP=${SWAP:-0}

[ -n "$DEV" ] || { echo "$0: DEV must name this end's verbs device (ibv_devices lists them)" >&2; exit 2; }
command -v "$PERF" > /dev/null 2>&1 || [ -x "$PERF" ] || { echo "$0: no rdmany_perf at '$PERF' (set PERF)" >&2; exit 2; }

if [ "$test" = lat ]; then
	SIZES=${SIZES:-8,4096,51200,1048576}
	ITERS=${ITERS:-20000}
	topts="-v -w 500"
else
	SIZES=${SIZES:-52429,1048576}
	ITERS=${ITERS:-2000}
	topts=""
fi
swap=
[ "$SWAP" = 1 ] && swap=-R

mkdir -p "$OUT" || exit 1
stamp=$(date -u +%Y%m%dT%H%M%SZ)
{
	echo "# perf-pair.sh $role $test, started $stamp"
	echo "# DEV=$DEV PORT=$PORT ROUNDS=$ROUNDS SIZES=$SIZES ITERS=$ITERS SWAP=$SWAP EXTRA=$EXTRA"
	env | grep -E '^RDMANY_' | sort | sed 's/^/# /'
	uname -sr | sed 's/^/# system: /'
} > "$OUT/settings-$role-$test-$stamp.txt"

r=1
while [ "$r" -le "$ROUNDS" ]; do
	f="$OUT/$test-$role-$stamp-$r.txt"
	if [ "$role" = server ]; then
		# a server serves one client and ends
		# shellcheck disable=SC2086
		"$PERF" "$test" -d "$DEV" -p "$PORT" $swap $EXTRA > "$f" 2>&1
	else
		[ "$r" -gt 1 ] && sleep "$GAP"
		sleep "$WAIT"
		# shellcheck disable=SC2086
		"$PERF" "$test" -d "$DEV" -p "$PORT" -n "$ITERS" -s "$SIZES" $topts $swap $EXTRA "$addr" > "$f" 2>&1
	fi
	st=$?
	if [ "$st" != 0 ] || ! grep -q '^I done' "$f"; then
		echo "$0: round $r ended with status $st (output in $f); stopping" >&2
		exit 1
	fi
	echo "round $r of $ROUNDS: $f"
	r=$((r + 1))
done
echo "done; summary: python3 -I $(dirname "$0")/perf-summary.py $OUT/$test-$role-$stamp-*.txt"
