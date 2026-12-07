#!/bin/sh
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# fetch.sh <work dir> - downloads the libfabric release and its fabtests named
# in upstream.conf into <work dir>/dl, checks their SHA-256 before anything
# reads them, unpacks them into <work dir>/src, configures libfabric with a
# few software providers only (no verbs, no vendor providers) and builds and
# installs libfabric and fabtests under <work dir>/install. Nothing outside
# <work dir> is written.
#
# Then:  make LIBFABRIC_SRC=<work dir>/src/libfabric-<v> LIBFABRIC_BUILD=<work dir>/build/libfabric
# Builds run under nice -n 19 with JOBS (default 4) jobs.

set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=${1:?usage: fetch.sh <work dir>}
JOBS=${JOBS:-4}
. "$here/upstream.conf"

mkdir -p "$work/dl" "$work/src" "$work/build/libfabric" "$work/build/fabtests"
work=$(cd "$work" && pwd)

fetch() {	# url sha256
	f="$work/dl/$(basename "$1")"
	[ -f "$f" ] || curl -sSfL --max-time 300 -o "$f" "$1"
	sum=$( (sha256sum "$f" 2>/dev/null || shasum -a 256 "$f") | cut -d' ' -f1)
	if [ "$sum" != "$2" ]; then
		echo "fetch.sh: $f: SHA-256 $sum, expected $2; removed" >&2
		rm -f "$f"
		exit 1
	fi
	tar -xjf "$f" -C "$work/src"
}

fetch "$LIBFABRIC_URL" "$LIBFABRIC_SHA256"
fetch "$FABTESTS_URL" "$FABTESTS_SHA256"

cd "$work/build/libfabric"
nice -n 19 "$work/src/libfabric-$LIBFABRIC_VERSION/configure" --prefix="$work/install" \
	--enable-only --enable-tcp=yes --enable-udp=yes --enable-rxm=yes --enable-rxd=yes \
	--enable-shm=yes --disable-xpmem --with-cuda=no --with-rocr=no --with-ze=no \
	--with-neuron=no --with-synapseai=no > configure.log
nice -n 19 make -j"$JOBS" > make.log
make install > install.log

cd "$work/build/fabtests"
nice -n 19 "$work/src/fabtests-$LIBFABRIC_VERSION/configure" --prefix="$work/install" \
	--with-libfabric="$work/install" > configure.log
nice -n 19 make -j"$JOBS" > make.log
make install > install.log

echo "LIBFABRIC_SRC=$work/src/libfabric-$LIBFABRIC_VERSION LIBFABRIC_BUILD=$work/build/libfabric"
