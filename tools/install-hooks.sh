#!/bin/sh
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# install-hooks.sh - make git run tools/hooks/ (pre-commit, commit-msg) in this checkout.
# Hooks are not versioned by git; this points the checkout's configuration at the tracked ones.
# Undo: git config --unset core.hooksPath
set -eu
cd "$(dirname "$0")/.."
git config core.hooksPath tools/hooks
chmod +x tools/hooks/pre-commit tools/hooks/commit-msg tools/hooks/check_words.py
if [ ! -f exploration/forbidden-words.txt ] && [ -z "${RDMANY_WORDS:-}" ]; then
	echo "hooks installed; no word list yet: every commit is refused until exploration/forbidden-words.txt exists"
else
	echo "hooks installed (core.hooksPath = tools/hooks)"
fi
