# Installing on macOS

**Transports on macOS:**

| Transport | State |
|---|---|
| Thunderbolt or USB4 cable, host to host | works, with a kernel extension you build (this guide). Run on Apple silicon: a Mac mini M1 (macOS 26.3, 25D125) and a MacBook Pro M5 Max (macOS 26.4, 25E246) |

Not supported: Intel Macs. MPI on a Mac goes through libfabric: UCX has no
macOS support upstream.

This guide takes one Mac from nothing to a working RDMA device over a
Thunderbolt cable. Do every step on each Mac. The other end of the cable
can be another Mac, or a Linux host set up with `docs/install-linux.md`.

On a Mac there are two parts:

- **the kernel extension `rdmany_tb`**, which you build yourself. It drives
  the Mac's Thunderbolt host interface for host-to-host links. Loading it
  means **lowering the Mac's security**; read part 1 before you start;
- **the verbs library**: rdma-core's `libibverbs`, ported to macOS, with our
  provider linked into it. Programs use it as they use `libibverbs` on Linux.

Every step built and ran on Apple silicon Mac mini M1 hosts (macOS 26.3) and
on a MacBook Pro M5 Max (macOS 26.4).

## 1. Before you start: what the kernel extension costs

Read this whole section first.

- **Apple does not sign this extension, and this project cannot ship it
  signed.** You build it on your Mac and sign it ad hoc. An ad hoc kernel
  extension loads only when you have done both of these, in recoveryOS:
  - set **Startup Security** to **Reduced Security**, with "Allow user
    management of kernel extensions from identified developers";
  - **disabled System Integrity Protection (SIP)**.
- **What that costs.**
  - With SIP disabled, macOS stops checking the signature of every kernel
    extension, not only this one, and the Mac runs at Apple's lowest boot
    policy ("Permissive Security").
  - **Use dedicated Macs that hold no personal data**, not the Mac you work
    on every day.
  - The way back to full security is in section 9.
- **It uses undocumented Apple interfaces.** It binds to Apple's Thunderbolt
  driver through interfaces Apple does not publish. The project describes
  them in its own header (`phy/thunderbolt/macos/kernel/AppleTBFamily.h`).
  - **Any macOS update, even a minor one, can stop it loading or make the
    Mac panic.**
  - Tested: **macOS 26.3 (25D125)** on Mac mini M1 and **macOS 26.4
    (25E246)** on MacBook Pro M5 Max.
  - On another version, the extension loads anyway and logs `untested macOS
    <version> ...: please report the result`. To have it refuse untested
    versions instead, set its property `rdmany_tb Refuse Untested System`
    to true (section 3).
  - Before you update macOS on these Macs, check that the new version has
    been tested.
- **Local users.** The extension is built by default for speed (ring mode,
  trust ceiling 2). Every local user who opens it can then write ring
  descriptors that the Thunderbolt controller follows. Such a Mac trusts
  every local user with every DMA mapping of that host interface. On a Mac
  shared with users you do not trust, build the hardened form instead
  (section 4). `SECURITY.md`, "What the defaults favour" and "macOS", gives
  the trade-off.

## 2. What you need

- An Apple silicon Mac with Thunderbolt or USB4 ports. The links measured
  here ran at 40 Gb/s.
- macOS 26.3 or 26.4 (see above).
- Xcode or the Command Line Tools (`xcode-select --install`), and
  `python3`.
- A Thunderbolt 4, Thunderbolt 5 or USB4 cable, rated for data, between the
  two hosts. Connect the Macs directly, with no dock or hub in between.
- About 1 GB of free disk space for the build.
- This repository, cloned:

  ```sh
  git clone https://github.com/nbald/rdma-anywhere.git
  cd rdma-anywhere
  ```

## 3. Lower the Mac's security (once per Mac)

You need to be at the Mac, as an administrator.

1. Shut the Mac down. Press and hold the power button until "Loading
   startup options" appears, click **Options**, then **Continue**, and
   authenticate.
2. Choose **Utilities > Startup Security Utility**. Select the system disk,
   click **Security Policy**, choose **Reduced Security**, and tick **"Allow
   user management of kernel extensions from identified developers"**. Click
   OK and authenticate.
3. Choose **Utilities > Terminal** and run:

   ```sh
   csrutil disable
   ```

   Confirm when asked.
4. Restart.

**You should see**, in Terminal after the restart:

```sh
csrutil status
# System Integrity Protection status: disabled.
```

## 4. Build the kernel extension

```sh
cd phy/thunderbolt/macos/kernel
sh build.sh
```

**You should see** `build/rdmany_tb.kext` and `build/rdmany_tb.sha256`, and
no error. The script checks the bundle's property list and lists its
undefined symbols. It also builds the two bridge tools, `rdmany_tb_bridge`
and `rdmany_bridge_state`, into `build/`; the install script uses the first
(section 7). Nothing is installed or loaded yet.

**Settings.** The extension's settings live in its property list
(`Info.plist`), one copy for each of its two personalities. The defaults:

| Property | Default | Meaning |
|---|---|---|
| `rdmany_tb Trust Ceiling` | 2 | 2: ring mode allowed, the faster one; 0: kernel-mediated mode only (the hardened form) |
| `rdmany_tb Group` | unset | if set, only administrators and members of that group may claim a lane |
| `rdmany_tb Router Access` | off | for a test bench only; leave it off |
| `rdmany_tb Registration Limit MiB` | 1024 | memory one lane may have wired for the controller |
| `rdmany_tb Refuse Untested System` | false | true: refuse to load on a macOS version not in the tested table |

**The hardened form**, for a Mac shared with users you do not trust:
- ceiling 0, so that only the extension writes descriptors. Programs then
  run in kernel-mediated mode only, which is slower: about 6.9 µs against
  2.7 µs one way at 8 bytes (`rdmany_perf`; MPICH `osu_latency`: 13.8 µs
  against 4.1 µs) on a Mac mini M1;
- optionally, `rdmany_tb Group` set to the number of the group whose members
  may claim a lane, besides administrators. A value that is not a number
  leaves claims to administrators only.

Edit a copy of the property list before you build, and give it to
`build.sh`. Editing the installed bundle instead would break its
signature. Both properties are integers:

```sh
cp Info.plist my-Info.plist
for p in ai_maurienne_rdma_anywhere_tb_Lane0 ai_maurienne_rdma_anywhere_tb_Lane1; do
  plutil -replace "IOKitPersonalities.$p.rdmany_tb Trust Ceiling" -integer 0 my-Info.plist
  # optional: restrict claims to administrators and members of group <gid>
  # plutil -replace "IOKitPersonalities.$p.rdmany_tb Group" -integer <gid> my-Info.plist
done
INFO_PLIST=$PWD/my-Info.plist sh build.sh
```

## 5. Install it

1. **Unplug this Mac's Thunderbolt cables to other hosts.** The script
   refuses while a cable to another host is up.
2. In the same folder:

   ```sh
   sudo sh install.sh
   ```

   It checks the bundle against its checksum and signature, then saves the
   extension installed before into `previous-installed/` (once). It installs
   the new one in `/Library/Extensions` and asks macOS to load it. A refusal
   to load at this point is expected: you have not approved it yet.
   It also takes this Mac's Thunderbolt ports out of macOS's Thunderbolt
   Bridge, and says so in one line with the command that undoes it (section
   7 says why and what it changes). To leave the bridge as it is:
   `sudo sh install.sh keep-bridge`.
3. Open **System Settings > Privacy & Security**. If an "Allow" button
   offers to allow the software, click it and authenticate.
4. **Restart**, with the cables still unplugged.
5. Plug the cables back in.

Repeat these steps for every new version of the extension.

**You should see**, after the restart:

```sh
kmutil showloaded --list-only --bundle-identifier ai.maurienne.rdma-anywhere.tb
# one line, with the bundle version 0.4.5
```

Once a cable to another host is in:

```sh
log show --last 15m --predicate 'eventMessage CONTAINS "rdmany_tb: attached"'
# rdmany_tb: attached (0.2.0, channel 0): ... trust ceiling 2 ...
```

macOS lists the extension under its bundle version (0.4.5), which only ever
increases; the extension reports the release, 0.2.0.

## 6. Build the verbs library and the provider

One script builds rdma-core's `libibverbs` for macOS and links our provider
into it. It then runs every test that needs no hardware, all at user level
in a work folder; nothing is installed on the system. It fetches the
rdma-core 61.0 source archive itself. To use a copy you already have, give
it with `--tarball`; any copy other than the one pinned in
`rdma-core/macos/upstream.conf` is refused.

```sh
cd ~/rdma-anywhere        # the clone
sh rdma-core/macos/check-macos.sh --work ~/rdma-anywhere-build --keep
```

**You should see** each step reported as passed, then the end of the run.
The results:

- the library: `~/rdma-anywhere-build/tree/build/lib/libibverbs-rdma-anywhere.1.dylib`;
- rdma-core's own tools, built against it (`ibv_devices`, `ibv_devinfo`,
  `ibv_rc_pingpong` and the other examples):
  `~/rdma-anywhere-build/tree/build/bin/`.

For a library in a prefix of your choice (`make install`, with headers and a
`pkg-config` file), follow `rdma-core/macos/README.md`, "Building".

For the rest of this guide:

```sh
export PATH=~/rdma-anywhere-build/tree/build/bin:$PATH
```

## 7. Connect two hosts

**Plug twice at first contact.**
- The first time two Macs are cabled together, the Mac whose accessory
  security asks shows "Allow accessory to connect?". Plug with the screen
  unlocked, and click **Allow**.
- The link then stays down. **Unplug the cable and plug it in again**: it
  comes up at the second plug.
- Two Macs that have already met come up at the first plug.

**More than one Thunderbolt path between Macs: the ports must be out of
macOS's bridge.** This means two cables between two Macs (for instance to
join them into one link: `docs/semantics.md`), three Macs in a triangle, or
one cable between two ports of the same Mac.
- macOS puts every Thunderbolt port into one bridge (`bridge0`, "Thunderbolt
  Bridge") and forwards broadcast packets between them. Its bridge runs no
  spanning tree, so a loop of cables circulates every broadcast packet that
  enters it, without end. A Mac whose "Thunderbolt Bridge" service is on, as
  macOS sets it up, sends such packets by itself within seconds of a link
  coming up (address configuration, neighbour discovery, Bonjour), and the
  storm starts at once: tens to hundreds of thousands of packets a second,
  several processor cores busy, every timing spoiled. A loop of Macs whose
  bridge has no service stays quiet until one broadcast enters it.
- The install script (section 5) takes this Mac's Thunderbolt ports out of
  the bridge, unless it was run with `keep-bridge`, and says so in one line.
  On a Mac where that step was skipped, run the tool yourself (it is in the
  extension's `build/` folder of section 4, and in the `bin` folder of
  section 6):

  ```sh
  rdmany_tb_bridge status
  sudo rdmany_tb_bridge free
  ```

  `status` shows what is there and what `free` would do. `free` takes the
  Thunderbolt ports out of the bridge's stored member list and gives each
  port a network service of its own. A port that is in no bridge is
  forwarded by nothing, so no loop can pass through this Mac any more, and a
  storm in progress stops at once. The change is stored in the system's
  network preferences: it holds across restarts, and nothing keeps running.
- What it changes: the system's network preferences only, in one commit. The
  "Thunderbolt Bridge" stays, empty; "Thunderbolt 1", "Thunderbolt 2" and so
  on appear as services, last in the order, with DHCP and automatic IPv6. It
  never touches Wi-Fi, Ethernet, a VPN or a bridge you made, and it stops
  with a line when it finds something it does not recognise. A Mac with
  several network locations needs `--all-locations`. (These two, the
  refusals and `--all-locations`, were tried on altered copies of real
  network preferences, not yet on a live Mac.)
- What you lose: the single Thunderbolt Bridge network and its address, and
  transit through this Mac between two Macs cabled to it. Each port has an IP
  interface of its own instead, with a link-local address as soon as its
  cable is in.
- To put everything back: `sudo rdmany_tb_bridge restore`. It removes the
  services it made, puts the ports back in the bridge, and says whether the
  network preferences are identical to the copy it kept. It then checks that
  the live bridge holds the ports again, and says so. (macOS takes a
  Thunderbolt port into a bridge only once the port's own IP configuration
  is off it, and does not try twice: where the system was too early, the
  tool asks the kernel itself. If a port is still out after twelve seconds
  it says which and ends with an error; the stored preferences are right in
  any case, and the system takes the port at the next restart.) With a loop
  of cables in place, putting the ports back brings the storm back: pull a
  cable first. Uninstalling the extension leaves the ports out of the
  bridge: `restore` is the way back.
- To keep the bridge instead: `sudo rdmany_tb_bridge private` marks the
  bridge's Thunderbolt ports private, and the kernel does not forward between
  private ports: a storm in progress stops. The mark lasts until the next
  restart; `private off` clears it.
- Without the tool, `sudo ifconfig bridge0 destroy` stops a storm at once,
  but only until that Mac restarts or a cable is plugged into it: macOS
  makes the bridge again whenever a new network interface appears. Removing
  the "Thunderbolt Bridge" service in System Settings does not remove the
  bridge: it is made from its definition, not from the service.
- The library says it too: on a Mac whose bridge joins two or more active
  Thunderbolt ports, the first device a program opens prints one line with
  the command, and says so when packets are circulating.
  `RDMANY_BRIDGE_CHECK=0` silences it. Any timing taken while
  packets circle is meaningless.

**Toward a Linux host, set the wire hop at the Mac's end.** A Mac picks its
first free hop, and the Linux module uses 10. Nothing negotiates it, and a
mismatch silently drops frames. Give every program on the Mac:

```sh
export RDMANY_TB_HOP=10 RDMANY_TB_PEER_HOP=10
```

## 8. Check it, then a first test

```sh
ibv_devinfo
```

**You should see** one device per cable to another host. On a Mac a
device's default name follows its port's network interface (`rdma_<enX>`)
and stays the same after a restart. With the peer present, its port is
active (values made up):

```
hca_id:	rdma_en2
	transport:			unspecified (4)
	fw_ver:				0.2.0
	node_guid:			1a2b:3c4d:5e6f:7081
	phys_port_cnt:			1
		port:	1
			state:			PORT_ACTIVE (4)
			active_mtu:		4096 (5)
			link_layer:		Ethernet
```

Listing the devices opens no cable.

A name given to a cable by its domain UUIDs
(`RDMANY_DEVICE_NAMES=<UUID>=<name>`) holds only until either Mac of that
cable restarts: a Mac's Thunderbolt domain UUIDs change at each restart, so
such a map must be made again afterwards
(`system_profiler SPThunderboltDataType` prints each port's domain UUID as
`Domain UUID`). Which end of a cable is end 1 can change from one boot of a
Mac to the next. Do not hard-code an end number or a LID; read them with
`ibv_devinfo` at each run.

`rdmany_devinfo` (`tools/diag/`, built alongside the library by
`check-macos.sh`) reads the extension's I/O registry services without opening
them and summarizes devices, versions and lane states.

The test is rdma-core's own ping-pong, unchanged. It uses an ordinary
network connection between the two hosts to exchange the queue pair
addresses; any network will do, Wi-Fi included. The data goes over the
cable. Below, `192.0.2.1` stands for the first host's address on that
network.

```sh
DEV=rdma_en2                       # an example: the name ibv_devinfo showed
# on the first host
ibv_rc_pingpong -d $DEV -g 0
# on the second host (its own DEV)
ibv_rc_pingpong -d $DEV -g 0 192.0.2.1
```

**You should see**, at both ends, two lines of this form, and status 0:

```
8192000 bytes in <t> seconds = <rate> Mbit/sec
1000 iters in <t> seconds = <time> usec/iter
```

The figures depend on the mode and the hosts. `benchmarks/README.md` has
measured ones, with their conditions. For ring mode, the faster, start the
programs with `RDMANY_TB_MODE=ring` at both ends of a cable between two
Macs; it needs the default build (ceiling 2). A process in ring mode must
end by itself: do not kill it or stop it in a debugger. The default mode in
0.2 is kernel-mediated.

If it does not work, see `docs/troubleshooting.md`.

## 9. Uninstall, and return to full security

1. Unplug the cables to other hosts, then:

   ```sh
   cd phy/thunderbolt/macos/kernel
   sudo sh uninstall.sh
   ```

   It refuses while a program uses the extension. **Restart** to complete
   the removal. (`sudo sh install.sh back` puts back the extension that was
   installed before this one instead.)
   It leaves the Thunderbolt ports out of macOS's bridge: it says whether
   the record of the install's change is there, and gives the command that
   puts the ports back, `sudo rdmany_tb_bridge restore` (section 7). Run it
   before you delete the clone and the work folder, which hold the tool.
2. Delete the work folder (`~/rdma-anywhere-build`).
3. Return to full security, in recoveryOS (as in section 3):
   - in **Utilities > Terminal**, run `csrutil enable`;
   - in **Utilities > Startup Security Utility**, choose **Full Security**;
   - restart.

