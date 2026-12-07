// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * link_loop.c - a frame link whose far end is its own end (rdmany/link.h): what this end sends comes back to
 * it, in order, as the frames it receives. In process memory; no file, no device, no thread.
 *
 * It is what a queue pair connected to another queue pair of its own device runs on (the engine's design notes,
 * "Loopback"): the verbs layer gives each device that needs it a second node, the cable back end (backend_link.c)
 * over this link, so that a loopback queue pair's records, credits, payloads, one-sided requests and their answers
 * take the very path, and pass the very checks, that they take toward a peer at the other end of a cable. The back
 * end over it sees a peer whose hello carries its own session; the transport over that sees a peer at its own port
 * whose receive area is its own.
 *
 *   spec   "loop:<port>:<fabric>" (the device's own port and cable number, as its node reads them)
 *
 * A ring of TBO_SLOTS frames. tx_put and tx_ctl copy frames in; rx_next hands them out in order. The ring never
 * overwrites a frame not yet handed out: a burst that would leave more than rx_window frames waiting is refused with
 * -EAGAIN (the back end's window keeps that from happening: what it has not seen acknowledged is at most rx_window
 * frames, and it acknowledges only what it consumed). The frames handed out last keep the ring's other slots until
 * they are needed. Calls on one link are serialized by the back end, so nothing here is locked.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdmany/link.h"

#define TBO_SLOTS       256u
#define TBO_WINDOW      (TBO_SLOTS - 8u)

struct tbo {
	struct rdmany_link_end l;
	uint8_t *ring;                  /* TBO_SLOTS frames of RDMANY_LINK_FRAME bytes */
	uint32_t len[TBO_SLOTS];
	uint64_t prod, rd;              /* frames put in, frames handed out */
	uint8_t *stage;                 /* the burst under construction (tx_get) */
	int staged;
};

static int tbo_enumerate(char specs[][RDMANY_SPEC_MAX], int max)
{
	(void)specs;
	(void)max;
	return 0;                       /* a loop is opened by the verbs layer for a device it has, never listed */
}

static void tbo_close(struct rdmany_link_end *l)
{
	struct tbo *o = (struct tbo *)l;

	if (!o)
		return;
	free(o->ring);
	free(o->stage);
	free(o);
}

static int tbo_open(const char *spec, struct rdmany_link_end **out)
{
	unsigned port = 0, cable_id = 0;
	struct tbo *o;

	if (sscanf(spec, "loop:%u:%u", &port, &cable_id) != 2 || port > 0xFF || cable_id > 0xFF) {
		fprintf(stderr, "rdmany: loop link: '%s' is not loop:<port>:<fabric>\n", spec);
		return -EINVAL;
	}
	o = calloc(1, sizeof(*o));
	if (!o)
		return -ENOMEM;
	o->ring = malloc((size_t)TBO_SLOTS * RDMANY_LINK_FRAME);
	o->stage = malloc(RDMANY_LINK_BURST_MAX);
	if (!o->ring || !o->stage) {
		tbo_close(&o->l);
		return -ENOMEM;
	}
	o->l.ops = &rdmany_link_loop;
	snprintf(o->l.spec, sizeof(o->l.spec), "loop:%u:%u", port, cable_id);
	o->l.port = port;               /* its own end is its far end */
	o->l.peer_port = port;
	o->l.cable_id = cable_id;
	o->l.rx_window = TBO_WINDOW;
	o->l.speed = 4;
	/* No zero copy, nothing to keep alive or awake. Raw data (the back end's raw operation, RDMANY_LINK_ZC) goes in
	 * pieces of half the window, each started only when all of it fits: this end acknowledges its own frames, and an
	 * acknowledgement cannot leave while a raw store's frames are leaving, so a store larger than the window would
	 * wait for itself (as two ends of a virtual link would wait for each other, ISS-051). */
	o->l.caps = RDMANY_LINK_CAP_RAW_PIECES;
	*out = &o->l;
	return 0;
}

static int tbo_put(struct tbo *o, const uint8_t *data, size_t len)
{
	uint64_t frames = (len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;

	/* at most rx_window frames not yet handed out: never over one of them, and the frames handed out last keep the
	 * ring's other slots */
	if (o->prod + frames - o->rd > TBO_WINDOW)
		return -EAGAIN;
	while (len) {
		uint32_t n = len > RDMANY_LINK_FRAME ? RDMANY_LINK_FRAME : (uint32_t)len;

		memcpy(o->ring + (size_t)(o->prod % TBO_SLOTS) * RDMANY_LINK_FRAME, data, n);
		o->len[o->prod % TBO_SLOTS] = n;
		o->prod++;
		data += n;
		len -= n;
	}
	return 0;
}

static uint8_t *tbo_tx_get(struct rdmany_link_end *l, size_t *cap)
{
	struct tbo *o = (struct tbo *)l;

	if (o->staged)
		return NULL;
	o->staged = 1;
	*cap = RDMANY_LINK_BURST_MAX;
	return o->stage;
}

static int tbo_tx_put(struct rdmany_link_end *l, uint8_t *burst, size_t len)
{
	struct tbo *o = (struct tbo *)l;
	int rc;

	if (burst != o->stage || !o->staged || len > RDMANY_LINK_BURST_MAX)
		return -EIO;
	if (len && (rc = tbo_put(o, burst, len)))
		return rc;
	o->staged = 0;
	return 0;
}

static int tbo_tx_ctl(struct rdmany_link_end *l, const void *data, size_t len)
{
	if (!len || len > RDMANY_LINK_FRAME)
		return -EIO;
	return tbo_put((struct tbo *)l, data, len);
}

static int tbo_rx_next(struct rdmany_link_end *l, const uint8_t **data, uint32_t *len)
{
	struct tbo *o = (struct tbo *)l;

	if (o->rd == o->prod)
		return 0;
	*data = o->ring + (size_t)(o->rd % TBO_SLOTS) * RDMANY_LINK_FRAME;
	*len = o->len[o->rd % TBO_SLOTS];
	o->rd++;
	return 1;
}

static int tbo_tx_state(struct rdmany_link_end *l, uint64_t *left, uint32_t *pending)
{
	struct tbo *o = (struct tbo *)l;

	*left = o->prod;                /* a frame put in has left: it is here already */
	*pending = 0;
	return 0;
}

const struct rdmany_link_ops rdmany_link_loop = {
	.name = "loop",
	.enumerate = tbo_enumerate,
	.open = tbo_open,
	.close = tbo_close,
	.tx_get = tbo_tx_get,
	.tx_put = tbo_tx_put,
	.tx_ctl = tbo_tx_ctl,
	.rx_next = tbo_rx_next,
	.tx_state = tbo_tx_state,
};
