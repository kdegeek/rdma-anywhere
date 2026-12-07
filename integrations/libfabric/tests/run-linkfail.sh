#!/bin/bash
# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# run-linkfail.sh <linkfail|orderly|mustfail> - MPICH (ch4:ofi over this provider), two ranks on the two ends of a
# Linux host's software cable, rank r on DEV<r>, running mpi_exchange (1 MiB both ways, 50 rounds):
#
#   linkfail  both ranks' links damage the frames they receive (RDMANY_TB_LINK_DAMAGE=$DAMAGE, read by a testing
#             static set only), at a rate that makes stage R2 give the link up. Each run must end within $BOUND s,
#             with a non-zero status and an MPI error from the provider ("OFI poll failed"): FI_EIO ("Input/output
#             error") where the rank's own link failed, FI_ECONNRESET where the peer's end closed the connection
#             after its link failed (whichever rank MPICH stops first). No run may show a cancellation. Before this
#             provider told a link failure from an orderly close, the flushed requests were FI_ECANCELED, which
#             MPICH 5.0.2 takes for a cancellation, and the job hung for ever.
#   orderly   no damage: each run must end with status 0 (a peer's orderly close is unchanged).
#   mustfail  as linkfail, with a testing build of this provider (make TESTING=1) and
#             FI_RDMANY_TEST_LINKFAIL_CANCELED=1, which reports a link failure as a flush (FI_ECANCELED) again. It
#             must fail, with "the job did not end within $LIMIT s" for at least one run, and no run may end with
#             the FI_EIO error.
#
# Environment:
#   MPICH_PREFIX   MPICH built with ch4:ofi against LIBFABRIC_LIB's libfabric (bin/mpiexec, bin/mpicc)
#   LIBFABRIC_LIB  that libfabric's lib directory
#   PLUGIN_DIR     the directory holding librdmany-fi.so (a TESTING=1 build for mustfail)
#   RDMAV_DRIVERS  the verbs plug-in of a testing static set (rdma-core/linux/build-provider.sh with
#                  RDMANY_ENGINE_CFLAGS=-DRDMANY_TESTING), without -rdmav<N>.so, from a tree whose provider has
#                  rdmanydv_qp_failure (without it the provider takes a link failure for a peer's close)
#   DEV0, DEV1     the software cable's two ends (default rdmanys0, rdmanys1); ADDR the set-up address (127.0.0.1)
#   DAMAGE /50, RUNS 5, BOUND 30, LIMIT 60, LOGDIR /tmp/rdfi-linkfail-logs
# The locked-memory limit must be unlimited (the queue pairs register memory). RDMANY_ON_LINK_LOSS is left unset:
# the provider's queue pairs read their statuses, so a link loss is reported, not a stop.
set -u
mode=${1:-linkfail}
case $mode in linkfail|orderly|mustfail) ;; *) echo "run-linkfail.sh: linkfail, orderly or mustfail" >&2; exit 2 ;; esac
: "${MPICH_PREFIX:?}" "${LIBFABRIC_LIB:?}" "${PLUGIN_DIR:?}" "${RDMAV_DRIVERS:?}"
DEV0=${DEV0:-rdmanys0} DEV1=${DEV1:-rdmanys1} ADDR=${ADDR:-127.0.0.1}
DAMAGE=${DAMAGE:-/50} RUNS=${RUNS:-5} BOUND=${BOUND:-30} LIMIT=${LIMIT:-60}
LOGDIR=${LOGDIR:-/tmp/rdfi-linkfail-logs}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$LOGDIR"
[ "$(ulimit -l)" = unlimited ] || { echo "run-linkfail.sh: ulimit -l is $(ulimit -l), not unlimited" >&2; exit 2; }
[ -e "$PLUGIN_DIR/librdmany-fi.so" ] || { echo "run-linkfail.sh: no $PLUGIN_DIR/librdmany-fi.so" >&2; exit 2; }

prog=$LOGDIR/mpi_exchange
LD_LIBRARY_PATH="$LIBFABRIC_LIB" "$MPICH_PREFIX/bin/mpicc" -O2 -o "$prog" "$HERE/mpi_exchange.c" || exit 2

# one rank: its end of the cable, its link's damage, its own standard error
rank=$LOGDIR/rank.sh
cat > "$rank" <<'EOF'
#!/bin/sh
r=${PMI_RANK:?}
exec 2>>"$RANK_LOGS/rank$r.err"
eval "export FI_RDMANY_DEVICES=\$DEV$r"
[ -n "${RANK_DAMAGE:-}" ] && export RDMANY_TB_LINK_DAMAGE="$RANK_DAMAGE"
echo "rank $r pid $$ on $FI_RDMANY_DEVICES damage ${RDMANY_TB_LINK_DAMAGE:-none}" >&2
exec "$@"
EOF
chmod +x "$rank"

export LD_LIBRARY_PATH="$LIBFABRIC_LIB" FI_PROVIDER_PATH="$PLUGIN_DIR" FI_PROVIDER=rdmany FI_RDMANY_ADDR="$ADDR"
export RDMAV_DRIVERS DEV0 DEV1
unset RDMANY_ON_LINK_LOSS FI_RDMANY_TEST_LINKFAIL_CANCELED
[ "$mode" = mustfail ] && export FI_RDMANY_TEST_LINKFAIL_CANCELED=1
EIO='Input/output error'
MPIERR='OFI poll failed'
pass=0; fail=0; stuck=0; eio=0
for ((i = 1; i <= RUNS; i++)); do
	logs=$LOGDIR/$mode-$i
	rm -rf "$logs"; mkdir -p "$logs"
	export RANK_LOGS=$logs RANK_DAMAGE=
	[ "$mode" != orderly ] && RANK_DAMAGE=$DAMAGE
	t0=$(date +%s)
	"$MPICH_PREFIX/bin/mpiexec" -n 2 -hosts localhost -launcher fork \
		-genv MPIR_CVAR_NOLOCAL 1 -genv MPIR_CVAR_CH4_OFI_ENABLE_RMA 0 \
		-genv MPIR_CVAR_CH4_OFI_ENABLE_ATOMICS 0 -genv MPIR_CVAR_CH4_OFI_RNDV_PROTOCOL pipeline \
		"$rank" "$prog" > "$logs/launcher.out" 2>&1 < /dev/null &
	lp=$!
	ended=1
	while kill -0 $lp 2>/dev/null; do
		if [ $(( $(date +%s) - t0 )) -ge "$LIMIT" ]; then
			ended=0
			kill -TERM $lp 2>/dev/null; sleep 3; kill -KILL $lp 2>/dev/null
			pkill -KILL -f "^$prog\$" 2>/dev/null
			break
		fi
		sleep 0.5
	done
	wait $lp 2>/dev/null; rc=$?
	dt=$(( $(date +%s) - t0 ))
	has_eio=0; has_err=0
	cat "$logs"/rank*.err "$logs/launcher.out" 2>/dev/null | grep -q "$EIO" && has_eio=1
	cat "$logs"/rank*.err "$logs/launcher.out" 2>/dev/null | grep -q "$MPIERR" && has_err=1
	cat "$logs"/rank*.err "$logs/launcher.out" 2>/dev/null | grep -q 'Operation canceled' && has_err=0
	eio=$((eio + has_eio))
	# each rank's own ending: its own MPI error from the provider, or none (ended from outside, by the launcher);
	# and how its end learned of the failure (it gave the link up, took the peer for lost, or neither)
	first=
	for r in 0 1; do
		f=$logs/rank$r.err
		own=$(grep -m1 -o 'OFI poll failed ([^)]*)' "$f" 2>/dev/null | sed 's/default nic=//')
		how=$(grep -q 'the link is given up' "$f" 2>/dev/null && echo "gave the link up" ||
		      { grep -q 'taken for lost' "$f" 2>/dev/null && echo "took the peer for lost" || echo "neither"; })
		first="$first rank $r: ${own:-no error of its own (ended from outside)}, $how;"
	done
	if [ $ended = 0 ]; then
		stuck=$((stuck + 1))
		why="the job did not end within $LIMIT s"
	elif [ "$mode" = orderly ]; then
		[ $rc -eq 0 ] && why= || why="status $rc after ${dt}s"
	elif [ $rc -ne 0 ] && [ $dt -le "$BOUND" ] && [ $has_err = 1 ]; then
		why=
	else
		why="status $rc after ${dt}s, an MPI error from the provider seen: $has_err"
	fi
	if [ -z "$why" ]; then
		pass=$((pass + 1)); echo "PASS  [$mode] run $i: status $rc after ${dt}s${first:+ ($first)}"
	else
		fail=$((fail + 1)); echo "FAIL  [$mode] run $i: $why${first:+ ($first)}"
	fi
done
echo "passed $pass, failed $fail, did not end $stuck, runs with FI_EIO's error $eio ($LOGDIR)"
if [ "$mode" = mustfail ]; then
	# the run that must fail: it fails as declared when a job hung to its limit, and none saw FI_EIO
	if [ $stuck -ge 1 ] && [ $eio -eq 0 ]; then
		echo "MUST-FAIL PASS: the job did not end within $LIMIT s with a link failure reported as FI_ECANCELED"
		exit 0
	fi
	echo "MUST-FAIL FAIL: expected at least one job that did not end within $LIMIT s and no FI_EIO error"
	exit 1
fi
[ $fail -eq 0 ] && { echo "SERIES PASS"; exit 0; }
echo "SERIES FAIL"; exit 1
