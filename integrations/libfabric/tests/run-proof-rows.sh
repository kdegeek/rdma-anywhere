#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-proof-rows.sh <mode> [row ...] - the set-up's cable proof, version 4: the client proves the cable's key first
# (prov/rdmany/src/rdmany_cm.c): CHALLENGE at accept (no MAC), HELLO (tag_c), SPROOF (proof_s), REQUEST (mac_c), REP
# (mac_s). Every process of the provider an ASan build (TESTING_PLUGIN_DIR: TESTING=1, for the switches). Modes:
#
#   sim   on the engine's simulated cable (ports 1 and 2, key "rdmany-sim:0"; the listener at end 1):
#     forged-tag      a host without the key (tests/proof_forger.py) answers the CHALLENGE with a HELLO whose tag is
#                     wrong: refused ("its hello does not hold this cable's key"), nothing back after the HELLO; a good
#                     client after.
#     no-oracle       20 connections, each a HELLO over a nonce of the prober's choice and a wrong tag: each gets the
#                     CHALLENGE (a random nonce) and nothing computed under the key.
#     two-guess       one connection, a HELLO with a wrong tag, then 0.3 s later one with the right tag: the connection
#                     is closed at the first, and the second gets nothing (one guess of the key per connection).
#     name-claim      a real peer (fi_two_ends sendfrom, at 127.0.0.1:P2) is connected; a host without the key claims
#                     its name: refused at its HELLO, so its request never reaches the listener; the good client after.
#     id-claim        the same, claiming the real peer's identifier (FI_RDMANY_TEST_EP_ID=4660) and name.
#     other-key       a provider process on another key (FI_RDMANY_TEST_KEY_ALTER=1: another cable) dials: the listener
#                     refuses its HELLO, and the client fails ("the listener closed before its proof").
#     other-key-off   the same with the client's own checks off (FI_RDMANY_TEST_NO_SERVER_PROOF=1, NO_REPLY_MAC=1): the
#                     same outcome, since the listener refuses at the HELLO before any of the client's checks.
#     inject          an any-source receive (fi_setup_peer serve): the other-key-off process sends 1000 B, then a good
#                     client 4096 B; the receive gets the good client's 4096 B.
#     request-mac     a host that holds the key and proves it, whose REQUEST's mac_c is wrong (a body changed on the
#                     path): refused ("its request does not hold this cable's key"), no reply.
#     replay          a real client's HELLO and REQUEST captured by a listener holding the key, then sent again while a
#                     client B waits 3 s to dial: the new nonce_s fails the replayed HELLO, nothing back; B is served.
#     rogue           a listener without the key (proof_forger.py listen rogue): the client sends its HELLO (no request
#                     field), nothing before the listener's proof, and refuses the rogue's proof: 0 bytes after it.
#     reply-mac       a listener that proves the key and answers a REP with a wrong MAC and status ENOSPC: the client
#                     refuses it ("its MAC does not hold") and never acts on its status.
#     version         version 3, 2 and 1 first messages refused with "set-up version N; this end speaks 4", nothing back
#                     after the CHALLENGE; a version 2 listener's reply refused by the client with its line, the client
#                     having sent nothing; a real version 3 client (OLD3_PLUGIN_DIR) and a version 4 listener refuse each
#                     other at once with the version line; a version 4 client against a real version 3 listener
#                     (OLD3_PLUGIN_DIR) and a real version 2 listener (OLD_PLUGIN_DIR) fails with the line that names an
#                     older version ("which waits for the client to speak first").
#     hello-checks    HELLOs from end 1 (the listener's own), end 0, end 3, with flags, with a reserved byte, with one
#                     byte more, and two HELLOs pipelined: each refused before its tag is computed, nothing back.
#     challenge-checks  CHALLENGEs from end 0, from the client's own end 2, with a reserved byte, with one byte more, of
#                     version 3: the client refuses each and sends nothing after it.
#     random          FI_RDMANY_TEST_RANDOM_FAIL=2 (no random source) at the listener: closed at accept with no
#                     CHALLENGE, its line; at the client: the dial fails at the HELLO with its line; =1 at both
#                     (getrandom fails, /dev/urandom serves): served.
#     source-cap      one source (127.0.0.2) opens 64 sockets: 8 held (given up at 2 s), 56 refused at once with the
#                     per-source line; a good client (127.0.0.1) is served meanwhile.
#     fair-share      8 sources hold 8 each, opened again as soon as closed (the total full), after a slow client
#                     (127.0.0.10) that proved the key and waits: new sockets give up set-ups still waiting for their
#                     HELLO, never the slow client (closed at its own 2 s); a good client is served meanwhile.
#     fair-share-state  the slow client (proved the key) first, then 63 sources holding one silent socket each, then 20
#                     more: the newcomers give up silent ones, never the slow client (M1).
#     peer-host       60 silent sources, then a peer host (127.0.0.10) with 3 set-ups that proved the key and 1 just
#                     connected, then 5 newcomers: the largest holder is counted over set-ups still waiting for their
#                     HELLO only, so none of the peer host's 4 is given up (Round 31b).
#     relay           a host without the key (proof_forger.py listen relay) carries a real client's set-up to the
#                     listener from another address (127.0.0.5): the HELLO and SPROOF pass, the REQUEST is refused by its
#                     name ("it names 127.0.0.1 but comes from 127.0.0.5"); the relay gets a denial of service only.
#     sim-rule        the listener's key line (FI_RDMANY_TEST_PRINT_KEY=1) is the simulated rule's, end 1; on ports
#                     24 and 28 the device is refused ("its end of the cable is 24, not 1 or 2").
#     offer-sim       fi_info offers the engine's simulated device (rdmany0): it has a key rule.
#     accept-drain    a listener whose set-up thread is loaded (FI_RDMANY_TEST_PASS_DELAY_MS=20) while 127.0.0.2 opens
#                     1000 connections a second: it drains its queue each pass; a probe's connect takes no SYN
#                     retransmission (under 0.5 s); a good client is served.
#     causes          five causes within one second: a version 2 request, a HELLO with a wrong tag, a HELLO from the
#                     listener's own end, a ninth socket from one source, and a socket over the total of 64 (an
#                     eviction): each cause's line is printed; a good client after.
#     held-proof      a client whose set-up thread is held 3 s between the listener's proof and its REQUEST
#                     (FI_RDMANY_TEST_PROOF_DELAY_MS=3000): the listener gives it up at 2 s ("state WAIT_REQUEST"), the
#                     client fails ("the listener closed before its reply"); two clients that hold the key are answered
#                     meanwhile; a provider client after is served.
#     held-by-rtr     the same from a real cause: one process dials listener B (slow: its CHALLENGE comes after 0.8 s)
#                     and then listener A (rtrhold), whose reply names a port where no process is; the client's queue pair
#                     waits 6 s for it in the set-up thread; B gives the set-up up at 2 s ("state WAIT_HELLO"); the send
#                     to B fails ("the listener closed before its proof").
#     switches        the plain and plain-ASan builds name none of the FI_RDMANY_TEST_ switches; the proof's 13 are in
#                     the testing build.
#   soft  on the module's software cable through rdma-core (RDMAV_DRIVERS: the static provider set), under an
#         unlimited locked-memory limit (ulimit -l unlimited):
#     served          a sink on DEV0, a client from DEV1: served.
#     key-equal       the plug-in's key for DEV0 and DEV1 (FI_RDMANY_TEST_PRINT_KEY=1, fi_setup_peer open-close) is
#                     the connection manager's (RCM_KEY_PRINT), byte for byte, and so are the ends.
#     no-sim-rule     the same with the engine's simulation asked for in the environment: still the rule `position`.
#     position-hidden FI_RDMANY_TEST_HIDE_POSITION=1: not offered, and refused at domain open when offered all the same.
#     offer           fi_info offers DEV0, which has a key rule; with its `position` hidden it is not offered.
#     uuid-zero-peer, uuid-zero-local, uuid-equal, uuid-good   DEV0's `position` from a file of the row's
#                     (FI_RDMANY_TEST_POSITION_DIR): no key from an all-zero UUID at either end or equal UUIDs.
#   must-fails (each runs its rows with one check removed; it passes when they fail for the reason stated):
#     mustfail-proof          FI_RDMANY_TEST_NO_PROOF=1 at the listener: forged-tag and no-oracle get the listener's
#                             proof (24 bytes) after a HELLO with a wrong tag (sim)
#     mustfail-second-guess   FI_RDMANY_TEST_SECOND_GUESS=1 at the listener: two-guess's second guess, on the same
#                             connection, gets the listener's proof (sim)
#     mustfail-request-mac    FI_RDMANY_TEST_NO_REQUEST_MAC=1 at the listener: request-mac gets a reply (sim)
#     mustfail-inject         FI_RDMANY_TEST_NO_PROOF=1 and NO_REQUEST_MAC=1 at the listener: inject delivers the
#                             injector's 1000 B to the any-source receive (sim)
#     mustfail-server-proof   FI_RDMANY_TEST_NO_SERVER_PROOF=1 at the client: rogue receives the REQUEST (184 bytes)
#                             after its proof (sim)
#     mustfail-early-request  FI_RDMANY_TEST_EARLY_REQUEST=1 at the client: rogue receives the REQUEST before it has
#                             proved anything (sim)
#     mustfail-reply-mac      FI_RDMANY_TEST_NO_REPLY_MAC=1 at the client: reply-mac acts on the status (sim)
#     mustfail-relay          FI_RDMANY_TEST_NO_PEER_CHECK=1 at the listener: relay's set-up completes (sim)
#     mustfail-cap            FI_RDMANY_TEST_NO_PRESESSION_CAP=1 at the listener: source-cap holds all 64, fair-share
#                             gives none up (sim)
#     mustfail-accept         FI_RDMANY_TEST_ACCEPT_ONE=1: accept-drain's probe waits for its SYN to be sent again (sim)
#     mustfail-limiter        FI_RDMANY_TEST_ONE_LIMITER=1: causes prints one cause's line alone in that second (sim)
#     mustfail-evict-oldest   FI_RDMANY_TEST_EVICT_OLDEST=1: fair-share and fair-share-state give the slow client up
#                             well before 2 s (sim; M3)
#     mustfail-evict-state    FI_RDMANY_TEST_EVICT_NO_STATE=1 (version 3's order: the largest holder of every state,
#                             its oldest whatever its state): fair-share-state gives the slow client up, peer-host one of
#                             the peer host's set-ups (sim; M1, Round 31b)
#     mustfail-key            FI_RDMANY_TEST_KEY_ALTER=1 at the plug-in: key-equal finds the keys differ (soft)
#     mustfail-getinfo        FI_RDMANY_TEST_GETINFO_ALL=1: offer offers DEV0 with its `position` hidden (soft)
#     mustfail-uuid           FI_RDMANY_TEST_NO_UUID_CHECK=1: uuid-zero-peer is offered and its key, half zeros, taken (soft)
#
# Environment: LIBFABRIC_LIB, TESTING_PLUGIN_DIR, ASAN_LIB, PEER (fi_setup_peer), PORT (default 9640; PORT to PORT+2),
# LOGDIR, PYTHON; sim: FABTESTS, ENGINE_LIB, TWO (fi_two_ends), OLD_PLUGIN_DIR (an ASan build of set-up version 2),
# OLD3_PLUGIN_DIR (an ASan build of set-up version 3), PLAIN_PLUGIN_DIR and ASAN_PLUGIN_DIR (switches), SIM_TMP
# (/dev/shm); soft: RDMAV_DRIVERS, RCM_KEY_PRINT, DEV0, DEV1, FABTESTS (fi_info).
set -u
mode=${1:-sim}; shift
case $mode in sim|soft|mustfail-proof|mustfail-second-guess|mustfail-request-mac|mustfail-inject|mustfail-server-proof|\
mustfail-early-request|mustfail-reply-mac|mustfail-relay|mustfail-cap|mustfail-accept|mustfail-limiter|\
mustfail-evict-oldest|mustfail-evict-state|mustfail-key|mustfail-getinfo|mustfail-uuid) ;;
*) echo "run-proof-rows.sh: sim, soft or a must-fail" >&2; exit 2 ;; esac
: "${LIBFABRIC_LIB:?}" "${TESTING_PLUGIN_DIR:?}" "${ASAN_LIB:?}" "${PEER:?}"
PORT=${PORT:-9640} LOGDIR=${LOGDIR:-/tmp/rdfi-proof-rows} SIM_TMP=${SIM_TMP:-/dev/shm} PYTHON=${PYTHON:-python3}
FORGER="$PYTHON -I $(cd "$(dirname "$0")" && pwd)/proof_forger.py"
KEY=rdmany-sim:0
P1=$PORT P2=$((PORT + 1)) P3=$((PORT + 2))
mkdir -p "$LOGDIR"
COMMON="LD_LIBRARY_PATH=$LIBFABRIC_LIB FI_PROVIDER_PATH=$TESTING_PLUGIN_DIR FI_PROVIDER=rdmany LD_PRELOAD=$ASAN_LIB"
COMMON="$COMMON ASAN_OPTIONS=detect_leaks=0:exitcode=86 FI_LOG_LEVEL=warn FI_LOG_PROV=rdmany FI_RDMANY_ADDR=127.0.0.1"
SIMENV="FI_RDMANY_VERBS_LIB=${ENGINE_LIB:-} RDMANY_DESIGNATED=127.0.0.1 RDMANY_SIM_GROUP=1,2"
pass=0; fail=0
must=; case $mode in mustfail-*) must=${mode#mustfail-} ;; esac
M() { [ "$must" = "$1" ] && echo "$2"; }	# a must-fail's switch, in its own mode only
row() {	# name verdict(0: the row passes) evidence(0: the must-fail's stated reason seen) detail
	if [ -z "$must" ]; then
		if [ "$2" = 0 ]; then pass=$((pass + 1)); echo "PASS  $1: $4"; else fail=$((fail + 1)); echo "FAIL  $1: $4"; fi
	elif [ "$2" != 0 ] && [ "$3" = 0 ]; then
		pass=$((pass + 1)); echo "PASS  must-fail $1: the row failed for its stated reason: $4"
	else
		fail=$((fail + 1)); echo "FAIL  must-fail $1: $([ "$2" = 0 ] && echo "the row passed with its check removed" || echo "the row failed, not for the stated reason"): $4"
	fi
}
reports() { cat "$@" 2>/dev/null | grep -c -E 'ERROR: AddressSanitizer|Segmentation fault|core dumped'; }
fresh() { local d=$SIM_TMP/rdfi-proof-$$-$1; rm -rf "$d" "$LOGDIR/$1"; mkdir -p "$d" "$LOGDIR/$1"; echo "$d"; }
n() { grep -c -- "$1" "$2" 2>/dev/null; }
after() { sed -n 's/.*after the hello: \([0-9]*\) bytes.*/\1/p' "$1" | head -1; }
sink1() {	# dir log [env words...]: a sink at end 1, port P1, for 30 s
	local d=$1 log=$2; shift 2
	env $COMMON $SIMENV RDMANY_CONNECT_TIMEOUT_MS=2000 "$@" RDMANY_SIM="$d:1" timeout 60 "$PEER" sink $P1 30 > "$log" 2>&1 &
	SP=$!; sleep 1
}
serve1() {	# dir log quiet-ms [env words...]: a receiver at end 1, port P1, that posts one receive of 4 KiB after quiet-ms
	local d=$1 log=$2 q=$3; shift 3
	env $COMMON $SIMENV RDMANY_CONNECT_TIMEOUT_MS=2000 "$@" RDMANY_SIM="$d:1" timeout 60 "$PEER" serve $P1 $q 1 4096 > "$log" 2>&1 &
	SP=$!; sleep 1
}
good2() {	# dir log [env words...]: a good client at end 2 sends 4 KiB to port P1 (TO: another port); its status
	local d=$1 log=$2; shift 2
	env $COMMON $SIMENV "$@" RDMANY_SIM="$d:2" timeout 40 "$PEER" send 127.0.0.1 ${TO:-$P1} 4096 > "$log" 2>&1
}
HELLO_BAD="incoming set-up refused: its hello does not hold this cable's key"

# ---- sim rows -----------------------------------------------------------------------------------------------------

r_forged_tag() {
	local d o=$LOGDIR/forged-tag; d=$(fresh forged-tag)
	sink1 "$d" "$o/sink.txt" $(M proof FI_RDMANY_TEST_NO_PROOF=1)
	$FORGER hello $P1 wrongtag > "$o/forger.txt" 2>&1
	sleep 1.5
	good2 "$d" "$o/good.txt"; local g=$?
	wait $SP; local s=$?; rm -rf "$d"
	local a=$(after "$o/forger.txt") l=$(n "$HELLO_BAD" "$o/sink.txt") r=$(reports "$o"/*.txt) v=1 e=1
	[ "$a" = 0 ] && [ "$l" -ge 1 ] && [ $g = 0 ] && [ $s = 0 ] && [ "$r" = 0 ] && v=0
	[ "${a:-0}" -ge 24 ] && e=0
	row forged-tag $v $e "$(cut -d: -f2- "$o/forger.txt"); refusal lines $l, good client $g, sink $s, sanitizer $r"
}

r_no_oracle() {
	local d o=$LOGDIR/no-oracle; d=$(fresh no-oracle)
	sink1 "$d" "$o/sink.txt" $(M proof FI_RDMANY_TEST_NO_PROOF=1)
	$FORGER probes $P1 20 > "$o/probes.txt" 2>&1
	sleep 1.5
	good2 "$d" "$o/good.txt"; local g=$?
	wait $SP; local s=$?; rm -rf "$d"
	local b=$(sed -n 's/.*bytes after the hellos: \([0-9]*\).*/\1/p' "$o/probes.txt") r=$(reports "$o"/*.txt) v=1 e=1
	grep -q '20 connections, 20 challenges' "$o/probes.txt" && [ "$b" = 0 ] && [ $g = 0 ] && [ $s = 0 ] && [ "$r" = 0 ] && v=0
	[ "${b:-0}" -ge 24 ] && e=0
	row no-oracle $v $e "$(cut -d: -f2- "$o/probes.txt"); good client $g, sink $s, sanitizer $r"
}

r_two_guess() {
	local d o=$LOGDIR/two-guess; d=$(fresh two-guess)
	sink1 "$d" "$o/sink.txt" $(M second-guess FI_RDMANY_TEST_SECOND_GUESS=1)
	$FORGER twoguess $P1 --key $KEY > "$o/forger.txt" 2>&1
	sleep 1.5
	good2 "$d" "$o/good.txt"; local g=$?
	wait $SP; local s=$?; rm -rf "$d"
	local a=$(sed -n 's/.*after the first hello: \([0-9]*\) bytes.*/\1/p' "$o/forger.txt") l=$(n "$HELLO_BAD" "$o/sink.txt")
	local r=$(reports "$o"/*.txt) v=1 e=1
	[ "$a" = 0 ] && [ "$l" = 1 ] && [ $g = 0 ] && [ $s = 0 ] && [ "$r" = 0 ] && v=0
	[ "${a:-0}" -ge 24 ] && e=0
	row two-guess $v $e "$(cut -d: -f2- "$o/forger.txt"); refusal lines $l; good client $g, sink $s, sanitizer $r"
}

r_claim() {	# name-claim | id-claim
	local which=$1 d o=$LOGDIR/$1; d=$(fresh $1)
	local extra="" claim="--name 127.0.0.1:$P2"
	[ $which = id-claim ] && { extra="FI_RDMANY_TEST_EP_ID=4660"; claim="$claim --epid 4660"; }
	sink1 "$d" "$o/sink.txt"
	env $COMMON $SIMENV $extra RDMANY_SIM="$d:2" timeout 30 "$TWO" sendfrom $P2 $P1 6000 > "$o/peer.txt" 2>&1 &
	local pp=$!; sleep 1.5
	$FORGER exchange $P1 good $claim > "$o/forger.txt" 2>&1
	wait $pp; local p=$?
	sleep 1
	good2 "$d" "$o/good.txt"; local g=$?
	wait $SP; local s=$?; rm -rf "$d"
	local l=$(n "$HELLO_BAD" "$o/sink.txt") r=$(reports "$o"/*.txt) v=1
	grep -q 'sproof of 0 bytes; reply of 0 bytes' "$o/forger.txt" && [ "$l" -ge 1 ] && grep -q 'sendfrom: ok' "$o/peer.txt" && \
		[ $g = 0 ] && [ $s = 0 ] && [ "$r" = 0 ] && v=0
	row $which $v 1 "$(cut -d: -f2- "$o/forger.txt"); real peer $p ($(grep -m1 sendfrom "$o/peer.txt")), refusal lines $l, good client $g, sink $s, sanitizer $r"
}

r_other_key() {	# other-key | other-key-off
	local which=$1 d o=$LOGDIR/$1; d=$(fresh $1)
	local off=""; [ $which = other-key-off ] && off="FI_RDMANY_TEST_NO_SERVER_PROOF=1 FI_RDMANY_TEST_NO_REPLY_MAC=1"
	sink1 "$d" "$o/sink.txt"
	good2 "$d" "$o/other.txt" FI_RDMANY_TEST_KEY_ALTER=1 FI_RDMANY_TEST_PRINT_KEY=1 $off; local c=$?
	sleep 1
	good2 "$d" "$o/good.txt"; local g=$?
	wait $SP; local s=$?; rm -rf "$d"
	local cl=$(n "the listener closed before its proof" "$o/other.txt") sl=$(n "$HELLO_BAD" "$o/sink.txt")
	local k=$(grep -c 'cable key "rdmany-sim/0"' "$o/other.txt") r=$(reports "$o"/*.txt) v=1
	[ $c != 0 ] && [ "$cl" -ge 1 ] && [ "$sl" -ge 1 ] && [ "$k" = 1 ] && [ $g = 0 ] && [ $s = 0 ] && [ "$r" = 0 ] && v=0
	row $which $v 1 "other-key client $c (key line $k; its line $cl), listener refusal $sl, good client $g, sink $s, sanitizer $r"
}

r_inject() {
	local d o=$LOGDIR/inject; d=$(fresh inject)
	env $COMMON $SIMENV RDMANY_CONNECT_TIMEOUT_MS=2000 $(M inject FI_RDMANY_TEST_NO_PROOF=1) $(M inject FI_RDMANY_TEST_NO_REQUEST_MAC=1) \
		RDMANY_SIM="$d:1" timeout 60 "$PEER" serve $P1 4000 1 4096 > "$o/serve.txt" 2>&1 &
	SP=$!; sleep 1
	env $COMMON $SIMENV FI_RDMANY_TEST_KEY_ALTER=1 FI_RDMANY_TEST_NO_SERVER_PROOF=1 FI_RDMANY_TEST_NO_REPLY_MAC=1 \
		RDMANY_SIM="$d:2" timeout 30 "$PEER" send 127.0.0.1 $P1 1000 > "$o/injector.txt" 2>&1; local c=$?
	good2 "$d" "$o/good.txt"; local g=$?
	wait $SP; local s=$?; rm -rf "$d"
	local r=$(reports "$o"/*.txt) v=1 e=1
	grep -q '^receive 1: ok 4096' "$o/serve.txt" && [ $c != 0 ] && [ $g = 0 ] && [ "$r" = 0 ] && v=0
	grep -q '^receive 1: ok 1000' "$o/serve.txt" && e=0
	row inject $v $e "injector $c, good client $g, server $s: $(grep '^receive' "$o/serve.txt" | tr '\n' ' ')sanitizer $r"
}

r_request_mac() {
	local d o=$LOGDIR/request-mac; d=$(fresh request-mac)
	sink1 "$d" "$o/sink.txt" $(M request-mac FI_RDMANY_TEST_NO_REQUEST_MAC=1)
	$FORGER exchange $P1 good --key $KEY --badmac > "$o/forger.txt" 2>&1
	sleep 1.5
	good2 "$d" "$o/good.txt"; local g=$?
	wait $SP; local s=$?; rm -rf "$d"
	local l=$(n "incoming set-up refused: its request does not hold this cable's key" "$o/sink.txt") r=$(reports "$o"/*.txt) v=1 e=1
	grep -q 'sproof of 24 bytes, proof_s ok; reply of 0 bytes' "$o/forger.txt" && [ "$l" -ge 1 ] && [ $g = 0 ] && [ $s = 0 ] && [ "$r" = 0 ] && v=0
	grep -q 'reply of 184 bytes' "$o/forger.txt" && e=0
	row request-mac $v $e "$(cut -d: -f2- "$o/forger.txt"); refusal lines $l, good client $g, sink $s, sanitizer $r"
}

r_replay() {
	local d o=$LOGDIR/replay; d=$(fresh replay)
	$FORGER listen $P2 capture --key $KEY --out "$o/cap" --secs 20 > "$o/capture.txt" 2>&1 &
	local lp=$!; sleep 0.5
	TO=$P2 good2 "$d" "$o/A.txt"
	wait $lp
	sink1 "$d" "$o/sink.txt"
	env $COMMON $SIMENV RDMANY_SIM="$d:2" timeout 60 "$PEER" send-late 127.0.0.1 $P1 4096 3000 > "$o/B.txt" 2>&1 &
	local bp=$! t0=$(date +%s.%N); sleep 1
	$FORGER replay $P1 "$o/cap.hello" "$o/cap.request" 8 > "$o/replay.txt" 2>&1 &
	local rp=$!
	wait $bp; local b=$? secs=$(echo "$(date +%s.%N) - $t0" | bc | cut -c1-5)
	wait $rp; wait $SP; local s=$?; rm -rf "$d"
	local l=$(n "$HELLO_BAD" "$o/sink.txt") r=$(reports "$o"/*.txt) v=1
	grep -q 'tag_c ok) and a request of 184 bytes (mac_c ok)' "$o/capture.txt" && grep -q 'challenge of 32 bytes; after the hello: 0 bytes' "$o/replay.txt" && \
		[ "$l" -ge 1 ] && [ $b = 0 ] && [ $s = 0 ] && [ "$r" = 0 ] && [ "$(echo "$secs < 6" | bc)" = 1 ] && v=0
	row replay $v 1 "$(cut -d: -f2- "$o/capture.txt"); $(cut -d: -f2- "$o/replay.txt"); refusal lines $l; B $b after ${secs}s, sink $s, sanitizer $r"
}

r_rogue() {
	local d o=$LOGDIR/rogue; d=$(fresh rogue)
	$FORGER listen $P1 rogue --secs 15 > "$o/rogue.txt" 2>&1 &
	local lp=$!; sleep 0.5
	good2 "$d" "$o/client.txt" $(M server-proof FI_RDMANY_TEST_NO_SERVER_PROOF=1) $(M early-request FI_RDMANY_TEST_EARLY_REQUEST=1)
	local c=$?; wait $lp; rm -rf "$d"
	local bf=$(sed -n 's/.*before its proof: \([0-9]*\) bytes.*/\1/p' "$o/rogue.txt") af=$(sed -n 's/.*after its proof: \([0-9]*\) bytes.*/\1/p' "$o/rogue.txt")
	local l=$(n "the listener did not prove this cable's key" "$o/client.txt") r=$(reports "$o"/*.txt) v=1 e=1
	grep -q 'hello of 48 bytes (version 4)' "$o/rogue.txt" && [ "$bf" = 0 ] && [ "$af" = 0 ] && [ $c = 1 ] && [ "$l" -ge 1 ] && [ "$r" = 0 ] && v=0
	if [ "$must" = early-request ]; then [ "${bf:-0}" -ge 184 ] && e=0; else [ "${af:-0}" -ge 184 ] && e=0; fi
	row rogue $v $e "$(cut -d: -f2- "$o/rogue.txt"); client $c, refusal lines $l, sanitizer $r"
}

r_reply_mac() {
	local d o=$LOGDIR/reply-mac; d=$(fresh reply-mac)
	$FORGER listen $P1 tamper --key $KEY --secs 15 > "$o/tamper.txt" 2>&1 &
	local lp=$!; sleep 0.5
	good2 "$d" "$o/client.txt" $(M reply-mac FI_RDMANY_TEST_NO_REPLY_MAC=1)
	local c=$?; wait $lp; rm -rf "$d"
	local l=$(n "reply refused: its MAC does not hold this cable's key" "$o/client.txt") u=$(n "the peer's device refused one more queue pair" "$o/client.txt")
	local r=$(reports "$o"/*.txt) v=1 e=1
	[ $c = 1 ] && [ "$l" -ge 1 ] && [ "$u" = 0 ] && [ "$r" = 0 ] && v=0
	[ "$u" -ge 1 ] && e=0
	row reply-mac $v $e "$(cut -d: -f2- "$o/tamper.txt"); client $c, MAC refusals $l, lines acting on the forged status $u, sanitizer $r"
}

r_version() {
	local d o=$LOGDIR/version k; d=$(fresh version)
	sink1 "$d" "$o/sink.txt"
	for k in v3 v2 v1; do $FORGER hello $P1 $k > "$o/$k.txt" 2>&1; sleep 1.1; done
	good2 "$d" "$o/good.txt"; local g=$?
	wait $SP; local s=$?
	local lines=0 nothing=0
	for k in 3 2 1; do grep -q "incoming set-up refused: set-up version $k; this end speaks 4" "$o/sink.txt" && lines=$((lines + 1)); done
	for k in v3 v2 v1; do [ "$(after "$o/$k.txt")" = 0 ] && nothing=$((nothing + 1)); done
	# a version 2 listener: the client sends nothing and refuses its reply with the version line
	$FORGER listen $P1 v2only --secs 8 > "$o/v2listener.txt" 2>&1 &
	local lp=$!; sleep 0.5
	good2 "$d" "$o/client-v2.txt"; local c2=$?
	wait $lp
	local cl=$(n "failed: set-up version 2; this end speaks 4" "$o/client-v2.txt")
	# a real version 3 client against this version 4 listener: both refuse at once
	local c3=- l3a=0 l3b=0 t3=-
	if [ -n "${OLD3_PLUGIN_DIR:-}" ]; then
		sink1 "$d" "$o/sink-for-v3.txt"
		local t0=$(date +%s.%N)
		env $COMMON $SIMENV FI_PROVIDER_PATH=$OLD3_PLUGIN_DIR RDMANY_SIM="$d:2" timeout 30 "$PEER" send 127.0.0.1 $P1 4096 > "$o/v3client.txt" 2>&1; c3=$?
		t3=$(echo "$(date +%s.%N) - $t0" | bc | cut -c1-4)
		kill $SP 2>/dev/null; wait $SP 2>/dev/null
		l3a=$(n "incoming set-up refused: set-up version 3; this end speaks 4" "$o/sink-for-v3.txt")
		l3b=$(n "set-up version 4; this end speaks 3" "$o/v3client.txt")
	fi
	# this version 4 client against real version 3 and version 2 listeners: no version line can come from them; the
	# client's own line names the case
	local o3=- o3l=0 o2=- o2l=0
	if [ -n "${OLD3_PLUGIN_DIR:-}" ]; then
		env $COMMON $SIMENV FI_PROVIDER_PATH=$OLD3_PLUGIN_DIR RDMANY_SIM="$d:1" timeout 30 "$PEER" sink $P1 10 > "$o/v3listener.txt" 2>&1 &
		local op=$!; sleep 1
		good2 "$d" "$o/client-v3.txt"; o3=$?
		kill $op 2>/dev/null; wait $op 2>/dev/null
		o3l=$(n "older set-up version (2 or 3), which waits for the client to speak first" "$o/client-v3.txt")
	fi
	if [ -n "${OLD_PLUGIN_DIR:-}" ]; then
		env $COMMON $SIMENV FI_PROVIDER_PATH=$OLD_PLUGIN_DIR RDMANY_SIM="$d:1" timeout 30 "$PEER" sink $P1 15 > "$o/v2real.txt" 2>&1 &
		local op2=$!; sleep 1
		good2 "$d" "$o/client-v2real.txt"; o2=$?
		kill $op2 2>/dev/null; wait $op2 2>/dev/null
		o2l=$(n "older set-up version (2 or 3), which waits for the client to speak first" "$o/client-v2real.txt")
	fi
	rm -rf "$d"
	local r=$(reports "$o"/*.txt) v=1
	[ $lines = 3 ] && [ $nothing = 3 ] && [ $g = 0 ] && [ $s = 0 ] && [ $c2 = 1 ] && [ "$cl" -ge 1 ] && \
		grep -q 'listener v2only: connection 1: received 0 bytes, version 0, type 0$' "$o/v2listener.txt" && \
		{ [ -z "${OLD3_PLUGIN_DIR:-}" ] || { [ "$c3" = 1 ] && [ "$l3a" -ge 1 ] && [ "$l3b" -ge 1 ] && [ "$o3" = 1 ] && [ "$o3l" = 1 ]; }; } && \
		{ [ -z "${OLD_PLUGIN_DIR:-}" ] || { [ "$o2" = 1 ] && [ "$o2l" = 1 ]; }; } && [ "$r" = 0 ] && v=0
	row version $v 1 "v3/v2/v1 first messages: $lines version lines, $nothing with nothing back; good client $g; v2 listener: client $c2, line $cl, \
$(cut -d: -f2- "$o/v2listener.txt"); a v3 client: $c3 in ${t3}s (listener's line $l3a, its own $l3b); against a real v3 listener: $o3 \
($o3l line), a real v2 listener: $o2 ($o2l line); sanitizer $r"
}

r_hello_checks() {
	local d o=$LOGDIR/hello-checks k ok=0 all="" t; d=$(fresh hello-checks)
	sink1 "$d" "$o/sink.txt"
	for k in end1 end0 end3 flags reserved extra twohellos; do
		$FORGER hello $P1 $k --key $KEY > "$o/$k.txt" 2>&1
		[ "$(after "$o/$k.txt")" = 0 ] && ok=$((ok + 1))
		all="$all $k:$(after "$o/$k.txt")"
		sleep 1.1	# a cause's lines are rate-limited to one a second
	done
	good2 "$d" "$o/good.txt"; local g=$?
	wait $SP; local s=$?; rm -rf "$d"
	local lines=0
	for t in "on this same end of the cable (end 1)" "a hello from end 0 of a cable" "a hello from end 3 of a cable" \
		"flags 0x01 or reserved" "flags 0x00 or reserved"; do
		grep -q "$t" "$o/sink.txt" && lines=$((lines + 1))
	done
	local x=$(n "more bytes than one hello (one guess of the key per connection)" "$o/sink.txt") r=$(reports "$o"/*.txt) v=1
	[ $ok = 7 ] && [ $lines = 5 ] && [ "$x" = 2 ] && [ $g = 0 ] && [ $s = 0 ] && [ "$r" = 0 ] && v=0
	row hello-checks $v 1 "bytes back after each hello:$all; $lines of 5 lines, more-bytes lines $x of 2; good client $g, sink $s, sanitizer $r"
}

r_challenge_checks() {
	local d o=$LOGDIR/challenge-checks k ok=0 lines=0 all=""; d=$(fresh challenge-checks)
	for k in end0 end2 reserved extra v3; do
		$FORGER listen $P1 badch --kind $k --secs 8 > "$o/l-$k.txt" 2>&1 &
		local lp=$!; sleep 0.4
		good2 "$d" "$o/c-$k.txt"; local c=$?
		wait $lp
		grep -q "the client sent 0 bytes after it" "$o/l-$k.txt" && [ $c = 1 ] && ok=$((ok + 1))
		grep -q -E 'malformed challenge|set-up version 3; this end speaks 4' "$o/c-$k.txt" && lines=$((lines + 1))
		all="$all $k:$(grep -o 'client sent [0-9]* bytes' "$o/l-$k.txt" | cut -d' ' -f3)"
	done
	rm -rf "$d"
	local r=$(reports "$o"/*.txt) v=1
	[ $ok = 5 ] && [ $lines = 5 ] && [ "$r" = 0 ] && v=0
	row challenge-checks $v 1 "bytes the client sent after each challenge:$all; $lines of 5 refusal lines; sanitizer $r"
}

r_random() {
	local d o=$LOGDIR/random; d=$(fresh random)
	sink1 "$d" "$o/sink-fail.txt" FI_RDMANY_TEST_RANDOM_FAIL=2
	good2 "$d" "$o/client-a.txt"; local a=$?
	kill $SP 2>/dev/null; wait $SP 2>/dev/null
	local sl=$(n "no random source for the challenge's nonce" "$o/sink-fail.txt") al=$(n "the listener sent no challenge and closed" "$o/client-a.txt")
	sink1 "$d" "$o/sink-b.txt"
	good2 "$d" "$o/client-b.txt" FI_RDMANY_TEST_RANDOM_FAIL=2; local b=$?
	local bl=$(n "no random source for the hello's nonce" "$o/client-b.txt")
	good2 "$d" "$o/good.txt"; local g=$?
	wait $SP; local s=$?
	sink1 "$d" "$o/sink-c.txt" FI_RDMANY_TEST_RANDOM_FAIL=1
	good2 "$d" "$o/client-c.txt" FI_RDMANY_TEST_RANDOM_FAIL=1; local c=$?
	wait $SP; local sc=$?; rm -rf "$d"
	local r=$(reports "$o"/*.txt) v=1
	[ $a = 1 ] && [ "$sl" -ge 1 ] && [ "$al" -ge 1 ] && [ $b = 1 ] && [ "$bl" -ge 1 ] && [ $g = 0 ] && [ $s = 0 ] && [ $c = 0 ] && [ $sc = 0 ] && [ "$r" = 0 ] && v=0
	row random $v 1 "listener without a source: client $a (its line $al), listener line $sl; client without one: $b (its line $bl), good client after $g, sink $s; getrandom failing alone at both: client $c, sink $sc; sanitizer $r"
}

r_source_cap() {
	local d o=$LOGDIR/source-cap; d=$(fresh source-cap)
	serve1 "$d" "$o/sink.txt" 5000 $(M cap FI_RDMANY_TEST_NO_PRESESSION_CAP=1)
	$FORGER flood $P1 127.0.0.2:64 4 --once > "$o/flood.txt" 2>&1 &
	local fp=$!; sleep 0.8
	good2 "$d" "$o/good.txt"; local g=$?
	wait $fp; wait $SP; local s=$?; rm -rf "$d"
	local at_once=$(sed -n 's/.*127.0.0.2: [0-9]* closed, \([0-9]*\) within 0.5 s.*/\1/p' "$o/flood.txt")
	local held=$(sed -n 's/.*within 0.5 s, \([0-9]*\) after 1.5 s or more.*/\1/p' "$o/flood.txt")
	local l=$(n "incoming set-up refused: 127.0.0.2 holds 8 unproven set-ups already" "$o/sink.txt") r=$(reports "$o"/*.txt) v=1 e=1
	[ "${at_once:-0}" = 56 ] && [ "${held:-0}" = 8 ] && [ "$l" -ge 1 ] && [ $g = 0 ] && grep -q '^receive 1: ok 4096' "$o/sink.txt" && \
		[ $s = 0 ] && [ "$r" = 0 ] && v=0
	[ "${at_once:-0}" = 0 ] && [ "${held:-0}" = 64 ] && e=0
	row source-cap $v $e "$(cut -d: -f2- "$o/flood.txt"); per-source lines $l; good client $g, receiver $s ($(grep -m1 '^receive' "$o/sink.txt")), sanitizer $r"
}

slow_of() { sed -n 's/.*slow 127.0.0.10: proof of 24 bytes, closed by the listener after \([0-9.]*\) s.*/\1/p' "$1"; }

r_fair_share() {
	local d o=$LOGDIR/fair-share spec="" i; d=$(fresh fair-share)
	for i in 2 3 4 5 6 7 8 9; do spec="$spec${spec:+,}127.0.0.$i:8"; done
	serve1 "$d" "$o/sink.txt" 6000 $(M cap FI_RDMANY_TEST_NO_PRESESSION_CAP=1) $(M evict-oldest FI_RDMANY_TEST_EVICT_OLDEST=1)
	$FORGER flood $P1 "$spec" 5 --slow 127.0.0.10 --key $KEY > "$o/flood.txt" 2>&1 &
	local fp=$!; sleep 1
	good2 "$d" "$o/good.txt"; local g=$?
	wait $fp; wait $SP; local s=$?; rm -rf "$d"
	local early=$(grep -o '[0-9]* within 0.5 s' "$o/flood.txt" | awk '{s += $1} END {print s + 0}') slow=$(slow_of "$o/flood.txt")
	local gl=$(n "incoming set-up given up: 64 unproven set-ups held" "$o/sink.txt") sv=$(n "one of 127.0.0.10's" "$o/sink.txt")
	local r=$(reports "$o"/*.txt) v=1 e=1
	[ -n "$slow" ] && [ "$(echo "$slow >= 1.8" | bc)" = 1 ] && [ "$early" -ge 1 ] && [ "$gl" -ge 1 ] && [ "$sv" = 0 ] && [ $g = 0 ] && \
		grep -q '^receive 1: ok 4096' "$o/sink.txt" && [ $s = 0 ] && [ "$r" = 0 ] && v=0
	if [ "$must" = cap ]; then [ "$early" = 0 ] && [ "$gl" = 0 ] && e=0
	else [ -n "$slow" ] && [ "$(echo "$slow < 1.0" | bc)" = 1 ] && [ "$sv" -ge 1 ] && e=0; fi
	row fair-share $v $e "slow client (proved the key) closed after ${slow:-?} s, attacker sockets given up within 0.5 s: $early, give-up lines $gl (naming the slow client $sv); good client $g, receiver $s ($(grep -m1 '^receive' "$o/sink.txt")), sanitizer $r"
}

r_fair_share_state() {
	local d o=$LOGDIR/fair-share-state spec="" i; d=$(fresh fair-share-state)
	for ((i = 11; i <= 93; i++)); do spec="$spec${spec:+,}127.0.0.$i:1"; done
	serve1 "$d" "$o/sink.txt" 6000 $(M evict-oldest FI_RDMANY_TEST_EVICT_OLDEST=1) $(M evict-state FI_RDMANY_TEST_EVICT_NO_STATE=1)
	$FORGER flood $P1 "$spec" 4 --once --slow 127.0.0.10 --key $KEY > "$o/flood.txt" 2>&1 &
	local fp=$!; sleep 1
	good2 "$d" "$o/good.txt"; local g=$?
	wait $fp; wait $SP; local s=$?; rm -rf "$d"
	local early=$(grep -o '[0-9]* within 0.5 s' "$o/flood.txt" | awk '{s += $1} END {print s + 0}') slow=$(slow_of "$o/flood.txt")
	local gl=$(n "incoming set-up given up: 64 unproven set-ups held" "$o/sink.txt") sv=$(n "one of 127.0.0.10's" "$o/sink.txt")
	local wr=$(n "still waiting for its hello, makes room" "$o/sink.txt")
	local r=$(reports "$o"/*.txt) v=1 e=1
	[ -n "$slow" ] && [ "$(echo "$slow >= 1.8" | bc)" = 1 ] && [ "$early" -ge 1 ] && [ "$gl" -ge 1 ] && [ "$wr" -ge 1 ] && [ "$sv" = 0 ] && \
		[ $g = 0 ] && grep -q '^receive 1: ok 4096' "$o/sink.txt" && [ $s = 0 ] && [ "$r" = 0 ] && v=0
	[ -n "$slow" ] && [ "$(echo "$slow < 1.0" | bc)" = 1 ] && [ "$sv" -ge 1 ] && e=0
	row fair-share-state $v $e "slow client (proved the key) closed after ${slow:-?} s; sockets given up within 0.5 s: $early; give-up lines $gl (a set-up still waiting for its hello $wr, the slow client's $sv); good client $g, receiver $s ($(grep -m1 '^receive' "$o/sink.txt")), sanitizer $r"
}

r_peer_host() {
	local d o=$LOGDIR/peer-host spec="" i; d=$(fresh peer-host)
	for ((i = 11; i <= 70; i++)); do spec="$spec${spec:+,}127.0.0.$i:1"; done
	spec="$spec,127.0.0.10:3:p,127.0.0.10:1"
	for ((i = 71; i <= 75; i++)); do spec="$spec,127.0.0.$i:1"; done
	serve1 "$d" "$o/sink.txt" 6000 $(M evict-state FI_RDMANY_TEST_EVICT_NO_STATE=1)
	$FORGER flood $P1 "$spec" 4 --once --key $KEY > "$o/flood.txt" 2>&1 &
	local fp=$!; sleep 1
	good2 "$d" "$o/good.txt"; local g=$?
	wait $fp; wait $SP; local s=$?; rm -rf "$d"
	local pe=$(sed -n 's/.*127.0.0.10: [0-9]* closed, \([0-9]*\) within 0.5 s.*/\1/p' "$o/flood.txt")
	local early=$(grep -o '[0-9]* within 0.5 s' "$o/flood.txt" | awk '{s += $1} END {print s + 0}')
	local gl=$(n "incoming set-up given up: 64 unproven set-ups held" "$o/sink.txt") r=$(reports "$o"/*.txt) v=1 e=1
	[ "${pe:-x}" = 0 ] && [ "$early" -ge 5 ] && [ "$gl" -ge 1 ] && [ $g = 0 ] && grep -q '^receive 1: ok 4096' "$o/sink.txt" && [ $s = 0 ] && [ "$r" = 0 ] && v=0
	[ "${pe:-0}" -ge 1 ] && e=0
	row peer-host $v $e "the peer host's 4 set-ups (3 proved the key): $pe given up within 0.5 s; all sockets given up within 0.5 s: $early; give-up lines $gl; good client $g, receiver $s, sanitizer $r"
}

r_relay() {
	local d o=$LOGDIR/relay; d=$(fresh relay)
	sink1 "$d" "$o/sink.txt" $(M relay FI_RDMANY_TEST_NO_PEER_CHECK=1)
	$FORGER listen $P2 relay --to $P1 --src 127.0.0.5 --secs 10 > "$o/relay.txt" 2>&1 &
	local lp=$!; sleep 0.5
	TO=$P2 good2 "$d" "$o/client.txt"; local c=$?
	wait $lp; kill $SP 2>/dev/null; wait $SP 2>/dev/null; rm -rf "$d"
	local l=$(n "incoming set-up refused: it names 127.0.0.1 but comes from 127.0.0.5" "$o/sink.txt") r=$(reports "$o"/*.txt) v=1 e=1
	[ $c = 1 ] && [ "$l" = 1 ] && grep -q 'relayed' "$o/relay.txt" && [ "$r" = 0 ] && v=0
	[ $c = 0 ] && e=0
	row relay $v $e "$(cut -d: -f2- "$o/relay.txt"); client $c ($(grep -m1 -o 'failed: [^(]*' "$o/client.txt")); name refusals $l; sanitizer $r"
}

r_sim_rule() {
	local d o=$LOGDIR/sim-rule; d=$(fresh sim-rule)
	env $COMMON $SIMENV FI_RDMANY_TEST_PRINT_KEY=1 RDMANY_SIM="$d:1" timeout 20 "$PEER" open-close > "$o/ports12.txt" 2>&1; local a=$?
	env $COMMON $SIMENV RDMANY_SIM_GROUP=24,28 RDMANY_SIM="$d-b:24" timeout 20 "$PEER" open-close > "$o/ports24.txt" 2>&1; local b=$?
	rm -rf "$d" "$d-b"
	local k=$(n 'device rdmany0: cable key "rdmany-sim:0" end 1 (rule simulated)' "$o/ports12.txt")
	local x=$(n "has no cable key for the set-up's proof: its end of the cable is 24, not 1 or 2" "$o/ports24.txt") r=$(reports "$o"/*.txt) v=1
	[ $a = 0 ] && [ "$k" = 1 ] && [ $b != 0 ] && [ "$x" = 1 ] && [ "$r" = 0 ] && v=0
	row sim-rule $v 1 "ports 1,2: status $a, key line $k; port 24: status $b, refusal $x; sanitizer $r"
}

r_switches() {
	if [ -n "${PLAIN_PLUGIN_DIR:-}" ] && [ -n "${ASAN_PLUGIN_DIR:-}" ]; then
		local np=$(strings "$PLAIN_PLUGIN_DIR/librdmany-fi.so" | grep -c FI_RDMANY_TEST_)
		local na=$(strings "$ASAN_PLUGIN_DIR/librdmany-fi.so" | grep -c FI_RDMANY_TEST_)
		local nt=$(strings "$TESTING_PLUGIN_DIR/librdmany-fi.so" | grep -c -E 'FI_RDMANY_TEST_(NO_PROOF|NO_SERVER_PROOF|NO_REPLY_MAC|NO_REQUEST_MAC|EARLY_REQUEST|SECOND_GUESS|NO_PRESESSION_CAP|KEY_ALTER|PRINT_KEY|HIDE_POSITION|RANDOM_FAIL|EVICT_OLDEST|EVICT_NO_STATE)$')
		local v=1; [ "$np" = 0 ] && [ "$na" = 0 ] && [ "$nt" = 13 ] && v=0
		row switches $v 1 "FI_RDMANY_TEST_ strings: plain $np, plain ASan $na; the proof's 13 in the testing build: $nt"
	else
		row switches 1 1 "give PLAIN_PLUGIN_DIR and ASAN_PLUGIN_DIR"
	fi
}

r_offer_sim() {
	local d o=$LOGDIR/offer-sim; d=$(fresh offer-sim)
	env $COMMON $SIMENV RDMANY_SIM="$d:1" timeout 20 "$FABTESTS/fi_info" -p rdmany > "$o/fi_info.txt" 2>&1; local a=$?
	rm -rf "$d"
	local dm=$(grep -c 'domain: *rdmany0' "$o/fi_info.txt") r=$(reports "$o"/*.txt) v=1
	[ $a = 0 ] && [ "$dm" -ge 1 ] && [ "$r" = 0 ] && v=0
	row offer-sim $v 1 "fi_info $a, entries for rdmany0 $dm, sanitizer $r"
}

r_accept_drain() {
	local d o=$LOGDIR/accept-drain; d=$(fresh accept-drain)
	serve1 "$d" "$o/sink.txt" 9000 FI_RDMANY_TEST_PASS_DELAY_MS=20 $(M accept FI_RDMANY_TEST_ACCEPT_ONE=1)
	$FORGER synflood $P1 127.0.0.2 1000 7 > "$o/flood.txt" 2>&1 &
	local fp=$!; sleep 1.5
	$FORGER probe $P1 --src 127.0.0.3 --secs 10 > "$o/probe.txt" 2>&1
	good2 "$d" "$o/good.txt"; local g=$?
	wait $fp; wait $SP; local s=$?; rm -rf "$d"
	local t=$(sed -n 's/^probe: connected in \([0-9.]*\) s/\1/p' "$o/probe.txt") r=$(reports "$o"/*.txt) v=1 e=1
	[ -n "$t" ] && [ "$(echo "$t < 0.5" | bc)" = 1 ] && [ $g = 0 ] && grep -q '^receive 1: ok 4096' "$o/sink.txt" && [ $s = 0 ] && [ "$r" = 0 ] && v=0
	{ [ -z "$t" ] || [ "$(echo "$t >= 1.0" | bc)" = 1 ]; } && e=0
	row accept-drain $v $e "$(cat "$o/probe.txt"); $(cat "$o/flood.txt"); good client $g, receiver $s ($(grep -m1 '^receive' "$o/sink.txt")), sanitizer $r"
}

r_causes() {
	local d o=$LOGDIR/causes spec="127.0.0.2:9" i; d=$(fresh causes)
	for i in 3 4 5 6 7 8 9; do spec="$spec,127.0.0.$i:8"; done
	spec="$spec,127.0.0.10:1"
	serve1 "$d" "$o/sink.txt" 5000 $(M limiter FI_RDMANY_TEST_ONE_LIMITER=1)
	local t0=$(date +%s.%N)
	$FORGER flood $P1 "$spec" 3 --once > "$o/flood.txt" 2>&1 &
	local fp=$!; sleep 0.3
	$FORGER hello $P1 v2 > "$o/v2.txt" 2>&1
	$FORGER hello $P1 wrongtag > "$o/tag.txt" 2>&1
	$FORGER hello $P1 end1 --key $KEY > "$o/end1.txt" 2>&1
	local dt=$(echo "$(date +%s.%N) - $t0" | bc | cut -c1-4)
	wait $fp
	good2 "$d" "$o/good.txt"; local g=$?
	wait $SP; local s=$?; rm -rf "$d"
	local c=0 t
	for t in "set-up version 2; this end speaks 4" "its hello does not hold this cable's key" "on this same end of the cable" \
		"127.0.0.2 holds 8 unproven set-ups already" "incoming set-up given up: 64 unproven set-ups held"; do
		grep -q "$t" "$o/sink.txt" && c=$((c + 1))
	done
	local r=$(reports "$o"/*.txt) v=1 e=1
	[ $c = 5 ] && [ $g = 0 ] && [ $s = 0 ] && [ "$r" = 0 ] && v=0
	[ $c -le 2 ] && e=0
	row causes $v $e "$c of 5 causes' lines, the five within ${dt}s (each forger waits up to 2 s for an answer); good client $g, receiver $s, sanitizer $r"
}

r_held_proof() {
	local d o=$LOGDIR/held-proof; d=$(fresh held-proof)
	serve1 "$d" "$o/sink.txt" 8000
	good2 "$d" "$o/held.txt" FI_RDMANY_TEST_PROOF_DELAY_MS=3000 &
	local hp=$!; sleep 0.7
	$FORGER exchange $P1 good --key $KEY > "$o/other1.txt" 2>&1; sleep 0.8
	$FORGER exchange $P1 good --key $KEY > "$o/other2.txt" 2>&1
	wait $hp; local h=$?
	good2 "$d" "$o/good.txt"; local g=$?
	wait $SP; local s=$?; rm -rf "$d"
	local hl=$(n "the listener closed before its reply" "$o/held.txt")
	local sl=$(n "no whole request within 2 s of its accept (state WAIT_REQUEST, 0 of 184 bytes)" "$o/sink.txt")
	local ok=$(cat "$o"/other*.txt | grep -c 'proof_s ok; reply of 184 bytes, status [0-9]*, mac_s ok')
	local r=$(reports "$o"/*.txt) v=1
	[ $h = 1 ] && [ "$hl" = 1 ] && [ "$sl" = 1 ] && [ "$ok" = 2 ] && [ $g = 0 ] && grep -q '^receive 1: ok 4096' "$o/sink.txt" && [ "$r" = 0 ] && v=0
	row held-proof $v 1 "held client $h ($hl line), listener's give-up $sl; the other sessions answered meanwhile: $ok of 2 ($(cut -d: -f2- "$o/other1.txt")); a client after $g ($(grep -m1 '^receive' "$o/sink.txt")); sanitizer $r"
}

r_held_by_rtr() {
	local d o=$LOGDIR/held-by-rtr g3="RDMANY_SIM_GROUP=1,2,3"; d=$(fresh held-by-rtr)
	serve1 "$d" "$o/B.txt" 9000 $g3 FI_RDMANY_TEST_PASS_DELAY_MS=800
	$FORGER listen $P2 rtrhold --key $KEY --secs 14 > "$o/A.txt" 2>&1 &
	local ap=$!; sleep 0.5
	env $COMMON $SIMENV $g3 RDMANY_CONNECT_TIMEOUT_MS=6000 RDMANY_SIM="$d:2" timeout 40 "$TWO" ackpair $P1 $P2 > "$o/client.txt" 2>&1
	local c=$?
	wait $ap; kill $SP 2>/dev/null; wait $SP 2>/dev/null; rm -rf "$d"
	local cl=$(n "set-up toward 127.0.0.1:$P1 failed: the listener closed before its proof" "$o/client.txt")
	local bl=$(n "no whole request within 2 s of its accept (state WAIT_HELLO, 0 of 48 bytes)" "$o/B.txt")
	local s1=$(grep -m1 '^send 1' "$o/client.txt") r=$(reports "$o"/*.txt) v=1
	[ "$cl" = 1 ] && [ "$bl" = 1 ] && echo "$s1" | grep -q 'failed' && grep -q 'naming port 3' "$o/A.txt" && [ "$r" = 0 ] && v=0
	row held-by-rtr $v 1 "B gave up $bl; client: $cl line ($s1; $(grep -m1 '^send 2' "$o/client.txt")); $(cut -d: -f2- "$o/A.txt"); sanitizer $r"
}

# ---- soft rows ----------------------------------------------------------------------------------------------------

SOFTENV() { echo "RDMAV_DRIVERS=${RDMAV_DRIVERS:-}"; }
plugin_key() {	# device log [env words...]: the plug-in's key line for the device, from fi_setup_peer open-close
	local dev=$1 log=$2; shift 2
	env $COMMON $(SOFTENV) FI_RDMANY_TEST_PRINT_KEY=1 FI_RDMANY_DEVICES=$dev "$@" timeout 30 "$PEER" open-close > "$log" 2>&1
}
keyof() { sed -n "s/.*device $1: cable key \"\([^\"]*\)\" end \([0-9]*\).*/\1 end \2/p" "$2" | head -1; }

s_served() {
	local o=$LOGDIR/served; rm -rf "$o"; mkdir -p "$o"
	env $COMMON $(SOFTENV) FI_RDMANY_TEST_PRINT_KEY=1 FI_RDMANY_DEVICES=${DEV0:-rdmanys0} timeout 60 "$PEER" sink $P1 30 > "$o/sink.txt" 2>&1 &
	local sp=$!; sleep 1
	env $COMMON $(SOFTENV) FI_RDMANY_TEST_PRINT_KEY=1 FI_RDMANY_DEVICES=${DEV1:-rdmanys1} timeout 40 "$PEER" send 127.0.0.1 $P1 65536 > "$o/client.txt" 2>&1
	local c=$?; wait $sp; local s=$?
	local r=$(reports "$o"/*.txt) v=1
	[ $c = 0 ] && [ $s = 0 ] && [ "$r" = 0 ] && grep -q '(rule position)' "$o/sink.txt" && v=0
	row served $v 1 "client $c, sink $s, sanitizer $r; keys: $(grep -h -o 'device [a-z0-9]*: cable key.*' "$o"/*.txt | tr '\n' ';')"
}

s_key_equal() {	# key-equal | no-sim-rule
	local which=$1 o=$LOGDIR/$1 dev ok=0 detail="" simenv=""; rm -rf "$o"; mkdir -p "$o"
	[ $which = no-sim-rule ] && simenv="RDMANY_SIM=$SIM_TMP/rdfi-proof-nosim:1 RDMANY_SIM_GROUP=1,2 RDMANY_BACKEND=shm"
	"${RCM_KEY_PRINT:?give RCM_KEY_PRINT}" ${DEV0:-rdmanys0} ${DEV1:-rdmanys1} > "$o/rcm.txt" 2>&1
	for dev in ${DEV0:-rdmanys0} ${DEV1:-rdmanys1}; do
		plugin_key $dev "$o/plugin-$dev.txt" $simenv $(M key FI_RDMANY_TEST_KEY_ALTER=1)
		local a b
		a=$(keyof $dev "$o/rcm.txt"); b=$(keyof $dev "$o/plugin-$dev.txt")
		[ -n "$a" ] && [ "$a" = "$b" ] && grep -q "device $dev: .*(rule position)" "$o/plugin-$dev.txt" && ok=$((ok + 1))
		detail="$detail $dev: rcm [$a] plug-in [$b];"
	done
	local sim=$(cat "$o"/plugin-*.txt | grep -c 'rule simulated') r=$(reports "$o"/*.txt) v=1 e=1
	[ $ok = 2 ] && [ "$sim" = 0 ] && [ "$r" = 0 ] && v=0
	cat "$o"/plugin-*.txt | grep -q 'cable key "[0-9a-f-]*/[0-9a-f-]*"' && [ $ok = 0 ] && e=0
	row $which $v $e "$detail rule simulated $sim times, sanitizer $r"
}

s_offer() {
	local o=$LOGDIR/offer dev=${DEV0:-rdmanys0}; rm -rf "$o"; mkdir -p "$o"
	env $COMMON $(SOFTENV) FI_RDMANY_DEVICES=$dev timeout 20 "${FABTESTS:?}/fi_info" -p rdmany > "$o/plain.txt" 2>&1; local a=$?
	env $COMMON $(SOFTENV) FI_RDMANY_DEVICES=$dev FI_RDMANY_TEST_HIDE_POSITION=1 $(M getinfo FI_RDMANY_TEST_GETINFO_ALL=1) \
		timeout 20 "$FABTESTS/fi_info" -p rdmany > "$o/hidden.txt" 2>&1; local b=$?
	local da=$(grep -c "domain: *$dev" "$o/plain.txt") db=$(grep -c "domain: *$dev" "$o/hidden.txt")
	local l=$(n "device $dev not offered: it has no cable key for the set-up's proof: its attribute .position. cannot be read" "$o/hidden.txt")
	local r=$(reports "$o"/*.txt) v=1 e=1
	[ $a = 0 ] && [ "$da" -ge 1 ] && [ $b != 0 ] && [ "$db" = 0 ] && grep -q 'No data available' "$o/hidden.txt" && [ "$l" = 1 ] && [ "$r" = 0 ] && v=0
	[ "$db" -ge 1 ] && [ "$l" = 0 ] && e=0
	row offer $v $e "with a key rule: fi_info $a, entries $da; position hidden: fi_info $b, entries $db, not-offered lines $l; sanitizer $r"
}

s_uuid() {	# uuid-zero-peer | uuid-zero-local | uuid-equal | uuid-good
	local which=$1 o=$LOGDIR/$1 dev=${DEV0:-rdmanys0} z=00000000-0000-0000-0000-000000000000
	local a=11111111-2222-3333-4444-555555555555 b=aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee loc rem cause
	case $which in
	uuid-zero-peer) loc=$a rem=$z cause="an all-zero domain UUID at its far end (a peer that gave no identity)" ;;
	uuid-zero-local) loc=$z rem=$a cause="an all-zero domain UUID at its own end" ;;
	uuid-equal) loc=$a rem=$a cause="the same domain UUID at both ends" ;;
	uuid-good) loc=$a rem=$b cause= ;;
	esac
	rm -rf "$o"; mkdir -p "$o/pos"
	echo "test present 1 keep_paths 1 local $loc peer $rem drop_pending 1 revive 1" > "$o/pos/position"
	local pd="FI_RDMANY_TEST_POSITION_DIR=$o/pos"
	env $COMMON $(SOFTENV) FI_RDMANY_DEVICES=$dev $pd $(M uuid FI_RDMANY_TEST_NO_UUID_CHECK=1) timeout 20 \
		"${FABTESTS:?}/fi_info" -p rdmany > "$o/fi_info.txt" 2>&1; local i=$?
	plugin_key $dev "$o/open.txt" $pd FI_RDMANY_TEST_GETINFO_ALL=1 $(M uuid FI_RDMANY_TEST_NO_UUID_CHECK=1)
	local c=$? e=$(grep -c "domain: *$dev" "$o/fi_info.txt") k=$(keyof $dev "$o/open.txt") r=$(reports "$o"/*.txt) v=1 ev=1
	if [ -z "$cause" ]; then
		[ $i = 0 ] && [ "$e" -ge 1 ] && [ $c = 0 ] && [ "$k" = "$a|$b end 1" ] && [ "$r" = 0 ] && v=0
		row $which $v 1 "fi_info $i, entries $e; open-close $c, key [$k]; sanitizer $r"
		return
	fi
	local l1=$(n "device $dev not offered: it has no cable key for the set-up's proof: its .position. names $cause" "$o/fi_info.txt")
	local l2=$(n "device $dev refused: it has no cable key for the set-up's proof: its .position. names $cause" "$o/open.txt")
	[ $i != 0 ] && [ "$e" = 0 ] && [ "$l1" = 1 ] && [ $c != 0 ] && [ "$l2" = 1 ] && [ -z "$k" ] && [ "$r" = 0 ] && v=0
	[ "$e" -ge 1 ] && [ -n "$k" ] && ev=0
	row $which $v $ev "not offered: fi_info $i, entries $e, line $l1; offered all the same: open-close $c, domain refusal $l2, key [$k]; sanitizer $r"
}

s_position_hidden() {
	local o=$LOGDIR/position-hidden; rm -rf "$o"; mkdir -p "$o"
	local sim="RDMANY_SIM=$SIM_TMP/rdfi-proof-nosim:1 RDMANY_SIM_GROUP=1,2 RDMANY_BACKEND=shm"
	plugin_key ${DEV0:-rdmanys0} "$o/plugin.txt" FI_RDMANY_TEST_HIDE_POSITION=1 $sim
	local c=$? l=$(n "not offered: it has no cable key for the set-up's proof: its attribute .position. cannot be read" "$o/plugin.txt")
	plugin_key ${DEV0:-rdmanys0} "$o/plugin-all.txt" FI_RDMANY_TEST_HIDE_POSITION=1 FI_RDMANY_TEST_GETINFO_ALL=1 $sim
	local c2=$? l2=$(n "refused: it has no cable key for the set-up's proof: its attribute .position. cannot be read" "$o/plugin-all.txt")
	local k=$(cat "$o"/plugin*.txt | grep -c 'cable key "') r=$(reports "$o"/*.txt) v=1
	[ $c != 0 ] && [ "$l" = 1 ] && [ $c2 != 0 ] && [ "$l2" = 1 ] && [ "$k" = 0 ] && [ "$r" = 0 ] && v=0
	row position-hidden $v 1 "not offered: open-close $c, line $l; offered all the same: open-close $c2, domain refusal $l2; key lines $k, sanitizer $r"
}

# ---- the run -------------------------------------------------------------------------------------------------------

ROWS="$*"
sel() { [ -z "$ROWS" ] || [[ " $ROWS " == *" $1 "* ]]; }
case $mode in
sim)
	: "${FABTESTS:?}" "${ENGINE_LIB:?}" "${TWO:?}"
	sel forged-tag && r_forged_tag
	sel no-oracle && r_no_oracle
	sel two-guess && r_two_guess
	sel name-claim && r_claim name-claim
	sel id-claim && r_claim id-claim
	sel other-key && r_other_key other-key
	sel other-key-off && r_other_key other-key-off
	sel inject && r_inject
	sel request-mac && r_request_mac
	sel replay && r_replay
	sel rogue && r_rogue
	sel reply-mac && r_reply_mac
	sel version && r_version
	sel hello-checks && r_hello_checks
	sel challenge-checks && r_challenge_checks
	sel random && r_random
	sel source-cap && r_source_cap
	sel fair-share && r_fair_share
	sel fair-share-state && r_fair_share_state
	sel peer-host && r_peer_host
	sel relay && r_relay
	sel sim-rule && r_sim_rule
	sel offer-sim && r_offer_sim
	sel accept-drain && r_accept_drain
	sel causes && r_causes
	sel held-proof && r_held_proof
	sel held-by-rtr && r_held_by_rtr
	sel switches && r_switches ;;
mustfail-proof) : "${ENGINE_LIB:?}"; r_forged_tag; r_no_oracle ;;
mustfail-second-guess) : "${ENGINE_LIB:?}"; r_two_guess ;;
mustfail-request-mac) : "${ENGINE_LIB:?}"; r_request_mac ;;
mustfail-inject) : "${ENGINE_LIB:?}"; r_inject ;;
mustfail-server-proof|mustfail-early-request) : "${ENGINE_LIB:?}"; r_rogue ;;
mustfail-reply-mac) : "${ENGINE_LIB:?}"; r_reply_mac ;;
mustfail-relay) : "${ENGINE_LIB:?}"; r_relay ;;
mustfail-cap) : "${ENGINE_LIB:?}"; r_source_cap; r_fair_share ;;
mustfail-accept) : "${ENGINE_LIB:?}"; r_accept_drain ;;
mustfail-limiter) : "${ENGINE_LIB:?}"; r_causes ;;
mustfail-evict-oldest) : "${ENGINE_LIB:?}"; r_fair_share; r_fair_share_state ;;
mustfail-evict-state) : "${ENGINE_LIB:?}"; r_fair_share_state; r_peer_host ;;
soft|mustfail-key|mustfail-getinfo|mustfail-uuid)
	: "${RDMAV_DRIVERS:?}" "${RCM_KEY_PRINT:?}"
	[ "$(ulimit -l)" = unlimited ] || { echo "ulimit -l is $(ulimit -l): unlimited needed (memlock-exec.sh)"; exit 2; }
	if [ $mode = soft ]; then
		sel served && s_served
		sel key-equal && s_key_equal key-equal
		sel no-sim-rule && s_key_equal no-sim-rule
		sel position-hidden && s_position_hidden
		sel offer && s_offer
		for u in uuid-zero-peer uuid-zero-local uuid-equal uuid-good; do sel $u && s_uuid $u; done
	elif [ $mode = mustfail-key ]; then
		s_key_equal key-equal
	elif [ $mode = mustfail-getinfo ]; then
		s_offer
	else
		s_uuid uuid-zero-peer
	fi ;;
esac
echo "passed $pass, failed $fail ($LOGDIR)"
[ $fail = 0 ] && { echo "SERIES PASS"; exit 0; }
echo "SERIES FAIL"; exit 1
