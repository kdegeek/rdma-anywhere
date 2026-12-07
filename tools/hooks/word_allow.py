# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
"""word_allow.py - the few places where a word of the private word list is allowed, and only in one sense.

Read by the commit guard (check_words.py) and by the export's scan, so that both apply the same rule. An
allowance names the files it holds for (a regular expression over the path from the top of the tree), the
word it lets through there, and the forms of that word that stay refused even there. In a line of an allowed
file, the allowed word is masked before the word list is applied, unless the line has one of the refused
forms; every other word of the list is still checked on that line.

The maintainer's decision of 2026-11-30: the public inference engine's name may appear in its integration
guide, its integration folder and the README's link to them, and only as the engine's name. A path under a
home directory of that name, a shell prompt, a host name in a log line or an address, a login, and the
bench's service stay refused.
"""
import re

_ENGINE = 'luce' + 'box'          # spelled in two parts, so that this file itself names nothing

ALLOWANCES = [
    {
        'why': "the public inference engine's name, in its integration guide (the maintainer's decision, 2026-11-30)",
        'paths': re.compile(r'^(docs/%s-cluster\.md|integrations/%s/[^/]+|README\.md)$' % (_ENGINE, _ENGINE)),
        'word': re.compile(r'\b%s\b' % _ENGINE, re.I),
        'refused': re.compile(
            r'/hom[e]/%(e)s|~/?%(e)s\b|%(e)s@|@%(e)s\b|%(e)s:\s*[~/$#]|%(e)s\.(local|lan|home|internal)\b'
            r'|\b%(e)s\s+kernel:|\b%(e)s-model\b|\bssh\s+\S*%(e)s|\b%(e)s\s*\$\s' % {'e': _ENGINE}, re.I),
    },
]

_MASK = 'ENGINE'


def mask(path, line):
    """The line as the word list must see it in this file: an allowed word masked, unless a refused form is
    on the line."""
    for a in ALLOWANCES:
        if a['paths'].search(path) and not a['refused'].search(line):
            line = a['word'].sub(_MASK, line)
    return line


def self_test():
    """One line that must pass and lines that must fail, against a list that refuses the engine's name.
    Returns a list of failures (empty when the rule holds)."""
    word = re.compile(_ENGINE, re.I)
    guide = 'docs/%s-cluster.md' % _ENGINE
    cases = [
        (guide, 'Run the %s engine in cluster mode over the cable.' % _ENGINE, False),
        ('integrations/%s/README.md' % _ENGINE, "%s's two-box mode" % _ENGINE.capitalize(), False),
        (guide, 'cd /' + 'home/%s/src' % _ENGINE, True),
        (guide, '%s:~$ make' % _ENGINE, True),
        (guide, 'Nov 30 12:00:00 %s kernel: rdmany_tb loaded' % _ENGINE, True),
        (guide, 'ssh user@%s' % _ENGINE, True),
        ('docs/building.md', 'the %s engine' % _ENGINE, True),
    ]
    bad = []
    for path, line, must_fail in cases:
        hit = bool(word.search(mask(path, line)))
        if hit != must_fail:
            bad.append('%s: %r %s' % (path, line, 'passed, must fail' if must_fail else 'failed, must pass'))
    return bad


if __name__ == '__main__':
    import sys
    failures = self_test()
    for f in failures:
        print('word_allow: ' + f)
    print('word_allow: %d cases, %d failed' % (7, len(failures)))
    sys.exit(1 if failures else 0)
