/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rdma-anywhere: libibverbs on a system that has no kernel RDMA core.
 *
 * On Linux the kernel lists the RDMA devices (netlink, sysfs), answers the
 * uverbs commands, makes the descriptors of completion channels and of
 * asynchronous events, and holds the GID and P_Key tables. Here nothing
 * does. This header is what a provider gives the library in the kernel's
 * place. It is included beside <infiniband/driver.h>, which stays as
 * rdma-core has it: a provider is written to driver.h on every system and
 * to this header only where there is no kernel RDMA core.
 *
 * The library presents each device a provider reports as a
 * struct verbs_sysfs_dev, as its netlink path does on Linux. Matching
 * (the provider's match table against the driver id, the name or the
 * modalias), alloc_device(), ibv_open_device() and every dispatch are then
 * rdma-core's own code, unchanged.
 */
#ifndef INFINIBAND_DARWIN_H
#define INFINIBAND_DARWIN_H

#include <stdint.h>
#include <sys/types.h>

#include <infiniband/driver.h>

/* verbs_darwin_dev.caps */
enum {
	/*
	 * The provider raises completion events with verbs_darwin_comp_event().
	 * Without it ibv_create_comp_channel() fails with ENOSYS on the
	 * device: a channel that exists and never signals would put a
	 * program to sleep for good.
	 */
	VERBS_DARWIN_CAP_EVENTS = 1 << 0,
};

/* One device, as its provider sees it now. */
struct verbs_darwin_dev {
	/*
	 * The device's name ("rdma_en3", "rdmany0"); unique in the process, with no
	 * '/' in it.
	 */
	char name[IBV_SYSFS_NAME_MAX];
	/*
	 * What the device's parent says of itself on Linux
	 * ("rdmany:tb"), so that a provider's VERBS_MODALIAS_MATCH() is
	 * the same line on both systems. May be empty.
	 */
	char modalias[128];
	/* enum rdma_driver_id; RDMA_DRIVER_UNKNOWN where none is allocated. */
	uint32_t driver_id;
	/*
	 * The version of the interface between the provider and its own
	 * kernel piece; checked against the provider's
	 * match_min_abi_version and match_max_abi_version.
	 */
	uint32_t abi_ver;
	enum ibv_node_type node_type;
	/* Host byte order. */
	uint64_t node_guid;
	uint32_t num_ports;
	/* VERBS_DARWIN_CAP_* */
	uint32_t caps;
	/*
	 * The provider's own. alloc_device() finds it in
	 * sysfs_dev->provider_data; read_attr() and cmd_open() receive it.
	 * It must stay valid until the next enumerate() after the one that
	 * stopped reporting the device.
	 */
	void *provider_data;
};

/*
 * A device is the same device from one enumerate() to the next while every
 * field of its report but caps is unchanged; a change of any other field
 * makes a new device, and the library lets the old one go as it does on
 * Linux when the kernel stops listing a device.
 */

struct verbs_darwin_ops {
	/*
	 * Report every device present now, by calling found() once for
	 * each. Called at each ibv_get_device_list(), under the library's
	 * device list lock. Must have no effect on hardware and must not
	 * call back into the library. Returns 0, or an errno value.
	 */
	int (*enumerate)(void (*found)(void *arg,
				       const struct verbs_darwin_dev *dev),
			 void *arg);

	/*
	 * The files the library reads under a device on Linux, by the
	 * path it uses there, relative to the device's sysfs directory:
	 *   "ports/<port>/gids/<index>"            "fe80:0000:0000:0000:0000:0000:0000:0001"
	 *   "ports/<port>/gid_attrs/types/<index>" "IB/RoCE v1" or "RoCE v2"
	 *   "ports/<port>/gid_attrs/ndevs/<index>" a network interface name
	 *   "ports/<port>/pkeys/<index>"           "0xffff"
	 *   "node_guid"                            "0000:0000:0000:0001"
	 *   "board_id", "fw_ver", "hca_type", "hw_rev", "node_type"
	 * Writes the text, without a newline, NUL-terminated, into buf and
	 * returns its length; returns -1 with errno set (ENOENT: no such
	 * file) otherwise. May be called from any thread; must not call
	 * into the library. NULL: the device has no such files. A GID index
	 * below the port's gid_tbl_len that holds no address answers the
	 * zero GID, not ENOENT.
	 */
	ssize_t (*read_attr)(void *provider_data, const char *path, char *buf,
			     size_t size);

	/*
	 * Only for a provider whose kernel piece speaks the uverbs
	 * commands (a card's driver). All three NULL: nothing answers
	 * them, ibv_cmd_*() fail with ENOSYS or EOPNOTSUPP on the device,
	 * and the provider makes its objects itself.
	 *
	 * cmd_open() returns the descriptor that stands for the uverbs
	 * character device and becomes cmd_fd, or -1 with errno; it must not
	 * call into the library.
	 * cmd_write() and cmd_ioctl() behave as write(2) and
	 * ioctl(fd, RDMA_VERBS_IOCTL, hdr) do on that character device.
	 */
	int (*cmd_open)(void *provider_data);
	ssize_t (*cmd_write)(int cmd_fd, const void *req, size_t len);
	int (*cmd_ioctl)(int cmd_fd, void *hdr);

	/*
	 * Whether, with this provider, fork() needs no advice from the
	 * library: upstream's IBV_FORK_UNNEEDED, which a kernel that copies
	 * pinned pages at the fork earns on Linux, and which only the
	 * provider can earn here, where madvise() has no MADV_DONTFORK.
	 * Asked anew each time a program calls ibv_fork_init() or
	 * ibv_is_fork_initialized(), from any thread and possibly before
	 * any device is listed, so the answer may follow the provider's
	 * environment of the moment. Must not call into the library.
	 *
	 * Non-zero (yes) promises both of these, for everything the
	 * provider does in the process while that stays its answer:
	 *   - none of its mappings reaches a child of fork(): what it maps
	 *     of a device (registers, rings, buffers) is made not to be
	 *     inherited (minherit(VM_INHERIT_NONE) or the like);
	 *   - no page of the caller's is handed to a device: registered
	 *     memory is read and written by the process, never wired or
	 *     mapped for the hardware, so that the copy-on-write split of a
	 *     page after a fork changes nothing the hardware sees.
	 * 0 (no) promises nothing. NULL means no. How the library makes its
	 * own answer from those of the providers is darwin/memory.c's alone.
	 */
	int (*fork_unneeded)(void);

	/*
	 * For a provider whose completion queues live in the process and
	 * that counts each queue's events, as a kernel does, so that a
	 * record naming a destroyed queue is never handed out (see
	 * verbs_darwin_comp_close() below).
	 *
	 * ibv_get_cq_event() reads a channel of the layer's through the
	 * layer's reader, which takes one record off the channel and, before
	 * the library follows the struct ibv_cq pointer it carries, calls
	 * this entry with that pointer, which it must look up by its value
	 * alone, never following it. Non-zero: the queue is alive, and the
	 * event is now counted as read by the provider, which keeps the
	 * queue until the application has acknowledged it: the record is
	 * handed out, and the library then calls the provider's cq_event
	 * entry for it, as on Linux. 0: the queue was destroyed: the record
	 * is dropped and the next one is taken.
	 *
	 * Called with the layer's lock held, the lock that
	 * verbs_darwin_comp_event() and verbs_darwin_async_event() take: it
	 * must not call into the library, nor take a lock that the provider
	 * holds while it calls verbs_darwin_comp_event(),
	 * verbs_darwin_async_event() or verbs_darwin_comp_close(). NULL:
	 * every record is handed out, as a plain read() hands it out.
	 */
	int (*comp_event_alive)(struct ibv_cq *cq);

	/*
	 * The same for the asynchronous events of a provider whose queue
	 * pairs and shared receive queues live in the process and that counts
	 * their events, as a kernel does (see verbs_darwin_async_close()
	 * below): ibv_get_async_event() reads a context's asynchronous
	 * descriptor through the layer's reader, which asks this entry about
	 * each record that names an object (element is its address, compared
	 * by value, never followed; event_type tells its kind) before the
	 * library follows it. Non-zero: the object is alive and the event is
	 * now counted as read, the provider keeping the object until the
	 * application has acknowledged it. 0: the object was destroyed, the
	 * record is dropped. A record of a port or of the device is handed
	 * out without asking. The rules of comp_event_alive() hold. NULL:
	 * every record is handed out, as a plain read() hands it out.
	 */
	int (*async_event_alive)(uint64_t element, uint32_t event_type);
};

/*
 * Called once per provider, from a constructor or before the first
 * ibv_get_device_list(). dops must stay valid for the life of the process.
 * The provider's struct verbs_device_ops is registered separately, by
 * PROVIDER_DRIVER(), as on Linux.
 */
void verbs_darwin_register(const struct verbs_darwin_ops *dops);

/*
 * For a provider whose completion queues live in the process.
 *
 * verbs_darwin_comp_event(): cq was armed with ibv_req_notify_cq() and has
 * a completion. Queues one event on cq->channel, which ibv_get_cq_event()
 * then returns, unless the queue is destroyed first (with a provider that
 * gives comp_event_alive(): see verbs_darwin_comp_close()). Does nothing
 * and returns 0 when cq has no channel.
 *
 * verbs_darwin_async_event(): queues one asynchronous event on the context,
 * which ibv_get_async_event() then returns. element is what the kernel
 * would put there: the address of the struct ibv_cq, ibv_qp, ibv_srq or
 * ibv_wq concerned, or a port number.
 *
 * Both return 0 or an errno value, never block, and may be called from
 * any thread: EAGAIN when the application has left too many events unread,
 * EPIPE when it has closed the descriptor, EINVAL when the channel or the
 * asynchronous descriptor is not one this library made.
 */
int verbs_darwin_comp_event(struct ibv_cq *cq);
int verbs_darwin_async_event(struct ibv_context *context, uint64_t element,
			     enum ibv_event_type event_type);

/*
 * A queue's destruction, where the channel is not a kernel object. A
 * kernel takes the events a queue has not had read off its channel when
 * the queue is destroyed, and its destroy waits until the events read have
 * been acknowledged; here the provider does both, with this call and its
 * comp_event_alive() entry: no record that names the queue is left for
 * ibv_get_cq_event() to follow once the provider frees it, and the count
 * of events read, which the provider waits on, is final.
 *
 * verbs_darwin_comp_close(): cq is being destroyed and the destruction is
 * sure to succeed. Under the layer's lock, the one its reader holds while
 * it takes a record and asks comp_event_alive(), so that no record is in a
 * reader's hands, taken and not yet asked about: calls closed(cq), which
 * marks the queue gone in the provider's count (comp_event_alive() answers
 * 0 for it from then on) and returns the number of its events written and
 * not read, the records naming it still on its channel; then, if that
 * number is not 0, takes every record off cq->channel without blocking,
 * drops each that names cq, and puts the others back in their order.
 * Returns how many records it dropped: the number closed() returned, when
 * the counts are right. closed() runs under the layer's lock with the rules
 * of comp_event_alive(); NULL means the provider keeps no count: the
 * channel is then always looked through. For a queue with no channel only
 * closed() is called. Call it before the queue's memory may be given to
 * another and before waiting for the application's acknowledgements, and
 * never with a lock that comp_event_alive() takes. Never blocks; keeps
 * errno.
 *
 * What is not done here as a kernel does it. A channel's descriptor that
 * the application closes itself, with close() rather than
 * ibv_destroy_comp_channel(), while queues are on it, is not held open by
 * those queues as the kernel's event file is: the system may hand its
 * number out again, for anything. The layer learns of it at its next use
 * of that channel (on macOS closing one socket of a datagram pair
 * disconnects the other at once) and from then on takes the number for
 * none of its own: events put for its queues fail with EPIPE and are lost,
 * the reader reads the number as a plain descriptor, and nothing is
 * dropped from it at a destruction. A use that runs at the very moment
 * another thread closes the descriptor may still reach whatever now holds
 * the number.
 */
unsigned int verbs_darwin_comp_close(struct ibv_cq *cq,
				     unsigned int (*closed)(struct ibv_cq *cq));

/*
 * verbs_darwin_async_close(): the queue pair or shared receive queue whose
 * address is element is being destroyed and the destruction is sure to
 * succeed. As verbs_darwin_comp_close(), on context's asynchronous
 * descriptor, with async_event_alive() in the place of comp_event_alive():
 * under the layer's lock calls closed(element), which marks the object gone
 * in the provider's count and returns the number of its events written and
 * not read; then, if that is not 0, drops every record on the descriptor
 * that names the object and puts the others back in their order. Returns
 * how many it dropped. Call it before the object's memory may be given to
 * another and before waiting for the application's acknowledgements of the
 * events read (upstream's ibv_cmd_destroy_qp() and ibv_cmd_destroy_srq()
 * wait so, on the count the kernel gives back). Never blocks; keeps errno.
 */
unsigned int verbs_darwin_async_close(struct ibv_context *context,
				      uint64_t element,
				      unsigned int (*closed)(uint64_t element));

#endif /* INFINIBAND_DARWIN_H */
