#!/bin/sh
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
# check-no-apple-link.sh <object, archive or library>...
#
# The release's plain build of the Mac library carries one link, our kernel extension's. The link over Apple's own
# RDMA over Thunderbolt is not in it. This checks that on what was built: none of the files given holds a symbol of
# that link (the engine's link over a device's queue pairs, rdmany/engine/tblink_uc.c; its devices, ucdev_verbs.c and
# ucdev_sim.c; the walk of the registry for Apple's cables, tblink_apple_scan.c; the back ends tbuc and tbucsim) nor
# the path of Apple's verbs library, which only that link opens. A build that carries none of it cannot open
# anything of Apple's, whatever RDMANY_MAC_LINK says.
#
#   exit 0   none of it in any file, said in one line
#   exit 1   FAIL, with the file, the symbols and the count of the path's occurrences: the stated reason
#   exit 2   a file that cannot be read, or that nm cannot list
#
# Read with nm (every symbol, local ones included) and with grep on the file's bytes; on a Mac a symbol's leading
# underscore is taken off first. rdma-core/macos/build-provider.sh runs it on the plain build's object; with
# RDMANY_APPLE_LINK=1 that script builds the link in, and this check then fails on its object, as it must.
set -u
if [ $# -lt 1 ]; then
	echo "usage: check-no-apple-link.sh <object, archive or library>..." >&2
	exit 2
fi
NAMES='rdmany_link_uc|rdmany_link_uc_sim|rdmany_link_uc_dev_list|tbu_[A-Za-z0-9_]+|tblink_uc[A-Za-z0-9_]*|ucdev_[A-Za-z0-9_]+|ucv_[A-Za-z0-9_]+|ucs_[A-Za-z0-9_]+|tblink_apple_[A-Za-z0-9_]+|tba_[A-Za-z0-9_]+|rdmany_backend_tbuc|rdmany_backend_tbucsim'
APPLE_LIB='/usr/lib/rdma/libibverbs'
bad=0
for f in "$@"; do
	if [ ! -r "$f" ]; then
		echo "check-no-apple-link.sh: $f cannot be read" >&2
		exit 2
	fi
	if ! nm "$f" > /dev/null 2>&1; then
		echo "check-no-apple-link.sh: nm cannot list $f (not an object, an archive or a library?)" >&2
		exit 2
	fi
	syms=$(nm "$f" 2>/dev/null | awk 'NF >= 2 { print $NF }' | sed 's/^_//' | grep -E "^($NAMES)\$" | sort -u | tr '\n' ' ')
	nlib=$(LC_ALL=C grep -a -c -e "$APPLE_LIB" "$f")
	nsym=$(echo $syms | wc -w | tr -d ' ')
	if [ "$nsym" != 0 ] || [ "$nlib" != 0 ]; then
		bad=1
		echo "FAIL: $f holds code of the link over Apple's own RDMA, which the release's plain build does not carry:" \
			"$nsym of its symbols${syms:+ ($(echo $syms | cut -c1-300))}; the path of Apple's verbs library ($APPLE_LIB) $nlib time(s)"
	else
		echo "no link over Apple's RDMA in $f: none of its symbols, and no path of Apple's verbs library"
	fi
done
exit $bad
