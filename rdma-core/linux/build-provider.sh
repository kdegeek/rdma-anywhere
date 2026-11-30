#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# rdma-core/linux/build-provider.sh <rdma-core build tree> <rdma-core source tree> <output directory>
#
# The provider `rdmany` for one rdma-core generation, in two forms, from one engine and one glue:
#   - the plug-in the stock shared libibverbs loads: librdmany-rdmav<N>.so (N from the build tree)
#   - a static set for a host that has no rdma-core (a minimal system, for instance): the stock library of that
#     build tree with the provider linked in, as static programs: the stock examples ibv_devices,
#     ibv_devinfo, ibv_uc_pingpong, ibv_rc_pingpong, ibv_asyncwatch; the benchmark (rdmany_perf, the library's rdmany_perf
#     compiled unchanged against the stock header); rdmany_devtest; and scenarios (the engine's two-host scenarios,
#     tests/rdmany/engine/test_verbs.c unchanged, through this library and the provider on the module's software cable:
#     the Linux section of tests/rdmany/verbs/scenarios.c); and policy (tests/rdmany/verbs/policy.c: the
#     provider's policy for a failed queue pair under each RDMANY_ON_LINK_LOSS, run anywhere, no device needed).
# The engine is the library's own sources (rdmany/engine), compiled as they are with the third way to reach
# rings switched on, then made one object whose `ibv_*` entry points are renamed `eng_ibv_*` and whose
# other symbols are made local, so that it can live beside the stock library in one process.
# Nothing is installed.
set -eu
B=${1:?rdma-core build tree}; S=${2:?rdma-core source tree}; O=${3:?output directory}
HERE=$(cd "$(dirname "$0")" && pwd); T=$(cd "$HERE/../.." && pwd)
for f in "$B/lib/statics/libibverbs.a" "$B/util/librdma_util.a" "$B/ccan/libccan.a"; do
	[ -f "$f" ] || { echo "$0: $f is missing: configure rdma-core with -DENABLE_STATIC=1 and build it" >&2; exit 2; }
done
mkdir -p "$O/eng"
N=$(sed -n 's/^set(IBVERBS_PABI_VERSION "\([0-9]*\)").*/\1/p' "$S/CMakeLists.txt")

# the engine
ECF="-O2 -g -std=gnu11 -Wall -Wextra -fPIC -I$T/rdmany/include -I$T/phy/thunderbolt/linux/user -I$T/rdmany/sys/linux/uapi -pthread -DRDMANY_TB_RC"
objs=""
for f in rdmany/engine/transport rdmany/engine/verbs_front phy/sim/backend_sim rdmany/engine/rxpool rdmany/engine/backend_link \
	 phy/thunderbolt/linux/user/tb_link_linux rdmany/engine/link_route phy/sim/link_sim rdmany/engine/link_stripe; do
	b=$(basename "$f")
	cc $ECF -c "$T/$f.c" -o "$O/eng/$b.o"
	objs="$objs $O/eng/$b.o"
done
ld -r -o "$O/eng/eng.raw.o" $objs
nm -g --defined-only "$O/eng/eng.raw.o" | awk '$3 ~ /^ibv_/ {print $3, "eng_" $3}' > "$O/eng/rename.txt"
{ awk '{print $2}' "$O/eng/rename.txt"; echo rdmany_verbs_device_add; echo rdmany_verbs_device_del; echo rdmany_backend_tb; echo rdmany_backend_tb_lanes; echo rdmany_backend_tb_route; echo rdmany_verbs_reg_mr_key; echo rdmany_verbs_create_qp_num; echo rdmany_verbs_cq_pending; echo rdmany_verbs_qp_settle; echo rdmany_link_pass_hook; echo rdmany_quiet_close_default; echo rdmany_link_tb_linux_dev_cables; echo rdmany_link_linux_rc_name; echo rdmany_connect_timeout_default_ms; echo rdmany_peer_wait_default_ms; echo rdmany_link_lost_hook; echo rdmany_qp_failed_hook; echo rdmany_link_keepalive_direct_default; echo rdmany_link_keepalive_timeout_default_ms; echo rdmany_debug_helper_stats; } > "$O/eng/keep.txt"
objcopy --redefine-syms="$O/eng/rename.txt" --keep-global-symbols="$O/eng/keep.txt" "$O/eng/eng.raw.o" "$O/eng/eng.o"

# the glue, and the plug-in
# (the engine's own include directory comes after rdma-core's: <infiniband/verbs.h> is the stock one here)
CF="-std=gnu11 -O2 -g -Wall -Wno-unused-parameter -Wno-missing-field-initializers -fPIC -I$B/include -I$T/rdmany/sys/linux/uapi -I$T/phy/thunderbolt/linux/user -I$T/rdmany/include"
# the glue is two files: the one that is the same on every system, and this system's side of its seam
cc $CF -c "$T/rdmany/verbs/provider.c" -o "$O/provider_common.o"
cc $CF -c "$T/rdmany/sys/linux/provider_linux.c" -o "$O/provider_linux.o"
ld -r -o "$O/provider.o" "$O/provider_common.o" "$O/provider_linux.o"
cc -shared -o "$O/librdmany-rdmav$N.so" "$O/provider.o" "$O/eng/eng.o" -Wl,--no-undefined -L"$B/lib" -libverbs -lpthread -lm

# the static set. The build tree's lib/libibverbs.a is the "distributable" form, whose private provider
# interface was made local: the provider cannot link to it. lib/statics/ holds the same library before that.
L="$O/provider.o $O/eng/eng.o $B/lib/statics/libibverbs.a $B/util/librdma_util.a $B/ccan/libccan.a -lpthread -lm -ldl"
E=$S/libibverbs/examples
cc $CF -static -o "$O/ibv_devices" "$E/device_list.c" $L
cc $CF -static -o "$O/ibv_devinfo" "$E/devinfo.c" $L
cc $CF -static -o "$O/ibv_uc_pingpong" "$E/uc_pingpong.c" "$E/pingpong.c" $L
cc $CF -static -o "$O/ibv_rc_pingpong" "$E/rc_pingpong.c" "$E/pingpong.c" $L
cc $CF -static -o "$O/ibv_asyncwatch" "$E/asyncwatch.c" $L
cc $CF -static -o "$O/rdmany_devtest" "$T/tools/diag/rdmany_devtest.c" $L
cc $CF -static -o "$O/rdmany_perf" "$T/tools/diag/rdmany_perf.c" $L
cc $CF -static -o "$O/scenarios" "$T/tests/rdmany/verbs/scenarios.c" $L
# the provider's policy for a failed queue pair, checked with no device (the glue is compiled into it whole)
cc $CF -static -o "$O/policy" "$T/tests/rdmany/verbs/policy.c" "$O/provider_linux.o" "$O/eng/eng.o" \
	$B/lib/statics/libibverbs.a $B/util/librdma_util.a $B/ccan/libccan.a -lpthread -lm -ldl
ls -la "$O"/librdmany-rdmav$N.so "$O"/ibv_uc_pingpong "$O"/rdmany_perf "$O"/rdmany_devtest "$O"/scenarios "$O"/policy | awk '{print $5, $9}'
