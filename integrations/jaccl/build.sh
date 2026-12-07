#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# build.sh - build MLX's JACCL (RDMA collectives) on Linux against librdmany-engine.
#
# Steps:
#   1. librdmany-engine (make -C rdmany/engine): librdmany-engine.so, librdmany-engine.a.
#   2. If JACCL_SRC does not exist and JACCL_PRISTINE is set: copy the pristine
#      JACCL lib/ directory to JACCL_SRC and apply jaccl-rdmany.patch.
#   3. JACCL and its examples (lib/examples/CMakeLists.txt) with CMake, out of
#      tree in $BUILD/cmake, with rdmany/include first in the include path so
#      that <infiniband/verbs.h> is ours. JACCL_ANY_PLATFORM=ON lifts JACCL's
#      Darwin gate. The binaries dlopen librdmany-engine.so at run time (name
#      overridable with JACCL_RDMA_LIBRARY).
#   4. allreduce_pctl (per-iteration percentiles) linked against libjaccl.a.
#   5. Fully static variants in $BUILD/static/*.static: JACCL compiled with
#      -DJACCL_STATIC_VERBS (verbs taken by address, no dlopen), rdmany/engine/*.c
#      compiled as C, linked with g++ -static. For hosts with no shared
#      libraries (a musl distribution, for instance).
#   6. On request only: the same linked-in build with AddressSanitizer +
#      UBSan ($BUILD/asan/*.asan) or ThreadSanitizer ($BUILD/tsan/*.tsan).
#
# On Linux these programs reach the simulated cables and the module's emulation
# only: a cable is reached through the RDMA device, with JACCL built against the
# stock libibverbs and the provider (integrations/jaccl/build-static-provider.sh).
#
# Usage: build.sh [all|cmake|pctl|static|asan|tsan]      (default all)
#
# Variables (environment):
#   JACCL_SRC      patched copy of mlx/distributed/jaccl/lib
#                  (required unless JACCL_PRISTINE is given)
#   JACCL_PRISTINE pristine lib/ to copy and patch when JACCL_SRC is missing
#   BUILD          build directory (required)
#   RDMANY_ENGINE_LIB    librdmany-engine build directory (default: build/engine of the repository)
#   JSON_DIR       extracted nlohmann json v3.11.3 source (json.tar.xz). If
#                  unset, JACCL's CMake downloads it with FetchContent.
#   JOBS           parallel jobs (default: nproc)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
JACCL_SRC="${JACCL_SRC:?set JACCL_SRC to the patched copy of mlx/distributed/jaccl/lib}"
BUILD="${BUILD:?set BUILD to a build directory}"
RDMANY_ENGINE_LIB="${RDMANY_ENGINE_LIB:-$ROOT/build/engine}"
# the engine as the static variants compile it: its sources, the simulated links and the Linux link
ENGINE_SRCS="$ROOT/rdmany/engine/*.c $ROOT/phy/sim/*.c $ROOT/phy/thunderbolt/linux/user/tb_link_linux.c"
ENGINE_INC="-I$ROOT/rdmany/include -I$ROOT/phy/thunderbolt/linux/user -I$ROOT/rdmany/sys/linux/uapi"
JOBS="${JOBS:-$(nproc)}"
what="${1:-all}"

CXXFLAGS_J="-O3 -DNDEBUG -std=c++20 -I$ROOT/rdmany/include -I$JACCL_SRC"

step() { echo "== $*"; }

# 1. librdmany-engine
step "librdmany-engine"
make -C "$ROOT/rdmany/engine" -j"$JOBS"

# 2. patched source
if [ ! -d "$JACCL_SRC" ]; then
  [ -n "${JACCL_PRISTINE:-}" ] || { echo "no $JACCL_SRC and no JACCL_PRISTINE" >&2; exit 1; }
  step "patching a copy of $JACCL_PRISTINE into $JACCL_SRC"
  mkdir -p "$(dirname "$JACCL_SRC")"
  cp -R "$JACCL_PRISTINE" "$JACCL_SRC"
  chmod -R u+w "$JACCL_SRC"
  (cd "$JACCL_SRC" && patch -p1 < "$HERE/jaccl-rdmany.patch")
fi

# 3. JACCL + examples with CMake
if [ "$what" = all ] || [ "$what" = cmake ]; then
  step "JACCL and examples (CMake) in $BUILD/cmake"
  set -- -DJACCL_ANY_PLATFORM=ON -DCMAKE_BUILD_TYPE=Release \
         "-DCMAKE_CXX_FLAGS=-I$ROOT/rdmany/include"
  if [ -n "${JSON_DIR:-}" ]; then
    set -- "$@" "-DFETCHCONTENT_SOURCE_DIR_JSON=$JSON_DIR" -DFETCHCONTENT_FULLY_DISCONNECTED=ON
  fi
  cmake -S "$JACCL_SRC/examples" -B "$BUILD/cmake" "$@"
  cmake --build "$BUILD/cmake" -j "$JOBS"
fi

# 4. allreduce_pctl (dynamic: dlopen of librdmany-engine.so like the examples)
if [ "$what" = all ] || [ "$what" = pctl ]; then
  step "allreduce_pctl"
  libjaccl="$BUILD/cmake/_deps/jaccl-build/libjaccl.a"
  [ -f "$libjaccl" ] || { echo "no $libjaccl: run the cmake step first" >&2; exit 1; }
  g++ $CXXFLAGS_J -Wall "$HERE/allreduce_pctl.cpp" "$libjaccl" \
      -o "$BUILD/cmake/jaccl_allreduce_pctl" -pthread
fi

# Verbs linked in (-DJACCL_STATIC_VERBS): JACCL and the engine compiled into
# $BUILD/<variant>/obj, each program linked to $BUILD/<variant>/<name>.<variant>.
#   linked_variant <variant> "<compile flags>" "<link flags>"
linked_variant() {
  v="$1"; vflags="$2"; lflags="$3"
  step "$v binaries in $BUILD/$v"
  json_inc="${JSON_DIR:-$BUILD/cmake/_deps/json-src}/single_include/nlohmann"
  [ -f "$json_inc/json.hpp" ] || { echo "no json.hpp in $json_inc: set JSON_DIR or run the cmake step" >&2; exit 1; }
  obj="$BUILD/$v/obj"
  mkdir -p "$obj"
  pids=""
  for f in tcp rdma mesh ring jaccl; do
    g++ $CXXFLAGS_J $vflags -DJACCL_STATIC_VERBS -I"$json_inc" \
        -c "$JACCL_SRC/jaccl/$f.cpp" -o "$obj/jaccl_$f.o" &
    pids="$pids $!"
  done
  # the flags of the link over a device's queue pairs (RDMANY_UC, and rcm_hmac.h from the connection manager's
  # folder) as rdmany/engine/Makefile gives them; its ucdev_verbs.c opens a verbs library by path: -ldl at the link
  for f in $ENGINE_SRCS; do
    b=$(basename "$f" .c)
    gcc -O2 -g -std=gnu11 -Wall -Wextra $vflags $ENGINE_INC -I"$ROOT/rdmany/cm" \
        -pthread -c "$f" -o "$obj/rdmany_$b.o" &
    pids="$pids $!"
  done
  for p in $pids; do wait "$p"; done
  for src in "$JACCL_SRC/examples/minimal_barrier.cpp" \
             "$JACCL_SRC/examples/minimal_env.cpp" \
             "$JACCL_SRC/examples/allreduce_bench.cpp" \
             "$HERE/allreduce_pctl.cpp"; do
    name="jaccl_$(basename "$src" .cpp)"
    g++ $CXXFLAGS_J $vflags -DJACCL_STATIC_VERBS $lflags "$src" "$obj"/jaccl_*.o \
        "$obj"/rdmany_*.o -o "$BUILD/$v/$name.$v" -pthread -ldl
  done
  file "$BUILD/$v"/*."$v"
}

# 5. fully static binaries (glibc warns that getaddrinfo needs glibc's NSS
#    modules at run time: only for host names; numeric addresses need none)
if [ "$what" = all ] || [ "$what" = static ]; then
  linked_variant static "" "-static"
fi

# 6. sanitizer builds, on request only: build.sh asan | tsan
if [ "$what" = asan ]; then
  linked_variant asan "-g -fno-omit-frame-pointer -fsanitize=address,undefined" ""
fi
if [ "$what" = tsan ]; then
  linked_variant tsan "-g -fsanitize=thread" ""
fi
step "done"
