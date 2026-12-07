# rdma-anywhere

**A universal, unified RDMA stack across operating systems and CPU architectures.**

Every host exposes the same standard RDMA APIs — `libibverbs`, `librdmacm`,
and `libfabric` — over a shared transport engine (`rdmany`) and pluggable
physical-layer drivers (`phy/`). Existing RDMA software — MPI (Open MPI and
MPICH via libfabric or UCX), MLX and exo via JACCL, llama.cpp RPC, and
rdma-core's tools — runs unchanged across Linux (`x86-64`) and macOS (`arm64`),
including mixed hosts talking directly to each other. On macOS, `rdma-anywhere`
brings the open RDMA stack itself (`libibverbs`, tools, `libfabric`, and MPI).

**Version 0.2.0, experimental:** both ends of a link must run the same release;
the wire format may change between releases.

## Supported platforms

| Platform | Transport in 0.2.0 |
|---|---|
| **Linux** (`x86-64`) | Thunderbolt / USB4 host-to-host (`rdmany_tb` kernel module + `rdmany` provider); native rdma-core drivers run side by side under the same `libibverbs` |
| **macOS** (`arm64`, Apple silicon) | Thunderbolt / USB4 host-to-host (`rdmany_tb.kext` + ported `libibverbs` + `rdmany` provider) |

Host-to-host links require Thunderbolt 4, Thunderbolt 5, or USB4 data ports and
a rated data cable (plain USB 3 will not work).

## Measured

One cable (0.2.0 release runs, 2026-12-07; [`benchmarks/README.md`](benchmarks/README.md) has conditions, R2 state, and two-cable figures):

| Hosts | One-way (8 B) | Throughput |
|---|---|---|
| Two Mac mini M1 (ring mode, R2 on) | 2.6 – 3.7 µs | 4.73 GB/s (7.43 GB/s MPI / 7.77 GB/s verbs over two auto-joined cables, R2 off) |
| MacBook Pro M5 Max ↔ AMD USB4 Linux (ring mode, R2 on) | 3.2 – 5.1 µs | 2.66 GB/s M5 → AMD, 2.46 – 2.61 GB/s AMD → M5 |
| AMD USB4 ↔ Intel Thunderbolt 4, Linux (R2 on) | 3.6 – 4.5 µs | 2.83 – 3.06 GB/s Intel → AMD, 1.32 – 1.42 GB/s AMD → Intel |

## Install on Linux

Tested on `x86-64` hosts with Intel Thunderbolt 4 (Debian 13, kernel 6.12) and
AMD USB4 (Ubuntu 26.04, kernel 7.0). Full guide, Debian 13 (`rdma-core` 56.1),
multi-user udev permissions, AMD USB4 notes, and uninstall:
[`docs/install-linux.md`](docs/install-linux.md).

1. **Install build and runtime packages (Ubuntu / Debian):**

   ```sh
   sudo apt install libibverbs1 ibverbs-providers ibverbs-utils \
        build-essential python3 linux-headers-$(uname -r) \
        cmake pkg-config libnl-3-dev libnl-route-3-dev curl
   ```

2. **Clone and build the kernel module:**

   ```sh
   git clone https://github.com/nbald/rdma-anywhere.git
   cd rdma-anywhere
   make kmod
   ```

3. **Build `rdma-core` matching your distribution** (example for `61.0`; check
   `dpkg -s libibverbs1` and see [`docs/install-linux.md`](docs/install-linux.md)
   for other versions) **and build the provider:**

   ```sh
   R=$HOME/src/rdma-core
   (mkdir -p "$R" && cd "$R" &&
    curl -LO https://github.com/linux-rdma/rdma-core/releases/download/v61.0/rdma-core-61.0.tar.gz &&
    echo "340be509137103677ea30798d6ffe64a991148dae333b79a5bc0744e219fde2f  rdma-core-61.0.tar.gz" | sha256sum -c &&
    tar xzf rdma-core-61.0.tar.gz &&
    cmake -S rdma-core-61.0 -B rdma-core-build -DNO_MAN_PAGES=1 -DENABLE_STATIC=1 &&
    cmake --build rdma-core-build -j8)
   make provider-linux RDMA_CORE_BUILD=$R/rdma-core-build RDMA_CORE_SRC=$R/rdma-core-61.0
   ```

4. **Install the provider, raise `memlock`, and load the module:**

   ```sh
   G=$(ls /usr/lib/$(uname -m)-linux-gnu/libibverbs/ | sed -n 's/.*-rdmav\([0-9]*\)\.so$/\1/p' | head -n 1)
   sudo install -m 644 build/provider-linux/librdmany-rdmav$G.so /usr/lib/$(uname -m)-linux-gnu/libibverbs/
   echo "driver rdmany" | sudo tee /etc/libibverbs.d/rdmany.driver
   echo "$USER - memlock unlimited" | sudo tee /etc/security/limits.d/90-rdmany.conf   # takes effect at next login
   sudo modprobe -a ib_core ib_uverbs thunderbolt
   sudo insmod build/rdmany_tb/$(uname -r)/rdmany_tb.ko
   ```

## Install on macOS

> **Dedicated Apple silicon Macs only:** loading a self-built kernel extension
> requires disabling System Integrity Protection (SIP). Do not do this on your
> daily personal Mac; read [`SECURITY.md`](SECURITY.md) first. Tested on
> macOS 26.3 (Mac mini M1) and macOS 26.4 (MacBook Pro M5 Max). Intel Macs are
> not supported. Full details, hardened build, Thunderbolt Bridge details, and
> returning to Full Security: [`docs/install-macos.md`](docs/install-macos.md).

### 1. Disable SIP and allow kernel extensions (once per Mac)

1. Shut down the Mac. Press and hold the power button until *"Loading startup
   options"* appears, click **Options → Continue**, and authenticate.
2. Open **Utilities → Startup Security Utility**, select the system disk, click
   **Security Policy**, choose **Reduced Security**, and check **"Allow user
   management of kernel extensions from identified developers"**. Click **OK**
   and authenticate.
3. Open **Utilities → Terminal** and run:

   ```sh
   csrutil disable
   ```

4. Restart and confirm in Terminal:

   ```sh
   csrutil status
   # System Integrity Protection status: disabled.
   ```

### 2. Build, sign, and install the kernel extension (`rdmany_tb.kext`)

Requires Xcode or the Command Line Tools (`xcode-select --install`) and
`python3`. Because Apple does not issue kext-signing certificates to
third-party projects, `build.sh` compiles the `arm64e` kernel binary, lints
`Info.plist`, ad-hoc signs the bundle (`codesign --force --sign -`), verifies
the signature and kernel symbols (`kmutil libraries`), records its SHA-256, and
builds `rdmany_tb_bridge`. **Unplug host-to-host Thunderbolt cables before
installing.**

```sh
git clone https://github.com/nbald/rdma-anywhere.git
cd rdma-anywhere/phy/thunderbolt/macos/kernel
sh build.sh          # compile arm64e kext, ad-hoc sign & verify, write SHA-256, build rdmany_tb_bridge
sudo sh install.sh   # verify SHA-256 & signature, back up prior kext, install to /Library/Extensions, free TB bridge, load kext
```

- **Approve and reboot:** open **System Settings → Privacy & Security**, click
  **Allow** if prompted, **restart** (cables still unplugged), then plug cables
  back in. At first contact between two Macs, click **Allow** on the accessory
  prompt, then unplug and replug once.
- **Verify:**

  ```sh
  kmutil showloaded --list-only --bundle-identifier ai.maurienne.rdma-anywhere.tb
  ```

- For a hardened extension (kernel-mediated mode only, `Trust Ceiling = 0`),
  rollback (`sudo sh install.sh back`), or removal (`sudo sh uninstall.sh`),
  see [`docs/install-macos.md`](docs/install-macos.md).

### 3. Build `libibverbs` and the provider

```sh
cd rdma-anywhere     # your clone
sh rdma-core/macos/check-macos.sh --work ~/rdma-anywhere-build --keep
export PATH=~/rdma-anywhere-build/tree/build/bin:$PATH
```

## First test

```sh
ibv_devices                                      # find this host's device name
DEV=rdmany0                                      # Linux: rdmany<N> (or rdmany<N>_<port>); macOS: rdma_<enX>
ibv_rc_pingpong -d $DEV -g 0 -n 10000            # host 1
ibv_rc_pingpong -d $DEV -g 0 -n 10000 192.0.2.1  # host 2 (host 1's IP for address exchange)
```

- **Mac ↔ Linux:** export `RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10` on the Mac
  side.
- **Mac ↔ Mac fast path:** set `RDMANY_TB_MODE=ring` at both ends (default is
  kernel-mediated; requires the default kext build).
- If anything fails, see [`docs/troubleshooting.md`](docs/troubleshooting.md).

## Using it

- **MPI** ([`integrations/mpi/README.md`](integrations/mpi/README.md)): Open MPI
  and MPICH over `libfabric` — supports experimental multi-rank cable sharing
  (`FI_RDMANY_MUX=auto`) and automatic multi-cable aggregation
  (`FI_RDMANY_JOIN=auto`). On Linux, UCX also works with
  `UCX_NET_DEVICES=<dev>:1` (do not run `ucx_info -d` on active cables).
- **AI & inference:** JACCL and MLX ([`integrations/jaccl/README.md`](integrations/jaccl/README.md)),
  exo on Macs ([`docs/exo-on-macs.md`](docs/exo-on-macs.md)), llama.cpp RPC
  ([`integrations/llama.cpp/README.md`](integrations/llama.cpp/README.md)),
  Lucebox cluster mode ([`docs/lucebox-cluster.md`](docs/lucebox-cluster.md)).
- **Verbs & reference:** full API semantics, multi-cable `RDMANY_JOIN_DEVICES`,
  and 0.2.0 limits in [`docs/semantics.md`](docs/semantics.md); all environment
  variables in [`docs/environment.md`](docs/environment.md).

## More

[`AGENTS.md`](AGENTS.md) · [`SECURITY.md`](SECURITY.md) ·
[`docs/building.md`](docs/building.md) · [`CHANGES.md`](CHANGES.md) ·
[`COPYING.md`](COPYING.md) · [`CONTRIBUTING.md`](CONTRIBUTING.md) ·
https://github.com/nbald/rdma-anywhere
