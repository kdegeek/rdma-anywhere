// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * test_maclink - which link carries each cable of a Mac (providers/rdmany/rdmany_maclink.h, RDMANY_MAC_LINK), without
 * a Mac: the extension's cables and the registry's, and what each setting lists in a build that has Apple's link;
 * and what each setting comes to, with the exact line said, in the release's plain build, which has not.
 *
 *   test_maclink   exit 0 when every check passes
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdmany_maclink.h"

static int g_checks, g_failed;

#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, \
	__LINE__, #cond); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* Three host routers of one Mac (M1 to M3) and two other hosts (L, a Linux host; P, another Mac). */
#define M1 "4A41B212-0000-4000-8000-000000000001"
#define M3 "EE5B6459-0000-4000-8000-000000000003"
#define M2 "2089745E-0000-4000-8000-000000000002"
#define L  "619A3804-0000-4000-8000-00000000000A"
#define P  "9F000000-0000-4000-8000-00000000000B"

/*
 * The release's plain build, which has only our extension's link (rdmany_maclink_plain): what each value of
 * RDMANY_MAC_LINK comes to, and the exact line said. auto and apple are refused, each with one line that names the
 * only link the build has and says that Apple's comes in an update; no device is offered under them (the seam
 * returns no cable for RDMANY_MACLINK_REFUSED and asks nothing of anyone). Unset, empty and kext are the
 * extension's link and say nothing.
 */
static void plain(void)
{
	static const char only[] = "this build of rdma-anywhere has one link on a Mac, our kernel extension's (rdmany_tb)";
	static const char later[] = "Apple's own RDMA over Thunderbolt is not in this release and comes in an update";
	char say[RDMANY_MACLINK_SAY_MAX], want[RDMANY_MACLINK_SAY_MAX];
	const char *quiet[] = { NULL, "", "kext" }, *refused[] = { "auto", "apple" };

	for (int i = 0; i < 3; i++) {
		memset(say, 'x', sizeof(say));
		CHECK(rdmany_maclink_plain(quiet[i], say, sizeof(say)) == RDMANY_MACLINK_KEXT && !say[0],
		      "plain build, RDMANY_MAC_LINK %s: not our extension's link in silence (said: %.80s)",
		      quiet[i] ? (*quiet[i] ? quiet[i] : "empty") : "unset", say);
	}
	for (int i = 0; i < 2; i++) {
		int rc = rdmany_maclink_plain(refused[i], say, sizeof(say));

		snprintf(want, sizeof(want), "rdmany: RDMANY_MAC_LINK=%s is refused: %s; %s. No device is offered under this "
			 "setting: unset RDMANY_MAC_LINK, or set it to kext.", refused[i], only, later);
		CHECK(rc == RDMANY_MACLINK_REFUSED, "plain build, RDMANY_MAC_LINK=%s: not refused (%d): a device would be offered", refused[i], rc);
		CHECK(!strcmp(say, want), "plain build, RDMANY_MAC_LINK=%s: the line is not the one line (said: %s)", refused[i], say);
		CHECK(!strchr(say, '\n') && strlen(say) < sizeof(say) - 1, "plain build, RDMANY_MAC_LINK=%s: the line is cut or is two", refused[i]);
	}
	/* a refusal is neither of the links: the seam offers no device for it */
	CHECK(RDMANY_MACLINK_REFUSED != RDMANY_MACLINK_KEXT && RDMANY_MACLINK_REFUSED != RDMANY_MACLINK_APPLE &&
	      RDMANY_MACLINK_REFUSED != RDMANY_MACLINK_AUTO, "the refusal is one of the links' numbers");
	/* a value that names no link: our extension's link, and a line that says so (a long value is cut at 40) */
	CHECK(rdmany_maclink_plain("kxt", say, sizeof(say)) == RDMANY_MACLINK_KEXT, "plain build, a value that names no link: refused");
	snprintf(want, sizeof(want), "rdmany: RDMANY_MAC_LINK=kxt names no link (%s, named kext): our extension's link is used", only);
	CHECK(!strcmp(say, want), "plain build, a value that names no link: said: %s", say);
	CHECK(rdmany_maclink_plain("0123456789012345678901234567890123456789-and-more", say, sizeof(say)) == RDMANY_MACLINK_KEXT &&
	      strstr(say, "=0123456789012345678901234567890123456789 names no link") != NULL, "plain build, a long value: said: %s", say);
	/* the line of a Mac with no extension of ours loaded */
	snprintf(want, sizeof(want), "rdmany: no kernel extension of rdma-anywhere is loaded on this Mac: no device is offered "
		 "(%s; %s)", only, later);
	CHECK(!strcmp(RDMANY_MACLINK_NO_KEXT, want), "plain build, no extension loaded: the line is: %s", RDMANY_MACLINK_NO_KEXT);
}

static int g_asked[RDMANY_MACLINK_MAX], g_can[RDMANY_MACLINK_MAX];

static int usable(int i, void *arg)
{
	(void)arg;
	g_asked[i]++;
	return g_can[i];
}

static int asked(void)
{
	int n = 0;

	for (int i = 0; i < RDMANY_MACLINK_MAX; i++)
		n += g_asked[i];
	return n;
}

static void reset(const char *can)
{
	memset(g_asked, 0, sizeof(g_asked));
	memset(g_can, 0, sizeof(g_can));
	for (int i = 0; can[i]; i++)
		g_can[i] = can[i] == '1';
}

int main(void)
{
	/* the registry's list, by key then end: the cable to the Linux host, the two ends of a cable from the Mac to
	 * itself, a cable to another Mac */
	static const struct rdmany_maclink_cable walk[] = {
		{ M2 "|" L, 1, 0 }, { M1 "|" M3, 1, 0 }, { M1 "|" M3, 2, 0 }, { M2 "|" P, 1, 0 },
	};
	/* the extension's scan of the same cables: the same keys, its own order for the two ends of one key */
	static const struct rdmany_maclink_cable kext[] = {
		{ M2 "|" L, 1, 0 }, { M1 "|" M3, 2, 1 }, { M1 "|" M3, 1, 2 }, { M2 "|" P, 1, 3 },
	};
	struct rdmany_maclink_pick p[RDMANY_MACLINK_MAX];
	int n;

	CHECK(rdmany_maclink_parse(NULL) == RDMANY_MACLINK_AUTO && rdmany_maclink_parse("") == RDMANY_MACLINK_AUTO &&
	      rdmany_maclink_parse("auto") == RDMANY_MACLINK_AUTO, "no word and auto");
	CHECK(rdmany_maclink_parse("kext") == RDMANY_MACLINK_KEXT && rdmany_maclink_parse("apple") == RDMANY_MACLINK_APPLE, "the two words");
	CHECK(rdmany_maclink_parse("Apple") == -1 && rdmany_maclink_parse("both") == -1 && rdmany_maclink_parse("apple ") == -1, "any other word is refused");

	/* auto on a Mac with our extension, which serves every cable: its list as it is, in its order, at its positions,
	 * and nothing is asked about Apple's RDMA, whatever it could carry */
	reset("1111");
	n = rdmany_maclink_merge(RDMANY_MACLINK_AUTO, 1, kext, 4, walk, 4, usable, NULL, p, RDMANY_MACLINK_MAX);
	CHECK(n == 4, "auto, extension loaded: %d cables", n);
	for (int i = 0; i < 4 && n == 4; i++)
		CHECK(p[i].kext == i && p[i].walk == -1 && p[i].index == kext[i].index, "auto, extension loaded: pick %d is not the extension's cable %d", i, i);
	CHECK(asked() == 0, "auto, extension loaded: Apple's RDMA was asked %d times", asked());
	CHECK(rdmany_maclink_effective(RDMANY_MACLINK_AUTO, 1, 4) == RDMANY_MACLINK_KEXT, "auto with the extension is not the extension's link");

	/* the same when the caller did not know the extension is loaded: an extension that serves a cable is loaded */
	reset("1111");
	n = rdmany_maclink_merge(RDMANY_MACLINK_AUTO, 0, kext, 4, walk, 4, usable, NULL, p, RDMANY_MACLINK_MAX);
	CHECK(n == 4 && p[0].kext == 0 && p[3].kext == 3 && asked() == 0, "auto, cables served but not said loaded: %d cables, %d questions", n, asked());
	CHECK(rdmany_maclink_effective(RDMANY_MACLINK_AUTO, 0, 4) == RDMANY_MACLINK_KEXT, "a serving extension is a loaded one");

	/* auto on a Mac with our extension, which serves no cable at this instant (a cable just plugged, a lane service
	 * not there yet), or only some: what it serves and nothing else. Apple's RDMA is never asked on such a Mac,
	 * whatever it could carry: the far end of a cable expects the rings */
	reset("1111");
	n = rdmany_maclink_merge(RDMANY_MACLINK_AUTO, 1, kext, 0, walk, 4, usable, NULL, p, RDMANY_MACLINK_MAX);
	CHECK(n == 0 && asked() == 0, "auto, extension loaded and serving nothing: %d cables, %d questions", n, asked());
	{
		static const struct rdmany_maclink_cable some[] = { { M2 "|" L, 1, 0 }, { M2 "|" P, 1, 1 } };

		reset("1110");
		n = rdmany_maclink_merge(RDMANY_MACLINK_AUTO, 1, some, 2, walk, 4, usable, NULL, p, RDMANY_MACLINK_MAX);
		CHECK(n == 2 && p[0].kext == 0 && p[0].index == 0 && p[1].kext == 1 && p[1].index == 1, "auto, some served: %d cables", n);
		CHECK(asked() == 0, "auto, some served: Apple's RDMA was asked %d times about the others", asked());
	}

	/* auto on a Mac with no extension of ours (it was never installed, or SIP keeps it out): the cables Apple's
	 * RDMA can carry, at their place in the registry's list; the cable to the Linux host is not one of them */
	reset("0110");
	n = rdmany_maclink_merge(RDMANY_MACLINK_AUTO, 0, kext, 0, walk, 4, usable, NULL, p, RDMANY_MACLINK_MAX);
	CHECK(n == 2, "auto, no extension: %d cables", n);
	CHECK(n == 2 && p[0].kext == -1 && p[0].walk == 1 && p[0].index == 1 && p[1].walk == 2 && p[1].index == 2, "auto, no extension: the two ends of the loop");
	CHECK(g_asked[0] == 1 && g_asked[1] == 1 && g_asked[2] == 1 && g_asked[3] == 1, "auto, no extension: each cable asked once");
	CHECK(rdmany_maclink_effective(RDMANY_MACLINK_AUTO, 0, 0) == RDMANY_MACLINK_APPLE, "auto with no extension is not Apple's link");
	/* and none listed when Apple's RDMA can carry none (not enabled, not a Thunderbolt 5 Mac) */
	reset("0000");
	n = rdmany_maclink_merge(RDMANY_MACLINK_AUTO, 0, kext, 0, walk, 4, usable, NULL, p, RDMANY_MACLINK_MAX);
	CHECK(n == 0 && asked() == 4, "auto, no extension, no RDMA of Apple's: %d cables", n);

	/* kext: the extension's list, and the registry's list is not looked at even where the extension serves nothing
	 * or is not loaded */
	reset("1111");
	n = rdmany_maclink_merge(RDMANY_MACLINK_KEXT, 1, kext, 4, walk, 4, usable, NULL, p, RDMANY_MACLINK_MAX);
	CHECK(n == 4 && p[1].kext == 1 && p[1].index == 1 && asked() == 0, "kext: the extension's list");
	n = rdmany_maclink_merge(RDMANY_MACLINK_KEXT, 0, kext, 0, walk, 4, usable, NULL, p, RDMANY_MACLINK_MAX);
	CHECK(n == 0 && asked() == 0, "kext with no extension: %d cables, %d questions", n, asked());
	CHECK(rdmany_maclink_effective(RDMANY_MACLINK_KEXT, 0, 0) == RDMANY_MACLINK_KEXT && rdmany_maclink_effective(RDMANY_MACLINK_APPLE, 1, 4) == RDMANY_MACLINK_APPLE,
	      "a setting that is not auto is itself");

	/* apple with the extension loaded and serving every cable: only what Apple's RDMA can carry, none of the
	 * extension's, each at its place in the registry's list */
	reset("0111");
	n = rdmany_maclink_merge(RDMANY_MACLINK_APPLE, 1, kext, 4, walk, 4, usable, NULL, p, RDMANY_MACLINK_MAX);
	CHECK(n == 3, "apple: %d cables", n);
	for (int i = 0; i < 3 && n == 3; i++)
		CHECK(p[i].kext == -1 && p[i].walk == i + 1 && p[i].index == (unsigned int)(i + 1), "apple: pick %d", i);
	CHECK(g_asked[0] == 1 && asked() == 4, "apple: every cable asked once");

	/* a listing holds cables of one link only, and no position twice */
	for (int mode = RDMANY_MACLINK_AUTO; mode <= RDMANY_MACLINK_APPLE; mode++)
		for (int loaded = 0; loaded < 2; loaded++)
			for (int nk = 0; nk <= 4; nk += 2) {
				int k = 0, w = 0;

				reset("1111");
				n = rdmany_maclink_merge(mode, loaded, kext, nk, walk, 4, usable, NULL, p, RDMANY_MACLINK_MAX);
				for (int i = 0; i < n; i++) {
					k += p[i].kext >= 0;
					w += p[i].walk >= 0;
					for (int j = i + 1; j < n; j++)
						CHECK(p[i].index != p[j].index, "mode %d loaded %d nk %d: two cables at position %u", mode, loaded, nk, p[i].index);
				}
				CHECK(!k || !w, "mode %d loaded %d nk %d: %d cables of the extension beside %d of Apple's", mode, loaded, nk, k, w);
			}

	/* no room: the listing stops */
	reset("1111");
	n = rdmany_maclink_merge(RDMANY_MACLINK_APPLE, 1, kext, 4, walk, 4, usable, NULL, p, 2);
	CHECK(n == 2, "a listing of 2: %d", n);

	plain();
	printf("test_maclink: %d checks, %d failed\n", g_checks, g_failed);
	return g_failed != 0;
}
