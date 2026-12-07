# Environment variables

Generated at each export: every `RDMANY_*` variable a plain build reads, the system whose
binaries read it, and the files that read it. The public checks hold this page against the
strings of the plain binaries of each system (`tools/hooks/env_page.py`): a name a plain binary
holds is listed here, and a name listed here is held by one. Variables are read once, at the
first use. What each one does is said where it is read; the provider's user-facing ones are in
`docs/semantics.md`, and `docs/building.md` ("Running") shows the first ones to use. Test
switches exist only in a testing build and are listed in `tests/switches.md`.

| Variable | System | Read by |
|---|---|---|
| `RDMANY_ATOMIC` | both | `rdmany/engine/backend_link.c`, `rdmany/engine/verbs_front.c` |
| `RDMANY_BACKEND` | both | `integrations/libfabric/prov/rdmany/src/rdmany_mux.h`, `rdmany/engine/link_route.c`, `rdmany/engine/verbs_front.c` |
| `RDMANY_BOUNCE_LOG2` | both | `rdmany/engine/transport.c` |
| `RDMANY_BOUNCE_ROTATE` | both | `rdmany/engine/transport.c` |
| `RDMANY_BRIDGE_CHECK` | macos | `rdmany/sys/macos/rdmany_bridge_darwin.c` |
| `RDMANY_BUS_BASE` | both | `rdmany/engine/transport.c` |
| `RDMANY_CM` | both | `rdmany/cm/rcm.c` |
| `RDMANY_CM_DEBUG` | both | `rdmany/cm/rcm.c` |
| `RDMANY_CM_DESTROY_GRACE` | both | `rdmany/cm/rcm.c` |
| `RDMANY_CM_DEVICES` | both | `rdmany/cm/rcm.c` |
| `RDMANY_CM_LISTEN` | both | `rdmany/cm/rcm.c` |
| `RDMANY_CM_PEERS` | both | `rdmany/cm/rcm.c` |
| `RDMANY_CM_TIMEOUT_MS` | both | `rdmany/cm/rcm.c` |
| `RDMANY_CONNECT_TIMEOUT_MS` | both | `rdmany/engine/transport.c` |
| `RDMANY_DEBUG` | both | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c`, `rdmany/engine/backend_link.c`, `rdmany/engine/link_route.c`, `rdmany/engine/link_stripe.c`, `rdmany/engine/transport.c`, `rdmany/engine/verbs_front.c`, `rdmany/sys/macos/provider_macos.c`, `rdmany/verbs/provider.c` |
| `RDMANY_DESIGNATED` | both | `rdmany/engine/verbs_front.c`, `rdmany/sys/macos/rdmany_names.h` |
| `RDMANY_DEVICES` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c`, `rdmany/sys/macos/provider_macos.c` |
| `RDMANY_DEVICE_NAMES` | macos | `rdmany/sys/macos/provider_macos.c` |
| `RDMANY_DEVTEST_DLID0` | both | `tools/diag/rdmany_devtest.c` |
| `RDMANY_DIRECT` | both | `rdmany/engine/transport.c` |
| `RDMANY_EAGER` | both | `rdmany/engine/transport.c` |
| `RDMANY_EAGER_MAX_BYTES` | both | `rdmany/engine/transport.c` |
| `RDMANY_EAGER_PAIR_BYTES` | both | `rdmany/engine/transport.c` |
| `RDMANY_EVENT_TRACE` | both | `rdmany/verbs/provider.c` |
| `RDMANY_JOIN` | both | `integrations/libfabric/prov/rdmany/src/rdmany_verbs.c`, `rdmany/verbs/provider.c` |
| `RDMANY_JOIN_DEVICES` | both | `integrations/libfabric/prov/rdmany/src/rdmany_verbs.c`, `rdmany/verbs/provider.c` |
| `RDMANY_LANES` | both | `rdmany/engine/link_stripe.c`, `rdmany/sys/macos/provider_macos.c`, `rdmany/verbs/provider.c` |
| `RDMANY_LANES_AHEAD` | both | `rdmany/engine/link_stripe.c` |
| `RDMANY_LANES_GAP_MS` | both | `rdmany/engine/link_stripe.c` |
| `RDMANY_LANES_HOME` | both | `rdmany/engine/link_stripe.c` |
| `RDMANY_LANES_JOIN` | both | `rdmany/engine/link_stripe.c` |
| `RDMANY_LANES_POLL` | both | `rdmany/engine/link_stripe.c` |
| `RDMANY_LANES_SPLIT_MIN` | both | `rdmany/engine/link_stripe.c` |
| `RDMANY_LANES_SPREAD` | both | `rdmany/engine/link_stripe.c` |
| `RDMANY_LANES_STATS` | both | `phy/thunderbolt/macos/user/tb_link_macos.c`, `rdmany/engine/link_stripe.c` |
| `RDMANY_LANES_UNIT` | both | `rdmany/engine/link_stripe.c` |
| `RDMANY_LAZY_CREDITS` | both | `rdmany/engine/transport.c` |
| `RDMANY_LINK_EVENT_HOLD_MS` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_EVENT_US` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_HELPER_PIN` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_KEEPALIVE_DIRECT` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_KEEPALIVE_MS` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_KEEPALIVE_TIMEOUT_MS` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_ORDERED` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_PEER_WINDOW` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_R2` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_R2_FRAMES` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_R2_NOCHECK` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_R2_RETRIES` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_R2_RTO_MS` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_STALL_MS` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_WINDOW_LOG2` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LINK_ZC` | both | `rdmany/engine/backend_link.c`, `rdmany/sys/macos/provider_macos.c` |
| `RDMANY_LINK_ZC_MIN` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_LOCK_MEMORY` | both | `rdmany/verbs/provider.c` |
| `RDMANY_LOOPBACK` | both | `rdmany/engine/verbs_front.c` |
| `RDMANY_MAC_LINK` | macos | `rdmany/sys/macos/provider_macos.c` |
| `RDMANY_NODE` | both | `rdmany/cm/rcm.c`, `rdmany/engine/link_route.c`, `rdmany/verbs/provider.c` |
| `RDMANY_NODES` | both | `rdmany/engine/link_route.c` |
| `RDMANY_ON_LINK_LOSS` | both | `rdmany/verbs/provider.c` |
| `RDMANY_ON_PEER_CLOSE` | both | `rdmany/verbs/provider.c` |
| `RDMANY_OPEN_WAIT_US` | both | `rdmany/engine/transport.c` |
| `RDMANY_PEER_WAIT_MS` | both | `rdmany/engine/verbs_front.c` |
| `RDMANY_PERF_GAP_POLL` | both | `tools/diag/rdmany_perf.c` |
| `RDMANY_PERF_METAL` | both | `tools/diag/rdmany_perf.c` |
| `RDMANY_PERF_QOS` | macos | `tools/diag/rdmany_perf.c` |
| `RDMANY_PERF_QPT` | both | `tools/diag/rdmany_perf.c` |
| `RDMANY_PERF_SKEW` | both | `tools/diag/rdmany_perf.c` |
| `RDMANY_PERF_TOUCH` | both | `tools/diag/rdmany_perf.c` |
| `RDMANY_PERF_WAKE_POLL` | both | `tools/diag/rdmany_perf.c` |
| `RDMANY_PRIVILEGED_QKEY` | macos | `rdmany/sys/macos/provider_macos.c` |
| `RDMANY_PROF` | both | `rdmany/engine/transport.c`, `rdmany/engine/verbs_front.c` |
| `RDMANY_QOS` | both | `rdmany/engine/transport.c` |
| `RDMANY_QUIET` | both | `rdmany/engine/verbs_front.c` |
| `RDMANY_QUIET_CLOSE` | both | `rdmany/engine/verbs_front.c` |
| `RDMANY_RC` | both | `rdmany/verbs/provider.c`, `tools/diag/rdmany_devtest.c` |
| `RDMANY_RMA` | both | `rdmany/engine/backend_link.c`, `rdmany/engine/verbs_front.c` |
| `RDMANY_RMA_NAP_MS` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_RMA_NAP_US` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_RMA_PROGRESS` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_RMA_SPIN_US` | both | `rdmany/engine/backend_link.c` |
| `RDMANY_ROUTE_BEACON_MS` | both | `rdmany/engine/link_route.c` |
| `RDMANY_ROUTE_DEVICES` | both | `rdmany/verbs/provider.c` |
| `RDMANY_ROUTE_POOL` | both | `rdmany/engine/link_route.c` |
| `RDMANY_ROUTE_RELAY` | both | `rdmany/engine/link_route.c` |
| `RDMANY_ROUTE_WINDOW` | both | `rdmany/engine/link_route.c` |
| `RDMANY_SIM` | both | `integrations/libfabric/prov/rdmany/src/rdmany_mux.h`, `phy/sim/backend_sim.c`, `phy/sim/link_sim.c`, `phy/thunderbolt/linux/user/tb_link_linux.c`, `rdmany/engine/verbs_front.c`, `rdmany/sys/macos/provider_macos.c` |
| `RDMANY_SIM_CAPS` | both | `phy/sim/backend_sim.c` |
| `RDMANY_SIM_DAMAGE` | both | `phy/sim/link_sim.c` |
| `RDMANY_SIM_DROP` | both | `phy/sim/link_sim.c` |
| `RDMANY_SIM_DROP_FENCE` | both | `phy/sim/backend_sim.c` |
| `RDMANY_SIM_GROUP` | both | `phy/sim/backend_sim.c`, `phy/sim/link_sim.c`, `phy/thunderbolt/linux/user/tb_link_linux.c`, `rdmany/sys/macos/provider_macos.c` |
| `RDMANY_SIM_HWFC` | both | `phy/sim/link_sim.c` |
| `RDMANY_SIM_LAG` | both | `phy/sim/link_sim.c` |
| `RDMANY_SIM_MODEL` | both | `phy/sim/backend_sim.c` |
| `RDMANY_SIM_MUTE` | both | `phy/sim/link_sim.c` |
| `RDMANY_SIM_POSTED` | both | `phy/sim/link_sim.c` |
| `RDMANY_SIM_R2_COSTS` | both | `phy/sim/link_sim.c` |
| `RDMANY_SIM_RECORD` | both | `phy/sim/link_sim.c` |
| `RDMANY_SIM_REFUSE` | both | `phy/sim/link_sim.c` |
| `RDMANY_SIM_SEED` | both | `phy/sim/backend_sim.c` |
| `RDMANY_SIM_STALE` | both | `phy/sim/link_sim.c` |
| `RDMANY_SIM_WINDOW_LOG2` | both | `phy/sim/backend_sim.c` |
| `RDMANY_SIM_WIRE` | both | `phy/sim/backend_sim.c` |
| `RDMANY_SLOW_CHECK_BUSY` | both | `rdmany/engine/transport.c` |
| `RDMANY_SLOW_CHECK_MS` | both | `rdmany/engine/transport.c` |
| `RDMANY_SRQ` | both | `rdmany/engine/verbs_front.c`, `rdmany/verbs/provider.c` |
| `RDMANY_SRQ_CREDITS` | both | `rdmany/engine/verbs_front.c` |
| `RDMANY_TB_ADOPT_WAIT_MS` | both | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_CABLE_ID` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_DOORBELL` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_E2E` | both | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_EARLY` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_EARLY_CHECK` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_EMU` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_EMU_DAMAGE` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_EMU_DEAF` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_EMU_DROP` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_EMU_KEEPS_RX` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_EMU_KEEP_ONE` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_EMU_LANES_MAX` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_EMU_LATE` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_EMU_PEER_GONE` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_EMU_SEND_FIRST` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_EMU_VENDOR` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_HELPER_US` | both | `phy/thunderbolt/macos/user/tb_link_macos.c`, `rdmany/engine/backend_link.c`, `rdmany/verbs/provider.c` |
| `RDMANY_TB_HOP` | both | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_IDXCHECK` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_KEEP` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_KEEPAWAKE` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_KEEP_FRAME_US` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_KEEP_READ_US` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_KEEP_WARM_MBPS` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_KEEP_WRITE_US` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_MODE` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_PEER_HOP` | both | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_PORT` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_PROBE_LOADS` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_QFLAGS` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_QOS` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_REMAKE` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_RESTEER` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_RING` | both | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_RX_AFTER_TX` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_RX_DEPTH` | both | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_RX_LAZY` | both | `phy/thunderbolt/linux/user/tb_link_linux.c`, `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_SERVICE` | macos | `phy/thunderbolt/macos/user/tb_link_macos.c` |
| `RDMANY_TB_UUID_CASE` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_TB_UUID_ORDER` | linux | `phy/thunderbolt/linux/user/tb_link_linux.c` |
| `RDMANY_UD` | both | `rdmany/engine/backend_link.c`, `rdmany/verbs/provider.c` |
| `RDMANY_UD_WAIT_MS` | both | `rdmany/engine/verbs_front.c` |

151 variables.

## Notes on some variables

- `RDMANY_QUIET`: 1 silences the library's advisory lines, meaning lines printed when nothing failed (today the marginal-link line alone); it never silences a line that explains a failure (a lost peer, a refused far end, a policy stop).

## Test-only names that plain builds read

These names are meant for the tests, and plain builds of this release read them all the same
(`docs/semantics.md`, "Known limits of 0.2"). Setting one changes only the process that sets
it; do not set them.

- `RDMANY_TEST_DEVINFO_ROOT`
- `RDMANY_TEST_GLUE_EVENT_COUNT`
- `RDMANY_TEST_HDR_LAYOUT`
- `RDMANY_TEST_HDR_VERSION`
- `RDMANY_TEST_NO_OPEN_BRINGUP`
- `RDMANY_TEST_NO_PAGE_WAIT`
- `RDMANY_TEST_QPN_INDEX_BITS`
- `RDMANY_TEST_RMA_BYPASS`
- `RDMANY_TEST_RMA_SRC`
- `RDMANY_TEST_WEDGE_MS`
