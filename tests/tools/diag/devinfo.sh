#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
# run.sh <rdmany_devinfo> [fake|live|all]
#
# Checks of rdmany_devinfo (tools/diag/rdmany_devinfo.c), with no privilege:
#   fake  the degraded cases on made-up trees that stand for a system (RDMANY_TEST_DEVINFO_ROOT, with -n: nothing is
#         opened): no module, no device, no peer, a stuck controller, a stalled lane, a lane lost with frames pending,
#         a reset mark, another module interface, a node this user cannot open, an attribute that needs root, the
#         system's libibverbs with and without the provider installed, odd owner and host names; runs anywhere
#   live  the module's software cable (rdmanys0, rdmanys1 by default; SCEN_CABLE_DEVS=<end 1>,<end 2>): the text, JSON
#         and quiet forms, -n, an unknown name, a low locked-memory limit, RDMAV_DRIVERS, and that a run changes
#         nothing of the cable (its lanes, their posted counts); and, read-only, the routers rdmany0 and rdmany1 if
#         they are there. Claims nothing: no booking needed
# Each check prints "ok: ..." or "FAIL: ..."; the last line gives the count, checked against the expected one so that
# a check skipped by mistake fails the run. Needs python3 for the JSON.
set -u
T=${1:?the rdmany_devinfo program}; MODE=${2:-all}
T=$(cd "$(dirname "$T")" && pwd)/$(basename "$T")
PY="python3 -I"
n=0; bad=0
ok() { n=$((n + 1)); echo "ok: $*"; }
fail() { n=$((n + 1)); bad=$((bad + 1)); echo "FAIL: $*"; }
check() { local what=$1; shift; if "$@"; then ok "$what"; else fail "$what"; fi; }
# jq-like: jget <file> <python expression over d>
jget() { $PY -c 'import json,sys; d=json.load(open(sys.argv[1])); print(eval(sys.argv[2]))' "$1" "$2" 2>&1; }
jis() { [ "$(jget "$1" "$2")" = "$3" ]; }
W=$(mktemp -d /tmp/devinfo-test.XXXXXX)
trap 'chmod -R u+rwx "$W" 2>/dev/null; rm -rf "$W"' EXIT

# ---- made-up trees -----------------------------------------------------------------------------------------

# fake_base <root>: the module and the RDMA core's directories, nothing else
fake_base() {
	local r=$1
	mkdir -p "$r/sys/module/rdmany_tb/parameters" "$r/sys/class/infiniband" "$r/sys/class/infiniband_verbs" \
		"$r/sys/bus/thunderbolt/devices" "$r/sys/bus/pci" "$r/dev/infiniband"
	echo 0.2.0 > "$r/sys/module/rdmany_tb/version"
	echo 0123456789ABCDEF0123456 > "$r/sys/module/rdmany_tb/srcversion"
	echo 1 > "$r/sys/module/rdmany_tb/parameters/tb"
	echo 0 > "$r/sys/module/rdmany_tb/parameters/soft"
	echo 0 > "$r/sys/module/rdmany_tb/parameters/trust_max"
	echo 1024 > "$r/sys/module/rdmany_tb/parameters/reg_max_mb"
}

# fake_dev <root> <name> <index> <pci or "soft"> <position line> [lanes text] [stall text]
# Made-up identities only: domains 11111111-... (this host) and 22222222-... (the peer).
fake_dev() {
	local r=$1 name=$2 i=$3 pci=$4 pos=$5 lanes=${6:-} stall=${7:-}
	local base dev
	if [ "$pci" = soft ]; then
		base=$r/sys/devices/rdmany_tb.100$i
		mkdir -p "$base/infiniband/$name"
		dev=$base/infiniband/$name
		ln -s "../../devices/rdmany_tb.100$i/infiniband/$name" "$r/sys/class/infiniband/$name"
		echo plugged > "$dev/soft_cable"
	else
		mkdir -p "$r/sys/devices/pci0000:00/$pci/power" "$r/sys/devices/pci0000:00/$pci/rdmany_tb.$i/infiniband/$name"
		ln -s ../../../bus/pci "$r/sys/devices/pci0000:00/$pci/subsystem"
		echo 0x1022 > "$r/sys/devices/pci0000:00/$pci/vendor"
		echo 0x158d > "$r/sys/devices/pci0000:00/$pci/device"
		echo active > "$r/sys/devices/pci0000:00/$pci/power/runtime_status"
		echo auto > "$r/sys/devices/pci0000:00/$pci/power/control"
		base=$r/sys/devices/pci0000:00/$pci/rdmany_tb.$i
		dev=$base/infiniband/$name
		ln -s "../../devices/pci0000:00/$pci/rdmany_tb.$i/infiniband/$name" "$r/sys/class/infiniband/$name"
	fi
	echo rdmany:tb > "$base/modalias"
	ln -s ../.. "$dev/device"
	mkdir -p "$dev/ports/1/gids"
	echo "4: ACTIVE" > "$dev/ports/1/state"
	echo "5: LinkUp" > "$dev/ports/1/phys_state"
	echo Ethernet > "$dev/ports/1/link_layer"
	echo fe80:0000:0000:0000:1a2b:3c4d:5e6f:7081 > "$dev/ports/1/gids/0"
	echo 0000:0000:0000:0000:0000:ffff:c000:020a > "$dev/ports/1/gids/1"
	echo 0000:0000:0000:0000:0000:0000:0000:0000 > "$dev/ports/1/gids/2"
	echo 0000:0000:0000:0000:0000:0000:0000:0000 > "$dev/ports/1/gids/3"
	echo "1a2b:3c4d:5e6f:708$i" > "$dev/node_guid"
	echo "1a2b:3c4d:5e6f:7081" > "$dev/sys_image_guid"
	echo 0.2.0 > "$dev/fw_ver"
	echo "$pos" > "$dev/position"
	if [ -n "$lanes" ]; then printf '%s\n' "$lanes" > "$dev/lanes"; else : > "$dev/lanes"; fi
	if [ -n "$stall" ]; then printf '%s\n' "$stall" > "$dev/stall"; else echo none > "$dev/stall"; fi
	echo none > "$dev/peer_keeps_rx"
	echo "lanes 1 lanes_above_4g 0 regions_above_4g 0" > "$dev/dma"
	echo 0 > "$dev/trust_max"; echo 1 > "$dev/keep_paths"; echo 1 > "$dev/restart_tx"; echo 1 > "$dev/keep_one"
	echo 1 > "$dev/lanes_max"
	echo "2 state idle mark 0 since_reset_ms none" > "$dev/auto_reset"
	mkdir -p "$r/sys/class/infiniband_verbs/uverbs$i"
	echo "$name" > "$r/sys/class/infiniband_verbs/uverbs$i/ibdev"
	echo 2 > "$r/sys/class/infiniband_verbs/uverbs$i/abi_version"
	: > "$r/dev/infiniband/uverbs$i"
	chmod 666 "$r/dev/infiniband/uverbs$i"
	if [ "$pci" != soft ]; then
		mkdir -p "$r/sys/bus/thunderbolt/devices/$i-0" "$r/sys/bus/thunderbolt/devices/$i-2"
		echo 11111111-1111-1111-1111-11111111111$i > "$r/sys/bus/thunderbolt/devices/$i-0/unique_id"
		echo 4 > "$r/sys/bus/thunderbolt/devices/$i-0/generation"
		local x=$r/sys/bus/thunderbolt/devices/$i-2
		echo 22222222-2222-2222-2222-22222222222$i > "$x/unique_id"
		printf 'example-host\n' > "$x/device_name"
		echo "Example Vendor" > "$x/vendor_name"
		echo 0x1234 > "$x/vendor"; echo 0x1 > "$x/device"
		echo "20.0 Gb/s" > "$x/tx_speed"; echo "20.0 Gb/s" > "$x/rx_speed"
		echo 2 > "$x/tx_lanes"; echo 2 > "$x/rx_lanes"
	fi
}

POS0="0000:c4:00.5/2 present 1 keep_paths 1 send_first 0 local 11111111-1111-1111-1111-111111111110 peer 22222222-2222-2222-2222-222222222220 drop_pending 0 lost_dropped 0 revive 1 controller ok"

# run_fake <name> <root> <args...>: the tool's JSON for that tree in $W/<name>.json, its status in $W/<name>.rc
run_fake() {
	local name=$1 root=$2; shift 2
	RDMANY_TEST_DEVINFO_ROOT=$root RDMAV_DRIVERS= "$T" -n --json "$@" > "$W/$name.json" 2> "$W/$name.err"
	echo $? > "$W/$name.rc"
}
rc() { cat "$W/$1.rc"; }
has_code() { [ "$(jget "$W/$1.json" "[p['code'] for x in d['devices'] for p in x['problems']] + [w['code'] for w in d['environment']['warnings']]" | grep -c "'$2'")" -ge 1 ]; }
# This process's own limits count (a locked-memory limit below 1 GiB is a warning of class 1): a status expected
# below that is raised to it.
ENVBASE=0
[ "$(ulimit -l)" != unlimited ] && [ "$(ulimit -l)" -lt 1048576 ] && [ "$(id -u)" != 0 ] && ENVBASE=1
want() { [ "$2" -lt "$ENVBASE" ] && echo "$ENVBASE" || echo "$2"; }
# st_code <name> <status> <code>: that exit status (raised to the environment's), and that code among the JSON's
st_code() { [ "$(rc "$1")" = "$(want "$1" "$2")" ] && has_code "$1" "$3"; }

fake() {
	local r

	# no module at all
	r=$W/nomod; mkdir -p "$r/sys/class"
	run_fake nomod "$r"
	check "fake: no module: status 5" [ "$(rc nomod)" = 5 ]
	check "fake: no module: warning no-module" has_code nomod no-module
	check "fake: no module: JSON status matches the exit" jis "$W/nomod.json" "d['status']['code']" 5
	check "fake: no module: no device listed" jis "$W/nomod.json" "len(d['devices'])" 0

	# the module, no device
	r=$W/nodev; fake_base "$r"
	run_fake nodev "$r"
	check "fake: no device: status 5, no-device" st_code nodev 5 no-device

	# a healthy device: class 0 for the device itself
	r=$W/good; fake_base "$r"; fake_dev "$r" rdmany0 0 0000:c4:00.5 "$POS0" \
		"lane 1 hops 10/10 rings 1/1 size 256 state parked tx_pending 0 sunk 3 orphans 0 owner none" \
		"lane 1 state ok state_ms 0 pending 0 stalls 0 last_stall_ms 0 e2e 3 tx_posted 10 rx_posted 12"
	run_fake good "$r"
	check "fake: healthy device: its class is healthy" jis "$W/good.json" "d['devices'][0]['class']" healthy
	check "fake: healthy device: kept lane parsed" jis "$W/good.json" "(d['devices'][0]['lanes'][0]['state'], d['devices'][0]['lanes'][0]['owner'])" "('parked', None)"
	check "fake: healthy device: controller AMD from the PCI function" jis "$W/good.json" "d['devices'][0]['cable']['controller']['vendor']" 4130
	check "fake: healthy device: peer link from the XDomain" jis "$W/good.json" "(d['devices'][0]['cable']['peer']['tx_lanes'], d['devices'][0]['cable']['peer']['tx_speed'])" "(2, '20.0 Gb/s')"
	check "fake: healthy device: no host name without -v" jis "$W/good.json" "d['devices'][0]['cable']['peer']['host_name']" None
	check "fake: healthy device: designated address" jis "$W/good.json" "[g['designated'] for g in d['devices'][0]['verbs']['gids']]" "[None, '192.0.2.10']"
	check "fake: healthy device: module interface 2, compatible" jis "$W/good.json" "(d['versions']['module']['interface'], d['versions']['module']['compatible'])" "(2, True)"
	run_fake goodv "$r" -v
	check "fake: -v: the host name" jis "$W/goodv.json" "d['devices'][0]['cable']['peer']['host_name']" example-host
	RDMANY_TEST_DEVINFO_ROOT=$r "$T" -n rdmany0 > "$W/good.txt" 2>&1
	check "fake: text: no host name without -v" bash -c "! grep -q example-host '$W/good.txt'"
	RDMANY_TEST_DEVINFO_ROOT=$r "$T" -n -v rdmany0 > "$W/goodv.txt" 2>&1
	check "fake: text -v: the host name, the AMD reason for lanes max" bash -c "grep -q 'peer host example-host' '$W/goodv.txt' && grep -q 'one ring pair per cable on AMD' '$W/goodv.txt'"

	# 64-bit DMA addresses: a note, the device stays healthy
	echo "lanes 1 lanes_above_4g 1 regions_above_4g 0" > "$r/sys/class/infiniband/rdmany0/dma"
	run_fake dma64 "$r"
	check "fake: 64-bit DMA: a note, the device healthy" jis "$W/dma64.json" "([(p['code'], p['class']) for p in d['devices'][0]['problems']], d['devices'][0]['status'])" "([('dma64', 'note')], 'ok')"

	# no peer
	r=$W/nopeer; fake_base "$r"; fake_dev "$r" rdmany0 0 0000:c4:00.5 "${POS0/present 1/present 0}"
	run_fake nopeer "$r"
	check "fake: no peer: status 2, no-peer" st_code nopeer 2 no-peer
	check "fake: no peer: port state from sysfs" jis "$W/nopeer.json" "d['devices'][0]['verbs']['port']['state']" ACTIVE

	# a stuck controller beside a missing peer: the controller (3) wins
	r=$W/stuck; fake_base "$r"; fake_dev "$r" rdmany0 0 0000:c4:00.5 "${POS0/controller ok/controller stuck}"
	fake_dev "$r" rdmany1 1 0000:c4:00.6 "${POS0/present 1/present 0}"
	run_fake stuck "$r"
	check "fake: stuck and no peer: status 3 (the most severe)" st_code stuck 3 no-peer
	check "fake: stuck: device word stuck" jis "$W/stuck.json" "d['devices'][0]['status']" stuck

	# a stalled lane (a wedged ring)
	r=$W/stall; fake_base "$r"; fake_dev "$r" rdmany0 0 0000:c4:00.5 "$POS0" \
		"lane 3 hops 10/10 rings 1/1 size 256 state heard tx_pending 5 sunk 0 orphans 0 owner app[77] level 0" \
		"lane 3 state stalled state_ms 4100 pending 5 stalls 1 last_stall_ms 0 e2e 3 tx_posted 40 rx_posted 40"
	run_fake stall "$r"
	check "fake: stalled lane: status 3, stalled" st_code stall 3 stalled
	check "fake: stalled lane: owner and transmit state" jis "$W/stall.json" "(d['devices'][0]['lanes'][0]['owner']['pid'], d['devices'][0]['lanes'][0]['transmit'])" "(77, 'stalled')"

	# a lane lost with frames pending
	r=$W/lost; fake_base "$r"; fake_dev "$r" rdmany0 0 0000:c4:00.5 "$POS0" \
		"lane 2 hops 11/11 rings 2/2 size 256 state parked (peer lost) tx_pending 2 sunk 0 orphans 0 owner none lost peer_gone_ms 1500 teardown never"
	run_fake lost "$r"
	check "fake: lost lane with frames pending: status 3, lost-lane" st_code lost 3 lost-lane
	check "fake: lost lane: detail kept" jis "$W/lost.json" "d['devices'][0]['lanes'][0]['lost_detail']" "peer_gone_ms 1500 teardown never"

	# a reset mark
	r=$W/mark; fake_base "$r"; fake_dev "$r" rdmany0 0 0000:c4:00.5 "$POS0"
	echo "2 state idle mark 1 since_reset_ms 5000" > "$r/sys/class/infiniband/rdmany0/auto_reset"
	run_fake mark "$r"
	check "fake: reset mark: status 3, reset-mark" st_code mark 3 reset-mark
	check "fake: reset mark: since_reset_ms read" jis "$W/mark.json" "d['devices'][0]['cable']['auto_reset']['since_reset_ms']" 5000

	# another module interface
	r=$W/abi; fake_base "$r"; fake_dev "$r" rdmany0 0 0000:c4:00.5 "$POS0"
	echo 1 > "$r/sys/class/infiniband_verbs/uverbs0/abi_version"
	run_fake abi "$r"
	check "fake: module interface 1: status 4, interface" st_code abi 4 interface
	check "fake: module interface 1: not compatible" jis "$W/abi.json" "d['versions']['module']['compatible']" False

	# a node this user cannot open (root ignores the mode: skipped as root)
	r=$W/node; fake_base "$r"; fake_dev "$r" rdmany0 0 0000:c4:00.5 "$POS0"
	chmod 600 "$r/dev/infiniband/uverbs0"; chmod 000 "$r/dev/infiniband/uverbs0"
	run_fake node "$r"
	if [ "$(id -u)" != 0 ]; then
		check "fake: node not open to this user: status 4, no-access" st_code node 4 no-access
	else
		ok "fake: node not open to this user: skipped as root"
	fi

	# an attribute that needs root: shown so, nothing fails
	r=$W/root; fake_base "$r"; fake_dev "$r" rdmany0 0 0000:c4:00.5 "$POS0"
	chmod 000 "$r/sys/class/infiniband/rdmany0/lanes"
	RDMANY_TEST_DEVINFO_ROOT=$r "$T" -n rdmany0 > "$W/root.txt" 2>&1
	if [ "$(id -u)" != 0 ]; then
		check "fake: an unreadable attribute says needs root" grep -q 'lanes      not read: needs root' "$W/root.txt"
	else
		ok "fake: an unreadable attribute: skipped as root"
	fi

	# an owner whose command holds spaces and brackets, a host name with a control character
	r=$W/odd; fake_base "$r"; fake_dev "$r" rdmany0 0 0000:c4:00.5 "$POS0" \
		"lane 1 hops 10/10 rings 1/1 size 256 state heard tx_pending 0 sunk 0 orphans 0 owner my [odd] app[4242] level 1"
	printf 'bad\033name\n' > "$r/sys/bus/thunderbolt/devices/0-2/device_name"
	run_fake odd "$r" -v
	check "fake: odd owner name parsed" jis "$W/odd.json" "(d['devices'][0]['lanes'][0]['owner']['command'], d['devices'][0]['lanes'][0]['owner']['pid'], d['devices'][0]['lanes'][0]['owner']['trust'])" "('my [odd] app', 4242, 1)"
	check "fake: control character escaped in JSON" jis "$W/odd.json" "d['devices'][0]['cable']['peer']['host_name']" "$(printf 'bad\033name')"
	RDMANY_TEST_DEVINFO_ROOT=$r "$T" -n -v rdmany0 > "$W/odd.txt" 2>&1
	check "fake: control character cleaned in text" bash -c "grep -q 'peer host bad?name' '$W/odd.txt'"

	# the system's libibverbs: absent, present without the provider, installed, installed but missing
	r=$W/sys; fake_base "$r"; fake_dev "$r" rdmany0 0 0000:c4:00.5 "$POS0"
	run_fake sys0 "$r"
	check "fake: no system libibverbs: a note only, status 0" st_code sys0 0 no-system-libibverbs
	L=$r/usr/lib/x86_64-linux-gnu; mkdir -p "$L/libibverbs" "$r/etc/libibverbs.d"
	: > "$L/libibverbs.so.1.15.61.0"; ln -s libibverbs.so.1.15.61.0 "$L/libibverbs.so.1"
	: > "$L/libibverbs/libmlx5-rdmav59.so"; : > "$L/libibverbs/librxe-rdmav59.so"
	run_fake sys1 "$r"
	check "fake: system libibverbs without the provider: status 1, provider-not-found" st_code sys1 1 provider-not-found
	check "fake: system libibverbs version and generation" jis "$W/sys1.json" "(d['versions']['system_libibverbs']['version'], d['versions']['system_libibverbs']['generation'])" "('61.0', 59)"
	echo "driver rdmany" > "$r/etc/libibverbs.d/rdmany.driver"
	run_fake sys2 "$r"
	check "fake: driver file, plug-in missing: provider-missing" has_code sys2 provider-missing
	: > "$L/libibverbs/librdmany-rdmav59.so"
	run_fake sys3 "$r"
	check "fake: provider installed: no warning about it, status 0" bash -c "[ $(rc sys3) = $(want sys3 0) ] && ! grep -q provider- '$W/sys3.json'"
	check "fake: provider installed: said so" jis "$W/sys3.json" "d['versions']['system_libibverbs']['provider_loaded']" installed
}

# ---- the software cable, read-only --------------------------------------------------------------------------

live() {
	local devs=${SCEN_CABLE_DEVS:-rdmanys0,rdmanys1} a b before after
	a=${devs%,*}; b=${devs#*,}
	if [ ! -e "/sys/class/infiniband/$a" ] || [ ! -e "/sys/class/infiniband/$b" ]; then
		fail "live: no software cable ($a, $b): load the module with soft=1"
		return
	fi
	snap() { for d in "$a" "$b"; do cat "/sys/class/infiniband/$d/lanes" "/sys/class/infiniband/$d/stall" \
		"/sys/class/infiniband/$d/dma" 2>&1; done | sed 's/state_ms [0-9]*//'; }
	before=$(snap)
	"$T" "$a" "$b" > "$W/live.txt" 2>&1; local rct=$?
	"$T" --json "$a" "$b" > "$W/live.json" 2>&1; echo $? > "$W/live.rc"
	"$T" -q "$a" "$b"; local rcq=$?
	"$T" -n --json "$a" "$b" > "$W/liven.json" 2>&1
	after=$(snap)
	check "live: text: both ends listed" bash -c "grep -q '^$a ' '$W/live.txt' && grep -q '^$b ' '$W/live.txt'"
	check "live: text, JSON and quiet give one status ($rct)" bash -c "[ $rct = $(rc live) ] && [ $rct = $rcq ]"
	check "live: status 0 or 1 (environment only)" bash -c "[ $rct -le 1 ]"
	check "live: JSON keys" jis "$W/live.json" "sorted(d.keys())" "['devices', 'environment', 'release', 'status', 'system', 'tool', 'versions']"
	check "live: JSON device keys" jis "$W/live.json" "sorted(d['devices'][0].keys())" "['cable', 'class', 'dma', 'lanes', 'name', 'node', 'policy', 'problems', 'status', 'verbs']"
	check "live: opened, ACTIVE, MTU 4096" jis "$W/live.json" "[(x['verbs']['opened'], x['verbs']['port']['state'], x['verbs']['port']['active_mtu']) for x in d['devices']]" "[(True, 'ACTIVE', 4096), (True, 'ACTIVE', 4096)]"
	check "live: limits read (queue pairs, regions, SGE)" jis "$W/live.json" "all(x['verbs']['limits']['max_qp'] > 0 and x['verbs']['limits']['max_mr'] > 0 and x['verbs']['limits']['max_sge'] > 0 for x in d['devices'])" True
	check "live: the two ends' domains face each other" jis "$W/live.json" "d['devices'][0]['cable']['local_domain'] == d['devices'][1]['cable']['peer_domain'] and d['devices'][1]['cable']['local_domain'] == d['devices'][0]['cable']['peer_domain']" True
	check "live: software cable, present" jis "$W/live.json" "[(x['cable']['kind'], x['cable']['present']) for x in d['devices']]" "[('software', True), ('software', True)]"
	check "live: provider and module work together" jis "$W/live.json" "d['versions']['module']['compatible']" True
	check "live: -n opens nothing" jis "$W/liven.json" "[x['verbs']['opened'] for x in d['devices']]" "[False, False]"
	check "live: the cable unchanged by the runs (lanes, posted counts, dma)" [ "$before" = "$after" ]
	"$T" no_such_device > /dev/null 2>&1
	check "live: an unknown name: status 5" [ $? = 5 ]
	(ulimit -l 1024; "$T" --json "$a" > "$W/lowml.json" 2>&1)
	check "live: a low locked-memory limit: warning with the limits.d line" jis "$W/lowml.json" "[w['fix'] for w in d['environment']['warnings'] if w['code'] == 'memlock'][0].count('memlock unlimited')" 1
	if [ -e "$(dirname "$T")/librdmany-rdmav59.so" ] && [ -e /usr/lib/x86_64-linux-gnu/libibverbs.so.1 ]; then
		RDMAV_DRIVERS=$(dirname "$T")/librdmany "$T" --json -n "$a" > "$W/rdmav.json" 2>&1
		check "live: RDMAV_DRIVERS naming the plug-in: the system loads the provider" jis "$W/rdmav.json" "d['versions']['system_libibverbs']['provider_loaded']" RDMAV_DRIVERS
	else
		ok "live: RDMAV_DRIVERS: skipped (no plug-in beside the tool, or no system libibverbs)"
	fi
	RDMAV_DRIVERS=/nonexistent/librdmany "$T" --json -n "$a" > "$W/rdmavx.json" 2>&1
	if [ -e /usr/lib/x86_64-linux-gnu/libibverbs.so.1 ]; then
		check "live: RDMAV_DRIVERS naming a missing plug-in: provider-missing" has_code rdmavx provider-missing
	else
		ok "live: RDMAV_DRIVERS missing: skipped (no system libibverbs)"
	fi
	"$T" --help > "$W/help.txt"; local rch=$?
	check "live: --help: status 0, says which status wins" bash -c "[ $rch = 0 ] && grep -q 'most severe' '$W/help.txt'"
	"$T" --no-such-option > /dev/null 2>&1
	check "live: a bad option: status 64" [ $? = 64 ]
	# the routers, read-only (reading their attributes is harmless; nothing else is done to them)
	for r in rdmany0 rdmany1; do
		if [ -e "/sys/class/infiniband/$r" ]; then
			"$T" --json "$r" > "$W/$r.json" 2>&1
			check "live: router $r read: JSON parses, no host name without -v" jis "$W/$r.json" "(d['devices'][0]['name'], d['devices'][0]['cable']['peer']['host_name'])" "('$r', None)"
		else
			ok "live: router $r: absent, skipped"
		fi
	done
}

case $MODE in
fake) fake; expect=39 ;;
live) live; expect=20 ;;
all) fake; live; expect=59 ;;
*) echo "run.sh: mode fake, live or all"; exit 2 ;;
esac
echo "devinfo $MODE: $n checks, $bad failures (expected $expect checks)"
[ "$bad" = 0 ] && [ "$n" = "$expect" ]
