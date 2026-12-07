#!/usr/bin/env python3
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
"""proof_forger.py - the far end of a set-up of the provider rdmany (set-up version 4, the cable proof with the client
proving first: prov/rdmany/src/rdmany_cm.c) that does not play by the rules, for tests/run-proof-rows.sh,
run-setup-rows.sh, run-ack-rows.sh and run-mutation.sh. Run it with python3 -I. Every command prints one summary line.

Version 4: the listener sends a CHALLENGE (nonce_s, end_s; 32 bytes) at accept; the client a HELLO (nonce_c, end_c,
flags, tag_c; 48); the listener its SPROOF (proof_s; 24); the client its REQUEST (mac_c, body; 184); the listener its REP
(mac_s, body; 184).

  hello PORT KIND [--key K] [--src A]          one HELLO (or another first message) after the CHALLENGE: good (with K),
                                               wrongtag, end1, end0, end3, flags, reserved, extra, twohellos (two
                                               pipelined), random, short, v1, v2, v3; prints the bytes that came back
  twoguess PORT --key K                        two guesses on one connection: a HELLO with a wrong tag, then 0.3 s later
                                               one with the right tag; prints what came back after the first
  probes PORT N                                N connections, each a HELLO over a nonce_c of the prober's choice and a
                                               wrong tag; prints how many bytes any of them got after its HELLO
  exchange PORT KIND [--key K] [--name A:P] [--epid N] [--src A] [--hold S] [--badmac]
                                               a whole exchange whose REQUEST's body is KIND (good, buf0, buf16, buf31,
                                               buf32, buf33, qpn0, ngids99, devnoend, notipv4, name10) or whose REQUEST is
                                               (truncated, oversized, randomreq, wrongtype); the HELLO and mac_c under K,
                                               else wrong (--badmac: a wrong mac_c under a good HELLO)
  listen PORT MODE [--key K] [--out PREFIX] [--secs S] [--to PORT2 --src A]
                                               a listener: rogue (no key: a CHALLENGE, then after the HELLO a SPROOF with
                                               a random proof_s; prints the bytes before and after it), v2only (a version
                                               2 listener: reads, then answers a version 2 reply), capture (with K: a whole
                                               exchange's HELLO and REQUEST saved to PREFIX.hello and .request), tamper
                                               (with K: a REP whose MAC is wrong and whose status is ENOSPC), rtrhold (with
                                               K: a REP under a good MAC naming port 3 of the simulated fabric, where no
                                               process is), relay (no key: carries the client's bytes to PORT2 from source
                                               A, and back), badch (with --kind end0, end2, reserved, extra or v3: a
                                               CHALLENGE the client must refuse; prints what the client sent after it)
  replay PORT HELLOFILE REQUESTFILE HOLD       a captured HELLO sent again after a new CHALLENGE (and its REQUEST if a
                                               SPROOF came); holds the socket HOLD s
  hold PORT MODE SECS [--key K]                silent, half (24 bytes of a HELLO), trickle (a HELLO one byte every 80
                                               ms), hello (a whole HELLO under K, its SPROOF read, then nothing)
  flood PORT SPEC SECS [--once] [--slow A] [--key K]
                                               sockets, SPEC "addr:count[:p],...": each kept open, and opened again 10 ms
                                               after the listener closes it (not with --once); ":p", each proves the key
                                               (a HELLO under K, then waits for nothing more); --slow A: first, one socket
                                               from A that proves the key and waits; prints per source how long each lived
  synflood PORT SRC RATE SECS                  connections opened without waiting, RATE a second from SRC, each closed
                                               0.5 s later
  probe PORT [--src A] [--secs S]              one blocking connect; prints how long it took
The simulated cable's key is "rdmany-sim:0" (rdmany_verbs.c, rdfi_cable_key); this script's end is 2.
"""
import hmac, hashlib, os, selectors, socket, struct, sys, time

MAGIC = 0x49464452
VERSION = 4
CHALLENGE, HELLO, SPROOF, REQUEST, REP = 1, 2, 3, 4, 5
BODY = "<iIIIQ16s16s32sII64s"		# struct rdfi_cm_body, 160 bytes
GID1 = bytes.fromhex("fe800000000000000000000000000001")	# no port of the simulated fabric: a queue pair toward it fails at once
MY_END = 2


def opts(argv):
    o, pos, i = {}, [], 0
    while i < len(argv):
        if argv[i].startswith("--"):
            k = argv[i][2:]
            if k in ("once", "badmac"):
                o[k] = True; i += 1
            else:
                o[k] = argv[i + 1]; i += 2
        else:
            pos.append(argv[i]); i += 1
    return pos, o


def hdr(typ, version=VERSION):
    return struct.pack("<IHH", MAGIC, version, typ)


def name_bytes(addr="127.0.0.1", port=40000, fam=socket.AF_INET):
    return struct.pack("<H", fam) + struct.pack(">H", port) + socket.inet_aton(addr) + bytes(8)


def body(kind="good", name=("127.0.0.1", 40000), epid=1):
    f = dict(status=0, qpn=0x1234, buf=65536, depth=32, ngids=1, dev=b"rdmany1", fam=socket.AF_INET, addr=name[0])
    f.update({"buf0": dict(buf=0), "buf16": dict(buf=16), "buf31": dict(buf=31), "buf32": dict(buf=32),
              "buf33": dict(buf=33), "qpn0": dict(qpn=0), "ngids99": dict(ngids=99), "devnoend": dict(dev=b"x" * 32),
              "notipv4": dict(fam=0), "name10": dict(addr="10.0.0.1")}.get(kind, {}))
    return struct.pack(BODY, f["status"], f["qpn"], f["buf"], f["depth"], epid, GID1,
                       name_bytes(f["addr"], int(name[1]), f["fam"]), f["dev"].ljust(32, b"\0")[:32], f["ngids"], 0,
                       GID1 + bytes(48))


def mac(key, *parts):
    return hmac.new(key.encode(), b"".join(parts), hashlib.sha256).digest()[:16]


def tag_c(key, ns, nc, end_c, end_s, flags=0):
    return mac(key, b"rdfi4 client proof", ns, nc, bytes([end_c, end_s, flags]))


def proof_s(key, nc, ns, end_s, end_c):
    return mac(key, b"rdfi4 server", nc, ns, bytes([end_s, end_c]))


def mac_c(key, ns, nc, end_c, b):
    return mac(key, b"rdfi4 request", ns, nc, bytes([end_c]), b)


def mac_s(key, nc, ns, end_s, b):
    return mac(key, b"rdfi4 reply", nc, ns, bytes([end_s]), b)


def challenge_msg(ns, end_s=1, reserved=bytes(7), version=VERSION):
    return hdr(CHALLENGE, version) + ns + bytes([end_s]) + reserved


def hello_msg(ns, nc, key=None, end_c=MY_END, end_s=1, flags=0, reserved=bytes(6), version=VERSION):
    t = tag_c(key, ns, nc, end_c, end_s, flags) if key else os.urandom(16)
    return hdr(HELLO, version) + nc + bytes([end_c, flags]) + reserved + t


def v2_msg(typ=1, version=2, status=0):
    return hdr(typ, version) + struct.pack(BODY, status, 0x1234, 65536, 32, 1, GID1, name_bytes(), b"rdmany1".ljust(32, b"\0"),
                                           1, 0, GID1 + bytes(48))


def v3_req():
    return hdr(1, 3) + os.urandom(16) + bytes([MY_END, 0]) + bytes(6)


def connect(port, src=None, timeout=5):
    s = socket.socket()
    if src:
        s.bind((src, 0))
    s.settimeout(timeout)
    s.connect(("127.0.0.1", port))
    return s


def recv_n(s, n, timeout=3.0):
    s.settimeout(timeout)
    r = b""
    try:
        while len(r) < n:
            b = s.recv(n - len(r))
            if not b:
                break
            r += b
    except (socket.timeout, OSError):
        pass
    return r


def recv_all(s, timeout):
    """everything that comes within timeout, until the peer closes"""
    end, r = time.time() + timeout, b""
    while time.time() < end:
        s.settimeout(max(0.05, end - time.time()))
        try:
            b = s.recv(4096)
        except socket.timeout:
            break
        except OSError:
            break
        if not b:
            break
        r += b
    return r


def challenge_of(s):
    ch = recv_n(s, 32, 3.0)
    return ch, (ch[8:24] if len(ch) == 32 else bytes(16)), (ch[24] if len(ch) == 32 else 1)


def cmd_hello(argv):
    (port, kind), o = opts(argv)
    key = o.get("key")
    s = connect(int(port), o.get("src"))
    nc = os.urandom(16)
    if kind in ("v1", "v2", "v3", "random", "short"):
        m = {"v1": lambda: v2_msg(version=1)[:112], "v2": lambda: v2_msg(), "v3": v3_req,
             "random": lambda: os.urandom(48), "short": lambda: hello_msg(bytes(16), nc)[:16]}[kind]()
        s.sendall(m)
        ch = recv_n(s, 32, 3.0)
        after = recv_all(s, 2.0)
    else:
        ch, ns, end_s = challenge_of(s)
        m = {"good": lambda: hello_msg(ns, nc, key, end_s=end_s), "wrongtag": lambda: hello_msg(ns, nc, None, end_s=end_s),
             "end1": lambda: hello_msg(ns, nc, key, end_c=1, end_s=end_s),
             "end0": lambda: hello_msg(ns, nc, key, end_c=0, end_s=end_s),
             "end3": lambda: hello_msg(ns, nc, key, end_c=3, end_s=end_s),
             "flags": lambda: hello_msg(ns, nc, key, flags=1, end_s=end_s),
             "reserved": lambda: hello_msg(ns, nc, key, reserved=b"\1" + bytes(5), end_s=end_s),
             "extra": lambda: hello_msg(ns, nc, key, end_s=end_s) + b"\0",
             "twohellos": lambda: hello_msg(ns, nc, None, end_s=end_s) + hello_msg(ns, nc, key, end_s=end_s)}[kind]()
        s.sendall(m)
        after = recv_all(s, 2.0)
    s.close()
    print("forger hello %s: sent %d bytes; challenge of %d bytes; after the hello: %d bytes" % (kind, len(m), len(ch), len(after)))


def cmd_twoguess(argv):
    (port,), o = opts(argv)
    key = o["key"]
    s = connect(int(port))
    ch, ns, end_s = challenge_of(s)
    nc = os.urandom(16)
    s.sendall(hello_msg(ns, nc, None, end_s=end_s))
    time.sleep(0.3)
    second = "sent"
    try:
        s.sendall(hello_msg(ns, nc, key, end_s=end_s))
    except OSError as e:
        second = "refused by the socket (%s)" % e.strerror
    after = recv_all(s, 1.5)
    s.close()
    print("forger twoguess: challenge of %d bytes; second guess %s; after the first hello: %d bytes" % (len(ch), second, len(after)))


def cmd_probes(argv):
    (port, n), o = opts(argv)
    got, chs = 0, 0
    for k in range(int(n)):
        s = connect(int(port))
        ch, ns, end_s = challenge_of(s)
        chs += len(ch) == 32
        s.sendall(hello_msg(ns, bytes([k % 256]) * 16, None, end_s=end_s))	# a nonce_c of the prober's choice
        got += len(recv_all(s, 0.5))
        s.close()
    print("forger probes: %s connections, %d challenges, bytes after the hellos: %d" % (n, chs, got))


def exchange(port, kind, key=None, name=None, epid=1, src=None, hold=0.0, badmac=False):
    s = connect(port, src)
    ch, ns, end_s = challenge_of(s)
    if len(ch) != 32:
        s.close()
        return "challenge of %d bytes; sproof of 0 bytes; reply of 0 bytes" % len(ch)
    nc = os.urandom(16)
    s.sendall(hello_msg(ns, nc, key, end_s=end_s))
    sp = recv_n(s, 24, 3.0)
    pok = "n/a" if not key or len(sp) != 24 else ("ok" if hmac.compare_digest(sp[8:24], proof_s(key, nc, ns, end_s, MY_END)) else "bad")
    if len(sp) != 24:
        s.close()
        return "challenge of 32 bytes; sproof of %d bytes; reply of 0 bytes" % len(sp)
    b = body(kind if kind not in ("truncated", "oversized", "randomreq", "wrongtype") else "good", name or ("127.0.0.1", 40000), epid)
    t = mac_c(key, ns, nc, MY_END, b) if key and not badmac else os.urandom(16)
    m = hdr(REQUEST) + t + b
    if kind == "truncated":
        m = m[:100]
    elif kind == "oversized":
        m = m + os.urandom(32)
    elif kind == "randomreq":
        m = os.urandom(184)
    elif kind == "wrongtype":
        m = hdr(REP) + t + b
    s.sendall(m)
    if kind == "truncated":
        time.sleep(0.5)
        s.close()
        return "challenge of 32 bytes; sproof of 24 bytes, proof_s %s; sent %d bytes and closed; reply of 0 bytes" % (pok, len(m))
    r = recv_n(s, 184, 4.0)
    extra = ""
    if len(r) == 184:
        st = struct.unpack("<i", r[24:28])[0]
        mok = "n/a" if not key else ("ok" if hmac.compare_digest(r[8:24], mac_s(key, nc, ns, end_s, r[24:])) else "bad")
        extra = ", status %d, mac_s %s" % (st, mok)
    if hold:
        time.sleep(hold)
    s.close()
    return "challenge of 32 bytes; sproof of 24 bytes, proof_s %s; reply of %d bytes%s" % (pok, len(r), extra)


def cmd_exchange(argv):
    (port, kind), o = opts(argv)
    name = tuple(o["name"].split(":")) if "name" in o else None
    print("forger exchange %s: %s" % (kind, exchange(int(port), kind, o.get("key"), name, int(o.get("epid", "1"), 0),
                                                     o.get("src"), float(o.get("hold", "0")), o.get("badmac", False))))


def cmd_listen(argv):
    (port, mode), o = opts(argv)
    key, secs = o.get("key"), float(o.get("secs", "10"))
    l = socket.socket()
    l.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    l.bind(("127.0.0.1", int(port)))
    l.listen(8)
    out = []
    end_by = time.time() + secs
    while time.time() < end_by:
        try:
            l.settimeout(max(0.1, end_by - time.time()))
            c, _ = l.accept()
        except socket.timeout:
            break
        if mode == "v2only":
            m = recv_n(c, 168, 2.0)
            v = struct.unpack("<IHH", m[:8]) if len(m) >= 8 else (0, 0, 0)
            out.append("connection %d: received %d bytes, version %d, type %d" % (len(out) + 1, len(m), v[1], v[2]))
            try:
                c.sendall(v2_msg(typ=2))
            except OSError:
                pass
            time.sleep(0.5)
            c.close()
            continue
        if mode == "relay":
            u = connect(int(o["to"]), o.get("src"))
            sel = selectors.DefaultSelector()
            c.setblocking(False); u.setblocking(False)
            sel.register(c, selectors.EVENT_READ, u); sel.register(u, selectors.EVENT_READ, c)
            moved = {c: 0, u: 0}
            while time.time() < end_by and len(sel.get_map()) == 2:
                for k, _ in sel.select(0.1):
                    try:
                        b = k.fileobj.recv(4096)
                    except BlockingIOError:
                        continue
                    except OSError:
                        b = b""
                    if not b:
                        for f in (c, u):
                            sel.unregister(f)
                        break
                    moved[k.fileobj] += len(b)
                    k.data.setblocking(True); k.data.sendall(b); k.data.setblocking(False)
            out.append("relayed %d bytes from the client and %d from the listener" % (moved[c], moved[u]))
            c.close(); u.close()
            break
        ns = os.urandom(16)
        if mode == "badch":
            k = o["kind"]
            m = {"end0": lambda: challenge_msg(ns, end_s=0), "end2": lambda: challenge_msg(ns, end_s=2),
                 "reserved": lambda: challenge_msg(ns, reserved=b"\1" + bytes(6)),
                 "extra": lambda: challenge_msg(ns) + b"\0", "v3": lambda: challenge_msg(ns, version=3)}[k]()
            c.sendall(m)
            got = recv_all(c, 3.0)
            out.append("challenge %s sent; the client sent %d bytes after it" % (k, len(got)))
            c.close()
            break
        c.sendall(challenge_msg(ns))
        h = recv_n(c, 48, 3.0)
        nc = h[8:24] if len(h) == 48 else bytes(16)
        end_c = h[24] if len(h) == 48 else 0
        if mode == "rogue":
            before = recv_all(c, 0.5)
            c.sendall(hdr(SPROOF) + os.urandom(16))
            after = recv_all(c, 3.0)
            out.append("hello of %d bytes (version %d); before its proof: %d bytes; after its proof: %d bytes" %
                       (len(h), struct.unpack("<H", h[4:6])[0] if len(h) >= 6 else 0, len(before), len(after)))
            c.close()
            break
        tok = len(h) == 48 and hmac.compare_digest(h[32:48], tag_c(key, ns, nc, end_c, 1, h[25]))
        c.sendall(hdr(SPROOF) + proof_s(key, nc, ns, 1, end_c))
        r = recv_n(c, 184, 3.0)
        if mode == "capture":
            open(o["out"] + ".hello", "wb").write(h)
            open(o["out"] + ".request", "wb").write(r)
            mok = len(r) == 184 and hmac.compare_digest(r[8:24], mac_c(key, ns, nc, end_c, r[24:]))
            out.append("captured a hello of %d bytes (tag_c %s) and a request of %d bytes (mac_c %s)" %
                       (len(h), "ok" if tok else "bad", len(r), "ok" if mok else "bad"))
            c.close()
            break
        if mode == "tamper":
            b = bytearray(r[24:184]) if len(r) == 184 else bytearray(160)
            b[0:4] = struct.pack("<i", 28)		# ENOSPC: a reply whose fields the client must not use unproven
            c.sendall(hdr(REP) + os.urandom(16) + bytes(b))
            time.sleep(2)
            out.append("request of %d bytes; sent a reply with a wrong MAC and status 28" % len(r))
            c.close()
            break
        if mode == "rtrhold":
            g3 = bytes.fromhex("fe80000000000000025244fffe000003")
            b = struct.pack(BODY, 0, 0x1234, 65536, 32, 7, g3, name_bytes("127.0.0.1", int(port)),
                            b"rdmany3".ljust(32, b"\0"), 1, 0, g3 + bytes(48))
            c.sendall(hdr(REP) + mac_s(key, nc, ns, 1, b) + b)
            out.append("request of %d bytes; sent a reply under the key naming port 3" % len(r))
            time.sleep(max(0.0, end_by - time.time()))
            c.close()
            break
    l.close()
    print("listener %s: %s" % (mode, "; ".join(out) if out else "no connection"))


def cmd_replay(argv):
    (port, hf, rf, holdt), o = opts(argv)
    s = connect(int(port))
    ch = recv_n(s, 32, 3.0)
    s.sendall(open(hf, "rb").read())
    after = recv_all(s, 1.5)
    if len(after) >= 24:
        s.sendall(open(rf, "rb").read())
        after += recv_all(s, 1.5)
    time.sleep(float(holdt))
    s.close()
    print("replay: challenge of %d bytes; after the hello: %d bytes" % (len(ch), len(after)))


def lifetime(s, t0, limit):
    end = t0 + limit
    while True:
        s.settimeout(max(0.05, end - time.time()))
        try:
            b = s.recv(4096)
        except socket.timeout:
            return None
        except OSError:
            return time.time() - t0
        if not b:
            return time.time() - t0
        if time.time() >= end:
            return None


def cmd_hold(argv):
    (port, mode, secs), o = opts(argv)
    secs = float(secs)
    s = connect(int(port))
    t0 = time.time()
    ch, ns, end_s = challenge_of(s)
    m = hello_msg(ns, os.urandom(16), o.get("key"), end_s=end_s)
    if mode == "half":
        s.sendall(m[:24])
    elif mode == "hello":
        s.sendall(m)
        recv_n(s, 24, 1.0)
    elif mode == "trickle":
        for i in range(len(m) - 1):
            try:
                s.sendall(m[i:i + 1])
                s.settimeout(0.08)
                if s.recv(1) == b"":
                    break
            except socket.timeout:
                pass
            except OSError:
                break
    lt = lifetime(s, t0, secs)
    s.close()
    print("holder %s: %s" % (mode, "closed by the listener after %.2f s" % lt if lt is not None else
                             "still open after %.0f s" % secs))


def cmd_flood(argv):
    (port, spec, secs), o = opts(argv)
    port, secs, once, key = int(port), float(secs), o.get("once", False), o.get("key")
    sel = selectors.DefaultSelector()
    srcs = []
    for x in spec.split(","):
        f = x.split(":")
        srcs.append((f[0], int(f[1]), len(f) > 2 and f[2] == "p"))
    lives = {}
    open_now = {}
    for a, _, _ in srcs:
        lives.setdefault(a, []); open_now.setdefault(a, 0)
    pending = []
    t_start = time.time()

    def prove(s):
        ch, ns, end_s = challenge_of(s)
        s.sendall(hello_msg(ns, os.urandom(16), key, end_s=end_s))
        return len(ch), len(recv_n(s, 24, 1.0))

    slow = None
    if "slow" in o:
        slow = connect(port, o["slow"])
        slow_t0 = time.time()
        slow_ch, slow_sp = prove(slow)
        slow.setblocking(False)
        sel.register(slow, selectors.EVENT_READ, ("slow", slow_t0))

    def open_one(a, p):
        try:
            s = socket.socket()
            s.bind((a, 0))
            s.settimeout(2)
            s.connect(("127.0.0.1", port))
            if p:
                prove(s)
            s.setblocking(False)
            sel.register(s, selectors.EVENT_READ, (a, time.time(), p))
            open_now[a] += 1
        except OSError:
            pending.append((time.time() + 0.05, a, p))

    for a, n, p in srcs:
        for _ in range(n):
            open_one(a, p)
            time.sleep(0.002)
    slow_life = None
    while time.time() - t_start < secs:
        for k, _ in sel.select(timeout=0.01):
            s = k.fileobj
            try:
                b = s.recv(64)
            except BlockingIOError:
                continue
            except OSError:
                b = b""
            if b:
                continue		# the CHALLENGE
            sel.unregister(s)
            s.close()
            if k.data[0] == "slow":
                slow_life = time.time() - k.data[1]
                continue
            a, t0, p = k.data
            lives[a].append(time.time() - t0)
            open_now[a] -= 1
            if not once:
                pending.append((time.time() + 0.01, a, p))
        now = time.time()
        for item in [x for x in pending if x[0] <= now]:
            pending.remove(item)
            open_one(item[1], item[2])
    for k in list(sel.get_map().values()):
        k.fileobj.close()
    parts = []
    for a in lives:
        L = lives[a]
        parts.append("%s: %d closed, %d within 0.5 s, %d after 1.5 s or more, %d still open" %
                     (a, len(L), sum(1 for x in L if x < 0.5), sum(1 for x in L if x >= 1.5), open_now[a]))
    if slow is not None:
        parts.append("slow %s: proof of %d bytes, %s" % (o["slow"], slow_sp, ("closed by the listener after %.2f s" %
                                                                              slow_life) if slow_life is not None else "still open"))
    print("flood: " + "; ".join(parts))


def cmd_synflood(argv):
    (port, src, rate, secs), o = opts(argv)
    port, rate, secs = int(port), float(rate), float(secs)
    live, sent, t0 = [], 0, time.time()
    while time.time() - t0 < secs:
        now = time.time()
        while sent < (now - t0) * rate:
            s = socket.socket()
            s.setblocking(False)
            try:
                s.bind((src, 0))
                s.connect_ex(("127.0.0.1", port))
            except OSError:
                pass
            live.append((now, s))
            sent += 1
        while live and now - live[0][0] > 0.5:
            live.pop(0)[1].close()
        time.sleep(0.001)
    for _, s in live:
        s.close()
    print("synflood: %d connections opened from %s in %.1f s" % (sent, src, secs))


def cmd_probe(argv):
    (port,), o = opts(argv)
    t0 = time.time()
    try:
        s = connect(int(port), o.get("src"), float(o.get("secs", "10")))
        dt = time.time() - t0
        s.close()
        print("probe: connected in %.3f s" % dt)
    except OSError as e:
        print("probe: no connection after %.3f s (%s)" % (time.time() - t0, e))


if __name__ == "__main__":
    {"hello": cmd_hello, "twoguess": cmd_twoguess, "probes": cmd_probes, "exchange": cmd_exchange,
     "listen": cmd_listen, "replay": cmd_replay, "hold": cmd_hold, "flood": cmd_flood, "synflood": cmd_synflood,
     "probe": cmd_probe}[sys.argv[1]](sys.argv[2:])
