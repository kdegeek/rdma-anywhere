#!/bin/sh
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
# build-tb-bridge.sh <output directory>
#
# The two programs about macOS's Thunderbolt Bridge, built by themselves (they need neither the verbs library nor
# the kernel extension):
#   rdmany_tb_bridge      status, free, restore, private (tools/macos/rdmany_tb_bridge.c says what each does)
#   rdmany_bridge_state   what the provider's check sees, and the line it would print
# Compiles run under nice (NICE, default "nice -n 19"); CC defaults to clang. Nothing is installed.
set -eu
O=${1:?output directory}
if [ "$(uname -s)" != Darwin ]; then
	echo "build-tb-bridge.sh: for macOS (SystemConfiguration, IOKit)" >&2
	exit 1
fi
HERE=$(cd "$(dirname "$0")" && pwd); T=$(cd "$HERE/../.." && pwd)
CC=${CC:-clang}; NICE=${NICE:-nice -n 19}
mkdir -p "$O"
CF="-std=gnu11 -O2 -g -Wall -Wextra -I$T/rdmany/sys/macos"
$NICE $CC $CF "$HERE/rdmany_tb_bridge.c" "$T/rdmany/sys/macos/rdmany_bridge_darwin.c" \
	-framework SystemConfiguration -framework IOKit -framework CoreFoundation -o "$O/rdmany_tb_bridge"
$NICE $CC $CF "$HERE/rdmany_bridge_state.c" "$T/rdmany/sys/macos/rdmany_bridge_darwin.c" \
	-framework IOKit -framework CoreFoundation -o "$O/rdmany_bridge_state"
echo "made:"
ls -l "$O/rdmany_tb_bridge" "$O/rdmany_bridge_state" | awk '{print "  " $5, $9}'
