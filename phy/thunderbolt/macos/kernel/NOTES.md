<!-- SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB -->
# rdmany_tb for macOS: notes for the author of the IOKit shell

The extension is `rdmany_tb.kext` 0.2.0, bundle `ai.maurienne.rdma-anywhere.tb`, interface 4
(`rdmany_tb-macos-abi.h`; the library builds against its copy `phy/thunderbolt/macos/user/rdmany_tb-macos-abi.h`, which
must be byte for byte the same: `make check` (abicheck) and `build.sh` stop when they differ). This directory holds what is written before the shell: the interface header,
the kernel-mediated rules (`kmed.h`, `kmed.c`), the Mac kernel's shim for the Linux link core
(`kshim.h`, `kshim.c`, `compat/linux/types.h`, `core_build.c`) and the user-level tests (`tests/phy/thunderbolt/macos/`,
`make check`). Ring mode is the Linux link core (`linkcore.c`) compiled in place with a Mac back end; the
shell supplies that back end, the environment functions and the user client.

## 1. Build

Files compiled into the extension, all from this directory except the core:

| File | How |
|---|---|
| `core_build.c` | C, `-DRTBM_CORE_C='"<tree>/rdmany/linkcore/linkcore.c"'` |
| `kshim.c`, `kmed.c` | C |
| the shell (C++) | includes `kshim.h` first, then `extern "C" { #include "linkcore.h" }`, then `kmed.h` |

- Define `KERNEL`, never `__KERNEL__` (with it, `linkcore.h` would take Linux's headers).
- Include path, in this order: this directory, `compat/`, `rdmany/linkcore/` (for the
  shell's `linkcore.h`), `rdmany/sys/linux/uapi/`. The user-level model's directory
  (`tests/rdmany/linkcore/`) is never on it.
- Files of the Linux side the extension's build needs, by path (to plan a common place for them):
  `rdmany/linkcore/linkcore.c`, `rdmany/linkcore/linkcore.h`,
  `rdmany/sys/linux/uapi/rdmany-abi.h`. The tests also compile, in place,
  `tests/rdmany/linkcore/kshim.h` (still GPL-2.0-only; `test_mac_ring` needs it, the extension does not).
- `linkcore.h` compiles without `__KERNEL__`: its two Linux-only groups (the janitor's work item in
  `struct lcore_pos`; `mmap`, `regs_pfn`, `dma_dev` in `struct lcore_hw_ops`) are inside `#ifdef __KERNEL__`
  and drop out. Nothing blocks.
- The link core is shared (`rdmany/linkcore/`), with the kernel interface header
  and the core's model (`tests/rdmany/linkcore/`) of the same tree: one core for both systems, nothing of the Linux
  side changed for the Mac. Its `u64` prints with `%llu`: the Mac shim's `u64` is `unsigned long long` (what `uint64_t` is on a
  Mac), so `make shimcheck` on Linux checks those formats too.
- What the core then takes from the Mac kernel (the undefined symbols of `core_build.o` built against
  `tests/phy/thunderbolt/macos/kstub/`): `IOMallocZero`, `IOFree`, `IOLog`, `snprintf`, `memset`,
  `memcmp` (and `memcpy`, inlined there); `kshim.c` takes `IOLockAlloc`, `IOLockFree`, `IOLockLock`,
  `IOLockUnlock`, `IOLockSleep`, `IOLockWakeup`. The rest is the shell's: the eight `rdmanyk_env_*`
  functions, the three inert reset functions and the eight variables of section 4.
- Call `rtbm_kshim_init()` in the module's start routine, before any service starts, and
  `rtbm_kshim_fini()` in its stop routine.
- What `kshim.h` maps, and why each has the same meaning as on Linux:

| Linux | Mac | Same meaning because |
|---|---|---|
| `struct mutex`, `mutex_init/lock/unlock` | a held word per mutex, all protected by one `IOLock` of the module; a waiter sleeps on the mutex's address (`IOLockSleep` / `IOLockWakeup`) | sleeps, not recursive, released by its holder, never in interrupt context. The Mac's own mutexes are opaque and must be allocated, and the core frees lanes with `kfree` without destroying their locks: an allocated lock would leak at every lane. No priority lent to the holder, no spinning first |
| `spinlock_t`, `spin_lock_irqsave/irqrestore` | the same held word as `struct mutex` (kshim.h); `flags` carries nothing | nothing in this extension runs in interrupt context, so no interrupt handler takes it; distinct locks nest as on Linux (the back end takes its own inside the bell). It may sleep: nothing under it may assume interrupts are masked or that it never blocks |
| `kzalloc(n, GFP_KERNEL)`, `kfree(p)` | `IOMallocZero(n + 16)` with the size and a magic word in a 16-byte header; `IOFree(p - 16, size)` | `kfree` is given no size and `IOFree` needs it. A block not 16-byte aligned is refused (IOMalloc promises no alignment) |
| `READ_ONCE`, `WRITE_ONCE` | volatile accesses | as Linux's generic ones |
| `wmb()` | `dsb st` (arm64) | the instruction Linux's arm64 `wmb()` is: descriptors reach memory before the index store reaches the device |
| `pr_info`, `pr_warn` | `IOLog` | the core never logs under the bell |
| lists, `container_of`, `min` | own implementations; `IOLib.h`'s deprecated `min` is undefined first | |
| `<linux/types.h>` | `compat/linux/types.h` | `__u8`..`__u64`, `__aligned_u64` |
| error numbers | `<sys/errno.h>` | the core uses the names only; the shell maps them to IOReturn |

## 2. Error numbers and kmed results to IOReturn

| core (negative errno) | kmed | IOReturn |
|---|---|---|
| 0 | `KMED_OK` | `kIOReturnSuccess` |
| `EAGAIN` | `KMED_AGAIN` | `kIOReturnBusy` (try again) |
| `EBUSY` | `KMED_BUSY` | `kIOReturnExclusiveAccess` |
| `ENOTCONN` | `KMED_NOTCONN` | `kIOReturnNotResponding` |
| `ESHUTDOWN` | `KMED_OFFLINE` | `kIOReturnOffline` |
| | `KMED_NOTREADY` | `kIOReturnNotReady` |
| `ENETDOWN` | `KMED_GONE` | `kIOReturnNotAttached` |
| `EPERM` | `KMED_PERM`, `KMED_LEAKED` | `kIOReturnNotPermitted` |
| | `KMED_PRIV` | `kIOReturnNotPrivileged` |
| `EINVAL` | `KMED_BAD` | `kIOReturnBadArgument` |
| `ENOENT` | `KMED_NOTFOUND` | `kIOReturnNotFound` |
| `ENOSPC` | `KMED_NOSPACE` | `kIOReturnNoSpace` |
| `ENOMEM` | | `kIOReturnNoMemory` |
| `EOPNOTSUPP` | `KMED_UNSUPPORTED` | `kIOReturnUnsupported` |

## 3. Each call, what the shell does

One service object per cable and channel holds one `struct kmed_lane` (kernel-mediated), one
`struct lcore_pos` with at most one lane (ring mode), one interface-4 status page, its work loop and gate.
A claim of one mode answers `kIOReturnExclusiveAccess` while the other mode holds anything
(`kmed_idle()` false, or `pos->lanes` not empty). A claim with `RTBM_CLAIM_EAGER` (EAGER below) is the eager claim:
it grants at once, with no quiet stage (no R1: sends and, in ring mode, the writable maps as soon as the rings run;
ring mode needs the trust ceiling 2), and its lane is torn down at close whatever is pending, so it is never kept;
it serves as the B side of an A/B run against the quiet stage.

**Locks.** Kernel-mediated: every `kmed_*` call under the service's command gate (the completions run
there too). Ring mode: the core's own locks serialise it; the shell holds, around its calls for a lane, a
lock of its own per client (`linkcore.h`: the front end serialises its calls for a lane), and one service-wide
lock around a ring-mode claim (`fClaimLock`: between a remake's look at a parked lane and its teardown no
other claim adopts that lane), never the gate, and never a lock that `lcore_env_lane_zap` or the janitor would
take. Never call `lcore_*` from the work loop's
thread holding the gate while a hardware function might need it. Under the bell (a lock of the shim that may
sleep) the core calls only the back end's `idx_read`, `idx_write` and `slot_addr`; the back end takes its
own `rtbm_hw.lock` inside it. No lock is ever held across a call into the family except the core's
position and lane locks (lane allocation, rings started and stopped) and the service's gate (kernel-mediated
set-up, submits, completions): `willTerminate` and the sleep notice take neither.

| Call | Kernel-mediated (gate held unless said) | Ring mode |
|---|---|---|
| open | nothing is claimed | the same |
| INFO 0 | `kmed_info()`, plus the values read at start from the retained port objects | the lane's fields read under the position's, the lane's and the bell's locks as `lcore_info` reads them, with no register access: the transmit pending count from descriptor memory while the kernel writes the descriptors, from what the back end saw at its last load or store of the index word once the process does (`lcore_info` itself, which loads the index word, only in the owner's CHECK). For an owner holding DESC that count is approximate: with BELL it rises at each store and falls only at a load (CHECK, orphan accounting, the release), so it may stay above the true count; the library does not act on it (its adoption wait runs once the lane is parked, where the descriptor walk answers, and its hand-over uses CHECK). A parked lane kept between processes shows `RTBM_CLAIM_KEEP` in `claim_flags`. `RTBM_INFO_PATHS_FIRST` when the claim fell back to activating the paths before the receive ring had its descriptors: ring mode when a queue refused to start before the paths, or started with control words that did not say valid (or lacked the flow control asked); kernel-mediated mode (`kmed_info` from kmed's `paths_first`) when the family refused a queue's start (any code) or a receive submit (any code but no memory, no resources, a bad argument) before the paths, or gave a receive command back before them (section 6, the window it reopens). `RTBM_INFO_RX_SHORT` (kernel-mediated, kmed's `rx_short`) when the claim ended with receive commands out of rotation. `RTBM_INFO_UNTESTED_SYSTEM` (both modes, any state: `fUntested`, section 6) when the running system is not in `rtbm_tried_on`. Both modes: between a loss or a sleep notice and the lanes being told, a lane reads LOST |
| CLAIM 18 | `rtbm_group_check()`, after `rtbm_claim_check` below, when the personality sets `rdmany_tb Group` (section 3, "Who may open, claim and keep"); `rtbm_claim_check(rq, ceiling, max_hop, admin)` (`RTBM_CLAIM_KEEP` from a client that is not an administrator, NotPrivileged; queue flags and command modes other than an ordinary lane's, transmit flags 4, receive flags 0, transmit modes 2 and 2, receive modes unset, need the ceiling 2); `kmed_claim()` (KEEP with EAGER refused; a parked lane of the same geometry is adopted only once `tx_out` is 0, "try again" (Busy) before, logged once per park; REMAKE never adopts: a drained parked lane is torn down first, one with transmit frames out answers ExclusiveAccess). Offline between a sleep notice and its wake. FRESH (the order of section 6): make queues, buffers, commands, allocate paths (exact hop, or first free from `geom.hop_start`), `kmed_set_hops()`; `OP_ACT_BEGIN` (sets `fBusy`); gated `OP_K_POST_EARLY` (`postEarlyL`: the probe on, start the receive queue then the transmit queue, `kmed_rx_posting(k, n)`, then while `kmed_rx_next(k, &slot)` names a command never posted, all but the last before the paths: `kmed_rx_posted(k, 1)`, submit it through `rxSubmitL`, `kmed_rx_unposted(k)` if refused; then `kmed_rx_early_back()`, and last `kmed_paths_on()`, from which a completion may be a frame); outside the gate activate the receive path, then the transmit path; gated `OP_START_RINGS` (`startRingsL`: the commands left, the last one or, after the fallback, every one not yet with the family; `kmed_rings_started()` (QUIET, or HEARD when a clean frame came in during the posting); then the commands held during the posting go back from the claim's thread (`kmed_rx_tail`, oldest first; a refusal there is counted as a repost error and leaves that command out, the claim stands; nothing more is submitted once a sleep notice or termination came, the claim still stands and the lane ends at the wake or the stop); `kmed_claim_end()` (commands out of rotation: one log line, `RTBM_INFO_RX_SHORT`); the probe off and its counts to the page). The fallback: a queue's start refused while no path is active (any code), or a submit refused then with any code but no memory, no resources or a bad argument (`rtbm_submit_curable`, section 6): `kmed_paths_first()` (start) or `kmed_rx_refused(k, slot)` (submit: the command handed out again after the paths, `log_from_start` cleared); or a command given back before the paths (`kmed_rx_early_back()`: held by kmed, posted again after SETUP): `kmed_paths_first()`; logged once with the family's code or the counts, then as above (the posting with the paths up). A submit refused before the paths for no memory, no resources or a bad argument, and any refusal with the paths up, fails the claim; the posting loops stop, failing the claim, between a sleep notice and its wake and once termination began. Any failure, `OP_START_RINGS`'s included: `OP_ACT_FAIL` (`fBusy` and the probe off; it runs whatever the service's state), `kmed_setup_failed()` then the teardown. ADOPTED: `kmed_adopt_clear()` (below, "A lane that changes hands"), then answer. TEARDOWN_FIRST: take and run the teardown, `kmed_teardown_done()`, claim again | `rtbm_claim_check()`; one ring-mode claim at a time (`fClaimLock`); the core answers `-EAGAIN` (Busy) for a parked lane of the same geometry while transmit descriptors of its previous owner are pending, and clears the lane at the adoption (below, "A lane that changes hands"); exact hop: `lcore_claim(pos, rq, client, fresh = EAGER or REMAKE flag, &ln, &adopted)` (the core's "never adopt": a drained lane nobody owns on the wire hops asked is taken down first, one with frames pending refuses); first free from N: the same for N, N+1, ... while it answers `-EBUSY` (`tests/phy/thunderbolt/macos/test_mac_ring.c`, `shell_claim_first_free`). Fresh: with the EAGER flag `lcore_unlock_early(ln, DESC|REGS)`; `lcore_start(ln)` (the queues start, no path yet; the back end's fallback activates the paths here, section 5); without EAGER, a ring whose software index is not the core's `krx.head` after the start (`ln->rx_sw_start`; the kernel's posting begins at `krx.head`, 0) is refused with a log line naming both indexes (IOError, which the library does not repeat); the receive descriptors but the last: without EAGER `postRx()` of receive slots 0 .. ring-3, with EAGER `rtbm_hw_rx_fill()` of ring-2 descriptors from `ln->rx_sw_start`, each at its own slot, then `lcore_kick` (the core's R4 wants the index the process writes to have moved, and that process can post nothing before the claim returns); `lcore_paths(ln)` (the back end's `paths_on` programs the router now); then the last descriptor (slot ring-2, or the EAGER fill's last and its kick), so that the credit grant its post makes (end-to-end flow control) leaves on an active path. The answer: with EAGER the fill's indexes (the library takes them as they are: `tbk4_ring_old`); otherwise `rx_head` after the last post and `rx_tail` at the ring's first descriptor, where the kernel's posting began: every frame that came in since the paths, which the claim's own posts reap and move the kernel's `krx.tail` past, is the owner's to read, those between the paths and the last post (that post may hear them: the claim then answers HEARD, section 6) and, after the fallback, those that landed during the posting itself (logged with their count); the kernel's tail then leads the owner's by them, which nothing relies on: the owner gives them back through POST at `krx.head` (`t_claim_peer_sending`, all three orders). The claim's log line says quiet or heard. `-EAGAIN` after the lane was made (R4 refusing the paths, never met in the shell's order) fails the claim with IOError, which the library does not repeat (it repeats Busy every 2 ms for 5 s, making and freeing a lane each time), and releases the lane. REMAKE still busy (a parked lane on other wire hops holds the ring pair): the shell reads that lane's pending count from the register-free snapshot and, if it is 0 and nobody owns the lane, `lcore_teardown_parked(pos, its hops)`, then claims again. After a claim, `pos->keep_paths` = the KEEP flag (one lane per position); then the loss and sleep flags are looked at again and, if either is set, the LOST and `regs_revoked` words and `fRegsGone` are written again. A failure after the claim: `keep_paths` cleared, `lcore_release(ln)`. Answer from the register-free snapshot (as INFO). The geometry passed: `tx_bytes` `RTBM_TX_BYTES`, `rx_bytes` `RTBM_RX_BYTES`, `chunk_bytes` `RTBM_CHUNK_BYTES`, `e2e`, `ring_size`, both hops (never 0: the core reads 0 as hop 10) |
| SEND 5 | `rtbm_send_frames()`; Offline between a sleep notice and its wake, NotAttached once termination began; `kmed_send(k, frames)`; a slot whose earlier frame has not completed answers Busy; per frame submitted `kmed_tx_submitted(k, 1)` | Unsupported |
| ECHO 6 | in: enable, frames per message; every frame logged for the owner is sent back from its receive slot by the slot's echo command; an echo is sent only when `kmed_rx_done()` said LOG and `kmed_send(k, 1)` allows it | Unsupported |
| completions (work loop) | transmit: `kmed_tx_done()`, wake a teardown waiting when `kmed_drained()`. Receive: `kmed_rx_done(k, how, slot)` with how ABORTED for the aborted status, CLEAN for success (and no damage mark, if the family gives one), BAD otherwise (between a sleep notice and its wake, and once termination began, every receive completion is taken as aborted: nothing is posted again); LOG: log and post again; SINK: post again unlogged; LOG_HOLD (only inside the claim's posting): log, no echo, no submit (kmed holds the command; the claim posts it again once SETUP is over); HOLD (only inside the claim's posting: a command given back with no frame, before the paths whatever its status, or aborted): no log, no submit, counted in `rx_aborted` or `rx_errors`, held and posted again after SETUP; DROP: neither. A repost is counted before its submit (`kmed_rx_posted(k, 1)`) and taken back if refused (`kmed_rx_unposted(k)`): the family may run completions inside the submit. The probe (section 6): `rxDone` counts every completion in the service object (`fProbeAll`) and looks further (`probeRx`) only while a claim's posting burst runs (`fProbeOn`); every receive submit goes through `rxSubmitL`, which marks its thread and nesting only then; no probe store to the page in a completion; the page's `log_from_start` follows kmed's after every completion (kmed clears it at any completion that is not clean); a change of kmed's state (`gen`, QUIET to HEARD) arms a janitor pass, which publishes the registry outside the gate | none (the queues are driven from outside) |
| MAP 19 / UNMAP 20 | `rtbm_map_check(type, mode, state, unlock, &ro, &uncached)`; `createMappingInTask(task, 0, kIOMapAnywhere | kIOMapUnique | cache mode | read-only)` in the caller's task, which must be the owner's; keep the map, one per type; the descriptor memory from the family's `copyDescriptorMemory` (gated) | the same; descriptor rings and register pages from the objects the back end took from `copyDescriptorMemory` and `copyDeviceMemory` at `rings_start` (`kIOMapUnique` gives each mapping a private object); refused once the link went, between a sleep notice and its wake, and once the back end's flag is set |
| POST 21 | Unsupported | Offline between a sleep notice and its wake; `lcore_post(ln, ring, count, entries)`; the lane's state after the call in the optional scalar output (`struct rtbm_post_entry` has the layout of `struct rdmany_tb_post_entry`) |
| UNLOCK 22 | ROUTER only: an administrator, and `rtbm_unlock_check()` (the personality's switch) | the same for ROUTER; DESC and REGS: `rtbm_unlock_check()`, then `lcore_unlock(ln, bit)` unless the level is held already (an eager claim holds both from the claim: Success without asking the core); DESC's answer carries the buffers' device addresses |
| BELL 23 | Unsupported | `lcore_kick(ln, ring, index)`; NotPermitted once REGS is held (the process stores the index words itself) |
| MEM_REG 11 | Unsupported | `rtbm_reg_check(count, total, len, limit_mb)`; the caller's memory wired (`prepare`) and mapped for the controller through the transmit or the receive ring's mapper as one range (NoSpace when it does not come out as one) |
| MEM_UNREG 12 | | the id is freed at once; `lcore_orphan_add(ln, &reg->orphan)`: true, release the wiring in `orphan->release()` (called with the lane's lock, maybe the position's: it must take neither, nor call the core); false, release it now, unless the back end's flag is set (the core's count was then made without register access): kept until the lane has stopped |
| TEARDOWN 24 | administrator check; Offline between a sleep notice and its wake (tested inside the gate); `kmed_admin_teardown()`; OK: take, run, done | administrator check; find the unowned lane's hops under `pos->lock`; `lcore_teardown_parked(pos, hop_out, hop_in)` |
| REVOKE_REGS 25 | Unsupported | status page `link_alive = 0`, `regs_revoked = 1`; unmap the owner's register-page maps; from then on POST, BELL and UNLOCK answer Offline for that owner |
| CHECK 26 | `kmed_info()`. Both modes: Offline at once, nothing read, between a sleep notice and its wake and once termination began (the lane is LOST then, as INFO says) | `lcore_heard(ln)`, `lcore_info(ln)` (the one INFO-like reading that loads the index word: the owner's call), and the back end's raw loads of both index words under `ln->bell` (only while the link is up) |
| KEEP 27 | the owner; in 0 or 1; 1 only from an administrator (`rtbm_keep_check`, NotPrivileged otherwise), 0 from any owner; Offline between a sleep notice and its wake and once termination began; gated `kmed_set_keep(k, keep)` (NotPermitted for keep on an EAGER lane, Offline when the lane is not set up or running) | the owner; keep on an EAGER lane NotPermitted; `pos->keep_paths` = keep under `pos->lock`. Both modes: the client's claim flags and the page's `claim_flags` follow |
| 13..17 router | the local router's configuration spaces, adapters and paths (route 0; the interface header's selectors 13 to 17), outside the service's gate (as a claim's path activation), behind the ROUTER unlock (an administrator and the personality's switch); the paths belong to the client and are closed at its release; NotAttached once termination began, Offline between a sleep notice and its wake | the same |
| close / death | remove the owner's maps (register pages first; at a death release them); under the gate `kmed_release(k, now_ms, &next)`; forget keys, close its router paths. PARK (frames out, or the lane kept): arm the janitor at `next` (`kmed_release` gives 50 ms for such a park; for a kept lane with nothing out the first tick then gives 0: no further pass). GRACE (nothing out, not kept: the release's grace, section 7): as PARK, the janitor armed at `RTBM_RELEASE_GRACE_MS`. TEARDOWN (in SETUP, or the eager claim): take, run, done; NONE: if `kmed_teardown_due()`, take, run, done; neither is taken between a sleep notice and its wake (the wake takes it). Close is idempotent | status page `link_alive = 0`; unmap the register-page maps, then every other map (release them at a death); `lcore_orphan_add()` for each registration, those it declines released only after `lcore_release` returns; forget keys and router paths; then `lcore_release(ln)`, which parks the lane with its paths when `pos->keep_paths` is set and nothing is pending (the core takes no mapping back at a release: `test_mac_ring.c`, `t_release_pending`). Idempotent |
| janitor | an `IOTimerEventSource` on a work loop of the janitor's own (never the lane's: a teardown it runs waits for completions on the lane's); each arming holds a retain of the service, given back at the end of its pass. Gated `kmed_tick(k, now_ms, &next)`: AGAIN, re-arm (in the release's grace, at the time left); TEARDOWN (drained and not kept, a lane in its release's grace once the grace has passed, logged, or the park bound: frames that have not moved for `RTBM_PARK_TEARDOWN_MS`, logged), take and run it (not once termination began, not between a sleep notice and its wake), marked as the janitor's (`fJanTear`, for the log only); stop() waits for it at most 5 s, from outside the gate; NONE for a kept lane with nothing out | `next = lcore_pos_janitor(pos)` under an "in core" flag (`fInCore`, set under `fJanLock` only while termination has not begun), then, in the same window, the park bound (`ringParkBound`: the parked lane's pending count, register-free; `lcore_teardown_parked` past `RTBM_PARK_TEARDOWN_MS` without a fall; the pass re-armed at the time left); if stop() handed the position's end over past its 5 s poll (`fCoreToPass`), the pass ends the position itself when the core returns (`lcore_pos_peer(pos, false)`, `lcore_pos_destroy(pos)`); re-armed when not 0; then mirror the lane's state from the register-free snapshot |
| willTerminate (lost link) | only the protective steps, which wait for no thread that may be inside a call into the family: the terminating flag; status page `link_alive = 0`; the back end's flag set under `rtbm_hw.lock`; the owner's register-page maps removed under `fMapLock`; the page's state LOST (and `regs_revoked` in ring mode) | the same |
| stop | waits for work on another thread that may be inside a call into the family, each wait bounded, and past the bound leaves the work to that thread: unless a thread is stuck, the family calls for a parked lane end inside `stop()`, and the termination thread always goes on. Once termination began the first acquisition of the gate by every gated operation is bounded: `attemptAction`, retried for at most 5 s (`RTBM_TERM_GATE_MS`); past it the service retains itself for good (logged once) and what needs the gate is given up. Not bounded: taking the gate again after a `commandSleep` inside `stop()`'s own teardown (`OP_TD_BEGIN`, `OP_TD_WAIT`; no other thread runs a teardown then), and `OP_TD_BEGIN`'s wait for `fBusy` (set only by a claim in flight, which the lane's `stop()` never meets). The lanes told first (gated `kmed_link_lost(k, RTBM_END_PEER)`); the sleep notice removed; the janitor stopped without waiting for a pass (cancelled, disabled, the arming's retain given back); if `kmed_teardown_take()`, run the teardown and `kmed_teardown_done()`; a teardown on another thread, the janitor's included, is waited for from outside the gate: a gated read of `tearing` (`OP_K_TEARING`), each one through the bounded try, 1 ms apart, at most 5 s (`RTBM_DETACH_WAIT_MS`); this thread never sleeps on the gate for it, so it never has to take the gate back from the janitor's `tdFreeL`, which releases family objects under it (third review, T-8); then `OP_DETACH` only sets the detached flag; past the bound the teardown finishes later (the janitor's pass or the client holds a retain: the service and its family objects outlive it). An owner whose client's stop has not run (retained under the map lock) is released on its behalf: close will not come after termination began | first, a janitor pass inside the core (`fInCore`, read under `fJanLock` after the terminating flag is set) is polled every 1 ms for at most 5 s (`RTBM_DETACH_WAIT_MS`); only past that is the position's end left to it (`fCoreToPass`: the pass runs `lcore_pos_peer(pos, false)` and `lcore_pos_destroy(pos)` when the core returns). Otherwise `lcore_pos_peer(pos, false)`, `lcore_pos_detach(pos)`, `lcore_pos_destroy(pos)`. The janitor stopped as in the other mode; then, for an owner that has not closed, its release on its behalf, which takes the position's lock without a bound: a lane with an owner is never one the janitor calls the family for (one lane per position) |
| sleep notice (priority client) | always acted on, even before the previous wake's work ran: the sleep word's asleep bit set and its generation advanced, then the protective steps of `willTerminate` (no gate, no lock of the core, no family call); acknowledge. Until the wake: sends refused, receive completions not posted again, a decided teardown not taken | the same; CLAIM, POST, BELL, UNLOCK of DESC or REGS and MEM_REG answer Offline; janitor passes deferred |
| wake | the janitor runs the wake's work, only if no newer sleep was noticed: the lanes told (gated `kmed_link_lost(k, RTBM_END_HOST)`), the decided teardown taken (marked as the janitor's) and run, `kmed_wake()`, and `kmed_wake()` again after the sleep word is cleared; a teardown that was running across the sleep applies `kmed_wake()` itself when it ends if the service is awake (`tdFreeL`), so the service does not stay LOST; awake again only by a compare-and-swap of the sleep word, which a newer notice would have changed | `lcore_pos_peer(pos, false)` (the lanes lost), then `lcore_pos_peer(pos, true)`. A lane lost at the sleep has kept its rings started, its paths active and its buffers mapped for the controller (no register access, its owner's register-page maps removed); it goes at its owner's release, or at the janitor's next pass if parked, or at the service's stop |

**A lane kept between processes, and a fresh end.** `RTBM_CLAIM_KEEP` (off by default, refused with
`RTBM_CLAIM_EAGER`): at the owner's release the lane, its rings and its paths stay even with nothing pending;
it reads PARKED with pending 0, and a later claim of the same geometry adopts it (an adopter that does not
ask KEEP lets it go at its own release). Kernel-mediated: `kmed.c` parks at a drained release
(`k->keep`), and its tick does nothing for a kept lane with nothing out; the receive commands keep sinking
what arrives. Ring mode: the shell sets the position's `keep_paths` from the flag after each claim (one
lane per position); the core's `lcore_settle` then parks a drained released lane "kept with its paths", and
its janitor keeps the sink going for as long as the lane exists (slow after a second of silence, never
none). What another geometry gets: kernel-mediated, the drained kept lane is torn down first and the claim
proceeds (as for any drained parked lane); ring mode, ExclusiveAccess: on the same wire hops the core
refuses a geometry mismatch (`-EBUSY`), on other wire hops the ring pair is held (`-EBUSY`); the core
never tears a kept lane down for an adopting claim. A kept lane still goes at a lost link, at a sleep
(after the wake: the lanes are told then), by an administrator's TEARDOWN (whatever is pending), and at the
service's stop.

A fresh end, two ways. (a) The owner drops the policy before it closes: KEEP 27 with 0 (the close carries
no argument and a death says nothing, so it is a call of its own); its release then tears a drained lane
down as without the flag. (b) Any process that could claim, when nobody owns the lane: a claim with
`RTBM_CLAIM_REMAKE` (never adopt), allowed only when the parked lane has drained; with transmit frames
pending it answers ExclusiveAccess and the lane stays (only an administrator's TEARDOWN takes it down
then). How the fresh end is made: kernel-mediated, `kmed_claim` answers TEARDOWN_FIRST for the service's
one lane whatever wire hops were asked; the claimer's thread runs the teardown (rings stopped, the
commands awaited, queues and paths given back) and claims again, and the new lane is set up from nothing
(queues, buffers, commands, paths, receive commands posted) and starts QUIET with fresh counters. Ring
mode, wire hops of the parked lane: the link core's own "never adopt" (`lcore_claim(..., fresh = true)`)
stops the drained lane's rings and paths and frees it under the position's lock, then makes the new lane;
other wire hops: the core cannot (it only looks at the wire hops asked), so the shell takes the drained
unowned lane down with `lcore_teardown_parked()` (the call TEARDOWN uses; the core logs it as a teardown by
root) after reading pending 0 from the register-free snapshot, under `fClaimLock` so that no other claim
can adopt it in between, and claims again. A remake that does not ask EAGER gets the quiet stage (the kernel
posts the receive descriptors); one with EAGER is an eager claim. A remake across modes (a kept lane of the other
mode) answers ExclusiveAccess, as any claim of the other mode.

**A lane that changes hands (H4 of the protection review of 2026-11-30).** The adopter of a parked lane finds nothing
of the previous owner in anything it may map (that owner's last sent and received frames, the frames that came while
nobody owned the lane, and in ring mode the descriptor rings with that owner's device addresses), and a frame still
under one of that owner's descriptors or commands is never touched while the controller reads it:
- **The claim waits.** A parked lane of the same geometry is adopted only once no transmit frame of its previous
  owner is pending (kernel-mediated: `tx_out` 0, sends and echoes; ring mode: the core's `lcore_tx_pending`): the
  claim answers Busy until then (`KMED_AGAIN`; the core's `-EAGAIN`), which the library repeats every 2 ms for 5 s.
  The shell's "first free" loop stops at that answer.
- **Kernel-mediated** (`kmed.c`, the shell's calls): at the park every transmit slot no send holds and every receive
  slot no echo reads are zeroed (`kmed_park_clear`, in `OP_K_RELEASE`); the others are marked and zeroed at their
  command's completion (`kmed_done_clear`, `txDone`, `echoDone`); while parked, each sunk frame's slot is zeroed
  before its command goes back (`kmed_sink_clear`, `rxDone`: nobody holds the slot then); at the adoption the
  transmit buffer is zeroed whole and the status page's receive log entries and the last frame's slot, length and
  time are cleared (`kmed_adopt_clear`, `kmedClaimL`). The counters and the log's position stay: the library reads
  the log from `rx_frames` on, which it reads at its claim. Left: a frame that lands during the park's zeroing and
  completes only after an adoption reaches the new owner with part of its payload zeroed.
- **Ring mode** (the link core's `lcore_adopt_clear`, and the back end's `buf_clear`): under the position's and the lane's locks, before the claim returns, the transmit buffer is zeroed and
  every transmit descriptor rewritten to the lane's own slot (time 0, done); the receive buffer is zeroed; whatever the
  controller filled meanwhile is reaped (never delivered) and each such frame's landing bytes zeroed, in both
  buffers, in up to four rounds; the reaped descriptors are given back aimed at their own slots and the one empty
  descriptor rewritten. The core's page: posts and kicks restart at 0, tx_posted, rx_posted and sunk are kept (the
  lane's counts across owners). A frame that completes after the last reap is the new owner's first: the peer's
  traffic to the lane after the adoption point, as a fresh lane meets from a peer process that still sends, landed in
  a slot zeroed before. A receive descriptor still posted keeps its address until a frame fills it, which the next
  point bounds.
- **The other direction (M13).** An owner that writes descriptors (trust 1 and 2: the library's receive in place) may
  leave receive descriptors posted into its own registration; adopted, the lane would steer the next owner's peer's
  frames there, where the old owner's process, alive, reads them. The core never keeps or adopts a lane whose receive
  ring may still write outside its own buffer (`lcore_rx_foreign`: an address among the descriptors the controller
  holds that is not a slot of the lane's receive buffer, decoded through `slot_addr`, which on the Mac is `rxDev` +
  slot x 4096, the buffer being one range): drained, it is torn down at its release (a ring its process drove is read
  from the controller's index word: on the Mac, the back end's `idx_read`); with frames pending, the claim waits as above and the lane goes once
  drained; the next claim is fresh. On the Mac the library's ring-mode lanes that received in place are then never
  adopted: a fresh lane on each such claim.
- **Both modes**: each buffer is zeroed at its allocation too (a fresh set-up, `be_lane_alloc`), whatever the
  allocator gives.
- **The bound** (`RTBM_PARK_TEARDOWN_MS`, 2 s): a parked lane whose transmit frames have not moved for 2 s, from the
  janitor's first look after the park or after the last frame that left, is torn down over them, so that the next
  claim makes a fresh lane within the library's 5 s repeat of a Busy claim. Kernel-mediated: `kmed_tick`, which takes
  the time. Ring mode: the shell's janitor (`ringParkBound`, inside the core's window `fInCore`, under `fClaimLock`)
  through `lcore_teardown_parked`, whose log line names root. The shared core keeps no such bound (on Linux a teardown
  over pending descriptors can stop an AMD router's transmit side); a Mac tolerates one, as the administrator's
  TEARDOWN and an eager claim's teardown at every close show. What drains an unowned parked lane otherwise is the
  peer's sink at the other end: both modes sink by themselves with no owner (kernel-mediated: the family's
  completions repost their commands; ring mode: the janitor's pass), so two ends killed in mid-traffic drain each
  other.
- **Who may keep (L15)**: `RTBM_CLAIM_KEEP` and KEEP 1 need an administrator (`fAdmin`, root): a kept lane outlives
  its owner for whoever claims next, a position-wide policy that is root's sysfs attribute on Linux.
- **Descriptor rings in kernel-mediated mode** (the independent read, finding 1): the family's rings, which the
  extension cannot clear, hold the descriptors of earlier owners' frames (lengths, frame codes, times); their MAP is
  refused (NotPermitted, `kmed_desc_map_check`, in `OP_K_DESC_MD`) once the lane has changed hands (kmed's
  `adopted`, cleared at a fresh set-up). The library maps them only for its early receive, never on an adopted lane.
- **The bound's watch in ring mode** (findings 3 and 4): `ringParkBound` counts with the core's `lcore_tx_pending`, the
  count the claim's refusal goes by, and every successful ring-mode claim starts its watch again (`fParkLane` 0 under
  `fClaimLock`), so that a lane adopted and parked again between two passes is not torn down at once over its new
  owner's frames.

**Who may open, claim and keep.** The personality's `rdmany_tb Group` (`RTBM_PROP_GROUP`, a gid, read at
start) reads like Linux's device node group:

| Who | What decides it |
|---|---|
| may open the service (INFO, no lane) | any local user |
| may claim a lane, then unlock up to the ceiling | any local user; with the personality's `rdmany_tb Group` set, an administrator or a member of that group (checked on the caller's credential at each CLAIM; NotPrivileged otherwise). Every call that needs a lane follows from the claim. What an owner may unlock is bounded by `rdmany_tb Trust Ceiling`; keeping a lane between processes needs an administrator |
| sets the ceiling and the group | the administrator, in the personalities of the property list (`Info.plist`, or build.sh's `INFO_PLIST`), at build and install: as root sets `trust_max` and the device node's group (a udev rule) on Linux |

The property is read once at start (`rtbm_group_read`): missing, no group; a number that fits in 32 bits, that group;
present but anything else (a string, a group name, a larger number), administrators only, so that a property the
administrator meant to set never opens the claim to all. The check (`doClaim`, after `rtbm_claim_check`), when a group
is set: the claim must come from the task that opened the connection (the one every later call must come from;
NotPermitted otherwise), then, for a client that is not an administrator,
`kauth_cred_ismember_gid(kauth_cred_get(), gid, &member)` on the caller's thread (a failed lookup is not membership),
then `rtbm_group_check(set, admin, member)`. The thread's credential is the one of its last BSD system call: a group
dropped by another thread of the same process since then may still count at that claim (a narrow staleness, left
as it is). The bundle links `com.apple.kpi.bsd` for the two calls. The start line says who may claim ("claims by any
user", "claims by administrators and group N", or "claims by administrators only (bad group)").

**Status page and registry.** After each call and each janitor pass the shell writes the interface-4 words:
kernel-mediated from `kmed_status()` (plus `unlock`, `regs_revoked`, written by the shell); ring mode from
the register-free snapshot (state, unlock, tx_pending, reason) and the core's own page (`sunk`, `posts`, `tx_posted`,
`rx_posted`, which the core keeps in a kernel-only page the shell copies from). The probe's words (`probe`,
`rx_cb_*`) are the service's counts since it started, written (`probe` = `RTBM_PROBE_CLAIMS`) only at the end of
each kernel-mediated claim's posting burst and at each claim (a fresh page is cleared then), never in a completion:
they read as of the last claim. At a lost link the
shell's page says LOST and PEER: `lcore_pos_destroy()` writes DESTROYED and HOST into the core's page
(`t_link_loss`), which the shell does not copy after the loss. `link_alive` is set to 1 only at a claim,
and looked at again against the loss and sleep flags after the write. Likewise the LOST state, its reason
and `regs_revoked`: after every write of the page's words (a ring-mode claim's fresh page, each ring-mode
refresh, each kernel-mediated status), behind a full fence, the flags are looked at and, if either is set,
those words (and, in ring mode, `fRegsGone` and the reason) are written again; the notice sets its flag
before it writes, so one side always sees the other. The registry properties (state,
transmit pending) are updated by `publish()`, outside the gate and every lock of the core, under its own leaf lock
(`fPubLock`, which serialises the page's read and the two `setProperty`): the state at every change of it (kmed's
`gen` is compared too, and a QUIET to HEARD in a kernel-mediated completion reaches `publish()` through the
janitor pass the completion arms; in ring mode POST and UNLOCK, which may promote the lane, call `publish(true)`,
which publishes a change of state only); the pending count with it, at the points that published before (claim,
release, teardown, janitor pass, CHECK). The pending count is therefore "at the last update", not live (said so in
the interface header and in `rtbm_tool list`'s help): an owned lane's count changes with every frame, a
`setProperty` per frame costs more than the frame, and a timer only for a diagnostic property is not worth it
while INFO and the status page are live; a parked lane's count follows its janitor passes (50 ms to 1 s).

**Facts the shell must keep** (the answers to the reader's questions on the design):

- Once the provider's termination has begun the system never calls the user client's close or death
  entry again: every clean-up of an owner (maps, registrations, keys, the lane) must also be reachable
  from the lane's termination path (above: stop). `willTerminate`, `didTerminate` and `stop` run on the
  one termination thread of the system with the provider's work-loop gate held, which may be the gate the
  family's calls take: `willTerminate` does only the protective steps; what `stop` waits for on a thread
  that may be inside a call into the family is bounded, and past the bound left to that thread: a janitor
  pass inside the link core (5 s, then that pass ends the position), a teardown on another thread, the
  janitor's included (5 s, polled from outside the gate), and the first acquisition of the service's gate
  once termination began (`attemptAction`, 5 s; past it the service keeps itself and gives up what needs
  the gate). Taking the gate again after a `commandSleep` inside `stop()`'s own teardown, and
  `OP_TD_BEGIN`'s wait for a claimer's `fBusy`, are not bounded (the first meets no other thread running a
  teardown; the second needs a claim in flight, which the lane's `stop()` never meets). The release on an owner's behalf takes the position's lock: an owned lane
  is never one the janitor calls the family for.
- The death entry runs on the dying process's thread, holds the user client's lock for writing, waits
  for that process's calls still inside the extension, and may be followed by a second close: close is
  idempotent.
- No call sleeps uninterruptibly, or without a deadline, for something only a close provides: the claim
  answers at once with the pending count, and the adoption wait is the library's poll of INFO.
- `unmap` may block (VM locks): never in interrupt context (nothing here runs there).
  `lcore_env_lane_zap` is called with the position's and the lane's locks held (sleeping locks): it may
  unmap there, but must take no lock that a client call holds while it waits for those.
- The lane's `stop()` waits until its user client is finalized, which waits for the client's calls in
  flight: no call may wait for ever.
- Ask the cache mode explicitly for every kernel and user mapping of device memory (register pages
  `kIOMapInhibitCache`).

## 4. The environment the core asks for (`rdmanyk_env_*`, defined `extern "C"` by the shell)

| Function | On a Mac |
|---|---|
| `lcore_env_page_alloc()`, `lcore_env_page_free(p)` | `IOMallocZero(4096)`, `IOFree(p, 4096)`: the core's own status page, kernel only (never mapped to a process; the shell copies from it) |
| `lcore_env_janitor_arm(pos, ms)` | the janitor's timer (on a work loop of its own) set to fire within `ms`, unless armed sooner; the first arming takes a retain of the service that its pass gives back; ignored once termination began and after `stop`; deferred between the sleep notice and the wake. Called with no lock of the core held, or with a controller's lock held (`lcore_ctl_suspect` arms every position of the controller): it takes only a leaf IOLock and asks the timer outside it |
| `lcore_env_lane_zap(ln, all)` | `all == false`: clear `link_alive` in the shell's page for that lane, then unmap every register-page map of the owner. `all == true` (from `lcore_pos_destroy` at stop): also unmap every other map of the owner. Never redirect, never swap |
| `lcore_env_port_event(pos, up)` | nothing (Linux reports the RDMA port's state). The core now calls it under its own locks (position, lane, controller) and requires that it not sleep: it must stay a leaf |
| `lcore_env_lane_id_get()`, `lcore_env_lane_id_put(id)` | a module-wide counter that never gives 0; nothing at put (lane numbers appear in the log only) |
| `lcore_env_now_ms()` | `mach_absolute_time()` converted to milliseconds |
| `lcore_lost_teardown_ms` (variable) | 0: unused on a Mac (a lost lane reports nothing pending and goes at once; `drop_pending` is false) |
| `lcore_stuck_ms` (variable) | 0: no verdict on a Mac controller (a suspicion is still logged) |
| `lcore_stall_ms` (variable) | 0: no stall verdict (`lcore_stall_look`, made for AMD's routers). With 0 the janitor makes no load of an owned lane's index words (section 5 lists who loads them: an owner's calls, a fresh lane's start, a claim on its wire hops); a lane parked with frames pending is still looked at every 500 ms, by the loads the janitor already made there. A Mac value above 0 would add those loads for owned lanes every 250 to 500 ms: not before a bench says the stall happens on a Mac |
| `lcore_restart_tx` (variable) | 0: never. The back end has no `tx_restart`, without which the core restarts no ring whatever the variable says; `pos->restart_tx` stays false (zeroed position) |
| `lcore_keep_one` (variable) | 0: off at every position (keep only the lowest of an owner's lanes toward a peer that makes its lanes anew, made for AMD's routers). A Mac keeps a lane only where a claim asked for it (`RTBM_CLAIM_KEEP`); `pos->keep_one` stays false (zeroed position) and `lcore_pos_set_keep_one` is never called |
| `lcore_auto_reset` (variable, an `int`: -1 is the core's "auto") | 0: off. The automatic reset of a host interface's function (a controller judged stuck unbound, reset and bound again: AMD's routers on Linux) needs a back end's reset operation, which no Mac back end has, and a Mac's controller belongs to the system's own driver |
| `lcore_env_reset_arm`, `lcore_env_users`, `lcore_env_reset_uevent` (functions) | inert: no step armed, 0 users, no request sent (false); reached only by the reset's policy, which `lcore_auto_reset` 0 keeps off |
| `lcore_rx_last_after_paths` (variable) | 0: off, and it must stay 0. On, the core shows a fresh lane's receive descriptors but the last until its paths, and `lcore_paths` shows the last. The shell's ring-mode claim does this itself, in both claim forms (section 3, CLAIM 18); the eager claim's form is out of the core's reach (the process owns the index; `lcore_kick`). Both on: the core holds back slot ring-3 of the shell's posts and shows it at the paths, then the shell's last post shows slot ring-2: two receive index writes after the paths instead of one, and the core's line calls the first "the last" (`t_rx_last_once`). Section 7 says why the shell's order is the one kept |
| `lcore_keep_one_grace_ms` (variable) | `RTBM_RELEASE_GRACE_MS` (1000, the Linux default `LCORE_KEEP_ONE_GRACE_MS`; a static assertion keeps the two equal): how long a drained lane released at a position that keeps no lane stays a sink (the core's `LCORE_GO_UNKEPT`); ring mode's release grace, section 7 |
| `lcore_keep_alone` (variable) | 1, the Linux default; inert, since keep_one acts nowhere on a Mac |
| `lcore_tiebreak`, `lcore_tiebreak_ms` (variables) | 1 and `LCORE_TIEBREAK_MS`, the Linux defaults; inert: R1's tie-break needs the back end's `peer_listens`, which the Mac's leaves empty (a Mac may send a lane's first frame) |
| `lcore_lanes_max` (variable) | 0: no cap at every position, whatever `pos->lanes_max` says (zeroed position; `lcore_pos_set_lanes_max` is never called). A service holds one ring pair (the back end's `lane_alloc` answers `-EBUSY` for a second lane), so a cap adds nothing; a cap of 1 would answer the core's `-ENOSPC` before that `-EBUSY`, and the REMAKE claim (`remakeParked`) and the first-free walk (`ringClaimTry`), which act on `-EBUSY`, would stop there (`t_lanes_max`) |

Position fields the shell sets before the first claim: `present = true`, `send_first = true`,
`keep_paths = false`, `revive = false`, `drop_pending = false`, `max_hop_out = max_hop_in` = the link's
"Max Hop ID", `local_uuid` and `remote_uuid` = the family's published "Domain UUID"s (local node and
link), `where` = a short text with no address (lane port and channel). One `struct lcore_ctl` per
controller, owned by the module and outliving its positions (`lcore_ctl_init(ctl, name, false)`,
`lcore_pos_attach(pos, ctl)`), named without an address.

## 5. The hardware functions (`struct lcore_hw_ops`) over the family's queues

The order of the family's calls at a claim is the core's: the queues started (`rings_start`), the receive
descriptors written, then the paths activated (`paths_on`), so that no frame lands while the claim posts the receive
descriptors (section 7). If a queue refuses to start before its paths are active, or starts with control words that
do not say valid (or lack the flow control asked), `rings_start` activates them first and starts it again or reads
the words again (the paths-first fallback, logged, `RTBM_INFO_PATHS_FIRST`), and `paths_on` then has nothing left to
do; neither was ever taken on the bench (255 of 255 descriptors at every ring claim). At the end: the queues
stopped, given back, then the paths deactivated (`rings_stop`).

What the core asks of a back end and of its environment beyond the table below, and the Mac's answer: `tx_restart` (optional,
restart_tx: Linux's policy for AMD's routers, whose kept transmit ring's end-to-end count goes stale against a peer's
new receive ring): NULL, never restarts; `mmap`, `regs_pfn`, `dma_dev`: Linux only, inside `#ifdef __KERNEL__`, out
of the Mac's table; `ln->dma_high` (a DMA address at or above 4 GiB, for a Linux log line): never set; HEARD with
the peer's word (`lcore_heard_peer`, `RDMANY_TB_PEER_KEEPS_RX`): not called (CHECK calls `lcore_heard`), so
`peer_keeps_rx` stays false, which matters only to restart_tx; the stall look: off (`lcore_stall_ms` 0);
`lcore_pos_set_keep_paths`: not used (it refuses while the position holds a lane, and the shell sets the policy right
after a claim, with its own lane there: it keeps writing `pos->keep_paths` under the position's lock); R4: met by
the shell's order (above, CLAIM).

| Function | What it must do |
|---|---|
| `lane_alloc(ln)` | `-EBUSY` if the service's ring pair is held. Create and allocate both queues on the service's work loop, with queue flags 8 and 8 ("driven from outside"), ring size `ln->ring_size`, end-to-end flow control from `ln->e2e` (the receive ring's credit hop is the transmit ring), frame masks 0x2 / 0xC, type 2, 4 KiB frames; no commands. Create and allocate (not activate) the two paths with exact hops: transmit host-interface ring hop to lane `{ln->hop_out}`, receive lane `{ln->hop_in}` to the receive ring hop; a refusal of the exact hop is `-EBUSY` (the shell's first-free search goes on). Allocate the buffers (`ln->tx_chunks * ln->chunk_bytes`, `ln->rx_chunks * ln->chunk_bytes`, 16 KiB aligned, shared with user space) and map each for the controller through the ring's mapper as one range. Set `ln->tx_ring`, `ln->rx_ring` (the queues' hop IDs). Do not set `ln->ktx.d` / `ln->krx.d`: the descriptor memory exists once the rings started. May sleep (position's lock held) |
| `lane_free(ln)` | release queues, paths, the buffers' device mappings and the buffers; also when `rings_start` never ran |
| `rings_start(ln)` | start the receive queue, then the transmit queue (no path yet; a refused start with no path active: the paths activated first and the start tried again, `pathsFirst`); then map for the kernel, explicitly cached or not, the two descriptor memories (`copyDescriptorMemory`) and the two register pages (`copyDeviceMemory`, `kIOMapInhibitCache`); set `ln->ktx.d`, `ln->krx.d`; read the rings' control words (+0x10, +0x14) for INFO; clear the back end's last-reported indexes. A failure undoes what it did and returns an error (the claim fails; F1 refused shows here). The core then loads the receive index word once, under the bell (`rx_sw_start`, R4) |
| `rings_stop(ln)` | stop the receive queue, then the transmit queue; let 30 ms pass; remove the kernel's views of descriptor memory and register pages; give the queues back; deactivate and deallocate the receive path, then the transmit path. With the link gone the same calls (they complete with the link down) and no register access of the back end's own. When it returns the controller must touch no buffer of the lane (the core releases orphans right after): whether a queue's stop guarantees it is question C |
| `paths_on(ln)` | `-ENETDOWN` once the back end's flag is set; activate the receive path, then the transmit path (synchronous), those not active yet (none after the fallback). 0 or `-EIO`; what was activated stays so and `rings_stop` deactivates it (the claim fails and releases the lane: `t_claim_order`). Called by the core under the lane's lock only, once the receive ring has a descriptor (R4) |
| `paths_off(ln)` | nothing: `rings_stop` deactivates them after the queues. Return 0 |
| `peer_back(ln)` | none (NULL): a Mac service ends with its link, and the position policy `revive` is false |
| `idx_read(ln, tx)` | under the bell, or the lane's lock alone (`lcore_tx_pending`, `lcore_settle`, the orphans' accounting); the back end takes its own `rtbm_hw.lock` around each access. Once the back end's flag is set: no register access; both halves equal to the controller's half reported last (nothing pending: the frames die with the link and the core lets the lane go at once; and no progress, so that no orphan is released on this answer: they go when the rings stop). Otherwise one aligned 32-bit load at +0x08 of the kernel's view; keep its software half; report as the controller's half the earlier of the index and the first descriptor, among the `RTBM_IDX_WINDOW` (8) just behind the index, that carries the posted bit without the done mark; the window never reaches the positions beyond the software's published index (where a writer may have written descriptors it has not published). The index may lead the done marks by one or two positions for an instant and lag them by more: the core never counts "nothing pending" while a descriptor the controller holds lacks its mark, and a lag only makes the count high for an instant (`t_index_lag`). A walk from the half reported last is not used: when the process drives the ring that start is stale by more than a turn |
| `idx_write(ln, tx, word)` | once the back end's flag is set: nothing. Otherwise one aligned 32-bit store of the whole word at +0x08 (the core writes the controller's half as 0); keep the transmit ring's software half (for the register-free pending count) |
| `slot_addr(ln, tx, slot)` | the buffer's device address + `slot * 4096` |
| `iommu(pos)` | `RDMANY_TB_IOMMU_TRANSLATED` |
| `buf_clear(ln, tx, addr, len)` | (H4; the core's `lcore_adopt_clear` at an adoption, position's and lane's locks held, never under the bell): zero the bytes of the lane's own transmit or receive buffer at device addresses `addr` .. `addr + len - 1`, the part outside the buffer left alone (a registration), `len` 0 the whole buffer. Each buffer is one range of device addresses (`txDev`/`rxDev`, `be_lane_alloc` maps it as one) and one of kernel addresses (`getBytesNoCopy()`): a `bzero` of the overlap. No register access; does not sleep. Without it the core would adopt no lane |

The back end's flag is set first, at `willTerminate` and at the sleep notice, under `rtbm_hw.lock` alone (the
lock every register access takes; no core lock), well before the lanes are told (`lcore_pos_peer(pos, false)`,
at `stop` or at the wake). The index words are loaded only while the link is up, and only by: an owner's
close or death (the core's release), the janitor's pass on a parked lane, the owner's CHECK, MEM_UNREG and
release (the orphans' accounting), a fresh lane's start (the core's `lcore_start`: the receive word, once, R4),
any ring-mode claim on the wire hops of an existing lane, owned or parked (the core's `lcore_claim` loads that
lane's transmit word once, `lcore_left_say(old, lcore_tx_pending(old))`, before it adopts it, takes it down or refuses
the claim: so an owner's transmit word can be loaded by another process's claim, not only at the owner's own calls;
a load, which changes nothing but the back end's register-free snapshot), and a claim that takes a parked lane
down before making a fresh one (REMAKE, at trust ceiling 1 or more, or EAGER: the core's fresh path, `lcore_stop_hw`,
and the log of `lcore_teardown_parked`; one or two loads on a lane being torn down, gated by the back end's flag, as
at an owner's close); POST and BELL store them. INFO and the status page never load them.

**Descriptor layout.** The core writes `struct rdmany_tb_desc` (address at 0, word at 8, a 32-bit word at
12 written 0) with the word's bits: length 0..11 (0 = 4096), end-of-frame code at 12, start-of-frame code
at 16, CRC 20, done 21, posted 22 (an overrun on a receive result), interrupt 23 never set. The Mac
library's ring mode writes `struct tbk_desc` (address, word, a zero word: the same offsets) with
`TBK_D_LEN`, `TBK_D_EOF(c) = c << 12`, `TBK_D_SOF(c) = c << 16`, `TBK_D_CRC` 20, `TBK_D_DONE` 21,
`TBK_D_POSTED` 22, the same bits; both write the address and the zero word before the word, never the
interrupt bit, and the index word as `head << 16` (transmit) and `head` (receive). Field by field the
same.

## 6. Open points

- **Kernel-mediated "clean" frame.** The design says "success status and no CRC mark". Whether the
  family's receive command reports a damaged frame by its status or by a mark the shell can read is not
  in our sources; until known, CLEAN means status success.
- **A frame that arrived just before an adoption** (kernel-mediated) and whose completion runs after it
  counts as heard; the core's adoption gives such frames back with a sink pass, which the family's
  commands cannot do. Harmless where the end may send first (a Mac). Such a frame landed in a slot the park or
  the sink had zeroed (section 3, "A lane that changes hands"): it shows itself or zeros, never an
  older byte, unless it landed while the park's zeroing ran over its slot.
- **The janitor's pace** differs between the modes: kernel-mediated slows to 1 s after a second with no
  completion; the core stays at 50 ms while anything is pending.
- **Sleep.** Between the notice and the sleep the shell makes no call into the family of its own in
  kernel-mediated mode (sends refused, completions not posted again, teardowns left to the wake). In ring
  mode an owner that closes then still runs the core's release, which calls the family (rings stopped,
  paths deactivated), and a claim whose rings fail to start undoes them; a janitor pass already running
  when the notice comes is not stopped. Whether those calls are safe then is question B.
- **The wake notice** (`kIOMessageSystemHasPoweredOn` to a priority client): if it never comes, the service
  stays asleep (claims refused) until the link goes.
- **The claim's order on the Macs (ring mode: run on the bench, two M1 Mac minis).** Ring mode starts the queues
  before the paths are active, writes the receive descriptors, then activates the paths (the core's order; Linux's on
  AMD and Intel), and posts the last receive descriptor after the paths (the eager claim: fills and kicks it after
  them), so that the receive ring's credit grant (end-to-end flow control, the library's default e2e 3) leaves on an
  active transmit path at the claim whatever the controller's resend period (tE2ERate, the USB4 specification). The
  bench's answers: the family starts a queue whose paths are not active and the ring then works (255 of 255 receive
  descriptors at every ring claim, also while the peer sent; the fallback never taken); no credit-grant wait (a
  ring-mode run's client time 0.36 to 0.57 s with any mix of ends).
- **The claim's order, both modes.** Kernel-mediated, fresh: queues allocated, buffers, commands
  (SETUP); transmit path allocated, receive path allocated (hops); under the gate the receive queue started, the
  transmit queue started, receive commands 0 .. n-2 submitted in slot order, the commands given back meanwhile
  looked at, `kmed_paths_on` (`OP_K_POST_EARLY`); outside the gate the receive path activated, then the transmit path;
  under the gate the last command submitted, SETUP ended (QUIET, or HEARD), the commands held meanwhile submitted
  again, the rotation counted (`OP_START_RINGS`). Ring mode, fresh, without EAGER: lane
  allocated (queues and paths allocated, buffers mapped); `lcore_start` (queues started, the kernel's views mapped,
  control words read); the start-index check; receive descriptors 0 .. ring-3 posted by the kernel; `lcore_paths`
  (receive path, then transmit path); descriptor ring-2 posted; the answer (`rx_tail` 0, `rx_head` ring-1). With
  EAGER: `lcore_unlock_early`, `lcore_start`, ring-2 descriptors written from `rx_sw_start` and the index stored, the paths,
  the last descriptor written and the index stored. Both modes' fallback: the paths activated before the receive
  ring has its descriptors (kernel-mediated: after a refused queue start, every command after the paths;
  after a refused submit of command k, commands k .. n-1 after them; after commands given back before the
  paths, the last command after them and the given-back ones after SETUP; ring mode: inside `rings_start`, then the
  postings as above), `RTBM_INFO_PATHS_FIRST`, one log line.
- **The paths-first fallback's window** (the independent read of the ring-mode claim order, its finding 3; both
  triggers in ring mode and both in kernel-mediated mode set `RTBM_INFO_PATHS_FIRST`; the flag's comment in the
  interface header says the same). From the paths until the receive ring has its descriptors a frame of a peer
  already sending can arrive while no descriptor is free: under end-to-end flow control (this end's receive ring and
  the peer's transmit ring, e2e 3 at both ends: the library's default) it waits at the peer for the credits each post
  grants, and nothing is lost; without it the controller drops it. Frames that land in a descriptor meanwhile are
  kept: kernel-mediated, each is logged and its command held, then posted again (after a refused submit
  `log_from_start` is cleared, as what a refused submit leaves in the family's ring is not known); ring mode, the
  claim answers `rx_tail` at the ring's first descriptor, so the frames the claim's own posts reaped are the owner's
  (an answer behind them would leave the ring short by as many for the lane's life: `t_claim_peer_sending`). Such
  frames do not make a ring-mode lane HEARD (`lcore_paths` clears
  `heard`; the next frame does). The control-word trigger: a queue started before its paths whose control words do
  not say valid (or lack the flow control asked) is taken as a refused start: the paths are activated first and the
  words read again, rather than read again after `paths_on`, so that nothing is stored into a ring's register page
  (the descriptors' index) before its words say the controller runs it. Still not valid then: the claim fails; a
  restart of the queues with the paths up is not tried. Kernel-mediated mode reads no register page: a queue the family starts and accepts submits on but that does not run before its paths would not be seen
  there; it would show as a claim that never hears its peer.
- **Commands the family gives back during the claim's posting** (the independent read of the kernel-mediated claim
  order, its finding 1). The bulk of a kernel-mediated lane's receive commands (n - 1, 254 at the default ring) sits
  with the family before any path exists. What the family does with them before the paths,
  or when the paths come up, is not observed. So: no completion is legitimate before the paths (no frame can land):
  whatever its status, kmed answers HOLD (not logged, nothing heard, `log_from_start` cleared, `post_back` counted)
  and the command goes back after SETUP with the frames' held ones; an aborted completion during the posting from the
  paths on is held the same way (`kmed_rx_done`). At the end of the early posting, `kmed_rx_early_back` (the count
  with the family short of the commands posted, or one held) makes the claim take the fallback's flag
  (`kmed_paths_first`, `RTBM_INFO_PATHS_FIRST`, one log line with the counts); a path already active there (never, in
  `doActivate`'s order) fails the claim instead. At the claim's end `kmed_claim_end` counts the commands neither with
  the family nor held (given back aborted after SETUP, which drops them as at any time after the claim, or refused at
  their repost): above 0, one log line and `RTBM_INFO_RX_SHORT`; the lane runs with fewer (the library's window comes
  from the claim's answer). Not covered: a command the family loses (never completes) counts as with it until a
  teardown waits for it, gives up after `RTBM_TD_WAIT_MS` and leaves the service LEAKED until the next restart, as at
  any time; nothing seen on the bench says the family loses commands. Model tests: `t_order_giveback`
  (given back aborted inside the early posting and when the paths come up, a success with no frame before the paths,
  aborted after SETUP, a refused activation after each fallback), `t_hold_calls`.
- **Which refusals take the fallback, and the refused command** (the independent read of the kernel-mediated claim
  order, its finding 3, and its re-read's finding 2). Before the paths a refused queue start takes the fallback
  whatever its code: the start re-submits nothing, and the fallback's order (the paths, then the start) is one the
  bench has run. A refused
  receive submit takes it unless its code says the command itself or the system is at fault, which activating the
  paths cannot cure: `kIOReturnNoMemory`, `kIOReturnNoResources`, `kIOReturnBadArgument` (`rtbm_submit_curable` in
  the shell); those fail the claim. Every other code, the family's generic `kIOReturnError` and a code not known
  included, takes the fallback, so that no claim fails for a code the paths cure (with the paths up the fallback
  makes the same calls). The log line names the code either way, once. The refused command is
  handed out again after the paths without asking the family whether it still holds it: the declarations header
  (`AppleTBFamily.h`) offers no such query; it says that the family calls a command's completion once per submitted
  command, on the queue's work loop, and with an aborted status when the queue stops, and nothing of a refused
  submit. The extension reads a refused submit as IOKit's commands are read (an error answer: the command was not
  taken, no completion will come), as it does wherever a submit is refused (the count taken back, the
  command left out or posted again). A family that kept a refused command would break that everywhere, not only here:
  its completion would make `rx_out` short by one and a later teardown could free a command still queued.
- **The credit grant at the last kernel-mediated post** (the independent read of the kernel-mediated claim order,
  its finding 4). The last receive command is
  posted after the paths because its post is expected to make the controller send the receive ring's credit grant on
  this end's transmit path, active by then: the USB4 host interface grants credits as descriptors are added, but
  whether the family's submit adds the descriptor at once is not observed (ring mode's equivalent was: no wait on the
  bench). What the bench measures: the time from a fresh kernel-mediated claim (e2e 3, the peer up and sending first)
  to its first exchange, against a claim that posts every command with the paths up (the fallback's order); a wait
  near a credit-resend period would say the grant went before the paths.
- **Untested systems: attach by default (the user's decision).** The extension is an experimental product that
  contributors try at their own risk on many Macs and macOS versions, so a service attaches on a system it was not
  tried on. At start (`systemCheck`, before `IOService::start`) the decision is the plain C
  `rtbm_system_check(Darwin major, minor, revision, refuse)` in `kmed.c`, beside the table `rtbm_tried_on`
  (Darwin release, macOS name and build, the Mac, what passed; the latest last), so that `test_kmed` reaches both
  (`t_system`). A tried system attaches whatever the properties and is never flagged. An untested one attaches by
  default: one log line per load of the module (`untested macOS <version> (Darwin x.y.z; ...): please report the
  result ...`, the macOS version named from the Darwin release by `rtbm_macos_of`, from Darwin 25: major plus one,
  same minor; with the table's latest system), each service's "attached" line saying it too, INFO's
  `RTBM_INFO_UNTESTED_SYSTEM` (256) and the registry's `rdmany_tb Untested System` (1, published at start with the
  other properties; `rtbm_tool list` prints `untested=`, `info` names the flag). The personality's `rdmany_tb Refuse
  Untested System` (true) refuses there, with its own log line. The macOS version is derived
  from the Darwin release, not read (neither the build string nor the product version is asked of the system), so
  the README asks contributors for `sw_vers`. "Tested" means the extension's test series passed on that Mac model and
  macOS version (README, Scope). For the library: its Mac link should print one line when INFO's
  `RTBM_INFO_UNTESTED_SYSTEM` is set (for example "the extension runs on a macOS version it was not tested on: please
  report the result"), once per open; the library is not changed here.
- **A fresh ring-mode claim may answer HEARD** (the independent read of the ring-mode claim order, its finding 1:
  kept, and documented). A clean frame that lands between the paths and the last descriptor's post is reaped by that
  post, which promotes the lane; the claim answers the lane's state as the core holds it, HEARD, and its log line
  says heard. This is kernel-mediated mode's rule too (a clean frame during the claim proves the peer's lane is up as
  one after it would; R1 exists only until that proof), and the frame is the owner's (from `rx_tail`). The library only logs
  the state in ring mode; an owner that asks UNLOCK DESC on such a lane is granted it at once. The interface
  header's CLAIM and `rtbm_claim_out.state` comments say so.
- **The refusal when the receive ring does not start at index 0** (the same read, finding 2: kept). Never seen on the
  bench. Its log line names both values (the ring's software index after its start
  and `krx.head`, where the kernel's posting begins) and says the answer; the claim answers IOError
  (`rdmanyk_errno_ret(-EIO)`), and the library's `tbk4_claim` repeats only Busy: `tbk4_errno` maps IOError to `-EIO`, the
  open fails with `-ENODEV` and is not tried again (the library's Mac link, `tb_link_macos.c`: read, not changed).
- **The nesting inside the family's submit** (the reader's finding 4): answered by the probe on the bench, on an M1
  Mac mini (235,466 receive completions: inside our own submit only during a claim's posting burst, 40 of them, at most one
  level deep; none nested in steady state). No cap.
- **Does the family call our receive completion inside `tb_ReceiveQueue_submit`?** Answered on the bench: yes, on
  the claiming thread with our gate held, only during a claim's posting burst, at most one level deep; never without
  our gate; never nested in steady state. The probe stays, at no cost in the steady state: the flag
  `fProbeOn` (gate) is set at the start of `OP_K_POST_EARLY` and cleared at the end of `OP_START_RINGS` or in
  `OP_ACT_FAIL`; while it is set every receive submit of ours is marked (thread, depth) and `probeRx` counts the
  completions inside one (`rx_cb_in_submit`, deepest `rx_cb_depth_max`), during the posting (`rx_cb_posting`), without
  our work loop's gate (`rx_cb_ungated`, `IOWorkLoop::inGate`) and off our work loop's thread (`rx_cb_off_loop`,
  `onThread`); the counts reach the page once at the end of the burst (`probeEnd`) and at each claim
  (`statusFresh`), and the teardown's log line prints them with `rx_cb_all`. Still done in the steady state: in
  `rxDone`, one increment of `fProbeAll` (a word of the service object next to `fK`, which `kmed_rx_done` writes in
  the same completion: no store to the shared status page, no barrier, no call) and one branch on `fProbeOn`; in
  `rxSubmitL`, one load of `fProbeOn` into a local and two branches on it. That is free against the rest of a
  completion (the family's getters, the log entry, a full barrier, the repost). Not looked at in the steady state: a
  completion without our gate, or nested (the bench counted none in 235,466). Not measured: the cost of the
  full fence in `rxDone` (between the receive log's count and the repost) and of the library's read barrier.
- **A ring short by k descriptors** (for the library). A ring-mode claim made while the peer sent, with the paths
  activated before the receive descriptors were posted, left k from 2 to 32 descriptors unposted on the bench: a
  window sized from the ring (ring - 1) instead of from the claim's own count overruns the peer once k > 8, the
  rings' slack. The library must size its receive window from the claim's true free count, `(rx_head - rx_tail) mod
  ring` of the answer, as `tbk4_quiet_start` does, and as `tbk4_ring_old` does when the answer gives descriptors (the
  eager claim's always does). A window derived from `ring_size` alone is right only where the process itself posted
  every descriptor of a fresh ring; with interface 4 the claim's answer is the count. A fresh claim without EAGER
  always answers the whole ring less one (k = 0, every frame that came in since the paths counted in it, the
  fallback's included).
- **Not done, by decision (second review).** N-2: a client's `stop()` never waits for a janitor pass
  inside a family call (one lane per position; the janitor calls the family only for an unowned lane; a
  client's `stop()` takes the position's lock only when it owns the lane); the reachable form was the
  lane's `stop()`, now bounded (N-1). N-4: a pass whose release of the service is the last one leaks the
  janitor's timer and its work loop's thread (`free()` does not remove the source from inside its own
  action); safe (cancelled, disabled, never called again; no instance held, an unload is not blocked).
  Whether the callout keeps its own references, so that `free()` could remove and release them there, is
  a question for the reader.
- **The bounds of termination.** 5 s for our gate, 5 s for a teardown on another thread and 5 s for a
  janitor pass inside the core are choices, not measurements: a teardown waits for its commands at most
  `RTBM_TD_WAIT_MS` (3 s) plus 30 ms and the family's synchronous deactivations. Past the gate's bound the
  service leaks itself (never freed, logged once): a replug then gets a new service. Only past a bound
  does a teardown or a position's end run after `stop()` returned, calling the family on objects of a
  link being terminated (kept alive by our retains); whether those calls fail cleanly then, and whether
  the family powers the per-port block off before its clients' termination has ended, is unknown (third
  review, T-1).
- **A remake on other wire hops** goes through `lcore_teardown_parked()`, whose log line says "torn down by
  root": the core's wording (the core is not ours to change); the shell logs the remake after it, only when the lane was taken down. If
  the janitor or an administrator removes the parked lane between the shell's look and that call, the
  call answers `-ENOENT`; the shell takes it as "the pair is free" and claims again, so the remake is not
  refused for it (third review, T-7).
- **A kept lane is present at every sleep** (third review, T-5). With KEEP a lane is parked between
  processes, so a sleep usually meets one: its receive commands (kernel-mediated) or its started rings
  (ring mode) stay up across the sleep, and it is torn down at the wake on the janitor's thread. If the
  family has not given the outstanding receive commands back across the sleep, the kernel-mediated
  teardown gives up: the service is then LEAKED and refuses every call until the link goes (a replug).
  This is W-8's case for a lane in use; a question for the first sleep trial (question B), not a fix now.
- **What the model tests do not reach** (the third review's section 7; only the C++ shell has these, and no
  user-level helper is written to imitate it). Kernel-mediated: `doKeep`'s Offline checks, the take
  conditions of `OP_K_TICK` and `OP_K_TAKE_JAN`, `kmedClaim`'s second try after TEARDOWN_FIRST with
  REMAKE, and the shell's two applications of `kmed_wake` (in `tdFreeL` and after the wake's
  compare-and-swap); `test_kmed.c` checks only that `kmed_wake` after a teardown that ran across a sleep
  turns LOST into STOPPED. Ring mode: the shell's writes of `keep_paths` (after a claim, on the failure
  path, in KEEP) are made by hand in `test_mac_ring.c`; its `shell_remake` reads the pending count with an
  index load (the shell uses the register-free walk), without the position's lock or `fClaimLock`, and
  only on exact hops (not "first free" with never-adopt); "a kept lane goes at a lost link" follows the
  wake's path (`shell_link_lost`, then the janitor), and `fini` covers `stop()`'s `lcore_pos_destroy`. Not
  modelled at all: the bounded gate (`runOpBounded`, `fGateLost`, `leakHold`), the bounded wait for a teardown (`OP_K_TEARING`), the
  core hand-over (`fInCore`, `fCoreToPass`) and its bounded poll, `ringLostAgain`, the start log line.
  The kernel-mediated posting (`postEarlyL`, `doActivate`'s paths, `startRingsL` and its tail) and `rxDone` are reached through
  copies of their kmed calls and submits in `test_kmed.c`'s model of the family (the paths: no frame lands before
  them; a refused queue start and a refused submit before them; the completions of frames that land when the paths
  come up run at once or after the claim; its sleep check as a flag), not through the C++; so are the probe's counts
  and its gate (a mirror of `rxDone`'s count and branch, `probeRx`, `rxSubmitL`'s marks, `probeEnd` and the page's
  writes: inside a submit is "the model's family runs it in the submit", never a real thread or gate query). The
  tests of the posting with the paths up run through the start fallback. The shell's refusal classes
  (`rtbm_submit_curable`) are modelled only as a knob (a refusal the paths may cure or not), and its
  `OP_ACT_FAIL` after a failed `OP_START_RINGS` as the model's `m_probe_end` on every way out. `publish()`, its lock and the janitor
  arming from `rxDone` are not modelled.
  Ring mode: the shell's EAGER fill is modelled by `sim_rx_fill` (a copy of `rtbm_hw_rx_fill`'s writes), the back
  end's fallback by the simulated `queue_needs_paths`.
- **The timer's cancel.** `cancelTimeout` promises that the action is not called again once it returns; the
  public header does not say whether it waits for an action already running. `stop` relies on it not
  waiting.

## 7. Decisions behind the present form, and their reasons

Each entry says what the code does and why; sections 3 to 6 hold the details.

**A claim keeps every frame of a peer that sends first** (kernel-mediated; found on the bench). A lane whose
claim dropped the completions that ran during its posting lived, when its peer was already sending, with fewer
receive commands (242 or 232 of 255 in rotation), and the library's early receive never engaged (each message
waited about 18 µs for the log): frame n of the log sat at descriptor n + 13, not n. So the lane stays SETUP
through the posting, and a completion that runs inside it is logged (status page, receive log) and its command
held by kmed (`KMED_RX_LOG_HOLD`); the posting loop (`kmed_rx_next`) hands out every command never posted, and the
held ones go back after SETUP from the claim's thread (`kmed_rx_tail`): no submit is made from inside the family's
submit while the lane is SETUP, and the posting always ends, the held commands being bounded by the lane's (the
reader's finding 3). A clean frame logged during the posting makes the claim end HEARD: it proves the peer's lane
is up exactly as one after the claim would, and R1 exists only until that proof. Staying SETUP rather than going
QUIET before the posting keeps sends refused until every command is posted and a refused submit an ordinary
failed set-up. Every receive command is counted before its submit and taken back if the submit is refused (also
in `rxDone`), so `rx_out` is right whether completions run inside the submit or after it. The loop stops (the
claim fails) between a sleep notice and its wake and once termination began, as completions are not posted again
then. The status page's `log_from_start` says 1 on a fresh lane whose receive log counts every frame from
descriptor 0 (entry n is the frame at descriptor n % ring size), and 0 on an adopted lane, once parked, after a
completion that was not clean (the reader's finding 2), after a refused submit, and after a command came back with
no frame during the claim. A full barrier separates the receive log's count from a completion's repost: the
library's early receive trusts a descriptor's address only while the count says the frame after it has not been
logged (its load of the address, a read barrier, then its load of the count: `phy/thunderbolt/macos/user/tb_link_macos.c`). For the
library: early receive only on a fresh lane whose page says `log_from_start` 1 (after a refused submit the ring
could have moved with no frame); the library's Mac link turns it off whenever the page says 0, and
`RDMANY_TB_EARLY_CHECK=1` shows a misalignment if one happens. Model tests: `t_posting_*` in `test_kmed.c`.

**A fresh claim posts the receive ring before it activates the paths, the last descriptor after them** (both
modes; found on the bench). A claim that activated its paths before its queues lost the frames that landed during
its posting: a ring-mode claim made while the peer sent lost 2 to 32 of 255 descriptors for the lane's life, and
the frames in them (`test_mac_ring` reproduces it in that order: tail 32, 31 of 63 descriptors given; in the
present order tail 0, 63 given, the peer's 40 frames from descriptor 0). With the paths last no frame can land
during the posting, so the defect is gone by construction, the paths-first fallback aside (section 6). The last
descriptor goes after the paths so that the credit grant its post makes under end-to-end flow control leaves on an
active transmit path. The ring-mode order ran on the bench (section 6, "The claim's order on the Macs");
kernel-mediated mode keeps the same order (`kmed_paths_on` at the end of the early posting, just before the
activation, so that kmed knows from when a completion may be a frame), its credit grant expected and not observed
(section 6). The eager claim writes its receive descriptors as the process would and answers their indexes (the
core's R4 needs a descriptor before the paths). A fresh ring-mode claim without EAGER answers `rx_tail` at the
ring's first descriptor whatever came in (section 6, "The paths-first fallback's window"). A ring-mode claim
answers IOError, which the library does not repeat, when the receive ring's software index after its start is not
where the kernel's posting begins, and when the core refuses the paths after the lane was made (`-EAGAIN`, never
met in the shell's order). Model tests: `t_claim_order`, `t_claim_peer_sending` (`test_mac_ring.c`).

**The paths-first fallback, and the commands the family gives back** (the independent read of the kernel-mediated
claim order, findings 1, 3 and 5, and its re-read's findings 1 and 2). Which refusals take the fallback, what is
held and posted again, and what is counted out of rotation (`RTBM_INFO_RX_SHORT`) are in section 6. Two rules of
the shell's own: a completion that is not one of the lane's commands is passed to kmed with no slot
(`RTBM_RX_SLOTS`), so that kmed's hold during the posting (slots below `post_n`) never holds, and the claim never
submits again, a command that may still be with the family (no family behaviour known reaches that path); and
`doActivate` runs `OP_ACT_FAIL` after any failed `OP_START_RINGS` (which is not reached once the service is
detached or leaked), so that `fBusy` and the probe never stay set. Model tests: `t_order_giveback`, `t_hold_calls`
(`test_kmed.c`).

**The probe stays, at no cost in the steady state** (the coordinator's performance item). The question it was
made for is answered (section 6: the family runs our receive completion inside our own submit only during a
claim's posting burst, at most one level deep). It looks further only during a kernel-mediated claim's posting
burst, and its words reach the page at the end of each burst and at each claim (`probe` = `RTBM_PROBE_CLAIMS`;
`rtbm_tool` prints them "as of the last claim"); what it still does in the steady state is free (section 6).

**The registry's state follows every change of state; its pending count is the last update's** (section 3,
"Status page and registry"): a `setProperty` per frame costs more than the frame, and a timer only for a
diagnostic property is not worth it while INFO and the status page are live.

**Checks off a Mac.** `make check` runs the model tests and also compiles the link core through the Mac kernel's
shim (`shimcheck`, against stand-ins for the few Mac kernel calls, with the C++ shell's include pattern),
compares the library's copy of the interface header byte for byte (`abicheck`), and checks `tools/rtbm_tool.c`
for syntax and types (`toolcheck`, against `tests/phy/thunderbolt/macos/toolstub/` off a Mac), so that none of them can drift unnoticed where
no Mac SDK is at hand.

**Untested systems attach by default** (the user's decision; section 6): a service attaches on every system and,
on one not in `rtbm_tried_on`, says so and asks for a report; the personality's `rdmany_tb Refuse Untested System`
refuses there.

**A lane changes hands clean** (the protection review of 2026-11-30: H4, its reverse M13, L15; section 3, "A lane
that changes hands"). A parked lane adopted as its previous owner left it would show the adopter that owner's
frames and, in ring mode, its device addresses (H4); a lane whose receive ring still points into the old owner's
registration would steer the next owner's peer's frames there (M13); a kept lane outlives its owner for whoever
claims next, a position-wide policy that is root's on Linux (L15). So a claim of a parked lane waits (Busy) for its
previous owner's transmit frames; kernel-mediated mode zeroes the buffers at the park, at each held command's
completion, in the sink and at the adoption, and clears the page's per-frame words (counters kept); ring mode
takes the link core's adoption clear through the back end's `buf_clear`, and a lane whose receive ring may write
outside its own buffer is never handed over; both buffers are zeroed at allocation; a park whose frames do not
move for 2 s is torn down (both modes); `RTBM_CLAIM_KEEP` and KEEP 1 are an administrator's, so a library run by
a user that is not an administrator with `RDMANY_TB_KEEP=1` has its claim refused (NotPrivileged). Model tests:
`t_laneclear`, `t_park_bound`, `t_keep_admin` (`test_kmed.c`), `t_laneclear_ring`, `t_rx_foreign_ring`,
`t_park_bound_ring` (`test_mac_ring.c`, whose lanes carry bytes and whose index read follows the back end's
window); `make laneclear-base BASE=<a tree of the sources without the clear>` builds them against those sources,
where they must fail.

**A released lane waits as a sink for the grace** (kernel-mediated; seen on the bench on 2026-12-01). An owner that
leaves with nothing of its own pending, and no keep, does not have its lane stopped at once: a frame the peer had in
flight, or sent before it learned of the owner's end, would find no receive command and wait at the peer for ever
(an AMD host was left with one frame pending on each of two lanes, drained only by a later claim's sink).
`kmed_release(k, now_ms, &next)` answers `KMED_ACT_GRACE`: the lane is PARKED with nothing pending for
`RTBM_RELEASE_GRACE_MS` (1000 ms, measured from the release: the same bound as the Linux module's
`keep_one_grace_ms`, so that both ends wait alike); the shell takes it as a park (the mappings go, `kmed_park_clear`
zeroes the buffers, the janitor is armed at the grace). What arrives meanwhile is the park's sink: given back
unread, its slot zeroed first (`kmed_sink_clear`, H4); a frame the sink takes costs the peer nothing, it left. At
the grace's end the janitor's tick tears the lane down (`kmed_tick`: AGAIN with the time left before it, whatever
else armed the pass), and one log line says so. A claim during the grace is never refused and never adopts: whatever
its geometry, the lane is torn down first (`KMED_CLAIM_TEARDOWN_FIRST`, as a remake) and the claim makes a fresh lane,
whose receive log counts from descriptor 0, so the new owner has the library's early receive; an adoption would turn
it off for that owner's life (the descriptor ring of a lane that changed hands is not mapped, H4), and a process that
opens the cable within a second of another's exit is the common case (a benchmark loop, an mpirun after another, a
restarted node). A frame that completed before the claim was sunk; one the peer still held lands in the fresh lane,
where the engine's session check drops it as a stray (the engine's scenarios of a stale frame at each point of a new
lane's set-up). A release in SETUP or under
the eager claim still tears down at once; one with frames of its own pending, or with keep, parks as R2 says.

Ring mode does the same through the link core (its `LCORE_GO_UNKEPT`: a position that keeps no lane holds a drained
lane as a sink for `keep_one_grace_ms` after its owner; a Mac position keeps no lane unless the claim asked
`RTBM_CLAIM_KEEP`), with the shell's `lcore_keep_one_grace_ms` set to `RTBM_RELEASE_GRACE_MS`, so both modes wait alike:
the same 1000 ms from the release, the same sink (given back unread into the lane's own slots, nobody owns it,
nothing pending), a claim of the same geometry during it gets a fresh lane, never an adoption (ring mode: the core
takes the sink down drained, then makes the lane anew: its rings, buffers, status page and id), the janitor tears it
down at the end (paths, then rings). A claim of OTHER wire hops during the grace gets a fresh lane too, so that no
claimant waits for the grace's end in either mode: the back end refuses it for room (the service holds one ring pair:
`lane_alloc` answers `-EBUSY`), and the shell, at a position that keeps no lane (`keep_paths` false, the previous
claim's `RTBM_CLAIM_KEEP` absent), takes the drained parked lane down (`remakeParked`, the REMAKE path's) and claims
again; kernel-mediated mode answers TEARDOWN_FIRST for any geometry. The shell ends the sink with the link core's
`lcore_end_sink` (only a drained sink of the release's grace: any other unowned lane, a kept one, is refused), which
tears it down as the grace's end does, says so in its own line ("the release's sink ended at a new claim during the
grace") and leaves the release's reason.
Model tests: `t_release_grace` and `release_grace()` (`test_kmed.c`), `t_release_grace_ring` and `grace_end()`
(`test_mac_ring.c`).

**The link core is the Linux module's, with the Mac's settings.** The extension compiles the Linux module's link
core in place (section 1), so that the extension and the module build one core. The parts of the core made for
AMD's routers or for the Linux module's own interface are, on a Mac, either off by a variable the shell defines
itself (so that the module's defaults cannot change the Mac's) or never reached:

1. **The last receive descriptor after the paths** (`rx_last_after_paths`): off (`lcore_rx_last_after_paths` 0,
   section 4). The core's option and the shell's claim order do one thing: a fresh lane's last receive descriptor
   shown to the controller after the paths, so that the credit grant its post sends under end-to-end flow control
   leaves on an active transmit path. Two ways to do it once, both run in the model (`t_rx_last_once`): the shell's
   order with the option off (kept), or the option on with the shell posting every descriptor before the paths. The
   first is kept because (a) the eager claim's form (the process owns the index, `lcore_kick`) is out of the core's
   reach, so the shell keeps its own order there in any case, and one order for both forms is simpler than two;
   (b) kernel-mediated mode (`kmed_rx_next`) keeps the same order outside the core; (c) the shell's order has run
   on Macs on the bench, the core's has not; (d) the shell's last post reaps what landed between the paths and
   itself and can answer HEARD at once, where the core's `lcore_paths` shows the last descriptor without a reap. Both
   on would write the receive index twice after the paths (slot ring-3 at `lcore_paths`, then ring-2 by the shell's
   post): two grants instead of one, harmless on the wire, and a core line that calls the first "the last".
2. **A cap on the lanes per position** (`lanes_max`): no cap (`lcore_lanes_max` 0, section 4). A service holds one
   ring pair anyway, and a cap would only change the answer a claim gets and stop the REMAKE claim and the
   first-free walk there (`t_lanes_max`).
3. **The stall detection, and a stall judged through another lane of the same owner**: off. `lcore_stall_ms` is 0
   (section 4: not before a bench says the stall happens on a Mac), so the judge never runs for an owned lane, and
   `lcore_owner_heard` is called only from it; a Mac position holds one lane, so no other lane of the same owner
   exists there. The janitor's store of `heard_ms` happens only on a parked lane it already looks at (frames
   pending), from loads it already made: no register access added.
4. **The automatic reset, and a reset reading that asks again**: unreachable. `lcore_reset_look` returns at its
   first test (`lcore_auto_reset` 0, and a Mac controller's `ops` is NULL); `lcore_reset_decide` runs only in the reset
   work (`lcore_ctl_reset_step`), which nothing on a Mac calls, and the shell never calls `lcore_pos_reset_clear`. A
   Mac's controller belongs to the system's own driver, and no Mac back end has a reset operation (section 4).
5. **restart_tx, keep_one, and HEARD with the peer's word**: off or not called (sections 4 and 5): the back end has
   no `tx_restart`, a Mac keeps a lane only where a claim asked for it, and CHECK calls `lcore_heard`.
6. **Interface 2 of the Linux module's `rdmany-abi.h`** (Linux's RDMA device: queue pair numbers given by the
   module, the region key `index << 18 | tag`, shared receive queues, object events, datagram counts): nothing of
   it is compiled into the extension beyond the constants the core uses. The core writes
   `RDMANY_TB_UVERBS_ABI_VERSION` (2) into its own status page, which on a Mac is kernel only; the shell's page and
   INFO carry `RTBM_ABI` 4. The Mac library's region keys are its own (`rdmany/include/rdmany/glue.h`,
   `RDMANY_VERBS_KEY_SHIFT` 18, the module's format); the extension's MEM_REG answers a registration id, not a key.
7. **R1's tie-break** (`lcore_tiebreak`, two ends that may both not send a lane's first frame): inert, the back end has
   no `peer_listens`. **The release's grace of a position that keeps no lane** (`keep_one_grace_ms`) is on: it is ring
   mode's grace (above, "A released lane waits as a sink for the grace").
