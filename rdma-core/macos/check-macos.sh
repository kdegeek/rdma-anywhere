#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
#
# check-macos.sh [--tarball <file>] [--work <directory>] [--keep]
#
# The macOS gate of the verbs library: builds everything and runs every test
# that needs no hardware, on one Mac, at user level. Nothing is installed on
# the system and nothing outside the work directory is written.
#
#   1  import the library's tree (import.py): from the archive given with
#      --tarball, or, without it, from the archive import.py fetches
#   2  build the library and upstream's examples, every warning an error
#   3  make check: the library's own tests over its test provider
#   4  the engine's own suite on this Mac (make check of rdmany/engine/, with the
#      engine's own <infiniband/verbs.h>: the scenarios, the simulated
#      links, the striped link's lanes and their faults); the Mac link's
#      open against a fake extension (make kextcheck of host/: its test
#      over the SDK's IOKit, every case and the runs that must fail), on
#      its own so that it runs whatever the suite answered; and the glue's
#      table of links (make check of tests/rdmany/verbs, plain and under the
#      thread sanitizer) and its choice between separate and joined links
#      (plain and under AddressSanitizer with UBSan)
#   5  build the provider (rdma-core/macos/build-provider.sh) and link it into the library
#   6  build the three provider tests as their head comments say
#   7  test_objects: both ends of one simulated cable in one process, with
#      two lanes (the default over the simulated cable; on a real cable the
#      Mac link's default is one) and with one (RDMANY_LANES=-)
#   8  the engine's scenarios through the library (RDMANY_ON_LINK_LOSS=error),
#      with two lanes (RDMANY_LANES=-,11, the default list) and with one
#   9  upstream's ping-pongs over the simulated cable, two processes, each
#      with one lane and with two: UC, RC, RC with completion events, RC
#      with 8 MiB messages, the same with zero copy asked; with two, both
#      lanes must be heard by the peer ("data lanes 2 of 2" in the stripe's
#      counts); then two lanes at one end and the second refused at the
#      other (RDMANY_SIM_REFUSE=11): one lane, with a line, and nothing on
#      the second lane from the end that has it
#  10  fork_check against upstream's server, by default and with zero copy
#      asked: what ibv_fork_init() answers in each case
#  11  one end killed under the default link-loss policy: the survivor must
#      end with RDMANY_EXIT_LINK_LOST (read from the seam header)
#  12  make install into the work directory, then a program built from the
#      installed files alone that lists the devices
#  13  rdmany_perf (the engine's benchmark, tools/diag/rdmany_perf.c, unchanged)
#      built against the library, and one latency run of it over the
#      simulated cable
#  14  two simulated cables between the same two processes, each a device,
#      joined into one link at both ends (RDMANY_JOIN_DEVICES=rdmany0,rdmany1):
#      rdmany_perf on rdmany0, a latency run with the payload checked and a
#      streaming run; each end says "joined rdmany0+rdmany1", and every lane
#      of both cables carries units
#  15  the failure policy under the default (RDMANY_ON_LINK_LOSS=abort), when
#      a queue pair fails for its peer's sake: policy (policy.c, the glue
#      compiled in whole, linked with the Darwin seam, the engine and the
#      library's own objects), whose stops must end with
#      RDMANY_EXIT_LINK_LOST; then the engine's scenarios of a peer that never
#      came or closed in order, through the library under abort, two lanes
#      and one: each process its policy must stop ends with that status and
#      says why (receives still waited on past the bound included), and
#      the ends that must go on (peer-closes-no-send, the ping-pongs' last
#      exchange) go on: the Linux series' list, the runner's verdict
#  16  the connection manager: rdma-core's librdmacm with the manager in user
#      space (build-rdmacm-macos.sh); its runs only with CHECK_CM_RUNS=1 (on
#      macOS the connection manager builds but has not passed its checks yet:
#      supported on Linux only in 0.2), then over the simulated cable, two
#      processes, each holding both of its ends (as a host holds both ends of
#      the Linux module's software cable) and listening at 127.0.0.1: the
#      manager's scenarios (cm_scenarios, one must fail), and upstream's
#      rdma_server with rdma_client, ucmatose (four connections each way),
#      rping (RDMA read and write) and udaddy (datagrams, at its own port
#      7174: it has no port option); each pair passes on both programs' exit
#      status 0 and a line only success prints; then rdma_client with
#      RDMANY_CM=0, which must fail
#  17  device names (rdmany_names.h) over the simulated cable: by default
#      (a real cable is named after its port, rdma_<enX>), with the word
#      interface and with the word position, a simulated cable keeps
#      rdmany<N> and nothing is said; a map (RDMANY_DEVICE_NAMES): one
#      process holding both ends lists them under the map's names (by a
#      domain and by a position name) and nothing else, and RDMANY_DESIGNATED
#      by the new name lands in that device's GID 1; then by name across two
#      processes, one map at both ends: ibv_rc_pingpong between rdma_en5 and
#      rdma_en6, and RDMANY_JOIN_DEVICES over two renamed cables per end with
#      rdmany_perf; a map entry that two cables select alike is given to
#      none, with a line; an entry of RDMANY_DESIGNATED naming a device
#      the process does not list is said in one line, and one with no
#      device or naming a listed device is not. A real cable's name after
#      its port is the Mac runs' to see (no step here opens or lists a real
#      cable)
#  18  the plain build names no test switch: the strings of every binary it
#      installs (the library, the programs), rdmany_perf, and the connection
#      manager's library and programs (its scenarios, a test program, left
#      out) hold no RDMANY_TEST_, RDMANY_TEST_ or RDFI_TEST_ name and no
#      fault seed, but the exceptions named and dated in the step, each to
#      be removed; a name planted in a copy of a binary must be caught
#
# Nothing here opens a real cable: every device is a simulated cable end
# (RDMANY_SIM is set for every program the provider runs in, and the
# engine's suite runs on its own simulations). The kernel extension is not
# needed and not touched.
#
# It prints one line per step and a summary; its status is the result: 0
# when every step passed, otherwise the status of the first step that failed
# (never 0 or 77); 2 on a usage error; 77 on a system other than macOS; 1
# when something the gate needs is missing. A build step that fails ends the
# run; a test step that fails does not stop the test steps after it.
#
# The work directory is new: --work names one that does not exist yet (its
# parent must), otherwise one is made under TMPDIR. It is removed at the end
# when every step passed, unless --keep is given; it is kept, with every
# log, when a step failed or the run was interrupted.
#
# Every process started here is bounded in time (a watchdog ends it, TERM
# then KILL) and none is left behind at exit, also on failure or interrupt.
# The simulated cables live in the work directory; the ping-pongs exchange
# their addresses over TCP on 127.0.0.1.
#
# Environment: CC (default clang) is used for every compile, here, in the
# library's Makefile and in rdma-core/macos/build-provider.sh. JOBS (default the number of
# processors, sysctl hw.ncpu) is the parallel jobs of the library's and the
# engine's builds. The variables of the engine and
# the provider (RDMANY_*) and of the provider loader are cleared
# first: each step sets what it needs.
#
# Written for /bin/sh on macOS (bash 3.2 in POSIX mode) and any POSIX sh.

# ---- where things are in the tree, relative to its root: the lines that follow a move ----------------
ROOT_FROM_HERE=../..					# this script's folder, seen from the root
IMPORT_PY=rdma-core/macos/import.py		# makes the library's tree
PROVIDER_BUILD=rdma-core/macos/build-provider.sh		# builds the provider as one object
RDMACM_BUILD=rdma-core/macos/build-rdmacm.sh		# librdmacm with the connection manager (step 16)
PROVIDER_TESTS=tests/rdmany/sys/macos			# test_objects.c, fork_check.c
SCENARIOS=tests/rdmany/verbs/scenarios.c			# the scenarios wrapper, shared with Linux
POLICY=tests/rdmany/verbs/policy.c			# the failure policy's test, shared with Linux
SEAM_HEADER=rdmany/include/rdmany_sys.h	# RDMANY_EXIT_LINK_LOST
ENGINE_INCLUDE=rdmany/include				# the engine's headers, for scenarios.c
PROVIDER_INCLUDE=rdmany/include				# the provider's extension (rdmanydv.h), for policy.c
ENGINE_SCENARIOS=tests/rdmany/engine/test_verbs.c		# what scenarios.c includes
ENGINE_DIR=rdmany/engine				# the engine's Makefile (make check runs ENGINE_SUITE)
ENGINE_SUITE=tests/rdmany/engine/run.sh		# the engine's suite
GLUE_TESTS=tests/rdmany/verbs				# the glue's own tests (make check)
# ------------------------------------------------------------------------------------------------------

ME=check-macos.sh

usage() {
	echo "usage: $ME [--tarball <rdma-core release archive>] [--work <new directory>] [--keep]"
}

case ${1-} in
-h|--help) usage; exit 0 ;;
esac

if [ "$(uname -s)" != Darwin ]; then
	echo "$ME: skipped: the macOS gate runs on macOS only (this is $(uname -s))"
	exit 77
fi

TARBALL=""; WORK=""; KEEP=0
while [ $# -gt 0 ]; do
	case $1 in
	--tarball) [ $# -ge 2 ] || { usage >&2; exit 2; }; TARBALL=$2; shift 2 ;;
	--work)    [ $# -ge 2 ] || { usage >&2; exit 2; }; WORK=$2; shift 2 ;;
	--keep)    KEEP=1; shift ;;
	*)         echo "$ME: unknown argument: $1" >&2; usage >&2; exit 2 ;;
	esac
done
if [ -n "$TARBALL" ]; then
	[ -f "$TARBALL" ] && [ -r "$TARBALL" ] || { echo "$ME: $TARBALL: no such readable file" >&2; exit 2; }
	case $TARBALL in /*) ;; *) TARBALL=$(pwd)/$TARBALL ;; esac
fi

set -f			# no pathname expansion: the command strings below are split on spaces only

# ---- the tree

HERE=$(cd "$(dirname "$0")" && pwd) || exit 1
ROOT=$(cd "$HERE/$ROOT_FROM_HERE" && pwd) || exit 1
for f in "$IMPORT_PY" "$PROVIDER_BUILD" "$RDMACM_BUILD" "$SEAM_HEADER" "$PROVIDER_TESTS/test_objects.c" \
	 "$PROVIDER_TESTS/fork_check.c" "$SCENARIOS" "$POLICY" "$ENGINE_SCENARIOS" "$ENGINE_DIR/Makefile" \
	 "$ENGINE_SUITE" "$GLUE_TESTS/Makefile"; do
	[ -f "$ROOT/$f" ] || { echo "$ME: $ROOT/$f is missing: the paths at the head of this script follow the tree" >&2; exit 1; }
done
[ -d "$ROOT/$ENGINE_INCLUDE" ] || { echo "$ME: $ROOT/$ENGINE_INCLUDE is missing" >&2; exit 1; }

# Make variables and compile lines split on spaces: no space or shell character in the paths they carry.
plain_path() {
	case $1 in
	*[!A-Za-z0-9._/+-]*) return 1 ;;
	esac
	return 0
}
plain_path "$ROOT" || { echo "$ME: $ROOT: the tree must lie under a path of letters, digits and . _ + / - only" >&2; exit 1; }

# ---- what the gate needs

if ! xcode-select -p > /dev/null 2>&1; then
	echo "$ME: no developer tools: install the Command Line Tools (xcode-select --install)" >&2
	exit 1
fi
CC=${CC:-clang}
for t in python3 make nm ld otool install ar mktemp sed awk grep tail sleep; do
	command -v "$t" > /dev/null 2>&1 || { echo "$ME: $t not found" >&2; exit 1; }
done
set -- $CC
command -v "$1" > /dev/null 2>&1 || { echo "$ME: the compiler $1 (CC) not found" >&2; exit 1; }
JOBS=${JOBS:-$(sysctl -n hw.ncpu 2> /dev/null)}
case $JOBS in ''|*[!0-9]*) JOBS=4 ;; esac

# ---- the environment: nothing of a previous run or of a shell may change what is checked

for v in $(env | sed -n -e 's/^\(RDMANY_[A-Za-z0-9_]*\)=.*/\1/p' -e 's/^\(RDMANY_[A-Za-z0-9_]*\)=.*/\1/p'); do
	unset "$v"
done
unset IBV_DRIVERS RDMAV_DRIVERS RDMAV_FORK_SAFE IBV_FORK_SAFE GGML_RDMA_DEV GGML_RDMA_GID \
	DYLD_LIBRARY_PATH DYLD_FALLBACK_LIBRARY_PATH DYLD_INSERT_LIBRARIES FORK_CHECK_NO_FORK LOOP_FORK_NEEDED

# ---- the work directory

if [ -n "$WORK" ]; then
	case $WORK in /*) ;; *) WORK=$(pwd)/$WORK ;; esac
	if [ -e "$WORK" ] || [ -L "$WORK" ]; then
		echo "$ME: $WORK exists: --work names a directory this script makes" >&2
		exit 2
	fi
	plain_path "$WORK" || { echo "$ME: $WORK: letters, digits and . _ + / - only in its path" >&2; exit 2; }
	mkdir -m 700 "$WORK" || exit 1
	W=$WORK
else
	TMPROOT=${TMPDIR:-/tmp}
	TMPROOT=${TMPROOT%/}
	plain_path "$TMPROOT" || TMPROOT=/tmp
	W=$(mktemp -d "$TMPROOT/chkmac.XXXXXX") || { echo "$ME: cannot make a work directory under $TMPROOT" >&2; exit 1; }
fi
W=$(cd "$W" && pwd -P) || exit 1
# The scenario runner names its folders in a buffer of 128 bytes and the
# simulated cable its directory in one of 200: keep the paths short.
if [ ${#W} -gt 70 ]; then
	echo "$ME: $W: longer than 70 characters (the simulated cables need short paths): give a shorter --work" >&2
	rmdir "$W"
	exit 2
fi

TREE=$W/tree		# the library's tree, made by import.py
PROV=$W/prov		# the provider's objects
BIN=$W/bin		# the provider tests and the program of step 12
ENG=$W/eng		# the engine's build and its test programs, the Mac link's among them (step 4)
GLUE=$W/glue		# the glue's tests (step 4)
SIM=$W/sim		# every simulated cable
LOGS=$W/log
PREFIX=$W/prefix	# given at every build and at the install, as the Makefile asks
# Programs run from the work directory, and the children a test forks (they keep its path in their
# arguments): what the last sweep at exit looks for. Never empty: W is an absolute path.
WRE=$(printf '%s' "$W" | sed 's/\./\\./g')
SWEEP="$WRE/(bin|eng|glue|tree/build/bin|prefix/bin|rdmacm/bin)/"

NSTEPS=18; STEP=0

# Descriptors: macOS gives a shell 256 by default, and the engine's scale scenarios open nineteen devices in one
# process on the simulated cable, about nineteen descriptors each (scale-peer-slots fails at the fourteenth open
# with 256, passes with 4,096). The soft limit is raised to the hard one, at most 10,240, for every program run here.
NOFILE_HARD=$(ulimit -Hn)
case "$NOFILE_HARD" in
unlimited) NOFILE=10240 ;;
*) NOFILE=$NOFILE_HARD; [ "$NOFILE" -gt 10240 ] && NOFILE=10240 ;;
esac
ulimit -n "$NOFILE" 2>/dev/null || echo "$ME: could not raise the descriptor limit to $NOFILE (it is $(ulimit -n))" >&2

# Time limits, in seconds.
T_IMPORT=900; T_BUILD=1800; T_CHECK=900; T_ENGINE=3600; T_KEXT=300; T_GLUE=600; T_PROVIDER=1200; T_LINK=600; T_CC=600
T_OBJECTS=180; T_SCENARIOS=900; T_PAIR=120; T_KILL=90; T_RUN=120

PORT_BASE=$((20000 + ($$ % 1000) * 16))	# TCP ports of the ping-pongs' exchange: PORT_BASE + 1 ...
NPAIR=0
# Those ports must be free. Another program's listener on one of them made a ping-pong's server fail with
# "Couldn't listen to port" (seen on a Mac on 2026-12-02: a remote-desktop agent listening on two ports of 127.0.0.1).
# The listeners are read once (netstat sees every user's), and the base moves on by 256 until neither of this run's
# ranges holds one: PORT_BASE + 1 to + 224 (the ping-pongs', then the connection manager's from CM_BASE, step 16)
# and the connection manager's TCP ports, 10000 above its own (rdmany/cm/rcm_wire.h, RCM_PORT_OFFSET).
LISTENING=$(netstat -an -p tcp 2> /dev/null | awk '$NF == "LISTEN" { n = $4; sub(/.*[.:]/, "", n); print n }' | sort -un)
ports_busy() {	# ports_busy <base>: status 0 when a listener holds a port this run would use from that base
	for _l in $LISTENING; do
		[ "$_l" -gt "$1" ] && [ "$_l" -le $(($1 + 224)) ] && return 0
		[ "$_l" -ge $(($1 + 10200)) ] && [ "$_l" -le $(($1 + 10224)) ] && return 0
	done
	return 1
}
_moves=0
while ports_busy "$PORT_BASE" && [ $_moves -lt 62 ]; do
	_moves=$((_moves + 1))
	PORT_BASE=$((20000 + (PORT_BASE - 20000 + 256) % 16000))
done
[ $_moves -gt 0 ] && echo "$ME: a listener of another program holds a port of the first range tried; this run's ports start at $((PORT_BASE + 1)) ($_moves moves of 256)" >&2

# ---- processes: every one bounded, every one accounted for

KIDS=""			# processes started and not yet waited for
DOGS=""			# their watchdogs

drop() {	# drop <list> <pid>: the list without pid
	_out=""
	for _p in $1; do
		[ "$_p" = "$2" ] || _out="$_out $_p"
	done
	echo "$_out"
}

watchdog() {	# watchdog <seconds> <pid>: TERM, then KILL 5 s later, when the time runs out; sets DOG
	(
		trap 'kill "$_s" 2> /dev/null; exit 0' TERM
		sleep "$1" & _s=$!
		wait "$_s"
		echo "$2" >> "$LOGS/timeouts"
		kill -TERM "$2" 2> /dev/null
		sleep 5 & _s=$!
		wait "$_s"
		kill -KILL "$2" 2> /dev/null
	) &
	DOG=$!
}

start() {	# start <seconds> <log> <command...>: in the background, output to log; sets PID and DOG
	_lim=$1; _log=$2; shift 2
	"$@" < /dev/null > "$_log" 2>&1 &
	PID=$!
	KIDS="$KIDS $PID"
	watchdog "$_lim" "$PID"
	DOGS="$DOGS $DOG"
}

finish() {	# finish <pid> <dog>: wait for pid, stop its watchdog; sets RC and TIMED_OUT
	wait "$1"; RC=$?
	kill -TERM "$2" 2> /dev/null
	wait "$2" 2> /dev/null
	KIDS=$(drop "$KIDS" "$1"); DOGS=$(drop "$DOGS" "$2")
	TIMED_OUT=0
	grep -qx "$1" "$LOGS/timeouts" && TIMED_OUT=1
}

run() {		# run <seconds> <log> <command...>: start and finish
	start "$@"
	finish "$PID" "$DOG"
}

sweep() {	# sweep <signal>: what is left of the programs of the work directory
	case $SWEEP in
	/?*/\(bin*) ;;
	*) return 0 ;;
	esac
	command -v pkill > /dev/null 2>&1 && pkill "-$1" -f "$SWEEP" 2> /dev/null
	return 0
}

cleanup() {
	for _p in $DOGS; do kill -TERM "$_p" 2> /dev/null; done
	for _p in $KIDS; do kill -TERM "$_p" 2> /dev/null; done
	sweep TERM
	if [ -n "$KIDS" ] || { command -v pgrep > /dev/null 2>&1 && pgrep -f "$SWEEP" > /dev/null 2>&1; }; then
		sleep 1
		for _p in $KIDS; do kill -KILL "$_p" 2> /dev/null; done
		sweep KILL
	fi
	for _p in $DOGS $KIDS; do wait "$_p" 2> /dev/null; done
	KIDS=""; DOGS=""
}

RESULT=interrupted
on_exit() {
	trap - EXIT INT TERM HUP
	cleanup
	if [ "$RESULT" = passed ] && [ "$KEEP" = 0 ]; then
		rm -rf "$W"
	fi
}
on_signal() {
	echo "$ME: INTERRUPTED ($1) at step $STEP of $NSTEPS; every process it started is ended; work directory kept: $W" >&2
	case $1 in INT) exit 130 ;; HUP) exit 129 ;; *) exit 143 ;; esac
}
trap on_exit EXIT
trap 'on_signal INT' INT
trap 'on_signal TERM' TERM
trap 'on_signal HUP' HUP

mkdir "$BIN" "$SIM" "$LOGS" || exit 1
: > "$LOGS/timeouts"

# ---- steps: one line each, "[n/12] <what>: ok (<facts>; <seconds> s)" or "... FAILED (<why>; ...)"

FAILED=""; FIRST_RC=0; FIRST_NAME=""; TIMED_OUT=0
T0=$(date +%s)

step() {	# step <what>: the step's line, completed by passed or failed
	STEP=$((STEP + 1)); STEP_NAME=$1; STEP_T0=$(date +%s); FACTS=""; WHY=""
	printf '[%d/%d] %s: ' "$STEP" "$NSTEPS" "$1"
}
fact() {	# fact <text>: one fact for the step's line
	FACTS="$FACTS${FACTS:+; }$*"
}
problem() {	# problem <status> <what> [log]: one failure of the step; the first status is kept
	_rc=$1
	case $_rc in 0|77) _rc=1 ;; esac
	if [ "$TIMED_OUT" = 1 ]; then _w="$2: time limit reached"; else _w="$2: status $1"; fi
	[ -n "$3" ] && _w="$_w, log $3"
	WHY="$WHY${WHY:+; }$_w"
	[ -n "$STEP_RC" ] || STEP_RC=$_rc
	TIMED_OUT=0
}
STEP_RC=""; LAST_FAILED=""
end_step() {	# prints the rest of the step's line
	_secs=$(( $(date +%s) - STEP_T0 ))
	if [ -z "$STEP_RC" ]; then
		echo "ok (${FACTS:+$FACTS; }$_secs s)"
	else
		echo "FAILED (${WHY}${FACTS:+; $FACTS}; $_secs s)"
		if [ "$FIRST_RC" = 0 ]; then FIRST_RC=$STEP_RC; FIRST_NAME=$STEP_NAME; fi
		FAILED="$FAILED $STEP"
	fi
	if [ -n "$STEP_RC" ]; then LAST_FAILED=1; else LAST_FAILED=""; fi
	STEP_RC=""
}
summary() {
	_secs=$(( $(date +%s) - T0 ))
	if [ "$FIRST_RC" = 0 ]; then
		RESULT=passed
		if [ "$KEEP" = 1 ]; then _kept="work directory kept: $W"; else _kept="work directory removed"; fi
		echo "$ME: PASSED: $NSTEPS steps in $_secs s; $CCVER; macOS $OSVER; $_kept"
		exit 0
	fi
	RESULT=failed
	echo "$ME: FAILED at step(s)$FAILED of $NSTEPS (first: $FIRST_NAME); status $FIRST_RC; $_secs s; $CCVER; macOS $OSVER; logs in $LOGS"
	exit "$FIRST_RC"
}
stop_if_failed() {	# after a build step: nothing after it can run without it. Only that step's own failure stops
	# the run: an earlier test step that failed (the engine's suite, step 4) leaves the later steps to run
	[ -z "$LAST_FAILED" ] || summary
}
count() {	# count <pattern> <file>: matching lines
	grep -c -e "$1" "$2" 2> /dev/null || true
}

CCVER=$($CC --version 2> /dev/null | sed -n 1p)
OSVER="$(sw_vers -productVersion 2> /dev/null) $(uname -m)"
LIB=$TREE/build/lib/libibverbs-rdma-anywhere.1.dylib
LDLIBS_PROVIDER="-framework IOKit -framework CoreFoundation"

# 1 ----------------------------------------------------------------------------------------------------
if [ -n "$TARBALL" ]; then
	step "import the library tree from $(basename "$TARBALL")"
	run $T_IMPORT "$LOGS/1-import.log" python3 -I "$ROOT/$IMPORT_PY" --tarball "$TARBALL" "$TREE"
else
	step "import the library tree, the archive fetched by import.py"
	run $T_IMPORT "$LOGS/1-import.log" python3 -I "$ROOT/$IMPORT_PY" "$TREE"
fi
if [ "$RC" = 0 ]; then
	fact "$(sed -n 's/^\(rdma-core [0-9.]*\) -> .*/\1/p' "$LOGS/1-import.log")"
	fact "$(sed -n 's/^patches, in all: \(.*\)/patches: \1/p' "$LOGS/1-import.log")"
	fact "$(sed -n 's/^exports: \([0-9]*\) symbols.*/\1 exports listed/p' "$LOGS/1-import.log")"
else
	problem "$RC" "import.py" "$LOGS/1-import.log"
fi
end_step
stop_if_failed

# 2 ----------------------------------------------------------------------------------------------------
step "build the library and the examples, every warning an error"
run $T_BUILD "$LOGS/2-build.log" make -C "$TREE" -j"$JOBS" CC="$CC" WERROR=-Werror PREFIX="$PREFIX" all
if [ "$RC" = 0 ]; then
	fact "$CCVER"
	fact "$(count 'warning:' "$LOGS/2-build.log") warnings"
	off=""
	for c in gnu-folding-constant uninitialized-const-pointer cast-function-type-strict; do
		grep -q -e "-Wno-$c" "$LOGS/2-build.log" && off="$off -Wno-$c"
	done
	fact "off for upstream files:${off:- none}"
else
	problem "$RC" "make all" "$LOGS/2-build.log"
fi
end_step
stop_if_failed

# 3 ----------------------------------------------------------------------------------------------------
step "make check"
run $T_CHECK "$LOGS/3-check.log" make -C "$TREE" CC="$CC" WERROR=-Werror PREFIX="$PREFIX" check
if [ "$RC" = 0 ] && grep -q '^check: passed' "$LOGS/3-check.log"; then
	fact "$(count '^== build/tests/test_' "$LOGS/3-check.log") tests, ibv_devices, ibv_devinfo -v"
else
	problem "$RC" "make check" "$LOGS/3-check.log"
fi
end_step
stop_if_failed

# 4 ----------------------------------------------------------------------------------------------------
# The engine as the provider carries it (the same sources rdma-core/macos/build-provider.sh compiles), on its own: its front,
# the simulated links, the striped link over the simulated link's lanes (lanes by default, the hello's lane
# word, a lane refused or mute), the routed links. VERBS=own: the engine's own <infiniband/verbs.h>, whatever
# the SDK has. Its programs and simulated fabrics stay in the work directory. A failure here is the engine's
# on this system, before any of the provider: the provider steps still run.
# The Mac link's open against a fake extension (tests/phy/thunderbolt/macos/user/test_kext_claim.c, phy/thunderbolt/macos/user/tb_link_macos.c included whole,
# over the SDK's IOKit, the extension's calls answered by the test) runs on its own (make kextcheck: every case, then
# the runs that must fail, tests/phy/thunderbolt/macos/user/kext_run.sh), not inside the suite's make check (KEXT_IN_CHECK=), which stops
# at the first of its parts that fails: it runs whatever the suite answered, with a log and a verdict of its own.
step "the engine's own suite (make check of rdmany/engine/), the Mac link's test (make kextcheck) and the glue's (make check of tests/rdmany/verbs)"
mkdir "$SIM/eng"
run $T_ENGINE "$LOGS/4-engine.log" env RDMANY_TEST_DIR="$SIM/eng" \
	make -C "$ROOT/$ENGINE_DIR" -j"$JOBS" CC="$CC" VERBS=own OUT="$ENG" KEXT_IN_CHECK= check
nok=$(count ' ok (' "$LOGS/4-engine.log")
ngroups=$(count '^== ' "$LOGS/4-engine.log")
if [ "$RC" = 0 ] && grep -q '^ALL OK$' "$LOGS/4-engine.log"; then
	fact "engine: $ngroups groups ALL OK, $nok scenario lines ok, $(count 'warning:' "$LOGS/4-engine.log") warnings"
else
	problem "$RC" "the engine's make check ($ngroups groups, $(count '^FAILURES$' "$LOGS/4-engine.log") FAILURES line)" \
		"$LOGS/4-engine.log"
fi
run $T_KEXT "$LOGS/4-kext.log" make -C "$ROOT/$ENGINE_DIR" CC="$CC" VERBS=own OUT="$ENG" kextcheck
if [ "$RC" = 0 ] && grep -q '^kextcheck: ALL OK$' "$LOGS/4-kext.log"; then
	fact "kext: $(count '^[a-z0-9-]* ok$' "$LOGS/4-kext.log") cases ok, $(count '^[a-z0-9-]* ok (failed for its reason)$' "$LOGS/4-kext.log") runs that must fail failed for their reason, $(count 'warning:' "$LOGS/4-kext.log") warnings"
else
	problem "$RC" "make kextcheck ($(count '^[a-z0-9-]* FAILED' "$LOGS/4-kext.log") lines FAILED)" "$LOGS/4-kext.log"
fi
run $T_GLUE "$LOGS/4-glue.log" make -C "$ROOT/$GLUE_TESTS" CC="$CC" OUT="$GLUE" check
if [ "$RC" = 0 ]; then
	fact "glue: $(sed -n 's/^test_links: \([0-9]*\) checks, 0 failed$/\1/p' "$LOGS/4-glue.log" | sed -n 1p) checks, plain and under the thread sanitizer"
	fact "join: $(sed -n 's/^test_join: \([0-9]*\) checks, 0 failed$/\1/p' "$LOGS/4-glue.log" | sed -n 1p) checks, plain and under AddressSanitizer with UBSan"
	fact "names: $(sed -n 's/^test_names: \([0-9]*\) checks, 0 failed$/\1/p' "$LOGS/4-glue.log" | sed -n 1p) checks, the same"
else
	problem "$RC" "the glue's make check" "$LOGS/4-glue.log"
fi
end_step

# 5 ----------------------------------------------------------------------------------------------------
step "build the provider and link it into the library"
run $T_PROVIDER "$LOGS/5-provider.log" env CC="$CC" sh "$ROOT/$PROVIDER_BUILD" "$TREE" "$PROV"
if [ "$RC" != 0 ]; then
	problem "$RC" "rdma-core/macos/build-provider.sh" "$LOGS/5-provider.log"
else
	fact "$(count 'warning:' "$LOGS/5-provider.log") warnings"
	run $T_LINK "$LOGS/5-link.log" make -C "$TREE" CC="$CC" WERROR=-Werror PREFIX="$PREFIX" \
		PROVIDER_OBJS_EXTRA="$PROV/rdmany.o" PROVIDER_EXPORTS="$PROV/rdmany.exports" PROVIDER_LDLIBS="$LDLIBS_PROVIDER" lib
	if [ "$RC" != 0 ]; then
		problem "$RC" "make lib with the provider" "$LOGS/5-link.log"
	else
		nexp=$(nm -gU "$LIB" | wc -l | tr -d ' ')
		nlist=$(grep -c . "$TREE/build/lib/libibverbs-rdma-anywhere.exports")
		fact "$nexp exported symbols"
		[ "$nexp" = "$nlist" ] || problem 1 "the library exports $nexp symbols, its export list has $nlist"
	fi
fi
end_step
stop_if_failed

# 6 ----------------------------------------------------------------------------------------------------
# As the head comments of the three tests say. The library's include directories come first, so that
# <infiniband/verbs.h> is rdma-core's, whether the SDK has the system's or not.
step "build the provider tests"
CF="-std=gnu11 -O2 -g -Wall -Wextra -Wno-sign-compare -Wno-unused-parameter -Wno-missing-field-initializers -pthread"
CF="$CF -I$TREE/compat/darwin -I$TREE/include -I$TREE"
LF="$LIB -Wl,-rpath,$TREE/build/lib"
for t in test_objects fork_check scenarios; do
	extra=""
	src="$ROOT/$PROVIDER_TESTS/$t.c"
	[ "$t" = scenarios ] && { extra="-I$ROOT/$ENGINE_INCLUDE"; src="$ROOT/$SCENARIOS"; }
	run $T_CC "$LOGS/6-$t.log" $CC $CF $extra "$src" -o "$BIN/$t" $LF
	if [ "$RC" = 0 ]; then
		fact "$t $(count 'warning:' "$LOGS/6-$t.log") warnings"
	else
		problem "$RC" "compile $t" "$LOGS/6-$t.log"
	fi
done
end_step
stop_if_failed

# The lanes. The provider asks for the striped link unless RDMANY_LANES names one ring pair
# (provider.c, trunk_device); on the simulated cable that is the engine's stripe over the simulated
# link's lanes "<port>" and "<port>@11" (the default list "-,11"), as over the extension's two channels on
# a real cable. "-" names one lane: the plain link, no stripe. Each provider step below runs both.
LANES_TWO="-,11"
LANES_ONE="-"

# 7 ----------------------------------------------------------------------------------------------------
step "test_objects, both ends of one simulated cable in one process, two lanes and one"
for ln in two one; do
	if [ "$ln" = two ]; then
		envs=""; what="two lanes (the simulated cable's default)"
	else
		envs="RDMANY_LANES=$LANES_ONE"; what="one lane (RDMANY_LANES=$LANES_ONE)"
	fi
	mkdir "$SIM/objects-$ln"
	run $T_OBJECTS "$LOGS/7-test_objects-$ln.log" env $envs RDMANY_SIM="$SIM/objects-$ln:1,2" RDMANY_SIM_GROUP=1,2 \
		"$BIN/test_objects"
	if [ "$RC" = 0 ] && grep -q '^test_objects: passed' "$LOGS/7-test_objects-$ln.log"; then
		fact "$what: $(count '^ok ' "$LOGS/7-test_objects-$ln.log") checks"
	else
		problem "$RC" "test_objects, $ln lane(s)" "$LOGS/7-test_objects-$ln.log"
	fi
done
end_step

# 8 ----------------------------------------------------------------------------------------------------
# The lane list given in both runs: scenarios.c's own default for RDMANY_TEST_BACKEND=sim predates lanes
# by default, and an explicit list leaves nothing to it.
# The scenarios: scenarios.c's own list (scen_scope) less peer-lost-silent, which is for a link that cannot tell
# that its peer's process is gone (tests/rdmany/engine/run.sh runs it only on the Linux link made as mute as the kernel's
# lanes); the simulated cable tells (link_sim.c, peer_gone), so there the scenario fails by design. And less
# reg-memlock, which checks the line the Linux seam prints when the kernel refuses a registration for the locked-
# memory limit (RLIMIT_MEMLOCK): a Mac pins nothing at registration (provider_macos.c), so there is no such refusal
# to see. And less peer-lost-silent-cause-is-caught, which scenarios.c compiles under #ifdef __linux__ only (needs
# Linux's rdma-core/linux/build-provider.sh testing switch).
SCEN_NAMES=$(sed -n '/^static char scen_scope\[\]/,/^};/p' "$ROOT/$SCENARIOS" | grep -o '"[a-z0-9-]*"' | tr -d '"' |
	grep -v '^peer-lost-silent$' | grep -v '^reg-memlock$' | grep -v '^peer-lost-silent-cause-is-caught$' | tr '\n' ' ')
[ -n "$SCEN_NAMES" ] || { echo "$ME: no scenario list found in $SCENARIOS (scen_scope)" >&2; exit 1; }
step "the engine scenarios through the library, RDMANY_ON_LINK_LOSS=error, two lanes and one"
for ln in two one; do
	if [ "$ln" = two ]; then lanes=$LANES_TWO; else lanes=$LANES_ONE; fi
	mkdir "$SIM/scen-$ln"
	run $T_SCENARIOS "$LOGS/8-scenarios-$ln.log" env RDMANY_ON_LINK_LOSS=error RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 \
		RDMANY_LANES="$lanes" RDMANY_TEST_DIR="$SIM/scen-$ln" "$BIN/scenarios" $SCEN_NAMES
	fact "RDMANY_LANES=$lanes: $(count ' ok (' "$LOGS/8-scenarios-$ln.log") scenarios ok"
	[ "$RC" = 0 ] || problem "$RC" "scenarios, $ln lane(s) ($(count 'FAILED' "$LOGS/8-scenarios-$ln.log") lines FAILED)" \
		"$LOGS/8-scenarios-$ln.log"
done
end_step

# 9, 10 ------------------------------------------------------------------------------------------------
# pair <label> <environment> <server command> <client command> [<client's environment>]: one new simulated
# cable, the server on end 1, the client on end 2; each gets -p <port>, the client then 127.0.0.1; the fifth
# argument is given to the client only, after the shared one. Sets PAIR_SRC, PAIR_CRC, PAIR_SLOG, PAIR_CLOG.
# The commands are split on spaces (no path here has one). PAIR_GROUP, PAIR_SPORTS and PAIR_CPORTS are the
# simulated cables and the ends each side holds (step 14 gives two cables; every other step one).
PAIR_GROUP=1,2; PAIR_SPORTS=1; PAIR_CPORTS=2
pair() {
	_label=$1; _env=$2; _srv=$3; _cli=$4; _cenv=${5-}
	NPAIR=$((NPAIR + 1)); _d=$SIM/p$NPAIR; _port=$((PORT_BASE + NPAIR))
	PAIR_SLOG=$LOGS/$_label-server.log
	PAIR_CLOG=$LOGS/$_label-client.log
	mkdir "$_d"
	start $T_PAIR "$PAIR_SLOG" env $_env RDMANY_SIM_GROUP=$PAIR_GROUP RDMANY_SIM="$_d:$PAIR_SPORTS" $_srv -p $_port
	_sp=$PID; _sd=$DOG
	sleep 1			# upstream's client does not retry: the server listens first
	start $T_PAIR "$PAIR_CLOG" env $_env $_cenv RDMANY_SIM_GROUP=$PAIR_GROUP RDMANY_SIM="$_d:$PAIR_CPORTS" $_cli -p $_port 127.0.0.1
	_cp=$PID; _cd=$DOG
	finish "$_cp" "$_cd"; PAIR_CRC=$RC; _cto=$TIMED_OUT
	[ "$PAIR_CRC" = 0 ] || kill -KILL "$_sp" 2> /dev/null	# a server whose client failed waits for ever
	finish "$_sp" "$_sd"; PAIR_SRC=$RC
	TIMED_OUT=$_cto
	if [ "$PAIR_CRC" != 0 ]; then
		problem "$PAIR_CRC" "$_label client (server $PAIR_SRC)" "$PAIR_CLOG"
	elif [ "$PAIR_SRC" != 0 ]; then
		problem "$PAIR_SRC" "$_label server" "$PAIR_SLOG"
	fi
}

# The stripe's counts, printed by each end when its link closes (RDMANY_LANES_STATS=1; link_stripe.c):
# "... units on the home lane=H, on the others=O; reports=R; data lanes N of M" and one line per lane,
# "lane <name>: sent units=U frames=F, ...". With two lanes both must be heard by the peer at each end
# ("data lanes 2 of 2"); with one there is no stripe at all.
two_lanes_heard() {	# two_lanes_heard <log>
	grep -q 'rdmany: stripe .*data lanes 2 of 2' "$1"
}
no_stripe() {		# no_stripe <log>
	! grep -q 'rdmany: stripe ' "$1"
}
others() {		# others <log>: units the end sent on its second lane, as its counts say
	sed -n 's/.*units on the home lane=[0-9]*, on the others=\([0-9]*\);.*/\1/p' "$1" | sed -n 1p
}

step "upstream ping-pongs over the simulated cable, two processes, one lane and two"
B=$TREE/build/bin
for pp in "uc||$B/ibv_uc_pingpong -s 4096 -n 1000 -c" \
	  "rc||$B/ibv_rc_pingpong -s 4096 -n 1000 -c" \
	  "rc-events||$B/ibv_rc_pingpong -s 4096 -n 500 -c -e" \
	  "rc-8MiB||$B/ibv_rc_pingpong -s 8388608 -n 20 -c" \
	  "rc-8MiB-zero-copy|RDMANY_LINK_ZC=3|$B/ibv_rc_pingpong -s 8388608 -n 20 -c"; do
	label=${pp%%|*}; rest=${pp#*|}; envs=${rest%%|*}; cmd=${rest#*|}
	ok1=""; ok2=""
	pair "9-$label-one-lane" "$envs RDMANY_LANES_STATS=1 RDMANY_LANES=$LANES_ONE" "$cmd" "$cmd"
	if [ "$PAIR_CRC" = 0 ] && [ "$PAIR_SRC" = 0 ]; then
		if no_stripe "$PAIR_SLOG" && no_stripe "$PAIR_CLOG"; then
			ok1=1
		else
			problem 1 "$label, one lane: a stripe was opened" "$PAIR_SLOG"
		fi
	fi
	pair "9-$label-two-lanes" "$envs RDMANY_LANES_STATS=1" "$cmd" "$cmd"
	if [ "$PAIR_CRC" = 0 ] && [ "$PAIR_SRC" = 0 ]; then
		if two_lanes_heard "$PAIR_SLOG" && two_lanes_heard "$PAIR_CLOG"; then
			ok2=1
		else
			problem 1 "$label, two lanes: not both heard (no \"data lanes 2 of 2\" at each end)" "$PAIR_SLOG"
		fi
	fi
	[ -n "$ok1" ] && [ -n "$ok2" ] && fact "$label (two lanes: second lane units sent $(others "$PAIR_SLOG") and $(others "$PAIR_CLOG"))"
done
# Two lanes at the server, the second refused at the client (the simulated link's fault: as when another
# process holds that ring pair, or the extension offers no second channel): the client goes on with one
# lane and says so; the server holds its second lane and sends nothing on it toward an end at one lane.
pair "9-rc-second-lane-refused" "RDMANY_LANES_STATS=1" "$B/ibv_rc_pingpong -s 65536 -n 200 -c" \
	"$B/ibv_rc_pingpong -s 65536 -n 200 -c" "RDMANY_SIM_REFUSE=11"
if [ "$PAIR_CRC" = 0 ] && [ "$PAIR_SRC" = 0 ]; then
	if ! grep -q 'one lane left' "$PAIR_CLOG"; then
		problem 1 "second lane refused: no \"one lane left\" line at the client" "$PAIR_CLOG"
	elif ! grep -q 'lane 1@11: sent units=0 frames=0,' "$PAIR_SLOG"; then
		problem 1 "second lane refused: the server sent on its second lane toward an end at one lane" "$PAIR_SLOG"
	else
		fact "second lane refused at one end: one lane, with a line"
	fi
fi
end_step

step "fork_check against the upstream server, what ibv_fork_init() answers"
for zc in "" 3; do
	if [ -z "$zc" ]; then label=default; envs=""; want=IBV_FORK_UNNEEDED; else label=zero-copy; envs=RDMANY_LINK_ZC=$zc; want=IBV_FORK_DISABLED; fi
	pair "10-fork-$label" "$envs" "$B/ibv_uc_pingpong -d rdmany0 -s 4096 -n 1000 -c" \
		"$BIN/fork_check -d rdmany0 -s 4096 -n 1000"
	answer=$(sed -n 's/^# ibv_fork_init(), called before any other verbs call, returned \([0-9]*\).*/\1/p' "$PAIR_CLOG")
	status=$(sed -n 's/^# ibv_is_fork_initialized(), asked just after it, said \(.*\)$/\1/p' "$PAIR_CLOG")
	fact "$label: ${answer:-?} and ${status:-?}"
	if [ "$PAIR_CRC" = 0 ] && [ "$PAIR_SRC" = 0 ] && [ "$status" != "$want" ]; then
		problem 1 "$label: $want expected" "$PAIR_CLOG"
	fi
done
end_step

# 11 ---------------------------------------------------------------------------------------------------
# On two lanes, the provider's default.
step "one end killed under the default link-loss policy"
want=$(sed -n 's/^#define[[:space:]]*RDMANY_EXIT_LINK_LOST[[:space:]]*\([0-9][0-9]*\).*/\1/p' "$ROOT/$SEAM_HEADER")
if [ -z "$want" ]; then
	problem 1 "no RDMANY_EXIT_LINK_LOST in $SEAM_HEADER"
else
	NPAIR=$((NPAIR + 1)); d=$SIM/p$NPAIR; port=$((PORT_BASE + NPAIR)); mkdir "$d"
	tool="$B/ibv_uc_pingpong -s 4096 -n 100000000"
	start $T_KILL "$LOGS/11-kill-server.log" env RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$d:1" $tool -p $port
	sp=$PID; sd=$DOG
	sleep 1
	start $T_KILL "$LOGS/11-kill-client.log" env RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$d:2" $tool -p $port 127.0.0.1
	cp=$PID; cdog=$DOG
	sleep 2
	if kill -0 "$sp" 2> /dev/null && kill -0 "$cp" 2> /dev/null; then
		t1=$(date +%s)
		kill -KILL "$sp"
		# Waited for at once: on macOS the simulated cable learns that its peer is gone once the
		# peer's process is reaped. The shell's notice of this kill ("<pid> Killed: 9 ...", which bash,
		# macOS's sh, prints at the wait) goes to the killed end's own log, not into this step's line; the
		# killed end must have ended by the kill (128 + 9), any other status is a problem of the step. The
		# survivor is waited for as any process: a crash of it is said where it happens and fails the step.
		finish "$sp" "$sd" 2>> "$LOGS/11-kill-server.log"
		[ "$RC" = $((128 + 9)) ] || problem "$RC" "the killed end, which did not end by the kill" "$LOGS/11-kill-server.log"
		finish "$cp" "$cdog"
		fact "server killed; the client ended $(( $(date +%s) - t1 )) s later with status $RC, RDMANY_EXIT_LINK_LOST is $want"
		[ "$RC" = "$want" ] || problem "$RC" "the survivor" "$LOGS/11-kill-client.log"
	else
		kill -KILL "$sp" "$cp" 2> /dev/null
		finish "$sp" "$sd"; finish "$cp" "$cdog"
		problem 1 "a side ended before the kill" "$LOGS/11-kill-client.log"
	fi
fi
end_step

# 12 ---------------------------------------------------------------------------------------------------
step "make install into the work directory, a program built from the installed files"
run $T_LINK "$LOGS/12-install.log" make -C "$TREE" CC="$CC" WERROR=-Werror PREFIX="$PREFIX" \
	PROVIDER_OBJS_EXTRA="$PROV/rdmany.o" PROVIDER_EXPORTS="$PROV/rdmany.exports" PROVIDER_LDLIBS="$LDLIBS_PROVIDER" install
PC=$PREFIX/lib/pkgconfig/libibverbs-rdma-anywhere.pc
if [ "$RC" != 0 ]; then
	problem "$RC" "make install" "$LOGS/12-install.log"
elif [ ! -f "$PC" ]; then
	problem 1 "make install wrote no pkg-config file" "$LOGS/12-install.log"
else
	fact "$(cd "$PREFIX" && find . -type f | wc -l | tr -d ' ') files installed"
	# The flags as pkg-config would give them (a Mac has no pkg-config by default).
	pc_prefix=$(sed -n 's/^prefix=//p' "$PC")
	pc_libdir=$(sed -n 's/^libdir=//p' "$PC" | sed "s|\${prefix}|$pc_prefix|g")
	pc_incdir=$(sed -n 's/^includedir=//p' "$PC" | sed "s|\${prefix}|$pc_prefix|g")
	pc_cflags=$(sed -n 's/^Cflags: //p' "$PC" | sed "s|\${includedir}|$pc_incdir|g")
	pc_libs=$(sed -n 's/^Libs: //p' "$PC" | sed "s|\${libdir}|$pc_libdir|g")
	cat > "$W/listdev.c" <<'EOF'
/* Lists the devices: built from the installed headers and library only. */
#include <stdio.h>
#include <infiniband/verbs.h>

int main(void)
{
	int n = 0, i;
	struct ibv_device **list = ibv_get_device_list(&n);

	if (!list) {
		perror("ibv_get_device_list");
		return 1;
	}
	for (i = 0; i < n; i++)
		printf("device %s\n", ibv_get_device_name(list[i]));
	printf("%d devices\n", n);
	ibv_free_device_list(list);
	return 0;
}
EOF
	run $T_CC "$LOGS/12-listdev-cc.log" $CC -std=gnu11 -O2 -Wall -Wextra $pc_cflags "$W/listdev.c" -o "$BIN/listdev" $pc_libs
	if [ "$RC" != 0 ]; then
		problem "$RC" "a program built as the pkg-config file says" "$LOGS/12-listdev-cc.log"
	else
		otool -l "$BIN/listdev" | sed -n 's/^ *path \(.*\) (offset.*/\1/p' > "$LOGS/12-listdev.rpath"
		mkdir "$SIM/install"
		run $T_RUN "$LOGS/12-listdev.log" env RDMANY_SIM="$SIM/install:1,2" RDMANY_SIM_GROUP=1,2 "$BIN/listdev"
		lrc=$RC
		run $T_RUN "$LOGS/12-ibv_devices.log" env RDMANY_SIM="$SIM/install:1,2" RDMANY_SIM_GROUP=1,2 "$PREFIX/bin/ibv_devices"
		irc=$RC
		ndev=$(count 'rdmany' "$LOGS/12-ibv_devices.log")
		if grep -q "^$TREE" "$LOGS/12-listdev.rpath"; then
			problem 1 "the program has a run path into the build tree" "$LOGS/12-listdev.rpath"
		elif [ "$lrc" != 0 ] || ! grep -q '^device rdmany0$' "$LOGS/12-listdev.log" || \
		     ! grep -q '^device rdmany1$' "$LOGS/12-listdev.log"; then
			problem "$lrc" "the program did not list rdmany0 and rdmany1" "$LOGS/12-listdev.log"
		elif [ "$irc" != 0 ] || [ "$ndev" != 2 ]; then
			problem "$irc" "the installed ibv_devices did not list two devices" "$LOGS/12-ibv_devices.log"
		else
			fact "the program lists rdmany0 and rdmany1, the installed ibv_devices 2 devices"
		fi
	fi
	# the install refuses a testing build (the Makefile's not-testing, which install runs first): a copy of the
	# library given the name only a testing build holds must be refused, with the line
	cp "$TREE/build/lib/libibverbs-rdma-anywhere.1.dylib" "$W/planted-lib" && printf 'RDMANY_TEST_KEEP_FREED\0' >> "$W/planted-lib"
	run $T_RUN "$LOGS/12-not-testing.log" make -C "$TREE" PREFIX="$PREFIX" NOT_TESTING_LIB="$W/planted-lib" not-testing
	if [ "$RC" != 0 ] && grep -q 'is a testing build (RDMANY_TESTING): never installed' "$LOGS/12-not-testing.log"; then
		fact "a library marked as a testing build is refused by the install"
	else
		problem 1 "a library marked as a testing build was not refused by the install's check" "$LOGS/12-not-testing.log"
	fi
	rm -f "$W/planted-lib"
fi
end_step

# 13 ---------------------------------------------------------------------------------------------------
# The engine's benchmark (tools/diag/rdmany_perf.c, compiled unchanged against the stock <infiniband/verbs.h>) built
# against the ported library, as the bench measures with it on a real cable: rdmany_perf in the work directory's
# bin, then one short latency run of it over the simulated cable (one lane, payload checked).
step "rdmany_perf, the benchmark, built against the library and run once over the simulated cable"
# beside the library's programs: the two tools about macOS's Thunderbolt Bridge, which the library's line names
# without a path (docs/install-macos.md, section 7); they need neither the library nor the extension
run $T_CC "$LOGS/13-bridge-tools.log" env CC="$CC" sh "$ROOT/tools/macos/build-tb-bridge.sh" "$TREE/build/bin"
[ "$RC" = 0 ] || problem "$RC" "build-tb-bridge.sh" "$LOGS/13-bridge-tools.log"
PERF_CF="-std=gnu11 -O2 -g -Wall -Wextra -Wno-sign-compare -Wno-unused-parameter -Wno-missing-field-initializers -pthread"
run $T_CC "$LOGS/13-perf-cc.log" $CC $PERF_CF -I"$TREE/compat/darwin" -I"$TREE/include" -I"$TREE" "$ROOT/tools/diag/rdmany_perf.c" \
	-o "$BIN/rdmany_perf" "$LIB" -Wl,-rpath,"$TREE/build/lib" -Wl,-U,_rdmany_debug_qp_area -Wl,-U,_rdmany_debug_qp_window \
	-Wl,-U,_rdmany_metal_check -Wl,-U,_rdmany_metal_wrap
if [ "$RC" != 0 ]; then
	problem "$RC" "rdmany_perf did not build" "$LOGS/13-perf-cc.log"
else
	pair "13-perf-lat" "RDMANY_LANES=$LANES_ONE" "$BIN/rdmany_perf lat -d rdmany0" \
		"$BIN/rdmany_perf lat -d rdmany0 -n 500 -v -s 8,4096"
	if [ "$PAIR_CRC" = 0 ] && [ "$PAIR_SRC" = 0 ]; then
		if grep -q '^R lat size=4096 .*errors=0 peer_errors=0' "$PAIR_CLOG"; then
			fact "built ($(count 'warning:' "$LOGS/13-perf-cc.log") warnings); latency run over the simulated cable: $(sed -n 's/^R lat size=\(8\) .*p50=\([0-9]*\).*/\1 B p50 \2 ns/p' "$PAIR_CLOG" | head -1), payload checked"
		else
			problem 1 "rdmany_perf's latency run printed no clean 4 KiB line" "$PAIR_CLOG"
		fi
	fi
fi
end_step

# 14 ---------------------------------------------------------------------------------------------------
# One verbs link over two cables to one host (rdmany_join.h): two simulated cables between the same two processes,
# the server holding ends 1 and 3, the client 2 and 4, each end a device (rdmany0, rdmany1), both named in
# RDMANY_JOIN_DEVICES at both ends. The glue ranks the cables by the keys the Darwin seam gives
# (rdmany_sys_cable_facts: "sim:<lower port>|<higher port>" here, the Mac link's own key on a real cable), so both
# ends rank them alike, and asks for the striped back end with RDMANY_SYS_JOINED: the stripe over the lanes of both
# cables, "2", "2@11", "4", "4@11" at the client. rdmany_perf runs on rdmany0 at both ends (rdmany1 binds to the
# same link). Each end must print its "joined rdmany0+rdmany1" line, the latency run must check its payload clean,
# and in both runs each of the client's four lanes, by its name, must have carried units (RDMANY_LANES_STATS=1): a
# lane both ends hold is heard within tens of milliseconds, and every store of 51000 bytes or more is spread over
# every lane heard (the simulated link's rings add). An end whose ring pairs do not add (a Mac on a real cable) sends
# on each cable's first lane instead; the simulated link cannot be made so, and that case is the Linux link's tests'
# (tests/phy/thunderbolt/linux/run.sh, the emulated module), which this gate does not run.
step "two simulated cables to one peer joined into one link (RDMANY_JOIN_DEVICES), rdmany_perf on it"
if [ ! -x "$BIN/rdmany_perf" ]; then
	problem 1 "no rdmany_perf (step 13)"
else
	PAIR_GROUP=1,2,3,4; PAIR_SPORTS=1,3; PAIR_CPORTS=2,4
	for jm in "lat|-n 2000 -v -s 8,4096,51000,100000,1048576" "bw|-n 4000 -s 4096,65536,1048576"; do
		mode=${jm%%|*}; opts=${jm#*|}
		pair "14-join-$mode" "RDMANY_LANES_STATS=1 RDMANY_JOIN_DEVICES=rdmany0,rdmany1" "$BIN/rdmany_perf $mode -d rdmany0" \
			"$BIN/rdmany_perf $mode -d rdmany0 $opts"
		[ "$PAIR_CRC" = 0 ] && [ "$PAIR_SRC" = 0 ] || continue
		missing=""
		for l in 2 2@11 4 4@11; do
			grep -q "stripe 2+4: lane $l: sent units=[1-9]" "$PAIR_CLOG" || missing="$missing $l"
		done
		if ! grep -q '^rdmany: joined rdmany0+rdmany1: ' "$PAIR_SLOG" || ! grep -q '^rdmany: joined rdmany0+rdmany1: ' "$PAIR_CLOG"; then
			problem 1 "$mode: no \"joined rdmany0+rdmany1\" line at each end" "$PAIR_CLOG"
		elif [ -n "$missing" ]; then
			problem 1 "$mode: lanes of the client that carried no units:$missing" "$PAIR_CLOG"
		elif [ "$mode" = lat ] && ! grep -q '^R lat size=1048576 .*errors=0 peer_errors=0' "$PAIR_CLOG"; then
			problem 1 "lat: no clean 1 MiB line" "$PAIR_CLOG"
		elif [ "$mode" = lat ]; then
			fact "lat: joined at both ends, the four lanes carried units, payload checked ($(sed -n 's/^R lat size=\(1048576\) .*p50=\([0-9]*\).*/1 MiB p50 \2 ns/p' "$PAIR_CLOG" | head -1))"
		else
			fact "bw: joined at both ends, the four lanes carried units"
		fi
	done
	PAIR_GROUP=1,2; PAIR_SPORTS=1; PAIR_CPORTS=2
fi
end_step

# 15 ---------------------------------------------------------------------------------------------------
# The provider's policy when a queue pair fails for its peer's sake (the engine's rdmany_qp_failed_hook; provider.c,
# rdmany_qp_failed), under its default RDMANY_ON_LINK_LOSS=abort, where this system stops the process with
# _exit(RDMANY_EXIT_LINK_LOST) (provider_macos.c). First policy.c, which compiles the glue in whole: linked, as
# rdma-core/linux/build-provider.sh links it on Linux, with this system's side of the seam and the engine (step 5's objects) and the
# objects the library is made of (its Makefile's LIB_OBJS), not with the library, whose glue names are hidden; its
# cases run in children, no device. Then the engine's scenarios of a failed queue pair through the library over the
# simulated cable, as step 8 runs them under error, here under abort with RDMANY_TEST_ON_LINK_LOSS=abort: the
# process of port 24 says beforehand that its policy must stop it, and test_verbs.c's runner takes the status
# RDMANY_EXIT_LINK_LOST for that process's success, and fails a scenario whose process said so and ended otherwise.
# The list is the Linux module's software-cable series' (its named close scenarios) and the two peers that never come.
# Each process that is to stop says so beforehand, so the runner's verdict is the check; on top of it, every stop
# must be the provider's, with its message, and at least the POLICY_MIN_STOPS cases known to stop must have stopped
# (POLICY_STOPS: the peer that never comes, both kinds; a send after the close, four ways; receives still waited on
# past the bound). POLICY_MORE holds the rest of the Linux series: the queue pairs destroyed before the survivor's
# post, an eager message before the close, a server whose client left with nothing under way, the ping-pongs' last
# exchange; the runner knows which of them must stop and fails any that ends otherwise.
POLICY_STOPS="peer-never-comes peer-never-comes-unreliable peer-closes-send-after peer-closes-send-after-reliable"
POLICY_STOPS="$POLICY_STOPS peer-closes-send-waiting peer-closes-sent-not-taken peer-closes-while-recv-waited"
POLICY_MORE="peer-closes-no-send peer-destroys-qp-then-send peer-destroys-qp-ends-then-send"
POLICY_MORE="$POLICY_MORE peer-destroys-qp-then-send-reliable peer-destroys-qp-then-recv peer-destroys-qp-ends-then-recv"
POLICY_MORE="$POLICY_MORE peer-sends-eager-destroys-qp pingpong-end-reliable pingpong-end-reliable-no-repost"
POLICY_MORE="$POLICY_MORE pingpong-end-unreliable"
POLICY_MIN_STOPS=$(echo $POLICY_STOPS | wc -w | tr -d ' ')
step "the failure policy under the default: policy, and the scenarios of a failed queue pair under abort, two lanes and one"
lost=$(sed -n 's/^#define[[:space:]]*RDMANY_EXIT_LINK_LOST[[:space:]]*\([0-9][0-9]*\).*/\1/p' "$ROOT/$SEAM_HEADER")
printf '.PHONY: print-lib-objs\nprint-lib-objs:\n\t@echo $(LIB_OBJS)\n' > "$W/lib-objs.mk"
run $T_LINK "$LOGS/15-lib-objs.log" make -C "$TREE" --no-print-directory -s -f Makefile -f "$W/lib-objs.mk" \
	CC="$CC" PREFIX="$PREFIX" print-lib-objs
libobjs=""; missing=""
for o in $(cat "$LOGS/15-lib-objs.log"); do
	if [ -f "$TREE/$o" ]; then libobjs="$libobjs $TREE/$o"; else missing="$missing $o"; fi
done
if [ "$RC" != 0 ] || [ -z "$libobjs" ] || [ -n "$missing" ]; then
	problem "${RC:-1}" "the library's objects (LIB_OBJS) not found:${missing:- none listed}" "$LOGS/15-lib-objs.log"
else
	run $T_CC "$LOGS/15-policy-cc.log" $CC $CF -DVERBS_DEBUG -I"$ROOT/$ENGINE_INCLUDE" -I"$ROOT/$PROVIDER_INCLUDE" "$ROOT/$POLICY" \
		-o "$BIN/policy" "$PROV/provider_macos.o" "$PROV/rdmany_bridge_darwin.o" "$PROV/eng/eng.o" $libobjs \
		$LDLIBS_PROVIDER
	if [ "$RC" != 0 ]; then
		problem "$RC" "compile policy" "$LOGS/15-policy-cc.log"
	else
		run $T_RUN "$LOGS/15-policy.log" "$BIN/policy"
		checks=$(sed -n 's/^policy: \([0-9]*\) checks, 0 failed$/\1/p' "$LOGS/15-policy.log")
		if [ "$RC" = 0 ] && [ -n "$checks" ]; then
			fact "policy: built ($(count 'warning:' "$LOGS/15-policy-cc.log") warnings), $checks checks, the stops by status $lost"
		else
			problem "$RC" "policy" "$LOGS/15-policy.log"
		fi
	fi
fi
for ln in two one; do
	if [ "$ln" = two ]; then lanes=$LANES_TWO; else lanes=$LANES_ONE; fi
	log=$LOGS/15-scenarios-$ln.log
	mkdir "$SIM/policy-$ln"
	run $T_SCENARIOS "$log" env RDMANY_ON_LINK_LOSS=abort RDMANY_TEST_ON_LINK_LOSS=abort RDMANY_TEST_BACKEND=sim \
		RDMANY_EAGER=0 RDMANY_LANES="$lanes" RDMANY_TEST_DIR="$SIM/policy-$ln" \
		"$BIN/scenarios" $POLICY_STOPS $POLICY_MORE
	stopped=$(count 'was stopped by its policy, as the scenario expects (its status)' "$log")
	said=$(count '^rdmany: the queue pair has failed and its requests with it, so the process stops here' "$log")
	fact "RDMANY_LANES=$lanes: $(count ' ok (' "$log") scenarios ok, $stopped processes stopped with status $lost, the provider's message $said times"
	if [ "$RC" != 0 ]; then
		problem "$RC" "scenarios under abort, $ln lane(s) ($(count 'FAILED' "$log") lines FAILED)" "$log"
	elif [ "$stopped" -lt "$POLICY_MIN_STOPS" ] || [ "$said" != "$stopped" ]; then
		problem 1 "scenarios under abort, $ln lane(s): at least $POLICY_MIN_STOPS stops expected, each with the provider's message ($stopped stops, $said messages)" "$log"
	fi
done
end_step

# 16 ---------------------------------------------------------------------------------------------------
# rdma-core's librdmacm with the connection manager in user space (rdmany/cm; build-rdmacm-macos.sh against the
# library of step 5, which exports the provider's rdmanydv_qp_reads_status), then its programs over one simulated
# cable: each process holds both ends (RDMANY_SIM=<directory>:1,2), as a host holds both ends of the Linux module's
# software cable, and the manager finds the cable between server and client by its key (the devices' `position`
# files, provider_macos.c). Listeners at 127.0.0.1 (RDMANY_CM_LISTEN: a simulated cable has no designated
# address); connection-manager ports from CM_BASE (TCP ports 10000 above).
CMO=$W/rdmacm; CMB=$CMO/bin; CM_BASE=$((PORT_BASE + 200)); NCM=0
cm_pair() {	# cm_pair <label> <server's line> <client's line> <server command> <client command>: one new cable
	_label=$1; _ws=$2; _wc=$3; _srv=$4; _cli=$5
	NCM=$((NCM + 1)); _d=$SIM/cm$NCM
	_slog=$LOGS/16-$_label-server.log; _clog=$LOGS/16-$_label-client.log
	mkdir "$_d"
	start $T_PAIR "$_slog" env RDMANY_CM_LISTEN=127.0.0.1 RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$_d:1,2" $_srv
	_sp=$PID; _sd=$DOG
	sleep 2			# the server listening: upstream's clients do not retry
	start $T_PAIR "$_clog" env RDMANY_CM_LISTEN=127.0.0.1 RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$_d:1,2" $_cli
	_cp=$PID; _cd=$DOG
	finish "$_cp" "$_cd"; _crc=$RC
	[ "$_crc" = 0 ] || kill -KILL "$_sp" 2> /dev/null
	finish "$_sp" "$_sd"; _src=$RC
	if [ "$_crc" != 0 ]; then
		problem "$_crc" "$_label client (server $_src)" "$_clog"
	elif [ "$_src" != 0 ]; then
		problem "$_src" "$_label server" "$_slog"
	elif ! grep -q -- "$_ws" "$_slog" || ! grep -q -- "$_wc" "$_clog"; then
		problem 1 "$_label: \"$_ws\" and \"$_wc\" expected" "$_clog"
	else
		fact "$_label"
	fi
}
step "the connection manager: librdmacm with it, its scenarios and upstream's programs over the simulated cable"
run $T_BUILD "$LOGS/16-build.log" env CC="$CC" sh "$ROOT/$RDMACM_BUILD" "$TREE" "$CMO"
if [ "$RC" != 0 ]; then
	problem "$RC" "build-rdmacm-macos.sh" "$LOGS/16-build.log"
elif [ "${CHECK_CM_RUNS:-0}" != 1 ]; then
	fact "built ($(count 'warning:' "$LOGS/16-build.log") warnings); its runs not done: on macOS the connection manager" \
		"has not passed its checks yet (supported on Linux only in 0.2); CHECK_CM_RUNS=1 runs them"
else
	fact "built ($(count 'warning:' "$LOGS/16-build.log") warnings)"
	mkdir "$SIM/cms"
	run $T_SCENARIOS "$LOGS/16-cm_scenarios.log" env RDMANY_CM_LISTEN=127.0.0.1 RDMANY_SIM_GROUP=1,2 \
		RDMANY_SIM="$SIM/cms:1,2" "$CMB/cm_scenarios" -a 127.0.0.1 -p "$CM_BASE"
	if [ "$RC" = 0 ] && grep -q 'cm_scenarios: all scenarios ok' "$LOGS/16-cm_scenarios.log"; then
		fact "cm_scenarios: $(count ' ok' "$LOGS/16-cm_scenarios.log") ok"
	else
		problem "${RC:-1}" "cm_scenarios" "$LOGS/16-cm_scenarios.log"
	fi
	p=$((CM_BASE + 20))
	cm_pair rdma_server "rdma_server: end 0" "rdma_client: end 0" "$CMB/rdma_server -s 127.0.0.1 -p $p" \
		"$CMB/rdma_client -s 127.0.0.1 -p $p"
	p=$((CM_BASE + 21))
	# both ends four connections of 100 messages (the server's default is one: the client's second request was
	# refused); "test complete" is printed on failure too, "return status 0" only on success
	cm_pair ucmatose "return status 0" "return status 0" "$CMB/ucmatose -p $p -c 4 -C 100" \
		"$CMB/ucmatose -s 127.0.0.1 -p $p -c 4 -C 100"
	p=$((CM_BASE + 22))
	cm_pair rping "server ping data" "ping data" "$CMB/rping -s -a 127.0.0.1 -p $p -v -C 10" \
		"$CMB/rping -c -a 127.0.0.1 -p $p -v -C 10"
	# udaddy has no port option (its -p is the port space, kept for compatibility): it uses 7174, TCP 17174
	cm_pair udaddy "return status 0" "return status 0" "$CMB/udaddy" "$CMB/udaddy -s 127.0.0.1"
	# must fail: the manager off at the client
	mkdir "$SIM/cmoff"
	run $T_PAIR "$LOGS/16-off-client.log" env RDMANY_CM=0 RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$SIM/cmoff:1,2" \
		"$CMB/rdma_client" -s 127.0.0.1 -p $((CM_BASE + 24))
	if [ "$RC" != 0 ] && ! grep -q 'rdma_client: end 0' "$LOGS/16-off-client.log"; then
		fact "RDMANY_CM=0: rdma_client fails as it must"
	else
		problem 1 "RDMANY_CM=0: rdma_client did not fail" "$LOGS/16-off-client.log"
	fi
fi
end_step

# 17 ---------------------------------------------------------------------------------------------------
# Device names (rdmany_names.h). By default a real cable's device is named after its port, rdma_<enX> (stock exo's
# name; RDMANY_DEVICE_NAMES=position gives rdmany<N> back); a simulated cable has no port and keeps rdmany<N> with no
# line, which every other step relies on. On the simulated cable a cable end's domain is the one its `position` file gives,
# 00000000-0000-4000-8000-<port, 12 digits>; NAMES is one map for both ends of cable 1-2 (and of cable 3-4 for the
# join), each entry by the end's own domain, as one map written for two Macs is.
devlist() {	# devlist <log of ibv_devices>: the names listed, sorted, on one line (the provider's lines left out)
	awk 'NF == 2 && length($2) == 16 && $2 ~ /^[0-9a-f]+$/ {print $1}' "$1" | LC_ALL=C sort | tr '\n' ' '
}
step "device names over the simulated cable: the default, the words interface and position, a map (RDMANY_DEVICE_NAMES)"
U=00000000-0000-4000-8000-00000000000
NAMES="${U}1=rdma_en5,${U}2=rdma_en6,${U}3=rdma_en7,${U}4=rdma_en8"
# one process, both ends: one end by its domain, the other by its default name; the designated address by name
mkdir "$SIM/names1"
run $T_PAIR "$LOGS/17-list.log" env RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$SIM/names1:1,2" \
	RDMANY_DEVICE_NAMES="${U}1=rdma_en5,rdmany1=rdma_en6" "$B/ibv_devices"
listed=$(devlist "$LOGS/17-list.log")
if [ "$RC" != 0 ] || [ "$listed" != "rdma_en5 rdma_en6 " ]; then
	problem "${RC:-1}" "ibv_devices with the map lists \"$listed\", not rdma_en5 and rdma_en6" "$LOGS/17-list.log"
else
	fact "listed: ${listed% }"
fi
run $T_PAIR "$LOGS/17-designated.log" env RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$SIM/names1:1,2" \
	RDMANY_DEVICE_NAMES="$NAMES" RDMANY_DESIGNATED=rdma_en6=10.9.8.7 "$B/ibv_devinfo" -v -d rdma_en6
if [ "$RC" = 0 ] && grep -q 'GID\[  1\]:.*0000:0000:0000:0000:0000:ffff:0a09:0807' "$LOGS/17-designated.log"; then
	fact "RDMANY_DESIGNATED=rdma_en6=10.9.8.7 in rdma_en6's GID 1"
else
	problem "${RC:-1}" "RDMANY_DESIGNATED by the new name: no ::ffff:10.9.8.7 in rdma_en6's GID 1" "$LOGS/17-designated.log"
fi
# RDMANY_DESIGNATED naming a device the process does not list: one line, at the first listing; an entry with no device
# or naming a listed one: nothing said (rdmany_names.h, rdmany_desig_unlisted)
run $T_PAIR "$LOGS/17-desig-nosuch.log" env RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$SIM/names1:1,2" \
	RDMANY_DESIGNATED=nosuch=192.0.2.1 "$B/ibv_devices"
rc1=$RC
said=$(count '^rdmany: RDMANY_DESIGNATED: the entry nosuch=192.0.2.1 names a device this process does not have (its devices: rdmany[01], rdmany[01]), so it designates nothing; ' "$LOGS/17-desig-nosuch.log")
run $T_PAIR "$LOGS/17-desig-listed.log" env RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$SIM/names1:1,2" \
	RDMANY_DESIGNATED=192.0.2.1,rdmany1=192.0.2.2 "$B/ibv_devices"
if [ "$rc1" = 0 ] && [ "$RC" = 0 ] && [ "$said" = 1 ] && ! grep -q 'RDMANY_DESIGNATED' "$LOGS/17-desig-listed.log"; then
	fact "RDMANY_DESIGNATED=nosuch=...: one line; with no device or a listed one: none"
else
	problem "${RC:-1}" "RDMANY_DESIGNATED naming no listed device: $said line(s) (1 wanted), or a line for listed ones" \
		"$LOGS/17-desig-nosuch.log"
fi
# an entry both ends of one process select alike: given to none, with a line, both default names
run $T_PAIR "$LOGS/17-tie.log" env RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$SIM/names1:1,2" \
	RDMANY_DEVICE_NAMES="${U%-*}=both" "$B/ibv_devices"
listed=$(devlist "$LOGS/17-tie.log")
if [ "$RC" = 0 ] && [ "$listed" = "rdmany0 rdmany1 " ] && grep -q 'selects more than one cable alike' "$LOGS/17-tie.log"; then
	fact "an entry selecting both ends alike: default names, with a line"
else
	problem "${RC:-1}" "an entry selecting both ends alike: listed \"$listed\"" "$LOGS/17-tie.log"
fi
# the default and the two words: a simulated cable has no port in the registry; its names stay, and nothing is said
ok=""
for nm in default interface position; do
	run $T_PAIR "$LOGS/17-$nm.log" env RDMANY_SIM_GROUP=1,2 RDMANY_SIM="$SIM/names1:1,2" \
		$([ $nm = default ] || echo RDMANY_DEVICE_NAMES=$nm) "$B/ibv_devices"
	listed=$(devlist "$LOGS/17-$nm.log")
	if [ "$RC" = 0 ] && [ "$listed" = "rdmany0 rdmany1 " ] && ! grep -qE '^rdmany: (device |RDMANY_DEVICE_NAMES)' "$LOGS/17-$nm.log"; then
		ok="$ok $nm"
	else
		problem "${RC:-1}" "$nm on the simulated cable: listed \"$listed\", or a naming line" "$LOGS/17-$nm.log"
	fi
done
[ "$ok" = " default interface position" ] && fact "default, interface, position on the simulated cable: rdmany0 rdmany1, no line"
# by name across two processes
pair "17-rc-by-name" "RDMANY_DEVICE_NAMES=$NAMES" "$B/ibv_rc_pingpong -d rdma_en5 -s 4096 -n 500 -c" \
	"$B/ibv_rc_pingpong -d rdma_en6 -s 4096 -n 500 -c"
[ "$PAIR_CRC" = 0 ] && [ "$PAIR_SRC" = 0 ] && fact "ibv_rc_pingpong between rdma_en5 and rdma_en6"
# the join by the new names
if [ -x "$BIN/rdmany_perf" ]; then
	PAIR_GROUP=1,2,3,4; PAIR_SPORTS=1,3; PAIR_CPORTS=2,4
	pair "17-join-by-name" "RDMANY_DEVICE_NAMES=$NAMES RDMANY_JOIN_DEVICES=rdma_en5,rdma_en7" \
		"$BIN/rdmany_perf lat -d rdma_en5" "$BIN/rdmany_perf lat -d rdma_en6 -n 500 -v -s 8,65536" \
		"RDMANY_JOIN_DEVICES=rdma_en6,rdma_en8"
	if [ "$PAIR_CRC" = 0 ] && [ "$PAIR_SRC" = 0 ]; then
		if grep -q '^rdmany: joined rdma_en5+rdma_en7: ' "$PAIR_SLOG" && grep -q '^rdmany: joined rdma_en6+rdma_en8: ' "$PAIR_CLOG" &&
		   grep -q '^R lat size=65536 .*errors=0 peer_errors=0' "$PAIR_CLOG"; then
			fact "joined rdma_en5+rdma_en7 and rdma_en6+rdma_en8, payload checked"
		else
			problem 1 "the join by name: no \"joined\" line at each end, or no clean 64 KiB line" "$PAIR_CLOG"
		fi
	fi
	PAIR_GROUP=1,2; PAIR_SPORTS=1; PAIR_CPORTS=2
else
	problem 1 "no rdmany_perf (step 13)"
fi
end_step

# 18 ---------------------------------------------------------------------------------------------------
# The test builds' switches stay out of every plain build (the coordinator's rule for 0.2, 2026-12-02): the strings of
# what a plain build installs or hands a user hold no name of the test switches' families and no fault seed. A check by
# prefix, not by a list of names, so that a new switch is caught the day it appears. The exceptions below are known
# and each is to go: read by the plain engine and provider outside RDMANY_TESTING (found 2026-12-02 in the Mac
# library at a0ea5260 and in Linux's at 9d5d0af8); the base's branch rdmany-base-020-testswitches moves them under
# the testing build for the tag after, and this list must then be empty. An exception no longer found is said, so
# that it is taken off. Then a name planted in a copy of an installed program must be caught.
SWITCH_FAMILIES='RDMANY_TEST_[A-Z0-9_]+|RDMANY_TEST_[A-Z0-9_]+|RDFI_TEST_[A-Z0-9_]+|(RDMANY|RDMANY)_FAULT_SEED'
SWITCH_EXCEPTIONS="RDMANY_TEST_RMA_BYPASS RDMANY_TEST_HDR_VERSION RDMANY_TEST_HDR_LAYOUT RDMANY_TEST_NO_PAGE_WAIT RDMANY_TEST_QPN_INDEX_BITS RDMANY_TEST_NO_OPEN_BRINGUP RDMANY_TEST_RMA_SRC RDMANY_TEST_WEDGE_MS RDMANY_TEST_GLUE_EVENT_COUNT"
switches_in() {	# switches_in <file...>: "<name> <file>" for every switch name in a file's bytes (grep -a over every
	# byte: a Mac's strings -a reads a Mach-O file's sections only, and would miss bytes outside them)
	for _f in "$@"; do
		LC_ALL=C grep -aoE "$SWITCH_FAMILIES" "$_f" 2> /dev/null | sort -u | sed "s|\$| $_f|"
	done
}
step "the plain build names no test switch (its installed binaries, rdmany_perf, the connection manager's)"
SCANNED=$({ find "$PREFIX/bin" "$PREFIX/lib" -type f
	[ -x "$BIN/rdmany_perf" ] && echo "$BIN/rdmany_perf"
	[ -d "$CMO/lib" ] && find "$CMO/lib" -type f -name '*.dylib'
	[ -d "$CMB" ] && find "$CMB" -type f -perm -u+x ! -name cm_scenarios ! -path '*.dSYM/*'; } | sort)
# shellcheck disable=SC2086 # one path a word (no path here has a space)
switches_in $SCANNED > "$LOGS/18-switches.log"
nfiles=$(printf '%s\n' "$SCANNED" | grep -c .)
unknown=$(awk -v ex="$SWITCH_EXCEPTIONS" 'BEGIN { n = split(ex, e, /[ \n]+/); for (i = 1; i <= n; i++) ok[e[i]] = 1 }
	!($1 in ok)' "$LOGS/18-switches.log")
known=$(awk -v ex="$SWITCH_EXCEPTIONS" 'BEGIN { n = split(ex, e, /[ \n]+/); for (i = 1; i <= n; i++) ok[e[i]] = 1 }
	($1 in ok) { print $1 }' "$LOGS/18-switches.log" | sort -u)
gone=""
for x in $SWITCH_EXCEPTIONS; do
	printf '%s\n' "$known" | grep -qx "$x" || gone="$gone $x"
done
if [ "$nfiles" -lt 8 ]; then
	problem 1 "only $nfiles files to read: the install (step 12) or the builds before it are missing"
elif [ -n "$unknown" ]; then
	problem 1 "a test switch in a plain build: $(printf '%s\n' "$unknown" | head -n 3 | sed "s|$W/||" | tr '\n' ';')" \
		"$LOGS/18-switches.log"
else
	fact "$nfiles files read: no test switch but $(printf '%s\n' "$known" | grep -c .) known exceptions, each to go"
fi
[ -n "$gone" ] && fact "exceptions no longer found, to take off the list:$gone"
# a planted name is caught
if [ -f "$PREFIX/bin/ibv_devices" ]; then
	cp "$PREFIX/bin/ibv_devices" "$W/planted-switch" && printf 'RDMANY_TEST_PLANTED_BY_CHECK\0' >> "$W/planted-switch"
	if switches_in "$W/planted-switch" | grep -q '^RDMANY_TEST_PLANTED_BY_CHECK '; then
		fact "a name planted in a copy of ibv_devices is caught"
	else
		problem 1 "a name planted in a copy of ibv_devices (RDMANY_TEST_PLANTED_BY_CHECK) was not caught"
	fi
	rm -f "$W/planted-switch"
fi
end_step

summary
