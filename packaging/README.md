# Packaging

Nothing is packaged yet. One target installs: the macOS port's `make install`
(the library under `<prefix>/lib/rdma-anywhere/`, the public headers, the
stand-in headers, the examples, an empty configuration folder and a
pkg-config file; see `rdma-core/macos/Makefile`). What a full install still
needs, per piece (to be written unless said):

| Piece | Linux | macOS |
|---|---|---|
| the verbs library | the distribution's | done by `make install` of the port (above); not yet: a signature, and a check with System Integrity Protection on |
| the provider | `librdmany-rdmav<N>.so` in the distribution's providers directory and a `rdmany.driver` file in `libibverbs.d`; one package per rdma-core generation | linked into the library |
| the kernel piece | the module through DKMS; a udev rule for the device node's group; a modules-load file | the kernel extension, signed, with its install and uninstall scripts (they exist beside it) |
| the tools | `rdmany_perf`, `rdmany_info`, `rdmany_relay`, `rdmany_devtest` | the same, but `rdmany_devtest` |
| signing | none needed | a developer signature for the library and the extension; a check on a Mac with System Integrity Protection on |

Distribution folders (`debian/`, `redhat/`, `suse/`, a macOS installer)
will live here.
