<!-- SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB -->
# rdmany_tb for macOS: notes for the author of the IOKit shell

The extension is `rdmany_tb.kext` 0.4.2, bundle `ai.maurienne.rdma-anywhere.tb`, interface 4
(`rdmany_tb-macos-abi.h`; the library builds against its copy `phy/thunderbolt/macos/user/rdmany_tb-macos-abi.h`, which
must be byte for byte the same: `make check` (abicheck) and `build.sh` stop when they differ). This directory holds what is written before the shell: the interface header,
the kernel-mediated rules (`kmed.h`, `kmed.c`), the Mac kernel's shim for the Linux link core
(`kshim.h`, `kshim.c`, `compat/linux/types.h`, `core_build.c`) and the user-level tests (`tests/`,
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
- Include path, in this order: this directory, `compat/`, `rdmany/sys/linux/kernel/` (for the
  shell's `linkcore.h`), `rdmany/sys/linux/uapi/`. The user-level model's directory
  (`tests/rdmany/linkcore/`) is never on it.
- Files of the Linux side the extension's build needs, by path (to plan a common place for them):
  `rdmany/linkcore/linkcore.c`, `rdmany/linkcore/linkcore.h`,
  `rdmany/sys/linux/uapi/rdmany-abi.h`. The tests also compile, in place,
  `tests/rdmany/linkcore/kshim.h` (still GPL-2.0-only; `test_mac_ring` needs it, the extension does not).
- `linkcore.h` compiles without `__KERNEL__`: its two Linux-only groups (the janitor's work item in
  `struct lcore_pos`; `mmap`, `regs_pfn`, `dma_dev` in `struct lcore_hw_ops`) are inside `#ifdef __KERNEL__`
  and drop out. Nothing blocks.
- The link core is `rdmany-module-next`'s, taken whole with the Linux module's directory, the kernel interface
  header and the core's model (0.4.2: at `ba20315`): one core for both systems, nothing of the Linux side
  changed. Its `u64` prints with `%llu`: the Mac shim's `u64` is `unsigned long long` (what `uint64_t` is on a
  Mac), so `make shimcheck` on Linux checks those formats too.
- What the core then takes from the Mac kernel (the undefined symbols of `core_build.o` built against
  `tests/phy/thunderbolt/macos/kstub/`): `IOMallocZero`, `IOFree`, `IOLog`, `snprintf`, `memset`,
  `memcmp` (and `memcpy`, inlined there); `kshim.c` takes `IOLockAlloc`, `IOLockFree`, `IOLockLock`,
  `IOLockUnlock`, `IOLockSleep`, `IOLockWakeup`. The rest is the shell's: the eight `rdmanyk_env_*`
  functions and the four variables the core declares.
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
(`kmed_idle()` false, or `pos->lanes` not empty).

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
| INFO 0 | `kmed_info()`, plus the values read at start from the retained port objects | the lane's fields read under the position's, the lane's and the bell's locks as `lcore_info` reads them, with no register access: the transmit pending count from descriptor memory while the kernel writes the descriptors, from what the back end saw at its last load or store of the index word once the process does (`lcore_info` itself, which loads the index word, only in the owner's CHECK). For an owner holding DESC that count is approximate: with BELL it rises at each store and falls only at a load (CHECK, orphan accounting, the release), so it may stay above the true count; the library does not act on it (its adoption wait runs once the lane is parked, where the descriptor walk answers, and its hand-over uses CHECK). A parked lane kept between processes shows `RTBM_CLAIM_KEEP` in `claim_flags`. `RTBM_INFO_PATHS_FIRST` (0.4.2) when a queue refused to start before the paths and the back end activated them first (0.4.1's order). Both modes: between a loss or a sleep notice and the lanes being told, a lane reads LOST |
| CLAIM 18 | `rtbm_claim_check(rq, ceiling, max_hop)` (queue flags and command modes other than an ordinary lane's, transmit flags 4, receive flags 0, transmit modes 2 and 2, receive modes unset, need the ceiling 2); `kmed_claim()` (KEEP with OLD refused; REMAKE never adopts: a drained parked lane is torn down first, one with transmit frames out answers ExclusiveAccess). Offline between a sleep notice and its wake. FRESH: make queues, buffers, commands (0.3.0's SETUP), allocate paths (exact hop, or first free from `geom.hop_start`), `kmed_set_hops()`, activate the paths outside the gate (0.3.0's `fBusy` kept; this order is kept in 0.4.2, section 6), start the queues, post the receive commands (`kmed_rx_posting(k, n)`, then while `kmed_rx_next(k, &slot)` names a command never posted: `kmed_rx_posted(k, 1)`, submit it through `rxSubmitL` (marked for the probe), `kmed_rx_unposted(k)` and the claim fails if refused; the loop stops, failing the claim, between a sleep notice and its wake and once termination began), `kmed_rings_started()` (QUIET, or HEARD when a clean frame came in during the posting), then the commands held during the posting go back from the claim's thread (`kmed_rx_tail`, oldest first; a refusal there is counted as a repost error and leaves that command out, the claim stands; nothing more is submitted once a sleep notice or termination came, the claim still stands and the lane ends at the wake or the stop). Any failure: `kmed_setup_failed()` then the teardown. ADOPTED: answer. TEARDOWN_FIRST: take and run the teardown, `kmed_teardown_done()`, claim again | `rtbm_claim_check()`; one ring-mode claim at a time (`fClaimLock`); exact hop: `lcore_claim(pos, rq, client, fresh = OLD or REMAKE flag, &ln, &adopted)` (the core's "never adopt": a drained lane nobody owns on the wire hops asked is taken down first, one with frames pending refuses); first free from N: the same for N, N+1, ... while it answers `-EBUSY` (`tests/phy/thunderbolt/macos/test_mac_ring.c`, `shell_claim_first_free`). Fresh: with the OLD flag `lcore_unlock_early(ln, DESC|REGS)`; `lcore_start(ln)` (the queues start, no path yet); without OLD, a ring whose software index is not the core's `krx.head` after the start (`ln->rx_sw_start`; the kernel's posting begins at `krx.head`, 0) is refused with a log line (IOError); the receive descriptors but the last: without OLD `postRx()` of receive slots 0 .. ring-3, with OLD `rtbm_hw_rx_fill()` of ring-2 descriptors from `ln->rx_sw_start`, each at its own slot, then `lcore_kick` (the core's R4 wants the index the process writes to have moved, and that process can post nothing before the claim returns); `lcore_paths(ln)` (the back end's `paths_on` programs the router now); then the last descriptor (slot ring-2, or the OLD fill's last and its kick), so that the credit grant its post makes (end-to-end flow control) leaves on an active path. The answer: with OLD the fill's indexes (the library takes them as they are: `tbk4_ring_old`); otherwise `rx_head` after the last post and `rx_tail` as it was before it (frames that came in between the paths and the last post, which that post's reap moves the kernel's `krx.tail` past and hears, are the owner's to read; the kernel's tail then leads the owner's by them, which nothing relies on: the owner gives them back through POST at `krx.head`, `t_claim_peer_sending`). `-EAGAIN` after the lane was made (R4 refusing the paths, never met in the shell's order) fails the claim with IOError, which the library does not repeat (it repeats Busy every 2 ms for 5 s, making and freeing a lane each time), and releases the lane. REMAKE still busy (a parked lane on other wire hops holds the ring pair): the shell reads that lane's pending count from the register-free snapshot and, if it is 0 and nobody owns the lane, `lcore_teardown_parked(pos, its hops)`, then claims again. After a claim, `pos->keep_paths` = the KEEP flag (one lane per position); then the loss and sleep flags are looked at again and, if either is set, the LOST and `regs_revoked` words and `fRegsGone` are written again. A failure after the claim: `keep_paths` cleared, `lcore_release(ln)`. Answer from the register-free snapshot (as INFO). The geometry passed: `tx_bytes` `RTBM_TX_BYTES`, `rx_bytes` `RTBM_RX_BYTES`, `chunk_bytes` `RTBM_CHUNK_BYTES`, `e2e`, `ring_size`, both hops (never 0: the core reads 0 as hop 10) |
| SEND 5 | `rtbm_send_frames()`; Offline between a sleep notice and its wake, NotAttached once termination began; `kmed_send(k, frames)`; slot busy as 0.3.0 (Busy); per frame submitted `kmed_tx_submitted(k, 1)` | Unsupported |
| ECHO 6 | as 0.3.0; an echo is sent only when `kmed_rx_done()` said LOG and `kmed_send(k, 1)` allows it | Unsupported |
| completions (work loop) | transmit: `kmed_tx_done()`, wake a teardown waiting when `kmed_drained()`. Receive: `kmed_rx_done(k, how, slot)` with how ABORTED for the aborted status, CLEAN for success (and no damage mark, if the family gives one), BAD otherwise (between a sleep notice and its wake, and once termination began, every receive completion is taken as aborted: nothing is posted again); LOG: log and post again; SINK: post again unlogged; LOG_HOLD (only inside the claim's posting): log, no echo, no submit (kmed holds the command; the claim posts it again once SETUP is over); DROP: neither. A repost is counted before its submit (`kmed_rx_posted(k, 1)`) and taken back if refused (`kmed_rx_unposted(k)`): the family may run completions inside the submit. 0.4.2: `rxDone` first counts the probe (section 6); every receive submit goes through `rxSubmitL` (its thread and nesting marked); the page's `log_from_start` follows kmed's after every completion (kmed clears it at any completion that is not clean); a change of kmed's state (`gen`, QUIET to HEARD) arms a janitor pass, which publishes the registry outside the gate | none (the queues are driven from outside) |
| MAP 19 / UNMAP 20 | `rtbm_map_check(type, mode, state, unlock, &ro, &uncached)`; `createMappingInTask(task, 0, kIOMapAnywhere | kIOMapUnique | cache mode | read-only)` in the caller's task, which must be the owner's; keep the map, one per type; the descriptor memory from the family's `copyDescriptorMemory` (gated, as 0.3.0) | the same; descriptor rings and register pages from the objects the back end took from `copyDescriptorMemory` and `copyDeviceMemory` at `rings_start` (`kIOMapUnique` gives each mapping a private object); refused once the link went, between a sleep notice and its wake, and once the back end's flag is set |
| POST 21 | Unsupported | Offline between a sleep notice and its wake; `lcore_post(ln, ring, count, entries)`; the lane's state after the call in the optional scalar output (`struct rtbm_post_entry` has the layout of `struct rdmany_tb_post_entry`) |
| UNLOCK 22 | ROUTER only: an administrator, and `rtbm_unlock_check()` (the personality's switch) | the same for ROUTER; DESC and REGS: `rtbm_unlock_check()`, then `lcore_unlock(ln, bit)` unless the level is held already (the old behaviour holds both from the claim: Success without asking the core); DESC's answer carries the buffers' device addresses |
| BELL 23 | Unsupported | `lcore_kick(ln, ring, index)`; NotPermitted once REGS is held (the process stores the index words itself) |
| MEM_REG 11 | Unsupported | `rtbm_reg_check(count, total, len, limit_mb)`; 0.3.0's wiring and mapping (one range) |
| MEM_UNREG 12 | | the id is freed at once; `lcore_orphan_add(ln, &reg->orphan)`: true, release the wiring in `orphan->release()` (called with the lane's lock, maybe the position's: it must take neither, nor call the core); false, release it now, unless the back end's flag is set (the core's count was then made without register access): kept until the lane has stopped |
| TEARDOWN 24 | administrator check; Offline between a sleep notice and its wake (tested inside the gate); `kmed_admin_teardown()`; OK: take, run, done | administrator check; find the unowned lane's hops under `pos->lock`; `lcore_teardown_parked(pos, hop_out, hop_in)` |
| REVOKE_REGS 25 | Unsupported | status page `link_alive = 0`, `regs_revoked = 1`; unmap the owner's register-page maps; from then on POST, BELL and UNLOCK answer Offline for that owner |
| CHECK 26 | `kmed_info()`. Both modes: Offline at once, nothing read, between a sleep notice and its wake and once termination began (the lane is LOST then, as INFO says) | `lcore_heard(ln)`, `lcore_info(ln)` (the one INFO-like reading that loads the index word: the owner's call), and the back end's raw loads of both index words under `ln->bell` (only while the link is up) |
| KEEP 27 | the owner; in 0 or 1; Offline between a sleep notice and its wake and once termination began; gated `kmed_set_keep(k, keep)` (NotPermitted for keep on an OLD lane, Offline when the lane is not set up or running) | the owner; keep on an OLD lane NotPermitted; `pos->keep_paths` = keep under `pos->lock`. Both modes: the client's claim flags and the page's `claim_flags` follow |
| 13..17 router | as 0.3.0 but outside the service's gate (as a claim's path activation), behind the ROUTER unlock (an administrator and the personality's switch); the paths belong to the client and are closed at its release; NotAttached once termination began, Offline between a sleep notice and its wake | the same |
| close / death | remove the owner's maps (register pages first; at a death release them); under the gate `kmed_release(k, &next)`; forget keys, close its router paths. PARK (frames out, or the lane kept): arm the janitor at `next` (`kmed_release` gives 50 ms for every park; for a kept lane with nothing out the first tick then gives 0: no further pass). TEARDOWN: take, run, done; NONE: if `kmed_teardown_due()`, take, run, done; neither is taken between a sleep notice and its wake (the wake takes it). Close is idempotent | status page `link_alive = 0`; unmap the register-page maps, then every other map (release them at a death); `lcore_orphan_add()` for each registration, those it declines released only after `lcore_release` returns; forget keys and router paths; then `lcore_release(ln)`, which parks the lane with its paths when `pos->keep_paths` is set and nothing is pending (the core takes no mapping back at a release: `test_mac_ring.c`, `t_release_pending`). Idempotent |
| janitor | an `IOTimerEventSource` on a work loop of the janitor's own (never the lane's: a teardown it runs waits for completions on the lane's); each arming holds a retain of the service, given back at the end of its pass. Gated `kmed_tick(k, &next)`: AGAIN, re-arm; TEARDOWN, take and run it (not once termination began, not between a sleep notice and its wake), marked as the janitor's (`fJanTear`, for the log only); stop() waits for it at most 5 s, from outside the gate; NONE for a kept lane with nothing out | `next = lcore_pos_janitor(pos)` under an "in core" flag (`fInCore`, set under `fJanLock` only while termination has not begun); if stop() handed the position's end over past its 5 s poll (`fCoreToPass`), the pass ends the position itself when the core returns (`lcore_pos_peer(pos, false)`, `lcore_pos_destroy(pos)`); re-armed when not 0; then mirror the lane's state from the register-free snapshot |
| willTerminate (lost link) | only the protective steps, which wait for no thread that may be inside a call into the family: the terminating flag; status page `link_alive = 0`; the back end's flag set under `rtbm_hw.lock`; the owner's register-page maps removed under `fMapLock`; the page's state LOST (and `regs_revoked` in ring mode) | the same |
| stop | waits for work on another thread that may be inside a call into the family, each wait bounded, and past the bound leaves the work to that thread: unless a thread is stuck, the family calls for a parked lane end inside `stop()`, as at 0.3.0, and the termination thread always goes on. Once termination began the first acquisition of the gate by every gated operation is bounded: `attemptAction`, retried for at most 5 s (`RTBM_TERM_GATE_MS`); past it the service retains itself for good (logged once) and what needs the gate is given up. Not bounded: taking the gate again after a `commandSleep` inside `stop()`'s own teardown (`OP_TD_BEGIN`, `OP_TD_WAIT`: 0.3.0's measured shape; no other thread runs a teardown then), and `OP_TD_BEGIN`'s wait for `fBusy` (set only by a claim in flight, which the lane's `stop()` never meets). The lanes told first (gated `kmed_link_lost(k, RTBM_END_PEER)`); the sleep notice removed; the janitor stopped without waiting for a pass (cancelled, disabled, the arming's retain given back); if `kmed_teardown_take()`, run the teardown and `kmed_teardown_done()`; a teardown on another thread, the janitor's included, is waited for from outside the gate: a gated read of `tearing` (`OP_K_TEARING`), each one through the bounded try, 1 ms apart, at most 5 s (`RTBM_DETACH_WAIT_MS`); this thread never sleeps on the gate for it, so it never has to take the gate back from the janitor's `tdFreeL`, which releases family objects under it (third review, T-8); then `OP_DETACH` only sets the detached flag; past the bound the teardown finishes later (the janitor's pass or the client holds a retain: the service and its family objects outlive it). An owner whose client's stop has not run (retained under the map lock) is released on its behalf: close will not come after termination began | first, a janitor pass inside the core (`fInCore`, read under `fJanLock` after the terminating flag is set) is polled every 1 ms for at most 5 s (`RTBM_DETACH_WAIT_MS`); only past that is the position's end left to it (`fCoreToPass`: the pass runs `lcore_pos_peer(pos, false)` and `lcore_pos_destroy(pos)` when the core returns). Otherwise `lcore_pos_peer(pos, false)`, `lcore_pos_detach(pos)`, `lcore_pos_destroy(pos)`. The janitor stopped as in the other mode; then, for an owner that has not closed, its release on its behalf, which takes the position's lock without a bound: a lane with an owner is never one the janitor calls the family for (one lane per position) |
| sleep notice (priority client) | always acted on, even before the previous wake's work ran: the sleep word's asleep bit set and its generation advanced, then the protective steps of `willTerminate` (no gate, no lock of the core, no family call); acknowledge. Until the wake: sends refused, receive completions not posted again, a decided teardown not taken | the same; CLAIM, POST, BELL, UNLOCK of DESC or REGS and MEM_REG answer Offline; janitor passes deferred |
| wake | the janitor runs the wake's work, only if no newer sleep was noticed: the lanes told (gated `kmed_link_lost(k, RTBM_END_HOST)`), the decided teardown taken (marked as the janitor's) and run, `kmed_wake()`, and `kmed_wake()` again after the sleep word is cleared; a teardown that was running across the sleep applies `kmed_wake()` itself when it ends if the service is awake (`tdFreeL`), so the service does not stay LOST; awake again only by a compare-and-swap of the sleep word, which a newer notice would have changed | `lcore_pos_peer(pos, false)` (the lanes lost), then `lcore_pos_peer(pos, true)`. A lane lost at the sleep has kept its rings started, its paths active and its buffers mapped for the controller (no register access, its owner's register-page maps removed); it goes at its owner's release, or at the janitor's next pass if parked, or at the service's stop |

**A lane kept between processes, and a fresh end.** `RTBM_CLAIM_KEEP` (off by default, refused with
`RTBM_CLAIM_OLD`): at the owner's release the lane, its rings and its paths stay even with nothing pending;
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
can adopt it in between, and claims again. A remake that does not ask OLD gets interface 4's behaviour
(the kernel posts the receive descriptors); one with OLD gets interface 3's. A remake across modes (a
kept lane of the other mode) answers ExclusiveAccess, as any claim of the other mode.

**Status page and registry.** After each call and each janitor pass the shell writes the interface-4 words:
kernel-mediated from `kmed_status()` (plus `unlock`, `regs_revoked`, written by the shell); ring mode from
the register-free snapshot (state, unlock, tx_pending, reason) and the core's own page (`sunk`, `posts`, `tx_posted`,
`rx_posted`, which the core keeps in a kernel-only page the shell copies from). The probe's words (`probe`,
`rx_cb_*`, 0.4.2) are the service's counts since it started, written at each receive completion and again
after a fresh page is cleared at a claim. At a lost link the
shell's page says LOST and PEER: `lcore_pos_destroy()` writes DESTROYED and HOST into the core's page
(`t_link_loss`), which the shell does not copy after the loss. `link_alive` is set to 1 only at a claim,
and looked at again against the loss and sleep flags after the write. Likewise the LOST state, its reason
and `regs_revoked`: after every write of the page's words (a ring-mode claim's fresh page, each ring-mode
refresh, each kernel-mediated status), behind a full fence, the flags are looked at and, if either is set,
those words (and, in ring mode, `fRegsGone` and the reason) are written again; the notice sets its flag
before it writes, so one side always sees the other. The registry properties (state,
transmit pending) are updated by `publish()`, outside the gate and every lock of the core, under its own leaf lock
(`fPubLock`, which serialises the page's read and the two `setProperty`): the state at every change of it (0.4.2:
kmed's `gen` is compared too, and a QUIET to HEARD in a kernel-mediated completion reaches `publish()` through the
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
  `OP_TD_BEGIN`'s wait for a claimer's `fBusy`, are not bounded (the first is 0.3.0's shape, with no other
  thread running a teardown; the second needs a claim in flight, which the lane's `stop()` never meets). The release on an owner's behalf takes the position's lock: an owned lane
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
| `lcore_stuck_ms` (variable) | 0 in this version: no verdict on a Mac controller (a suspicion is still logged) |
| `lcore_stall_ms` (variable, 0.4.2) | 0: no stall verdict (`lcore_stall_look`, made for AMD's routers). With 0 the janitor makes no load of an owned lane's index words (section 5 lists who loads them: an owner's calls, a fresh lane's start, a claim on its wire hops); a lane parked with frames pending is still looked at every 500 ms, by the loads the janitor already made there. A Mac value above 0 would add those loads for owned lanes every 250 to 500 ms: not before a bench says the stall happens on a Mac |
| `lcore_restart_tx` (variable, 0.4.2) | 0: never. The back end has no `tx_restart`, without which the core restarts no ring whatever the variable says; `pos->restart_tx` stays false (zeroed position) |

Position fields the shell sets before the first claim: `present = true`, `send_first = true`,
`keep_paths = false`, `revive = false`, `drop_pending = false`, `max_hop_out = max_hop_in` = the link's
"Max Hop ID", `local_uuid` and `remote_uuid` = the family's published "Domain UUID"s (local node and
link), `where` = a short text with no address (lane port and channel). One `struct lcore_ctl` per
controller, owned by the module and outliving its positions (`lcore_ctl_init(ctl, name, false)`,
`lcore_pos_attach(pos, ctl)`), named without an address.

## 5. The hardware functions (`struct lcore_hw_ops`) over the family's queues

The order of the family's calls at a claim is the core's from 0.4.2: the queues started (`rings_start`), the receive
descriptors written, then the paths activated (`paths_on`); 0.4.1 activated the paths in `rings_start`, before the
queues, and lost the frames that landed during the claim's posting (section 7). If a queue refuses to start before
its paths are active (not run on the Macs before 0.4.2), `rings_start` activates them first and starts it again
(0.4.1's order, logged, `RTBM_INFO_PATHS_FIRST`), and `paths_on` then has nothing left to do. At the end the
installed extension's order stays: the queues stopped, given back, then the paths deactivated (`rings_stop`).

What the 0.4.2 core asks of a back end and of its environment, and the Mac's answer: `tx_restart` (optional,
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
| `lane_alloc(ln)` | `-EBUSY` if the service's ring pair is held. Create and allocate both queues on the service's work loop as 0.3.0's SETUP does, with queue flags 8 and 8 ("driven from outside"), ring size `ln->ring_size`, end-to-end flow control from `ln->e2e` (the receive ring's credit hop is the transmit ring), frame masks 0x2 / 0xC, type 2, 4 KiB frames; no commands. Create and allocate (not activate) the two paths with exact hops: transmit host-interface ring hop to lane `{ln->hop_out}`, receive lane `{ln->hop_in}` to the receive ring hop; a refusal of the exact hop is `-EBUSY` (the shell's first-free search goes on). Allocate the buffers (`ln->tx_chunks * ln->chunk_bytes`, `ln->rx_chunks * ln->chunk_bytes`, 16 KiB aligned, shared with user space) and map each for the controller through the ring's mapper as one range. Set `ln->tx_ring`, `ln->rx_ring` (the queues' hop IDs). Do not set `ln->ktx.d` / `ln->krx.d`: the descriptor memory exists once the rings started. May sleep (position's lock held) |
| `lane_free(ln)` | release queues, paths, the buffers' device mappings and the buffers; also when `rings_start` never ran |
| `rings_start(ln)` | start the receive queue, then the transmit queue (0.4.2: no path yet; a refused start with no path active: the paths activated first and the start tried again, `pathsFirst`); then map for the kernel, explicitly cached or not, the two descriptor memories (`copyDescriptorMemory`) and the two register pages (`copyDeviceMemory`, `kIOMapInhibitCache`); set `ln->ktx.d`, `ln->krx.d`; read the rings' control words (+0x10, +0x14) for INFO; clear the back end's last-reported indexes. A failure undoes what it did and returns an error (the claim fails; F1 refused shows here). The core then loads the receive index word once, under the bell (`rx_sw_start`, R4) |
| `rings_stop(ln)` | stop the receive queue, then the transmit queue; let 30 ms pass (0.3.0); remove the kernel's views of descriptor memory and register pages; give the queues back; deactivate and deallocate the receive path, then the transmit path. With the link gone the same calls (they complete with the link down) and no register access of the back end's own. When it returns the controller must touch no buffer of the lane (the core releases orphans right after): whether a queue's stop guarantees it is question C |
| `paths_on(ln)` | 0.4.2: `-ENETDOWN` once the back end's flag is set; activate the receive path, then the transmit path (synchronous), those not active yet (none after the fallback). 0 or `-EIO`; what was activated stays so and `rings_stop` deactivates it (the claim fails and releases the lane: `t_claim_order`). Called by the core under the lane's lock only, once the receive ring has a descriptor (R4) |
| `paths_off(ln)` | nothing: `rings_stop` deactivates them after the queues. Return 0 |
| `peer_back(ln)` | none (NULL): a Mac service ends with its link, and the position policy `revive` is false |
| `idx_read(ln, tx)` | under the bell, or the lane's lock alone (`lcore_tx_pending`, `lcore_settle`, the orphans' accounting); the back end takes its own `rtbm_hw.lock` around each access. Once the back end's flag is set: no register access; both halves equal to the controller's half reported last (nothing pending: the frames die with the link and the core lets the lane go at once; and no progress, so that no orphan is released on this answer: they go when the rings stop). Otherwise one aligned 32-bit load at +0x08 of the kernel's view; keep its software half; report as the controller's half the earlier of the index and the first descriptor, among the `RTBM_IDX_WINDOW` (8) just behind the index, that carries the posted bit without the done mark; the window never reaches the positions beyond the software's published index (where a writer may have written descriptors it has not published). The index may lead the done marks by one or two positions for an instant and lag them by more: the core never counts "nothing pending" while a descriptor the controller holds lacks its mark, and a lag only makes the count high for an instant (`t_index_lag`). A walk from the half reported last is not used: when the process drives the ring that start is stale by more than a turn |
| `idx_write(ln, tx, word)` | once the back end's flag is set: nothing. Otherwise one aligned 32-bit store of the whole word at +0x08 (the core writes the controller's half as 0); keep the transmit ring's software half (for the register-free pending count) |
| `slot_addr(ln, tx, slot)` | the buffer's device address + `slot * 4096` |
| `iommu(pos)` | `RDMANY_TB_IOMMU_TRANSLATED` |

The back end's flag is set first, at `willTerminate` and at the sleep notice, under `rtbm_hw.lock` alone (the
lock every register access takes; no core lock), well before the lanes are told (`lcore_pos_peer(pos, false)`,
at `stop` or at the wake). The index words are loaded only while the link is up, and only by: an owner's
close or death (the core's release), the janitor's pass on a parked lane, the owner's CHECK, MEM_UNREG and
release (the orphans' accounting), a fresh lane's start (the core's `lcore_start`: the receive word, once, R4),
any ring-mode claim on the wire hops of an existing lane, owned or parked (the 0.4.2 core's `lcore_claim` loads that
lane's transmit word once, `lcore_left_say(old, lcore_tx_pending(old))`, before it adopts it, takes it down or refuses
the claim: so an owner's transmit word can be loaded by another process's claim, not only at the owner's own calls;
a load, which changes nothing but the back end's register-free snapshot), and a claim that takes a parked lane
down before making a fresh one (REMAKE, at trust ceiling 1 or more, or OLD: the core's fresh path, `lcore_stop_hw`,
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
  commands cannot do. Harmless where the end may send first (a Mac).
- **The janitor's pace** differs between the modes: kernel-mediated slows to 1 s after a second with no
  completion; the core stays at 50 ms while anything is pending.
- **Sleep.** Between the notice and the sleep the shell makes no call into the family of its own in
  kernel-mediated mode (sends refused, completions not posted again, teardowns left to the wake). In ring
  mode an owner that closes then still runs the core's release, which calls the family (rings stopped,
  paths deactivated), and a claim whose rings fail to start undoes them; a janitor pass already running
  when the notice comes is not stopped. Whether those calls are safe then is question B.
- **The wake notice** (`kIOMessageSystemHasPoweredOn` to a priority client): if it never comes, the service
  stays asleep (claims refused) until the link goes.
- **The claim's order on the Macs (0.4.2, not run yet).** Ring mode now starts the queues before the paths are
  active, writes the receive descriptors, then activates the paths (the core's order; Linux's on AMD and Intel).
  Two things only a bench can say. (a) Whether the family starts a queue whose paths are not active: if it refuses,
  the back end falls back to 0.4.1's order for that lane (log line, `RTBM_INFO_PATHS_FIRST`), and the defect of
  section 7 comes back for it. (b) End-to-end flow control (the library's default, e2e 3): the receive ring's
  credit grants travel on this end's transmit path, so a grant sent while the descriptors are written, before the
  paths, may be lost. The USB4 host interface sends a grant each time descriptors are added and again every
  tE2ERate (1 ms to 1 s, in the USB4 specification), with an absolute count, so a lost one is made
  good by the next: at worst the peer's first frame waits up to tE2ERate. Look at the first exchange after a fresh
  ring-mode claim (its time against 0.4.1's); a stall of seconds would say otherwise. 0.4.2 posts the last
  receive descriptor after the paths (the OLD claim: fills and kicks it after them), so a grant leaves on an active
  path at the claim whatever the controller's resend: two fresh ends no longer each depend on the other's resend.
- **A queue started before its paths whose control words do not say valid** (or lack the flow control asked) is
  taken as a refused start: the paths are activated first (0.4.1's order, `RTBM_INFO_PATHS_FIRST`) and the words read
  again, rather than read again after `paths_on`, so that nothing is stored into a ring's register page (the
  descriptors' index) before its words say the controller runs it. Still not valid then: the claim fails, as at
  0.4.1; a restart of the queues with the paths up is not tried.
- **Not now: a cap on nesting inside the family's submit** (the reader's finding 4: a completion that runs inside
  our submit reposts from inside it, and so on). It waits for the probe's `rx_cb_depth_max` on the bench.
- **Kernel-mediated mode keeps 0.4.1's order** (paths activated, then queues started and commands posted), on
  purpose. Whether the family accepts a receive command's submit before the path is active is not in our sources;
  a refusal would break the mode that passes its ladder today, for a gain kernel-mediated mode does not need:
  frames that land during its posting are not lost (0.4.1 logs them and posts their commands again, 0.4.2 ends the
  posting whatever the peer sends). Keeping it also keeps the probe's best reading: a claim made while the peer
  sends is where completions inside our own submit show (`rx_cb_posting`, `rx_cb_in_submit`). If ring mode's
  queue start before the paths runs, the reorder is a small change: OP_START_RINGS (queues, every command never
  posted, SETUP kept, `fBusy` kept), the paths activated outside the gate, then a new gated step that posts the
  held commands' tail and ends SETUP (the completions during the activation are held, as during the posting).
- **Does the family call our receive completion inside `tb_ReceiveQueue_submit`?** (open; 0.4.1 and 0.4.2 are correct
  either way). 0.4.2 measures it: every receive submit of ours is marked (thread, depth); `rxDone` counts the
  completions that run inside one on the submitting thread (`rx_cb_in_submit`, deepest `rx_cb_depth_max`), during a
  claim's posting (`rx_cb_posting`), without our work loop's gate held (`rx_cb_ungated`, `IOWorkLoop::inGate`), and
  off our work loop's thread (`rx_cb_off_loop`, `onThread`: a claim's thread counts here). Status page words since
  the service started, a log line at each kernel-mediated teardown, `rtbm_tool hold` and `sink` print them. Reading:
  `rx_cb_in_submit` above 0 answers yes (and the steady-state repost from a completion then nests: the depth says
  how deep); 0 after a claim made while the peer sent, with `rx_cb_posting` 0 too, says they were queued.
  `rx_cb_ungated` above 0 would be a fault of its own: our completions touching kmed without our gate.
- **A ring short by k descriptors** (for the library's agent; 0.4.1's ring-mode claims made while the peer sent
  left k from 2 to 32): a window sized from the ring (ring - 1) instead of from the claim's own count overruns the
  peer once k > 8, the rings' slack. The library must size its receive window from the claim's true free count,
  `(rx_head - rx_tail) mod ring` of the answer, as `tbk4_quiet_start` does, and as `tbk4_ring_old` does when the
  answer gives descriptors (0.4.2's OLD claim always does). A window derived from `ring_size` alone is right only
  where the process itself posted every descriptor of a fresh ring (interface 3's `tbk_ring_setup`); with
  interface 4 the claim's answer is the count. 0.4.2's claims answer the whole ring less one (k = 0, frames that
  came in after the paths counted in it) unless the fallback of 0.4.1's order ran (`RTBM_INFO_PATHS_FIRST`), when k
  may again be above 0.
- **`phy/thunderbolt/macos/user/tbdirect_abi.h` against the prototype's `TBDirectShared.h`** (for the library's agent;
  the prototype is not part of this tree). The library's copy lacks selectors 13 to
  17 (CFG_READ, CFG_WRITE, PORTS, PATH_OPEN, PATH_CLOSE: the router calls, behind `TBD_UNLOCK_ROUTER`), not only 13
  to 15, and with them `TBD_MAX_PATHS`, `TBD_PATH_NO_FLOWCTL`, `TBD_PATH_ACTIVATE`, `struct tbd_port` and
  `TBD_VERSION`. The library does not need them: it calls 0 to 12 under interface 3 and interface 4's `RTBM_SEL_*`
  otherwise, whose header has the same router calls at the same numbers (13 to 17). Its head says "keep the two in
  step": either copy those definitions over (additions only, no code change) or say that the copy holds only what
  the library calls. Not changed here (`phy/thunderbolt/macos/user/` is the library's).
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
- **What the model tests do not reach** (third review, section 7; only the C++ shell has these, and no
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
  0.4.2's posting loop and its tail (`startRingsL`) and `rxDone` are reached through copies of their kmed calls and
  submits in `test_kmed.c`'s model of the family (its sleep check as a flag), not through the C++; so are the
  probe's counts (a mirror of `probeRx` in the model: inside a submit is "the model's family runs it in the submit",
  never a real thread or gate query). `publish()`, its lock and the janitor arming from `rxDone` are not modelled.
  Ring mode: the shell's OLD fill is modelled by `sim_rx_fill` (a copy of `rtbm_hw_rx_fill`'s writes), the back
  end's fallback by the simulated `queue_needs_paths`.
- **The timer's cancel.** `cancelTimeout` promises that the action is not called again once it returns; the
  public header does not say whether it waits for an action already running. `stop` relies on it not
  waiting.

## 7. Changes after 0.4.0

**0.4.1: frames that come in while the claim posts the receive commands** (kernel-mediated; found on the
bench with 0.4.0). A lane claimed while its peer was already sending lived with fewer receive commands
(242 or 232 of 255 in rotation) and the library's early receive never engaged (each message waited about
18 us for the log): the first frames filled the first commands while the later ones were being posted;
their completions ran in SETUP, `kmed_rx_done` answered DROP, and `rxDone` neither logged them nor posted
their commands again. Frame n of the log then sat at descriptor n + 13, not n. 0.3.0 logged and posted
again every clean completion whatever its state, and kept early receive.

The fix: the lane stays SETUP through the posting, and a completion that runs inside it is logged (status
page, receive log) and its command held by kmed (`KMED_RX_LOG_HOLD`); the posting loop (`kmed_rx_next`)
posts held commands again before any new one, so no submit is made from inside the family's submit, and
SETUP ends (`kmed_rings_started`) only once every command is with the family. A clean frame logged during
the posting makes the claim end HEARD: it proves the peer's lane is up exactly as one after the claim
would, and R1 exists only until that proof. Staying SETUP rather than going QUIET before the posting keeps
sends refused until every command is posted and a refused submit an ordinary failed set-up. Every receive
command is counted before its submit and taken back if the submit is refused (also in `rxDone`), so
`rx_out` is right whether completions run inside the submit or after it. The loop stops (the claim fails)
between a sleep notice and its wake and once termination began, as completions are not posted again
then; a peer that fills a descriptor in every submit is cut off by a bound (`KMED_POST_EXTRA`), the claim
then answering Busy. The status page's `log_from_start` (the reserved word before, read 0) says 1 on a
fresh lane: the page starts at 0 at the claim before the rings start, and from 0.4.1 every completion is
logged, so log entry n is the frame at descriptor n % ring size; it reads 0 on an adopted lane, once
parked, after a completion that was not logged, and on 0.4.0. The library (`tbk4_open`) now keeps early
receive on for a fresh lane whose page says so even when its count at the open is above 0; it still
starts at that count (frames logged during the claim are not handed out, as with 0.4.0) and still turns
early receive off on an adopted lane. Model tests: `t_posting_*` in `tests/phy/thunderbolt/macos/test_kmed.c`.

**0.4.2** (not built on a Mac; never loaded). In five commits on `rdmany-macos-042-kext`:

1. The link core at `rdmany-module-next`'s head (`ba20315`), taken whole with the Linux module's directory, the
   kernel interface header and the core's model: one core for both systems (R4, `heard` cleared before the
   paths, the stall look, restart_tx, the peer's word with HEARD; section 5 says what the Mac answers to each). The
   Mac side: `lcore_stall_ms` 0, `lcore_restart_tx` 0, no `tx_restart`, `u64` as `unsigned long long` in the shim.
2. Ring mode posts the receive ring before it enables the paths: the bench's 0.4.1 defect (a claim made while the
   peer sent lost 2 to 32 of 255 descriptors for the lane's life, and the frames in them) is gone by
   construction, the fallback aside (section 6). The OLD claim writes its receive descriptors as the process would
   and answers their indexes (R4 needs them before the paths). `test_mac_ring` reproduces the defect with 0.4.1's
   order (tail 32, 31 of 63 descriptors given) and shows 0.4.2's (tail 0, 63 given, the peer's 40 frames from
   descriptor 0).
3. Kernel-mediated: the claim's posting always ends (the commands never posted go first, those the peer's frames
   filled meanwhile after SETUP, `kmed_rx_tail`; 0.4.1's bound and its Busy, which the library read as "held by
   another process", are gone), and `log_from_start` is cleared at any completion that is not clean (the reader's
   findings 3 and 2).
4. The registry's state at every state change (kmed's `gen`; QUIET to HEARD through a janitor pass), the pending
   count documented as "at the last update"; the probe of where the family runs our receive completions (status
   page words, a teardown log line, `rtbm_tool`).
5. Version 0.4.2 everywhere; the library's copy of the interface header checked by `make check` and `build.sh`.

Interface: still 4, changed compatibly. New, all read 0 from 0.4.1: INFO's flag `RTBM_INFO_PATHS_FIRST` (64), the
status page's probe words (`probe` .. `probe_reserved`, offsets 208 to 239, `reserved` now 2 words). Changed
behaviour a library sees: a kernel-mediated claim no longer answers Busy for a peer that sends through the posting;
a ring-mode claim with `RTBM_CLAIM_OLD` answers `rx_head != rx_tail` (0.4.1's library takes such descriptors as
they are, `tbk4_ring_old`; a library that ignored the answer and posted from index 0 would write over descriptors
already posted, the same ones at the same slots, harmless unless a frame had landed in one between the claim and
its posting). 0.3.0's library speaks interface 3, which this extension does not serve (as 0.4.0 and 0.4.1).

Model tests (Linux, cc, warnings as errors): `test_kmed` 2803 to 2930 checks, `test_mac_ring` 281 to 494,
`shimcheck` builds, `abicheck` passes; the core's own model (`tests/rdmany/linkcore`) 640 on the old core, 1830 on the
merged one.

**0.4.2, second round** (after an independent read of the merged branch `rdmany-macos-042`; not built on a Mac): the
last receive descriptor after the paths, in both claim forms (a credit grant on an active path); an `-EAGAIN` after
the lane was made answers IOError (not repeated by the library); a fresh kernel posting refused when the ring's
software index is not 0 after its start; a ring started before its paths whose control words do not say valid takes
the paths-first fallback; a store barrier between the receive log's count and a completion's repost (the library's
early receive, with a read barrier between its loads of the address and of the count, `phy/thunderbolt/macos/user/tb_link_macos.c`);
`tools/rtbm_tool.c` compiles again (two strings had real line ends, a function was used before its definition),
and `make check` now syntax-checks it (`toolcheck`, against `tests/phy/thunderbolt/macos/toolstub/` off a Mac). Model tests: `test_kmed`
2930, `test_mac_ring` 494 to 610.
