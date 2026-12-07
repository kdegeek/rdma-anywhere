#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# build-rdmacm.sh <rdma-core build tree> <rdma-core source tree> <output directory> [<rdma-core/linux/build-provider.sh output>]
#
# rdma-core's own librdmacm with the connection manager in user space (rdmany/cm, section 25 of
# the engine's design notes), for Linux, from one rdma-core generation (61.0: the release the Mac's port and the
# distribution's packages are). Nothing is installed; everything goes under the output directory:
#
#   lib/librdmacm.so.1          the library: librdmacm's own sources with rdmany/cm/patches applied, and the
#                               manager; for a program started with LD_LIBRARY_PATH=<output>/lib (the opt-in: the
#                               distribution's librdmacm stays the system's). Every queue pair it makes is reported
#                               to the provider (rdmanydv_qp_reads_status, found in the loaded plug-in
#                               librdmany-rdmav<N>.so, N from the source tree).
#   lib/librdmacm.a             the same, for static programs
#   bin/<tool>                  librdmacm's examples (ucmatose, rdma_server, rdma_client, cmtime, rping, udaddy,
#                               mckey, rstream, riostream), compiled unchanged against that library
#   static/<tool>               the same, static, with the provider linked in (when the fourth argument names the
#                               output of rdma-core/linux/build-provider.sh: its provider.o and eng/eng.o), and static/cm_scenarios
#                               (tests/rdmany/cm/cm_scenarios.c): for a host with no rdma-core, or no
#                               provider installed (the bench)
#   sim/<tool>                  ucmatose, cmtime and cm_scenarios over the engine's own simulation (no device, no
#                               kernel): librdmacm and the manager over rdmany/engine's verbs front and
#                               rdmany/cm/rcm_verbs_shim.c; run with --sim <directory> (step 8 below runs them)
#   sim/cm_scenarios-gai0       a testing build of sim/cm_scenarios whose getaddrinfo leaves every result's ai_flags
#                               0, as macOS's does (CM_TEST_GAI_RESULT_FLAGS0): run with --sim like it
#   sim/cm_scenarios-gai0-no0002  the same over librdmacm without patches/0002: the must-fail of the passive flag
#
# Last, the check (step 8): sim/cm_scenarios and sim/cm_scenarios-gai0 over the simulation must pass every scenario,
# and sim/cm_scenarios-gai0-no0002 must fail cm-passive saying the lookup "came back active"; the logs stay in sim/.
# The script fails when any of the three does not do so.
#
# Before anything, every offset of the manager's copy of the kernel's interface (rdmany/cm/rcm_abi.h) is checked
# against rdma-core's own header (librdmacm/rdma_cma_abi.h).
set -eu
B=${1:?rdma-core build tree}; S=${2:?rdma-core source tree}; O=${3:?output directory}; P=${4:-}
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$(cd "$HERE/../.." && pwd); CM=$TOP/rdmany/cm
case $O in /*) ;; *) O=$(pwd)/$O ;; esac
rm -rf "$O/src" "$O/obj" "$O/obj-pic"
mkdir -p "$O/src/librdmacm" "$O/obj" "$O/obj-pic" "$O/lib" "$O/bin" "$O/sim"

# 1. librdmacm's sources, and the patch
cp "$S"/librdmacm/*.c "$S"/librdmacm/*.h "$S/librdmacm/librdmacm.map" "$O/src/librdmacm/"
mkdir -p "$O/src/librdmacm/examples"
cp "$S"/librdmacm/examples/*.c "$S"/librdmacm/examples/*.h "$O/src/librdmacm/examples/"
for p in "$CM"/patches/*.patch; do
	patch -s -d "$O/src" -p1 < "$p"
done
L=$O/src/librdmacm

# 2. the manager's copy of the kernel's interface, field by field against rdma-core's
cat > "$O/obj/abi_check.c" <<'EOF'
#include <stddef.h>
#include <infiniband/verbs.h>
#include <rdma/rdma_cma_abi.h>
#include "rcm_abi.h"
#define SAME(a, b, f) _Static_assert(offsetof(struct a, f) == offsetof(struct b, f) && \
	sizeof(((struct a *)0)->f) == sizeof(((struct b *)0)->f), #a "." #f)
#define SZ(a, b) _Static_assert(sizeof(struct a) == sizeof(struct b), #a)
SZ(rcm_create_id, ucma_abi_create_id); SAME(rcm_create_id, ucma_abi_create_id, uid);
SAME(rcm_create_id, ucma_abi_create_id, response); SAME(rcm_create_id, ucma_abi_create_id, ps);
SAME(rcm_create_id, ucma_abi_create_id, qp_type);
SZ(rcm_destroy_id, ucma_abi_destroy_id); SAME(rcm_destroy_id, ucma_abi_destroy_id, response);
SAME(rcm_destroy_id, ucma_abi_destroy_id, id);
SZ(rcm_bind_ip, ucma_abi_bind_ip); SAME(rcm_bind_ip, ucma_abi_bind_ip, addr); SAME(rcm_bind_ip, ucma_abi_bind_ip, id);
SZ(rcm_bind, ucma_abi_bind); SAME(rcm_bind, ucma_abi_bind, id); SAME(rcm_bind, ucma_abi_bind, addr_size);
SAME(rcm_bind, ucma_abi_bind, addr);
SZ(rcm_resolve_ip, ucma_abi_resolve_ip); SAME(rcm_resolve_ip, ucma_abi_resolve_ip, src_addr);
SAME(rcm_resolve_ip, ucma_abi_resolve_ip, dst_addr); SAME(rcm_resolve_ip, ucma_abi_resolve_ip, id);
SAME(rcm_resolve_ip, ucma_abi_resolve_ip, timeout_ms);
SZ(rcm_resolve_addr, ucma_abi_resolve_addr); SAME(rcm_resolve_addr, ucma_abi_resolve_addr, id);
SAME(rcm_resolve_addr, ucma_abi_resolve_addr, timeout_ms); SAME(rcm_resolve_addr, ucma_abi_resolve_addr, src_size);
SAME(rcm_resolve_addr, ucma_abi_resolve_addr, dst_size); SAME(rcm_resolve_addr, ucma_abi_resolve_addr, src_addr);
SAME(rcm_resolve_addr, ucma_abi_resolve_addr, dst_addr);
SZ(rcm_resolve_route, ucma_abi_resolve_route); SAME(rcm_resolve_route, ucma_abi_resolve_route, id);
SAME(rcm_resolve_route, ucma_abi_resolve_route, timeout_ms);
SZ(rcm_query, ucma_abi_query); SAME(rcm_query, ucma_abi_query, response); SAME(rcm_query, ucma_abi_query, id);
SAME(rcm_query, ucma_abi_query, option);
SZ(rcm_path_rec, ib_user_path_rec); SAME(rcm_path_rec, ib_user_path_rec, dlid); SAME(rcm_path_rec, ib_user_path_rec, mtu);
SAME(rcm_path_rec, ib_user_path_rec, pkey); SAME(rcm_path_rec, ib_user_path_rec, numb_path);
SAME(rcm_path_rec, ib_user_path_rec, rate); SAME(rcm_path_rec, ib_user_path_rec, preference);
SZ(rcm_query_route_resp, ucma_abi_query_route_resp); SAME(rcm_query_route_resp, ucma_abi_query_route_resp, ib_route);
SAME(rcm_query_route_resp, ucma_abi_query_route_resp, src_addr);
SAME(rcm_query_route_resp, ucma_abi_query_route_resp, dst_addr);
SAME(rcm_query_route_resp, ucma_abi_query_route_resp, num_paths);
SAME(rcm_query_route_resp, ucma_abi_query_route_resp, port_num);
SAME(rcm_query_route_resp, ucma_abi_query_route_resp, ibdev_index);
SZ(rcm_query_addr_resp, ucma_abi_query_addr_resp); SAME(rcm_query_addr_resp, ucma_abi_query_addr_resp, port_num);
SAME(rcm_query_addr_resp, ucma_abi_query_addr_resp, pkey); SAME(rcm_query_addr_resp, ucma_abi_query_addr_resp, src_size);
SAME(rcm_query_addr_resp, ucma_abi_query_addr_resp, src_addr);
SAME(rcm_query_addr_resp, ucma_abi_query_addr_resp, dst_addr);
SAME(rcm_query_addr_resp, ucma_abi_query_addr_resp, ibdev_index);
SZ(rcm_conn_param, ucma_abi_conn_param); SAME(rcm_conn_param, ucma_abi_conn_param, private_data);
SAME(rcm_conn_param, ucma_abi_conn_param, private_data_len); SAME(rcm_conn_param, ucma_abi_conn_param, srq);
SAME(rcm_conn_param, ucma_abi_conn_param, responder_resources);
SAME(rcm_conn_param, ucma_abi_conn_param, initiator_depth); SAME(rcm_conn_param, ucma_abi_conn_param, rnr_retry_count);
SAME(rcm_conn_param, ucma_abi_conn_param, valid);
SZ(rcm_ah_attr, ib_uverbs_ah_attr); SAME(rcm_ah_attr, ib_uverbs_ah_attr, dlid); SAME(rcm_ah_attr, ib_uverbs_ah_attr, sl);
SAME(rcm_ah_attr, ib_uverbs_ah_attr, is_global); SAME(rcm_ah_attr, ib_uverbs_ah_attr, port_num);
SZ(rcm_ud_param, ucma_abi_ud_param); SAME(rcm_ud_param, ucma_abi_ud_param, qkey); SAME(rcm_ud_param, ucma_abi_ud_param, ah_attr);
SAME(rcm_ud_param, ucma_abi_ud_param, private_data); SAME(rcm_ud_param, ucma_abi_ud_param, private_data_len);
SZ(rcm_connect, ucma_abi_connect); SAME(rcm_connect, ucma_abi_connect, conn_param); SAME(rcm_connect, ucma_abi_connect, id);
SAME(rcm_connect, ucma_abi_connect, ece);
SZ(rcm_listen, ucma_abi_listen); SAME(rcm_listen, ucma_abi_listen, id); SAME(rcm_listen, ucma_abi_listen, backlog);
SZ(rcm_accept, ucma_abi_accept); SAME(rcm_accept, ucma_abi_accept, uid); SAME(rcm_accept, ucma_abi_accept, conn_param);
SAME(rcm_accept, ucma_abi_accept, id); SAME(rcm_accept, ucma_abi_accept, ece);
SZ(rcm_reject, ucma_abi_reject); SAME(rcm_reject, ucma_abi_reject, id); SAME(rcm_reject, ucma_abi_reject, private_data_len);
SAME(rcm_reject, ucma_abi_reject, reason); SAME(rcm_reject, ucma_abi_reject, private_data);
SZ(rcm_disconnect, ucma_abi_disconnect); SAME(rcm_disconnect, ucma_abi_disconnect, id);
SZ(rcm_init_qp_attr, ucma_abi_init_qp_attr); SAME(rcm_init_qp_attr, ucma_abi_init_qp_attr, response);
SAME(rcm_init_qp_attr, ucma_abi_init_qp_attr, id); SAME(rcm_init_qp_attr, ucma_abi_init_qp_attr, qp_state);
SZ(rcm_qp_attr, ib_uverbs_qp_attr); SAME(rcm_qp_attr, ib_uverbs_qp_attr, qp_attr_mask);
SAME(rcm_qp_attr, ib_uverbs_qp_attr, dest_qp_num); SAME(rcm_qp_attr, ib_uverbs_qp_attr, ah_attr);
SAME(rcm_qp_attr, ib_uverbs_qp_attr, alt_ah_attr); SAME(rcm_qp_attr, ib_uverbs_qp_attr, max_send_wr);
SAME(rcm_qp_attr, ib_uverbs_qp_attr, pkey_index); SAME(rcm_qp_attr, ib_uverbs_qp_attr, max_rd_atomic);
SAME(rcm_qp_attr, ib_uverbs_qp_attr, max_dest_rd_atomic); SAME(rcm_qp_attr, ib_uverbs_qp_attr, min_rnr_timer);
SAME(rcm_qp_attr, ib_uverbs_qp_attr, timeout); SAME(rcm_qp_attr, ib_uverbs_qp_attr, rnr_retry);
SAME(rcm_qp_attr, ib_uverbs_qp_attr, alt_timeout);
SZ(rcm_notify, ucma_abi_notify); SAME(rcm_notify, ucma_abi_notify, id); SAME(rcm_notify, ucma_abi_notify, event);
SZ(rcm_join_ip_mcast, ucma_abi_join_ip_mcast); SAME(rcm_join_ip_mcast, ucma_abi_join_ip_mcast, response);
SAME(rcm_join_ip_mcast, ucma_abi_join_ip_mcast, uid); SAME(rcm_join_ip_mcast, ucma_abi_join_ip_mcast, addr);
SAME(rcm_join_ip_mcast, ucma_abi_join_ip_mcast, id);
SZ(rcm_join_mcast, ucma_abi_join_mcast); SAME(rcm_join_mcast, ucma_abi_join_mcast, uid);
SAME(rcm_join_mcast, ucma_abi_join_mcast, id); SAME(rcm_join_mcast, ucma_abi_join_mcast, addr_size);
SAME(rcm_join_mcast, ucma_abi_join_mcast, join_flags); SAME(rcm_join_mcast, ucma_abi_join_mcast, addr);
SZ(rcm_get_event, ucma_abi_get_event); SAME(rcm_get_event, ucma_abi_get_event, response);
SZ(rcm_event_resp, ucma_abi_event_resp); SAME(rcm_event_resp, ucma_abi_event_resp, uid);
SAME(rcm_event_resp, ucma_abi_event_resp, id); SAME(rcm_event_resp, ucma_abi_event_resp, event);
SAME(rcm_event_resp, ucma_abi_event_resp, status); SAME(rcm_event_resp, ucma_abi_event_resp, param);
SAME(rcm_event_resp, ucma_abi_event_resp, ece);
SZ(rcm_set_option, ucma_abi_set_option); SAME(rcm_set_option, ucma_abi_set_option, optval);
SAME(rcm_set_option, ucma_abi_set_option, id); SAME(rcm_set_option, ucma_abi_set_option, optname);
SAME(rcm_set_option, ucma_abi_set_option, optlen);
SZ(rcm_migrate_id, ucma_abi_migrate_id); SAME(rcm_migrate_id, ucma_abi_migrate_id, id);
SAME(rcm_migrate_id, ucma_abi_migrate_id, fd);
_Static_assert(RCM_CMD_RESOLVE_IB_SERVICE == UCMA_CMD_RESOLVE_IB_SERVICE, "command numbers");
EOF
cc -std=gnu11 -fsyntax-only -I"$B/include" -I"$CM" "$O/obj/abi_check.c"
echo "rcm_abi.h: every offset checked against rdma-core's rdma_cma_abi.h"

# 3. objects: librdmacm's (patched) and the manager, plain and position-independent
N=$(sed -n 's/^set(IBVERBS_PABI_VERSION "\([0-9]*\)").*/\1/p' "$S/CMakeLists.txt")
CF="-std=gnu11 -O2 -g -Wall -Wno-unused-parameter -Wno-sign-compare -I$B/include -I$CM -I$TOP/rdmany/include -DRDMANY_UCMA_USER -pthread"
CF="$CF -DRDMANY_PROVIDER_SONAME=\"librdmany-rdmav$N.so\""
OBJS=""
for f in cma addrinfo acm indexer rsocket; do
	cc $CF -c "$L/$f.c" -o "$O/obj/$f.o"
	cc $CF -fPIC -c "$L/$f.c" -o "$O/obj-pic/$f.o"
	OBJS="$OBJS $f.o"
done
for f in rcm rcm_sys_rdmacore; do
	cc $CF -Wextra -Wshadow -c "$CM/$f.c" -o "$O/obj/$f.o"
	cc $CF -Wextra -Wshadow -fPIC -c "$CM/$f.c" -o "$O/obj-pic/$f.o"
	OBJS="$OBJS $f.o"
done

# the seam, with no device: devices in a directory of the test's (tests/rdmany/cm/cm_sys_test.c)
cc $CF -Wextra -o "$O/obj/cm_sys_test" "$TOP/tests/rdmany/cm/cm_sys_test.c" "$O/obj/rcm_sys_rdmacore.o" \
	-L"$B/lib" -libverbs -Wl,-rpath,"$B/lib"
"$O/obj/cm_sys_test"
# its run that must fail: a testing build of the seam with the check of the domain UUIDs off
# (RDMANY_TEST_CM_KEY_ANY_UUID=1) serves an all-zero peer, and the program fails at that row for that reason; the same
# build without the switch passes (the switch, not the build, takes the check away)
cc $CF -Wextra -DRDMANY_TESTING -c "$CM/rcm_sys_rdmacore.c" -o "$O/obj/rcm_sys_rdmacore-testing.o"
cc $CF -Wextra -o "$O/obj/cm_sys_test-testing" "$TOP/tests/rdmany/cm/cm_sys_test.c" "$O/obj/rcm_sys_rdmacore-testing.o" \
	-L"$B/lib" -libverbs -Wl,-rpath,"$B/lib"
"$O/obj/cm_sys_test-testing"
rc=0
RDMANY_TEST_CM_KEY_ANY_UUID=1 "$O/obj/cm_sys_test-testing" > "$O/obj/cm_sys_test-any-uuid.log" 2>&1 || rc=$?
if [ $rc = 1 ] && grep -q "^FAIL .*zero-peer: a position with an all-zero domain UUID (a peer that gave no identity) is taken" \
	"$O/obj/cm_sys_test-any-uuid.log"; then
	echo "cm_sys_test with RDMANY_TEST_CM_KEY_ANY_UUID=1 fails as it must (an all-zero peer taken)"
else
	cat "$O/obj/cm_sys_test-any-uuid.log"
	echo "cm_sys_test with RDMANY_TEST_CM_KEY_ANY_UUID=1: status $rc, without the line of an all-zero peer taken: the" \
		"must-fail of the domain UUIDs' check did not fail for its reason" >&2
	exit 1
fi
# the release seam names none of the manager's test switches
for n in RDMANY_TEST_CM_KEY_ANY_UUID RDMANY_TEST_CM_NO_DEVICES_LINE; do
	for f in "$O/obj/rcm_sys_rdmacore.o" "$O/obj/rcm.o"; do
		if grep -aq "$n" "$f"; then
			echo "build-rdmacm.sh: $f names $n, a test build's switch" >&2
			exit 1
		fi
	done
done

# 4. the shared library, with librdmacm's own version script (nothing of the manager's is exported)
( cd "$O/obj-pic" && cc -shared -o "$O/lib/librdmacm.so.1.4.61.0" -Wl,-soname,librdmacm.so.1 \
	-Wl,--version-script,"$L/librdmacm.map" -Wl,--no-undefined $OBJS \
	"$B/util/librdma_util_pic.a" "$B/ccan/libccan_pic.a" -L"$B/lib" -libverbs -lpthread -ldl )
ln -sf librdmacm.so.1.4.61.0 "$O/lib/librdmacm.so.1"
ln -sf librdmacm.so.1 "$O/lib/librdmacm.so"
rm -f "$O/lib/librdmacm.a"
( cd "$O/obj" && ar rcs "$O/lib/librdmacm.a" $OBJS )

# 5. librdmacm's examples, unchanged, against that library
E=$L/examples
ECF="-std=gnu11 -O2 -g -Wno-unused-result -I$B/include -I$L -pthread"
tool() {	# tool <name> <sources...>
	n=$1; shift
	cc $ECF -o "$O/bin/$n" "$@" -L"$O/lib" -lrdmacm -L"$B/lib" -libverbs -Wl,-rpath-link,"$B/lib"
}
tool ucmatose "$E/cmatose.c" "$E/common.c"
tool rdma_server "$E/rdma_server.c"
tool rdma_client "$E/rdma_client.c"
tool cmtime "$E/cmtime.c" "$E/common.c"
tool rping "$E/rping.c" "$E/common.c"
tool udaddy "$E/udaddy.c" "$E/common.c"
tool mckey "$E/mckey.c" "$E/common.c"
tool rstream "$E/rstream.c" "$E/common.c"
tool riostream "$E/riostream.c" "$E/common.c"

# 6. static, with the provider (the output of rdma-core/linux/build-provider.sh)
if [ -n "$P" ]; then
	mkdir -p "$O/static"
	SL="$O/lib/librdmacm.a $P/provider.o $P/eng/eng.o $B/lib/statics/libibverbs.a $B/util/librdma_util.a $B/ccan/libccan.a -lpthread -lm -ldl"
	stool() {
		n=$1; shift
		cc $ECF -static -o "$O/static/$n" "$@" $SL 2>"$O/static/$n.link.log" || { cat "$O/static/$n.link.log"; exit 1; }
	}
	stool ucmatose "$E/cmatose.c" "$E/common.c"
	stool rdma_server "$E/rdma_server.c"
	stool rdma_client "$E/rdma_client.c"
	stool cmtime "$E/cmtime.c" "$E/common.c"
	stool rping "$E/rping.c" "$E/common.c"
	stool udaddy "$E/udaddy.c" "$E/common.c"
	stool mckey "$E/mckey.c" "$E/common.c"
	stool cm_scenarios -I"$CM" "$TOP/tests/rdmany/cm/cm_scenarios.c"
fi

# 7. over the engine's simulation: librdmacm and the manager on rdmany/engine's verbs front, no device, no kernel
SIMO=$O/obj-sim
rm -rf "$SIMO"; mkdir -p "$SIMO"
SCF="-std=gnu11 -O2 -g -Wall -Wno-unused-parameter -Wno-sign-compare -pthread"
eobjs=""
# the engine's own library's sources, as rdmany/engine/Makefile lists them (print-srcs): its Linux link is the module's
# emulation here, as in that library; with its flags for the link over a device's queue pairs (RDMANY_UC, and
# rcm_hmac.h from the connection manager's folder), as rdmany/engine/Makefile gives them
for f in $(make -s --no-print-directory -C "$TOP/rdmany/engine" print-srcs); do
	o="$SIMO/$(basename "$f" .c).o"
	cc $SCF -I"$TOP/rdmany/include" -I"$TOP/phy/thunderbolt/linux/user" -I"$TOP/rdmany/sys/linux/uapi" -I"$TOP/rdmany/engine" -I"$CM" \
		-c "$f" -o "$o"
	eobjs="$eobjs $o"
done
cc $SCF -Wextra -I"$TOP/rdmany/include" -I"$CM" -c "$CM/rcm.c" -o "$SIMO/rcm.o"
# the simulated key rule proves no cable: it compiles only in a testing build (rcm_sys_engine.c), as these tools are
cc $SCF -Wextra -DRDMANY_TESTING -I"$TOP/rdmany/include" -I"$CM" -c "$CM/rcm_sys_engine.c" -o "$SIMO/rcm_sys_engine.o"
cc $CF -c "$CM/rcm_verbs_shim.c" -o "$SIMO/rcm_verbs_shim.o"
SIM="$O/obj/cma.o $O/obj/addrinfo.o $O/obj/acm.o $O/obj/indexer.o $O/obj/rsocket.o $SIMO/rcm.o $SIMO/rcm_sys_engine.o $SIMO/rcm_verbs_shim.o $eobjs $B/util/librdma_util.a $B/ccan/libccan.a -lpthread -lm -ldl"
cc $ECF -o "$O/sim/ucmatose" "$E/cmatose.c" "$E/common.c" $SIM
cc $ECF -o "$O/sim/cmtime" "$E/cmtime.c" "$E/common.c" $SIM
cc $ECF -I"$CM" -o "$O/sim/cm_scenarios" "$TOP/tests/rdmany/cm/cm_scenarios.c" $SIM
# the same with macOS's getaddrinfo as librdmacm sees it (every result's ai_flags 0): a testing build
cc $ECF -I"$CM" -DCM_TEST_GAI_RESULT_FLAGS0 -Wl,--wrap=getaddrinfo -o "$O/sim/cm_scenarios-gai0" \
	"$TOP/tests/rdmany/cm/cm_scenarios.c" $SIM
# and over librdmacm without patches/0002 (every other patch applied): the must-fail of the passive flag
mkdir -p "$O/src-no0002/librdmacm"
cp "$S"/librdmacm/*.c "$S"/librdmacm/*.h "$O/src-no0002/librdmacm/"
for p in "$CM"/patches/*.patch; do
	case $p in */0002-*) continue ;; esac
	patch -s -d "$O/src-no0002" -p1 < "$p"
done
cc $CF -c "$O/src-no0002/librdmacm/addrinfo.c" -I"$L" -o "$SIMO/addrinfo-no0002.o"
cc $ECF -I"$CM" -DCM_TEST_GAI_RESULT_FLAGS0 -Wl,--wrap=getaddrinfo -o "$O/sim/cm_scenarios-gai0-no0002" \
	"$TOP/tests/rdmany/cm/cm_scenarios.c" $(printf '%s\n' $SIM | sed "s|^$O/obj/addrinfo.o$|$SIMO/addrinfo-no0002.o|")

ls -la "$O"/lib/librdmacm.so.1.4.61.0 "$O"/bin/ucmatose "$O"/sim/ucmatose | awk '{print $5, $9}'
[ -z "$P" ] || ls -la "$O"/static/ucmatose "$O"/static/cm_scenarios | awk '{print $5, $9}'

# 8. the check: librdmacm's scenarios over the simulation, with glibc's getaddrinfo and with macOS's; and the
#    must-fail, macOS's getaddrinfo without patches/0002, which must fail cm-passive for its reason
W=$(mktemp -d "$([ -w /dev/shm ] && echo /dev/shm || echo "${TMPDIR:-/tmp}")/build-rdmacm.XXXXXX")
fail=0
# no -p: cm_scenarios draws a free port for each scenario and draws again if it is taken (draw_port)
for v in cm_scenarios cm_scenarios-gai0; do
	mkdir "$W/$v"
	rc=0
	timeout 300 "$O/sim/$v" --sim "$W/$v" > "$O/sim/$v.log" 2>&1 || rc=$?
	if [ $rc = 0 ] && grep -q 'cm_scenarios: all scenarios ok' "$O/sim/$v.log"; then
		echo "sim/$v: all scenarios ok"
	else
		echo "sim/$v: status $rc: $(grep -E 'FAILED' "$O/sim/$v.log" | tr '\n' ' ')" >&2
		fail=1
	fi
done
mkdir "$W/mf"
rc=0
timeout 120 "$O/sim/cm_scenarios-gai0-no0002" --sim "$W/mf" passive > "$O/sim/cm_scenarios-gai0-no0002.log" 2>&1 \
	|| rc=$?
if [ $rc != 0 ] && grep -q 'came back active' "$O/sim/cm_scenarios-gai0-no0002.log"; then
	echo "sim/cm_scenarios-gai0-no0002: cm-passive fails as it must (\"came back active\")"
else
	echo "sim/cm_scenarios-gai0-no0002: status $rc, without the line \"came back active\": the must-fail of" \
		"patches/0002 did not fail for its reason (log: $O/sim/cm_scenarios-gai0-no0002.log)" >&2
	fail=1
fi
rm -rf "$W"
[ $fail = 0 ] || { echo "build-rdmacm.sh: the check failed" >&2; exit 1; }
