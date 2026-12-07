#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
#
# build.sh - build the rdmany_tb kernel extension (0.2.0) on a Mac with Xcode, at user level. Produces
# build/rdmany_tb.kext (signed ad hoc) and build/rdmany_tb.sha256 (the checksum of its executable, which an
# install script checks), checks the property list, and lists the undefined symbols. Then, beside them, the two
# programs about macOS's Thunderbolt Bridge (tools/macos/build-tb-bridge.sh): build/rdmany_tb_bridge, which
# install.sh runs to take this Mac's Thunderbolt ports out of that bridge, and build/rdmany_bridge_state, which
# only reads and shows what the library sees of it. Nothing is installed, nothing is loaded. Stops at the first
# error.
#
# Variables (all optional):
#   FAMILY_HEADER_DIR  the directory of AppleTBFamily.h (default: this directory)
#   CORE_DIR           the Linux link core's directory, linkcore.c and linkcore.h, compiled in place (default: its place
#                      in this tree)
#   KHDRS_DIR          the directory of rdmany-abi.h (default: its place in this tree)
#   INFO_PLIST         a property list put in the bundle in place of this directory's (for a builder whose
#                      machines need other values of the three "rdmany_tb" properties of interface 4)
#   LIB_ABI_HEADER     the library's copy of rdmany_tb-macos-abi.h, which must be byte for byte this directory's
#                      (default: its place in this tree; the build stops if it differs, and says so if it is
#                      missing)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE"
FAMILY_HEADER_DIR=${FAMILY_HEADER_DIR:-$HERE}
CORE_DIR=${CORE_DIR:-$HERE/../../../../rdmany/linkcore}
KHDRS_DIR=${KHDRS_DIR:-$HERE/../../../../rdmany/sys/linux/uapi}
INFO_PLIST=${INFO_PLIST:-$HERE/Info.plist}
LIB_ABI_HEADER=${LIB_ABI_HEADER:-$HERE/../user/rdmany_tb-macos-abi.h}
BRIDGE_BUILD=$HERE/../../../../tools/macos/build-tb-bridge.sh

[ -f "$FAMILY_HEADER_DIR/AppleTBFamily.h" ] || { echo "build.sh: no AppleTBFamily.h in FAMILY_HEADER_DIR" >&2; exit 1; }
[ -f "$BRIDGE_BUILD" ] || { echo "build.sh: no $BRIDGE_BUILD (the bridge tool's build)" >&2; exit 1; }
[ -f "$CORE_DIR/linkcore.c" ] && [ -f "$CORE_DIR/linkcore.h" ] || { echo "build.sh: no linkcore.c and linkcore.h in $CORE_DIR" >&2; exit 1; }
[ -f "$KHDRS_DIR/rdmany-abi.h" ] || { echo "build.sh: no rdmany-abi.h in $KHDRS_DIR" >&2; exit 1; }
[ -f "$INFO_PLIST" ] || { echo "build.sh: no property list at $INFO_PLIST" >&2; exit 1; }
# one interface, two files: the library's copy must be this one
if [ -f "$LIB_ABI_HEADER" ]; then
	cmp -s "$HERE/rdmany_tb-macos-abi.h" "$LIB_ABI_HEADER" || {
		echo "build.sh: $LIB_ABI_HEADER differs from rdmany_tb-macos-abi.h: the library and the extension would not speak the same interface" >&2
		exit 1
	}
else
	echo "build.sh: no library copy of rdmany_tb-macos-abi.h at $LIB_ABI_HEADER: not compared"
fi
CORE_DIR=$(cd "$CORE_DIR" && pwd)
KHDRS_DIR=$(cd "$KHDRS_DIR" && pwd)
FAMILY_HEADER_DIR=$(cd "$FAMILY_HEADER_DIR" && pwd)

SDK=$(xcrun --sdk macosx --show-sdk-path)
K="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
CXX="xcrun --sdk macosx clang++"
CC="xcrun --sdk macosx clang"
# the flags that built the installed extension
FLAGS="-arch arm64e -mkernel -nostdinc -isystem $K -DKERNEL -DKERNEL_PRIVATE=0 -DDRIVER_PRIVATE -DAPPLE -DNeXT -O2 -g -Wall -Wno-unused-parameter -fno-common -mmacosx-version-min=26.0"
# the include path, in this order (NOTES.md 1): this directory, compat/ (for <linux/types.h>), the link core's
# directory (linkcore.h), the interface header's directory; then the family's declarations
INC="-I$HERE -I$HERE/compat -I$CORE_DIR -I$KHDRS_DIR -I$FAMILY_HEADER_DIR"
CXXFLAGS="-std=gnu++17 -fapple-kext -fno-rtti -fno-exceptions -fno-builtin"

rm -rf build/obj
mkdir -p build/obj
# C: the link core (in place, through core_build.c), the shim, the kernel-mediated rules, the module information
$CC $FLAGS $INC -std=gnu11 "-DRTBM_CORE_C=\"$CORE_DIR/linkcore.c\"" -c core_build.c -o build/obj/core_build.o
$CC $FLAGS $INC -std=gnu11 -c kshim.c -o build/obj/kshim.o
$CC $FLAGS $INC -std=gnu11 -c kmed.c -o build/obj/kmed.o
$CC $FLAGS -std=gnu11 -c kmod_info.c -o build/obj/kmod_info.o
# C++: the shell and the Mac back end
$CXX $FLAGS $INC $CXXFLAGS -c rdmany_tb.cpp -o build/obj/rdmany_tb.o
$CXX $FLAGS $INC $CXXFLAGS -c hw_mac.cpp -o build/obj/hw_mac.o
# linked as the installed extension was
$CXX -arch arm64e -mkernel -nostdlib -Xlinker -kext -Xlinker -no_data_const -mmacosx-version-min=26.0 \
     build/obj/rdmany_tb.o build/obj/hw_mac.o build/obj/core_build.o build/obj/kshim.o build/obj/kmed.o \
     build/obj/kmod_info.o -lkmod -lkmodc++ -lcc_kext -o build/rdmany_tb

rm -rf build/rdmany_tb.kext
mkdir -p build/rdmany_tb.kext/Contents/MacOS
cp "$INFO_PLIST" build/rdmany_tb.kext/Contents/Info.plist
plutil -lint build/rdmany_tb.kext/Contents/Info.plist
cp build/rdmany_tb build/rdmany_tb.kext/Contents/MacOS/rdmany_tb
codesign --force --sign - --timestamp=none build/rdmany_tb.kext
codesign -v build/rdmany_tb.kext
shasum -a 256 build/rdmany_tb.kext/Contents/MacOS/rdmany_tb | cut -d' ' -f1 > build/rdmany_tb.sha256

# The undefined symbols: their count, then where the running system resolves each (a read-only query; it
# fails, and this script with it, if one is not resolved)
echo "undefined symbols: $(nm -u build/rdmany_tb | wc -l | tr -d ' ')"
kmutil libraries -p build/rdmany_tb.kext --undef-symbols > build/undefined-symbols.txt 2>&1 || {
	echo "build.sh: kmutil libraries failed: see build/undefined-symbols.txt" >&2
	exit 1
}
echo "kmutil libraries: $(wc -l < build/undefined-symbols.txt | tr -d ' ') lines in build/undefined-symbols.txt"

# The bridge tool and its read-only companion, in build/ beside the bundle, where install.sh looks for the tool
sh "$BRIDGE_BUILD" build

# No test switch in what is installed (the rule of 0.2, 2026-12-02; check-macos.sh's step 18 for the library): the
# strings of the executable, its property list and the two bridge tools hold no name of the test switches' families
# and no fault seed. No exception here. A name planted in a copy of the executable must be caught.
FAMILIES='RDMANY_TEST_[A-Z0-9_]+|RDMANY_TEST_[A-Z0-9_]+|RDFI_TEST_[A-Z0-9_]+|RTBM_TEST_[A-Z0-9_]+|(RDMANY|RDMANY)_FAULT_SEED'
# grep -a over every byte, not strings(1): a Mac's strings -a reads a Mach-O file's sections only, and would miss bytes
# outside them (the planted name below, appended, went unseen that way on 2026-12-02)
for f in build/rdmany_tb build/rdmany_tb.kext/Contents/Info.plist build/rdmany_tb_bridge build/rdmany_bridge_state; do
	if LC_ALL=C grep -aqE "$FAMILIES" "$f"; then
		echo "build.sh: $f names a test switch: $(LC_ALL=C grep -aoE "$FAMILIES" "$f" | sort -u | tr '\n' ' ')" >&2
		exit 1
	fi
done
cp build/rdmany_tb build/obj/planted && printf 'RTBM_TEST_PLANTED_BY_BUILD\0' >> build/obj/planted
if ! LC_ALL=C grep -aqE "$FAMILIES" build/obj/planted; then
	echo "build.sh: a test switch's name planted in a copy of the executable was not caught" >&2
	exit 1
fi
rm -f build/obj/planted
echo "no test switch named in the executable, its property list or the bridge tools (a planted name is caught)"
echo "built: build/rdmany_tb.kext ($(cat build/rdmany_tb.sha256)), build/rdmany_tb_bridge, build/rdmany_bridge_state"
