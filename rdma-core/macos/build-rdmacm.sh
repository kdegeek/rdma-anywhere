#!/bin/sh
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
# build-rdmacm-macos.sh <libibverbs tree> <output directory>
#
# rdma-core's own librdmacm with the connection manager in user space (rdmany/cm, section 25 of
# the engine's design notes), for macOS, beside the ported libibverbs (rdma-core/macos): the Mac's counterpart of
# build-rdmacm.sh. Nothing is installed; everything goes under the output directory.
# On macOS the connection manager builds but has not passed its checks yet (check-macos.sh step 16): it is
# supported on Linux only in 0.2.
#
#   lib/librdmacm-rdma-anywhere.1.dylib   the library (install name @rpath/...): librdmacm's cma.c, addrinfo.c,
#                                          acm.c and indexer.c from the tree, with rdmany/cm/patches applied, and the
#                                          manager (rcm.c, rcm_sys_rdmacore.c); a name of its own, as the verbs
#                                          library has, so that it never stands for another librdmacm
#   include/rdma, include/infiniband       librdmacm's headers, as upstream installs them
#   bin/<tool>                             librdmacm's examples, compiled unchanged against that library: ucmatose,
#                                          rdma_server, rdma_client, cmtime, rping, udaddy, mckey; and cm_scenarios
#                                          (tests/rdmany/cm/cm_scenarios.c)
#
# <libibverbs tree> is the tree rdma-core/macos/import.py made, its library built with the provider linked
# in (rdma-core/macos/build-provider.sh, then the tree's Makefile with PROVIDER_OBJS_EXTRA and PROVIDER_EXPORTS): the manager finds the
# provider's rdmanydv_qp_reads_status there (dlsym), and the library's devices answer the `position` file the
# manager reads (provider_macos.c). The tree holds the whole release archive, librdmacm included.
#
# What macOS lacks and librdmacm or its examples use is stood for by rdma-core/macos/rdmacm/compat/, first on
# the include path: util/rdma_nl.h (no netlink: the ABI check takes its sysfs path and assumes ABI 4), semaphore.h
# (unnamed semaphores, which macOS answers with ENOSYS: librdmacm's fastlock and rping wait on them), sys/eventfd.h
# (rping wakes its event thread with one) and rdmacm-darwin.h (SOCK_CLOEXEC). rsocket.c is not built (epoll and
# eventfd throughout): the library exports librdmacm.map's names less rsocket's, and rstream and riostream are not
# built; the examples that use common.c link compat/rsocket-absent.c, a stand-in for its rpoll. The manager's copy of the kernel's interface (rcm_abi.h) is checked against rdma_cma_abi.h by
# build-rdmacm.sh on Linux; it is the same release's header.
#
# Compiles run under nice (NICE, default "nice -n 19"); CC defaults to clang.
set -eu
LC_ALL=C; export LC_ALL		# sort and comm below compare in one collation
L=${1:?libibverbs tree made by import.py and built with the provider}; O=${2:?output directory}
if [ "$(uname -s)" != Darwin ]; then
	echo "build-rdmacm-macos.sh: for macOS; on Linux librdmacm is built by build-rdmacm.sh" >&2
	exit 1
fi
HERE=$(cd "$(dirname "$0")" && pwd); TOP=$(cd "$HERE/../.." && pwd); CM=$TOP/rdmany/cm; DC=$HERE/rdmacm/compat
CC=${CC:-clang}; NICE=${NICE:-nice -n 19}
L=$(cd "$L" && pwd)
LIBV=$L/build/lib/libibverbs-rdma-anywhere.1.dylib
for f in "$LIBV" "$L/build/lib/libccan.a" "$L/librdmacm/cma.c" "$L/include/config.h" "$L/compat/darwin"; do
	if [ ! -e "$f" ]; then
		echo "build-rdmacm-macos.sh: $f is missing: not a tree made by import.py and built with the provider" >&2
		exit 1
	fi
done
if ! nm -gU "$LIBV" | awk '{print $3}' | grep -qx _rdmanydv_qp_reads_status; then
	echo "build-rdmacm-macos.sh: $LIBV does not export rdmanydv_qp_reads_status (rdma-core/macos/build-provider.sh's rdmany.exports," \
		"PROVIDER_EXPORTS): queue pairs made through the manager would keep the default policy" >&2
	exit 1
fi
mkdir -p "$O"; O=$(cd "$O" && pwd)
rm -rf "$O/src" "$O/obj" "$O/include"
mkdir -p "$O/src" "$O/obj" "$O/lib" "$O/bin" "$O/include/rdma" "$O/include/infiniband"

# 1. librdmacm's sources from the tree, and the patch
cp -R "$L/librdmacm" "$O/src/librdmacm"
for p in "$CM"/patches/*.patch; do
	patch -s -d "$O/src" -p1 < "$p"
done
S=$O/src/librdmacm
for h in rdma_cma.h rdma_cma_abi.h rdma_verbs.h rsocket.h; do
	cp "$S/$h" "$O/include/rdma/"
done
for h in acm.h ib.h; do
	cp "$S/$h" "$O/include/infiniband/"
done

# 2. objects: librdmacm's and the manager's (and util.c, librdmacm's helpers, as Linux links librdma_util)
INC="-I$DC -include rdmacm-darwin.h -I$L/compat/darwin -I$O/include -I$L/include -I$L"
CF="-std=gnu11 -O2 -g -fPIC -Wall -Wno-unused-parameter -Wno-sign-compare -pthread $INC -I$CM -I$TOP/rdmany/include -DRDMANY_UCMA_USER"
objs=""
for f in cma addrinfo acm indexer; do
	$NICE $CC $CF -c "$S/$f.c" -o "$O/obj/$f.o"
	objs="$objs $O/obj/$f.o"
done
for f in rcm rcm_sys_rdmacore; do
	$NICE $CC $CF -Wextra -c "$CM/$f.c" -o "$O/obj/$f.o"
	objs="$objs $O/obj/$f.o"
done
$NICE $CC $CF -c "$L/util/util.c" -o "$O/obj/util.o"
objs="$objs $O/obj/util.o"

# 3. what the library exports: librdmacm.map's names that its objects define (rsocket's are not built)
sed -n 's/^[[:space:]]*\([A-Za-z_][A-Za-z0-9_]*\);[[:space:]]*$/\1/p' "$S/librdmacm.map" | sort -u > "$O/obj/map.txt"
# shellcheck disable=SC2086
nm -gU $objs | awk 'NF == 3 {print $3}' | sed 's/^_//' | sort -u > "$O/obj/defined.txt"
comm -12 "$O/obj/map.txt" "$O/obj/defined.txt" | sed 's/^/_/' > "$O/obj/exports.txt"
comm -23 "$O/obj/map.txt" "$O/obj/defined.txt" > "$O/obj/not-built.txt"
if grep -qv '^r[a-z]*$' "$O/obj/not-built.txt"; then
	echo "build-rdmacm-macos.sh: names of librdmacm.map that no object defines, beside rsocket's:" >&2
	grep -v '^r[a-z]*$' "$O/obj/not-built.txt" >&2
	exit 1
fi

# 4. the library
# shellcheck disable=SC2086
$NICE $CC -dynamiclib -install_name @rpath/librdmacm-rdma-anywhere.1.dylib -compatibility_version 1 \
	-current_version 1.4.61 -Wl,-exported_symbols_list,"$O/obj/exports.txt" -o "$O/lib/librdmacm-rdma-anywhere.1.dylib" \
	$objs "$L/build/lib/libccan.a" "$LIBV" -pthread
ln -sf librdmacm-rdma-anywhere.1.dylib "$O/lib/librdmacm-rdma-anywhere.dylib"

# 5. the examples, unchanged, and the manager's scenarios
E=$S/examples
ECF="-std=gnu11 -O2 -g -Wno-unused-result -Wno-deprecated-declarations -pthread $INC -I$S"
ELF="$O/lib/librdmacm-rdma-anywhere.1.dylib $LIBV -Wl,-rpath,$O/lib -Wl,-rpath,$L/build/lib"
# common.c's do_poll calls rsocket's rpoll, which is not built; only rstream and riostream (not built either) call
# do_poll, but Apple's ld refuses an undefined name in any object it links (Linux's finds it in librdmacm), and its
# dynamic loader binds every name at launch, so -U is not enough: common.c's users link a stand-in that fails with
# ENOSYS and is never called (compat/rsocket-absent.c).
RSA=$DC/rsocket-absent.c
tool() {	# tool <name> <sources...>
	n=$1; shift
	# shellcheck disable=SC2086
	$NICE $CC $ECF -o "$O/bin/$n" "$@" $ELF
}
tool ucmatose "$E/cmatose.c" "$E/common.c" "$RSA"
tool rdma_server "$E/rdma_server.c"
tool rdma_client "$E/rdma_client.c"
tool cmtime "$E/cmtime.c" "$E/common.c" "$RSA"
tool rping "$E/rping.c" "$E/common.c" "$RSA"
tool udaddy "$E/udaddy.c" "$E/common.c" "$RSA"
tool mckey "$E/mckey.c" "$E/common.c" "$RSA"
tool cm_scenarios -I"$CM" "$TOP/tests/rdmany/cm/cm_scenarios.c"

echo "made:"
ls -l "$O/lib/librdmacm-rdma-anywhere.1.dylib" | awk '{print "  " $5, $9}'
echo "  $(wc -l < "$O/obj/exports.txt" | tr -d ' ') names exported; not built (rsocket): $(wc -l < "$O/obj/not-built.txt" | tr -d ' ')"
echo "  bin: $(cd "$O/bin" && ls | tr '\n' ' ')"
