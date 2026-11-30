# Splitting the Linux module into `rdmany` and `rdmany_tb`

Today one module, `rdmany_tb.ko`, is built from four directories
(`rdmany/sys/linux/kernel/Makefile` copies them into one build directory):

| Source | Side | What it is |
|---|---|---|
| `rdmany/sys/linux/kernel/main.c` | `rdmany` | the module, its parameters, the environment the core asks for (pages, lane numbers, the slow work), the software cable's set-up |
| `rdmany/linkcore/linkcore.c`, `linkcore.h` | `rdmany` | the link core, shared with the Mac kernel extension: lanes, their states, the incident rules |
| `rdmany/sys/linux/kernel/ibdev.c`, `rdmany_kernel.h` | `rdmany` | the RDMA device registered with the kernel's RDMA core |
| `rdmany/sys/linux/uapi/rdmany-abi.h` | `rdmany` | the device's user-access interface (commands, attributes, the status page) |
| `phy/thunderbolt/linux/kernel/hw_tb.c` | `rdmany_tb` | the back end for Thunderbolt/USB4 host interfaces |
| `phy/soft/linux/hw_soft.c`, `hw_soft.h` | `rdmany_soft` (or `rdmany`) | the software cable |

**Decided by the maintainer (2026-11-29)**: the modules will be `rdmany` (the
RDMA device and the link core), `rdmany_tb` (the Thunderbolt/USB4 back end)
and `rdmany_soft` (the software cable); the user-access header is
`rdmany/sys/linux/uapi/rdmany-abi.h`. The split itself is still to be written.

The interface between the two sides is `struct lcore_hw_ops` and the core's
calls (`docs/link-interface.md`, section 3). This page lists what a split
into two (or three) modules needs. Nothing of it is done.

1. **Exported symbols.** `rdmany` exports what a back end calls:
   `lcore_pos_init`, `lcore_pos_peer`, `lcore_pos_destroy`, `rdmanyk_kpos_init`,
   `rdmanyk_kpos_stop`, `rdmanyk_ibdev_add`, `rdmanyk_ibdev_del`, `rdmanyk_host_id`,
   `rdmanyk_hash`, with `EXPORT_SYMBOL_GPL` and a namespace of their own
   (`MODULE_IMPORT_NS` in the back ends).
2. **Registration instead of direct calls.** `main.c` calls the
   Thunderbolt back end (`rdmanyk_tb_init`, `rdmanyk_tb_exit`) and
   sets the software cable up itself. With two modules a back end
   registers itself with `rdmany` at its own load (a small
   `lcore_backend_register()`/`unregister()` pair), and `rdmany` keeps the list
   of positions.
3. **Lifetime.** A position's `ops` and `hw` belong to the back end: while
   any position of a back end exists, its module must not unload (a module
   reference per position, or `lcore_pos_destroy` of every position in the
   back end's exit before it returns, which `lcore_pos_destroy` already
   promises). Unloading `rdmany` with a back end loaded is refused by the
   symbol references.
4. **Parameters.** `reg_max_mb` and `trust_max` stay with `rdmany`; `tb` goes
   with `rdmany_tb`; `soft` and `soft_listen` go with the software cable.
5. **The user-access header** describes the RDMA device, not the Thunderbolt
   layer: it is `rdmany/sys/linux/uapi/rdmany-abi.h` already (renamed before
   the split); the identifiers inside it keep their `rdmany_tb_`/`RDMANY_TB_`
   names until the split renames them with the module. The driver identifier
   and the modalias the provider matches (`rdmany:...`) stay with `rdmany`.
6. **Builds and packages.** One Kbuild per module (or one Kbuild with two
   `obj-m`), `Module.symvers` passed from `rdmany` to the back ends' build,
   and a DKMS package per module or one for all.
7. **Tests.** The user-space model (`tests/rdmany/linkcore/`)
   compiles the core with the software cable; it is unaffected, and is the
   place to test a registration order (a back end loaded before or after a
   position's peer appears).
