#!/bin/sh
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run.sh [<device-names.sh>]
#
# Checks of the Mac tool device-names.sh on captured outputs, on any system (no Mac, no system_profiler, ioreg or
# networksetup: the tool's --from). The captures in captures/, sanitized (every domain UUID, switch UID, service UUID
# and Ethernet address replaced by a made-up value of the same shape; the two ends of a cable still match):
#
#   mini-1-two-cables, mini-2-two-cables  two Mac minis (macOS 26.3), each with two cables to the other; the first
#                                         with the I/O Registry's local nodes (ioreg.xml) and networksetup's
#                                         ports, the second with networksetup's only
#   mbp-three-routers                     a MacBook Pro (macOS 26.4), three routers: one cable to a Linux host, a
#                                         loop cable between two of its own ports; networksetup's ports only
#   broken-no-receptacle-id               mini-1-two-cables with one field removed (receptacle_id_key)
#
# Checked: the exact output of the three (expected.txt beside each), and of the first from the registry alone and
# from networksetup alone; a made-up capture for what the captured Macs do not show (an empty port, a dock, far hosts
# that do and do not say they are Macs, UID-made domains, keys in another order, the JSON on one line, escapes);
# for the broken capture and for each other way an output can be wrong that the tool checks (each made here from a
# good capture), a status of 1, nothing on standard output and the missing or wrong thing named; that no switch
# UID, Ethernet address, service UUID, far host's name or hidden domain of the captures is printed; the live mode,
# with stand-ins for the three commands first in PATH that answer only to the arguments the tool must give (ioreg's
# depth among them), and with networksetup failing or absent (a note, the table all the same); the options and
# the help. Each under every pair of a shell (sh, bash, busybox sh) and an awk (awk, gawk, mawk, original-awk,
# busybox awk) found here; a shell that runs its own awk whatever PATH says (busybox sh) is paired once, with it.
# Then, once, that the two minis' captures face each other and that the tool writes nothing. With timeout(1) at
# hand, every run of the tool is bounded (60 s).
#
# Prints "FAIL: ..." for each failed check and one line per pair; the last line gives the count. Status 0 when
# every check passed and each pair ran all of its checks.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
TOOL_FROM_HERE=../../../../tools/macos/device-names.sh	# the tool, from this folder: the line that follows a move
TOOL=${1:-$HERE/$TOOL_FROM_HERE}
[ -f "$TOOL" ] || { echo "run.sh: $TOOL: no such file"; exit 2; }
TOOL=$(cd "$(dirname "$TOOL")" && pwd)/$(basename "$TOOL")
CAP=$HERE/captures
SPC="system_profiler SPThunderboltDataType -json"
IOC="ioreg -a -l -r -d 6 -c IOThunderboltLocalNode"
NSC="networksetup -listallhardwareports"
PER_PAIR=86			# the checks of one shell and awk pair
W=$(mktemp -d "${TMPDIR:-/tmp}/devnames-test.XXXXXX") || exit 2
trap 'rm -rf "$W"' EXIT
trap 'exit 130' INT TERM
TO=""
command -v timeout > /dev/null 2>&1 && TO="timeout 60"

n=0; bad=0; pn=0
ok() { n=$((n + 1)); pn=$((pn + 1)); }
fail() { n=$((n + 1)); pn=$((pn + 1)); bad=$((bad + 1)); echo "FAIL: $*"; }

# run <dir or "-"> [args...]: the tool under $SH with the awk of $SHIM; $W/rc, $W/out, $W/err
run() {
	_d=$1; shift
	if [ "$_d" = - ]; then
		PATH=$SHIM:$PATH $TO $SH "$TOOL" "$@" > "$W/out" 2> "$W/err"
	else
		PATH=$SHIM:$PATH $TO $SH "$TOOL" --from "$_d" "$@" > "$W/out" 2> "$W/err"
	fi
	echo $? > "$W/rc"
	cat "$W/out" "$W/err" >> "$W/printed"
}
rc() { cat "$W/rc"; }
# refused <what> <dir> <text>...: status 1, nothing on standard output, each text on standard error
refused() {
	_what=$1; run "$2"; shift 2
	if [ "$(rc)" != 1 ]; then fail "$PAIR: $_what: status $(rc), 1 expected"; return; fi
	if [ -s "$W/out" ]; then fail "$PAIR: $_what: something printed on standard output"; return; fi
	for _t in "$@"; do
		grep -qF -- "$_t" "$W/err" || { fail "$PAIR: $_what: standard error does not name \"$_t\": $(cat "$W/err")"; return; }
	done
	ok
}
# same <what> <dir> <expected file>: status 0, nothing on standard error, standard output as expected
same() {
	run "$2"
	if [ "$(rc)" != 0 ]; then fail "$PAIR: $1: status $(rc): $(cat "$W/err")"; return; fi
	if [ -s "$W/err" ]; then fail "$PAIR: $1: standard error not empty: $(cat "$W/err")"; return; fi
	if ! cmp -s "$W/out" "$3"; then
		fail "$PAIR: $1: output differs from $3:"
		diff "$3" "$W/out" | sed 's/^/    /'
		return
	fi
	ok
}
# cap <name> <sp.json source> <ioreg.xml source> <networksetup.txt source>: a capture folder ("-": no such file)
cap() {
	mkdir -p "$W/v/$1"
	[ "$2" = - ] || cp "$2" "$W/v/$1/sp.json"
	[ "$3" = - ] || cp "$3" "$W/v/$1/ioreg.xml"
	[ "$4" = - ] || cp "$4" "$W/v/$1/networksetup.txt"
}
V=$W/v
mkdir -p "$V" "$W/s"
S=$W/s

# ---- captures made from mini-1-two-cables, one thing wrong in each
M=$CAP/mini-1-two-cables
MSP=$M/sp.json; MIO=$M/ioreg.xml; MNS=$M/networksetup.txt
# first <regex> <command> <file>: the file with that awk command applied to the first line that matches
first() { awk -v re="$1" "!done && \$0 ~ re { done = 1; $2 } { print }" "$3"; }
cap io-only "$MSP" "$MIO" -
cap ns-only "$MSP" - "$MNS"
cap no-interfaces "$MSP" - -
cap no-sp - "$MIO" "$MNS"
# system_profiler
sed -n '1,40p' "$MSP" > "$S/sp-cut"; cap sp-cut "$S/sp-cut" "$MIO" -
sed 's/"route_string_key" : "0"/"route_string_key" "0"/' "$MSP" > "$S/sp-nocolon"; cap sp-nocolon "$S/sp-nocolon" "$MIO" -
{ cat "$MSP"; printf '\n{}\n'; } > "$S/sp-after"; cap sp-after "$S/sp-after" "$MIO" -
first '"vendor_name_key" : "Apple Inc."$' '$0 = $0 ","' "$MSP" > "$S/sp-comma-obj"; cap sp-comma-obj "$S/sp-comma-obj" "$MIO" -
first '^        }$' '$0 = $0 ","' "$MSP" > "$S/sp-comma-arr"; cap sp-comma-arr "$S/sp-comma-arr" "$MIO" -
first '^      "domain_uuid_key"' 'print' "$MSP" > "$S/sp-dupkey"; cap sp-dupkey "$S/sp-dupkey" "$MIO" -
first '^      "route_string_key"' 'print "      \"receptacle_1_tag.receptacle_id_key\" : \"9\","' "$MSP" > "$S/sp-dotkey"
cap sp-dotkey "$S/sp-dotkey" "$MIO" -
grep -v '^      "domain_uuid_key"' "$MSP" > "$S/sp-no-domain"; cap sp-no-domain "$S/sp-no-domain" "$MIO" -
sed 's/"route_string_key" : "0",/"receptacle_2_tag" : { "receptacle_id_key" : "9" }, "route_string_key" : "0",/' \
	"$MSP" > "$S/sp-intel"; cap sp-intel "$S/sp-intel" "$MIO" -
printf '{\n  "SPThunderboltDataType" : [ ]\n}\n' > "$S/sp-no-router"; cap sp-no-router "$S/sp-no-router" "$MIO" -
printf '{\n  "Other" : [ ]\n}\n' > "$S/sp-no-list"; cap sp-no-list "$S/sp-no-list" "$MIO" -
sed 's/"SPThunderboltDataType" :/"SPThunderboltDataType" "x" :/' "$MSP" > "$S/sp-value"; cap sp-value "$S/sp-value" "$MIO" -
first '^      ],$' '$0 = "      } ],"' "$MSP" > "$S/sp-close"; cap sp-close "$S/sp-close" "$MIO" -
first '"_name" : "thunderboltusb4_bus_1",' 'print "      \"_name\" : \"thunderbolt"; $0 = "      \"usb4_bus_1\","' \
	"$MSP" > "$S/sp-unterminated"; cap sp-unterminated "$S/sp-unterminated" "$MIO" -
sed 's/"route_string_key" : "0",/"route_string_key" : : "0",/' "$MSP" > "$S/sp-colons"; cap sp-colons "$S/sp-colons" "$MIO" -
sed 's/"route_string_key" : "0",/"route_string_key" : "0",,/' "$MSP" > "$S/sp-commas"; cap sp-commas "$S/sp-commas" "$MIO" -
sed 's/"route_string_key" : "0",/"route_string_key" : "0" @,/' "$MSP" > "$S/sp-char"; cap sp-char "$S/sp-char" "$MIO" -
{ printf '\036ns\n'; cat "$MSP"; } > "$S/sp-marker"; cap sp-marker "$S/sp-marker" "$MIO" -
: > "$S/empty"; cap sp-empty "$S/empty" "$MIO" -
# the registry
sed -n '1,200p' "$MIO" > "$S/io-cut"; cap io-cut "$MSP" "$S/io-cut" -
first '<key>IOObjectClass</key>' 'sub(/<\/key>/, "</kez>")' "$MIO" > "$S/io-altered"; cap io-altered "$MSP" "$S/io-altered" -
first '^	<dict>$' 'print "junk"' "$MIO" > "$S/io-text"; cap io-text "$MSP" "$S/io-text" -
printf '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0">\n<dict/>\n</plist>\n' > "$S/io-dict"
cap io-dict "$MSP" "$S/io-dict" -
cap io-empty "$MSP" "$S/empty" -
first '^<array>$' 'print; $0 = "<key>x</key>"' "$MIO" > "$S/io-key"; cap io-key "$MSP" "$S/io-key" -
first '^<array>$' 'print "<plist version=\"1.0\">"' "$MIO" > "$S/io-plist2"; cap io-plist2 "$MSP" "$S/io-plist2" -
{ sed -n '1,5p' "$MIO"; echo '</plist>'; } > "$S/io-early"; cap io-early "$MSP" "$S/io-early" -
grep -v '^<plist version\|^</plist>' "$MIO" > "$S/io-no-plist"; cap io-no-plist "$MSP" "$S/io-no-plist" -
first '^<plist version' 'print "<dict/>"' "$MIO" > "$S/io-outside"; cap io-outside "$MSP" "$S/io-outside" -
first '^<array>$' 'print; $0 = "<foo/>"' "$MIO" > "$S/io-tag"; cap io-tag "$MSP" "$S/io-tag" -
first '<string>IOThunderboltLocalNode</string>' '$0 = $0 "<"' "$MIO" > "$S/io-open"; cap io-open "$MSP" "$S/io-open" -
first '^<array>$' 'print; $0 = "<!-- a comment -->"' "$MIO" > "$S/io-comment"; cap io-comment "$MSP" "$S/io-comment" -
first '<key>IOLocation</key>' 'print "\t\t\t\t\t\t<key>Domain UUID</key><string>A9A9A9A9-0000-4000-8000-0000000000A9</string>"' \
	"$MIO" > "$S/io-child-domain"; cap io-child-domain "$MSP" "$S/io-child-domain" -
first '<key>Domain UUID</key>' 'print "\t\t<key>Props</key><dict><key>BSD Name</key><string>en8</string></dict><key>Some List</key><array><dict><key>BSD Name</key><string>en9</string></dict></array>"' \
	"$MIO" > "$S/io-prop-bsd"; cap io-prop-bsd "$MSP" "$S/io-prop-bsd" -
# each interface wrapped in one more registry object: the interface one level deeper than on the captured Macs
awk '{ ind = match($0, /[^\t]/) - 1 }
	ind == 6 && /<key>IORegistryEntryChildren<\/key>$/ { arm = 1 }
	arm && ind == 7 && /<dict>$/ { print "<dict><key>IOObjectClass</key><string>ExtraLevel</string>"; print "<key>IORegistryEntryChildren</key><array>"; arm = 0; wrap = 1 }
	{ print }
	wrap && ind == 7 && /<\/dict>$/ { print "</array></dict>"; wrap = 0 }' "$MIO" > "$S/io-deeper"
cap io-deeper "$MSP" "$S/io-deeper" -
FAKE='<key>Props</key><dict><key>IORegistryEntryChildren</key><array><dict><key>BSD Name</key><string>en9</string></dict></array></dict>'
first '<key>Domain UUID</key>' "print \"\t\t$FAKE\"" "$MIO" > "$S/io-fake-kids"; cap io-fake-kids "$MSP" "$S/io-fake-kids" -
awk '/^\t+<key>BSD Name<\/key>$/ && !g { g = 1; getline; next } { print }' "$S/io-fake-kids" > "$S/io-fake-kids-alone"
cap io-fake-kids-alone "$MSP" "$S/io-fake-kids-alone" -
sed 's/A2A2A2A2-0000-4000-8000-0000000000A2/A9A9A9A9-0000-4000-8000-0000000000A9/' "$MIO" > "$S/io-no-node"
cap io-no-node "$MSP" "$S/io-no-node" -
sed 's/A2A2A2A2-0000-4000-8000-0000000000A2/A1A1A1A1-0000-4000-8000-0000000000A1/' "$MIO" > "$S/io-two-nodes"
cap io-two-nodes "$MSP" "$S/io-two-nodes" -
awk '/<key>BSD Name<\/key>/ && /\t/ { n++ } n == 2 && !gone { gone = 1; getline; next } { print }' "$MIO" > "$S/io-no-bsd"
cap io-no-bsd "$MSP" "$S/io-no-bsd" -
sed 's/<string>en3<\/string>/<string>en 3<\/string>/' "$MIO" > "$S/io-bad-bsd"; cap io-bad-bsd "$MSP" "$S/io-bad-bsd" -
first '<key>IOLocation</key>' 'print; print "\t\t\t\t\t\t<string>1</string>"; $0 = "\t\t\t\t\t\t<key>BSD Name</key><string>en9</string><key>IOZ</key>"' \
	"$MIO" > "$S/io-two-bsd"; cap io-two-bsd "$MSP" "$S/io-two-bsd" -
awk '/<key>IOLocation<\/key>/ { n++ } n == 4 && !d && /<string>2<\/string>/ { sub(/2/, "7"); d = 1 } { print }' \
	"$MIO" > "$S/io-two-loc"
cap io-two-loc "$MSP" "$S/io-two-loc" -
sed 's/<string>2<\/string>/<string>5<\/string>/' "$MIO" > "$S/io-loc"; cap io-loc "$MSP" "$S/io-loc" -
sed 's/^Device: en2$/Device: en9/' "$MNS" > "$S/ns-other"; cap io-ns-disagree "$MSP" "$MIO" "$S/ns-other"
# networksetup alone
grep -v '^Hardware Port: Thunderbolt 2$' "$MNS" > "$S/ns-no-tb2"; cap ns-no-tb2 "$MSP" - "$S/ns-no-tb2"
first '^Hardware Port: Thunderbolt 1$' 'print; getline; next' "$MNS" > "$S/ns-no-device"; cap ns-no-device "$MSP" - "$S/ns-no-device"
grep -v '^Hardware Port:' "$MNS" > "$S/ns-no-ports"; cap ns-no-ports "$MSP" - "$S/ns-no-ports"
sed 's/^Device: en3$/Device: en2/' "$MNS" > "$S/ns-one-dev"; cap ns-one-dev "$MSP" - "$S/ns-one-dev"
sed 's/^Device: en3$/Device: en 3/' "$MNS" > "$S/ns-bad-dev"; cap ns-bad-dev "$MSP" - "$S/ns-bad-dev"
{ cat "$MNS"; printf '\nHardware Port: Thunderbolt 1\nDevice: en7\n'; } > "$S/ns-two-tb1"; cap ns-two-tb1 "$MSP" - "$S/ns-two-tb1"
# The live mode, run off a Mac: stand-ins for the three commands, first in PATH, that print mini-1-two-cables'
# outputs when given exactly the arguments the tool must give (ioreg's depth among them), else stop with 64.
# stub <dir> <command> <arguments> <file or "fail">
stub() {
	mkdir -p "$1"
	if [ "$4" = fail ]; then
		printf '#!/bin/sh\nexit 1\n' > "$1/$2"
	else
		printf '#!/bin/sh\n[ "$*" = "%s" ] || { echo "$0: arguments $*" >&2; exit 64; }\ncat "%s"\n' "$3" "$4" > "$1/$2"
	fi
	chmod +x "$1/$2"
}
for d in live live-nsfail live-nons; do
	stub "$W/$d" system_profiler "SPThunderboltDataType -json" "$MSP"
	stub "$W/$d" ioreg "-a -l -r -d 6 -c IOThunderboltLocalNode" "$MIO"
done
stub "$W/live" networksetup "-listallhardwareports" "$MNS"
stub "$W/live-nsfail" networksetup "-listallhardwareports" fail
# live <stub dir>: the tool with no --from, the stand-ins first in PATH
live() {
	PATH=$1:$SHIM:$PATH $TO $SH "$TOOL" > "$W/out" 2> "$W/err"
	echo $? > "$W/rc"
	cat "$W/out" "$W/err" >> "$W/printed"
}
# a folder whose name begins with a dash, one with a backslash and a c in it
mkdir "$W/-dash"; cp "$MSP" "$MIO" "$W/-dash/"
mkdir "$W/back\\cslash"

# ---- a made-up capture (not captured): routers built here, one line of JSON
rt() {	# rt <bus> <receptacle> <own domain> [members]: a router of system_profiler's list
	printf '{"_name":"thunderboltusb4_bus_%s","domain_uuid_key":"%s","receptacle_1_tag":{"receptacle_id_key":"%s"}%s}' \
		"$1" "$3" "$2" "${4-}"
}
hst() {	# hst <domain> [members]: the _items of a port with a host on it
	printf ',"_items":[{"_name":"far","domain_uuid_key":"%s"%s}]' "$1" "${2-}"
}
doc() {	# doc <router>...: the whole list
	_s=""
	for _r in "$@"; do _s="$_s${_s:+,}$_r"; done
	printf '{"SPThunderboltDataType":[%s]}' "$_s"
}
APPLE=',"vendor_name_key":"Apple Inc."'
R1='{"receptacle_1_tag":{"receptacle_status_key":"receptacle_no_devices_connected","receptacle_id_key":"1"},"domain_uuid_key":"E1E1E1E1-0000-4000-8000-0000000000E1","_name":"thunderboltusb4_bus_0"}'
R2=$(rt 1 2 E2E2E2E2-0000-4000-8000-0000000000E2 ',"_items":[{"_name":"Example \"Dock\" é \\","switch_uid_key":"0x0000000000000001","_items":[{"_name":"behind the dock","domain_uuid_key":"F9F9F9F9-0000-4000-8000-0000000000F9"}]}]')
R3=$(rt 2 3 e3e3e3e3-0000-4000-8000-0000000000e3 "$(hst f3f3f3f3-0000-4000-8000-0000000000f3 ',"flag":true,"none":null,"n":-1.5e3,"list":[],"o":{}')")
R4=$(rt 3 4 E4E4E4E4-0000-4000-8000-0000000000E4 "$(hst F4F4F4F4-0000-4000-8000-0000000000F4 "$APPLE"',"device_name_key":"MacBookPro18,3"')")
R5=$(rt 4 5 E5E5E5E5-0000-4000-8000-0000000000E5 "$(hst F5F5F5F5-0000-4000-8000-0000000000F5 "$APPLE"',"device_name_key":"Studio Display"')")
R6=$(rt 5 6 E6E6E6E6-0000-4000-8000-0000000000E6 "$(hst F6F6F6F6-0000-4000-8000-0000000000F6 ',"vendor_name_key":"Example","device_name_key":"Mac99,1"')")
R7=$(rt 6 7 E7E7E7E7-0000-4000-8000-0000000000E7 "$(hst F7F7F7F7-0000-0000-FFFF-FFFFFFFFFFFF "$APPLE"',"device_name_key":"iMac21,1"')")
R8=$(rt 7 8 E8E8E8E8-0000-0000-FFFF-FFFFFFFFFFFF)
R9=$(rt 8 9 E9E9E9E9-0000-4000-8000-0000000000E9 "$(hst F8F8F8F8-0000-4000-8000-0000000000F8 "$APPLE"',"device_name_key":"MacBook Pro"')")
doc "$R3" "$R1" "$R2" "$R8" "$R4" "$R9" "$R7" "$R5" "$R6" > "$S/mu-sp"
{
	for i in 7 3 1 9 5 2 8 4 6; do printf '\nHardware Port: Thunderbolt %s\nDevice: en2%s\n' "$i" "$i"; done
	printf '\nHardware Port: Thunderbolt Bridge\nDevice: bridge0\n\nHardware Port: Wi-Fi\nDevice: en0\n'
} > "$S/mu-ns"
cap made-up "$S/mu-sp" - "$S/mu-ns"
f='%-12s %-10s %-11s %-7s %-36s %s\n'
{
	printf "$f" "# receptacle" interface device cable "own domain (changes at restart)" "far domain (changes at restart)"
	printf "$f" 1 en21 rdma_en21 none E1E1E1E1-0000-4000-8000-0000000000E1 -
	printf "$f" 2 en22 rdma_en22 device E2E2E2E2-0000-4000-8000-0000000000E2 -
	printf "$f" 3 en23 rdma_en23 host e3e3e3e3-0000-4000-8000-0000000000e3 not-shown
	printf "$f" 4 en24 rdma_en24 host E4E4E4E4-0000-4000-8000-0000000000E4 F4F4F4F4-0000-4000-8000-0000000000F4
	printf "$f" 5 en25 rdma_en25 host E5E5E5E5-0000-4000-8000-0000000000E5 not-shown
	printf "$f" 6 en26 rdma_en26 host E6E6E6E6-0000-4000-8000-0000000000E6 not-shown
	printf "$f" 7 en27 rdma_en27 host E7E7E7E7-0000-4000-8000-0000000000E7 not-shown
	printf "$f" 8 en28 rdma_en28 none not-shown -
	printf "$f" 9 en29 rdma_en29 host E9E9E9E9-0000-4000-8000-0000000000E9 not-shown
	echo "# receptacle, interface and device follow the port; a Mac's domains change at each restart of that Mac (--help)"
	echo "# not-shown: the far end does not say it is a Mac; its domain may be a stable hardware identifier (--help)"
	echo "# not-shown (own domain): made from this router's UID, a stable hardware identifier"
} > "$S/expected-made-up"
# mu <name> <router to replace: 1 to 8> <new router>: the made-up capture with one router changed
mu() {
	_a="$R1"; _b="$R2"; _c="$R3"; _d="$R4"; _e="$R5"; _f="$R6"; _g="$R7"; _h="$R8"
	case $2 in 1) _a=$3 ;; 2) _b=$3 ;; 3) _c=$3 ;; 4) _d=$3 ;; 5) _e=$3 ;; 6) _f=$3 ;; 7) _g=$3 ;; 8) _h=$3 ;; esac
	doc "$_a" "$_b" "$_c" "$_d" "$_e" "$_f" "$_g" "$_h" > "$S/mu-$1"
	cap "$1" "$S/mu-$1" - "$S/mu-ns"
}
mu mu-two-items 3 "$(rt 2 3 e3e3e3e3-0000-4000-8000-0000000000e3 ',"_items":[{"_name":"a"},{"_name":"b"}]')"
mu mu-items-dict 3 "$(rt 2 3 e3e3e3e3-0000-4000-8000-0000000000e3 ',"_items":{"_name":"a"}')"
mu mu-item-string 3 "$(rt 2 3 e3e3e3e3-0000-4000-8000-0000000000e3 ',"_items":["a"]')"
mu mu-two-routers 3 "$(rt 2 1 e3e3e3e3-0000-4000-8000-0000000000e3)"
mu mu-far-not-uuid 3 "$(rt 2 3 e3e3e3e3-0000-4000-8000-0000000000e3 "$(hst f3f3f3f3)")"
mu mu-own-not-uuid 3 "$(rt 2 3 e3e3e3e3-0000-4000-8000-0000000000e3x)"
mu mu-rec-word 3 "$(rt 2 three e3e3e3e3-0000-4000-8000-0000000000e3)"
mu mu-rec-zero 3 "$(rt 2 0 e3e3e3e3-0000-4000-8000-0000000000e3)"
mu mu-rec-four 3 "$(rt 2 1000 e3e3e3e3-0000-4000-8000-0000000000e3)"
mu mu-rec-twenty 3 "$(rt 2 10000000000000000000 e3e3e3e3-0000-4000-8000-0000000000e3)"
mu mu-router-string 3 '"a router"'
mu mu-no-tag 3 '{"_name":"thunderboltusb4_bus_2","domain_uuid_key":"e3e3e3e3-0000-4000-8000-0000000000e3"}'
mu mu-items-text 3 "$(rt 2 3 e3e3e3e3-0000-4000-8000-0000000000e3 ',"_items":"a"')"

# What must never be printed: every switch UID, service UUID, Ethernet address (as text and as the registry's
# data), UID-made domain and far host's name of the captures, and the made-up capture's hidden far domains.
for c in mini-1-two-cables mini-2-two-cables mbp-three-routers; do
	sed -n -e 's/.*"switch_uid_key" : "\([^"]*\)".*/\1/p' -e 's/.*"service_uuid_key" : "\([^"]*\)".*/\1/p' \
		-e 's/.*"_name" : "\(linux[^"]*\)".*/\1/p' "$CAP/$c/sp.json"
	grep -o '"[0-9A-Fa-f-]*-FFFF-FFFFFFFFFFFF"' "$CAP/$c/sp.json" | tr -d '"'
	sed -n 's/^Ethernet Address: //p' "$CAP/$c/networksetup.txt"
done > "$W/secrets.1"
sed -n -e 's/.*<string>\(5E[0-9A-F-]*\)<\/string>.*/\1/p' "$MIO" >> "$W/secrets.1"
awk '/<key>IOMACAddress<\/key>/ { getline; getline; gsub(/[ \t]/, ""); print }' "$MIO" >> "$W/secrets.1"
printf '%s\n' f3f3f3f3-0000-4000-8000-0000000000f3 F5F5F5F5-0000-4000-8000-0000000000F5 \
	F6F6F6F6-0000-4000-8000-0000000000F6 F7F7F7F7-0000-0000-FFFF-FFFFFFFFFFFF F8F8F8F8 F9F9F9F9 >> "$W/secrets.1"
grep -v '^$' "$W/secrets.1" | sort -u > "$W/secrets"

# ---- the checks of one pair

pair() {
	pn=0
	: > "$W/printed"
	for c in mini-1-two-cables mini-2-two-cables mbp-three-routers; do
		same "$c" "$CAP/$c" "$CAP/$c/expected.txt"
	done
	same "mini-1-two-cables from the registry alone" "$V/io-only" "$M/expected.txt"
	same "mini-1-two-cables from networksetup alone" "$V/ns-only" "$M/expected.txt"
	same "made-up capture" "$V/made-up" "$S/expected-made-up"
	same "a key with a dot in it is not taken for a nested one" "$V/sp-dotkey" "$M/expected.txt"
	same "a comment in the registry XML" "$V/io-comment" "$M/expected.txt"
	same "a Domain UUID below a local node is not its domain" "$V/io-child-domain" "$M/expected.txt"
	same "a BSD Name in a property (a dict, a list) is not an interface" "$V/io-prop-bsd" "$M/expected.txt"
	same "the interface one registry level deeper" "$V/io-deeper" "$M/expected.txt"
	same "IORegistryEntryChildren in a property holds no registry object" "$V/io-fake-kids" "$M/expected.txt"
	refused "... nor stands in for a missing interface" "$V/io-fake-kids-alone" "$IOC" "no network interface (BSD Name)" "receptacle 1"
	refused "broken-no-receptacle-id" "$CAP/broken-no-receptacle-id" "$SPC" "router 0" \
		"has no receptacle_1_tag.receptacle_id_key: no table printed"
	refused "neither registry nor networksetup" "$V/no-interfaces" "ioreg.xml" "networksetup.txt"
	refused "no sp.json" "$V/no-sp" "sp.json" "$SPC"
	# system_profiler
	refused "JSON cut short" "$V/sp-cut" "$SPC" "ends early"
	refused "JSON altered" "$V/sp-nocolon" "$SPC" "not the JSON expected"
	refused "text after the JSON" "$V/sp-after" "$SPC" "not the JSON expected"
	refused "a trailing comma in an object" "$V/sp-comma-obj" "$SPC" "not the JSON expected"
	refused "a trailing comma in a list" "$V/sp-comma-arr" "$SPC" "not the JSON expected"
	refused "a key given twice" "$V/sp-dupkey" "$SPC" "given twice"
	refused "a value where a colon belongs" "$V/sp-value" "$SPC" "not the JSON expected"
	refused "a brace that closes a list" "$V/sp-close" "$SPC" "not the JSON expected"
	refused "a string that runs over a line" "$V/sp-unterminated" "$SPC" "not the JSON expected"
	refused "two colons" "$V/sp-colons" "$SPC" "not the JSON expected"
	refused "two commas" "$V/sp-commas" "$SPC" "not the JSON expected"
	refused "a character outside JSON" "$V/sp-char" "$SPC" "not the JSON expected"
	refused "the section marker in an output" "$V/sp-marker" "$SPC" "control character (octal 036)"
	refused "no SPThunderboltDataType list" "$V/sp-no-list" "$SPC" "no SPThunderboltDataType list"
	refused "a router without receptacle_1_tag" "$V/mu-no-tag" "$SPC" "has no receptacle_1_tag: no table printed"
	refused "_items as text" "$V/mu-items-text" "$SPC" "_items is not a list"
	refused "a router without its domain" "$V/sp-no-domain" "$SPC" "has no domain_uuid_key: no table printed"
	refused "an Intel Mac (two receptacles)" "$V/sp-intel" "$SPC" "receptacle_2_tag" "Intel Macs are not supported"
	refused "no router" "$V/sp-no-router" "$SPC" "lists no router"
	refused "empty output" "$V/sp-empty" "$SPC" "-json): empty: no table printed"
	refused "two items on a port" "$V/mu-two-items" "$SPC" "lists 2 items" "_items"
	refused "_items not a list" "$V/mu-items-dict" "$SPC" "_items is not a list"
	refused "an item that is not an object" "$V/mu-item-string" "$SPC" "is not an object"
	refused "a router that is not an object" "$V/mu-router-string" "$SPC" "router 2 is not an object"
	refused "a receptacle given by two routers" "$V/mu-two-routers" "$SPC" "receptacle 1 is given by two routers"
	refused "a far domain that is not a UUID" "$V/mu-far-not-uuid" "$SPC" "of the host on its port is not a UUID"
	refused "an own domain that is not a UUID" "$V/mu-own-not-uuid" "$SPC" "its domain_uuid_key is not a UUID"
	refused "a receptacle that is a word" "$V/mu-rec-word" "$SPC" "not a receptacle number"
	refused "receptacle 0" "$V/mu-rec-zero" "$SPC" "not a receptacle number"
	refused "a receptacle of 4 digits" "$V/mu-rec-four" "$SPC" "not a receptacle number"
	refused "a receptacle of 20 digits" "$V/mu-rec-twenty" "$SPC" "not a receptacle number"
	# the registry
	refused "registry XML cut short" "$V/io-cut" "$IOC" "ends early"
	refused "registry XML altered" "$V/io-altered" "$IOC" "not the XML expected"
	refused "text between the registry's tags" "$V/io-text" "$IOC" "not the XML expected"
	refused "a registry that is not a list" "$V/io-dict" "$IOC" "not a list of registry entries"
	refused "an empty registry output" "$V/io-empty" "$IOC" "IOThunderboltLocalNode): empty: no table printed"
	refused "a key in a list" "$V/io-key" "$IOC" "not the XML expected"
	refused "a second plist" "$V/io-plist2" "$IOC" "not the XML expected"
	refused "the plist closed early" "$V/io-early" "$IOC" "not the XML expected"
	refused "no plist" "$V/io-no-plist" "$IOC" "not the XML expected"
	refused "an element before the plist" "$V/io-outside" "$IOC" "not the XML expected"
	refused "a tag not of a plist" "$V/io-tag" "$IOC" "not the XML expected"
	refused "a tag left open at the end of a line" "$V/io-open" "$IOC" "not the XML expected"
	refused "no local node for a router's domain" "$V/io-no-node" "$IOC" "no Thunderbolt local node" "receptacle 2"
	refused "two local nodes with one domain" "$V/io-two-nodes" "$IOC" "two local nodes"
	refused "no interface below a local node" "$V/io-no-bsd" "$IOC" "no network interface (BSD Name)" "receptacle 2"
	refused "a BSD Name that is not an interface name" "$V/io-bad-bsd" "$IOC" "not an interface name"
	refused "two interfaces below a local node" "$V/io-two-bsd" "$IOC" "two interfaces (BSD Name)" "receptacle 1"
	refused "two locations below a local node" "$V/io-two-loc" "$IOC" "two locations (IOLocation)" "receptacle 2"
	refused "a local node at another location" "$V/io-loc" "$IOC" "another location (IOLocation)" "receptacle 2"
	refused "networksetup and the registry disagree" "$V/io-ns-disagree" "$NSC" '"Thunderbolt 1"' "(en2)"
	# networksetup alone
	refused "no hardware port Thunderbolt 2" "$V/ns-no-tb2" "$NSC" '"Thunderbolt 2"' "another language"
	refused "no Device line" "$V/ns-no-device" "$NSC" '"Thunderbolt 1"' 'Device:'
	refused "no hardware port at all" "$V/ns-no-ports" "$NSC" 'Hardware Port:'
	refused "two ports with one Device" "$V/ns-one-dev" "$NSC" "receptacles 1 and 2 have one interface"
	refused "a Device that is not an interface name" "$V/ns-bad-dev" "$NSC" "not an interface name"
	refused "two ports Thunderbolt 1" "$V/ns-two-tb1" "$NSC" 'two hardware ports "Thunderbolt 1"'
	# what is printed
	if [ -s "$W/printed" ] && ! grep -qiF -f "$W/secrets" "$W/printed"; then
		ok
	else
		fail "$PAIR: something that must not be printed was: $(grep -oiF -f "$W/secrets" "$W/printed" | sort -u | tr '\n' ' ')"
	fi
	# the options
	run - --help
	cp "$W/out" "$W/help"
	if [ "$(rc)" = 0 ] && grep -q 'restart' "$W/help" && grep -q -- '--from' "$W/help" && grep -q 'not-shown' "$W/help"; then
		ok
	else
		fail "$PAIR: --help: status $(rc), or no word on restarts, --from or not-shown"
	fi
	if [ -z "$(awk 'length > 80' "$W/help")" ]; then ok; else fail "$PAIR: --help: lines over 80 characters"; fi
	run - -h
	if [ "$(rc)" = 0 ] && cmp -s "$W/out" "$W/help"; then ok; else fail "$PAIR: -h: status $(rc) or not the --help text"; fi
	run - --no-such-option
	if [ "$(rc)" = 2 ] && [ ! -s "$W/out" ]; then ok; else fail "$PAIR: an unknown option: status $(rc), 2 expected"; fi
	run - --from
	if [ "$(rc)" = 2 ] && [ ! -s "$W/out" ]; then ok; else fail "$PAIR: --from without its folder: status $(rc), 2 expected"; fi
	run - --from ''
	if [ "$(rc)" = 2 ] && [ ! -s "$W/out" ]; then ok; else fail "$PAIR: --from '': status $(rc), 2 expected"; fi
	(cd "$W" && PATH=$SHIM:$PATH $TO $SH "$TOOL" --from -dash > "$W/out" 2> "$W/err"; echo $? > "$W/rc")
	if [ "$(rc)" = 0 ] && cmp -s "$W/out" "$M/expected.txt"; then ok; else fail "$PAIR: --from -dash: status $(rc): $(cat "$W/err")"; fi
	refused "a folder with a backslash and c in its name, no sp.json" "$W/back\\cslash" 'back\cslash/sp.json' "no table printed"
	live "$W/live"
	if [ "$(rc)" = 0 ] && [ ! -s "$W/err" ] && cmp -s "$W/out" "$M/expected.txt"; then
		ok
	else
		fail "$PAIR: live, the three commands answering: status $(rc): $(cat "$W/err")"
	fi
	for d in live-nsfail live-nons; do
		if [ "$d" = live-nons ] && command -v networksetup > /dev/null 2>&1; then
			ok	# a Mac: its own networksetup is in PATH, so "absent" cannot be made here
			continue
		fi
		live "$W/$d"
		if [ "$(rc)" = 0 ] && cmp -s "$W/out" "$M/expected.txt" &&
		   grep -qF "note: $NSC did not answer: the interfaces were not checked" "$W/err"; then
			ok
		else
			fail "$PAIR: live, networksetup $d: status $(rc), or not the table and the note: $(cat "$W/err")"
		fi
	done
	if command -v system_profiler > /dev/null 2>&1; then
		ok	# a Mac: the commands are there; the live run is not part of this test
	else
		refused "no system_profiler (not a Mac), no --from" - "system_profiler" "--from"
	fi
	if [ "$pn" = "$PER_PAIR" ]; then
		echo "ok: $PAIR: $pn checks"
	else
		fail "$PAIR: $pn checks ran, $PER_PAIR expected"
	fi
}

# ---- the shells and the awks found here
#
# Each awk is called through a shim named awk, first in PATH: by its full path (the shim must not find itself), and
# a shim run inside a shim stops at once. A probe shim says whether a shell takes awk from PATH at all.
shim() {	# shim <dir> <command>: the shim
	mkdir -p "$1"
	printf '#!/bin/sh\n[ -z "${DN_IN_SHIM:-}" ] || { echo "awk shim: called from itself" >&2; exit 99; }\nDN_IN_SHIM=1 exec %s "$@"\n' "$2" > "$1/awk"
	chmod +x "$1/awk"
}
mkdir "$W/probe"
printf '#!/bin/sh\n: > "%s/probe/used"\nexit 0\n' "$W" > "$W/probe/awk"
chmod +x "$W/probe/awk"
npairs=0
for sh in sh bash busybox; do
	case $sh in
	busybox) busybox sh -c : > /dev/null 2>&1 || continue; SH="busybox sh" ;;
	bash) command -v bash > /dev/null 2>&1 || continue; SH="bash --posix" ;;
	*) SH=sh ;;
	esac
	rm -f "$W/probe/used"
	PATH=$W/probe:$PATH $SH -c 'awk "BEGIN { }"' > /dev/null 2>&1
	if [ ! -f "$W/probe/used" ]; then
		# the shell runs its own awk: one pair, with it (the shim's PATH is set but not used)
		SHIM=$W/shim-none; mkdir -p "$SHIM"
		PAIR="$SH with its own awk (PATH not used)"
		pair
		npairs=$((npairs + 1))
		continue
	fi
	for a in awk gawk mawk original-awk busybox; do
		case $a in
		busybox) echo | busybox awk '{}' > /dev/null 2>&1 || continue; cmd="$(command -v busybox) awk" ;;
		*) cmd=$(command -v "$a") || continue; case $cmd in /*) ;; *) continue ;; esac ;;
		esac
		SHIM=$W/shim-$a
		[ -d "$SHIM" ] || shim "$SHIM" "$cmd"
		PAIR="$SH with ${cmd##*/}"
		pair
		npairs=$((npairs + 1))
	done
done

# ---- once

SH=sh; SHIM=$W/shim-awk; PAIR="sh with awk"
# The two minis' captures face each other: each cable's own domain at one end is the far domain at the other.
run "$CAP/mini-1-two-cables"; cp "$W/out" "$W/m1"
run "$CAP/mini-2-two-cables"; cp "$W/out" "$W/m2"
if awk 'FNR == 1 { f++ } /^#/ { next } f == 1 { a[$5] = $6 } f == 2 { if (a[$6] != $5) bad = 1; k++ }
	END { exit (bad || k != 2) }' "$W/m1" "$W/m2"; then
	n=$((n + 1)); echo "ok: the two minis' captures face each other"
else
	n=$((n + 1)); bad=$((bad + 1)); echo "FAIL: the two minis' captures do not face each other"
fi
# The tool writes nothing: an empty folder as its working directory and as TMPDIR stays empty.
mkdir "$W/empty"
(cd "$W/empty" && TMPDIR=$W/empty PATH=$SHIM:$PATH $TO sh "$TOOL" --from "$CAP/mini-1-two-cables" > /dev/null 2>&1)
if [ -z "$(ls -A "$W/empty")" ]; then
	n=$((n + 1)); echo "ok: the tool wrote nothing in its working directory or TMPDIR"
else
	n=$((n + 1)); bad=$((bad + 1)); echo "FAIL: the tool wrote in its working directory or TMPDIR: $(ls -A "$W/empty")"
fi

expect=$((npairs * PER_PAIR + 2))
echo "device-names: $n checks under $npairs shell and awk pairs, $bad failed (expected $expect checks)"
[ "$npairs" -ge 1 ] && [ "$bad" = 0 ] && [ "$n" = "$expect" ]
