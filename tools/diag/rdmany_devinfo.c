// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_devinfo - everything about the devices of the provider `rdmany` in one place: the device as verbs
 * sees it, its cable, its lanes, the versions, and what of the environment a newcomer trips over, each
 * problem with its remedy in one line.
 *
 *   rdmany_devinfo [-v] [-n] [--json | -q] [[-d] <device> ...]
 *
 * Read-only and harmless: it never claims a lane, never makes a protection domain, a region or a queue pair,
 * never sends a frame and writes nothing. It opens each device's verbs context for a few milliseconds (query
 * device, port and GIDs, and on Linux the module's answer to the context, which describes the cable position)
 * and closes it; -n opens none. No privilege is needed: a fact this user may not read is shown as "needs root".
 *
 * Where the facts come from. Linux: the device's sysfs attributes (rdmany_tb's position, lanes, stall,
 * peer_keeps_rx, dma, the policies), /sys/module/rdmany_tb, the uverbs device's abi_version, the Thunderbolt
 * bus (the XDomain whose unique_id is the peer's domain) and the PCI function above the device, the limits of
 * this process, and the files the system's libibverbs reads to find its providers. macOS: the port's libibverbs
 * (with the provider in it) and the kernel extension's lane services in the I/O registry, as `rtbm_tool list`
 * reads them, without opening a user client.
 *
 * Exit status: the highest class found (0 healthy, 1 environment, 2 no peer, 3 controller, 4 incompatible or no
 * access, 5 absent; 64 usage), --help says what each means.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <config.h>		/* the rdma-core build tree's: PACKAGE_VERSION, IBVERBS_PABI_VERSION (Linux) */
#include <infiniband/verbs.h>

#include "rdmany/glue.h"	/* RDMANY_RELEASE_VERSION */
#include "rdmany/transport.h"	/* RDMANY_HDR_VERSION_VALUE */
#include "rdmany_sys.h"		/* RDMANY_SYS_ABI_MIN, RDMANY_SYS_ABI_MAX */
#ifdef __linux__
#include "rdmany_priv.h"	/* rdmany_position(): the module's answer to the context */
#endif
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include "rdmany_tb-macos-abi.h"
#endif

#define TOOL "rdmany_devinfo"
#ifdef __linux__
#define IF_LINUX_CTX(x) (x)
#else
#define IF_LINUX_CTX(x) 0
#endif
/* the Debian-style library directory of this machine (the others are looked at too) */
#if defined(__x86_64__)
#define MULTIARCH_GUESS "x86_64-linux-gnu"
#elif defined(__aarch64__)
#define MULTIARCH_GUESS "aarch64-linux-gnu"
#elif defined(__powerpc64__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define MULTIARCH_GUESS "powerpc64le-linux-gnu"
#elif defined(__riscv) && __riscv_xlen == 64
#define MULTIARCH_GUESS "riscv64-linux-gnu"
#else
#define MULTIARCH_GUESS "."
#endif
#define MAX_DEVS 32
#define MAX_LANES 16
#define MAX_PROBS 8
#define MAX_WARN 16
/* a locked-memory limit below this is reported: registrations of real programs (MPI, UCX, JACCL, llama.cpp's
 * receives) pass it quickly */
#define MEMLOCK_LOW (1ull << 30)

/* Classes, by severity: the exit status is the highest one found. */
enum {
	C_OK = 0,
	C_ENV = 1,		/* the environment: programs may trip, the devices are fine */
	C_NOPEER = 2,		/* a cable with nobody at its other end */
	C_CTRL = 3,		/* the controller as the module judges it: suspect, stuck, a stalled lane, a reset mark */
	C_INCOMPAT = 4,		/* the provider and the module (or extension) do not work together; a node not open to us */
	C_ABSENT = 5,		/* no module, no device, or a named device that does not exist */
	C_USAGE = 64,
};

static const char *class_name(int c)
{
	switch (c) {
	case C_OK: return "healthy";
	case C_ENV: return "environment";
	case C_NOPEER: return "no-peer";
	case C_CTRL: return "controller";
	case C_INCOMPAT: return "incompatible";
	case C_ABSENT: return "absent";
	default: return "usage";
	}
}

/* ---- the facts ------------------------------------------------------------------------------- */

struct prob {			/* a problem of a device, or a warning of the environment */
	int cls;
	char code[24];
	char text[320];
	char fix[600];
};

struct lane_view {
	unsigned int id, hop_out, hop_in, tx_ring, rx_ring, size;
	char state[16];		/* the module's word: quiet, heard, parked, ... */
	int peer_lost;		/* "(peer lost)" after the state */
	unsigned int tx_pending, orphans;
	unsigned long long sunk;
	int owner_pid;		/* -1: no owner */
	char owner[64];
	int level;		/* the owner's trust level */
	int lost;		/* " lost": the lane's peer went */
	char lost_more[96];	/* what follows " lost": peer_gone_ms, revive off, teardown_in_ms ... */
	/* the stall attribute's line for this lane */
	int have_stall;
	char tx_state[12];	/* ok, waiting, stalled */
	unsigned long long state_ms, last_stall_ms, tx_posted, rx_posted;
	unsigned int stall_pending, stalls, e2e;
	int peer_keeps_rx;	/* -1: not said */
};

struct dev_view {
	char name[64];
	int cls;
	char word[16];
	struct prob prob[MAX_PROBS];
	int nprob;

	/* sysfs (Linux) or the port's attribute reader (macOS) */
	char node_guid[24], sys_guid[24], fw_ver[32];
	char port_state[24], phys_state[24], link_layer[16];
	char gid_text[4][48];
	int ngid_sysfs;
	char position[512];
	char where[64];
	int have_pos;
	int present, present_known, keep_paths, send_first, drop_pending, revive;
	unsigned long long lost_dropped;
	char local_uuid[40], peer_uuid[40], ctl_state[16];
	int soft, sim;
	char soft_cable[16];
	int trust_max, restart_tx, keep_one, lanes_max;
	int ar_level, ar_mark;
	char ar_state[24];
	long long ar_since_ms;	/* -1: never reset */
	int have_ar;
	int have_dma;
	unsigned int dma_lanes, dma_high_lanes;
	int dma_high_mrs;
	struct lane_view lane[MAX_LANES];
	int nlanes;
	char lanes_err[32];	/* a reading that failed: "needs root" ... */

	/* the uverbs device */
	char uverbs[24], node_path[1024];
	int abi;		/* the module's interface for this device; -1 unknown */
	int node_ok;		/* this user may open the node; -1 unknown */
	char node_mode[64];

	/* the controller and the Thunderbolt bus */
	char pci[24];
	unsigned int pci_vendor, pci_device;
	char power[24], power_control[16];
	int tb_generation;	/* of the host router (unique_id = local domain); 0 unknown */
	int have_xd;
	char peer_name[96], peer_vendor_name[64];
	unsigned int peer_vendor, peer_device;
	char tx_speed[24], rx_speed[24];
	int tx_lanes, rx_lanes;

	/* the verbs view */
	int opened, open_err, query_err;
	struct ibv_device_attr_ex attr;
	struct ibv_port_attr port;
	union ibv_gid gid[4];
	int gid_ok[4], ngid;
#ifdef __linux__
	int have_ctx_pos;
	struct rdmany_tb_alloc_ucontext_resp ctx_pos;
#endif
#ifdef __APPLE__
	int have_ext;
	long long ext_abi, ext_state[2], ext_pending[2], ext_trust, ext_router, ext_reg_mb, ext_untested;
	int ext_channels;
	char ext_version[32];
#endif
};

static struct {
	int verbose, json, quiet, no_open;
	const char *names[MAX_DEVS];
	int nnames;
} opt;

static struct dev_view devs[MAX_DEVS];
static int ndevs;
static struct prob warn[MAX_WARN];
static int nwarn;

static struct {
	int loaded;		/* Linux: /sys/module/rdmany_tb; macOS: a lane service in the registry */
	char version[32], srcversion[40];
	int abi;		/* -1 unknown, -2 the devices differ */
	int uverbs;		/* Linux: the kernel's RDMA core is there (/sys/class/infiniband_verbs) */
	char params[256];	/* Linux: the module's parameters that shape the devices (tb, soft) */
	/* the system's own libibverbs (Linux), for the stock programs */
	int sys_lib;
	char sys_lib_dir[PATH_MAX], sys_lib_version[32], sys_prov_dir[PATH_MAX + 16], sys_conf_dir[64];
	int sys_gen;		/* the provider generation of the system's providers directory; 0 unknown */
	char sys_load[64];	/* how the system's libibverbs finds the provider: installed, RDMAV_DRIVERS, none */
	char sys_plugin[PATH_MAX + 32];
	/* the process's limits */
	int memlock_known, cap_ipc_lock;
	rlim_t memlock_cur, memlock_max;
} env;

static void addprob(struct prob *p, int *n, int max, int cls, const char *code, const char *fix, const char *fmt, ...)
	__attribute__((format(printf, 7, 8)));

static void addprob(struct prob *p, int *n, int max, int cls, const char *code, const char *fix, const char *fmt, ...)
{
	va_list ap;

	if (*n >= max)
		return;
	p += (*n)++;
	p->cls = cls;
	snprintf(p->code, sizeof(p->code), "%s", code);
	snprintf(p->fix, sizeof(p->fix), "%s", fix ? fix : "");
	va_start(ap, fmt);
	vsnprintf(p->text, sizeof(p->text), fmt, ap);
	va_end(ap);
}

#define DEVPROB(d, cls, code, fix, ...) addprob((d)->prob, &(d)->nprob, MAX_PROBS, cls, code, fix, __VA_ARGS__)
#define WARN(cls, code, fix, ...) addprob(warn, &nwarn, MAX_WARN, cls, code, fix, __VA_ARGS__)

/* ---- small helpers ------------------------------------------------------------------------- */

/* A bounded copy: as much of `src` as fits, always terminated. */
static void scopy(char *dst, size_t n, const char *src)
{
	size_t l = strlen(src);

	if (!n)
		return;
	if (l >= n)
		l = n - 1;
	memcpy(dst, src, l);
	dst[l] = 0;
}

#ifdef __linux__
/* "<a>/<b>" into `out`: 0, or -ENAMETOOLONG. */
static int sjoin(char *out, size_t n, const char *a, const char *b)
{
	size_t la = strlen(a), lb = strlen(b);

	if (la + 1 + lb >= n)
		return -ENAMETOOLONG;
	memcpy(out, a, la);
	out[la] = '/';
	memcpy(out + la + 1, b, lb + 1);
	return 0;
}
#endif

/* The words of a line that holds "key value" pairs: the value after `key`, or NULL. */
static const char *kv(const char *line, const char *key, char *out, size_t n)
{
	size_t kl = strlen(key);
	const char *p = line;

	while ((p = strstr(p, key))) {
		if ((p == line || p[-1] == ' ') && p[kl] == ' ') {
			const char *v = p + kl + 1;
			size_t len = strcspn(v, " \n");

			if (len >= n)
				len = n - 1;
			memcpy(out, v, len);
			out[len] = 0;
			return out;
		}
		p += kl;
	}
	return NULL;
}

#ifdef __linux__
static int kv_int(const char *line, const char *key, int dflt)
{
	char b[32];

	return kv(line, key, b, sizeof(b)) ? (int)strtol(b, NULL, 0) : dflt;
}

static unsigned long long kv_ull(const char *line, const char *key, unsigned long long dflt)
{
	char b[32];

	return kv(line, key, b, sizeof(b)) ? strtoull(b, NULL, 0) : dflt;
}
#endif

/* Text a terminal shows as it is: control characters become '?'. */
static const char *clean(const char *s, char *out, size_t n)
{
	size_t i;

	for (i = 0; s[i] && i + 1 < n; i++)
		out[i] = (unsigned char)s[i] < 0x20 || s[i] == 0x7f ? '?' : s[i];
	out[i] = 0;
	return out;
}

static void size_words(unsigned long long v, char *buf, size_t n)
{
	if (v == (unsigned long long)RLIM_INFINITY)
		snprintf(buf, n, "unlimited");
	else if (v >= (1ull << 30) && !(v & ((1ull << 30) - 1)))
		snprintf(buf, n, "%llu GiB", v >> 30);
	else if (v >= (1ull << 20) && !(v & ((1ull << 20) - 1)))
		snprintf(buf, n, "%llu MiB", v >> 20);
	else if (v >= 1024)
		snprintf(buf, n, "%llu KiB", v >> 10);
	else
		snprintf(buf, n, "%llu bytes", v);
}

static int mtu_bytes(enum ibv_mtu m)
{
	return m >= IBV_MTU_256 && m <= IBV_MTU_4096 ? 128 << m : 0;
}

static const char *port_state_name(enum ibv_port_state s)
{
	switch (s) {
	case IBV_PORT_NOP: return "NOP";
	case IBV_PORT_DOWN: return "DOWN";
	case IBV_PORT_INIT: return "INIT";
	case IBV_PORT_ARMED: return "ARMED";
	case IBV_PORT_ACTIVE: return "ACTIVE";
	case IBV_PORT_ACTIVE_DEFER: return "ACTIVE_DEFER";
	default: return "unknown";
	}
}

static const char *phys_state_name(uint8_t s)
{
	switch (s) {
	case 1: return "Sleep";
	case 2: return "Polling";
	case 3: return "Disabled";
	case 4: return "PortConfigurationTraining";
	case 5: return "LinkUp";
	case 6: return "LinkErrorRecovery";
	case 7: return "PhyTest";
	default: return "unknown";
	}
}

static const char *link_layer_name(uint8_t l)
{
	switch (l) {
	case IBV_LINK_LAYER_INFINIBAND: return "InfiniBand";
	case IBV_LINK_LAYER_ETHERNET: return "Ethernet";
	default: return "unspecified";
	}
}

static const char *atomic_name(enum ibv_atomic_cap a)
{
	switch (a) {
	case IBV_ATOMIC_HCA: return "hca";
	case IBV_ATOMIC_GLOB: return "glob";
	default: return "none";
	}
}

/* An IPv4-mapped GID outside 169.254/16 is an address root designated (on Linux the module writes the synthetic
 * one in 169.254/16 before any). */
static int gid_designated(const uint8_t g[16], char *out, size_t n)
{
	static const uint8_t pre[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };

	if (memcmp(g, pre, 12) || (g[12] == 169 && g[13] == 254) || !(g[12] | g[13] | g[14] | g[15]))
		return 0;
	snprintf(out, n, "%u.%u.%u.%u", g[12], g[13], g[14], g[15]);
	return 1;
}

static int gid_zero(const uint8_t g[16])
{
	for (int i = 0; i < 16; i++)
		if (g[i])
			return 0;
	return 1;
}

#ifdef __linux__
/* "fe80:0000:...:5a82" (sysfs) into 16 bytes. */
static int gid_parse(const char *s, uint8_t g[16])
{
	unsigned int w[8];

	if (sscanf(s, "%x:%x:%x:%x:%x:%x:%x:%x", &w[0], &w[1], &w[2], &w[3], &w[4], &w[5], &w[6], &w[7]) != 8)
		return -1;
	for (int i = 0; i < 8; i++) {
		g[2 * i] = (uint8_t)(w[i] >> 8);
		g[2 * i + 1] = (uint8_t)w[i];
	}
	return 0;
}
#endif

static void gid_print(const uint8_t g[16], char *out, size_t n)
{
	if (!inet_ntop(AF_INET6, g, out, (socklen_t)n))
		snprintf(out, n, "?");
}

#ifdef __linux__
static void uuid_text(const uint8_t u[16], char *out, size_t n)
{
	snprintf(out, n, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2], u[3],
		 u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}
#endif

/* ---- Linux: sysfs ---------------------------------------------------------------------------- */

#ifdef __linux__
/*
 * The system's directories this tool reads. RDMANY_TEST_DEVINFO_ROOT=<dir> (the tool's tests only, undocumented for
 * users) reads them under <dir> instead, a tree made to stand for a system in a degraded state: it only changes where
 * the tool reads, and with it nothing is opened (the tests pass -n).
 */
static char g_root[PATH_MAX / 4];
static char SYS_IB[PATH_MAX], SYS_UVERBS[PATH_MAX], SYS_TB[PATH_MAX], SYS_MOD[PATH_MAX], DEV_IB[PATH_MAX];

static void linux_roots(void)
{
	const char *r = getenv("RDMANY_TEST_DEVINFO_ROOT");

	if (r && *r)
		scopy(g_root, sizeof(g_root), r);
	snprintf(SYS_IB, sizeof(SYS_IB), "%s/sys/class/infiniband", g_root);
	snprintf(SYS_UVERBS, sizeof(SYS_UVERBS), "%s/sys/class/infiniband_verbs", g_root);
	snprintf(SYS_TB, sizeof(SYS_TB), "%s/sys/bus/thunderbolt/devices", g_root);
	snprintf(SYS_MOD, sizeof(SYS_MOD), "%s/sys/module/rdmany_tb", g_root);
	snprintf(DEV_IB, sizeof(DEV_IB), "%s/dev/infiniband", g_root);
}

/* An absolute path of the system, under the test root if there is one. */
static const char *rooted(const char *abs, char *out, size_t n)
{
	snprintf(out, n, "%s%.*s", g_root, (int)(n > 1024 ? 1024 : n), abs);
	return out;
}

/* A file's text without its last newline: its length, or a negative errno. */
static int readf(const char *path, char *buf, size_t n)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t len, got = 0;

	if (fd < 0)
		return -errno;
	while ((size_t)got + 1 < n && (len = read(fd, buf + got, n - 1 - (size_t)got)) > 0)
		got += len;
	if (got == 0 && len < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	close(fd);
	buf[got] = 0;
	while (got > 0 && buf[got - 1] == '\n')
		buf[--got] = 0;
	return (int)got;
}

static int readat(const char *dir, const char *file, char *buf, size_t n)
{
	char path[PATH_MAX];

	if (sjoin(path, sizeof(path), dir, file))
		return -ENAMETOOLONG;
	return readf(path, buf, n);
}

/* An attribute of a device; `buf` says why when it could not be read ("needs root", "absent"). */
static int attr(const struct dev_view *d, const char *file, char *buf, size_t n)
{
	char dir[PATH_MAX];
	int r;

	if (sjoin(dir, sizeof(dir), SYS_IB, d->name))
		return -ENAMETOOLONG;
	r = readat(dir, file, buf, n);
	if (r == -EACCES || r == -EPERM)
		snprintf(buf, n, "needs root");
	else if (r < 0)
		snprintf(buf, n, "absent");
	return r;
}

/* Our devices: those whose parent carries the modalias "rdmany:..." (as the provider matches them). */
static int linux_list(void)
{
	DIR *dir = opendir(SYS_IB);
	struct dirent *e;
	int n = 0;

	if (!dir)
		return 0;
	while ((e = readdir(dir))) {
		char path[PATH_MAX], ma[64];

		if (e->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%.2048s/%.255s/device/modalias", SYS_IB, e->d_name);
		if (readf(path, ma, sizeof(ma)) < 0 || strncmp(ma, "rdmany:", 7))
			continue;
		if (n < MAX_DEVS) {
			memset(&devs[n], 0, sizeof(devs[n]));
			scopy(devs[n].name, sizeof(devs[n].name), e->d_name);
			n++;
		}
	}
	closedir(dir);
	/* the order of their names, as ibv_devices lists them on most systems */
	for (int i = 1; i < n; i++)
		for (int j = i; j > 0 && strcmp(devs[j - 1].name, devs[j].name) > 0; j--) {
			struct dev_view t = devs[j];
			devs[j] = devs[j - 1];
			devs[j - 1] = t;
		}
	return n;
}

static void parse_lanes(struct dev_view *d, const char *text)
{
	const char *line = text;

	while (line && *line && d->nlanes < MAX_LANES) {
		const char *end = strchr(line, '\n');
		char l[512], *o;
		size_t len = end ? (size_t)(end - line) : strlen(line);
		struct lane_view *v = &d->lane[d->nlanes];

		if (len >= sizeof(l))
			len = sizeof(l) - 1;
		memcpy(l, line, len);
		l[len] = 0;
		line = end ? end + 1 : NULL;
		memset(v, 0, sizeof(*v));
		v->owner_pid = -1;
		v->peer_keeps_rx = -1;
		if (sscanf(l, "lane %u hops %u/%u rings %u/%u size %u state %15s", &v->id, &v->hop_out, &v->hop_in,
			   &v->tx_ring, &v->rx_ring, &v->size, v->state) != 7)
			continue;
		v->peer_lost = strstr(l, "(peer lost)") != NULL;
		v->tx_pending = (unsigned int)kv_ull(l, "tx_pending", 0);
		v->sunk = kv_ull(l, "sunk", 0);
		v->orphans = (unsigned int)kv_ull(l, "orphans", 0);
		/* "owner <comm>[<pid>] level <n>" or "owner none"; a command's name may hold spaces and brackets */
		if ((o = strstr(l, " owner "))) {
			char *lv = strstr(o, "] level ");
			o += 7;
			if (lv) {
				char *br = lv;
				while (br > o && *br != '[')
					br--;
				if (*br == '[') {
					size_t cl = (size_t)(br - o);
					if (cl >= sizeof(v->owner))
						cl = sizeof(v->owner) - 1;
					memcpy(v->owner, o, cl);
					v->owner[cl] = 0;
					v->owner_pid = atoi(br + 1);
					v->level = atoi(lv + 8);
				}
			}
		}
		/* the word " lost" (not the state's "(peer lost)") and what follows it, after the owner */
		for (char *ls = strstr(l, " lost"); ls; ls = strstr(ls + 5, " lost"))
			if (ls[5] == 0 || ls[5] == ' ') {
				v->lost = 1;
				scopy(v->lost_more, sizeof(v->lost_more), ls[5] ? ls + 6 : "");
				break;
			}
		d->nlanes++;
	}
}

static void parse_stall(struct dev_view *d, const char *text)
{
	const char *line = text;

	while (line && *line) {
		const char *end = strchr(line, '\n');
		char l[256];
		size_t len = end ? (size_t)(end - line) : strlen(line);
		unsigned int id;

		if (len >= sizeof(l))
			len = sizeof(l) - 1;
		memcpy(l, line, len);
		l[len] = 0;
		line = end ? end + 1 : NULL;
		if (sscanf(l, "lane %u", &id) != 1)
			continue;
		for (int i = 0; i < d->nlanes; i++) {
			struct lane_view *v = &d->lane[i];
			if (v->id != id)
				continue;
			v->have_stall = 1;
			kv(l, "state", v->tx_state, sizeof(v->tx_state));
			v->state_ms = kv_ull(l, "state_ms", 0);
			v->stall_pending = (unsigned int)kv_ull(l, "pending", 0);
			v->stalls = (unsigned int)kv_ull(l, "stalls", 0);
			v->last_stall_ms = kv_ull(l, "last_stall_ms", 0);
			v->e2e = (unsigned int)kv_ull(l, "e2e", 0);
			v->tx_posted = kv_ull(l, "tx_posted", 0);
			v->rx_posted = kv_ull(l, "rx_posted", 0);
		}
	}
}

static void parse_keeps(struct dev_view *d, const char *text)
{
	const char *line = text;

	while (line && *line) {
		unsigned int id;
		int k;

		if (sscanf(line, "lane %u peer_keeps_rx %d", &id, &k) == 2)
			for (int i = 0; i < d->nlanes; i++)
				if (d->lane[i].id == id)
					d->lane[i].peer_keeps_rx = k;
		line = strchr(line, '\n');
		if (line)
			line++;
	}
}

/* The uverbs device of an RDMA device: its node and the module's interface version. */
static void linux_uverbs(struct dev_view *d)
{
	DIR *dir = opendir(SYS_UVERBS);
	struct dirent *e;

	d->abi = -1;
	d->node_ok = -1;
	if (!dir)
		return;
	while ((e = readdir(dir))) {
		char p[PATH_MAX], b[64];
		struct stat st;

		if (strncmp(e->d_name, "uverbs", 6))
			continue;
		snprintf(p, sizeof(p), "%.2048s/%.255s/ibdev", SYS_UVERBS, e->d_name);
		if (readf(p, b, sizeof(b)) < 0 || strcmp(b, d->name))
			continue;
		scopy(d->uverbs, sizeof(d->uverbs), e->d_name);
		snprintf(p, sizeof(p), "%.2048s/%.255s/abi_version", SYS_UVERBS, e->d_name);
		if (readf(p, b, sizeof(b)) > 0)
			d->abi = atoi(b);
		snprintf(d->node_path, sizeof(d->node_path), "%.900s/%s", DEV_IB, d->uverbs);
		if (stat(d->node_path, &st)) {
			d->node_ok = 0;
			snprintf(d->node_mode, sizeof(d->node_mode), "missing");
		} else {
			d->node_ok = !access(d->node_path, R_OK | W_OK);
			snprintf(d->node_mode, sizeof(d->node_mode), "mode %04o, owner %u, group %u",
				 (unsigned int)(st.st_mode & 07777), (unsigned int)st.st_uid, (unsigned int)st.st_gid);
		}
		break;
	}
	closedir(dir);
}

/* The PCI function above the device (a real cable position), and its power state. */
static void linux_pci(struct dev_view *d)
{
	char p[PATH_MAX], real[PATH_MAX], sub[PATH_MAX], b[32];
	char *slash;
	ssize_t n;

	snprintf(p, sizeof(p), "%.2048s/%s/device", SYS_IB, d->name);
	if (!realpath(p, real) || !(slash = strrchr(real, '/')))
		return;
	*slash = 0;					/* the parent of our rdmany_tb.N device */
	if (sjoin(p, sizeof(p), real, "subsystem"))
		return;
	n = readlink(p, sub, sizeof(sub) - 1);
	if (n <= 0)
		return;
	sub[n] = 0;
	if (!strstr(sub, "/pci") || strcmp(strrchr(sub, '/'), "/pci"))
		return;
	snprintf(d->pci, sizeof(d->pci), "%s", strrchr(real, '/') + 1);
	if (readat(real, "vendor", b, sizeof(b)) > 0)
		d->pci_vendor = (unsigned int)strtoul(b, NULL, 16);
	if (readat(real, "device", b, sizeof(b)) > 0)
		d->pci_device = (unsigned int)strtoul(b, NULL, 16);
	readat(real, "power/runtime_status", d->power, sizeof(d->power));
	readat(real, "power/control", d->power_control, sizeof(d->power_control));
}

/* The Thunderbolt bus: the XDomain of the peer's domain (its name, speed and width) and our host router's
 * generation. */
static void linux_tb(struct dev_view *d)
{
	DIR *dir = opendir(SYS_TB);
	struct dirent *e;

	if (!dir)
		return;
	while ((e = readdir(dir))) {
		char p[PATH_MAX], u[64], b[64];

		if (e->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "%.2048s/%.255s", SYS_TB, e->d_name);
		if (readat(p, "unique_id", u, sizeof(u)) <= 0)
			continue;
		if (d->local_uuid[0] && !strcasecmp(u, d->local_uuid) && readat(p, "generation", b, sizeof(b)) > 0)
			d->tb_generation = atoi(b);
		if (!d->peer_uuid[0] || strcasecmp(u, d->peer_uuid))
			continue;
		if (readat(p, "device_name", d->peer_name, sizeof(d->peer_name)) < 0)
			d->peer_name[0] = 0;
		d->have_xd = 1;
		readat(p, "vendor_name", d->peer_vendor_name, sizeof(d->peer_vendor_name));
		if (readat(p, "vendor", b, sizeof(b)) > 0)
			d->peer_vendor = (unsigned int)strtoul(b, NULL, 0);
		if (readat(p, "device", b, sizeof(b)) > 0)
			d->peer_device = (unsigned int)strtoul(b, NULL, 0);
		readat(p, "tx_speed", d->tx_speed, sizeof(d->tx_speed));
		readat(p, "rx_speed", d->rx_speed, sizeof(d->rx_speed));
		if (readat(p, "tx_lanes", b, sizeof(b)) > 0)
			d->tx_lanes = atoi(b);
		if (readat(p, "rx_lanes", b, sizeof(b)) > 0)
			d->rx_lanes = atoi(b);
	}
	closedir(dir);
}

static void linux_dev(struct dev_view *d)
{
	char b[4096];

	attr(d, "node_guid", d->node_guid, sizeof(d->node_guid));
	attr(d, "sys_image_guid", d->sys_guid, sizeof(d->sys_guid));
	attr(d, "fw_ver", d->fw_ver, sizeof(d->fw_ver));
	if (attr(d, "ports/1/state", b, sizeof(b)) > 0)
		scopy(d->port_state, sizeof(d->port_state), strchr(b, ' ') ? strchr(b, ' ') + 1 : b);
	if (attr(d, "ports/1/phys_state", b, sizeof(b)) > 0)
		scopy(d->phys_state, sizeof(d->phys_state), strchr(b, ' ') ? strchr(b, ' ') + 1 : b);
	attr(d, "ports/1/link_layer", d->link_layer, sizeof(d->link_layer));
	for (int i = 0; i < 4; i++) {
		char f[32];
		uint8_t g[16];

		snprintf(f, sizeof(f), "ports/1/gids/%d", i);
		if (attr(d, f, b, sizeof(b)) > 0 && !gid_parse(b, g)) {
			gid_print(g, d->gid_text[i], sizeof(d->gid_text[i]));
			d->ngid_sysfs = i + 1;
		}
	}
	/* "<where> present 1 keep_paths 1 send_first 0 local <uuid> peer <uuid> drop_pending 0 lost_dropped 0 revive 1
	 * controller ok" */
	if (attr(d, "position", d->position, sizeof(d->position)) > 0) {
		d->have_pos = 1;
		sscanf(d->position, "%63s", d->where);
		d->present = kv_int(d->position, "present", 0);
		d->present_known = 1;
		d->keep_paths = kv_int(d->position, "keep_paths", -1);
		d->send_first = kv_int(d->position, "send_first", -1);
		d->drop_pending = kv_int(d->position, "drop_pending", -1);
		d->revive = kv_int(d->position, "revive", -1);
		d->lost_dropped = kv_ull(d->position, "lost_dropped", 0);
		kv(d->position, "local", d->local_uuid, sizeof(d->local_uuid));
		kv(d->position, "peer", d->peer_uuid, sizeof(d->peer_uuid));
		if (!kv(d->position, "controller", d->ctl_state, sizeof(d->ctl_state)))
			snprintf(d->ctl_state, sizeof(d->ctl_state), "none");
	}
	if (attr(d, "soft_cable", d->soft_cable, sizeof(d->soft_cable)) > 0)
		d->soft = 1;
	else
		d->soft_cable[0] = 0;
	d->trust_max = attr(d, "trust_max", b, sizeof(b)) > 0 ? atoi(b) : -1;
	d->restart_tx = attr(d, "restart_tx", b, sizeof(b)) > 0 ? atoi(b) : -1;
	d->keep_one = attr(d, "keep_one", b, sizeof(b)) > 0 ? atoi(b) : -1;
	d->lanes_max = attr(d, "lanes_max", b, sizeof(b)) > 0 ? atoi(b) : -1;
	if (d->keep_paths < 0 && attr(d, "keep_paths", b, sizeof(b)) > 0)
		d->keep_paths = atoi(b);
	/* "2 state idle mark 0 since_reset_ms none" */
	d->ar_since_ms = -1;
	if (attr(d, "auto_reset", b, sizeof(b)) > 0) {
		char s[32];
		d->have_ar = 1;
		d->ar_level = atoi(b);
		kv(b, "state", d->ar_state, sizeof(d->ar_state));
		d->ar_mark = kv_int(b, "mark", 0);
		if (kv(b, "since_reset_ms", s, sizeof(s)) && strcmp(s, "none"))
			d->ar_since_ms = strtoll(s, NULL, 10);
	}
	if (attr(d, "dma", b, sizeof(b)) > 0) {
		d->have_dma = 1;
		d->dma_lanes = (unsigned int)kv_ull(b, "lanes", 0);
		d->dma_high_lanes = (unsigned int)kv_ull(b, "lanes_above_4g", 0);
		d->dma_high_mrs = kv_int(b, "regions_above_4g", 0);
	}
	if (attr(d, "lanes", b, sizeof(b)) >= 0) {
		parse_lanes(d, b);
		if (attr(d, "stall", b, sizeof(b)) > 0)
			parse_stall(d, b);
		if (attr(d, "peer_keeps_rx", b, sizeof(b)) > 0)
			parse_keeps(d, b);
	} else {
		scopy(d->lanes_err, sizeof(d->lanes_err), b);
	}
	linux_uverbs(d);
	linux_pci(d);
	linux_tb(d);
	if (!d->soft && !strncmp(d->where, "soft", 4))
		d->soft = 1;
}

/* The module, and the parameters that decide which devices it makes. */
static void linux_module(void)
{
	char b[64];
	struct stat st;

	env.abi = -1;
	env.loaded = !stat(SYS_MOD, &st);
	env.uverbs = !stat(SYS_UVERBS, &st);
	if (!env.loaded)
		return;
	readat(SYS_MOD, "version", env.version, sizeof(env.version));
	readat(SYS_MOD, "srcversion", env.srcversion, sizeof(env.srcversion));
	env.params[0] = 0;
	if (readat(SYS_MOD, "parameters/tb", b, sizeof(b)) > 0)
		snprintf(env.params + strlen(env.params), sizeof(env.params) - strlen(env.params), "tb=%s ", b);
	if (readat(SYS_MOD, "parameters/soft", b, sizeof(b)) > 0)
		snprintf(env.params + strlen(env.params), sizeof(env.params) - strlen(env.params), "soft=%s ", b);
	if (readat(SYS_MOD, "parameters/trust_max", b, sizeof(b)) > 0)
		snprintf(env.params + strlen(env.params), sizeof(env.params) - strlen(env.params), "trust_max=%s ", b);
	if (readat(SYS_MOD, "parameters/reg_max_mb", b, sizeof(b)) > 0)
		snprintf(env.params + strlen(env.params), sizeof(env.params) - strlen(env.params), "reg_max_mb=%s", b);
}

/* ---- Linux: how the system's libibverbs finds the provider ----------------------------------- */

static int file_exists(const char *p)
{
	struct stat st;

	return !stat(p, &st) && S_ISREG(st.st_mode);
}

/* A driver name as libibverbs takes it (RDMAV_DRIVERS, a "driver" line): the plug-in file it would load in `out`,
 * and whether that file is there. 0: not ours. */
static int plugin_for(const char *name, char *out, size_t n, int *there)
{
	char r[PATH_MAX];

	if (!strstr(name, "rdmany"))
		return 0;
	if (name[0] == '/') {
		snprintf(out, n, "%.1024s-rdmav%d.so", name, env.sys_gen ? env.sys_gen : IBVERBS_PABI_VERSION);
		*there = file_exists(out);
	} else {
		snprintf(out, n, "%.200s/lib%.100s-rdmav%d.so", env.sys_prov_dir, name,
			 env.sys_gen ? env.sys_gen : IBVERBS_PABI_VERSION);
		*there = file_exists(rooted(out, r, sizeof(r)));
	}
	return 1;
}

static void linux_system_lib(void)
{
	static const char *const dirs[] = { "/usr/lib/" MULTIARCH_GUESS, "/usr/lib64", "/usr/lib", "/usr/local/lib" };
	char p[PATH_MAX], real[PATH_MAX], r[PATH_MAX], *v;
	DIR *dir;
	struct dirent *e;
	int counts[128] = { 0 }, there;

	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]) && !env.sys_lib; i++) {
		snprintf(p, sizeof(p), "%s/libibverbs.so.1", dirs[i]);
		if (!realpath(rooted(p, r, sizeof(r)), real))
			continue;
		env.sys_lib = 1;
		snprintf(env.sys_lib_dir, sizeof(env.sys_lib_dir), "%s", dirs[i]);
		/* libibverbs.so.1.15.61.0: the soname's 1, the ABI's 15, then rdma-core's release */
		if ((v = strstr(real, "libibverbs.so.1.")) && (v = strchr(v + 16, '.')))
			snprintf(env.sys_lib_version, sizeof(env.sys_lib_version), "%s", v + 1);
		snprintf(env.sys_conf_dir, sizeof(env.sys_conf_dir), "%s",
			 strncmp(dirs[i], "/usr/local", 10) ? "/etc/libibverbs.d" : "/usr/local/etc/libibverbs.d");
	}
	if (!env.sys_lib)
		return;
	snprintf(env.sys_prov_dir, sizeof(env.sys_prov_dir), "%s/libibverbs", env.sys_lib_dir);
	if ((dir = opendir(rooted(env.sys_prov_dir, r, sizeof(r))))) {
		while ((e = readdir(dir))) {
			char *r = strstr(e->d_name, "-rdmav");
			int g;
			if (r && sscanf(r, "-rdmav%d.so", &g) == 1 && g > 0 && g < 128)
				counts[g]++;
		}
		closedir(dir);
	}
	for (int g = 1; g < 128; g++)
		if (counts[g] > (env.sys_gen ? counts[env.sys_gen] : 0))
			env.sys_gen = g;

	/* RDMAV_DRIVERS, else IBV_DRIVERS (libibverbs reads one of them, and not in a set-user-ID program) */
	const char *ev = getenv("RDMAV_DRIVERS");
	if (!ev)
		ev = getenv("IBV_DRIVERS");
	if (ev) {
		char list[1024], *save = NULL, *t;
		snprintf(list, sizeof(list), "%s", ev);
		for (t = strtok_r(list, ":;", &save); t; t = strtok_r(NULL, ":;", &save))
			if (plugin_for(t, p, sizeof(p), &there)) {
				scopy(env.sys_plugin, sizeof(env.sys_plugin), p);
				snprintf(env.sys_load, sizeof(env.sys_load), there ? "RDMAV_DRIVERS" : "RDMAV_DRIVERS-missing");
				if (there)
					return;
			}
	}
	/* a "driver" line in the configuration directory */
	if ((dir = opendir(rooted(env.sys_conf_dir, r, sizeof(r))))) {
		while ((e = readdir(dir))) {
			char path[PATH_MAX], line[512];
			FILE *f;

			if (e->d_name[0] == '.')
				continue;
			snprintf(path, sizeof(path), "%.2048s/%.255s", r, e->d_name);
			if (!(f = fopen(path, "r")))
				continue;
			while (fgets(line, sizeof(line), f)) {
				char name[400];
				if (sscanf(line, " driver %399s", name) == 1 && plugin_for(name, p, sizeof(p), &there)) {
					scopy(env.sys_plugin, sizeof(env.sys_plugin), p);
					snprintf(env.sys_load, sizeof(env.sys_load), there ? "installed" : "installed-missing");
				}
			}
			fclose(f);
			if (!strcmp(env.sys_load, "installed"))
				break;
		}
		closedir(dir);
	}
	if (!env.sys_load[0])
		snprintf(env.sys_load, sizeof(env.sys_load), "none");
}

/* A plug-in beside this program (the provider's build directory), for the remedy's line. */
static int plugin_beside(char *out, size_t n, int *other_gen)
{
	char exe[PATH_MAX], *slash;
	ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	DIR *dir;
	struct dirent *e;
	int gen = env.sys_gen ? env.sys_gen : IBVERBS_PABI_VERSION, found = 0;

	*other_gen = 0;
	if (len <= 0)
		return 0;
	exe[len] = 0;
	if (!(slash = strrchr(exe, '/')))
		return 0;
	*slash = 0;
	if (!(dir = opendir(exe)))
		return 0;
	while ((e = readdir(dir))) {
		int g;
		if (sscanf(e->d_name, "librdmany-rdmav%d.so", &g) != 1)
			continue;
		if (g == gen) {
			sjoin(out, n, exe, "librdmany");
			found = 1;
		} else {
			*other_gen = g;
		}
	}
	closedir(dir);
	return found;
}

static void linux_limits(void)
{
	struct rlimit rl;
	char line[256];
	FILE *f;

	if (!getrlimit(RLIMIT_MEMLOCK, &rl)) {
		env.memlock_known = 1;
		env.memlock_cur = rl.rlim_cur;
		env.memlock_max = rl.rlim_max;
	}
	if ((f = fopen("/proc/self/status", "r"))) {
		while (fgets(line, sizeof(line), f))
			if (!strncmp(line, "CapEff:", 7))
				env.cap_ipc_lock = (strtoull(line + 7, NULL, 16) >> 14) & 1;	/* CAP_IPC_LOCK */
		fclose(f);
	}
}
#endif /* __linux__ */

/* ---- macOS: the port's attribute reader and the extension's lane services ------------------- */

#ifdef __APPLE__
static CFTypeRef prop(io_registry_entry_t e, const char *key)
{
	CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
	CFTypeRef v = k ? IORegistryEntryCreateCFProperty(e, k, kCFAllocatorDefault, 0) : NULL;

	if (k)
		CFRelease(k);
	return v;
}

static int prop_num(io_registry_entry_t e, const char *key, long long *out)
{
	CFTypeRef v = prop(e, key);
	int ok = 0;

	if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
		int64_t x;
		ok = CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &x) != 0;
		*out = x;
	} else if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) {
		*out = CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0;
		ok = 1;
	}
	if (v)
		CFRelease(v);
	return ok;
}

static int prop_str(io_registry_entry_t e, const char *key, char *out, size_t n)
{
	CFTypeRef v = prop(e, key);
	int ok = v && CFGetTypeID(v) == CFStringGetTypeID() &&
		 CFStringGetCString((CFStringRef)v, out, (CFIndex)n, kCFStringEncodingUTF8);

	if (v)
		CFRelease(v);
	if (!ok && n)
		out[0] = 0;
	return ok;
}

static const char *ext_state_name(long long s)
{
	static const char *const n[] = { "none", "setup", "rings", "quiet", "heard", "parked", "stopped", "destroyed",
					 "lost", "leaked" };
	return s >= 0 && s < (long long)(sizeof(n) / sizeof(n[0])) ? n[s] : "unknown";
}

/* The extension's lane services of the cable whose far end is `peer` (its link object's "Domain UUID"), from the
 * registry alone: no user client is opened. */
static void darwin_ext(struct dev_view *d)
{
	io_iterator_t it;
	io_service_t s;

	d->ext_state[0] = d->ext_state[1] = -1;
	d->ext_pending[0] = d->ext_pending[1] = -1;
	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(RTBM_CLASS_LANE), &it) != KERN_SUCCESS)
		return;
	while ((s = IOIteratorNext(it))) {
		io_registry_entry_t xd = 0;
		char far[64];
		long long ch = 0;

		if (IORegistryEntryGetParentEntry(s, kIOServicePlane, &xd) == KERN_SUCCESS &&
		    prop_str(xd, "Domain UUID", far, sizeof(far)) && d->peer_uuid[0] && !strcasecmp(far, d->peer_uuid)) {
			prop_num(s, RTBM_PROP_CHANNEL, &ch);
			if (ch < 0 || ch > 1)
				ch = 0;
			d->have_ext = 1;
			d->ext_channels++;
			prop_num(s, RTBM_PROP_ABI, &d->ext_abi);
			prop_str(s, RTBM_PROP_VERSION, d->ext_version, sizeof(d->ext_version));
			prop_num(s, RTBM_PROP_STATE, &d->ext_state[ch]);
			prop_num(s, RTBM_PROP_TX_PENDING, &d->ext_pending[ch]);
			d->ext_trust = 0;
			prop_num(s, RTBM_PROP_TRUST_MAX, &d->ext_trust);
			d->ext_router = 0;
			prop_num(s, RTBM_PROP_ROUTER, &d->ext_router);
			d->ext_reg_mb = 0;
			prop_num(s, RTBM_PROP_REG_LIMIT_MB, &d->ext_reg_mb);
			d->ext_untested = -1;
			prop_num(s, RTBM_PROP_UNTESTED, &d->ext_untested);
		}
		if (xd)
			IOObjectRelease(xd);
		IOObjectRelease(s);
	}
	IOObjectRelease(it);
}

/* The extension as a whole: loaded when one of its lane services is in the registry; its version and interface
 * (-2: its services differ). */
static void darwin_extension(void)
{
	io_iterator_t it;
	io_service_t s;

	env.abi = -1;
	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(RTBM_CLASS_LANE), &it) != KERN_SUCCESS)
		return;
	while ((s = IOIteratorNext(it))) {
		long long abi = -1;
		char v[32];

		env.loaded = 1;
		prop_num(s, RTBM_PROP_ABI, &abi);
		if (prop_str(s, RTBM_PROP_VERSION, v, sizeof(v)) && !env.version[0])
			scopy(env.version, sizeof(env.version), v);
		env.abi = env.abi == -1 || env.abi == (int)abi ? (int)abi : -2;
		IOObjectRelease(s);
	}
	IOObjectRelease(it);
}

/* The domain UUID of this Mac's controller above a service: its local node is a child of the controller. */
static int darwin_local_uuid(io_service_t s, char *out, size_t n)
{
	io_registry_entry_t e = s, parent;
	int rc = -1;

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
			if (rc && IOObjectConformsTo(c, "IOThunderboltLocalNode"))
				rc = prop_str(c, "Domain UUID", out, n) ? 0 : -1;
			IOObjectRelease(c);
		}
		IOObjectRelease(it);
		break;
	}
	IOObjectRelease(e);
	return rc;
}

struct darwin_cable {
	char key[84], local[40], remote[40];
};

static int darwin_cable_cmp(const void *a, const void *b)
{
	return strcmp(((const struct darwin_cable *)a)->key, ((const struct darwin_cable *)b)->key);
}

/* Every cable whose channel 0 the extension serves, in the order both ends compute (the pair of domain UUIDs, the
 * lower first): the order in which the library names its devices rdmany<N>. */
static int darwin_cables(struct darwin_cable *c, int max)
{
	io_iterator_t it;
	io_service_t s;
	int n = 0;

	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(RTBM_CLASS_LANE0), &it) != KERN_SUCCESS)
		return 0;
	while ((s = IOIteratorNext(it))) {
		io_registry_entry_t xd = 0;

		if (n < max && IORegistryEntryGetParentEntry(s, kIOServicePlane, &xd) == KERN_SUCCESS &&
		    prop_str(xd, "Domain UUID", c[n].remote, sizeof(c[n].remote)) &&
		    !darwin_local_uuid(s, c[n].local, sizeof(c[n].local)) && strcmp(c[n].local, c[n].remote)) {
			int low = strcmp(c[n].local, c[n].remote) < 0;

			snprintf(c[n].key, sizeof(c[n].key), "%s|%s", low ? c[n].local : c[n].remote,
				 low ? c[n].remote : c[n].local);
			n++;
		}
		if (xd)
			IOObjectRelease(xd);
		IOObjectRelease(s);
	}
	IOObjectRelease(it);
	qsort(c, (size_t)n, sizeof(*c), darwin_cable_cmp);
	return n;
}

static void darwin_dev(struct dev_view *d, struct ibv_device *dev)
{
	char b[512];

	d->abi = -1;
	d->node_ok = -1;
	if (ibv_read_sysfs_file(dev->ibdev_path, "node_guid", d->node_guid, sizeof(d->node_guid)) < 0)
		d->node_guid[0] = 0;
	if (ibv_read_sysfs_file(dev->ibdev_path, "fw_ver", d->fw_ver, sizeof(d->fw_ver)) < 0)
		d->fw_ver[0] = 0;
	if (ibv_read_sysfs_file(dev->ibdev_path, "device/modalias", b, sizeof(b)) > 0)
		d->sim = !strncmp(b, "rdmany:sim", 10);
	/* "<link's name> local <uuid> peer <uuid>" */
	if (ibv_read_sysfs_file(dev->ibdev_path, "position", d->position, sizeof(d->position)) > 0) {
		char *nl = strchr(d->position, '\n');
		if (nl)
			*nl = 0;
		d->have_pos = 1;
		sscanf(d->position, "%63s", d->where);
		kv(d->position, "local", d->local_uuid, sizeof(d->local_uuid));
		kv(d->position, "peer", d->peer_uuid, sizeof(d->peer_uuid));
	}
	/* a library whose provider has no position attribute (before the connection manager's): the cable by its rank,
	 * rdmany<N> being the N-th cable in the order both ends compute */
	if (!d->sim && !d->peer_uuid[0]) {
		struct darwin_cable c[MAX_DEVS];
		unsigned int idx;
		char tail;
		int n = darwin_cables(c, MAX_DEVS);

		if (sscanf(d->name, "rdmany%u%c", &idx, &tail) == 1 && idx < (unsigned int)n) {
			scopy(d->local_uuid, sizeof(d->local_uuid), c[idx].local);
			scopy(d->peer_uuid, sizeof(d->peer_uuid), c[idx].remote);
			snprintf(d->where, sizeof(d->where), "%u", idx);
		}
	}
	snprintf(d->ctl_state, sizeof(d->ctl_state), "none");
	d->trust_max = d->restart_tx = d->keep_one = d->lanes_max = d->keep_paths = d->send_first = -1;
	if (!d->sim)
		darwin_ext(d);
	if (d->have_ext)
		d->trust_max = (int)d->ext_trust;
}
#endif /* __APPLE__ */

/* ---- the verbs view (every system) ---------------------------------------------------------- */

static void verbs_view(struct ibv_device **list, struct dev_view *d)
{
	struct ibv_context *ctx = NULL;
	struct ibv_port_attr pa;

	for (int i = 0; list && list[i]; i++)
		if (!strcmp(ibv_get_device_name(list[i]), d->name)) {
			errno = 0;
			ctx = ibv_open_device(list[i]);
			d->open_err = ctx ? 0 : errno ? errno : EIO;
			break;
		}
	if (!ctx) {
		if (!d->open_err)
			d->open_err = ENODEV;	/* the library does not list it: no provider for it */
		return;
	}
	d->opened = 1;
	memset(&d->attr, 0, sizeof(d->attr));
	if (ibv_query_device_ex(ctx, NULL, &d->attr) && ibv_query_device(ctx, &d->attr.orig_attr))
		d->query_err = errno ? errno : EIO;
	memset(&pa, 0, sizeof(pa));
	if (!ibv_query_port(ctx, 1, &pa)) {
		d->port = pa;
		d->ngid = pa.gid_tbl_len < 4 ? pa.gid_tbl_len : 4;
		for (int i = 0; i < d->ngid; i++)
			d->gid_ok[i] = !ibv_query_gid(ctx, 1, i, &d->gid[i]);
	} else if (!d->query_err) {
		d->query_err = errno ? errno : EIO;
	}
#ifdef __linux__
	{
		const struct rdmany_tb_alloc_ucontext_resp *pos = rdmany_position(ctx);
		if (pos) {
			d->ctx_pos = *pos;
			d->have_ctx_pos = 1;
			/* where the position attribute could not be read: what the module said to the context */
			if (!d->local_uuid[0])
				uuid_text(pos->local_uuid, d->local_uuid, sizeof(d->local_uuid));
			if (!d->peer_uuid[0])
				uuid_text(pos->remote_uuid, d->peer_uuid, sizeof(d->peer_uuid));
			if (!d->present_known) {
				d->present = !!(pos->flags & RDMANY_TB_POS_PRESENT);
				d->present_known = 1;
			}
		}
	}
#endif
	ibv_close_device(ctx);
}

/* ---- verdicts ------------------------------------------------------------------------------- */

static void verdict(struct dev_view *d)
{
	int stalled = 0, lost_pending = 0;
	char fix[200];

#ifdef __linux__
	if (d->abi >= 0 && (d->abi < RDMANY_SYS_ABI_MIN || d->abi > RDMANY_SYS_ABI_MAX)) {
		char want[32];

		if (RDMANY_SYS_ABI_MIN == RDMANY_SYS_ABI_MAX)
			snprintf(want, sizeof(want), "%d", RDMANY_SYS_ABI_MIN);
		else
			snprintf(want, sizeof(want), "%d to %d", RDMANY_SYS_ABI_MIN, RDMANY_SYS_ABI_MAX);
		DEVPROB(d, C_INCOMPAT, "interface", d->abi < RDMANY_SYS_ABI_MIN ?
			"load the kernel module of this provider's release" : "use the provider of the module's release",
			"the kernel module speaks interface %d, this provider %s", d->abi, want);
	}
	if (d->node_ok == 0)
		DEVPROB(d, C_INCOMPAT, "no-access", "a udev rule giving the node to a group of this user (rdma-core's own "
			"rules make it 0666), or run as root",
			"this user cannot open %s (%s)", d->node_path, d->node_mode);
	else if (!d->opened && !opt.no_open && (d->open_err == EACCES || d->open_err == EPERM))
		DEVPROB(d, C_INCOMPAT, "no-access", "ask an administrator, or run as root",
			"this user may not open the device: %s", strerror(d->open_err));
#endif
#ifdef __APPLE__
	if (d->have_ext && d->ext_abi != RTBM_ABI)
		DEVPROB(d, C_INCOMPAT, "interface", "install the kernel extension of this library's release",
			"the kernel extension speaks interface %lld, this library %u", d->ext_abi, RTBM_ABI);
	if (!d->sim && !d->have_ext)
		DEVPROB(d, C_INCOMPAT, "no-service", "install and allow the kernel extension rdmany_tb of this release "
			"(kmutil showloaded lists what is loaded), then plug the cable again",
			"no lane service of the kernel extension rdmany_tb for this cable (another extension may serve it)");
#endif
	if (!strcmp(d->ctl_state, "stuck") ||
	    IF_LINUX_CTX(d->have_ctx_pos && (d->ctx_pos.flags & RDMANY_TB_POS_STUCK)))
		DEVPROB(d, C_CTRL, "stuck", d->ar_level == 2 ? "the module resets it by itself (auto_reset 2); otherwise "
			"the reset recipe in the kernel log (dmesg, needs root)" : "reset the host interface by the recipe "
			"in the kernel log (dmesg, needs root), or set auto_reset to 2",
			"the host interface has stopped sending: the port is DOWN and no new lane is made");
	for (int i = 0; i < d->nlanes; i++) {
		if (!strcmp(d->lane[i].tx_state, "stalled"))
			stalled++;
		if (d->lane[i].lost && d->lane[i].tx_pending)
			lost_pending++;
	}
	if (stalled)
		DEVPROB(d, C_CTRL, "stalled", "end the lane's owner; if the transmit side stays wedged, reset the host "
			"interface (auto_reset 2 does it)",
			"%d lane%s with the transmit side stalled toward a live peer (a wedged ring)", stalled,
			stalled > 1 ? "s" : "");
	if (!strcmp(d->ctl_state, "suspect"))
		DEVPROB(d, C_CTRL, "suspect", "nothing while lanes move; if one stalls, the reset recipe (or auto_reset 2)",
			"the host interface was deactivated over pending frames and is watched until it is seen sending");
	if (lost_pending)
		DEVPROB(d, C_CTRL, "lost-lane", "bring the peer back (the lane is revived), or wait for the teardown",
			"%d lane%s whose peer went with frames pending", lost_pending, lost_pending > 1 ? "s" : "");
	snprintf(fix, sizeof(fix), "root: echo clear > /sys/class/infiniband/%.64s/auto_reset, once the cause is understood",
		 d->name);
	if (d->have_ar && d->ar_mark)
		DEVPROB(d, C_CTRL, "reset-mark", fix,
			"the automatic reset is marked (a failed attempt, or a reading within its rate limit): no new attempt");
	if (d->have_ar && d->ar_state[0] && strcmp(d->ar_state, "idle"))
		DEVPROB(d, C_CTRL, "resetting", "wait: the device goes and comes back",
			"the automatic reset is under way (state %s)", d->ar_state);
	if (d->soft)
		snprintf(fix, sizeof(fix), "root: echo plug > /sys/class/infiniband/%.64s/soft_cable", d->name);
	else
		snprintf(fix, sizeof(fix), "plug the cable to another host running rdma-anywhere, and allow it if the system "
			 "asks");
	if (d->present_known && !d->present && !d->sim)
		DEVPROB(d, C_NOPEER, "no-peer", fix, "no host at the other end of this cable");

	/* a note, which changes no status: the host interface works on 64-bit DMA addresses (the kernel's IOMMU layer
	 * stopped trying addresses below 4 GiB first for this PCI function; seen without effect on the lanes so far) */
	if (d->have_dma && (d->dma_high_lanes || d->dma_high_mrs > 0))
		DEVPROB(d, C_OK, "dma64", "nothing to do; the kernel keeps this per PCI function until the function is "
			"removed from the bus and found again",
			"the host interface uses DMA addresses above 4 GiB: %u of %u lanes, %d regions", d->dma_high_lanes,
			d->dma_lanes, d->dma_high_mrs);

	d->cls = C_OK;
	for (int i = 0; i < d->nprob; i++)
		if (d->prob[i].cls > d->cls)
			d->cls = d->prob[i].cls;
	snprintf(d->word, sizeof(d->word), "ok");
	for (int i = 0; d->cls && i < d->nprob; i++)	/* the word of the most severe problem */
		if (d->prob[i].cls == d->cls) {
			snprintf(d->word, sizeof(d->word), "%s", d->prob[i].code);
			break;
		}
}

/* What of the system and of this process a newcomer trips over. Class C_OK: a note, which changes no status. */
static void environment(void)
{
#ifdef __linux__
	char a[32], b[32], fix[600];

	if (!env.loaded) {
		WARN(C_ABSENT, "no-module", "sudo modprobe rdmany_tb where it is installed; from a build: sudo modprobe -a "
		     "ib_core ib_uverbs thunderbolt, then sudo insmod <build>/rdmany_tb.ko",
		     "the kernel module rdmany_tb is not loaded");
	} else if (!env.uverbs) {
		WARN(C_ABSENT, "no-uverbs", "sudo modprobe ib_uverbs",
		     "the kernel's RDMA user interface (ib_uverbs) is not loaded: no program can open a device");
	} else if (!ndevs && !opt.nnames) {
		int tb = !strstr(env.params, "tb=0"), soft = strstr(env.params, "soft=") && !strstr(env.params, "soft=0 ");
		WARN(C_ABSENT, "no-device", !tb && !soft ? "load the module with tb=1 (real cables) or soft=1 (a software "
		     "cable inside this host)" : "plug a USB4/Thunderbolt cable to another host; ls /sys/bus/thunderbolt/devices "
		     "must show it (an entry such as 0-1 with a device_name)",
		     "the module is loaded (%s) but registers no device", env.params[0] ? env.params : "no parameters read");
	}
	/* the locked-memory limit: registered memory counts against it, as with any RDMA device */
	if (env.memlock_known && !env.cap_ipc_lock && env.memlock_cur != RLIM_INFINITY) {
		const char *user = getenv("USER");

		if (!user || !*user || strchr(user, ' '))
			user = getenv("LOGNAME");
		if (!user || !*user || strchr(user, ' '))
			user = "<user>";
		size_words(env.memlock_cur, a, sizeof(a));
		size_words(env.memlock_max, b, sizeof(b));
		snprintf(fix, sizeof(fix), "echo '%s - memlock unlimited' | sudo tee /etc/security/limits.d/rdma.conf, then log "
			 "in again (a systemd service: LimitMEMLOCK=infinity; one shell: ulimit -l unlimited where the hard "
			 "limit allows)", user);
		if (env.memlock_cur < MEMLOCK_LOW)
			WARN(C_ENV, "memlock", fix, "locked-memory limit %s (hard %s): programs that register more fail with "
			     "ENOMEM (Cannot allocate memory)", a, b);
		else
			WARN(C_OK, "memlock", fix, "locked-memory limit %s (hard %s): registrations beyond it fail", a, b);
	}
	/* the stock programs (perftest, UCX, Open MPI, the distribution's ibv_devinfo) use the system's libibverbs */
	if (!env.sys_lib) {
		WARN(C_OK, "no-system-libibverbs", "Debian/Ubuntu: sudo apt install libibverbs1 ibverbs-utils; then the "
		     "provider's plug-in (docs/building.md)",
		     "no libibverbs is installed: only programs with the provider linked in (this one and the static set "
		     "beside it) see the devices");
	} else if (strcmp(env.sys_load, "installed") && strcmp(env.sys_load, "RDMAV_DRIVERS")) {
		char beside[PATH_MAX], gen[32] = "";
		int other = 0, have = plugin_beside(beside, sizeof(beside), &other);

		if (env.sys_gen)
			snprintf(gen, sizeof(gen), "%d", env.sys_gen);
		else
			snprintf(gen, sizeof(gen), "<N>");
		if (have)
			snprintf(fix, sizeof(fix), "RDMAV_DRIVERS=%.120s <program> for one shell (a path without -rdmav%s.so); "
				 "or install librdmany-rdmav%s.so in %.80s and a file %s/rdmany.driver holding: driver rdmany",
				 beside, gen, gen, env.sys_prov_dir, env.sys_conf_dir);
		else
			snprintf(fix, sizeof(fix), "RDMAV_DRIVERS=<build>/librdmany <program> for one shell (a path without "
				 "-rdmav%s.so); or install librdmany-rdmav%s.so in %.80s and a file %s/rdmany.driver holding: "
				 "driver rdmany", gen, gen, env.sys_prov_dir, env.sys_conf_dir);
		if (!strcmp(env.sys_load, "none"))
			WARN(C_ENV, "provider-not-found", fix, "the system's libibverbs %s does not load the provider: stock "
			     "programs (ibv_devinfo, perftest, UCX, MPI) will not see these devices",
			     env.sys_lib_version[0] ? env.sys_lib_version : "");
		else
			WARN(C_ENV, "provider-missing", fix, "the system's libibverbs is told to load %s (%s), which is not "
			     "there", env.sys_plugin, strncmp(env.sys_load, "RDMAV", 5) ? env.sys_conf_dir : "RDMAV_DRIVERS");
		if (other && env.sys_gen && other != env.sys_gen)
			WARN(C_ENV, "provider-generation", "build the provider against rdma-core of the installed release "
			     "(docs/building.md)", "the plug-in beside this program is of provider generation %d; the "
			     "system's libibverbs loads generation %d", other, env.sys_gen);
	}
	if (env.loaded && env.version[0] && strcmp(env.version, RDMANY_RELEASE_VERSION) && env.abi >= RDMANY_SYS_ABI_MIN &&
	    env.abi <= RDMANY_SYS_ABI_MAX)
		WARN(C_OK, "releases", "", "the module is of release %s, the provider of %s: they work together (one "
		     "interface)", env.version, RDMANY_RELEASE_VERSION);
#endif
#ifdef __APPLE__
	if (!env.loaded && !ndevs)
		WARN(C_ABSENT, "no-extension", "install the kernel extension and allow it (the macOS README), then plug "
		     "the cable", "no lane service of the kernel extension in the registry, and no device");
	else if (!ndevs && !opt.nnames)
		WARN(C_ABSENT, "no-device", "plug a Thunderbolt cable to another host and allow the accessory if macOS "
		     "asks; with RDMANY_SIM set only simulated cables are listed", "no device");
#endif
}

/* ---- JSON -------------------------------------------------------------------------------------- */

static int jd;
static int jfirst[32] = { 1 };

static void jesc(const char *s)
{
	const unsigned char *p = (const unsigned char *)s;

	putchar('"');
	while (*p) {
		int len = *p < 0x80 ? 1 : (*p & 0xe0) == 0xc0 ? 2 : (*p & 0xf0) == 0xe0 ? 3 : (*p & 0xf8) == 0xf0 ? 4 : 0;
		int ok = len > 0;

		for (int i = 1; ok && i < len; i++)
			ok = (p[i] & 0xc0) == 0x80;
		if (!ok) {
			fputs("\\ufffd", stdout);	/* not UTF-8 */
			p++;
		} else if (len > 1) {
			fwrite(p, 1, (size_t)len, stdout);
			p += len;
		} else {
			if (*p == '"' || *p == '\\')
				printf("\\%c", *p);
			else if (*p < 0x20 || *p == 0x7f)
				printf("\\u%04x", *p);
			else
				putchar(*p);
			p++;
		}
	}
	putchar('"');
}

static void jnewline(void)
{
	putchar('\n');
	for (int i = 0; i < jd; i++)
		fputs("  ", stdout);
}

static void jsep(const char *key)
{
	if (!jfirst[jd])
		putchar(',');
	if (jd || !jfirst[jd])
		jnewline();
	jfirst[jd] = 0;
	if (key) {
		jesc(key);
		fputs(": ", stdout);
	}
}

static void jbegin(const char *key, int arr)
{
	jsep(key);
	putchar(arr ? '[' : '{');
	jfirst[++jd] = 1;
}

static void jend(int arr)
{
	int empty = jfirst[jd];

	jd--;
	if (!empty)
		jnewline();
	putchar(arr ? ']' : '}');
}

static void jstr(const char *key, const char *v)
{
	jsep(key);
	if (v)
		jesc(v);
	else
		fputs("null", stdout);
}

static void jint(const char *key, long long v)
{
	jsep(key);
	printf("%lld", v);
}

static void jbool(const char *key, int v)
{
	jsep(key);
	fputs(v ? "true" : "false", stdout);
}

static void jnull(const char *key)
{
	jsep(key);
	fputs("null", stdout);
}

static void jprobs(const char *key, const struct prob *p, int n)
{
	jbegin(key, 1);
	for (int i = 0; i < n; i++) {
		jbegin(NULL, 0);
		jstr("class", p[i].cls ? class_name(p[i].cls) : "note");
		jstr("code", p[i].code);
		jstr("text", p[i].text);
		jstr("fix", p[i].fix);
		jend(0);
	}
	jend(1);
}

static void json_dev(const struct dev_view *d)
{
	char g[64], ds[24];

	jbegin(NULL, 0);
	jstr("name", d->name);
	jstr("status", d->word);
	jstr("class", class_name(d->cls));
	jprobs("problems", d->prob, d->nprob);

	jbegin("verbs", 0);
	jbool("opened", d->opened);
	if (!d->opened)
		jstr("not_opened", opt.no_open ? "-n" : strerror(d->open_err));
	jstr("node_guid", d->node_guid[0] ? d->node_guid : NULL);
	jstr("sys_image_guid", d->sys_guid[0] ? d->sys_guid : NULL);
	jstr("fw_ver_module", d->fw_ver[0] ? d->fw_ver : NULL);
	jbegin("port", 0);
	if (d->opened) {
		jstr("state", port_state_name(d->port.state));
		jstr("phys_state", phys_state_name(d->port.phys_state));
		jint("active_mtu", mtu_bytes(d->port.active_mtu));
		jint("max_mtu", mtu_bytes(d->port.max_mtu));
		jstr("link_layer", link_layer_name(d->port.link_layer));
		jint("lid", d->port.lid);
		jint("gid_tbl_len", d->port.gid_tbl_len);
		jint("max_msg_sz", d->port.max_msg_sz);
	} else {
		jstr("state", d->port_state[0] ? d->port_state : NULL);
		jstr("phys_state", d->phys_state[0] ? d->phys_state : NULL);
		jstr("link_layer", d->link_layer[0] ? d->link_layer : NULL);
	}
	jend(0);
	jbegin("gids", 1);
	for (int i = 0; i < 4; i++) {
		const uint8_t *raw = NULL;
		uint8_t tmp[16];

		if (d->opened && i < d->ngid && d->gid_ok[i])
			raw = d->gid[i].raw;
		else if (!d->opened && d->gid_text[i][0] && inet_pton(AF_INET6, d->gid_text[i], tmp) == 1)
			raw = tmp;
		if (!raw || (i && gid_zero(raw)))
			continue;
		gid_print(raw, g, sizeof(g));
		jbegin(NULL, 0);
		jint("index", i);
		jstr("gid", g);
		if (gid_designated(raw, ds, sizeof(ds)))
			jstr("designated", ds);
		else
			jnull("designated");
		jend(0);
	}
	jend(1);
	if (d->opened && !d->query_err) {
		const struct ibv_device_attr *a = &d->attr.orig_attr;
		jstr("fw_ver_provider", a->fw_ver);
		jbegin("limits", 0);
		jint("max_qp", a->max_qp);
		jint("max_qp_wr", a->max_qp_wr);
		jint("max_sge", a->max_sge);
		jint("max_cq", a->max_cq);
		jint("max_cqe", a->max_cqe);
		jint("max_mr", a->max_mr);
		jint("max_mr_size", (long long)a->max_mr_size);
		jint("max_pd", a->max_pd);
		jint("max_srq", a->max_srq);
		jint("max_srq_wr", a->max_srq_wr);
		jint("max_srq_sge", a->max_srq_sge);
		jint("max_ah", a->max_ah);
		jint("max_qp_rd_atom", a->max_qp_rd_atom);
		jint("max_qp_init_rd_atom", a->max_qp_init_rd_atom);
		jint("max_sge_rd", d->attr.orig_attr.max_sge_rd);
		jend(0);
		jbegin("capabilities", 0);
		jbool("shared_receive_queues", a->max_srq > 0);
		jbool("datagrams", a->max_ah > 0);
		jbool("rdma_write_read", a->max_qp_rd_atom > 0);
		jstr("atomics", atomic_name(a->atomic_cap));
		jend(0);
	}
	jend(0);

	jbegin("cable", 0);
	jstr("kind", d->sim ? "simulated" : d->soft ? "software" : "thunderbolt");
	jstr("position", d->where[0] ? d->where : NULL);
	jbool("present", d->sim || d->present);
	jstr("local_domain", d->local_uuid[0] ? d->local_uuid : NULL);
	jstr("peer_domain", d->peer_uuid[0] ? d->peer_uuid : NULL);
	jbegin("peer", 0);
	if (opt.verbose && d->peer_name[0])
		jstr("host_name", d->peer_name);
	else
		jnull("host_name");
	jstr("vendor_name", d->peer_vendor_name[0] ? d->peer_vendor_name : NULL);
	if (d->have_xd) {
		jint("vendor", d->peer_vendor);
		jint("device", d->peer_device);
		jstr("tx_speed", d->tx_speed);
		jint("tx_lanes", d->tx_lanes);
		jstr("rx_speed", d->rx_speed);
		jint("rx_lanes", d->rx_lanes);
	}
	jend(0);
	jbegin("controller", 0);
	jstr("state", d->ctl_state);
	if (d->pci[0]) {
		jstr("pci", d->pci);
		jint("vendor", d->pci_vendor);
		jint("device", d->pci_device);
		jstr("power", d->power[0] ? d->power : NULL);
		jstr("power_control", d->power_control[0] ? d->power_control : NULL);
	}
	if (d->tb_generation)
		jint("generation", d->tb_generation);
#ifdef __linux__
	if (d->have_ctx_pos) {
		jint("link_speed_gbps", d->ctx_pos.link_speed);
		jint("link_width", d->ctx_pos.link_width);
		jint("rings", d->ctx_pos.ring_count);
		jint("max_hop_out", d->ctx_pos.max_hop_out);
		jint("max_hop_in", d->ctx_pos.max_hop_in);
		jint("iommu", d->ctx_pos.iommu);
		jbool("stuck", !!(d->ctx_pos.flags & RDMANY_TB_POS_STUCK));
	}
#endif
#ifdef __APPLE__
	if (d->have_ext) {
		jstr("extension_version", d->ext_version);
		jint("extension_interface", d->ext_abi);
		jint("channels", d->ext_channels);
		jint("router_access", d->ext_router);
		jint("registration_limit_mib", d->ext_reg_mb);
		jint("untested_system", d->ext_untested);
	}
#endif
	jend(0);
	if (d->have_ar) {
		jbegin("auto_reset", 0);
		jint("level", d->ar_level);
		jstr("state", d->ar_state);
		jint("mark", d->ar_mark);
		if (d->ar_since_ms >= 0)
			jint("since_reset_ms", d->ar_since_ms);
		else
			jnull("since_reset_ms");
		jend(0);
	}
	if (d->soft_cable[0])
		jstr("soft_cable", d->soft_cable);
	jend(0);

	jbegin("policy", 0);
	jint("keep_paths", d->keep_paths);
	jint("send_first", d->send_first);
	jint("lanes_max", d->lanes_max);
	jint("keep_one", d->keep_one);
	jint("restart_tx", d->restart_tx);
	jint("trust_max", d->trust_max);
#ifdef __linux__
	if (d->have_ctx_pos)
		jint("trust_max_this_process", d->ctx_pos.trust_max);
	jint("drop_pending", d->drop_pending);
	jint("revive", d->revive);
	jint("lost_dropped", (long long)d->lost_dropped);
#endif
	jend(0);

	jbegin("lanes", 1);
	for (int i = 0; i < d->nlanes; i++) {
		const struct lane_view *v = &d->lane[i];
		jbegin(NULL, 0);
		jint("lane", v->id);
		jint("hop_out", v->hop_out);
		jint("hop_in", v->hop_in);
		jint("tx_ring", v->tx_ring);
		jint("rx_ring", v->rx_ring);
		jint("ring_size", v->size);
		jstr("state", v->state);
		jbool("peer_lost", v->peer_lost || v->lost);
		if (v->lost_more[0])
			jstr("lost_detail", v->lost_more);
		if (v->owner_pid >= 0) {
			jbegin("owner", 0);
			jint("pid", v->owner_pid);
			jstr("command", v->owner);
			jint("trust", v->level);
			jend(0);
		} else {
			jnull("owner");
		}
		jint("tx_pending", v->tx_pending);
		jint("orphans", v->orphans);
		jint("sunk", (long long)v->sunk);
		if (v->have_stall) {
			jstr("transmit", v->tx_state);
			jint("transmit_state_ms", (long long)v->state_ms);
			jint("stalls", v->stalls);
			jint("last_stall_ms", (long long)v->last_stall_ms);
			jint("e2e", v->e2e);
			jint("tx_posted", (long long)v->tx_posted);
			jint("rx_posted", (long long)v->rx_posted);
		}
		if (v->peer_keeps_rx >= 0)
			jint("peer_keeps_rx", v->peer_keeps_rx);
		jend(0);
	}
	jend(1);
	if (d->lanes_err[0])
		jstr("lanes_error", d->lanes_err);
	if (d->have_dma) {
		jbegin("dma", 0);
		jint("lanes", d->dma_lanes);
		jint("lanes_above_4g", d->dma_high_lanes);
		jint("regions_above_4g", d->dma_high_mrs);
		jend(0);
	}
	jbegin("node", 0);
	jstr("path", d->node_path[0] ? d->node_path : NULL);
	if (d->node_ok >= 0)
		jbool("access", d->node_ok);
	else
		jnull("access");
	if (d->abi >= 0)
		jint("interface", d->abi);
	else
		jnull("interface");
	jend(0);
	jend(0);
}

/* ---- text ------------------------------------------------------------------------------------- */

static void row(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* One line under a device or a section: its tag in the first column (empty: a continuation). */
static void row(const char *tag, const char *fmt, ...)
{
	va_list ap;

	printf("  %-10s ", tag ? tag : "");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
}

static const char *vendor_word(unsigned int v)
{
	switch (v) {
	case 0x1022: return "AMD";
	case 0x8086: case 0x8087: return "Intel";
	case 0x106b: return "Apple";
	case 0x1b21: return "ASMedia";
	default: return NULL;
	}
}

static void text_problems(const struct prob *p, int n, int notes_only_verbose)
{
	for (int i = 0; i < n; i++) {
		if (!p[i].cls && notes_only_verbose && !opt.verbose)
			continue;
		row(p[i].cls == C_OK ? "note" : p[i].cls == C_ENV ? "warning" : "problem", "%s", p[i].text);
		if (p[i].fix[0] && (p[i].cls || opt.verbose))
			row(NULL, "fix: %s", p[i].fix);
	}
}

static void text_lane(const char *tag, const struct lane_view *v)
{
	char who[160], tail[200], own[80];

	if (v->owner_pid >= 0)
		snprintf(who, sizeof(who), "owned by %s[%d], %s, trust %d", clean(v->owner, own, sizeof(own)), v->owner_pid,
			 v->state, v->level);
	else if (!strcmp(v->state, "parked") && !v->tx_pending)
		snprintf(who, sizeof(who), "kept (parked, nothing pending)");
	else if (!strcmp(v->state, "parked"))
		snprintf(who, sizeof(who), "parked with %u frame%s pending (the kernel sinks what arrives)", v->tx_pending,
			 v->tx_pending > 1 ? "s" : "");
	else
		snprintf(who, sizeof(who), "%s, no owner", v->state);
	snprintf(tail, sizeof(tail), "pending %u  orphans %u%s%s", v->tx_pending, v->orphans,
		 v->have_stall ? "  transmit " : "", v->have_stall ? v->tx_state : "");
	row(tag, "lane %u  hops %u/%u  rings %u/%u x%u  %s", v->id, v->hop_out, v->hop_in, v->tx_ring, v->rx_ring, v->size,
	    who);
	row(NULL, "        %s%s", tail, v->lost || v->peer_lost ? "  peer lost" : "");
	if (v->lost_more[0])
		row(NULL, "        lost: %s", v->lost_more);
	if (opt.verbose) {
		char k[32] = "not said";
		if (v->peer_keeps_rx >= 0)
			snprintf(k, sizeof(k), "%d", v->peer_keeps_rx);
		row(NULL, "        sunk %llu  posted tx %llu rx %llu  stalls %u (last %llu ms)  e2e %u  peer keeps rx %s",
		    v->sunk, v->tx_posted, v->rx_posted, v->stalls, v->last_stall_ms, v->e2e, k);
	}
}

static void text_dev(const struct dev_view *d)
{
	char head[160], b[160], c[160];
	int len;

	if (d->sim)
		snprintf(head, sizeof(head), "%s  simulated cable %s", d->name, d->where);
	else if (d->soft)
		snprintf(head, sizeof(head), "%s  software cable %s", d->name, d->where);
	else {
		const char *slash = strchr(d->where, '/');
		const char *kind = d->tb_generation >= 4 ? "USB4" : d->tb_generation ? "Thunderbolt" : "Thunderbolt/USB4";
		if (slash)
			snprintf(head, sizeof(head), "%s  %s cable at %.*s, route %s", d->name, kind, (int)(slash - d->where),
				 d->where, slash + 1);
		else
			snprintf(head, sizeof(head), "%s  %s cable %s", d->name, kind, d->where);
	}
	len = (int)strlen(head);
	printf("%s%*s[%s]\n", head, len < 72 ? 72 - len : 1, "", d->word);

	/* the device as verbs sees it */
	if (d->opened) {
		const struct ibv_device_attr *a = &d->attr.orig_attr;
		char mr[32];

		row("verbs", "GUID %s  port 1 %s (%s)  MTU %d  link layer %s", d->node_guid,
		    port_state_name(d->port.state), phys_state_name(d->port.phys_state), mtu_bytes(d->port.active_mtu),
		    link_layer_name(d->port.link_layer));
		for (int i = 0; i < d->ngid; i++) {
			char ds[24];
			if (!d->gid_ok[i] || (i && gid_zero(d->gid[i].raw)))
				continue;
			gid_print(d->gid[i].raw, b, sizeof(b));
			if (gid_designated(d->gid[i].raw, ds, sizeof(ds)))
				row(NULL, "GID %d  %s  designated address %s", i, b, ds);
			else
				row(NULL, "GID %d  %s", i, b);
		}
		if (!d->query_err) {
			size_words(a->max_mr_size, mr, sizeof(mr));
			row(NULL, "queue pairs %d  CQs %d  regions %d (each up to %s)  SGE %d  WR %d", a->max_qp, a->max_cq,
			    a->max_mr, mr, a->max_sge, a->max_qp_wr);
			snprintf(b, sizeof(b), "%d x %d", a->max_srq, a->max_srq_wr);
			snprintf(c, sizeof(c), "Write and Read (%d reads in flight)", a->max_qp_rd_atom);
			row(NULL, "SRQ %s  datagrams %s  one-sided %s  atomics %s", a->max_srq ? b : "no",
			    a->max_ah ? "yes" : "no", a->max_qp_rd_atom ? c : "no",
			    a->atomic_cap == IBV_ATOMIC_NONE ? "no" : "yes");
			if (opt.verbose) {
				row(NULL, "provider %s  max message %u  CQEs %d  PDs %d  AHs %d  SRQ SGE %d  init reads %d  "
				    "read SGE %u  LID %u", a->fw_ver, d->port.max_msg_sz, a->max_cqe, a->max_pd, a->max_ah,
				    a->max_srq_sge, a->max_qp_init_rd_atom, (unsigned int)a->max_sge_rd, d->port.lid);
			}
		} else {
			row(NULL, "limits not read: %s", strerror(d->query_err));
		}
	} else {
		row("verbs", "GUID %s  port 1 %s (%s)  link layer %s", d->node_guid[0] ? d->node_guid : "?",
		    d->port_state[0] ? d->port_state : "?", d->phys_state[0] ? d->phys_state : "?",
		    d->link_layer[0] ? d->link_layer : "?");
		for (int i = 0; i < d->ngid_sysfs; i++) {
			uint8_t g[16];
			char ds[24];
			if (inet_pton(AF_INET6, d->gid_text[i], g) != 1 || (i && gid_zero(g)))
				continue;
			if (gid_designated(g, ds, sizeof(ds)))
				row(NULL, "GID %d  %s  designated address %s", i, d->gid_text[i], ds);
			else
				row(NULL, "GID %d  %s", i, d->gid_text[i]);
		}
		if (opt.no_open)
			row(NULL, "limits not read (-n: the device is not opened)");
		else if (d->open_err == ENODEV)
			row(NULL, "not opened: libibverbs does not list it (no provider for it, or another interface)");
		else
			row(NULL, "not opened: %s", strerror(d->open_err));
	}

	/* the cable */
	if (d->sim) {
		row("cable", "simulated: the other end is %s", d->peer_uuid[0] ? d->peer_uuid : "?");
	} else if (d->soft) {
		row("cable", "peer %s (software cable %s)", d->present ? "present" : "ABSENT",
		    d->soft_cable[0] ? d->soft_cable : "?");
	} else {
		char lk[96] = "", pn[96] = "", vn[64];

		if (d->have_xd && d->tx_lanes)
			snprintf(lk, sizeof(lk), ", link %d x %s out, %d x %s in", d->tx_lanes, d->tx_speed, d->rx_lanes,
				 d->rx_speed);
#ifdef __linux__
		else if (d->have_ctx_pos && d->ctx_pos.link_speed)
			snprintf(lk, sizeof(lk), ", link %u x %u Gb/s", d->ctx_pos.link_width, d->ctx_pos.link_speed);
#endif
		if (d->peer_vendor_name[0])
			snprintf(pn, sizeof(pn), ", %s", clean(d->peer_vendor_name, vn, sizeof(vn)));
		row("cable", "peer %s%s%s", d->present ? "present" : "ABSENT", pn, lk);
		if (opt.verbose && d->peer_name[0])
			row(NULL, "peer host %s", clean(d->peer_name, b, sizeof(b)));
	}
	if (d->local_uuid[0] || d->peer_uuid[0])
		row(NULL, "local domain %s  peer domain %s", d->local_uuid[0] ? d->local_uuid : "?",
		    d->peer_uuid[0] ? d->peer_uuid : "?");
	if (d->pci[0]) {
		const char *vw = vendor_word(d->pci_vendor);
		snprintf(b, sizeof(b), "%s %s (%04x:%04x)", vw ? vw : "vendor",
			 d->tb_generation >= 4 ? "USB4 host router" : "Thunderbolt host interface", d->pci_vendor,
			 d->pci_device);
		row(NULL, "controller %s, %s, power %s%s%s%s", b, d->ctl_state, d->power[0] ? d->power : "?",
		    d->power_control[0] ? " (runtime control " : "", d->power_control, d->power_control[0] ? ")" : "");
	} else if (d->soft) {
		row(NULL, "controller none (a software cable inside this host)%s%s", strcmp(d->ctl_state, "ok") &&
		    strcmp(d->ctl_state, "none") ? ", " : "", strcmp(d->ctl_state, "ok") && strcmp(d->ctl_state, "none") ?
		    d->ctl_state : "");
	} else if (strcmp(d->ctl_state, "none")) {
		row(NULL, "controller %s", d->ctl_state);
	}
#ifdef __APPLE__
	if (d->have_ext) {
		row(NULL, "controller Apple silicon, kernel extension %s (interface %lld), channel 0 %s%s%s", d->ext_version,
		    d->ext_abi, ext_state_name(d->ext_state[0]), d->ext_channels > 1 ? ", channel 1 " : "",
		    d->ext_channels > 1 ? ext_state_name(d->ext_state[1]) : "");
		if (d->ext_untested == 1)
			row(NULL, "the extension says this macOS is not one it was tried on: please report the result");
	}
#endif
	if (d->have_ar && (d->ar_level || opt.verbose || d->ar_mark)) {
		char last[48] = "never reset";
		if (d->ar_since_ms >= 0)
			snprintf(last, sizeof(last), "last reset %lld s ago", d->ar_since_ms / 1000);
		row(NULL, "automatic reset %d (%s), state %s, mark %d, %s", d->ar_level,
		    d->ar_level == 2 ? "run by the module" : d->ar_level == 1 ? "asked for only" : "off", d->ar_state,
		    d->ar_mark, last);
	}
#ifdef __linux__
	if (opt.verbose && d->have_ctx_pos) {
		static const char *const io[] = { "none", "identity", "translated", "software" };
		row(NULL, "host interface: %u rings, wire hops up to %u out and %u in, IOMMU %s, peer %04x:%04x",
		    d->ctx_pos.ring_count, d->ctx_pos.max_hop_out, d->ctx_pos.max_hop_in,
		    d->ctx_pos.iommu < 4 ? io[d->ctx_pos.iommu] : "?", d->ctx_pos.peer_vendor, d->ctx_pos.peer_device);
	}
#endif

	/* the position's policy */
	if (!d->sim) {
		char you[32] = "";
#ifdef __linux__
		if (d->have_ctx_pos)
			snprintf(you, sizeof(you), " (this process: %u)", d->ctx_pos.trust_max);
#endif
		if (d->keep_paths >= 0)
			row("policy", "keep paths %d  send first %d  lanes max %d  keep one %d  restart tx %d  trust max %d%s",
			    d->keep_paths, d->send_first, d->lanes_max, d->keep_one, d->restart_tx, d->trust_max, you);
		else
			row("policy", "trust max %d", d->trust_max);
		if (opt.verbose && d->keep_paths >= 0) {
			row(NULL, "keep paths %d: %s", d->keep_paths, d->keep_paths ? "a drained lane outlives its owner, "
			    "for the next process to adopt" : "a lane goes with its owner");
			row(NULL, "send first %d: %s", d->send_first, d->send_first ? "this end may send a lane's first frame" :
			    "this end never sends a lane's first frame: the peer speaks first (AMD routers)");
			if (d->lanes_max == 1 && d->pci_vendor == 0x1022)
				row(NULL, "lanes max 1: one ring pair per cable on AMD (a second, made while the first runs, "
				    "was seen to wedge the router); root may raise it");
			else
				row(NULL, "lanes max %d: %s", d->lanes_max, d->lanes_max ? "the most ring pairs this position "
				    "holds at once" : "no cap");
			row(NULL, "keep one %d: %s", d->keep_one, d->keep_one ? "at a release, only the lowest-hop lane is kept "
			    "toward a peer that does not keep its receive ring" : "every drained lane is kept");
			row(NULL, "restart tx %d: %s", d->restart_tx, d->restart_tx ? "at an adoption the transmit ring is "
			    "enabled anew toward a peer with a new receive ring" : "the transmit ring is adopted as it is");
			row(NULL, "trust max %d: the highest level an ordinary process may ask (0: the kernel writes every "
			    "descriptor; 1: the process writes descriptor addresses; 2: and the ring registers)", d->trust_max);
		}
	}

	/* the lanes */
	if (d->lanes_err[0])
		row("lanes", "not read: %s", d->lanes_err);
#ifdef __APPLE__
	else if (!d->nlanes && !d->have_ext)	/* on a Mac the extension's channels below are the lanes */
#else
	else if (!d->nlanes)
#endif
		row("lanes", "none");
	for (int i = 0; i < d->nlanes; i++)
		text_lane(i ? NULL : "lanes", &d->lane[i]);
#ifdef __APPLE__
	if (d->have_ext)
		for (int ch = 0; ch < 2; ch++)
			if (d->ext_state[ch] >= 0)
				row(ch ? NULL : "lanes", "channel %d %s, transmit pending %lld (at the last update)", ch,
				    ext_state_name(d->ext_state[ch]), d->ext_pending[ch]);
#endif
	if (d->have_dma && opt.verbose)
		row("dma", "64-bit addresses (above 4 GiB): %u of %u lanes, %d regions (ring addresses are not exposed by "
		    "the module)", d->dma_high_lanes, d->dma_lanes, d->dma_high_mrs);
	if (opt.verbose && d->node_path[0])
		row("node", "%s (%s), module interface %d", d->node_path, d->node_mode, d->abi);
	text_problems(d->prob, d->nprob, 0);
}

#ifdef __APPLE__
/* The provider's version as the port's library says it (a device's fw_ver): the library, not this program, holds it. */
static const char *library_provider_version(void)
{
	for (int i = 0; i < ndevs; i++)
		if (devs[i].opened && devs[i].attr.orig_attr.fw_ver[0])
			return devs[i].attr.orig_attr.fw_ver;
	for (int i = 0; i < ndevs; i++)
		if (devs[i].fw_ver[0])
			return devs[i].fw_ver;
	return NULL;
}
#endif

static void print_text(int status, const char *summary)
{
#ifdef __linux__
	char a[64];
#endif

	printf("%s %s on %s\n", TOOL, RDMANY_RELEASE_VERSION,
#ifdef __APPLE__
	       "macOS"
#else
	       "Linux"
#endif
	);
	for (int i = 0; i < ndevs; i++) {
		putchar('\n');
		text_dev(&devs[i]);
	}
	putchar('\n');
	printf("versions\n");
#ifdef __APPLE__
	/* on a Mac the provider is part of the port's library, which says its version as each device's fw_ver */
	row("provider", "rdmany %s (in the library, which does not say its header version); this program is built for "
	    "extension interface %u", library_provider_version() ? library_provider_version() : "?", RTBM_ABI);
#else
	if (RDMANY_SYS_ABI_MIN == RDMANY_SYS_ABI_MAX)
		snprintf(a, sizeof(a), "module interface %d", RDMANY_SYS_ABI_MIN);
	else
		snprintf(a, sizeof(a), "module interfaces %d to %d", RDMANY_SYS_ABI_MIN, RDMANY_SYS_ABI_MAX);
	row("provider", "rdmany %s, header version %u, %s (linked into this program)", RDMANY_RELEASE_VERSION,
	    RDMANY_HDR_VERSION_VALUE, a);
#endif
#ifdef __linux__
	row("libibverbs", "rdma-core %s, provider generation %d (linked into this program)", PACKAGE_VERSION,
	    IBVERBS_PABI_VERSION);
	if (env.loaded) {
		const char *works = env.abi == -1 ? "interface not read" : env.abi == -2 ? "the devices differ" :
				    env.abi >= RDMANY_SYS_ABI_MIN && env.abi <= RDMANY_SYS_ABI_MAX ?
				    "works with this provider" : "DOES NOT work with this provider";
		snprintf(a, sizeof(a), "%d", env.abi);
		row("module", "rdmany_tb %s, srcversion %s, interface %s: %s", env.version[0] ? env.version : "?",
		    env.srcversion[0] ? env.srcversion : "?", env.abi >= 0 ? a : "?", works);
		if (opt.verbose && env.params[0])
			row(NULL, "parameters %s", env.params);
	} else {
		row("module", "rdmany_tb not loaded");
	}
	if (env.sys_lib)
		row("system", "libibverbs %s in %s, generation %d: %s", env.sys_lib_version[0] ? env.sys_lib_version : "?",
		    env.sys_lib_dir, env.sys_gen,
		    !strcmp(env.sys_load, "installed") ? "loads the provider (installed)" :
		    !strcmp(env.sys_load, "RDMAV_DRIVERS") ? "loads the provider through RDMAV_DRIVERS (this shell)" :
		    "does not load the provider");
	else
		row("system", "no libibverbs installed");
#endif
#ifdef __APPLE__
	row("libibverbs", "rdma-core %s, ported (linked into this program)", PACKAGE_VERSION);
	if (env.loaded)
		row("extension", "rdmany_tb %s, interface %d: %s", env.version[0] ? env.version : "?", env.abi,
		    env.abi == (int)RTBM_ABI ? "works with this library" : "DOES NOT work with this library");
	else
		row("extension", "no lane service in the registry");
#endif
	if (nwarn) {
		int shown = 0;
		for (int i = 0; i < nwarn; i++)
			shown += warn[i].cls || opt.verbose;
		if (shown) {
			printf("environment\n");
			text_problems(warn, nwarn, 1);
		}
	}
	printf("status       %d %s%s%s\n", status, class_name(status), summary[0] ? ": " : "", summary);
}

static void print_json(int status, const char *summary)
{
	jbegin(NULL, 0);
	jstr("tool", TOOL);
	jstr("release", RDMANY_RELEASE_VERSION);
#ifdef __APPLE__
	jstr("system", "macos");
#else
	jstr("system", "linux");
#endif
	jbegin("status", 0);
	jint("code", status);
	jstr("class", class_name(status));
	jstr("summary", summary);
	jend(0);
	jbegin("versions", 0);
	jbegin("provider", 0);
#ifdef __APPLE__
	jstr("version", library_provider_version());
	jnull("header_version");
	jbool("linked_into_this_program", 0);
	jint("extension_interface", RTBM_ABI);
#else
	jstr("version", RDMANY_RELEASE_VERSION);
	jint("header_version", RDMANY_HDR_VERSION_VALUE);
	jbool("linked_into_this_program", 1);
	jint("module_interface_min", RDMANY_SYS_ABI_MIN);
	jint("module_interface_max", RDMANY_SYS_ABI_MAX);
#endif
	jend(0);
	jbegin("libibverbs", 0);
	jstr("version", PACKAGE_VERSION);
#ifdef __linux__
	jint("generation", IBVERBS_PABI_VERSION);
#endif
	jend(0);
#ifdef __linux__
	jbegin("module", 0);
	jbool("loaded", env.loaded);
	jstr("version", env.version[0] ? env.version : NULL);
	jstr("srcversion", env.srcversion[0] ? env.srcversion : NULL);
	if (env.abi >= 0)
		jint("interface", env.abi);
	else
		jnull("interface");
	jbool("compatible", env.abi >= RDMANY_SYS_ABI_MIN && env.abi <= RDMANY_SYS_ABI_MAX);
	jstr("parameters", env.params[0] ? env.params : NULL);
	jend(0);
	jbegin("system_libibverbs", 0);
	jbool("installed", env.sys_lib);
	jstr("version", env.sys_lib_version[0] ? env.sys_lib_version : NULL);
	jstr("directory", env.sys_lib ? env.sys_lib_dir : NULL);
	jint("generation", env.sys_gen);
	jstr("provider_loaded", env.sys_load[0] ? env.sys_load : NULL);
	jend(0);
#endif
#ifdef __APPLE__
	jbegin("extension", 0);
	jbool("loaded", env.loaded);
	jstr("version", env.version[0] ? env.version : NULL);
	jint("interface", env.abi);
	jbool("compatible", env.abi == (int)RTBM_ABI);
	jend(0);
#endif
	jend(0);
	jbegin("environment", 0);
#ifdef __linux__
	if (env.memlock_known) {
		if (env.memlock_cur == RLIM_INFINITY)
			jnull("memlock_soft");
		else
			jint("memlock_soft", (long long)env.memlock_cur);
		if (env.memlock_max == RLIM_INFINITY)
			jnull("memlock_hard");
		else
			jint("memlock_hard", (long long)env.memlock_max);
		jbool("cap_ipc_lock", env.cap_ipc_lock);
	}
#endif
	jprobs("warnings", warn, nwarn);
	jend(0);
	jbegin("devices", 1);
	for (int i = 0; i < ndevs; i++)
		json_dev(&devs[i]);
	jend(1);
	jend(0);
	putchar('\n');
}

/* ---- arguments and the run ------------------------------------------------------------------ */

static void usage(FILE *f)
{
	fprintf(f,
		"usage: " TOOL " [-v] [-n] [--json | -q] [[-d] <device> ...]\n"
		"\n"
		"Everything about the rdma-anywhere devices (provider rdmany) in one place: the device as verbs sees it,\n"
		"its cable and controller, the position's policy, the lanes, the versions, and the environment, each\n"
		"problem with its remedy. Read-only: it claims no lane, makes no queue pair, sends nothing; it opens\n"
		"each device for a few milliseconds (not with -n). No privilege is needed.\n"
		"\n"
		"  -d, --device <name>  only this device (repeatable; a bare name does the same); default: all of ours\n"
		"  -v, --verbose        every limit, the policies explained, the peer's host name, the raw counts\n"
		"  -n, --no-open        never open a device: what sysfs says only (no limits)\n"
		"  -j, --json           JSON for scripts (the same facts; the host name only with -v)\n"
		"  -q, --quiet          print nothing: the exit status alone\n"
		"  -V, --version        the release\n"
		"  -h, --help           this text\n"
		"\n"
		"Exit status: the most severe class found, when several apply.\n"
		"  0  healthy: every device has a peer, its controller is judged ok, provider and module work together\n"
		"  1  environment: a warning only (locked-memory limit, the system's libibverbs not loading the provider)\n"
		"  2  no peer: a cable with no host at its other end\n"
		"  3  controller: suspect, stuck, a stalled lane (a wedged ring), a reset mark or a reset under way,\n"
		"     a lane lost with frames pending\n"
		"  4  incompatible: the provider and the module (extension) speak different interfaces, or this user\n"
		"     cannot open a device\n"
		"  5  absent: no module (extension), no device, or no device of that name\n"
		"  64 usage\n");
}

static int want(const char *name)
{
	if (!opt.nnames)
		return 1;
	for (int i = 0; i < opt.nnames; i++)
		if (!strcmp(opt.names[i], name))
			return 1;
	return 0;
}

static void collect(void)
{
	struct ibv_device **list = NULL;
	int listed = 0;

#ifdef __linux__
	int n;

	linux_roots();
	linux_module();
	linux_limits();
	linux_system_lib();
	n = linux_list();
	listed = n;
	ndevs = 0;
	for (int i = 0; i < n; i++)
		if (want(devs[i].name))
			devs[ndevs++] = devs[i];
	for (int i = 0; i < ndevs; i++)
		linux_dev(&devs[i]);
	if (!opt.no_open && ndevs && env.uverbs) {
		list = ibv_get_device_list(NULL);
		for (int i = 0; i < ndevs; i++)
			verbs_view(list, &devs[i]);
		if (list)
			ibv_free_device_list(list);
	}
	for (int i = 0; i < ndevs; i++)
		if (devs[i].abi >= 0)
			env.abi = env.abi == -1 || env.abi == devs[i].abi ? devs[i].abi : -2;
#endif
#ifdef __APPLE__
	darwin_extension();
	list = ibv_get_device_list(&listed);
	ndevs = 0;
	for (int i = 0; list && list[i] && ndevs < MAX_DEVS; i++) {
		struct dev_view *d = &devs[ndevs];

		if (!want(ibv_get_device_name(list[i])))
			continue;
		memset(d, 0, sizeof(*d));
		snprintf(d->name, sizeof(d->name), "%s", ibv_get_device_name(list[i]));
		darwin_dev(d, list[i]);
		d->present = 1;		/* the port lists a device only while its cable is there */
		d->present_known = 1;
		if (!opt.no_open)
			verbs_view(list, d);
		ndevs++;
	}
	if (list)
		ibv_free_device_list(list);
#endif
	for (int i = 0; i < opt.nnames; i++) {
		int found = 0;
		for (int j = 0; j < ndevs; j++)
			found |= !strcmp(devs[j].name, opt.names[i]);
		if (!found)
			WARN(C_ABSENT, "unknown-device", listed ? TOOL " with no name lists the devices of rdma-anywhere" :
			     "see the warnings above", "no device of rdma-anywhere is named %s", opt.names[i]);
	}
	environment();
	for (int i = 0; i < ndevs; i++)
		verdict(&devs[i]);
}

int main(int argc, char **argv)
{
	static const struct option longs[] = {
		{ "device", required_argument, NULL, 'd' }, { "verbose", no_argument, NULL, 'v' },
		{ "no-open", no_argument, NULL, 'n' }, { "json", no_argument, NULL, 'j' },
		{ "quiet", no_argument, NULL, 'q' }, { "version", no_argument, NULL, 'V' },
		{ "help", no_argument, NULL, 'h' }, { NULL, 0, NULL, 0 }
	};
	char summary[512] = "";
	int c, status = C_OK;

	while ((c = getopt_long(argc, argv, "d:vnjqVh", longs, NULL)) != -1) {
		switch (c) {
		case 'd':
			if (opt.nnames < MAX_DEVS)
				opt.names[opt.nnames++] = optarg;
			break;
		case 'v': opt.verbose = 1; break;
		case 'n': opt.no_open = 1; break;
		case 'j': opt.json = 1; break;
		case 'q': opt.quiet = 1; break;
		case 'V': printf("%s %s\n", TOOL, RDMANY_RELEASE_VERSION); return 0;
		case 'h': usage(stdout); return 0;
		default: usage(stderr); return C_USAGE;
		}
	}
	for (; optind < argc; optind++)
		if (opt.nnames < MAX_DEVS)
			opt.names[opt.nnames++] = argv[optind];
	if (opt.json && opt.quiet) {
		fprintf(stderr, TOOL ": --json and --quiet exclude each other\n");
		return C_USAGE;
	}

	collect();

	for (int i = 0; i < ndevs; i++) {
		if (devs[i].cls > status)
			status = devs[i].cls;
		if (devs[i].cls) {
			size_t l = strlen(summary);
			snprintf(summary + l, sizeof(summary) - l, "%s%.40s %s", l ? ", " : "", devs[i].name, devs[i].word);
		}
	}
	for (int i = 0; i < nwarn; i++) {
		if (warn[i].cls > status)
			status = warn[i].cls;
		if (warn[i].cls) {
			size_t l = strlen(summary);
			snprintf(summary + l, sizeof(summary) - l, "%s%s", l ? ", " : "", warn[i].code);
		}
	}
	if (opt.json)
		print_json(status, summary);
	else if (!opt.quiet)
		print_text(status, summary);
	fflush(stdout);
	return status;
}
