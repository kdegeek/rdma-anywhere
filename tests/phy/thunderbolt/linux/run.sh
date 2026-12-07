#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# run.sh <build directory> - the library's cable scenarios and benchmark over
# phy/thunderbolt/linux/user/tb_link_linux.c, on the emulation of the rdmany_tb kernel module and of
# the two host interfaces (RDMANY_TB_EMU=1): no hardware, no kernel module.
#
# What this covers: the driver's descriptors, ring indexes, slot bookkeeping,
# address checks and its three doorbell modes (post: descriptors mapped
# read-only and written by the "kernel"; ioctl: written by the process, index
# by the "kernel"; map: both by the process), with and without the
# controller's end-to-end flow control as the emulation models it.
# What it does not cover: the kernel module itself and the controllers.
set -u
OUT="${1:?build directory}"
fail=0
# run <title> <command...>: a step; a test_verbs step must give one verdict line per scenario it asks for
. "$(dirname "$0")/../../../rdmany/engine/verdicts.sh"

LINK_RESTART="peer-restart peer-restart-late peer-restart-reconnect-first"
LINK_ALL="order backpressure wrap wrap-small-arena limits peer-closes peer-closes-quiet peer-killed $LINK_RESTART reliable peer-never-comes peer-never-comes-unreliable seven-queue-pairs two-threads os-sge8 os-recv-zero-sge os-keys os-prot-recv-noflag os-prot-sge-wrap os-prot-recv-dereg os-prot-recv-dereg-reuse os-prot-recv-dereg-alias"
LINK_EAGER="order backpressure wrap wrap-small-arena seven-queue-pairs two-threads os-sge8 os-recv-zero-sge"
# all the processes of a scenario on one processor (taskset; skipped, with a line, where there is none)
one_cpu() {
  if ! command -v taskset > /dev/null 2>&1; then
    echo "== $1: skipped (no taskset on this system)"; return 0
  fi
  cpu=$(taskset -cp $$ 2>/dev/null | sed -n 's/.*: *\([0-9][0-9]*\).*/\1/p')
  [ -n "$cpu" ] || { echo "== $1: skipped (this process's processors could not be read)"; return 0; }
  t="$1"; shift
  run "$t, processor $cpu" taskset -c "$cpu" "$@"
}

perf() {
  mode="$1"; shift
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-tblinux-perf-$$"; rm -rf "$dir"
  port=$(free_port)
  RDMANY_BACKEND=sim RDMANY_SIM="$dir:1" "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  RDMANY_BACKEND=sim RDMANY_SIM="$dir:2" "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1; rc=$?
  wait "$spid" || rc=1
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode failed"; cat "$dir.server"; }
  rm -rf "$dir" "$dir.server"
  return "$rc"
}
perf_env() { e="$1"; shift; ( export $e; perf "$@" ); }

# the device path's armed flag between the arming thread and a sender (the race itself: make races)
run "linux link, device path: the armed flag between two threads" "$OUT/test_armed"
# a claim the module refuses while an adopted lane's previous owner has frames pending (EAGAIN): the link opens without
# its lane and makes the claim again at its calls, bounded (RDMANY_TB_ADOPT_WAIT_MS)
run "linux link, device path: the claim made again while the previous owner's frames are pending" "$OUT/test_adoptwait"
# the transport's walk at exit over the Linux link's emulation (tests/rdmany/engine/run.sh says what each row shows): a child made
# by fork leaves its parent's links alone, and a link's lock another thread holds at exit is not waited for; each with
# its run that must fail. Their processes end with devices open: the leak check off under AddressSanitizer.
run "linux link: the walk at exit, a child made by fork and a link's lock held by another thread" \
  env "ASAN_OPTIONS=${ASAN_OPTIONS:-} detect_leaks=0" RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" \
  fork-child-exit fork-child-exit-any-pid-is-caught exit-lock-held exit-lock-held-unbounded-is-caught
# the same walk over a link with no room toward a peer that takes nothing (its window used up, or its ring full)
run "linux link: the walk at exit, a link with no room toward a peer that takes nothing" \
  env "ASAN_OPTIONS=${ASAN_OPTIONS:-} detect_leaks=0" RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" \
  exit-window-full exit-ring-full
# a claim the module refuses EBUSY, said from the device's lanes attribute (tb_link_linux.c, tbx_busy_say): who holds the
# cable, a lane an earlier process left with frames pending or under another geometry, the attribute unreadable, and
# today's line where it explains nothing; with today's line everywhere (RDMANY_TEST_BUSY_OLD=1, the suite's build
# only) owner-named must fail for its reason
run "linux link, device path: a claim refused because the cable is taken, said plainly" "$OUT/test_busyline"
run "linux link, device path: with today's line (RDMANY_TEST_BUSY_OLD=1), owner-named must fail" \
  must_fail "the refusal does not name the holder" "$OUT/test_busyline" --old

for bell in post ioctl map; do
  E="RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim"
  run "linux link, doorbell $bell: scenarios, base behaviour" env $E RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
  run "linux link, doorbell $bell: scenarios, the backend's defaults" env $E "$OUT/test_verbs" $LINK_EAGER
  run "linux link, doorbell $bell: scenarios, small window" env $E RDMANY_EAGER=0 RDMANY_LINK_WINDOW_LOG2=22 "$OUT/test_verbs" order backpressure wrap $LINK_RESTART
  run "linux link, doorbell $bell: ping-pong, payload checked" perf_env "RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_EAGER=0" lat -n 2000 -v -s 8,4096,16384,524288,1048576,8000000
  run "linux link, doorbell $bell: streaming" perf_env "RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell" bw -n 4000 -s 4096,65536,1048576
done
# One-sided operations (the engine's design notes, section 22) over the Linux link, doorbell post and map
OS="os-write os-write-uc os-imm os-imm-uc os-reset-held os-read os-order os-read-fence os-refusals os-peer-without os-prot-key os-prot-noflag-qp os-prot-shape os-prot-session os-prot-tail os-dereg-race os-two-threads os-peer-leaves-reads os-uc-drop os-arm-lazy os-write-nostray os-qp-index-clash os-prot-qp-err os-dereg-bind-race os-imm-forged-len os-imm-forged-side os-imm-forged-flag os-imm-forged-noflag os-imm-forged-zero os-imm-ring-wrap os-imm-forged-session os-imm-forged-reset os-imm-forged-partial os-prot-uc-cut os-read-budget os-read-budget-edge os-prot-uc-budget os-prot-late-read os-prot-engine-err os-prot-dereg-queued os-ll128-order os-fastreduce os-post-before-up os-prot-read-dereg-alias"
AT="atom-basic atom-concurrent atom-peer-without atom-prot-align atom-prot-noflag-mr atom-prot-noflag-qp atom-prot-after"
for bell in post map; do
  run "linux link, doorbell $bell: one-sided operations" env RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim \
    "$OUT/test_verbs" $OS $AT
done
# The forgeries exist only in test_verbs's own copy of the library (Makefile, RDMANY_TESTING): the library as built to
# be used sends what its application asked, which these scenarios do not expect, so each must fail there; and it
# names none of their switches (as tests/rdmany/engine/run.sh checks for the library's own build). Each must fail for its
# reason: the words of its FAIL line, the forgery taken (forged_reason, verdicts.sh; must_fail there too).
for sc in os-imm-forged-len os-imm-forged-side os-imm-forged-flag os-imm-forged-session os-imm-forged-reset \
    os-imm-forged-partial os-prot-uc-cut; do
  run "linux link: the library as built to be used forges nothing: $sc must fail there" \
    must_fail "$(forged_reason $sc)" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs_plain" $sc
done
run "linux link: the library as built to be used names no forging switch" \
  no_forging_names "$OUT/librdmany-engine-testing.a" "$OUT/librdmany-engine.a"
# A queue pair bound again before the peer's close of the earlier channel arrived (tests/rdmany/engine/run.sh says more)
for be in sim sim-lanes; do
  run "linux link, $be: a queue pair bound again before the peer's close of the earlier channel arrived" \
    env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" qp-reset-rebind qp-reset-rebind-unbound \
    qp-reset-rebind-target-first qp-reset-oneside-unbound qp-reset-oneside-bound qp-reset-oneside-up \
    rv-reset-late-peer rv-reset-late-peer-unbound rv-peer-restart-stale rv-peer-restart-stale-honest \
    qp-settle-destroy qp-passive-no-helper rv-peer-restart-arena rv-arena-clear-race rv-held-burst \
    rv-send-split-session
done
# What had arrived whole is delivered before anything is flushed (tests/rdmany/engine/run.sh says more)
for r2 in 0 1; do
  run "linux link, stage R2 $r2: what had arrived is delivered before the flush" env RDMANY_TB_EMU=1 \
    RDMANY_TEST_BACKEND=sim RDMANY_LINK_R2=$r2 "$OUT/test_verbs" drain-closed-send-first drain-killed-send-first \
    drain-pingpong-end drain-never-up rv-srq-drain-lastwqe
done
# Keep-alive with a slow helper (the engine's design notes, section 15.4)
run "linux link: keep-alive with a slow helper" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" keepalive-slow-helper
# The progress thread's hold (the engine's design notes, section 22.4): never backing off, and naps for ever
run "linux link: a progress thread that never backs off (RDMANY_RMA_SPIN_US=inf), or naps for ever" \
  env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim RDMANY_RMA_SPIN_US=inf "$OUT/test_verbs" os-hold-forever os-hold-naps
# Datagrams (docs, section 1) over the emulated module, in the three doorbell modes, and striped. Not ud-off-drop:
# its sender needs a test switch that only the engine suite's copy of the library has (rdmany/engine/Makefile, RDMANY_TESTING)
UD="ud-ah ud-unicast ud-pingpong ud-drops ud-peer-left ud-never-came ud-peer-without ud-dummy-qp ud-with-rc ud-destroy-busy ud-win-stray ud-other-cable ud-forged-source ud-reply-gid ud-recv-readonly ud-prot-recv-dereg ud-prot-recv-dereg-alias ud-loopback ud-close-waiting ud-off-must-fail"
for bell in post ioctl map; do
  run "linux link, doorbell $bell: datagrams" env RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" $UD
done
run "striped linux link: datagrams" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim-lanes "$OUT/test_verbs" $UD
# a device closed with a connected queue pair left alive and a send of it waiting, then opened again (the close
# destroys the queue pair; its must-fail run is the engine suite's, under AddressSanitizer)
for be in sim sim-lanes; do
  run "linux link, $be: queue pairs left at a device's close" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=$be \
    "$OUT/test_verbs" close-qp-queued close-qp-queued-rc
done
run "linux link, no end-to-end flow control: datagrams" env RDMANY_TB_EMU=1 RDMANY_TB_E2E=0 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" ud-unicast ud-drops ud-with-rc
# Loopback (the engine's design notes, section 29): a device's queue pairs toward the device itself, on its loop node,
# beside its cable's link (here the Linux link on its emulation, plain and striped)
for be in sim sim-lanes; do
  run "linux link, $be: loopback, queue pairs toward their own device" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=$be \
    "$OUT/test_verbs" rc-loopback uc-loopback loopback-other
done
# A peer's restart with all the scenario's processes on one processor (ISS-067): the new process's open looks at
# its link before the survivor has answered, the order a busy machine gives
one_cpu "linux link: peer restarts, all processes on one processor" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_RESTART
# As mute as the kernel's lanes: the emulation tells nothing of the peer's process (RDMANY_TB_EMU_PEER_GONE=0;
# tbx_rc has no peer_gone), keep-alive on every link (what the provider asks for), its time-out shortened to one
# second. A lost peer is then found only by the keep-alive's silence, and the link is kept for the peer's next
# process (backend_link.c, tb_silence): the scenarios of the base behaviour and the two of a peer lost in silence,
# plain and striped, under both policies of the provider (RDMANY_TEST_ON_LINK_LOSS stands for RDMANY_ON_LINK_LOSS;
# peer-stopped-silent is for the policy error only). Before tb_silence, peer-restart-reconnect-first and the two
# failed here as the provider's peer-restart failed on the module's software cable. peer-mute-pending: toward a
# peer that is not there, then one killed, never more than one frame of this end left waiting in the link (per
# lane over a stripe; backend_link.c, tb_tx_clear): 16 hellos waited there before.
# The emulation's default (RDMANY_TB_EMU_PEER_GONE=1), like the simulated cables of tests/rdmany/engine/run.sh, hears a process
# end and reports an orderly end as a lost peer: the back end voids the header at "the peer's process is gone"
# (backend_link.c, tb_silence and the wait's look) and calls the link-lost hook, so a queue pair whose peer stored CLOSED
# reads cause 2 there. A property of the test links only, older than candidate 1 (the kernel's lanes and the Mac's link
# say nothing of a process gone); on the list after 0.2 as "the simulated links' orderly end reads as lost". The rows of
# an orderly end's class (closed-next's M1 checks, rma-after-closed-read) run here, with $M.
M="RDMANY_TB_EMU=1 RDMANY_TB_EMU_PEER_GONE=0 RDMANY_LINK_KEEPALIVE_DIRECT=1 RDMANY_LINK_KEEPALIVE_TIMEOUT_MS=1000 RDMANY_EAGER=0"
SILENT="peer-lost-silent peer-stopped-silent peer-mute-pending"
POLICY="peer-never-comes peer-never-comes-unreliable peer-unheard-recv peer-unheard-recv-unreliable peer-unheard-recv-killed peer-unheard-recv-srq peer-unheard-recv-armed"
CLOSES="peer-closes-send-after peer-closes-send-after-reliable peer-closes-send-waiting peer-closes-sent-not-taken peer-closes-no-send peer-destroys-qp-then-send peer-destroys-qp-ends-then-send peer-destroys-qp-then-send-reliable peer-destroys-qp-then-recv peer-destroys-qp-ends-then-recv peer-sends-eager-destroys-qp pingpong-end-reliable pingpong-end-reliable-no-repost pingpong-end-unreliable peer-closes-while-recv-waited"
for be in sim sim-lanes; do
  run "linux link as mute as the kernel's lanes, $be: scenarios, policy error" env $M RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=error "$OUT/test_verbs" $LINK_ALL $SILENT $CLOSES
  run "linux link as mute as the kernel's lanes, $be: a peer lost in silence, policy abort" env $M RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=abort "$OUT/test_verbs" peer-lost-silent
  # a queue pair that fails for its peer's sake (verbs_front.c, rdmany_qp_failed_hook): its peer never came, or a send was
  # still to leave when its peer closed in order; the process stops, and a peer that closes in order while this end
  # sends nothing stops nothing (the runs under the policy error above see the hook told once, or never, and the
  # requests fail as before); and the same close scenarios under the quiet rule, the provider's default
  run "linux link as mute as the kernel's lanes, $be: a queue pair failed for its peer's sake, policy abort" env $M RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=abort "$OUT/test_verbs" $POLICY $CLOSES
  for pol in abort error; do
    run "linux link as mute as the kernel's lanes, $be, quiet rule: a peer that closed in order and this end's sends, policy $pol" env $M RDMANY_QUIET_CLOSE=1 RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $CLOSES
  done
done
for bell in ioctl map; do
  run "linux link as mute as the kernel's lanes, doorbell $bell: a peer lost in silence" env $M RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" $SILENT
done
# The first hellos of a link that cannot tell whether a frame left (a Mac's; backend_link.c, tb_rx_n): while fewer than
# five have gone since the link opened or its peer last departed, an unasked one goes every 20 ms, then one a second.
# Port 1 stands for such a link (RDMANY_TEST_TB_BLIND=1, set by the scenarios), port 2 for a position that may not
# send first. hello-blind-start: the client's first message comes within 300 ms of its open, though the server's first
# hello went toward nobody; with the second from the start (RDMANY_TEST_TB_HELLO_FAST=0) it must fail. hello-blind-
# rearm: the same for a second client that comes inside the fast period after the first left; without the re-arm at the
# departure (RDMANY_TEST_TB_HELLO_NO_REARM=1) it must fail. hello-blind-pileup: toward a peer with no receiver, never
# more frames waiting than the 16 slots, nor than four above the one-second rule at the same moment; with the fast
# hellos unbounded (RDMANY_TEST_TB_HELLO_FAST=1000) it must fail. The switches exist in test_verbs's own build only.
HB="hello-blind-start hello-blind-rearm hello-blind-pileup"
run "linux link, a blind end and one that may not send first: the first hellos" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim \
  "$OUT/test_verbs" $HB
run "the second from the start: hello-blind-start must fail" \
  must_fail "the end that may not send first waited for the blind end's next hello" env RDMANY_TB_EMU=1 \
  RDMANY_TEST_BACKEND=sim RDMANY_TEST_TB_HELLO_FAST=0 "$OUT/test_verbs" hello-blind-start
run "no re-arm at the peer's departure: hello-blind-rearm must fail" \
  must_fail "did not go fast again at its peer's departure" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim \
  RDMANY_TEST_TB_HELLO_NO_REARM=1 "$OUT/test_verbs" hello-blind-rearm
run "the fast hellos unbounded: hello-blind-pileup must fail" \
  must_fail "more than four above the one-second rule" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim \
  RDMANY_TEST_TB_HELLO_FAST=1000 "$OUT/test_verbs" hello-blind-pileup
# A link given up at one end while both processes live on (tests/rdmany/engine/run.sh, LP): the end that did not give up takes
# its peer for lost by its own rule and fails its queue pairs, or stops, with the words of the kernel's lanes ("while
# this end's frames leave"); and the must-fail with the peer only said lost
LP="lost-peer-alive lost-peer-alive-two lost-peer-alive-srq lost-peer-gives-up lost-peer-alive-stream"
for be in sim sim-lanes; do
  for pol in none error abort; do
    run "linux link as mute as the kernel's lanes, $be: a link given up at one end, both processes alive, policy $pol" \
      env $M RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=$([ $pol = none ] || echo $pol) "$OUT/test_verbs" $LP
  done
done
run "linux link as mute as the kernel's lanes: a peer only said lost, lost-peer-alive-keeps-is-caught must fail" \
  env $M RDMANY_TEST_BACKEND=sim RDMANY_TEST_ON_LINK_LOSS=error "$OUT/test_verbs" lost-peer-alive-keeps-is-caught
run "linux link as mute as the kernel's lanes, striped: under a resend owed, lost-peer-alive-stream-keeps-is-caught must fail" \
  env $M RDMANY_TEST_BACKEND=sim-lanes RDMANY_TEST_ON_LINK_LOSS=error "$OUT/test_verbs" lost-peer-alive-stream-keeps-is-caught
# why a queue pair failed, as a glue reads it (rdmany_verbs_qp_fail_cause, which rdmanydv_qp_failure answers from): with the
# answer 0 whatever was recorded (RDMANY_TEST_QP_CAUSE_NONE, the suite's build only), peer-lost-silent must fail
run "linux link as mute as the kernel's lanes: the cause of a lost peer's failure, peer-lost-silent-cause-is-caught must fail" \
  env $M RDMANY_TEST_BACKEND=sim RDMANY_TEST_ON_LINK_LOSS=error "$OUT/test_verbs" peer-lost-silent-cause-is-caught
# one-sided requests waiting at a send-queue-only poller, the peer's process replaced (tests/rdmany/engine/run.sh), and the
# must-fail
run "linux link as mute as the kernel's lanes: one-sided requests waiting at a send-queue-only poller" env $M \
  RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" rma-wait-sendcq-read rma-wait-sendcq-write rma-wait-sendcq-atomic \
  rma-wait-sendcq-read-waits-is-caught rma-late-answer-read rma-late-answer-atomic rma-late-answer-read-stored-is-caught \
  rma-late-answer-atomic-stored-is-caught rma-closed-late-answer-read rma-closed-late-answer-atomic \
  rma-closed-late-answer-read-stored-is-caught rma-closed-late-answer-atomic-stored-is-caught \
  rma-after-end-read rma-after-end-write rma-after-end-atomic rma-after-closed-read rma-after-end-read-silent-is-caught
# The next client after one that ended in order without closing its device, as every librdmacm program does (stock
# rping -s -P's fault): the walk at exit stores CLOSED and says no goodbye, and these lanes say nothing of the process
# gone, so the server's link holds its session until the next client's hello. closed-next: the server's binding toward
# client B, made before B's hello, gets a one-sided entry of no session (the transport told the back end of A's closed
# header: rdmany_rma_ops.peer_closed), adopted at B's hello; B's read, write and fetch-and-add are served, and a read
# waiting on A's queue pair, polled on its send queue only, fails at the first poll after A's header read closed.
# A's queue pair, whose peer closed in order, fails as such whichever queue is polled first (Round 32, M1): its cause 1,
# no fatal event, the policy told that the peer left; closed-next-shared: an ordinary poller (one completion queue).
# closed-race: B's hello taken between the transport's read of the closed header and the back end's op (a 1000 ms pause
# in it, tests only): the op reads the header again under its lock and declines (a count the row reads); B is served.
# closed-next-killed: client A killed, so no closed header: client B is expected NOT to be served (the limit stated in
# the engine's design notes 22.4b; stock rping -s -P's second client after a kill), and client C, after B's orderly end, is.
# R2 on and off. Must fail: the closed header not told (RDMANY_TEST_CLOSED_TRIGGER_OFF), at A's waiting read
# (closed-next), at B's read (closed-race: the fault itself) and at C's read (closed-next-killed); the op without its
# second read (RDMANY_TEST_CLOSED_NO_RECHECK), at B's read with no completion; the cause from the channel alone
# (RDMANY_TEST_CAUSE_FROM_CHAN), at A's cause
for be in sim sim-lanes; do
  for r2 in 1 0; do
    run "linux link as mute as the kernel's lanes, $be, R2 $r2: the next client after one that ended in order" env $M \
      RDMANY_LINK_R2=$r2 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" closed-next closed-next-shared closed-race \
      closed-next-killed
  done
  run "linux link as mute as the kernel's lanes, $be: the closed header not told, or not read again: they must fail" \
    env $M RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" closed-next-trigger-off-is-caught closed-race-no-recheck-is-caught \
    closed-race-trigger-off-is-caught closed-next-killed-trigger-off-is-caught closed-next-cause-from-chan-is-caught
done
# the op_dst guard (tests/rdmany/engine/run.sh): one-sided payloads of several frames over the Linux link under stage R1, and the
# guard's must-fail
run "linux link as mute as the kernel's lanes: the op_dst guard, stage R1, one-sided payloads of several frames" env $M \
  RDMANY_LINK_R2=0 RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" os-write os-read os-imm os-order os-ll128-order
run "linux link as mute as the kernel's lanes: the op_dst guard taken away, os-write must fail at its check" \
  must_fail --line "a destination that its operation did not set" env $M RDMANY_TEST_BACKEND=sim RDMANY_TEST_STALE_OP_DST=1 \
  "$OUT/test_verbs" os-write
one_cpu "linux link as mute as the kernel's lanes: restarts and silences, all processes on one processor" env $M RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" $LINK_RESTART $SILENT
# The link through its device path (tbx_rc_open: the claim, the adoption, the release) over the emulated module
# (RDMANY_TEST_TB_EMU_RC=1, test_verbs's copy of the library only: tb_link_linux.c, tbx_emu_rc_open), as mute as the
# kernel's lanes: the base scenarios, a restarted process adopting the lane its predecessor left; then a lane whose
# previous owner left frames pending (test_verbs.c, adopt-late-peer and adopt-never-comes): the far end's next process
# opens only once this end's has answered, the stock reliable ping-pong's order, so that this end's link must not wait
# for those frames inside its open (adopt-asleep: this end calling nothing meanwhile, its helper alone taking the
# lane); and a far end that never comes, under both policies. Plain and striped.
RC="RDMANY_TB_EMU=1 RDMANY_TEST_TB_EMU_RC=1"
for be in sim sim-lanes; do
  run "linux link through its device path, $be: scenarios, policy error" env $M $RC RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=error "$OUT/test_verbs" $LINK_ALL
  run "linux link through its device path, $be: a lane whose previous owner left frames pending, the far end coming late" \
    env $RC RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" adopt-late-peer adopt-asleep
  [ "$be" = sim-lanes ] && run "linux link through its device path, $be: a second lane whose previous owner's frames never leave: given up, the link goes on" \
    env $RC RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" adopt-lane-stuck
  for pol in abort error; do
    run "linux link through its device path, $be: a lane whose previous owner left frames pending, the far end never coming, policy $pol" \
      env $RC RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" adopt-never-comes
  done
done
# Receives waited on toward a peer that is never heard (test_verbs.c, unheard_a; verbs_front.c, recv_never_came): the survivor
# of a client killed between its claim of the cable and its first word, as mute as the kernel's lanes, through the
# device path, plain (one lane) and striped (two lanes), at a position that may send first and at one that may not
# (an AMD router's, RDMANY_TB_EMU_SEND_FIRST=0). The peer never opens its device (peer-unheard-recv*), or opens it,
# binds (its lanes claimed) and never says a word (peer-mute-recv*: RDMANY_TEST_TB_MUTE); this end polls, sleeps on its
# queue (-armed) or waits on a shared receive queue (-srq). Under both policies the receives fail at the bound of a peer
# that never came; with that bound off for receives (RDMANY_TEST_RECV_UNHEARD_WAITS=1) the runs that must fail find
# nothing back by the scenario's own limit. peer-unheard-recv-killed (the peer heard, then killed before its queue pair
# bound) under the policy error.
UNHEARD="peer-unheard-recv peer-unheard-recv-unreliable peer-unheard-recv-srq peer-unheard-recv-armed peer-mute-recv
  peer-mute-recv-armed peer-mute-recv-srq"
for be in sim sim-lanes; do
  for sf in 1 0; do
    for pol in abort error; do
      run "linux link through its device path, $be, RDMANY_TB_EMU_SEND_FIRST=$sf: receives toward a peer never heard, policy $pol" \
        env $M $RC RDMANY_TB_EMU_SEND_FIRST=$sf RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" $UNHEARD
    done
  done
  run "linux link as mute as the kernel's lanes, $be: a peer killed before its queue pair bound, policy error" \
    env $M RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=error "$OUT/test_verbs" peer-unheard-recv-killed
  run "linux link through its device path, $be, a position that may not send first: receives toward a peer never heard, the bound off" \
    env $M $RC RDMANY_TB_EMU_SEND_FIRST=0 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" peer-unheard-recv-must-fail \
    peer-unheard-recv-srq-must-fail peer-mute-recv-must-fail peer-mute-recv-armed-must-fail peer-mute-recv-srq-must-fail
done
# A position that may not send first (port 1, the scenarios set RDMANY_TB_EMU_SEND_FIRST=0: an AMD router's by the
# module's default) against one that may (port 2). After the peer's goodbye, or once it is taken for lost, nothing
# toward it until it says hello (backend_link.c, tb_rx), so that nothing of this end is left in the link at its close: an
# AMD router's next adoption of the lane cannot restart its transmit ring over frames pending (the Linux device note,
# 31.17). quiet-after-bye-send-first: an end that may send first is as it was, one hello at a time. quiet-after-kill-
# unheard: the peer killed before it answered on its second lane, so that the stripe's copies of the last hello on that
# lane (one at a time, none once the peer has departed: link_stripe.c) never reach it (RDMANY_TB_EMU_DEAF); what made
# quiet-after-kill fail about once in 30 runs. Plain and striped, and the plain link in the two other doorbell modes.
# At a position that may not send first (an AMD host router's), what a peer's reads make this end send waits in its
# transmit path 32 frames at most (backend_link.c, TB_AMD_INFLIGHT): the peer killed while it reads.
for be in sim sim-lanes; do
  run "linux link as mute as the kernel's lanes, $be: a peer that reads and dies at a position that may not send first" \
    env $M RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" os-read-amd-cap
done
# A stripe's second lane that the peer holds and never hears this end on (it died first, or its ring pair takes
# nothing): the copies of this end's hello that go there to be heard leave one at a time (link_stripe.c, lstripe_house),
# one frame at most waits there, probe or hello copy (lstripe_tx_ctl); before, 9 or 10 did in this scenario, and up to the
# link's 16 slots for single frames.
# peer-lane-late: the peer's second lane comes alive after 1.5 s; what waited there leaves, a hello skipped there
# meanwhile follows (it is owed to the lane), and the peer hears this end on it. peer-lane-wedged: the peer alive, its
# frames coming on the home lane while that one frame stands: past the bound (shortened by the scenario) the stripe
# says once that the lane's ring pair takes nothing (docs, 16.7).
run "striped linux link as mute as the kernel's lanes: a second lane the peer never hears (killed, or alive), or hears late" \
  env $M RDMANY_TEST_BACKEND=sim-lanes "$OUT/test_verbs" peer-lane-unheard peer-lane-late peer-lane-wedged
# lane-stats-departed: the lanes' counts at a close the peer's goodbye interrupts (stage R2: during the drain) still
# say what each lane was, and that the peer departed since; with stage R1 the counts come first (link_stripe.c).
for r2 in 1 0; do
  run "striped linux link, RDMANY_LINK_R2=$r2: the lanes' counts at the close and the peer's goodbye" \
    env $M RDMANY_LINK_R2=$r2 RDMANY_TEST_BACKEND=sim-lanes "$OUT/test_verbs" lane-stats-departed
done
QUIET="quiet-after-bye quiet-after-bye-send-first quiet-after-kill quiet-after-kill-unheard quiet-after-silence"
for be in sim sim-lanes; do
  run "linux link as mute as the kernel's lanes, $be: a position that may not send first" env $M RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $QUIET
done
for bell in ioctl map; do
  run "linux link as mute as the kernel's lanes, doorbell $bell: a position that may not send first" env $M RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" $QUIET
done
# Descriptors. A simulated device holds one per peer slot (its areas' files), and the scale scenarios open many devices
# (scale-peer-slots: 19 devices of 19 slots in one process), past macOS's default soft limit of 256: the soft limit is
# raised to the hard one, at most 10,240 (macOS refuses more than kern.maxfilesperproc, 10,240 by default).
nofile_raise() {
  hard=$(ulimit -Hn 2>/dev/null) || return 0
  case "$hard" in
    unlimited|'') want=10240 ;;
    *) want=$hard; [ "$want" -gt 10240 ] && want=10240 ;;
  esac
  soft=$(ulimit -Sn 2>/dev/null) || return 0
  [ "$soft" = unlimited ] && return 0
  [ "$soft" -lt "$want" ] 2>/dev/null && { ulimit -Sn "$want" 2>/dev/null || ulimit -n 4096 2>/dev/null || true; }
  return 0
}
nofile_raise
# a peer of another release (its header's version or layout word differs): refused at both ends, never misread, the
# policy told once (transport.c, peer_header_ours), plain and striped, under the provider's two policies
for be in sim sim-lanes; do
  for pol in error abort; do
    run "linux link, $be: a peer of another release refused, policy $pol" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=$be RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" scale-header-version scale-header-layout scale-header-v1 scale-header-v2
  done
done
# a raw store whose last frame reads as a hello of another session: data (backend_link.c, tb_frame)
for bell in post ioctl map; do
  run "linux link, doorbell $bell: a raw store that ends in a hello's look-alike" env RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" raw-hello-lookalike
done
run "striped linux link: a raw store that ends in a hello's look-alike" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim-lanes RDMANY_EAGER=0 "$OUT/test_verbs" raw-hello-lookalike
# What a peer may write (backend_link.c; tests/rdmany/engine/run.sh says what each scenario does): plain and striped, and as mute
# as the kernel's lanes (a peer killed is then seen only at the next process's hello, or after the keep-alive's silence)
WIN="win-session win-session-killed win-stray win-table win-raw-table win-legit rv-peer-restart-place-post
  rv-peer-restart-place-poll"
for be in sim sim-lanes; do
  run "linux link, $be: what a peer may write" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $WIN
  run "linux link as mute as the kernel's lanes, $be: what a peer may write" env $M RDMANY_TEST_BACKEND=$be "$OUT/test_verbs" $WIN
done
# Stage R2 (src/backend_link.c, "Reliable link, stage R2") on the emulation: a receive descriptor that says CRC
# (RDMANY_TB_EMU_DAMAGE), or a frame lost on the way (RDMANY_TB_EMU_DROP; include/rdmany/link_fault.h), costs a resend,
# not the link: this driver reports the damaged descriptor in its place and gives it back (tbx_rx_next), as it does
# for the AMD router's CRC flag. The scenarios of tests/rdmany/engine/run.sh's stage R2 in two doorbell modes, striped, without
# the controller's flow control, and as mute as the kernel's lanes; then with stage R2 off at both ends, where each
# must fail; then the benchmark with faults at both ends.
R2="r2-rc-retries r2-rc-retries-default r2-rc-retries-policy r2-rc-two-queue-pairs r2-uc-faults r2-rc-faults r2-peer-without r2-pingpong-end-reliable r2-peer-closes-sent-lost r2-resent-closed r2-waiting-link-lost r2-close-resent r2-one-unit-per-round r2-one-unit-per-round-given-up r2-drain-deaf-peer r2-round-amd-cap r2-stripe-one-lane r2-loss-answered"
for bell in post map; do
  run "linux link, doorbell $bell, stage R2: damaged and lost frames sent again" env RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" $R2
done
# r2-one-unit-per-round-given-up with its receiver silent 400 ms first (a host that runs it late, made certain): the
# rounds that are tries are counted apart from the probes toward a silent peer, per loss made good (tests/rdmany/engine/run.sh)
run "linux link, doorbell map, stage R2: a receiver one unit per round, silent 400 ms first" env RDMANY_TB_EMU=1 \
  RDMANY_TB_DOORBELL=map RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 RDMANY_TEST_R2_GREEDY_FILL_MS=400 "$OUT/test_verbs" \
  r2-one-unit-per-round-given-up
# a queue pair failed beyond its retry count while the link goes on, and a reliable message sent again around the
# peer's orderly close, under the provider's two policies (verbs_front.c, rc_retries_failed and held_done); plain and striped
for pol in abort error; do
  for be in sim sim-lanes; do
    run "linux link ($be), stage R2: a reliable message lost beyond its retry count, and the peer's close, policy $pol" \
      env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=$be RDMANY_EAGER=0 RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" \
      r2-rc-retries-policy r2-rc-two-queue-pairs r2-pingpong-end-reliable r2-peer-closes-sent-lost
  done
done
run "striped linux link, stage R2: damaged and lost frames sent again" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim-lanes RDMANY_EAGER=0 "$OUT/test_verbs" $R2
run "linux link, no end-to-end flow control, stage R2" env RDMANY_TB_EMU=1 RDMANY_TB_E2E=0 RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" $R2
run "linux link as mute as the kernel's lanes, stage R2" env $M RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" $R2
# each for its reason (must_fail, verdicts.sh; tests/rdmany/engine/run.sh says why the first six name the engine's line)
R2_OFF="RDMANY_TB_EMU=1 RDMANY_LINK_R2=0 RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0"
R2_DAMAGE="the link reported a damaged frame: frames are not sent again on this link (RDMANY_LINK_R2=0 is set here)"
for s in r2-rc-retries r2-rc-retries-policy r2-rc-two-queue-pairs r2-uc-faults r2-rc-faults r2-pingpong-end-reliable; do
  run "linux link, stage R2 off at both ends: $s must fail" must_fail --line "$R2_DAMAGE" env $R2_OFF "$OUT/test_verbs" $s
done
run "linux link, stage R2 off at both ends: r2-peer-closes-sent-lost must fail" \
  must_fail "the message was not sent again within" env $R2_OFF "$OUT/test_verbs" r2-peer-closes-sent-lost
run "linux link, stage R2 off at both ends: r2-resent-closed must fail" \
  must_fail --line "the link is given up: frames lost (burst out of sequence)" env $R2_OFF "$OUT/test_verbs" r2-resent-closed
run "linux link, stage R2 off at both ends: r2-close-resent must fail" \
  must_fail "(lost with its close)" env $R2_OFF "$OUT/test_verbs" r2-close-resent
# The hardware gate's switches (the suite's builds only: RDMANY_TB_LINK_DAMAGE, RDMANY_TB_LINK_DROP, phy/thunderbolt/linux/user/tb_link_linux.c),
# faults on frames received after their place is taken, here on the emulation: streams under stage R2 lose nothing,
# and with it off the first fault ends the link
run "linux link, stage R2, the gate's faults on frames received (RDMANY_TB_LINK_*)" env RDMANY_TB_EMU=1 RDMANY_LINK_R2=1 \
  RDMANY_TB_LINK_DAMAGE=/211 RDMANY_TB_LINK_DROP=/293 RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" order backpressure
run "linux link, stage R2 off, the gate's faults on frames received: order must fail" \
  must_fail --line "$R2_DAMAGE" env RDMANY_TB_EMU=1 RDMANY_LINK_R2=0 RDMANY_TB_LINK_DAMAGE=/211 RDMANY_TB_LINK_DROP=/293 \
  RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" order
run "linux link, stage R2: ping-pong with frames damaged and dropped at both ends, payload checked" \
  perf_env "RDMANY_TB_EMU=1 RDMANY_LINK_R2=1 RDMANY_EAGER=0 RDMANY_TB_EMU_DAMAGE=/397 RDMANY_TB_EMU_DROP=/541" lat -n 2000 -v -s 8,4096,65536,1048576
# the backend's own window instead of the controller's flow control (no flow control on the transmit ring:
# a frame that finds no receive descriptor is lost, and the tests then fail on any window mistake)
run "linux link, no end-to-end flow control: scenarios" env RDMANY_TB_EMU=1 RDMANY_TB_E2E=0 RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "linux link, no end-to-end flow control: streaming" perf_env "RDMANY_TB_EMU=1 RDMANY_TB_E2E=0" bw -n 4000 -s 4096,65536,1048576
# a shallower receive ring
run "linux link, 64 receive descriptors: ping-pong, payload checked" perf_env "RDMANY_TB_EMU=1 RDMANY_TB_RX_DEPTH=64 RDMANY_EAGER=0" lat -n 2000 -v -s 8,65536,1048576
# Striped links (src/link_stripe.c, "sim-lanes" in this build) over emulated ring pairs "<port>@<tag>": the
# same driver code under the stripe as on a real cable's two ring pairs, in the three doorbell modes.
perf_s() {
  mode="$1"; shift
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-tblinux-sperf-$$"; rm -rf "$dir"
  port=$(free_port)
  RDMANY_BACKEND=sim-lanes RDMANY_SIM="$dir:1" "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  RDMANY_BACKEND=sim-lanes RDMANY_SIM="$dir:2" "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1; rc=$?
  wait "$spid" || rc=1
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode failed"; cat "$dir.server"; }
  rm -rf "$dir" "$dir.server"
  return "$rc"
}
perf_s_env() { e="$1"; shift; ( export $e; perf_s "$@" ); }
for bell in post ioctl map; do
  E="RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim-lanes"
  run "striped linux link, doorbell $bell: scenarios, base behaviour" env $E RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
  run "striped linux link, doorbell $bell: scenarios, the backend's defaults" env $E "$OUT/test_verbs" $LINK_EAGER
  run "striped linux link, doorbell $bell: ping-pong, payload checked" perf_s_env "RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_EAGER=0" lat -n 2000 -v -s 8,4096,40000,51000,100000,1048576,8000000
  run "striped linux link, doorbell $bell: streaming" perf_s_env "RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell" bw -n 4000 -s 4096,51000,65536,1048576
done
run "striped linux link, no end-to-end flow control: scenarios" env RDMANY_TB_EMU=1 RDMANY_TB_E2E=0 RDMANY_TEST_BACKEND=sim-lanes RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
run "striped linux link, no end-to-end flow control: streaming" perf_s_env "RDMANY_TB_EMU=1 RDMANY_TB_E2E=0" bw -n 4000 -s 4096,65536,1048576
run "striped linux link, one lane (the lower link itself): ping-pong" perf_s_env "RDMANY_TB_EMU=1 RDMANY_LANES=10 RDMANY_EAGER=0" lat -n 2000 -v -s 8,4096,65536
# Lanes by default over the emulated module: an end at one lane (a plain
# link, or one that could not have a second ring pair) against an end at two, which then sends nothing
# on its second; and an end whose data stays on one lane against one that spreads.
perf_s2() {
  senv="$1"; cenv="$2"; want="$3"; mode="$4"; shift 4
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-tblinux-s2perf-$$"; rm -rf "$dir"
  port=$(free_port)
  env RDMANY_BACKEND=sim-lanes RDMANY_TB_EMU=1 RDMANY_SIM="$dir:1" RDMANY_LANES_STATS=1 $senv "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  env RDMANY_BACKEND=sim-lanes RDMANY_TB_EMU=1 RDMANY_SIM="$dir:2" RDMANY_LANES_STATS=1 $cenv "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1 > "$dir.client" 2>&1; rc=$?
  wait "$spid" || rc=1
  [ "$rc" = 0 ] && ! grep -q "$want" "$dir.client" && { echo "missing in the client's counts: $want"; rc=1; }
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode ($senv / $cenv) failed"; cat "$dir.server" "$dir.client"; }
  rm -rf "$dir" "$dir.server" "$dir.client"
  return "$rc"
}
run "striped linux link, default lanes against an end at one lane: nothing on the second" \
  perf_s2 "RDMANY_LANES=-" "" 'lane 2@11: sent units=0 frames=0,' lat -n 2000 -v -s 8,4096,51000,1048576
run "striped linux link, default lanes, an end that keeps its data on one lane" \
  perf_s2 "" "RDMANY_LANES_SPREAD=0" 'lane 2@11: sent units=0 .*received units=[1-9]' lat -n 2000 -v -s 8,4096,51000,1048576
# the lanes' default on an AMD host interface follows the module's word (RDMANY_TB_FEAT_KEEP_ONE): two ring
# pairs where it says keep_one, one where it does not (the emulation's vendor and word, for that choice only)
run "striped linux link, AMD, the module says keep_one: two ring pairs by default" \
  perf_s2 "RDMANY_TB_EMU_VENDOR=0x1022 RDMANY_TB_EMU_KEEP_ONE=1" "RDMANY_TB_EMU_VENDOR=0x1022 RDMANY_TB_EMU_KEEP_ONE=1" 'lane 2@11: sent units=' lat -n 2000 -v -s 8,4096,51000
run "striped linux link, AMD, the module does not say keep_one: one ring pair by default" \
  perf_s2 "RDMANY_TB_EMU_VENDOR=0x1022" "RDMANY_TB_EMU_VENDOR=0x1022" 'one ring pair per cable by default' lat -n 2000 -v -s 8,4096,51000
# How many lanes toward a peer, from the peer's word (link_stripe.c, "How many lanes toward this peer"): a lane after
# the first is held only where one of the two ends' rings add (the hello's TB_F_RINGS_ADD), and an end whose rings do
# not add sends on its first. The ends stand for hosts by the emulation's vendor: AMD (0x1022, its module saying
# keep_one), Intel (0x8086), a Mac's end (0x106b: two ring pairs opened, rings that do not add). Each run reads both
# ends' lines (the one that says how many lanes and why) and their lanes' counts at close.
perf_pair() {
  senv="$1"; cenv="$2"; check="$3"; mode="$4"; shift 4
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-tblinux-pair-$$"; rm -rf "$dir"
  port=$(free_port)
  env RDMANY_BACKEND=sim-lanes RDMANY_TB_EMU=1 RDMANY_SIM="$dir:1" RDMANY_LANES_STATS=1 $senv "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  env RDMANY_BACKEND=sim-lanes RDMANY_TB_EMU=1 RDMANY_SIM="$dir:2" RDMANY_LANES_STATS=1 $cenv "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1 > "$dir.client" 2>&1; rc=$?
  wait "$spid" || rc=1
  S="$dir.server"; C="$dir.client"
  [ "$rc" = 0 ] && { $check || { echo "the lanes are not the expected ones"; rc=1; }; }
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode ($senv / $cenv) failed"; echo "-- server"; cat "$S"; echo "-- client"; cat "$C"; }
  rm -rf "$dir" "$dir.server" "$dir.client"
  return "$rc"
}
has() { grep -q "$2" "$1" || { echo "missing in $(basename "$1"): $2"; return 1; }; }
hasnt() { ! grep -q "$2" "$1" || { echo "unexpected in $(basename "$1"): $2"; return 1; }; }
AMD="RDMANY_TB_EMU_VENDOR=0x1022 RDMANY_TB_EMU_KEEP_ONE=1"
INTEL="RDMANY_TB_EMU_VENDOR=0x8086"
MAC="RDMANY_TB_EMU_VENDOR=0x106b"
# The module's attribute lanes_max (rdmany_tb: 1 on AMD's routers by default; RDMANY_TB_EMU_LANES_MAX stands for it):
# one lane, no claim beyond it, no line of a lane that did not open; asked for two by RDMANY_LANES, one line
# names lanes_max and the link goes on with one.
ck_cap1() { has "$C" 'one lane toward this peer: the module allows one ring pair per cable at this position (its lanes_max)' &&
  has "$S" 'one lane toward this peer: the module allows one' && hasnt "$C" 'did not open' && hasnt "$S" 'did not open' &&
  hasnt "$C" 'ring pairs per cable asked' && hasnt "$S" 'ring pairs per cable asked'; }
ck_cap1_asked() { has "$C" '2 ring pairs per cable asked (RDMANY_LANES) where the module allows 1 at this position (its lanes_max)' &&
  has "$C" 'one lane toward this peer: the module allows one' && hasnt "$C" 'did not open'; }
run "striped linux link, AMD, the module's lanes_max 1: one lane, nothing refused" \
  perf_pair "$AMD RDMANY_TB_EMU_LANES_MAX=1" "$AMD RDMANY_TB_EMU_LANES_MAX=1" ck_cap1 lat -n 2000 -v -s 8,4096,51000
run "striped linux link, lanes_max 1 and RDMANY_LANES asking for two: one line, one lane" \
  perf_pair "RDMANY_TB_EMU_LANES_MAX=1" "RDMANY_TB_EMU_LANES_MAX=1 RDMANY_LANES=-,11" ck_cap1_asked lat -n 2000 -v -s 8,4096,51000
PAIR_SIZES="-n 2000 -v -s 8,4096,51000,1048576"
# the end on port 2 holds the second lane because its peer's rings add, sends on its first, and receives on both; the
# AMD end on port 1 sends on both
ck_toward_amd() {
  has "$C" 'two lanes toward this peer: the peer holds two and its rings add' &&
  has "$C" 'lane 2@11: sent units=0 .*received units=[1-9]' &&
  has "$S" 'two lanes toward this peer: this end.s rings add and the peer holds two' &&
  has "$S" 'lane 1@11: sent units=[1-9]'
}
# both ends hold one lane, their second let go before it carried anything
ck_mac_mac() {
  has "$C" 'one lane toward this peer: the peer.s rings do not add, nor do this end.s' && hasnt "$C" 'lane 2@11:' &&
  has "$C" 'lanes let go=1' &&
  has "$S" 'one lane toward this peer: the peer.s rings do not add, nor do this end.s' && hasnt "$S" 'lane 1@11:' &&
  has "$S" 'lanes let go=1'
}
# both ends asked for two: both held and heard, a Mac's data on its first all the same
ck_asked_both() {
  has "$C" 'two lanes toward this peer: RDMANY_LANES asks for them' &&
  has "$S" 'two lanes toward this peer: RDMANY_LANES asks for them' &&
  has "$C" 'lane 2@11: sent units=0 .*heard by the peer' && has "$S" 'lane 1@11: sent units=0 .*heard by the peer'
}
# one end asked for two, the other decides: one lane between them
ck_asked_one_end() {
  has "$S" 'two lanes toward this peer: RDMANY_LANES asks for them' &&
  has "$S" 'lane 1@11: sent units=0 frames=0,.*not held by the peer' &&
  has "$C" 'one lane toward this peer: the peer.s rings do not add' && hasnt "$C" 'lane 2@11:'
}
# a peer whose hello carries no lane word: nothing decided, nothing sent on the second lane, which stays listened on
ck_plain_peer() {
  has "$C" 'two lanes held toward this peer, one used: its hello carries no lane word' &&
  has "$C" 'lane 2@11: sent units=0 frames=0,'
}
run "lanes toward the peer, AMD and a Mac: the Mac holds two (the AMD end's rings add) and sends on one, the AMD end on both" \
  perf_pair "$AMD" "$MAC" ck_toward_amd lat $PAIR_SIZES
run "lanes toward the peer, two Macs: one lane each" perf_pair "$MAC" "$MAC" ck_mac_mac lat $PAIR_SIZES
# A lane let go is closed with the link, not at the receive poll that lets it go: that poll holds the backend's lock on
# the message path, and a Mac's extension took 82 to 92 ms to close a lane (2026-12-01), which held the first messages
# of ibv_rc_pingpong between two Macs about 175 ms. Two Mac ends, the close of their second lane made 300 ms slow
# (stripe-letgo-slow-close): the first messages each complete within 100 ms, and the device's close takes the 300 ms.
# With the lane closed at that poll again (RDMANY_TEST_TBS_LETGO_CLOSE=1) the run must fail for that reason.
run "lanes toward the peer, two Macs, the lane let go slow to close: the first messages do not wait for it" \
  env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim-lanes "$OUT/test_verbs" stripe-letgo-slow-close
run "the lane let go closed at the receive poll that lets it go: stripe-letgo-slow-close must fail" \
  must_fail "over the bound of 100 ms" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim-lanes RDMANY_TEST_TBS_LETGO_CLOSE=1 \
  "$OUT/test_verbs" stripe-letgo-slow-close
run "lanes toward the peer, AMD and Intel: the Intel end holds two and sends on one, the AMD end on both" \
  perf_pair "$AMD" "$INTEL" ck_toward_amd lat $PAIR_SIZES
run "lanes toward the peer, two Macs, RDMANY_LANES=-,11 at both ends: two lanes" \
  perf_pair "$MAC RDMANY_LANES=-,11" "$MAC RDMANY_LANES=-,11" ck_asked_both lat $PAIR_SIZES
run "lanes toward the peer, two Macs, RDMANY_LANES=-,11 at one end: that end holds two, the other one" \
  perf_pair "$MAC RDMANY_LANES=-,11" "$MAC" ck_asked_one_end lat $PAIR_SIZES
run "lanes toward the peer, a Mac and a peer at one lane (no lane word): the plain link" \
  perf_pair "$AMD RDMANY_BACKEND=sim" "$MAC" ck_plain_peer lat $PAIR_SIZES
# the scenarios between ends of different kinds (the vendor by emulated port): the lanes kept, probed and let go
# through peers that close, are killed and start again
for kinds in "1:0x1022,2:0x106b" "1:0x8086,2:0x1022" "0x106b"; do
  run "lanes toward the peer, ends $kinds: scenarios" env RDMANY_TB_EMU=1 RDMANY_TB_EMU_VENDOR=$kinds RDMANY_TB_EMU_KEEP_ONE=1 \
    RDMANY_TEST_BACKEND=sim-lanes RDMANY_EAGER=0 "$OUT/test_verbs" $LINK_ALL
done
# One link over two cables to one host: the link the provider opens for RDMANY_JOIN_DEVICES (its cables' names joined
# by "+"), here through RDMANY_LANES_JOIN over the emulated module. Two emulated positions at each end: ports 1 and 25
# of one host cabled to 2 and 29 of the other (RDMANY_SIM_GROUP=1,2,25,29). The end on 2 and 29 is the client,
# which sends in bw. Both ends' lines and their lanes' counts at close are read.
perf_jn() {
  group="$1"; sports="$2"; cports="$3"; senv="$4"; cenv="$5"; check="$6"; mode="$7"; shift 7
  base="${RDMANY_TEST_DIR:-/dev/shm}"; [ -w "$base" ] || base=/tmp
  dir="$base/rdmany-tblinux-join-$$"; rm -rf "$dir"
  port=$(free_port)
  env RDMANY_BACKEND=sim-lanes RDMANY_TB_EMU=1 RDMANY_SIM_GROUP="$group" RDMANY_LANES_JOIN=1 RDMANY_LANES_STATS=1 \
    RDMANY_SIM="$dir:$sports" $senv "$OUT/rdmany_perf" "$mode" -p "$port" > "$dir.server" 2>&1 &
  spid=$!
  env RDMANY_BACKEND=sim-lanes RDMANY_TB_EMU=1 RDMANY_SIM_GROUP="$group" RDMANY_LANES_JOIN=1 RDMANY_LANES_STATS=1 \
    RDMANY_SIM="$dir:$cports" $cenv "$OUT/rdmany_perf" "$mode" -p "$port" "$@" 127.0.0.1 > "$dir.client" 2>&1; rc=$?
  wait "$spid" || rc=1
  S="$dir.server"; C="$dir.client"
  [ "$rc" = 0 ] && { $check || { echo "the lanes are not the expected ones"; rc=1; }; }
  [ "$rc" = 0 ] || { echo "rdmany_perf $mode over joined cables ($senv / $cenv) failed"; echo "-- server"; cat "$S"; echo "-- client"; cat "$C"; }
  rm -rf "$dir" "$dir.server" "$dir.client"
  return "$rc"
}
J2="1,2,25,29"
# both ends hold the four lanes; the client sent on the lanes of both cables
ck_join_both() {
  has "$C" 'stripe 2+29: four lanes toward this peer' && has "$S" 'stripe 1+25: four lanes toward this peer' &&
  has "$C" 'lane 2: sent units=[1-9]' && has "$C" 'lane 2@11: sent units=[1-9]' &&
  has "$C" 'lane 29: sent units=[1-9]' && has "$C" 'lane 29@11: sent units=[1-9]'
}
ck_join_lat() {
  has "$C" 'stripe 2+29: four lanes toward this peer' && has "$S" 'stripe 1+25: four lanes toward this peer'
}
# a Mac's end (its ring pairs do not add) joined toward an AMD end (its rings add), a MacBook Pro M5 Max on an AMD host's two routers:
# the Mac's end holds the four lanes and sends on each cable's first, both cables carrying its data; the AMD end sends
# on all four
ck_join_mac_sends() {
  has "$C" "stripe 2+29: four lanes toward this peer: the peer holds four and its rings add; this end sends on each cable's first" &&
  has "$C" 'lane 2: sent units=[1-9]' && has "$C" 'lane 29: sent units=[1-9]' &&
  has "$C" 'lane 2@11: sent units=0 ' && has "$C" 'lane 29@11: sent units=0 '
}
ck_join_amd_sends() {
  has "$C" 'lane 2: sent units=[1-9]' && has "$C" 'lane 2@11: sent units=[1-9]' &&
  has "$C" 'lane 29: sent units=[1-9]' && has "$C" 'lane 29@11: sent units=[1-9]' &&
  has "$S" "this end sends on each cable's first"
}
# a join whose second cable goes to another host at each end (ports 25 and 30 face 29 and 26, where nobody is): the lane
# word names each cable, each end says the cable of rank 1 goes to another host, and nothing goes on it
ck_join_wrong() {
  has "$S" 'stripe 1+25: lane 25: its cable is named 1 here and 2 by the peer: it goes to another host' &&
  has "$C" 'stripe 2+30: lane 30: its cable is named 2 here and 1 by the peer: it goes to another host' &&
  has "$S" 'lane 25: sent units=0 frames=0,' && has "$S" 'lane 25@11: sent units=0 frames=0,' &&
  has "$C" 'lane 30: sent units=0 frames=0,' && has "$C" 'lane 30@11: sent units=0 frames=0,' &&
  has "$S" 'lane 1@11: sent units=[1-9]'
}
run "joined cables: two positions facing one host, streaming: units on the lanes of both cables" \
  perf_jn "$J2" 1,25 2,29 "" "" ck_join_both bw -n 4000 -s 4096,65536,1048576
run "joined cables: two positions facing one host, ping-pong, payload checked" \
  perf_jn "$J2" 1,25 2,29 "" "" ck_join_lat lat -n 2000 -v -s 8,4096,51000,100000,1048576
run "joined cables: a Mac's end toward an AMD end, the Mac streaming: its data on both cables, one lane each" \
  perf_jn "$J2" 1,25 2,29 "$AMD" "$MAC" ck_join_mac_sends bw -n 4000 -s 4096,65536,1048576
run "joined cables: an AMD end toward a Mac's end, the AMD end streaming: its data on all four lanes" \
  perf_jn "$J2" 1,25 2,29 "$MAC" "$AMD" ck_join_amd_sends bw -n 4000 -s 4096,65536,1048576
run "joined cables: the second cable going to another host at each end: the link says so and never sends on it" \
  perf_jn "1,2,25,29,26,30" 1,25 2,30 "" "" ck_join_wrong lat -n 2000 -v -s 8,4096,51000,1048576
# Shared receive queues (docs, section 23) over the emulated module, plain and striped, in the three doorbell modes;
# a peer that leaves and one killed with the link as mute as the kernel's lanes, under both policies.
SRQ="srq-many-qps srq-many-qps-reliable srq-empty-rnr srq-empty-rnr-reliable srq-limit srq-last-wqe srq-peer-leaves srq-peer-sends-then-closes srq-len-error srq-fair srq-large srq-mixed srq-pingpong-end-reliable srq-prot-recv-noflag srq-prot-recv-dereg srq-prot-recv-dereg-alias"
for bell in post ioctl map; do
  run "linux link, doorbell $bell: shared receive queues" env RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim "$OUT/test_verbs" $SRQ
done
run "striped linux link: shared receive queues" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim-lanes "$OUT/test_verbs" $SRQ
for pol in abort error; do
  run "linux link as mute as the kernel's lanes: shared receive queues, a peer that leaves, policy $pol" env $M RDMANY_QUIET_CLOSE=1 \
    RDMANY_TEST_BACKEND=sim RDMANY_TEST_ON_LINK_LOSS=$pol "$OUT/test_verbs" srq-peer-leaves srq-peer-sends-then-closes srq-pingpong-end-reliable
done
run "linux link as mute as the kernel's lanes: shared receive queues, a peer killed, policy error" env $M RDMANY_TEST_BACKEND=sim \
  RDMANY_TEST_ON_LINK_LOSS=error "$OUT/test_verbs" srq-peer-killed
# The extended queue pair (docs, section 27) over the emulated module, plain and striped
for bell in post map; do
  run "linux link, doorbell $bell: the extended queue pair" env RDMANY_TB_EMU=1 RDMANY_TB_DOORBELL=$bell RDMANY_TEST_BACKEND=sim \
    "$OUT/test_verbs" qpex-pingpong qpex-pingpong-reliable qpex-faults qpex-onesided
done
run "striped linux link: the extended queue pair" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim-lanes "$OUT/test_verbs" \
  qpex-pingpong qpex-pingpong-reliable qpex-faults qpex-onesided
# Completion events (docs, section 14.9) over the emulated module
run "linux link: completion events, the helper while a queue is armed, commit at post" env RDMANY_TB_EMU=1 RDMANY_TEST_BACKEND=sim \
  "$OUT/test_verbs" events-short-naps events-short-naps-off-is-caught events-hold-off-is-caught events-commit-at-post events-commit-at-post-late-peer events-commit-off-is-caught \
  events-first-message-late-echo events-first-message-late-echo-off-is-caught \
  events-arm-wakes events-arm-wakes-off-is-caught
# stage R2 over emulated ring pairs as one link (see above)
run "striped linux link, stage R2: streaming with frames damaged and dropped at both ends" \
  perf_s_env "RDMANY_TB_EMU=1 RDMANY_LINK_R2=1 RDMANY_TB_EMU_DAMAGE=/397 RDMANY_TB_EMU_DROP=/541" bw -n 2000 -s 4096,51000,1048576
[ "$fail" = 0 ] && echo "ALL OK" || echo "FAILURES"
exit "$fail"
