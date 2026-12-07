// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_mux_client.c - client side of the pure-userspace multi-rank MPI cable
 * mux (rdmany-ofi-mux), compiled into librdmany-fi.so.
 *
 * When bypassed (FI_RDMANY_MUX=off, or FI_RDMANY_MUX=auto with <= 1 local rank
 * and direct cable claim succeeding), none of the data-path functions in this
 * file are ever called: the direct verbs fast path runs with 0 ns overhead.
 *
 * When active, each local rank connects to the per-UID scoped rdmany-muxd
 * helper over a Unix domain socket, receives an anonymous/unlinked POSIX SHM
 * SPSC ring pair via SCM_RIGHTS, gets its own unique virtual port (or honors an
 * explicitly requested FI_SOCKADDR_IN port), and reuses libfabric's util SRX,
 * CQ, counter, and AV (including cross-OS FI_SOCKADDR_IN normalization).
 */
#include "rdmany_fi.h"
#include "rdmany_mux.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <crt_externs.h>
#define RDFI_ENVIRON (*_NSGetEnviron())
#else
extern char **environ;
#define RDFI_ENVIRON environ
#endif

_Static_assert((unsigned)RDFI_MUX_F_TAGGED == (unsigned)RDFI_F_TAGGED, "tagged flag mismatch");
_Static_assert((unsigned)RDFI_MUX_F_DATA == (unsigned)RDFI_F_DATA, "data flag mismatch");
_Static_assert((unsigned)RDFI_MUX_F_ACK_DELIVERY == (unsigned)RDFI_F_ACK_DELIVERY, "ack delivery flag mismatch");
_Static_assert((unsigned)RDFI_MUX_F_ACK_MATCH == (unsigned)RDFI_F_ACK_MATCH, "ack match flag mismatch");

/* ---- mode & local-rank detection ----------------------------------------- */

static int parse_positive_env(const char *name)
{
	const char *v = getenv(name);
	char *end = NULL;
	long n;

	if (!v || !*v)
		return 0;
	n = strtol(v, &end, 10);
	if (end == v || n <= 0 || n > INT_MAX)
		return 0;
	return (int)n;
}

static int detect_mpi_local_size(void)
{
	static const char *const vars[] = {
		"PMI_LOCAL_SIZE",
		"OMPI_COMM_WORLD_LOCAL_SIZE",
		"PMIX_LOCAL_SIZE",
		"SLURM_NTASKS_PER_NODE",
		"MPI_LOCALNRANKS",
		"MV2_COMM_WORLD_LOCAL_SIZE",
	};
	int best = 0;

	for (size_t i = 0; i < sizeof(vars) / sizeof(vars[0]); i++) {
		int n = parse_positive_env(vars[i]);

		if (n > best)
			best = n;
	}
	return best;
}

enum rdfi_mux_decision rdfi_mux_mode(void)
{
	const char *m = rdfi_params.mux;

	if (m && *m) {
		if (!strcmp(m, "off") || !strcmp(m, "0") || !strcmp(m, "false") || !strcmp(m, "no"))
			return RDFI_MUX_DEC_OFF;
		if (!strcmp(m, "on") || !strcmp(m, "1") || !strcmp(m, "true") || !strcmp(m, "yes"))
			return RDFI_MUX_DEC_ON;
	}
	if (detect_mpi_local_size() > 1)
		return RDFI_MUX_DEC_ON;
	return RDFI_MUX_DEC_AUTO;
}

/* ---- Unix socket connect & race-free auto-spawn -------------------------- */

static int unix_try_connect(const char *sock_path)
{
	struct sockaddr_un su;
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;
	rdfi_mux_set_cloexec(fd);
	rdfi_mux_set_nosigpipe(fd);

	memset(&su, 0, sizeof(su));
	su.sun_family = AF_UNIX;
	snprintf(su.sun_path, sizeof(su.sun_path), "%s", sock_path);

	if (connect(fd, (struct sockaddr *)&su, sizeof(su)) != 0) {
		int err = errno;

		close(fd);
		return -err;
	}
	if (rdfi_mux_check_peer_uid(fd) != 0) {
		close(fd);
		return -EACCES;
	}
	return fd;
}

static int find_muxd_and_paths(char *muxd_path, size_t muxd_sz,
			       char *prov_dir, size_t prov_sz,
			       char *lf_path, size_t lf_sz)
{
	Dl_info dli;

	muxd_path[0] = '\0';
	prov_dir[0] = '\0';
	lf_path[0] = '\0';

	if (dladdr((void *)&rdfi_prov, &dli) && dli.dli_fname && dli.dli_fname[0]) {
		const char *slash = strrchr(dli.dli_fname, '/');

		if (slash) {
			size_t dlen = (size_t)(slash - dli.dli_fname);

			if (dlen < prov_sz) {
				memcpy(prov_dir, dli.dli_fname, dlen);
				prov_dir[dlen] = '\0';
			}
		}
	}

	if (rdfi_params.mux_bin && rdfi_params.mux_bin[0]) {
		if (!strchr(rdfi_params.mux_bin, '/')) {
			RDFI_WARN(FI_LOG_DOMAIN,
				  "FI_RDMANY_MUX_BIN must include a directory path: %s\n",
				  rdfi_params.mux_bin);
			return -FI_EINVAL;
		}
		snprintf(muxd_path, muxd_sz, "%s", rdfi_params.mux_bin);
	} else if (prov_dir[0]) {
		snprintf(muxd_path, muxd_sz, "%.*s/rdmany-muxd",
			 (int)(muxd_sz > 16 ? muxd_sz - 16 : 0), prov_dir);
	} else {
		RDFI_WARN(FI_LOG_DOMAIN,
			  "cannot locate rdmany-muxd binary (set FI_RDMANY_MUX_BIN=/path/to/rdmany-muxd)\n");
		return -FI_ENOENT;
	}

	if (dladdr((void *)&fi_getinfo, &dli) && dli.dli_fname && dli.dli_fname[0])
		snprintf(lf_path, lf_sz, "%s", dli.dli_fname);

	return 0;
}

static char **build_child_env(const char *prov_dir)
{
	char **src = RDFI_ENVIRON;
	size_t n = 0, out_n = 0;
	bool has_prov_path = false;
	char **envp;

	if (src) {
		while (src[n])
			n++;
	}
	envp = calloc(n + 4, sizeof(*envp));
	if (!envp)
		return NULL;

	for (size_t i = 0; i < n; i++) {
		if (!strncmp(src[i], "FI_RDMANY_MUX=", 14))
			continue;
		if (!strncmp(src[i], "FI_PROVIDER_PATH=", 17))
			has_prov_path = true;
		envp[out_n] = strdup(src[i]);
		if (!envp[out_n])
			goto fail;
		out_n++;
	}

	envp[out_n] = strdup("FI_RDMANY_MUX=off");
	if (!envp[out_n])
		goto fail;
	out_n++;

	if (!has_prov_path && prov_dir && prov_dir[0]) {
		size_t l = strlen("FI_PROVIDER_PATH=") + strlen(prov_dir) + 1;
		char *s = malloc(l);

		if (!s)
			goto fail;
		snprintf(s, l, "FI_PROVIDER_PATH=%s", prov_dir);
		envp[out_n++] = s;
	}
	envp[out_n] = NULL;
	return envp;

fail:
	for (size_t i = 0; i < out_n; i++)
		free(envp[i]);
	free(envp);
	return NULL;
}

static void free_child_env(char **envp)
{
	if (!envp)
		return;
	for (size_t i = 0; envp[i]; i++)
		free(envp[i]);
	free(envp);
}

static int spawn_muxd(const char *devname, const char *sock_path, const char *lock_path)
{
	char muxd_path[PATH_MAX], prov_dir[PATH_MAX], lf_path[PATH_MAX];
	char port_str[16], grace_str[16], rfd_str[16];
	int ready_pipe[2] = { -1, -1 };
	posix_spawn_file_actions_t fa;
	bool fa_init = false;
	char **envp = NULL;
	pid_t pid = -1;
	int rc;

	rc = find_muxd_and_paths(muxd_path, sizeof(muxd_path), prov_dir, sizeof(prov_dir),
				 lf_path, sizeof(lf_path));
	if (rc != 0)
		return rc;
	if (!strchr(muxd_path, '/') || access(muxd_path, X_OK) != 0) {
		RDFI_WARN(FI_LOG_DOMAIN, "rdmany-muxd binary not executable at %s: %s\n",
			  muxd_path, strerror(errno));
		return -FI_ENOENT;
	}

	if (pipe(ready_pipe) != 0)
		return -errno;
	rdfi_mux_set_cloexec(ready_pipe[0]);
	/* ready_pipe[1] stays inheritable so rdmany-muxd can write its readiness byte */

	snprintf(port_str, sizeof(port_str), "%u", rdfi_params.mux_port);
	snprintf(grace_str, sizeof(grace_str), "%u", rdfi_params.mux_grace_ms);
	snprintf(rfd_str, sizeof(rfd_str), "%d", ready_pipe[1]);

	char *argv[18];
	int ac = 0;

	argv[ac++] = muxd_path;
	argv[ac++] = "--sock";
	argv[ac++] = (char *)sock_path;
	argv[ac++] = "--lock";
	argv[ac++] = (char *)lock_path;
	argv[ac++] = "--domain";
	argv[ac++] = (char *)devname;
	argv[ac++] = "--port";
	argv[ac++] = port_str;
	argv[ac++] = "--grace-ms";
	argv[ac++] = grace_str;
	argv[ac++] = "--ready-fd";
	argv[ac++] = rfd_str;
	if (lf_path[0]) {
		argv[ac++] = "--libfabric";
		argv[ac++] = lf_path;
	}
	argv[ac] = NULL;

	envp = build_child_env(prov_dir);
	if (!envp) {
		close(ready_pipe[0]);
		close(ready_pipe[1]);
		return -FI_ENOMEM;
	}

	if (posix_spawn_file_actions_init(&fa) == 0) {
		fa_init = true;
		(void)posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
		(void)posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
	}

	rc = posix_spawn(&pid, muxd_path, fa_init ? &fa : NULL, NULL, argv, envp);
	if (fa_init)
		posix_spawn_file_actions_destroy(&fa);
	free_child_env(envp);
	close(ready_pipe[1]);
	ready_pipe[1] = -1;

	if (rc != 0) {
		close(ready_pipe[0]);
		RDFI_WARN(FI_LOG_DOMAIN, "posix_spawn(%s) failed: %s\n", muxd_path, strerror(rc));
		return -rc;
	}

	/* Reap intermediate launcher child (rdmany-muxd double-forks immediately). */
	for (;;) {
		int st = 0;
		pid_t w = waitpid(pid, &st, 0);

		if (w < 0 && errno == EINTR)
			continue;
		break;
	}

	/* Wait for daemon readiness byte ('R' = ready, 'E' = error + int32 errno). */
	struct pollfd pfd = { .fd = ready_pipe[0], .events = POLLIN };
	int pr;

	do {
		pr = poll(&pfd, 1, 15000);
	} while (pr < 0 && errno == EINTR);

	if (pr <= 0) {
		close(ready_pipe[0]);
		RDFI_WARN(FI_LOG_DOMAIN, "timed out waiting for rdmany-muxd startup\n");
		return -FI_ETIMEDOUT;
	}

	uint8_t status_buf[5] = { 0 };
	ssize_t nr = read(ready_pipe[0], status_buf, sizeof(status_buf));

	close(ready_pipe[0]);
	if (nr < 1 || status_buf[0] != 'R') {
		int derr = FI_EIO;

		if (nr >= 5 && status_buf[0] == 'E') {
			int32_t e32 = 0;

			memcpy(&e32, status_buf + 1, sizeof(e32));
			if (e32 > 0)
				derr = e32;
		}
		RDFI_WARN(FI_LOG_DOMAIN, "rdmany-muxd failed to start (err=%d)\n", derr);
		return -derr;
	}
	return 0;
}

static bool is_transient_spawn_err(int rc)
{
	int e = rc < 0 ? -rc : rc;

	return e == EBUSY || e == ECONNREFUSED || e == ECONNRESET ||
	       e == ENOENT || e == EPIPE || e == EAGAIN;
}

static int connect_or_spawn_once(const char *devname, const char *sock_path, const char *lock_path)
{
	int fd, lfd, rc;

	fd = unix_try_connect(sock_path);
	if (fd >= 0)
		return fd;

	for (;;) {
		struct stat st_fd, st_path;

		lfd = open(lock_path, O_RDWR | O_CREAT, 0600);
		if (lfd < 0)
			return -errno;
		rdfi_mux_set_cloexec(lfd);

		while (flock(lfd, LOCK_EX) != 0) {
			if (errno != EINTR) {
				int err = errno;

				close(lfd);
				return -err;
			}
		}
		if (fstat(lfd, &st_fd) == 0 && lstat(lock_path, &st_path) == 0 &&
		    st_fd.st_ino == st_path.st_ino)
			break;
		flock(lfd, LOCK_UN);
		close(lfd);
	}

	/* Re-check after acquiring lock: another rank may have just spawned rdmany-muxd. */
	fd = unix_try_connect(sock_path);
	if (fd >= 0) {
		flock(lfd, LOCK_UN);
		close(lfd);
		return fd;
	}

	/* Remove stale socket file before spawning a fresh daemon. */
	(void)unlink(sock_path);

	rc = spawn_muxd(devname, sock_path, lock_path);
	if (rc == 0)
		fd = unix_try_connect(sock_path);
	else
		fd = rc;

	flock(lfd, LOCK_UN);
	close(lfd);
	return fd;
}

static int connect_or_spawn(const char *devname, const char *sock_path, const char *lock_path)
{
	int rc = -FI_EIO;

	for (int attempt = 0; attempt < 25; attempt++) {
		rc = connect_or_spawn_once(devname, sock_path, lock_path);
		if (rc >= 0)
			return rc;
		if (!is_transient_spawn_err(rc))
			return rc;
		usleep(80000);
	}
	return rc;
}

/* ---- mux domain ---------------------------------------------------------- */

struct rdfi_mux_domain {
	int		dom_fd;
	char		sock_path[128];
	char		lock_path[128];
	uint32_t	host_ip;	/* network byte order */
	uint16_t	mux_port;	/* network byte order */
};

static int domain_handshake(struct rdfi_domain *d, int fd,
			    const char *sock_path, const char *lock_path)
{
	struct rdfi_mux_hello hello;
	struct rdfi_mux_reply rep;
	struct rdfi_mux_domain *md;
	int rc;

	memset(&hello, 0, sizeof(hello));
	hello.magic = RDFI_MUX_CTRL_MAGIC;
	hello.version = RDFI_MUX_VERSION;
	hello.kind = RDFI_MUX_HELLO_DOMAIN;
	hello.pid = (uint32_t)getpid();

	rc = rdfi_mux_write_all(fd, &hello, sizeof(hello));
	if (rc)
		return rc;
	rc = rdfi_mux_read_all(fd, &rep, sizeof(rep));
	if (rc)
		return rc;
	if (rep.magic != RDFI_MUX_CTRL_MAGIC || rep.version != RDFI_MUX_VERSION)
		return -FI_EPROTO;
	if (rep.status != 0)
		return -rep.status;

	md = calloc(1, sizeof(*md));
	if (!md)
		return -FI_ENOMEM;
	md->dom_fd = fd;
	snprintf(md->sock_path, sizeof(md->sock_path), "%s", sock_path);
	snprintf(md->lock_path, sizeof(md->lock_path), "%s", lock_path);
	md->host_ip = rep.host_ip;
	md->mux_port = rep.mux_port;

	d->mux = md;
	d->designated.s_addr = rep.host_ip;
	d->have_designated = (rep.host_ip != 0);
	return 0;
}

static int compute_domain_paths(const struct rdfi_domain *d,
				char *dir, size_t dir_sz,
				char *sock, size_t sock_sz,
				char *lock, size_t lock_sz)
{
	return rdfi_mux_scope_paths(d->devname, rdfi_params.mux_id, rdfi_params.mux_port,
				    rdfi_params.addr, rdfi_params.devices, rdfi_params.verbs_lib,
				    dir, dir_sz, sock, sock_sz, lock, lock_sz);
}

int rdfi_mux_try_existing_domain(struct rdfi_domain *d)
{
	char dir[128], sock[128], lock[128];
	int fd, rc;

	rc = compute_domain_paths(d, dir, sizeof(dir), sock, sizeof(sock), lock, sizeof(lock));
	if (rc)
		return rc;
	fd = unix_try_connect(sock);
	if (fd < 0)
		return fd;
	rc = domain_handshake(d, fd, sock, lock);
	if (rc) {
		close(fd);
		return rc;
	}
	return 0;
}

int rdfi_mux_domain_open(struct rdfi_domain *d)
{
	char dir[128], sock[128], lock[128];
	int fd, rc = -FI_EIO;

	rc = compute_domain_paths(d, dir, sizeof(dir), sock, sizeof(sock), lock, sizeof(lock));
	if (rc)
		return rc;
	for (int attempt = 0; attempt < 6; attempt++) {
		fd = connect_or_spawn(d->devname, sock, lock);
		if (fd < 0)
			return fd;
		rc = domain_handshake(d, fd, sock, lock);
		if (rc == 0) {
			RDFI_INFO(FI_LOG_DOMAIN, "opened mux domain on %s (sock %s)\n",
				  d->devname, sock);
			return 0;
		}
		close(fd);
		if (rc != -ECONNRESET && rc != -EPIPE)
			return rc;
		usleep(50000);
	}
	return rc;
}

void rdfi_mux_domain_close(struct rdfi_domain *d)
{
	if (!d || !d->mux)
		return;
	if (d->mux->dom_fd >= 0)
		close(d->mux->dom_fd);
	free(d->mux);
	d->mux = NULL;
}

/* ---- mux endpoint structures --------------------------------------------- */

struct mux_op_meta {
	uint32_t	dst_ip;
	uint16_t	dst_vport;
	uint32_t	msg_id;
};

struct mux_ack_item {
	uint32_t	dst_ip;
	uint16_t	dst_vport;
	uint32_t	ack_id;
};

struct mux_unexp {
	struct rdfi_ep		*ep;
	struct fi_peer_rx_entry	*entry;
	struct sockaddr_in	src_name;
	fi_addr_t		src;
	uint8_t			*buf;
	size_t			size;
	size_t			received;
	uint64_t		tag;
	uint64_t		data;
	uint16_t		hdr_flags;
	uint32_t		ack_id;
	bool			complete;
	bool			failed;
	bool			discarded;
	bool			nomem;
	struct fi_peer_rx_entry	*matched;
};

#define MUX_MAX_RX_STREAMS		64u
#define MUX_MAX_RX_STREAMS_PER_SRC	16u
#define MUX_MAX_UNEXP_STREAM_BYTES	(128u << 20)	/* 128 MiB cap on unfinished unexpected streams */
#define MUX_MAX_REG_PEERS		64u

struct mux_rx_stream {
	struct dlist_entry	entry;
	uint32_t		src_ip;
	uint16_t		src_vport;
	uint32_t		msg_id;
	struct sockaddr_in	src_name;
	struct fi_peer_rx_entry	*rx_entry;	/* matched receive, or NULL if unexpected */
	struct mux_unexp	*unexp;		/* unexpected buffer, or NULL if matched */
	size_t			reserved_bytes;	/* bytes accounted in unexp_stream_bytes */
	size_t			offset;
	size_t			size;
	size_t			posted_len;
	uint64_t		tag;
	uint64_t		data;
	uint16_t		hdr_flags;
	uint32_t		ack_id;
};

struct rdfi_mux_ep {
	int			ep_fd;
	struct rdfi_mux_shm	*shm;
	size_t			shm_size;
	uint32_t		ring_size;
	uint32_t		client_id;
	uint32_t		next_msg_id;
	uint32_t		poll_ticks;
	bool			dead;
	int			dead_err;

	/* Client-private SPSC ring indexes (never read back from SHM). */
	uint64_t		c2d_head_priv;
	uint64_t		d2c_tail_priv;

	struct mux_op_meta	*op_meta;	/* parallel to ep->ops[] */
	struct dlist_entry	txq;		/* ops waiting to write chunks into SHM TX ring */
	struct dlist_entry	active;		/* ops fully written to SHM, waiting for ACK */
	struct dlist_entry	rx_streams;	/* active multi-chunk RX reassembly streams */
	size_t			n_rx_streams;
	size_t			unexp_stream_bytes;

	struct mux_ack_item	*acks;
	size_t			nacks;
	size_t			acks_cap;

	uint32_t		reg_peers[MUX_MAX_REG_PEERS];
	size_t			n_reg_peers;
	size_t			reg_peers_sent;
};

static inline struct rdfi_ep *mux_ep_of(struct fid_ep *ep_fid)
{
	return container_of(ep_fid, struct rdfi_ep, util_ep.ep_fid);
}

static inline uint32_t mux_op_id(const struct rdfi_tx_op *op)
{
	return ((uint32_t)(op->gen & 0xffffu) << 16) | (op->idx & 0xffffu);
}

static void mux_make_sa(struct sockaddr_in *sa, uint32_t ip_net, uint16_t port_net)
{
	memset(sa, 0, sizeof(*sa));
#ifdef __APPLE__
	sa->sin_len = sizeof(*sa);
#endif
	sa->sin_family = AF_INET;
	sa->sin_addr.s_addr = ip_net;
	sa->sin_port = port_net;
}

static fi_addr_t mux_lookup_src(struct rdfi_ep *ep, const struct sockaddr_in *sa)
{
	if (!ep->util_ep.av)
		return FI_ADDR_UNSPEC;
	return ofi_ip_av_get_fi_addr(ep->util_ep.av, (void *)sa);
}

static void mux_wake_daemon(struct rdfi_mux_ep *m)
{
	if (m->dead || m->ep_fd < 0 || !m->shm)
		return;
	/* Full Dekker fence against daemon's store(daemon_sleeping=1) / load(c2d_head). */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (__atomic_load_n(&m->shm->ctrl.daemon_sleeping, __ATOMIC_SEQ_CST)) {
		uint8_t b = 1;

		(void)send(m->ep_fd, &b, 1, RDFI_MUX_MSG_NOSIGNAL | MSG_DONTWAIT);
	}
}

/* ---- TX op pool & completion helpers ------------------------------------- */

static struct rdfi_tx_op *mux_op_alloc(struct rdfi_ep *ep)
{
	struct rdfi_tx_op *op;
	uint32_t idx, gen;

	if (dlist_empty(&ep->free_ops))
		return NULL;
	op = container_of(ep->free_ops.next, struct rdfi_tx_op, entry);
	dlist_remove(&op->entry);
	idx = op->idx;
	gen = (op->gen + 1u) & 0xffffu;
	memset(op, 0, offsetof(struct rdfi_tx_op, inline_copy));
	op->idx = idx;
	op->gen = gen;
	op->in_use = true;
	dlist_init(&op->entry);
	return op;
}

static void mux_op_free(struct rdfi_ep *ep, struct rdfi_tx_op *op)
{
	free(op->inject_buf);
	op->inject_buf = NULL;
	op->in_use = false;
	op->conn = NULL;
	dlist_insert_tail(&op->entry, &ep->free_ops);
}

static void mux_op_report(struct rdfi_ep *ep, struct rdfi_tx_op *op)
{
	uint64_t comp = op->flags & (FI_SEND | FI_MSG | FI_TAGGED);
	uint8_t kind = (op->flags & FI_TAGGED) ? ofi_op_tagged : ofi_op_msg;

	if (op->err) {
		struct fi_cq_err_entry e = {
			.op_context = (op->flags & FI_INJECT) || op->reported ? NULL : op->context,
			.flags = comp,
			.err = op->err,
			.prov_errno = op->prov_errno,
		};

		if (ep->util_ep.tx_cq && (e.op_context || e.err != FI_ECANCELED))
			(void)ofi_peer_cq_write_error(ep->util_ep.tx_cq, &e);
		if (ep->util_ep.cntrs[CNTR_TX])
			ofi_ep_peer_tx_cntr_incerr(&ep->util_ep, kind);
		return;
	}
	if (op->reported)
		return;
	op->reported = true;
	if (!(op->flags & FI_INJECT) && (op->flags & FI_COMPLETION))
		(void)ofi_peer_cq_write(ep->util_ep.tx_cq, op->context, comp, 0, NULL,
					0, 0, FI_ADDR_NOTAVAIL);
	ofi_ep_peer_tx_cntr_inc(&ep->util_ep, kind);
}

static void mux_op_try_complete(struct rdfi_ep *ep, struct rdfi_tx_op *op)
{
	if (!op->started || op->posted < op->size || op->ack_wait)
		return;
	mux_op_report(ep, op);
	dlist_remove(&op->entry);
	mux_op_free(ep, op);
}

/* ---- RX delivery & util SRX peer ops ------------------------------------- */

static void mux_push_tx(struct rdfi_ep *ep);
static void mux_progress_locked(struct rdfi_ep *ep);

static void mux_queue_ack(struct rdfi_ep *ep, const struct sockaddr_in *dst, uint32_t ack_id)
{
	struct rdfi_mux_ep *m = ep->mux;

	if (!m || m->dead || dst->sin_addr.s_addr == 0)
		return;
	if (m->nacks == m->acks_cap) {
		size_t ncap = m->acks_cap ? m->acks_cap * 2 : 16;
		struct mux_ack_item *n = realloc(m->acks, ncap * sizeof(*n));

		if (!n)
			return;
		m->acks = n;
		m->acks_cap = ncap;
	}
	m->acks[m->nacks++] = (struct mux_ack_item){
		.dst_ip = dst->sin_addr.s_addr,
		.dst_vport = dst->sin_port,
		.ack_id = ack_id,
	};
	mux_push_tx(ep);
}

static void mux_deliver_complete(struct rdfi_ep *ep, struct fi_peer_rx_entry *e, size_t size,
				 uint64_t tag, uint64_t data, uint16_t hflags, fi_addr_t src)
{
	size_t posted = ofi_total_iov_len(e->iov, e->count);
	uint64_t comp = (e->flags & (FI_MSG | FI_TAGGED | FI_RECV)) |
			((hflags & RDFI_F_DATA) ? FI_REMOTE_CQ_DATA : 0);
	uint8_t kind = (e->flags & FI_TAGGED) ? ofi_op_tagged : ofi_op_msg;
	void *buf = e->count ? e->iov[0].iov_base : NULL;

	if (!(ep->util_ep.caps & FI_SOURCE))
		src = FI_ADDR_NOTAVAIL;
	if (size > posted) {
		(void)ofi_peer_cq_write_error_trunc(ep->util_ep.rx_cq, e->context, comp,
						    posted, buf, data, tag, size - posted);
		ofi_ep_peer_rx_cntr_incerr(&ep->util_ep, kind);
	} else {
		if (e->flags & FI_COMPLETION)
			(void)ofi_peer_cq_write(ep->util_ep.rx_cq, e->context, comp, size, buf,
						data, tag, src);
		ofi_ep_peer_rx_cntr_inc(&ep->util_ep, kind);
	}
	ep->srx->owner_ops->free_entry(e);
}

static void mux_deliver_error(struct rdfi_ep *ep, struct fi_peer_rx_entry *e, int err)
{
	struct fi_cq_err_entry ce = {
		.op_context = e->context,
		.flags = e->flags & (FI_MSG | FI_TAGGED | FI_RECV),
		.err = err,
	};
	uint8_t kind = (e->flags & FI_TAGGED) ? ofi_op_tagged : ofi_op_msg;

	if (ce.op_context || err != FI_ECANCELED)
		(void)ofi_peer_cq_write_error(ep->util_ep.rx_cq, &ce);
	ofi_ep_peer_rx_cntr_incerr(&ep->util_ep, kind);
	ep->srx->owner_ops->free_entry(e);
}

static void mux_ux_free(struct mux_unexp *ux)
{
	free(ux->buf);
	free(ux);
}

static void mux_deliver_unexp(struct rdfi_ep *ep, struct mux_unexp *ux, struct fi_peer_rx_entry *e)
{
	size_t posted = ofi_total_iov_len(e->iov, e->count);
	fi_addr_t src = ux->src != FI_ADDR_UNSPEC ? ux->src : mux_lookup_src(ep, &ux->src_name);

	if (ux->hdr_flags & RDFI_F_ACK_MATCH)
		mux_queue_ack(ep, &ux->src_name, ux->ack_id);
	if (ux->nomem) {
		mux_deliver_error(ep, e, FI_ENOMEM);
		mux_ux_free(ux);
		return;
	}
	ofi_copy_to_iov(e->iov, e->count, 0, ux->buf, MIN(ux->size, posted));
	mux_deliver_complete(ep, e, ux->size, ux->tag, ux->data, ux->hdr_flags, src);
	mux_ux_free(ux);
}

static int mux_srx_start(struct fi_peer_rx_entry *e)
{
	struct mux_unexp *ux = e->peer_context;
	struct rdfi_ep *ep = ux->ep;

	if (ux->failed) {
		mux_deliver_error(ep, e, FI_ECONNRESET);
		mux_ux_free(ux);
		return 0;
	}
	if (!ux->complete) {
		ux->matched = e;
		if (ux->hdr_flags & RDFI_F_ACK_MATCH) {
			mux_queue_ack(ep, &ux->src_name, ux->ack_id);
			ux->hdr_flags &= ~RDFI_F_ACK_MATCH;
		}
		return 0;
	}
	mux_deliver_unexp(ep, ux, e);
	return 0;
}

static int mux_srx_discard(struct fi_peer_rx_entry *e)
{
	struct mux_unexp *ux = e->peer_context;
	struct rdfi_ep *ep = ux->ep;

	if (ux->hdr_flags & RDFI_F_ACK_MATCH)
		mux_queue_ack(ep, &ux->src_name, ux->ack_id);
	if (!ux->complete && !ux->failed) {
		ux->discarded = true;
		ux->entry = NULL;
		return 0;
	}
	mux_ux_free(ux);
	return 0;
}

static struct fi_ops_srx_peer mux_srx_peer_ops = {
	.size = sizeof(struct fi_ops_srx_peer),
	.start_msg = mux_srx_start,
	.start_tag = mux_srx_start,
	.discard_msg = mux_srx_discard,
	.discard_tag = mux_srx_discard,
};

static void mux_srx_update(struct util_srx_ctx *srx, struct util_rx_entry *rx_entry)
{
	(void)srx;
	(void)rx_entry;
}

static fi_addr_t mux_unexp_get_addr(struct fi_peer_rx_entry *e)
{
	struct mux_unexp *ux = e->peer_context;

	if (ux->src == FI_ADDR_UNSPEC)
		ux->src = mux_lookup_src(ux->ep, &ux->src_name);
	return ux->src;
}

/* ---- failing posted receives on daemon death or peer error --------------- */

struct fail_queue_arg {
	struct rdfi_ep	*ep;
	uint64_t	flags;
	uint8_t		kind;
	int		err;
};

static void fail_slist_queue(struct rdfi_ep *ep, struct slist *queue,
			     uint64_t flags, uint8_t kind, int err)
{
	struct slist_entry *item, *prev = NULL;

	if (!queue)
		return;
	item = queue->head;
	while (item) {
		struct util_rx_entry *rx = container_of(item, struct util_rx_entry, s_entry);
		struct slist_entry *next = item->next;
		struct fi_cq_err_entry e = {
			.op_context = rx->peer_entry.context,
			.flags = flags | (rx->peer_entry.flags & FI_MULTI_RECV),
			.tag = rx->peer_entry.tag,
			.err = err,
			.prov_errno = -err,
		};

		if ((rx->peer_entry.flags & FI_MULTI_RECV) && rx->multi_recv_ref) {
			prev = item;
			item = next;
			continue;
		}
		slist_remove(queue, item, prev);
		if (ep->util_ep.rx_cq && (e.op_context || err != FI_ECANCELED))
			(void)ofi_peer_cq_write_error(ep->util_ep.rx_cq, &e);
		ofi_ep_peer_rx_cntr_incerr(&ep->util_ep, kind);
		ofi_buf_free(rx);
		item = next;
	}
}

static int fail_src_queue_cb(struct ofi_dyn_arr *arr, void *entry, void *context)
{
	struct fail_queue_arg *arg = context;
	struct slist *queue = entry;

	(void)arr;
	fail_slist_queue(arg->ep, queue, arg->flags, arg->kind, arg->err);
	return 0;
}

static void mux_fail_directed_recvs(struct rdfi_ep *ep, fi_addr_t a, int err)
{
	struct util_srx_ctx *srx;

	if (!ep->srx_ep || a == FI_ADDR_UNSPEC || a > (fi_addr_t)OFI_IDX_MAX_INDEX)
		return;
	srx = container_of(ep->srx_ep, struct util_srx_ctx, peer_srx.ep_fid);
	if (!srx->dir_recv)
		return;
	fail_slist_queue(ep, ofi_array_at(&srx->src_recv_queues, (int)a),
			 FI_MSG | FI_RECV, ofi_op_msg, err);
	fail_slist_queue(ep, ofi_array_at(&srx->src_trecv_queues, (int)a),
			 FI_TAGGED | FI_RECV, ofi_op_tagged, err);
}

static void mux_fail_all_recvs(struct rdfi_ep *ep, int err)
{
	struct util_srx_ctx *srx;
	struct fail_queue_arg arg;

	if (!ep->srx_ep)
		return;
	srx = container_of(ep->srx_ep, struct util_srx_ctx, peer_srx.ep_fid);
	fail_slist_queue(ep, &srx->msg_queue, FI_MSG | FI_RECV, ofi_op_msg, err);
	fail_slist_queue(ep, &srx->tag_queue, FI_TAGGED | FI_RECV, ofi_op_tagged, err);

	arg = (struct fail_queue_arg){
		.ep = ep, .flags = FI_MSG | FI_RECV, .kind = ofi_op_msg, .err = err,
	};
	(void)ofi_array_iter(&srx->src_recv_queues, &arg, fail_src_queue_cb);

	arg.flags = FI_TAGGED | FI_RECV;
	arg.kind = ofi_op_tagged;
	(void)ofi_array_iter(&srx->src_trecv_queues, &arg, fail_src_queue_cb);
}

static void mux_release_stream_accounting(struct rdfi_mux_ep *m, struct mux_rx_stream *st)
{
	if (m->n_rx_streams > 0)
		m->n_rx_streams--;
	if (st->reserved_bytes) {
		m->unexp_stream_bytes = m->unexp_stream_bytes >= st->reserved_bytes ?
					m->unexp_stream_bytes - st->reserved_bytes : 0;
		st->reserved_bytes = 0;
	}
}

static bool mux_can_open_stream(struct rdfi_mux_ep *m, uint32_t src_ip, uint16_t src_vport,
				uint32_t msg_id, size_t unexp_bytes)
{
	struct dlist_entry *item;
	size_t per_src = 0;

	if (m->n_rx_streams >= MUX_MAX_RX_STREAMS)
		return false;
	if (unexp_bytes > 0) {
		if (unexp_bytes > MUX_MAX_UNEXP_STREAM_BYTES ||
		    m->unexp_stream_bytes > MUX_MAX_UNEXP_STREAM_BYTES - unexp_bytes)
			return false;
	}
	dlist_foreach(&m->rx_streams, item) {
		struct mux_rx_stream *st = container_of(item, struct mux_rx_stream, entry);

		if (st->src_ip == src_ip && st->src_vport == src_vport) {
			if (st->msg_id == msg_id)
				return false;
			if (++per_src >= MUX_MAX_RX_STREAMS_PER_SRC)
				return false;
		}
	}
	return true;
}

static void mux_fail_stream(struct rdfi_ep *ep, struct mux_rx_stream *st, int err)
{
	dlist_remove(&st->entry);
	mux_release_stream_accounting(ep->mux, st);
	if (st->rx_entry) {
		mux_deliver_error(ep, st->rx_entry, err);
	} else if (st->unexp) {
		struct mux_unexp *ux = st->unexp;

		ux->failed = true;
		if (ux->discarded) {
			mux_ux_free(ux);
		} else if (ux->matched) {
			mux_deliver_error(ep, ux->matched, err);
			mux_ux_free(ux);
		} else {
			ep->srx->owner_ops->free_entry(ux->entry);
			mux_ux_free(ux);
		}
	}
	free(st);
}

static void mux_fail_all(struct rdfi_ep *ep, int err)
{
	struct rdfi_mux_ep *m = ep->mux;

	if (!m)
		return;
	m->dead = true;
	if (!m->dead_err)
		m->dead_err = err;

	while (!dlist_empty(&m->txq)) {
		struct rdfi_tx_op *op = container_of(m->txq.next, struct rdfi_tx_op, entry);

		op->err = err;
		op->started = true;
		op->posted = op->size;
		op->ack_wait = false;
		mux_op_try_complete(ep, op);
	}
	while (!dlist_empty(&m->active)) {
		struct rdfi_tx_op *op = container_of(m->active.next, struct rdfi_tx_op, entry);

		op->err = err;
		op->started = true;
		op->posted = op->size;
		op->ack_wait = false;
		mux_op_try_complete(ep, op);
	}
	while (!dlist_empty(&m->rx_streams)) {
		struct mux_rx_stream *st = container_of(m->rx_streams.next,
							struct mux_rx_stream, entry);

		mux_fail_stream(ep, st, err);
	}
	m->nacks = 0;
	mux_fail_all_recvs(ep, err);
}

/* ---- RX handling & multi-chunk reassembly -------------------------------- */

static int mux_msg_start(struct rdfi_ep *ep, const struct sockaddr_in *src_name, fi_addr_t src,
			 const struct rdfi_mux_hdr *h, const uint8_t *payload, size_t plen)
{
	struct fi_peer_match_attr attr = { .addr = src, .msg_size = h->total_size, .tag = h->tag };
	struct fi_peer_rx_entry *e = NULL;
	bool tagged = (h->flags & RDFI_F_TAGGED) != 0;
	int ret;

	if (plen > h->total_size || h->total_size > rdfi_max_msg())
		return -FI_EPROTO;

	ret = tagged ? ep->srx->owner_ops->get_tag(ep->srx, &attr, &e) :
		       ep->srx->owner_ops->get_msg(ep->srx, &attr, &e);
	if (ret == -FI_ENOENT) {
		bool multi = (plen < h->total_size);

		if (multi && !mux_can_open_stream(ep->mux, h->src_ip, h->src_vport, h->msg_id,
						  h->total_size)) {
			ep->srx->owner_ops->free_entry(e);
			return -FI_ENOMEM;
		}

		struct mux_unexp *ux = calloc(1, sizeof(*ux));

		if (!ux) {
			ep->srx->owner_ops->free_entry(e);
			return -FI_ENOMEM;
		}
		ux->buf = malloc(h->total_size ? h->total_size : 1);
		ux->nomem = !ux->buf;
		ux->ep = ep;
		ux->entry = e;
		ux->src_name = *src_name;
		ux->src = src;
		ux->size = h->total_size;
		ux->tag = h->tag;
		ux->data = h->data;
		ux->hdr_flags = h->flags;
		ux->ack_id = h->ack_id;
		if (ux->buf && plen)
			memcpy(ux->buf, payload, plen);
		ux->received = plen;
		e->peer_context = ux;
		if (h->flags & RDFI_F_DATA) {
			e->flags |= FI_REMOTE_CQ_DATA;
			e->cq_data = h->data;
		}
		if (ux->received == ux->size) {
			ux->complete = true;
			if (h->flags & RDFI_F_ACK_DELIVERY)
				mux_queue_ack(ep, src_name, h->ack_id);
		} else {
			struct mux_rx_stream *st = calloc(1, sizeof(*st));

			if (!st) {
				ep->srx->owner_ops->free_entry(e);
				mux_ux_free(ux);
				return -FI_ENOMEM;
			}
			st->src_ip = h->src_ip;
			st->src_vport = h->src_vport;
			st->msg_id = h->msg_id;
			st->src_name = *src_name;
			st->unexp = ux;
			st->reserved_bytes = ux->buf ? h->total_size : 0;
			st->offset = plen;
			st->size = h->total_size;
			st->tag = h->tag;
			st->data = h->data;
			st->hdr_flags = h->flags;
			st->ack_id = h->ack_id;
			dlist_insert_tail(&st->entry, &ep->mux->rx_streams);
			ep->mux->n_rx_streams++;
			ep->mux->unexp_stream_bytes += st->reserved_bytes;
		}
		return tagged ? ep->srx->owner_ops->queue_tag(e) :
				ep->srx->owner_ops->queue_msg(e);
	}
	if (ret)
		return ret;

	if (h->flags & RDFI_F_ACK_MATCH)
		mux_queue_ack(ep, src_name, h->ack_id);

	size_t posted = ofi_total_iov_len(e->iov, e->count);

	if (plen)
		ofi_copy_to_iov(e->iov, e->count, 0, (void *)payload, MIN(plen, posted));
	if (plen == h->total_size) {
		mux_deliver_complete(ep, e, h->total_size, h->tag, h->data, h->flags, src);
		if (h->flags & RDFI_F_ACK_DELIVERY)
			mux_queue_ack(ep, src_name, h->ack_id);
	} else {
		if (!mux_can_open_stream(ep->mux, h->src_ip, h->src_vport, h->msg_id, 0)) {
			mux_deliver_error(ep, e, FI_ENOMEM);
			return -FI_ENOMEM;
		}
		struct mux_rx_stream *st = calloc(1, sizeof(*st));

		if (!st) {
			mux_deliver_error(ep, e, FI_ENOMEM);
			return -FI_ENOMEM;
		}
		st->src_ip = h->src_ip;
		st->src_vport = h->src_vport;
		st->msg_id = h->msg_id;
		st->src_name = *src_name;
		st->rx_entry = e;
		st->offset = plen;
		st->size = h->total_size;
		st->posted_len = posted;
		st->tag = h->tag;
		st->data = h->data;
		st->hdr_flags = h->flags;
		st->ack_id = h->ack_id;
		dlist_insert_tail(&st->entry, &ep->mux->rx_streams);
		ep->mux->n_rx_streams++;
	}
	return 0;
}

static struct mux_rx_stream *find_rx_stream(struct rdfi_mux_ep *m, uint32_t src_ip,
					    uint16_t src_vport, uint32_t msg_id)
{
	struct dlist_entry *item;

	dlist_foreach(&m->rx_streams, item) {
		struct mux_rx_stream *st = container_of(item, struct mux_rx_stream, entry);

		if (st->src_ip == src_ip && st->src_vport == src_vport && st->msg_id == msg_id)
			return st;
	}
	return NULL;
}

static int mux_msg_continue(struct rdfi_ep *ep, const struct rdfi_mux_hdr *h,
			    const uint8_t *payload, size_t plen)
{
	struct mux_rx_stream *st = find_rx_stream(ep->mux, h->src_ip, h->src_vport, h->msg_id);

	if (!st)
		return 0;	/* stream already failed/dropped */
	if (h->offset != st->offset || st->offset + plen > st->size) {
		mux_fail_stream(ep, st, FI_EPROTO);
		return 0;
	}

	if (st->rx_entry) {
		struct fi_peer_rx_entry *e = st->rx_entry;

		if (st->offset < st->posted_len && plen)
			ofi_copy_to_iov(e->iov, e->count, st->offset, (void *)payload,
					MIN(plen, st->posted_len - st->offset));
		st->offset += plen;
		if (st->offset == st->size) {
			fi_addr_t src = mux_lookup_src(ep, &st->src_name);
			struct sockaddr_in src_name = st->src_name;
			uint16_t hflags = st->hdr_flags;
			uint32_t ack_id = st->ack_id;

			dlist_remove(&st->entry);
			mux_release_stream_accounting(ep->mux, st);
			mux_deliver_complete(ep, e, st->size, st->tag, st->data, hflags, src);
			free(st);
			if (hflags & RDFI_F_ACK_DELIVERY)
				mux_queue_ack(ep, &src_name, ack_id);
		}
		return 0;
	} else {
		struct mux_unexp *ux = st->unexp;

		if (ux->buf && plen)
			memcpy(ux->buf + ux->received, payload, plen);
		ux->received += plen;
		st->offset += plen;
		if (ux->received < ux->size)
			return 0;
		dlist_remove(&st->entry);
		mux_release_stream_accounting(ep->mux, st);
		free(st);
		ux->complete = true;
		if (ux->discarded) {
			if (ux->hdr_flags & RDFI_F_ACK_DELIVERY)
				mux_queue_ack(ep, &ux->src_name, ux->ack_id);
			mux_ux_free(ux);
		} else if (ux->matched) {
			uint16_t want_deliv = ux->hdr_flags & RDFI_F_ACK_DELIVERY;
			struct sockaddr_in src_name = ux->src_name;
			uint32_t id = ux->ack_id;

			mux_deliver_unexp(ep, ux, ux->matched);
			if (want_deliv)
				mux_queue_ack(ep, &src_name, id);
		} else if (ux->hdr_flags & RDFI_F_ACK_DELIVERY) {
			mux_queue_ack(ep, &ux->src_name, ux->ack_id);
		}
		return 0;
	}
}

static void mux_ack_received(struct rdfi_ep *ep, uint32_t src_ip, uint16_t src_vport, uint32_t id)
{
	uint32_t idx = id & 0xffffu;
	uint32_t gen = id >> 16;
	struct rdfi_tx_op *op;
	struct mux_op_meta *meta;

	if (idx >= ep->info->tx_attr->size)
		return;
	op = &ep->ops[idx];
	if (!op->in_use || (op->gen & 0xffffu) != gen || !op->ack_wait)
		return;
	meta = &ep->mux->op_meta[idx];
	if (meta->dst_ip != src_ip || meta->dst_vport != src_vport)
		return;
	op->ack_wait = false;
	mux_op_try_complete(ep, op);
}

static void mux_peer_err_received(struct rdfi_ep *ep, uint32_t peer_ip, uint16_t peer_vport, int err)
{
	struct rdfi_mux_ep *m = ep->mux;
	struct dlist_entry *item, *tmp;
	struct sockaddr_in sa;
	fi_addr_t a;

	if (err <= 0)
		err = FI_ECONNRESET;

	/* Fail any active multi-chunk RX streams from this peer. */
	dlist_foreach_safe(&m->rx_streams, item, tmp) {
		struct mux_rx_stream *st = container_of(item, struct mux_rx_stream, entry);

		if (st->src_ip == peer_ip && st->src_vport == peer_vport)
			mux_fail_stream(ep, st, err);
	}

	/* Fail any ACK-waiting TX ops to this peer. */
	dlist_foreach_safe(&m->active, item, tmp) {
		struct rdfi_tx_op *op = container_of(item, struct rdfi_tx_op, entry);
		struct mux_op_meta *meta = &m->op_meta[op->idx];

		if (meta->dst_ip == peer_ip && meta->dst_vport == peer_vport) {
			op->err = err;
			op->ack_wait = false;
			mux_op_try_complete(ep, op);
		}
	}

	mux_make_sa(&sa, peer_ip, peer_vport);
	a = mux_lookup_src(ep, &sa);
	if (a != FI_ADDR_UNSPEC)
		mux_fail_directed_recvs(ep, a, err);
}

/* ---- TX push & RX poll over SHM rings ------------------------------------ */

static void mux_push_tx(struct rdfi_ep *ep)
{
	struct rdfi_mux_ep *m = ep->mux;
	struct rdfi_mux_shm *shm = m->shm;
	bool pushed = false;

	if (m->dead || !shm)
		return;

	while (m->reg_peers_sent < m->n_reg_peers) {
		struct rdfi_mux_hdr h;
		int rc;

		memset(&h, 0, sizeof(h));
		h.magic = RDFI_MUX_REC_MAGIC;
		h.type = RDFI_MUX_REC_PEER_REG;
		h.src_ip = ep->name.sin_addr.s_addr;
		h.src_vport = ep->name.sin_port;
		h.dst_ip = m->reg_peers[m->reg_peers_sent];

		rc = rdfi_mux_ring_try_push(shm->c2d_buf, m->ring_size,
					    &m->c2d_head_priv, &shm->ctrl.c2d_head,
					    &shm->ctrl.c2d_tail, &h, NULL, 0);
		if (rc == -EPROTO) {
			mux_fail_all(ep, FI_EIO);
			return;
		}
		if (rc != 0)
			goto done_push;
		pushed = true;
		m->reg_peers_sent++;
	}

	while (m->nacks > 0) {
		struct rdfi_mux_hdr h;
		int rc;

		memset(&h, 0, sizeof(h));
		h.magic = RDFI_MUX_REC_MAGIC;
		h.type = RDFI_MUX_REC_ACK;
		h.src_ip = ep->name.sin_addr.s_addr;
		h.src_vport = ep->name.sin_port;
		h.dst_ip = m->acks[0].dst_ip;
		h.dst_vport = m->acks[0].dst_vport;
		h.ack_id = m->acks[0].ack_id;

		rc = rdfi_mux_ring_try_push(shm->c2d_buf, m->ring_size,
					    &m->c2d_head_priv, &shm->ctrl.c2d_head,
					    &shm->ctrl.c2d_tail, &h, NULL, 0);
		if (rc == -EPROTO) {
			mux_fail_all(ep, FI_EIO);
			return;
		}
		if (rc != 0)
			break;
		pushed = true;
		if (m->nacks > 1)
			memmove(m->acks, m->acks + 1, (m->nacks - 1) * sizeof(*m->acks));
		m->nacks--;
	}

	while (!dlist_empty(&m->txq)) {
		struct rdfi_tx_op *op = container_of(m->txq.next, struct rdfi_tx_op, entry);
		struct mux_op_meta *meta = &m->op_meta[op->idx];

		while (op->posted < op->size || !op->started) {
			size_t rem = op->size - op->posted;
			uint32_t chunk = (uint32_t)(rem > RDFI_MUX_CHUNK_MAX ? RDFI_MUX_CHUNK_MAX : rem);
			struct rdfi_mux_hdr h;
			int rc;

			memset(&h, 0, sizeof(h));
			h.magic = RDFI_MUX_REC_MAGIC;
			h.type = !op->started ? (op->size <= RDFI_MUX_CHUNK_MAX ?
						 RDFI_MUX_REC_EAGER : RDFI_MUX_REC_FIRST) :
						RDFI_MUX_REC_NEXT;
			h.flags = op->hdr_flags;
			h.src_ip = ep->name.sin_addr.s_addr;
			h.src_vport = ep->name.sin_port;
			h.dst_ip = meta->dst_ip;
			h.dst_vport = meta->dst_vport;
			h.payload_len = chunk;
			h.msg_id = meta->msg_id;
			h.ack_id = mux_op_id(op);
			h.total_size = op->size;
			h.tag = op->tag;
			h.data = op->data;
			h.offset = op->posted;

			rc = rdfi_mux_ring_try_push_iov(shm->c2d_buf, m->ring_size,
							&m->c2d_head_priv, &shm->ctrl.c2d_head,
							&shm->ctrl.c2d_tail, &h, op->iov,
							op->iov_count, op->posted, chunk);
			if (rc == -EPROTO) {
				mux_fail_all(ep, FI_EIO);
				return;
			}
			if (rc != 0)
				goto done_push;
			pushed = true;
			op->started = true;
			op->posted += chunk;
		}

		dlist_remove(&op->entry);
		dlist_insert_tail(&op->entry, &m->active);
		if (!op->ack_wait) {
			mux_op_try_complete(ep, op);
		} else if ((op->flags & FI_INJECT_COMPLETE) && !(op->flags & FI_INJECT) &&
			   !(op->hdr_flags & (RDFI_F_ACK_DELIVERY | RDFI_F_ACK_MATCH))) {
			mux_op_report(ep, op);
		}
	}

done_push:
	if (pushed)
		mux_wake_daemon(m);
}

static bool mux_check_daemon_alive(struct rdfi_ep *ep, bool force)
{
	struct rdfi_mux_ep *m = ep->mux;

	if (m->dead)
		return false;
	if (__atomic_load_n(&m->shm->ctrl.daemon_dead, __ATOMIC_ACQUIRE)) {
		mux_fail_all(ep, FI_EIO);
		return false;
	}
	if (!force && ((++m->poll_ticks) & 255u) != 0)
		return true;

	struct pollfd pfd = { .fd = m->ep_fd, .events = POLLIN };
	int pr = poll(&pfd, 1, 0);

	if (pr > 0) {
		if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
			mux_fail_all(ep, FI_EIO);
			return false;
		}
		if (pfd.revents & POLLIN) {
			uint8_t sink[64];
			ssize_t n = recv(m->ep_fd, sink, sizeof(sink), MSG_DONTWAIT);

			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
				mux_fail_all(ep, FI_EIO);
				return false;
			}
		}
	}
	return true;
}

static void mux_poll_rx(struct rdfi_ep *ep)
{
	struct rdfi_mux_ep *m = ep->mux;
	struct rdfi_mux_shm *shm = m->shm;
	int batch = 0;

	if (m->dead || !shm)
		return;

	while (batch < 64) {
		struct rdfi_mux_hdr h;
		const uint8_t *payload = NULL;
		uint32_t slen = 0;
		int rc = rdfi_mux_ring_peek(shm->d2c_buf, m->ring_size,
					    &shm->ctrl.d2c_head,
					    &m->d2c_tail_priv, &shm->ctrl.d2c_tail,
					    &h, &payload, &slen);

		if (rc == 0)
			break;
		if (rc < 0) {
			RDFI_WARN(FI_LOG_EP_DATA, "mux RX ring protocol error\n");
			mux_fail_all(ep, FI_EIO);
			return;
		}

		switch (h.type) {
		case RDFI_MUX_REC_ACK:
			mux_ack_received(ep, h.src_ip, h.src_vport, h.ack_id);
			break;
		case RDFI_MUX_REC_PEER_ERR:
			mux_peer_err_received(ep, h.src_ip, h.src_vport,
					      rdfi_mux_wire_to_errno(h.ack_id));
			break;
		case RDFI_MUX_REC_EAGER:
		case RDFI_MUX_REC_FIRST: {
			struct sockaddr_in src_sa;
			fi_addr_t src;

			mux_make_sa(&src_sa, h.src_ip, h.src_vport);
			src = mux_lookup_src(ep, &src_sa);
			(void)mux_msg_start(ep, &src_sa, src, &h, payload, h.payload_len);
			break;
		}
		case RDFI_MUX_REC_NEXT:
			(void)mux_msg_continue(ep, &h, payload, h.payload_len);
			break;
		default:
			break;
		}

		rdfi_mux_ring_consume(&m->d2c_tail_priv, &shm->ctrl.d2c_tail, slen);
		batch++;
	}
}

static void mux_progress_locked(struct rdfi_ep *ep)
{
	if (!ep->enabled || !ep->mux)
		return;
	mux_poll_rx(ep);
	mux_push_tx(ep);
	(void)mux_check_daemon_alive(ep, !dlist_empty(&ep->mux->txq));
}

static void rdfi_mux_ep_progress(struct util_ep *uep)
{
	struct rdfi_ep *ep = container_of(uep, struct rdfi_ep, util_ep);

	ofi_genlock_lock(&ep->util_ep.lock);
	mux_progress_locked(ep);
	ofi_genlock_unlock(&ep->util_ep.lock);
}

static void mux_sync_av_peers_locked(struct rdfi_ep *ep)
{
	struct rdfi_mux_ep *m = ep->mux;
	struct util_av *av = ep->util_ep.av;
	size_t n;
	bool added = false;

	if (!m || m->dead || !av)
		return;
	n = ofi_av_size(av);
	for (size_t i = 0; i < n && m->n_reg_peers < MUX_MAX_REG_PEERS; i++) {
		struct sockaddr_in *sa = ofi_ip_av_get_addr(av, (fi_addr_t)i);

		if (!sa || sa->sin_family != AF_INET)
			continue;
		uint32_t ip = sa->sin_addr.s_addr;

		if (ip == 0 || ip == ep->name.sin_addr.s_addr)
			continue;
		bool seen = false;

		for (size_t j = 0; j < m->n_reg_peers; j++) {
			if (m->reg_peers[j] == ip) {
				seen = true;
				break;
			}
		}
		if (!seen) {
			m->reg_peers[m->n_reg_peers++] = ip;
			added = true;
		}
	}
	if (added)
		mux_push_tx(ep);
}

void rdfi_mux_ep_av_changed(struct rdfi_ep *ep, bool removed)
{
	ofi_genlock_lock(&ep->util_ep.lock);
	ofi_atomic_inc32(&ep->av_gen);
	if (ep->srx)
		ep->srx->owner_ops->foreach_unspec_addr(ep->srx, mux_unexp_get_addr);
	if (!removed)
		mux_sync_av_peers_locked(ep);
	ofi_genlock_unlock(&ep->util_ep.lock);
}

/* ---- send / recv ops ----------------------------------------------------- */

static bool mux_is_self(struct rdfi_ep *ep, fi_addr_t dest)
{
	struct sockaddr_in *a;

	if (!ep->util_ep.av || dest == FI_ADDR_UNSPEC)
		return false;
	a = ofi_ip_av_get_addr(ep->util_ep.av, dest);
	return a && a->sin_addr.s_addr == ep->name.sin_addr.s_addr &&
	       a->sin_port == ep->name.sin_port;
}

static ssize_t mux_send_self(struct rdfi_ep *ep, struct rdfi_tx_op *op, fi_addr_t dest)
{
	struct rdfi_mux_hdr h;
	uint8_t *flat = NULL;
	const uint8_t *payload;
	int ret;

	memset(&h, 0, sizeof(h));
	h.magic = RDFI_MUX_REC_MAGIC;
	h.type = RDFI_MUX_REC_EAGER;
	h.flags = op->hdr_flags & (RDFI_F_TAGGED | RDFI_F_DATA);
	h.src_ip = ep->name.sin_addr.s_addr;
	h.src_vport = ep->name.sin_port;
	h.dst_ip = ep->name.sin_addr.s_addr;
	h.dst_vport = ep->name.sin_port;
	h.total_size = op->size;
	h.tag = op->tag;
	h.data = op->data;

	if (op->iov_count == 1 || op->size == 0) {
		payload = op->iov_count ? op->iov[0].iov_base : NULL;
	} else {
		flat = malloc(op->size);
		if (!flat)
			return -FI_ENOMEM;
		ofi_copy_from_iov(flat, op->size, op->iov, op->iov_count, 0);
		payload = flat;
	}
	ret = mux_msg_start(ep, &ep->name, dest, &h, payload ? payload : (const uint8_t *)"",
			    op->size);
	free(flat);
	if (ret)
		return ret;
	op->started = true;
	op->posted = op->size;
	op->ack_wait = false;
	mux_op_try_complete(ep, op);
	return 0;
}

static ssize_t mux_send_common(struct rdfi_ep *ep, const struct iovec *iov, size_t count,
			       fi_addr_t dest, void *context, uint64_t tag, uint64_t data,
			       uint64_t flags, bool tagged)
{
	struct rdfi_mux_ep *m = ep->mux;
	struct rdfi_tx_op *op;
	struct sockaddr_in *dst_sa;
	size_t size;
	ssize_t ret = 0;

	if (count > RDFI_IOV_LIMIT)
		return -FI_EINVAL;
	size = ofi_total_iov_len(iov, count);
	if (size > rdfi_max_msg())
		return -FI_EMSGSIZE;
	if ((flags & FI_INJECT) && size > RDFI_INJECT_SIZE)
		return -FI_EINVAL;

	ofi_genlock_lock(&ep->util_ep.lock);
	if (!ep->enabled) {
		ret = -FI_EOPBADSTATE;
		goto out;
	}
	if (!mux_check_daemon_alive(ep, false)) {
		ret = -(m->dead_err ? m->dead_err : FI_EIO);
		goto out;
	}
	if (dest == FI_ADDR_UNSPEC || !ep->util_ep.av) {
		ret = -FI_EINVAL;
		goto out;
	}
	dst_sa = ofi_ip_av_get_addr(ep->util_ep.av, dest);
	if (!dst_sa) {
		ret = -FI_EINVAL;
		goto out;
	}

	op = mux_op_alloc(ep);
	if (!op) {
		mux_progress_locked(ep);
		op = mux_op_alloc(ep);
		if (!op) {
			ret = m->dead ? -(m->dead_err ? m->dead_err : FI_EIO) : -FI_EAGAIN;
			goto out;
		}
	}

	op->context = context;
	op->tag = tag;
	op->data = data;
	op->size = size;
	op->flags = (tagged ? FI_TAGGED : FI_MSG) | FI_SEND |
		    (flags & (FI_COMPLETION | FI_INJECT | FI_INJECT_COMPLETE |
			      FI_TRANSMIT_COMPLETE | FI_DELIVERY_COMPLETE | FI_MATCH_COMPLETE));
	op->hdr_flags = (tagged ? RDFI_F_TAGGED : 0) |
			((flags & FI_REMOTE_CQ_DATA) ? RDFI_F_DATA : 0);
	if (!(flags & FI_INJECT)) {
		if (flags & FI_MATCH_COMPLETE)
			op->hdr_flags |= RDFI_F_ACK_MATCH;
		else if (flags & FI_DELIVERY_COMPLETE)
			op->hdr_flags |= RDFI_F_ACK_DELIVERY;
	}
	op->ack_wait = (op->hdr_flags & (RDFI_F_ACK_MATCH | RDFI_F_ACK_DELIVERY)) != 0;

	if (flags & FI_INJECT) {
		void *copy = op->inline_copy;

		if (size > sizeof(op->inline_copy)) {
			op->inject_buf = malloc(size);
			if (!op->inject_buf) {
				mux_op_free(ep, op);
				ret = -FI_ENOMEM;
				goto out;
			}
			copy = op->inject_buf;
		}
		ofi_copy_from_iov(copy, size, iov, count, 0);
		op->iov[0].iov_base = copy;
		op->iov[0].iov_len = size;
		op->iov_count = 1;
	} else {
		memcpy(op->iov, iov, count * sizeof(*iov));
		op->iov_count = count;
	}

	if (mux_is_self(ep, dest)) {
		ret = mux_send_self(ep, op, dest);
		if (ret)
			mux_op_free(ep, op);
		goto out;
	}

	m->op_meta[op->idx] = (struct mux_op_meta){
		.dst_ip = dst_sa->sin_addr.s_addr,
		.dst_vport = dst_sa->sin_port,
		.msg_id = ++m->next_msg_id,
	};
	dlist_insert_tail(&op->entry, &m->txq);
	mux_push_tx(ep);
out:
	ofi_genlock_unlock(&ep->util_ep.lock);
	return ret;
}

static ssize_t mux_send(struct fid_ep *ep_fid, const void *buf, size_t len, void *desc,
			fi_addr_t dest, void *context)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	(void)desc;
	return mux_send_common(ep, &iov, 1, dest, context, 0, 0, ep->util_ep.tx_op_flags, false);
}

static ssize_t mux_sendv(struct fid_ep *ep_fid, const struct iovec *iov, void **desc,
			 size_t count, fi_addr_t dest, void *context)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);

	(void)desc;
	return mux_send_common(ep, iov, count, dest, context, 0, 0, ep->util_ep.tx_op_flags, false);
}

static ssize_t mux_sendmsg(struct fid_ep *ep_fid, const struct fi_msg *msg, uint64_t flags)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);

	return mux_send_common(ep, msg->msg_iov, msg->iov_count, msg->addr, msg->context, 0,
			       msg->data, flags | ep->util_ep.tx_msg_flags, false);
}

static ssize_t mux_inject(struct fid_ep *ep_fid, const void *buf, size_t len, fi_addr_t dest)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	return mux_send_common(ep, &iov, 1, dest, NULL, 0, 0, ep->util_ep.inject_op_flags, false);
}

static ssize_t mux_senddata(struct fid_ep *ep_fid, const void *buf, size_t len, void *desc,
			    uint64_t data, fi_addr_t dest, void *context)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	(void)desc;
	return mux_send_common(ep, &iov, 1, dest, context, 0, data,
			       ep->util_ep.tx_op_flags | FI_REMOTE_CQ_DATA, false);
}

static ssize_t mux_injectdata(struct fid_ep *ep_fid, const void *buf, size_t len,
			      uint64_t data, fi_addr_t dest)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	return mux_send_common(ep, &iov, 1, dest, NULL, 0, data,
			       ep->util_ep.inject_op_flags | FI_REMOTE_CQ_DATA, false);
}

static ssize_t mux_tsend(struct fid_ep *ep_fid, const void *buf, size_t len, void *desc,
			 fi_addr_t dest, uint64_t tag, void *context)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	(void)desc;
	return mux_send_common(ep, &iov, 1, dest, context, tag, 0, ep->util_ep.tx_op_flags, true);
}

static ssize_t mux_tsendv(struct fid_ep *ep_fid, const struct iovec *iov, void **desc,
			  size_t count, fi_addr_t dest, uint64_t tag, void *context)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);

	(void)desc;
	return mux_send_common(ep, iov, count, dest, context, tag, 0, ep->util_ep.tx_op_flags, true);
}

static ssize_t mux_tsendmsg(struct fid_ep *ep_fid, const struct fi_msg_tagged *msg, uint64_t flags)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);

	return mux_send_common(ep, msg->msg_iov, msg->iov_count, msg->addr, msg->context, msg->tag,
			       msg->data, flags | ep->util_ep.tx_msg_flags, true);
}

static ssize_t mux_tinject(struct fid_ep *ep_fid, const void *buf, size_t len,
			   fi_addr_t dest, uint64_t tag)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	return mux_send_common(ep, &iov, 1, dest, NULL, tag, 0, ep->util_ep.inject_op_flags, true);
}

static ssize_t mux_tsenddata(struct fid_ep *ep_fid, const void *buf, size_t len, void *desc,
			     uint64_t data, fi_addr_t dest, uint64_t tag, void *context)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	(void)desc;
	return mux_send_common(ep, &iov, 1, dest, context, tag, data,
			       ep->util_ep.tx_op_flags | FI_REMOTE_CQ_DATA, true);
}

static ssize_t mux_tinjectdata(struct fid_ep *ep_fid, const void *buf, size_t len,
			       uint64_t data, fi_addr_t dest, uint64_t tag)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };

	return mux_send_common(ep, &iov, 1, dest, NULL, tag, data,
			       ep->util_ep.inject_op_flags | FI_REMOTE_CQ_DATA, true);
}

static ssize_t mux_check_recv_dead(struct rdfi_ep *ep)
{
	ssize_t ret = 0;

	ofi_genlock_lock(&ep->util_ep.lock);
	if (!mux_check_daemon_alive(ep, false))
		ret = -(ep->mux->dead_err ? ep->mux->dead_err : FI_EIO);
	ofi_genlock_unlock(&ep->util_ep.lock);
	return ret;
}

static ssize_t mux_recv(struct fid_ep *ep_fid, void *buf, size_t len, void *desc,
			fi_addr_t src, void *context)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	ssize_t rc = mux_check_recv_dead(ep);

	return rc ? rc : fi_recv(ep->srx_ep, buf, len, desc, src, context);
}

static ssize_t mux_recvv(struct fid_ep *ep_fid, const struct iovec *iov, void **desc,
			 size_t count, fi_addr_t src, void *context)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	ssize_t rc = mux_check_recv_dead(ep);

	return rc ? rc : fi_recvv(ep->srx_ep, iov, desc, count, src, context);
}

static ssize_t mux_recvmsg(struct fid_ep *ep_fid, const struct fi_msg *msg, uint64_t flags)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	ssize_t rc = mux_check_recv_dead(ep);

	return rc ? rc : fi_recvmsg(ep->srx_ep, msg, flags);
}

static ssize_t mux_trecv(struct fid_ep *ep_fid, void *buf, size_t len, void *desc,
			 fi_addr_t src, uint64_t tag, uint64_t ignore, void *context)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	ssize_t rc = mux_check_recv_dead(ep);

	return rc ? rc : fi_trecv(ep->srx_ep, buf, len, desc, src, tag, ignore, context);
}

static ssize_t mux_trecvv(struct fid_ep *ep_fid, const struct iovec *iov, void **desc,
			  size_t count, fi_addr_t src, uint64_t tag, uint64_t ignore,
			  void *context)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	ssize_t rc = mux_check_recv_dead(ep);

	return rc ? rc : fi_trecvv(ep->srx_ep, iov, desc, count, src, tag, ignore, context);
}

static ssize_t mux_trecvmsg(struct fid_ep *ep_fid, const struct fi_msg_tagged *msg, uint64_t flags)
{
	struct rdfi_ep *ep = mux_ep_of(ep_fid);
	ssize_t rc = mux_check_recv_dead(ep);

	return rc ? rc : fi_trecvmsg(ep->srx_ep, msg, flags);
}

static struct fi_ops_msg rdfi_mux_msg_ops = {
	.size = sizeof(struct fi_ops_msg),
	.recv = mux_recv,
	.recvv = mux_recvv,
	.recvmsg = mux_recvmsg,
	.send = mux_send,
	.sendv = mux_sendv,
	.sendmsg = mux_sendmsg,
	.inject = mux_inject,
	.senddata = mux_senddata,
	.injectdata = mux_injectdata,
};

static struct fi_ops_tagged rdfi_mux_tagged_ops = {
	.size = sizeof(struct fi_ops_tagged),
	.recv = mux_trecv,
	.recvv = mux_trecvv,
	.recvmsg = mux_trecvmsg,
	.send = mux_tsend,
	.sendv = mux_tsendv,
	.sendmsg = mux_tsendmsg,
	.inject = mux_tinject,
	.senddata = mux_tsenddata,
	.injectdata = mux_tinjectdata,
};

/* ---- endpoint control, bind, getname, close ------------------------------ */

static int mux_getname(fid_t fid, void *addr, size_t *addrlen)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);
	size_t want = sizeof(ep->name);

	if (*addrlen < want) {
		*addrlen = want;
		return -FI_ETOOSMALL;
	}
	memcpy(addr, &ep->name, want);
	*addrlen = want;
	return 0;
}

static struct fi_ops_cm rdfi_mux_cm_ops = {
	.size = sizeof(struct fi_ops_cm),
	.setname = fi_no_setname,
	.getname = mux_getname,
	.getpeer = fi_no_getpeer,
	.connect = fi_no_connect,
	.listen = fi_no_listen,
	.accept = fi_no_accept,
	.reject = fi_no_reject,
	.shutdown = fi_no_shutdown,
	.join = fi_no_join,
};

static ssize_t mux_cancel(fid_t fid, void *context)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);

	return fi_cancel(&ep->srx_ep->fid, context);
}

static int mux_getopt(fid_t fid, int level, int optname, void *optval, size_t *optlen)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);

	return fi_getopt(&ep->srx_ep->fid, level, optname, optval, optlen);
}

static int mux_setopt(fid_t fid, int level, int optname, const void *optval, size_t optlen)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);

	return fi_setopt(&ep->srx_ep->fid, level, optname, optval, optlen);
}

static struct fi_ops_ep rdfi_mux_ep_ops = {
	.size = sizeof(struct fi_ops_ep),
	.cancel = mux_cancel,
	.getopt = mux_getopt,
	.setopt = mux_setopt,
	.tx_ctx = fi_no_tx_ctx,
	.rx_ctx = fi_no_rx_ctx,
	.rx_size_left = fi_no_rx_size_left,
	.tx_size_left = fi_no_tx_size_left,
};

static int mux_ep_bind(struct fid *fid, struct fid *bfid, uint64_t flags)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);

	if (bfid->fclass == FI_CLASS_SRX_CTX || bfid->fclass == FI_CLASS_STX_CTX)
		return -FI_ENOSYS;
	return ofi_ep_bind(&ep->util_ep, bfid, flags);
}

static int mux_ep_enable(struct rdfi_ep *ep)
{
	struct util_srx_ctx *srx;
	int ret;

	if (ep->enabled)
		return 0;
	if ((ofi_needs_rx(ep->util_ep.caps) && !ep->util_ep.rx_cq) ||
	    (ofi_needs_tx(ep->util_ep.caps) && !ep->util_ep.tx_cq))
		return -FI_ENOCQ;
	if (!ep->util_ep.av)
		return -FI_ENOAV;

	srx = container_of(ep->srx_ep, struct util_srx_ctx, peer_srx.ep_fid);
	srx->rx_op_flags = ep->util_ep.rx_op_flags;
	srx->rx_msg_flags = ep->util_ep.rx_msg_flags;
	if (ep->util_ep.rx_cq) {
		ret = util_srx_bind(&ep->srx_ep->fid, &ep->util_ep.rx_cq->cq_fid.fid, FI_RECV);
		if (ret)
			return ret;
	}
	ep->enabled = true;
	ofi_genlock_lock(&ep->util_ep.lock);
	mux_sync_av_peers_locked(ep);
	ofi_genlock_unlock(&ep->util_ep.lock);
	return 0;
}

static int mux_ep_ctrl(struct fid *fid, int command, void *arg)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);

	(void)arg;
	switch (command) {
	case FI_ENABLE:
		return mux_ep_enable(ep);
	default:
		return -FI_ENOSYS;
	}
}

static void mux_srx_close(struct rdfi_ep *ep)
{
	struct util_srx_ctx *srx;

	if (!ep->srx_ep)
		return;
	srx = container_of(ep->srx_ep, struct util_srx_ctx, peer_srx.ep_fid);
	if (srx->cq) {
		ofi_genlock_lock(&ep->util_ep.lock);
		util_srx_close(&ep->srx_ep->fid);
		ofi_genlock_unlock(&ep->util_ep.lock);
	} else {
		ofi_array_destroy(&srx->src_recv_queues);
		ofi_array_destroy(&srx->src_trecv_queues);
		ofi_array_destroy(&srx->src_unexp_peers);
		ofi_bufpool_destroy(srx->rx_pool);
		ofi_genlock_destroy(&srx->unspec_lock);
		free(srx);
	}
	ep->srx_ep = NULL;
	ep->srx = NULL;
}

static int mux_ep_close(struct fid *fid)
{
	struct rdfi_ep *ep = container_of(fid, struct rdfi_ep, util_ep.ep_fid.fid);
	struct rdfi_mux_ep *m = ep->mux;

	if (ep->enabled && m && !m->dead) {
		uint64_t deadline = rdfi_mux_now_ms() + 2000;

		/* Drain queued sends/ACKs and wait for daemon to consume c2d ring. */
		for (;;) {
			bool busy;

			ofi_genlock_lock(&ep->util_ep.lock);
			mux_progress_locked(ep);
			busy = !m->dead && (!dlist_empty(&m->txq) || !dlist_empty(&m->active) ||
					    m->nacks > 0 || m->reg_peers_sent < m->n_reg_peers ||
					    __atomic_load_n(&m->shm->ctrl.c2d_tail, __ATOMIC_ACQUIRE) !=
					    m->c2d_head_priv);
			if (busy)
				mux_wake_daemon(m);
			ofi_genlock_unlock(&ep->util_ep.lock);
			if (!busy || rdfi_mux_now_ms() >= deadline)
				break;
			sched_yield();
		}
	}

	ofi_genlock_lock(&ep->util_ep.lock);
	ep->enabled = false;
	if (m) {
		while (!dlist_empty(&m->txq)) {
			struct rdfi_tx_op *op = container_of(m->txq.next, struct rdfi_tx_op, entry);

			op->err = FI_ECANCELED;
			op->started = true;
			op->posted = op->size;
			op->ack_wait = false;
			mux_op_try_complete(ep, op);
		}
		while (!dlist_empty(&m->active)) {
			struct rdfi_tx_op *op = container_of(m->active.next, struct rdfi_tx_op, entry);

			op->err = FI_ECANCELED;
			op->started = true;
			op->posted = op->size;
			op->ack_wait = false;
			mux_op_try_complete(ep, op);
		}
		while (!dlist_empty(&m->rx_streams)) {
			struct mux_rx_stream *st = container_of(m->rx_streams.next,
								struct mux_rx_stream, entry);

			mux_fail_stream(ep, st, FI_ECANCELED);
		}
	}
	ofi_genlock_unlock(&ep->util_ep.lock);

	mux_srx_close(ep);

	if (m) {
		if (m->shm) {
			__atomic_store_n(&m->shm->ctrl.client_closed, 1u, __ATOMIC_RELEASE);
			munmap(m->shm, m->shm_size);
		}
		if (m->ep_fd >= 0)
			close(m->ep_fd);
		free(m->op_meta);
		free(m->acks);
		free(m);
		ep->mux = NULL;
	}

	ofi_endpoint_close(&ep->util_ep);
	free(ep->ops);
	fi_freeinfo(ep->info);
	free(ep);
	return 0;
}

static struct fi_ops rdfi_mux_ep_fi_ops = {
	.size = sizeof(struct fi_ops),
	.close = mux_ep_close,
	.bind = mux_ep_bind,
	.control = mux_ep_ctrl,
	.ops_open = fi_no_ops_open,
};

int rdfi_mux_endpoint(struct fid_domain *domain_fid, struct fi_info *info,
		      struct fid_ep **ep_fid, void *context)
{
	struct rdfi_domain *d = container_of(domain_fid, struct rdfi_domain, util.domain_fid);
	struct rdfi_mux_domain *md = d->mux;
	struct rdfi_ep *ep = NULL;
	struct rdfi_mux_ep *m = NULL;
	struct sockaddr_in req_sa;
	struct rdfi_mux_hello hello;
	struct rdfi_mux_reply rep;
	int shm_fd = -1;
	size_t i, tx_size, rx_size;
	int ret;

	if (!md || !info || !info->ep_attr || info->ep_attr->type != FI_EP_RDM)
		return -FI_EINVAL;

	memset(&req_sa, 0, sizeof(req_sa));
	if (info->src_addr && info->addr_format == FI_SOCKADDR_IN &&
	    info->src_addrlen >= sizeof(req_sa))
		memcpy(&req_sa, info->src_addr, sizeof(req_sa));

	ep = calloc(1, sizeof(*ep));
	if (!ep)
		return -FI_ENOMEM;
	ep->listen_fd = -1;

	m = calloc(1, sizeof(*m));
	if (!m) {
		free(ep);
		return -FI_ENOMEM;
	}
	m->ep_fd = -1;
	dlist_init(&m->txq);
	dlist_init(&m->active);
	dlist_init(&m->rx_streams);

	ret = ofi_endpoint_init(domain_fid, &rdfi_util_prov, info, &ep->util_ep, context,
				rdfi_mux_ep_progress);
	if (ret) {
		free(m);
		free(ep);
		return ret;
	}
	ep->domain = d;
	ep->mux = m;
	ep->info = fi_dupinfo(info);
	ep->buf_size = rdfi_params.buf_size;
	ep->rx_depth = rdfi_params.rx_depth;
	ep->min_multi_recv = RDFI_MIN_MULTI_RECV;
	dlist_init(&ep->free_ops);
	ofi_atomic_initialize32(&ep->av_gen, 0);
	if (!ep->info) {
		ret = -FI_ENOMEM;
		goto err;
	}

	tx_size = info->tx_attr && info->tx_attr->size ? info->tx_attr->size : RDFI_TX_SIZE;
	tx_size = MIN(MAX(tx_size, (size_t)16), (size_t)65535);
	ep->info->tx_attr->size = tx_size;
	rx_size = info->rx_attr && info->rx_attr->size ? info->rx_attr->size : RDFI_RX_SIZE;

	ep->ops = calloc(tx_size, sizeof(*ep->ops));
	m->op_meta = calloc(tx_size, sizeof(*m->op_meta));
	if (!ep->ops || !m->op_meta) {
		ret = -FI_ENOMEM;
		goto err;
	}
	for (i = 0; i < tx_size; i++) {
		ep->ops[i].idx = (uint32_t)i;
		dlist_insert_tail(&ep->ops[i].entry, &ep->free_ops);
	}

	/* Register this virtual endpoint with rdmany-muxd and receive its anonymous SHM ring FD. */
	ret = -FI_EIO;
	for (int attempt = 0; attempt < 6; attempt++) {
		m->ep_fd = connect_or_spawn(d->devname, md->sock_path, md->lock_path);
		if (m->ep_fd < 0) {
			ret = m->ep_fd;
			m->ep_fd = -1;
			goto err;
		}

		memset(&hello, 0, sizeof(hello));
		hello.magic = RDFI_MUX_CTRL_MAGIC;
		hello.version = RDFI_MUX_VERSION;
		hello.kind = RDFI_MUX_HELLO_EP;
		hello.req_vport = req_sa.sin_port;
		hello.pid = (uint32_t)getpid();

		ret = rdfi_mux_write_all(m->ep_fd, &hello, sizeof(hello));
		if (ret == 0)
			ret = rdfi_mux_recv_with_fd(m->ep_fd, &rep, sizeof(rep), &shm_fd);
		if (ret == 0)
			break;
		close(m->ep_fd);
		m->ep_fd = -1;
		if (shm_fd >= 0) {
			close(shm_fd);
			shm_fd = -1;
		}
		if (ret != -ECONNRESET && ret != -EPIPE)
			goto err;
		usleep(50000);
	}
	if (ret)
		goto err;
	if (rep.magic != RDFI_MUX_CTRL_MAGIC || rep.version != RDFI_MUX_VERSION) {
		ret = -FI_EPROTO;
		goto err;
	}
	if (rep.status != 0) {
		ret = rep.status == EADDRINUSE ? -FI_EADDRNOTAVAIL : -rep.status;
		goto err;
	}
	if (shm_fd < 0 || rep.ring_size != RDFI_MUX_RING_SIZE) {
		ret = -FI_EPROTO;
		goto err;
	}

	m->shm_size = sizeof(struct rdfi_mux_shm);
	m->shm = mmap(NULL, m->shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
	close(shm_fd);
	shm_fd = -1;
	if (m->shm == MAP_FAILED) {
		m->shm = NULL;
		ret = -errno;
		goto err;
	}
	m->ring_size = rep.ring_size;
	m->client_id = rep.client_id;
	rdfi_mux_set_nonblock(m->ep_fd);

	mux_make_sa(&ep->name,
		    req_sa.sin_addr.s_addr != htonl(INADDR_ANY) ? req_sa.sin_addr.s_addr : rep.host_ip,
		    rep.assigned_vport);

	ret = util_ep_srx_context(&d->util, rx_size, RDFI_IOV_LIMIT, RDFI_MIN_MULTI_RECV,
				  mux_srx_update, &ep->util_ep.lock, &ep->srx_ep);
	if (ret)
		goto err;
	ep->srx = container_of(ep->srx_ep, struct fid_peer_srx, ep_fid);
	ep->srx->peer_ops = &mux_srx_peer_ops;

	*ep_fid = &ep->util_ep.ep_fid;
	(*ep_fid)->fid.ops = &rdfi_mux_ep_fi_ops;
	(*ep_fid)->ops = &rdfi_mux_ep_ops;
	(*ep_fid)->cm = &rdfi_mux_cm_ops;
	(*ep_fid)->msg = &rdfi_mux_msg_ops;
	(*ep_fid)->tagged = &rdfi_mux_tagged_ops;
	return 0;

err:
	if (shm_fd >= 0)
		close(shm_fd);
	mux_srx_close(ep);
	if (m->shm)
		munmap(m->shm, m->shm_size);
	if (m->ep_fd >= 0)
		close(m->ep_fd);
	free(m->op_meta);
	free(m->acks);
	free(m);
	ep->mux = NULL;
	ofi_endpoint_close(&ep->util_ep);
	free(ep->ops);
	fi_freeinfo(ep->info);
	free(ep);
	return ret;
}
