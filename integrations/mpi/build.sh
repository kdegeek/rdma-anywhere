#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# build.sh <sources> <prefix> [step ...] - the MPI stacks of README.md, built as an ordinary user into <prefix>.
#
# <sources> holds the release tarballs unpacked (each in its own folder, as the tarball names it):
#   ucx-1.20.1                  https://github.com/openucx/ucx/releases/download/v1.20.1/ucx-1.20.1.tar.gz
#                               sha256 545c419a7b5e04643cb8bff5a19b3b5071a8f8f0605f1e8efb36f8f3d7bfb9d3
#   openmpi-5.0.10              https://download.open-mpi.org/release/open-mpi/v5.0/openmpi-5.0.10.tar.bz2
#                               sha256 0acecc4fc218e5debdbcb8a41d182c6b0f1d29393015ed763b2a91d5d7374cc6
#   mpich-5.0.2                 https://github.com/pmodels/mpich/releases/download/v5.0.2/mpich-5.0.2.tar.gz
#                               sha256 928c2f18d350a91443fe8024ad01ce2c6009e9c551e0a73e797fc567f119137d
#   osu-micro-benchmarks-7.5.3  https://mvapich.cse.ohio-state.edu/download/mvapich/osu-micro-benchmarks-7.5.3.tar.gz
#                               sha256 ab7f970659e14c9246f3eac43828573f519eabf34fff9734e6f831a862caea6b
# libfabric 2.7.0 comes through integrations/libfabric/fetch.sh (it downloads and checks its own tarball), unless
# LIBFABRIC names an installed libfabric 2.7.0 prefix and LIBFABRIC_SRC, LIBFABRIC_BUILD its source and configured
# build directory (the plug-in compiles against them).
#
# Steps, in this order (default all): ucx libfabric plugin ompi mpich osu
#   ucx        UCX 1.20.1 with its verbs transports, against the system's rdma-core headers -> <prefix>/ucx
#   libfabric  libfabric 2.7.0 (tcp, udp, rxm, rxd, shm) under <prefix>/libfabric-work -> its install/
#   plugin     the libfabric provider rdmany -> <prefix>/libfabric-provider/librdmany-fi.so
#   ompi       Open MPI 5.0.10 with UCX, libfabric and Fortran -> <prefix>/ompi (needs gfortran; FORTRAN=no
#              builds it without). The internal hwloc's GPU and OpenCL probes are off: with --without-rocm alone it
#              tries to build an OpenCL plug-in against "no/opencl" and fails
#   mpich      MPICH 5.0.2, ch4:ofi -> <prefix>/mpich
#   osu        OSU micro-benchmarks 7.5.3 for each MPI -> <prefix>/osu-ompi, <prefix>/osu-mpich
# JOBS (default 8) parallel jobs. VERBS: an rdma-core build or install tree for UCX's --with-verbs, when the
# system has no rdma-core development headers (libibverbs-dev on Debian/Ubuntu, rdma-core-devel on Fedora).
# Each step logs to <prefix>/build/<step>/*.log.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
SRC=$(cd "${1:?usage: build.sh <sources> <prefix> [step ...]}" && pwd)
mkdir -p "${2:?usage: build.sh <sources> <prefix> [step ...]}"
P=$(cd "$2" && pwd)
shift 2
STEPS=${*:-ucx libfabric plugin ompi mpich osu}
JOBS=${JOBS:-8}
FORTRAN=${FORTRAN:-yes}
LFW=$P/libfabric-work
LIBFABRIC=${LIBFABRIC:-$LFW/install}
LIBFABRIC_SRC=${LIBFABRIC_SRC:-$LFW/src/libfabric-2.7.0}
LIBFABRIC_BUILD=${LIBFABRIC_BUILD:-$LFW/build/libfabric}

say() { echo "== $*"; }
run() { # step log command...
	s=$1 l=$2; shift 2
	mkdir -p "$P/build/$s"
	"$@" > "$P/build/$s/$l.log" 2>&1 || { echo "FAILED: $s $l (see $P/build/$s/$l.log)"; tail -20 "$P/build/$s/$l.log"; exit 1; }
}

step_ucx() {
	say "UCX 1.20.1"
	mkdir -p "$P/build/ucx" && cd "$P/build/ucx"
	run ucx configure "$SRC/ucx-1.20.1/configure" --prefix="$P/ucx" --with-verbs${VERBS:+="$VERBS"} \
		--without-mlx5 --without-efa --without-rdmacm --without-cuda --without-rocm --without-ze \
		--without-gdrcopy --without-knem --without-xpmem --without-java --without-go \
		--disable-doxygen-doc --enable-mt
	run ucx make make -j"$JOBS"
	run ucx install make install
	"$P/ucx/bin/ucx_info" -v | head -1
}

step_libfabric() {
	say "libfabric 2.7.0 (integrations/libfabric/fetch.sh)"
	run libfabric fetch sh "$ROOT/integrations/libfabric/fetch.sh" "$LFW"
}

step_plugin() {
	say "the libfabric provider rdmany"
	run plugin make make -C "$ROOT/integrations/libfabric" -j"$JOBS" LIBFABRIC_SRC="$LIBFABRIC_SRC" \
		LIBFABRIC_BUILD="$LIBFABRIC_BUILD" OUT="$P/libfabric-provider"
	ls -l "$P/libfabric-provider/librdmany-fi.so"
}

step_ompi() {
	say "Open MPI 5.0.10"
	f=--enable-mpi-fortran=all
	[ "$FORTRAN" = yes ] || f=--disable-mpi-fortran
	mkdir -p "$P/build/ompi" && cd "$P/build/ompi"
	run ompi configure "$SRC/openmpi-5.0.10/configure" --prefix="$P/ompi" \
		--with-ucx="$P/ucx" --with-ofi="$LIBFABRIC" --without-psm2 --without-ucc \
		--without-cuda --without-rocm --with-hwloc=internal --with-libevent=internal \
		--disable-opencl --disable-rsmi --disable-gl --disable-nvml --disable-levelzero --disable-libxml2 \
		--with-pmix=internal --with-prrte=internal $f --disable-oshmem
	run ompi make make -j"$JOBS"
	run ompi install make install
	"$P/ompi/bin/ompi_info" | grep -E 'MCA pml: ucx|MCA mtl: ofi'
}

step_mpich() {
	say "MPICH 5.0.2"
	mkdir -p "$P/build/mpich" && cd "$P/build/mpich"
	run mpich configure "$SRC/mpich-5.0.2/configure" --prefix="$P/mpich" \
		--with-device=ch4:ofi --with-libfabric="$LIBFABRIC" --with-pm=hydra --disable-fortran \
		--without-cuda --without-hip --without-ze
	run mpich make make -j"$JOBS"
	run mpich install make install
}

step_osu() {
	for m in ompi mpich; do
		[ -x "$P/$m/bin/mpicc" ] || { echo "no $P/$m/bin/mpicc: build $m first"; exit 1; }
		say "OSU micro-benchmarks 7.5.3 with $m"
		mkdir -p "$P/build/osu-$m" && cd "$P/build/osu-$m"
		run "osu-$m" configure "$SRC/osu-micro-benchmarks-7.5.3/configure" --prefix="$P/osu-$m" \
			CC="$P/$m/bin/mpicc" CXX="$P/$m/bin/mpicxx"
		run "osu-$m" make make -j"$JOBS"
		run "osu-$m" install make install
	done
}

for s in $STEPS; do
	case $s in
	ucx|libfabric|plugin|ompi|mpich|osu) "step_$s" ;;
	*) echo "unknown step $s (ucx libfabric plugin ompi mpich osu)"; exit 2 ;;
	esac
done
say "done: $STEPS"
