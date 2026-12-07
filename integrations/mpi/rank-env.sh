#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# rank-env.sh [--devices <d0>,<d1>,...] [--fi-addrs <a0>,<a1>,...] <program> [arguments...]
#
# Starts one MPI rank with the settings of its own index; give it to mpirun or mpiexec in place of the
# program, and it runs once per rank:
#   --devices   rank r uses the r-th device of the list: UCX_NET_DEVICES=<device>:1 (UCX) and
#               FI_RDMANY_DEVICES=<device> (the libfabric provider). On one host over the software cable,
#               the cable's two ends; between hosts, the device of the cable that joins each rank's host to
#               the other (the names can differ from host to host: ibv_devices lists them).
#   --fi-addrs  rank r's set-up address for the libfabric provider, FI_RDMANY_ADDR: an IPv4 address of that
#               rank's own host that the other hosts reach (127.0.0.1 when every rank is on one host). Not needed
#               when the device has a designated address (README.md).
# The rank's index comes from OMPI_COMM_WORLD_RANK (Open MPI), PMI_RANK (MPICH) or PMIX_RANK. The lists are
# indexed by rank, so place rank r on host r (Open MPI: -H <host0>,<host1> --map-by node; MPICH: -hosts
# <host0>,<host1> -ppn 1). The stack limit is raised to its hard limit (WRF needs a large stack), and the open-file
# limit to 4096 where it is lower (macOS's default is 256).
set -eu
devices= addrs=
while [ $# -gt 0 ]; do
	case $1 in
	--devices) devices=${2:?}; shift 2 ;;
	--fi-addrs) addrs=${2:?}; shift 2 ;;
	--) shift; break ;;
	-*) echo "rank-env.sh: unknown option $1" >&2; exit 2 ;;
	*) break ;;
	esac
done
[ $# -ge 1 ] || { echo "usage: rank-env.sh [--devices d0,d1,...] [--fi-addrs a0,a1,...] <program> [arguments...]" >&2; exit 2; }
rank=${OMPI_COMM_WORLD_RANK:-${PMI_RANK:-${PMIX_RANK:-}}}
[ -n "$rank" ] || { echo "rank-env.sh: no rank index (OMPI_COMM_WORLD_RANK, PMI_RANK, PMIX_RANK): start it from mpirun or mpiexec" >&2; exit 2; }
pick() { # list index -> the item, or nothing
	echo "$1" | tr ',' '\n' | sed -n "$(($2 + 1))p"
}
if [ -n "$devices" ]; then
	dev=$(pick "$devices" "$rank")
	[ -n "$dev" ] || { echo "rank-env.sh: rank $rank has no device in '$devices'" >&2; exit 2; }
	export UCX_NET_DEVICES="$dev:1" FI_RDMANY_DEVICES="$dev"
fi
if [ -n "$addrs" ]; then
	addr=$(pick "$addrs" "$rank")
	[ -n "$addr" ] || { echo "rank-env.sh: rank $rank has no address in '$addrs'" >&2; exit 2; }
	export FI_RDMANY_ADDR="$addr"
fi
ulimit -s unlimited 2>/dev/null || ulimit -s "$(ulimit -H -s)" 2>/dev/null || true
# open files: at least 4096 where the soft limit is lower (macOS's default is 256; the provider and the MPI open many)
n=$(ulimit -n 2>/dev/null || echo 0)
case "$n" in unlimited) ;; *) [ "$n" -ge 4096 ] 2>/dev/null || ulimit -n 4096 2>/dev/null || ulimit -n "$(ulimit -H -n)" 2>/dev/null || true ;; esac
exec "$@"
