#!/bin/sh
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
# build-perftest-macos.sh <perftest source> <ported tree> <output>
#
# perftest's ib_* programs on macOS, at user level, against rdma-core's libibverbs as ported to Darwin by
# rdma-anywhere. <ported tree> is the tree rdma-core/macos/import.py made, its library built with the
# provider linked in (rdma-core/macos/README.md): this script reads its
# build/lib/libibverbs-rdma-anywhere.1.dylib, include/, compat/darwin/, and upstream's own librdmacm/rdma_cma.h and
# libibumad/umad.h (the tree holds the whole release archive), which it copies unchanged. Modelled on
# integrations/perftest/build-perftest.sh (Linux): perftest's own build system is not run (no autotools needed); its
# sources are compiled directly, unchanged, with a hand-written config.h. Nothing is installed; nothing is written
# outside <output>. The programs find the library by a run path to <ported tree>/build/lib: keep the tree in place.
#
# What macOS needs, in darwin/ beside this script (each file says why):
#   perftest-darwin.h   read first by every file (through config.h): headers glibc reaches and macOS does not,
#                       MAP_HUGETLB 0, __always_inline, pthread_setaffinity_np
#   sched.h             cpu_set_t and its macros over the system's <sched.h>
#   byteswap.h          bswap_16/32/64
#   sys/vfs.h           statfs() from <sys/mount.h>
#   asm/byteorder.h     __LITTLE_ENDIAN and the bit-field order raw_ethernet_resources.h asks for
#   darwin_compat.c     get_cpu_mhz() from CNTFRQ_EL0 (in place of get_clock.c and /proc/cpuinfo); affinity calls
#                       that fail with ENOTSUP
#   darwin_stubs.c      librdmacm and libibumad calls that fail with ENOSYS (no -R: perftest's own TCP exchange
#                       is used; no InfiniBand multicast join)
# Left out: raw Ethernet programs (their resource files are compiled only because perftest_resources.c and
# perftest_parameters.c call into them), GPUs, mlx5dv/efadv/hnsdv, relaxed ordering (needs libpci), libnuma (perftest
# loads it with dlopen and goes on without it).
#
# config.h holds what perftest's configure finds with rdma-core 61.0 and no vendor library, as build-perftest.sh's,
# less the raw Ethernet entries, plus HAVE_NEON on arm64 (configure's own check, for --data_validation). The
# figures in README.md were taken with --use_old_post_send on every program.
#
# Programs: ib_write_lat ib_write_bw ib_read_lat ib_read_bw ib_send_lat ib_send_bw (required), ib_atomic_lat
# ib_atomic_bw (built when they compile). CC defaults to clang; CFLAGS_EXTRA is added to every compile.
set -eu
P=${1:?perftest source}; V=${2:?ported tree (rdma-core/macos/README.md)}; O=${3:?output directory}
HERE=$(cd "$(dirname "$0")" && pwd)
D=$HERE/darwin
CC=${CC:-clang}
LIB=$V/build/lib/libibverbs-rdma-anywhere.1.dylib
for f in "$P/src/write_lat.c" "$V/include/infiniband/verbs.h" "$V/compat/darwin/endian.h" "$LIB" \
	 "$V/librdmacm/rdma_cma.h" "$V/libibumad/umad.h" "$D/perftest-darwin.h"; do
	[ -f "$f" ] || { echo "build-perftest-macos.sh: missing $f" >&2; exit 1; }
done
mkdir -p "$O/inc/rdma" "$O/inc/infiniband" "$O/obj" "$O/log"
cp "$V/librdmacm/rdma_cma.h" "$O/inc/rdma/rdma_cma.h"
cp "$V/libibumad/umad.h" "$O/inc/infiniband/umad.h"
cat > "$O/config.h" <<'EOF'
/* perftest's configuration for an rdma-anywhere build on macOS (build-perftest-macos.sh) */
#define VERSION "6.x-rdma-anywhere-macos"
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
#if defined(__aarch64__)
#define HAVE_NEON 1	/* what configure finds on arm64: --data_validation's checker (host_validation.c) */
#endif
#include "perftest-darwin.h"
EOF
# include order: the stand-ins of this script, the copied upstream headers, the port's stand-ins, the port's headers
CF="-std=gnu11 -O2 -g -w -pthread -include $O/config.h -DHAVE_CONFIG_H -I$D -I$O -I$O/inc -I$V/compat/darwin"
CF="$CF -I$V/include -I$P/src -I$P ${CFLAGS_EXTRA:-}"
LF="$LIB -Wl,-rpath,$V/build/lib -lm"
cc1() {	# cc1 <source> <object>
	$CC $CF -c -o "$2" "$1" 2>"$O/log/$(basename "$2" .o).log" || { cat "$O/log/$(basename "$2" .o).log" >&2; return 1; }
}
OBJ=""
for f in perftest_communication perftest_negotiation perftest_parameters perftest_resources perftest_counters \
	 host_memory host_validation mmap_memory numa_loader raw_ethernet_resources raw_ethernet_steering \
	 multicast_resources; do
	cc1 "$P/src/$f.c" "$O/obj/$f.o"
	OBJ="$OBJ $O/obj/$f.o"
done
cc1 "$D/darwin_compat.c" "$O/obj/darwin_compat.o"
cc1 "$D/darwin_stubs.c" "$O/obj/darwin_stubs.o"
OBJ="$OBJ $O/obj/darwin_compat.o $O/obj/darwin_stubs.o"
built=""
for t in write_lat write_bw read_lat read_bw send_lat send_bw atomic_lat atomic_bw; do
	if cc1 "$P/src/$t.c" "$O/obj/$t.o" && $CC -pthread -o "$O/ib_$t" "$O/obj/$t.o" $OBJ $LF 2>"$O/log/ib_$t.link.log"; then
		built="$built ib_$t"
	else
		cat "$O/log/ib_$t.link.log" >&2 2>/dev/null || true
		case $t in atomic_*) echo "build-perftest-macos.sh: ib_$t not built (optional)" >&2 ;;
			   *) echo "build-perftest-macos.sh: ib_$t failed" >&2; exit 1 ;; esac
	fi
done
echo "built:$built"
echo "perftest: $(git -C "$P" rev-parse --short HEAD 2>/dev/null || echo unknown); tree: $(head -1 "$V/UPSTREAM" 2>/dev/null); cc: $($CC --version | head -1)"
