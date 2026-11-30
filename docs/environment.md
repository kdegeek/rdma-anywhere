# Environment variables

Generated from the sources at each export: every `RDMANY_*` variable the code reads, with
the files that read it, and apart the files that only set it for a child or a scenario
(tests and tools). Variables are read once, at the first use. What each one does is said
where it is read; the provider's user-facing ones are in `docs/semantics.md`, and
`docs/building.md` ("Running") shows the first ones to use. Names and defaults may change
before 1.0, and no older name is read as a fallback.

| Variable | Read by | Set by |
|---|---|---|
| `RDMANY_BACKEND` | `rdmany/engine/link_route.c`, `rdmany/engine/verbs_front.c`, `tests/rdmany/verbs/scenarios.c` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_BOUNCE_LOG2` | `rdmany/engine/transport.c` |  |
| `RDMANY_BOUNCE_ROTATE` | `rdmany/engine/transport.c` |  |
| `RDMANY_BUS_BASE` | `rdmany/engine/transport.c` |  |
| `RDMANY_CONNECT_TIMEOUT_MS` | `rdmany/engine/transport.c` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_DEBUG` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c`, `rdmany/engine/backend_link.c`, `rdmany/engine/link_route.c`, `rdmany/engine/link_stripe.c`, `rdmany/engine/transport.c`, `rdmany/sys/macos/provider_macos.c`, `rdmany/verbs/provider.c` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_DESIGNATED` | `rdmany/engine/verbs_front.c`, `rdmany/sys/macos/provider_macos.c`, `tests/rdmany/sys/macos/test_objects.c` |  |
| `RDMANY_DEVICES` | `phy/thunderbolt/macos/user/tb_link_macos.c`, `rdmany/sys/macos/provider_macos.c` |  |
| `RDMANY_DEVTEST_DLID0` | `tools/diag/rdmany_devtest.c` |  |
| `RDMANY_DIRECT` | `rdmany/engine/transport.c` |  |
| `RDMANY_EAGER` | `rdmany/engine/transport.c` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_EAGER_MAX_BYTES` | `rdmany/engine/transport.c` |  |
| `RDMANY_JOIN` | `rdmany/verbs/provider.c` |  |
| `RDMANY_JOIN_DEVICES` | `rdmany/verbs/provider.c`, `tests/rdmany/verbs/test_join.c` |  |
| `RDMANY_LANES` | `rdmany/engine/link_stripe.c`, `rdmany/sys/macos/provider_macos.c`, `rdmany/verbs/provider.c`, `tests/rdmany/engine/test_verbs.c`, `tests/rdmany/verbs/scenarios.c` |  |
| `RDMANY_LANES_AHEAD` | `rdmany/engine/link_stripe.c` |  |
| `RDMANY_LANES_GAP_MS` | `rdmany/engine/link_stripe.c` |  |
| `RDMANY_LANES_HOME` | `rdmany/engine/link_stripe.c` |  |
| `RDMANY_LANES_JOIN` | `rdmany/engine/link_stripe.c` |  |
| `RDMANY_LANES_LEGACY` | `rdmany/engine/link_stripe.c`, `rdmany/sys/macos/provider_macos.c`, `tests/rdmany/engine/test_verbs.c` |  |
| `RDMANY_LANES_POLL` | `rdmany/engine/link_stripe.c` |  |
| `RDMANY_LANES_SPLIT_MIN` | `rdmany/engine/link_stripe.c` |  |
| `RDMANY_LANES_SPREAD` | `rdmany/engine/link_stripe.c` |  |
| `RDMANY_LANES_STATS` | `phy/thunderbolt/macos/user/tb_link_macos.c`, `rdmany/engine/link_stripe.c` |  |
| `RDMANY_LANES_UNIT` | `rdmany/engine/link_stripe.c` |  |
| `RDMANY_LAZY_CREDITS` | `rdmany/engine/transport.c` |  |
| `RDMANY_LINK_HELPER_PIN` | `rdmany/engine/backend_link.c` |  |
| `RDMANY_LINK_KEEPALIVE_DIRECT` | `rdmany/engine/backend_link.c` |  |
| `RDMANY_LINK_KEEPALIVE_MS` | `rdmany/engine/backend_link.c` |  |
| `RDMANY_LINK_KEEPALIVE_TIMEOUT_MS` | `rdmany/engine/backend_link.c`, `tests/rdmany/engine/test_verbs.c` |  |
| `RDMANY_LINK_PEER_WINDOW` | `rdmany/engine/backend_link.c` |  |
| `RDMANY_LINK_STALL_MS` | `rdmany/engine/backend_link.c` |  |
| `RDMANY_LINK_WINDOW_LOG2` | `rdmany/engine/backend_link.c` |  |
| `RDMANY_LINK_ZC` | `rdmany/engine/backend_link.c`, `rdmany/sys/macos/provider_macos.c` |  |
| `RDMANY_LINK_ZC_MIN` | `rdmany/engine/backend_link.c` |  |
| `RDMANY_LOCK_MEMORY` | `rdmany/verbs/provider.c` |  |
| `RDMANY_NODE` | `rdmany/engine/link_route.c`, `rdmany/verbs/provider.c`, `tests/rdmany/sys/macos/test_objects.c`, `tests/rdmany/verbs/scenarios.c` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_NODES` | `rdmany/engine/link_route.c` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_ON_LINK_LOSS` | `rdmany/verbs/provider.c` | `tests/rdmany/verbs/policy.c`, `tools/diag/rdmany_devtest.c` |
| `RDMANY_ON_PEER_CLOSE` | `rdmany/verbs/provider.c`, `tests/rdmany/engine/test_verbs.c` |  |
| `RDMANY_OPEN_WAIT_US` | `rdmany/engine/transport.c` |  |
| `RDMANY_PEER_WAIT_MS` | `rdmany/engine/verbs_front.c` | `tests/rdmany/engine/test_verbs.c`, `tools/diag/rdmany_devtest.c` |
| `RDMANY_PERF_GAP_POLL` | `tools/diag/rdmany_perf.c` |  |
| `RDMANY_PERF_METAL` | `tools/diag/rdmany_perf.c` |  |
| `RDMANY_PERF_QOS` | `tools/diag/rdmany_perf.c` |  |
| `RDMANY_PERF_QPT` | `tools/diag/rdmany_perf.c` |  |
| `RDMANY_PERF_SKEW` | `tools/diag/rdmany_perf.c` |  |
| `RDMANY_PERF_TOUCH` | `tools/diag/rdmany_perf.c` |  |
| `RDMANY_PERF_WAKE_POLL` | `tools/diag/rdmany_perf.c` |  |
| `RDMANY_PROF` | `rdmany/engine/transport.c`, `rdmany/engine/verbs_front.c` | `tests/rdmany/engine/test_races.c` |
| `RDMANY_QOS` | `rdmany/engine/transport.c` |  |
| `RDMANY_QUIET_CLOSE` | `rdmany/engine/verbs_front.c`, `tests/rdmany/engine/test_verbs.c` |  |
| `RDMANY_RC` | `rdmany/verbs/provider.c`, `tests/rdmany/sys/macos/test_objects.c`, `tools/diag/rdmany_devtest.c` |  |
| `RDMANY_ROUTE_BEACON_MS` | `rdmany/engine/link_route.c` |  |
| `RDMANY_ROUTE_DEVICES` | `rdmany/verbs/provider.c`, `tests/rdmany/sys/macos/test_objects.c`, `tests/rdmany/verbs/scenarios.c` |  |
| `RDMANY_ROUTE_POOL` | `rdmany/engine/link_route.c` |  |
| `RDMANY_ROUTE_RELAY` | `rdmany/engine/link_route.c` |  |
| `RDMANY_ROUTE_WINDOW` | `rdmany/engine/link_route.c` |  |
| `RDMANY_SIM` | `phy/sim/backend_sim.c`, `phy/sim/link_sim.c`, `phy/thunderbolt/linux/user/tb_link_linux.c`, `rdmany/engine/verbs_front.c`, `rdmany/sys/macos/provider_macos.c`, `tests/rdmany/sys/macos/test_objects.c`, `tests/rdmany/verbs/scenarios.c` | `tests/rdmany/engine/test_races.c`, `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_SIM_CAPS` | `phy/sim/backend_sim.c` |  |
| `RDMANY_SIM_DROP_FENCE` | `phy/sim/backend_sim.c` |  |
| `RDMANY_SIM_GROUP` | `phy/sim/backend_sim.c`, `phy/sim/link_sim.c`, `phy/thunderbolt/linux/user/tb_link_linux.c`, `rdmany/sys/macos/provider_macos.c`, `tests/rdmany/engine/test_verbs.c`, `tests/rdmany/sys/macos/test_objects.c`, `tests/rdmany/verbs/scenarios.c` |  |
| `RDMANY_SIM_HWFC` | `phy/sim/link_sim.c` |  |
| `RDMANY_SIM_LAG` | `phy/sim/link_sim.c` |  |
| `RDMANY_SIM_MODEL` | `phy/sim/backend_sim.c`, `tests/rdmany/engine/test_verbs.c` |  |
| `RDMANY_SIM_MUTE` | `phy/sim/link_sim.c` |  |
| `RDMANY_SIM_POSTED` | `phy/sim/link_sim.c` |  |
| `RDMANY_SIM_REFUSE` | `phy/sim/link_sim.c` |  |
| `RDMANY_SIM_SEED` | `phy/sim/backend_sim.c` |  |
| `RDMANY_SIM_WINDOW_LOG2` | `phy/sim/backend_sim.c` |  |
| `RDMANY_SIM_WIRE` | `phy/sim/backend_sim.c` |  |
| `RDMANY_SLOW_CHECK_BUSY` | `rdmany/engine/transport.c` |  |
| `RDMANY_SLOW_CHECK_MS` | `rdmany/engine/transport.c` |  |
| `RDMANY_TB_ADOPT_WAIT_MS` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_CABLE_ID` | `phy/thunderbolt/linux/user/tb_link_linux.c` |  |
| `RDMANY_TB_DOORBELL` | `phy/thunderbolt/linux/user/tb_link_linux.c` |  |
| `RDMANY_TB_E2E` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_EARLY` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_EARLY_CHECK` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_EMU` | `phy/thunderbolt/linux/user/tb_link_linux.c` |  |
| `RDMANY_TB_EMU_KEEPS_RX` | `phy/thunderbolt/linux/user/tb_link_linux.c` |  |
| `RDMANY_TB_EMU_KEEP_ONE` | `phy/thunderbolt/linux/user/tb_link_linux.c` |  |
| `RDMANY_TB_EMU_PEER_GONE` | `phy/thunderbolt/linux/user/tb_link_linux.c` |  |
| `RDMANY_TB_EMU_SEND_FIRST` | `phy/thunderbolt/linux/user/tb_link_linux.c` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TB_EMU_VENDOR` | `phy/thunderbolt/linux/user/tb_link_linux.c` |  |
| `RDMANY_TB_HELPER_US` | `phy/thunderbolt/macos/user/tb_link_macos.c`, `rdmany/engine/backend_link.c`, `rdmany/verbs/provider.c`, `tests/rdmany/sys/macos/test_objects.c` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TB_HOP` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_IDXCHECK` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_KEEP` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_KEEPAWAKE` | `phy/thunderbolt/linux/user/tb_link_linux.c` |  |
| `RDMANY_TB_KEEP_FRAME_US` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_KEEP_READ_US` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_KEEP_WARM_MBPS` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_KEEP_WRITE_US` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_MODE` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_OLD` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_PEER_HOP` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_PORT` | `phy/thunderbolt/linux/user/tb_link_linux.c` |  |
| `RDMANY_TB_PROBE_LOADS` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_QFLAGS` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_QOS` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_REMAKE` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_RESTEER` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_RING` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_RX_AFTER_TX` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_RX_DEPTH` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TB_RX_LAZY` | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_SERVICE` | `phy/thunderbolt/macos/user/tb_link_macos.c` |  |
| `RDMANY_TB_UUID_CASE` | `phy/thunderbolt/linux/user/tb_link_linux.c` |  |
| `RDMANY_TB_UUID_ORDER` | `phy/thunderbolt/linux/user/tb_link_linux.c` |  |
| `RDMANY_TEST_BACKEND` | `tests/rdmany/engine/test_verbs.c`, `tests/rdmany/verbs/scenarios.c` |  |
| `RDMANY_TEST_DIR` | `tests/rdmany/engine/test_races.c`, `tests/rdmany/engine/test_verbs.c` |  |
| `RDMANY_TEST_GLUE_EVENT_COUNT` | `rdmany/verbs/provider.c` | `tools/diag/rdmany_devtest.c` |
| `RDMANY_TEST_HDR_LAYOUT` | `rdmany/engine/transport.c` |  |
| `RDMANY_TEST_HDR_VERSION` | `rdmany/engine/transport.c` |  |
| `RDMANY_TEST_NO_OPEN_BRINGUP` | `rdmany/engine/transport.c` | `tests/rdmany/engine/test_verbs.c` |
| `RDMANY_TEST_NO_TAKEN` | `rdmany/engine/transport.c`, `tests/rdmany/verbs/scenarios.c` | `tools/diag/rdmany_devtest.c` |
| `RDMANY_TEST_ON_LINK_LOSS` | `tests/rdmany/engine/test_verbs.c` |  |
| `RDMANY_TEST_TIMER_SLACK_NS` | `tests/rdmany/engine/test_verbs.c` |  |
| `RDMANY_TEST_WIN_ANYWHERE` | `rdmany/engine/backend_link.c` |  |
| `RDMANY_TEST_WIN_KEEP_PEER` | `rdmany/engine/backend_link.c` |  |

121 variables.
