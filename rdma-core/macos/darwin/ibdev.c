// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * The device list, where no kernel lists RDMA devices.
 *
 * On Linux find_sysfs_devs_nl() asks the kernel over netlink for every RDMA
 * device and makes one struct verbs_sysfs_dev per device; init.c then
 * matches each record against the providers and allocates the device. Here
 * the providers report their devices themselves (verbs_darwin_register(),
 * <infiniband/darwin.h>) and this file makes the same records from their
 * reports, so that everything from matching on is rdma-core's own code.
 *
 * Replaces ibdev_nl.c and util/rdma_nl.c. No kept file calls anything of
 * util/rdma_nl.c; get_copy_on_fork() was called by memory.c only, which is
 * replaced as well (darwin/memory.c).
 *
 * init.c keeps a device across ibv_get_device_list() calls while its new
 * record has the same sysfs_name and ibdev_idx (same_sysfs_dev()). So the
 * layer remembers each device it reported, with the index it gave it: a
 * device keeps index and name while it is reported, and one that went away
 * and came back gets new ones.
 */
#define _GNU_SOURCE
#include <config.h>

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <ccan/list.h>
#include <util/util.h>
#include <rdma/ib_user_verbs.h>
#include <infiniband/driver.h>
#include <infiniband/darwin.h>

#include "../ibverbs.h"
#include "darwin_priv.h"

/*
 * Providers register from constructors, possibly before any initialiser of
 * the library has run: everything here is initialised statically.
 */
#define DARWIN_MAX_PROVIDERS 32

static pthread_mutex_t reg_lock = PTHREAD_MUTEX_INITIALIZER;
static const struct verbs_darwin_ops *reg_ops[DARWIN_MAX_PROVIDERS];
static unsigned int reg_count;

/* A device the layer reports to init.c. */
struct darwin_dev_ent {
	struct list_node entry;
	const struct verbs_darwin_ops *dops;
	struct verbs_darwin_dev dev;	/* the report it was made from */
	char sysfs_name[IBV_SYSFS_NAME_MAX];
	char ibdev_path[IBV_SYSFS_PATH_MAX];
	size_t ibdev_path_len;
	int idx;
	struct timespec created;
	/* Holders of a verbs_darwin_ref, using dev.provider_data */
	unsigned int users;
	bool seen;
	bool retired;
};

static pthread_mutex_t dev_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dev_unused = PTHREAD_COND_INITIALIZER;
static LIST_HEAD(dev_table);
static int next_idx = 1;

/* The reports of one ibv_get_device_list(), all providers together. */
struct darwin_report {
	const struct verbs_darwin_ops *dops;
	struct verbs_darwin_dev dev;
};

struct darwin_scan {
	/* The provider being asked */
	const struct verbs_darwin_ops *dops;
	struct darwin_report *reports;
	size_t num;
	size_t max;
	int err;
};

void verbs_darwin_register(const struct verbs_darwin_ops *dops)
{
	unsigned int i;

	if (!dops || !dops->enumerate) {
		fprintf(stderr, PFX
			"Warning: ignoring a provider without enumerate()\n");
		return;
	}

	pthread_mutex_lock(&reg_lock);
	for (i = 0; i != reg_count; i++)
		if (reg_ops[i] == dops)
			goto out;
	if (reg_count == DARWIN_MAX_PROVIDERS) {
		fprintf(stderr, PFX
			"Warning: too many providers, ignoring one\n");
		goto out;
	}
	reg_ops[reg_count++] = dops;
out:
	pthread_mutex_unlock(&reg_lock);
}

static unsigned int snapshot_providers(const struct verbs_darwin_ops **ops)
{
	unsigned int i, num;

	pthread_mutex_lock(&reg_lock);
	num = reg_count;
	for (i = 0; i != num; i++)
		ops[i] = reg_ops[i];
	pthread_mutex_unlock(&reg_lock);
	return num;
}

/*
 * As at a listing, the providers are asked from a snapshot of the registry,
 * outside its lock: a provider that registered meanwhile is not counted,
 * and none is called with a lock of the layer held.
 */
unsigned int verbs_darwin_fork_answers(unsigned int *yes)
{
	const struct verbs_darwin_ops *ops[DARWIN_MAX_PROVIDERS];
	unsigned int i, num;

	num = snapshot_providers(ops);
	*yes = 0;
	for (i = 0; i != num; i++)
		if (ops[i]->fork_unneeded && ops[i]->fork_unneeded())
			(*yes)++;
	return num;
}

static bool report_is_valid(const struct verbs_darwin_dev *dev)
{
	size_t len = strnlen(dev->name, sizeof(dev->name));

	/* The name goes into paths and into init.c's copies of it. */
	if (len == 0 || len == sizeof(dev->name) || strchr(dev->name, '/'))
		return false;
	return strnlen(dev->modalias, sizeof(dev->modalias)) <
	       sizeof(dev->modalias);
}

static void scan_found(void *arg, const struct verbs_darwin_dev *dev)
{
	struct darwin_scan *scan = arg;
	struct darwin_report *reports;

	if (scan->err || !dev)
		return;
	if (!report_is_valid(dev)) {
		fprintf(stderr, PFX
			"Warning: ignoring a device with an invalid name\n");
		return;
	}

	if (scan->num == scan->max) {
		size_t max = scan->max ? 2 * scan->max : 8;

		reports = realloc(scan->reports, max * sizeof(*reports));
		if (!reports) {
			scan->err = ENOMEM;
			return;
		}
		scan->reports = reports;
		scan->max = max;
	}
	scan->reports[scan->num].dops = scan->dops;
	scan->reports[scan->num].dev = *dev;
	scan->num++;
}

static void ask_provider(struct darwin_scan *scan,
			 const struct verbs_darwin_ops *dops)
{
	size_t first = scan->num;
	int ret;

	scan->dops = dops;
	ret = dops->enumerate(scan_found, scan);
	if (!ret || scan->err)
		return;

	/* A provider that cannot list its devices has none this time. */
	scan->num = first;
	if (getenv("IBV_SHOW_WARNINGS"))
		fprintf(stderr, PFX "Warning: enumerate() failed: %s\n",
			strerror(ret));
}

/*
 * Whether a report describes the device an entry was made for. Everything
 * init.c and alloc_device() take from a record must be unchanged: init.c
 * keeps the device it made from the first record as long as the records
 * compare equal. caps is the layer's own and may change in place.
 */
static bool same_report(const struct verbs_darwin_dev *a,
			const struct verbs_darwin_dev *b)
{
	return !strcmp(a->name, b->name) &&
	       !strcmp(a->modalias, b->modalias) &&
	       a->driver_id == b->driver_id && a->abi_ver == b->abi_ver &&
	       a->node_type == b->node_type && a->node_guid == b->node_guid &&
	       a->num_ports == b->num_ports &&
	       a->provider_data == b->provider_data;
}

static struct darwin_dev_ent *find_entry_locked(const struct darwin_report *r)
{
	struct darwin_dev_ent *e;

	list_for_each(&dev_table, e, entry)
		if (!e->seen && e->dops == r->dops &&
		    same_report(&e->dev, &r->dev))
			return e;
	return NULL;
}

/* Names are unique in the process: the first report of a name wins. */
static bool name_taken_locked(const char *name)
{
	struct darwin_dev_ent *e;

	list_for_each(&dev_table, e, entry)
		if (e->seen && !strcmp(e->dev.name, name))
			return true;
	return false;
}

static void init_entry_locked(struct darwin_dev_ent *e,
			      const struct darwin_report *r,
			      const char *ibdev_path)
{
	memset(e, 0, sizeof(*e));
	e->dops = r->dops;
	e->dev = r->dev;
	e->idx = next_idx;
	next_idx = next_idx == INT_MAX ? 1 : next_idx + 1;
	snprintf(e->sysfs_name, sizeof(e->sysfs_name), "uverbs%d", e->idx);
	strcpy(e->ibdev_path, ibdev_path);
	e->ibdev_path_len = strlen(e->ibdev_path);
	if (clock_gettime(CLOCK_REALTIME, &e->created))
		memset(&e->created, 0, sizeof(e->created));
}

/* Every field ibdev_nl.c fills, and those init.c and device.c read. */
static void fill_record(struct verbs_sysfs_dev *rec,
			const struct darwin_dev_ent *e)
{
	rec->provider_data = e->dev.provider_data;
	rec->flags = VSYSFS_READ_NODE_GUID;
	strcpy(rec->sysfs_name, e->sysfs_name);
	/* No character device: never equal to a real one's number */
	rec->sysfs_cdev = (dev_t)-1;
	strcpy(rec->ibdev_name, e->dev.name);
	strcpy(rec->ibdev_path, e->ibdev_path);
	/*
	 * Left unread when empty, so that match_modalias_device() asks
	 * read_attr() for "device/modalias" and, as upstream for a device
	 * without one, finds nothing.
	 */
	if (e->dev.modalias[0]) {
		strcpy(rec->modalias, e->dev.modalias);
		rec->flags |= VSYSFS_READ_MODALIAS;
	}
	rec->node_guid = e->dev.node_guid;
	rec->driver_id = e->dev.driver_id;
	rec->node_type = e->dev.node_type;
	rec->ibdev_idx = e->idx;
	rec->num_ports = e->dev.num_ports;
	rec->abi_ver = e->dev.abi_ver;
	rec->time_created = e->created;
}

/*
 * records holds one zeroed record per report, spares one zeroed entry per
 * report; what is used is taken out (set to NULL), the rest is the
 * caller's to free.
 */
static void reconcile(const struct darwin_scan *scan, void **records,
		      void **spares, struct list_head *sysfs_list)
{
	char path[IBV_SYSFS_PATH_MAX];
	struct darwin_dev_ent *e, *tmp;
	size_t i, nspare = 0;
	LIST_HEAD(retired);

	pthread_mutex_lock(&dev_lock);
	list_for_each(&dev_table, e, entry)
		e->seen = false;

	for (i = 0; i != scan->num; i++) {
		const struct darwin_report *r = &scan->reports[i];
		struct verbs_sysfs_dev *rec;

		if (name_taken_locked(r->dev.name)) {
			fprintf(stderr, PFX
				"Warning: ignoring a second device named %s\n",
				r->dev.name);
			continue;
		}

		e = find_entry_locked(r);
		if (!e) {
			if (!check_snprintf(path, sizeof(path),
					    "%s/class/infiniband/%s",
					    ibv_get_sysfs_path(), r->dev.name))
				continue;
			e = spares[nspare];
			spares[nspare++] = NULL;
			init_entry_locked(e, r, path);
			list_add_tail(&dev_table, &e->entry);
		}
		e->dev.caps = r->dev.caps;
		e->seen = true;

		rec = records[i];
		records[i] = NULL;
		fill_record(rec, e);
		/*
		 * At the head, as the netlink path adds them: init.c reverses
		 * the order again when it moves them into its device list.
		 */
		list_add(sysfs_list, &rec->entry);
	}

	list_for_each_safe(&dev_table, e, tmp, entry) {
		if (e->seen)
			continue;
		list_del(&e->entry);
		e->retired = true;
		list_add(&retired, &e->entry);
	}

	/*
	 * The provider may free the provider_data of a device it no longer
	 * reports from its next enumerate() on: the read_attr() and
	 * cmd_open() calls already started with it end first.
	 */
	while (!list_empty(&retired)) {
		list_for_each_safe(&retired, e, tmp, entry) {
			if (e->users)
				continue;
			list_del(&e->entry);
			free(e);
		}
		if (!list_empty(&retired))
			pthread_cond_wait(&dev_unused, &dev_lock);
	}
	pthread_mutex_unlock(&dev_lock);
}

static void free_array(void **array, size_t num)
{
	size_t i;

	if (!array)
		return;
	for (i = 0; i != num; i++)
		free(array[i]);
	free(array);
}

/* num separately freed objects: init.c frees each record with free(). */
static void **alloc_array(size_t num, size_t size)
{
	void **array;
	size_t i;

	if (!num)
		return NULL;
	array = calloc(num, sizeof(*array));
	if (!array)
		return NULL;
	for (i = 0; i != num; i++) {
		array[i] = calloc(1, size);
		if (!array[i]) {
			free_array(array, i);
			return NULL;
		}
	}
	return array;
}

/*
 * Called by ibverbs_get_device_list() (init.c) under the device list lock.
 * Returns 0, also with no device; on an error init.c falls back to its
 * scan of /sys, which finds nothing here.
 */
int find_sysfs_devs_nl(struct list_head *tmp_sysfs_dev_list)
{
	const struct verbs_darwin_ops *ops[DARWIN_MAX_PROVIDERS];
	struct darwin_scan scan = {};
	static bool drivers_loaded;
	void **records = NULL;
	void **spares = NULL;
	unsigned int nops, i;
	int ret;

	nops = snapshot_providers(ops);
	if (!nops && !drivers_loaded) {
		/*
		 * On Linux init.c loads the provider plug-ins when a device
		 * the kernel listed has no provider. Here the providers list
		 * the devices: with none registered (none linked in), load the
		 * plug-ins first, once; their constructors register them.
		 */
		drivers_loaded = true;
		load_drivers();
		nops = snapshot_providers(ops);
	}

	for (i = 0; i != nops; i++)
		ask_provider(&scan, ops[i]);
	ret = scan.err;
	if (ret)
		goto out;

	records = alloc_array(scan.num, sizeof(struct verbs_sysfs_dev));
	spares = alloc_array(scan.num, sizeof(struct darwin_dev_ent));
	if (scan.num && (!records || !spares)) {
		ret = ENOMEM;
		goto out;
	}

	reconcile(&scan, records, spares, tmp_sysfs_dev_list);

	/*
	 * As the netlink path: the uverbs ABI is 6, and check_abi_version()
	 * then asks nothing of sysfs.
	 */
	if (!list_empty(tmp_sysfs_dev_list))
		abi_ver = IB_USER_VERBS_ABI_VERSION;
out:
	free_array(records, scan.num);
	free_array(spares, scan.num);
	free(scan.reports);
	return ret;
}

static void take_locked(struct darwin_dev_ent *e, struct verbs_darwin_ref *ref)
{
	e->users++;
	ref->dops = e->dops;
	ref->provider_data = e->dev.provider_data;
	ref->caps = e->dev.caps;
	ref->dev = e;
}

int verbs_darwin_get_by_path(const char *path, const char **rel,
			     struct verbs_darwin_ref *ref)
{
	struct darwin_dev_ent *e;

	pthread_mutex_lock(&dev_lock);
	list_for_each(&dev_table, e, entry) {
		if (strncmp(path, e->ibdev_path, e->ibdev_path_len) ||
		    path[e->ibdev_path_len] != '/')
			continue;
		*rel = path + e->ibdev_path_len;
		take_locked(e, ref);
		pthread_mutex_unlock(&dev_lock);
		return 0;
	}
	pthread_mutex_unlock(&dev_lock);
	return ENOENT;
}

int verbs_darwin_get_by_sysfs_name(const char *sysfs_name,
				   struct verbs_darwin_ref *ref)
{
	struct darwin_dev_ent *e;

	pthread_mutex_lock(&dev_lock);
	list_for_each(&dev_table, e, entry) {
		if (strcmp(e->sysfs_name, sysfs_name))
			continue;
		take_locked(e, ref);
		pthread_mutex_unlock(&dev_lock);
		return 0;
	}
	pthread_mutex_unlock(&dev_lock);
	return ENODEV;
}

int verbs_darwin_get_by_sysfs(const struct verbs_sysfs_dev *sysfs,
			      struct verbs_darwin_ref *ref)
{
	struct darwin_dev_ent *e;

	if (!sysfs)
		return ENODEV;

	pthread_mutex_lock(&dev_lock);
	list_for_each(&dev_table, e, entry) {
		if (e->idx != sysfs->ibdev_idx)
			continue;
		take_locked(e, ref);
		pthread_mutex_unlock(&dev_lock);
		return 0;
	}
	pthread_mutex_unlock(&dev_lock);
	return ENODEV;
}

void verbs_darwin_put(struct verbs_darwin_ref *ref)
{
	struct darwin_dev_ent *e = ref->dev;
	int err = errno;

	if (!e)
		return;

	pthread_mutex_lock(&dev_lock);
	if (!--e->users && e->retired)
		pthread_cond_broadcast(&dev_unused);
	pthread_mutex_unlock(&dev_lock);
	ref->dev = NULL;
	errno = err;
}
