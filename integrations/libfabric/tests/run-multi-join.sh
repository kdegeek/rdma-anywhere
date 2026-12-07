#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-multi-join.sh - unit tests for salted multi-cable key intersection
# (RDFI_CM_HELLO_MULTI / RDFI_CM_SPROOF_MULTI) and rdmanydv_set_join_devs()
# against the real librdmany-fi.so plug-in (plain and ASan) over TCP loopback,
# using mock_verbs_multi.so (no hardware or kernel module needed).
#
# Scenarios:
#   1. 2-cable intersection (same order)
#   2. Crossed cables (reversed device order on peer -> identical canonical key order)
#   3. 3-node cluster intersection (A<->B 2 cables joined vs A<->C 1 cable redirected)
#   4. 0-match unauthenticated rejection & malformed HELLO_MULTI (0 bytes returned)
#      + raw wire verification of HELLO_MULTI / SPROOF_MULTI / REQUEST / REP under K_join
#   5. Opt-out switches (FI_RDMANY_JOIN=off, RDMANY_JOIN=off, FI_RDMANY_DEVICES pinned)

set -u
: "${LIBFABRIC_LIB:?give LIBFABRIC_LIB}"
: "${PLUGIN_DIR:?give PLUGIN_DIR (directory of librdmany-fi.so)}"
: "${PEER:?give PEER (fi_setup_peer binary)}"
: "${MOCK_LIB:?give MOCK_LIB (mock_verbs_multi.so)}"
PORT=${PORT:-24300}
LOGDIR=${LOGDIR:-/tmp/rdfi-multi-join}
PYTHON=${PYTHON:-python3}
ASAN_ENV=""
if [ -n "${ASAN_LIB:-}" ]; then
	ASAN_ENV="LD_PRELOAD=$ASAN_LIB ASAN_OPTIONS=detect_leaks=0:exitcode=86"
fi

rm -rf "$LOGDIR"
mkdir -p "$LOGDIR"

COMMON="LD_LIBRARY_PATH=$LIBFABRIC_LIB FI_PROVIDER_PATH=$PLUGIN_DIR FI_PROVIDER=rdmany FI_RDMANY_VERBS_LIB=$MOCK_LIB FI_RDMANY_ADDR=127.0.0.1 $ASAN_ENV"

pass=0
fail=0
check() {
	local name=$1 ok=$2 detail=$3
	if [ "$ok" = 0 ]; then
		pass=$((pass + 1))
		echo "PASS  $name: $detail"
	else
		fail=$((fail + 1))
		echo "FAIL  $name: $detail"
	fi
}

# Wait until a TCP port is listening (up to 5 s)
wait_port() {
	local p=$1
	"$PYTHON" - "$p" <<'EOF'
import socket, sys, time
port = int(sys.argv[1])
end = time.time() + 5.0
while time.time() < end:
    s = socket.socket()
    try:
        s.connect(("127.0.0.1", port))
        s.close()
        sys.exit(0)
    except OSError:
        s.close()
        time.sleep(0.05)
sys.exit(1)
EOF
}

# Wait for log file to contain a substring (up to 5 s)
wait_log() {
	local file=$1 pat=$2
	for _ in $(seq 1 100); do
		if grep -qF "$pat" "$file" 2>/dev/null; then
			return 0
		fi
		sleep 0.05
	done
	return 1
}

# Cable UUID pairs (canonical keys: K0 < K1 < K2)
A0="11111111-1111-1111-1111-111111111111"
B0="22222222-2222-2222-2222-222222222222"
A1="33333333-3333-3333-3333-333333333333"
B1="44444444-4444-4444-4444-444444444444"
AC="55555555-5555-5555-5555-555555555555"
CA="66666666-6666-6666-6666-666666666666"

# Helper: dial with mock verbs (note: mock verbs does not deliver IB SEND completions,
# so fi_setup_peer send establishes the full TCP CM handshake, calls RTR, and times out on send;
# we wait for RTR in both MOCK_JOIN_LOG files and then stop cleanly).
run_pair() {
	local dir=$1 port=$2 cables_s=$3 cables_c=$4 extra_s=$5 extra_c=$6
	mkdir -p "$dir"
	env $COMMON MOCK_HOST_ID=1 MOCK_CABLES="$cables_s" MOCK_JOIN_LOG="$dir/s.join" $extra_s \
		timeout 15 "$PEER" sink "$port" 10 > "$dir/s.log" 2>&1 &
	local sp=$!
	sleep 0.5
	env $COMMON MOCK_HOST_ID=2 MOCK_CABLES="$cables_c" MOCK_JOIN_LOG="$dir/c.join" $extra_c \
		timeout 3 "$PEER" send 127.0.0.1 "$port" 64 > "$dir/c.log" 2>&1 &
	local cp=$!
	wait_log "$dir/s.join" "RTR " || true
	wait_log "$dir/c.join" "RTR " || true
	sleep 0.2
	kill "$cp" "$sp" 2>/dev/null || true
	wait "$cp" 2>/dev/null || true
	wait "$sp" 2>/dev/null || true
}

# ---- 1. 2-cable intersection (same order) ----
D=$LOGDIR/two-cable
run_pair "$D" "$PORT" \
	"rdmany0:$A0:$B0;rdmany1:$A1:$B1" \
	"rdmany0:$B0:$A0;rdmany1:$B1:$A1" \
	"" ""
ok=1
if grep -q "SET_JOIN n=2 devs=rdmany0+rdmany1" "$D/s.join" 2>/dev/null && \
   grep -q "SET_JOIN n=2 devs=rdmany0+rdmany1" "$D/c.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=2" "$D/s.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=2" "$D/c.join" 2>/dev/null && \
   grep -q "rdmany: auto-joined rdmany0+rdmany1 (2 cables)" "$D/s.log" 2>/dev/null && \
   grep -q "rdmany: auto-joined rdmany0+rdmany1 (2 cables)" "$D/c.log" 2>/dev/null && \
   ! grep -q "AddressSanitizer" "$D"/*.log 2>/dev/null; then
	ok=0
fi
check "two-cable-intersection" "$ok" "s=[$(tr '\n' ';' < "$D/s.join" 2>/dev/null)] c=[$(tr '\n' ';' < "$D/c.join" 2>/dev/null)]"

# ---- 2. Crossed cables (reversed device order on client) ----
D=$LOGDIR/crossed
run_pair "$D" "$((PORT + 1))" \
	"rdmany0:$A0:$B0;rdmany1:$A1:$B1" \
	"rdmany0:$B1:$A1;rdmany1:$B0:$A0" \
	"" ""
ok=1
# Canonical key order is K0 (A0|B0) < K1 (A1|B1):
# On listener: K0=rdmany0, K1=rdmany1 -> rdmany0+rdmany1
# On client:   K0=rdmany1, K1=rdmany0 -> rdmany1+rdmany0
if grep -q "SET_JOIN n=2 devs=rdmany0+rdmany1" "$D/s.join" 2>/dev/null && \
   grep -q "SET_JOIN n=2 devs=rdmany1+rdmany0" "$D/c.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=2" "$D/s.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=2" "$D/c.join" 2>/dev/null && \
   grep -q "rdmany: auto-joined rdmany0+rdmany1 (2 cables)" "$D/s.log" 2>/dev/null && \
   grep -q "rdmany: auto-joined rdmany1+rdmany0 (2 cables)" "$D/c.log" 2>/dev/null && \
   ! grep -q "AddressSanitizer" "$D"/*.log 2>/dev/null; then
	ok=0
fi
check "crossed-cables-canonical-order" "$ok" "s=[$(tr '\n' ';' < "$D/s.join" 2>/dev/null)] c=[$(tr '\n' ';' < "$D/c.join" 2>/dev/null)]"

# ---- 3. 3-node cluster: Host A has cables to B (rdmany0, rdmany2) and C (rdmany1) ----
# 3a. A <-> B (intersects to 2 cables: rdmany0+rdmany2 on A, rdmany0+rdmany1 on B)
D=$LOGDIR/3node-ab
run_pair "$D" "$((PORT + 2))" \
	"rdmany0:$B0:$A0;rdmany1:$B1:$A1" \
	"rdmany0:$A0:$B0;rdmany1:$AC:$CA;rdmany2:$A1:$B1" \
	"" ""
ok=1
if grep -q "SET_JOIN n=2 devs=rdmany0+rdmany1" "$D/s.join" 2>/dev/null && \
   grep -q "SET_JOIN n=2 devs=rdmany0+rdmany2" "$D/c.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=2" "$D/s.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=2" "$D/c.join" 2>/dev/null && \
   ! grep -q "AddressSanitizer" "$D"/*.log 2>/dev/null; then
	ok=0
fi
check "3node-A-to-B-2cables" "$ok" "B=[$(tr '\n' ';' < "$D/s.join" 2>/dev/null)] A=[$(tr '\n' ';' < "$D/c.join" 2>/dev/null)]"

# 3b. A <-> C (C only has 1 cable K_AC; A opened rdmany0 which faces B, redirects ctx to rdmany1!)
D=$LOGDIR/3node-ac
run_pair "$D" "$((PORT + 3))" \
	"rdmany0:$CA:$AC" \
	"rdmany0:$A0:$B0;rdmany1:$AC:$CA;rdmany2:$A1:$B1" \
	"" ""
ok=1
if grep -q "SET_JOIN n=1 devs=rdmany1" "$D/c.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=1" "$D/c.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=0" "$D/s.join" 2>/dev/null && \
   ! grep -q "auto-joined" "$D/c.log" 2>/dev/null && \
   ! grep -q "auto-joined" "$D/s.log" 2>/dev/null && \
   ! grep -q "AddressSanitizer" "$D"/*.log 2>/dev/null; then
	ok=0
fi
check "3node-A-to-C-1cable-redirect" "$ok" "C=[$(tr '\n' ';' < "$D/s.join" 2>/dev/null)] A=[$(tr '\n' ';' < "$D/c.join" 2>/dev/null)]"

# ---- 4. Wire-level protocol & 0-match unauthenticated rejection (zero oracle) ----
D=$LOGDIR/wire
mkdir -p "$D"
PWIRE=$((PORT + 4))
env $COMMON MOCK_HOST_ID=1 MOCK_CABLES="rdmany0:$A0:$B0;rdmany1:$A1:$B1" MOCK_JOIN_LOG="$D/s.join" \
	timeout 20 "$PEER" sink "$PWIRE" 15 > "$D/s.log" 2>&1 &
SP=$!
sleep 0.5

"$PYTHON" - "$PWIRE" "$A0|$B0" "$A1|$B1" > "$D/wire.out" 2>&1 <<'PYEOF'
import hashlib, hmac, os, socket, struct, sys

port = int(sys.argv[1])
k0 = sys.argv[2]
k1 = sys.argv[3]
MAGIC = 0x49464452
VER = 4
T_CHALLENGE, T_HELLO, T_SPROOF, T_REQUEST, T_REP, T_HELLO_MULTI, T_SPROOF_MULTI = 1, 2, 3, 4, 5, 6, 7

def recv_exact(s, n):
    buf = b""
    while len(buf) < n:
        chunk = s.recv(n - len(buf))
        if not chunk:
            break
        buf += chunk
    return buf

def tag_multi(key, ns, nc, end_c, flags=0):
    return hmac.new(key.encode(), b"rdfi4 multi" + ns + nc + bytes([end_c, flags]), hashlib.sha256).digest()[:16]

def build_hello_multi(nc, entries, flags=0, count=None, res=b"\x00"*6, trail=None):
    if count is None:
        count = len(entries)
    hdr = struct.pack("<IHH", MAGIC, VER, T_HELLO_MULTI)
    body = nc + bytes([flags, count]) + res
    for i in range(8):
        if i < len(entries):
            e_end, e_res, e_tag = entries[i]
            body += bytes([e_end]) + e_res + e_tag
        elif trail is not None and i == len(entries):
            body += trail
        else:
            body += b"\x00" * 24
    msg = hdr + body
    assert len(msg) == 224
    return msg

def expect_zero_bytes(desc, build_fn):
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    ch = recv_exact(s, 32)
    assert len(ch) == 32, f"{desc}: expected 32B challenge, got {len(ch)}"
    magic, ver, typ = struct.unpack("<IHH", ch[:8])
    assert (magic, ver, typ) == (MAGIC, VER, T_CHALLENGE)
    ns = ch[8:24]
    payload = build_fn(ns)
    s.sendall(payload)
    s.settimeout(2.0)
    try:
        resp = s.recv(64)
    except ConnectionResetError:
        resp = b""
    s.close()
    assert len(resp) == 0, f"{desc}: expected 0 bytes, got {len(resp)}"
    print(f"WIRE_OK {desc}")

# 4a. 0-match wrong keys -> 0 bytes returned (no oracle)
expect_zero_bytes("0-match-wrong-keys", lambda ns: build_hello_multi(
    os.urandom(16),
    [(2, b"\x00"*7, b"\xaa"*16), (2, b"\x00"*7, b"\xbb"*16)]
))

# 4b. Same-end tag (listener is end 1 on both K0 and K1, client claims end 1) -> 0 bytes
expect_zero_bytes("same-end-rejected", lambda ns: (
    lambda nc: build_hello_multi(nc, [(1, b"\x00"*7, tag_multi(k0, ns, nc, 1))])
)(os.urandom(16)))

# 4c. Duplicate valid cable in two entries -> 0 bytes
expect_zero_bytes("duplicate-cable-rejected", lambda ns: (
    lambda nc: build_hello_multi(nc, [
        (2, b"\x00"*7, tag_multi(k0, ns, nc, 2)),
        (2, b"\x00"*7, tag_multi(k0, ns, nc, 2)),
    ])
)(os.urandom(16)))

# 4d. Nonzero flags -> 0 bytes
expect_zero_bytes("nonzero-flags", lambda ns: build_hello_multi(
    os.urandom(16), [(2, b"\x00"*7, b"\x00"*16)], flags=1
))

# 4e. count=0 -> 0 bytes
expect_zero_bytes("zero-count", lambda ns: build_hello_multi(
    os.urandom(16), [], count=0
))

# 4f. Nonzero trailing unused entry -> 0 bytes
expect_zero_bytes("nonzero-trailing-entry", lambda ns: (
    lambda nc: build_hello_multi(nc, [(2, b"\x00"*7, tag_multi(k0, ns, nc, 2))], trail=b"\x01" + b"\x00"*23)
)(os.urandom(16)))

# 4g. Extra pipelined byte after HELLO_MULTI -> 0 bytes
expect_zero_bytes("extra-byte-after-hello-multi", lambda ns: (
    lambda nc: build_hello_multi(nc, [(2, b"\x00"*7, tag_multi(k0, ns, nc, 2))]) + b"\x00"
)(os.urandom(16)))

# 4h. Valid 2-cable HELLO_MULTI in reversed order (entry 0 = K1, entry 1 = K0, entry 2 = bogus)
#     -> listener must return SPROOF_MULTI with match_mask = 0x3 and proof_s under K_join(K0, K1),
#     and accept REQUEST under K_join and return REP under K_join!
s = socket.create_connection(("127.0.0.1", port), timeout=5)
ch = recv_exact(s, 32)
assert len(ch) == 32
ns = ch[8:24]
nc = os.urandom(16)
hm = build_hello_multi(nc, [
    (2, b"\x00"*7, tag_multi(k1, ns, nc, 2)),
    (2, b"\x00"*7, tag_multi(k0, ns, nc, 2)),
    (2, b"\x00"*7, b"\xff"*16),
])
s.sendall(hm)
spm = recv_exact(s, 32)
assert len(spm) == 32, f"expected 32B SPROOF_MULTI, got {len(spm)}"
magic, ver, typ, mask, res = struct.unpack("<IHHII", spm[:16])
assert (magic, ver, typ, mask, res) == (MAGIC, VER, T_SPROOF_MULTI, 0x3, 0), f"bad spm hdr: {(magic, ver, typ, mask, res)}"
kjoin = hashlib.sha256(f"rdfi4 join|{k0}|{k1}".encode()).hexdigest()
want_proof = hmac.new(kjoin.encode(), b"rdfi4 server multi" + nc + ns + struct.pack("<I", 0x3), hashlib.sha256).digest()[:16]
assert spm[16:32] == want_proof, "proof_s mismatch"

# Send signed REQUEST under K_join with end_c = 2 (client's end on canonical first cable K0)
gid = bytes([0xfe, 0x80] + [0]*12 + [9, 1])
body = struct.pack("<iIIIQ16sHH4s8s32sII",
    0, 777, 65536, 32, 0x12345678, gid,
    2, socket.htons(55555), socket.inet_aton("127.0.0.1"), b"\x00"*8,
    b"rdmany0\x00" + b"\x00"*24, 1, 0) + gid + b"\x00"*48
assert len(body) == 160
mac_c = hmac.new(kjoin.encode(), b"rdfi4 request" + ns + nc + bytes([2]) + body, hashlib.sha256).digest()[:16]
req = struct.pack("<IHH", MAGIC, VER, T_REQUEST) + mac_c + body
assert len(req) == 184
s.sendall(req)
rep = recv_exact(s, 184)
assert len(rep) == 184, f"expected 184B REP, got {len(rep)}"
rmagic, rver, rtyp = struct.unpack("<IHH", rep[:8])
assert (rmagic, rver, rtyp) == (MAGIC, VER, T_REP)
want_mac_s = hmac.new(kjoin.encode(), b"rdfi4 reply" + nc + ns + bytes([1]) + rep[24:], hashlib.sha256).digest()[:16]
assert rep[8:24] == want_mac_s, "REP mac_s mismatch under K_join"
s.close()
print("WIRE_OK valid-multi-kjoin-full-handshake")
PYEOF
WRC=$?
kill "$SP" 2>/dev/null || true
wait "$SP" 2>/dev/null || true
ok=1
if [ "$WRC" = 0 ] && grep -q "WIRE_OK valid-multi-kjoin-full-handshake" "$D/wire.out" && \
   grep -q "SET_JOIN n=2 devs=rdmany0+rdmany1" "$D/s.join" 2>/dev/null && \
   ! grep -q "AddressSanitizer" "$D/s.log" 2>/dev/null; then
	ok=0
fi
check "wire-0match-malformed-and-kjoin" "$ok" "$(tr '\n' '; ' < "$D/wire.out")"

# ---- 5. Opt-out switches ----
# 5a. FI_RDMANY_JOIN=off
D=$LOGDIR/optout-fi
run_pair "$D" "$((PORT + 5))" \
	"rdmany0:$A0:$B0;rdmany1:$A1:$B1" \
	"rdmany0:$B0:$A0;rdmany1:$B1:$A1" \
	"FI_RDMANY_JOIN=off" "FI_RDMANY_JOIN=off"
ok=1
if grep -q "RTR dev=rdmany0 join_n=0" "$D/s.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=0" "$D/c.join" 2>/dev/null && \
   ! grep -q "SET_JOIN" "$D/s.join" 2>/dev/null && \
   ! grep -q "SET_JOIN" "$D/c.join" 2>/dev/null && \
   ! grep -q "auto-joined" "$D"/*.log 2>/dev/null && \
   ! grep -q "AddressSanitizer" "$D"/*.log 2>/dev/null; then
	ok=0
fi
check "optout-FI_RDMANY_JOIN=off" "$ok" "s=[$(tr '\n' ';' < "$D/s.join" 2>/dev/null)] c=[$(tr '\n' ';' < "$D/c.join" 2>/dev/null)]"

# 5b. RDMANY_JOIN=off
D=$LOGDIR/optout-rdmany
run_pair "$D" "$((PORT + 6))" \
	"rdmany0:$A0:$B0;rdmany1:$A1:$B1" \
	"rdmany0:$B0:$A0;rdmany1:$B1:$A1" \
	"RDMANY_JOIN=off" "RDMANY_JOIN=off"
ok=1
if grep -q "RTR dev=rdmany0 join_n=0" "$D/s.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=0" "$D/c.join" 2>/dev/null && \
   ! grep -q "SET_JOIN" "$D/s.join" 2>/dev/null && \
   ! grep -q "SET_JOIN" "$D/c.join" 2>/dev/null && \
   ! grep -q "AddressSanitizer" "$D"/*.log 2>/dev/null; then
	ok=0
fi
check "optout-RDMANY_JOIN=off" "$ok" "s=[$(tr '\n' ';' < "$D/s.join" 2>/dev/null)] c=[$(tr '\n' ';' < "$D/c.join" 2>/dev/null)]"

# 5c. FI_RDMANY_DEVICES pinned to single device
D=$LOGDIR/optout-pin
run_pair "$D" "$((PORT + 7))" \
	"rdmany0:$A0:$B0;rdmany1:$A1:$B1" \
	"rdmany0:$B0:$A0;rdmany1:$B1:$A1" \
	"FI_RDMANY_DEVICES=rdmany0" "FI_RDMANY_DEVICES=rdmany0"
ok=1
if grep -q "RTR dev=rdmany0 join_n=0" "$D/s.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=0" "$D/c.join" 2>/dev/null && \
   ! grep -q "SET_JOIN" "$D/s.join" 2>/dev/null && \
   ! grep -q "SET_JOIN" "$D/c.join" 2>/dev/null && \
   ! grep -q "AddressSanitizer" "$D"/*.log 2>/dev/null; then
	ok=0
fi
check "optout-FI_RDMANY_DEVICES-single" "$ok" "s=[$(tr '\n' ';' < "$D/s.join" 2>/dev/null)] c=[$(tr '\n' ';' < "$D/c.join" 2>/dev/null)]"

# ---- 6. A2 regression: 1-cable client whose end matches listener's dev0 end ----
# Listener has dev0=K0 (end 1: A0<B0) and dev1=K1 (end 2: B1>A1).
# Client has ONLY 1 cable dev0=K1 (end 1: A1<B1), same end number (1) as listener's dev0!
# With HELLO_MULTI count 1, client and listener match on K1 and listener redirects to rdmany1.
D=$LOGDIR/a2-1cable-same-end
run_pair "$D" "$((PORT + 8))" \
	"rdmany0:$A0:$B0;rdmany1:$B1:$A1" \
	"rdmany0:$A1:$B1" \
	"" ""
ok=1
if grep -q "SET_JOIN n=1 devs=rdmany1" "$D/s.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=1" "$D/s.join" 2>/dev/null && \
   grep -q "RTR dev=rdmany0 join_n=0" "$D/c.join" 2>/dev/null && \
   ! grep -q "same end of the cable" "$D/c.log" 2>/dev/null && \
   ! grep -q "AddressSanitizer" "$D"/*.log 2>/dev/null; then
	ok=0
fi
check "a2-1cable-client-same-end-as-listener-dev0" "$ok" "s=[$(tr '\n' ';' < "$D/s.join" 2>/dev/null)] c=[$(tr '\n' ';' < "$D/c.join" 2>/dev/null)]"

# ---- 7. A1 regression: once bound to {K0,K1}, listener refuses mismatched sets {K0} or {K2} ----
D=$LOGDIR/a1-bound-set-lock
mkdir -p "$D"
PA1=$((PORT + 9))
env $COMMON MOCK_HOST_ID=1 MOCK_CABLES="rdmany0:$A0:$B0;rdmany1:$A1:$B1;rdmany2:$AC:$CA" \
	MOCK_JOIN_LOG="$D/s.join" timeout 20 "$PEER" sink "$PA1" 15 > "$D/s.log" 2>&1 &
SP=$!
sleep 0.5

"$PYTHON" - "$PA1" "$A0|$B0" "$A1|$B1" "$AC|$CA" > "$D/a1.out" 2>&1 <<'PYEOF'
import hashlib, hmac, os, socket, struct, sys

port = int(sys.argv[1])
k0, k1, k2 = sys.argv[2], sys.argv[3], sys.argv[4]
MAGIC, VER = 0x49464452, 4
T_CHALLENGE, T_REQUEST, T_REP, T_HELLO_MULTI, T_SPROOF_MULTI = 1, 4, 5, 6, 7

def recv_exact(s, n):
    buf = b""
    while len(buf) < n:
        c = s.recv(n - len(buf))
        if not c:
            break
        buf += c
    return buf

def tag_multi(key, ns, nc, end_c):
    return hmac.new(key.encode(), b"rdfi4 multi" + ns + nc + bytes([end_c, 0]), hashlib.sha256).digest()[:16]

def build_hm(nc, entries):
    body = nc + bytes([0, len(entries)]) + b"\x00"*6
    for i in range(8):
        if i < len(entries):
            body += bytes([entries[i][0]]) + b"\x00"*7 + entries[i][1]
        else:
            body += b"\x00"*24
    return struct.pack("<IHH", MAGIC, VER, T_HELLO_MULTI) + body

def handshake_ok(keys, desc, src_port):
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    ch = recv_exact(s, 32)
    assert len(ch) == 32
    ns = ch[8:24]
    nc = os.urandom(16)
    s.sendall(build_hm(nc, [(2, tag_multi(k, ns, nc, 2)) for k in keys]))
    spm = recv_exact(s, 32)
    assert len(spm) == 32, f"{desc}: expected 32B SPROOF_MULTI, got {len(spm)}"
    kjoin = hashlib.sha256(("rdfi4 join|" + "|".join(keys)).encode()).hexdigest() if len(keys) > 1 else keys[0]
    gid = bytes([0xfe, 0x80] + [0]*12 + [9, 1])
    body = struct.pack("<iIIIQ16sHH4s8s32sII",
        0, 777 + src_port, 65536, 32, 0x12340000 + src_port, gid,
        2, socket.htons(src_port), socket.inet_aton("127.0.0.1"), b"\x00"*8,
        b"rdmany0\x00" + b"\x00"*24, 1, 0) + gid + b"\x00"*48
    mac_c = hmac.new(kjoin.encode(), b"rdfi4 request" + ns + nc + bytes([2]) + body, hashlib.sha256).digest()[:16]
    s.sendall(struct.pack("<IHH", MAGIC, VER, T_REQUEST) + mac_c + body)
    rep = recv_exact(s, 184)
    assert len(rep) == 184, f"{desc}: expected 184B REP, got {len(rep)}"
    s.close()
    print(f"A1_OK {desc}")

def handshake_refused(keys, desc):
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    ch = recv_exact(s, 32)
    assert len(ch) == 32
    ns = ch[8:24]
    nc = os.urandom(16)
    s.sendall(build_hm(nc, [(2, tag_multi(k, ns, nc, 2)) for k in keys]))
    s.settimeout(2.0)
    try:
        resp = s.recv(64)
    except ConnectionResetError:
        resp = b""
    s.close()
    assert len(resp) == 0, f"{desc}: expected 0B refusal, got {len(resp)}"
    print(f"A1_OK {desc}")

# 1. First connection binds listener's domain to {K0, K1}
handshake_ok([k0, k1], "bind-k0-k1", 55601)
# 2. Subset {K0} must be refused at set-up
handshake_refused([k0], "refuse-subset-k0")
# 3. Different cable {K2} must be refused at set-up
handshake_refused([k2], "refuse-other-k2")
# 4. Same bound set {K0, K1} continues to be served
handshake_ok([k0, k1], "accept-same-k0-k1", 55602)
PYEOF
A1RC=$?
kill "$SP" 2>/dev/null || true
wait "$SP" 2>/dev/null || true
ok=1
if [ "$A1RC" = 0 ] && grep -q "A1_OK accept-same-k0-k1" "$D/a1.out" && \
   grep -q "A1_OK refuse-subset-k0" "$D/a1.out" && \
   grep -q "A1_OK refuse-other-k2" "$D/a1.out" && \
   ! grep -q "AddressSanitizer" "$D/s.log" 2>/dev/null; then
	ok=0
fi
check "a1-bound-domain-refuses-mismatched-set" "$ok" "$(tr '\n' '; ' < "$D/a1.out")"

echo "multi-join: $pass passed, $fail failed ($LOGDIR)"
[ "$fail" = 0 ] && { echo "SERIES PASS"; exit 0; }
echo "SERIES FAIL"; exit 1
