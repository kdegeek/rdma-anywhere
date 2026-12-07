#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# build-wrf.sh <sources> <prefix> [step ...] - optional: WRF, a large weather model we used as a validation workload
# for MPI over rdmany (README.md, last section). Not needed to use MPI. It builds WRF 4.8.1 for its idealised case
# em_quarter_ss with the Open MPI that build.sh put in <prefix>/ompi (built with Fortran, build.sh's default).
#
# <sources> holds:
#   hdf5-1.14.6           https://github.com/HDFGroup/hdf5/releases/download/hdf5_1.14.6/hdf5-1.14.6.tar.gz
#                         sha256 e4defbac30f50d64e1556374aa49e574417c9e72c6b1de7a4ff88c4b1bea6e9b
#   netcdf-c-4.9.3        https://downloads.unidata.ucar.edu/netcdf-c/4.9.3/netcdf-c-4.9.3.tar.gz
#                         sha256 a474149844e6144566673facf097fea253dc843c37bc0a7d3de047dc8adda5dd
#   netcdf-fortran-4.6.2  https://downloads.unidata.ucar.edu/netcdf-fortran/4.6.2/netcdf-fortran-4.6.2.tar.gz
#                         sha256 df26b99d9003c93a8bc287b58172bf1c279676f8c10d6dd0daf8bc7204877096
#   (each tarball unpacked in its own folder, as the tarball names it), and WRF's v4.8.1 tag cloned with its physics
#   submodules (its release tarball ships them empty):
#   WRF-4.8.1             git clone --branch v4.8.1 --depth 1 --recurse-submodules --shallow-submodules \
#                             https://github.com/wrf-model/WRF.git <sources>/WRF-4.8.1
#
# Steps, in this order (default both):
#   netcdf  HDF5, NetCDF-C (NetCDF-4, no DAP) and NetCDF-Fortran, shared, with an rpath -> <prefix>/netcdf.
#           NetCDF-4 although the case writes classic files: NetCDF-Fortran 4.6.2's classic-only source does not
#           build from its release tarball (it includes files the tarball does not ship).
#   wrf     WRF's CMake build, stanza "GNU (gfortran/gcc)", ARW core, case EM_QUARTER_SS, MPI and OpenMP (dm+sm;
#           OPENMP=no: MPI only) -> <prefix>/wrf; the case's folder is <prefix>/wrf/test/em_quarter_ss
# Needs gcc, gfortran, make, cmake, m4, python3 and zlib's headers (zlib1g-dev on Debian/Ubuntu, zlib-devel on
# Fedora). JOBS (default 8) parallel jobs. Each step logs to <prefix>/build/<step>/*.log.
set -eu
SRC=$(cd "${1:?usage: build-wrf.sh <sources> <prefix> [step ...]}" && pwd)
P=$(cd "${2:?usage: build-wrf.sh <sources> <prefix> [step ...]}" && pwd)
shift 2
STEPS=${*:-netcdf wrf}
JOBS=${JOBS:-8}
OPENMP=${OPENMP:-yes}
N=$P/netcdf
RP="-Wl,-rpath,$N/lib"

say() { echo "== $*"; }
run() { # step log command...
	s=$1 l=$2; shift 2
	mkdir -p "$P/build/$s"
	"$@" > "$P/build/$s/$l.log" 2>&1 || { echo "FAILED: $s $l (see $P/build/$s/$l.log)"; tail -20 "$P/build/$s/$l.log"; exit 1; }
}

step_netcdf() {
	say "HDF5 1.14.6"
	mkdir -p "$P/build/hdf5" && cd "$P/build/hdf5"
	run hdf5 configure "$SRC/hdf5-1.14.6/configure" --prefix="$N" --enable-shared --disable-static --enable-hl \
		--with-zlib=/usr --disable-fortran --disable-cxx --disable-java --disable-tests --disable-tools \
		--disable-doxygen-doc CC=gcc LDFLAGS="$RP"
	run hdf5 make make -j"$JOBS"
	run hdf5 install make install
	say "NetCDF-C 4.9.3"
	mkdir -p "$P/build/netcdf-c" && cd "$P/build/netcdf-c"
	run netcdf-c configure "$SRC/netcdf-c-4.9.3/configure" --prefix="$N" --enable-hdf5 --disable-dap \
		--disable-byterange --disable-nczarr --disable-libxml2 --disable-plugins --disable-filter-testing \
		--disable-doxygen --disable-examples --disable-testsets --enable-shared --disable-static \
		CC=gcc CPPFLAGS="-I$N/include" LDFLAGS="-L$N/lib $RP"
	run netcdf-c make make -j"$JOBS"
	run netcdf-c install make install
	say "NetCDF-Fortran 4.6.2"
	# built in a copy of its source: its include paths are relative to the source files
	rm -rf "$P/build/netcdf-fortran/src"
	mkdir -p "$P/build/netcdf-fortran" && cp -a "$SRC/netcdf-fortran-4.6.2" "$P/build/netcdf-fortran/src"
	cd "$P/build/netcdf-fortran/src"
	run netcdf-fortran configure ./configure --prefix="$N" --enable-shared --disable-static --disable-doxygen \
		CC=gcc FC=gfortran F77=gfortran CPPFLAGS="-I$N/include" LDFLAGS="-L$N/lib $RP"
	run netcdf-fortran make make -j"$JOBS"
	run netcdf-fortran install make install
	"$N/bin/nc-config" --version
	"$N/bin/nf-config" --version
}

step_wrf() {
	[ -x "$P/ompi/bin/mpif90" ] || { echo "no $P/ompi/bin/mpif90: build Open MPI with Fortran first (build.sh ompi)"; exit 1; }
	[ -x "$N/bin/nf-config" ] || { echo "no $N/bin/nf-config: run the netcdf step first"; exit 1; }
	omp=ON
	[ "$OPENMP" = yes ] || omp=OFF
	say "WRF 4.8.1, em_quarter_ss, USE_OPENMP=$omp"
	PATH=$P/ompi/bin:$N/bin:$PATH
	NETCDF=$N
	export PATH NETCDF
	mkdir -p "$P/build/wrf"
	cd "$SRC/WRF-4.8.1"
	run wrf stanza python3 arch/configure_reader.py -c arch/configure.defaults -t cmake/template/arch_config.cmake \
		-o "$P/build/wrf/wrf_config.cmake" -x -p "GNU (gfortran/gcc)"
	cd "$P/build/wrf"
	run wrf cmake cmake "$SRC/WRF-4.8.1" -DCMAKE_INSTALL_PREFIX="$P/wrf" \
		-DCMAKE_TOOLCHAIN_FILE="$P/build/wrf/wrf_config.cmake" -DCMAKE_BUILD_TYPE=Release -DWRF_CORE=ARW \
		-DWRF_NESTING=BASIC -DWRF_CASE=EM_QUARTER_SS -DUSE_MPI=ON -DUSE_OPENMP=$omp
	grep -q "$P/ompi" CMakeCache.txt || { echo "CMakeCache.txt does not name $P/ompi: another MPI was found first"; exit 1; }
	run wrf make make -j"$JOBS" install
	ls -l "$P/wrf/bin/ideal" "$P/wrf/bin/wrf"
}

for s in $STEPS; do
	case $s in
	netcdf|wrf) "step_$s" ;;
	*) echo "unknown step $s (netcdf wrf)"; exit 2 ;;
	esac
done
say "done: $STEPS"
