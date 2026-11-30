#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
#
# uninstall.sh - remove the kernel extension rdmany_tb (bundle rdmany_tb.kext) from this Mac.
#     sudo sh uninstall.sh
# Run by the user, by hand. A restart completes the removal. It does NOT reinstall the previous extension: for
# that, "sudo sh install.sh back", which also removes this one.
#
# It refuses while a process holds a user client of either extension (read from the I/O registry as install.sh
# reads it; the previous extension's names sit at the head of install.sh, which must be beside this script). It
# unloads nothing from the running system: until the restart the extension stays as it is in memory.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$HERE/install.sh" ] || { echo "uninstall.sh: install.sh must sit beside it (it holds the names both use)" >&2; exit 1; }
RDMANY_TB_LIB=1
. "$HERE/install.sh"

[ "$(id -u)" = 0 ] || die "run with sudo"
refuse_if_clients
if [ ! -d "$EXT/$NEW_BUNDLE" ]; then
	echo "uninstall.sh: no $EXT/$NEW_BUNDLE: nothing to remove"
	exit 0
fi
rm -rf "${EXT:?}/$NEW_BUNDLE"
echo "removed $EXT/$NEW_BUNDLE; restart this Mac to complete the removal."
if [ -d "$EXT/$PREV_BUNDLE" ]; then
	echo "the previous extension is in $EXT and stays."
else
	echo "no previous extension is installed now; the saved one (if any) is put back only by: sudo sh install.sh back"
fi
