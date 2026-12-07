# The wire, and what a compatibility promise will cover

**Nothing is promised in 0.x.** Both ends of a link must run builds of the
same version; the format may change in any release before 1.0. From 1.0 on,
a change is versioned (a version number or a feature bit) and old and new
ends either agree or refuse each other with a message.

In 0.2 the check is already made: an end whose transport header has another
version or layout than this end's is refused at once, with a line naming
both, and there is no fallback toward a peer of another version.

When the promise is made it covers at least the following, each with its
version or feature bit, and a recorded exchange decoded by the other host
(a Mac and a Linux host must read each other's recordings):

1. **The frame and burst format** (`rdmany/include/rdmany/wire.h`): the
   magic (`RDMT`) and version, the burst header, the kinds (hello,
   acknowledgement, goodbye, operations, wrapped raw segments), the hello's
   contents and its feature bits (raw frames, the controllers' flow control,
   keep-alive, lanes, the resend stage and its check, one-sided operations,
   atomics, datagrams).
2. **The block each end writes in the other's memory**
   (`rdmany/include/rdmany/transport.h`): the header (magic `RDMB`), its
   version (3 in 0.2) and its layout word, which a peer of another version
   or layout is refused on, with a line; the table of channel slots, one per
   queue pair index; the records (16 bytes: a head, and a tail that carries
   an immediate) and the credits with their eager forms.
3. **The reliable stage's words in a channel slot**: its flag word at
   offset 0x10 and its count of messages taken at 0x18, with the rules for
   writing and reading them.
4. **The operations that ride the frame stream**: one-sided requests and
   answers (a 48-byte header: key, the two queue pairs, a request number,
   kind, flags, refusal code, length) and datagrams (a 64-byte header with
   the queue pair numbers, QKey, LID, flags, immediate data and GIDs).
5. **Stage R2**: the sequence each unit takes, the acknowledgements and the
   requests to send again, and the CRC-32C check each unit carries.
6. **The route layer's fields** in the burst header (destination, source, hop
   budget), its beacons, and the stripe's unit header (lanes).
7. **The rules that are behaviour and not bytes**: who may send a lane's
   first frame, the keep-alive periods and what silence means, the goodbye.
8. **The addresses a queue pair is given**: the LID as "port or node, plus
   one", and the two GID forms the engine reads (the link-local form with
   bytes 9 and 10 `RD`, and `::ffff:10.82.<cable>.<port>`).

The control page (`rdmany/include/rdmany/ctlpage.h`, magic `RDMC`) is local
to a process and its back end: it never crosses a cable and needs no
promise. It keeps the layout of the window primitive the engine was first
written for, and some of its words carry that primitive's vocabulary, which
`rdmany_info` prints and older comments use:

- `PORT`, and a peer slot's `port`: the ends' numbers on the cable (1 and 2
  by default; `RDMANY_SIM_GROUP` on a simulated cable). Older comments call
  them card ports or host ports.
- `LINK`: a speed code, a width, a clock mode, an up bit and a "clean" bit
  (`RDMANY_LINK_CLEAN`: the link passes the link rule, which checks the speed
  and the clock mode and reads no error counter); a peer's
  `RDMANY_PS_LINKS_CLEAN` (`links-rule-ok` in `rdmany_info`'s output) says
  the same of both ends. The back ends fill the word with fixed values
  (`phy/sim/backend_sim.c`; `rdmany/engine/backend_link.c` puts the link's
  speed code in it). The engine's verbs front reports the speed code as the
  port's speed (`ibv_query_port`); nothing acts on the width, the clock mode
  or the clean bits.
- Older comments call the program that fills the control page and numbers
  the peer slots "the manager": today that is the back end itself.

The kernel interfaces are versioned separately:
`rdmany/sys/linux/uapi/rdmany-abi.h` (the module's user-access commands;
its version is checked by the provider at start) and the Mac extension's interface
(`phy/thunderbolt/macos/kernel/rdmany_tb-macos-abi.h`, `RTBM_ABI`; the library
builds against its copy in `phy/thunderbolt/macos/user/`).
