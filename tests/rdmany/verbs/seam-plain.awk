# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
# seam-plain.awk: what the macOS seam (rdmany/sys/macos/provider_macos.c) holds in a build WITHOUT the link over
# Apple's own RDMA (RDMANY_APPLE_LINK not defined: the release's plain build). The seam compiles only on a Mac, so
# this reads its source: the lines the preprocessor keeps when RDMANY_APPLE_LINK is not defined must name nothing of
# that link (its scan of the registry, its devices, its back end, the calls of the seam that ask it), and the file's
# conditionals on that name must be well formed. Prints each offending line; exits 1 when there is one.
#   awk -f seam-plain.awk [-v on=1] provider_macos.c
# -v on=1: read the file as a build WITH the switch keeps it (the must-fail of the check: such a build names
# Apple's link, and this must say so).
function kept(   i) { for (i = 1; i <= depth; i++) if (!live[i]) return 0; return 1 }
BEGIN { depth = 0; bad = 0; names = "tblink_apple_|TBLINK_APPLE_|rdmany_link_uc_|rdmany_backend_tbuc|ucdev_|UCDEV_|apple_(cannot|say|usable|auto_say|ask)[^a-z_]|\\.apple = 1" }
/^[ \t]*#[ \t]*if/ {
	depth++
	mine[depth] = 0
	if ($0 ~ /^[ \t]*#[ \t]*ifdef[ \t]+RDMANY_APPLE_LINK[ \t]*$/) { mine[depth] = 1; live[depth] = on ? 1 : 0 }
	else if ($0 ~ /^[ \t]*#[ \t]*ifndef[ \t]+RDMANY_APPLE_LINK[ \t]*$/) { mine[depth] = 1; live[depth] = on ? 0 : 1 }
	else if ($0 ~ /RDMANY_APPLE_LINK/) { print FILENAME ":" FNR ": a conditional on RDMANY_APPLE_LINK this check cannot read: " $0; bad = 1; live[depth] = 1 }
	else live[depth] = 1	# another conditional: both of its sides are read
	next
}
/^[ \t]*#[ \t]*elif/ { if (mine[depth]) { print FILENAME ":" FNR ": #elif after a conditional on RDMANY_APPLE_LINK"; bad = 1 } next }
/^[ \t]*#[ \t]*else/ { if (depth < 1) { print FILENAME ":" FNR ": #else with no #if"; bad = 1 } else if (mine[depth]) live[depth] = !live[depth]; next }
/^[ \t]*#[ \t]*endif/ { if (depth < 1) { print FILENAME ":" FNR ": #endif with no #if"; bad = 1 } else depth--; next }
{
	if (!kept()) next
	line = $0
	# a comment may name the link (it says what the build has not); code may not. One-line comments and the lines of
	# a block comment (which begin with " *" in this tree) are left out
	if (line ~ /^[ \t]*(\/\*|\*)/) next
	sub(/\/\*.*\*\//, "", line)
	sub(/\/\*.*$/, "", line)
	if (line ~ names) { print FILENAME ":" FNR ": names Apple's link in a build " (on ? "with" : "without") " it: " $0; bad = 1 }
}
END {
	if (depth) { print FILENAME ": " depth " conditional(s) not closed"; bad = 1 }
	exit bad
}
