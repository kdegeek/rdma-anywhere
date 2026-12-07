#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# rdma-core/linux/build-provider.sh <rdma-core build tree> <rdma-core source tree> <output directory>
#
# The provider `rdmany` for one rdma-core generation, in two forms, from one engine and one glue:
#   - the plug-in the stock shared libibverbs loads: librdmany-rdmav<N>.so (N from the build tree)
#   - a static set for a host that has no rdma-core (a minimal system, for instance): the stock library of that
#     build tree with the provider linked in, as static programs: the stock examples ibv_devices,
#     ibv_devinfo, ibv_uc_pingpong, ibv_rc_pingpong, ibv_srq_pingpong, ibv_asyncwatch; the benchmark (rdmany_perf, the library's rdmany_perf
#     compiled unchanged against the stock header); rdmany_devtest; rdmany_devinfo (everything about the devices, read-only);
#     and scenarios (the engine's two-host scenarios,
#     tests/rdmany/engine/test_verbs.c unchanged, through this library and the provider on the module's software cable:
#     the Linux section of tests/rdmany/verbs/scenarios.c); and policy (tests/rdmany/verbs/policy.c: the
#     provider's policy for a failed queue pair under each RDMANY_ON_LINK_LOSS, run anywhere, no device needed).
# The engine is the library's own sources (rdmany/engine), compiled as they are with the third way to reach
# rings switched on, then made one object whose `ibv_*` entry points are renamed `eng_ibv_*` and whose
# other symbols are made local, so that it can live beside the stock library in one process.
# RDMANY_ENGINE_CFLAGS: more flags for the engine's sources, for example -DRDMANY_TESTING for a testing set whose
# links read the suite's faults on frames received (RDMANY_TB_LINK_DAMAGE, RDMANY_TB_LINK_DROP: stage R2's
# hardware gates, phy/thunderbolt/linux/user/tb_link_linux.c); never for a set that is used otherwise.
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
ECF="-O2 -g -std=gnu11 -Wall -Wextra -fPIC -I$T/rdmany/include -I$T/phy/thunderbolt/linux/user -I$T/rdmany/sys/linux/uapi -pthread -DRDMANY_TB_RC ${RDMANY_ENGINE_CFLAGS:-}"
objs=""
for f in rdmany/engine/transport rdmany/engine/verbs_front phy/sim/backend_sim rdmany/engine/rxpool rdmany/engine/backend_link \
	 phy/thunderbolt/linux/user/tb_link_linux rdmany/engine/link_route phy/sim/link_sim rdmany/engine/link_stripe rdmany/engine/link_loop; do
	b=$(basename "$f")
	cc $ECF -c "$T/$f.c" -o "$O/eng/$b.o"
	objs="$objs $O/eng/$b.o"
done
ld -r -o "$O/eng/eng.raw.o" $objs
nm -g --defined-only "$O/eng/eng.raw.o" | awk '$3 ~ /^ibv_/ {print $3, "eng_" $3}' > "$O/eng/rename.txt"
{ awk '{print $2}' "$O/eng/rename.txt"; echo rdmany_verbs_device_add; echo rdmany_verbs_device_del; echo rdmany_backend_tb; echo rdmany_backend_tb_lanes; echo rdmany_backend_tb_route; echo rdmany_backend_tbloop; echo rdmany_verbs_reg_mr_key; echo rdmany_verbs_reg_mr_key_iova; echo rdmany_verbs_query_rma; echo rdmany_verbs_qp_error_gen; echo rdmany_verbs_qp_fail_cause; echo rdmany_verbs_create_qp_num; echo rdmany_verbs_post_recv_dead; echo rdmany_verbs_post_srq_recv_dead; echo rdmany_verbs_cq_pending; echo rdmany_verbs_qp_settle; echo rdmany_verbs_glue_settles; echo rdmany_verbs_send_ops_flags; echo rdmany_verbs_qp_ex_enable; echo rdmany_verbs_qp_commit_at_post; echo rdmany_link_armed; echo rdmany_link_arm; echo rdmany_link_disarm; echo rdmany_link_pass_hook; echo rdmany_quiet_close_default; echo rdmany_link_tb_linux_dev_cables; echo rdmany_link_linux_rc_name; echo rdmany_connect_timeout_default_ms; echo rdmany_peer_wait_default_ms; echo rdmany_link_lost_hook; echo rdmany_qp_failed_hook; echo rdmany_qp_event_hook; echo rdmany_srq_event_hook; echo rdmany_link_keepalive_direct_default; echo rdmany_link_keepalive_timeout_default_ms; echo rdmany_debug_helper_stats; echo rdmany_verbs_create_ah_on; echo rdmany_ah_map_hook; echo rdmany_debug_dgram_stats; echo rdmany_verbs_dgram_stats_dev; } > "$O/eng/keep.txt"
objcopy --redefine-syms="$O/eng/rename.txt" --keep-global-symbols="$O/eng/keep.txt" "$O/eng/eng.raw.o" "$O/eng/eng.o"

# the glue, and the plug-in
# (the engine's own include directory comes after rdma-core's: <infiniband/verbs.h> is the stock one here)
CF="-std=gnu11 -O2 -g -Wall -Wno-unused-parameter -Wno-missing-field-initializers -fPIC -I$B/include -I$T/rdmany/sys/linux/uapi -I$T/phy/thunderbolt/linux/user -I$T/rdmany/include"
# rdma-core's private provider interface changed ibv_cmd_get_context(): newer trees take a file descriptor array
# (struct ibv_fd_arr *) between the command and the response, older ones (Debian 13's, for one) do not. A test
# compile against this tree's driver.h tells the two apart; the glue's one call takes its form from the answer.
printf '#include <config.h>\n#include <infiniband/driver.h>\nint rdmany_probe(struct verbs_context *c, struct ibv_get_context *g, struct ib_uverbs_get_context_resp *r) { return ibv_cmd_get_context(c, g, sizeof(*g), NULL, r, sizeof(*r)); }\n' > "$O/get-context-probe.c"
if cc $CF -fsyntax-only "$O/get-context-probe.c" 2>/dev/null; then FDARR=1; else FDARR=0; fi
echo "rdma-core tree $S: ibv_cmd_get_context $([ $FDARR = 1 ] && echo 'takes' || echo 'does not take') a file descriptor array (RDMANY_CMD_GET_CONTEXT_FD_ARR=$FDARR)"
CF="$CF -DRDMANY_CMD_GET_CONTEXT_FD_ARR=$FDARR"
# the glue is two files: the one that is the same on every system, and this system's side of its seam
cc $CF -c "$T/rdmany/verbs/provider.c" -o "$O/provider_common.o"
cc $CF -c "$T/rdmany/sys/linux/provider_linux.c" -o "$O/provider_linux.o"
ld -r -o "$O/provider.o" "$O/provider_common.o" "$O/provider_linux.o"
# its name as its SONAME, so that a library can find it loaded with dlopen(name, RTLD_NOLOAD); the functions of
# rdmany/include/rdmanydv.h each in its version node
printf 'RDMANYDV_1 {\n\tglobal:\n\t\trdmanydv_qp_reads_status;\n\t\trdmanydv_qp_failure;\n\t\trdmanydv_set_join_devs;\n};\n' > "$O/rdmanydv.map"
cc -shared -o "$O/librdmany-rdmav$N.so" -Wl,-soname,"librdmany-rdmav$N.so" -Wl,--version-script,"$O/rdmanydv.map" \
	"$O/provider.o" "$O/eng/eng.o" -Wl,--no-undefined -L"$B/lib" -libverbs -lpthread -lm

# the static set. The build tree's lib/libibverbs.a is the "distributable" form, whose private provider
# interface was made local: the provider cannot link to it. lib/statics/ holds the same library before that.
L="$O/provider.o $O/eng/eng.o $B/lib/statics/libibverbs.a $B/util/librdma_util.a $B/ccan/libccan.a -lpthread -lm -ldl"
E=$S/libibverbs/examples
cc $CF -static -o "$O/ibv_devices" "$E/device_list.c" $L
cc $CF -static -o "$O/ibv_devinfo" "$E/devinfo.c" $L
cc $CF -static -o "$O/ibv_uc_pingpong" "$E/uc_pingpong.c" "$E/pingpong.c" $L
cc $CF -static -o "$O/ibv_rc_pingpong" "$E/rc_pingpong.c" "$E/pingpong.c" $L
cc $CF -static -o "$O/ibv_srq_pingpong" "$E/srq_pingpong.c" "$E/pingpong.c" $L
cc $CF -static -o "$O/ibv_asyncwatch" "$E/asyncwatch.c" $L
cc $CF -static -o "$O/rdmany_devtest" "$T/tools/diag/rdmany_devtest.c" $L
cc $CF -static -o "$O/rdmany_devinfo" "$T/tools/diag/rdmany_devinfo.c" $L
cc $CF -static -o "$O/rdmany_perf" "$T/tools/diag/rdmany_perf.c" $L
cc $CF -static -o "$O/scenarios" "$T/tests/rdmany/verbs/scenarios.c" $L
# the provider's policy for a failed queue pair, checked with no device (the glue is compiled into it whole)
cc $CF -static -o "$O/policy" "$T/tests/rdmany/verbs/policy.c" "$O/provider_linux.o" "$O/eng/eng.o" \
	$B/lib/statics/libibverbs.a $B/util/librdma_util.a $B/ccan/libccan.a -lpthread -lm -ldl
# what is built to be used names none of the test switches and entry points that make the library forge what it sends
# or turn the receive-window checks off, or keep at a context's close what the close must end, or bring back an earlier
# rule for a run that must fail, or slow a lane's close down, or change when a hello goes (RDMANY_TESTING only,
# rdmany/engine/Makefile's test program; the scenarios program names some of them
# in its own test code, and is left out). A testing set (RDMANY_ENGINE_CFLAGS with -DRDMANY_TESTING: stage R2's
# hardware gates) carries them on purpose: the check is skipped for it, with a line, and holds for every other build.
testing=0
for w in ${RDMANY_ENGINE_CFLAGS:-}; do
	case $w in -DRDMANY_TESTING|-DRDMANY_TESTING=*) testing=1 ;; esac
done
if [ "$testing" = 1 ]; then
	echo "rdma-core/linux/build-provider.sh: a testing set (RDMANY_ENGINE_CFLAGS defines RDMANY_TESTING): its test switches are meant to be there, not checked; never use it otherwise"
else
	for f in "$O/eng/eng.o" "$O/librdmany-rdmav$N.so" "$O/ibv_rc_pingpong" "$O/ibv_uc_pingpong" "$O/rdmany_devtest" "$O/rdmany_devinfo" "$O/rdmany_perf"; do
		for n in RDMANY_TEST_IMM_FORGE RDMANY_TEST_RMA_SEGKEY RDMANY_TEST_RMA_CUT_AT rdmany_debug_qp_store rdmany_chan_debug_store \
			RDMANY_TEST_WIN_KEEP_PEER RDMANY_TEST_WIN_ANYWHERE RDMANY_TEST_PLACE_ANY_SESSION \
			RDMANY_TEST_CLOSE_KEEPS_QPS RDMANY_TEST_END_KEEPS_COUNT RDMANY_TEST_PASS_WAITS \
			RDMANY_TEST_KEEP_FREED rdmany_test_keep_freed rdmany_chan_test_node_closed rdmany_verbs_debug_walk_destroyed \
			rdmany_verbs_debug_walk_closed rdmany_debug_prog_period_naps RDMANY_TEST_HELD_TAKEN_FAILS \
			RDMANY_TEST_RECV_UNHEARD_WAITS RDMANY_TEST_TB_MUTE RDMANY_TEST_EXIT_ANY_PID \
			RDMANY_TEST_EXIT_LOCK_UNBOUNDED RDMANY_TEST_BUSY_OLD RDMANY_TEST_BUSY_LANES RDMANY_FAULT_SEED \
			RDMANY_TEST_MARGINAL_ANY RDMANY_TEST_MARGINAL_NO_FLOOR RDMANY_TEST_SILENCE_KEEPS_PEER \
			RDMANY_TEST_QP_CAUSE_NONE RDMANY_TEST_TBS_LETGO_CLOSE RDMANY_TEST_TB_CLOSE_MS \
			RDMANY_TEST_PERF_NO_NSIZES_CLAMP RDMANY_TEST_STALE_OP_DST \
			RDMANY_TEST_RMA_END_WAITS RDMANY_TEST_RMA_DATA_AFTER_FAIL \
			RDMANY_TEST_CLOSED_TRIGGER_OFF RDMANY_TEST_CLOSED_NO_RECHECK RDMANY_TEST_CLOSED_FULL_END \
			RDMANY_TEST_CLOSED_PAUSE_MS RDMANY_TEST_CLOSED_IN_PAYLOAD RDMANY_TEST_NO_OP_DST_GUARD \
			RDMANY_TEST_CAUSE_FROM_CHAN RDMANY_TEST_RMA_POST_SILENT \
			RDMANY_TEST_CM_NO_DEVICES_LINE RDMANY_TEST_CM_KEY_ANY_UUID RDMANY_TEST_FAIL_LINE_PIECES \
			RDMANY_TEST_TB_BLIND RDMANY_TEST_TB_HELLO_FAST RDMANY_TEST_TB_HELLO_NO_REARM; do
			if grep -aq "$n" "$f"; then
				echo "rdma-core/linux/build-provider.sh: $f names $n, a test build's switch, in what is built to be used"
				exit 1
			fi
		done
	done
	echo "rdma-core/linux/build-provider.sh: no forging switch in the provider, its engine or the static programs"
fi
ls -la "$O"/librdmany-rdmav$N.so "$O"/ibv_uc_pingpong "$O"/rdmany_perf "$O"/rdmany_devtest "$O"/rdmany_devinfo "$O"/scenarios "$O"/policy | awk '{print $5, $9}'
