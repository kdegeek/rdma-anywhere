#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# build-wrf-macos.sh <WRF source> <prefix> - OPTIONAL, on a Mac: WRF, a large weather model we used as a validation
# workload for MPI over rdmany (README.md, last section). Not needed to use MPI: nothing else in this folder
# downloads or builds WRF.
#
# Status: written from the steps run by hand on two Macs on 2026-11-30; this script itself has not yet run end to end
# on a Mac.
#
# Builds WRF 4.8.1 for its idealised case em_quarter_ss, with MPI and OpenMP, with WRF's CMake build, into
# <prefix>/wrf. <prefix> is the one given to build-mpi-macos.sh, whose Open MPI must have been built with FORTRAN=yes
# (<prefix>/ompi/bin/mpif90).
#
# <WRF source>: WRF's v4.8.1 tag with its physics submodules, which its release tarball ships empty:
#   git clone --branch v4.8.1 --depth 1 --recurse-submodules --shallow-submodules https://github.com/wrf-model/WRF.git
#
# Needs a Fortran compiler, an OpenMP-capable C compiler (Apple's clang has none), CMake, make, m4, Python 3, and
# NetCDF-C with NetCDF-Fortran. The measured build took them all from conda-forge (README.md):
#   conda create -n wrf c-compiler fortran-compiler llvm-openmp cmake make m4 python netcdf-fortran libnetcdf hdf5
#   conda activate wrf
# With a conda environment active, its activation's default compiler flags (CFLAGS, FFLAGS, LDFLAGS...) are dropped.
# Settings:
#   NETCDF  the NetCDF-C and NetCDF-Fortran prefix (default: CONDA_PREFIX, the active conda environment)
#   JOBS    parallel jobs (default 4)
# Logs go to <prefix>/build/wrf/*.log.
set -eu
W=$(cd "${1:?usage: build-wrf-macos.sh <WRF source> <prefix>}" && pwd)
P=$(cd "${2:?usage: build-wrf-macos.sh <WRF source> <prefix>}" && pwd)
JOBS=${JOBS:-4}
[ "$(uname -s)" = Darwin ] || { echo "build-wrf-macos.sh: for macOS"; exit 2; }
if [ -n "${CONDA_PREFIX:-}" ]; then
	unset CFLAGS CXXFLAGS CPPFLAGS FFLAGS FCFLAGS FORTRANFLAGS LDFLAGS LDFLAGS_LD DEBUG_CFLAGS DEBUG_CXXFLAGS \
		DEBUG_FFLAGS DEBUG_FCFLAGS DEBUG_FORTRANFLAGS CMAKE_ARGS MESON_ARGS
fi

say() { echo "== $*"; }
fail() { echo "FAILED: $*"; exit 1; }
run() { # log command...
	l=$1; shift
	mkdir -p "$P/build/wrf"
	"$@" > "$P/build/wrf/$l.log" 2>&1 || { echo "FAILED: $l (see $P/build/wrf/$l.log)"; tail -20 "$P/build/wrf/$l.log"; exit 1; }
}

[ -n "$(ls -A "$W/phys/noahmp" 2>/dev/null)" ] ||
	fail "$W/phys/noahmp is empty: clone WRF with its submodules (the head of this script)"
[ -x "$P/ompi/bin/mpif90" ] || fail "no $P/ompi/bin/mpif90: build Open MPI with FORTRAN=yes first (build-mpi-macos.sh)"
NETCDF=${NETCDF:-${CONDA_PREFIX:-}}
[ -n "$NETCDF" ] || fail "NETCDF: the NetCDF-C and NetCDF-Fortran prefix (or activate the conda environment)"
export NETCDF PATH="$P/ompi/bin:$PATH"
for t in mpif90 mpicc gfortran clang cpp cmake make m4 python3 nc-config nf-config; do
	command -v "$t" > /dev/null || fail "missing tool: $t"
done
[ "$(command -v mpif90)" = "$P/ompi/bin/mpif90" ] || fail "mpif90 is $(command -v mpif90), not $P/ompi/bin/mpif90"
B=$P/build/wrf
say "WRF 4.8.1, em_quarter_ss, MPI and OpenMP: $(command -v mpif90), NetCDF $NETCDF"
rm -rf "$B" && mkdir -p "$B"	# a failed configure leaves a cache behind
(cd "$W" && python3 arch/configure_reader.py -c arch/configure.defaults -t cmake/template/arch_config.cmake \
	-o "$B/wrf_config.cmake" -x -p "GNU (gfortran/clang)") > "$B/stanza.log" 2>&1 ||
	{ cat "$B/stanza.log"; fail "WRF's stanza reader"; }
# Two fixes to the generated toolchain file (a build product, not WRF's source), for the macOS stanza only:
# (1) the stanza reader strips "-D" from every value, so CFLAGS_LOCAL "-w -O3 -c -DMACOS" comes out as
#     "-w -O3   MACOS", a bare word clang takes for an input file: put -DMACOS back;
# (2) WRF_ARCH_LOCAL comes out as one string, "NONSTANDARD_SYSTEM_SUBR MACOS", which WRF's CMakeLists uses as
#     the list of compile definitions without splitting it: write it as a CMake list.
# (Linux's GNU stanza has no -D in its C flags and one definition only, so neither shows there.)
sed -i '' 's/^\(set( CMAKE_C_FLAGS_INIT  *" -w -O3\)  *MACOS" )$/\1 -DMACOS" )/' "$B/wrf_config.cmake"
grep -q '^set( CMAKE_C_FLAGS_INIT  *" -w -O3 -DMACOS" )$' "$B/wrf_config.cmake" || fail "the C flags fix did not apply"
sed -i '' 's/^set( WRF_ARCH_LOCAL  *"NONSTANDARD_SYSTEM_SUBR MACOS"  *)$/set( WRF_ARCH_LOCAL "NONSTANDARD_SYSTEM_SUBR;MACOS" )/' \
	"$B/wrf_config.cmake"
grep -q '^set( WRF_ARCH_LOCAL "NONSTANDARD_SYSTEM_SUBR;MACOS" )$' "$B/wrf_config.cmake" || fail "the ARCH_LOCAL fix did not apply"
cd "$B"
run cmake cmake "$W" -DCMAKE_INSTALL_PREFIX="$P/wrf" -DCMAKE_TOOLCHAIN_FILE="$B/wrf_config.cmake" \
	-DCMAKE_BUILD_TYPE=Release -DWRF_CORE=ARW -DWRF_NESTING=BASIC -DWRF_CASE=EM_QUARTER_SS \
	-DUSE_MPI=ON -DUSE_OPENMP=ON
run make make -j"$JOBS" install
ls "$P/wrf/bin" "$P/wrf/test/em_quarter_ss"
say "done: $P/wrf"
