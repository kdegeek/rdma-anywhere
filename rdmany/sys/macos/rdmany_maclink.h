/* SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB) */
/*
 * rdmany_maclink.h - which link carries each cable of a Mac (RDMANY_MAC_LINK), decided from two lists and one fact and
 * nothing else, so that it is tested without a Mac (tests/glue/test_maclink.c):
 *   - the cables an extension of ours serves, in its scan's order, each with the position that scan gives it
 *     (rdmany_link_tb_macos_scan: the order the gates, the scripts and the position names rely on);
 *   - the cables the I/O registry shows with no extension of ours (tblink_apple_scan), in their own order, of which
 *     Apple's own RDMA over Thunderbolt can carry some (its device for the port is active and its interface has an
 *     address: asked through a call, and only for the cables that need the answer);
 *   - whether a kernel extension of ours is loaded on this Mac at all.
 *
 *   auto    on a Mac where an extension of ours is loaded: every cable the extension serves, exactly as its scan
 *           lists them, in that order and at those positions, and nothing else: the registry's list is not looked at
 *           and Apple's RDMA is never asked (its library is never opened), also for a cable the extension does not
 *           serve at that instant. On a Mac where no extension of ours is loaded: the cables Apple's RDMA can carry.
 *           There the other answer would be no device at all, and nobody's present set-up changes;
 *   kext    the extension's cables and nothing else: the registry's list is not looked at;
 *   apple   the cables Apple's RDMA can carry, whether an extension of ours serves them or not; no other.
 *
 * So a listing holds cables of one link only. A cable is a key (the pair of domain UUIDs) and an end (1 or 2): a
 * cable from a Mac to itself is two ends of one key. A cable carried by Apple's RDMA takes its place in the
 * registry's list as its position.
 *
 * Apple's link is experimental (run on one Mac cabled to itself): the caller says once per process when auto took
 * it by itself (provider_macos.c).
 *
 * THE RULE ABOVE IS FOR A BUILD THAT HAS APPLE'S LINK (RDMANY_APPLE_LINK). The release's plain build has only our
 * extension's link and follows rdmany_maclink_plain, at the end of this file.
 */
#ifndef RDMANY_MACLINK_H
#define RDMANY_MACLINK_H

#include <stdio.h>
#include <string.h>

#define RDMANY_MACLINK_AUTO	0
#define RDMANY_MACLINK_KEXT	1
#define RDMANY_MACLINK_APPLE	2

#define RDMANY_MACLINK_KEY_MAX	80
#define RDMANY_MACLINK_MAX	16

struct rdmany_maclink_cable {
	char key[RDMANY_MACLINK_KEY_MAX];
	unsigned int end;
	unsigned int index;	/* an extension's cable: its position in the extension's scan */
};

struct rdmany_maclink_pick {
	int kext;		/* the extension's cable of that number in its list, or -1 */
	int walk;		/* the registry's cable of that number in its list, carried by Apple's RDMA, or -1 */
	unsigned int index;	/* the device's position (the N of rdmany<N>) */
};

/* RDMANY_MAC_LINK's value: one of the three, or -1 when it is none of them (the caller says so and takes auto). */
static inline int rdmany_maclink_parse(const char *v)
{
	if (!v || !*v || !strcmp(v, "auto"))
		return RDMANY_MACLINK_AUTO;
	if (!strcmp(v, "kext"))
		return RDMANY_MACLINK_KEXT;
	if (!strcmp(v, "apple"))
		return RDMANY_MACLINK_APPLE;
	return -1;
}

/*
 * The listing: up to max picks in out, their count returned. `loaded`: a kernel extension of ours is loaded on this
 * Mac (an extension that serves a cable is loaded, whatever the caller says: nk > 0 counts as loaded).
 * usable(i, arg) says whether Apple's RDMA can carry the registry's cable i now (not 0: yes); it is called at most
 * once per cable, and never under kext, nor under auto on a Mac with an extension of ours.
 */
static inline int rdmany_maclink_merge(int mode, int loaded, const struct rdmany_maclink_cable *kext, int nk,
					const struct rdmany_maclink_cable *walk, int nw, int (*usable)(int i, void *arg), void *arg,
					struct rdmany_maclink_pick *out, int max)
{
	int n = 0;

	(void)walk;
	if (mode == RDMANY_MACLINK_AUTO)
		mode = loaded || nk > 0 ? RDMANY_MACLINK_KEXT : RDMANY_MACLINK_APPLE;
	if (mode == RDMANY_MACLINK_KEXT) {
		for (int j = 0; j < nk && n < max; j++) {
			out[n].kext = j;
			out[n].walk = -1;
			out[n].index = kext[j].index;
			n++;
		}
		return n;
	}
	for (int i = 0; i < nw && n < max; i++) {
		if (!usable(i, arg))
			continue;
		out[n].kext = -1;
		out[n].walk = i;
		out[n].index = (unsigned int)i;	/* its place in the registry's list */
		n++;
	}
	return n;
}

/* What auto comes to on this Mac: RDMANY_MACLINK_KEXT or RDMANY_MACLINK_APPLE (the rule above, for the caller's
 * words: the device attribute "link", the line said once). Another mode is returned as it is. */
static inline int rdmany_maclink_effective(int mode, int loaded, int nk)
{
	if (mode != RDMANY_MACLINK_AUTO)
		return mode;
	return loaded || nk > 0 ? RDMANY_MACLINK_KEXT : RDMANY_MACLINK_APPLE;
}

/*
 * A build that has only our extension's link: the release's plain build of the Mac library (rdma-core/macos/build-provider.sh
 * without RDMANY_APPLE_LINK=1). Apple's own RDMA over Thunderbolt is not in that build: none of its code is compiled,
 * so nothing of Apple's is opened whatever the setting says (no library of Apple's, no walk of the registry for the
 * cables Apple's RDMA could carry). What RDMANY_MAC_LINK comes to there:
 *   unset, empty, kext   our extension's link; nothing is said;
 *   auto, apple          refused: no device is offered under that setting, and one line names the only link the
 *                        build has and says that Apple's comes in an update (auto too: it names a choice between
 *                        links that this build does not make);
 *   anything else        our extension's link, and one line that says the value names no link.
 * rdmany_maclink_plain returns RDMANY_MACLINK_KEXT or RDMANY_MACLINK_REFUSED and writes the line to say into `say`
 * ("" when nothing is said), without its newline. The rules above and the lines' texts are tested without a Mac
 * (tests/glue/test_maclink.c).
 */
#define RDMANY_MACLINK_REFUSED	(-2)
#define RDMANY_MACLINK_SAY_MAX	480
/* what such a build says of itself, in each of its lines */
#define RDMANY_MACLINK_ONLY	"this build of rdma-anywhere has one link on a Mac, our kernel extension's (rdmany_tb)"
#define RDMANY_MACLINK_LATER	"Apple's own RDMA over Thunderbolt is not in this release and comes in an update"

static inline int rdmany_maclink_plain(const char *v, char *say, size_t n)
{
	if (n)
		say[0] = '\0';
	if (!v || !*v || !strcmp(v, "kext"))
		return RDMANY_MACLINK_KEXT;
	if (!strcmp(v, "auto") || !strcmp(v, "apple")) {
		snprintf(say, n, "rdmany: RDMANY_MAC_LINK=%s is refused: " RDMANY_MACLINK_ONLY "; " RDMANY_MACLINK_LATER
			 ". No device is offered under this setting: unset RDMANY_MAC_LINK, or set it to kext.", v);
		return RDMANY_MACLINK_REFUSED;
	}
	snprintf(say, n, "rdmany: RDMANY_MAC_LINK=%.40s names no link (" RDMANY_MACLINK_ONLY ", named kext): our "
		 "extension's link is used", v);
	return RDMANY_MACLINK_KEXT;
}

/* In such a build, the one line of a Mac on which no kernel extension of ours is loaded: it has no device. (With
 * Apple's link built, that Mac's cables go to Apple's RDMA under auto, and its line says so: provider_macos.c.) */
#define RDMANY_MACLINK_NO_KEXT	"rdmany: no kernel extension of rdma-anywhere is loaded on this Mac: no device is offered (" \
				RDMANY_MACLINK_ONLY "; " RDMANY_MACLINK_LATER ")"

#endif /* RDMANY_MACLINK_H */
