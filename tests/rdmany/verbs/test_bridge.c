// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * test_bridge - the provider glue's judgement of macOS's Thunderbolt Bridge and its one line
 * (providers/rdmany/rdmany_bridge.h), without rdma-core and off a Mac: when a second read is warranted, the three
 * verdicts, which bridge is named, the wording, and that nothing is said where nothing can loop.
 *
 *   test_bridge      exit 0 when every check passes
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdmany_bridge.h"

static int g_checks, g_failed;

#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, \
	__LINE__, #cond); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static struct rdmany_bridge_state g_st;
static struct rdmany_bridge_report g_r;
static char g_line[RDMANY_BRIDGE_LINE_MAX];

static void reset(void)
{
	memset(&g_st, 0, sizeof(g_st));
}

/* one more port: its interface, its bridge ("" for none), private, active, the bridge's count of broadcast frames
 * received at both reads (the count sent stays at zero unless a case sets it) */
static void port(const char *name, const char *bridge, int is_private, int active, uint64_t c0, uint64_t c1)
{
	struct rdmany_bridge_port *p = &g_st.port[g_st.nport++];

	snprintf(p->name, sizeof(p->name), "%s", name);
	snprintf(p->bridge, sizeof(p->bridge), "%s", bridge);
	p->is_private = (uint8_t)is_private;
	p->active = (uint8_t)active;
	p->bcast_in[0] = c0;
	p->bcast_in[1] = c1;
}

static enum rdmany_bridge_verdict judge(void)
{
	memset(g_line, 'x', sizeof(g_line));	/* every answer must write its own line */
	g_line[sizeof(g_line) - 1] = '\0';
	rdmany_bridge_judge(&g_st, &g_r);
	rdmany_bridge_line(&g_r, g_line, sizeof(g_line));
	return g_r.verdict;
}

#define HAS(s) (strstr(g_line, (s)) != NULL)

static void quiet_cases(void)
{
	/* no Thunderbolt port at all */
	reset();
	CHECK(!rdmany_bridge_wants_sample(&g_st) && judge() == RDMANY_BRIDGE_QUIET && !g_line[0], "no port: %s", g_line);

	/* the stock state of a Mac with one cable: both ports in the bridge, one active */
	reset();
	port("en2", "bridge0", 0, 1, 10, 10);
	port("en3", "bridge0", 0, 0, 10, 10);
	CHECK(!rdmany_bridge_wants_sample(&g_st), "one cable asks for no second read");
	CHECK(judge() == RDMANY_BRIDGE_QUIET && !g_line[0], "one cable: %s", g_line);

	/* one cable, and a counter that would be a storm: still nothing, one port cannot close a loop here */
	g_st.sample_us = RDMANY_BRIDGE_SAMPLE_US;
	g_st.port[0].bcast_in[1] = g_st.port[1].bcast_in[1] = 10 + 5000;
	CHECK(judge() == RDMANY_BRIDGE_QUIET && !g_line[0], "one cable beside a loop: %s", g_line);

	/* no cable */
	reset();
	port("en2", "bridge0", 0, 0, 0, 0);
	port("en3", "bridge0", 0, 0, 0, 0);
	CHECK(!rdmany_bridge_wants_sample(&g_st) && judge() == RDMANY_BRIDGE_QUIET, "no cable");

	/* two cables, the ports out of every bridge (the lasting remedy) */
	reset();
	port("en2", "", 0, 1, 0, 0);
	port("en3", "", 0, 1, 0, 0);
	CHECK(!rdmany_bridge_wants_sample(&g_st) && judge() == RDMANY_BRIDGE_QUIET && !g_line[0], "freed ports: %s", g_line);

	/* two cables, both members private */
	reset();
	port("en2", "bridge0", 1, 1, 0, 0);
	port("en3", "bridge0", 1, 1, 0, 0);
	CHECK(!rdmany_bridge_wants_sample(&g_st) && judge() == RDMANY_BRIDGE_QUIET && !g_line[0], "private: %s", g_line);

	/* two cables, one member private: the other forwards to no active port that is not private */
	reset();
	port("en2", "bridge0", 1, 1, 0, 0);
	port("en3", "bridge0", 0, 1, 0, 0);
	CHECK(!rdmany_bridge_wants_sample(&g_st) && judge() == RDMANY_BRIDGE_QUIET, "one of two private");

	/* two active ports in two different bridges */
	reset();
	port("en2", "bridge0", 0, 1, 0, 0);
	port("en3", "bridge1", 0, 1, 0, 0);
	CHECK(!rdmany_bridge_wants_sample(&g_st) && judge() == RDMANY_BRIDGE_QUIET, "two bridges, one port each");

	/* three ports, two cables, the two cabled ones: one in the bridge, one out */
	reset();
	port("en1", "bridge0", 0, 1, 0, 0);
	port("en2", "", 0, 1, 0, 0);
	port("en6", "bridge0", 0, 0, 0, 0);
	CHECK(!rdmany_bridge_wants_sample(&g_st) && judge() == RDMANY_BRIDGE_QUIET, "one in, one out");
}

static void open_cases(void)
{
	/* two cables, the stock bridge, one read only */
	reset();
	port("en2", "bridge0", 0, 1, 7, 7);
	port("en3", "bridge0", 0, 1, 7, 7);
	CHECK(rdmany_bridge_wants_sample(&g_st), "two open ports ask for the second read");
	CHECK(judge() == RDMANY_BRIDGE_OPEN && g_r.nopen == 2 && !strcmp(g_r.bridge, "bridge0") && g_r.rate == 0,
	      "open: %d %s", g_r.nopen, g_r.bridge);
	CHECK(HAS("(bridge0) joins this Mac's active Thunderbolt ports en2 and en3:") && HAS("(none seen now)") &&
	      HAS("To take the ports out of it: sudo rdmany_tb_bridge free (docs/install-macos.md, section 7).") &&
	      !HAS("destroy") && !HAS(" private ") && HAS("RDMANY_BRIDGE_CHECK=0 silences this line."),
	      "the open line: %s", g_line);
	CHECK(!strchr(g_line, '\n'), "one line");

	/* the same after a second read that saw a few frames: below the threshold, still no storm */
	g_st.sample_us = RDMANY_BRIDGE_SAMPLE_US;
	g_st.port[0].bcast_in[1] = g_st.port[1].bcast_in[1] = 7 + 19;	/* 1,900 a second */
	CHECK(judge() == RDMANY_BRIDGE_OPEN && g_r.rate == 1900, "below the threshold: rate %llu",
	      (unsigned long long)g_r.rate);

	/* a counter that went backwards between the reads (the bridge was made again) is no rate */
	g_st.port[0].bcast_in[0] = g_st.port[1].bcast_in[0] = 100000;
	g_st.port[0].bcast_in[1] = g_st.port[1].bcast_in[1] = 3;
	CHECK(judge() == RDMANY_BRIDGE_OPEN && g_r.rate == 0, "counter backwards: rate %llu", (unsigned long long)g_r.rate);

	/* three ports of one bridge, all cabled: all three named */
	reset();
	port("en1", "bridge0", 0, 1, 0, 0);
	port("en6", "bridge0", 0, 1, 0, 0);
	port("en2", "bridge0", 0, 1, 0, 0);
	CHECK(judge() == RDMANY_BRIDGE_OPEN && g_r.nopen == 3 && HAS("ports en1, en6 and en2:"), "three: %s", g_line);

	/* three ports, two open and one private: the private one is not named */
	reset();
	port("en1", "bridge0", 0, 1, 0, 0);
	port("en6", "bridge0", 1, 1, 0, 0);
	port("en2", "bridge0", 0, 1, 0, 0);
	CHECK(judge() == RDMANY_BRIDGE_OPEN && g_r.nopen == 2 && HAS("ports en1 and en2:") && !HAS("en6"),
	      "two of three: %s", g_line);
}

static void storm_cases(void)
{
	/* the slowest loop measured: 48,000 frames a second through each bridge */
	reset();
	port("en2", "bridge0", 0, 1, 1000, 1480);
	port("en3", "bridge0", 0, 1, 1000, 1480);
	g_st.sample_us = RDMANY_BRIDGE_SAMPLE_US;
	CHECK(judge() == RDMANY_BRIDGE_STORM && g_r.rate == 48000 && g_r.nopen == 2, "storm: rate %llu",
	      (unsigned long long)g_r.rate);
	CHECK(HAS("(bridge0) is circulating broadcast frames between this Mac's Thunderbolt ports en2 and en3, of the "
		  "order of 48000 a second (a 10 ms look): a loop of cables.") && !HAS("about ") &&
	      HAS("Stop it now: sudo ifconfig bridge0 destroy (it returns at a restart or when a cable is plugged in).") &&
	      HAS("To take the ports out of it: sudo rdmany_tb_bridge free (docs/install-macos.md, section 7).") &&
	      HAS("RDMANY_BRIDGE_CHECK=0 silences this line."),
	      "the storm line: %s", g_line);
	CHECK(!strchr(g_line, '\n') && strlen(g_line) < RDMANY_BRIDGE_LINE_MAX - 1, "one line, whole");

	/* the rate in the line is an order of magnitude: two significant digits (the bench's 311,000 reads 310000) */
	g_st.port[0].bcast_in[1] = g_st.port[1].bcast_in[1] = 1000 + 3110;
	CHECK(judge() == RDMANY_BRIDGE_STORM && g_r.rate == 311000 && HAS("of the order of 310000 a second (a 10 ms look)"),
	      "rounded: rate %llu: %s", (unsigned long long)g_r.rate, g_line);
	CHECK(rdmany_bridge_round(0) == 0 && rdmany_bridge_round(7) == 7 && rdmany_bridge_round(99) == 99 &&
	      rdmany_bridge_round(2000) == 2000 && rdmany_bridge_round(2049) == 2000 && rdmany_bridge_round(2050) == 2100 &&
	      rdmany_bridge_round(48000) == 48000 && rdmany_bridge_round(999999) == 1000000 &&
	      rdmany_bridge_round(4000000) == 4000000, "two significant digits");

	/* exactly at the threshold */
	g_st.port[0].bcast_in[1] = g_st.port[1].bcast_in[1] = 1000 + 20;
	CHECK(judge() == RDMANY_BRIDGE_STORM && g_r.rate == RDMANY_BRIDGE_STORM_PPS, "at the threshold");

	/* the frames counted on the bridge's sending side only, as a Mac mini's bridge showed after a storm */
	g_st.port[0].bcast_in[1] = g_st.port[1].bcast_in[1] = 1000;
	g_st.port[0].bcast_out[1] = g_st.port[1].bcast_out[1] = 9500;
	CHECK(judge() == RDMANY_BRIDGE_STORM && g_r.rate == 950000, "counted as sent: rate %llu",
	      (unsigned long long)g_r.rate);
	/* both sides move: the larger is the rate, not the sum */
	g_st.port[0].bcast_in[1] = g_st.port[1].bcast_in[1] = 1000 + 480;
	g_st.port[0].bcast_out[1] = g_st.port[1].bcast_out[1] = 470;
	CHECK(judge() == RDMANY_BRIDGE_STORM && g_r.rate == 48000, "both sides: rate %llu", (unsigned long long)g_r.rate);
	g_st.port[0].bcast_out[1] = g_st.port[1].bcast_out[1] = 0;

	/* a storm in one bridge and two quiet open ports in another: the storm is the one named */
	reset();
	port("en1", "bridge1", 0, 1, 0, 0);
	port("en2", "bridge1", 0, 1, 0, 0);
	port("en3", "bridge1", 0, 1, 0, 0);
	port("en4", "bridge0", 0, 1, 0, 6000);
	port("en5", "bridge0", 0, 1, 0, 6000);
	g_st.sample_us = RDMANY_BRIDGE_SAMPLE_US;
	CHECK(judge() == RDMANY_BRIDGE_STORM && !strcmp(g_r.bridge, "bridge0") && g_r.nopen == 2 && g_r.rate == 600000 &&
	      HAS("ports en4 and en5,"), "storm beside open: %s", g_line);

	/* a full table of ports with the longest names: the line still ends whole */
	reset();
	for (int i = 0; i < RDMANY_BRIDGE_MAX_PORTS; i++) {
		char name[RDMANY_BRIDGE_NAME_MAX];

		snprintf(name, sizeof(name), "en%013d", i);
		port(name, "bridge000000000", 0, 1, 0, 4000000);
	}
	g_st.sample_us = RDMANY_BRIDGE_SAMPLE_US;
	CHECK(judge() == RDMANY_BRIDGE_STORM && g_r.nopen == RDMANY_BRIDGE_MAX_PORTS, "full table");
	CHECK(strlen(g_line) < RDMANY_BRIDGE_LINE_MAX - 1 && strlen(g_line) > 19 &&
	      !strcmp(g_line + strlen(g_line) - 19, "silences this line."), "the longest line is whole: %zu", strlen(g_line));
}

static void text_cases(void)
{
	char buf[1024];

	reset();
	CHECK(rdmany_bridge_text(&g_st, buf, sizeof(buf)) > 0 && strstr(buf, "no Thunderbolt port"), "no port: %s", buf);
	port("en2", "bridge0", 0, 1, 0, 0);
	port("en3", "bridge0", 1, 0, 0, 0);
	port("en6", "", 0, 1, 0, 0);
	rdmany_bridge_text(&g_st, buf, sizeof(buf));
	CHECK(strstr(buf, "en2: in bridge0, active, forwards to the bridge's other ports\n") &&
	      strstr(buf, "en3: in bridge0, not active, private (forwards to no other private port)\n") &&
	      strstr(buf, "en6: in no bridge, active\n"), "the state: %s", buf);
}

int main(void)
{
	quiet_cases();
	open_cases();
	storm_cases();
	text_cases();
	printf("test_bridge: %d checks, %d failed\n", g_checks, g_failed);
	return g_failed ? 1 : 0;
}
