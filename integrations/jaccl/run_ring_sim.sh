#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# run_ring_sim.sh - run a JACCL program on a ring of N simulated hosts joined by
# cables, each rank a node of the routed backend (the engine's design notes, section
# 15): neighbours talk on their cable, the others through the hosts in between.
# All on this machine, one process per rank.
#
# Usage:
#   run_ring_sim.sh [-n ranks] [-k mesh|ring] [-w] [-t seconds] [-s] [program [args...]]
#
#   -n  number of ranks = nodes of the ring (default 4; 3 is a triangle)
#   -k  mesh (default): JACCL's mesh group, every pair by its shortest path,
#       relayed where the two are not neighbours;
#       ring: JACCL's ring group, neighbours only (nothing is relayed)
#   -w  mesh: two wires for a pair with two paths of the same length (the
#       opposite node of an even ring)
#   -t  timeout per process in seconds (default 900)
#   -s  the program is a static build (JACCL_STATIC_VERBS)
#   program defaults to $BUILD/cmake/jaccl_allreduce_bench.
#
# Environment: BUILD, RDMANY_ENGINE_LIB as in run_sim.sh; RDMANY_ROUTE_RELAY,
# RDMANY_ROUTE_WINDOW, RDMANY_LINK_ZC, RDMANY_EAGER, RDMANY_DEBUG, JACCL_RING
# are passed through to every rank.
#
# Node k (rank k - 1) holds the simulated ports 10k (cable 0, to node k - 1) and
# 10k + 1 (cable 1, to node k + 1). The device matrix comes from ring_matrix.py.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
BUILD="${BUILD:?set BUILD to the JACCL build directory}"
RDMANY_ENGINE_LIB="${RDMANY_ENGINE_LIB:-$ROOT/build/engine}"

nranks=4
kind=mesh
wires=1
tmo=900
static=0
while getopts n:k:wt:s opt; do
  case "$opt" in
    n) nranks="$OPTARG" ;;
    k) kind="$OPTARG" ;;
    w) wires=2 ;;
    t) tmo="$OPTARG" ;;
    s) static=1 ;;
    *) sed -n "2,26p" "$0"; exit 2 ;;
  esac
done
shift $((OPTIND - 1))
[ $# -gt 0 ] || set -- "$BUILD/cmake/jaccl_allreduce_bench"
prog="$1"; shift
[ -x "$prog" ] || { echo "run_ring_sim.sh: no program $prog" >&2; exit 2; }

nodes=$(seq -s, 1 "$nranks")
group=""
k=1
while [ $k -le "$nranks" ]; do
  next=$((k % nranks + 1))
  group="$group${group:+,}$((k * 10 + 1)),$((next * 10))"
  k=$((k + 1))
done
export RDMANY_SIM_GROUP="$group" RDMANY_BACKEND=sim-route RDMANY_NODES="$nodes"

simdir="/dev/shm/jaccl-ring-$$"
logs=$(mktemp -d /tmp/jaccl-ring-logs.XXXXXX)
pids=""
cleanup() {
  for p in $pids; do kill "$p" 2>/dev/null; done
  rm -rf "$simdir" "$logs"
}
trap cleanup EXIT INT TERM
rm -rf "$simdir"

matrix="$logs/devices.json"
python3 "$HERE/ring_matrix.py" --ring "$nodes" --kind "$kind" --wires "$wires" --show > "$matrix" 2> "$logs/paths" ||
  { cat "$logs/paths" >&2; exit 2; }

coord="127.0.0.1:$((20000 + $$ % 20000))"
echo "# run_ring_sim: $nranks ranks on a ring, $kind, cables $group, coordinator $coord"
echo "# run_ring_sim: $prog $*"
sed 's/^/# run_ring_sim: /' "$logs/paths"
echo "# run_ring_sim: devices $(cat "$matrix")"

k=1
while [ $k -le "$nranks" ]; do
  rank=$((k - 1))
  if [ "$static" = 1 ]; then lib=""; else lib="JACCL_RDMA_LIBRARY=$RDMANY_ENGINE_LIB/librdmany-engine.so"; fi
  env $lib RDMANY_SIM="$simdir:$((k * 10)),$((k * 10 + 1))" RDMANY_NODE=$k JACCL_RANK=$rank \
      JACCL_IBV_DEVICES="$matrix" JACCL_COORDINATOR="$coord" \
      timeout -k 5 "$tmo" "$prog" "$@" > "$logs/rank$rank" 2>&1 &
  pids="$pids $!"
  k=$((k + 1))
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
  echo "== rank $rank (node $((rank + 1)))"
  cat "$logs/rank$rank"
  rank=$((rank + 1))
done
[ "$rc" = 0 ] && echo "# run_ring_sim: all ranks OK" || echo "# run_ring_sim: FAILURE"
exit "$rc"
