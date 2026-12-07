// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_bridge_darwin.c - what macOS says of its Thunderbolt Bridge, read with no privilege, and the one line a
 * process prints about it (rdmany_bridge.h says when, and why a library can do no more).
 *
 * Three reads, none of which changes anything or needs a privilege:
 *
 *   the ports     the I/O registry: every service of the class that carries IP over a Thunderbolt port has, below
 *                 it, the network interface the system made for it; its "BSD Name" is the interface ("en2"). One
 *                 exists per port from start-up, cabled or not.
 *   the bridges   every bridge interface (getifaddrs) is asked for its members and their flags with
 *                 the bridge driver's "get members" request, the one `ifconfig bridge0` makes
 *                 (rdmany_bridge_darwin.h says where its layout comes from).
 *   the link      SIOCGIFMEDIA on each port's interface: active when a host that speaks IP over the cable is at the
 *                 far end.
 *
 * The counters of the second read are the bridge interface's own counts of broadcast and multicast frames, received
 * and sent (if_data, through getifaddrs): a loop multiplies such frames, and the bridge accounts them on itself (the
 * members' own packet counters stay at zero on these ports). A program's unicast traffic over the bridge moves
 * neither.
 */
#include <errno.h>
#include <ifaddrs.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <net/if_types.h>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

#include "rdmany_bridge.h"
#include "rdmany_bridge_darwin.h"

/* The class of the service that carries IP over one Thunderbolt port, as the registry names it. */
#define RB_PORT_CLASS	"AppleThunderboltIPPort"

#define RB_MAX_MEMBERS	64	/* members of one bridge that are read; a bridge with more is read in part */
#define RB_MAX_BRIDGES	8

struct rb_bridge {
	char name[IFNAMSIZ];
	uint64_t bcast_in, bcast_out;
	int nmember;
	struct rb_ifbreq member[RB_MAX_MEMBERS];
};

/* The interfaces of this Mac's Thunderbolt ports. */
static int rb_ports(char names[][RDMANY_BRIDGE_NAME_MAX], int max)
{
	io_iterator_t it = IO_OBJECT_NULL;
	io_service_t s;
	int n = 0;

	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(RB_PORT_CLASS), &it) != KERN_SUCCESS)
		return 0;
	while ((s = IOIteratorNext(it))) {
		CFTypeRef v = IORegistryEntrySearchCFProperty(s, kIOServicePlane, CFSTR("BSD Name"), kCFAllocatorDefault,
							      kIORegistryIterateRecursively);

		if (v && CFGetTypeID(v) == CFStringGetTypeID() && n < max &&
		    CFStringGetCString((CFStringRef)v, names[n], RDMANY_BRIDGE_NAME_MAX, kCFStringEncodingASCII) &&
		    names[n][0])
			n++;
		if (v)
			CFRelease(v);
		IOObjectRelease(s);
	}
	IOObjectRelease(it);
	return n;
}

/* The bridges, each with the count of broadcast frames it has received; with `members`, their member lists too. */
static int rb_bridges(int sock, struct rb_bridge *out, int max, int members)
{
	struct ifaddrs *list, *a;
	int n = 0;

	if (getifaddrs(&list))
		return 0;
	for (a = list; a; a = a->ifa_next) {
		const struct sockaddr_dl *dl = (const struct sockaddr_dl *)(const void *)a->ifa_addr;
		const struct if_data *d = a->ifa_data;
		struct rb_bridge *b;

		/* a bridge: the interface's type says so (its link-level address says Ethernet), and so does its
		 * name on macOS ("bridge<N>"); either is taken, since the request below is what decides */
		if (!dl || dl->sdl_family != AF_LINK || !d || n >= max ||
		    (d->ifi_type != IFT_BRIDGE && dl->sdl_type != IFT_BRIDGE && strncmp(a->ifa_name, "bridge", 6)))
			continue;
		b = &out[n++];
		memset(b, 0, offsetof(struct rb_bridge, member));
		snprintf(b->name, sizeof(b->name), "%s", a->ifa_name);
		b->bcast_in = d->ifi_imcasts;
		b->bcast_out = d->ifi_omcasts;
		if (members) {
			struct rb_ifbifconf conf = { .ifbic_len = sizeof(b->member), .ifbic_req = b->member };
			struct ifdrv drv;

			memset(&drv, 0, sizeof(drv));
			snprintf(drv.ifd_name, sizeof(drv.ifd_name), "%s", b->name);
			drv.ifd_cmd = RB_BRDGGIFS;
			drv.ifd_len = sizeof(conf);
			drv.ifd_data = &conf;
			memset(b->member, 0, sizeof(b->member));
			if (!ioctl(sock, SIOCGDRVSPEC, &drv) && conf.ifbic_len <= sizeof(b->member))
				b->nmember = (int)(conf.ifbic_len / sizeof(b->member[0]));
		}
	}
	freeifaddrs(list);
	return n;
}

static int rb_active(int sock, const char *name)
{
	struct ifmediareq m;

	memset(&m, 0, sizeof(m));
	snprintf(m.ifm_name, sizeof(m.ifm_name), "%s", name);
	if (ioctl(sock, SIOCGIFMEDIA, &m))
		return 0;
	return (m.ifm_status & IFM_AVALID) && (m.ifm_status & IFM_ACTIVE);
}

int rdmany_bridge_read(struct rdmany_bridge_state *st, int sample)
{
	char names[RDMANY_BRIDGE_MAX_PORTS][RDMANY_BRIDGE_NAME_MAX];
	struct rb_bridge *br;
	int nport, nbr, sock, err = 0;

	memset(st, 0, sizeof(*st));
	memset(names, 0, sizeof(names));
	nport = rb_ports(names, RDMANY_BRIDGE_MAX_PORTS);
	if (nport == 0)
		return 0;
	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0)
		return errno;
	br = calloc(RB_MAX_BRIDGES, sizeof(*br));
	if (!br) {
		close(sock);
		return ENOMEM;
	}
	nbr = rb_bridges(sock, br, RB_MAX_BRIDGES, 1);
	for (int i = 0; i < nport; i++) {
		struct rdmany_bridge_port *p = &st->port[st->nport++];

		snprintf(p->name, sizeof(p->name), "%s", names[i]);
		p->active = (uint8_t)rb_active(sock, p->name);
		for (int b = 0; b < nbr && !p->bridge[0]; b++)
			for (int m = 0; m < br[b].nmember; m++) {
				if (strncmp(br[b].member[m].ifbr_ifsname, p->name, IFNAMSIZ))
					continue;
				snprintf(p->bridge, sizeof(p->bridge), "%s", br[b].name);
				p->is_private = (br[b].member[m].ifbr_ifsflags & RB_IFBIF_PRIVATE) != 0;
				p->bcast_in[0] = p->bcast_in[1] = br[b].bcast_in;
				p->bcast_out[0] = p->bcast_out[1] = br[b].bcast_out;
				break;
			}
	}
	if (sample && rdmany_bridge_wants_sample(st)) {
		usleep(RDMANY_BRIDGE_SAMPLE_US);
		nbr = rb_bridges(sock, br, RB_MAX_BRIDGES, 0);
		for (int i = 0; i < st->nport; i++)
			for (int b = 0; b < nbr; b++)
				if (!strcmp(st->port[i].bridge, br[b].name)) {
					st->port[i].bcast_in[1] = br[b].bcast_in;
					st->port[i].bcast_out[1] = br[b].bcast_out;
				}
		st->sample_us = RDMANY_BRIDGE_SAMPLE_US;
	}
	free(br);
	close(sock);
	return err;
}

static pthread_once_t g_bridge_once = PTHREAD_ONCE_INIT;

static void bridge_check(void)
{
	struct rdmany_bridge_state st;
	struct rdmany_bridge_report r;
	char line[RDMANY_BRIDGE_LINE_MAX];
	const char *v = getenv("RDMANY_BRIDGE_CHECK");

	if (v && !strcmp(v, "0"))
		return;
	if (rdmany_bridge_read(&st, 1))
		return;
	rdmany_bridge_judge(&st, &r);
	if (rdmany_bridge_line(&r, line, sizeof(line)) > 0)
		fprintf(stderr, "rdmany: %s\n", line);
}

void rdmany_bridge_check_once(void)
{
	pthread_once(&g_bridge_once, bridge_check);
}
