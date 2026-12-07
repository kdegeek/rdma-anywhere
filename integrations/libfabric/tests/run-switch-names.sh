#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-switch-names.sh <rows|mustfail> - no testing switch's name in a non-testing build of the plug-in, at any
# optimisation level (Round 31, S4): the switches are macros that drop the name without RDFI_TESTING (rdmany_ep.c,
# test_switch and test_number).
#
#   rows      this tree's plug-in, built plain (TESTING=0) at -O0, -O1, -O2 and -O3: `strings` finds no FI_RDMANY_TEST_
#             in librdmany-fi.so; and its testing build (TESTING=1, -O2) names them (the count's control).
#   mustfail  the tree at REF (a commit before S4, taken with git archive) built plain at -O0: its object keeps the
#             names, the stated reason (they were string literals passed to functions that only -O1 and up inlined).
#
# Environment: LIBFABRIC_SRC, LIBFABRIC_BUILD (as the Makefile takes them), OUTDIR (the builds, default
# /tmp/rdfi-switch-names), REF (mustfail), JOBS (default 8). Builds run under nice -n 19.
set -u
mode=${1:-rows}
case $mode in rows|mustfail) ;; *) echo "run-switch-names.sh: rows or mustfail" >&2; exit 2 ;; esac
: "${LIBFABRIC_SRC:?}" "${LIBFABRIC_BUILD:?}"
OUTDIR=${OUTDIR:-/tmp/rdfi-switch-names} JOBS=${JOBS:-8}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUTDIR"
pass=0; fail=0
build() {	# tree out testing cflags -> the count of FI_RDMANY_TEST_ strings, or "build-failed"
	rm -rf "$2"
	if ! nice -n 19 make -s -C "$1/integrations/libfabric" -j"$JOBS" LIBFABRIC_SRC="$LIBFABRIC_SRC" \
		LIBFABRIC_BUILD="$LIBFABRIC_BUILD" OUT="$2" TESTING="$3" CFLAGS="$4" > "$2.log" 2>&1; then
		echo build-failed; return
	fi
	strings "$2/librdmany-fi.so" | grep -c FI_RDMANY_TEST_
}
if [ $mode = rows ]; then
	tree=$(cd "$HERE/../../.." && pwd)
	for o in -O0 -O1 -O2 -O3; do
		c=$(build "$tree" "$OUTDIR/plain$o" 0 "$o -g")
		if [ "$c" = 0 ]; then pass=$((pass + 1)); echo "PASS  plain $o: 0 FI_RDMANY_TEST_ strings"
		else fail=$((fail + 1)); echo "FAIL  plain $o: $c FI_RDMANY_TEST_ strings"; fi
	done
	c=$(build "$tree" "$OUTDIR/testing-O2" 1 "-O2 -g")
	if [ "$c" != build-failed ] && [ "$c" -gt 0 ]; then pass=$((pass + 1)); echo "PASS  testing -O2 (control): $c FI_RDMANY_TEST_ strings"
	else fail=$((fail + 1)); echo "FAIL  testing -O2 (control): $c FI_RDMANY_TEST_ strings"; fi
	echo "passed $pass, failed $fail ($OUTDIR)"
	[ $fail = 0 ] && { echo "SERIES PASS"; exit 0; }
	echo "SERIES FAIL"; exit 1
fi
: "${REF:?give REF, a commit before S4}"
src=$OUTDIR/ref-tree; rm -rf "$src"; mkdir -p "$src"
git -C "$(git -C "$HERE" rev-parse --show-toplevel)" archive "$REF" integrations/libfabric rdmany/cm rdmany/include |
	tar -x -C "$src"
c=$(build "$src" "$OUTDIR/ref-plain-O0" 0 "-O0 -g")
if [ "$c" != build-failed ] && [ "$c" -gt 0 ]; then
	echo "MUST-FAIL PASS: the plug-in of $REF, plain at -O0, names $c FI_RDMANY_TEST_ strings: the row fails on it, as it must"
	exit 0
fi
echo "MUST-FAIL FAIL: the plug-in of $REF, plain at -O0: $c"
exit 1
