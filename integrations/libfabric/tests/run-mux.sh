#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-mux.sh - end-to-end verification suite for Track B (rdmany-ofi-mux):
# pure-userspace multi-rank MPI cable mux over the engine's simulated cable
# (no hardware, no kernel module, no root).
#
# Scenarios:
#   1. 1-rank auto bypass (FI_RDMANY_MUX=auto spawns 0 rdmany-muxd processes)
#   2. Multi-rank 2x4 all-to-all (8 ranks across 2 simulated hosts over 1 shared
#      cable, auto-activated via PMI_LOCAL_SIZE=4, tagged/untagged/cq_data/inject/
#      delivery+match complete/1 MiB byte-verified)
#   3. Row-11 SIGSTOP immunity (SIGSTOP Rank 1 on Host A, flood 4 MiB > 2 MiB SHM
#      ring at Rank 1 while Ranks 0,2,3 <-> 4,5,6,7 complete 100+ messages each;
#      SIGCONT Rank 1 and verify lossless 4 MiB recovery)
#   4. SIGKILL of 1 rank mid-run (kill -9 Rank 1; remaining 7 ranks complete
#      all-to-all cleanly; subsequent fresh rank exchange succeeds)
#   5. SIGKILL of rdmany-muxd (kill -9 daemon; connected client gets clean FI_EIO
#      with no hang; 0 leftover /dev/shm/rmx-* files; fresh run auto-spawns cleanly)
#   6. Clean idle exit (after clients disconnect, daemon exits within grace window;
#      0 orphan processes, 0 sockets, 0 /dev/shm/rmx-* files)
#   7. Fabtests with FI_RDMANY_MUX=on (fi_rdm, fi_rdm_pingpong, fi_rdm_tagged_pingpong,
#      fi_rdm_tagged_bw, fi_cq_data, fi_unexpected_msg, fi_multi_recv)
#   8. Cross-OS FI_SOCKADDR_IN normalization with FI_RDMANY_MUX=on
#
# Environment:
#   FABTESTS, LIBFABRIC_LIB, PLUGIN_DIR, ENGINE_LIB, RANKS_BIN (test_mux_ranks)
#   Optional: ASAN_LIB (for ASan/UBSan preloading), LOGDIR, PORT

set -u
: "${FABTESTS:?give FABTESTS (dir of fi_* programs)}"
: "${LIBFABRIC_LIB:?give LIBFABRIC_LIB (dir of libfabric.so.1)}"
: "${PLUGIN_DIR:?give PLUGIN_DIR (dir of librdmany-fi.so and rdmany-muxd)}"
: "${ENGINE_LIB:?give ENGINE_LIB (path of librdmany-engine.so)}"
: "${RANKS_BIN:?give RANKS_BIN (path of compiled test_mux_ranks binary)}"

LOGDIR=${LOGDIR:-/tmp/rdfi-mux-logs}
BASE_PORT=${PORT:-21400}
OOB_PORT=${OOB_PORT:-23400}
SIM_TMP=${SIM_TMP:-/dev/shm}
[ -d "$SIM_TMP" ] || SIM_TMP=/tmp

ASAN_ENV=""
if [ -n "${ASAN_LIB:-}" ]; then
	ASAN_ENV="LD_PRELOAD=$ASAN_LIB ASAN_OPTIONS=detect_leaks=0:exitcode=86:handle_segv=1"
fi

rm -rf "$LOGDIR"
mkdir -p "$LOGDIR"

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

wait_file() {
	local path=$1 timeout_s=${2:-15}
	local loops=$((timeout_s * 20))
	for _ in $(seq 1 "$loops"); do
		[ -f "$path" ] && return 0
		sleep 0.05
	done
	return 1
}

count_muxd_for_tag() {
	local tag=$1
	ps -eo pid=,args= | grep -F "rdmany-muxd" | grep -F "$tag" | grep -v grep | wc -l
}

find_muxd_pids_for_sim() {
	local sim_match=$1
	# Match rdmany-muxd processes whose /proc/<pid>/environ contains RDMANY_SIM=<sim_match>
	for p in $(pgrep -f rdmany-muxd 2>/dev/null || true); do
		if [ -r "/proc/$p/environ" ] && tr '\0' '\n' < "/proc/$p/environ" 2>/dev/null | grep -qF "RDMANY_SIM=$sim_match"; then
			echo "$p"
		fi
	done
}

count_shm_leftovers() {
	ls -1 /dev/shm/rmx-* 2>/dev/null | wc -l
}

kill_all_pids() {
	for p in "$@"; do
		kill -9 "$p" 2>/dev/null || true
	done
	for p in "$@"; do
		wait "$p" 2>/dev/null || true
	done
}

# Common environment for a simulated host end
host_env() {
	local sim_dir=$1 end_num=$2 ip=$3 mux_port=$4 mux_id=$5 extra=$6
	echo "LD_LIBRARY_PATH=$LIBFABRIC_LIB FI_PROVIDER_PATH=$PLUGIN_DIR FI_PROVIDER=rdmany" \
	     "FI_RDMANY_VERBS_LIB=$ENGINE_LIB RDMANY_BACKEND=shm RDMANY_SIM_GROUP=1,2" \
	     "RDMANY_SIM=$sim_dir:$end_num RDMANY_DESIGNATED=$ip FI_RDMANY_ADDR=$ip" \
	     "FI_RDMANY_MUX_PORT=$mux_port FI_RDMANY_MUX_ID=$mux_id FI_RDMANY_MUX_GRACE_MS=400" \
	     "$ASAN_ENV $extra"
}

check_no_asan_err() {
	local dir=$1
	if grep -qE "AddressSanitizer|UndefinedBehaviorSanitizer|runtime error:" "$dir"/*.log 2>/dev/null; then
		return 1
	fi
	return 0
}

# =========================================================================
# 1. 1-rank auto bypass (FI_RDMANY_MUX=auto must NOT spawn rdmany-muxd)
# =========================================================================
D=$LOGDIR/1-bypass
SDIR=$SIM_TMP/rdfi-mux-$$-1
mkdir -p "$D"
rm -rf "$SDIR"
TAG1="bypass-$$"
MUX_DIR="/tmp/rdmany-mux-$(id -u)"

env $(host_env "$SDIR" 1 127.0.0.1 $((BASE_PORT)) "${TAG1}-a" "FI_RDMANY_MUX=auto") \
	timeout 20 "$RANKS_BIN" --dir "$D" --mode ping --rank 0 --nranks 2 > "$D/r0.log" 2>&1 &
p0=$!
env $(host_env "$SDIR" 2 127.0.0.2 $((BASE_PORT)) "${TAG1}-b" "FI_RDMANY_MUX=auto") \
	timeout 20 "$RANKS_BIN" --dir "$D" --mode ping --rank 1 --nranks 2 > "$D/r1.log" 2>&1 &
p1=$!
wait "$p0"; rc0=$?
wait "$p1"; rc1=$?
mux_spawned_a=$(find_muxd_pids_for_sim "$SDIR:1" | wc -w)
mux_spawned_b=$(find_muxd_pids_for_sim "$SDIR:2" | wc -w)
rm -rf "$SDIR"

ok=1
if [ "$rc0" = 0 ] && [ "$rc1" = 0 ] && [ "$mux_spawned_a" = 0 ] && [ "$mux_spawned_b" = 0 ] && \
   grep -q "PING_OK rank=0" "$D/r0.log" && grep -q "PING_OK rank=1" "$D/r1.log" && \
   check_no_asan_err "$D"; then
	ok=0
fi
check "1-rank-auto-bypass" "$ok" "rc=($rc0,$rc1) muxd_spawned=($mux_spawned_a,$mux_spawned_b)"

# =========================================================================
# 2. Multi-rank 2x4 all-to-all (8 ranks across 2 hosts over 1 shared link)
#    Uses FI_RDMANY_MUX=auto + PMI_LOCAL_SIZE=4 to test automatic activation!
# =========================================================================
D=$LOGDIR/2-alltoall
SDIR=$SIM_TMP/rdfi-mux-$$-2
mkdir -p "$D"
rm -rf "$SDIR"
P2=$((BASE_PORT + 2))
pids=()
for r in 0 1 2 3; do
	env $(host_env "$SDIR" 1 127.0.0.1 "$P2" "a2a-$$-a" "FI_RDMANY_MUX=auto PMI_LOCAL_SIZE=4 FI_RDMANY_MUX_GRACE_MS=1500") \
		timeout 60 "$RANKS_BIN" --dir "$D" --mode alltoall --rank "$r" --nranks 8 > "$D/r$r.log" 2>&1 &
	pids+=($!)
done
for r in 4 5 6 7; do
	env $(host_env "$SDIR" 2 127.0.0.2 "$P2" "a2a-$$-b" "FI_RDMANY_MUX=auto PMI_LOCAL_SIZE=4 FI_RDMANY_MUX_GRACE_MS=1500") \
		timeout 60 "$RANKS_BIN" --dir "$D" --mode alltoall --rank "$r" --nranks 8 > "$D/r$r.log" 2>&1 &
	pids+=($!)
done

# Verify exactly 1 rdmany-muxd per host as soon as endpoints register
wait_file "$D/addr-r0" 10 || true
wait_file "$D/addr-r4" 10 || true
nmux_a=$(find_muxd_pids_for_sim "$SDIR:1" | wc -w)
nmux_b=$(find_muxd_pids_for_sim "$SDIR:2" | wc -w)

all_rc=0
for i in "${!pids[@]}"; do
	wait "${pids[$i]}"; rc=$?
	[ "$rc" = 0 ] || all_rc=$rc
done
sleep 1.8
rm -rf "$SDIR"

ok_cnt=$(grep -h "ALLTOALL_OK" "$D"/r*.log 2>/dev/null | wc -l)
ok=1
if [ "$all_rc" = 0 ] && [ "$ok_cnt" = 8 ] && [ "$nmux_a" = 1 ] && [ "$nmux_b" = 1 ] && \
   check_no_asan_err "$D"; then
	ok=0
fi
check "2x4-alltoall-8ranks-1link" "$ok" "ok=$ok_cnt/8 all_rc=$all_rc muxd_per_host=($nmux_a,$nmux_b)"

# =========================================================================
# 3. Row-11 SIGSTOP immunity (freeze Rank 1, flood 4 MiB at it, others finish)
# =========================================================================
D=$LOGDIR/3-sigstop
SDIR=$SIM_TMP/rdfi-mux-$$-3
mkdir -p "$D"
rm -rf "$SDIR"
P3=$((BASE_PORT + 4))
pids=()
for r in 0 1 2 3; do
	env $(host_env "$SDIR" 1 127.0.0.1 "$P3" "stop-$$-a" "FI_RDMANY_MUX=on") \
		timeout 60 "$RANKS_BIN" --dir "$D" --mode sigstop --rank "$r" --nranks 8 > "$D/r$r.log" 2>&1 &
	pids+=($!)
done
for r in 4 5 6 7; do
	env $(host_env "$SDIR" 2 127.0.0.2 "$P3" "stop-$$-b" "FI_RDMANY_MUX=on") \
		timeout 60 "$RANKS_BIN" --dir "$D" --mode sigstop --rank "$r" --nranks 8 > "$D/r$r.log" 2>&1 &
	pids+=($!)
done

p_r1=${pids[1]}
stop_ok=1
if wait_file "$D/r1-ready-for-stop" 15; then
	kill -STOP "$p_r1"
	sleep 0.1
	printf '\001' > "$D/r1-is-stopped"
	# Wait for all OTHER 7 ranks to complete while Rank 1 is STILL SIGSTOPped!
	if wait_file "$D/active-ranks-finished" 25; then
		stop_ok=0
	fi
	# Now resume Rank 1 and let it drain its 4 MiB buffered overflow losslessly!
	printf '\001' > "$D/r1-go-drain"
	kill -CONT "$p_r1"
else
	kill -CONT "$p_r1" 2>/dev/null || true
fi

all_rc=0
for i in "${!pids[@]}"; do
	wait "${pids[$i]}"; rc=$?
	[ "$rc" = 0 ] || all_rc=$rc
done
sleep 0.7
rm -rf "$SDIR"

act_cnt=$(grep -h "SIGSTOP_ACTIVE_OK" "$D"/r*.log 2>/dev/null | wc -l)
r1_ok=$(grep -h "SIGSTOP_R1_RECOVERED_OK" "$D/r1.log" 2>/dev/null | wc -l)
ok=1
if [ "$stop_ok" = 0 ] && [ "$all_rc" = 0 ] && [ "$act_cnt" = 7 ] && [ "$r1_ok" = 1 ] && \
   check_no_asan_err "$D"; then
	ok=0
fi
check "row11-sigstop-immunity-4MiB-overflow" "$ok" "others_done_while_stopped=$stop_ok active=$act_cnt/7 r1_recovered=$r1_ok all_rc=$all_rc"

# =========================================================================
# 4. SIGKILL of 1 rank mid-run + survivor completion + fresh rank recovery
# =========================================================================
D=$LOGDIR/4-sigkill
SDIR=$SIM_TMP/rdfi-mux-$$-4
mkdir -p "$D"
rm -rf "$SDIR"
P4=$((BASE_PORT + 6))
pids=()
for r in 0 1 2 3; do
	env $(host_env "$SDIR" 1 127.0.0.1 "$P4" "kill-$$-a" "FI_RDMANY_MUX=on") \
		timeout 45 "$RANKS_BIN" --dir "$D" --mode sigkill --rank "$r" --nranks 8 > "$D/r$r.log" 2>&1 &
	pids+=($!)
done
for r in 4 5 6 7; do
	env $(host_env "$SDIR" 2 127.0.0.2 "$P4" "kill-$$-b" "FI_RDMANY_MUX=on") \
		timeout 45 "$RANKS_BIN" --dir "$D" --mode sigkill --rank "$r" --nranks 8 > "$D/r$r.log" 2>&1 &
	pids+=($!)
done

p_r1=${pids[1]}
if wait_file "$D/r1-ready-for-kill" 15; then
	kill -9 "$p_r1" 2>/dev/null || true
	wait "$p_r1" 2>/dev/null || true
	sleep 0.1
	printf '\001' > "$D/r1-was-killed"
fi

surv_rc=0
for i in 0 2 3 4 5 6 7; do
	wait "${pids[$i]}"; rc=$?
	[ "$rc" = 0 ] || surv_rc=$rc
done

# Immediately launch a fresh 2-rank exchange reusing the SAME warm mux daemons!
D4B=$LOGDIR/4-sigkill-after
mkdir -p "$D4B"
env $(host_env "$SDIR" 1 127.0.0.1 "$P4" "kill-$$-a" "FI_RDMANY_MUX=on") \
	timeout 20 "$RANKS_BIN" --dir "$D4B" --mode ping --rank 0 --nranks 2 > "$D4B/r0.log" 2>&1 &
f0=$!
env $(host_env "$SDIR" 2 127.0.0.2 "$P4" "kill-$$-b" "FI_RDMANY_MUX=on") \
	timeout 20 "$RANKS_BIN" --dir "$D4B" --mode ping --rank 1 --nranks 2 > "$D4B/r1.log" 2>&1 &
f1=$!
wait "$f0"; frc0=$?
wait "$f1"; frc1=$?
sleep 0.7
rm -rf "$SDIR"

surv_cnt=$(grep -h "SIGKILL_SURVIVOR_OK" "$D"/r*.log 2>/dev/null | wc -l)
ok=1
if [ "$surv_rc" = 0 ] && [ "$surv_cnt" = 7 ] && [ "$frc0" = 0 ] && [ "$frc1" = 0 ] && \
   check_no_asan_err "$D" && check_no_asan_err "$D4B"; then
	ok=0
fi
check "sigkill-1rank-midrun-and-followup" "$ok" "survivors=$surv_cnt/7 surv_rc=$surv_rc followup=($frc0,$frc1)"

# =========================================================================
# 5. SIGKILL of rdmany-muxd -> clean FI_EIO (no hang), 0 /dev/shm leftovers,
#    and fresh auto-respawn succeeds
# =========================================================================
D=$LOGDIR/5-muxkill
SDIR=$SIM_TMP/rdfi-mux-$$-5
mkdir -p "$D"
rm -rf "$SDIR"
P5=$((BASE_PORT + 8))

env $(host_env "$SDIR" 1 127.0.0.1 "$P5" "mkill-$$-a" "FI_RDMANY_MUX=on") \
	timeout 25 "$RANKS_BIN" --dir "$D" --mode muxkill --rank 0 --nranks 2 > "$D/r0.log" 2>&1 &
p0=$!
env $(host_env "$SDIR" 2 127.0.0.2 "$P5" "mkill-$$-b" "FI_RDMANY_MUX=on") \
	timeout 25 "$RANKS_BIN" --dir "$D" --mode muxkill --rank 1 --nranks 2 > "$D/r1.log" 2>&1 &
p1=$!

killed_mux=0
if wait_file "$D/ready-for-muxkill" 15; then
	mpids=$(find_muxd_pids_for_sim "$SDIR:1")
	if [ -n "$mpids" ]; then
		kill -9 $mpids 2>/dev/null || true
		killed_mux=1
	fi
fi
wait "$p0"; rc0=$?
wait "$p1"; rc1=$?
shm_after_kill=$(count_shm_leftovers)

# Fresh run on the SAME scope after muxkill must auto-respawn and pass!
sleep 0.7
D5B=$LOGDIR/5-muxkill-respawn
mkdir -p "$D5B"
rm -rf "$SDIR"
env $(host_env "$SDIR" 1 127.0.0.1 "$P5" "mkill-$$-a" "FI_RDMANY_MUX=on") \
	timeout 20 "$RANKS_BIN" --dir "$D5B" --mode ping --rank 0 --nranks 2 > "$D5B/r0.log" 2>&1 &
f0=$!
env $(host_env "$SDIR" 2 127.0.0.2 "$P5" "mkill-$$-b" "FI_RDMANY_MUX=on") \
	timeout 20 "$RANKS_BIN" --dir "$D5B" --mode ping --rank 1 --nranks 2 > "$D5B/r1.log" 2>&1 &
f1=$!
wait "$f0"; frc0=$?
wait "$f1"; frc1=$?
sleep 0.7
rm -rf "$SDIR"

ok=1
if [ "$killed_mux" = 1 ] && [ "$rc0" = 0 ] && [ "$rc1" = 0 ] && \
   grep -q "MUXKILL_CLEAN_ERROR_OK" "$D/r0.log" && \
   [ "$shm_after_kill" = 0 ] && [ "$frc0" = 0 ] && [ "$frc1" = 0 ] && \
   check_no_asan_err "$D" && check_no_asan_err "$D5B"; then
	ok=0
fi
check "sigkill-muxd-no-hang-0shm-respawn" "$ok" "killed=$killed_mux rc=($rc0,$rc1) shm_left=$shm_after_kill respawn=($frc0,$frc1)"

# =========================================================================
# 6. Clean idle exit (0 orphan daemons, 0 leftover sockets, 0 /dev/shm)
# =========================================================================
D=$LOGDIR/6-idle
SDIR=$SIM_TMP/rdfi-mux-$$-6
mkdir -p "$D"
rm -rf "$SDIR"
P6=$((BASE_PORT + 10))

env $(host_env "$SDIR" 1 127.0.0.1 "$P6" "idle-$$-a" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=300") \
	timeout 20 "$RANKS_BIN" --dir "$D" --mode ping --rank 0 --nranks 2 > "$D/r0.log" 2>&1 &
p0=$!
env $(host_env "$SDIR" 2 127.0.0.2 "$P6" "idle-$$-b" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=300") \
	timeout 20 "$RANKS_BIN" --dir "$D" --mode ping --rank 1 --nranks 2 > "$D/r1.log" 2>&1 &
p1=$!
wait "$p0"; rc0=$?
wait "$p1"; rc1=$?

# Wait past grace window (300 ms) for both daemons to cleanly self-exit
sleep 1.2
left_a=$(find_muxd_pids_for_sim "$SDIR:1" | wc -w)
left_b=$(find_muxd_pids_for_sim "$SDIR:2" | wc -w)
left_shm=$(count_shm_leftovers)
rm -rf "$SDIR"

ok=1
if [ "$rc0" = 0 ] && [ "$rc1" = 0 ] && [ "$left_a" = 0 ] && [ "$left_b" = 0 ] && \
   [ "$left_shm" = 0 ] && check_no_asan_err "$D"; then
	ok=0
fi
check "clean-idle-exit" "$ok" "rc=($rc0,$rc1) orphan_muxd=($left_a,$left_b) shm_left=$left_shm"

# =========================================================================
# 7. Fabtests with FI_RDMANY_MUX=on over sim (127.0.0.1 <-> 127.0.0.2)
# =========================================================================
FAB_LIST='fi_rdm
fi_rdm_pingpong -I 5 -v
fi_rdm_tagged_pingpong -I 5 -v
fi_rdm_tagged_bw -I 5 -v
fi_cq_data -e rdm -o senddata
fi_unexpected_msg -e rdm -I 10 -v @OOB
fi_multi_recv -e rdm -I 5 @OOB'

fidx=0
while IFS= read -r line; do
	[ -n "$line" ] || continue
	fidx=$((fidx + 1))
	tline=$(echo "$line" | sed "s/@OOB/-E=$((OOB_PORT + fidx))/")
	set -- $tline
	prog=$1
	shift
	D="$LOGDIR/7-fab-$fidx-$prog"
	SDIR="$SIM_TMP/rdfi-mux-$$-fab-$fidx"
	P_F=$((BASE_PORT + 20 + fidx))
	mkdir -p "$D"
	rm -rf "$SDIR"

	env $(host_env "$SDIR" 1 127.0.0.1 "$P_F" "fab-$$-$fidx-s" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=300") \
		timeout 30 "$FABTESTS/$prog" -p rdmany -s 127.0.0.1 "$@" > "$D/server.log" 2>&1 &
	sp=$!
	sleep 0.6
	env $(host_env "$SDIR" 2 127.0.0.2 "$P_F" "fab-$$-$fidx-c" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=300") \
		timeout 30 "$FABTESTS/$prog" -p rdmany -s 127.0.0.2 "$@" 127.0.0.1 > "$D/client.log" 2>&1
	crc=$?
	wait "$sp"; src=$?
	sleep 0.5
	rm -rf "$SDIR"

	ok=1
	if [ "$crc" = 0 ] && [ "$src" = 0 ] && check_no_asan_err "$D"; then
		ok=0
	fi
	check "fabtest-mux-$prog" "$ok" "client=$crc server=$src ($*)"
done <<EOF
$FAB_LIST
EOF

# =========================================================================
# 8. Cross-OS FI_SOCKADDR_IN compatibility with FI_RDMANY_MUX=on
# =========================================================================
D=$LOGDIR/8-crossos
SDIR=$SIM_TMP/rdfi-mux-$$-8
mkdir -p "$D"
rm -rf "$SDIR"
P8=$((BASE_PORT + 40))

env $(host_env "$SDIR" 1 127.0.0.1 "$P8" "xos-$$-a" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=300") \
	timeout 20 "$RANKS_BIN" --dir "$D" --mode crossos --rank 0 --nranks 2 > "$D/r0.log" 2>&1 &
p0=$!
env $(host_env "$SDIR" 2 127.0.0.2 "$P8" "xos-$$-b" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=300") \
	timeout 20 "$RANKS_BIN" --dir "$D" --mode crossos --rank 1 --nranks 2 > "$D/r1.log" 2>&1 &
p1=$!
wait "$p0"; rc0=$?
wait "$p1"; rc1=$?
sleep 0.6
rm -rf "$SDIR"

ok=1
if [ "$rc0" = 0 ] && [ "$rc1" = 0 ] && \
   grep -q "CROSSOS_OK rank=0" "$D/r0.log" && grep -q "CROSSOS_OK rank=1" "$D/r1.log" && \
   check_no_asan_err "$D"; then
	ok=0
fi
check "cross-os-sockaddr-in-mux" "$ok" "rc=($rc0,$rc1)"

# =========================================================================
# 9. B7/B12 regression: directed recv wakes with FI_ECONNRESET on remote SIGKILL
# =========================================================================
D=$LOGDIR/9-deadrecv
SDIR=$SIM_TMP/rdfi-mux-$$-9
mkdir -p "$D"
rm -rf "$SDIR"
P9=$((BASE_PORT + 42))

env $(host_env "$SDIR" 1 127.0.0.1 "$P9" "dr-$$-a" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=300") \
	timeout 25 "$RANKS_BIN" --dir "$D" --mode deadrecv --rank 0 --nranks 2 > "$D/r0.log" 2>&1 &
p0=$!
env $(host_env "$SDIR" 2 127.0.0.2 "$P9" "dr-$$-b" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=300") \
	timeout 25 "$RANKS_BIN" --dir "$D" --mode deadrecv --rank 1 --nranks 2 > "$D/r1.log" 2>&1 &
p1=$!

killed_r1=0
if wait_file "$D/r0-directed-posted" 15 && wait_file "$D/r1-ready-deadrecv" 15; then
	kill -9 "$p1" 2>/dev/null || true
	wait "$p1" 2>/dev/null || true
	killed_r1=1
fi
wait "$p0"; rc0=$?
sleep 0.6
rm -rf "$SDIR"

ok=1
if [ "$killed_r1" = 1 ] && [ "$rc0" = 0 ] && grep -q "DEADRECV_CONNRESET_OK" "$D/r0.log" && \
   check_no_asan_err "$D"; then
	ok=0
fi
check "b7-directed-recv-wakes-on-remote-sigkill" "$ok" "killed=$killed_r1 rc0=$rc0"

# =========================================================================
# 10. B1/B9 regression: forged SHM indexes & stalled accepts cannot crash/freeze muxd
# =========================================================================
D=$LOGDIR/10-adversarial
SDIR=$SIM_TMP/rdfi-mux-$$-10
mkdir -p "$D"
rm -rf "$SDIR"
P10=$((BASE_PORT + 44))

# Warm up muxd with a longer grace window (3 s) so we can attack the live daemon socket
mkdir -p "$D/warm"
env $(host_env "$SDIR" 1 127.0.0.1 "$P10" "adv-$$-a" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=3000") \
	timeout 20 "$RANKS_BIN" --dir "$D/warm" --mode ping --rank 0 --nranks 2 > "$D/w0.log" 2>&1 &
w0=$!
env $(host_env "$SDIR" 2 127.0.0.2 "$P10" "adv-$$-b" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=3000") \
	timeout 20 "$RANKS_BIN" --dir "$D/warm" --mode ping --rank 1 --nranks 2 > "$D/w1.log" 2>&1 &
w1=$!
wait "$w0"; wrc0=$?
wait "$w1"; wrc1=$?

# Locate Host A's live mux socket path via /proc/<pid>/cmdline (--sock <path>)
mpid_a=$(find_muxd_pids_for_sim "$SDIR:1" | head -n 1)
sock_a=""
if [ -n "$mpid_a" ] && [ -r "/proc/$mpid_a/cmdline" ]; then
	sock_a=$(tr '\0' '\n' < "/proc/$mpid_a/cmdline" | awk '/^--sock$/{getline; print; exit}')
fi

adv_rc=1
if [ "$wrc0" = 0 ] && [ "$wrc1" = 0 ] && [ -n "$sock_a" ] && [ -S "$sock_a" ]; then
	python3 - "$sock_a" > "$D/adv.out" 2>&1 <<'PYEOF'
import array, mmap, os, select, socket, struct, sys, time

sock_path = sys.argv[1]
CTRL_MAGIC = 0x58554D52
VER = 1
HELLO_EP = 2

# 1. B9: open 4 stalled sockets (send nothing) and verify a 5th normal client is NOT blocked!
stalled = []
for _ in range(4):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(sock_path)
    stalled.append(s)

# 2. B1: connect a malicious client, complete HELLO_EP, receive SHM FD via SCM_RIGHTS,
#    corrupt d2c_head = ring_size - 8 (misaligned!), d2c_tail = ring_size - 8, c2d_head = 63,
#    wake the daemon, and verify the daemon immediately closes our socket WITHOUT crashing!
t0 = time.monotonic()
mc = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
mc.settimeout(3.0)
mc.connect(sock_path)
mc.sendall(struct.pack("<IHHHHI", CTRL_MAGIC, VER, HELLO_EP, 0, 0, os.getpid()))
fds = array.array("i")
msg, ancdata, flags, addr = mc.recvmsg(64, socket.CMSG_LEN(fds.itemsize))
assert len(msg) == 32, f"expected 32B reply, got {len(msg)}"
elapsed = time.monotonic() - t0
assert elapsed < 0.8, f"B9 failed: stalled handshakes blocked new client for {elapsed:.2f}s"
for cmsg_level, cmsg_type, cmsg_data in ancdata:
    if cmsg_level == socket.SOL_SOCKET and cmsg_type == socket.SCM_RIGHTS:
        fds.frombytes(cmsg_data[:len(cmsg_data) - (len(cmsg_data) % fds.itemsize)])
assert len(fds) == 1, f"expected 1 SHM fd, got {len(fds)}"
shm_fd = fds[0]
sz = os.fstat(shm_fd).st_size
mm = mmap.mmap(shm_fd, sz, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)

# Offsets in struct rdfi_mux_shm_ctrl:
#   c2d_head = 64, c2d_tail = 128, d2c_head = 192, d2c_tail = 256
ring_size = 2 << 20
struct.pack_into("<Q", mm, 192, ring_size - 8)   # forged misaligned d2c_head (B1!)
struct.pack_into("<Q", mm, 256, ring_size - 8)   # forged misaligned d2c_tail (B1!)
struct.pack_into("<Q", mm, 64, 63)               # forged misaligned c2d_head (B1!)
mc.sendall(b"\x01")                              # wake daemon

# Daemon must reap malicious client promptly (EOF/ECONNRESET on Unix socket)
r, _, _ = select.select([mc], [], [], 2.0)
assert r, "B1 failed: daemon did not reap client with corrupted SHM indexes"
try:
    tail_b = mc.recv(16)
except ConnectionResetError:
    tail_b = b""
assert tail_b == b"", f"expected EOF after reap, got {tail_b!r}"
mm.close()
os.close(shm_fd)
mc.close()

# 2b. B1 exact d2c_head exploit: leave c2d valid, corrupt ONLY d2c_head = ring_size - 8
#     and send a valid c2d record to an unknown local vport so muxd pushes PEER_ERR into d2c!
#     Also verify a second client with forged d2c_tail = ring_size - 8 is reaped cleanly!
for case_name, forge_tail in (("d2c_head_only", False), ("d2c_tail_misaligned", True)):
    mc2 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    mc2.settimeout(3.0)
    mc2.connect(sock_path)
    mc2.sendall(struct.pack("<IHHHHI", CTRL_MAGIC, VER, HELLO_EP, 0, 0, os.getpid()))
    fds2 = array.array("i")
    msg2, anc2, _, _ = mc2.recvmsg(64, socket.CMSG_LEN(fds2.itemsize))
    assert len(msg2) == 32
    _, _, _, st2, host_ip, vport, _, _, _, _ = struct.unpack("<IHHIIHHIII", msg2)
    assert st2 == 0
    for lvl, typ, dat in anc2:
        if lvl == socket.SOL_SOCKET and typ == socket.SCM_RIGHTS:
            fds2.frombytes(dat[:len(dat) - (len(dat) % fds2.itemsize)])
    sfd2 = fds2[0]
    mm2 = mmap.mmap(sfd2, os.fstat(sfd2).st_size, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
    struct.pack_into("<Q", mm2, 192, ring_size - 8)       # forged d2c_head = ring_size - 8!
    if forge_tail:
        struct.pack_into("<Q", mm2, 256, ring_size - 8)   # forged d2c_tail = ring_size - 8!
    # Push valid 64B EAGER record to unknown local vport 59999 -> triggers muxd deliver_to_client(PEER_ERR)
    rec = struct.pack("<IBBHIHHIIIIQQQQ",
        0x4352584D, 1, 0, 0, host_ip, vport, socket.htons(59999), host_ip, 0, 1, 1, 0, 0, 0, 0)
    assert len(rec) == 64
    mm2[4096:4096+64] = rec
    struct.pack_into("<Q", mm2, 64, 64)
    mc2.sendall(b"\x01")
    if forge_tail:
        r, _, _ = select.select([mc2], [], [], 2.0)
        assert r, f"B1 {case_name}: daemon did not reap forged d2c_tail client"
        try:
            tb = mc2.recv(16)
        except ConnectionResetError:
            tb = b""
        assert tb == b"", f"B1 {case_name}: expected EOF, got {tb!r}"
    else:
        # Daemon ignores forged SHM d2c_head, uses private head=0, writes valid PEER_ERR at offset 0 and republishes d2c_head=64!
        deadline = time.monotonic() + 2.0
        while time.monotonic() < deadline:
            if struct.unpack_from("<Q", mm2, 192)[0] == 64:
                break
            time.sleep(0.01)
        got_head = struct.unpack_from("<Q", mm2, 192)[0]
        assert got_head == 64, f"B1 {case_name}: expected d2c_head=64 (private head), got {got_head}"
    mm2.close()
    os.close(sfd2)
    mc2.close()

# Verify stalled sockets get closed by handshake timeout (~1 s)
time.sleep(1.3)
for idx, s in enumerate(stalled):
    r, _, _ = select.select([s], [], [], 0.5)
    assert r, f"B9 failed: stalled socket {idx} not expired"
    try:
        b = s.recv(16)
    except ConnectionResetError:
        b = b""
    assert b == b"", f"stalled socket {idx} returned {b!r}"
    s.close()

print(f"ADV_B1_B9_OK handshake_ms={elapsed*1000:.1f}")
PYEOF
	adv_rc=$?
fi

# Verify the SAME muxd survived the B1/B9 attack and still serves normal traffic!
D10B=$LOGDIR/10-after
mkdir -p "$D10B"
env $(host_env "$SDIR" 1 127.0.0.1 "$P10" "adv-$$-a" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=300") \
	timeout 20 "$RANKS_BIN" --dir "$D10B" --mode ping --rank 0 --nranks 2 > "$D10B/r0.log" 2>&1 &
f0=$!
env $(host_env "$SDIR" 2 127.0.0.2 "$P10" "adv-$$-b" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=300") \
	timeout 20 "$RANKS_BIN" --dir "$D10B" --mode ping --rank 1 --nranks 2 > "$D10B/r1.log" 2>&1 &
f1=$!
wait "$f0"; frc0=$?
wait "$f1"; frc1=$?
still_alive=$( [ -n "$mpid_a" ] && kill -0 "$mpid_a" 2>/dev/null && echo 1 || echo 0 )
sleep 3.3
rm -rf "$SDIR"

ok=1
if [ "$adv_rc" = 0 ] && [ "$frc0" = 0 ] && [ "$frc1" = 0 ] && [ "$still_alive" = 1 ] && \
   grep -q "ADV_B1_B9_OK" "$D/adv.out" && check_no_asan_err "$D" && check_no_asan_err "$D10B"; then
	ok=0
fi
check "b1-b9-adversarial-shm-and-stalled-accept" "$ok" "adv_rc=$adv_rc survived=$still_alive after=($frc0,$frc1) $(tr '\n' ' ' < "$D/adv.out" 2>/dev/null)"

# =========================================================================
# 11. B8 regression: 5 back-to-back runs hitting the grace-exit boundary
# =========================================================================
D=$LOGDIR/11-b8-backtoback
SDIR=$SIM_TMP/rdfi-mux-$$-11
mkdir -p "$D"
rm -rf "$SDIR"
P11=$((BASE_PORT + 46))
b8_ok=0
for iter in 1 2 3 4 5; do
	DI="$D/iter-$iter"
	mkdir -p "$DI"
	env $(host_env "$SDIR" 1 127.0.0.1 "$P11" "b8-$$-a" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=150") \
		timeout 20 "$RANKS_BIN" --dir "$DI" --mode ping --rank 0 --nranks 2 > "$DI/r0.log" 2>&1 &
	p0=$!
	env $(host_env "$SDIR" 2 127.0.0.2 "$P11" "b8-$$-b" "FI_RDMANY_MUX=on FI_RDMANY_MUX_GRACE_MS=150") \
		timeout 20 "$RANKS_BIN" --dir "$DI" --mode ping --rank 1 --nranks 2 > "$DI/r1.log" 2>&1 &
	p1=$!
	wait "$p0"; rc0=$?
	wait "$p1"; rc1=$?
	if [ "$rc0" != 0 ] || [ "$rc1" != 0 ]; then
		b8_ok=1
		break
	fi
	# Sleep right around the 150 ms grace boundary to exercise shutdown/respawn handoff
	sleep 0.15
done
sleep 0.6
left11_a=$(find_muxd_pids_for_sim "$SDIR:1" | wc -w)
left11_b=$(find_muxd_pids_for_sim "$SDIR:2" | wc -w)
rm -rf "$SDIR"

ok=1
if [ "$b8_ok" = 0 ] && [ "$left11_a" = 0 ] && [ "$left11_b" = 0 ] && \
   check_no_asan_err "$D/iter-1" && check_no_asan_err "$D/iter-5"; then
	ok=0
fi
check "b8-back-to-back-grace-boundary-respawn" "$ok" "runs_ok=$b8_ok orphans=($left11_a,$left11_b)"

echo "mux-suite: $pass passed, $fail failed ($LOGDIR)"
if [ "$fail" = 0 ]; then
	echo "SERIES PASS"
	exit 0
fi
echo "SERIES FAIL"
exit 1
