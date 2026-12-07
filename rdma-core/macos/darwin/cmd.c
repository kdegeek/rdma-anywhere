// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * The uverbs commands where no kernel RDMA core answers them, and the
 * descriptors it would make.
 *
 * Every command of the library leaves through three call sites: the ioctl
 * in execute_ioctl() (cmd_ioctl.c) and the write in _execute_cmd_write()
 * and _execute_cmd_write_ex() (cmd_fallback.c), where a patch puts
 * verbs_darwin_cmd_ioctl() and verbs_darwin_cmd_write(). A device whose
 * provider has a kernel piece that speaks the commands (cmd_ioctl() and
 * cmd_write() of <infiniband/darwin.h>) gets them on its cmd_fd. Any other
 * device gets the local answers:
 *
 *  - every ioctl fails with ENOTTY, "the ioctl framework is entirely
 *    absent" (_execute_ioctl_fallback()), which sends upstream's own logic
 *    to the write format and, for GIDs, to the sysfs readers
 *    (darwin/sysfs.c); except the one ioctl the library sends by itself for
 *    every device it opens, ASYNC_EVENT_ALLOC (ibv_cmd_alloc_async_fd(),
 *    from verbs_open_device()), answered with a descriptor made here;
 *  - every write fails with ENOSYS, except CREATE_COMP_CHANNEL, which
 *    ibv_create_comp_channel() sends by itself, answered with a descriptor
 *    made here when the provider raises completion events.
 *
 * Those descriptors are the read sides of datagram socket pairs: a
 * datagram keeps each record whole, as the kernel's event file returns one
 * event per read(). The layer keeps the write sides, into which
 * verbs_darwin_comp_event() and verbs_darwin_async_event() put the records
 * ibv_get_cq_event() and ibv_get_async_event() read.
 *
 * A completion channel remembers the provider of the context it was made
 * for. When that provider counts its queues' events (comp_event_alive() of
 * <infiniband/darwin.h>), ibv_get_cq_event() reads the channel through
 * verbs_darwin_comp_read() (a second patch puts it in place of read()),
 * which asks the provider about each record before the library follows its
 * pointer, and the provider's destroy drops the queue's unread records with
 * verbs_darwin_comp_close(): what a kernel does for its event file. A
 * context's asynchronous descriptor does the same for the events of its
 * queue pairs and shared receive queues, with async_event_alive(),
 * verbs_darwin_async_read() (a third patch, in ibv_get_async_event()) and
 * verbs_darwin_async_close().
 *
 * Upstream closes the read sides itself (ibv_destroy_comp_channel(),
 * verbs_uninit_context()) and tells nobody. A write side is closed when a
 * write to it finds the read side gone, when the table is swept (each time
 * a descriptor is made here), when its read side's number is handed out
 * again, or by verbs_darwin_fd_forget().
 */
#define _GNU_SOURCE
#include <config.h>

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <ccan/list.h>
#include <rdma/ib_user_verbs.h>
#include <rdma/ib_user_ioctl_cmds.h>
#include <rdma/rdma_user_ioctl_cmds.h>
#include <infiniband/driver.h>
#include <infiniband/darwin.h>

#include "darwin_priv.h"

/* No SIGPIPE on Linux by flag; on macOS by SO_NOSIGPIPE, and the flag too. */
#ifdef MSG_NOSIGNAL
#define DARWIN_SEND_FLAGS (MSG_DONTWAIT | MSG_NOSIGNAL)
#else
#define DARWIN_SEND_FLAGS MSG_DONTWAIT
#endif

/*
 * Room for many queued events. A BSD datagram socket charges each record
 * for the buffers it sits in, so the default holds only a few dozen.
 */
#define DARWIN_EVENT_RCVBUF (64 * 1024)

/* Records a queue's destruction looks through before it needs the heap. */
#define DARWIN_DRAIN_STACK 64

static_assert(sizeof(struct ib_uverbs_comp_event_desc) == 8,
	      "ibv_get_cq_event() reads 8-byte records");
static_assert(sizeof(struct ib_uverbs_async_event_desc) == 16,
	      "ibv_get_async_event() reads 16-byte records");

/*
 * CMD: the cmd_fd of a context on a device of ours. COMP: the read side of
 * a completion channel. ASYNC: the read side of a context's async_fd.
 */
enum darwin_fd_kind {
	DARWIN_FD_CMD,
	DARWIN_FD_COMP,
	DARWIN_FD_ASYNC,
};

/* A descriptor upstream holds, by its number. */
struct darwin_fd_ent {
	struct list_node entry;
	int fd;
	enum darwin_fd_kind kind;
	/* COMP, ASYNC: the write side, the layer's own; CMD: -1 */
	int peer;
	/*
	 * CMD: the provider of the context's device and its caps. COMP and
	 * ASYNC: the provider of the context the descriptor was made for
	 * (caps unused).
	 */
	const struct verbs_darwin_ops *dops;
	uint32_t caps;
};

/*
 * The layer's lock: the table, and every record put on or taken off an
 * event pair by the layer. The order of the locks, outermost first, with a
 * provider that counts its queues' events (provider_macos.c and
 * tests/darwin/loop.c say which of theirs stand where):
 *
 *   1. the provider's locks held while it puts an event
 *      (verbs_darwin_comp_event(), verbs_darwin_async_event()) or closes a
 *      queue (verbs_darwin_comp_close());
 *   2. fd_lock;
 *   3. what comp_event_alive(), async_event_alive() and the closed() of
 *      verbs_darwin_comp_close() and verbs_darwin_async_close() take: the
 *      provider's count of events, a lock under which nothing of the layer
 *      is called.
 *
 * The readers (verbs_darwin_comp_read(), verbs_darwin_async_read()) hold
 * fd_lock across taking one record and asking the provider about it;
 * verbs_darwin_comp_close() and verbs_darwin_async_close() hold it across
 * closed() and the drop. Neither holds it across a wait,
 * and nothing under it blocks: the sockets are used with MSG_DONTWAIT. No
 * other lock of the layer is taken under it (context_owner() lets it go
 * before it asks darwin/ibdev.c).
 */
static pthread_mutex_t fd_lock = PTHREAD_MUTEX_INITIALIZER;
static LIST_HEAD(fd_table);

static struct darwin_fd_ent *fd_find_locked(int fd)
{
	struct darwin_fd_ent *e;

	list_for_each(&fd_table, e, entry)
		if (e->fd == fd)
			return e;
	return NULL;
}

static void fd_drop_locked(struct darwin_fd_ent *e, bool close_peer)
{
	list_del(&e->entry);
	if (close_peer && e->peer >= 0)
		close(e->peer);
	free(e);
}

/*
 * The system has just handed out descriptor fd: what the table still holds
 * under that number belongs to a descriptor that was closed. Under a read
 * side's number, the pair is dead and its write side is closed; under a
 * write side's number, that write side was closed behind the layer's back
 * and must not be closed again.
 */
static void fd_claim_locked(int fd)
{
	struct darwin_fd_ent *e, *tmp;

	list_for_each_safe(&fd_table, e, tmp, entry) {
		if (e->fd == fd)
			fd_drop_locked(e, true);
		else if (e->peer == fd)
			fd_drop_locked(e, false);
	}
}

/*
 * Whether the read side of a pair is gone. Closing one socket of a BSD
 * datagram pair disconnects the other and leaves ECONNRESET pending on it;
 * on Linux the other learns it only at its next send (send_record()).
 * *ours is false when wfd itself is no longer the layer's socket.
 */
static bool peer_gone(int wfd, bool *ours)
{
	struct sockaddr_storage addr;
	socklen_t addr_len = sizeof(addr);
	socklen_t err_len = sizeof(int);
	int err = 0;

	*ours = true;
	if (getsockopt(wfd, SOL_SOCKET, SO_ERROR, &err, &err_len)) {
		if (errno != EBADF && errno != ENOTSOCK)
			return false;
		*ours = false;
		return true;
	}
	if (err)
		return true;
	return getpeername(wfd, (struct sockaddr *)&addr, &addr_len) &&
	       errno == ENOTCONN;
}

/*
 * The event pair of that kind (a completion channel, a context's
 * asynchronous descriptor) whose read side is fd, if fd is still that read
 * side: an entry whose pair is dead (its read side was closed, and fd may
 * now be anything) is dropped, and NULL returned.
 */
static struct darwin_fd_ent *pair_find_locked(int fd, enum darwin_fd_kind kind)
{
	struct darwin_fd_ent *e = fd_find_locked(fd);
	bool ours;

	if (!e || e->kind != kind)
		return NULL;
	if (peer_gone(e->peer, &ours)) {
		fd_drop_locked(e, ours);
		return NULL;
	}
	return e;
}

static struct darwin_fd_ent *comp_find_locked(int fd)
{
	return pair_find_locked(fd, DARWIN_FD_COMP);
}

static void fd_sweep_locked(void)
{
	struct darwin_fd_ent *e, *tmp;
	int err = errno;
	bool ours;

	list_for_each_safe(&fd_table, e, tmp, entry) {
		if (e->kind == DARWIN_FD_CMD) {
			if (fcntl(e->fd, F_GETFD) == -1 && errno == EBADF)
				fd_drop_locked(e, false);
			continue;
		}
		if (peer_gone(e->peer, &ours))
			fd_drop_locked(e, ours);
	}
	errno = err;
}

static void fd_insert(struct darwin_fd_ent *e)
{
	pthread_mutex_lock(&fd_lock);
	fd_claim_locked(e->fd);
	if (e->peer >= 0)
		fd_claim_locked(e->peer);
	fd_sweep_locked();
	list_add_tail(&fd_table, &e->entry);
	pthread_mutex_unlock(&fd_lock);
}

static int add_fd_flag(int fd, int get, int set, int flag)
{
	int flags = fcntl(fd, get);

	if (flags == -1 || fcntl(fd, set, flags | flag) == -1)
		return errno;
	return 0;
}

static int set_nosigpipe(int fd)
{
#ifdef SO_NOSIGPIPE
	int one = 1;

	if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)))
		return errno;
#endif
	return 0;
}

/*
 * Applications set O_NONBLOCK on the read side themselves and poll() it;
 * the write side never blocks and never raises SIGPIPE. Both are closed
 * across exec (no SOCK_CLOEXEC on macOS: fcntl()).
 */
static int setup_pair(int rfd, int wfd)
{
	int size = DARWIN_EVENT_RCVBUF;
	int ret;

	ret = add_fd_flag(rfd, F_GETFD, F_SETFD, FD_CLOEXEC);
	if (!ret)
		ret = add_fd_flag(wfd, F_GETFD, F_SETFD, FD_CLOEXEC);
	if (!ret)
		ret = add_fd_flag(wfd, F_GETFL, F_SETFL, O_NONBLOCK);
	if (!ret)
		ret = set_nosigpipe(wfd);
	if (ret)
		return ret;

	/* Best effort: the default still holds one event per armed queue. */
	(void)setsockopt(rfd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
	return 0;
}

static int make_event_pair(enum darwin_fd_kind kind,
			   const struct verbs_darwin_ops *dops, int *read_fd)
{
	struct darwin_fd_ent *e;
	int sv[2];
	int ret;

	e = calloc(1, sizeof(*e));
	if (!e)
		return ENOMEM;

	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) {
		ret = errno;
		free(e);
		return ret;
	}
	ret = setup_pair(sv[0], sv[1]);
	if (ret) {
		close(sv[0]);
		close(sv[1]);
		free(e);
		return ret;
	}

	e->fd = sv[0];
	e->peer = sv[1];
	e->kind = kind;
	e->dops = dops;
	fd_insert(e);

	*read_fd = sv[0];
	return 0;
}

/* Returns 0, EAGAIN when the read side is full, EPIPE when it is gone. */
static int send_record(int wfd, const void *rec, size_t len)
{
	ssize_t sent;

	do {
		sent = send(wfd, rec, len, DARWIN_SEND_FLAGS);
	} while (sent < 0 && errno == EINTR);

	if (sent == (ssize_t)len)
		return 0;
	if (sent >= 0)
		return EIO;
	/* macOS answers a full datagram receiver with ENOBUFS. */
	if (errno == EAGAIN || errno == ENOBUFS)
		return EAGAIN;
#if EWOULDBLOCK != EAGAIN
	if (errno == EWOULDBLOCK)
		return EAGAIN;
#endif
	if (errno == EPIPE || errno == ECONNRESET || errno == ECONNREFUSED ||
	    errno == ENOTCONN || errno == EDESTADDRREQ)
		return EPIPE;
	return errno;
}

static int queue_event(int read_fd, enum darwin_fd_kind kind,
		       const void *rec, size_t len)
{
	struct darwin_fd_ent *e;
	int ret;

	if (read_fd < 0)
		return EINVAL;

	pthread_mutex_lock(&fd_lock);
	e = fd_find_locked(read_fd);
	if (!e || e->kind != kind) {
		/* Not a descriptor the layer made, or already forgotten */
		pthread_mutex_unlock(&fd_lock);
		return EINVAL;
	}
	ret = send_record(e->peer, rec, len);
	if (ret == EPIPE)
		fd_drop_locked(e, true);
	pthread_mutex_unlock(&fd_lock);
	return ret;
}

int verbs_darwin_comp_event(struct ibv_cq *cq)
{
	struct ib_uverbs_comp_event_desc desc = {};

	if (!cq)
		return EINVAL;
	if (!cq->channel)
		return 0;

	/* What the kernel returns: the user handle, the struct ibv_cq. */
	desc.cq_handle = (uintptr_t)cq;
	return queue_event(cq->channel->fd, DARWIN_FD_COMP, &desc,
			   sizeof(desc));
}

int verbs_darwin_async_event(struct ibv_context *context, uint64_t element,
			     enum ibv_event_type event_type)
{
	struct ib_uverbs_async_event_desc desc = {};

	if (!context)
		return EINVAL;

	desc.element = element;
	desc.event_type = event_type;
	return queue_event(context->async_fd, DARWIN_FD_ASYNC, &desc,
			   sizeof(desc));
}

/* The queue a completion record names, as a value: never followed here. */
static struct ibv_cq *rec_cq(const struct ib_uverbs_comp_event_desc *rec)
{
	return (struct ibv_cq *)(uintptr_t)rec->cq_handle;
}

static bool would_block(int err)
{
#if EWOULDBLOCK != EAGAIN
	if (err == EWOULDBLOCK)
		return true;
#endif
	return err == EAGAIN;
}

/*
 * What read() returns of a datagram of n bytes into len: at most len of
 * them, the rest of the record discarded.
 */
static ssize_t hand_out(void *buf, size_t len, const void *rec, ssize_t n)
{
	size_t k = (size_t)n < len ? (size_t)n : len;

	if (k)
		memcpy(buf, rec, k);
	return (ssize_t)k;
}

/*
 * read() on a completion channel (darwin_priv.h). Under fd_lock, records
 * are taken off the socket without blocking, and each is asked about
 * before it is handed out: one that names a destroyed queue is dropped and
 * the next is taken. With none left, fd_lock is let go and the thread
 * waits as read() would, in a recv() that only peeks: it answers at once
 * on a non-blocking descriptor (EAGAIN), after the receive time-out of a
 * descriptor that has one, and on a signal it is restarted or ends with
 * EINTR exactly as read() is; once a record is there, the taking starts
 * again (another thread may have taken it meanwhile).
 */
ssize_t verbs_darwin_comp_read(int fd, void *buf, size_t len)
{
	struct ib_uverbs_comp_event_desc desc;
	int (*alive)(struct ibv_cq *cq);
	struct darwin_fd_ent *e;
	ssize_t n;
	int err;

	for (;;) {
		pthread_mutex_lock(&fd_lock);
		e = comp_find_locked(fd);
		alive = e && e->dops ? e->dops->comp_event_alive : NULL;
		if (!alive) {
			/* Not a channel of a provider that counts. */
			pthread_mutex_unlock(&fd_lock);
			return read(fd, buf, len);
		}
		for (;;) {
			n = recv(fd, &desc, sizeof(desc), MSG_DONTWAIT);
			if (n < 0 && errno == EINTR)
				continue;
			/* A record of a destroyed queue is dropped. */
			if (n != (ssize_t)sizeof(desc) || alive(rec_cq(&desc)))
				break;
		}
		err = errno;
		pthread_mutex_unlock(&fd_lock);
		if (n >= 0)
			return hand_out(buf, len, &desc, n);
		if (!would_block(err)) {
			errno = err;
			return -1;
		}
		n = recv(fd, &desc, sizeof(desc), MSG_PEEK);
		if (n < 0)
			return -1;
	}
}

/*
 * <infiniband/darwin.h>. Every record naming cq is dropped, not only as
 * many as closed() counted: the queue is alive until its memory is freed,
 * so no other queue can have its address now, and a record naming it can
 * only be one of its own. The count makes the common case free (nothing
 * unread: the channel is not touched) and lets the provider see a fault in
 * its counts from the number returned.
 *
 * Under memory exhaustion the channel may hold more records than can be
 * held here at once: the records not taken stay at its head, those taken
 * and kept go back behind them (their order with the rest changes), and a
 * record naming cq among those not taken is left for the reader, which
 * skips it while no live queue has cq's address.
 */
unsigned int verbs_darwin_comp_close(struct ibv_cq *cq,
				     unsigned int (*closed)(struct ibv_cq *cq))
{
	struct ib_uverbs_comp_event_desc stack[DARWIN_DRAIN_STACK];
	struct ib_uverbs_comp_event_desc *recs = stack, *more;
	size_t num = 0, max = DARWIN_DRAIN_STACK, i;
	unsigned int unread = 1, dropped = 0;
	struct darwin_fd_ent *e;
	int err = errno;
	ssize_t n;

	if (!cq)
		return 0;

	pthread_mutex_lock(&fd_lock);
	if (closed)
		unread = closed(cq);
	if (!unread || !cq->channel)
		goto out;
	e = comp_find_locked(cq->channel->fd);
	if (!e)
		goto out;

	/* Everything on the channel, in order: no one else takes or puts. */
	for (;;) {
		if (num == max) {
			if (recs == stack)
				more = malloc(2 * max * sizeof(*recs));
			else
				more = realloc(recs, 2 * max * sizeof(*recs));
			if (!more)
				break;
			if (recs == stack)
				memcpy(more, stack, sizeof(stack));
			recs = more;
			max *= 2;
		}
		n = recv(e->fd, &recs[num], sizeof(recs[num]), MSG_DONTWAIT);
		if (n == (ssize_t)sizeof(recs[num]))
			num++;
		else if (n >= 0 || errno != EINTR)
			break;
	}

	/*
	 * The others back, in their order. Each fits: as much room was made
	 * as is used again. One that does not (the read side closed
	 * meanwhile) is lost with the channel.
	 */
	for (i = 0; i != num; i++) {
		if (rec_cq(&recs[i]) == cq) {
			dropped++;
			continue;
		}
		(void)send_record(e->peer, &recs[i], sizeof(recs[i]));
	}
out:
	pthread_mutex_unlock(&fd_lock);
	if (recs != stack)
		free(recs);
	errno = err;
	return dropped;
}

/*
 * Whether an asynchronous record names an object (a queue, a queue pair, a
 * shared receive queue, a work queue: element is its address) rather than a
 * port or the device (element is a number). ibv_get_async_event() reads the
 * same kinds.
 */
static bool async_names_object(uint32_t type)
{
	switch (type) {
	case IBV_EVENT_CQ_ERR:
	case IBV_EVENT_QP_FATAL:
	case IBV_EVENT_QP_REQ_ERR:
	case IBV_EVENT_QP_ACCESS_ERR:
	case IBV_EVENT_COMM_EST:
	case IBV_EVENT_SQ_DRAINED:
	case IBV_EVENT_PATH_MIG:
	case IBV_EVENT_PATH_MIG_ERR:
	case IBV_EVENT_QP_LAST_WQE_REACHED:
	case IBV_EVENT_SRQ_ERR:
	case IBV_EVENT_SRQ_LIMIT_REACHED:
	case IBV_EVENT_WQ_FATAL:
		return true;
	default:
		return false;
	}
}

/*
 * read() on a context's asynchronous descriptor (darwin_priv.h), as
 * verbs_darwin_comp_read() reads a completion channel: under fd_lock each
 * record that names an object is asked about (async_event_alive()) before
 * it is handed out, and one that names a destroyed object is dropped; with
 * none left, the wait is read()'s, in a recv() that only peeks. A record of
 * a port or of the device is handed out unasked.
 */
ssize_t verbs_darwin_async_read(int fd, void *buf, size_t len)
{
	struct ib_uverbs_async_event_desc desc;
	int (*alive)(uint64_t element, uint32_t event_type);
	struct darwin_fd_ent *e;
	ssize_t n;
	int err;

	for (;;) {
		pthread_mutex_lock(&fd_lock);
		e = pair_find_locked(fd, DARWIN_FD_ASYNC);
		alive = e && e->dops ? e->dops->async_event_alive : NULL;
		if (!alive) {
			/* Not the descriptor of a provider that counts. */
			pthread_mutex_unlock(&fd_lock);
			return read(fd, buf, len);
		}
		for (;;) {
			n = recv(fd, &desc, sizeof(desc), MSG_DONTWAIT);
			if (n < 0 && errno == EINTR)
				continue;
			/* A record of a destroyed object is dropped. */
			if (n != (ssize_t)sizeof(desc) ||
			    !async_names_object(desc.event_type) ||
			    alive(desc.element, desc.event_type))
				break;
		}
		err = errno;
		pthread_mutex_unlock(&fd_lock);
		if (n >= 0)
			return hand_out(buf, len, &desc, n);
		if (!would_block(err)) {
			errno = err;
			return -1;
		}
		n = recv(fd, &desc, sizeof(desc), MSG_PEEK);
		if (n < 0)
			return -1;
	}
}

/*
 * <infiniband/darwin.h>. As verbs_darwin_comp_close(), on the context's
 * asynchronous descriptor: every record that names the object is dropped,
 * the others are put back in their order. Under memory exhaustion the
 * records not taken stay at the head and are left to the reader, which
 * skips those of an object no longer alive.
 */
unsigned int verbs_darwin_async_close(struct ibv_context *context,
				      uint64_t element,
				      unsigned int (*closed)(uint64_t element))
{
	struct ib_uverbs_async_event_desc stack[DARWIN_DRAIN_STACK];
	struct ib_uverbs_async_event_desc *recs = stack, *more;
	size_t num = 0, max = DARWIN_DRAIN_STACK, i;
	unsigned int unread = 1, dropped = 0;
	struct darwin_fd_ent *e;
	int err = errno;
	ssize_t n;

	if (!context)
		return 0;

	pthread_mutex_lock(&fd_lock);
	if (closed)
		unread = closed(element);
	if (!unread || context->async_fd < 0)
		goto out;
	e = pair_find_locked(context->async_fd, DARWIN_FD_ASYNC);
	if (!e)
		goto out;

	/* Everything on the descriptor, in order: no one else takes or puts. */
	for (;;) {
		if (num == max) {
			if (recs == stack)
				more = malloc(2 * max * sizeof(*recs));
			else
				more = realloc(recs, 2 * max * sizeof(*recs));
			if (!more)
				break;
			if (recs == stack)
				memcpy(more, stack, sizeof(stack));
			recs = more;
			max *= 2;
		}
		n = recv(e->fd, &recs[num], sizeof(recs[num]), MSG_DONTWAIT);
		if (n == (ssize_t)sizeof(recs[num]))
			num++;
		else if (n >= 0 || errno != EINTR)
			break;
	}

	/* The others back, in their order. */
	for (i = 0; i != num; i++) {
		if (recs[i].element == element &&
		    async_names_object(recs[i].event_type)) {
			dropped++;
			continue;
		}
		(void)send_record(e->peer, &recs[i], sizeof(recs[i]));
	}
out:
	pthread_mutex_unlock(&fd_lock);
	if (recs != stack)
		free(recs);
	errno = err;
	return dropped;
}

int verbs_darwin_track_cmd_fd(int fd, const struct verbs_darwin_ops *dops,
			      uint32_t caps)
{
	struct darwin_fd_ent *e;

	e = calloc(1, sizeof(*e));
	if (!e)
		return ENOMEM;

	e->fd = fd;
	e->peer = -1;
	e->kind = DARWIN_FD_CMD;
	e->dops = dops;
	e->caps = caps;
	fd_insert(e);
	return 0;
}

void verbs_darwin_fd_forget(int fd)
{
	struct darwin_fd_ent *e;
	int err = errno;

	pthread_mutex_lock(&fd_lock);
	e = fd_find_locked(fd);
	if (e)
		fd_drop_locked(e, true);
	pthread_mutex_unlock(&fd_lock);
	errno = err;
}

/*
 * The provider of the device a context is open on: by its cmd_fd, which
 * open_cdev() (darwin/cdev.c) recorded and which stays valid as long as the
 * context, even after the device stops being reported; else by the device's
 * record. Neither, for a device that has no record (a provider that builds
 * its devices itself, cmd_fd -1): no provider, the local answers.
 */
static void context_owner(struct ibv_context *context,
			  const struct verbs_darwin_ops **dops, uint32_t *caps)
{
	struct verbs_darwin_ref ref;
	struct darwin_fd_ent *e;

	*dops = NULL;
	*caps = 0;

	if (context->cmd_fd >= 0) {
		pthread_mutex_lock(&fd_lock);
		e = fd_find_locked(context->cmd_fd);
		if (e && e->kind == DARWIN_FD_CMD) {
			*dops = e->dops;
			*caps = e->caps;
		}
		pthread_mutex_unlock(&fd_lock);
		if (*dops)
			return;
	}

	if (!context->device ||
	    verbs_darwin_get_by_sysfs(verbs_get_device(context->device)->sysfs,
				      &ref))
		return;
	*dops = ref.dops;
	*caps = ref.caps;
	verbs_darwin_put(&ref);
}

/*
 * read_attr_fd() (cmd_ioctl.h) takes the descriptor from the data of the
 * attribute in the caller's own array, which execute_ioctl() passes inline
 * after the header.
 */
static int local_alloc_async_fd(const struct verbs_darwin_ops *dops,
				struct ib_uverbs_ioctl_hdr *hdr)
{
	struct ib_uverbs_attr *attr = NULL;
	unsigned int i;
	int fd;
	int ret;

	if ((size_t)hdr->length !=
	    sizeof(*hdr) + (size_t)hdr->num_attrs * sizeof(hdr->attrs[0])) {
		errno = EINVAL;
		return -1;
	}
	for (i = 0; i != (unsigned int)hdr->num_attrs; i++) {
		if (hdr->attrs[i].attr_id ==
		    UVERBS_ATTR_ASYNC_EVENT_ALLOC_FD_HANDLE) {
			attr = &hdr->attrs[i];
			break;
		}
	}
	if (!attr) {
		errno = EINVAL;
		return -1;
	}

	/* recorded with the context's provider, which its reader asks */
	ret = make_event_pair(DARWIN_FD_ASYNC, dops, &fd);
	if (ret) {
		errno = ret;
		return -1;
	}
	attr->data = fd;
	return 0;
}

static int local_ioctl(const struct verbs_darwin_ops *dops,
		       struct ib_uverbs_ioctl_hdr *hdr)
{
	if (hdr && hdr->object_id == UVERBS_OBJECT_ASYNC_EVENT &&
	    hdr->method_id == UVERBS_METHOD_ASYNC_EVENT_ALLOC)
		return local_alloc_async_fd(dops, hdr);

	errno = ENOTTY;
	return -1;
}

/*
 * The request is struct ibv_create_comp_channel (kern-abi.h): the header,
 * then struct ib_uverbs_create_comp_channel, whose response field holds the
 * address of the caller's struct ib_uverbs_create_comp_channel_resp
 * (execute_cmd_write() in cmd_write.h sets it). The channel is recorded
 * with dops, the provider of the context, which its reader asks.
 */
static ssize_t local_create_comp_channel(const struct verbs_darwin_ops *dops,
					 uint32_t caps,
					 const struct ib_uverbs_cmd_hdr *hdr,
					 const void *req, size_t req_size)
{
	struct ib_uverbs_create_comp_channel_resp resp = {};
	struct ib_uverbs_create_comp_channel cmd;
	int fd;
	int ret;

	/*
	 * A channel that exists and never signals would put its program to
	 * sleep for good: none without a provider that raises events.
	 */
	if (!(caps & VERBS_DARWIN_CAP_EVENTS)) {
		errno = ENOSYS;
		return -1;
	}
	if (req_size < sizeof(*hdr) + sizeof(cmd) ||
	    (size_t)hdr->in_words * 4 != req_size ||
	    (size_t)hdr->out_words * 4 < sizeof(resp)) {
		errno = EINVAL;
		return -1;
	}
	memcpy(&cmd, (const uint8_t *)req + sizeof(*hdr), sizeof(cmd));
	if (!cmd.response) {
		errno = EFAULT;
		return -1;
	}

	ret = make_event_pair(DARWIN_FD_COMP, dops, &fd);
	if (ret) {
		errno = ret;
		return -1;
	}
	resp.fd = fd;
	memcpy((void *)(uintptr_t)cmd.response, &resp, sizeof(resp));
	return req_size;
}

static ssize_t local_write(const struct verbs_darwin_ops *dops, uint32_t caps,
			   const void *req, size_t req_size)
{
	struct ib_uverbs_cmd_hdr hdr;

	if (!req || req_size < sizeof(hdr)) {
		errno = EINVAL;
		return -1;
	}
	memcpy(&hdr, req, sizeof(hdr));

	/* An extended command carries IB_USER_VERBS_CMD_FLAG_EXTENDED. */
	if (hdr.command == IB_USER_VERBS_CMD_CREATE_COMP_CHANNEL)
		return local_create_comp_channel(dops, caps, &hdr, req,
						 req_size);

	/* Every other command needs a kernel object; there is none. */
	errno = ENOSYS;
	return -1;
}

int verbs_darwin_cmd_ioctl(struct ibv_context *context,
			   struct ib_uverbs_ioctl_hdr *hdr)
{
	const struct verbs_darwin_ops *dops;
	uint32_t caps;

	context_owner(context, &dops, &caps);
	if (dops && dops->cmd_ioctl)
		return dops->cmd_ioctl(context->cmd_fd, hdr);
	return local_ioctl(dops, hdr);
}

ssize_t verbs_darwin_cmd_write(struct ibv_context *context, const void *req,
			       size_t req_size)
{
	const struct verbs_darwin_ops *dops;
	uint32_t caps;

	context_owner(context, &dops, &caps);
	if (dops && dops->cmd_write)
		return dops->cmd_write(context->cmd_fd, req, req_size);
	return local_write(dops, caps, req, req_size);
}
