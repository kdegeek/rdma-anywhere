# llama.cpp: its Apple-style RDMA transport on a system that is not Apple's

llama.cpp's RPC back end has two RDMA transports that do not talk to each other
(`ggml/src/ggml-rpc/`): a reliable-connected one for Linux (`transport.cpp`) and
an unreliable-connected, two-sided one for Apple's RDMA over Thunderbolt
(`transport-apple.cpp`). Upstream builds the second only on Apple systems. A
Mac that speaks it therefore has no Linux peer.

`0001-rpc-apple-style-rdma-transport-on-libibverbs.patch` lets a Linux build
speak the Apple-style transport over `libibverbs`. It applies to commit
`115deee8ecfbbacb1ab8a6137b62aac1f2f0724d`. It is a working patch for our own
builds and trials; nothing in this folder is written for upstream.

## What it changes

Two files, 22 added lines, nothing removed.

- `ggml/src/ggml-rpc/CMakeLists.txt`: a new option `GGML_RPC_RDMA_APPLE_STYLE`,
  off by default. On a system that is neither Apple's nor Windows, with the
  RDMA transport enabled, it compiles `transport-apple.cpp`, defines
  `GGML_RPC_RDMA_APPLE` and links `libibverbs` normally (no weak link). On an
  Apple system the option has no effect: the branch for Apple comes first and
  is untouched. With the option off the build is what it was. If the option
  is set and the RDMA transport is not enabled (no `libibverbs` found), CMake
  prints a warning: such a build would fall back to TCP without a word.
- `ggml/src/ggml-rpc/transport-apple.cpp`: `rdma_library_present()` decides at
  run time whether RDMA exists by opening `/usr/lib/librdma.dylib`. On a
  system that is not Apple's that file never exists, so a build that merely
  compiled would always answer "continuing with TCP". There the function now
  returns true: the library is linked normally, its symbols are there.

## How to build

On a Linux host that has rdma-core's development files:

```sh
git apply 0001-rpc-apple-style-rdma-transport-on-libibverbs.patch
cmake -B build -DGGML_RPC=ON -DGGML_RPC_RDMA=ON -DGGML_RPC_RDMA_APPLE_STYLE=ON
cmake --build build --target ggml-rpc-server llama-completion
```

CMake must report `RDMA transport enabled (Apple-style UC over libibverbs)`.

For a host with no rdma-core the two programs can be linked
statically with the stock `libibverbs` of rdma-core 61.0 and the provider
`rdmany` (the objects `rdma-core/linux/build-provider.sh` makes), by giving CMake the library as
a list:

```sh
cmake -S <llama.cpp> -B <build> -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=OFF -DCMAKE_EXE_LINKER_FLAGS=-static \
  -DGGML_RPC=ON -DGGML_RPC_RDMA=ON -DGGML_RPC_RDMA_APPLE_STYLE=ON \
  "-DRDMA_LIB=<out>/provider.o;<out>/eng/eng.o;<rdma-core build>/lib/statics/libibverbs.a;<rdma-core build>/util/librdma_util.a;<rdma-core build>/ccan/libccan.a" \
  "-DCMAKE_C_FLAGS=-I<rdma-core build>/include" "-DCMAKE_CXX_FLAGS=-I<rdma-core build>/include" \
  -DGGML_NATIVE=OFF -DGGML_AVX=ON -DGGML_AVX2=ON -DGGML_FMA=ON -DGGML_F16C=ON -DGGML_BMI2=ON -DGGML_AVX_VNNI=ON \
  -DGGML_OPENMP=OFF -DLLAMA_OPENSSL=OFF -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_EXAMPLES=OFF -DLLAMA_BUILD_SERVER=OFF
cmake --build <build> --target ggml-rpc-server llama-completion -j8
```

(`llama-cli` at this commit needs the server library; `llama-completion` is
the client used here.)

On the Mac the project's own build is used unchanged, its Metal back end
included, with the RDMA library named by path: in the run recorded here,
the engine's own library (`-DGGML_RPC=ON -DGGML_RPC_RDMA=ON
-DRDMA_LIB=<repository>/build/engine/librdmany-engine.dylib`, from
`make -C rdmany/engine`). That run found it through `DYLD_LIBRARY_PATH`
(the library has no run-path install name: `rdmany/engine/Makefile` links
it under its build path), on a program started directly; macOS drops that
variable when a protected program such as
`/bin/sh` starts the process (`rdma-core/macos/README.md`, "Running"). The
ported library (`libibverbs-rdma-anywhere`) is found by a run path instead;
this build has not been recorded with it.

## What a run needs

llama.cpp picks the RDMA device whose GID table holds the local address of
its bootstrap TCP connection. Our links have no IP interface, so each end's
device is given the address of its end of that connection, a designated
address:

- Linux kernel device: `echo "1 <address>" > /sys/class/infiniband/<device>/designated`
- the Mac's library: `RDMANY_DESIGNATED=<address>` in the process's environment.

`GGML_RPC_NO_RDMA=1` on either peer forces TCP (upstream's own switch).

The server runs with `RDMANY_ON_LINK_LOSS=error` in its environment
(`ggml-rpc-server`; the client keeps the default). A server must survive a
client that vanishes: one killed, or whose cable is pulled. By default the
provider stops a process when one of its queue pairs fails for any cause
other than its own destroy or modify. That default is for programs that never
look at a completion's status (`the engine's design notes`, section 20). Both of
llama.cpp's transports look at every completion's status: `rdma_poll()` in
`transport.cpp` and `progress()` in `transport-apple.cpp`. On an error they
end that connection only, and the server's accept loop takes the next client.
A client that closes in order while the server has nothing to send to it
stops nobody under either setting. One that closes in the middle of a reply
would stop the server under the default.

Two cables to one host. llama.cpp makes one queue pair per connection, on the
one device it picked, so it cannot spread a peer's traffic over two devices
itself. With `RDMANY_JOIN_DEVICES=<device>,<device>` in the environment of
both ends (each end its own two devices, as `ibv_devices` shows them: on a
Mac `rdma_en2,rdma_en3`, on Linux `rdmany0,rdmany1`), the cables of those
devices are one link: whichever device of the
join llama.cpp picks (by its GID, or `GGML_RDMA_DEV`), its queue pair runs on
both cables. Each device keeps its own GIDs, so the designated address stays
on the device it was written to. Without the setting each cable is a link of
its own (the default), and the second cable is not used by llama.cpp.
`-lv 4` on the client shows the transport's lines in its log.

## What was run (2026-11-29)

Two trials were run: server and client as two processes on the Linux
module's software cable; then a Linux host (Intel controller) and a Mac over
their Thunderbolt cable, in both directions. In each, both logs name the RDMA transport and the text
generated at temperature 0 is the same over RDMA and over TCP.

One thing the trials show that a reader of the logs should know: when a
client closes a connection, the server logs `recv wc error: status=5`. Our
engine completes the receives still posted with a flush error when the peer's
queue pair goes, as verbs prescribes; Apple's stack gives no such notice on
an unreliable queue pair. The transport treats it as the end of that
connection, which it is.

## llama.cpp unmodified (its reliable transport on Linux)

llama.cpp at the same commit with no patch (`-DGGML_RPC_RDMA=ON` only) was run on the
Linux module's software cable, each process told its device and GID index (`GGML_RDMA_DEV`, `GGML_RDMA_GID`;
our GID entries are not typed RoCE, so its own search by address finds none).

It runs over RDMA since the provider raises completion events (a sleeping consumer wakes within about
1 ms of a completion, `docs/semantics.md`): on the software cable, and between a Mac and a Linux host
with this transport at both ends (`README-linux-style-on-macos.md`). Before events existed llama.cpp
fell back to TCP, because it binds its completion queues to a completion channel; `rdmany_devtest rclike`
makes the same calls as that transport without the channel.

## Optional: `0003-rpc-rdma-match-a-gid-of-any-type-by-address.patch`

For llama.cpp's reliable transport on Linux (`transport.cpp`, `rdma_probe()`, commit `115deee`): its own search takes a
GID entry whose bytes equal the local address of its TCP connection only if the entry is typed RoCE v2 or v1. Ours are
typed InfiniBand, so it finds none. The patch (7 added lines) takes, as a third choice after v2 and v1, an entry of any
other type with those bytes. It is optional: the unmodified program runs once `GGML_RDMA_DEV` and `GGML_RDMA_GID` are
set. It is not needed on the Mac.

## Fewer waits per token on the Linux-style transport (`0004`)

`0004-rpc-batch-rdma-sends-queue-small-sets-profile.patch` applies to commit
`115deee8ecfbbacb1ab8a6137b62aac1f2f0724d`, with or without `0001` to `0003`. It
touches two files, `ggml/src/ggml-rpc/transport.cpp` and `ggml/src/ggml-rpc/ggml-rpc.cpp`.

**It does not change the protocol.** The same bytes cross the connection in the
same order. Only two things change: how the bytes are grouped into RDMA
messages, and when the calling thread waits. So a patched end works with an
unpatched one.

**What it does:**
- The parts of one request leave as one RDMA message, flushed before a response
  is awaited.
- Requests that expect no response are batched while the dispatcher has more
  queued.
- A `SET_TENSOR` into a compute buffer of at most 1 MiB is copied and queued
  instead of blocking the caller. At most 64 MiB of such copies may wait per
  server. The data is copied before the call returns, and every later command
  that can read the tensor goes through the same queue and connection, so it
  sees the data. This is what the scheduler does with every split input, once
  per token. Weights and larger writes keep the blocking zero-copy path.
- `GGML_RPC_PROFILE` adds counters per command.

**Its switches,** read from the environment, so one binary serves both sides
of an A/B:

| Variable | Effect | Default |
|---|---|---|
| `GGML_RPC_RDMA_NO_COALESCE=1` | each part of a request is its own RDMA message again | coalescing on |
| `GGML_RPC_NO_BATCH=1` | no batching of requests without a response | batching on |
| `GGML_RPC_SYNC_SET=1` | `SET_TENSOR` blocks as before | queued small sets on |
| `GGML_RPC_IDLE_SKIP=1` | `synchronize()` and events complete at once when nothing is in flight | off |
| `GGML_RPC_BUSY_SPIN=1` | the caller and the dispatcher spin instead of sleeping (both block again after 100 ms without a command) | off |
| `GGML_RPC_PROFILE=N` | counters every N graph computations (1: every 64), at both ends | off |

The first three switches are on by default; `GGML_RPC_IDLE_SKIP` and
`GGML_RPC_BUSY_SPIN` stay off by default.

SHA-256 of the patch:
`86c12cac18ba290b4ae0639d7744667d40158d8bc95d6a5d7d589fa265d1cefd`.
