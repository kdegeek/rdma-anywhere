# Instructions for agents working in this repository

This file is public. See also [`AGENTS.md`](AGENTS.md) for the full project
overview, build/test commands, installation playbook, and usage guide.
Instructions that concern one maintainer's machines go in `CLAUDE.local.md`,
which git ignores.

## Language

Code, comments, commit messages and documents in English, whatever the
language of the conversation.

## What the project is

A universal RDMA toolkit across operating systems and processor
architectures: rdma-core's verbs API on every host, with a driver beneath it
for each transport. The tree holds today RDMA over Thunderbolt/USB4 cables
on Linux (x86-64) and macOS (arm64). Three parts, and the names follow them:

- the verbs library is rdma-core's in name and role (`rdma-core/<host>/`);
  nothing of ours is called `libibverbs` on Linux, and the macOS port's
  library is `libibverbs-rdma-anywhere`;
- `rdmany` is our provider and nothing else: its engine, its glue, its
  per-host seam, its kernel side (`rdmany/`); prefix `rdmany_`, `RDMANY_`,
  extension calls `rdmanydv_`;
- physical layers only move frames (`phy/<layer>/<host>/`), under the
  contract of `docs/link-interface.md`.

Never use the prefixes `rdma_` or `ibv_` for our own symbols, and never
shorten `rdmany`.

## Structure

Module first, host second. Do not add top-level directories; do not create
empty directories (`docs/building.md` says how the tree is organised).

## Build and test

```sh
make check        # Linux: engine, glue table, Linux link, link core model, Mac extension's tests;
                  # macOS: the engine, the glue table and the Mac extension's tests
make kmod         # the Linux module: build only, never load it without the maintainer's word
make provider-linux RDMA_CORE_BUILD=... RDMA_CORE_SRC=...
```

Keep builds modest (`-j8` at most). Tests run on simulated links only; no
test needs root, hardware or a loaded module. `docs/building.md` has the
rest.

## Coding style

rdma-core's (`CONTRIBUTING.md`): the kernel's style broadly, strictly in the
kernel module; verbs conventions above the link interface, negative errno
values below it; `RDMANY_*` environment variables read once; an SPDX line on
every source file, script and build file.

## Commits

- No co-author or co-signature trailer naming an AI assistant, ever.
- No `Signed-off-by:` line added by an agent: a sign-off is a person's
  certification.
- Commit only when asked. Install the hooks (`sh tools/install-hooks.sh`)
  and never bypass them.

## What must never appear in the tree or in a commit message

- names, host names, addresses, account names, key paths and home paths of
  any machine of a maintainer's bench;
- hardware of other projects, and the names of projects this one came from;
- anything derived from a vendor's binaries: no dump, no disassembly, no
  decompiled code, no text of a vendor's. **One exception, decided by the
  maintainer**: the project's own declarations of the system interface the
  Mac kernel extension binds to (`phy/thunderbolt/macos/kernel/AppleTBFamily.h`),
  published for interoperability. A change to that file states what it adds
  for a caller and nothing about the vendor's code, and is the maintainer's
  to review; nothing else of that kind enters without the maintainer's
  decision;
- anything from `exploration/` (private, ignored by git).

The maintainer's private word list (`exploration/forbidden-words.txt`) is the
reference, and the hooks enforce it. When in doubt, leave it out and ask.

## Renames

The tree uses its present names only. Do not add fallbacks that read older
names of variables, libraries or devices.
