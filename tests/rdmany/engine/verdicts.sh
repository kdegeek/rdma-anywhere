# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# verdicts.sh - the step runner of tests/rdmany/engine/run.sh and tests/phy/thunderbolt/linux/run.sh, which source it.
#
# run <title> <command...>: one step; a failure sets fail=1 and prints "verdicts: step "<title>" failed (...)", so
# that a step failing with no output of its own still names itself. A step that runs test_verbs (or test_verbs_plain) must
# also give one verdict line ("<name> ok", "<name> FAILED" or "<name> skipped ...") for every scenario it asked for:
# the names after the program, or, with none, the build's default set (test_verbs --list). A step whose count does
# not match fails, with a line naming the scenarios that gave no verdict line or more than one.
#
# Why: after a rebase the connection manager's scenarios were no longer compiled into test_verbs (a later rule of
# rdmany/engine/Makefile built it without their flag). The runner's step gave it 23 names it did not know, and it printed
# "all scenarios ok": the step passed with nothing run. test_verbs now refuses an unknown name itself; the count
# here holds whatever the program says.
#
# The step's output goes out as it comes; for a test_verbs step it is also kept in a file to be counted.

# verdict_scan <command...>: VBIN, the test_verbs program in the command line (empty when it runs none), and VNAMES,
# the scenarios it asks for
verdict_scan() {
  VBIN= VNAMES=
  for va in "$@"; do
    if [ -n "$VBIN" ]; then
      VNAMES="$VNAMES $va"
    else
      case "$va" in */test_verbs|*/test_verbs_plain|*/test_verbs_asan) VBIN=$va ;; esac
    fi
  done
  [ -z "$VBIN" ] || [ -n "$VNAMES" ] || VNAMES=$("$VBIN" --list)
}

# verdict_check <log> <name...>: exactly one verdict line in the log for each name
verdict_check() {
  vlog=$1; shift; vbad=
  for vn in $(printf '%s\n' "$@" | sort -u); do
    vc=$(grep -cE "^$vn +(ok|FAILED|skipped)( |\$)" "$vlog")
    [ "$vc" = 1 ] || vbad="$vbad $vn ($vc)"
  done
  [ -z "$vbad" ] && return 0
  echo "verdicts: not exactly one verdict line (ok, FAILED or skipped) for:$vbad"
  return 1
}

run() {
  vtitle=$1
  echo "== $1"; shift
  verdict_scan "$@"
  if [ -z "$VBIN" ]; then
    "$@" || { vst=$?; fail=1; echo "verdicts: step \"$vtitle\" failed (status $vst)"; }
    return 0
  fi
  if [ -z "$VNAMES" ]; then
    echo "verdicts: $VBIN --list named no scenario"; fail=1; return 0
  fi
  vlog=$(mktemp "${TMPDIR:-/tmp}/rdmany-verdicts.XXXXXX") || { echo "verdicts: no temporary file"; fail=1; return 0; }
  { "$@"; echo $? > "$vlog.rc"; } 2>&1 | tee "$vlog"
  vrc=$(cat "$vlog.rc" 2>/dev/null)
  [ "$vrc" = 0 ] || { fail=1; echo "verdicts: step \"$vtitle\" failed (status ${vrc:-unknown})"; }
  # shellcheck disable=SC2086 # the names, one word each
  verdict_check "$vlog" $VNAMES || { fail=1; echo "verdicts: step \"$vtitle\" failed (its verdict count)"; }
  rm -f "$vlog" "$vlog.rc"
}

# must_fail [--line|--sanitizer] <text> <command...>: a run that must fail, and fail for the reason it exists. A run
# that fails proves something only where it fails at the check that exists for the property it takes away: a crash, a
# time-out, a setup error or another check failing first prove nothing. So the run names its failure: <text>, a piece
# of the message of that check's FAIL line ("[port N] FAIL file:line: condition: message", test_verbs's CHECK),
# matched as it is (no pattern; take words the check prints whatever its values). It passes only if the command
# fails, one FAIL line of its output holds <text>, and nothing in the output says that something crashed or was
# stopped (MF_CRASH below, or a status of a time-out or a signal: 124, 126 and up). A step, one scenario per run:
#
#   run "<title>" must_fail "<text of its FAIL line>" env <switches> "$OUT/test_verbs" <scenario>
#
# --line: for a run whose FAIL line only says what followed (a completion with an error status) while the engine's
# own line says why (the link given up, and for what): <text> may be in any line of the output, and the run must still
# have a FAIL line (it failed at a check), with the same refusals of crashes and time-outs.
# --sanitizer: for a run whose failure is a fault a sanitizer catches (a use of freed memory: test_verbs_asan, built
# with AddressSanitizer), before any check can see it: <text> must be in a sanitizer's line ("ERROR:
# AddressSanitizer: heap-use-after-free ..."), and no FAIL line is needed. Only such a step may name a sanitizer's
# report as its reason; a fault outside the sanitizer (a signal, a time-out) is still refused.
# --sanitizer2 <text> <other text>: the same, where the one fault reads in one of two places (its sanitizer's line holds
# either text): qp-settle-destroy's, whose read races the destroy's free.
# A run of --sanitizer or --sanitizer2 is never a verdict by itself in the suites: it goes through witness (below).
#
# The run's whole output is kept in the suite's log, each line under "  | ", then the scenario's verdict line as run
# counts it: "<name> ok (failed for its reason)" when it did, else "<name> FAILED (...)" with what went otherwise, and
# the step fails. In the copy of a run that failed for its reason, "FAILED" is written "failed": the log then says
# FAILED only where something failed that should not have. A run that names no text is an error of the suite: it is
# not run, and the step fails.
MF_CRASH="Segmentation fault|Aborted|core dumped|Sanitizer|runtime error:|died on signal"
MF_CRASH_OUTSIDE="Segmentation fault|Aborted|core dumped|died on signal"
must_fail() {
  mf_any=0; mf_or=
  case "${1:-}" in --line) mf_any=1; shift ;; --sanitizer) mf_any=2; shift ;; --sanitizer2) mf_any=2; mf_or=${3:-}; shift ;; esac
  mf_want=${1:-}; [ $# -gt 0 ] && shift
  [ -n "$mf_or" ] && shift
  if [ -z "$mf_want" ]; then
    echo "must_fail: $*: names no failure it expects: an error of the suite (every run that must fail names the" \
      "text of its FAIL line)"
    return 1
  fi
  mf_log=$(mktemp "${TMPDIR:-/tmp}/rdmany-mustfail.XXXXXX") || { echo "must_fail: no temporary file"; return 1; }
  "$@" > "$mf_log" 2>&1
  mf_rc=$?
  mf_crash=$(grep -E -- "$MF_CRASH" "$mf_log" | head -n 1)
  if [ "$mf_any" = 1 ]; then
    mf_hit=$(grep -F -- "$mf_want" "$mf_log" | head -n 1)
    grep -qF '] FAIL ' "$mf_log" || mf_hit=
    echo "  must fail with \"$mf_want\" in a line of its output, and at a check (a FAIL line); its output:"
  elif [ "$mf_any" = 2 ]; then
    mf_hit=$(grep -F 'Sanitizer' "$mf_log" | grep -F -e "$mf_want" -e "${mf_or:-$mf_want}" | head -n 1)
    # the sanitizer's own report is the reason here: only a fault outside it is refused
    mf_crash=$(grep -E -- "$MF_CRASH_OUTSIDE" "$mf_log" | head -n 1)
    echo "  must fail with \"$mf_want\"${mf_or:+ or \"$mf_or\"} in a sanitizer's line; its output:"
  else
    mf_hit=$(grep -F '] FAIL ' "$mf_log" | grep -F -- "$mf_want" | head -n 1)
    echo "  must fail with \"$mf_want\" in a FAIL line; its output:"
  fi
  if [ "$mf_rc" = 124 ] || [ "$mf_rc" -ge 126 ]; then
    mf_crash="status $mf_rc (a time-out, or a signal)"
  fi
  if [ "$mf_rc" != 0 ] && [ -n "$mf_hit" ] && [ -z "$mf_crash" ]; then
    sed 's/FAILED/failed/g; s/^/  | /' "$mf_log"
    echo "  failed for its reason: $mf_hit"
    sed -nE 's/^([a-z0-9][a-z0-9-]* +)FAILED( .*)?$/\1ok (failed for its reason)\2/p' "$mf_log"
    rm -f "$mf_log"
    return 0
  fi
  sed 's/^/  | /' "$mf_log"
  if [ "$mf_rc" = 0 ]; then
    mf_why="passed, and must fail"
  elif [ -n "$mf_crash" ]; then
    mf_why="failed (status $mf_rc), but not for its reason: a crash or a stop"
    echo "  $mf_crash"
  elif [ "$mf_any" = 2 ]; then
    mf_why="failed (status $mf_rc), but not for its reason: no sanitizer's line holds the text"
  elif ! grep -qF '] FAIL ' "$mf_log"; then
    mf_why="failed (status $mf_rc), but not for its reason: no FAIL line at all"
  else
    mf_why="failed (status $mf_rc), but not for its reason: no line holds the text"
  fi
  echo "  $mf_why"
  sed -nE "s/^([a-z0-9][a-z0-9-]* +)(ok|FAILED|skipped)( .*)?\$/\\1FAILED ($mf_why)\\3/p" "$mf_log"
  rm -f "$mf_log"
  return 1
}

# fail_lines_whole <count> <text>... -- <command...>: a run whose processes fail on purpose, all at once, onto one
# output (test_verbs fail-lines-crossed). must_fail above, and test_verbs's .fails_with, look for a text on a FAIL line,
# so each FAIL line must reach the output whole, whatever another process writes at the same moment. The step passes
# only if the command fails (a status that is no time-out or signal, nothing crashed) and each <text> stands whole on
# <count> FAIL lines of their own: lines that hold "] FAIL " once, the text after it, and the text at their end. A text
# on any other line (one with no FAIL mark, or with two: another process's line written into the middle of this one's)
# is split off its FAIL line, and the step fails with a line "  [fail_lines_whole] FAIL a text split off its FAIL line:
# ...", the words its run that must fail names (must_fail around it, with the lines written in pieces). The command
# writes to a file opened for appending, where each write lands whole at its end on every system. Its output is shown
# under "  | ": the first FW_SHOW lines, then at most 2 x FW_SHOW of the lines that hold neither a FAIL mark nor a
# text (the program's own: its verdict line among them) and at most FW_SHOW of the others that are no whole FAIL line
# of a text (a text or a mark split off, an empty line); then the scenario's verdict line as this step counts it, as
# must_fail does ("FAILED" written "failed" in the copy of a run that passed).
FW_SHOW=20
fail_lines_whole() {
  fw_n=${1:-}; [ $# -gt 0 ] && shift
  fw_k=0
  fw_texts=$(mktemp "${TMPDIR:-/tmp}/rdmany-faillines.XXXXXX") || { echo "fail_lines_whole: no temporary file"; return 1; }
  while [ $# -gt 0 ] && [ "$1" != "--" ]; do fw_k=$((fw_k + 1)); printf '%s\n' "$1" >> "$fw_texts"; shift; done
  [ $# -gt 0 ] && shift
  case "$fw_n" in ''|*[!0-9]*) fw_k=0 ;; esac
  if [ "$fw_k" = 0 ] || [ $# = 0 ]; then
    echo "fail_lines_whole: $*: a count, at least one text and a command are needed: an error of the suite"
    rm -f "$fw_texts"
    return 1
  fi
  fw_log=$fw_texts.out
  : > "$fw_log"; : > "$fw_log.disp"; : > "$fw_log.counts"
  "$@" >> "$fw_log" 2>&1
  fw_rc=$?
  # per text: "<whole> <split>"; then the lines to show, under "  | "
  awk -v show="$FW_SHOW" -v disp="$fw_log.disp" -v counts="$fw_log.counts" '
    function marks(s,   c, i) { c = 0; while ((i = index(s, "] FAIL ")) > 0) { c++; s = substr(s, i + 7) } return c }
    FNR == NR { t[++k] = $0; next }
    {
      m = marks($0); good = 0; held = 0
      for (j = 1; j <= k; j++) {
        i = index($0, t[j])
        if (!i)
          continue
        held = 1
        if (m == 1 && i > index($0, "] FAIL ") && substr($0, length($0) - length(t[j]) + 1) == t[j]) {
          w[j]++; good = 1
        } else {
          s[j]++
        }
      }
      if (FNR <= show || (!good && $0 != "" && !held && !m && own++ < 2 * show) || (!good && (held || m || $0 == "") && bad++ < show))
        print "  | " $0 > disp
      else
        hidden++
    }
    END {
      for (j = 1; j <= k; j++)
        print w[j] + 0, s[j] + 0 > counts
      if (hidden)
        print "  | (" hidden " more lines, whole FAIL lines of the texts or more of the others, not shown)" > disp
    }' "$fw_texts" "$fw_log"
  fw_why= fw_split=0 fw_lines=
  fw_j=0
  while read -r fw_w fw_s; do
    fw_j=$((fw_j + 1))
    fw_t=$(sed -n "${fw_j}p" "$fw_texts")
    if [ "$fw_s" -gt 0 ]; then
      fw_split=1
      fw_lines="$fw_lines  [fail_lines_whole] FAIL a text split off its FAIL line: \"$fw_t\" stands whole on $fw_w FAIL line(s) of their own, $fw_n expected, and $fw_s line(s) hold it split off theirs
"
    elif [ "$fw_w" != "$fw_n" ]; then
      fw_lines="$fw_lines  [fail_lines_whole] FAIL \"$fw_t\" stands whole on $fw_w FAIL line(s) of their own, $fw_n expected, and on no other line
"
    fi
  done < "$fw_log.counts"
  fw_crash=$(grep -E -- "$MF_CRASH" "$fw_log" | head -n 1)
  if [ "$fw_rc" = 0 ]; then
    fw_why="passed, and its processes must fail"
  elif [ "$fw_rc" = 124 ] || [ "$fw_rc" -ge 126 ]; then
    fw_why="status $fw_rc (a time-out, or a signal)"
  elif [ -n "$fw_crash" ]; then
    fw_why="a crash or a stop"
    fw_lines="$fw_lines  $fw_crash
"
  elif [ "$fw_split" = 1 ]; then
    fw_why="a text split off its FAIL line"
  elif [ -n "$fw_lines" ]; then
    fw_why="not every FAIL line of the texts there"
  fi
  if [ -z "$fw_why" ]; then
    sed 's/FAILED/failed/g' "$fw_log.disp"
    echo "  each text whole on $fw_n FAIL lines of their own"
    sed -nE 's/^([a-z0-9][a-z0-9-]* +)FAILED( .*)?$/\1ok (each text whole on its FAIL lines)\2/p' "$fw_log"
    rm -f "$fw_texts" "$fw_log" "$fw_log.disp" "$fw_log.counts"
    return 0
  fi
  cat "$fw_log.disp"
  printf '%s' "$fw_lines"
  echo "  failed: $fw_why (status $fw_rc)"
  sed -nE "s/^([a-z0-9][a-z0-9-]* +)(ok|FAILED|skipped)( .*)?\$/\\1FAILED ($fw_why)\\3/p" "$fw_log"
  rm -f "$fw_texts" "$fw_log" "$fw_log.disp" "$fw_log.counts"
  return 1
}

# witness --sanitizer <text> <command...>, witness --sanitizer2 <text> <other text> <command...>: a sanitizer's report of
# a fault that a deterministic detector's run decides. The detector (a must_fail run under RDMANY_TEST_KEEP_FREED=1 or
# the like: the freed object marked and kept, the walk that reaches it counted, the scenario's own FAIL line) fails the
# same way on every system and compiler: it is the verdict. The sanitizer's run is a witness only: what its report
# names depends on the compiler (which frames it inlines, whether a racing read lands before or after a free). It runs
# as must_fail --sanitizer would and says whether it held ("witness held"), or not and why ("witness did not hold");
# either way the step passes, its scenario's verdict line reading "ok", with "a witness only, it did not hold: <why>"
# when it did not, and the log writes FAILED only where something failed that should not have. Each outcome is counted
# in $WITNESS_FILE when set (run.sh prints the counts at its end). The names a witness's text gives are kept as frames
# in the sanitizer's build (backend.h, RDMANY_SAN_NOINLINE), so that it holds on GCC and clang alike.
witness() {
  wi_mode=$1; shift
  case "$wi_mode" in
    --sanitizer|--sanitizer2) ;;
    *) echo "witness: $wi_mode: a witness is a sanitizer's (--sanitizer or --sanitizer2): an error of the suite"; return 1 ;;
  esac
  wi_out=$(mktemp "${TMPDIR:-/tmp}/rdmany-witness.XXXXXX") || { echo "witness: no temporary file"; return 1; }
  if must_fail "$wi_mode" "$@" > "$wi_out" 2>&1; then
    cat "$wi_out"
    echo "  witness held"
    [ -n "${WITNESS_FILE:-}" ] && echo held >> "$WITNESS_FILE"
  else
    sed -E 's/FAILED/failed/g; s/^([a-z0-9][a-z0-9-]* +)failed \((.*)\)(.*)$/\1ok (a witness only, it did not hold: \2)\3/' "$wi_out"
    echo "  witness did not hold: no failure (the detector's run is the verdict)"
    [ -n "${WITNESS_FILE:-}" ] && echo "not held" >> "$WITNESS_FILE"
  fi
  rm -f "$wi_out"
  return 0
}

# forged_reason <scenario>: what a scenario of a forgery must fail with on the library as built to be used, which forges
# nothing (test_verbs_plain): the words of its FAIL line, the forgery it expected refused having been taken (must_fail;
# both suites run these)
forged_reason() {
  case $1 in
    os-imm-forged-len) echo "whose record lies about its length: the receive completed with success" ;;
    os-imm-forged-side) echo "no write before it: the receive completed with success" ;;
    os-imm-forged-flag) echo "a tail flag this release does not know: the receive completed with success" ;;
    os-imm-forged-session) echo "a write with immediate applied for the peer's earlier process completed a record after it" ;;
    os-imm-forged-reset) echo "a write with immediate applied before the queue pair's reset completed a record after it" ;;
    os-imm-forged-partial) echo "a write with immediate of which a segment was refused was taken for applied" ;;
    os-prot-uc-cut) echo "a write cut by its region's removal was taken for applied" ;;
  esac
}

# no_forging_names <testing copy> <file...>: the test switches and entry points that make the library forge what it
# sends, or turn the receive-window checks off (RDMANY_TESTING only: transport.c, backend_link.c, verbs_front.c), are named in the suite's
# own copy of the library, and in none of the files given (the library as built to be used). The first file shows
# that the names are looked for as they are.
FORGING_NAMES="RDMANY_TEST_IMM_FORGE RDMANY_TEST_RMA_SEGKEY RDMANY_TEST_RMA_CUT_AT rdmany_debug_qp_store rdmany_chan_debug_store
RDMANY_TEST_WIN_KEEP_PEER RDMANY_TEST_WIN_ANYWHERE RDMANY_TEST_PLACE_ANY_SESSION"
no_forging_names() {
  nf_test=$1; shift; nf_bad=0
  for nf_n in $FORGING_NAMES; do
    grep -aq "$nf_n" "$nf_test" || { echo "no_forging_names: $nf_test does not name $nf_n: the check looks for nothing"; nf_bad=1; }
    for nf_f in "$@"; do
      [ -f "$nf_f" ] || continue
      if grep -aq "$nf_n" "$nf_f"; then echo "no_forging_names: $nf_f names $nf_n"; nf_bad=1; fi
    done
  done
  [ "$nf_bad" = 0 ] && echo "no forging switch in: $*"
  return "$nf_bad"
}

# free_port: a TCP port for one step's own server, drawn below Linux's ephemeral range (32768 up), so that no
# connection of the host holds it, and not listening or lingering (TIME_WAIT) now where ss(8) can tell. A port fixed
# per run (20000 + $$ % 20000) met "Address already in use" under load: the same port for every step of the run, up
# into the ephemeral range, and another run's step on it.
free_port() {
  _fp_i=0
  while [ "$_fp_i" -lt 50 ]; do
    _fp_p=$((20000 + ($(od -An -N2 -tu2 /dev/urandom) % 12000)))
    if ! command -v ss > /dev/null 2>&1 || [ -z "$(ss -Htan "sport = :$_fp_p" 2> /dev/null)" ]; then
      echo "$_fp_p"; return 0
    fi
    _fp_i=$((_fp_i + 1))
  done
  echo "$_fp_p"
}
