# rdma-core on Linux

On Linux the verbs library is the distribution's own rdma-core, untouched:
nothing of ours replaces `libibverbs`. This directory holds only what builds
our provider against it:

- `build-provider.sh <rdma-core build tree> <rdma-core source tree> <output>`:
  the provider `rdmany` as the plug-in the distribution's shared library
  loads (`librdmany-rdmav<N>.so`), and a static tool set with the provider
  linked in, for a host with no rdma-core installed.

A provider is built against rdma-core's private provider interface
(`infiniband/driver.h`), which distributions do not install and whose
generation changes between releases: build against the source tree of the
version the host runs. `docs/building.md` has the steps; `make
provider-linux` at the top calls this script.
