// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * tblink_apple_scan.c - the cables of this Mac that Apple's own RDMA over Thunderbolt could carry, for a caller that
 * must describe them before any link is opened (the provider's device list on macOS): a walk of the I/O registry
 * that opens nothing and has no hardware effect, and needs no kernel extension of ours. macOS only.
 *
 * A cable to another host is, in the registry, an object of class IOThunderboltXDomainLink whose "Domain UUID" is
 * the far host's; above it is this Mac's host router (IOThunderboltController), whose local node
 * (IOThunderboltLocalNode) holds this end's "Domain UUID" and, below it, the Thunderbolt IP interface enX of that
 * port, the one Apple's RDMA device rdma_enX is tied to. The cable's key, the end this host is and the cable's name
 * byte are computed exactly as the Mac link computes them for the cables our extension serves (tb_link_macos.c,
 * tbk_scan): the pair of domain UUIDs, the lower first; so one cable has one key, one place in the common order and
 * one name whichever link carries it.
 *
 * Whether Apple's RDMA can carry a cable is not read here: its device must exist, its port be active and its
 * interface have an address (rdmany/ucdev.h, ucdev_verbs: `active`, `addrs`), which the caller asks.
 */
#ifdef __APPLE__
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/kext/KextManager.h>

#include "rdmany_tb-macos-abi.h"	/* RTBM_BUNDLE_ID: the extension's bundle identifier */
#include "tblink_apple_scan.h"

/* the extension before it (TBDirect), which the Mac link still serves */
#define TBA_BUNDLE_ID_PREV	"ai.maurienne.rdma-anywhere.tb"

/* Is a kernel extension of ours loaded on this Mac? Asked of the kernel's list of loaded extensions by bundle
 * identifier: nothing is opened, no privilege is needed. 1: yes; 0: no; -1: the list could not be read. */
int tblink_apple_kext_loaded(void)
{
	CFStringRef ids[2] = { CFSTR(RTBM_BUNDLE_ID), CFSTR(TBA_BUNDLE_ID_PREV) };
	CFStringRef keys[1] = { CFSTR("CFBundleIdentifier") };
	CFArrayRef want = CFArrayCreate(NULL, (const void **)ids, 2, &kCFTypeArrayCallBacks);
	CFArrayRef what = CFArrayCreate(NULL, (const void **)keys, 1, &kCFTypeArrayCallBacks);
	CFDictionaryRef got = NULL;
	int rc = -1;

	if (want && what) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
		got = KextManagerCopyLoadedKextInfo(want, what);
#pragma clang diagnostic pop
	}
	if (got) {
		rc = CFDictionaryGetCount(got) > 0;
		CFRelease(got);
	}
	if (want)
		CFRelease(want);
	if (what)
		CFRelease(what);
	return rc;
}

static int tba_uuid(io_registry_entry_t e, char *out, size_t n)
{
	CFTypeRef v = IORegistryEntryCreateCFProperty(e, CFSTR("Domain UUID"), kCFAllocatorDefault, 0);
	int ok = v && CFGetTypeID(v) == CFStringGetTypeID() && CFStringGetCString(v, out, (CFIndex)n, kCFStringEncodingASCII);

	if (v)
		CFRelease(v);
	return ok ? 0 : -1;
}

/* This Mac's host router above a link: its local node's domain UUID, and the BSD name of the network interface
 * below that node ("" when the port has none: Thunderbolt IP off). 0, or -1 with no local node. */
static int tba_local(io_service_t link, char *uuid, size_t n, char *bsd, size_t bn)
{
	io_registry_entry_t e = link, parent;
	int rc = -1;

	bsd[0] = 0;
	IOObjectRetain(e);
	for (int depth = 0; depth < 8 && rc; depth++) {
		io_iterator_t it;
		io_registry_entry_t c;

		if (IORegistryEntryGetParentEntry(e, kIOServicePlane, &parent) != KERN_SUCCESS)
			break;
		IOObjectRelease(e);
		e = parent;
		if (!IOObjectConformsTo(e, "IOThunderboltController"))
			continue;
		if (IORegistryEntryGetChildIterator(e, kIOServicePlane, &it) != KERN_SUCCESS)
			break;
		while ((c = IOIteratorNext(it))) {
			if (rc && IOObjectConformsTo(c, "IOThunderboltLocalNode") && !tba_uuid(c, uuid, n)) {
				CFTypeRef b = IORegistryEntrySearchCFProperty(c, kIOServicePlane, CFSTR("BSD Name"), kCFAllocatorDefault,
									      kIORegistryIterateRecursively);

				if (!(b && CFGetTypeID(b) == CFStringGetTypeID() && CFStringGetCString(b, bsd, (CFIndex)bn, kCFStringEncodingASCII)))
					bsd[0] = 0;
				if (b)
					CFRelease(b);
				rc = 0;
			}
			IOObjectRelease(c);
		}
		IOObjectRelease(it);
		break;
	}
	IOObjectRelease(e);
	return rc;
}

/* By key, and for the two ends of a cable from this Mac to itself (one key) by end. */
static int tba_cmp(const void *a, const void *b)
{
	const struct tblink_apple_cable *x = a, *y = b;
	int c = strcmp(x->key, y->key);

	return c ? c : (int)x->end - (int)y->end;
}

int tblink_apple_scan(struct tblink_apple_cable *out, int max)
{
	char own[TBLINK_APPLE_MAX][TBLINK_APPLE_UUID_MAX];
	io_iterator_t it;
	io_service_t s;
	int n = 0, nown = 0;

	/* this Mac's own domains, one per host router: a far end that is one of them is this Mac itself */
	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOThunderboltLocalNode"), &it) == KERN_SUCCESS) {
		while ((s = IOIteratorNext(it))) {
			if (nown < TBLINK_APPLE_MAX && !tba_uuid(s, own[nown], sizeof(own[nown])))
				nown++;
			IOObjectRelease(s);
		}
		IOObjectRelease(it);
	}
	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOThunderboltXDomainLink"), &it) != KERN_SUCCESS)
		return 0;
	while ((s = IOIteratorNext(it))) {
		struct tblink_apple_cable c;
		char local[TBLINK_APPLE_UUID_MAX] = "", remote[TBLINK_APPLE_UUID_MAX] = "";
		uint32_t h = 2166136261u;
		int low, dup = 0;

		memset(&c, 0, sizeof(c));
		if (n >= max || tba_uuid(s, remote, sizeof(remote)) || tba_local(s, local, sizeof(local), c.bsd, sizeof(c.bsd)) ||
		    !strcmp(local, remote)) {
			IOObjectRelease(s);
			continue;
		}
		IOObjectRelease(s);
		low = strcmp(local, remote) < 0;
		snprintf(c.key, sizeof(c.key), "%s|%s", low ? local : remote, low ? remote : local);
		for (const char *p = c.key; *p; p++)
			h = (h ^ (uint8_t)*p) * 16777619u;
		c.end = low ? 1 : 2;
		c.cable_id = (h ^ (h >> 8) ^ (h >> 16) ^ (h >> 24)) & 0xFF;
		snprintf(c.peer, sizeof(c.peer), "%s", remote);
		snprintf(c.local, sizeof(c.local), "%s", local);
		for (int i = 0; i < nown; i++)
			c.self |= !strcasecmp(own[i], remote);
		/* a cable's link object may be listed once per channel: one entry per (key, end) */
		for (int i = 0; i < n; i++)
			dup |= !strcmp(out[i].key, c.key) && out[i].end == c.end;
		if (!dup)
			out[n++] = c;
	}
	IOObjectRelease(it);
	qsort(out, (size_t)n, sizeof(*out), tba_cmp);
	return n;
}

#ifdef TBLINK_APPLE_SCAN_MAIN
/* cc -DTBLINK_APPLE_SCAN_MAIN -Imacos/include src/tblink_apple_scan.c -framework IOKit -framework CoreFoundation */
int main(void)
{
	struct tblink_apple_cable c[TBLINK_APPLE_MAX];
	int n = tblink_apple_scan(c, TBLINK_APPLE_MAX);

	for (int i = 0; i < n; i++)
		printf("cable %d: end %u fabric %u interface %s%s key %.8s...|%.8s... far %.8s...%s\n", i, c[i].end, c[i].cable_id, c[i].bsd[0] ? c[i].bsd : "(none)",
		       c[i].bsd[0] ? "" : " (no Thunderbolt IP interface)", c[i].key, strchr(c[i].key, '|') + 1, c[i].peer, c[i].self ? " (this Mac itself)" : "");
	if (!n)
		printf("no cable to another host\n");
	return 0;
}
#endif
#endif /* __APPLE__ */
