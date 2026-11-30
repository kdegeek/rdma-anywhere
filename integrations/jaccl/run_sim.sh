#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# run_sim.sh - run a JACCL program on N ranks over the librdmany-engine simulation
# backend, one process per simulated card port, all on this machine.
#
# Usage:
#   run_sim.sh [-n ranks] [-t seconds] [-s] [program [args...]]
#
#   -n  number of ranks (default 2). Card ports: RDMANY_SIM_GROUP if set,
#       else 1,2 for two ranks and 1,2,...,N otherwise.
#   -t  timeout per process in seconds (default 900).
#   -s  the program is a static build (JACCL_STATIC_VERBS): verbs are linked
#       in, JACCL_RDMA_LIBRARY is not used.
#   program defaults to $BUILD/cmake/jaccl_allreduce_bench.
#
# Environment:
#   BUILD       JACCL build directory (required, as given to build.sh)
#   RDMANY_ENGINE_LIB directory of librdmany-engine.so (default: build/engine of the repository)
#   WIRES       devices per peer in the matrix (default 1; 2 gives
#               ["rdmany0","rdmany0"], i.e. two queue pairs per pair of ranks)
#   RDMANY_SIM_CAPS, RDMANY_SIM_MODEL, RDMANY_SIM_WIRE, RDMANY_DEBUG,
#   JACCL_RING are passed through to every rank.
#
# What it does: makes a fresh simulation directory under /dev/shm, writes the
# JACCL device matrix (every peer reached through the one device "rdmany0"; the
# peer is told apart by its GID, exchanged over JACCL's TCP side channel),
# starts rank 0 (the coordinator, 127.0.0.1:<port>) and the other ranks under
# `timeout`, waits for all of them, prints each rank's output and exit status,
# and removes the simulation directory. Exit status 0 only if every rank
# exited 0.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
BUILD="${BUILD:?set BUILD to the JACCL build directory}"
RDMANY_ENGINE_LIB="${RDMANY_ENGINE_LIB:-$ROOT/build/engine}"

nranks=2
tmo=900
static=0
while getopts n:t:s opt; do
  case "$opt" in
    n) nranks="$OPTARG" ;;
    t) tmo="$OPTARG" ;;
    s) static=1 ;;
    *) sed -n "2,29p" "$0"; exit 2 ;;
  esac
done
shift $((OPTIND - 1))
[ $# -gt 0 ] || set -- "$BUILD/cmake/jaccl_allreduce_bench"
prog="$1"; shift
[ -x "$prog" ] || { echo "run_sim.sh: no program $prog" >&2; exit 2; }

if [ -z "${RDMANY_SIM_GROUP:-}" ]; then
  if [ "$nranks" = 2 ]; then RDMANY_SIM_GROUP=1,2
  else RDMANY_SIM_GROUP=$(seq -s, 1 "$nranks"); fi
fi
export RDMANY_SIM_GROUP RDMANY_BACKEND=shm
ports=$(echo "$RDMANY_SIM_GROUP" | tr ',' ' ')
[ "$(echo $ports | wc -w)" = "$nranks" ] ||
  { echo "run_sim.sh: RDMANY_SIM_GROUP=$RDMANY_SIM_GROUP does not list $nranks ports" >&2; exit 2; }

simdir="/dev/shm/jaccl-sim-$$"
logs=$(mktemp -d /tmp/jaccl-sim-logs.XXXXXX)
pids=""
cleanup() {
  for p in $pids; do kill "$p" 2>/dev/null; done
  rm -rf "$simdir" "$logs"
}
trap cleanup EXIT INT TERM
rm -rf "$simdir"

# Device matrix: null on the diagonal, "rdmany0" everywhere else.
matrix="$logs/devices.json"
{
  printf '['
  i=0
  while [ $i -lt "$nranks" ]; do
    [ $i -gt 0 ] && printf ','
    printf '['
    j=0
    while [ $j -lt "$nranks" ]; do
      [ $j -gt 0 ] && printf ','
      if [ $i = $j ]; then printf 'null'
      elif [ "${WIRES:-1}" = 1 ]; then printf '"rdmany0"'
      else printf '['; seq -s, "${WIRES}" | sed 's/[0-9]*/"rdmany0"/g' | tr -d '\n'; printf ']'; fi
      j=$((j + 1))
    done
    printf ']'
    i=$((i + 1))
  done
  printf ']\n'
} > "$matrix"

coord="127.0.0.1:$((20000 + $$ % 20000))"
echo "# run_sim: $nranks ranks, ports $RDMANY_SIM_GROUP, caps ${RDMANY_SIM_CAPS:-default}," \
     "model ${RDMANY_SIM_MODEL:-default}, coordinator $coord"
echo "# run_sim: $prog $*"
echo "# run_sim: devices $(cat "$matrix")"

rank=0
for port in $ports; do
  if [ "$static" = 1 ]; then lib=""; else lib="JACCL_RDMA_LIBRARY=$RDMANY_ENGINE_LIB/librdmany-engine.so"; fi
  env $lib RDMANY_SIM="$simdir:$port" JACCL_RANK=$rank \
      JACCL_IBV_DEVICES="$matrix" JACCL_COORDINATOR="$coord" \
      timeout -k 5 "$tmo" "$prog" "$@" > "$logs/rank$rank" 2>&1 &
  pids="$pids $!"
  rank=$((rank + 1))
done

rc=0
rank=0
for p in $pids; do
  wait "$p"; r=$?
  echo "rank $rank rc=$r" >> "$logs/rank$rank"
  [ "$r" = 0 ] || rc=1
  rank=$((rank + 1))
done
pids=""

rank=0
while [ $rank -lt "$nranks" ]; do
  echo "== rank $rank (port $(echo $ports | cut -d' ' -f$((rank + 1))))"
  cat "$logs/rank$rank"
  rank=$((rank + 1))
done
[ "$rc" = 0 ] && echo "# run_sim: all ranks OK" || echo "# run_sim: FAILURE"
exit "$rc"
