# Default Dual License

Unless otherwise stated this software is available to you under a choice of
one of two licenses. You may choose to be licensed under the terms of the
OpenIB.org BSD (MIT variant) license (see `COPYING.BSD_MIT`) or the GNU
General Public License (GPL) Version 2 (see `COPYING.GPL2`), both included in
this repository. In SPDX terms: `GPL-2.0 OR Linux-OpenIB`.

This is rdma-core's own default, so that files can move between the two
projects in both directions. It is written as rdma-core writes it
(`GPL-2.0 OR Linux-OpenIB`); SPDX's newer spelling of the first term is
`GPL-2.0-only`, with the same meaning.

# Other Options

Individual source files may use a license different from the default. If a
license is declared in the file (an SPDX line at its top), it supersedes the
default.

# Copyright Holders

Copyright (c) 2026 Nicolas Baldeck.

Files written by others name their own copyright holders.

# License Catalog (Informative, Non Binding)

| Where | License | Why |
|---|---|---|
| everything not listed below | the default, `GPL-2.0 OR Linux-OpenIB` | the verbs library's port, the provider, the user-space links, the tools, the tests, the documents |
| `rdmany/sys/linux/kernel/`, `phy/thunderbolt/linux/kernel/`, `phy/soft/linux/` | `GPL-2.0-only` | the Linux kernel module's own code (it links the kernel's Thunderbolt and RDMA symbols) |
| `rdmany/linkcore/`, `tests/rdmany/linkcore/` | the default (except `test_devname.c` and `test_ids.c`, `GPL-2.0-only`) | the link core, shared by the Linux module and the Mac kernel extension, and its user-space model; compiled into the Linux module, where the module as a whole is GPL-2.0; `test_devname.c` and `test_ids.c` include slices of `rdmany/sys/linux/kernel/main.c` |
| `rdmany/sys/linux/uapi/rdmany-abi.h`, `rdmany/include/rdmany_priv.h` | `(GPL-2.0 WITH Linux-syscall-note) OR Linux-OpenIB` | user-kernel interface headers, in the form the kernel's own RDMA interface headers use, and a provider header shared with code built against them |
| `phy/thunderbolt/macos/kernel/` | the default | the Mac kernel extension, and `AppleTBFamily.h`, the project's own declarations of the system interface it uses, published for interoperability |
| `rdma-core/macos/patches/` | rdma-core's dual license | changes to rdma-core's own files |
| `rdmany/cm/patches/` | rdma-core's dual license | the change to rdma-core's `librdmacm` that puts the connection manager in user space |
| `integrations/libfabric/` | the default | the libfabric provider `rdmany`; its build compiles in libfabric's own utility code, fetched by `fetch.sh` from a libfabric release and not in this repository (libfabric's licenses: BSD-2-Clause or GPL-2.0) |
| files of rdma-core fetched by `rdma-core/macos/import.py` | rdma-core's licenses, as marked in each file | not in this repository; the import script takes them from an rdma-core release |
| `integrations/jaccl/*.patch` | MIT, the license of MLX (JACCL) | a change to that project |
| `integrations/llama.cpp/*.patch` | MIT, the license of llama.cpp | a change to that project |
| `integrations/exo/*.patch` | Apache-2.0, the license of exo | a change to that project |
| `COPYING.GPL2`, `COPYING.BSD_MIT` | the license texts themselves | |
