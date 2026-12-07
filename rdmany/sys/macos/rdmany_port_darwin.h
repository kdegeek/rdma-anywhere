// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_port_darwin.h - a Thunderbolt port of this Mac as the I/O Registry relates it: from a host router's domain
 * UUID to the network interface of the router's port, and back. macOS only (IOKit, CoreFoundation).
 *
 * What the registry shows (read with ioreg on the bench's Mac minis and the M5, 2026-11-30): under each host router's
 * controller, its local node (class IOThunderboltLocalNode) holds the router's "Domain UUID", the one system_profiler
 * prints as the port's domain_uuid_key and tb_link_macos.c's cable scan reads as this end's; below the local node hang
 * the Thunderbolt IP service, its port ("IOLocation": the receptacle's number) and the network interface, whose
 * "BSD Name" is enX: the interface networksetup lists as the port's "Thunderbolt <n>". Stock exo names a port's RDMA
 * device rdma_<enX> from the same pair (system_profiler's receptacle, networksetup's interface), and Apple's own RDMA
 * library lists its devices under those names too. Nothing here opens anything: reads of the registry.
 *
 * One place for that relation, for the Darwin seam's device names (provider_macos.c) and for any other part that
 * needs a port's interface or a cable's key from an interface (the link over Apple's RDMA).
 */
#ifndef RDMANY_PORT_DARWIN_H
#define RDMANY_PORT_DARWIN_H

#include <stddef.h>
#include <string.h>
#include <strings.h>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

/* A name a device or an interface may have here: letters, digits, '_', '.', '-'. */
static inline int rdmany_port_name_ok(const char *s)
{
	if (!*s)
		return 0;
	for (; *s; s++)
		if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '-' ||
		      *s == '_' || *s == '.'))
			return 0;
	return 1;
}

/* The local node's "Domain UUID" as text: 0, or -1. */
static inline int rdmany_port_domain(io_registry_entry_t node, char *out, size_t size)
{
	CFTypeRef d = IORegistryEntryCreateCFProperty(node, CFSTR("Domain UUID"), kCFAllocatorDefault, 0);
	int rc = d && CFGetTypeID(d) == CFStringGetTypeID() &&
		 CFStringGetCString(d, out, (CFIndex)size, kCFStringEncodingASCII) ? 0 : -1;

	if (d)
		CFRelease(d);
	return rc;
}

/* The first "BSD Name" below a local node (its port's network interface): 0, or -1. */
static inline int rdmany_port_bsd(io_registry_entry_t node, char *out, size_t size)
{
	CFTypeRef b = IORegistryEntrySearchCFProperty(node, kIOServicePlane, CFSTR("BSD Name"), kCFAllocatorDefault,
						      kIORegistryIterateRecursively);
	int rc = b && CFGetTypeID(b) == CFStringGetTypeID() &&
		 CFStringGetCString(b, out, (CFIndex)size, kCFStringEncodingASCII) && rdmany_port_name_ok(out) ? 0 : -1;

	if (b)
		CFRelease(b);
	return rc;
}

/*
 * Walks this Mac's host routers: for each local node whose domain and interface both read, match(domain, bsd, arg);
 * a non-zero answer stops the walk and is returned. 0 when the walk ends, -1 when the registry cannot be read.
 */
static inline int rdmany_port_walk(int (*match)(const char *domain, const char *bsd, void *arg), void *arg)
{
	io_iterator_t it;
	io_service_t s;
	int rc = 0;

	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOThunderboltLocalNode"), &it) != KERN_SUCCESS)
		return -1;
	while (!rc && (s = IOIteratorNext(it))) {
		char domain[40], bsd[24];

		if (!rdmany_port_domain(s, domain, sizeof(domain)) && !rdmany_port_bsd(s, bsd, sizeof(bsd)))
			rc = match(domain, bsd, arg);
		IOObjectRelease(s);
	}
	IOObjectRelease(it);
	return rc;
}

struct rdmany_port_find {
	const char *key;	/* what is looked for: a domain UUID (by_domain) or an interface's name (by_bsd) */
	char *out;		/* what is found: the interface's name, or the domain UUID */
	size_t size;
};

static inline int rdmany_port_by_domain_cb(const char *domain, const char *bsd, void *arg)
{
	struct rdmany_port_find *f = arg;

	if (strcasecmp(domain, f->key) || strlen(bsd) >= f->size)
		return 0;
	memcpy(f->out, bsd, strlen(bsd) + 1);
	return 1;
}

static inline int rdmany_port_by_bsd_cb(const char *domain, const char *bsd, void *arg)
{
	struct rdmany_port_find *f = arg;

	if (strcmp(bsd, f->key) || strlen(domain) >= f->size)
		return 0;
	memcpy(f->out, domain, strlen(domain) + 1);
	return 1;
}

/* The network interface (enX) of the port whose host router's domain UUID is `domain` (either case): 0, or -1 when
 * no such router or no interface below it (Thunderbolt IP removed). */
static inline int rdmany_port_interface(const char *domain, char *bsd, size_t size)
{
	struct rdmany_port_find f = { domain, bsd, size };

	return rdmany_port_walk(rdmany_port_by_domain_cb, &f) == 1 ? 0 : -1;
}

/* The domain UUID of the host router whose port's network interface is `bsd` (as "en3"): 0, or -1. */
static inline int rdmany_port_domain_of(const char *bsd, char *domain, size_t size)
{
	struct rdmany_port_find f = { bsd, domain, size };

	return rdmany_port_walk(rdmany_port_by_bsd_cb, &f) == 1 ? 0 : -1;
}

#endif
