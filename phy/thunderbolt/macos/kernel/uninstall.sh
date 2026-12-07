#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
#
# uninstall.sh - remove the kernel extension rdmany_tb (bundle rdmany_tb.kext) from this Mac.
#     sudo sh uninstall.sh
# Run by the user, by hand. A restart completes the removal. The copy install.sh saved (previous-installed/ beside
# the scripts), if any, stays: "sudo sh install.sh back" puts it in place. It does NOT put this Mac's Thunderbolt
# ports back into macOS's Thunderbolt Bridge, if install.sh's bridge step took them out: that change is the tool
# rdmany_tb_bridge's, kept in its own record, and a Mac that uses Apple's own RDMA still needs it. The last lines
# say whether such a record exists and the command that puts everything back.
#
# It refuses while a process holds a user client of the extension (read from the I/O registry as install.sh reads
# it; the names and functions both use are in install.sh, which must be beside this script). It unloads nothing
# from the running system: until the restart the extension stays as it is in memory.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$HERE/install.sh" ] || { echo "uninstall.sh: install.sh must sit beside it (it holds the names both use)" >&2; exit 1; }
RDMANY_TB_LIB=1
. "$HERE/install.sh"

[ "$(id -u)" = 0 ] || die "run with sudo"
refuse_if_clients
if [ ! -d "$EXT/$BUNDLE" ]; then
	echo "uninstall.sh: no $EXT/$BUNDLE: nothing to remove"
	exit 0
fi
rm -rf "${EXT:?}/$BUNDLE"
rm -f "$SAVE/$LAST_FILE"
echo "removed $EXT/$BUNDLE; restart this Mac to complete the removal."
if [ -d "$SAVE/$BUNDLE" ]; then
	echo "the copy install.sh saved stays in $SAVE/$BUNDLE ($(describe "$SAVE/$BUNDLE")); to put it back:" \
		"sudo sh install.sh back"
else
	echo "install.sh saved no copy here ($SAVE): nothing to put back"
fi
if [ -f "$BRIDGE_RECORD" ]; then
	echo "this Mac's Thunderbolt ports are out of macOS's Thunderbolt Bridge (rdmany_tb_bridge free); they stay so."
	if t=$(bridge_tool); then
		echo "to put the bridge back as it was: sudo $t restore"
	else
		echo "to put the bridge back as it was: sudo rdmany_tb_bridge restore (the tool is not beside this script)"
	fi
fi
