#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# build-perftest.sh <perftest source> <rdma-core build tree> <build-rdmacm.sh output> <rdma-core/linux/build-provider.sh output> <output>
#
# perftest's ib_* programs, static, with this project's librdmacm (the connection manager in user space, for -R) and
# the provider linked in: for the bench, where neither is installed. perftest's own build system is not run (its
# configure and scripts come from a public clone, read as data): its sources are compiled directly, with a config.h
# holding what its configure finds with rdma-core 61.0 and no vendor library (no mlx5dv, efadv, hnsdv; no GPU; no
# relaxed ordering, whose check needs libpci). Programs: ib_send_bw, ib_send_lat, ib_write_bw, ib_write_lat,
# ib_read_bw, ib_read_lat. Nothing is installed.
#
# On this project's devices perftest needs --use_old_post_send (it is built with the ibv_wr interface, which the
# device does not offer), and -R needs a device whose max_qp_rd_atom is at least 1 (perftest asks for one responder
# resource even for sends, and librdmacm refuses more than the device's).
set -eu
P=${1:?perftest source}; B=${2:?rdma-core build tree}; C=${3:?build-rdmacm.sh output}; S=${4:?rdma-core/linux/build-provider.sh output}
O=${5:?output directory}
mkdir -p "$O"
cat > "$O/config.h" <<'EOF'
/* perftest's configuration for an rdma-anywhere bench build (integrations/perftest/build-perftest.sh) */
#define _GNU_SOURCE 1
#define VERSION "6.x-rdma-anywhere"
#define HAVE_ENDIAN 1
#define HAVE_IPV6 1
#define HAVE_IPV4_EXT 1
#define HAVE_SNIFFER 1
#define HAVE_GID_TYPE 1
#define HAVE_GID_TYPE_DECLARED 1
#define HAVE_XRCD 1
#define HAVE_EX 1
#define HAVE_EX_ODP 1
#define HAVE_IBV_WR_API 1
#define HAVE_REG_DMABUF_MR 1
#define HAVE_RAW_ETH_REG 1
#define HAVE_RAW_ETH 1
EOF
SRC=""
for f in get_clock perftest_communication perftest_negotiation perftest_parameters perftest_resources perftest_counters \
	 host_memory host_validation mmap_memory numa_loader raw_ethernet_resources raw_ethernet_steering; do
	SRC="$SRC $P/src/$f.c"
done
L="$C/lib/librdmacm.a $S/provider.o $S/eng/eng.o $B/lib/statics/libibverbs.a $B/lib/statics/libibumad.a"
L="$L $B/util/librdma_util.a $B/ccan/libccan.a -lpthread -lm -ldl"
CF="-std=gnu11 -O2 -w -static -include $O/config.h -DHAVE_CONFIG_H -I$O -I$P/src -I$P -I$B/include"
for t in send_bw send_lat write_bw write_lat read_bw read_lat; do
	extra=""
	case $t in send_*) extra="$P/src/multicast_resources.c" ;; esac
	cc $CF -o "$O/ib_$t" "$P/src/$t.c" $extra $SRC $L 2>"$O/ib_$t.log" || { cat "$O/ib_$t.log"; exit 1; }
done
ls -la "$O"/ib_send_bw "$O"/ib_read_lat | awk '{print $5, $9}'
