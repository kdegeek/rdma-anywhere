#!/bin/sh
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
# rdma-core/macos/build-provider.sh <libibverbs tree> <output directory>
#
# The provider `rdmany` for rdma-core's libibverbs ported to macOS (rdma-core/macos), as one object that
# the library links in: <output directory>/rdmany.o. Made from one engine and one glue, as rdma-core/linux/build-provider.sh makes
# the Linux plug-in:
#   - the engine: the library's own sources (the engine, the simulated links and the Mac half of the
#     Thunderbolt link), compiled against its own <infiniband/verbs.h>, then made one object
#     (eng/eng.o) whose `ibv_*` entry points are renamed `eng_ibv_*` and whose other symbols are local but for
#     the few a glue calls, so that it lives beside rdma-core's own `ibv_*` in one library;
#   - the glue: provider.c (the same on every system) and provider_macos.c (this system's side of its seam),
#     compiled against the ported library's headers (compat/darwin first, then include/), as its Makefile
#     compiles its own sources.
# A Mac has no objcopy: Apple's `ld -r` renames with -alias and hides with -exported_symbols_list (measured on
# a Mac: the renamed names stay global, the original names and every helper become local).
#
# <libibverbs tree> is the tree import.py made (include/config.h, include/infiniband/darwin.h, compat/darwin/).
# Compiles and links run under nice (NICE, default "nice -n 19"); CC defaults to clang. Nothing is installed and
# the library is not linked here: its Makefile does that, given the object (the last lines printed say how).
set -eu
L=${1:?libibverbs tree made by import.py}; O=${2:?output directory}
if [ "$(uname -s)" != Darwin ]; then
	echo "rdma-core/macos/build-provider.sh: for macOS (Mach-O, Apple's ld); on Linux the provider is built by rdma-core/linux/build-provider.sh" >&2
	exit 1
fi
HERE=$(cd "$(dirname "$0")" && pwd); T=$(cd "$HERE/../.." && pwd)
CC=${CC:-clang}; NICE=${NICE:-nice -n 19}
L=$(cd "$L" && pwd)
for f in include/config.h include/infiniband/darwin.h include/infiniband/driver.h compat/darwin; do
	if [ ! -e "$L/$f" ]; then
		echo "rdma-core/macos/build-provider.sh: $L has no $f: not a tree made by rdma-core/macos/import.py" >&2
		exit 1
	fi
done
mkdir -p "$O/eng"; O=$(cd "$O" && pwd)

# ---- the engine
# As rdmany/engine/Makefile's Darwin branch, but against the engine's own header (rdmany/include first): an SDK may have no
# <infiniband/verbs.h>, and the engine meets the glue through public structures only. The front (verbs_front.c) names
# the back ends of both kinds, the extension's and the simulated ones: everything it refers to is in the object.
ECF="-O2 -g -std=gnu11 -Wall -Wextra -fPIC -fno-common -I$T/rdmany/include -I$T/phy/thunderbolt/macos/user -pthread"
objs=""
for f in rdmany/engine/transport rdmany/engine/verbs_front phy/sim/backend_sim rdmany/engine/rxpool rdmany/engine/backend_link \
	 phy/sim/link_sim rdmany/engine/link_route rdmany/engine/link_stripe phy/thunderbolt/macos/user/tb_link_macos; do
	b=$(basename "$f")
	$NICE $CC $ECF -c "$T/$f.c" -o "$O/eng/$b.o"
	objs="$objs $O/eng/$b.o"
done
$NICE ld -r -o "$O/eng/eng.raw.o" $objs

# What stays global: every `ibv_*` under its new name, and what the glue and the seam file call.
nm -g --defined-only "$O/eng/eng.raw.o" | awk '{print $3}' | sort -u > "$O/eng/defined.txt"
grep '^_ibv_' "$O/eng/defined.txt" > "$O/eng/ibv.txt" || true
sed 's/^_/_eng_/' "$O/eng/ibv.txt" > "$O/eng/keep.txt"
for s in rdmany_verbs_device_add rdmany_verbs_device_del rdmany_verbs_reg_mr_key rdmany_verbs_create_qp_num rdmany_verbs_cq_pending rdmany_verbs_qp_settle \
	 rdmany_backend_tb rdmany_backend_tb_lanes rdmany_backend_tb_route rdmany_backend_sim rdmany_backend_sim_lanes rdmany_backend_sim_route \
	 rdmany_connect_timeout_default_ms rdmany_peer_wait_default_ms rdmany_link_lost_hook rdmany_qp_failed_hook rdmany_link_pass_hook \
	 rdmany_quiet_close_default rdmany_link_keepalive_direct_default rdmany_link_keepalive_timeout_default_ms \
	 rdmany_link_tb_macos_scan; do
	if ! grep -qx "_$s" "$O/eng/defined.txt"; then
		echo "rdma-core/macos/build-provider.sh: the engine does not define $s, which the glue or the seam file calls" >&2
		exit 1
	fi
	echo "_$s" >> "$O/eng/keep.txt"
done
for s in open_device close_device alloc_pd dealloc_pd dereg_mr create_cq destroy_cq modify_qp destroy_qp query_port; do
	if ! grep -qx "_ibv_$s" "$O/eng/ibv.txt"; then
		echo "rdma-core/macos/build-provider.sh: the engine does not define ibv_$s, which the glue calls as eng_ibv_$s" >&2
		exit 1
	fi
done
sort -u -o "$O/eng/keep.txt" "$O/eng/keep.txt"
set --
while read -r s; do
	set -- "$@" -alias "$s" "_eng$s"
done < "$O/eng/ibv.txt"
$NICE ld -r -o "$O/eng/eng.o" "$O/eng/eng.raw.o" "$@" -exported_symbols_list "$O/eng/keep.txt"

# The object must export exactly that, and call no `ibv_*` it does not define (it would reach rdma-core's).
nm -g --defined-only "$O/eng/eng.o" | awk '{print $3}' | sort -u > "$O/eng/global.txt"
if ! cmp -s "$O/eng/global.txt" "$O/eng/keep.txt"; then
	echo "rdma-core/macos/build-provider.sh: eng.o's global symbols are not the list (left: only global, right: only listed):" >&2
	comm -3 "$O/eng/global.txt" "$O/eng/keep.txt" >&2
	exit 1
fi
if nm -u "$O/eng/eng.o" | grep -q '^_ibv_'; then
	echo "rdma-core/macos/build-provider.sh: the engine calls these ibv_* without defining them:" >&2
	nm -u "$O/eng/eng.o" | grep '^_ibv_' >&2
	exit 1
fi

# ---- the glue, and the one object
# rdma-core's <infiniband/verbs.h> here: the library's include/ comes before the engine's include directory,
# which is there for rdmany/glue.h only (as in rdma-core/linux/build-provider.sh); the Mac link's folder for tb_link_macos_scan.h.
GCF="-std=gnu11 -O2 -g -fPIC -Wall -Wextra -Wno-sign-compare -Wno-unused-parameter -Wno-missing-field-initializers \
-DVERBS_DEBUG -I$L/compat/darwin -I$L/include -I$L -I$T/rdmany/include -I$T/phy/thunderbolt/macos/user"
$NICE $CC $GCF -c "$T/rdmany/verbs/provider.c" -o "$O/provider.o"
$NICE $CC $GCF -c "$T/rdmany/sys/macos/provider_macos.c" -o "$O/provider_macos.o"
$NICE ld -r -o "$O/rdmany.o" "$O/provider.o" "$O/provider_macos.o" "$O/eng/eng.o"
if nm -u "$O/rdmany.o" | grep -Eq '^_(eng_|rdmany_verbs_|rdmany_|rdmany_link_|tbk_|rdmany_link_tb_)'; then
	echo "rdma-core/macos/build-provider.sh: rdmany.o leaves these of the engine undefined:" >&2
	nm -u "$O/rdmany.o" | grep -E '^_(eng_|rdmany_verbs_|rdmany_|rdmany_link_|tbk_|rdmany_link_tb_)' >&2
	exit 1
fi

echo "made:"
ls -l "$O/eng/eng.o" "$O/provider.o" "$O/provider_macos.o" "$O/rdmany.o" | awk '{print "  " $5, $9}'
echo "the engine: $(wc -l < "$O/eng/ibv.txt" | tr -d ' ') ibv_* entry points renamed eng_ibv_*, $(wc -l < "$O/eng/keep.txt" | tr -d ' ') global names in all ($O/eng/keep.txt)"
nm -u "$O/rdmany.o" | sort -u > "$O/rdmany.undefined.txt"
echo "rdmany.o needs $(wc -l < "$O/rdmany.undefined.txt" | tr -d ' ') names from outside ($O/rdmany.undefined.txt):" \
	"libc, rdma-core's libibverbs, IOKit and CoreFoundation (the Mac link)"
echo "to link it into the library (the library's Makefile, PROVIDER_OBJS_EXTRA and PROVIDER_LDLIBS):"
echo "  make -C $L lib PROVIDER_OBJS_EXTRA=$O/rdmany.o PROVIDER_LDLIBS='-framework IOKit -framework CoreFoundation'"
echo "give the same two variables, and the build's PREFIX, to a later make of that tree (make install)"
