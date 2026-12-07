#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-mutation.sh <setup|header> [batches] [per batch] [seed] - valid messages with one field changed at random, sent at
# a receiver of this provider (a testing build under the address sanitizer), in batches; after each batch a good
# client must be served by the same receiver (fi_setup_peer sink, which ends at a message that begins with "STOP").
# On the engine's simulated cable (no device).
#
#   setup   set-up exchanges of version 4 (the client proves first) under the simulated cable's key: half of them carry
#           a real client's request (its REQUEST captured once, from fi_setup_peer send dialling proof_forger.py's
#           listener that holds the key), half a forged one (proof_forger.py's); in 7 of 10 one of the request body's
#           eleven fields is changed (a random value, 0, all ones, one more or one less, or one bit flipped) and mac_c
#           computed over it, so that it meets the field checks; in 1 of 10 one byte of the REQUEST anywhere after
#           mac_c; in 1 of 10 a field of the HELLO (its header, end, flags, a reserved byte); in 1 of 10 a wrong tag_c.
#           Each on a connection of its own; the reply, if any, is read.
#   header  message headers: the receiver changes one field of each of the first <per batch> segments it receives
#           (FI_RDMANY_TEST_MUTATE_RX=<seed>:<n>: version, operation, flags, acknowledged id, size, tag, data, or
#           the length cut) while fi_setup_peer stream sends 8 B to 200,000 B messages; when the count is spent
#           ("header mutations done"), the stream is stopped and the good client sends.
#
# A batch passes when the good client's send completes, the receiver ends on its end mark, and no process of the
# batch has a sanitizer report or a crash. Defaults: 6 batches of 500, seed 1.
# Environment: LIBFABRIC_LIB, TESTING_PLUGIN_DIR (an ASan build with TESTING=1), ENGINE_LIB, ASAN_LIB, PEER (the
# fi_setup_peer binary), PORT (default 9480), LOGDIR (/tmp/rdfi-mutation), SIM_TMP (/dev/shm), PYTHON (python3),
# SINK_ENV (more VAR=value words for the receiver alone, e.g. RDMANY_CONNECT_TIMEOUT_MS=2000: the engine's wait for a
# window toward a peer that never comes, 30 s by default, which a forged request naming a GID with no process behind it
# holds the set-up thread in).
set -u
mode=${1:-setup}
case $mode in setup|header) ;; *) echo "run-mutation.sh: setup or header" >&2; exit 2 ;; esac
B=${2:-6} NB=${3:-500} SEED=${4:-1}
: "${LIBFABRIC_LIB:?}" "${TESTING_PLUGIN_DIR:?}" "${ENGINE_LIB:?}" "${ASAN_LIB:?}" "${PEER:?}"
PORT=${PORT:-9480} LOGDIR=${LOGDIR:-/tmp/rdfi-mutation} SIM_TMP=${SIM_TMP:-/dev/shm} PYTHON=${PYTHON:-python3}
mkdir -p "$LOGDIR"
COMMON="LD_LIBRARY_PATH=$LIBFABRIC_LIB FI_PROVIDER_PATH=$TESTING_PLUGIN_DIR FI_PROVIDER=rdmany FI_RDMANY_VERBS_LIB=$ENGINE_LIB"
COMMON="$COMMON RDMANY_DESIGNATED=127.0.0.1 FI_RDMANY_ADDR=127.0.0.1 LD_PRELOAD=$ASAN_LIB FI_LOG_LEVEL=warn FI_LOG_PROV=rdmany"
COMMON="$COMMON ASAN_OPTIONS=detect_leaks=0:exitcode=86 RDMANY_SIM_GROUP=1,2"
pass=0; fail=0

FORGER_DIR=$(cd "$(dirname "$0")" && pwd)
capture() {	# sim dir, out prefix: a real client's HELLO and REQUEST, through a listener that holds the key
	"$PYTHON" -I "$FORGER_DIR/proof_forger.py" listen $((PORT + 1)) capture --key rdmany-sim:0 --out "$2" --secs 20 \
		> "$2.listener.txt" 2>&1 &
	local lp=$!
	sleep 0.5
	env $COMMON RDMANY_SIM="$1:2" timeout 30 "$PEER" send 127.0.0.1 $((PORT + 1)) 8 > "$2.client.txt" 2>&1
	wait $lp
	[ "$(stat -c %s "$2.request" 2>/dev/null)" = 184 ] && grep -q 'tag_c ok) and a request of 184 bytes (mac_c ok)' "$2.listener.txt"
}

fuzz_setup() {	# captured prefix, count, seed -> the exchanges; prints a summary line
	"$PYTHON" -I - "$PORT" "$1" "$2" "$3" "$FORGER_DIR" <<'EOF'
import os, random, socket, struct, sys
port, cap, n, seed = int(sys.argv[1]), open(sys.argv[2] + ".request", "rb").read()[24:184], int(sys.argv[3]), int(sys.argv[4])
sys.path.insert(0, sys.argv[5])
import proof_forger as F
KEY = "rdmany-sim:0"
rnd = random.Random(seed)
widths = {"I": 32, "H": 16, "i": 32, "Q": 64}
CODES = [c for c in F.BODY[1:] if not c.isdigit()]
def mutate_body(b):
    f = list(struct.unpack(F.BODY, b))
    i = rnd.randrange(len(f))
    code = CODES[i]
    if code == "s":
        x = bytearray(f[i]); x[rnd.randrange(len(x))] ^= 1 << rnd.randrange(8)
        if rnd.random() < 0.3: x = bytearray(rnd.randbytes(len(x)))
        f[i] = bytes(x)
    else:
        w = widths[code]; lo, hi = (-(1 << 31), (1 << 31) - 1) if code == "i" else (0, (1 << w) - 1)
        v = [rnd.randint(lo, hi), 0, hi, f[i] + 1, f[i] - 1, f[i] ^ (1 << rnd.randrange(w))][rnd.randrange(6)]
        f[i] = min(max(v, lo), hi)
    return struct.pack(F.BODY, *f), "body field %d" % i
def recv_n(s, k, t):
    s.settimeout(t); r = b""
    try:
        while len(r) < k:
            x = s.recv(k - len(r))
            if not x: break
            r += x
    except OSError: pass
    return r
replies = {}; closed = {}; errors = 0
for k in range(n):
    body = cap if k % 2 else F.body()
    kind = rnd.random()
    nc = os.urandom(16)
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=2)
        ch = recv_n(s, 32, 2.0)
        if len(ch) != 32:
            s.close(); closed["no challenge"] = closed.get("no challenge", 0) + 1; continue
        ns, end_s = ch[8:24], ch[24]
        h = F.hello_msg(ns, nc, KEY, end_s=end_s)
        if 0.8 <= kind < 0.9:		# a field of the HELLO
            x = bytearray(h); j = rnd.choice([4, 5, 6, 7, 24, 25, 26, 31]); x[j] = rnd.randrange(256); h = bytes(x)
        elif kind >= 0.9:		# a wrong tag_c
            h = h[:32] + os.urandom(16)
        s.sendall(h)
        sp = recv_n(s, 24, 2.0)
        if len(sp) != 24:
            s.close(); closed["after the hello"] = closed.get("after the hello", 0) + 1; continue
        if kind < 0.7:
            body, what = mutate_body(body)
        m = F.hdr(F.REQUEST) + F.mac_c(KEY, ns, nc, F.MY_END, body) + body
        if 0.7 <= kind < 0.8:
            x = bytearray(m); x[rnd.randrange(len(x))] = rnd.randrange(256); m = bytes(x)
        s.sendall(m)
        r = recv_n(s, 184, 2.0)
        s.close()
        if len(r) == 184:
            st = struct.unpack("<i", r[24:28])[0]; replies[st] = replies.get(st, 0) + 1
        else:
            closed["after the request"] = closed.get("after the request", 0) + 1
    except OSError:
        errors += 1
print("fuzz: %d exchanges: replies by status %s, closed without a reply %s, connection errors %d" %
      (n, dict(sorted(replies.items())), dict(sorted(closed.items())), errors))
EOF
}

reports() { cat "$@" 2>/dev/null | grep -c -E 'ERROR: AddressSanitizer|Segmentation fault|core dumped'; }

for ((b = 0; b < B; b++)); do
	o=$LOGDIR/$mode-$b d=$SIM_TMP/rdfi-mut-$$-$b
	rm -rf "$o" "$d"; mkdir -p "$o" "$d"
	extra=
	if [ $mode = setup ]; then
		if ! capture "$d" "$o/captured"; then
			fail=$((fail + 1)); echo "FAIL  batch $b: no request captured ($o)"; rm -rf "$d"; continue
		fi
	else
		extra="FI_RDMANY_TEST_MUTATE_RX=$((SEED * 1000 + b)):$NB"
	fi
	env $COMMON $extra ${SINK_ENV:-} RDMANY_SIM="$d:1" timeout 400 "$PEER" sink "$PORT" 300 > "$o/sink.txt" 2>&1 &
	sp=$!
	sleep 1
	if [ $mode = setup ]; then
		fuzz_setup "$o/captured" "$NB" $((SEED * 1000 + b)) > "$o/fuzz.txt" 2>&1
	else
		env $COMMON RDMANY_SIM="$d:2" "$PEER" stream 127.0.0.1 "$PORT" $((NB * 4)) > "$o/stream.txt" 2>&1 &
		tp=$!
		t0=$(date +%s)
		until grep -q 'header mutations done' "$o/sink.txt" || ! kill -0 $tp 2>/dev/null || [ $(( $(date +%s) - t0 )) -ge 240 ]; do
			sleep 0.5
		done
		kill -TERM $tp 2>/dev/null; wait $tp 2>/dev/null; echo "stream status $?" >> "$o/stream.txt"
	fi
	sleep 3	# the set-ups the batch left are closed by then
	env $COMMON RDMANY_SIM="$d:2" timeout 60 "$PEER" send 127.0.0.1 "$PORT" 4096 > "$o/good.txt" 2>&1
	gst=$?
	wait $sp; sst=$?
	rm -rf "$d"
	r=$(reports "$o"/*.txt)
	what=$( [ $mode = setup ] && cat "$o/fuzz.txt" || { grep -o 'header mutations done.*' "$o/sink.txt"; head -1 "$o/stream.txt"; } )
	if [ $gst = 0 ] && [ $sst = 0 ] && [ "$r" = 0 ] && { [ $mode = setup ] || grep -q 'mutations done' "$o/sink.txt"; }; then
		pass=$((pass + 1)); echo "PASS  batch $b: good client $gst, receiver $sst; $(echo "$what" | tr '\n' ' ' | cut -c1-300)"
	else
		fail=$((fail + 1)); echo "FAIL  batch $b: good client $gst, receiver $sst, reports $r; $(echo "$what" | tr '\n' ' ' | cut -c1-300) ($o)"
	fi
done
echo "passed $pass, failed $fail ($LOGDIR)"
[ $fail = 0 ] && { echo "SERIES PASS"; exit 0; }
echo "SERIES FAIL"; exit 1
