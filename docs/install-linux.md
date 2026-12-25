# Installing on Linux

**Transports on Linux:**

| Transport | State |
|---|---|
| Thunderbolt or USB4 cable, host to host | works, with this project's kernel module. Run on x86-64 hosts: an Intel Thunderbolt 4 controller (Debian 13, kernel 6.12.100) and an AMD USB4 host router (Ubuntu 26.04, kernel 7.0.0-34) |
| InfiniBand, RoCE and rdma-core's other devices | rdma-core's own drivers, one per card, under the same `libibverbs` as ours: nothing to install from this project |

Not supported or not run: Linux on arm64 (not run), Intel Thunderbolt 3
controllers (not run), and USB 3 ports or cables without USB4.

This guide takes one Linux host from nothing to a working RDMA device over a
Thunderbolt or USB4 cable. Do every step on each Linux host. The other end
of the cable can be another Linux host, or a Mac set up with
`docs/install-macos.md`.

On Linux there are two parts:

- **the kernel module `rdmany_tb`**, which registers one RDMA device per
  cable position with the kernel's RDMA core;
- **the provider `rdmany`**, a plug-in that the distribution's own
  `libibverbs` loads. Your programs and rdma-core's tools stay the
  distribution's.

## 1. What you need

- An x86-64 host with an **Intel Thunderbolt 4 controller** or an **AMD
  USB4 host router**, and the kernel's own Thunderbolt driver
  (`thunderbolt`) loaded.
- A kernel the module has run on:
  - **Ubuntu 26.04**, kernel `7.0.0-34-generic`, rdma-core 61.0;
  - **Debian 13**, kernel `6.12.100+deb13-amd64`. Its rdma-core is 56.1;
    see section 3 for what ran there.

  Other kernels may build, but have not been tried.
- The distribution's `libibverbs` and rdma-core's tools:

  ```sh
  sudo apt install libibverbs1 ibverbs-providers ibverbs-utils
  ```

- To build: a C compiler, make, Python 3, the headers of the running
  kernel, and what rdma-core's source tree needs (section 3):

  ```sh
  sudo apt install build-essential python3 linux-headers-$(uname -r) \
       cmake pkg-config libnl-3-dev libnl-route-3-dev curl
  ```

  Without libnl, configure rdma-core with `-DENABLE_RESOLVE_NEIGH=0` (section
  3); the provider does not use neighbour resolution.

- A Thunderbolt 4, Thunderbolt 5 or USB4 data cable, straight between the
  two hosts, with no dock or hub in between.
- This repository, cloned:

  ```sh
  git clone https://github.com/nbald/rdma-anywhere.git
  cd rdma-anywhere
  ```

## 2. Build the kernel module

```sh
make kmod
```

**You should see** `build/rdmany_tb/$(uname -r)/rdmany_tb.ko` and no
warning. Nothing is loaded yet.

## 3. Build the provider

A provider is built against rdma-core's private provider interface, which
distributions do not install. So it needs the source of **the same rdma-core
release as the distribution's**, built once, outside this repository.

1. Find the installed release and its provider generation:

   ```sh
   dpkg -s libibverbs1 | sed -n 's/^Version: //p'    # e.g. 61.0-2ubuntu3: release 61.0
   ls /usr/lib/$(uname -m)-linux-gnu/libibverbs/      # e.g. libmlx5-rdmav59.so: generation 59
   ```

   **On Debian 13** the release is 56.1 (generation 34): fetch and build
   `rdma-core-56.1.tar.gz` in step 2 instead (SHA-256
   `63ce7f2baa7242c2dbc76375dac957c420187dd27f8c5e148efc07971ee522a8`). The
   provider's build detects the older form of one call of rdma-core's
   provider interface and builds against it (`librdmany-rdmav34.so`).
   Debian's stock `ibv_devinfo` (ibverbs-utils 56.1) loads it through
   `RDMAV_DRIVERS` and shows the device.

2. Fetch that release and build it (here 61.0):

   ```sh
   R=$HOME/src/rdma-core; mkdir -p "$R" && cd "$R"
   curl -LO https://github.com/linux-rdma/rdma-core/releases/download/v61.0/rdma-core-61.0.tar.gz
   echo "340be509137103677ea30798d6ffe64a991148dae333b79a5bc0744e219fde2f  rdma-core-61.0.tar.gz" | sha256sum -c
   tar xzf rdma-core-61.0.tar.gz
   cmake -S rdma-core-61.0 -B rdma-core-build -DNO_MAN_PAGES=1 -DENABLE_STATIC=1
   cmake --build rdma-core-build -j8
   cd -
   ```

   `-DENABLE_STATIC=1` is required; without it the next step stops and
   says so.

3. Build the provider and the tools:

   ```sh
   make provider-linux RDMA_CORE_BUILD=$R/rdma-core-build RDMA_CORE_SRC=$R/rdma-core-61.0
   ```

**You should see**, in `build/provider-linux/`:
- `librdmany-rdmav<N>.so`, where `N` must equal the generation found in
  step 1;
- `rdmany_perf` (latency and throughput) and `rdmany_devinfo` (what each
  device sees);
- a static set of rdma-core's examples with the provider linked in
  (`ibv_devices`, `ibv_devinfo`, `ibv_rc_pingpong`, ...), for a host without
  rdma-core.

Linker warnings about `getaddrinfo` in statically linked programs are
expected.

## 4. Install the provider where `libibverbs` finds it

So that every program and rdma-core's own tools find our devices with no
environment variable:

```sh
G=$(ls /usr/lib/$(uname -m)-linux-gnu/libibverbs/ | sed -n 's/.*-rdmav\([0-9]*\)\.so$/\1/p' | head -n 1)
sudo install -m 644 build/provider-linux/librdmany-rdmav$G.so /usr/lib/$(uname -m)-linux-gnu/libibverbs/
echo "driver rdmany" | sudo tee /etc/libibverbs.d/rdmany.driver
```

**You should see** our device listed by the system's own tools, with no
environment variable:

```
$ ibv_devices
    device          	   node GUID
    ------          	----------------
    rdmany0         	0123456789abcdef
```

Our provider claims only this project's devices, so other RDMA devices of
the host (InfiniBand, RoCE, rdma-core's software RoCE) keep their own
drivers beside it. UCX lists both kinds, and `UCX_NET_DEVICES` picks one:
Open MPI over UCX, given `UCX_NET_DEVICES=rxe0:1`, ran over the software
RoCE device with nothing of ours in its path.

To try the plug-in without installing it, in one shell only, give its
absolute path **without** the `-rdmav<N>.so` ending, which `libibverbs`
appends itself:

```sh
export RDMAV_DRIVERS=$PWD/build/provider-linux/librdmany
```

A build named in `RDMAV_DRIVERS` takes precedence over the installed one.
But if that build refuses the device (one built for another module, with
the warning "Driver rdmany does not support the kernel ABI"), the installed
provider silently takes the device instead: check `ibv_devinfo`'s warnings.

## 5. Raise the locked-memory limit

Registered memory counts against the locked-memory limit
(`RLIMIT_MEMLOCK`), which is 8 MiB by default for an ordinary user on
Ubuntu. That is too little for most real programs: RCCL alone registers
about 20 MB per rank.

- For a user, permanently, add a file and **log in again** (`@<group>` in
  place of the user name covers a group):

  ```sh
  echo "$USER - memlock unlimited" | sudo tee /etc/security/limits.d/90-rdmany.conf
  ```

- For one shell (as root, or within the hard limit): `ulimit -l unlimited`.
- For a systemd service: `LimitMEMLOCK=infinity` in its `[Service]`
  section.

**You should see** `ulimit -l` print `unlimited` in a new login shell.

When the limit stops a registration, the provider says so once per process,
with these same three remedies.

## 6. Load the module

```sh
sudo modprobe -a ib_core ib_uverbs thunderbolt
sudo insmod build/rdmany_tb/$(uname -r)/rdmany_tb.ko
```

With Secure Boot on, the kernel refuses an unsigned module ("Key was
rejected by service"): sign it with a key enrolled for module signing, or
turn Secure Boot off.

**You should see**, in `sudo dmesg | tail`, a line per USB4 host
interface with the names its devices will take, a line per cable position
where a host has appeared, then the version:

```
rdmany_tb: host interface 0 is 0000:65:00.5: its RDMA devices are rdmany0 at its lowest-numbered USB4 port and rdmany0_<adapter> at the others
rdmany_tb: 0000:65:00.5/2: RDMA device rdmany0
rdmany_tb 0.2.0 loaded
```

- **A device's name belongs to its host interface and its port**, never to
  the order in which cables were plugged:
  - `rdmany<N>` is the host interface's lowest-numbered USB4 port, and
    `rdmany<N>_<adapter>` any other port of the same host interface (the
    adapter number is the port's, as
    `/sys/bus/thunderbolt/devices/<domain>-0/usb4_port<adapter>` shows);
  - N is the host interface's rank among the PCI functions the stock
    `thunderbolt` driver serves (Intel's controllers by ID, any USB4 host
    by class), bound or not, in PCI address order, fixed when the module
    loads. On a host with two USB4 host interfaces the first in PCI order
    is 0 and the second 1, whichever is cabled: a host whose only cable is
    on its second host interface has `rdmany1` and no `rdmany0`, so take
    the name from `ibv_devices`;
  - the ports are read when a device is first made, so a name does not
    depend on when the module was loaded.
- A Thunderbolt 3 controller, or one run by Intel's firmware connection
  manager, shows no USB4 port: every position on it is named
  `rdmany<N>_<adapter>`.
- A host interface the module could not rank, or a name already taken (a
  rename by root, say), registers as `rdmany16` and up, and the kernel
  prints one line naming the PCI function, the route and why, for example
  "0000:65:00.6, route 2: its name by rank and adapter, rdmany1, is taken;
  registered as rdmany16, a fallback name".
- Two hosts cabled behind one device router (a dock) share their route's
  first hop: the second one seen falls back, so their names may follow the
  order of cabling.
- The software cable keeps `rdmanys<N>`.
- A device is made when a host first appears at its position, and stays
  when the cable is pulled, with its port down. Its `position` attribute
  (`/sys/class/infiniband/<device>/position`) says where it is.

The module's parameters, with their defaults, are listed by `modinfo
build/rdmany_tb/$(uname -r)/rdmany_tb.ko`, and `docs/building.md` explains
them. Leave them at their defaults to start. `soft=1` also registers a
**software cable**, two devices (`rdmanys0`, `rdmanys1`) joined inside the
module, for trying everything on one host with no cable. Never load it with
`soft` on a host shared with other users (`SECURITY.md`).

## 7. Decide who may open the devices

The kernel creates the devices' nodes open to every local user. On a host
shared with users you do not trust, give them to a group:

```sh
sudo groupadd --system rdmany
sudo usermod -aG rdmany $USER      # each user who runs RDMA programs; effective at their next login
sudo tee /etc/udev/rules.d/61-rdmany-uverbs.rules <<'EOF'
# rdma-anywhere: only the group rdmany may open the user-access nodes of rdmany_tb's RDMA devices
ACTION=="add|change", SUBSYSTEM=="infiniband_verbs", KERNEL=="uverbs*", ATTR{ibdev}=="rdmany*", GROUP="rdmany", MODE="0660"
EOF
sudo udevadm control --reload-rules
sudo udevadm trigger --action=change --subsystem-match=infiniband_verbs
```

**You should see** `crw-rw---- rdmany` for each `rdmany*` device:

```sh
for d in /sys/class/infiniband_verbs/uverbs*; do echo "$(cat $d/ibdev) $(stat -c '%A %G' /dev/infiniband/${d##*/})"; done
```

## 8. Check it

```sh
ibv_devices
DEV=rdmany0          # an example: the name ibv_devices showed for your cable
ibv_devinfo -d $DEV
```

**You should see** your device listed with its node GUID. Its details include
these lines (values made up):

```
	transport:			unspecified (4)
	fw_ver:				0.2.0
	node_guid:			1a2b:3c4d:5e6f:7081
		state:			PORT_ACTIVE (4)
		active_mtu:		4096 (5)
		link_layer:		Ethernet
```

- `fw_ver` is the provider's version. The module's is in
  `/sys/module/rdmany_tb/version`.
- The port is `PORT_ACTIVE` when a host is at the other end of the cable,
  and `PORT_DOWN` when none is there, or when the host interface is stuck.
- `ibv_devices` listing nothing means `libibverbs` does not load the
  provider: see section 4.
- "Driver rdmany does not support the kernel ABI" means the provider and
  the module come from different releases.
- Do not use `ucx_info -d` as a check: it opens every RDMA device and claims
  a lane on every cable while it runs.

`rdmany_devinfo` (built by `make provider-linux`, `docs/building.md`) inspects
every device, its peer, lanes, policy, versions and environment warnings in one
view, exiting with status 0 when healthy.

## 9. A first test between two hosts

Cable the two hosts. rdma-core's ping-pong swaps the queue pair addresses
over an ordinary network connection; here the first host is `192.0.2.1`. The
data goes over the cable.

```sh
ibv_rc_pingpong -d $DEV -g 0                     # on the first host
ibv_rc_pingpong -d $DEV -g 0 192.0.2.1           # on the second host (its own DEV)
```

**You should see**, at both ends, lines of this form, and status 0:

```
rdmany: separate links: RDMANY_JOIN_DEVICES is not set
  local address:  LID 0x0002, QPN 0x060002, PSN 0x1a2b3c, GID fe80::1a2b:3c4d:5e6f:7081
  remote address: LID 0x0003, QPN 0x340002, PSN 0x4d5e6f, GID fe80::8192:a3b4:c5d6:e7f8
8192000 bytes in <t> seconds = <rate> Mbit/sec
1000 iters in <t> seconds = <time> usec/iter
```

A short run reads slow: bringing the link up takes about 0.1 s of it.
Between two Linux hosts no setting is needed.

If the other end is a Mac, start the Mac's side with
`RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10` (`docs/install-macos.md`).

For a test on one host with the software cable (`soft=1`, section 6), use
`-d rdmanys0` in one shell and `-d rdmanys1` with `127.0.0.1` in the other.
Both ends must run the same release: a peer of another version is refused
with a line naming both versions.

For latency and throughput, `rdmany_perf` (`docs/building.md`, "Running";
`benchmarks/README.md`).

## 10. AMD USB4 host routers

- **Two lanes per cable** where the peer holds a second lane (a Mac does,
  an Intel Thunderbolt 4 host keeps one): the module puts no cap of its own
  on these routers' lanes; `lanes_max` (root) caps a position.
  One lane's rate depends on the direction: measured on one cable toward
  an Intel Thunderbolt 4 host on 0.2.0 (2026-12-07, R2 on), 1.36 to 1.42 GB/s
  sent by the AMD router, and 2.83 to 2.99 GB/s sent into it by the Intel host
  (two-lane default: 1.32 GB/s AMD→Intel, 3.06 GB/s Intel→AMD at 1 MiB).
- **A stated fault.** Such a router's transmit side can stop when a path is
  deactivated over queued frames, a fault its maker states. The module never
  takes a path down over queued frames: a lane left with frames queued is
  parked until they have left.
- **A wedged router.** If it stops anyway, after a cable is pulled during
  traffic for example, the kernel says so: "host interface ... has stopped
  sending", or "lane N's transmit side has stood stalled". Its ports are
  then reported down and new lanes are refused. The cure is a reset of the
  host interface. The kernel prints the recipe, with its PCI address in
  place of `<pci>`:

  ```sh
  sudo rmmod rdmany_tb
  echo <pci> | sudo tee /sys/bus/pci/drivers/thunderbolt/unbind
  echo 1 | sudo tee /sys/bus/pci/devices/<pci>/reset
  echo <pci> | sudo tee /sys/bus/pci/drivers/thunderbolt/bind
  sudo insmod build/rdmany_tb/$(uname -r)/rdmany_tb.ko
  ```

  The module can do it by itself (`auto_reset=2`, as a parameter or with
  `echo 2 | sudo tee /sys/class/infiniband/$DEV/auto_reset`). That took 8
  to 9 s on the bench, and it drops every link of that host interface
  (`SECURITY.md`). It is off by default.
- **IP over the same cable** (`thunderbolt_net`) can fail to send while a
  drained lane is kept: `docs/troubleshooting.md`, "While running".

## 11. Intel Thunderbolt controllers

- An idle link wakes slowly (up to 50 µs). The library keeps it awake while
  a link is open (`RDMANY_TB_KEEPAWAKE`, on by default).
- The kernel's Thunderbolt network driver (`thunderbolt_net`) can stay
  loaded.

## 12. Uninstall

On an AMD router, first check that no lane has frames pending
(`cat /sys/class/infiniband/rdmany*/lanes` shows `tx_pending 0`). Taking
the module out over pending frames may stop the router (section 10).

```sh
sudo rmmod rdmany_tb
sudo rm /usr/lib/$(uname -m)-linux-gnu/libibverbs/librdmany-rdmav*.so /etc/libibverbs.d/rdmany.driver
sudo rm -f /etc/udev/rules.d/61-rdmany-uverbs.rules /etc/security/limits.d/90-rdmany.conf
```

`rmmod` refuses while a program holds a device. Remove the built files with
`make clean`.
