// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_tb_bridge - macOS's Thunderbolt Bridge on a Mac whose Thunderbolt cables carry RDMA: show it, take the
 * Thunderbolt ports out of it (in the system's network preferences), put them back, or keep it and stop it forwarding.
 *
 *   rdmany_tb_bridge status               any user: the ports, the bridge, what `free` would do. Changes nothing.
 *   sudo rdmany_tb_bridge free            stored: every Thunderbolt port out of the automatic bridge, and a
 *                                         network service of its own for each
 *   sudo rdmany_tb_bridge restore         put back exactly what `free` changed
 *   sudo rdmany_tb_bridge private         until a restart: the bridge kept, and no forwarding between its
 *                                         Thunderbolt ports
 *   sudo rdmany_tb_bridge private off     clears it
 *   -n                                    with free or restore, any user: do everything but the commit, and say what
 *                                         would change
 *   --all-locations                       with free: on a Mac with several network locations, give every one of
 *                                         them the ports' services (without it such a Mac is refused)
 *
 * Why. macOS puts every Thunderbolt port's IP interface into one bridge (bridge0, "Thunderbolt Bridge") and its
 * bridge runs no spanning tree, so a loop of cables (two cables between two Macs, three Macs in a triangle, a cable
 * between two ports of one Mac) circulates broadcast frames without end: several processor cores, every timing
 * spoiled. `ifconfig bridge0 destroy` does not last: the system makes the bridge again from its stored definition
 * at every start and each time a new network interface appears. And Apple's own RDMA over Thunderbolt needs each
 * port's IP interface up, with an address, in no bridge.
 *
 * What `free` changes, all of it in the system's network preferences, in one commit (either all of it is there or
 * none of it), through the system's public configuration interface (SystemConfiguration):
 *   - the automatic bridge's stored member list loses its Thunderbolt ports (the bridge and its service stay,
 *     empty: the system then removes the ports from the live bridge itself);
 *   - each Thunderbolt port that has no network service gets one, with the system's default configuration (DHCP and
 *     automatic IPv6: a link-local address at once), last in the service order.
 * After it no loop is possible (nothing forwards between ports), each port is an interface of its own, and it holds
 * across restarts. What the Mac's owner loses: the single "Thunderbolt Bridge" network and its one address, and
 * transit through this Mac between two Macs cabled to it. IP between two cabled Macs goes on, port by port.
 *
 * What it touches, and what it refuses. Only the bridge the system made by itself (its definition says so) and
 * interfaces that both the I/O registry and that bridge's member list show to be Thunderbolt ports; never Wi-Fi,
 * Ethernet, a VPN, or a bridge the owner made. It stops with a line, having changed nothing, when it does not
 * recognise what it finds: a bridge the owner made that holds a Thunderbolt port, an automatic bridge with a member
 * that is not a Thunderbolt port, a port that is both a stored member and in a service, a bridge that allows
 * configured members, more than one network location (unless --all-locations).
 *
 * The record. Before the commit, `free` writes what it found and what it is about to make into
 * /Library/Application Support/rdma-anywhere/tb-bridge/record.plist (and reads it back), beside a copy of the
 * preferences file as it was. `restore` removes the services the record lists (only those still on the port they
 * were made for), puts the recorded members back, in one commit, then compares the preferences with the copy and
 * says whether they are identical; then the record and the copy are removed. A second `free` or `restore` finds
 * nothing to do. A run cut short leaves the preferences as they were or as they were to be, and the record tells
 * `restore` which.
 *
 * The live bridge after `restore`. Storing the member list is not enough: the system adds a stored member to the
 * live bridge only at the moment it applies the list (and again at a restart, or when a new interface appears),
 * and at that moment the kernel refuses a Thunderbolt port that is still up. The bridge's "add member" request
 * turns promiscuous mode on first; the kernel passes that to the driver only for an interface that is up; the
 * Thunderbolt IP driver answers "not supported"; and an interface is up as long as a protocol is attached to it
 * (the kernel marks it down when the last one is detached). `restore` removes the ports' services in the same
 * commit, so the system's add races with its own taking down of IPv4 and IPv6 on the port: seen on the bench to
 * fall either way (both ports taken, one, none), with nothing trying again. So after its commit `restore` waits
 * for the system (a second), then, for each stored member that the live bridge still lacks, waits until the port
 * is down and makes the "add member" request itself, the one `ifconfig <bridge> addm <port>` makes (the kernel
 * then takes the port as it does at start-up, and marks it up again as a member). It says what it did, checks
 * the live bridge, and ends with status 1 and a plain line if a port is still out after LIVE_JOIN_MS; the stored
 * preferences are right in every case, and a `restore` run again (with no record left) only does this live step.
 *
 * `private` is the other way: nothing stored in the network preferences, the bridge kept, each Thunderbolt member
 * marked private (a private member forwards to no other private member: the kernel's own rule; Apple's ifconfig has
 * no word for the flag, so this tool makes the bridge driver's request itself). It lasts until a restart or until
 * the port is added to the bridge again, and Apple's RDMA does not connect through a port that a bridge holds.
 *
 * `private keep` would make it last: a copy of this program in JOB_DIR and a launchd job (JOB_PLIST), both root's,
 * that runs `private` at load and every JOB_INTERVAL seconds (a few system calls each time; after a start the
 * bridge can forward for up to that long before the first run that finds it), and `private off` removes both. It
 * is written and has not run on hardware: it is compiled only with -DRDMANY_TB_BRIDGE_KEEP, and a program built
 * without it does not know the word. To be turned on once the job has crossed a restart on a Mac.
 *
 * For tests, without root: --prefs <file> works on a copy of a preferences file and --state-dir <dir> keeps the
 * record there; the live system is then neither changed nor looked at for the result. The system's library lets
 * only root lock and commit, whatever the file, so on a copy the session's contents are written out by this
 * program instead (session_write_copy): everything runs but the three calls lock, commit and apply.
 *
 * Built by hand on a Mac (from rdmany/):
 *   cc -O2 -Wall -Wextra -Iproviders/rdmany tools/rdmany_tb_bridge.c providers/rdmany/rdmany_bridge_darwin.c \
 *      -framework SystemConfiguration -framework IOKit -framework CoreFoundation -o rdmany_tb_bridge
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/stat.h>
#include <net/if.h>
#ifdef RDMANY_TB_BRIDGE_KEEP
#include <sys/wait.h>
#include <spawn.h>
#include <mach-o/dyld.h>
#endif

#include <CoreFoundation/CoreFoundation.h>
#include <SystemConfiguration/SystemConfiguration.h>

#include "rdmany_bridge.h"
#include "rdmany_bridge_darwin.h"

#define ME		"rdmany_tb_bridge"
#define SYS_PREFS	"/Library/Preferences/SystemConfiguration/preferences.plist"
#define STATE_DIR	"/Library/Application Support/rdma-anywhere/tb-bridge"
#define BRIDGES_PATH	"/VirtualNetworkInterfaces/Bridge"
#define AUTO_KEY	"__AUTO__"
#define AUTO_VALUE	"thunderbolt-bridge"
#define MAX_MEMBERS	32
#define MAX_SETS	16
#define LIVE_JOIN_MS	12000	/* how long `restore` sees to it that the live bridge takes its stored members */
#define LIVE_STEP_MS	250
#define LIVE_SYSTEM_MS	1000	/* of which the first part is left to the system alone */
#define JOB_LABEL	"ai.maurienne.rdma-anywhere.tb-bridge"
#define JOB_PLIST	"/Library/LaunchDaemons/" JOB_LABEL ".plist"
#define JOB_DIR		"/Library/Application Support/rdma-anywhere/tb-bridge-job"
#define JOB_BIN		JOB_DIR "/" ME
#define JOB_INTERVAL	10

static int g_dry;			/* -n */
static int g_all_locations;		/* --all-locations */
static const char *g_prefs_file;	/* --prefs: a copy to work on; NULL: the system's */
static const char *g_state_dir = STATE_DIR;

static void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
}

static void complain(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, ME ": ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static CFStringRef cfs(const char *s)
{
	return CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8);
}

static const char *cs(CFTypeRef v, char *buf, size_t size)
{
	buf[0] = '\0';
	if (v && CFGetTypeID(v) == CFStringGetTypeID())
		CFStringGetCString((CFStringRef)v, buf, (CFIndex)size, kCFStringEncodingUTF8);
	return buf;
}

static int is_dict(CFTypeRef v)
{
	return v && CFGetTypeID(v) == CFDictionaryGetTypeID();
}

static int is_array(CFTypeRef v)
{
	return v && CFGetTypeID(v) == CFArrayGetTypeID();
}

/* ---- this Mac's Thunderbolt ports (the I/O registry, through the provider's own reader) ------- */

static struct rdmany_bridge_state g_live;

static int is_tb_port(const char *name)
{
	for (int i = 0; i < g_live.nport; i++)
		if (!strcmp(g_live.port[i].name, name))
			return 1;
	return 0;
}

/* ---- the stored definition ------------------------------------------------------------------ */

struct stored {
	char bridge[IFNAMSIZ];			/* the automatic bridge; empty: the preferences define none */
	int nmember;
	char member[MAX_MEMBERS][IFNAMSIZ];	/* its stored members, in their order */
	int ntb;				/* how many of them are Thunderbolt ports */
};

static CFStringRef bridge_path(const char *name)
{
	return CFStringCreateWithFormat(NULL, NULL, CFSTR(BRIDGES_PATH "/%s"), name);
}

static int bridge_members(CFDictionaryRef def, char out[][IFNAMSIZ], int max)
{
	CFTypeRef list = CFDictionaryGetValue(def, CFSTR("Interfaces"));
	int n = 0;

	if (!is_array(list))
		return 0;
	for (CFIndex i = 0; i < CFArrayGetCount(list) && n < max; i++) {
		cs(CFArrayGetValueAtIndex(list, i), out[n], IFNAMSIZ);
		if (out[n][0])
			n++;
	}
	return n;
}

static int bridge_is_auto(CFDictionaryRef def)
{
	CFTypeRef opt = CFDictionaryGetValue(def, CFSTR("Options"));
	char v[64];

	return is_dict(opt) && !strcmp(cs(CFDictionaryGetValue(opt, CFSTR(AUTO_KEY)), v, sizeof(v)), AUTO_VALUE);
}

static int bridge_allows_configured(CFDictionaryRef def)
{
	CFTypeRef opt = CFDictionaryGetValue(def, CFSTR("Options"));
	CFTypeRef v = is_dict(opt) ? CFDictionaryGetValue(opt, CFSTR("AllowConfiguredMembers")) : NULL;

	return v && CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue(v);
}

/* Reads every stored bridge. 0, with `st` filled (its bridge empty when no automatic bridge is defined); -1 after
 * a line, when something is there that this tool does not recognise. */
static int stored_read(SCPreferencesRef prefs, struct stored *st)
{
	CFTypeRef all = SCPreferencesPathGetValue(prefs, CFSTR(BRIDGES_PATH));
	CFIndex n;
	const void **keys, **vals;
	int bad = 0;

	memset(st, 0, sizeof(*st));
	if (!is_dict(all))
		return 0;
	n = CFDictionaryGetCount(all);
	keys = calloc((size_t)n + 1, sizeof(*keys));
	vals = calloc((size_t)n + 1, sizeof(*vals));
	CFDictionaryGetKeysAndValues(all, keys, vals);
	for (CFIndex i = 0; i < n; i++) {
		char name[IFNAMSIZ], member[MAX_MEMBERS][IFNAMSIZ];
		int nm, ntb = 0;

		if (!is_dict(vals[i]))
			continue;
		cs(keys[i], name, sizeof(name));
		nm = bridge_members(vals[i], member, MAX_MEMBERS);
		for (int m = 0; m < nm; m++)
			ntb += is_tb_port(member[m]);
		if (!bridge_is_auto(vals[i])) {
			if (ntb) {
				complain("the bridge %s was not made by the system (its definition lacks " AUTO_KEY " = "
					 AUTO_VALUE ") and holds %d Thunderbolt port(s): a bridge of the owner's is not touched",
					 name, ntb);
				bad = 1;
			}
			continue;
		}
		if (st->bridge[0]) {
			complain("two automatic Thunderbolt bridges are defined (%s and %s): not recognised", st->bridge,
				 name);
			bad = 1;
			continue;
		}
		if (ntb != nm) {
			complain("the automatic bridge %s holds %d member(s) that the I/O registry does not show as "
				 "Thunderbolt ports: not recognised", name, nm - ntb);
			bad = 1;
		}
		if (bridge_allows_configured(vals[i])) {
			complain("the automatic bridge %s allows configured members: not recognised", name);
			bad = 1;
		}
		snprintf(st->bridge, sizeof(st->bridge), "%s", name);
		st->nmember = nm;
		st->ntb = ntb;
		memcpy(st->member, member, sizeof(member));
	}
	free(keys);
	free(vals);
	return bad ? -1 : 0;
}

/* Writes the bridge's stored member list (in the session; the commit is the caller's). */
static int stored_set_members(SCPreferencesRef prefs, const char *bridge, char member[][IFNAMSIZ], int n)
{
	CFStringRef path = bridge_path(bridge);
	CFTypeRef def = SCPreferencesPathGetValue(prefs, path);
	CFMutableDictionaryRef nd;
	CFMutableArrayRef list;
	int ok;

	if (!is_dict(def)) {
		CFRelease(path);
		return -1;
	}
	nd = CFDictionaryCreateMutableCopy(NULL, 0, def);
	list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
	for (int i = 0; i < n; i++) {
		CFStringRef s = cfs(member[i]);

		CFArrayAppendValue(list, s);
		CFRelease(s);
	}
	CFDictionarySetValue(nd, CFSTR("Interfaces"), list);
	ok = SCPreferencesPathSetValue(prefs, path, nd);
	CFRelease(list);
	CFRelease(nd);
	CFRelease(path);
	return ok ? 0 : -1;
}

/* ---- services ------------------------------------------------------------------------------- */

static int service_is_on(SCNetworkServiceRef svc, const char *bsd)
{
	char name[IFNAMSIZ];

	for (SCNetworkInterfaceRef i = SCNetworkServiceGetInterface(svc); i; i = SCNetworkInterfaceGetInterface(i))
		if (!strcmp(cs(SCNetworkInterfaceGetBSDName(i), name, sizeof(name)), bsd))
			return 1;
	return 0;
}

/* The first service of the set that uses the interface; NULL: none. Not retained beyond `services`. */
static SCNetworkServiceRef set_service_on(CFArrayRef services, const char *bsd)
{
	for (CFIndex i = 0; services && i < CFArrayGetCount(services); i++) {
		SCNetworkServiceRef svc = (SCNetworkServiceRef)CFArrayGetValueAtIndex(services, i);

		if (service_is_on(svc, bsd))
			return svc;
	}
	return NULL;
}

static SCNetworkInterfaceRef interface_named(CFArrayRef all, const char *bsd)
{
	char name[IFNAMSIZ];

	for (CFIndex i = 0; all && i < CFArrayGetCount(all); i++) {
		SCNetworkInterfaceRef ifc = (SCNetworkInterfaceRef)CFArrayGetValueAtIndex(all, i);

		if (!strcmp(cs(SCNetworkInterfaceGetBSDName(ifc), name, sizeof(name)), bsd))
			return ifc;
	}
	return NULL;
}

/* ---- the record ----------------------------------------------------------------------------- */

static void state_path(char *buf, size_t size, const char *file)
{
	snprintf(buf, size, "%s/%s", g_state_dir, file);
}

static int mkdirs(const char *dir)
{
	char p[1024];

	snprintf(p, sizeof(p), "%s", dir);
	for (char *s = p + 1; *s; s++)
		if (*s == '/') {
			*s = '\0';
			if (mkdir(p, 0755) && errno != EEXIST)
				return -1;
			*s = '/';
		}
	return mkdir(p, 0755) && errno != EEXIST ? -1 : 0;
}

static CFPropertyListRef plist_load(const char *path)
{
	CFPropertyListRef pl = NULL;
	CFDataRef data;
	struct stat sb;
	uint8_t *buf;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return NULL;
	if (fstat(fd, &sb) || sb.st_size <= 0 || !(buf = malloc((size_t)sb.st_size))) {
		close(fd);
		return NULL;
	}
	if (read(fd, buf, (size_t)sb.st_size) == sb.st_size) {
		data = CFDataCreate(NULL, buf, (CFIndex)sb.st_size);
		pl = CFPropertyListCreateWithData(NULL, data, kCFPropertyListMutableContainers, NULL, NULL);
		CFRelease(data);
	}
	free(buf);
	close(fd);
	return pl;
}

/* Writes a file whole or not at all: beside it, flushed, then renamed over it. */
static int file_put(const char *path, const void *bytes, size_t len)
{
	char tmp[1100];
	int fd;

	snprintf(tmp, sizeof(tmp), "%s.new", path);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -1;
	if (write(fd, bytes, len) != (ssize_t)len || fsync(fd)) {
		close(fd);
		unlink(tmp);
		return -1;
	}
	close(fd);
	return rename(tmp, path);
}

/* The record is written, read back and compared: 0 only when what is on disk is what was meant. */
static int record_save(CFDictionaryRef rec)
{
	CFDataRef data = CFPropertyListCreateData(NULL, rec, kCFPropertyListXMLFormat_v1_0, 0, NULL);
	CFPropertyListRef back;
	char path[1024];
	int ok;

	if (!data)
		return -1;
	state_path(path, sizeof(path), "record.plist");
	if (mkdirs(g_state_dir) || file_put(path, CFDataGetBytePtr(data), (size_t)CFDataGetLength(data))) {
		CFRelease(data);
		return -1;
	}
	CFRelease(data);
	back = plist_load(path);
	ok = back && CFEqual(back, rec);
	if (back)
		CFRelease(back);
	return ok ? 0 : -1;
}

static CFMutableDictionaryRef record_load(void)
{
	char path[1024];
	CFPropertyListRef pl;

	state_path(path, sizeof(path), "record.plist");
	pl = plist_load(path);
	if (pl && !is_dict(pl)) {
		CFRelease(pl);
		pl = NULL;
	}
	return (CFMutableDictionaryRef)pl;
}

static void record_set(CFMutableDictionaryRef rec, const char *key, const char *value)
{
	CFStringRef k = cfs(key), v = cfs(value);

	CFDictionarySetValue(rec, k, v);
	CFRelease(k);
	CFRelease(v);
}

static const char *prefs_file(void)
{
	return g_prefs_file ? g_prefs_file : SYS_PREFS;
}

/* A copy of the preferences file as it is, kept once. */
static int before_save(void)
{
	char path[1024];
	struct stat sb;
	uint8_t *buf;
	int fd, ok = -1;

	state_path(path, sizeof(path), "preferences.before.plist");
	if (!stat(path, &sb))
		return 0;	/* the copy of an earlier `free` that was not restored: the older state is the one to keep */
	fd = open(prefs_file(), O_RDONLY);
	if (fd < 0)
		return -1;
	if (!fstat(fd, &sb) && sb.st_size > 0 && (buf = malloc((size_t)sb.st_size))) {
		if (read(fd, buf, (size_t)sb.st_size) == sb.st_size && !mkdirs(g_state_dir))
			ok = file_put(path, buf, (size_t)sb.st_size);
		free(buf);
	}
	close(fd);
	return ok;
}

/* ---- the session ---------------------------------------------------------------------------- */

static SCPreferencesRef session_open(int lock)
{
	CFStringRef id = g_prefs_file ? cfs(g_prefs_file) : NULL;
	SCPreferencesRef prefs = SCPreferencesCreate(NULL, CFSTR(ME), id);

	if (id)
		CFRelease(id);
	if (!prefs) {
		complain("the network preferences could not be opened: %s", SCErrorString(SCError()));
		return NULL;
	}
	/* the lock is taken before anything is read; "stale" says the file changed since the session was made:
	 * read it again and ask once more, as the system's own daemon does */
	for (int tries = 0; lock && !g_prefs_file && !SCPreferencesLock(prefs, TRUE); tries++) {
		if (SCError() == kSCStatusStale && tries < 5) {
			SCPreferencesSynchronize(prefs);
			continue;
		}
		complain("the network preferences could not be locked: %s", SCErrorString(SCError()));
		CFRelease(prefs);
		return NULL;
	}
	return prefs;
}

/* A copy's session, written out whole: every top-level key of the session, as a property list, over the copy. */
static int session_write_copy(SCPreferencesRef prefs)
{
	CFArrayRef keys = SCPreferencesCopyKeyList(prefs);
	CFMutableDictionaryRef all = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
								&kCFTypeDictionaryValueCallBacks);
	CFDataRef data;
	int ok = -1;

	for (CFIndex i = 0; keys && i < CFArrayGetCount(keys); i++) {
		CFStringRef k = CFArrayGetValueAtIndex(keys, i);
		CFPropertyListRef v = SCPreferencesGetValue(prefs, k);

		if (v)
			CFDictionarySetValue(all, k, v);
	}
	data = CFPropertyListCreateData(NULL, all, kCFPropertyListXMLFormat_v1_0, 0, NULL);
	if (data) {
		ok = file_put(g_prefs_file, CFDataGetBytePtr(data), (size_t)CFDataGetLength(data));
		CFRelease(data);
	}
	if (keys)
		CFRelease(keys);
	CFRelease(all);
	if (ok)
		complain("the copy %s could not be written: %s", g_prefs_file, strerror(errno));
	return ok;
}

static int session_commit(SCPreferencesRef prefs)
{
	if (g_prefs_file)
		return session_write_copy(prefs);
	if (!SCPreferencesCommitChanges(prefs)) {
		complain("the commit failed: %s. Nothing was changed.", SCErrorString(SCError()));
		return -1;
	}
	if (!SCPreferencesApplyChanges(prefs))
		complain("the change is stored, but the system was not told to apply it (%s): it applies at the next "
			 "restart, or when any network setting is saved", SCErrorString(SCError()));
	SCPreferencesUnlock(prefs);
	return 0;
}

/* Leaves a session without storing anything: what was done in it is dropped. */
static int session_drop(SCPreferencesRef prefs, int status)
{
	if (!g_dry && !g_prefs_file)
		SCPreferencesUnlock(prefs);
	CFRelease(prefs);
	return status;
}

static int need_root(const char *what)
{
	if (g_dry || g_prefs_file)
		return 0;
	if (geteuid() == 0)
		return 0;
	complain("%s changes the system's network preferences: run it with sudo (or with -n to see what it would do)",
		 what);
	return -1;
}

static void stamp(char *buf, size_t size)
{
	time_t now = time(NULL);
	struct tm tm;

	gmtime_r(&now, &tm);
	strftime(buf, size, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* ---- the live state, after a commit --------------------------------------------------------- */

static int live_read(void)
{
	int err = rdmany_bridge_read(&g_live, 0);

	if (err)
		complain("the I/O registry or the interfaces could not be read: %s", strerror(err));
	return err ? -1 : 0;
}

/* Waits until no Thunderbolt port is a member of a live bridge (the system removes them when it applies the new
 * preferences), ten seconds at most. Returns how many still are. */
static int live_wait_free(void)
{
	int held = 0;

	for (int t = 0; t < 20; t++) {
		struct rdmany_bridge_state st;

		held = 0;
		if (!rdmany_bridge_read(&st, 0))
			for (int i = 0; i < st.nport; i++)
				held += st.port[i].bridge[0] != '\0';
		if (!held)
			break;
		usleep(500000);
	}
	return held;
}

static void live_print(void)
{
	char text[RDMANY_BRIDGE_MAX_PORTS * 96];

	if (live_read())
		return;
	rdmany_bridge_text(&g_live, text, sizeof(text));
	fputs(text, stdout);
}

/* ---- the live bridge after a restore (the head of this file says why) --------------------------- */

static int live_holds(const struct rdmany_bridge_state *st, const char *bridge, const char *port)
{
	for (int i = 0; i < st->nport; i++)
		if (!strcmp(st->port[i].name, port))
			return !strcmp(st->port[i].bridge, bridge);
	return 0;
}

/* The stored Thunderbolt members that the live bridge lacks: their count, and their names in `out`. */
static int live_missing(const struct stored *st, const struct rdmany_bridge_state *live, char out[][IFNAMSIZ])
{
	int n = 0;

	for (int m = 0; st->bridge[0] && m < st->nmember; m++)
		if (is_tb_port(st->member[m]) && !live_holds(live, st->bridge, st->member[m]))
			snprintf(out[n++], IFNAMSIZ, "%s", st->member[m]);
	return n;
}

static int port_is_up(int sock, const char *port)
{
	struct ifreq ifr;

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", port);
	return !ioctl(sock, SIOCGIFFLAGS, &ifr) && (ifr.ifr_flags & IFF_UP);
}

/* The bridge driver's "add member" request. 0, or an errno value. */
static int live_add(int sock, const char *bridge, const char *port)
{
	struct rb_ifbreq req;
	struct ifdrv drv;

	memset(&req, 0, sizeof(req));
	memset(&drv, 0, sizeof(drv));
	snprintf(req.ifbr_ifsname, sizeof(req.ifbr_ifsname), "%s", port);
	snprintf(drv.ifd_name, sizeof(drv.ifd_name), "%s", bridge);
	drv.ifd_cmd = RB_BRDGADD;
	drv.ifd_len = sizeof(req);
	drv.ifd_data = &req;
	return ioctl(sock, SIOCSDRVSPEC, &drv) ? errno : 0;
}

/* Sees to it that the live bridge holds these stored members, and checks it. Returns how many it still lacks. */
static int live_join(const char *bridge, char member[][IFNAMSIZ], int nmember)
{
	int asked[MAX_MEMBERS] = { 0 }, err[MAX_MEMBERS] = { 0 }, was_up[MAX_MEMBERS] = { 0 };
	struct rdmany_bridge_state st;
	char names[MAX_MEMBERS * (IFNAMSIZ + 2)] = "";
	int sock = socket(AF_INET, SOCK_DGRAM, 0), out = 0;
	size_t at = 0;

	if (sock < 0)
		return nmember;
	for (int ms = 0; ; ms += LIVE_STEP_MS) {
		int last = ms + LIVE_STEP_MS > LIVE_JOIN_MS;

		out = 0;
		if (rdmany_bridge_read(&st, 0))
			memset(&st, 0, sizeof(st));
		for (int m = 0; m < nmember && m < MAX_MEMBERS; m++) {
			if (!is_tb_port(member[m]) || live_holds(&st, bridge, member[m]))
				continue;
			out++;
			if (ms < LIVE_SYSTEM_MS)
				continue;	/* the system may still be at it */
			/* a port that is still up is refused: wait for it to go down, and ask anyway at the end,
			 * for the kernel's own answer */
			was_up[m] = port_is_up(sock, member[m]);
			if (was_up[m] && !last)
				continue;
			asked[m]++;
			err[m] = live_add(sock, bridge, member[m]);
			if (err[m] == EEXIST)
				err[m] = 0;
		}
		if (!out || last)
			break;
		usleep(LIVE_STEP_MS * 1000);
	}
	if (out) {	/* what the last requests did */
		usleep(LIVE_STEP_MS * 1000);
		if (rdmany_bridge_read(&st, 0))
			memset(&st, 0, sizeof(st));
	}
	out = 0;
	for (int m = 0; m < nmember && m < MAX_MEMBERS; m++) {
		if (!is_tb_port(member[m]))
			continue;
		if (live_holds(&st, bridge, member[m])) {
			at += (size_t)snprintf(names + at, at < sizeof(names) ? sizeof(names) - at : 0, "%s%s", at ? " " : "",
					       member[m]);
			if (asked[m])
				say("%s: the system had not taken it into the live %s (the port was still in use when it "
				    "tried); taken now, at this tool's request", member[m], bridge);
			continue;
		}
		out++;
		if (!asked[m])
			complain("%s is in the stored member list of %s and not in the live bridge", member[m], bridge);
		else
			complain("%s is in the stored member list of %s, and the live bridge did not take it: %s%s", member[m],
				 bridge, err[m] ? strerror(err[m]) : "no error, yet it is not a member",
				 was_up[m] ? " (the port is still up: something uses it)" : "");
	}
	close(sock);
	if (!out && names[0])
		say("the live %s holds %s", bridge, names);
	return out;
}

/* ---- free ----------------------------------------------------------------------------------- */

struct todo {
	char set_id[64], set_name[128];
	char port[IFNAMSIZ];
};

static int do_free(void)
{
	SCPreferencesRef prefs;
	struct stored st;
	CFArrayRef sets, all_if;
	CFMutableDictionaryRef rec;
	CFMutableArrayRef created;
	struct todo todo[MAX_SETS * RDMANY_BRIDGE_MAX_PORTS];
	char when[32], buf[256];
	int ntodo = 0, nset, refused = 0, fresh;

	if (need_root("free") || live_read())
		return 1;
	if (g_live.nport == 0) {
		say("no Thunderbolt port's IP interface on this Mac: nothing to do");
		return 0;
	}
	prefs = session_open(!g_dry);
	if (!prefs)
		return 1;
	if (stored_read(prefs, &st))
		refused = 1;

	/* every location, every port: a stored member must have no service; a port outside the bridge gets one */
	sets = SCNetworkSetCopyAll(prefs);
	nset = sets ? (int)CFArrayGetCount(sets) : 0;
	if (nset == 0) {
		complain("the preferences hold no network location: not recognised");
		refused = 1;
	}
	if (nset > 1 && !g_all_locations) {
		complain("this Mac has %d network locations. A port freed from the bridge needs a service in each of "
			 "them, or the system puts it back into the bridge when another location is chosen. Run again "
			 "with --all-locations to give every location the ports' services, or keep one location.", nset);
		refused = 1;
	}
	for (int s = 0; s < nset && s < MAX_SETS; s++) {
		SCNetworkSetRef set = (SCNetworkSetRef)CFArrayGetValueAtIndex(sets, s);
		CFArrayRef services = SCNetworkSetCopyServices(set);

		for (int p = 0; p < g_live.nport; p++) {
			const char *port = g_live.port[p].name;
			SCNetworkServiceRef svc = set_service_on(services, port);
			int member = 0;

			for (int m = 0; m < st.nmember; m++)
				member |= !strcmp(st.member[m], port);
			if (svc && member) {
				complain("%s is a stored member of %s and also has the service \"%s\": not recognised", port,
					 st.bridge, cs(SCNetworkServiceGetName(svc), buf, sizeof(buf)));
				refused = 1;
			} else if (!svc) {
				struct todo *t = &todo[ntodo++];

				cs(SCNetworkSetGetSetID(set), t->set_id, sizeof(t->set_id));
				cs(SCNetworkSetGetName(set), t->set_name, sizeof(t->set_name));
				snprintf(t->port, sizeof(t->port), "%s", port);
			}
		}
		if (services)
			CFRelease(services);
	}
	if (refused) {
		complain("nothing was changed");
		return session_drop(prefs, 1);
	}
	if (st.ntb == 0 && ntodo == 0) {
		say("every Thunderbolt port is out of the bridge and has a network service already: nothing to do");
		return session_drop(prefs, 0);
	}

	/* the record, before anything changes */
	rec = record_load();
	fresh = rec == NULL;
	if (fresh) {
		CFMutableArrayRef before = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);

		rec = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		record_set(rec, "Version", "1");
		stamp(when, sizeof(when));
		record_set(rec, "Made", when);
		record_set(rec, "Bridge", st.bridge);
		for (int m = 0; m < st.nmember; m++) {
			CFStringRef s = cfs(st.member[m]);

			CFArrayAppendValue(before, s);
			CFRelease(s);
		}
		CFDictionarySetValue(rec, CFSTR("MembersBefore"), before);
		CFRelease(before);
		created = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
		CFDictionarySetValue(rec, CFSTR("Created"), created);
		CFRelease(created);
	} else {
		say("a record of an earlier `free` exists: what it saved stays the state to restore; this run adds to it");
	}
	created = (CFMutableArrayRef)CFDictionaryGetValue(rec, CFSTR("Created"));
	if (!is_array(created)) {
		complain("the record in %s is not one of this tool's: nothing was changed", g_state_dir);
		return session_drop(prefs, 1);
	}

	/* the change, in the session */
	if (st.ntb) {
		say("%s: the stored member list loses %d Thunderbolt port(s) and becomes empty", st.bridge, st.ntb);
		if (stored_set_members(prefs, st.bridge, NULL, 0)) {
			complain("the member list of %s could not be written: %s. Nothing was changed.", st.bridge,
				 SCErrorString(SCError()));
			return session_drop(prefs, 1);
		}
	}
	all_if = SCNetworkInterfaceCopyAll();
	for (int i = 0; i < ntodo; i++) {
		struct todo *t = &todo[i];
		SCNetworkInterfaceRef ifc = interface_named(all_if, t->port);
		SCNetworkServiceRef svc = NULL;
		SCNetworkSetRef set = NULL;
		CFMutableDictionaryRef one;
		CFStringRef id = cfs(t->set_id);
		char sid[64], name[128];

		set = SCNetworkSetCopy(prefs, id);
		CFRelease(id);
		if (ifc && set)
			svc = SCNetworkServiceCreate(prefs, ifc);
		if (!svc || !SCNetworkServiceEstablishDefaultConfiguration(svc) || !SCNetworkSetAddService(set, svc)) {
			complain("a service for %s could not be made in the location \"%s\": %s. Nothing was changed.",
				 t->port, t->set_name, !ifc ? "the system lists no such interface" : SCErrorString(SCError()));
			return session_drop(prefs, 1);
		}
		cs(SCNetworkServiceGetServiceID(svc), sid, sizeof(sid));
		cs(SCNetworkServiceGetName(svc), name, sizeof(name));
		say("%s: a network service \"%s\" in the location \"%s\" (DHCP and automatic IPv6, last in the order)",
		    t->port, name, t->set_name);
		one = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		record_set(one, "Set", t->set_id);
		record_set(one, "Service", sid);
		record_set(one, "Interface", t->port);
		record_set(one, "Name", name);
		CFArrayAppendValue(created, one);
		CFRelease(one);
		CFRelease(svc);
		CFRelease(set);
	}
	if (g_dry) {
		say("dry run: nothing was written. With sudo and without -n, the above is stored in one commit.");
		return session_drop(prefs, 0);
	}

	record_set(rec, "Stage", "committing");
	if (before_save() || record_save(rec)) {
		complain("the record could not be written to %s (%s): nothing was changed", g_state_dir, strerror(errno));
		return session_drop(prefs, 1);
	}
	if (session_commit(prefs)) {
		if (fresh) {
			state_path(buf, sizeof(buf), "record.plist");
			unlink(buf);
			state_path(buf, sizeof(buf), "preferences.before.plist");
			unlink(buf);
		}
		return 1;
	}
	record_set(rec, "Stage", "done");
	if (record_save(rec))
		complain("the change is stored, but the record's last line could not be written; `restore` still works");
	say("stored. To undo: sudo %s restore", ME);
	if (g_prefs_file) {
		say("(a copy of the preferences was changed: the live system was not)");
		return 0;
	}
	if (live_wait_free())
		complain("after ten seconds a Thunderbolt port is still a member of a live bridge: read `%s status`", ME);
	live_print();
	return 0;
}

/* ---- restore -------------------------------------------------------------------------------- */

/* Says where two property lists differ, two levels down. */
static void differ(CFDictionaryRef a, CFDictionaryRef b, const char *at, int depth)
{
	CFIndex n = CFDictionaryGetCount(a);
	const void **keys = calloc((size_t)n + 1, sizeof(*keys));
	char k[256];

	CFDictionaryGetKeysAndValues(a, keys, NULL);
	for (CFIndex i = 0; i < n; i++) {
		CFTypeRef va = CFDictionaryGetValue(a, keys[i]), vb = CFDictionaryGetValue(b, keys[i]);
		char path[512];

		snprintf(path, sizeof(path), "%s/%s", at, cs(keys[i], k, sizeof(k)));
		if (!vb)
			say("  %s: only in one of the two", path);
		else if (!CFEqual(va, vb)) {
			if (depth > 0 && is_dict(va) && is_dict(vb)) {
				differ(va, vb, path, depth - 1);
				differ(vb, va, path, -1);
			} else if (depth >= 0)
				say("  %s: differs", path);
		}
	}
	free(keys);
}

static int do_restore(void)
{
	SCPreferencesRef prefs;
	CFMutableDictionaryRef rec;
	CFTypeRef created, before;
	struct stored st;
	char bridge[IFNAMSIZ], member[MAX_MEMBERS][IFNAMSIZ], buf[1024], sid[64], port[IFNAMSIZ], name[128];
	int nmember = 0, partial = 0, removed = 0, added = 0, out = 0;
	CFArrayRef sets;
	CFPropertyListRef was, now;

	if (need_root("restore") || live_read())
		return 1;
	rec = record_load();
	if (!rec) {
		char lack[MAX_MEMBERS][IFNAMSIZ];
		int n = 0;

		/* nothing to restore in the preferences; the live bridge may still lack a stored member, if an
		 * earlier restore could not bring it in */
		prefs = g_prefs_file ? NULL : session_open(0);
		if (prefs && !stored_read(prefs, &st))
			n = live_missing(&st, &g_live, lack);
		if (prefs)
			CFRelease(prefs);
		if (!n) {
			say("no record in %s: `free` changed nothing on this Mac, or `restore` has run already. Nothing "
			    "to do.", g_state_dir);
			return 0;
		}
		say("no record in %s, and the live %s lacks %d of its stored member(s)", g_state_dir, st.bridge, n);
		if (g_dry) {
			say("dry run: nothing was asked of the kernel.");
			return 0;
		}
		n = live_join(st.bridge, lack, n);
		live_print();
		return n ? 1 : 0;
	}
	created = CFDictionaryGetValue(rec, CFSTR("Created"));
	before = CFDictionaryGetValue(rec, CFSTR("MembersBefore"));
	cs(CFDictionaryGetValue(rec, CFSTR("Bridge")), bridge, sizeof(bridge));
	if (!is_array(created) || !is_array(before)) {
		complain("the record in %s is not one of this tool's: nothing was changed", g_state_dir);
		return 1;
	}
	prefs = session_open(!g_dry);
	if (!prefs)
		return 1;

	/* the services `free` made: removed where they still are on the port they were made for */
	for (CFIndex i = 0; i < CFArrayGetCount(created); i++) {
		CFTypeRef one = CFArrayGetValueAtIndex(created, i);
		SCNetworkServiceRef svc;
		CFStringRef id;

		if (!is_dict(one))
			continue;
		cs(CFDictionaryGetValue(one, CFSTR("Service")), sid, sizeof(sid));
		cs(CFDictionaryGetValue(one, CFSTR("Interface")), port, sizeof(port));
		cs(CFDictionaryGetValue(one, CFSTR("Name")), name, sizeof(name));
		id = cfs(sid);
		svc = SCNetworkServiceCopy(prefs, id);
		CFRelease(id);
		if (!svc || !SCNetworkServiceGetInterface(svc)) {
			say("%s: the service \"%s\" made for it is gone already", port, name);
		} else if (!service_is_on(svc, port)) {
			complain("the service \"%s\" is no longer on %s: left as it is", name, port);
			partial = 1;
		} else if (!SCNetworkServiceRemove(svc)) {
			complain("the service \"%s\" on %s could not be removed: %s", name, port, SCErrorString(SCError()));
			partial = 1;
		} else {
			say("%s: the service \"%s\" is removed", port, name);
			removed++;
		}
		if (svc)
			CFRelease(svc);
	}

	/* the members: those recorded go back, unless something else has taken the port since */
	if (stored_read(prefs, &st)) {
		complain("the stored bridges are not as this tool left them: the member list is not touched");
		partial = 1;
	} else if (bridge[0] && strcmp(st.bridge, bridge)) {
		complain("the automatic bridge %s of the record is no longer defined: its members are not put back", bridge);
		partial = 1;
	} else if (bridge[0]) {
		sets = SCNetworkSetCopyAll(prefs);
		nmember = st.nmember;
		memcpy(member, st.member, sizeof(member));
		for (CFIndex i = 0; i < CFArrayGetCount(before) && nmember < MAX_MEMBERS; i++) {
			int have = 0, busy = 0;

			cs(CFArrayGetValueAtIndex(before, i), port, sizeof(port));
			for (int m = 0; m < nmember; m++)
				have |= !strcmp(member[m], port);
			if (have || !port[0])
				continue;
			for (CFIndex s = 0; sets && s < CFArrayGetCount(sets); s++) {
				CFArrayRef services = SCNetworkSetCopyServices((SCNetworkSetRef)CFArrayGetValueAtIndex(sets, s));

				busy |= set_service_on(services, port) != NULL;
				if (services)
					CFRelease(services);
			}
			if (busy || !is_tb_port(port)) {
				complain("%s is not put back into %s: %s", port, bridge, busy ?
					 "a network service that this tool did not make uses it" :
					 "the I/O registry no longer shows it as a Thunderbolt port");
				partial = 1;
				continue;
			}
			snprintf(member[nmember++], IFNAMSIZ, "%s", port);
			added++;
		}
		/* the recorded order, when the members are exactly the recorded ones */
		if (added && nmember == (int)CFArrayGetCount(before)) {
			int same = 1;

			for (CFIndex i = 0; i < CFArrayGetCount(before); i++) {
				int have = 0;

				cs(CFArrayGetValueAtIndex(before, i), port, sizeof(port));
				for (int m = 0; m < nmember; m++)
					have |= !strcmp(member[m], port);
				same &= have;
			}
			for (CFIndex i = 0; same && i < CFArrayGetCount(before); i++)
				cs(CFArrayGetValueAtIndex(before, i), member[i], IFNAMSIZ);
		}
		if (added) {
			say("%s: %d Thunderbolt port(s) back in the stored member list", bridge, added);
			if (stored_set_members(prefs, bridge, member, nmember)) {
				complain("the member list of %s could not be written: %s. Nothing was changed.", bridge,
					 SCErrorString(SCError()));
				return session_drop(prefs, 1);
			}
		}
	}
	if (g_dry) {
		say("dry run: nothing was written.");
		return session_drop(prefs, 0);
	}
	if (removed || added) {
		if (session_commit(prefs))
			return 1;
	} else {
		say("the preferences hold nothing of `free` any more: nothing to store");
		if (!g_prefs_file)
			SCPreferencesUnlock(prefs);
	}

	/* the live bridge: the system takes the stored members back when it applies the list, or not (the head
	 * of this file says why); this sees to it, and checks it */
	if (!g_prefs_file && nmember > 0)
		out = live_join(bridge, member, nmember);

	/* is it as it was? */
	state_path(buf, sizeof(buf), "preferences.before.plist");
	was = plist_load(buf);
	now = plist_load(prefs_file());
	if (!was || !now || !is_dict(was) || !is_dict(now))
		complain("the copy made before `free` could not be compared with the preferences");
	else if (CFEqual(was, now))
		say("the network preferences are identical to the copy made before `free`");
	else {
		say("the network preferences differ from the copy made before `free` in (changes made since, or below):");
		differ(was, now, "", 2);
		differ(now, was, "", -1);
	}
	if (partial) {
		complain("not everything could be put back (lines above); the record and the copy are kept in %s",
			 g_state_dir);
		return 1;
	}
	unlink(buf);
	state_path(buf, sizeof(buf), "record.plist");
	unlink(buf);
	rmdir(g_state_dir);
	say("restored; the record is removed.");
	if (g_prefs_file)
		return 0;
	live_print();
	if (out) {
		complain("the network preferences are restored, but the live bridge lacks %d port(s) (lines above). The "
			 "system adds them at the next restart; `sudo %s restore` tries again now.", out, ME);
		return 1;
	}
	return 0;
}

/* ---- private -------------------------------------------------------------------------------- */

static int do_private(int on)
{
	struct rb_ifbreq req;
	struct ifdrv drv;
	int sock, n = 0, failed = 0;

	if (live_read())
		return 1;
	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0)
		return 1;
	for (int i = 0; i < g_live.nport; i++) {
		const struct rdmany_bridge_port *p = &g_live.port[i];

		if (!p->bridge[0] || p->is_private == (on != 0))
			continue;
		memset(&req, 0, sizeof(req));
		memset(&drv, 0, sizeof(drv));
		snprintf(req.ifbr_ifsname, sizeof(req.ifbr_ifsname), "%s", p->name);
		snprintf(drv.ifd_name, sizeof(drv.ifd_name), "%s", p->bridge);
		drv.ifd_len = sizeof(req);
		drv.ifd_data = &req;
		drv.ifd_cmd = RB_BRDGGIFFLGS;
		if (g_dry) {
			say("would %s %s in %s", on ? "mark private" : "clear the private flag of", p->name, p->bridge);
			n++;
			continue;
		}
		if (ioctl(sock, SIOCGDRVSPEC, &drv)) {
			complain("%s in %s: its flags could not be read: %s", p->name, p->bridge, strerror(errno));
			failed = 1;
			continue;
		}
		if (on)
			req.ifbr_ifsflags |= RB_IFBIF_PRIVATE;
		else
			req.ifbr_ifsflags &= ~(uint32_t)RB_IFBIF_PRIVATE;
		drv.ifd_cmd = RB_BRDGSIFFLGS;
		if (ioctl(sock, SIOCSDRVSPEC, &drv)) {
			complain("%s in %s: %s%s", p->name, p->bridge, strerror(errno),
				 errno == EPERM ? " (run it with sudo)" : "");
			failed = 1;
			continue;
		}
		say("%s in %s: %s", p->name, p->bridge, on ? "private (it forwards to no other private port)" :
		    "no longer private");
		n++;
	}
	close(sock);
	if (!n && !failed)
		say("no Thunderbolt port of a bridge to %s: nothing to do", on ? "mark private" : "clear");
	else if (on && !g_dry && !failed)
		say("this lasts until a restart, or until the system adds the port to the bridge again.");
	return failed;
}

/* ---- private keep: the launchd job (see the head of this file) ------------------------------ */

#ifdef RDMANY_TB_BRIDGE_KEEP

extern char **environ;

static int run(const char *const argv[])
{
	pid_t pid;
	int st = 0;

	if (posix_spawn(&pid, argv[0], NULL, NULL, (char *const *)argv, environ))
		return -1;
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static const char job_plist[] =
	"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	"<plist version=\"1.0\">\n"
	"<dict>\n"
	"\t<key>Label</key>\n\t<string>" JOB_LABEL "</string>\n"
	"\t<key>ProgramArguments</key>\n"
	"\t<array>\n\t\t<string>" JOB_BIN "</string>\n\t\t<string>private</string>\n\t</array>\n"
	"\t<key>RunAtLoad</key>\n\t<true/>\n"
	"\t<key>StartInterval</key>\n\t<integer>" "10" "</integer>\n"
	"\t<key>ProcessType</key>\n\t<string>Background</string>\n"
	"\t<key>StandardOutPath</key>\n\t<string>/dev/null</string>\n"
	"\t<key>StandardErrorPath</key>\n\t<string>/dev/null</string>\n"
	"</dict>\n"
	"</plist>\n";

_Static_assert(JOB_INTERVAL == 10, "the job's property list above spells the interval out");

static int job_install(void)
{
	const char *const out[] = { "/bin/launchctl", "bootout", "system/" JOB_LABEL, NULL };
	const char *const in[] = { "/bin/launchctl", "bootstrap", "system", JOB_PLIST, NULL };
	char self[2048], real[2048];
	uint32_t size = sizeof(self);
	struct stat sb;
	uint8_t *buf;
	int fd, ok = -1;

	if (g_dry) {
		say("would copy this program to %s, write %s:", JOB_BIN, JOB_PLIST);
		fputs(job_plist, stdout);
		say("and run: launchctl bootstrap system %s", JOB_PLIST);
		return 0;
	}
	if (_NSGetExecutablePath(self, &size) || !realpath(self, real)) {
		complain("this program's own path could not be found: the job is not installed");
		return -1;
	}
	fd = open(real, O_RDONLY);
	if (fd >= 0 && !fstat(fd, &sb) && sb.st_size > 0 && (buf = malloc((size_t)sb.st_size))) {
		if (read(fd, buf, (size_t)sb.st_size) == sb.st_size && !mkdirs(JOB_DIR))
			ok = strcmp(real, JOB_BIN) ? file_put(JOB_BIN, buf, (size_t)sb.st_size) : 0;
		free(buf);
	}
	if (fd >= 0)
		close(fd);
	if (ok || chown(JOB_DIR, 0, 0) || chmod(JOB_DIR, 0755) || chown(JOB_BIN, 0, 0) || chmod(JOB_BIN, 0755) ||
	    file_put(JOB_PLIST, job_plist, sizeof(job_plist) - 1) || chown(JOB_PLIST, 0, 0) || chmod(JOB_PLIST, 0644)) {
		complain("the job could not be installed (%s): nothing is kept across restarts", strerror(errno));
		return -1;
	}
	run(out);	/* an earlier one, if any: its status does not matter */
	if (run(in)) {
		complain("launchctl did not take the job; it will load at the next restart (%s)", JOB_PLIST);
		return -1;
	}
	say("kept across restarts: the job %s runs `%s private` at load and every %d s", JOB_LABEL, JOB_BIN,
	    JOB_INTERVAL);
	say("to remove it: sudo %s private off", ME);
	return 0;
}

static int job_remove(void)
{
	const char *const out[] = { "/bin/launchctl", "bootout", "system/" JOB_LABEL, NULL };
	struct stat sb;

	if (stat(JOB_PLIST, &sb) && stat(JOB_BIN, &sb))
		return 0;
	if (g_dry) {
		say("would run: launchctl bootout system/%s; and remove %s and %s", JOB_LABEL, JOB_PLIST, JOB_DIR);
		return 0;
	}
	run(out);
	unlink(JOB_PLIST);
	unlink(JOB_BIN);
	rmdir(JOB_DIR);
	if (!stat(JOB_PLIST, &sb) || !stat(JOB_BIN, &sb)) {
		complain("the job's files could not be removed (%s, %s)", JOB_PLIST, JOB_BIN);
		return -1;
	}
	say("the job %s is removed", JOB_LABEL);
	return 0;
}

#endif /* RDMANY_TB_BRIDGE_KEEP */

/* ---- status --------------------------------------------------------------------------------- */

static int do_status(void)
{
	SCPreferencesRef prefs;
	struct rdmany_bridge_report r;
	struct stored st;
	char text[RDMANY_BRIDGE_MAX_PORTS * 96], line[RDMANY_BRIDGE_LINE_MAX], buf[256];
	CFArrayRef sets;
	CFMutableDictionaryRef rec;
	SCNetworkSetRef cur;
	int err = rdmany_bridge_read(&g_live, 1), nset, known;

	if (err) {
		complain("the I/O registry or the interfaces could not be read: %s", strerror(err));
		return 1;
	}
	say("live (the kernel's bridges and this Mac's Thunderbolt ports):");
	rdmany_bridge_text(&g_live, text, sizeof(text));
	for (char *l = strtok(text, "\n"); l; l = strtok(NULL, "\n"))
		say("  %s", l);
	rdmany_bridge_judge(&g_live, &r);
	if (rdmany_bridge_line(&r, line, sizeof(line)) > 0)
		say("  %s", line);
	else
		say("  no bridge joins two active Thunderbolt ports that are not private: no loop can pass through "
		    "this Mac's bridge");

	prefs = session_open(0);
	if (!prefs)
		return 1;
	say("stored (the system's network preferences%s%s):", g_prefs_file ? ", the copy " : "",
	    g_prefs_file ? g_prefs_file : "");
	known = !stored_read(prefs, &st);
	if (!st.bridge[0])
		say("  no automatic Thunderbolt bridge is defined");
	else {
		size_t at = 0;

		buf[0] = '\0';
		for (int m = 0; m < st.nmember && at < sizeof(buf); m++)
			at += (size_t)snprintf(buf + at, sizeof(buf) - at, "%s%s", m ? " " : "", st.member[m]);
		say("  the automatic bridge %s: %d member(s)%s%s", st.bridge, st.nmember, st.nmember ? ": " : "", buf);
		if (!g_prefs_file) {	/* a stored member that the live bridge lacks */
			char lack[MAX_MEMBERS][IFNAMSIZ];
			int n = live_missing(&st, &g_live, lack);

			for (int m = 0; m < n; m++)
				say("  %s is a stored member of %s and NOT in the live bridge: the system adds it at the next "
				    "restart; `sudo %s restore` asks the kernel now", lack[m], st.bridge, ME);
		}
	}
	sets = SCNetworkSetCopyAll(prefs);
	cur = SCNetworkSetCopyCurrent(prefs);
	nset = sets ? (int)CFArrayGetCount(sets) : 0;
	for (int s = 0; s < nset; s++) {
		SCNetworkSetRef set = (SCNetworkSetRef)CFArrayGetValueAtIndex(sets, s);
		CFArrayRef services = SCNetworkSetCopyServices(set);

		say("  location \"%s\"%s:", cs(SCNetworkSetGetName(set), buf, sizeof(buf)),
		    cur && CFEqual(cur, set) ? " (the current one)" : "");
		for (int p = 0; p < g_live.nport; p++) {
			SCNetworkServiceRef svc = set_service_on(services, g_live.port[p].name);

			if (svc)
				say("    %s: the service \"%s\"", g_live.port[p].name,
				    cs(SCNetworkServiceGetName(svc), buf, sizeof(buf)));
			else
				say("    %s: no service", g_live.port[p].name);
		}
		if (services)
			CFRelease(services);
	}
	rec = record_load();
	if (rec)
		say("record: `free` ran here on %s (stage %s); `sudo %s restore` puts it back",
		    cs(CFDictionaryGetValue(rec, CFSTR("Made")), buf, sizeof(buf)),
		    cs(CFDictionaryGetValue(rec, CFSTR("Stage")), line, sizeof(line)), ME);
	else
		say("record: none (`free` has not run here, or was restored)");
	if (!known)
		say("`free` would refuse this Mac (lines above).");
	else if (st.ntb)
		say("`sudo %s free` would take %d port(s) out of %s and give each port without a service one; "
		    "`%s free -n` shows it without changing anything.", ME, st.ntb, st.bridge, ME);
	return 0;
}

static int usage(void)
{
	fprintf(stderr,
		"usage: " ME " status\n"
		"       sudo " ME " free [-n] [--all-locations]\n"
		"       sudo " ME " restore [-n]\n"
#ifdef RDMANY_TB_BRIDGE_KEEP
		"       sudo " ME " private [keep|off] [-n]\n"
#else
		"       sudo " ME " private [off] [-n]\n"
#endif
		"  status   what is there, and what `free` would do; changes nothing\n"
		"  free     stored in the network preferences: the Thunderbolt ports out of macOS's automatic bridge, a network service each\n"
		"  restore  put back exactly what `free` changed\n"
		"  private  until a restart: keep the bridge, stop it forwarding between Thunderbolt ports (off: clear it)\n"
#ifdef RDMANY_TB_BRIDGE_KEEP
		"           (keep: across restarts, by a root launchd job, which off also removes)\n"
#endif
		"  -n       do everything but the commit, and say what would change (any user)\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char *cmd = NULL, *arg = NULL;

	setvbuf(stdout, NULL, _IOLBF, 0);	/* its lines and its complaints stay in order through a pipe */
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-n"))
			g_dry = 1;
		else if (!strcmp(argv[i], "--all-locations"))
			g_all_locations = 1;
		else if (!strcmp(argv[i], "--prefs") && i + 1 < argc)
			g_prefs_file = argv[++i];
		else if (!strcmp(argv[i], "--state-dir") && i + 1 < argc)
			g_state_dir = argv[++i];
		else if (argv[i][0] == '-')
			return usage();
		else if (!cmd)
			cmd = argv[i];
		else if (!arg)
			arg = argv[i];
		else
			return usage();
	}
	if (!cmd)
		return usage();
	if (g_prefs_file && !strcmp(g_state_dir, STATE_DIR)) {
		complain("--prefs is for tests on a copy: give --state-dir too, so that the record of a test never "
			 "stands for the system's");
		return 2;
	}
	if (!strcmp(cmd, "status") && !arg)
		return do_status();
	if (!strcmp(cmd, "free") && !arg)
		return do_free();
	if (!strcmp(cmd, "restore") && !arg)
		return do_restore();
#ifdef RDMANY_TB_BRIDGE_KEEP
	if (!strcmp(cmd, "private") && arg && !strcmp(arg, "keep")) {
		if (!g_dry && geteuid() != 0) {
			complain("private keep installs a root job: run it with sudo (or with -n to see what it would do)");
			return 1;
		}
		return do_private(1) | (job_install() != 0);
	}
#endif
	if (!strcmp(cmd, "private") && (!arg || !strcmp(arg, "off"))) {
		int status;

		if (!g_dry && geteuid() != 0) {
			complain("private changes a bridge member's flag: run it with sudo (or with -n to see what it "
				 "would do)");
			return 1;
		}
		status = do_private(arg == NULL);
#ifdef RDMANY_TB_BRIDGE_KEEP
		if (arg)
			status |= job_remove() != 0;
#endif
		return status;
	}
	return usage();
}
