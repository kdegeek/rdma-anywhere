#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
#
# install.sh - install the kernel extension rdmany_tb (bundle rdmany_tb.kext) on this Mac in place of the
# previous extension, with a way back to it.
#
# Run by the user, by hand, in Terminal on the Mac (it asks for the administrator's password), with this Mac's
# cables to other hosts unplugged, from the folder that holds the built bundle and its checksum file (or whose
# build/ folder holds them):
#     sudo sh install.sh          install rdmany_tb.kext, saving the previous extension first
#     sudo sh install.sh back     put the saved previous extension back and remove rdmany_tb.kext
# Then: System Settings > Privacy & Security > allow the extension, and restart when asked.
#
# What it does, in order, stopping at the first thing that is not as expected:
#   - refuses unless run as root; refuses while any process holds a user client of either extension, and while
#     either extension has a service (a service exists only while a cable to another host is up: unplug first);
#   - install: checks the bundle against its recorded checksum (the SHA-256 of its executable: the first word of
#     rdmany_tb.sha256 beside the bundle), its signature (codesign --verify) and its bundle identifier;
#   - saves the previous extension once, as it is on disk (ditto), into previous-installed/ beside this script,
#     with the checksum of its executable: the way back reinstalls exactly those bytes, never a rebuild;
#   - puts the new extension in /Library/Extensions, owned by root and writable by root only, checks its checksum
#     there, then removes the previous extension from /Library/Extensions (both would attach to every link);
#   - asks the system to load it (kmutil load): a refusal before the user's approval is expected, not an error.
# It never unloads a running extension, never restarts the Mac, and touches nothing else.
#
# How it reads the user clients: the I/O registry's service plane (ioreg -l). Every service an extension's
# personality matched carries that extension's "CFBundleIdentifier"; a user client opened on a service is its
# child, and the system records in it "IOUserClientCreator" (the process id and name). The script lists every
# such child under a service of either bundle identifier, and every service of this extension's classes.
#
# Sourced with RDMANY_TB_LIB=1 (uninstall.sh does), it only defines the names and functions below.
set -eu

# The extension installed before this one, which this script replaces and can put back. Its bundle file name in
# /Library/Extensions:
PREV_BUNDLE=TBDirect.kext
# and its bundle identifier:
PREV_ID=ai.maurienne.rdma-anywhere.tb

NEW_BUNDLE=rdmany_tb.kext
NEW_ID=ai.maurienne.rdma-anywhere.tb
NEW_CLASS_PREFIX=ai_maurienne_rdma_anywhere_tb_
SUM_FILE=rdmany_tb.sha256
EXT=/Library/Extensions
PB=/usr/libexec/PlistBuddy
ME=$(basename "$0")

die() {
	echo "$ME: $*" >&2
	exit 1
}

plist_get() {	# <plist> <key>
	"$PB" -c "Print :$2" "$1" 2>/dev/null
}

sum_of() {	# the SHA-256 of a file, alone
	shasum -a 256 "$1" | cut -d' ' -f1
}

exe_sum() {	# <bundle>: the SHA-256 of its executable
	sum_of "$1/Contents/MacOS/$(plist_get "$1/Contents/Info.plist" CFBundleExecutable)"
}

# One line per service ("service <bundle id> <class>") and per user client ("client <bundle id>: pid N, name") of
# either extension, from the registry. Status 1 when the registry could not be read.
registry_scan() {
	out=$(ioreg -l -w0 -p IOService 2>/dev/null) || return 1
	[ -n "$out" ] || return 1
	printf '%s\n' "$out" | awk -v a="$NEW_ID" -v b="$PREV_ID" -v p="$NEW_CLASS_PREFIX" '
		/\+-o / {
			d = index($0, "+-o")
			if (own && d <= od)
				own = 0
			cur = d
			cls = $0
			sub(/.*<class /, "", cls)
			sub(/,.*/, "", cls)
			if (!own && index(cls, p) == 1 && cls !~ /Client$/) {
				own = 1; od = cur; who = a
				print "service " a " " cls
			}
			next
		}
		/"CFBundleIdentifier" = "/ {
			v = $0
			sub(/.*"CFBundleIdentifier" = "/, "", v)
			sub(/".*/, "", v)
			if (!own && (v == a || v == b)) {
				own = 1; od = cur; who = v
				print "service " v " " cls
			}
			next
		}
		own && cur > od && /"IOUserClientCreator" = "/ {
			v = $0
			sub(/.*"IOUserClientCreator" = "/, "", v)
			sub(/".*/, "", v)
			print "client " who ": " v
		}'
}

# Stops the script while a process holds a user client of either extension, and says which.
refuse_if_clients() {
	scan=$(registry_scan) || die "the I/O registry could not be read (ioreg): nothing done"
	held=$(printf '%s\n' "$scan" | grep '^client ' || true)
	if [ -n "$held" ]; then
		echo "$ME: processes hold user clients of the extensions; nothing done:" >&2
		printf '%s\n' "$held" | sed 's/^client /  /' >&2
		exit 1
	fi
}

# Stops the script while either extension has a service: a cable to another host is up.
refuse_if_links() {
	svc=$(printf '%s\n' "$scan" | grep '^service ' | sort -u || true)
	if [ -n "$svc" ]; then
		echo "$ME: an extension has services, so a cable to another host is up; unplug this Mac's cables to" >&2
		echo "other hosts (at the Mac's end), then run this again. Nothing done. Services:" >&2
		printf '%s\n' "$svc" | sed 's/^service /  /' >&2
		exit 1
	fi
}

props() {	# <bundle>: the three properties of its personalities, as it carries them
	x=$(plutil -convert xml1 -o - "$1/Contents/Info.plist" 2>/dev/null | awk '
		/<key>rdmany_tb (Trust Ceiling|Router Access|Registration Limit MiB)<\/key>/ {
			k = $0
			sub(/^[ \t]*<key>/, "", k)
			sub(/<\/key>.*$/, "", k)
			getline v
			if (v ~ /<true\/>/) v = "true"
			else if (v ~ /<false\/>/) v = "false"
			else { gsub(/<[^>]*>/, "", v); gsub(/[ \t]/, "", v) }
			print "  " k " = " v
		}' | sort -u)
	if [ -n "$x" ]; then
		printf '%s\n' "$x"
	else
		echo "  none of the three is set: trust ceiling 0 (kernel-mediated only), router access off, registration bound 1024 MiB"
	fi
}

put() {	# <source bundle> <destination bundle>: copied as it is, owned by root, writable by root only
	rm -rf "$2"
	ditto "$1" "$2"
	chown -R root:wheel "$2"
	chmod -R go-w "$2"
}

next_steps() {	# <bundle name>
	echo "next, on this Mac:"
	echo "  1. System Settings > Privacy & Security: allow the system software named for $1 if it is offered,"
	echo "     enter the password;"
	echo "  2. restart when asked (and in any case), with the cables to other hosts still unplugged;"
	echo "  3. log in; the cables go back one at a time, as the install note says."
}

if [ "${RDMANY_TB_LIB:-0}" = 1 ]; then
	return 0
fi

[ "$(id -u)" = 0 ] || die "run with sudo"
HERE=$(cd "$(dirname "$0")" && pwd)
SAVE="$HERE/previous-installed"
refuse_if_clients
refuse_if_links

if [ "${1:-}" = back ]; then
	[ -d "$SAVE/$PREV_BUNDLE" ] && [ -f "$SAVE/$PREV_BUNDLE.sha256" ] ||
		die "no saved previous extension in $SAVE: nothing to put back"
	want=$(cut -d' ' -f1 < "$SAVE/$PREV_BUNDLE.sha256")
	have=$(exe_sum "$SAVE/$PREV_BUNDLE")
	[ -n "$want" ] && [ "$want" = "$have" ] || die "the saved copy no longer matches the checksum recorded when it was saved"
	put "$SAVE/$PREV_BUNDLE" "$EXT/$PREV_BUNDLE"
	[ "$(exe_sum "$EXT/$PREV_BUNDLE")" = "$want" ] || die "the copy in $EXT does not match the saved checksum: run this again"
	rm -rf "${EXT:?}/$NEW_BUNDLE"
	echo "put back $PREV_BUNDLE ($(plist_get "$EXT/$PREV_BUNDLE/Contents/Info.plist" CFBundleVersion), executable SHA-256 $want)"
	echo "removed $EXT/$NEW_BUNDLE; asking the system to load the previous extension (approval and restart follow)"
	kmutil load -p "$EXT/$PREV_BUNDLE" || true
	next_steps "$PREV_BUNDLE"
	exit 0
fi
[ -z "${1:-}" ] || die "usage: sudo sh install.sh [back]"

SRC=""
for d in "$HERE" "$HERE/build"; do
	if [ -d "$d/$NEW_BUNDLE" ]; then
		SRC="$d/$NEW_BUNDLE"
		SUM="$d/$SUM_FILE"
		break
	fi
done
[ -n "$SRC" ] || die "no $NEW_BUNDLE beside this script or in build/"
[ "$(plist_get "$SRC/Contents/Info.plist" CFBundleIdentifier)" = "$NEW_ID" ] ||
	die "$SRC is not the bundle $NEW_ID"
want=$(cut -d' ' -f1 2>/dev/null < "$SUM" || true)
have=$(exe_sum "$SRC")
[ -n "$want" ] && [ "$want" = "$have" ] ||
	die "the bundle does not match its recorded checksum (recorded: ${want:-none}; the executable: $have): not installing"
codesign --verify "$SRC" || die "the bundle signature does not verify: not installing"
ver=$(plist_get "$SRC/Contents/Info.plist" CFBundleVersion)
echo "bundle $SRC: $NEW_ID $ver, executable SHA-256 $have; its properties:"
props "$SRC"

# the previous extension, saved once as it is on disk
if [ -d "$EXT/$PREV_BUNDLE" ]; then
	[ "$(plist_get "$EXT/$PREV_BUNDLE/Contents/Info.plist" CFBundleIdentifier)" = "$PREV_ID" ] ||
		die "$EXT/$PREV_BUNDLE is not $PREV_ID: nothing done"
	cur=$(exe_sum "$EXT/$PREV_BUNDLE")
	if [ -d "$SAVE/$PREV_BUNDLE" ]; then
		[ "$cur" = "$(cut -d' ' -f1 < "$SAVE/$PREV_BUNDLE.sha256")" ] ||
			die "the installed $PREV_BUNDLE differs from the copy saved in $SAVE: decide which is the way back first"
		echo "the previous extension was saved already ($SAVE/$PREV_BUNDLE)"
	else
		mkdir -p "$SAVE"
		ditto "$EXT/$PREV_BUNDLE" "$SAVE/$PREV_BUNDLE"
		[ "$(exe_sum "$SAVE/$PREV_BUNDLE")" = "$cur" ] || die "the saved copy differs from the installed one: nothing removed"
		echo "$cur" > "$SAVE/$PREV_BUNDLE.sha256"
		echo "saved $EXT/$PREV_BUNDLE ($(plist_get "$SAVE/$PREV_BUNDLE/Contents/Info.plist" CFBundleVersion), executable" \
			"SHA-256 $cur) to $SAVE"
	fi
elif [ -d "$SAVE/$PREV_BUNDLE" ]; then
	echo "no previous extension in $EXT; the one saved in $SAVE stays the way back"
else
	echo "no previous extension in $EXT and none saved: 'install.sh back' will have nothing to put back"
fi

put "$SRC" "$EXT/$NEW_BUNDLE"
[ "$(exe_sum "$EXT/$NEW_BUNDLE")" = "$have" ] || die "the copy in $EXT does not match the checksum: run this again"
rm -rf "${EXT:?}/$PREV_BUNDLE"
echo "installed $NEW_ID $ver in $EXT/$NEW_BUNDLE; $EXT/$PREV_BUNDLE removed"
echo "asking the system to load it (a refusal until the approval below is expected)"
kmutil load -p "$EXT/$NEW_BUNDLE" || true
next_steps "$NEW_BUNDLE"
