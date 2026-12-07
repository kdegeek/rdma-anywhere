// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_cm.c - queue pairs set up over a TCP side channel, by one thread per
 * endpoint, since the device has no connection manager yet (design 2.3).
 *
 * The initiator creates its queue pair (INIT, receives posted), dials the
 * peer's name, and the two ends prove to each other that they hold the key of
 * the cable between their devices (set-up version 4, the cable proof, below);
 * under that proof the initiator sends a request with its queue pair number and
 * the GIDs it may be named by; the peer creates its own, moves it to RTR and RTS
 * toward the first of those GIDs that its device does not have (cm_peer_gid),
 * and replies with its own; the initiator moves its queue pair to RTR and RTS the
 * same way. The socket stays open for the connection's life:
 * when the peer's process closes its endpoint or ends, the socket closes and
 * the application side tears the queue pair down (design 5).
 *
 * The thread never touches the endpoint's data structures: it hands
 * connections to the application side through ep->cm_events (rdfi_ep_cm_event)
 * and takes requests from ep->cm_requests. A connection carries a reference
 * for each holder: the application side, the thread, and each event in flight.
 */
#include "rdmany_fi.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/random.h>
#endif

#include "rcm_hmac.h"		/* rdmany/cm: the connection manager's SHA-256, HMAC and rcm_equal, unchanged */

/* ---- connections and their slots ----------------------------------------- */

struct rdfi_conn *rdfi_conn_alloc(struct rdfi_ep *ep)
{
	struct rdfi_conn *c = calloc(1, sizeof(*c));
	uint32_t i;

	if (!c)
		return NULL;
	pthread_mutex_lock(&ep->conn_lock);
	for (i = 0; i < RDFI_MAX_CONNS; i++) {
		if (!ep->conns[i])
			break;
	}
	if (i == RDFI_MAX_CONNS) {
		pthread_mutex_unlock(&ep->conn_lock);
		free(c);
		return NULL;
	}
	c->idx = i;
	c->gen = ++ep->conn_gens[i] & 0xfffff;
	/* published atomically: the application side's progress reads the slots with no lock (poll_rx) */
	if (rdfi_test_plain_slot())
		ep->conns[i] = c;
	else
		__atomic_store_n(&ep->conns[i], c, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&ep->conn_lock);

	c->ep = ep;
	ofi_atomic_initialize32(&c->ref, 1);
	c->state = RDFI_C_CONNECTING;
	c->fi_addr = FI_ADDR_UNSPEC;
	c->sock = -1;
	c->cm_state = RDFI_CM_IDLE;
	dlist_init(&c->txq);
	dlist_init(&c->active);
	dlist_init(&c->list_entry);
	dlist_init(&c->cm_entry);
	return c;
}

/* Whether this thread is the endpoint's set-up thread (cm_thread sets it). */
static __thread bool in_cm_thread;

static void conn_free(struct rdfi_conn *c)
{
	struct rdfi_ep *ep = c->ep;

	rdfi_conn_destroy_qp(c);
	if (c->sock >= 0)
		close(c->sock);
	pthread_mutex_lock(&ep->conn_lock);
	if (ep->conns[c->idx] == c) {
		if (rdfi_test_plain_slot())
			ep->conns[c->idx] = NULL;
		else
			__atomic_store_n(&ep->conns[c->idx], NULL, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&ep->conn_lock);
	free(c->acks);
	free(c);
}

/*
 * The last reference frees the connection. On the set-up thread, while the endpoint runs, it is handed to the
 * application side to free instead (ep->cm_dead, rdfi_conn_reap): the application side's progress reaches a connection
 * through ep->conns[] with no reference of its own (poll_rx, from a completion's work request id), so a free on the
 * thread could come between its load of the slot and its reads of the connection (the thread sanitizer, 2026-12-02:
 * the thread's free against poll_rx's read of the generation). The queue pair is destroyed here, off the application's
 * path, as before; only the slot and the memory wait. A stopping thread frees as before: the application side is then
 * in rdfi_cm_stop, waiting for it.
 */
void rdfi_conn_put(struct rdfi_conn *c)
{
	struct rdfi_ep *ep = c->ep;

	if (ofi_atomic_dec32(&c->ref))
		return;
	if (in_cm_thread && !__atomic_load_n(&ep->cm_stop, __ATOMIC_ACQUIRE) && !rdfi_test_thread_free()) {
		rdfi_conn_destroy_qp(c);
		pthread_mutex_lock(&ep->cm_lock);
		dlist_insert_tail(&c->cm_entry, &ep->cm_dead);
		ofi_atomic_inc32(&ep->cm_pending);	/* the application side's progress looks at the queues */
		pthread_mutex_unlock(&ep->cm_lock);
		return;
	}
	conn_free(c);
}

void rdfi_conn_reap(struct rdfi_ep *ep)
{
	struct dlist_entry dead;

	dlist_init(&dead);
	pthread_mutex_lock(&ep->cm_lock);
	while (!dlist_empty(&ep->cm_dead)) {
		struct dlist_entry *e = ep->cm_dead.next;

		dlist_remove(e);
		dlist_insert_tail(e, &dead);
	}
	pthread_mutex_unlock(&ep->cm_lock);
	while (!dlist_empty(&dead)) {
		struct rdfi_conn *c = container_of(dead.next, struct rdfi_conn, cm_entry);

		dlist_remove(&c->cm_entry);
		conn_free(c);
	}
}

/* ---- the queue between the thread and the application side --------------- */

void rdfi_ep_cm_event(struct rdfi_ep *ep, enum rdfi_cm_event_type type,
		      struct rdfi_conn *conn, int err)
{
	struct rdfi_cm_event *ev = calloc(1, sizeof(*ev));

	if (!ev) {
		RDFI_WARN(FI_LOG_EP_CTRL, "out of memory for a set-up event\n");
		return;
	}
	ev->type = type;
	ev->conn = conn;
	ev->err = err;
	ofi_atomic_inc32(&conn->ref);
	pthread_mutex_lock(&ep->cm_lock);
	dlist_insert_tail(&ev->entry, &ep->cm_events);
	ofi_atomic_inc32(&ep->cm_pending);
	pthread_mutex_unlock(&ep->cm_lock);
}

static int cm_request(struct rdfi_ep *ep, enum rdfi_cm_event_type type, struct rdfi_conn *conn)
{
	struct rdfi_cm_event *ev = calloc(1, sizeof(*ev));
	char one = 1;

	if (!ev)
		return -FI_ENOMEM;
	ev->type = type;
	ev->conn = conn;
	ofi_atomic_inc32(&conn->ref);
	pthread_mutex_lock(&ep->cm_lock);
	dlist_insert_tail(&ev->entry, &ep->cm_requests);
	pthread_mutex_unlock(&ep->cm_lock);
	if (write(ep->cm_wake[1], &one, 1) < 0 && errno != EAGAIN)
		RDFI_WARN(FI_LOG_EP_CTRL, "cannot wake the set-up thread: %s\n", strerror(errno));
	return 0;
}

int rdfi_cm_connect(struct rdfi_ep *ep, struct rdfi_conn *conn)
{
	return cm_request(ep, RDFI_REQ_DIAL, conn);
}

int rdfi_cm_close(struct rdfi_ep *ep, struct rdfi_conn *conn)
{
	return cm_request(ep, RDFI_REQ_CLOSE, conn);
}

int rdfi_cm_rebind(struct rdfi_ep *ep, struct rdfi_conn *conn)
{
	return cm_request(ep, RDFI_REQ_REBIND, conn);
}

/* ---- the cable proof (set-up version 4, the client proves first; 2026-12-02, Round 31b) ---------------------------
 *
 * The listener binds the device's designated address or FI_RDMANY_ADDR (rdmany_ep.c, ep_listen), an address any host
 * on that network can reach. Up to version 2 anything that reached it took a connection slot and a queue pair, and a
 * host on the network could claim a peer's name or identifier, or reach a receive posted for any source. Version 3 had
 * each end prove the cable's key, the listener first, which gave any host that reached the listener a proof over a
 * nonce of its choice: an offline test of key guesses. In version 4 the client proves first:
 *
 *   client                                        listener
 *                                           <-    CHALLENGE  nonce_s, end_s (at accept; no MAC)
 *   HELLO  nonce_c, end_c, flags, tag_c     ->    checks the HELLO, then computes and compares tag_c
 *                                           <-    SPROOF  proof_s
 *   checks proof_s; only then
 *   REQUEST  mac_c, the request's body      ->    computes and compares mac_c, then the request's fields and its name;
 *                                                 only then a connection slot and a queue pair
 *                                           <-    REP  mac_s, the reply's body
 *   checks mac_s, then the reply's fields
 *
 * No field of the request (name, queue pair number, GID) leaves the client before the listener has proved the key, and
 * the listener sends nothing computed under the key before the client has proved it: a host that only reaches the
 * listener gets a random nonce, and can test one guess of the key per TCP connection, online, under the caps. A host
 * on the path of a set-up, or a listener a client dials, still gets keyed outputs to test guesses offline, as with
 * the connection manager. Version 4 costs one message more than version 3 (5 against 4; 472 bytes against 448) and
 * half a round trip.
 *
 * The MACs: HMAC-SHA256 under the key (its characters, without the NUL; rcm_hmac.h), cut to RDFI_CM_TAG bytes. Their
 * inputs, label first, and the inputs' lengths, beside the connection manager's under the same key (rcm_wire.h):
 *   tag_c    "rdfi4 client proof" | nonce_s | nonce_c | end_c | end_s | flags                    53 bytes
 *   proof_s  "rdfi4 server"       | nonce_c | nonce_s | end_s | end_c                            46 bytes
 *   mac_c    "rdfi4 request"      | nonce_s | nonce_c | end_c | the request's body (160)         206 bytes
 *   mac_s    "rdfi4 reply"        | nonce_c | nonce_s | end_s | the reply's body (160)           204 bytes
 *   rcm2 hello 47 bytes, rcm2 reply 44 bytes (rcm_hello_tag, rcm_reply_proof)
 * No label is a prefix of another (nor of rcm's), so two inputs differ at a label byte whatever their lengths, and
 * every MAC names both nonces: no MAC stands for another, and replay, reflection and swaps between sessions fail.
 *
 * Every refusal before the REQUEST checks ends the same way: the socket closed, no reply, one local line
 * (rate-limited per cause at the listener; the client's one line per failed set-up). Tags are compared in constant
 * time (rcm_equal) at all four gates, and the listener computes each whole tag before it looks at anything else of
 * its message. Unproven set-ups are capped, RDFI_CM_PRESESSIONS in total and RDFI_CM_PRESESSIONS_PER_SOURCE from one
 * address, and held to RDFI_CM_PROOF_MS from accept to a whole REQUEST.
 *
 * What the proof does not cover: any process on either end host that can read the device's `position` holds the key,
 * as for the connection manager, so the proof stops every host without the cable, not a cabled host or a local user
 * of one; the simulated cable's key is predictable, and for tests only.
 */

/*
 * Random bytes for a nonce, failing closed, from the sources the engine's keys use (rdmany/engine/verbs_front.c, random32, lines
 * 978-991): getrandom on Linux, over EINTR and short reads, then a whole read of /dev/urandom; arc4random_buf on macOS.
 * 0, or -1 when no source gave them all: the set-up then refuses, never on zeros, a clock, a process ID or rand().
 * FI_RDMANY_TEST_RANDOM_FAIL=1 (a testing build) fails getrandom; =2 every source.
 */
static int cm_random(void *buf, size_t n)
{
	int fail = rdfi_test_random_fail();
#ifdef __APPLE__
	if (fail >= 2)
		return -1;
	arc4random_buf(buf, n);
	return 0;
#else
	size_t got = 0;
	int fd;

#ifdef __linux__
	while (got < n && !fail) {
		ssize_t k = getrandom((uint8_t *)buf + got, n - got, 0);

		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0)
			break;
		got += (size_t)k;
	}
	if (got == n)
		return 0;
#endif
	if (fail >= 2)
		return -1;
	fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	for (got = 0; got < n;) {
		ssize_t k = read(fd, (uint8_t *)buf + got, n - got);

		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0) {
			close(fd);
			return -1;
		}
		got += (size_t)k;
	}
	close(fd);
	return 0;
#endif
}

static void cm_hmac_key(const char *key, const void *const *part, const size_t *plen, int n,
			uint8_t out[RDFI_CM_TAG])
{
	uint8_t mac[32];

	rcm_hmac_sha256(key, strlen(key), part, plen, n, mac);
	memcpy(out, mac, RDFI_CM_TAG);
}

/* tag_c: the client holds the key (HELLO) */
static void cm_tag_c_key(const char *key, const uint8_t ns[RDFI_CM_NONCE], const uint8_t nc[RDFI_CM_NONCE],
			 uint8_t end_c, uint8_t end_s, uint8_t flags, uint8_t out[RDFI_CM_TAG])
{
	static const char label[] = "rdfi4 client proof";
	const uint8_t tail[3] = { end_c, end_s, flags };
	const void *part[4] = { label, ns, nc, tail };
	const size_t plen[4] = { sizeof(label) - 1, RDFI_CM_NONCE, RDFI_CM_NONCE, sizeof(tail) };

	cm_hmac_key(key, part, plen, 4, out);
}

static void cm_tag_c(const struct rdfi_domain *d, const uint8_t ns[RDFI_CM_NONCE], const uint8_t nc[RDFI_CM_NONCE],
		     uint8_t end_c, uint8_t end_s, uint8_t flags, uint8_t out[RDFI_CM_TAG])
{
	cm_tag_c_key(d->cable_key, ns, nc, end_c, end_s, flags, out);
}

/* tag_j: one cable entry in HELLO_MULTI */
static void cm_tag_multi(const char *key, const uint8_t ns[RDFI_CM_NONCE], const uint8_t nc[RDFI_CM_NONCE],
			 uint8_t end_c, uint8_t flags, uint8_t out[RDFI_CM_TAG])
{
	static const char label[] = "rdfi4 multi";
	const uint8_t tail[2] = { end_c, flags };
	const void *part[4] = { label, ns, nc, tail };
	const size_t plen[4] = { sizeof(label) - 1, RDFI_CM_NONCE, RDFI_CM_NONCE, sizeof(tail) };

	cm_hmac_key(key, part, plen, 4, out);
}

/* Sort matched cables in canonical key order K_0 < K_1 < ... < K_{k-1}. */
static void cm_sort_cables(struct rdfi_cable *cables, int k)
{
	for (int i = 1; i < k; i++) {
		struct rdfi_cable cur = cables[i];
		int j = i;

		while (j > 0 && strcmp(cables[j - 1].key, cur.key) > 0) {
			cables[j] = cables[j - 1];
			j--;
		}
		cables[j] = cur;
	}
}

/* Combined session key K_join from canonical key-sorted matched cables:
 *   k == 1: K_0
 *   k >= 2: lowercase hex SHA-256 of "rdfi4 join|" || K_0 || "|" || K_1 ... */
static void cm_derive_kjoin(const struct rdfi_cable *sorted, int k, char out[RDFI_KEY_MAX])
{
	if (k == 1) {
		snprintf(out, RDFI_KEY_MAX, "%s", sorted[0].key);
		return;
	}
	{
		static const char prefix[] = "rdfi4 join|";
		static const char bar = '|';
		struct rcm_sha256 sha;
		uint8_t digest[32];

		rcm_sha256_init(&sha);
		rcm_sha256_update(&sha, prefix, sizeof(prefix) - 1);
		for (int i = 0; i < k; i++) {
			if (i)
				rcm_sha256_update(&sha, &bar, 1);
			rcm_sha256_update(&sha, sorted[i].key, strlen(sorted[i].key));
		}
		rcm_sha256_final(&sha, digest);
		for (int i = 0; i < 32; i++)
			snprintf(out + 2 * i, RDFI_KEY_MAX - (size_t)(2 * i), "%02x", digest[i]);
	}
}

/* proof_s: the listener holds the key (SPROOF) */
static void cm_proof_s_key(const char *key, const uint8_t nc[RDFI_CM_NONCE], const uint8_t ns[RDFI_CM_NONCE],
			   uint8_t end_s, uint8_t end_c, uint8_t out[RDFI_CM_TAG])
{
	static const char label[] = "rdfi4 server";
	const uint8_t ends[2] = { end_s, end_c };
	const void *part[4] = { label, nc, ns, ends };
	const size_t plen[4] = { sizeof(label) - 1, RDFI_CM_NONCE, RDFI_CM_NONCE, sizeof(ends) };

	cm_hmac_key(key, part, plen, 4, out);
}

static void cm_proof_s(const struct rdfi_domain *d, const uint8_t nc[RDFI_CM_NONCE], const uint8_t ns[RDFI_CM_NONCE],
		       uint8_t end_s, uint8_t end_c, uint8_t out[RDFI_CM_TAG])
{
	cm_proof_s_key(d->cable_key, nc, ns, end_s, end_c, out);
}

/* proof_s: the listener holds K_join for the matched cable subset (SPROOF_MULTI) */
static void cm_proof_s_multi(const char *kjoin, const uint8_t nc[RDFI_CM_NONCE], const uint8_t ns[RDFI_CM_NONCE],
			     uint32_t match_mask, uint8_t out[RDFI_CM_TAG])
{
	static const char label[] = "rdfi4 server multi";
	const uint8_t mask_le[4] = {
		(uint8_t)(match_mask & 0xffu),
		(uint8_t)((match_mask >> 8) & 0xffu),
		(uint8_t)((match_mask >> 16) & 0xffu),
		(uint8_t)((match_mask >> 24) & 0xffu),
	};
	const void *part[4] = { label, nc, ns, mask_le };
	const size_t plen[4] = { sizeof(label) - 1, RDFI_CM_NONCE, RDFI_CM_NONCE, sizeof(mask_le) };

	cm_hmac_key(kjoin, part, plen, 4, out);
}

/* mac_c: the request is the proven client's, in this session (REQUEST) */
static void cm_mac_c_key(const char *key, const uint8_t ns[RDFI_CM_NONCE], const uint8_t nc[RDFI_CM_NONCE],
			 uint8_t end_c, const struct rdfi_cm_body *body, uint8_t out[RDFI_CM_TAG])
{
	static const char label[] = "rdfi4 request";
	const void *part[5] = { label, ns, nc, &end_c, body };
	const size_t plen[5] = { sizeof(label) - 1, RDFI_CM_NONCE, RDFI_CM_NONCE, 1, sizeof(*body) };

	cm_hmac_key(key, part, plen, 5, out);
}

/* mac_s: the reply is the proven listener's, in this session (REP) */
static void cm_mac_s_key(const char *key, const uint8_t nc[RDFI_CM_NONCE], const uint8_t ns[RDFI_CM_NONCE],
			 uint8_t end_s, const struct rdfi_cm_body *body, uint8_t out[RDFI_CM_TAG])
{
	static const char label[] = "rdfi4 reply";
	const void *part[5] = { label, nc, ns, &end_s, body };
	const size_t plen[5] = { sizeof(label) - 1, RDFI_CM_NONCE, RDFI_CM_NONCE, 1, sizeof(*body) };

	cm_hmac_key(key, part, plen, 5, out);
}

static bool cm_cable_set_equal(const struct rdfi_cable *a, int na, const struct rdfi_cable *b, int nb)
{
	if (na != nb)
		return false;
	for (int i = 0; i < na; i++)
		if (strcmp(a[i].devname, b[i].devname) != 0)
			return false;
	return true;
}

static int cm_domain_cables(struct rdfi_domain *d, struct rdfi_cable *out, int max, bool *locked_out)
{
	pthread_mutex_lock(&d->bound_lock);
	if (d->bound_locked) {
		int n = d->bound_ncables < max ? d->bound_ncables : max;

		for (int i = 0; i < n; i++)
			out[i] = d->bound_cables[i];
		pthread_mutex_unlock(&d->bound_lock);
		*locked_out = true;
		return n;
	}
	pthread_mutex_unlock(&d->bound_lock);
	*locked_out = false;
	if (!rdfi_auto_join_enabled())
		return 0;
	return rdfi_list_cables(out, max);
}

static int cm_record_single_bind(struct rdfi_domain *d)
{
	struct rdfi_cable self;

	memset(&self, 0, sizeof(self));
	snprintf(self.devname, sizeof(self.devname), "%s", d->devname);
	snprintf(self.key, sizeof(self.key), "%s", d->cable_key);
	self.end = d->cable_end;

	pthread_mutex_lock(&d->bound_lock);
	if (d->bound_locked) {
		bool same = cm_cable_set_equal(d->bound_cables, d->bound_ncables, &self, 1);

		pthread_mutex_unlock(&d->bound_lock);
		if (!same) {
			fprintf(stderr, "libfabric provider rdmany: set-up refused: context is already bound "
				"to a different cable set than %s\n", d->devname);
			return -FI_EBUSY;
		}
		return 0;
	}
	d->bound_cables[0] = self;
	d->bound_ncables = 1;
	d->bound_locked = true;
	pthread_mutex_unlock(&d->bound_lock);
	return 0;
}

static int cm_apply_join(struct rdfi_domain *d, const struct rdfi_cable *matched, int k)
{
	const char *ptrs[RDFI_JOIN_MAX];
	int ret = 0;

	if (k <= 0 || k > RDFI_JOIN_MAX)
		return -FI_EINVAL;

	pthread_mutex_lock(&d->bound_lock);
	if (d->bound_locked) {
		bool same = cm_cable_set_equal(d->bound_cables, d->bound_ncables, matched, k);

		pthread_mutex_unlock(&d->bound_lock);
		if (!same) {
			fprintf(stderr, "libfabric provider rdmany: set-up refused: context is already bound "
				"to a different cable set\n");
			return -FI_EBUSY;
		}
		return 0;
	}

	if (!(k == 1 && !strcmp(matched[0].devname, d->devname))) {
		for (int i = 0; i < k; i++)
			ptrs[i] = matched[i].devname;
		ret = rdfi_set_join_devs(d->ctx, ptrs, k);
		if (ret == -ENOSYS) {
			/* Simulated verbs front without rdmanydv_set_join_devs: only single-cable default is valid. */
			if (k >= 2) {
				pthread_mutex_unlock(&d->bound_lock);
				fprintf(stderr, "libfabric provider rdmany: set-up refused: verbs provider lacks "
					"rdmanydv_set_join_devs for %d-cable join\n", k);
				return -FI_ENOSYS;
			}
			ret = 0;
		} else if (ret) {
			/* EBUSY means the context already bound to d->devname before this join was attempted. */
			if (ret == EBUSY) {
				struct rdfi_cable self;

				memset(&self, 0, sizeof(self));
				snprintf(self.devname, sizeof(self.devname), "%s", d->devname);
				snprintf(self.key, sizeof(self.key), "%s", d->cable_key);
				self.end = d->cable_end;
				d->bound_cables[0] = self;
				d->bound_ncables = 1;
				d->bound_locked = true;
			}
			pthread_mutex_unlock(&d->bound_lock);
			fprintf(stderr, "libfabric provider rdmany: set-up refused: cannot bind cable set (%s)\n",
				strerror(ret > 0 ? ret : -ret));
			return ret == EBUSY ? -FI_EBUSY : -FI_EIO;
		}
	}

	for (int i = 0; i < k; i++)
		d->bound_cables[i] = matched[i];
	d->bound_ncables = k;
	d->bound_locked = true;
	pthread_mutex_unlock(&d->bound_lock);

	if (k >= 2) {
		char joined[256];
		size_t off = 0;

		joined[0] = '\0';
		for (int i = 0; i < k; i++) {
			int w = snprintf(joined + off, sizeof(joined) - off, "%s%s", i ? "+" : "", matched[i].devname);

			if (w > 0 && (size_t)w < sizeof(joined) - off)
				off += (size_t)w;
		}
		fprintf(stderr, "rdmany: auto-joined %s (%d cables)\n", joined, k);
	}
	return 0;
}

static void cm_hdr_set(struct rdfi_cm_hdr *h, uint16_t type)
{
	h->magic = RDFI_CM_MAGIC;
	h->version = RDFI_CM_VERSION;
	h->type = type;
}

static const char *cm_type_name(uint16_t type)
{
	return type == RDFI_CM_CHALLENGE ? "challenge" :
	       type == RDFI_CM_HELLO ? "hello" :
	       type == RDFI_CM_HELLO_MULTI ? "multi-cable hello" :
	       type == RDFI_CM_SPROOF ? "listener's proof" :
	       type == RDFI_CM_SPROOF_MULTI ? "multi-cable listener's proof" :
	       type == RDFI_CM_REQUEST ? "request" : "reply";
}

/* ---- sockets -------------------------------------------------------------- */

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static int sock_prepare(int fd)
{
	int one = 1, fl;

	(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));	/* macOS: no MSG_NOSIGNAL */
#endif
	fl = fcntl(fd, F_GETFL);
	if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
		return -errno;
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	return 0;
}

static void cm_fill_body(struct rdfi_ep *ep, struct rdfi_conn *c, struct rdfi_cm_body *m, int status)
{
	int i;

	memset(m, 0, sizeof(*m));
	m->status = status;
	m->qpn = c->qp ? c->qp->qp_num : 0;
	m->buf_size = rdfi_test_announce_buf() ? rdfi_test_announce_buf() : (uint32_t)ep->buf_size;
	m->rx_depth = (uint32_t)ep->rx_depth;
	m->ep_id = ep->ep_id;
	memcpy(m->gid, ep->domain->gid.raw, 16);
	m->name_family = RDFI_WIRE_AF_INET;
	m->name_port = ep->name.sin_port;
	m->name_addr = rdfi_test_announce_addr() ? rdfi_test_announce_addr() : ep->name.sin_addr.s_addr;
	memset(m->name_zero, 0, sizeof(m->name_zero));
	snprintf(m->dev, sizeof(m->dev), "%s", ep->domain->devname);
	m->ngids = (uint32_t)ep->domain->noffer;
	for (i = 0; i < ep->domain->noffer; i++)
		memcpy(m->gids[i], ep->domain->offer[i].raw, 16);
}

static int cm_send_bytes(int fd, const void *m, size_t len)
{
	size_t off = 0;
	struct pollfd p = { .fd = fd, .events = POLLOUT };

	/* at most 184 bytes on a fresh connection: one write in practice; bounded wait otherwise */
	while (off < len) {
		ssize_t n = send(fd, (const char *)m + off, len - off, MSG_NOSIGNAL);

		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (poll(&p, 1, 1000) <= 0)
				return -FI_ETIMEDOUT;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		return -FI_ECONNRESET;
	}
	return 0;
}

/* NULL when the 8 bytes of a message's header are this version's and of the type due, else why not: a peer of another
 * version, or not of this provider, is told from these alone (a version 1 or 2 message has another size). */
static const char *cm_hdr_problem(const struct rdfi_cm_hdr *h, uint16_t type, char *why, size_t size)
{
	if (h->magic != RDFI_CM_MAGIC)
		return snprintf(why, size, "not a set-up message of this provider"), why;
	if (h->version != RDFI_CM_VERSION)
		return snprintf(why, size, "set-up version %u; this end speaks %u", h->version, RDFI_CM_VERSION), why;
	if (h->type != type)
		return snprintf(why, size, "a message of type %u where a %s was due", h->type, cm_type_name(type)), why;
	return NULL;
}

/*
 * Every field of a request's or reply's body is checked before any is used (2026-12-01), and only under a proof that
 * checked (version 3): a peer's buf_size once became a segment size with no lower bound, so that a send's room
 * underflowed and its copy overran a send buffer (conn_push). The bounds hold what a build of this provider sends
 * (rdmany_init.c clamps its own buffer to [RDFI_MIN_BUF, RDFI_MAX_BUF]; a peer's is taken from RDFI_MIN_PEER_BUF), with
 * room for a later build. NULL when the body may be used, else why not, in why. A reply that refuses (a status) is read
 * for its status and its device name only.
 */
static const char *cm_body_problem(const struct rdfi_cm_body *m, bool reply, char *why, size_t size)
{
	if (!memchr(m->dev, 0, sizeof(m->dev)))
		return snprintf(why, size, "a device name without its end"), why;
	if (reply && m->status) {
		if (m->status < 0 || m->status > 4095)
			return snprintf(why, size, "a refusal with status %d", m->status), why;
		return NULL;
	}
	if (m->status)
		return snprintf(why, size, "a request with status %d", m->status), why;
	if (!m->qpn || m->qpn > 0xffffff)
		return snprintf(why, size, "queue pair number %u, not a 24-bit number above 0", m->qpn), why;
	if ((m->buf_size < RDFI_MIN_PEER_BUF && !rdfi_test_no_setup_check()) || m->buf_size > RDFI_MAX_BUF)
		return snprintf(why, size, "buffer size %u, outside [%u, %u]", m->buf_size, RDFI_MIN_PEER_BUF,
				RDFI_MAX_BUF), why;
	if (!m->rx_depth || m->rx_depth > RDFI_MAX_RX_DEPTH)
		return snprintf(why, size, "receive depth %u, outside [1, %u]", m->rx_depth, RDFI_MAX_RX_DEPTH), why;
	if (m->ngids > RDFI_CM_GIDS)
		return snprintf(why, size, "%u GIDs, more than a set-up message holds (%u)", m->ngids,
				RDFI_CM_GIDS), why;
	if (m->name_family != RDFI_WIRE_AF_INET || !m->name_port)
		return snprintf(why, size, "a name that is not an IPv4 address and port"), why;
	return NULL;
}

/* One line on standard error per cause, at most one a second for each, so that a host that floods the listener
 * cannot flood the log, nor hide one cause's line behind another's (Round 31, S5: one limiter for every refusal let a
 * flood of one cause hold back the lines of the others); the lines held back are counted in the cause's next. */
struct cm_rate {
	pthread_mutex_t	lock;
	uint64_t	last_ms;
	unsigned int	held;
};

enum cm_cause {
	CM_CAUSE_HEADER,	/* not this provider's, another version, another type */
	CM_CAUSE_HELLO,		/* a HELLO's end, flags or reserved bytes */
	CM_CAUSE_SAME_END,	/* a HELLO from this same end of the cable */
	CM_CAUSE_EXTRA,		/* more bytes than one message */
	CM_CAUSE_RANDOM,	/* no random source */
	CM_CAUSE_SEND,		/* the challenge or the listener's proof could not be sent */
	CM_CAUSE_PROOF,		/* tag_c does not hold the key */
	CM_CAUSE_REQUEST_MAC,	/* mac_c does not hold the key */
	CM_CAUSE_REQUEST,	/* a proven request's fields */
	CM_CAUSE_NAME,		/* a proven request's name, not where it comes from */
	CM_CAUSE_SLOT,		/* no connection slot */
	CM_CAUSE_CLOSED,	/* the peer closed in the middle of a message */
	CM_CAUSE_DEADLINE,	/* no whole REQUEST within RDFI_CM_PROOF_MS */
	CM_CAUSE_SOURCE_CAP,	/* a source at RDFI_CM_PRESESSIONS_PER_SOURCE */
	CM_CAUSE_EVICT,		/* the total at RDFI_CM_PRESESSIONS: one given up */
	CM_CAUSES
};

static void cm_rate_line(struct cm_rate *r, const char *what, const char *fmt, va_list ap)
{
	uint64_t now = rdfi_now_ms();
	char text[320];

	pthread_mutex_lock(&r->lock);
	if (r->last_ms && now - r->last_ms < 1000) {
		r->held++;
		pthread_mutex_unlock(&r->lock);
		return;
	}
	vsnprintf(text, sizeof(text), fmt, ap);
	if (r->held)
		fprintf(stderr, "libfabric provider rdmany: %s (and %u more %s in the second before)\n", text, r->held,
			what);
	else
		fprintf(stderr, "libfabric provider rdmany: %s\n", text);
	r->last_ms = now;
	r->held = 0;
	pthread_mutex_unlock(&r->lock);
}

static struct cm_rate cm_rates[CM_CAUSES];
static pthread_once_t cm_rates_once = PTHREAD_ONCE_INIT;

static void cm_rates_init(void)
{
	for (int i = 0; i < CM_CAUSES; i++)
		pthread_mutex_init(&cm_rates[i].lock, NULL);
}

/* FI_RDMANY_TEST_ONE_LIMITER=1 (a testing build): every cause on one limiter, as before (S5's must-fail). */
static void cm_line(enum cm_cause cause, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void cm_line(enum cm_cause cause, const char *fmt, ...)
{
	va_list ap;

	pthread_once(&cm_rates_once, cm_rates_init);
	va_start(ap, fmt);
	cm_rate_line(&cm_rates[rdfi_test_one_limiter() ? 0 : cause], "set-ups for this cause", fmt, ap);
	va_end(ap);
}

/* More bytes than one set-up message already waiting on the socket: an oversized or pipelined message (a peer of
 * this provider sends nothing after its message until the answer to it). */
static bool cm_more_waiting(int fd)
{
	char x;

	return recv(fd, &x, 1, MSG_PEEK | MSG_DONTWAIT) > 0;
}

/* ---- the GID that names the peer ------------------------------------------- */

static bool gid_is_own(const struct rdfi_domain *d, const uint8_t g[16])
{
	int i;

	for (i = 0; i < d->ngids; i++)
		if (!memcmp(d->gids[i].raw, g, 16))
			return true;
	return false;
}

/*
 * The destination of this end's queue pair toward the peer: the first GID the peer offered that is not one of this
 * device's own. The verbs provider takes a destination that is one of its device's own GIDs for the device itself (a
 * loopback, refused toward another process's queue pair), and two devices of one host can share a GID: on a real
 * cable GID 0 is the host's, the same on every device of the host, so that between two ports of one host (a cable
 * from a host to itself) the peer's GID 0 is this device's too, and its next GID, its cable position's, tells the
 * two devices apart. Between two hosts, and between devices whose first GIDs differ (the simulated cable's ends), this
 * is the peer's first GID, as before. Each end chooses for itself from what the other offered: the two need not
 * agree on an index. NULL when every GID offered is this device's own too: the caller then uses the peer's first.
 */
static const uint8_t *cm_peer_gid(const struct rdfi_domain *d, const struct rdfi_cm_body *m)
{
	static const uint8_t zero[16];
	uint32_t i, n = m->ngids < RDFI_CM_GIDS ? m->ngids : RDFI_CM_GIDS;

	for (i = 0; i < n; i++) {
		if (memcmp(m->gids[i], zero, sizeof(zero)) && !gid_is_own(d, m->gids[i])) {
			RDFI_INFO(FI_LOG_EP_CTRL, "%s: the peer's device %.*s is named by its GID offer "
				  "%u of %u\n", d->devname, RDFI_DEVNAME_MAX, m->dev, i + 1, n);
			return m->gids[i];
		}
	}
	return NULL;
}

/* What to do when every GID that could name the peer is this device's own too (cm_peer_gid found none): the verbs
 * provider then takes the peer for this device itself and refuses the queue pair. */
#define RDFI_SHARED_GID_ADVICE "two devices of this host share that GID: leave FI_RDMANY_GID_INDEX unset or " \
	"choose another with it, and designate an address on one device only"

/* A GID as ibv_devinfo prints it: eight groups of four hexadecimal digits. */
static void gid_text(const uint8_t g[16], char out[40])
{
	int i;

	for (i = 0; i < 8; i++)
		snprintf(out + 5 * i, 40 - 5 * i, "%02x%02x%s", g[2 * i], g[2 * i + 1], i < 7 ? ":" : "");
}

/* The device name a peer sent, printable. */
static void peer_dev(const char dev[RDFI_DEVNAME_MAX], char out[RDFI_DEVNAME_MAX])
{
	size_t i;

	for (i = 0; i + 1 < RDFI_DEVNAME_MAX && dev[i]; i++)
		out[i] = isprint((unsigned char)dev[i]) ? dev[i] : '?';
	out[i] = 0;
}

/* ---- session steps -------------------------------------------------------- */

static void session_add(struct rdfi_ep *ep, struct rdfi_conn *c, enum rdfi_cm_state st)
{
	c->cm_state = st;
	c->cm_have = 0;
	c->cm_deadline_ms = rdfi_now_ms() + RDFI_CM_TIMEOUT_MS;
	c->cm_in_thread = true;
	dlist_insert_tail(&c->cm_entry, &ep->cm_sessions);
}

/* Ends the thread's hold on a connection: its socket closes, its thread
 * reference goes. */
static void session_end(struct rdfi_conn *c)
{
	if (c->cm_in_thread) {
		dlist_remove_init(&c->cm_entry);
		c->cm_in_thread = false;
	}
	if (c->sock >= 0) {
		close(c->sock);
		c->sock = -1;
	}
	c->cm_state = RDFI_CM_IDLE;
	rdfi_conn_put(c);
}

/* The client's side: one line per failed set-up (always: libfabric logs nothing unless asked), and the socket closed
 * with nothing more sent. */
static void dial_fail(struct rdfi_ep *ep, struct rdfi_conn *c, int err, const char *why)
{
	char buf[INET_ADDRSTRLEN] = "?";

	inet_ntop(AF_INET, &c->peer_name.sin_addr, buf, sizeof(buf));
	fprintf(stderr, "libfabric provider rdmany: set-up toward %s:%u failed: %s (%s)\n", buf,
		ntohs(c->peer_name.sin_port), why, fi_strerror(err));
	rdfi_ep_cm_event(ep, RDFI_EV_FAILED, c, err);
	session_end(c);
}

static void dial_start(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	int fd, ret;

	ret = rdfi_conn_setup_qp(c);
	if (ret) {
		/* session_end drops the reference the request carried */
		c->cm_in_thread = false;
		rdfi_ep_cm_event(ep, RDFI_EV_FAILED, c, -ret);
		rdfi_conn_put(c);
		return;
	}
	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0 || sock_prepare(fd)) {
		if (fd >= 0)
			close(fd);
		c->cm_in_thread = false;
		rdfi_ep_cm_event(ep, RDFI_EV_FAILED, c, FI_EIO);
		rdfi_conn_put(c);
		return;
	}
	{
		/* from this endpoint's own address, which its request names (the peer checks the two agree:
		 * cm_peer_matches) */
		struct sockaddr_in src = { .sin_family = AF_INET, .sin_addr = ep->name.sin_addr };

		if (src.sin_addr.s_addr != htonl(INADDR_ANY) && !rdfi_test_no_src_bind() &&
		    bind(fd, (struct sockaddr *)&src, sizeof(src))) {
			int e = errno;

			close(fd);
			c->cm_in_thread = false;
			fprintf(stderr, "libfabric provider rdmany: set-up cannot dial from this endpoint's address: %s\n",
				strerror(e));
			rdfi_ep_cm_event(ep, RDFI_EV_FAILED, c, FI_EADDRNOTAVAIL);
			rdfi_conn_put(c);
			return;
		}
	}
	c->sock = fd;
	session_add(ep, c, RDFI_CM_DIALING);
	ret = connect(fd, (struct sockaddr *)&c->peer_name, sizeof(c->peer_name));
	if (ret && errno != EINPROGRESS) {
		dial_fail(ep, c, errno == ECONNREFUSED ? FI_ECONNREFUSED : FI_EHOSTUNREACH,
			  "connect");
		return;
	}
}

/* Connected: the listener speaks first, with its CHALLENGE; this end sends nothing until then. */
static void dial_connected(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	int err = 0;
	socklen_t len = sizeof(err);

	if (getsockopt(c->sock, SOL_SOCKET, SO_ERROR, &err, &len) || err) {
		dial_fail(ep, c, err == ECONNREFUSED ? FI_ECONNREFUSED : FI_EHOSTUNREACH,
			  strerror(err ? err : errno));
		return;
	}
	c->cm_state = RDFI_CM_WAIT_CHALLENGE;
	c->cm_have = 0;
}

/* A set-up message names its sender's endpoint (its listener's address and port). The address must be the one its
 * connection comes from (getpeername): a host on the network cannot then speak for another host's endpoint, which the
 * duplicate rule (conn_dedup: one identifier and one name) would otherwise take it for. This trusts the network's
 * addressing: a host that can take over another's address is not stopped by it. Only the address is compared; the port
 * is the sender's listener, not this connection's. Since version 3 it is checked under the cable proof, beside it. */
static void cm_body_to_sockaddr(const struct rdfi_cm_body *m, struct sockaddr_in *sa)
{
	memset(sa, 0, sizeof(*sa));
#ifdef __APPLE__
	sa->sin_len = sizeof(*sa);
#endif
	sa->sin_family = AF_INET;
	sa->sin_port = m->name_port;
	sa->sin_addr.s_addr = m->name_addr;
}

static bool cm_peer_matches(int fd, uint32_t name_addr, char *why, size_t len)
{
	struct sockaddr_in sa;
	struct in_addr ia = { .s_addr = name_addr };
	socklen_t sl = sizeof(sa);
	char a[INET_ADDRSTRLEN], b[INET_ADDRSTRLEN];

	if (rdfi_test_no_peer_check())
		return true;
	if (getpeername(fd, (struct sockaddr *)&sa, &sl) || sa.sin_family != AF_INET) {
		snprintf(why, len, "the address it comes from cannot be read (%s)", strerror(errno));
		return false;
	}
	if (sa.sin_addr.s_addr == name_addr)
		return true;
	inet_ntop(AF_INET, &ia, a, sizeof(a));
	inet_ntop(AF_INET, &sa.sin_addr, b, sizeof(b));
	snprintf(why, len, "it names %s but comes from %s", a, b);
	return false;
}

/* The REQUEST: this end's request under mac_c. Sent once the listener has proved the key (got_sproof), or, in a testing
 * build with FI_RDMANY_TEST_EARLY_REQUEST=1, with the HELLO (the must-fail of "no request field before the listener's
 * proof"). */
static int send_request(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	struct rdfi_cm_signed r;

	memset(&r, 0, sizeof(r));
	cm_hdr_set(&r.hdr, RDFI_CM_REQUEST);
	cm_fill_body(ep, c, &r.body, 0);
	cm_mac_c_key(c->session_key, c->nonce_s, c->nonce_c, c->end_self, &r.body, r.mac);
	c->request_sent = true;
	return cm_send_bytes(c->sock, &r, sizeof(r));
}

/* The CHALLENGE: its fields checked; then HELLO (single-cable) or HELLO_MULTI (auto-join with >= 2 local cables).
 * No field of this end's request goes with it. */
static void got_challenge(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	const struct rdfi_cm_challenge *ch = &c->cm_in.ch;
	static const uint8_t zero[sizeof(((struct rdfi_cm_challenge *)0)->reserved)];
	struct rdfi_domain *d = ep->domain;
	int nc = 0;
	bool use_multi = false, locked = false;
	char why[96];

	if (!rdfi_test_early_request()) {
		nc = cm_domain_cables(d, c->multi_cables, RDFI_MAX_CABLES, &locked);
		/* Use HELLO_MULTI whenever auto-join is enabled and >= 1 real position-keyed cable is listed
		 * (including count=1, so a 1-cable client dialing a multi-cable listener works regardless of
		 * end assignment on the listener's primary domain cable). Simulated/pinned single-cable setups
		 * return nc == 0 (when unlocked) and keep legacy HELLO. */
		use_multi = locked ? (nc >= 2 || (nc == 1 && rdfi_auto_join_enabled())) : (nc >= 1);
	}
	if ((ch->end_s != 1 && ch->end_s != 2 && snprintf(why, sizeof(why), "a challenge from end %u", ch->end_s)) ||
	    (!use_multi && ch->end_s == d->cable_end &&
	     snprintf(why, sizeof(why), "the listener is on this same end of the cable (end %u)", ch->end_s)) ||
	    (memcmp(ch->reserved, zero, sizeof(zero)) && snprintf(why, sizeof(why), "a challenge with reserved bytes set")) ||
	    (cm_more_waiting(c->sock) && snprintf(why, sizeof(why), "more bytes than one challenge"))) {
		char cwhy[sizeof(why) + 32];

		snprintf(cwhy, sizeof(cwhy), "malformed challenge: %s", why);
		dial_fail(ep, c, FI_EPROTO, cwhy);
		return;
	}
	if (cm_random(c->nonce_c, RDFI_CM_NONCE)) {
		dial_fail(ep, c, FI_EIO, "no random source for the hello's nonce (getrandom, /dev/urandom)");
		return;
	}
	memcpy(c->nonce_s, ch->nonce_s, RDFI_CM_NONCE);
	if (use_multi) {
		struct rdfi_cm_hello_multi hm;

		c->multi = true;
		c->multi_ncables = nc;
		c->end_peer = ch->end_s;
		c->end_self = d->cable_end;
		memset(&hm, 0, sizeof(hm));
		cm_hdr_set(&hm.hdr, RDFI_CM_HELLO_MULTI);
		memcpy(hm.nonce_c, c->nonce_c, RDFI_CM_NONCE);
		hm.flags = 0;
		hm.count = (uint8_t)nc;
		for (int j = 0; j < nc; j++) {
			hm.entries[j].end_c = c->multi_cables[j].end;
			cm_tag_multi(c->multi_cables[j].key, c->nonce_s, c->nonce_c,
				     hm.entries[j].end_c, hm.flags, hm.entries[j].tag);
		}
		if (cm_send_bytes(c->sock, &hm, sizeof(hm))) {
			dial_fail(ep, c, FI_ECONNRESET, "sending the multi-cable hello");
			return;
		}
	} else {
		struct rdfi_cm_hello h;

		c->multi = false;
		c->multi_ncables = 0;
		c->end_peer = ch->end_s;
		c->end_self = d->cable_end;
		snprintf(c->session_key, sizeof(c->session_key), "%s", d->cable_key);
		memset(&h, 0, sizeof(h));
		cm_hdr_set(&h.hdr, RDFI_CM_HELLO);
		memcpy(h.nonce_c, c->nonce_c, RDFI_CM_NONCE);
		h.end_c = d->cable_end;
		h.flags = 0;		/* none in this version; tag_c covers them */
		cm_tag_c(d, c->nonce_s, c->nonce_c, h.end_c, c->end_peer, h.flags, h.tag_c);
		if (cm_send_bytes(c->sock, &h, sizeof(h)) || (rdfi_test_early_request() && send_request(ep, c))) {
			dial_fail(ep, c, FI_ECONNRESET, "sending the hello");
			return;
		}
	}
	c->cm_state = RDFI_CM_WAIT_SPROOF;
	c->cm_have = 0;
}

/* The listener's proof: proof_s is checked (in constant time) before anything of this end's request leaves; then the
 * REQUEST. */
static void got_sproof(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	struct rdfi_domain *d = ep->domain;
	uint8_t want[RDFI_CM_TAG];

	cm_proof_s(d, c->nonce_c, c->nonce_s, c->end_peer, d->cable_end, want);
	if (!rcm_equal(want, c->cm_in.sp.proof_s, RDFI_CM_TAG) && !rdfi_test_no_server_proof()) {
		dial_fail(ep, c, FI_ECONNREFUSED, "the listener did not prove this cable's key (a host off this cable, "
			  "or the far end of another cable)");
		return;
	}
	if (cm_more_waiting(c->sock)) {
		dial_fail(ep, c, FI_EPROTO, "malformed listener's proof: more bytes than one");
		return;
	}
	if (cm_record_single_bind(d)) {
		dial_fail(ep, c, FI_EBUSY, "domain context is already bound to a different cable set");
		return;
	}
	if (rdfi_test_proof_delay_ms()) {	/* a testing build's thread held here (S8's row) */
		struct timespec nap = { rdfi_test_proof_delay_ms() / 1000, (long)(rdfi_test_proof_delay_ms() % 1000) * 1000000 };

		nanosleep(&nap, NULL);
	}
	if (!c->request_sent && send_request(ep, c)) {
		dial_fail(ep, c, FI_ECONNRESET, "sending the request");
		return;
	}
	c->cm_state = RDFI_CM_WAIT_REP;
	c->cm_have = 0;
}

/* SPROOF_MULTI: verify match_mask and proof_s under K_join, apply auto-join in canonical key order, then REQUEST. */
static void got_sproof_multi(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	const struct rdfi_cm_sproof_multi *spm = &c->cm_in.spm;
	struct rdfi_cable matched[RDFI_MAX_CABLES];
	uint32_t valid_bits;
	uint8_t want[RDFI_CM_TAG];
	int k = 0;

	if (spm->reserved) {
		dial_fail(ep, c, FI_EPROTO, "malformed multi-cable proof: reserved bytes set");
		return;
	}
	valid_bits = c->multi_ncables >= 32 ? ~0u : ((1u << (unsigned int)c->multi_ncables) - 1u);
	if (!spm->match_mask || (spm->match_mask & ~valid_bits)) {
		dial_fail(ep, c, FI_EPROTO, "malformed multi-cable proof: invalid match mask");
		return;
	}
	for (int j = 0; j < c->multi_ncables; j++)
		if (spm->match_mask & (1u << (unsigned int)j))
			matched[k++] = c->multi_cables[j];
	if (k > RDFI_JOIN_MAX) {
		dial_fail(ep, c, FI_EPROTO, "malformed multi-cable proof: more matched cables than join limit");
		return;
	}
	cm_sort_cables(matched, k);
	cm_derive_kjoin(matched, k, c->session_key);
	cm_proof_s_multi(c->session_key, c->nonce_c, c->nonce_s, spm->match_mask, want);
	if (!rcm_equal(want, spm->proof_s, RDFI_CM_TAG) && !rdfi_test_no_server_proof()) {
		dial_fail(ep, c, FI_ECONNREFUSED, "the listener did not prove the matched cable keys");
		return;
	}
	if (cm_more_waiting(c->sock)) {
		dial_fail(ep, c, FI_EPROTO, "malformed multi-cable proof: more bytes than one");
		return;
	}
	c->end_self = matched[0].end;
	c->end_peer = (uint8_t)(3 - matched[0].end);
	c->matched_n = k;
	for (int i = 0; i < k; i++)
		c->matched_cables[i] = matched[i];
	{
		int jret = cm_apply_join(ep->domain, c->matched_cables, k);

		if (jret) {
			dial_fail(ep, c, -jret, "domain context is already bound to a different cable set");
			return;
		}
	}
	if (rdfi_test_proof_delay_ms()) {
		struct timespec nap = { rdfi_test_proof_delay_ms() / 1000, (long)(rdfi_test_proof_delay_ms() % 1000) * 1000000 };

		nanosleep(&nap, NULL);
	}
	if (!c->request_sent && send_request(ep, c)) {
		dial_fail(ep, c, FI_ECONNRESET, "sending the request");
		return;
	}
	c->cm_state = RDFI_CM_WAIT_REP;
	c->cm_have = 0;
}

/* The REP: mac_s is checked (in constant time) before any field of the reply is used. */
static void got_reply(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	const struct rdfi_cm_body *m = &c->cm_in.sg.body;
	uint8_t want[RDFI_CM_TAG];
	const uint8_t *dgid;
	char why[384], name[RDFI_DEVNAME_MAX], g[40];
	int ret;

	cm_mac_s_key(c->session_key, c->nonce_c, c->nonce_s, c->end_peer, m, want);
	if (!rcm_equal(want, c->cm_in.sg.mac, RDFI_CM_TAG) && !rdfi_test_no_reply_mac()) {
		dial_fail(ep, c, FI_EPROTO, "reply refused: its MAC does not hold this cable's key");
		return;
	}
	/* round 23's guard of a reply's buffer size, among the body's checks */
	if (cm_body_problem(m, true, why, sizeof(why)) ||
	    (cm_more_waiting(c->sock) && snprintf(why, sizeof(why), "more bytes than one set-up reply"))) {
		char reply_why[sizeof(why) + 32];

		snprintf(reply_why, sizeof(reply_why), "malformed reply: %s", why);
		dial_fail(ep, c, FI_EPROTO, reply_why);
		return;
	}
	if (!m->status && !cm_peer_matches(c->sock, m->name_addr, why, sizeof(why))) {
		char reply_why[sizeof(why) + 32];

		snprintf(reply_why, sizeof(reply_why), "reply refused: %s", why);
		dial_fail(ep, c, FI_EPROTO, reply_why);
		return;
	}
	peer_dev(m->dev, name);
	if (m->status == EADDRNOTAVAIL) {
		gid_text(ep->domain->offer[0].raw, g);
		snprintf(why, sizeof(why), "refused by the peer: its device %s has every GID this device offered, "
			 "%s first: " RDFI_SHARED_GID_ADVICE, name, g);
		dial_fail(ep, c, FI_ECONNREFUSED, why);
		return;
	}
	if (m->status) {
		dial_fail(ep, c, m->status == ENOSPC ? FI_EHOSTUNREACH : FI_ECONNREFUSED,
			  m->status == ENOSPC ? "the peer's device refused one more queue pair" :
			  m->status == EADDRINUSE ? "the peer is on this host's same device" :
			  "refused by the peer");
		return;
	}
	cm_body_to_sockaddr(m, &c->peer_name);
	c->peer_id = m->ep_id;
	c->seg_size = MIN((size_t)m->buf_size, ep->buf_size);
	dgid = cm_peer_gid(ep->domain, m);
	ret = rdfi_conn_connect_qp(c, m->qpn, dgid ? dgid : m->gid);
	if (ret && !dgid && ret != -FI_ENOSPC) {
		gid_text(m->gid, g);
		snprintf(why, sizeof(why), "the peer's device %s offered only GIDs that this device has too, %s "
			 "first: " RDFI_SHARED_GID_ADVICE, name, g);
		dial_fail(ep, c, -ret, why);
		return;
	}
	if (ret) {
		dial_fail(ep, c, ret == -FI_ENOSPC ? FI_EHOSTUNREACH : -ret,
			  ret == -FI_ENOSPC ? "this device refused one more queue pair toward the peer "
			  "(seven per peer until the scale work lands)" : "queue pair to RTR/RTS");
		return;
	}
	c->cm_state = RDFI_CM_ESTABLISHED;
	rdfi_ep_cm_event(ep, RDFI_EV_UP, c, 0);
}

/* ---- the listener's side: pre-sessions until the request ------------------------------------------------------------
 *
 * An incoming set-up holds only this record, about 260 bytes, until its REQUEST checks: no connection slot, no queue
 * pair, nothing of the endpoint. WAIT_HELLO: the CHALLENGE went at accept, the client has proved nothing; WAIT_REQUEST:
 * its HELLO proved the key, the SPROOF went. Only the set-up thread touches them. */
enum rdfi_pre_state { RDFI_PRE_WAIT_HELLO, RDFI_PRE_WAIT_REQUEST };

struct rdfi_pre {
	struct dlist_entry	entry;		/* ep->cm_pres, oldest first */
	int			sock;
	enum rdfi_pre_state	state;
	struct in_addr		src;		/* where it comes from: the per-source cap's key */
	uint8_t			end_c;
	uint8_t			end_s;
	uint8_t			nonce_c[RDFI_CM_NONCE];
	uint8_t			nonce_s[RDFI_CM_NONCE];
	char			session_key[RDFI_KEY_MAX];
	struct rdfi_cable	matched_cables[RDFI_JOIN_MAX];
	int			matched_n;
	uint64_t		born_ms;	/* accepted at; a whole REQUEST is due by born_ms + RDFI_CM_PROOF_MS */
	size_t			have;
	union {
		struct rdfi_cm_hdr		hdr;
		struct rdfi_cm_hello		hello;
		struct rdfi_cm_hello_multi	hello_m;
		struct rdfi_cm_signed		request;
		uint8_t				raw[sizeof(struct rdfi_cm_hello_multi)];
	} in;
};

static size_t pre_need(const struct rdfi_pre *p)
{
	if (p->state == RDFI_PRE_WAIT_REQUEST)
		return sizeof(struct rdfi_cm_signed);
	if (p->have >= sizeof(struct rdfi_cm_hdr) && p->in.hdr.type == RDFI_CM_HELLO_MULTI)
		return sizeof(struct rdfi_cm_hello_multi);
	return sizeof(struct rdfi_cm_hello);
}

static const char *pre_state_name(const struct rdfi_pre *p)
{
	return p->state == RDFI_PRE_WAIT_HELLO ? "WAIT_HELLO" : "WAIT_REQUEST";
}

static void pre_drop(struct rdfi_ep *ep, struct rdfi_pre *p)
{
	if (p->sock >= 0)
		close(p->sock);
	dlist_remove(&p->entry);
	ep->cm_npres--;
	free(p);
}

/* Every refusal before the request: one local line, rate-limited per cause, the socket closed, no reply. */
static void pre_refuse(struct rdfi_ep *ep, struct rdfi_pre *p, enum cm_cause cause, const char *fmt, ...)
	__attribute__((format(printf, 4, 5)));
static void pre_refuse(struct rdfi_ep *ep, struct rdfi_pre *p, enum cm_cause cause, const char *fmt, ...)
{
	char why[224], a[INET_ADDRSTRLEN] = "?";
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(why, sizeof(why), fmt, ap);
	va_end(ap);
	inet_ntop(AF_INET, &p->src, a, sizeof(a));
	cm_line(cause, "incoming set-up refused: %s (from %s)", why, a);
	pre_drop(ep, p);
}

/* Unproven set-ups from one address, of every state (all: the per-source cap) or still waiting for their HELLO. (The
 * listener takes IPv4 only; an IPv6 one would count by its /64.) */
static unsigned int pre_count(struct rdfi_ep *ep, struct in_addr src, bool all)
{
	struct dlist_entry *i;
	unsigned int n = 0;

	dlist_foreach(&ep->cm_pres, i) {
		struct rdfi_pre *p = container_of(i, struct rdfi_pre, entry);

		n += p->src.s_addr == src.s_addr && (all || p->state == RDFI_PRE_WAIT_HELLO);
	}
	return n;
}

/*
 * The total is reached: one set-up is given up for the new one (fair share, round 29). A set-up whose HELLO proved the
 * key (WAIT_REQUEST) is a holder of the key's, so the set-ups still waiting for their HELLO go first: one of the source
 * that holds the most of those, counted over WAIT_HELLO set-ups only (Round 31b: counted over every state, a peer host
 * with proven set-ups in flight would be the heaviest source and lose its unproven one), the oldest first. A WAIT_REQUEST
 * set-up is given up only when no WAIT_HELLO one is held, the oldest first. A real client is unproven for one round
 * trip, from its accept to its HELLO: a flood from 63 or more addresses can give it up then, and from its HELLO on no
 * host without the key can (Round 31, M1, as narrowed by version 4). Testing builds only: FI_RDMANY_TEST_EVICT_OLDEST=1
 * gives up the oldest overall (M3's must-fail); FI_RDMANY_TEST_EVICT_NO_STATE=1 the oldest of the source that holds the
 * most set-ups of every state, whatever its state, as version 3 did (M1's must-fail).
 */
static void pre_evict(struct rdfi_ep *ep)
{
	bool no_state = rdfi_test_evict_no_state();
	struct rdfi_pre *victim = NULL;
	struct dlist_entry *i;
	char a[INET_ADDRSTRLEN] = "?";
	unsigned int most = 0;

	dlist_foreach(&ep->cm_pres, i) {
		struct rdfi_pre *p = container_of(i, struct rdfi_pre, entry);
		unsigned int n;

		if (!no_state && p->state != RDFI_PRE_WAIT_HELLO)
			continue;
		n = pre_count(ep, p->src, no_state);
		if (n > most)
			most = n;
	}
	dlist_foreach(&ep->cm_pres, i) {	/* oldest first */
		struct rdfi_pre *p = container_of(i, struct rdfi_pre, entry);

		if (rdfi_test_evict_oldest() || !most) {
			victim = p;
			break;
		}
		if ((no_state || p->state == RDFI_PRE_WAIT_HELLO) && pre_count(ep, p->src, no_state) == most) {
			victim = p;
			break;
		}
	}
	if (!victim)
		return;
	inet_ntop(AF_INET, &victim->src, a, sizeof(a));
	cm_line(CM_CAUSE_EVICT, "incoming set-up given up: %u unproven set-ups held, the most there may be; one of %s's %u "
		"(%s), %s, makes room for a new one", ep->cm_npres, a, pre_count(ep, victim->src, true),
		most ? "of the source that holds the most still waiting for their hello" : "every one held has proved the key",
		victim->state == RDFI_PRE_WAIT_HELLO ? "still waiting for its hello" : "its request awaited");
	pre_drop(ep, victim);
}

/* One connection from the listener's queue, and its CHALLENGE: false when none was there. */
static bool accept_one(struct rdfi_ep *ep)
{
	struct sockaddr_in sa;
	socklen_t sl = sizeof(sa);
	struct rdfi_cm_challenge ch;
	struct rdfi_pre *p;
	int fd;

	fd = accept(ep->listen_fd, (struct sockaddr *)&sa, &sl);
	if (fd < 0)
		return errno == EINTR || errno == ECONNABORTED;
	if (sock_prepare(fd) || sa.sin_family != AF_INET) {
		close(fd);
		return true;
	}
	if (!rdfi_test_no_presession_cap()) {
		unsigned int from = pre_count(ep, sa.sin_addr, true);

		if (from >= RDFI_CM_PRESESSIONS_PER_SOURCE) {
			char a[INET_ADDRSTRLEN] = "?";

			inet_ntop(AF_INET, &sa.sin_addr, a, sizeof(a));
			cm_line(CM_CAUSE_SOURCE_CAP, "incoming set-up refused: %s holds %u unproven set-ups already, the most one source "
				    "may", a, from);
			close(fd);
			return true;
		}
		if (ep->cm_npres >= RDFI_CM_PRESESSIONS)
			pre_evict(ep);
	}
	p = calloc(1, sizeof(*p));
	if (!p) {
		close(fd);
		return true;
	}
	p->sock = fd;
	p->src = sa.sin_addr;
	p->state = RDFI_PRE_WAIT_HELLO;
	p->born_ms = rdfi_now_ms();
	dlist_insert_tail(&p->entry, &ep->cm_pres);
	ep->cm_npres++;
	/* the CHALLENGE: a nonce and this end, nothing computed under the key */
	if (cm_random(p->nonce_s, RDFI_CM_NONCE)) {
		pre_refuse(ep, p, CM_CAUSE_RANDOM, "no random source for the challenge's nonce (getrandom, /dev/urandom)");
		return true;
	}
	memset(&ch, 0, sizeof(ch));
	cm_hdr_set(&ch.hdr, RDFI_CM_CHALLENGE);
	memcpy(ch.nonce_s, p->nonce_s, RDFI_CM_NONCE);
	ch.end_s = ep->domain->cable_end;
	if (cm_send_bytes(p->sock, &ch, sizeof(ch)))
		pre_refuse(ep, p, CM_CAUSE_SEND, "the challenge could not be sent");
	return true;
}

/* The listener's queue drained, up to its backlog, in each pass (Round 31, S3): with one accept a pass, a host that
 * connects faster than the passes come kept the queue full, and a real client's SYN was dropped and sent again a
 * second later, and again. Each socket is refused or kept as accept_one says; the caps hold whatever comes. */
static void accept_queue(struct rdfi_ep *ep)
{
	for (unsigned int i = 0; i < RDFI_LISTEN_BACKLOG; i++)
		if (!accept_one(ep) || rdfi_test_accept_one())
			return;
}

/*
 * A whole HELLO: refused before its tag is computed when its end, flags or reserved bytes are not this version's, when
 * it comes from this same end of the cable, or when more bytes follow it (a real client sends nothing more before the
 * listener's proof, so a second HELLO pipelined behind the first is refused here); then the whole tag_c, compared in
 * constant time. A HELLO whose tag fails closes the connection: one guess of the key per TCP connection (a testing
 * build's FI_RDMANY_TEST_SECOND_GUESS=1 keeps the socket for another HELLO, the must-fail). Then the SPROOF. False when
 * the pre-session is gone.
 */
static bool pre_got_hello(struct rdfi_ep *ep, struct rdfi_pre *p)
{
	static const uint8_t zero[sizeof(((struct rdfi_cm_hello *)0)->reserved)];
	const struct rdfi_cm_hello *h = &p->in.hello;
	struct rdfi_domain *d = ep->domain;
	struct rdfi_cm_sproof sp;
	uint8_t want[RDFI_CM_TAG];

	if (h->flags || memcmp(h->reserved, zero, sizeof(zero))) {
		pre_refuse(ep, p, CM_CAUSE_HELLO, "a hello with flags 0x%02x or reserved bytes set (version 4 has none)", h->flags);
		return false;
	}
	if (h->end_c != 1 && h->end_c != 2) {
		pre_refuse(ep, p, CM_CAUSE_HELLO, "a hello from end %u of a cable, not 1 or 2", h->end_c);
		return false;
	}
	if (h->end_c == d->cable_end) {
		pre_refuse(ep, p, CM_CAUSE_SAME_END, "the peer is on this same end of the cable (end %u), not its far end", h->end_c);
		return false;
	}
	if (cm_more_waiting(p->sock)) {
		pre_refuse(ep, p, CM_CAUSE_EXTRA, "more bytes than one hello (one guess of the key per connection)");
		return false;
	}
	cm_tag_c(d, p->nonce_s, h->nonce_c, h->end_c, d->cable_end, h->flags, want);
	if (!rcm_equal(want, h->tag_c, RDFI_CM_TAG) && !rdfi_test_no_proof()) {
		struct rdfi_cable local[RDFI_MAX_CABLES];
		bool alt_ok = false, locked = false;
		int nlocal = cm_domain_cables(d, local, RDFI_MAX_CABLES, &locked);

		/* If already bound to a multi-cable trunk, a legacy 1-cable HELLO cannot match it. */
		if (!locked || nlocal == 1) {
			for (int l = 0; l < nlocal; l++) {
				if (local[l].end == h->end_c)
					continue;
				cm_tag_c_key(local[l].key, p->nonce_s, h->nonce_c, h->end_c,
					     d->cable_end, h->flags, want);
				if (rcm_equal(want, h->tag_c, RDFI_CM_TAG)) {
					p->end_c = h->end_c;
					p->end_s = d->cable_end;
					snprintf(p->session_key, sizeof(p->session_key), "%s", local[l].key);
					p->matched_cables[0] = local[l];
					p->matched_n = 1;
					alt_ok = true;
					break;
				}
			}
		}
		if (!alt_ok) {
			if (rdfi_test_second_guess()) {	/* the must-fail: another HELLO on this connection */
				p->have = 0;
				return true;
			}
			pre_refuse(ep, p, CM_CAUSE_PROOF, "its hello does not hold this cable's key");
			return false;
		}
	} else {
		pthread_mutex_lock(&d->bound_lock);
		bool mismatch = d->bound_locked &&
				(d->bound_ncables != 1 || strcmp(d->bound_cables[0].devname, d->devname) != 0);
		pthread_mutex_unlock(&d->bound_lock);
		if (mismatch) {
			pre_refuse(ep, p, CM_CAUSE_PROOF, "context is already bound to a different cable set");
			return false;
		}
		p->end_c = h->end_c;
		p->end_s = d->cable_end;
		snprintf(p->session_key, sizeof(p->session_key), "%s", d->cable_key);
		p->matched_n = 0;
	}
	memcpy(p->nonce_c, h->nonce_c, RDFI_CM_NONCE);
	memset(&sp, 0, sizeof(sp));
	cm_hdr_set(&sp.hdr, RDFI_CM_SPROOF);
	cm_proof_s_key(p->session_key, p->nonce_c, p->nonce_s, p->end_s, p->end_c, sp.proof_s);
	if (cm_send_bytes(p->sock, &sp, sizeof(sp))) {
		pre_refuse(ep, p, CM_CAUSE_SEND, "the listener's proof could not be sent");
		return false;
	}
	p->state = RDFI_PRE_WAIT_REQUEST;
	p->have = 0;
	return true;
}

/*
 * A whole HELLO_MULTI: intersect client cable tags against this host's local cables (requiring opposite ends and
 * constant-time tag match). If 0 match, close silently with 0 bytes returned (no offline oracle). If >= 1 match,
 * sort by canonical cable key, derive K_join, send SPROOF_MULTI, and proceed to WAIT_REQUEST.
 */
static bool pre_got_hello_multi(struct rdfi_ep *ep, struct rdfi_pre *p)
{
	static const uint8_t zero_res[sizeof(((struct rdfi_cm_hello_multi *)0)->reserved)];
	static const uint8_t zero_eres[sizeof(((struct rdfi_cm_cable_tag *)0)->reserved)];
	static const struct rdfi_cm_cable_tag zero_entry;
	const struct rdfi_cm_hello_multi *hm = &p->in.hello_m;
	struct rdfi_domain *d = ep->domain;
	struct rdfi_cable local[RDFI_MAX_CABLES], matched[RDFI_MAX_CABLES];
	int matched_idx[RDFI_MAX_CABLES];
	bool local_used[RDFI_MAX_CABLES] = { false };
	bool locked = false;
	struct rdfi_cm_sproof_multi spm;
	uint32_t match_mask = 0;
	int nlocal = 0, k = 0;

	if (hm->flags || memcmp(hm->reserved, zero_res, sizeof(zero_res))) {
		pre_refuse(ep, p, CM_CAUSE_HELLO, "a multi-cable hello with flags 0x%02x or reserved bytes set",
			   hm->flags);
		return false;
	}
	if (!hm->count || hm->count > RDFI_MAX_CABLES) {
		pre_refuse(ep, p, CM_CAUSE_HELLO, "a multi-cable hello with invalid cable count %u", hm->count);
		return false;
	}
	for (int j = 0; j < (int)hm->count; j++) {
		if ((hm->entries[j].end_c != 1 && hm->entries[j].end_c != 2) ||
		    memcmp(hm->entries[j].reserved, zero_eres, sizeof(zero_eres))) {
			pre_refuse(ep, p, CM_CAUSE_HELLO, "a multi-cable hello with malformed entry %d", j);
			return false;
		}
	}
	for (int j = (int)hm->count; j < RDFI_MAX_CABLES; j++) {
		if (memcmp(&hm->entries[j], &zero_entry, sizeof(zero_entry))) {
			pre_refuse(ep, p, CM_CAUSE_HELLO, "a multi-cable hello with non-zero trailing entry %d", j);
			return false;
		}
	}
	if (cm_more_waiting(p->sock)) {
		pre_refuse(ep, p, CM_CAUSE_EXTRA, "more bytes than one multi-cable hello (one guess per connection)");
		return false;
	}
	nlocal = cm_domain_cables(d, local, RDFI_MAX_CABLES, &locked);
	if (!locked && nlocal < 2) {
		snprintf(local[0].devname, sizeof(local[0].devname), "%s", d->devname);
		snprintf(local[0].key, sizeof(local[0].key), "%s", d->cable_key);
		local[0].end = d->cable_end;
		nlocal = 1;
	}
	for (int j = 0; j < (int)hm->count; j++) {
		for (int l = 0; l < nlocal; l++) {
			uint8_t want[RDFI_CM_TAG];

			if (hm->entries[j].end_c == local[l].end)
				continue;
			cm_tag_multi(local[l].key, p->nonce_s, hm->nonce_c, hm->entries[j].end_c, hm->flags, want);
			if (rcm_equal(want, hm->entries[j].tag, RDFI_CM_TAG)) {
				if (local_used[l]) {
					pre_refuse(ep, p, CM_CAUSE_HELLO, "duplicate cable entry in multi-cable hello");
					return false;
				}
				local_used[l] = true;
				matched[k] = local[l];
				matched_idx[k] = j;
				k++;
				break;
			}
		}
	}
	if (k == 0 || (locked && k != nlocal)) {
		pre_refuse(ep, p, CM_CAUSE_PROOF, locked ?
			   "its multi-cable hello does not match this context's bound cable set" :
			   "its multi-cable hello matches none of this host's cables");
		return false;
	}
	/* Sort matched cables + their client indices in canonical key order, then cap to RDFI_JOIN_MAX so
	 * match_mask, K_join, and rdmanydv_set_join_devs always cover the exact same cable set. */
	for (int i = 1; i < k; i++) {
		struct rdfi_cable tc = matched[i];
		int ti = matched_idx[i], j = i - 1;

		while (j >= 0 && strcmp(matched[j].key, tc.key) > 0) {
			matched[j + 1] = matched[j];
			matched_idx[j + 1] = matched_idx[j];
			j--;
		}
		matched[j + 1] = tc;
		matched_idx[j + 1] = ti;
	}
	if (k > RDFI_JOIN_MAX)
		k = RDFI_JOIN_MAX;
	for (int i = 0; i < k; i++)
		match_mask |= 1u << (unsigned int)matched_idx[i];
	cm_derive_kjoin(matched, k, p->session_key);
	p->end_s = matched[0].end;
	p->end_c = (uint8_t)(3 - matched[0].end);
	memcpy(p->nonce_c, hm->nonce_c, RDFI_CM_NONCE);
	p->matched_n = k;
	for (int i = 0; i < k; i++)
		p->matched_cables[i] = matched[i];
	memset(&spm, 0, sizeof(spm));
	cm_hdr_set(&spm.hdr, RDFI_CM_SPROOF_MULTI);
	spm.match_mask = match_mask;
	cm_proof_s_multi(p->session_key, p->nonce_c, p->nonce_s, match_mask, spm.proof_s);
	if (cm_send_bytes(p->sock, &spm, sizeof(spm))) {
		pre_refuse(ep, p, CM_CAUSE_SEND, "the listener's multi-cable proof could not be sent");
		return false;
	}
	p->state = RDFI_PRE_WAIT_REQUEST;
	p->have = 0;
	return true;
}

static void got_request(struct rdfi_ep *ep, struct rdfi_conn *c);

/* A whole REQUEST from a client that proved the key: the whole mac_c is computed and compared (rcm_equal) before
 * anything else of the message is looked at; then the request's fields (cm_body_problem) and its name
 * (cm_peer_matches); only then a connection slot, which the pre-session becomes, and the queue pair (got_request). Every
 * refusal ends as the others do (pre_refuse). */
static void pre_got_request(struct rdfi_ep *ep, struct rdfi_pre *p)
{
	const struct rdfi_cm_signed *s = &p->in.request;
	uint8_t want[RDFI_CM_TAG];
	struct rdfi_conn *c;
	enum cm_cause cause = CM_CAUSE_REQUEST_MAC;
	const char *bad = NULL;
	char why[160];
	int ok;

	cm_mac_c_key(p->session_key, p->nonce_s, p->nonce_c, p->end_c, &s->body, want);
	ok = rcm_equal(want, s->mac, RDFI_CM_TAG);
	if (!ok && !rdfi_test_no_request_mac())
		bad = "its request does not hold this cable's key";
	else if (cm_more_waiting(p->sock))
		bad = "more bytes than one set-up request", cause = CM_CAUSE_EXTRA;
	else if ((bad = cm_body_problem(&s->body, false, why, sizeof(why))))
		cause = CM_CAUSE_REQUEST;
	else if (!cm_peer_matches(p->sock, s->body.name_addr, why, sizeof(why)))
		bad = why, cause = CM_CAUSE_NAME;
	if (bad) {
		pre_refuse(ep, p, cause, "%s", bad);
		return;
	}
	c = rdfi_conn_alloc(ep);
	if (!c) {
		pre_refuse(ep, p, CM_CAUSE_SLOT, "no connection slot left (%u)", RDFI_MAX_CONNS);
		return;
	}
	c->initiator = false;
	c->sock = p->sock;
	p->sock = -1;
	memcpy(c->nonce_c, p->nonce_c, RDFI_CM_NONCE);
	memcpy(c->nonce_s, p->nonce_s, RDFI_CM_NONCE);
	c->end_peer = p->end_c;
	c->end_self = p->end_s;
	snprintf(c->session_key, sizeof(c->session_key), "%s", p->session_key);
	c->matched_n = p->matched_n;
	for (int i = 0; i < p->matched_n; i++)
		c->matched_cables[i] = p->matched_cables[i];
	c->cm_body = s->body;
	pre_drop(ep, p);
	/* the reference rdfi_conn_alloc gave is the thread's */
	session_add(ep, c, RDFI_CM_IDLE);
	got_request(ep, c);
}

/* A proven request: the queue pair toward its sender, handed over, then the REP under mac_s. */
static void got_request(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	struct rdfi_cm_signed reply;
	const struct rdfi_cm_body *m = &c->cm_body;
	const uint8_t *dgid;
	int ret, status = 0;

	dgid = cm_peer_gid(ep->domain, m);
	if (!dgid && !strncmp(m->dev, ep->domain->devname, RDFI_DEVNAME_MAX)) {
		/* every GID it offered is this device's, and it names this device: the same device, whose cable's
		 * far end is another host: this peer cannot be reached */
		fprintf(stderr, "libfabric provider rdmany: set-up refused: the peer uses this "
			"host's device %s, whose far end is another host\n", ep->domain->devname);
		status = EADDRINUSE;
		goto reply;
	}
	cm_body_to_sockaddr(m, &c->peer_name);
	c->peer_id = m->ep_id;
	c->seg_size = MIN((size_t)m->buf_size, ep->buf_size);
	c->peer_qpn = m->qpn;
	memcpy(c->peer_gid, dgid ? dgid : m->gid, sizeof(c->peer_gid));
	c->setup_ms = rdfi_now_ms();
	if (c->matched_n >= 1) {
		if (cm_apply_join(ep->domain, c->matched_cables, c->matched_n)) {
			status = EBUSY;
			goto reply;
		}
	} else {
		if (cm_record_single_bind(ep->domain)) {
			status = EBUSY;
			goto reply;
		}
	}
	ret = rdfi_conn_setup_qp(c);
	if (!ret)
		ret = rdfi_conn_connect_qp(c, m->qpn, dgid ? dgid : m->gid);
	if (ret) {
		status = ret == -FI_ENOSPC ? ENOSPC : !dgid ? EADDRNOTAVAIL : EIO;
		if (status == EADDRNOTAVAIL) {
			/* every GID it offered is this device's too, under another name: the verbs provider took it
			 * for this device itself (one line, always: libfabric logs nothing unless asked) */
			char name[RDFI_DEVNAME_MAX], g[40];

			peer_dev(m->dev, name);
			gid_text(m->gid, g);
			fprintf(stderr, "libfabric provider rdmany: set-up refused: the peer's device %s offered "
				"only GIDs that %s has too, %s first: " RDFI_SHARED_GID_ADVICE "\n", name,
				ep->domain->devname, g);
		} else {
			RDFI_WARN(FI_LOG_EP_CTRL, "set-up of an incoming connection failed: %s\n",
				  ret == -FI_ENOSPC ? "the device refused one more queue pair toward the peer "
				  "(seven per peer until the scale work lands)" : fi_strerror(-ret));
		}
		rdfi_conn_destroy_qp(c);
		goto reply;
	}
	/* hand it over before the reply: the peer can send only after it */
	c->state = RDFI_C_CONNECTING;
	c->cm_state = RDFI_CM_ESTABLISHED;
	rdfi_ep_cm_event(ep, RDFI_EV_NEW, c, 0);
reply:
	memset(&reply, 0, sizeof(reply));
	cm_hdr_set(&reply.hdr, RDFI_CM_REP);
	cm_fill_body(ep, c, &reply.body, status);
	cm_mac_s_key(c->session_key, c->nonce_c, c->nonce_s, c->end_self, &reply.body, reply.mac);
	if (cm_send_bytes(c->sock, &reply, sizeof(reply))) {
		if (!status)	/* handed over already: take it down again */
			rdfi_ep_cm_event(ep, RDFI_EV_CLOSED, c, FI_ECONNRESET);
		goto drop;
	}
	if (status)
		goto drop;
	return;
drop:
	session_end(c);
}

/* Reads what is due on an unproven set-up's socket: its HELLO or HELLO_MULTI, then its REQUEST, each of its fixed
 * size; the header is checked as soon as it is in, reading the 8-byte header first in WAIT_HELLO so trailing bytes
 * beyond a 48-byte HELLO remain unread for cm_more_waiting(). False when the pre-session is gone. */
static bool pre_readable(struct rdfi_ep *ep, struct rdfi_pre *p)
{
	char why[96];

	for (;;) {
		size_t need = pre_need(p);
		size_t chunk = (p->state == RDFI_PRE_WAIT_HELLO && p->have < sizeof(struct rdfi_cm_hdr))
			       ? sizeof(struct rdfi_cm_hdr) - p->have : need - p->have;
		ssize_t n = recv(p->sock, p->in.raw + p->have, chunk, 0);

		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
			return true;
		if (n <= 0) {
			if (p->have || p->state == RDFI_PRE_WAIT_REQUEST)
				pre_refuse(ep, p, CM_CAUSE_CLOSED, "the peer closed after %zu of its %s's %zu bytes",
					   p->have, p->state == RDFI_PRE_WAIT_HELLO ? "hello" : "request", need);
			else
				pre_drop(ep, p);	/* a connection opened and closed, or a client that refused the challenge */
			return false;
		}
		p->have += (size_t)n;
		if (p->have >= sizeof(struct rdfi_cm_hdr)) {
			if (p->state == RDFI_PRE_WAIT_HELLO) {
				if (p->in.hdr.magic != RDFI_CM_MAGIC || p->in.hdr.version != RDFI_CM_VERSION ||
				    (p->in.hdr.type != RDFI_CM_HELLO && p->in.hdr.type != RDFI_CM_HELLO_MULTI)) {
					cm_hdr_problem(&p->in.hdr, RDFI_CM_HELLO, why, sizeof(why));
					pre_refuse(ep, p, CM_CAUSE_HEADER, "%s", why);
					return false;
				}
			} else if (cm_hdr_problem(&p->in.hdr, RDFI_CM_REQUEST, why, sizeof(why))) {
				pre_refuse(ep, p, CM_CAUSE_HEADER, "%s", why);
				return false;
			}
		}
		need = pre_need(p);
		if (p->have < need) {
			if (p->state == RDFI_PRE_WAIT_HELLO && p->have == sizeof(struct rdfi_cm_hdr))
				continue;
			return true;
		}
		if (p->state == RDFI_PRE_WAIT_HELLO) {
			if (p->in.hdr.type == RDFI_CM_HELLO_MULTI)
				return pre_got_hello_multi(ep, p);
			return pre_got_hello(ep, p);
		}
		pre_got_request(ep, p);
		return false;
	}
}

/* What a close before a message due tells a client (Round 31b: a version 4 client and a listener of version 2 or 3
 * each wait for the other to speak first, in silence, until a deadline; Round 31, S8: a client whose set-up thread was
 * held misses the listener's 2 s from accept to a whole REQUEST). */
static const char *closed_before(const struct rdfi_conn *c)
{
	switch (c->cm_state) {
	case RDFI_CM_WAIT_CHALLENGE:
		return "the listener sent no challenge and closed: it refused this connection (its own line says why: a "
		       "cap, no random source), or speaks an older set-up version (2 or 3), which waits for the client to "
		       "speak first";
	case RDFI_CM_WAIT_SPROOF:
		return "the listener closed before its proof: it refused this end's hello (its own line says why: another "
		       "cable's key, this same end), or gave the set-up up (2 s from its accept to the request; this end's "
		       "set-up thread may have been held)";
	default:
		return c->cm_have ? "the peer closed during set-up" :
		       "the listener closed before its reply: it refused the request (its own line says why), or gave the "
		       "set-up up (2 s from its accept to the request; this end's set-up thread may have been held)";
	}
}

/* Reads what is due on a session's socket: the client's CHALLENGE, the listener's proof, then its REP, each of its
 * fixed size, the header checked as soon as it is in; for an established connection any readable event is the peer
 * leaving (it sends nothing after the reply). */
static void session_readable(struct rdfi_ep *ep, struct rdfi_conn *c)
{
	uint16_t type = c->cm_state == RDFI_CM_WAIT_CHALLENGE ? RDFI_CM_CHALLENGE :
			c->cm_state == RDFI_CM_WAIT_SPROOF ? (c->multi ? RDFI_CM_SPROOF_MULTI : RDFI_CM_SPROOF) :
			RDFI_CM_REP;
	size_t need = type == RDFI_CM_CHALLENGE ? sizeof(struct rdfi_cm_challenge) :
		      type == RDFI_CM_SPROOF ? sizeof(struct rdfi_cm_sproof) :
		      type == RDFI_CM_SPROOF_MULTI ? sizeof(struct rdfi_cm_sproof_multi) :
		      sizeof(struct rdfi_cm_signed);
	char why[96];
	ssize_t n;

	if (c->cm_state == RDFI_CM_ESTABLISHED) {
		char sink[64];

		n = recv(c->sock, sink, sizeof(sink), 0);
		if (n > 0 || (n < 0 && (errno == EAGAIN || errno == EINTR)))
			return;
		rdfi_ep_cm_event(ep, RDFI_EV_CLOSED, c, FI_ECONNRESET);
		session_end(c);
		return;
	}
	n = recv(c->sock, c->cm_in.raw + c->cm_have, need - c->cm_have, 0);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
		return;
	if (n <= 0) {
		dial_fail(ep, c, FI_ECONNRESET, closed_before(c));
		return;
	}
	c->cm_have += (size_t)n;
	if (c->cm_have >= sizeof(struct rdfi_cm_hdr) && cm_hdr_problem(&c->cm_in.hdr, type, why, sizeof(why))) {
		dial_fail(ep, c, FI_EPROTO, why);
		return;
	}
	if (c->cm_have < need)
		return;
	if (type == RDFI_CM_CHALLENGE)
		got_challenge(ep, c);
	else if (type == RDFI_CM_SPROOF)
		got_sproof(ep, c);
	else if (type == RDFI_CM_SPROOF_MULTI)
		got_sproof_multi(ep, c);
	else
		got_reply(ep, c);
}

static void take_requests(struct rdfi_ep *ep, bool stopping)
{
	struct dlist_entry reqs;
	char sink[64];

	while (read(ep->cm_wake[0], sink, sizeof(sink)) > 0)
		;
	dlist_init(&reqs);
	pthread_mutex_lock(&ep->cm_lock);
	while (!dlist_empty(&ep->cm_requests)) {
		struct dlist_entry *e = ep->cm_requests.next;

		dlist_remove(e);
		dlist_insert_tail(e, &reqs);
	}
	pthread_mutex_unlock(&ep->cm_lock);

	while (!dlist_empty(&reqs)) {
		struct rdfi_cm_event *r = container_of(reqs.next, struct rdfi_cm_event, entry);
		struct rdfi_conn *c = r->conn;

		dlist_remove(&r->entry);
		if (stopping) {
			/* the endpoint closes: it fails its connections itself */
			rdfi_conn_put(c);
		} else if (r->type == RDFI_REQ_DIAL) {
			/* the request's reference becomes the thread's */
			dial_start(ep, c);
		} else if (r->type == RDFI_REQ_CLOSE) {
			/* the application took the connection down: its queue
			 * pair goes here, off the application's path, then its
			 * socket; the request's reference keeps it until then */
			rdfi_conn_destroy_qp(c);
			if (c->cm_in_thread)
				session_end(c);
			rdfi_conn_put(c);	/* the request's own */
		} else if (r->type == RDFI_REQ_REBIND) {
			/* off the application's path, as a destroy: the binding may wait for the peer's window */
			int ret = rdfi_conn_torn(c) ? -FI_EIO : rdfi_conn_rebind_qp(c);

			fprintf(stderr, "libfabric provider rdmany: connection %u: its queue pair, failed before its "
				"first completion, bound again toward the peer's queue pair %u: %s\n", c->idx, c->peer_qpn,
				ret ? fi_strerror(-ret) : "done");
			rdfi_ep_cm_event(ep, RDFI_EV_REBOUND, c, ret);
			rdfi_conn_put(c);	/* the request's own */
		}
		free(r);
	}
}

static const char *conn_waits_for(const struct rdfi_conn *c)
{
	return c->cm_state == RDFI_CM_DIALING ? "connecting" :
	       c->cm_state == RDFI_CM_WAIT_CHALLENGE ? "waiting for the challenge: the listener may speak an older set-up "
						       "version (2 or 3), which waits for the client to speak first" :
	       c->cm_state == RDFI_CM_WAIT_SPROOF ? "waiting for the listener's proof" : "waiting for the reply";
}

static void *cm_thread(void *arg)
{
	struct rdfi_ep *ep = arg;
	struct pollfd *pfd = NULL;
	struct rdfi_conn **who = NULL;
	struct rdfi_pre **pw = NULL;
	size_t cap = 0;

	in_cm_thread = true;	/* rdfi_conn_put hands this thread's last references to the application side */

	while (!__atomic_load_n(&ep->cm_stop, __ATOMIC_ACQUIRE)) {
		struct dlist_entry *item;
		uint64_t now = rdfi_now_ms(), next = now + 1000;
		size_t n = 2, nc, count = 2 + ep->cm_npres, i;
		int timeout, rc;

		dlist_foreach(&ep->cm_sessions, item)
			count++;
		if (count > cap) {
			size_t ncap = count * 2;
			struct pollfd *np = realloc(pfd, ncap * sizeof(*np));
			struct rdfi_conn **nw = np ? realloc(who, ncap * sizeof(*nw)) : NULL;
			struct rdfi_pre **npw = nw ? realloc(pw, ncap * sizeof(*npw)) : NULL;

			if (np)
				pfd = np;
			if (nw)
				who = nw;
			if (!np || !nw || !npw) {
				RDFI_WARN(FI_LOG_EP_CTRL, "set-up thread out of memory\n");
				struct timespec nap = { 0, 10000000 };
				nanosleep(&nap, NULL);
				continue;
			}
			pw = npw;
			cap = ncap;
		}
		pfd[0] = (struct pollfd){ .fd = ep->cm_wake[0], .events = POLLIN };
		pfd[1] = (struct pollfd){ .fd = ep->listen_fd, .events = POLLIN };
		dlist_foreach(&ep->cm_sessions, item) {
			struct rdfi_conn *c = container_of(item, struct rdfi_conn, cm_entry);

			pfd[n].fd = c->sock;
			pfd[n].events = c->cm_state == RDFI_CM_DIALING ? POLLOUT : POLLIN;
			pfd[n].revents = 0;
			/* held until this pass ends: a request taken below may end its session and drop the thread's
			 * reference (take_requests, RDFI_REQ_CLOSE), which freed it under the loop (2026-12-01, a
			 * use-after-free the address sanitizer caught) */
			ofi_atomic_inc32(&c->ref);
			who[n++] = c;
			if (c->cm_state != RDFI_CM_ESTABLISHED && c->cm_deadline_ms < next)
				next = c->cm_deadline_ms;
		}
		nc = n;
		dlist_foreach(&ep->cm_pres, item) {
			struct rdfi_pre *p = container_of(item, struct rdfi_pre, entry);

			pfd[n] = (struct pollfd){ .fd = p->sock, .events = POLLIN };
			pw[n++] = p;
			if (p->born_ms + RDFI_CM_PROOF_MS < next)
				next = p->born_ms + RDFI_CM_PROOF_MS;
		}
		timeout = next > now ? (int)(next - now) : 0;
		rc = poll(pfd, n, timeout);
		if (rdfi_test_pass_delay_ms()) {	/* a testing build's loaded thread (S3's rows) */
			struct timespec nap = { rdfi_test_pass_delay_ms() / 1000,
						(long)(rdfi_test_pass_delay_ms() % 1000) * 1000000 };

			nanosleep(&nap, NULL);
		}
		if ((rc < 0 && errno != EINTR) || __atomic_load_n(&ep->cm_stop, __ATOMIC_ACQUIRE)) {
			for (i = 2; i < nc; i++)
				rdfi_conn_put(who[i]);
			break;
		}
		if (rc > 0 && (pfd[0].revents & POLLIN))
			take_requests(ep, false);
		now = rdfi_now_ms();
		for (i = 2; i < nc; i++) {
			struct rdfi_conn *c = who[i];

			/* a request taken above may have ended this session (the connection itself is held) */
			if (!c->cm_in_thread || c->sock != pfd[i].fd)
				continue;
			if (pfd[i].revents) {
				if (c->cm_state == RDFI_CM_DIALING)
					dial_connected(ep, c);
				else
					session_readable(ep, c);
				if (!c->cm_in_thread)
					continue;
			}
			/* the exchange's deadline, checked in every pass, whatever came: a peer that trickles bytes is
			 * held to it too */
			if (c->cm_state != RDFI_CM_ESTABLISHED && now >= c->cm_deadline_ms) {
				char why[224];

				snprintf(why, sizeof(why), "no answer within %u s (%s)",
					 (unsigned int)(RDFI_CM_TIMEOUT_MS / 1000), conn_waits_for(c));
				dial_fail(ep, c, FI_ETIMEDOUT, why);
			}
		}
		/* the pre-sessions: each touches only itself (the accept, which may give one up, comes after) */
		for (i = nc; i < n; i++) {
			struct rdfi_pre *p = pw[i];

			if (pfd[i].revents && !pre_readable(ep, p))
				continue;
			if (now >= p->born_ms + RDFI_CM_PROOF_MS)
				pre_refuse(ep, p, CM_CAUSE_DEADLINE, "no whole request within %u s of its accept (state %s, "
					   "%zu of %zu bytes)", (unsigned int)(RDFI_CM_PROOF_MS / 1000), pre_state_name(p),
					   p->have, pre_need(p));
		}
		for (i = 2; i < nc; i++)
			rdfi_conn_put(who[i]);
		if (rc > 0 && (pfd[1].revents & POLLIN))
			accept_queue(ep);
	}
	/* the endpoint closes: let go of every pre-session and every session */
	while (!dlist_empty(&ep->cm_pres))
		pre_drop(ep, container_of(ep->cm_pres.next, struct rdfi_pre, entry));
	while (!dlist_empty(&ep->cm_sessions)) {
		struct rdfi_conn *c = container_of(ep->cm_sessions.next, struct rdfi_conn, cm_entry);

		session_end(c);
	}
	take_requests(ep, true);
	free(pfd);
	free(who);
	free(pw);
	return NULL;
}

int rdfi_cm_start(struct rdfi_ep *ep)
{
	int fl, i;

	if (pipe(ep->cm_wake))
		return -FI_EIO;
	for (i = 0; i < 2; i++) {
		fl = fcntl(ep->cm_wake[i], F_GETFL);
		(void)fcntl(ep->cm_wake[i], F_SETFL, fl | O_NONBLOCK);
		(void)fcntl(ep->cm_wake[i], F_SETFD, FD_CLOEXEC);
	}
	__atomic_store_n(&ep->cm_stop, false, __ATOMIC_RELEASE);
	if (pthread_create(&ep->cm_thread, NULL, cm_thread, ep)) {
		close(ep->cm_wake[0]);
		close(ep->cm_wake[1]);
		return -FI_EIO;
	}
	ep->cm_running = true;
	return 0;
}

void rdfi_cm_stop(struct rdfi_ep *ep)
{
	char one = 1;

	if (!ep->cm_running)
		return;
	/* a plain store here and a plain read in the thread were a data race (the thread sanitizer, 2026-12-02) */
	__atomic_store_n(&ep->cm_stop, true, __ATOMIC_RELEASE);
	if (write(ep->cm_wake[1], &one, 1) < 0)
		RDFI_WARN(FI_LOG_EP_CTRL, "cannot wake the set-up thread to stop it\n");
	pthread_join(ep->cm_thread, NULL);
	close(ep->cm_wake[0]);
	close(ep->cm_wake[1]);
	ep->cm_running = false;
}
