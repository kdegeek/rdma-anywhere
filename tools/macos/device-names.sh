#!/bin/sh
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# device-names.sh - which Thunderbolt port of this Mac is which RDMA device.
#
# One line per Thunderbolt port, the columns that last first:
#
#   receptacle  the port's number, as system_profiler gives it
#   interface   the port's network interface, enX: the one the I/O Registry shows below the port's router, which is
#               where the provider takes it from (rdmany_port_darwin.h)
#   device      the name the rdma-anywhere provider gives a cable on that port by default: rdma_<interface>
#   cable       what is on the port: host, loop:<receptacle>, device or none
#   own domain  this end's Thunderbolt domain UUID: changes at each restart of this Mac
#   far domain  the far end's domain UUID, shown only for a loop and for a far end that says it is a Mac: changes at
#               each restart of that Mac; any other host's is not-shown
#
# The receptacle, the interface and the device name follow the port and hold across restarts. A Mac's domain UUIDs
# change at each restart of that Mac: a name given by domain (RDMANY_DEVICE_NAMES=<domain>=<name>) holds only until
# either Mac of the cable restarts, and the position names rdmany<N>, ordered by the cables' domains, can swap at a
# restart on a Mac with two cables or more. The default name rdma_<interface> does not change. --help says more.
#
# It only reads: system_profiler SPThunderboltDataType -json, ioreg -a -l -r -d 6 -c IOThunderboltLocalNode and
# networksetup -listallhardwareports, or captures of them (--from <dir>). It writes nothing, needs no privilege and
# uses no network. The interface comes from the I/O Registry, whose names do not depend on the Mac's language;
# networksetup names the ports in the Mac's language (configd's "multithunderbolt" string and the port's location),
# so its "Thunderbolt <n>", from which exo takes the same name, is only checked against the registry when it is in
# English. It parses with POSIX sh and awk, so that its test runs on captures on any system. When a command or a
# field it needs is missing or not understood, it names the field and the command, prints no table and exits 1:
# Apple may change these outputs between versions of macOS, and a half-filled table would mislead.
#
# It prints no switch UID, Ethernet address or service UUID, and no domain of a far end that does not say it is a
# Mac: another host's domain may be a stable hardware identifier (Linux makes it from its router's UID, or reads one
# fused in an older controller).

ME=device-names.sh
SP_CMD="system_profiler SPThunderboltDataType -json"
# Depth 6: the Macs read so far (Mac minis, a MacBook Pro) show the interface at depth 4 below the local node
# (IOThunderboltLocalNode > AppleThunderboltIPService > AppleThunderboltIPPort > IOEthernetInterface); two levels
# to spare for a Mac that nests it deeper. The provider's own search has no limit (rdmany_port_darwin.h), and
# neither has the parse here.
IO_CMD="ioreg -a -l -r -d 6 -c IOThunderboltLocalNode"
NS_CMD="networksetup -listallhardwareports"

usage() {
	printf '%s\n' "usage: $ME [--from <dir>]" "       $ME -h | --help"
}

help() {
	usage
	cat <<'EOF'

Which Thunderbolt port of this Mac is which RDMA device. One line per port:

  receptacle  the port's number, as system_profiler gives it
  interface   the port's network interface: the one the I/O Registry shows
              below the port's Thunderbolt router, as the provider finds it
  device      the name rdma-anywhere's provider gives a cable on this port
              by default: rdma_<interface>, the name stock exo gives the
              port's device too
  cable       host      a cable to another computer
              loop:<n>  a cable to this Mac's own receptacle <n>
              device    something that is not a host (a dock, a disk, ...)
              none      nothing seen on the port
  own domain  this port's Thunderbolt domain UUID: changes at each restart
              of this Mac
  far domain  the far end's domain UUID, shown for a loop and for a far end
              that says it is a Mac (vendor Apple Inc., a Mac model name):
              changes at each restart of that Mac. For any other host:
              not-shown. With no host on the port: -

What lasts. The receptacle, the interface and the device name follow the
port: they do not change when a Mac restarts. A Mac's domains do: each
restart gives its ports new ones. So:
  - a name given by domain, RDMANY_DEVICE_NAMES=<domain>=<name>, holds only
    until either Mac of the cable restarts; after that the entry selects
    nothing, as if it were not in the setting;
  - with RDMANY_DEVICE_NAMES=position the names rdmany<N> are numbered in
    the order of the cables' domains: on a Mac with two cables or more
    they can swap at a restart of either Mac;
  - the default name, rdma_<interface>, does not change.
For a name that lasts, use the default name.

What it prints. A Mac's domains are per-boot identifiers of its own
Thunderbolt routers: they need no hiding in a bug report. Another host's
domain may be a stable hardware identifier (Linux makes it from its
router's UID, or reads one fused in an older controller), so the tool does
not print it; system_profiler SPThunderboltDataType prints it as that
host's Domain UUID. The tool prints no switch UID, no Ethernet address and
no service UUID.

It only reads: it runs system_profiler SPThunderboltDataType -json,
ioreg -a -l -r -d 6 -c IOThunderboltLocalNode and
networksetup -listallhardwareports; it writes nothing, needs no sudo and
uses no network. The interface comes from the I/O Registry, which does not
depend on the Mac's language. networksetup names the ports in the Mac's
language: its "Thunderbolt <n>", from which exo takes the same name, is
checked against the registry when the Mac names its ports in English.

  --from <dir>  read captures instead of running the commands, on any
                system; in <dir>:
                  sp.json           the output of system_profiler
                  ioreg.xml         the output of ioreg
                  networksetup.txt  the output of networksetup
                as run above; sp.json and at least one of the other two.
                Without ioreg.xml the interfaces come from networksetup's
                port names, which must then be in English. A capture holds
                more than the tool prints: this Mac's switch UIDs and
                Ethernet addresses, the far hosts' names and domains. Send
                the tool's output, not a capture.
  -h, --help    this text

Exit status: 0, the table printed; 1, a command or a field it needs is
missing or not understood: the message names the field and the command,
and nothing is printed on standard output; 2, a usage error.
EOF
}

die() {
	printf '%s\n' "$ME: $*" >&2
	exit 1
}

# The awk program. Its input holds sections, each after a line of \036 and its name: sp (system_profiler's JSON),
# ioreg (the registry's XML property list), ns (networksetup's text); DN_SPS, DN_IOS and DN_NSS name their sources
# in messages. Its first line is "ok", then the table; or "error", then one line that says what is missing.
#
# The JSON and the XML are checked whole (a truncated or altered output stops it) and flattened alike: val[path] for
# each scalar, kind[path] ("{" or "[") for each container, alen[path] for each list's length. A path is "sp" or "io"
# and the keys and indices below it, joined with SUBSEP, a control character that neither JSON nor XML allows raw
# (so a key with a dot in it cannot pass for a nested one); a key given twice in one object stops it. Strings keep
# their escapes as written (JSON), entities are decoded (XML). In the registry, an object is a dict of the top list,
# or of an IORegistryEntryChildren list that an object holds (not a property dict that happens to have that key);
# RDOM, RBSD and RLOC hold, per top entry (a local node), its "Domain UUID" and the "BSD Name" and "IOLocation" of
# the objects below it. No awk extension: POSIX awk, as macOS's, mawk, gawk and busybox's.
PROG='
function fail(m) {
	if (err == "")
		err = m
}
function syntax(   what) {
	what = (mode == "J") ? "JSON" : "XML"
	fail(SRC ": not the " what " expected (line " ln ")")
}
function vpath(   p) {
	if (depth == 0)
		return base
	if (ctype[depth] == "{") {
		p = cpath[depth] SUBSEP ckey[depth]
		if ((p in val) || (p in kind))
			fail(SRC ": a key is given twice in one object (line " ln ")")
		return p
	}
	p = cpath[depth] SUBSEP aidx[depth]
	aidx[depth]++
	return p
}
function value_ok() {
	if (want == "value" || want == "value1" || (mode == "X" && depth > 0 && ctype[depth] == "[" && want == "more"))
		return 1
	syntax()
	return 0
}
function after_value() {
	want = (depth == 0) ? "end" : "more"
}
function jscalar(v,   p) {
	if (!value_ok())
		return
	p = vpath()
	val[p] = v
	if (mode == "X" && ctype[depth] == "{" && isobj[depth])
		xrecord(ckey[depth], v)
	after_value()
}
function jopen(c,   p, up) {
	if (!value_ok())
		return
	p = vpath()
	kind[p] = c
	up = depth
	depth++
	ctype[depth] = c
	cpath[depth] = p
	aidx[depth] = 0
	isobj[depth] = 0
	akey[depth] = ""
	akeyobj[depth] = 0
	if (mode == "X") {
		if (c == "[" && up > 0 && ctype[up] == "{") {
			akey[depth] = ckey[up]
			akeyobj[depth] = isobj[up]
		}
		if (c == "{" && up > 0 && ctype[up] == "[" &&
		    (up == 1 || (akey[up] == "IORegistryEntryChildren" && akeyobj[up]))) {
			isobj[depth] = 1
			if (up == 1)
				root = aidx[up] - 1
		}
	}
	want = (c == "{") ? "key1" : "value1"
}
function jclose(c,   o, first) {
	o = (c == "}") ? "{" : "["
	first = (o == "{") ? "key1" : "value1"
	if (depth == 0 || ctype[depth] != o || (want != "more" && want != first)) {
		syntax()
		return
	}
	if (o == "[")
		alen[cpath[depth]] = aidx[depth]
	depth--
	after_value()
}

# ---- system_profiler: JSON, one line at a time (a JSON string cannot hold a line break)
function jline(s,   n, i, c, t, j, d, closed, r) {
	n = length(s)
	i = 1
	while (i <= n && err == "") {
		c = substr(s, i, 1)
		if (c == " " || c == "\t" || c == "\r") {
			i++
			continue
		}
		seen = 1
		if (c == "\"") {
			t = ""
			j = i + 1
			closed = 0
			while (j <= n) {
				d = substr(s, j, 1)
				if (d == "\"") {
					closed = 1
					break
				}
				if (d == "\\") {
					t = t substr(s, j, 2)
					j += 2
				} else {
					t = t d
					j++
				}
			}
			if (!closed) {
				syntax()
				return
			}
			i = j + 1
			if (want == "key" || want == "key1") {
				ckey[depth] = t
				want = "colon"
			} else {
				jscalar(t)
			}
		} else if (c == ":") {
			if (want == "colon")
				want = "value"
			else
				syntax()
			i++
		} else if (c == ",") {
			if (want == "more")
				want = (ctype[depth] == "{") ? "key" : "value"
			else
				syntax()
			i++
		} else if (c == "{" || c == "[") {
			jopen(c)
			i++
		} else if (c == "}" || c == "]") {
			jclose(c)
			i++
		} else {
			r = substr(s, i)
			if (match(r, /^-?[0-9]+(\.[0-9]+)?([eE][-+]?[0-9]+)?/) || match(r, /^(true|false|null)/)) {
				jscalar(substr(r, 1, RLENGTH))
				i += RLENGTH
			} else {
				syntax()
				i++
			}
		}
	}
}

# ---- ioreg: an XML property list, its tags one at a time; a text element may run over lines
function xdecode(v) {
	gsub(/&lt;/, "<", v)
	gsub(/&gt;/, ">", v)
	gsub(/&quot;/, "\"", v)
	gsub(/&apos;/, "\047", v)
	gsub(/&amp;/, "\\&", v)
	return v
}
function xrecord(k, v) {
	if (k == "Domain UUID" && depth == 2) {
		RDOM[root] = v
	} else if (k == "BSD Name") {
		if ((root in RBSD) && RBSD[root] != v)
			RBSD2[root] = 1
		RBSD[root] = v
	} else if (k == "IOLocation") {
		if ((root in RLOC) && RLOC[root] != v)
			RLOC2[root] = 1
		RLOC[root] = v
	}
}
function xtag(tag,   name, v) {
	seen = 1
	if (intext != "") {
		if (tag != "/" intext) {
			syntax()
			return
		}
		name = intext
		v = xdecode(xt)
		intext = ""
		xt = ""
		if (name == "key") {
			if (depth == 0 || ctype[depth] != "{" || (want != "key1" && want != "more")) {
				syntax()
				return
			}
			ckey[depth] = v
			want = "value"
		} else {
			if (name == "data")
				gsub(/[ \t\r\n]/, "", v)
			jscalar(v)
		}
		return
	}
	if (substr(tag, 1, 1) == "?" || substr(tag, 1, 1) == "!")
		return
	if (tag ~ /^plist( |$)/) {
		if (inplist)
			syntax()
		inplist = 1
		return
	}
	if (tag == "/plist") {
		if (inplist != 1 || want != "end")
			syntax()
		inplist = 2
		return
	}
	if (inplist != 1) {
		syntax()
		return
	}
	if (tag == "dict" || tag == "array") {
		jopen((tag == "dict") ? "{" : "[")
	} else if (tag == "/dict" || tag == "/array") {
		jclose((tag == "/dict") ? "}" : "]")
	} else if (tag == "dict/" || tag == "array/") {
		jopen((tag == "dict/") ? "{" : "[")
		jclose((tag == "dict/") ? "}" : "]")
	} else if (tag == "key" || tag == "string" || tag == "integer" || tag == "real" || tag == "data" || tag == "date") {
		intext = tag
		xt = ""
	} else if (tag == "string/" || tag == "data/") {
		jscalar("")
	} else if (tag == "true/" || tag == "false/") {
		jscalar(substr(tag, 1, length(tag) - 1))
	} else {
		syntax()
	}
}
function xline(s,   rest, lt, gt) {
	rest = s
	while (rest != "" && err == "") {
		lt = index(rest, "<")
		if (lt == 0) {
			xtext(rest)
			rest = ""
			break
		}
		if (lt > 1)
			xtext(substr(rest, 1, lt - 1))
		rest = substr(rest, lt)
		gt = index(rest, ">")
		if (gt == 0) {
			syntax()
			return
		}
		xtag(substr(rest, 2, gt - 2))
		rest = substr(rest, gt + 1)
	}
	if (intext != "")
		xt = xt "\n"
}
function xtext(t) {
	if (intext != "")
		xt = xt t
	else if (t !~ /^[ \t\r]*$/)
		syntax()
}

# ---- sections
function begin_section(name) {
	ln = 0
	depth = 0
	want = "value"
	seen = 0
	intext = ""
	xt = ""
	inplist = 0
	if (name == "sp") {
		mode = "J"
		base = "sp"
		SRC = SPS
	} else if (name == "ioreg") {
		mode = "X"
		base = "io"
		SRC = IOS
		HAVE_IO = 1
	} else {
		mode = "T"
		SRC = NSS
		HAVE_NS = 1
	}
}
function end_section() {
	if (err != "" || mode == "" || mode == "T")
		return
	if (!seen)
		fail(SRC ": empty")
	else if (mode == "J" && want != "end")
		fail(SRC ": its JSON ends early (line " ln ")")
	else if (mode == "X" && (want != "end" || intext != "" || inplist != 2))
		fail(SRC ": its XML ends early (line " ln ")")
}

BEGIN {
	SPS = ENVIRON["DN_SPS"]
	IOS = ENVIRON["DN_IOS"]
	NSS = ENVIRON["DN_NSS"]
	nsn = 0
}

substr($0, 1, 1) == "\036" {
	end_section()
	begin_section(substr($0, 2))
	next
}

{
	if (err != "")
		next
	ln++
	if (mode == "J")
		jline($0)
	else if (mode == "X")
		xline($0)
	else
		NSL[++nsn] = $0
}

# The routers of system_profiler, their interfaces in the registry or networksetup; out holds the table, printed
# only whole.
function extract(   H, H4, uuid, top, nr, i, b, k, rn, own, far, cab, m, it, rec, j, u, x, r, port, nhp, a, ord,
		    fmt, show, shown_own, shown_far) {
	H = "[0-9A-Fa-f]"
	H4 = H H H H
	uuid = "^" H4 H4 "-" H4 "-" H4 "-" H4 "-" H4 H4 H4 "$"
	top = "sp" SUBSEP "SPThunderboltDataType"
	if (!(top in kind) || kind[top] != "[") {
		fail(SPS ": no SPThunderboltDataType list")
		return
	}
	nr = alen[top]
	if (nr == 0) {
		fail(SPS ": SPThunderboltDataType lists no router (no Thunderbolt port seen)")
		return
	}
	for (i = 0; i < nr; i++) {
		b = top SUBSEP i
		rn = "router " i
		k = b SUBSEP "_name"
		if ((k in val) && val[k] ~ /^[A-Za-z0-9_.-]+$/)
			rn = rn " (" val[k] ")"
		if (!(b in kind) || kind[b] != "{") {
			fail(SPS ": " rn " is not an object")
			return
		}
		k = b SUBSEP "domain_uuid_key"
		if (!(k in val)) {
			fail(SPS ": " rn " has no domain_uuid_key")
			return
		}
		own = val[k]
		if (own !~ uuid) {
			fail(SPS ": " rn ": its domain_uuid_key is not a UUID")
			return
		}
		k = b SUBSEP "receptacle_2_tag"
		if ((k in kind) || (k in val)) {
			fail(SPS ": " rn " has a second receptacle (receptacle_2_tag), as an Intel Mac has: Intel Macs are not supported")
			return
		}
		k = b SUBSEP "receptacle_1_tag"
		if (!(k in kind) || kind[k] != "{") {
			fail(SPS ": " rn " has no receptacle_1_tag")
			return
		}
		k = k SUBSEP "receptacle_id_key"
		if (!(k in val)) {
			fail(SPS ": " rn " has no receptacle_1_tag.receptacle_id_key")
			return
		}
		rec = val[k]
		if (rec !~ /^[0-9][0-9]?[0-9]?$/ || rec + 0 == 0) {
			fail(SPS ": " rn ": its receptacle_1_tag.receptacle_id_key is not a receptacle number (1 to 999)")
			return
		}
		rec = rec + 0
		if (rec in BYREC) {
			fail(SPS ": receptacle " rec " is given by two routers")
			return
		}
		BYREC[rec] = i
		far = "-"
		cab = "none"
		k = b SUBSEP "_items"
		m = 0
		if (k in kind) {
			if (kind[k] != "[") {
				fail(SPS ": " rn ": its _items is not a list")
				return
			}
			m = alen[k]
		} else if (k in val) {
			fail(SPS ": " rn ": its _items is not a list")
			return
		}
		if (m > 1) {
			fail(SPS ": " rn " lists " m " items on its port (_items): one at most expected")
			return
		}
		VEN[i] = ""
		DEVN[i] = ""
		if (m == 1) {
			it = k SUBSEP 0
			if (!(it in kind) || kind[it] != "{") {
				fail(SPS ": " rn ": the item on its port (_items) is not an object")
				return
			}
			k = it SUBSEP "domain_uuid_key"
			if (k in val) {
				far = val[k]
				if (far !~ uuid) {
					fail(SPS ": " rn ": the domain_uuid_key of the host on its port is not a UUID")
					return
				}
				cab = "host"
				if ((it SUBSEP "vendor_name_key") in val)
					VEN[i] = val[it SUBSEP "vendor_name_key"]
				if ((it SUBSEP "device_name_key") in val)
					DEVN[i] = val[it SUBSEP "device_name_key"]
			} else {
				cab = "device"
			}
		}
		REC[i] = rec
		OWN[i] = own
		FAR[i] = far
		CAB[i] = cab
		OWNREC[toupper(own)] = rec
	}

	# the registry: one top entry per router (its local node)
	if (HAVE_IO) {
		if (!("io" in kind) || kind["io"] != "[") {
			fail(IOS ": not a list of registry entries")
			return
		}
		for (j = 0; j < alen["io"]; j++) {
			if (!(j in RDOM))
				continue
			u = toupper(RDOM[j])
			if (u in REG) {
				fail(IOS ": two local nodes have one Domain UUID")
				return
			}
			REG[u] = j
		}
	}

	# networksetup: the source of the interfaces without the registry, else a check of it where it is in English
	nhp = 0
	for (k = 1; k <= nsn; k++) {
		x = NSL[k]
		sub(/[ \t\r]+$/, "", x)
		if (substr(x, 1, 15) != "Hardware Port: ")
			continue
		nhp++
		port = substr(x, 16)
		if (port !~ /^Thunderbolt [0-9][0-9]?[0-9]?$/)
			continue
		r = substr(port, 13) + 0
		if (r in TBSEEN) {
			fail(NSS ": two hardware ports \"Thunderbolt " r "\"")
			return
		}
		TBSEEN[r] = 1
		x = (k < nsn) ? NSL[k + 1] : ""
		sub(/[ \t\r]+$/, "", x)
		TBDEV[r] = (substr(x, 1, 8) == "Device: ") ? substr(x, 9) : ""
	}
	if (HAVE_NS && !HAVE_IO && nhp == 0) {
		fail(NSS ": no \"Hardware Port:\" line")
		return
	}

	for (i = 0; i < nr; i++) {
		r = REC[i]
		if (HAVE_IO) {
			u = toupper(OWN[i])
			if (!(u in REG)) {
				fail(IOS ": no Thunderbolt local node with the domain of receptacle " r " (Domain UUID)")
				return
			}
			j = REG[u]
			if (j in RBSD2) {
				fail(IOS ": two interfaces (BSD Name) below the local node of receptacle " r)
				return
			}
			if (!(j in RBSD)) {
				fail(IOS ": no network interface (BSD Name) below the local node of receptacle " r ": is Thunderbolt IP off? (the provider then names this cable rdmany<N>)")
				return
			}
			if (j in RLOC2) {
				fail(IOS ": two locations (IOLocation) below the local node of receptacle " r)
				return
			}
			if ((j in RLOC) && (RLOC[j] !~ /^[0-9][0-9]?[0-9]?$/ || RLOC[j] + 0 != r)) {
				fail(IOS ": the local node of receptacle " r " is at another location (IOLocation)")
				return
			}
			x = RBSD[j]
			if (x !~ /^[A-Za-z][A-Za-z0-9_.-]*$/) {
				fail(IOS ": the BSD Name below the local node of receptacle " r " is not an interface name")
				return
			}
			if ((r in TBSEEN) && TBDEV[r] != x) {
				fail(NSS ": the hardware port \"Thunderbolt " r "\" is not the interface the I/O Registry gives receptacle " r " (" x "): exo and the provider would name it differently")
				return
			}
		} else {
			if (!(r in TBSEEN)) {
				fail(NSS ": no hardware port \"Thunderbolt " r "\" (the interface of receptacle " r "); on a Mac in another language networksetup translates the port names: capture ioreg.xml too (--help)")
				return
			}
			x = TBDEV[r]
			if (x == "") {
				fail(NSS ": the hardware port \"Thunderbolt " r "\" has no \"Device:\" line after it")
				return
			}
			if (x !~ /^[A-Za-z][A-Za-z0-9_.-]*$/) {
				fail(NSS ": the Device of hardware port \"Thunderbolt " r "\" is not an interface name")
				return
			}
		}
		if (x in IFREC) {
			a = (IFREC[x] < r) ? IFREC[x] " and " r : r " and " IFREC[x]
			fail(SRCIF ": receptacles " a " have one interface")
			return
		}
		IFREC[x] = r
		IF[i] = x
		if (FAR[i] != "-" && (toupper(FAR[i]) in OWNREC))
			CAB[i] = "loop:" OWNREC[toupper(FAR[i])]
	}

	# by receptacle
	for (i = 0; i < nr; i++) {
		for (a = i; a > 0 && REC[ord[a - 1]] > REC[i]; a--)
			ord[a] = ord[a - 1]
		ord[a] = i
	}
	fmt = "%-12s %-10s %-11s %-7s %-36s %s\n"
	out = sprintf(fmt, "# receptacle", "interface", "device", "cable", "own domain (changes at restart)",
		      "far domain (changes at restart)")
	for (a = 0; a < nr; a++) {
		i = ord[a]
		shown_own = OWN[i]
		if (uidform(OWN[i])) {
			shown_own = "not-shown"
			hidden_own = 1
		}
		show = (CAB[i] ~ /^loop:/) || (CAB[i] == "host" && VEN[i] == "Apple Inc." && DEVN[i] ~ /^i?Mac[A-Za-z]*[0-9]+,[0-9]+$/)
		if (FAR[i] == "-") {
			shown_far = "-"
		} else if (show && !uidform(FAR[i])) {
			shown_far = FAR[i]
		} else {
			shown_far = "not-shown"
			hidden_far = 1
		}
		out = out sprintf(fmt, REC[i], IF[i], "rdma_" IF[i], CAB[i], shown_own, shown_far)
	}
	out = out "# receptacle, interface and device follow the port; a Mac\047s domains change at each restart of that Mac (--help)\n"
	if (hidden_far)
		out = out "# not-shown: the far end does not say it is a Mac; its domain may be a stable hardware identifier (--help)\n"
	if (hidden_own)
		out = out "# not-shown (own domain): made from this router\047s UID, a stable hardware identifier\n"
}
function uidform(u) {
	return toupper(u) ~ /-FFFF-FFFFFFFFFFFF$/
}

END {
	end_section()
	SRCIF = HAVE_IO ? IOS : NSS
	if (err == "")
		extract()
	if (err != "") {
		print "error"
		print err
		exit 0
	}
	print "ok"
	printf "%s", out
}
'

set -u
FROM=""
FROM_SET=0
while [ $# -gt 0 ]; do
	case $1 in
	-h|--help) help; exit 0 ;;
	--from)
		[ $# -ge 2 ] || { usage >&2; exit 2; }
		[ -n "$2" ] || { printf '%s\n' "$ME: --from needs a folder" >&2; usage >&2; exit 2; }
		FROM=$2
		FROM_SET=1
		shift 2
		;;
	*) printf '%s\n' "$ME: unknown argument: $1" >&2; usage >&2; exit 2 ;;
	esac
done

HAVE_IO=0
HAVE_NS=0
io=""
ns=""
NS_NOTE=""
if [ "$FROM_SET" = 1 ]; then
	[ -d "$FROM" ] || die "$FROM: no such directory (--from)"
	SPS="$FROM/sp.json ($SP_CMD)"
	IOS="$FROM/ioreg.xml ($IO_CMD)"
	NSS="$FROM/networksetup.txt ($NS_CMD)"
	[ -f "$FROM/sp.json" ] && [ -r "$FROM/sp.json" ] ||
		die "$FROM/sp.json: no such readable file (the output of $SP_CMD): no table printed"
	sp=$(cat < "$FROM/sp.json") || die "$FROM/sp.json: not read: no table printed"
	if [ -f "$FROM/ioreg.xml" ]; then
		io=$(cat < "$FROM/ioreg.xml") || die "$FROM/ioreg.xml: not read: no table printed"
		HAVE_IO=1
	fi
	if [ -f "$FROM/networksetup.txt" ]; then
		ns=$(cat < "$FROM/networksetup.txt") || die "$FROM/networksetup.txt: not read: no table printed"
		HAVE_NS=1
	fi
	[ "$HAVE_IO" = 1 ] || [ "$HAVE_NS" = 1 ] ||
		die "$FROM: neither ioreg.xml ($IO_CMD) nor networksetup.txt ($NS_CMD), which give the interfaces: no table printed"
else
	for c in system_profiler ioreg; do
		command -v "$c" > /dev/null 2>&1 ||
			die "$c not found: this tool reads a Mac's own commands; run it on macOS, or give --from <dir> with captures"
	done
	SPS=$SP_CMD
	IOS=$IO_CMD
	NSS=$NS_CMD
	sp=$(system_profiler SPThunderboltDataType -json 2> /dev/null) || die "$SP_CMD failed (status $?): no table printed"
	io=$($IO_CMD 2> /dev/null) || die "$IO_CMD failed (status $?): no table printed"
	HAVE_IO=1
	# a check only, here: without it the table stands, with a note
	if command -v networksetup > /dev/null 2>&1 && ns=$(networksetup -listallhardwareports 2> /dev/null); then
		HAVE_NS=1
	else
		ns=""
		NS_NOTE="$NS_CMD did not answer: the interfaces were not checked against its port names"
	fi
fi

# The sections are separated by lines that begin with \036: an input that holds that byte is not one of these outputs
# (JSON and XML forbid it raw).
RS=$(printf '\036')
case $sp in *"$RS"*) die "$SPS: a control character (octal 036) in it: not the JSON expected: no table printed" ;; esac
case $io in *"$RS"*) die "$IOS: a control character (octal 036) in it: not the XML expected: no table printed" ;; esac
case $ns in *"$RS"*) die "$NSS: a control character (octal 036) in it: not the text expected: no table printed" ;; esac

res=$(
	{
		printf '\036sp\n'
		printf '%s\n' "$sp"
		if [ "$HAVE_IO" = 1 ]; then
			printf '\036ioreg\n'
			printf '%s\n' "$io"
		fi
		if [ "$HAVE_NS" = 1 ]; then
			printf '\036ns\n'
			printf '%s\n' "$ns"
		fi
	} | DN_SPS=$SPS DN_IOS=$IOS DN_NSS=$NSS LC_ALL=C awk "$PROG"
) || die "awk stopped (status $?): no table printed"
case $res in
ok*)
	printf '%s\n' "$res" | sed 1d
	;;
error*)
	die "$(printf '%s\n' "$res" | sed -n 2p): no table printed"
	;;
*)
	die "awk gave no answer: no table printed"
	;;
esac
[ -z "$NS_NOTE" ] || printf '%s\n' "$ME: note: $NS_NOTE" >&2
if [ "$FROM_SET" = 0 ] && [ -n "${RDMANY_DEVICE_NAMES:-}" ]; then
	printf '%s\n' "$ME: note: RDMANY_DEVICE_NAMES is set here: programs started with it name their devices as it says; the device column is the default" >&2
fi
exit 0
