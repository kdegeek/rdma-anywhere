#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# build-static-provider.sh <rdma-core build tree> <output directory of rdma-core/linux/build-provider.sh> <JACCL lib source> <json source>
#
# JACCL's C++ programs (MLX's RDMA collectives) through the STOCK verbs library and the provider, as static
# programs for a host that has no rdma-core (a minimal system, for instance): JACCL is compiled against the stock
# <infiniband/verbs.h> of that build tree, with its verbs taken by address (JACCL_STATIC_VERBS, from this
# project's JACCL patch) instead of dlopen, and linked with the stock static libibverbs and the provider
# (the glue and the engine object rdma-core/linux/build-provider.sh made). Output: <output directory>/jaccl/<name>.rdmany.
# <JACCL lib source> is the patched copy of mlx/distributed/jaccl/lib that integrations/jaccl/build.sh uses;
# <json source> an extracted nlohmann json (single_include/nlohmann/json.hpp).
# On a host with rdma-core installed nothing of this is needed: JACCL built against the system's verbs
# header opens libibverbs.so.1 by name (JACCL_RDMA_LIBRARY) and the stock library loads the plug-in.
set -eu
B=${1:?rdma-core build tree}; O=${2:?output directory of rdma-core/linux/build-provider.sh}; J=${3:?JACCL lib source}; N=${4:?json source}
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$O/provider.o" ] && [ -f "$O/eng/eng.o" ] || { echo "run rdma-core/linux/build-provider.sh first" >&2; exit 1; }
[ -f "$N/single_include/nlohmann/json.hpp" ] || { echo "no json.hpp under $N" >&2; exit 1; }
mkdir -p "$O/jaccl/obj"
CXF="-O3 -DNDEBUG -std=c++20 -Wno-deprecated-enum-enum-conversion -I$B/include -I$J -I$N/single_include/nlohmann -DJACCL_STATIC_VERBS"
pids=""
for f in tcp rdma mesh ring jaccl; do
	g++ $CXF -c "$J/jaccl/$f.cpp" -o "$O/jaccl/obj/$f.o" &
	pids="$pids $!"
done
for p in $pids; do wait "$p"; done
L="$O/provider.o $O/eng/eng.o $B/lib/statics/libibverbs.a $B/util/librdma_util.a $B/ccan/libccan.a -pthread -lm -ldl"
for src in "$J/examples/minimal_barrier.cpp" "$J/examples/allreduce_bench.cpp" "$HERE/allreduce_pctl.cpp"; do
	name="jaccl_$(basename "$src" .cpp)"
	g++ $CXF -static "$src" "$O"/jaccl/obj/*.o $L -o "$O/jaccl/$name.rdmany" 2>&1 | grep -v "getaddrinfo\|statically linked applications\|in function" || true
done
ls -la "$O"/jaccl/*.rdmany | awk '{print $5, $9}'
