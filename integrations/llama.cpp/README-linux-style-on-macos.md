# llama.cpp: its Linux-style RDMA transport on macOS

llama.cpp's RPC back end has two RDMA transports that do not talk to each other
(`ggml/src/ggml-rpc/`): a reliable-connected one over `libibverbs`
(`transport.cpp`) and an unreliable-connected, two-sided one over Apple's
`librdma` (`transport-apple.cpp`). Upstream builds the first only on systems
that are not Apple's.

`0002-rpc-linux-style-rdma-transport-on-macos.patch` lets a macOS build use the
first over an rdma-core `libibverbs` given by path, so that a Mac runs the
transport a Linux build runs, unchanged in what it does. It applies to commit
`115deee8ecfbbacb1ab8a6137b62aac1f2f0724d` and does not depend on `0001`; the
two also apply together (the CMake hunk of `0002` moves by 7 lines). It is a
working patch for our own builds and trials.

## What it changes

Two files, two hunks, 18 lines added, 1 removed.

- `ggml/src/ggml-rpc/CMakeLists.txt`: a new option `GGML_RPC_RDMA_LINUX_STYLE`,
  off by default, with no effect on systems other than Apple's. On an Apple
  system it skips the Apple branch (weak link of `RDMA_LIB`,
  `GGML_RPC_RDMA_APPLE`, `transport-apple.cpp`) and takes the other one:
  `RDMA_LIB` linked normally and only `GGML_RPC_RDMA` defined, so
  `transport.cpp` compiles its Linux-style part. CMake then prints
  `RDMA transport enabled (Linux-style RC over libibverbs)`.
  With the option on, configuration **stops** (`FATAL_ERROR`) when `RDMA_LIB`
  was not given, when it names a `librdma.*`, or when `GGML_RPC_RDMA` is off.
  Without a path, `find_library(RDMA_LIB rdma)` finds Apple's `librdma` on
  macOS 26. Linking it to a transport written against rdma-core's API would be
  wrong. Falling back to the Apple-style transport would give a build that
  cannot talk to a Linux peer. Falling back to TCP would give a build that
  looks right and never uses RDMA. Any of the three would make a trial prove
  nothing, while a stop costs one more configure. The name test also catches
  an Apple `librdma` left in the cache by an earlier configure.
- `ggml/src/ggml-rpc/transport.cpp`: macOS has no `POLLRDHUP`. When the
  Linux-style transport is built on an Apple system, `POLLRDHUP` is defined as
  `POLLIN` (line 34). The transport uses it twice, both times only to learn
  that the TCP peer has gone:
  - `tcp_peer_closed()` (lines 213-218) runs after every 2^20 empty polls of a
    completion queue, as a non-blocking `poll()`.
  - `rdma_wait_event()` (lines 421-431) sleeps in `poll()` on the completion
    channel and the TCP socket once the connection has been idle for 100 ms.

  In both, a close fails the send or receive and the connection ends. A peer's
  close (FIN or reset) makes the socket readable on macOS. macOS may also set
  `POLLHUP`, but the patch does not rely on that. All bytes of the hello or
  caps exchange are read before the upgrade and nothing crosses the socket
  after it, so readable means closed. `transport-apple.cpp` reads it the same
  way. Defining `POLLRDHUP` as 0 would instead leave the second `poll()` asking
  for no event on that socket.

Nothing else in the Linux-style part needs a change on macOS. It uses no
`SOCK_CLOEXEC`, `SOCK_NONBLOCK`, `MSG_NOSIGNAL`, `<endian.h>`, `<linux/*.h>`,
`eventfd`, `epoll`, `accept4` or `madvise`. `aligned_alloc` exists from
macOS 10.15 in C++17, and its sizes here are multiples of the alignment.

## How to build on a Mac

```sh
git apply 0002-rpc-linux-style-rdma-transport-on-macos.patch
V=<tree>     # the verbs library's headers: <tree>/compat/darwin, <tree>/include
L=<folder>   # the folder that holds libibverbs-rdma-anywhere.1.dylib
cmake -B build -DCMAKE_BUILD_TYPE=Release \
  -DGGML_RPC=ON -DGGML_RPC_RDMA=ON -DGGML_RPC_RDMA_LINUX_STYLE=ON \
  -DRDMA_LIB=$L/libibverbs-rdma-anywhere.1.dylib \
  "-DCMAKE_C_FLAGS=-I$V/compat/darwin -I$V/include" \
  "-DCMAKE_CXX_FLAGS=-I$V/compat/darwin -I$V/include" \
  -DCMAKE_BUILD_RPATH=$L
cmake --build build --target ggml-rpc-server llama-completion -j
```

- **Include directories.** The CMake file sets none for the verbs headers, so
  they go through the compiler flags, `compat/darwin` first. Every source of
  the build sees them. At this commit, the header names `compat/darwin` stands
  in for (`endian.h`, `malloc.h`, `sys/sysmacros.h`, `linux/*`) are included
  elsewhere only under Windows or Linux guards, or in back ends a Mac build
  leaves out.
- **Run path.** The library's install name is
  `@rpath/libibverbs-rdma-anywhere.1.dylib`, so a binary finds it only through
  an `LC_RPATH`. CMake may add the folder by itself; `CMAKE_BUILD_RPATH` makes
  sure. Check `otool -L build/bin/libggml-rpc.dylib`: it must name
  `@rpath/libibverbs-rdma-anywhere.1.dylib` and no `librdma`. Then check
  `otool -l build/bin/ggml-rpc-server | grep -A2 LC_RPATH`. `DYLD_LIBRARY_PATH`
  also works, except when a protected program such as `/bin/sh` or
  `/usr/bin/env` starts the binary, because macOS drops the variable there.
- **Targets.** `ggml-rpc-server` (`tools/rpc/rpc-server.cpp`) is the server.
  `llama-completion` is the client: give it its usual arguments plus
  `--rpc <server address>:<port>`. `llama-cli` would also work as a client, but
  at this commit it links the server library (`tools/cli/CMakeLists.txt`), so
  it is the heavier build.

## What a run needs

How the transport picks its device (`rdma_probe()`, `transport.cpp` lines
224-353), on each connection:

1. If `GGML_RPC_NO_RDMA` is set to anything, nothing is probed (line 611).
2. The local address of the TCP connection (`getsockname`) becomes the target
   GID `::ffff:a.b.c.d`. The RPC sockets are always IPv4.
3. Devices are tried in `ibv_get_device_list()` order. A device is skipped if
   `GGML_RDMA_DEV` is set to another name (line 245) or if
   `ibv_query_port(port 1)` fails (line 251). The port's state is not looked
   at.
4. Without `GGML_RDMA_GID`, the transport scans GID indexes
   `0 .. gid_tbl_len-1` with `ibv_query_gid_ex()` (line 264) and keeps the
   entries whose 16 bytes equal the target. It takes the first one typed
   RoCE v2 (line 266), or else the first typed RoCE v1 (line 268). Entries
   typed IB are ignored.
   With `GGML_RDMA_GID=<n>`, index `n` is taken on the first device that passes
   step 3, whatever it holds; its type only goes into the log.
5. The first device with an index wins. Its port's `active_mtu` becomes the
   path MTU. If no device has an index, the connection stays on TCP.

The project's provider puts each address of `RDMANY_DESIGNATED=<a.b.c.d>` in
GID entries 1 to 3 as `::ffff:a.b.c.d`, with the type text `IB/RoCE v1`. The
library has no kernel interface for GID entries, so rdma-core's own fallback
reads that text. For `IB/RoCE v1` it asks the port for its link layer:
Ethernet gives `IBV_GID_TYPE_ROCE_V1`, while InfiniBand or unspecified gives
`IBV_GID_TYPE_IB` (rdma-core 61, `libibverbs/cmd_device.c`,
`query_sysfs_gid_entry()`). The provider reports an Ethernet link layer, so
the designated entry passes the test at line 268 as RoCE v1, and the log
reads `gid=1 RoCEv1`. A zero GID makes `ibv_query_gid_ex()` fail and is
skipped.

So, on each host:

- Set `RDMANY_DESIGNATED` to that host's own address on the TCP connection. On
  the client, that is the source address the system picks to reach the
  server. On the server, it is the address the client dials. The server binds
  to `127.0.0.1` unless given `-H`.
- If a host has more than one device, name the device. An entry without a
  device name applies to every device, and then the first device in list
  order wins, whatever the state of its port. Use
  `RDMANY_DESIGNATED=<device>=<a.b.c.d>` or `GGML_RDMA_DEV=<device>`.
- The peer can be a Linux host running llama.cpp at the same commit with no
  patch (`-DGGML_RPC_RDMA=ON`), or a Mac built with this patch.

## What the logs print

`ggml-rpc-server` uses ggml's default logger, which writes every level to
stderr. `llama-completion` shows ggml's information lines only with `-lv 4`
(or `-v`) and its debug lines only with `-lv 5`. Warnings always show. Line
numbers are those of the patched files.

- `  transport      : TCP (RDMA auto-negotiate enabled)`: the server at
  start, `ggml-rpc.cpp:2734`. It means an RDMA transport was compiled in, not
  which one.
- `RDMA probed: dev=<name> gid=<n> RoCEv1 qpn=<n> inline=<n>`:
  `transport.cpp:350`.
- `RDMA activated: qpn=<local>-><remote> mtu=<bytes> rx_depth=24`:
  `transport.cpp:415`.

These two lines are the Linux-style transport's own; the Apple-style one
prints `RDMA(Apple/UC) ...`. Each connection prints its pair, and a client
may open several connections in a row at start.

- With `GGML_RPC_DEBUG=1`: `[rpc_serve_client] client connected, transport: RDMA`
  (server, `ggml-rpc.cpp:2630`) and
  `[negotiate_hello] handshake ok: server version 10.0.2, transport: RDMA`
  (client, `ggml-rpc.cpp:556`).
- Falling back:
  - `[update_caps] peer does not support RDMA, continuing with TCP`
    (`transport.cpp:648`): this side probed and the peer did not.
  - `RDMA activate failed, staying on TCP` (`transport.cpp:663`): a
    transition was refused.
  - `[get_caps] RDMA probe failed, continuing with TCP` (`transport.cpp:632`,
    needs `GGML_RPC_DEBUG=2`): no device or GID matched, or an object could
    not be made.
- `RDMA CQ wc error: status=<n> (<text>) vendor_err=0x<n>`
  (`transport.cpp:453`): a failed completion. It ends that connection.
  **With status 5 (`Work Request Flushed Error`) on a server at the moment a
  client closes, it is expected**: the provider completes the receives still
  posted with a flush error when the peer's queue pair goes, as verbs
  prescribes, and the connection it ends had ended. Seen in one RDMA run of
  six between two Macs; the Apple-style transport over the same provider
  shows the same line (`0001`'s README).

## How to force TCP

Set `GGML_RPC_NO_RDMA=1` on either peer. Its presence is enough; the value is
not read (`transport.cpp:611`). If the other peer probed, it then logs the
warning of line 648. A build without RDMA needs both `GGML_RPC_RDMA=OFF` and
`GGML_RPC_RDMA_LINUX_STYLE=OFF`, since the option stops a configure that has
RDMA off.

## What it does not do

- It does not interoperate with the Apple-style transport. A Mac built with
  this option talks RDMA to Linux builds and to Macs built the same way, not
  to stock Mac builds. The negotiation does not detect a mix, so both ends
  must use the same transport.
- It changes nothing in what the transport does: queue pair attributes, chunk
  size, receive ring, spin time and peer checks are upstream's. It does not
  touch `transport-apple.cpp`, Linux builds, or Apple builds with the option
  off.
- It sets no include directory and no run path in CMake. Both come from the
  command line, as above.
- It adds no IPv6 support and no `SIGPIPE` handling. Upstream has neither on
  any system.
- One case behaves differently from Linux: a TCP byte arriving on a connection
  already moved to RDMA. That happens only when one end failed its activation
  and the other did not. On macOS such a byte ends the connection; on Linux
  it goes unseen and the wait goes on.

Status: llama.cpp at that commit, with this patch and nothing else changed,
was built on a Mac as described above. The transport then ran between two
Macs in both directions, each log naming the RDMA transport and the text
generated at temperature 0 equal to the text over TCP, and between a Mac and
a Linux host.
