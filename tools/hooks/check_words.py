#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
"""check_words.py - the guard the commit hooks run (tools/hooks/pre-commit, tools/hooks/commit-msg).

    check_words.py staged            the staged paths and their staged content
    check_words.py message <file>    a commit message

Refuses (exit 1, each hit listed):
  - any staged path under exploration/ or named CLAUDE.local.md: they are private to a
    maintainer's checkout and ignored by git;
  - the Mac kernel extension's build products and saved previous install, wherever they sit;
  - any line, path or message that matches a pattern of the private word list, but for the narrow
    allowances of word_allow.py beside this file;
  - in a message, a co-author trailer that names an AI assistant (the project's rule).
The word list is private and never committed: one Python regular expression per line, matched
case-insensitively unless the line starts with "(?-i)", "#" for comments. It is read from
$RDMANY_WORDS, else from exploration/forbidden-words.txt at the top of the checkout. Without a
list the guard refuses everything: a maintainer's checkout must have one.
"""
import os
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import word_allow  # noqa: E402

PRIVATE = re.compile(r'^(exploration/|CLAUDE\.local\.md$)')
# files that must never be committed by accident wherever they sit: the Mac kernel extension's build
# products and its saved previous install
NEVER = re.compile(r'(^|/)(build/[^/]+\.kext/.*|prev-installed/.*|previous-installed/.*)$')
AI_TRAILER = re.compile(r'^\s*co-authored-by:.*\b(claude|anthropic|copilot|chatgpt|openai|gemini|codex)\b', re.I)


def git(*args):
    return subprocess.run(['git'] + list(args), check=True, stdout=subprocess.PIPE).stdout


def load_words(top):
    path = os.environ.get('RDMANY_WORDS') or os.path.join(top, 'exploration', 'forbidden-words.txt')
    if not os.path.exists(path):
        sys.stderr.write('check_words: no word list at %s: refusing (see CONTRIBUTING.md)\n' % path)
        sys.exit(1)
    pats = []
    with open(path, encoding='utf-8') as f:
        for n, line in enumerate(f, 1):
            line = line.rstrip('\n')
            if not line.strip() or line.lstrip().startswith('#'):
                continue
            flags = re.IGNORECASE
            if line.startswith('(?-i)'):
                line, flags = line[5:], 0
            pats.append((re.compile(line, flags), n))
    return pats


def scan_text(name, text, pats, hits, path=None):
    for ln, line in enumerate(text.split('\n'), 1):
        seen = word_allow.mask(path, line) if path else line
        for rx, n in pats:
            if rx.search(seen):
                hits.append('%s:%d: matches word-list line %d' % (name, ln, n))


def main():
    if len(sys.argv) < 2 or sys.argv[1] not in ('staged', 'message'):
        sys.stderr.write(__doc__)
        return 2
    top = git('rev-parse', '--show-toplevel').decode().strip()
    pats = load_words(top)
    hits = []
    if sys.argv[1] == 'staged':
        names = git('diff', '--cached', '--name-only', '-z', '--diff-filter=ACMRT').decode().split('\0')
        for name in filter(None, names):
            if PRIVATE.search(name):
                hits.append('%s: a private path may not be committed' % name)
                continue
            if NEVER.search(name):
                hits.append('%s: this file is never committed (see .gitignore)' % name)
                continue
            scan_text('(path) ' + name, name, pats, hits, name)
            data = git('show', ':' + name)
            if b'\0' in data[:8192]:
                continue
            scan_text(name, data.decode('utf-8', 'replace'), pats, hits, name)
    else:
        with open(sys.argv[2], encoding='utf-8', errors='replace') as f:
            text = ''.join(l for l in f if not l.startswith('#'))
        scan_text('(message)', text, pats, hits)
        for ln, line in enumerate(text.split('\n'), 1):
            if AI_TRAILER.search(line):
                hits.append('(message):%d: a co-author trailer names an AI assistant' % ln)
    if hits:
        sys.stderr.write('commit refused by tools/hooks/check_words.py:\n  ' + '\n  '.join(hits) + '\n')
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
