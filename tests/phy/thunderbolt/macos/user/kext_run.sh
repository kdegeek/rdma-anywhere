# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# kext_run.sh - the runs of macos/tests/test_kext_claim (rdmany/engine/Makefile, kextcheck: part of make check on Linux and on a
# Mac, and step 4 of rdma-core/macos/check-macos.sh): every case, then the runs that must fail, each for its reason
# (tests/verdicts.sh, must_fail).
#
# sh macos/tests/kext_run.sh <build directory>
OUT="${1:?build directory}"
fail=0

# shellcheck source=../../../../rdmany/engine/verdicts.sh
. "$(dirname "$0")/../../../../rdmany/engine/verdicts.sh"

run "the Mac link's open against a fake extension: every case" "$OUT/test_kext_claim"

# A claim refused because the lane is taken (ExclusiveAccess) is said by its cause, from INFO read right after the
# refusal (tb_link_macos.c, tbk4_taken): another process's hold in the Linux link's sentence, naming the device; a lane an
# earlier process left parked there in a line of its own. Its runs that must fail: the refusal said without that look
# (RDMANY_TEST_TB_NO_OWNER_LOOK=1, the suite's build only), in the one line that names every cause, as the link said it
# before; the sentence is then missing at the cable's first ring pair (busy-holder) and at its second
# (busy-second-channel).
for c in busy-holder busy-second-channel; do
  run "a refusal said without INFO's look (RDMANY_TEST_TB_NO_OWNER_LOOK=1): $c must fail" \
    must_fail "says the plain sentence of a cable held by another process" env RDMANY_TEST_TB_NO_OWNER_LOOK=1 \
    "$OUT/test_kext_claim" "$c"
done

# A claim refused as not privileged or not permitted is said by what refused it (tb_link_macos.c, tbk4_refused): the
# trust ceiling only where it is the cause, otherwise the keep, the group, a leaked lane. Its run that must fail: the
# refusal said as before (RDMANY_TEST_TB_REFUSAL_AS_CEILING=1, the suite's build only), the extension's code and then,
# for NotPrivileged, the ceiling INFO gave, whatever refused; the group's refusal in ring mode, at the ceiling 2, is then
# said as the ceiling (claim-refused).
run "a refusal said as the trust ceiling whatever refused it (RDMANY_TEST_TB_REFUSAL_AS_CEILING=1): claim-refused must fail" \
  must_fail "says the group's refusal, not the trust ceiling" env RDMANY_TEST_TB_REFUSAL_AS_CEILING=1 \
  "$OUT/test_kext_claim" claim-refused

# An adopted lane answered with its previous owner's transmit frames pending (0.4.2 and older did; interface 4 never
# does, so no hardware run of 0.4.3 or later can show it) is refused before anything of it is mapped (tb_link_macos.c,
# tbk4_lane), with one line. Its run that must fail: the refusal switched off (RDMANY_TEST_TB_ADOPT_PENDING_OK=1, the
# suite's build only): the lane is taken, and the new owner's map of the transmit buffer shows the earlier owner's
# frames (adopted-pending).
run "an adopted lane with frames pending taken all the same (RDMANY_TEST_TB_ADOPT_PENDING_OK=1): adopted-pending must fail" \
  must_fail "no frame of an earlier owner in a transmit map the new owner holds" env RDMANY_TEST_TB_ADOPT_PENDING_OK=1 \
  "$OUT/test_kext_claim" adopted-pending

[ "$fail" = 0 ] && echo "kextcheck: ALL OK" || echo "kextcheck: FAILURES"
exit "$fail"
