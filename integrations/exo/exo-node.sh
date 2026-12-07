#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
#
# exo-node.sh - start one node of stock exo on this Mac, with its model traffic over rdma-anywhere's Thunderbolt
# cables (docs/exo-on-macs.md).
#
#   sh exo-node.sh run    [VAR=value ...]   in the foreground, from Terminal on the Mac
#   sh exo-node.sh start  [VAR=value ...]   as a job of the Mac's graphical session (launchd); also works from ssh
#   sh exo-node.sh stop | status
#
# Why a job of the graphical session: macOS's Local Network privacy asks the user, on the Mac's screen, before exo's
# Python may find its peers. A process started from ssh is never asked and stays blocked.
#
# exo is not changed. Stock exo finds the cables itself and names each port's RDMA device "rdma_enX"; three things
# come from this script, for the exo process only:
#   - JACCL (MLX's, as its wheel ships it) opens "librdma.dylib" by that name: a folder holding a link of that name
#     to rdma-anywhere's verbs library goes first on DYLD_LIBRARY_PATH;
#   - the library names each cable's device as exo names that cable's port: its default on macOS, so
#     RDMANY_DEVICE_NAMES is left unset unless DEVICE_NAMES gives it (an inherited setting is removed);
#   - exo uses RDMA only when `rdma_ctl status` says "enabled": a stand-in for that command (rdma_ctl beside this
#     script, NOT Apple's tool, and saying so in every answer) goes first on PATH. It says "enabled" only when
#     rdma-anywhere's library lists a device. STANDIN=0 leaves it out, for an exo that takes EXO_RDMA_AVAILABLE=1.
#
# Variables (given after the command, or in the environment; defaults in brackets):
#   MODE        kernel [default] or ring (ring needs the extension's trust ceiling at 2: docs/install-macos.md)
#   EXO_VENV    the Python environment where exo is installed from source [~/exo-rdmany/venv]
#   RDMANY_LIB  the verbs library [~/rdma-anywhere-build/tree/build/lib/libibverbs-rdma-anywhere.1.dylib]
#   API_PORT    exo's API port, the same on every node [52415]
#   WORK        where this script keeps its job file, log and links [~/exo-rdmany/run]
#   STANDIN     1 [default]: the rdma_ctl stand-in; 0: none, and EXO_RDMA_AVAILABLE=1 instead
#   DEVICE_NAMES  the library's RDMANY_DEVICE_NAMES [empty: not set, the library's default, each device named as
#               exo names its port, rdma_enX]; a map there names cables by their domains, which change at each restart
#               of a Mac: such a map holds until then (the default holds across restarts)
#
# Nothing is installed: the launchd job's property list lives in $WORK and is removed at stop.
set -eu

cmd=${1:-}
[ $# -gt 0 ] && shift
for kv in "$@"; do
	case "$kv" in
	*=*) export "$kv" ;;
	*) echo "exo-node.sh: not a VAR=value: $kv" >&2; exit 64 ;;
	esac
done

HERE=$(cd "$(dirname "$0")" && pwd)
EXO_VENV=${EXO_VENV:-$HOME/exo-rdmany/venv}
RDMANY_LIB=${RDMANY_LIB:-$HOME/rdma-anywhere-build/tree/build/lib/libibverbs-rdma-anywhere.1.dylib}
API_PORT=${API_PORT:-52415}
MODE=${MODE:-kernel}
WORK=${WORK:-$HOME/exo-rdmany/run}
STANDIN=${STANDIN:-1}
DEVICE_NAMES=${DEVICE_NAMES-}
LABEL=local.rdma-anywhere.exo-node
DOMAIN="gui/$(id -u)"
PLIST="$WORK/$LABEL.plist"
LOG="$WORK/exo-node.log"

die() { echo "exo-node.sh: $*" >&2; exit 1; }

checks() {
	case "$MODE" in kernel|ring) ;; *) die "MODE must be kernel or ring" ;; esac
	[ -x "$EXO_VENV/bin/exo" ] || die "no exo in $EXO_VENV (docs/exo-on-macs.md, step 1)"
	[ -f "$RDMANY_LIB" ] || die "no library at $RDMANY_LIB (docs/install-macos.md, section 6)"
	BIN=$(cd "$(dirname "$RDMANY_LIB")/../bin" && pwd) || die "no bin/ beside the library's folder"
	# more than one Thunderbolt path between Macs makes a broadcast loop through a bridge that holds their ports
	if ifconfig bridge0 2>/dev/null | grep -q 'member:'; then
		echo "exo-node.sh: warning: bridge0 holds ports; with more than one Thunderbolt path between Macs, take the" \
		     "Thunderbolt ports out of it first: sudo rdmany_tb_bridge free (docs/install-macos.md, section 7)" >&2
	fi
}

node_env() {
	mkdir -p "$WORK/lib" "$WORK/bin"
	ln -sfn "$RDMANY_LIB" "$WORK/lib/librdma.dylib"
	export DYLD_LIBRARY_PATH="$WORK/lib"
	if [ "$STANDIN" = 0 ]; then
		export EXO_RDMA_AVAILABLE=1
	else
		cp "$HERE/rdma_ctl" "$WORK/bin/rdma_ctl" && chmod +x "$WORK/bin/rdma_ctl"
		export PATH="$WORK/bin:$PATH" RDMANY_STANDIN_BIN="$BIN"
	fi
	# each cable's device named as exo names its port (rdma_enX, from the port's network interface): the library's
	# default; a setting inherited from the shell (position, say) would break exo's names, so it is removed
	if [ -n "$DEVICE_NAMES" ]; then export RDMANY_DEVICE_NAMES="$DEVICE_NAMES"; else unset RDMANY_DEVICE_NAMES; fi
	export RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10    # the same wire hop at every end
	export RDMANY_LANES=-                         # one lane per cable
	export RDMANY_ON_LINK_LOSS=abort
	if [ "$MODE" = ring ]; then export RDMANY_TB_MODE=ring; else unset RDMANY_TB_MODE; fi
}

case "$cmd" in
run)
	checks; node_env
	names=${DEVICE_NAMES:-"the library's default"}     # an apostrophe inside "${...}" stops bash outside POSIX mode
	echo "exo-node.sh: mode $MODE, device names $names, API port $API_PORT"
	[ "$STANDIN" = 0 ] || echo "exo-node.sh: rdma_ctl is rdma-anywhere's stand-in for this process: $(rdma_ctl status)"
	exec "$EXO_VENV/bin/exo" --api-port "$API_PORT"
	;;
start)
	checks
	launchctl print "$DOMAIN/$LABEL" >/dev/null 2>&1 && die "a node is already running (sh exo-node.sh stop)"
	mkdir -p "$WORK"
	cat > "$PLIST" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>$LABEL</string>
  <key>ProgramArguments</key><array>
    <string>/bin/sh</string><string>$HERE/exo-node.sh</string><string>run</string>
  </array>
  <key>EnvironmentVariables</key><dict>
    <key>HOME</key><string>$HOME</string>
    <key>PATH</key><string>/usr/bin:/bin:/usr/sbin:/sbin</string>
    <key>MODE</key><string>$MODE</string>
    <key>EXO_VENV</key><string>$EXO_VENV</string>
    <key>RDMANY_LIB</key><string>$RDMANY_LIB</string>
    <key>API_PORT</key><string>$API_PORT</string>
    <key>WORK</key><string>$WORK</string>
    <key>STANDIN</key><string>$STANDIN</string>
    <key>DEVICE_NAMES</key><string>$DEVICE_NAMES</string>
  </dict>
  <key>StandardOutPath</key><string>$LOG</string>
  <key>StandardErrorPath</key><string>$LOG</string>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><false/>
  <key>ProcessType</key><string>Interactive</string>
</dict></plist>
EOF
	launchctl bootstrap "$DOMAIN" "$PLIST"
	echo "exo-node.sh: started in the graphical session; log: $LOG"
	;;
stop)
	# delete exo's instance first (docs/exo-on-macs.md, step 5)
	if launchctl print "$DOMAIN/$LABEL" >/dev/null 2>&1; then
		launchctl bootout "$DOMAIN/$LABEL" || true
	fi
	rm -f "$PLIST"
	echo "exo-node.sh: stopped"
	;;
status)
	if launchctl print "$DOMAIN/$LABEL" >/dev/null 2>&1; then echo "running (launchd job)"; else echo "no launchd job"; fi
	;;
*)
	sed -n '7,10p' "$0" >&2
	exit 64
	;;
esac
