#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# cm-soft.sh <tools directory> [now | after-a2 | after-c | all] - librdmacm's programs, perftest's -R mode and the
# connection manager's own scenarios, through the connection manager in user space (rdmany/cm), over a software
# cable of the module rdmany_tb on this host: both ends here, the manager finds the cable between them by its key.
#
# Runs as an ordinary user: it loads nothing, needs no root, and opens nothing of a cable but what the programs
# open. The module must already be loaded with a software cable (two devices whose `position` attribute says
# "soft"); other devices of the host may be there (real cables): RDMANY_CM_DEVICES names the software cable's
# devices only, so that the manager never opens a real cable's (librdmacm itself opens only what the manager
# names; the provider may still list them).
#
# <tools directory> holds, from the same head:
#   static/    rdma-core/linux/build-rdmacm.sh's static programs (its fourth argument: rdma-core/linux/build-provider.sh's output)
#   perftest/  integrations/perftest/build-perftest.sh's programs (for after-a2)
#
# Groups:
#   now        cm_scenarios (eight scenarios, one must fail), rdma_server with rdma_client, and the must-fail run
#              (RDMANY_CM=0: rdma_client must fail)
#   after-a2   ucmatose -c 4 -C 100 at both ends, cmtime (-b, -C, -L, -c 7), rping (RDMA read and write), ib_send_bw -R, ib_send_lat -R: they ask for one
#              responder resource, which librdmacm refuses while the device's max_qp_rd_atom is 0
#   after-c    udaddy (datagrams through the manager's SIDR exchange), mckey (multicast: a local join)
#   all        the three
#
# Settings for every program: RDMANY_CM_LISTEN=127.0.0.1 (listeners at the loopback address: a software cable has
# no designated address of its own), RDMANY_CM_DEVICES=<the software cable's devices>, the addresses 127.0.0.1, connection-manager ports 7300-7307 (cm_scenarios),
# 7471, 7174 and 18515 (TCP ports 10000 above). CM_ENV="NAME=value ..." adds settings. CM_TIMEOUT: seconds a program
# may run (60). Output in <tools directory>/cm-soft-log/<run>.{server,client}.txt.
#
# Prints one line per run; the last line is SERIES PASS or SERIES FAIL.
T=${1:?tools directory}; G=${2:-now}
LOG=$T/cm-soft-log
TO=${CM_TIMEOUT:-60}
fail=0
mkdir -p "$LOG" || exit 2
say() { echo "$@"; }
bad() { echo "FAIL: $*"; fail=1; }

# a software cable here (read only)
soft=0; softdevs=""
for d in /sys/class/infiniband/*; do
	if grep -q "^soft" "$d/position" 2>/dev/null; then
		soft=$((soft + 1))
		softdevs="$softdevs${softdevs:+,}${d##*/}"
	fi
done
[ "$soft" -ge 2 ] || { echo "FAIL: no software cable here (two devices whose position says soft)"; echo "SERIES FAIL"; exit 1; }

# the programs' environment: nothing of RDMANY_* or RDMANY_* inherited, then ours
CLEAN=$(env | sed -n 's/^\(\(RDMANY\|RDMANY\)_[A-Z0-9_]*\)=.*/\1/p' | tr '\n' ' ')
[ -z "$CLEAN" ] || say "cleared from the environment: $CLEAN"
for v in $CLEAN; do unset "$v"; done
export RDMANY_CM_LISTEN=127.0.0.1
# the manager opens the software cable's devices only: a real cable of this host is left alone
export RDMANY_CM_DEVICES="$softdevs"
SOFT1=${softdevs%%,*}; SOFT2=${softdevs#*,}; SOFT2=${SOFT2%%,*}	# the cable's two ends, for programs that take -d
say "RDMANY_CM_DEVICES=$softdevs"
for kv in ${CM_ENV:-}; do export "$kv"; done

LB=$(command -v script 2>/dev/null || true)
# pair <name> <server's expected line> <client's expected line> <server command...> -- <client command...>
pair() {
	name=$1; want_s=$2; want_c=$3; shift 3
	scmd=""; while [ "$1" != "--" ]; do scmd="$scmd $1"; shift; done; shift
	# under script(1) where there is one: the programs are static, and their output to a file is buffered in full and
	# lost when the time limit kills them; on a terminal it goes out line by line
	if [ -n "$LB" ]; then
		timeout "$TO" script -qefc "$scmd" /dev/null > "$LOG/$name.server.txt" 2>&1 &
	else
		timeout "$TO" $scmd > "$LOG/$name.server.txt" 2>&1 &
	fi
	spid=$!
	sleep 2		# the server listening (it opens its devices first)
	if [ -n "$LB" ]; then
		timeout "$TO" script -qefc "$*" /dev/null > "$LOG/$name.client.txt" 2>&1
	else
		timeout "$TO" "$@" > "$LOG/$name.client.txt" 2>&1
	fi
	crc=$?
	wait $spid
	src=$?
	if [ $crc -eq 0 ] && [ $src -eq 0 ] && grep -q -- "$want_s" "$LOG/$name.server.txt" &&
	   grep -q -- "$want_c" "$LOG/$name.client.txt"; then
		say "PASS: $name"
	else
		bad "$name (server exit $src, client exit $crc; $LOG/$name.*.txt)"
		for f in "$LOG/$name.server.txt" "$LOG/$name.client.txt"; do	# one tail per file (uutils' tail takes one)
			echo "    ${f##*/}:"
			tail -n 3 "$f" | sed 's/^/      /'
		done
	fi
}

S=$T/static; P=$T/perftest
case $G in now|all)
	for f in cm_scenarios rdma_server rdma_client; do [ -x "$S/$f" ] || bad "$S/$f is missing"; done
	timeout $((TO * 3)) "$S/cm_scenarios" -a 127.0.0.1 > "$LOG/cm_scenarios.txt" 2>&1
	if [ $? -eq 0 ] && grep -q "cm_scenarios: all scenarios ok" "$LOG/cm_scenarios.txt"; then
		say "PASS: cm_scenarios ($(grep -c ' ok ' "$LOG/cm_scenarios.txt") scenarios)"
	else
		bad "cm_scenarios ($LOG/cm_scenarios.txt)"
		grep -E "FAIL|FAILED" "$LOG/cm_scenarios.txt" | head -5 | sed 's/^/    /'
	fi
	pair rdma_server "rdma_server: end 0" "rdma_client: end 0" \
		"$S/rdma_server" -s 127.0.0.1 -p 7471 -- "$S/rdma_client" -s 127.0.0.1 -p 7471
	# must fail: the manager off
	RDMANY_CM=0 timeout "$TO" "$S/rdma_client" -s 127.0.0.1 -p 7471 > "$LOG/off.client.txt" 2>&1
	if [ $? -ne 0 ] && ! grep -q "rdma_client: end 0" "$LOG/off.client.txt"; then
		say "PASS: RDMANY_CM=0, rdma_client fails as it must"
	else
		bad "RDMANY_CM=0: rdma_client did not fail ($LOG/off.client.txt)"
	fi
	;;
esac
case $G in after-a2|all)
	# both ends with the same counts: a server expecting one connection fails the second request (ENOMEM)
	pair ucmatose "return status 0" "return status 0" \
		"$S/ucmatose" -c 4 -C 100 -- "$S/ucmatose" -s 127.0.0.1 -c 4 -C 100
	# rdma-core 61's cmtime: every peer binds (-b) and meets the others through a controller (-C, the first to
	# bind its out-of-band port 7471 becomes it); -L listens; -c is the connections per listener, all at once (the
	# manager takes four handshakes at a time from one source and lets the others wait: rcm.c, RCM_DEFER_MAX)
	pair cmtime "step" "step" \
		"$S/cmtime" -b 127.0.0.1 -C 127.0.0.1 -L -c 7 -- "$S/cmtime" -b 127.0.0.1 -C 127.0.0.1 -c 7
	pair rping "server ping data:" "ping data:" \
		"$S/rping" -s -a 127.0.0.1 -v -C 10 -- "$S/rping" -c -a 127.0.0.1 -v -C 10
	# perftest takes the first device unless told: a router's must never be a soft-cable run's (-d, one end each).
	# With -d and no source address it takes one from the device's GIDs (perftest_resources.c, "find an IP on
	# that device"): a software cable's are 169.254.x.y, on no interface, and the manager's bind of it fails
	# (EADDRNOTAVAIL, as the kernel's would). --bind_source_ip gives it the address the manager listens on.
	pair ib_send_bw "BW average" "BW average" \
		"$P/ib_send_bw" -d "$SOFT1" --bind_source_ip 127.0.0.1 -R --use_old_post_send -F -- \
		"$P/ib_send_bw" -d "$SOFT2" --bind_source_ip 127.0.0.1 -R --use_old_post_send -F 127.0.0.1
	pair ib_send_lat "t_avg" "t_avg" \
		"$P/ib_send_lat" -d "$SOFT1" --bind_source_ip 127.0.0.1 -R --use_old_post_send -F -- \
		"$P/ib_send_lat" -d "$SOFT2" --bind_source_ip 127.0.0.1 -R --use_old_post_send -F 127.0.0.1
	;;
esac
case $G in after-c|all)
	pair udaddy "test complete" "test complete" \
		"$S/udaddy" -- "$S/udaddy" -s 127.0.0.1
	pair mckey "test complete" "test complete" \
		"$S/mckey" -m 239.1.1.1 -b 127.0.0.1 -- "$S/mckey" -m 239.1.1.1 -b 127.0.0.1 -s
	;;
esac
[ $fail -eq 0 ] && echo "SERIES PASS" || echo "SERIES FAIL"
exit $fail
