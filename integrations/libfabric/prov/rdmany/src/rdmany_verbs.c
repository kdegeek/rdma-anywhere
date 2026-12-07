// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_verbs.c - the verbs library the provider rides, opened with dlopen:
 * the distribution's libibverbs with rdma-anywhere's verbs provider on Linux,
 * the ported libibverbs-rdma-anywhere on macOS, or the engine's own verbs
 * front for the simulated cable (FI_RDMANY_VERBS_LIB). Only the calls the
 * engine's minimal front exports are taken; ibv_post_send, ibv_post_recv and
 * ibv_poll_cq are the header's inline calls through the context.
 */
#include "rdmany_fi.h"

#include <ctype.h>
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#ifndef __APPLE__
#include <link.h>
#endif

struct rdfi_verbs rdfi_v;

static pthread_once_t verbs_once = PTHREAD_ONCE_INIT;
static int verbs_status = -FI_ENODATA;

#ifdef __APPLE__
#define RDFI_DEFAULT_VERBS_LIB "libibverbs-rdma-anywhere.1.dylib"
#else
#define RDFI_DEFAULT_VERBS_LIB "libibverbs.so.1"
#endif

static void verbs_load_once(void)
{
	const char *name = rdfi_params.verbs_lib && *rdfi_params.verbs_lib ?
			   rdfi_params.verbs_lib : RDFI_DEFAULT_VERBS_LIB;
	int flags = RTLD_NOW | RTLD_LOCAL;
	void *h;

#if defined(RTLD_DEEPBIND) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
	/* A library other than libibverbs (the engine's own front) must keep
	 * its own ibv_* calls to itself when a libibverbs is also loaded. (Not
	 * in a build under the address or thread sanitizer, whose runtimes
	 * refuse RTLD_DEEPBIND: their tests load no libibverbs beside the
	 * front.) */
	if (!strstr(name, "libibverbs"))
		flags |= RTLD_DEEPBIND;
#endif
	h = dlopen(name, flags);
	if (!h) {
		RDFI_INFO(FI_LOG_CORE, "cannot open the verbs library %s: %s\n",
			  name, dlerror());
		return;
	}

#define TAKE(field, sym)						\
	do {								\
		*(void **)&rdfi_v.field = dlsym(h, sym);		\
		if (!rdfi_v.field) {					\
			RDFI_WARN(FI_LOG_CORE, "%s: no symbol %s\n",	\
				  name, sym);				\
			dlclose(h);					\
			memset(&rdfi_v, 0, sizeof(rdfi_v));		\
			return;						\
		}							\
	} while (0)

	TAKE(get_device_list, "ibv_get_device_list");
	TAKE(free_device_list, "ibv_free_device_list");
	TAKE(get_device_name, "ibv_get_device_name");
	TAKE(open_device, "ibv_open_device");
	TAKE(close_device, "ibv_close_device");
	TAKE(query_device, "ibv_query_device");
	TAKE(query_port, "ibv_query_port");
	TAKE(query_gid, "ibv_query_gid");
	TAKE(alloc_pd, "ibv_alloc_pd");
	TAKE(dealloc_pd, "ibv_dealloc_pd");
	TAKE(reg_mr, "ibv_reg_mr");
	TAKE(dereg_mr, "ibv_dereg_mr");
	TAKE(create_cq, "ibv_create_cq");
	TAKE(destroy_cq, "ibv_destroy_cq");
	TAKE(create_qp, "ibv_create_qp");
	TAKE(destroy_qp, "ibv_destroy_qp");
	TAKE(modify_qp, "ibv_modify_qp");
	TAKE(wc_status_str, "ibv_wc_status_str");
#undef TAKE
	/* which library this is (rdfi_cable_key): looked up in it and what it depends on, never in the process */
	*(void **)&rdfi_v.read_sysfs_file = dlsym(h, "ibv_read_sysfs_file");
	rdfi_v.engine_front = !rdfi_v.read_sysfs_file && dlsym(h, "rdmany_backend_shm");
	rdfi_v.handle = h;
	verbs_status = 0;
	RDFI_INFO(FI_LOG_CORE, "verbs library: %s\n", name);
}

int rdfi_verbs_load(void)
{
	pthread_once(&verbs_once, verbs_load_once);
	return verbs_status;
}

/*
 * The cable's key, for the set-up's proof (rdmany_cm.c), and this end's number. It reimplements the connection
 * manager's two rules: rdmany/cm/rcm_sys_rdmacore.c lines 22-36 and 45-59 (uuid_after, rcm_sys_facts: the device's
 * `position`, "... local <UUID> peer <UUID> ...", gives "<lower UUID>|<higher>", end 1 for the lower) and
 * rdmany/cm/rcm_sys_engine.c lines 25-37 (rcm_sys_facts: "rdmany-sim:<GID 0's byte 14>", end = LID - 1). The key
 * equality row (tests/run-proof-rows.sh soft, key-equal) holds the first to rcm_sys_rdmacore.c's own, byte for byte.
 *
 * The rule follows the library loaded and this end's own device, never anything a peer sends, and neither falls back
 * to the other: through rdma-core (its libibverbs has ibv_read_sysfs_file), `position` only, and a device whose
 * `position` cannot be read has no key; the simulated rule only on the engine's own front (rdmany_backend_shm, no
 * ibv_read_sysfs_file) and only for a device of one of its simulated back ends, which its dev_path names
 * ("rdmany:<back end>:<spec>", rdmany/engine/verbs_front.c, devices_init). An end that is not 1 or 2 has no key either. A
 * device without a key rule is not offered at fi_getinfo (rdfi_key_rule), and refused at domain open.
 */
static int uuid_after(const char *s, const char *word, char out[40])
{
	const char *p = strstr(s, word);
	int n = 0;

	if (!p)
		return -1;
	for (p += strlen(word); *p == ' '; p++)
		;
	while (n < 36 && (isxdigit((unsigned char)*p) || *p == '-'))
		out[n++] = (char)tolower((unsigned char)*p++);
	out[n] = '\0';
	return n == 36 ? 0 : -1;
}

static bool simulated_back_end(const char *dev_path)
{
	static const char *const sims[] = { "rdmany:shm:", "rdmany:sim:", "rdmany:sim-route:", "rdmany:sim-lanes:" };

	for (size_t i = 0; i < sizeof(sims) / sizeof(sims[0]); i++)
		if (!strncmp(dev_path, sims[i], strlen(sims[i])))
			return true;
	return false;
}

static bool uuid_zero(const char *u)
{
	for (; *u; u++)
		if (*u != '0' && *u != '-')
			return false;
	return true;
}

/*
 * The `position` rule's key and end, from the device's attribute, without opening the device. Refused here, and so
 * not offered and not opened (Round 31, S1): a UUID of all zeros at either end, which is how the module writes a peer
 * that gave no identity (hw_tb.c, tb_pos_fill), and on which the key would rest on the other UUID alone; and equal
 * UUIDs, whose two ends would both be end 2 and every set-up between them refused as from this same end. In this the
 * plug-in is stricter than rdmany/cm/rcm_sys_rdmacore.c (lines 53-56), until that file's owner does the same.
 */
static int position_key(struct ibv_device *dev, char key[RDFI_KEY_MAX], unsigned int *end, char *why, size_t wlen)
{
	const char *dir = rdfi_test_position_dir();
	char buf[512], local[40], peer[40];
	int lower;

	if (rdfi_v.read_sysfs_file(dir ? dir : dev->ibdev_path,
				   rdfi_test_hide_position() ? "position-hidden" : "position", buf, sizeof(buf)) <= 0)
		return snprintf(why, wlen, "its attribute `position` cannot be read (%s)", dir ? dir : dev->ibdev_path), -1;
	if (uuid_after(buf, " local ", local) || uuid_after(buf, " peer ", peer))
		return snprintf(why, wlen, "its `position` names no local and peer domain UUIDs"), -1;
	if (!rdfi_test_no_uuid_check() && (uuid_zero(local) || uuid_zero(peer)))
		return snprintf(why, wlen, "its `position` names an all-zero domain UUID at its %s end%s",
				uuid_zero(local) ? "own" : "far",
				uuid_zero(local) ? "" : " (a peer that gave no identity)"), -1;
	if (!rdfi_test_no_uuid_check() && !strcmp(local, peer))
		return snprintf(why, wlen, "its `position` names the same domain UUID at both ends"), -1;
	lower = strcmp(local, peer) < 0;
	snprintf(key, RDFI_KEY_MAX, "%s|%s", lower ? local : peer, lower ? peer : local);
	*end = lower ? 1 : 2;
	return 0;
}

/* Whether the device has a key rule, told without opening it (fi_getinfo offers no other device, rdmany_init.c):
 * through rdma-core a `position` that gives a key; on the engine's own front a device of a simulated back end (its end
 * is read at domain open, from its LID). 0, or -1 with why not. */
int rdfi_key_rule(struct ibv_device *dev, char *why, size_t wlen)
{
	char key[RDFI_KEY_MAX];
	unsigned int e;

	if (rdfi_v.read_sysfs_file)
		return position_key(dev, key, &e, why, wlen);
	if (rdfi_v.engine_front && simulated_back_end(dev->dev_path))
		return 0;
	return snprintf(why, wlen, "neither rdma-core's libibverbs (a device's `position`) nor a device of the engine's "
			"simulated back ends (this one is %.80s)", dev->dev_path), -1;
}

int rdfi_cable_key(struct ibv_device *dev, struct ibv_context *ctx, char key[RDFI_KEY_MAX], uint8_t *end,
		   const char **rule, char *why, size_t wlen)
{
	unsigned int e;
	char *sep;

	if (rdfi_v.read_sysfs_file) {
		if (position_key(dev, key, &e, why, wlen))
			return -1;
		*rule = "position";
	} else if (rdfi_v.engine_front && simulated_back_end(dev->dev_path)) {
		struct ibv_port_attr pa;
		union ibv_gid g;

		memset(&pa, 0, sizeof(pa));
		if (rdfi_v.query_gid(ctx, 1, 0, &g) || rdfi_v.query_port(ctx, 1, &pa) || !pa.lid)
			return snprintf(why, wlen, "its GID 0 or its LID cannot be read"), -1;
		snprintf(key, RDFI_KEY_MAX, "rdmany-sim:%u", g.raw[14]);
		e = (unsigned int)pa.lid - 1;
		*rule = "simulated";
	} else {
		return rdfi_key_rule(dev, why, wlen);
	}
	if (e != 1 && e != 2)
		return snprintf(why, wlen, "its end of the cable is %u, not 1 or 2 (the engine's simulation: ports 1 and 2, "
				"RDMANY_SIM_GROUP=1,2)", e), -1;
	*end = (uint8_t)e;
	if (rdfi_test_key_alter() && (sep = strpbrk(key, "|:")))
		*sep = '/';
	return 0;
}

/*
 * Whether automatic multi-cable link aggregation is active in this process:
 *   - FI_RDMANY_JOIN is not "off" (default: "auto")
 *   - RDMANY_JOIN and RDMANY_JOIN are not "off"
 *   - RDMANY_JOIN_DEVICES is unset (manual join takes precedence)
 *   - FI_RDMANY_DEVICES does not pin a single device
 */
bool rdfi_auto_join_enabled(void)
{
	const char *v;

	if (rdfi_params.join && !strcmp(rdfi_params.join, "off"))
		return false;
	if ((v = getenv("RDMANY_JOIN")) && !strcmp(v, "off"))
		return false;
	if ((v = getenv("RDMANY_JOIN")) && !strcmp(v, "off"))
		return false;
	if ((v = getenv("RDMANY_JOIN_DEVICES")) && *v)
		return false;
	if (rdfi_params.devices && *rdfi_params.devices) {
		const char *p = rdfi_params.devices;
		int cnt = 0;

		while (*p) {
			const char *end = strchr(p, ',');
			size_t len = end ? (size_t)(end - p) : strlen(p);

			if (len > 0)
				cnt++;
			if (!end)
				break;
			p = end + 1;
		}
		if (cnt <= 1)
			return false;
	}
	return true;
}

/*
 * Enumerate all local rdmany devices with valid cable keys via their `position` attribute (Linux sysfs / Darwin
 * IOKit), NEVER opening a device or claiming any lane. Returns the count written into out[0..max-1].
 */
int rdfi_list_cables(struct rdfi_cable *out, int max)
{
	struct ibv_device **list;
	int n, i, found = 0;

	if (!out || max <= 0 || !rdfi_v.read_sysfs_file || !rdfi_v.get_device_list)
		return 0;
	list = rdfi_v.get_device_list(&n);
	if (!list)
		return 0;
	for (i = 0; i < n && found < max; i++) {
		const char *name = rdfi_v.get_device_name(list[i]);
		char key[RDFI_KEY_MAX], why[128];
		unsigned int end = 0;
		char *sep;
		bool dup = false;

		if (!name || strlen(name) >= RDFI_DEVNAME_MAX || !rdfi_device_wanted(name))
			continue;
		if (position_key(list[i], key, &end, why, sizeof(why)))
			continue;
		if (end != 1 && end != 2)
			continue;
		if (rdfi_test_key_alter() && (sep = strpbrk(key, "|:")))
			*sep = '/';
		for (int j = 0; j < found; j++)
			if (!strcmp(out[j].key, key))
				dup = true;
		if (dup)
			continue;
		snprintf(out[found].devname, sizeof(out[found].devname), "%s", name);
		snprintf(out[found].key, sizeof(out[found].key), "%s", key);
		out[found].end = (uint8_t)end;
		found++;
	}
	rdfi_v.free_device_list(list);
	return found;
}

/* rdmanydv_qp_reads_status (provider version node RDMANYDV_1): "the owner of
 * this queue pair reads its completion statuses", so its failures go to
 * failed completions, never a process stop (an explicit RDMANY_ON_LINK_LOSS
 * still wins). Found in the library already opened (the ported library on
 * macOS, the engine's front on the simulator), else in our verbs provider
 * that libibverbs loaded, else anywhere in the process. Looked up at the
 * first queue pair, once the provider is loaded. */
static int (*reads_status)(struct ibv_qp *qp);
static int (*qp_failure)(struct ibv_qp *qp);	/* rdmanydv_qp_failure, from the same place */
static int (*set_join_devs)(struct ibv_context *ctx, const char *const *devs, int n);
static pthread_once_t reads_status_once = PTHREAD_ONCE_INIT;

#ifndef __APPLE__
/* the plug-in libibverbs loaded, whatever its rdma-core generation */
static int find_provider(struct dl_phdr_info *info, size_t size, void *data)
{
	(void)size;
	if (info->dlpi_name && strstr(info->dlpi_name, "/librdmany-rdmav")) {
		snprintf(data, PATH_MAX, "%s", info->dlpi_name);
		return 1;
	}
	return 0;
}
#endif

/* One function of the verbs provider, from the library already opened, else our verbs provider that libibverbs
 * loaded, else anywhere in the process. */
static void *provider_sym(const char *sym)
{
	void *f = NULL;

	if (rdfi_v.handle)
		f = dlsym(rdfi_v.handle, sym);
#ifndef __APPLE__
	if (!f) {
		/* libibverbs loads providers RTLD_LOCAL: by name, already loaded */
		void *h = dlopen("librdmany-rdmav59.so", RTLD_NOW | RTLD_NOLOAD);

		if (!h) {
			char path[PATH_MAX] = "";

			dl_iterate_phdr(find_provider, path);
			if (path[0])
				h = dlopen(path, RTLD_NOW | RTLD_NOLOAD);
		}
		if (h)	/* kept: libibverbs keeps the plug-in loaded anyway */
			f = dlsym(h, sym);
	}
#endif
	if (!f)
		f = dlsym(RTLD_DEFAULT, sym);
	return f;
}

static void reads_status_lookup(void)
{
	*(void **)&reads_status = provider_sym("rdmanydv_qp_reads_status");
	*(void **)&qp_failure = provider_sym("rdmanydv_qp_failure");
	*(void **)&set_join_devs = provider_sym("rdmanydv_set_join_devs");
	/* one line each, always (libfabric logs nothing unless FI_LOG_LEVEL is set) */
	if (!reads_status)
		fprintf(stderr, "libfabric provider rdmany: the verbs provider has no rdmanydv_qp_reads_status; queue "
			"pair failures follow RDMANY_ON_LINK_LOSS (abort by default)\n");
	if (!qp_failure)
		fprintf(stderr, "libfabric provider rdmany: the verbs provider has no rdmanydv_qp_failure; a link "
			"failure is reported as a peer's close (a flush, FI_ECANCELED)\n");
}

void rdfi_qp_reads_status(struct ibv_qp *qp)
{
	pthread_once(&reads_status_once, reads_status_lookup);
	if (reads_status)
		(void)reads_status(qp);
}

/* rdmanydv_qp_failure (version node RDMANYDV_1): why the queue pair is in the error state, as the engine recorded it
 * when it failed the queue pair (not failed, its peer's orderly close, or any other cause); -1 without the function.
 * Asked once per connection, at its first failed completion (rdmany_ep.c, wc_failure): not on the data path. */
int rdfi_qp_failure(struct ibv_qp *qp)
{
	pthread_once(&reads_status_once, reads_status_lookup);
	return qp_failure ? qp_failure(qp) : -1;
}

/* Optional rdmanydv_set_join_devs (version node RDMANYDV_1): per-context join or single-device binding.
 * Returns 0 on success, EBUSY if ctx already bound, or ENOSYS if the verbs provider lacks the symbol. */
int rdfi_set_join_devs(struct ibv_context *ctx, const char *const *devs, int n)
{
	pthread_once(&reads_status_once, reads_status_lookup);
	return set_join_devs ? set_join_devs(ctx, devs, n) : ENOSYS;
}
