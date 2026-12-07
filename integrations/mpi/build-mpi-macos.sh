#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# build-mpi-macos.sh <sources> <prefix> [step ...] - on a Mac: the MPI stacks of README.md's macOS part, built as an
# ordinary user into <prefix> (no sudo, nothing installed elsewhere): libfabric with the provider rdmany, MPICH and
# Open MPI over it, and the OSU micro-benchmarks. The counterpart of build.sh (Linux).
# Status: run end to end on two Mac mini M1 on 2026-12-01 with the default steps (libfabric plugin mpich ompi osu)
# and default settings, at the 0.2 release candidate's library: exit 0 on both. MPICH_YIELD=nothing with the steps
# libfabric plugin mpich osu, on both on 2026-12-01 from 22:38 to 22:49 UTC: exit 0, MPICH configured with
# --enable-yield=nothing; osu_latency at 8 B kernel-mediated 6.63 µs against 14.01 with the default build. The fabtests
# step and FORTRAN=yes have not been run in this form yet.
#
# <sources> holds the release tarballs unpacked (each in its own folder, as the tarball names it):
#   libfabric-2.7.0             https://github.com/ofiwg/libfabric/releases/download/v2.7.0/libfabric-2.7.0.tar.bz2
#                               sha256 366000427e194d4ce22e272519b608afbebb1fc9915bcf5da924157a8a47fe10
#   fabtests-2.7.0              https://github.com/ofiwg/libfabric/releases/download/v2.7.0/fabtests-2.7.0.tar.bz2
#                               sha256 3dba5030e52db5f9f985217ce2e9557ffebf50934537fa56f9d08796189c271b
#   mpich-5.0.2                 https://github.com/pmodels/mpich/releases/download/v5.0.2/mpich-5.0.2.tar.gz
#                               sha256 928c2f18d350a91443fe8024ad01ce2c6009e9c551e0a73e797fc567f119137d
#   openmpi-5.0.10              https://download.open-mpi.org/release/open-mpi/v5.0/openmpi-5.0.10.tar.bz2
#                               sha256 0acecc4fc218e5debdbcb8a41d182c6b0f1d29393015ed763b2a91d5d7374cc6
#   osu-micro-benchmarks-7.5.3  https://mvapich.cse.ohio-state.edu/download/mvapich/osu-micro-benchmarks-7.5.3.tar.gz
#                               sha256 ab7f970659e14c9246f3eac43828573f519eabf34fff9734e6f831a862caea6b
# fabtests 2.7.0's release tarball lacks include/osx/osd.h and include/osx/malloc.h, which it needs on macOS: the
# fabtests step adds them to <sources>/fabtests-2.7.0 from the v2.7.0 tag, checked against the SHA-256 below.
#
# Steps, in this order (default: libfabric plugin mpich ompi osu):
#   libfabric  libfabric 2.7.0 with its tcp, udp and rxm providers only -> <prefix>/libfabric
#   fabtests   fabtests 2.7.0 -> <prefix>/libfabric/bin
#   plugin     the libfabric provider rdmany (integrations/libfabric) against VERBS_TREE's headers
#              -> <prefix>/libfabric-provider/librdmany-fi.so
#   mpich      MPICH 5.0.2, ch4:ofi -> <prefix>/mpich
#   ompi       Open MPI 5.0.10, mtl ofi and btl ofi, no UCX -> <prefix>/ompi
#   osu        OSU micro-benchmarks 7.5.3 for each MPI built -> <prefix>/osu-mpich, <prefix>/osu-ompi
# Settings:
#   VERBS_TREE   (plugin) the ported libibverbs tree, its library built with the provider linked in
#                (rdma-core/macos/README.md); the plug-in compiles against its include/ and compat/darwin/
#   FORTRAN      (ompi) yes: Open MPI with its Fortran bindings, for Fortran programs, built with the gfortran and
#                clang first on PATH (README.md: conda-forge's); no (default): without Fortran, the system's compiler
#   MPICH_YIELD  (mpich) given to MPICH's configure as --enable-yield=<value>; "nothing" makes MPICH's progress wait
#                spin instead of calling sched_yield() at every turn (README.md); empty (default): MPICH's own choice
#   JOBS         parallel jobs (default 4)
# With a conda environment active, its activation's default compiler flags (CFLAGS, FFLAGS, LDFLAGS...) are dropped,
# so that each package gets only the flags its own build system chooses, as in the measured builds.
# Each step logs to <prefix>/build/<step>/*.log.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
SRC=$(cd "${1:?usage: build-mpi-macos.sh <sources> <prefix> [step ...]}" && pwd)
mkdir -p "${2:?usage: build-mpi-macos.sh <sources> <prefix> [step ...]}"
P=$(cd "$2" && pwd)
shift 2
STEPS=${*:-libfabric plugin mpich ompi osu}
JOBS=${JOBS:-4}
FORTRAN=${FORTRAN:-no}
MPICH_YIELD=${MPICH_YIELD:-}
LF_SRC=$SRC/libfabric-2.7.0
LF_BUILD=$P/build/libfabric
[ "$(uname -s)" = Darwin ] || { echo "build-mpi-macos.sh: for macOS; on Linux use build.sh"; exit 2; }
if [ -n "${CONDA_PREFIX:-}" ]; then
	unset CFLAGS CXXFLAGS CPPFLAGS FFLAGS FCFLAGS FORTRANFLAGS LDFLAGS LDFLAGS_LD DEBUG_CFLAGS DEBUG_CXXFLAGS \
		DEBUG_FFLAGS DEBUG_FCFLAGS DEBUG_FORTRANFLAGS CMAKE_ARGS MESON_ARGS
fi

say() { echo "== $*"; }
fail() { echo "FAILED: $*"; exit 1; }
run() { # step log command...
	s=$1 l=$2; shift 2
	mkdir -p "$P/build/$s"
	"$@" > "$P/build/$s/$l.log" 2>&1 || { echo "FAILED: $s $l (see $P/build/$s/$l.log)"; tail -20 "$P/build/$s/$l.log"; exit 1; }
}
need() { # folder of <sources>
	[ -d "$SRC/$1" ] || fail "no $SRC/$1 (unpack its release tarball there)"
}

step_libfabric() {
	need libfabric-2.7.0
	say "libfabric 2.7.0 (tcp, udp, rxm)"
	mkdir -p "$LF_BUILD" && cd "$LF_BUILD"
	run libfabric configure "$LF_SRC/configure" --prefix="$P/libfabric" --enable-only \
		--enable-tcp=yes --enable-udp=yes --enable-rxm=yes
	run libfabric make make -j"$JOBS"
	run libfabric install make install
	"$P/libfabric/bin/fi_info" --version | head -2 || true
}

step_fabtests() {
	need fabtests-2.7.0
	[ -x "$P/libfabric/bin/fi_info" ] || fail "no libfabric in $P/libfabric: run the libfabric step first"
	say "fabtests 2.7.0"
	osx=$SRC/fabtests-2.7.0/include/osx
	mkdir -p "$osx"
	for h in osd.h:4e780463579a2862a8a976f2613d439c53756bdd37670269b1f217d8be593040 \
		 malloc.h:3417d35a8766aa69f78796fb41faf6df4d86b2885dbd0de6581787abd5447fc7; do
		f=${h%%:*} sum=${h#*:}
		[ -f "$osx/$f" ] || curl -sSfL --max-time 60 -o "$osx/$f" \
			"https://raw.githubusercontent.com/ofiwg/libfabric/v2.7.0/fabtests/include/osx/$f"
		got=$(shasum -a 256 "$osx/$f" | cut -d' ' -f1)
		[ "$got" = "$sum" ] || { rm -f "$osx/$f"; fail "fabtests include/osx/$f: SHA-256 $got, expected $sum; removed"; }
	done
	mkdir -p "$P/build/fabtests" && cd "$P/build/fabtests"
	run fabtests configure "$SRC/fabtests-2.7.0/configure" --prefix="$P/libfabric" --with-libfabric="$P/libfabric"
	run fabtests make make -j"$JOBS"
	run fabtests install make install
}

step_plugin() {
	VT=${VERBS_TREE:?VERBS_TREE: the ported libibverbs tree, built with the provider}
	VT=$(cd "$VT" && pwd)
	[ -f "$VT/include/infiniband/verbs.h" ] || fail "no include/infiniband/verbs.h in $VT"
	[ -f "$VT/build/lib/libibverbs-rdma-anywhere.1.dylib" ] || fail "no build/lib/libibverbs-rdma-anywhere.1.dylib in $VT"
	[ -f "$LF_BUILD/config.h" ] || fail "no configured libfabric in $LF_BUILD: run the libfabric step first"
	say "the libfabric provider rdmany"
	run plugin make make -C "$ROOT/integrations/libfabric" -j"$JOBS" LIBFABRIC_SRC="$LF_SRC" \
		LIBFABRIC_BUILD="$LF_BUILD" VERBS_CPPFLAGS="-I$VT/include -I$VT/compat/darwin" OUT="$P/libfabric-provider"
	ls -l "$P/libfabric-provider/librdmany-fi.so"
	echo "$VT" > "$P/libfabric-provider/verbs-tree.path"
}

step_mpich() {
	need mpich-5.0.2
	say "MPICH 5.0.2, ch4:ofi${MPICH_YIELD:+, --enable-yield=$MPICH_YIELD}"
	mkdir -p "$P/build/mpich" && cd "$P/build/mpich"
	run mpich configure "$SRC/mpich-5.0.2/configure" --prefix="$P/mpich" --with-device=ch4:ofi \
		--with-libfabric="$P/libfabric" --with-pm=hydra --disable-fortran --enable-fast=O2 --enable-g=none \
		${MPICH_YIELD:+--enable-yield=$MPICH_YIELD}
	run mpich make make -j"$JOBS"
	run mpich install make install
}

step_ompi() {
	need openmpi-5.0.10
	if [ "$FORTRAN" = yes ]; then
		command -v gfortran > /dev/null || fail "FORTRAN=yes and no gfortran on PATH (README.md: the conda environment)"
		say "Open MPI 5.0.10 with Fortran: CC=$(command -v clang) FC=$(command -v gfortran)"
		set -- --enable-mpi-fortran=all CC=clang FC=gfortran
	else
		say "Open MPI 5.0.10 without Fortran"
		set -- --disable-mpi-fortran
	fi
	mkdir -p "$P/build/ompi" && cd "$P/build/ompi"
	run ompi configure "$SRC/openmpi-5.0.10/configure" --prefix="$P/ompi" \
		--with-ofi="$P/libfabric" --without-ucx --without-psm2 --without-ucc \
		--without-cuda --without-rocm --without-lsf --without-tm --without-slurm \
		--with-hwloc=internal --with-libevent=internal \
		--disable-opencl --disable-rsmi --disable-gl --disable-nvml --disable-levelzero --disable-libxml2 \
		--with-pmix=internal --with-prrte=internal --disable-oshmem --enable-mpi1-compatibility "$@"
	run ompi make make -j"$JOBS"
	run ompi install make install
	"$P/ompi/bin/ompi_info" | grep -E 'MCA mtl: ofi|MCA btl: ofi|Fort use mpi_f08' || true
}

step_osu() {
	need osu-micro-benchmarks-7.5.3
	built=
	for m in mpich ompi; do
		[ -x "$P/$m/bin/mpicc" ] || continue
		say "OSU micro-benchmarks 7.5.3 with $m"
		mkdir -p "$P/build/osu-$m" && cd "$P/build/osu-$m"
		# macOS has no POSIX barriers, which osu_latency_mt uses: a small stand-in, forced into every file
		run "osu-$m" configure "$SRC/osu-micro-benchmarks-7.5.3/configure" --prefix="$P/osu-$m" \
			CC="$P/$m/bin/mpicc" CXX="$P/$m/bin/mpicxx" CPPFLAGS="-include $HERE/osu-darwin-barrier.h"
		run "osu-$m" make make -j"$JOBS"
		run "osu-$m" install make install
		built="$built $m"
	done
	[ -n "$built" ] || fail "no MPI in $P: build mpich or ompi first"
}

for s in $STEPS; do
	case $s in
	libfabric|fabtests|plugin|mpich|ompi|osu) (cd "$P" && "step_$s") || exit 1 ;;
	*) echo "unknown step $s (libfabric fabtests plugin mpich ompi osu)"; exit 2 ;;
	esac
done
say "done: $STEPS"
