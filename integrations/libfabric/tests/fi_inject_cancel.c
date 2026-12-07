// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * fi_inject_cancel.c - injected sends cancelled at their endpoint's close leave no FI_ECANCELED error entry without a
 * context (rdmany_ep.c, op_report()).
 *
 *   fi_inject_cancel server <directory>   writes its name to <directory>/addr, posts no receive and does not progress,
 *                                         until <directory>/done appears (30 s at most); then closes
 *   fi_inject_cancel client <directory>   injects messages toward the server until its credits are gone and more wait,
 *                                         closes its endpoint with them pending, then reads its CQ's error entries
 *
 * The client's exit status: 0 when its counter counted failed sends (the scenario made cancellations) and no error
 * entry was FI_ECANCELED with a NULL op_context; 1 when such an entry was written; 2 when nothing failed (the scenario
 * made no cancellation: no verdict); 3 on a set-up failure. fi_cq(3) has a failed inject reported with a NULL
 * op_context; fi_cancel(3) takes a context, so a cancellation without one is not reported, and MPICH 5.0.2's
 * MPIDI_OFI_handle_cq_error dereferences the op_context of every FI_ECANCELED entry.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <rdma/fabric.h>
#include <rdma/fi_cm.h>
#include <rdma/fi_domain.h>
#include <rdma/fi_endpoint.h>
#include <rdma/fi_errno.h>

#define INJECTS 400
#define WAIT_MS 30000

static struct fi_info *info;
static struct fid_fabric *fabric;
static struct fid_domain *domain;
static struct fid_av *av;
static struct fid_cq *cq;
static struct fid_cntr *cntr;
static struct fid_ep *ep;

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int fail(const char *what, int ret)
{
	fprintf(stderr, "fi_inject_cancel: %s: %d (%s)\n", what, ret, fi_strerror(-ret));
	return 3;
}

static int setup(void)
{
	struct fi_info *hints = fi_allocinfo();
	struct fi_cq_attr cq_attr = { .format = FI_CQ_FORMAT_CONTEXT, .size = 4096 };
	struct fi_av_attr av_attr = { .type = FI_AV_TABLE };
	struct fi_cntr_attr cntr_attr = { .events = FI_CNTR_EVENTS_COMP };
	int ret;

	if (!hints)
		return fail("fi_allocinfo", -FI_ENOMEM);
	hints->ep_attr->type = FI_EP_RDM;
	hints->caps = FI_MSG;
	hints->mode = FI_CONTEXT | FI_CONTEXT2;
	hints->domain_attr->mr_mode = FI_MR_LOCAL | FI_MR_ENDPOINT | FI_MR_VIRT_ADDR | FI_MR_ALLOCATED | FI_MR_PROV_KEY;
	hints->fabric_attr->prov_name = strdup("rdmany");
	ret = fi_getinfo(FI_VERSION(1, 21), NULL, NULL, 0, hints, &info);
	fi_freeinfo(hints);
	if (ret)
		return fail("fi_getinfo", ret);
	if ((ret = fi_fabric(info->fabric_attr, &fabric, NULL)))
		return fail("fi_fabric", ret);
	if ((ret = fi_domain(fabric, info, &domain, NULL)))
		return fail("fi_domain", ret);
	if ((ret = fi_av_open(domain, &av_attr, &av, NULL)))
		return fail("fi_av_open", ret);
	if ((ret = fi_cq_open(domain, &cq_attr, &cq, NULL)))
		return fail("fi_cq_open", ret);
	if ((ret = fi_cntr_open(domain, &cntr_attr, &cntr, NULL)))
		return fail("fi_cntr_open", ret);
	if ((ret = fi_endpoint(domain, info, &ep, NULL)))
		return fail("fi_endpoint", ret);
	if ((ret = fi_ep_bind(ep, &av->fid, 0)) || (ret = fi_ep_bind(ep, &cq->fid, FI_TRANSMIT | FI_RECV)) ||
	    (ret = fi_ep_bind(ep, &cntr->fid, FI_SEND)))
		return fail("fi_ep_bind", ret);
	if ((ret = fi_enable(ep)))
		return fail("fi_enable", ret);
	return 0;
}

static int path_in(char *out, size_t len, const char *dir, const char *name)
{
	int k = snprintf(out, len, "%s/%s", dir, name);

	return k < 0 || (size_t)k >= len ? -1 : 0;
}

static int server(const char *dir)
{
	char name[256], path[512], tmp[512];
	size_t len = sizeof(name);
	struct stat st;
	long end;
	int ret, fd;

	if ((ret = setup()))
		return ret;
	if ((ret = fi_getname(&ep->fid, name, &len)))
		return fail("fi_getname", ret);
	if (path_in(path, sizeof(path), dir, "addr") || path_in(tmp, sizeof(tmp), dir, "addr.tmp"))
		return 3;
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0 || write(fd, name, len) != (ssize_t)len || close(fd) || rename(tmp, path))
		return fail("writing the name", -errno);
	/* no receive, no progress: what the client sends waits for credits */
	if (path_in(path, sizeof(path), dir, "done"))
		return 3;
	for (end = now_ms() + WAIT_MS; now_ms() < end && stat(path, &st); )
		usleep(10000);
	fi_close(&ep->fid);
	fi_close(&cntr->fid);
	fi_close(&cq->fid);
	fi_close(&av->fid);
	fi_close(&domain->fid);
	fi_close(&fabric->fid);
	fi_freeinfo(info);
	return 0;
}

static int client(const char *dir)
{
	char name[256], path[512];
	struct fi_cq_entry comp[16];
	struct fi_cq_err_entry err;
	fi_addr_t peer;
	unsigned long null_canceled = 0, canceled = 0, others = 0, injected = 0;
	uint64_t failed;
	uint8_t msg[8] = { 0 };
	ssize_t n;
	long end;
	int ret, fd;

	if ((ret = setup()))
		return ret;
	if (path_in(path, sizeof(path), dir, "addr"))
		return 3;
	for (end = now_ms() + WAIT_MS; (fd = open(path, O_RDONLY)) < 0 && now_ms() < end; )
		usleep(10000);
	if (fd < 0)
		return fail("the server's name", -ENOENT);
	n = read(fd, name, sizeof(name));
	close(fd);
	if (n <= 0)
		return fail("reading the server's name", -EIO);
	if (fi_av_insert(av, name, 1, &peer, 0, NULL) != 1)
		return fail("fi_av_insert", -FI_EINVAL);
	/* inject until the server's credits are gone and messages wait on this end: EAGAIN for a while */
	for (end = now_ms() + 10000; injected < INJECTS && now_ms() < end; ) {
		msg[0] = (uint8_t)injected;
		ret = (int)fi_inject(ep, msg, sizeof(msg), peer);
		if (ret == 0) {
			injected++;
			continue;
		}
		if (ret != -FI_EAGAIN)
			return fail("fi_inject", ret);
		(void)fi_cq_read(cq, comp, 16);         /* progress */
	}
	/* the close cancels what waits */
	fi_close(&ep->fid);
	while ((n = fi_cq_read(cq, comp, 16)) > 0 || n == -FI_EAVAIL) {
		if (n != -FI_EAVAIL)
			continue;
		memset(&err, 0, sizeof(err));
		if (fi_cq_readerr(cq, &err, 0) != 1)
			break;
		if (err.err == FI_ECANCELED && !err.op_context)
			null_canceled++;
		else if (err.err == FI_ECANCELED)
			canceled++;
		else
			others++;
	}
	failed = fi_cntr_readerr(cntr);
	printf("fi_inject_cancel: %lu injected; %llu sends failed (the counter); error entries: %lu FI_ECANCELED with no "
	       "context, %lu FI_ECANCELED with one, %lu other\n", injected, (unsigned long long)failed, null_canceled,
	       canceled, others);
	if (path_in(path, sizeof(path), dir, "done") || (fd = open(path, O_WRONLY | O_CREAT, 0600)) < 0)
		return 3;
	close(fd);
	fi_close(&cntr->fid);
	fi_close(&cq->fid);
	fi_close(&av->fid);
	fi_close(&domain->fid);
	fi_close(&fabric->fid);
	fi_freeinfo(info);
	if (null_canceled)
		return 1;
	return failed ? 0 : 2;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "server"))
		return server(argv[2]);
	if (argc == 3 && !strcmp(argv[1], "client"))
		return client(argv[2]);
	fprintf(stderr, "usage: fi_inject_cancel server|client <directory>\n");
	return 3;
}
