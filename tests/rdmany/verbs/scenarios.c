// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * scenarios.c - the engine's own verbs scenarios (tests/rdmany/engine/test_verbs.c),
 * unchanged, run through rdma-core's libibverbs and the provider `rdmany`
 * over the simulated cable.
 *
 * Build. The library's include directories, as its own Makefile gives them
 * (rdma-core/macos/Makefile, INCLUDES), come before the engine's,
 * which is there for rdmany/link_route.h only. <L> is the tree that
 * rdma-core/macos/import.py made, its library built with the provider
 * linked in (the last lines printed by rdma-core/macos/build-provider.sh say how);
 * <R> is the repository.
 *
 *   clang -std=gnu11 -O2 -g -Wall -Wextra -Wno-sign-compare \
 *     -Wno-unused-parameter -Wno-missing-field-initializers -pthread \
 *     -I<L>/compat/darwin -I<L>/include -I<L> -I<R>/rdmany/include \
 *     <R>/tests/rdmany/verbs/scenarios.c -o scenarios \
 *     <L>/build/lib/libibverbs-rdma-anywhere.1.dylib -Wl,-rpath,<L>/build/lib
 *
 * Run, as tests/rdmany/engine/run.sh runs these scenarios over the cable back end with
 * its base behaviour:
 *
 *   RDMANY_TEST_BACKEND=sim RDMANY_EAGER=0 ./scenarios [scenario ...]
 *
 * With no scenario named, the two-host scenarios of scen_scope below run
 * (LINK_ALL's fourteen of tests/rdmany/engine/run.sh and five of a peer that ends or
 * falls silent), and only those may be named.
 * RDMANY_ON_LINK_LOSS=error lets a scenario whose peer dies reach its own
 * checks: by default the provider stops the process when a link that holds
 * queue pairs is lost, when a queue pair's peer never came, or at a send
 * toward a peer that closed in order. RDMANY_ON_LINK_LOSS=abort with
 * RDMANY_TEST_ON_LINK_LOSS=abort checks those stops in peer-never-comes,
 * peer-never-comes-unreliable, the three peer-closes-send-*,
 * peer-closes-sent-not-taken and peer-closes-no-send (the last must not
 * stop), and the five peer-destroys-qp-* (the two -then-recv must not
 * stop): the process of port 24 says
 * beforehand that its policy must stop it, and test_verbs.c's runner then
 * takes the provider's way of ending it (abort() on Linux, the status
 * RDMANY_EXIT_LINK_LOST where a system exits) for its success. The other
 * scenarios of scen_scope are for the policy error only.
 *
 * How. test_verbs.c is shared with the engine's own build and is not edited.
 * This file includes it whole, after a few macros that route one name each
 * through a function below. The functions translate what the engine's front
 * (rdmany/engine/verbs_front.c) and the provider (rdmany/) name
 * differently by design: ports, device names, the LID, the GID table.
 * Nothing else: completion statuses, return codes, message sizes, queue pair
 * states and every other answer reach the scenarios as the provider gives
 * them. Macros rather than interposition at link time: they reach this file
 * only, one of the names (ibv_query_port) is a macro over an inline function
 * of rdma-core's header and never reaches a symbol, and the library stays as
 * it was built.
 *
 *   setenv               ports 1 and 2 of the scenarios are 1 and 2 in
 *                        RDMANY_SIM and RDMANY_SIM_GROUP: without routing the provider
 *                        takes a simulated cable between ports 1 and 2 only,
 *                        since its glue names the engine's peer 3 - end
 *                        (provider_macos.c, rdmany_sys_cable_open).
 *                        RDMANY_BACKEND is dropped: the provider runs the
 *                        simulated cable whenever RDMANY_SIM is set. Any
 *                        other port stops the process.
 *   ibv_get_device_name  rdmany<N> is named rdmany<N>: N is the end's place in
 *                        RDMANY_SIM's list in both.
 *   ibv_query_port       the LID is the scenario's port plus one, as the
 *                        engine gives it, where the provider gives its end of
 *                        the cable plus one; the GID table has the engine's
 *                        two entries where the provider has four, the last
 *                        two empty.
 *   ibv_query_gid        GID 1 ends in the scenario's port, as the engine's
 *                        does (the provider's last byte is a hash); GIDs 2
 *                        and 3, empty at the provider, do not exist, as at
 *                        the engine.
 *   ibv_modify_qp        the scenario's own GID 1 and LID, as translated,
 *                        back to the provider's own (the loopback scenarios
 *                        name their own device); any other address as it is.
 *   ibv_create_ah        the same for a datagram handle (ud-loopback).
 *   main                 renamed scen_test_main; the main at the end checks
 *                        the back end and the scenario names first.
 *
 * Each identity translation first checks the provider's own value (the LID,
 * the table's length, the empty entries): a provider that changes its
 * identity fails here instead of being translated.
 *
 * The ring scenarios of test_verbs.c call the engine's route layer
 * (rdmany/link_route.h), which the library does not export
 * (rdma-core/macos/build-provider.sh keeps only eng_ibv_* and what the glue
 * calls): those names are defined at the end as stubs that stop the
 * process, so that the program links. No scenario run here reaches them.
 */
/*
 * On Linux (the sections under __linux__; what is compiled on macOS is the
 * code above and below them, unchanged): the same scenarios run through the
 * distribution's rdma-core and the provider over the software cable of the
 * kernel module rdmany_tb, loaded with soft=1 tb=0: two RDMA devices, rdmany0
 * and rdmany1, the two ends of one cable inside the module, no controller
 * touched.
 *
 * Build: rdma-core/linux/build-provider.sh makes it, statically, as it makes
 * rdmany_devtest (rdma-core's libibverbs with the provider and the engine linked
 * in): the program `scenarios`.
 *
 * Run, as root, with the module loaded so; tests/rdmany/sys/linux/soft-cable.sh
 * loads it, runs each scenario in a program of its own, with the lanes torn
 * down before it, and unloads it:
 *
 *   RDMANY_ON_LINK_LOSS=error RDMANY_EAGER=0 ./scenarios [scenario ...]
 *
 * The program sends frames. It refuses to start, and a process of a scenario
 * refuses to open anything, unless rdmany0 and rdmany1 are the two ends of one
 * plugged software cable (sysfs only: their soft_cable attribute, which only
 * a software position has, and the identities of their position lines): on a
 * host where they are real cables, the frames would reach other machines.
 *
 * What is translated, and why. The provider's identity on Linux is the
 * module's (ibdev.c: rdmanyk_query_port, rdmanyk_gids_init): the LID is the end of
 * the cable plus one, the end whose link identifier is the lower being 1;
 * four GID entries, entry 1 an IPv4-mapped address whose last byte is a hash,
 * entries 2 and 3 empty unless root designated an address there (rdma-core's
 * ibv_query_gid reports an empty entry as zeros and success, from the
 * kernel's ENODATA). Those are the Darwin file's answers too, so
 * ibv_query_port and ibv_query_gid are translated, and checked, as above.
 *
 *   ibv_get_device_list  the process of port 1 is given one device, rdmany0,
 *   ibv_free_device_list and the process of port 2 one device, rdmany1: end
 *                        1 and end 2 of the cable (main.c and hw_soft.c fill
 *                        software position i's identity with the byte
 *                        0x50 + 1000 + i, modulo 256: 0x38 for rdmany0, 0x39
 *                        for rdmany1; the LID check of ibv_query_port sees the
 *                        order at every open). The list
 *                        given holds that device alone; freeing it frees the
 *                        library's whole list with it.
 *   ibv_get_device_name  that device is rdmany0, the engine's name for its one
 *                        device, whichever end it is.
 *   setenv               RDMANY_SIM gives the process its port and is not
 *                        set: nothing of the provider on Linux reads it (the
 *                        cable is the module's). RDMANY_SIM_GROUP is checked
 *                        (ports 1 and 2 only) and not set, for the same
 *                        reason. RDMANY_BACKEND is dropped: the back end is
 *                        the system file's answer (provider_linux.c,
 *                        rdmany_sys_backend). Every other variable passes as the
 *                        scenario sets it: RDMANY_CONNECT_TIMEOUT_MS (0
 *                        already, the provider's default), RDMANY_PEER_
 *                        WAIT_MS, RDMANY_QUIET_CLOSE (1 already, the
 *                        provider's default), RDMANY_BOUNCE_LOG2, and
 *                        RDMANY_TEST_NO_OPEN_BRINGUP (through the provider
 *                        the engine's open is at the first ready-to-receive,
 *                        not at ibv_open_device; none of the fourteen sets
 *                        it).
 *   main                 as above, and the cable is checked first.
 *
 * The runner's variables. RDMANY_TEST_BACKEND unset or sim: one lane of
 * the cable; sim-lanes: two lanes as one link (RDMANY_LANES, 10,11 if
 * unset: the wire hop the provider takes by default, and the next); any other
 * value is refused. RDMANY_EAGER and RDMANY_TEST_DIR are read as everywhere,
 * by the engine and by test_verbs.c. RDMANY_NODE and RDMANY_ROUTE_DEVICES
 * are refused: with them the provider routes.
 *
 * What differs from the simulated cable, read and not yet run:
 *
 * - The module keeps a lane its owner released, a closed process's or a
 *   killed one's (keep_paths on every software position, main.c): owner
 *   none, rings and paths kept, what arrives given back unread; with frames
 *   pending it is parked. The next claim on that device and wire hop adopts
 *   it (linkcore.h, R3), and a claim that finds frames of the previous owner
 *   pending waits for them to leave (RDMANY_TB_ADOPT_WAIT_MS, 5 s,
 *   tb_link_linux.c). So the new process of port 2 in peer-restart adopts the
 *   lane its killed predecessor left on rdmany1.
 * - A lane is quiet until a clean frame came in (linkcore.h, R1): one transmit
 *   descriptor at a time until then. Both ends of the software cable may send
 *   first (soft_listen is 0); a frame toward an end that holds no lane is
 *   dropped by the cable (peer-never-comes: the first end's hellos go
 *   nowhere, as they should).
 * - A survivor learns that its peer was killed only from silence: the Linux
 *   link has no peer_gone (tb_link_linux.c, tbx_rc), where the simulated link
 *   looks at the peer's process. After the keep-alive time-out (5 s, the
 *   provider's; RDMANY_LINK_KEEPALIVE_TIMEOUT_MS) the engine takes the peer for
 *   lost and keeps the link (backend_link.c, lb_silence), so peer-killed and
 *   reliable take about 5 s more, inside their 15 s bounds, and peer-restart's
 *   new process is served on the same context once it says hello (it connects
 *   only after the survivor has flushed, since it needs the survivor's new
 *   queue pair number).
 * - The scenarios that test_verbs.c runs only on a cable back end (SC_CABLE:
 *   peer-lost-silent, peer-stopped-silent, peer-restart-late, queued-sends-idle)
 *   run here with RDMANY_TEST_BACKEND unset too: through the provider every
 *   scenario is on a cable, so main sets it to sim when it is not set.
 */
#define _GNU_SOURCE		/* as test_verbs.c defines it: the same, empty */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <infiniband/verbs.h>	/* rdma-core's: its include directory comes first */

#include "rdmany/link_route.h"

/*
 * Every header test_verbs.c includes is included above, before any macro of
 * this file: there they are no-ops (include guards), and the macros below
 * reach test_verbs.c's own code only.
 */

/* ---- ports ------------------------------------------------------------------------------------------ */

/* The scenarios' ports and the ends of the provider's simulated cable; the lower port is end 1 in both. */
static const struct {
	unsigned int test, sim;
} scen_ports[] = { { 1, 1 }, { 2, 2 } };

static unsigned int scen_test_port, scen_sim_port;	/* this process's end, from its RDMANY_SIM */

static void fline_put(int fd, char *b, size_t cap, size_t n);	/* test_verbs.c's: a line written whole */

static void __attribute__((noreturn, format(printf, 1, 2))) scen_fail(const char *fmt, ...)
{
	char b[16384];
	va_list ap;
	size_t n;
	int k = snprintf(b, sizeof(b), "  [port %u] FAIL %s: ", scen_test_port, __FILE__);

	n = k > 0 ? (size_t)k : 0;
	if (n < sizeof(b)) {
		va_start(ap, fmt);
		k = vsnprintf(b + n, sizeof(b) - n, fmt, ap);
		va_end(ap);
		n += k > 0 ? (size_t)k : 0;
	}
	fline_put(fileno(stderr), b, sizeof(b), n);
	exit(1);
}

static unsigned int scen_sim_of(unsigned long port)
{
	for (size_t i = 0; i < sizeof(scen_ports) / sizeof(scen_ports[0]); i++)
		if (scen_ports[i].test == port)
			return scen_ports[i].sim;
	return 0;
}

/* A list of the scenarios' ports, "1,2", as the cable's ends, "1,2"; *count: how many. */
static void scen_map_list(const char *name, const char *list, char *out, size_t size, int *count)
{
	const char *p = list;
	size_t at = 0;

	*count = 0;
	out[0] = 0;
	while (*p) {
		char *end;
		unsigned long port = strtoul(p, &end, 10);
		unsigned int sim = end != p && (*end == ',' || !*end) ? scen_sim_of(port) : 0;
		int n;

		if (!sim)
			scen_fail("%s=%s: only ports 1 and 2 are mapped onto the provider's simulated cable (as 1 "
				  "and 2); the three-port and routed scenarios do not run through it", name, list);
		n = snprintf(out + at, size - at, "%s%u", at ? "," : "", sim);
		if (n < 0 || (size_t)n >= size - at)
			scen_fail("%s=%s: too long", name, list);
		at += (size_t)n;
		(*count)++;
		p = *end ? end + 1 : end;
	}
}

#ifndef __linux__
/* test_verbs.c's setenv: the runner's (each process's port, the scenario's variable) and the scenarios'. */
static int scen_setenv(const char *name, const char *value, int overwrite)
{
	char buf[256];
	int n, count;

	/* no path of the provider reads it: it runs the simulated cable whenever RDMANY_SIM is set
	 * (provider_macos.c, rdmany_scan and rdmany_sys_backend) */
	if (!strcmp(name, "RDMANY_BACKEND"))
		return 0;
	if (!strcmp(name, "RDMANY_SIM")) {
		const char *colon = strrchr(value, ':');

		n = colon ? snprintf(buf, sizeof(buf), "%.*s:", (int)(colon - value), value) : -1;
		if (n < 0 || (size_t)n >= sizeof(buf))
			scen_fail("RDMANY_SIM=%s: not <directory>:<port>", value);
		scen_map_list(name, colon + 1, buf + n, sizeof(buf) - (size_t)n, &count);
		if (count != 1)
			scen_fail("RDMANY_SIM=%s: one end of the cable per process here", value);
		scen_test_port = (unsigned int)strtoul(colon + 1, NULL, 10);
		scen_sim_port = scen_sim_of(scen_test_port);
		value = buf;
	} else if (!strcmp(name, "RDMANY_SIM_GROUP")) {
		scen_map_list(name, value, buf, sizeof(buf), &count);
		/* a scenario of one process on one port ("24"): the cable's other end with it, as the module's software
		 * cable always has both devices. The provider lists a simulated port only on a cable (provider_macos.c,
		 * rdmany_scan), and nothing of the cable is opened by registrations and queries alone. */
		if (count == 1) {
			n = (int)strlen(buf);
			snprintf(buf + n, sizeof(buf) - (size_t)n, ",%u", buf[0] == '1' ? 2u : 1u);
		}
		value = buf;
	}
	return setenv(name, value, overwrite);	/* libc's: the macro is defined below */
}
#else	/* __linux__: the software cable of the kernel module rdmany_tb */

/* The devices of the cable's two ends, by the end numbers of scen_ports less one: rdmany0 is end 1. A module
 * loaded with its host interfaces looked at as well (tb=1) names its software cable's ends otherwise (its
 * soft_name parameter: rdmanys0 and rdmanys1 by default then): SCEN_CABLE_DEVS=<end 1>,<end 2> names them. */
static const char *scen_cable_dev[] = { "rdmany0", "rdmany1" };

static void scen_cable_devs(void)
{
	static char names[2][64];
	/* RDMANY_SCEN_CABLE_DEVS too: the bench's memlock-exec.sh passes RDMANY_* names only */
	const char *v = getenv("SCEN_CABLE_DEVS"), *comma;

	if (!v || !*v)
		v = getenv("RDMANY_SCEN_CABLE_DEVS");
	if (!v || !*v)
		return;
	comma = strchr(v, ',');
	if (!comma || comma == v || !comma[1] || (size_t)(comma - v) >= sizeof(names[0]) ||
	    strlen(comma + 1) >= sizeof(names[1]) || strchr(comma + 1, ','))
		scen_fail("SCEN_CABLE_DEVS=%s: not <end 1's device>,<end 2's device>", v);
	snprintf(names[0], sizeof(names[0]), "%.*s", (int)(comma - v), v);
	snprintf(names[1], sizeof(names[1]), "%s", comma + 1);
	scen_cable_dev[0] = names[0];
	scen_cable_dev[1] = names[1];
}

/* test_verbs.c's setenv on Linux: the runner's (each process's port, the scenario's variable) and the
 * scenarios'. The simulated cable's variables give the port and are checked; nothing of the provider reads
 * them here. */
static int scen_setenv(const char *name, const char *value, int overwrite)
{
	char buf[256];
	int count;

	/* the back end is the system file's answer (provider_linux.c, rdmany_sys_backend) */
	if (!strcmp(name, "RDMANY_BACKEND"))
		return 0;
	if (!strcmp(name, "RDMANY_SIM")) {
		const char *colon = strrchr(value, ':');

		if (!colon)
			scen_fail("RDMANY_SIM=%s: not <directory>:<port>", value);
		scen_map_list(name, colon + 1, buf, sizeof(buf), &count);
		if (count != 1)
			scen_fail("RDMANY_SIM=%s: one end of the cable per process here", value);
		scen_test_port = (unsigned int)strtoul(colon + 1, NULL, 10);
		scen_sim_port = scen_sim_of(scen_test_port);
		return 0;	/* the port chooses the device (scen_get_device_list); the cable is the module's */
	}
	if (!strcmp(name, "RDMANY_SIM_GROUP")) {
		scen_map_list(name, value, buf, sizeof(buf), &count);	/* ports 1 and 2 only, or the process stops */
		return 0;
	}
	return setenv(name, value, overwrite);	/* libc's: the macro is defined below */
}

/* The first line of an attribute of an RDMA device, without its newline: 0, or -1. */
static int scen_attr(const char *dev, const char *attr, char *out, size_t size)
{
	char path[128];
	FILE *f;
	int got;

	snprintf(path, sizeof(path), "/sys/class/infiniband/%s/%s", dev, attr);
	f = fopen(path, "r");
	if (!f)
		return -1;
	got = fgets(out, (int)size, f) != NULL;
	fclose(f);
	if (!got)
		return -1;
	out[strcspn(out, "\n")] = 0;
	return 0;
}

/*
 * NULL when rdmany0 and rdmany1 are the two ends of one plugged software cable of rdmany_tb, rdmany0 the end
 * whose identity is the lower (end 1); otherwise why not. Only sysfs is read: nothing is opened. The
 * soft_cable attribute exists on a software position only (ibdev.c, rdmanyk_dev_attr_visible) and reads
 * "plugged" or "pulled"; the position line gives the end's identity and its peer's, 36 characters each after
 * " local " and " peer " (ibdev.c, position_show), in the byte order the ends are numbered by.
 */
static const char *scen_cable_check(void)
{
	static char why[320];
	char line[2][512], state[32];
	const char *local[2], *peer[2];

	for (int e = 0; e < 2; e++) {
		const char *dev = scen_cable_dev[e];

		if (scen_attr(dev, "soft_cable", state, sizeof(state))) {
			snprintf(why, sizeof(why), "%s has no readable soft_cable attribute: it is not an end of a software "
				 "cable of rdmany_tb, or there is no such device", dev);
			return why;
		}
		if (strcmp(state, "plugged")) {
			snprintf(why, sizeof(why), "the software cable of %s reads '%s', not 'plugged'", dev, state);
			return why;
		}
		if (scen_attr(dev, "position", line[e], sizeof(line[e])) || !(local[e] = strstr(line[e], " local ")) ||
		    !(peer[e] = strstr(line[e], " peer ")) || strlen(local[e]) < 7 + 36 || strlen(peer[e]) < 6 + 36) {
			snprintf(why, sizeof(why), "%s: its position line could not be read", dev);
			return why;
		}
		local[e] += 7;
		peer[e] += 6;
	}
	if (strncmp(local[0], peer[1], 36) || strncmp(local[1], peer[0], 36)) {
		snprintf(why, sizeof(why), "%s and %s are not the two ends of one cable (each one's identity is "
			 "not the other's peer)", scen_cable_dev[0], scen_cable_dev[1]);
		return why;
	}
	if (strncmp(local[0], local[1], 36) >= 0) {
		snprintf(why, sizeof(why), "%s's identity is not the lower of the two: it is not end 1 of the cable",
			 scen_cable_dev[0]);
		return why;
	}
	return NULL;
}

/* A device list as test_verbs.c is given it: the device of this process's end alone. The library's whole list
 * is kept beside it and freed with it, so that every device's reference is given back. */
struct scen_list {
	struct ibv_device *one[2];	/* the first member: the address given out is the structure's */
	struct ibv_device **all;
};

static struct ibv_device **scen_get_device_list(int *num_devices)
{
	const char *want, *why;
	struct ibv_device **all;
	struct scen_list *s;
	int n = 0;

	if (!scen_sim_port)
		scen_fail("no port for this process: RDMANY_SIM named neither 1 nor 2");
	why = scen_cable_check();
	if (why)
		scen_fail("%s; nothing was opened", why);
	want = scen_cable_dev[scen_sim_port - 1];
	all = ibv_get_device_list(&n);	/* rdma-core's: the macro is defined below */
	if (!all)
		return NULL;
	s = calloc(1, sizeof(*s));
	if (!s) {
		ibv_free_device_list(all);
		errno = ENOMEM;
		return NULL;
	}
	s->all = all;
	for (int i = 0; i < n && !s->one[0]; i++)
		if (!strcmp(ibv_get_device_name(all[i]), want))
			s->one[0] = all[i];
	if (!s->one[0])
		scen_fail("%s is not in the library's list of %d device(s): rdmany_tb loaded with soft=1? the provider "
			  "linked in?", want, n);
	if (num_devices)
		*num_devices = 1;
	return s->one;
}

static void scen_free_device_list(struct ibv_device **list)
{
	struct scen_list *s = (struct scen_list *)(void *)list;	/* `list` is s->one, its first member */

	ibv_free_device_list(s->all);	/* rdma-core's */
	free(s);
}
#endif	/* __linux__ */

/* ---- identity: the provider's, in the engine's terms ------------------------------------------------ */

#ifndef __linux__
static const char *scen_device_name(struct ibv_device *device)
{
	static _Thread_local char name[IBV_SYSFS_NAME_MAX];
	const char *real = ibv_get_device_name(device);
	unsigned int index;
	char tail;

	/* the provider's rdmany<N> (provider_macos.c, pos_fill), the engine's rdmany<N> (verbs_front.c, devices_init) */
	if (!real || sscanf(real, "rdmany%u%c", &index, &tail) != 1)
		return real;
	snprintf(name, sizeof(name), "rdmany%u", index);
	return name;
}
#else	/* __linux__ */
static const char *scen_device_name(struct ibv_device *device)
{
	const char *real = ibv_get_device_name(device);

	/* the device of this process's end (scen_get_device_list), rdmany0 or rdmany1, is the engine's one device,
	 * rdmany0 (verbs_front.c, devices_init) */
	if (real && scen_sim_port && !strcmp(real, scen_cable_dev[scen_sim_port - 1]))
		return "rdmany0";
	return real;
}
#endif	/* __linux__ */

static int scen_query_port(struct ibv_context *context, uint8_t port_num, struct ibv_port_attr *attr)
{
	int ret = ibv_query_port(context, port_num, attr);	/* rdma-core's: still the macro of its header */

	if (ret)
		return ret;
	/* the provider: LID = its end of the cable + 1, four GIDs (provider_macos.c, rdmany_sys_query_port) */
	if (!scen_sim_port || attr->lid != scen_sim_port + 1 || attr->gid_tbl_len != 4)
		scen_fail("query_port: LID %u and %d GIDs, where the provider gives LID %u (its end of the cable "
			  "plus one) and 4", (unsigned int)attr->lid, attr->gid_tbl_len, scen_sim_port + 1);
	/* the engine: LID = its port + 1, two GIDs (rdmany/engine/verbs_front.c, ibv_query_port) */
	attr->lid = (uint16_t)(scen_test_port + 1);
	attr->gid_tbl_len = 2;
	return 0;
}

static int scen_query_gid(struct ibv_context *context, uint8_t port_num, int index, union ibv_gid *gid)
{
	static const union ibv_gid empty;
	union ibv_gid g;
	int ret;

	if (index == 2 || index == 3) {
		/* empty at the provider, which the library reports as zeros and success (rdma-core's
		 * ibv_query_gid, for ENODATA); absent at the engine */
		if (ibv_query_gid(context, port_num, index, &g) || memcmp(&g, &empty, sizeof(g)))
			scen_fail("GID %d is not empty at the provider", index);
		return -1;
	}
	ret = ibv_query_gid(context, port_num, index, gid);
	if (!ret && index == 1)
		gid->raw[15] = (uint8_t)scen_test_port;	/* ::ffff:a.b.c.<port>, as the engine's GID 1 ends */
	return ret;
}

/* test_verbs.c's ibv_modify_qp: the scenario's own address as the two functions above translated it (its GID 1
 * ending in its port, its LID its port plus one) goes back to the provider's own, so that a queue pair toward its own
 * device (the loopback scenarios, the engine's design notes section 29) names this device as the provider knows it. Every
 * other address passes as it is: a peer's GID (the scenario's own with the peer's port as its last byte) is none of
 * this device's, and without routing the provider takes it for the cable's other end, as before. */
static int scen_modify_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask)
{
	struct ibv_qp_attr a;

	if (!attr || !(mask & IBV_QP_AV))
		return ibv_modify_qp(qp, attr, mask);	/* rdma-core's: the macro is defined below */
	a = *attr;
	if (a.ah_attr.is_global) {
		union ibv_gid own;

		if (!ibv_query_gid(qp->context, 1, 1, &own) && !memcmp(own.raw, a.ah_attr.grh.dgid.raw, 15) &&
		    a.ah_attr.grh.dgid.raw[15] == (uint8_t)scen_test_port)
			a.ah_attr.grh.dgid = own;
	} else if (a.ah_attr.dlid == scen_test_port + 1) {
		struct ibv_port_attr pa;

		if (!ibv_query_port(qp->context, 1, &pa))
			a.ah_attr.dlid = pa.lid;
	}
	return ibv_modify_qp(qp, &a, mask);
}

/* test_verbs.c's ibv_create_ah: as scen_modify_qp, the scenario's own GID 1 and LID, as translated, back to the
 * provider's own, so that a datagram handle toward its own device (ud-loopback) names this device as the provider
 * knows it. Every other address passes as it is. */
static struct ibv_ah *scen_create_ah(struct ibv_pd *pd, struct ibv_ah_attr *attr)
{
	struct ibv_ah_attr a;

	if (!attr)
		return ibv_create_ah(pd, attr);	/* rdma-core's: the macro is defined below */
	a = *attr;
	if (a.is_global) {
		union ibv_gid own;

		if (!ibv_query_gid(pd->context, 1, 1, &own) && !memcmp(own.raw, a.grh.dgid.raw, 15) &&
		    a.grh.dgid.raw[15] == (uint8_t)scen_test_port)
			a.grh.dgid = own;
	} else if (a.dlid == scen_test_port + 1) {
		struct ibv_port_attr pa;

		if (!ibv_query_port(pd->context, 1, &pa))
			a.dlid = pa.lid;
	}
	return ibv_create_ah(pd, &a);
}

/* ---- the shared file, unchanged --------------------------------------------------------------------- */

#undef ibv_get_device_name
#undef ibv_query_port
#undef ibv_query_gid
#define ibv_get_device_name(device) scen_device_name(device)
#define ibv_query_port(context, port_num, attr) scen_query_port(context, port_num, attr)
#define ibv_query_gid(context, port_num, index, gid) scen_query_gid(context, port_num, index, gid)
#define ibv_modify_qp(qp, attr, mask) scen_modify_qp(qp, attr, mask)
#define ibv_create_ah(pd, attr) scen_create_ah(pd, attr)
#define setenv(name, value, overwrite) scen_setenv(name, value, overwrite)
#define main scen_test_main
#ifdef __linux__
#undef ibv_get_device_list
#undef ibv_free_device_list
#define ibv_get_device_list(num_devices) scen_get_device_list(num_devices)
#define ibv_free_device_list(list) scen_free_device_list(list)
#endif

int scen_test_main(int argc, char **argv);

#include "../engine/test_verbs.c"

#undef main

/* ---- the engine's route layer, which the library does not export ------------------------------------ */

static void __attribute__((noreturn)) scen_no_route(const char *what)
{
	scen_fail("%s: the routed scenarios do not run through the provider", what);
}

const struct rdmany_link_ops rdmany_link_sim = { .name = "absent" };

int rdmany_route_acquire(const struct rdmany_link_ops *lower)
{
	(void)lower;
	scen_no_route("rdmany_route_acquire");
}

void rdmany_route_release(void)
{
	scen_no_route("rdmany_route_release");
}

int rdmany_route_pump(void)
{
	scen_no_route("rdmany_route_pump");
}

void rdmany_route_get_stats(struct rdmany_route_stats *out)
{
	(void)out;
	scen_no_route("rdmany_route_get_stats");
}

int rdmany_route_seen(struct rdmany_route_seen *out, int max)
{
	(void)out;
	(void)max;
	scen_no_route("rdmany_route_seen");
}

int rdmany_route_describe(const char *spec, struct rdmany_route_dev *out)
{
	(void)spec;
	(void)out;
	scen_no_route("rdmany_route_describe");
}

/* ---- main ------------------------------------------------------------------------------------------- */

/* The two-host scenarios run over the cable back end: LINK_ALL of tests/rdmany/engine/run.sh. */
static char scen_scope[][48] = {
	"order", "backpressure", "wrap", "wrap-small-arena", "limits", "peer-closes", "peer-killed",
	"peer-restart", "reliable", "peer-never-comes", "peer-never-comes-unreliable",
	"seven-queue-pairs", "two-threads",
	/* added on rdmany-engine-next: a peer that ends or falls silent, served again on the same context (the
	 * peer-lost work, backend_link.c lb_silence; the last two run only when named in test_verbs.c's own runs) */
	"peer-closes-quiet", "peer-restart-late", "peer-restart-reconnect-first", "peer-lost-silent",
	"peer-stopped-silent",
	/* a send toward a peer that closed in order, and a peer that closes while this end sends nothing, under the
	 * provider's two policies (test_verbs.c, closes_policy_a; these run only when named there) */
	"peer-closes-send-after", "peer-closes-send-after-reliable", "peer-closes-send-waiting", "peer-closes-sent-not-taken",
	"peer-closes-no-send",
	/* a send or a receive posted after the peer destroyed its queue pair (its process alive, or ending): refused at
	 * the post (transport.c, chan_closed_at_post), under the two policies */
	"peer-destroys-qp-then-send", "peer-destroys-qp-ends-then-send", "peer-destroys-qp-then-send-reliable",
	"peer-destroys-qp-then-recv", "peer-destroys-qp-ends-then-recv", "peer-sends-eager-destroys-qp",
	/* the end of the stock rc ping-pong at its end that finishes second: nothing of the peer's close before its
	 * last send's completion, under either policy */
	"pingpong-end-reliable", "pingpong-end-reliable-no-repost", "pingpong-end-unreliable",
	/* a receive waited on when the peer closes in order: a stop under abort past the quiet rule's bound */
	"peer-closes-while-recv-waited",
	/* receives waited on toward a peer never heard (its process gone before its first word): the bound of a peer that
	 * never came, under the two policies (test_verbs.c, unheard_a) */
	"peer-unheard-recv", "peer-unheard-recv-unreliable", "peer-unheard-recv-killed", "peer-unheard-recv-srq",
	"peer-unheard-recv-armed",
	/* the device's max_qp made and the next refused with ENOMEM: through the provider, the module's count
	 * (RDMANY_TB_MAX_QP, device-wide: alone on the device); one process only, port 24 */
	"scale-max-qp",
	/* the one-sided work (docs section 22): eight entries, receives of no buffer, the keys, then write, write and
	 * send with immediate, read, FastReduce's exchange, order and fence, the refusals, the protection checks; and a
	 * length error on a reliable queue pair */
	"os-sge8", "os-recv-zero-sge", "os-keys", "os-write", "os-write-uc", "os-fastreduce", "os-imm", "os-imm-uc",
	"os-reset-held", "qp-reset-rebind", "qp-reset-rebind-unbound", "qp-reset-rebind-target-first",
	"qp-reset-oneside-unbound", "qp-reset-oneside-bound", "qp-reset-oneside-up", "rv-reset-late-peer",
	"rv-reset-late-peer-unbound", "rv-peer-restart-stale", "rv-peer-restart-stale-honest", "qp-settle-destroy",
	"qp-passive-no-helper", "rv-peer-restart-arena", "rv-arena-clear-race", "rv-held-burst", "drain-closed-send-first",
	"drain-killed-send-first", "drain-pingpong-end", "drain-never-up", "link-lost-once",
	"rv-send-split-session", "os-read",
	"os-order", "os-read-fence", "os-refusals", "os-peer-without", "os-prot-key", "os-prot-noflag-qp", "os-prot-shape",
	"os-prot-session", "os-prot-tail", "os-dereg-race", "os-two-threads", "os-peer-leaves-reads", "os-uc-drop",
	"os-arm-lazy", "os-write-nostray", "os-prot-qp-err", "os-post-before-up",
	"os-dereg-bind-race", "os-read-budget",
	"os-read-budget-edge", "os-prot-uc-budget", "os-prot-late-read", "os-prot-engine-err",
	"os-prot-dereg-queued", "os-prot-recv-noflag", "os-prot-sge-wrap",
	"os-prot-recv-dereg", "os-prot-mr-wrap", "os-prot-recv-dereg-reuse", "os-prot-recv-dereg-alias",
	"os-prot-read-dereg-alias",
	/* the immediate in the record (design 16): a write with immediate toward a queue pair without remote write, of no
	 * length with and without it, and 3 x 82 immediates across the rings' end */
	"os-imm-forged-noflag", "os-imm-forged-zero", "os-imm-ring-wrap",
	/* forged records and requests: their switches exist only in the engine suite's own build (RDMANY_TESTING), so
	 * here each says so and passes */
	"os-imm-forged-len", "os-imm-forged-side", "os-imm-forged-flag", "os-imm-forged-session", "os-imm-forged-reset",
	"os-imm-forged-partial", "os-prot-uc-cut",
	"os-ll128-order", "len-error-reliable",
	/* atomics (section 22.7): the values found and order, against the target's own CPU atomics, a peer without them,
	 * the protection checks */
	"atom-basic", "atom-concurrent", "atom-peer-without", "atom-prot-align", "atom-prot-noflag-mr", "atom-prot-noflag-qp",
	"atom-prot-after",
	/* the device's numbers: distinct 16-bit indices, never 0 or 1, none 0xFFFFFF; a queue pair made again gets
	 * another number (the module's, interface 2, or the glue's own numbers on the Darwin seam) */
	"scale-qpn-unique",
	/* a registration refused for the locked-memory limit says so, with the way to raise it */
	"reg-memlock",
	/* datagrams (the engine's design notes, section 24): address handles alone, the kernel's twins; then datagram queue
	 * pairs (U1); the last must fail (RDMANY_UD=0 at both ends) */
	"ud-ah", "ud-unicast", "ud-pingpong", "ud-drops", "ud-peer-left", "ud-never-came", "ud-peer-without", "ud-dummy-qp",
	"ud-with-rc", "ud-destroy-busy", "ud-win-stray", "ud-recv-readonly", "ud-prot-recv-dereg", "ud-prot-recv-dereg-alias", "ud-loopback",
	/* a device closed with a datagram waiting in a queue pair left alive: its link closes with that close, before
	 * the provider closes the link's cable (rdmany_free_context) */
	"ud-close-waiting", "ud-off-must-fail",
	/* a device closed with a connected queue pair left alive and a send of it waiting, then opened again: the close
	 * destroys the queue pair (the engine's close, which the provider's rdmany_free_context reaches) */
	"close-qp-queued", "close-qp-queued-rc",
	/* loopback (docs section 29): queue pairs toward their own device, by its own GID 1 or LID (translated back by
	 * scen_modify_qp); the cable's other end runs no process, or (loopback-other) holds the number named */
	"rc-loopback", "uc-loopback", "loopback-other",
	/* sends queued for want of room go on whatever the program polls, and from the link's helper while it calls
	 * nothing (verbs_front.c, g_queued; through the provider the helper's hook is set at the first queued send) */
	"cross-cq-progress", "cmatose-pattern", "queued-sends-idle",
	/* shared receive queues (the engine's design notes, section 23; these run only when named in test_verbs.c's own runs
	 * too): their events come through the module's method to the asynchronous descriptor (RDMANY_TB_METHOD_OBJ_EVENT) */
	"srq-many-qps", "srq-many-qps-reliable", "srq-empty-rnr", "srq-empty-rnr-reliable", "srq-limit", "srq-last-wqe",
	"srq-peer-leaves", "srq-peer-sends-then-closes", "srq-peer-killed", "srq-len-error", "srq-refusals", "srq-fair",
	"srq-large", "srq-mixed", "srq-pingpong-end-reliable", "srq-prot-recv-noflag", "srq-prot-recv-dereg",
	"srq-prot-recv-dereg-alias",
	/* the extended queue pair through the provider (ibv_create_qp_ex, ibv_wr_*: the engine's design notes, section 27;
	 * qpex-inline-nomem and qpex-partial-is-caught need the engine suite's own build and are not run here) */
	"qpex-pingpong", "qpex-pingpong-reliable", "qpex-faults", "qpex-onesided",
	/* a link given up at one end while both processes live on: the other end fails its requests, or stops, by its own
	 * rule (test_verbs.c, lp_survivor); -marked with both ends' queue pairs read for their statuses (the plug-in's) */
	"lost-peer-alive", "lost-peer-alive-two", "lost-peer-alive-srq", "lost-peer-alive-marked", "lost-peer-alive-stream",
	/* why a queue pair failed, as rdmanydv_qp_failure answers (peer-lost-silent and the peer-closes-* above check it);
	 * must fail in a testing set (RDMANY_TEST_QP_CAUSE_NONE: the answer 0 whatever was recorded). Linux only: on a
	 * Mac these scenarios run against the library as released (check-macos step 8), where rdma-core/linux/build-provider.sh's testing
	 * switches do not exist, so the run cannot fail for its reason there; the cause itself is checked on a Mac by
	 * peer-lost-silent and the peer-closes-* scenarios */
#ifdef __linux__
	"peer-lost-silent-cause-is-caught",
#endif
};
#define SCEN_NSCOPE (sizeof(scen_scope) / sizeof(scen_scope[0]))

#ifndef __linux__
int main(int argc, char **argv)
{
	const char *be = getenv("RDMANY_TEST_BACKEND"), *lanes = getenv("RDMANY_LANES");
	char *names[SCEN_NSCOPE + 2];
	int n = 0;

	/*
	 * The provider chooses its back end itself: the simulated link whenever RDMANY_SIM is set, several lanes
	 * as one link when RDMANY_LANES names several (provider.c, trunk_device). test_verbs.c's default,
	 * "shm", is the engine's write-window simulation, which no path of the provider reaches: with
	 * RDMANY_TEST_BACKEND unset the scenarios run over the simulated link all the same.
	 */
	if (be && *be && strcmp(be, "sim") && strcmp(be, "sim-lanes")) {
		fprintf(stderr, "scenarios: RDMANY_TEST_BACKEND=%s: through the provider only sim (the default) "
			"and sim-lanes run\n", be);
		return 2;
	}
	if (be && !strcmp(be, "sim-lanes") && (!lanes || !*lanes))
		(setenv)("RDMANY_LANES", "10,11", 1);	/* libc's; the engine's own default lanes */
	if (!be || !*be)
		(setenv)("RDMANY_TEST_BACKEND", "sim", 1);	/* a cable: SC_CABLE scenarios run, as on the cable */
	for (int a = 1; a < argc; a++) {
		size_t k;

		for (k = 0; k < SCEN_NSCOPE && strcmp(argv[a], scen_scope[k]); k++)
			;
		if (k == SCEN_NSCOPE) {
			fprintf(stderr, "scenarios: %s is not one of the two-host scenarios run through the provider "
				"(LINK_ALL of tests/rdmany/engine/run.sh)\n", argv[a]);
			return 2;
		}
	}
	if (argc > 1)
		return scen_test_main(argc, argv);
	names[n++] = argv[0];
	for (size_t k = 0; k < SCEN_NSCOPE; k++)
		names[n++] = scen_scope[k];
	names[n] = NULL;
	return scen_test_main(n, names);
}
#else	/* __linux__ */
int main(int argc, char **argv)
{
	const char *be = getenv("RDMANY_TEST_BACKEND"), *lanes = getenv("RDMANY_LANES");
	const char *node = getenv("RDMANY_NODE"), *route = getenv("RDMANY_ROUTE_DEVICES"), *why;
	char *names[SCEN_NSCOPE + 2];
	int n = 0;

	/*
	 * The provider chooses its back end itself on the cable: one lane, or several as one link when
	 * RDMANY_LANES names several (provider.c, trunk_device). sim, and the variable unset, is the
	 * first; sim-lanes the second, on the wire hop the provider takes by default and the next unless
	 * RDMANY_LANES says otherwise. test_verbs.c's own back ends are not reached through the provider.
	 */
	if (be && *be && strcmp(be, "sim") && strcmp(be, "sim-lanes")) {
		fprintf(stderr, "scenarios: RDMANY_TEST_BACKEND=%s: on the kernel's software cable only sim (one lane, "
			"the default) and sim-lanes (two lanes as one link) run\n", be);
		return 2;
	}
	/* with routing a queue pair is bound to the node its address names, not to the cable's other end */
	if ((node && *node) || (route && *route)) {
		fprintf(stderr, "scenarios: RDMANY_NODE or RDMANY_ROUTE_DEVICES is set, with which the provider routes; "
			"the two-host scenarios run on the cable itself\n");
		return 2;
	}
	if (be && !strcmp(be, "sim-lanes") && (!lanes || !*lanes))
		(setenv)("RDMANY_LANES", "10,11", 1);	/* libc's */
	if (!be || !*be)
		(setenv)("RDMANY_TEST_BACKEND", "sim", 1);	/* the kernel's cable: SC_CABLE scenarios run */
	for (int a = 1; a < argc; a++) {
		size_t k;

		for (k = 0; k < SCEN_NSCOPE && strcmp(argv[a], scen_scope[k]); k++)
			;
		if (k == SCEN_NSCOPE) {
			fprintf(stderr, "scenarios: %s is not one of the two-host scenarios run through the provider "
				"(LINK_ALL of tests/rdmany/engine/run.sh)\n", argv[a]);
			return 2;
		}
	}
	/* the scenarios send frames: where rdmany0 or rdmany1 is a real cable they would reach another machine */
	scen_cable_devs();
	why = scen_cable_check();
	if (why) {
		fprintf(stderr, "scenarios: %s.\nscenarios: this program runs only on the two ends of a software cable "
			"of rdmany_tb (loaded with soft=1 tb=0); nothing was opened\n", why);
		return 2;
	}
	if (argc > 1)
		return scen_test_main(argc, argv);
	names[n++] = argv[0];
	for (size_t k = 0; k < SCEN_NSCOPE; k++)
		names[n++] = scen_scope[k];
	names[n] = NULL;
	return scen_test_main(n, names);
}
#endif	/* __linux__ */
