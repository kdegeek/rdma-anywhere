# Test switches

Generated at each export. These names exist only in a testing build (`RDMANY_TESTING`, the
tests' own copies of the library): a plain build reads none of them, and the public checks
refuse a plain binary that holds one. Then the settings that only the tests read.

| Switch | Read by |
|---|---|
| `RDMANY_FAULT_SEED` | `rdmany/include/rdmany/link_fault.h` |
| `RDMANY_TB_EAGER_CLAIM` | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_EMU_KEEP_ONE` | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_LINK_DAMAGE` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_LINK_DROP` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TEST_AR_SAME_QPN` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_BACKEND` | `tests/rdmany/engine/test_verbs.c`, `tests/rdmany/verbs/scenarios.c` |
| `RDMANY_TEST_BUSY_LANES` | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TEST_BUSY_OLD` | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TEST_CAUSE_FROM_CHAN` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_CLOSED_FULL_END` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_CLOSED_IN_PAYLOAD` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_CLOSED_NO_RECHECK` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_CLOSED_PAUSE_MS` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_CLOSED_TRIGGER_OFF` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_CLOSE_KEEPS_QPS` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_CM_KEY_ANY_UUID` | `rdmany/cm/rcm_sys_rdmacore.c` |
| `RDMANY_TEST_CM_NO_DEVICES_LINE` | `rdmany/cm/rcm.c` |
| `RDMANY_TEST_COMMIT_AT_POST` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_CONSUME_NAP_MS` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_DEVINFO_ROOT` | `tools/diag/rdmany_devinfo.c` |
| `RDMANY_TEST_DIR` | `tests/phy/uc/test_uclink.c`, `tests/rdmany/engine/test_cm_closegrace.c`, `tests/rdmany/engine/test_cm_races.c`, `tests/rdmany/engine/test_races.c`, `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_E2E_HOPS` | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TEST_END_KEEPS_COUNT` | `rdmany/verbs/provider.c` |
| `RDMANY_TEST_EVCOMMIT_PEER_NAP_MS` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_EXIT_ANY_PID` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_EXIT_LOCK_UNBOUNDED` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_FAIL_LINE_PIECES` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_FUZZ_S` | `tests/rdmany/engine/test_cm_fuzz.c` |
| `RDMANY_TEST_FUZZ_SEED` | `tests/rdmany/engine/test_cm_fuzz.c` |
| `RDMANY_TEST_GID0_HOST` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_GLUE_EVENT_COUNT` | `rdmany/verbs/provider.c` |
| `RDMANY_TEST_HDR_LAYOUT` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_HDR_VERSION` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_HELD_TAKEN_FAILS` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_IMM_FORGE` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_INLINE_NOMEM_AT` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_KEEP_FREED` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_LBO_SAME_QPN` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_LOOK_NAP_MS` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_LP_HOLD_MS` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_LP_MARK` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_LP_PTRACER` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_LP_READ_EVENTS` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_MANY_QPS` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_MARGINAL_ANY` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_MARGINAL_NO_FLOOR` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_MAX_RD` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_NO_ARM_WAKE` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_NO_OPEN_BRINGUP` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_NO_OP_DST_GUARD` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_NO_PAGE_WAIT` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_NO_SETTLE_PASS` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_ON_LINK_LOSS` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_PASS_OTHER_LINKS` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_PASS_WAITS` | `rdmany/verbs/provider.c` |
| `RDMANY_TEST_PERF_NO_NSIZES_CLAMP` | `tools/diag/rdmany_perf.c` |
| `RDMANY_TEST_PLACE_ANY_SESSION` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_QPN_INDEX_BITS` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_QP_CAUSE_NONE` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_QRDMANY_PARTIAL` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_R2_GREEDY_FILL_MS` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_R2_TRIES_RESTART` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_RECV_UNHEARD_WAITS` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_RMA_BYPASS` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_RMA_CUT_AT` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_RMA_DATA_AFTER_FAIL` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_RMA_DELAY_READS_MS` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_RMA_DROP_ANSWERS` | `rdmany/engine/backend_link.c`, `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_RMA_END_WAITS` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_RMA_POST_SILENT` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_RMA_SEGKEY` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_RMA_SERVE_UNBOUNDED` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_RMA_SRC` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_RSEQ_START` | `rdmany/engine/backend_link.c`, `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_SEND_NAP_MS` | `rdmany/engine/transport.c` |
| `RDMANY_TEST_SETTLE_NO_FORGET` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_SILENCE_KEEPS_PEER` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_SRL_DAMAGE` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_SRL_SESSIONS` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_SRQ_FLUSH_ON_CLOSE` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_SRQ_NO_LIMIT` | `rdmany/engine/verbs_front.c` |
| `RDMANY_TEST_STALE_OP_DST` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_TBS_LETGO_CLOSE` | `rdmany/engine/link_stripe.c` |
| `RDMANY_TEST_TBS_NO_REPORT_AGAIN` | `rdmany/engine/link_stripe.c` |
| `RDMANY_TEST_TBS_ONE_HELLO` | `rdmany/engine/link_stripe.c` |
| `RDMANY_TEST_TBS_PROBE_MS` | `rdmany/engine/link_stripe.c` |
| `RDMANY_TEST_TBS_REPORT_R1` | `rdmany/engine/link_stripe.c` |
| `RDMANY_TEST_TB_ADMIN` | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TEST_TB_ADOPT_PENDING_OK` | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TEST_TB_BLIND` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_TB_CLOSE_MS` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_TB_EMU_RC` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_TB_HELLO_FAST` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_TB_HELLO_NO_REARM` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_TB_MUTE` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_TB_NO_OWNER_LOOK` | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TEST_TB_REFUSAL_AS_CEILING` | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TEST_TIMER_SLACK_NS` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_UD_ANYWAY` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_WEDGE_MS` | `rdmany/engine/link_stripe.c` |
| `RDMANY_TEST_WIN_ANYWHERE` | `rdmany/engine/backend_link.c` |
| `RDMANY_TEST_WIN_KEEP_PEER` | `rdmany/engine/backend_link.c` |

## Read by the tests only

| Setting | Read by |
|---|---|
| `RDMANY_JOB_KEY` | `tests/phy/uc/test_uclink.c` |
| `RDMANY_SCEN_CABLE_DEVS` | `tests/rdmany/verbs/scenarios.c` |
| `RDMANY_UCSIM_LID` | `tests/phy/uc/test_uclink.c` |
| `RDMANY_UC_MEET` | `tests/phy/uc/test_uclink.c` |
| `RDMANY_UC_MEET_KEY` | `tests/phy/uc/test_uclink.c` |
| `RDMANY_UC_MEET_PORT` | `tests/phy/uc/test_uclink.c` |
| `RDMANY_UC_PEND_MS` | `tests/phy/uc/test_uclink.c` |
