#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
"""env_page.py - docs/environment.md against the plain binaries of this system.

The page lists every RDMANY_* variable a plain build reads, with the system that reads it (Linux, macOS or both).
This check reads the strings of the plain binaries given (the libraries, the provider, the plug-ins and the tools of
this system, as built by the public checks; never a testing copy) and fails:
  - for a name a plain binary holds that the page does not list ("read and not documented");
  - for a name the page lists for this system that no plain binary holds ("documented and not read");
  - for a test switch (RDMANY_TEST_*) in a plain binary: test switches exist only in a testing build.

  env_page.py <page> <system: linux|macos> <binary> [<binary>...]
  env_page.py --self-test <page> <system> <binary> [<binary>...]
      the two must-fails: the page with one variable taken out must fail as "read and not documented", and the page
      with an invented variable added must fail as "documented and not read"; then the real check
"""
import os
import re
import sys

NAME = re.compile(rb'(?<![A-Za-z0-9_])RDMANY_[A-Z0-9_]*[A-Z0-9]')
ROW = re.compile(r'^\| `(RDMANY_[A-Z0-9_]+)` \| ([^|]*) \|')


TEST_HEAD = '## Test-only names that plain builds read'
TEST_ROW = re.compile(r'^- `(RDMANY_TEST_[A-Z0-9_]+)`$')


def page_names(text):
    out = {}
    for line in text.split('\n'):
        m = ROW.match(line)
        if m:
            out[m.group(1)] = m.group(2).strip().lower()
    return out


def page_test_names(text):
    """The test-only names the page says plain builds read (a stated limit), from its section of them."""
    out, inside = set(), False
    for line in text.split('\n'):
        if line.startswith('## '):
            inside = line.strip() == TEST_HEAD
            continue
        m = TEST_ROW.match(line)
        if inside and m:
            out.add(m.group(1))
    return out


def loaded_bytes(path):
    """What the program itself holds: its read-only and data sections (ELF: objcopy keeps .rodata and .data; a
    Mach-O file is read with its debug information stripped by strip -S). Debug information names every enum and
    macro, which are no settings."""
    import subprocess
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        out = os.path.join(d, 'sections')
        with open(path, 'rb') as f:
            magic = f.read(4)
        if magic == b'\x7fELF':
            cmd = ['objcopy', '-O', 'binary', '--only-section=.rodata', '--only-section=.data', path, out]
        else:
            cmd = ['strip', '-S', '-o', out, path]
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if r.returncode != 0:
            raise SystemExit('env_page: %s: %s' % (' '.join(cmd[:1]), r.stderr.decode().strip()))
        with open(out, 'rb') as f:
            return f.read()


def binary_names(paths):
    names = set()
    for p in paths:
        names |= {m.group(0).decode() for m in NAME.finditer(loaded_bytes(p))}
    return names


def judge(page, system, held, listed_tests=frozenset()):
    errors = []
    for n in sorted(held):
        if n.startswith('RDMANY_TEST_'):
            if n not in listed_tests:
                errors.append('%s: a test switch in a plain binary (test switches exist only in a testing build)' % n)
        elif n not in page:
            errors.append('%s: read and not documented' % n)
    if system == 'linux':
        for n in sorted(listed_tests - held):
            errors.append('%s: listed as a test name plain builds read, and no plain binary holds it' % n)
    for n, where in sorted(page.items()):
        if (where in ('both', system)) and n not in held:
            errors.append('%s: documented and not read (no plain binary of this system holds it)' % n)
    return errors


def main(argv):
    self_test = argv[:1] == ['--self-test']
    if self_test:
        argv = argv[1:]
    if len(argv) < 3 or argv[1] not in ('linux', 'macos'):
        sys.stderr.write(__doc__)
        return 2
    page_path, system, bins = argv[0], argv[1], argv[2:]
    missing = [b for b in bins if not os.path.exists(b)]
    if missing:
        sys.stderr.write('env_page: no such binary: %s\n' % ', '.join(missing))
        return 2
    text = open(page_path, encoding='utf-8').read()
    page = page_names(text)
    listed = page_test_names(text)
    held = binary_names(bins)
    if self_test:
        read_here = sorted(n for n in held if n in page)
        if not read_here:
            print('env_page: the binaries hold no documented variable: the must-fails would test nothing')
            return 1
        taken = dict(page)
        del taken[read_here[0]]
        errs = judge(taken, system, held, listed)
        if not any(e.endswith('read and not documented') for e in errs):
            print('env_page: a variable taken out of the page did not fail as read and not documented')
            return 1
        print('env_page: must-fail ok: a variable taken out of the page fails as read and not documented')
        added = dict(page)
        added['RDMANY_NOT_A_SETTING'] = system
        errs = judge(added, system, held, listed)
        if 'RDMANY_NOT_A_SETTING: documented and not read (no plain binary of this system holds it)' not in errs:
            print('env_page: an invented variable added to the page did not fail as documented and not read')
            return 1
        print('env_page: must-fail ok: an invented variable on the page fails as documented and not read')
    errs = judge(page, system, held, listed)
    for e in errs:
        print('env_page: ' + e)
    print('env_page: %s: %d names in %d plain binaries, %d on the page; %s'
          % (system, len(held), len(bins), len(page), 'ALL OK' if not errs else '%d FAILED' % len(errs)))
    return 1 if errs else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
