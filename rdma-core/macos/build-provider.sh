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
#   - the glue: provider.c (the same on every system), provider_macos.c (this system's side of its seam) and
#     rdmany_bridge_darwin.c (the look at macOS's Thunderbolt Bridge at the first device opened),
#     compiled against the ported library's headers (compat/darwin first, then include/), as its Makefile
#     compiles its own sources.
# A Mac has no objcopy: Apple's `ld -r` renames with -alias and hides with -exported_symbols_list (measured on
# a Mac: the renamed names stay global, the original names and every helper become local).
#
# <libibverbs tree> is the tree import.py made (include/config.h, include/infiniband/darwin.h, compat/darwin/).
# Compiles and links run under nice (NICE, default "nice -n 19"); CC defaults to clang. Nothing is installed and
# the library is not linked here: its Makefile does that, given the object and <output directory>/rdmany.exports, the
# provider's names the library exports beside rdma-core's (the last lines printed say how).
#
# WHICH LINKS THE LIBRARY CARRIES ON A MAC. The plain build (this script as it is run, and as check-macos.sh runs
# it) carries one: our kernel extension's. The link over Apple's own RDMA over Thunderbolt is not in this release:
# its sources stay in the tree (rdmany/engine/tblink_uc.c, ucdev_sim.c, ucdev_verbs.c, tblink_apple_scan.c, and the seam's
# parts between "#ifdef RDMANY_APPLE_LINK" lines in provider_macos.c) and are neither compiled nor linked, and the
# plain object is checked to hold none of them (tests/rdmany/verbs/check-no-apple-link.sh) before this script ends.
#   RDMANY_APPLE_LINK=1   (in the environment; off by default) builds that link in as well: for the update that
#                         brings it back, and for its own tests. Such an object is not the release's.
#   rdma-core/macos/build-provider.sh --engine-lists   prints the engine's sources of each kind and stops (on any system: the glue's
#                                   make check reads them, tests/rdmany/verbs/Makefile).
set -eu
# the engine's sources (rdmany/engine/<name>.c): the plain build's; those the link over Apple's RDMA adds (ucdev_verbs.c is
# compiled apart, below, against Apple's header); those that compile only on a Mac
ENG_SRCS="rdmany/engine/transport rdmany/engine/verbs_front phy/sim/backend_sim rdmany/engine/rxpool rdmany/engine/backend_link phy/sim/link_sim rdmany/engine/link_route rdmany/engine/link_stripe rdmany/engine/link_loop phy/thunderbolt/macos/user/tb_link_macos"
ENG_SRCS_APPLE="phy/uc/link_uc phy/uc/ucdev_sim phy/uc/macos/apple_scan phy/uc/ucdev_verbs"
ENG_SRCS_MAC_ONLY="phy/thunderbolt/macos/user/tb_link_macos phy/uc/macos/apple_scan"
# -DRDMANY_UC: the engine's back ends tbuc and tbucsim (backend_link.c, verbs_front.c). -I<rdmany>/cm: that link signs its
# meeting's records with the connection manager's HMAC-SHA256 (rcm_hmac.h)
ENG_DEFS_APPLE="-DRDMANY_UC"
if [ "${1:-}" = --engine-lists ]; then
	echo "plain: $ENG_SRCS"
	echo "apple: $ENG_SRCS_APPLE"
	echo "mac-only: $ENG_SRCS_MAC_ONLY"
	echo "apple-defs: $ENG_DEFS_APPLE"
	exit 0
fi
case "${RDMANY_APPLE_LINK:-0}" in
0|"") APPLE=0 ;;
1) APPLE=1 ;;
*) echo "rdma-core/macos/build-provider.sh: RDMANY_APPLE_LINK is 1 (build the link over Apple's RDMA too) or 0 or unset (the plain build)" >&2; exit 1 ;;
esac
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
srcs="$ENG_SRCS"
if [ $APPLE = 1 ]; then
	ECF="$ECF $ENG_DEFS_APPLE -I$T/rdmany/cm -I$T/phy/uc/macos"
	for f in $ENG_SRCS_APPLE; do
		[ "$(basename "$f")" = ucdev_verbs ] || srcs="$srcs $f"
	done
fi
objs=""
for f in $srcs; do
	b=$(basename "$f")
	$NICE $CC $ECF -c "$T/$f.c" -o "$O/eng/$b.o"
	objs="$objs $O/eng/$b.o"
done
# (objects of an earlier build with the other setting must not be taken for this one's: only those listed are linked)
if [ $APPLE = 1 ]; then
# The link over Apple's own RDMA (tblink_uc.c over ucdev_verbs.c): ucdev_verbs.c speaks to Apple's verbs library, which
# it opens by path, so it is compiled against that library's header, the SDK's <infiniband/verbs.h> (its port
# attributes are four bytes shorter than rdma-core's), with only the engine's rdmany headers beside it. An SDK
# without that header (before macOS 26.2) has no such library either: the file is then compiled against the engine's
# own header, whose layouts agree in everything it reads, and finds no library to open when it runs.
mkdir -p "$O/eng/inc"
ln -sfn "$T/rdmany/include/rdmany" "$O/eng/inc/rdmany"
UCF="-O2 -g -std=gnu11 -Wall -Wextra -fPIC -fno-common -I$O/eng/inc -pthread"
if ! echo '#include <infiniband/verbs.h>' | $CC $UCF -E -x c - > /dev/null 2>&1; then
	UCF="$ECF"
fi
$NICE $CC $UCF -c "$T/phy/uc/ucdev_verbs.c" -o "$O/eng/ucdev_verbs.o"
objs="$objs $O/eng/ucdev_verbs.o"
fi
$NICE ld -r -o "$O/eng/eng.raw.o" $objs

# ---- the glue (compiled before the engine's partial link: the names it calls decide what stays global)
# rdma-core's <infiniband/verbs.h> here: the library's include/ comes before the engine's include directory,
# which is there for rdmany/glue.h only (as in rdma-core/linux/build-provider.sh); rdmany/include for the provider's own extension,
# rdmanydv.h; the Mac link's folder for tb_link_macos_scan.h.
GCF="-std=gnu11 -O2 -g -fPIC -Wall -Wextra -Wno-sign-compare -Wno-unused-parameter -Wno-missing-field-initializers \
-DVERBS_DEBUG -I$L/compat/darwin -I$L/include -I$L -I$T/rdmany/verbs -I$T/rdmany/sys/macos -I$T/rdmany/include -I$T/phy/thunderbolt/macos/user"
# the seam's parts for the link over Apple's RDMA (provider_macos.c): only where that link is built
if [ $APPLE = 1 ]; then
	GCF="$GCF -DRDMANY_APPLE_LINK -I$T/phy/uc/macos"
fi
$NICE $CC $GCF -c "$T/rdmany/verbs/provider.c" -o "$O/provider.o"
$NICE $CC $GCF -c "$T/rdmany/sys/macos/provider_macos.c" -o "$O/provider_macos.o"
$NICE $CC $GCF -c "$T/rdmany/sys/macos/rdmany_bridge_darwin.c" -o "$O/rdmany_bridge_darwin.o"

# What stays global: every `ibv_*` under its new name, and every name of the engine the glue calls, read from the
# glue's objects (nm -u) rather than kept in a list by hand: a list kept by hand missed rdmany_verbs_qp_fail_cause when the
# provider began to call it (0.2-base-3, 2026-12-02), which surfaced only at the link. A name the glue calls that the
# engine does not define stops the build here, by name. Beside them, the names that programs other than the provider
# link against eng.o for (ENG_TEST_GLOBALS: the provider's policy test reaches the loop back end by name; the link
# over Apple's RDMA names ucdev_verbs in its header), checked the same way.
nm -g --defined-only "$O/eng/eng.raw.o" | awk '{print $3}' | sort -u > "$O/eng/defined.txt"
grep '^_ibv_' "$O/eng/defined.txt" > "$O/eng/ibv.txt" || true
sed 's/^_/_eng_/' "$O/eng/ibv.txt" > "$O/eng/keep.txt"
for f in "$O/provider.o" "$O/provider_macos.o" "$O/rdmany_bridge_darwin.o"; do
	nm -g --defined-only "$f"
done | awk '{print $3}' | sort -u > "$O/eng/glue_def.txt"
nm -u "$O/provider.o" "$O/provider_macos.o" "$O/rdmany_bridge_darwin.o" | grep -E '^_(rdmany_verbs_|rdmany_|rdmany_link_|tbk_|rdmany_link_tb_|ucdev_)' |
	sort -u | comm -23 - "$O/eng/glue_def.txt" > "$O/eng/calls.txt"
ENG_TEST_GLOBALS="rdmany_backend_tbloop"
if [ $APPLE = 1 ]; then
	ENG_TEST_GLOBALS="$ENG_TEST_GLOBALS ucdev_verbs"
fi
for s in $ENG_TEST_GLOBALS; do echo "_$s"; done >> "$O/eng/calls.txt"
sort -u -o "$O/eng/calls.txt" "$O/eng/calls.txt"
missing=$(comm -23 "$O/eng/calls.txt" "$O/eng/defined.txt")
if [ -n "$missing" ]; then
	echo "rdma-core/macos/build-provider.sh: the glue (or a test program, ENG_TEST_GLOBALS) calls these, which the engine does not define:" >&2
	echo "$missing" >&2
	exit 1
fi
cat "$O/eng/calls.txt" >> "$O/eng/keep.txt"
for s in open_device close_device alloc_pd dealloc_pd dereg_mr create_cq destroy_cq modify_qp destroy_qp query_port destroy_ah \
	 create_srq modify_srq destroy_srq; do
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

# ---- the one object
$NICE ld -r -o "$O/rdmany.o" "$O/provider.o" "$O/provider_macos.o" "$O/rdmany_bridge_darwin.o" "$O/eng/eng.o"
if nm -u "$O/rdmany.o" | grep -Eq '^_(eng_|rdmany_verbs_|rdmany_|rdmany_link_|tbk_|rdmany_link_tb_)'; then
	echo "rdma-core/macos/build-provider.sh: rdmany.o leaves these of the engine undefined:" >&2
	nm -u "$O/rdmany.o" | grep -E '^_(eng_|rdmany_verbs_|rdmany_|rdmany_link_|tbk_|rdmany_link_tb_)' >&2
	exit 1
fi

# What the library exports of the provider beside rdma-core's names (its Makefile's PROVIDER_EXPORTS, one name a line,
# no comment, as the gate counts the lines): rdmany_debug_dgram_stats, the engine's datagram counts of this process
# (rdmany/glue.h), which the engine's scenarios read through the provider as on Linux, where the plug-in keeps the
# name global; rdmanydv_qp_reads_status (rdmany/include/rdmanydv.h), the provider's own extension, which librdmacm's
# connection manager finds with dlsym (rdmany/cm/rcm.c) and the Linux plug-in exports in its version node RDMANYDV_1.
# Each name must be one rdmany.o defines. The provider's own functions are read from its header, every function
# rdmanydv.h declares (a line of the form "int rdmanydv_<name>(", as the Linux plug-in's version node lists them),
# not kept here by hand: a list kept by hand missed rdmanydv_qp_failure when the header gained it (0.2-base-3).
RDMANYDV=$(sed -n 's/^[a-z][a-z_ ]* \**\(rdmanydv_[a-z_]*\)(.*/\1/p' "$T/rdmany/include/rdmanydv.h" | sort -u | tr '\n' ' ')
if [ -z "$RDMANYDV" ]; then
	echo "rdma-core/macos/build-provider.sh: no function found in $T/rdmany/include/rdmanydv.h" >&2
	exit 1
fi
ENG_EXPORTS="rdmany_debug_dgram_stats $RDMANYDV"
: > "$O/rdmany.exports"
for s in $ENG_EXPORTS; do
	if ! nm -g --defined-only "$O/rdmany.o" | awk '{print $3}' | grep -qx "_$s"; then
		echo "rdma-core/macos/build-provider.sh: rdmany.o does not define $s, which the library is to export" >&2
		exit 1
	fi
	echo "_$s" >> "$O/rdmany.exports"
done

# ---- which links the object carries
# The plain build: nothing of the link over Apple's RDMA, checked on the object itself (its symbols, and the path of
# Apple's verbs library, which only that link opens). A plain build that holds any of it stops here, by name.
if [ $APPLE = 0 ]; then
	sh "$T/tests/rdmany/verbs/check-no-apple-link.sh" "$O/rdmany.o"
	echo "links on a Mac: our kernel extension's, and no other (Apple's own RDMA is not in this build)"
else
	echo "links on a Mac: our kernel extension's AND the link over Apple's own RDMA (RDMANY_APPLE_LINK=1): NOT the release's plain build"
fi

echo "made:"
ls -l "$O/eng/eng.o" "$O/provider.o" "$O/provider_macos.o" "$O/rdmany_bridge_darwin.o" "$O/rdmany.o" "$O/rdmany.exports" | awk '{print "  " $5, $9}'
echo "the engine: $(wc -l < "$O/eng/ibv.txt" | tr -d ' ') ibv_* entry points renamed eng_ibv_*, $(wc -l < "$O/eng/keep.txt" | tr -d ' ') global names in all ($O/eng/keep.txt)"
nm -u "$O/rdmany.o" | sort -u > "$O/rdmany.undefined.txt"
echo "rdmany.o needs $(wc -l < "$O/rdmany.undefined.txt" | tr -d ' ') names from outside ($O/rdmany.undefined.txt):" \
	"libc, rdma-core's libibverbs, IOKit and CoreFoundation (the Mac link)"
echo "to link it into the library (the library's Makefile, PROVIDER_OBJS_EXTRA, PROVIDER_EXPORTS and PROVIDER_LDLIBS):"
echo "  make -C $L lib PROVIDER_OBJS_EXTRA=$O/rdmany.o PROVIDER_EXPORTS=$O/rdmany.exports PROVIDER_LDLIBS='-framework IOKit -framework CoreFoundation'"
echo "give the same three variables, and the build's PREFIX, to a later make of that tree (make install)"
