# AGENTS.md — Guide for AI Agents

This handbook gives coding agents and LLMs everything needed to understand,
build, test, install, and use **rdma-anywhere** safely. Repository-specific
contributor rules also appear in [`CLAUDE.md`](CLAUDE.md) and
[`CONTRIBUTING.md`](CONTRIBUTING.md).

## 1. Mental Model & Architecture

`rdma-anywhere` is a **universal, unified RDMA stack across operating systems
and CPU architectures**. Rather than being tied to a single OS, CPU, or cable
technology, it layers standard RDMA APIs over a portable software transport
engine and pluggable physical-layer drivers:

1. **Standard RDMA APIs (`rdma-core/<host>/`, `integrations/libfabric/`):**
   - Programs use unchanged `libibverbs`, `librdmacm`, and `libfabric` APIs
     (as well as MPI via libfabric or UCX, JACCL / MLX, exo, and llama.cpp RPC).
   - **Linux (`x86-64`):** uses the distribution's own `libibverbs` untouched;
     our provider (`librdmany-rdmav<N>.so`) loads as a normal verbs plugin
     alongside native rdma-core drivers.
   - **macOS (`arm64`, Apple silicon):** ports rdma-core's `libibverbs`
     (`libibverbs-rdma-anywhere`) with the `rdmany` provider linked in.
2. **Shared RDMA provider & transport core (`rdmany/`):**
   - `rdmany/engine/` — portable transport engine (queue pairs, credits,
     multilane striping, relays, recovery, `rdmany_perf`, `rdmany_info`,
     `rdmany_relay`).
   - `rdmany/verbs/` — verbs API glue (`libibverbs` provider).
   - `rdmany/cm/` — RDMA connection manager (`librdmacm` support and patches).
   - `rdmany/linkcore/` — shared link state machine compiled into both the
     Linux kernel module and the macOS kernel extension.
   - `rdmany/sys/<host>/` — thin per-OS seam (`rdmany/sys/linux/` includes the
     Linux `rdmany_tb` kernel RDMA device registration and UAPI headers;
     `rdmany/sys/macos/` holds the macOS seam).
3. **Pluggable physical layers (`phy/<layer>/<host>/`):**
   - Physical drivers only move frames and implement the contract in
     [`docs/link-interface.md`](docs/link-interface.md).
   - Shipped in 0.2.0: Thunderbolt / USB4 host-to-host
     (`phy/thunderbolt/linux/`, `phy/thunderbolt/macos/`), an in-kernel Linux
     software cable (`phy/soft/linux/`), and user-space simulated links
     (`phy/sim/`) for hardware-free testing.

## 2. Repository Map

```
rdma-core/          verbs library integration per host
  linux/              provider & librdmacm build scripts against distro rdma-core
  macos/              macOS port of libibverbs (import script, patches, check-macos.sh)
rdmany/             portable RDMA provider core
  engine/             transport engine, benchmarks, and simulation tests
  verbs/              verbs API glue
  cm/                 RDMA connection manager and patches
  linkcore/           shared kernel link core (lanes, states, recovery rules)
  include/            public/internal headers (infiniband/, rdmany/)
  sys/linux/          Linux seam, UAPI, and kernel module build (rdmany_tb.ko)
  sys/macos/          macOS seam
phy/                pluggable physical-layer drivers (docs/link-interface.md)
  thunderbolt/linux/  Linux Thunderbolt/USB4 kernel backend + user link driver
  thunderbolt/macos/  macOS kernel extension (rdmany_tb.kext) + user link driver
  soft/linux/         in-kernel Linux software cable (rdmanys0 / rdmanys1)
  sim/                user-space simulated links for CI and local testing
integrations/       libfabric provider, MPI, JACCL/MLX, exo, llama.cpp, perftest
tools/              diagnostics (tools/diag/), macOS bridge tools (tools/macos/), hooks (tools/hooks/)
tests/              unit, sanitizer, linkcore, glue, and macOS kext logic tests
benchmarks/         measured 0.2.0 tables and reproduction instructions
docs/               install guides, semantics, environment, wire format, troubleshooting
```

Key reference docs:
- Architecture & build gates: [`docs/building.md`](docs/building.md)
- Linux & macOS install: [`docs/install-linux.md`](docs/install-linux.md), [`docs/install-macos.md`](docs/install-macos.md)
- Verbs semantics, multi-cable, multi-rank, and 0.2.0 limits: [`docs/semantics.md`](docs/semantics.md)
- Complete environment variable reference: [`docs/environment.md`](docs/environment.md)
- Security model & trade-offs: [`SECURITY.md`](SECURITY.md)
- Troubleshooting: [`docs/troubleshooting.md`](docs/troubleshooting.md)

## 3. Safety & Approval Boundaries

Follow these rules strictly before executing shell commands:

- **Safe to run autonomously (no root, no hardware touched, no system mutation):**
  - `make check`, `make engine`, `make kmod`, `make provider-linux`,
    `make check-rdma-core`, `make check-libfabric`, `make check-env-page`,
    `make check-macos`
  - `sh phy/thunderbolt/macos/kernel/build.sh` (builds and ad-hoc signs locally
    in `build/`; installs nothing)
  - Read-only diagnostics: `ibv_devices`, `ibv_devinfo`, `rdmany_devinfo`,
    `rdmany_tb_bridge status`, `csrutil status`,
    `kmutil showloaded --list-only --bundle-identifier ai.maurienne.rdma-anywhere.tb`
- **Ask the user before running any privileged or system-modifying command:**
  - Any `sudo` command, `insmod`, `rmmod`, `modprobe`, `install.sh`,
    `uninstall.sh`, `kmutil load`, `udevadm`, or writes to `/etc/` or
    `/Library/Extensions`
  - Modifying macOS Thunderbolt Bridge preferences (`rdmany_tb_bridge free`,
    `restore`, or `private`)
  - Resetting PCI devices on Linux, or loading `rdmany_tb` with `soft=1` on a
    shared host
- **Human-only steps (always hand these to the user explicitly):**
  - macOS Recovery Mode (Startup Security Utility → *Reduced Security* +
    allow user kexts + `csrutil disable`), clicking **Allow** in *System
    Settings → Privacy & Security* or accessory prompts, unplugging/replugging
    cables, and rebooting.
- **Operational hazards to avoid:**
  - Never run `ucx_info -d` on a machine with active cables: it opens every
    RDMA device and claims lanes while running.
  - Never `SIGKILL` or stop in a debugger a macOS process running in
    `RDMANY_TB_MODE=ring`.
  - Before unloading `rdmany_tb` on an AMD USB4 Linux host, confirm
    `tx_pending 0` in `/sys/class/infiniband/rdmany*/lanes`.
  - Keep parallel builds modest (`-j8` at most). On macOS, raise open files
    (`ulimit -n 4096`) before running `make check`.

## 4. Building & Testing Without Hardware

All test suites in `Makefile` use simulated links (`phy/sim/`). No root,
hardware, or loaded kernel module is required.

```sh
# Cross-platform core gate (engine + TSan + CM fuzz, glue + TSan, macOS kext logic, hooks;
# plus Linux link + TSan and linkcore model on Linux)
make check

# Linux kernel module (compile only; outputs build/rdmany_tb/$(uname -r)/rdmany_tb.ko)
make kmod

# Linux provider & static tools against an rdma-core tree built with -DENABLE_STATIC=1
make provider-linux RDMA_CORE_BUILD=<rdma-core-build> RDMA_CORE_SRC=<rdma-core-src>
make check-rdma-core RDMA_CORE_BUILD=<rdma-core-build> RDMA_CORE_SRC=<rdma-core-src>

# libfabric provider + fabtests on simulated cable (Linux or macOS)
make check-libfabric LIBFABRIC_SRC=<src> LIBFABRIC_BUILD=<build> \
     LIBFABRIC_LIB=<lib-dir> FABTESTS=<bin-dir>

# Verify docs/environment.md matches every plain Linux binary
make check-env-page

# Full macOS gate (ports rdma-core 61.0, builds libibverbs + provider, runs 18 checks)
make check-macos
```

## 5. Installation Playbook

### Linux (`x86-64`)

1. Detect the distribution's `rdma-core` version (`dpkg -s libibverbs1`) and
   provider ABI generation (`ls /usr/lib/$(uname -m)-linux-gnu/libibverbs/`).
2. Build that exact `rdma-core` release with `-DNO_MAN_PAGES=1 -DENABLE_STATIC=1`
   (see [`docs/install-linux.md`](docs/install-linux.md) for verified SHA-256
   checksums for 61.0 on Ubuntu 26.04 and 56.1 on Debian 13).
3. Build locally without root:
   ```sh
   make kmod
   make provider-linux RDMA_CORE_BUILD=<rdma-core-build> RDMA_CORE_SRC=<rdma-core-src>
   ```
4. Request user approval for the privileged install steps:
   - Copy `build/provider-linux/librdmany-rdmav<N>.so` to
     `/usr/lib/$(uname -m)-linux-gnu/libibverbs/` and write `driver rdmany` to
     `/etc/libibverbs.d/rdmany.driver` (or test without installing via
     `export RDMAV_DRIVERS=$PWD/build/provider-linux/librdmany`).
   - Raise `memlock` (`/etc/security/limits.d/90-rdmany.conf`:
     `$USER - memlock unlimited`; re-login required).
   - Optionally restrict device access via udev group `rdmany`
     (`docs/install-linux.md`, section 7).
   - Load modules: `sudo modprobe -a ib_core ib_uverbs thunderbolt` and
     `sudo insmod build/rdmany_tb/$(uname -r)/rdmany_tb.ko` (or add `soft=1`
     on a single non-shared dev host for `rdmanys0` / `rdmanys1`).
5. Verify with `ibv_devices`, `ibv_devinfo`, and `rdmany_devinfo`.

### macOS (`arm64`, Apple silicon)

1. **Confirm dedicated Mac & SIP state:** verify `csrutil status` shows
   `disabled`. If not, instruct the user to boot Recovery Mode, set *Startup
   Security Utility* to **Reduced Security** + *"Allow user management of kernel
   extensions from identified developers"*, run `csrutil disable` in Recovery
   Terminal, and reboot ([`docs/install-macos.md`](docs/install-macos.md),
   section 3).
2. **Build and ad-hoc sign the kext (no root):**
   ```sh
   cd phy/thunderbolt/macos/kernel
   sh build.sh
   ```
   This compiles `arm64e`, validates `Info.plist`, ad-hoc signs and verifies
   `build/rdmany_tb.kext`, writes `build/rdmany_tb.sha256`, checks `kmutil libraries`,
   and builds `build/rdmany_tb_bridge`. For a shared Mac, build the hardened
   form (`rdmany_tb Trust Ceiling = 0`) using a copied plist passed via
   `INFO_PLIST=...` (`docs/install-macos.md`, section 4).
3. **Install the kext (user action, host-to-host cables unplugged):**
   - User runs `sudo sh install.sh` (verifies SHA-256 and signature, backs up
     any previous kext for `sudo sh install.sh back`, installs into
     `/Library/Extensions`, frees TB ports from macOS Thunderbolt Bridge via
     `rdmany_tb_bridge free`, and calls `kmutil load`).
   - User approves in **System Settings → Privacy & Security → Allow**,
     reboots with cables still unplugged, then plugs cables in (on first
     contact between two Macs: click **Allow** on the accessory prompt, then
     unplug and replug once).
   - Verify with `kmutil showloaded --list-only --bundle-identifier ai.maurienne.rdma-anywhere.tb`.
4. **Build `libibverbs` and the provider (no root):**
   ```sh
   sh rdma-core/macos/check-macos.sh --work ~/rdma-anywhere-build --keep
   export PATH=~/rdma-anywhere-build/tree/build/bin:$PATH
   ```

## 6. Using `rdma-anywhere`

- **Discover devices first — never hardcode device names:**
  - Linux names devices by PCI host-interface rank and USB4 port (`rdmany0`,
    `rdmany1`, `rdmany0_<adapter>`), never plug order; software cables are
    `rdmanys0` and `rdmanys1`.
  - macOS names devices by network interface (`rdma_<enX>`), stable across
    reboots (Thunderbolt domain UUIDs change on every reboot).
  - Always query `ibv_devices`, `ibv_devinfo`, or `rdmany_devinfo` (none of
    them opens a cable).
- **Smoke test (two hosts):**
  ```sh
  ibv_rc_pingpong -d $DEV -g 0 -n 10000            # host 1
  ibv_rc_pingpong -d $DEV -g 0 -n 10000 192.0.2.1  # host 2
  ```
- **Essential runtime settings (full table in [`docs/environment.md`](docs/environment.md)):**
  - **Mac ↔ Linux:** set `RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10` on the Mac
    (mismatch silently drops frames).
  - **Mac ↔ Mac low latency / peak throughput:** set `RDMANY_TB_MODE=ring` at
    both ends (default is kernel-mediated; requires kext `Trust Ceiling = 2`).
  - **Multiple cables between two hosts:**
    - `libfabric` / MPI: automatic by default (`FI_RDMANY_JOIN=auto`,
      experimental).
    - Direct verbs: `RDMANY_JOIN_DEVICES=devA,devB` on both ends.
    - Retransmission (R2) defaults to off on joined cables; set
      `RDMANY_LINK_R2=1` at both ends to enable it.
  - **Multiple MPI ranks per host sharing cable(s):**
    - Direct verbs / UCX allow one process per cable per hop.
    - Through `libfabric` (MPICH / Open MPI), `FI_RDMANY_MUX=auto`
      (experimental) spawns `rdmany-muxd` when `local_size > 1` and bypasses
      with zero overhead at 1 rank/host.
  - **UCX (Linux only):** always pin `UCX_NET_DEVICES=<dev>:1`.
  - **Integrations:** see [`integrations/mpi/README.md`](integrations/mpi/README.md),
    [`integrations/libfabric/README.md`](integrations/libfabric/README.md),
    [`integrations/jaccl/README.md`](integrations/jaccl/README.md),
    [`integrations/llama.cpp/README.md`](integrations/llama.cpp/README.md), and
    [`docs/exo-on-macs.md`](docs/exo-on-macs.md).

## 7. Conventions & Hygiene When Editing Code

- **Language:** English in all code, comments, documentation, and commit
  messages.
- **Naming:** use `rdmany_`, `RDMANY_`, and `rdmanydv_` for project symbols.
  Never use `rdma_` or `ibv_` for our own symbols, never shorten `rdmany`, and
  do not add legacy-name fallbacks.
- **Structure:** module first, host second (`phy/<layer>/<host>/`,
  `rdmany/sys/<host>/`). Do not add top-level or empty directories.
- **ABI & env-var invariants:**
  - `phy/thunderbolt/macos/kernel/rdmany_tb-macos-abi.h` and
    `phy/thunderbolt/macos/user/rdmany_tb-macos-abi.h` must remain
    byte-identical.
  - Every `RDMANY_*` / `FI_RDMANY_*` variable must be read once and documented
    in [`docs/environment.md`](docs/environment.md) (checked by
    `make check-env-page` and `make check-macos`).
  - Every source, script, and build file requires an SPDX licence header.
- **Git & privacy:** install the repo hooks (`sh tools/install-hooks.sh`) and
  never bypass them; commit only when asked; never add AI co-author or
  `Signed-off-by:` trailers; never include private hostnames, IPs, account
  names, home paths, or vendor disassembly.
