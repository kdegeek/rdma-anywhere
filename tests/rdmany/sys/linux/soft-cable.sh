#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# tests/rdmany/sys/linux/soft-cable.sh [--kept] [scenario ...] - the engine's two-host scenarios
# (tests/rdmany/engine/test_verbs.c, unchanged: the nineteen of scen_scope in tests/rdmany/verbs/scenarios.c)
# through the distribution's libibverbs and the provider, over the kernel module's software cable
# (soft=1 tb=0: two devices joined in memory, no controller, no Thunderbolt code touched).
#
# Needs root, the kernel's RDMA core (ib_core, ib_uverbs), and from the top of the tree:
# build/rdmany_tb/<kernel release>/rdmany_tb.ko (make kmod), and build/provider-linux/scenarios and
# build/provider-linux/rdmany_devtest (make provider-linux). Not part of make check.
#
# Each scenario runs in a program of its own, the lanes of both devices torn down before it (wire hops
# 10 and 11: the provider's default hop, and the second lane of a two-lane link). The module keeps a lane
# its owner released and the next claim on that device adopts it; here every scenario starts with none,
# as each scenario of the simulated cable starts with a new cable. Within a scenario nothing is torn
# down: the new process of peer-restart adopts the lane its killed predecessor left. With --kept, all
# the scenarios named run once more after that, in one program, torn down only before it: each
# scenario's processes then adopt the lanes the previous scenario's left.
#
# peer-restart is expected to pass: the engine takes a killed peer for lost after the keep-alive's
# silence and keeps the link, so the peer's new process is served on the same context (the header of
# tests/rdmany/verbs/scenarios.c says so).
#
# Environment of the programs: RDMANY_ON_LINK_LOSS=error RDMANY_EAGER=0 RDMANY_TEST_BACKEND=shm (so that
# the scenarios test_verbs.c keeps for a cable back end run: peer-lost-silent, peer-stopped-silent,
# peer-restart-late; peer-stopped-silent is meant for the policy error only) and a test directory of their
# own. Every RDMANY_* variable this script inherits is cleared first (and listed); SCEN_ENV="NAME=value
# ..." adds settings on purpose. SCEN_TIMEOUT: seconds a program may run (default 300; with --kept, that
# many per scenario). Full output in build/scenarios-log/: <scenario>.txt, and <scenario>.klog for the
# module's kernel lines meanwhile.
#
# It never unloads a module that may hold a real cable's lanes: if rdmany_tb is loaded with its host
# interfaces looked at (its parameter tb is not 0) or any of its devices is not a software cable's end,
# it stops there. It loads the module itself (soft=1 tb=0) and unloads it at the end.
#
# Prints one line per check; the last line is the verdict: SERIES PASS or SERIES FAIL.
ME=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")
TOP=$(cd "$(dirname "$0")/../../../.." && pwd) || exit 2
cd "$TOP" || exit 2
KO=build/rdmany_tb/$(uname -r)/rdmany_tb.ko
SCEN=$TOP/build/provider-linux/scenarios
DEVTEST=$TOP/build/provider-linux/rdmany_devtest
ALL="order backpressure wrap wrap-small-arena limits peer-closes peer-killed peer-restart reliable reliable-old-peer peer-never-comes peer-never-comes-unreliable seven-queue-pairs two-threads peer-closes-quiet peer-restart-late peer-restart-reconnect-first peer-lost-silent peer-stopped-silent"
# Run only when named: the provider's policy at a send toward a peer that closed in order, and at a peer that closes
# while this end sends nothing (test_verbs.c, closes_policy_a); a send or a receive posted once the peer has destroyed
# its queue pair, messages that came on eager credits before the close, and the end of ibv_rc_pingpong that finishes
# second. With peer-never-comes and peer-never-comes-unreliable,
# under the policy error as this script sets it, and under abort with
#   SCEN_ENV="RDMANY_ON_LINK_LOSS=abort RDMANY_TEST_ON_LINK_LOSS=abort"
# (the process of port 1 announces the stop, and the program's runner takes its abort() for its success).
NAMED="peer-closes-send-after peer-closes-send-after-reliable peer-closes-send-waiting peer-closes-sent-not-taken peer-closes-no-send peer-destroys-qp-then-send peer-destroys-qp-ends-then-send peer-destroys-qp-then-send-reliable peer-destroys-qp-then-recv peer-destroys-qp-ends-then-recv peer-sends-eager-destroys-qp pingpong-end-reliable pingpong-end-reliable-no-repost pingpong-end-unreliable peer-closes-while-recv-waited"
HOPS="10 11"
LOG=$TOP/build/scenarios-log
TDIR=/tmp/rdmany-scenarios-$$
SYS=/sys/class/infiniband
fail=0
LOADED=0
say() { echo "$@"; }
bad() { echo "FAIL: $*"; fail=1; }
stop() { echo "FAIL: $*"; echo "SERIES FAIL"; exit 1; }
klog_bad() { dmesg | sed -n "/$1/,\$p" | grep -E "BUG|WARNING|Oops|refcount_t|use-after-free|general protection|Call Trace|lockdep|scheduling while atomic|sleeping function" | head -5; }
# the mark is a line of our own in the kernel log (a line count is no mark once the log's buffer is full)
mark() { m="rdmany-scenarios-mark-$$-$1-$(date +%s)"; echo "$m" > /dev/kmsg; echo "$m"; }
# whatever of the scenarios is still there: the program's forked processes outlive it when the time-out
# ends it
reap() { pkill -9 -f "^$SCEN( |\$)" 2>/dev/null; }
# the lanes nobody owns on the scenarios' wire hops (rdmany_devtest says ENOENT where there is none)
teardown() { for d in rdmany0 rdmany1; do for h in $HOPS; do "$DEVTEST" teardown "$d" "$h" > /dev/null 2>&1; done; done; }
lanes_now() { for d in rdmany0 rdmany1; do printf '%s: %s ' "$d" "$(grep "^lane" $SYS/$d/lanes | sed 's/ *$//' | tr '\n' ';')"; done; }
lanes_any() { cat $SYS/rdmany0/lanes $SYS/rdmany1/lanes 2>/dev/null | grep "^lane"; }
lanes_owned() { lanes_any | grep -v "owner none"; }
cleanup() { reap; if [ "$LOADED" = 1 ]; then sleep 0.3; teardown; rmmod rdmany_tb 2>/dev/null; fi; rm -rf "$TDIR"; }
trap 'reap' EXIT
trap 'cleanup; echo "SERIES FAIL"; exit 1' INT TERM HUP

KEPT=0; LIST=""
for a in "$@"; do
	case "$a" in
	--kept) KEPT=1 ;;
	-h|--help) sed -n '3,33p' "$ME"; exit 0 ;;
	-*) stop "unknown option $a" ;;
	*) case " $ALL $NAMED " in *" $a "*) LIST="$LIST $a" ;; *) stop "$a is not one of: $ALL $NAMED" ;; esac ;;
	esac
done
[ -n "$LIST" ] || LIST=$ALL
set -- $LIST; total=$#

[ "$(id -u)" = 0 ] || stop "needs root (it loads and unloads the module)"
for f in "$KO" "$SCEN" "$DEVTEST"; do [ -f "$f" ] || stop "$f is missing (make kmod; make provider-linux)"; done
modprobe ib_core && modprobe ib_uverbs || stop "cannot load the kernel's RDMA core"

# a module already there: unloaded only if it holds software cables alone
if lsmod | grep -q "^rdmany_tb "; then
	tbp=$(cat /sys/module/rdmany_tb/parameters/tb 2>/dev/null)
	real=""
	for d in $SYS/rdmany*; do
		[ -e "$d" ] || continue
		[ -e "$d/soft_cable" ] || real="$real ${d##*/}"
	done
	if [ "$tbp" != 0 ] || [ -n "$real" ]; then
		stop "rdmany_tb is loaded with real interfaces (parameter tb=${tbp:-unreadable}${real:+; devices that are no software cable's end:$real}): this script never unloads a module that may hold a real cable's lanes; nothing was done"
	fi
	rmmod rdmany_tb || stop "rdmany_tb (software cables only) is loaded and cannot be unloaded"
fi

# the environment of the programs
cleared=""
for v in $(env | sed -n 's/^\(RDMANY_[A-Za-z0-9_]*\)=.*/\1/p'); do
	unset "$v"
	cleared="$cleared $v"
done
rm -rf "$TDIR" "$LOG"; mkdir -p "$TDIR" "$LOG" || stop "cannot make $TDIR and $LOG"
export RDMANY_ON_LINK_LOSS=error RDMANY_EAGER=0 RDMANY_TEST_BACKEND=shm RDMANY_TEST_DIR="$TDIR"
for e in ${SCEN_ENV:-}; do
	case "$e" in
	[A-Za-z_]*=*) export "$e" ;;
	*) stop "SCEN_ENV: '$e' is not NAME=value" ;;
	esac
done
T=${SCEN_TIMEOUT:-300}

m0=$(mark start)
insmod "$KO" soft=1 tb=0 || stop "insmod $KO soft=1 tb=0"
LOADED=1
[ -e $SYS/rdmany0/soft_cable ] && [ -e $SYS/rdmany1/soft_cable ] ||
	{ cleanup; stop "rdmany0 and rdmany1 are not both ends of a software cable after the load"; }
say "== the engine's two-host scenarios through the distribution's libibverbs and the provider, on rdmany_tb's software cable"
say "      $(date -u '+%Y-%m-%d %H:%M:%S UTC'); module srcversion $(cat /sys/module/rdmany_tb/srcversion 2>/dev/null || echo unknown); scenarios md5 $(md5sum "$SCEN" | cut -c1-16)"
say "      rdmany0: $(cat $SYS/rdmany0/position)"
say "      rdmany1: $(cat $SYS/rdmany1/position)"
say "      environment: RDMANY_ON_LINK_LOSS=error RDMANY_EAGER=0 RDMANY_TEST_BACKEND=shm RDMANY_TEST_DIR=$TDIR${SCEN_ENV:+ $SCEN_ENV}; per program ${T} s"
[ -n "$cleared" ] && say "      cleared from the inherited environment:$cleared"

# run1 <label> <seconds> <scenario ...>: one program; its output in $LOG/<label>.txt, the module's kernel
# lines meanwhile in $LOG/<label>.klog. Returns the program's status.
run1() {
	label=$1; secs=$2; shift 2
	mk=$(mark "$label")
	timeout "$secs" "$SCEN" "$@" > "$LOG/$label.txt" 2>&1
	rc=$?
	reap
	sleep 0.3		# the kernel releases a killed process's lane when its descriptors close
	dmesg | sed -n "/$mk/,\$p" | grep "rdmany_tb" > "$LOG/$label.klog"
	return $rc
}
# why <log>: the lines that say what failed, on one line
why() { grep -E "FAIL|died on signal|rdmany:" "$1" | head -6 | cut -c1-240 | tr '\n' ';'; }
# the scenario's verdict line, as test_verbs.c prints it ("<name> ok (<ms> ms)" or "<name> FAILED (...)")
verdict() { grep -E "^$1 +(ok|FAILED) " "$2" | head -1; }

say "== each scenario in a program of its own, the lanes torn down before it"
nok=0; failed=""
for s in $LIST; do
	teardown
	left=$(lanes_any)
	[ -z "$left" ] || say "      before $s, lanes left after the teardown: $(echo "$left" | tr '\n' ';')"
	t0=$(date +%s)
	run1 "$s" "$T" "$s"; rc=$?
	line=$(verdict "$s" "$LOG/$s.txt")
	if [ "$rc" = 0 ] && echo "$line" | grep -qE "^$s +ok \("; then
		say "ok:   $line"
		nok=$((nok + 1))
	else
		bad "$s (exit $rc after $(( $(date +%s) - t0 )) s${line:+: $line}): $(why "$LOG/$s.txt")"
		failed="$failed $s"
	fi
	own=$(lanes_owned)
	[ -z "$own" ] || bad "$s: a lane still has an owner once every process of the scenario ended: $(echo "$own" | tr '\n' ';')"
	say "      lanes after $s: $(lanes_now)"
	k=$(grep -E "pending|refused|stopped sending|stuck|suspect" "$LOG/$s.klog" | head -3 | cut -c1-200 | tr '\n' ';')
	[ -z "$k" ] || say "      the module said: $k"
done
teardown
say "      $nok of $total scenarios ok${failed:+; failed:$failed}"

if [ "$KEPT" = 1 ]; then
	say "== the same scenarios in one program, the lanes each one leaves adopted by the next"
	teardown
	t0=$(date +%s)
	run1 kept $((T * total)) $LIST; rc=$?
	grep -E "^[a-z-]+ +(ok|FAILED) " "$LOG/kept.txt" | while read -r l; do say "      $l"; done
	n=$(grep -cE "^[a-z-]+ +ok \(" "$LOG/kept.txt")
	if [ "$rc" = 0 ] && [ "$n" = "$total" ]; then
		say "ok:   $n of $total in one program, the lanes kept between them"
	else
		bad "kept lanes (exit $rc after $(( $(date +%s) - t0 )) s, $n of $total ok): $(why "$LOG/kept.txt")"
	fi
	own=$(lanes_owned)
	[ -z "$own" ] || bad "kept lanes: a lane still has an owner once every process ended: $(echo "$own" | tr '\n' ';')"
	say "      lanes after: $(lanes_now)"
	teardown
fi

say "== end: unload"
reap
sleep 0.3
teardown
rmmod rdmany_tb || bad "rmmod"
LOADED=0
say "      the module's kernel lines since the load: $(dmesg | sed -n "/$m0/,\$p" | grep -c "rdmany_tb")"
k=$(klog_bad "$m0"); [ -z "$k" ] && say "ok:   kernel log clean since the module was loaded" || bad "kernel log: $k"
rm -rf "$TDIR"
say "      $(date -u '+%Y-%m-%d %H:%M:%S UTC')"
[ $fail = 0 ] && echo "SERIES PASS" || echo "SERIES FAIL"
