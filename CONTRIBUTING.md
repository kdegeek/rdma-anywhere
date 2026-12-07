# Contributing

## Where things go

The tree is module first, host second (`docs/building.md`, "How the tree is
organised"). A change to
the verbs library's port goes under `rdma-core/<host>/`; to the provider,
under `rdmany/` (the engine, the glue and the link core are common to every
host; what differs goes in `rdmany/sys/<host>/`); a new physical layer gets
`phy/<layer>/<host>/` and follows `docs/link-interface.md`. Tests mirror the
module and host they test, under `tests/`.

## Style

rdma-core's, which is the Linux kernel's broadly:

- C (GNU99/GNU11), tabs eight columns wide, lines of about 80 columns in new
  code (the present code is longer in places and will be reformatted),
  `static` functions named `<provider>_<operation>`;
- a provider's operations follow verbs' conventions (0 or an error number;
  NULL and `errno`); the link interface and the code beneath it return 0 or
  a negative error number, as the kernel does;
- the Linux kernel module follows the kernel's style strictly (checkpatch
  and sparse);
- the Mac kernel extension is C++ in IOKit's dialect (no exceptions, no
  run-time type information);
- environment variables are `RDMANY_*`, read once;
- one SPDX licence line at the top of every source file, script and build
  file (`COPYING.md` says which); documents, property lists and patches
  against other projects carry none.

## Before a change

```sh
make check
```

must pass on Linux; on a Mac, `make check` (the engine, the glue's table of
links and the Mac extension's tests) and, for a change
to `rdma-core/macos/`, `rdmany/verbs/`, `rdmany/include/`, `rdmany/engine/`,
`rdmany/sys/macos/` or `phy/thunderbolt/macos/user/`,
`make check-macos`. A change to
the kernel module also builds with `make kmod`; a change to the provider
also builds with `make provider-linux` (`docs/building.md`). A change that
alters what a program sees through verbs updates `docs/semantics.md`; a
change to the bytes on a cable updates `docs/wire.md`.

## Commits

- One change per commit, with a message that says what and why. Commit
  messages are public.
- No sign-off line is asked for, and no rule on tools used to write a
  change: the author answers for every line.

## The hooks (maintainers only)

```sh
sh tools/install-hooks.sh
```

points git at `tools/hooks/` (`pre-commit`, `commit-msg`). An outside
contributor does not install them. They refuse a
commit that stages anything under `exploration/` or `CLAUDE.local.md` (a
maintainer's private, ignored files), any line, path or message that
matches the maintainer's private word list (`exploration/forbidden-words.txt`,
or `$RDMANY_WORDS`), and an AI co-author trailer. Without a word list they
refuse every commit.

## What the tree never names

Bench machines and their host names, addresses, account names, key or home
paths; hardware of other projects. Figures carry the controllers they were
measured on, never a machine's name.

## What derives from a vendor's binaries

Nothing derived from a vendor's binaries enters the tree: no dump, no
disassembly, no decompiled code, no text of a vendor's. **One exception was
decided by the maintainer**: the project's own declarations of the system
interface that the Mac kernel extension binds to
(`phy/thunderbolt/macos/kernel/AppleTBFamily.h`), published for
interoperability. A change to that file is reviewed by the maintainer, states
what it adds for a caller and nothing about the vendor's code. Nothing else of
that kind is accepted without the maintainer's decision.

## Reporting

Bugs: the repository's issues (https://github.com/nbald/rdma-anywhere/issues).
Questions, and results on hardware not listed in `README.md` or
`benchmarks/README.md`: its discussions
(https://github.com/nbald/rdma-anywhere/discussions). Vulnerabilities:
`SECURITY.md`.
