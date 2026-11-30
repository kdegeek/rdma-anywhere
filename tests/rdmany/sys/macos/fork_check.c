// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * fork_check.c - what a child of fork() would inherit of the memory that the
 * provider `rdmany` maps into a process once a queue pair has its peer
 * (rings, buffers, and in one mode a register page that the process writes),
 * found without touching any of that memory. The ported libibverbs answers
 * ibv_fork_init() with 0, and ibv_is_fork_initialized() with
 * IBV_FORK_UNNEEDED ("not needed"), when every registered provider says
 * fork() needs no advice with it; `rdmany` says so unless zero copy is asked
 * (RDMANY_LINK_ZC), and the answers are then ENOSYS and IBV_FORK_DISABLED
 * (rdma-core/macos/darwin/memory.c, provider_macos.c). Either way, what
 * reaches a child is decided by the inheritance each mapping carries, which
 * this program reads from the kernel, here and in a forked child; it prints
 * both answers in step 2.
 *
 * It is a client of rdma-core's own ibv_uc_pingpong, run unchanged as the
 * server (libibverbs/examples/uc_pingpong.c and pingpong.c): the same TCP
 * exchange (LID:QPN:PSN:GID as text, then "done"), the same objects and
 * queue pair transitions with the same attributes, receives posted before
 * the exchange, the same ping-pong, busy polling as upstream's client polls
 * without -e. Each reply is checked against what was sent, which holds the
 * pattern upstream's client writes for -c (PATTERN_STRIDE says how) and which
 * the server's -c checks.
 *
 * Options: -d <device> (required), -p <tcp port> (18515), -s <size> (4096),
 * -n <round trips> (1000, at least 2), -g <gid index> (none, as upstream),
 * then the server's address.
 *
 *   1  The process's VM regions are recorded before any verbs call, then
 *      ibv_fork_init() is called, before any other verbs call as its manual
 *      page asks. The device is opened, the queue pair made ready to send as
 *      upstream's client makes it, and the first half of the round trips run.
 *   2  The regions are recorded again. Every region new since 1, or changed
 *      (extent, protection, inheritance, tag), is printed, one line each;
 *      then a summary: how many, how many tagged VM_MEMORY_IOKIT, and the
 *      inheritance of those. Then ibv_fork_init()'s answer.
 *   3  fork(). The child queries its own address space at each region
 *      printed in 2, prints a line for each (absent, or present with what it
 *      is there) and a summary, and ends with _exit(0). It touches none of
 *      those regions: child_check() says how. If an IOKit-tagged region of 2
 *      has an inheritance other than NONE and SHARE, the program does not
 *      fork and prints those regions instead: fork() would give the child a
 *      copy of each, which the kernel may make by reading it, and a read of
 *      that memory is not known to be safe.
 *   4  The parent waits for the child (CHILD_WAIT_MS; a child that does not
 *      end is reported and left alone, not killed), prints the verdict, runs
 *      the second half of the round trips and closes everything in
 *      upstream's order.
 *
 * The verdict, on the IOKit-tagged regions of 2: "ok no device mapping of
 * the parent exists in the child: a store there would fault" when the child
 * has none of them; "NOTE <n> device mappings of the parent are present in
 * the child" and their lines when it has some, a finding and not a failure;
 * a NOTE that there is nothing to judge when 2 shows no IOKit-tagged region.
 *
 * Status: 0 when the round trips ran and the child answered, whatever it
 * found; 1 when the ping-pong failed or a wait ran out, or when the child
 * gave no answer; 2 on a usage error; 77 on a system other than macOS.
 * Each wait on the queue or on the socket ends after WAIT_MS with a FAIL
 * line naming what was awaited, and the program then returns from main with
 * status 1 after closing its verbs objects in order: no alarm, no signal, no
 * abort. A host name is resolved by getaddrinfo(), which no time-out bounds:
 * give an address.
 *
 * Build. As test_objects.c builds: <infiniband/verbs.h>, the C library, BSD
 * sockets and Mach's VM calls, which are in libSystem, linked anyway: nothing
 * is added. <L> is the tree that rdma-core/macos/import.py made, its
 * library built with the provider linked in (the last lines printed by
 * rdma-core/macos/build-provider.sh say how); <R> is the repository.
 *
 *   clang -std=gnu11 -O2 -g -Wall -Wextra -Wno-sign-compare \
 *     -Wno-unused-parameter -Wno-missing-field-initializers -pthread \
 *     -I<L>/compat/darwin -I<L>/include -I<L> \
 *     <R>/tests/rdmany/sys/macos/fork_check.c -o fork_check \
 *     <L>/build/lib/libibverbs-rdma-anywhere.1.dylib -Wl,-rpath,<L>/build/lib
 *
 * Run. The other host runs rdma-core's ibv_uc_pingpong, unchanged, as the
 * server, with the same -s and -n (the server counts the round trips and
 * receives into a buffer of its own size) and -g as its port needs it; its
 * -c checks the pattern at the end. -p on both when 18515 does not suit.
 *
 *   server:  ibv_uc_pingpong -d <device> [-g <gid index>] -s 4096 -n 1000 -c
 *   client:  ./fork_check -d <device> [-g <gid index>] -s 4096 -n 1000 <server address>
 */

#ifndef __APPLE__

#include <stdio.h>

int main(void)
{
	printf("fork_check: skipped: it reads the address space with Mach's VM calls, which only macOS has\n");
	return 77;
}

#else /* __APPLE__ */

#include <sys/types.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <mach/mach.h>		/* mach_task_self(), kern_return_t, natural_t, VM_PROT_*, VM_INHERIT_* */
#include <mach/mach_error.h>	/* mach_error_string() */
#include <mach/mach_vm.h>	/* mach_vm_region_recurse() */
#include <mach/vm_region.h>	/* struct vm_region_submap_info_64, VM_REGION_SUBMAP_INFO_COUNT_64, SM_* */
#include <mach/vm_statistics.h>	/* VM_MEMORY_IOKIT and the other user tags */

#include <infiniband/verbs.h>

#ifndef VM_MEMORY_IOKIT
#error "<mach/vm_statistics.h> does not define VM_MEMORY_IOKIT"
#endif

#define OK(...)                                                                \
	do {                                                                   \
		printf("ok ");                                                 \
		printf(__VA_ARGS__);                                           \
		printf("\n");                                                  \
	} while (0)

#define WAIT_MS		30000		/* each wait on the queue or on the socket */
#define CHILD_WAIT_MS	5000		/* the wait for the child */
#define RX_DEPTH	500		/* upstream's defaults: receives posted, port, path MTU, service level */
#define IB_PORT		1
#define PP_MTU		IBV_MTU_1024
#define PP_SL		0
#define FILL		0x7b		/* upstream's fill of the buffer */
/*
 * Upstream's client, for -c, sets the byte at each multiple of its page size to i / page_size % sizeof(char),
 * which is 0, and the server's -c checks that byte at each multiple of the server's page size. The two hosts'
 * page sizes may differ (16 KiB on Apple silicon, 4 KiB on most others): a 0 at each multiple of 4096 passes
 * the check of a server whose page size is any multiple of 4096.
 */
#define PATTERN_STRIDE	4096
#define MAX_REGIONS	65536		/* leaf regions per record */
#define MAX_LISTED	4096		/* regions new or changed that are listed and checked in the child */
#define MAX_DEPTH	16		/* submap nesting followed */

enum {
	PP_RECV_WRID = 1,
	PP_SEND_WRID = 2,
};

/* One leaf region of the address space, as mach_vm_region_recurse() describes it. */
struct leaf {
	uint64_t start, size;
	int prot, max_prot;
	unsigned int inherit, tag, object_id, depth;
	unsigned char share, pager, submap;
};

struct regions {
	size_t n;
	struct leaf r[MAX_REGIONS];
};

/* A region of step 2: new (was NULL) or changed since step 1. */
struct listed_region {
	const struct leaf *now;
	const struct leaf *was;
};

/* What the child found at one listed region. */
struct child_line {
	struct leaf r;		/* the child's region that holds the address, when present */
	int present;		/* 1 present, 0 absent, -1 the query failed (kr) */
	int kr;
};

/* The child's answers, in a page shared with the parent. */
struct child_report {
	unsigned int n;		/* lines filled */
	unsigned int done;	/* set last, just before _exit() */
	struct child_line line[MAX_LISTED];
};

static struct regions at_step1, at_step2;	/* static: recording allocates nothing */
static struct listed_region listed[MAX_LISTED];	/* step 2's regions, in address order */
static size_t n_listed;
static struct child_report *report;		/* MAP_SHARED, made before step 1 */

static int64_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static const char *fork_status_name(enum ibv_fork_status s)
{
	switch (s) {
	case IBV_FORK_DISABLED:
		return "IBV_FORK_DISABLED";
	case IBV_FORK_ENABLED:
		return "IBV_FORK_ENABLED";
	case IBV_FORK_UNNEEDED:
		return "IBV_FORK_UNNEEDED";
	}
	return "an unknown status";
}

/* ---- naming what the kernel answers (pure functions: the child uses them) ------------------------------- */

#define TAG(name) { VM_MEMORY_##name, #name }
static const struct {
	unsigned int tag;
	const char *name;
} tag_names[] = {
	TAG(IOKIT),
#ifdef VM_MEMORY_MALLOC
	TAG(MALLOC),
#endif
#ifdef VM_MEMORY_MALLOC_SMALL
	TAG(MALLOC_SMALL),
#endif
#ifdef VM_MEMORY_MALLOC_LARGE
	TAG(MALLOC_LARGE),
#endif
#ifdef VM_MEMORY_MALLOC_HUGE
	TAG(MALLOC_HUGE),
#endif
#ifdef VM_MEMORY_MALLOC_TINY
	TAG(MALLOC_TINY),
#endif
#ifdef VM_MEMORY_MALLOC_NANO
	TAG(MALLOC_NANO),
#endif
#ifdef VM_MEMORY_MALLOC_MEDIUM
	TAG(MALLOC_MEDIUM),
#endif
#ifdef VM_MEMORY_MACH_MSG
	TAG(MACH_MSG),
#endif
#ifdef VM_MEMORY_STACK
	TAG(STACK),
#endif
#ifdef VM_MEMORY_GUARD
	TAG(GUARD),
#endif
#ifdef VM_MEMORY_DYLIB
	TAG(DYLIB),
#endif
#ifdef VM_MEMORY_DYLD
	TAG(DYLD),
#endif
#ifdef VM_MEMORY_DYLD_MALLOC
	TAG(DYLD_MALLOC),
#endif
#ifdef VM_MEMORY_OS_ALLOC_ONCE
	TAG(OS_ALLOC_ONCE),
#endif
#ifdef VM_MEMORY_LIBDISPATCH
	TAG(LIBDISPATCH),
#endif
#ifdef VM_MEMORY_IOSURFACE
	TAG(IOSURFACE),
#endif
#ifdef VM_MEMORY_IOACCELERATOR
	TAG(IOACCELERATOR),
#endif
};

static const char *tag_str(unsigned int tag)
{
	size_t i;

	if (!tag)
		return "none";
	for (i = 0; i < sizeof(tag_names) / sizeof(tag_names[0]); i++)
		if (tag_names[i].tag == tag)
			return tag_names[i].name;
	return "other";
}

static const char *share_str(unsigned int mode)
{
	switch (mode) {
	case SM_COW:
		return "COW";
	case SM_PRIVATE:
		return "PRIVATE";
	case SM_EMPTY:
		return "EMPTY";
	case SM_SHARED:
		return "SHARED";
	case SM_TRUESHARED:
		return "TRUESHARED";
#ifdef SM_PRIVATE_ALIASED
	case SM_PRIVATE_ALIASED:
		return "PRIVATE_ALIASED";
#endif
#ifdef SM_SHARED_ALIASED
	case SM_SHARED_ALIASED:
		return "SHARED_ALIASED";
#endif
#ifdef SM_LARGE_PAGE
	case SM_LARGE_PAGE:
		return "LARGE_PAGE";
#endif
	default:
		return "unknown";
	}
}

static const char *inherit_str(unsigned int inherit)
{
	switch (inherit) {
	case VM_INHERIT_SHARE:
		return "SHARE";
	case VM_INHERIT_COPY:
		return "COPY";
	case VM_INHERIT_NONE:
		return "NONE";
#ifdef VM_INHERIT_DONATE_COPY
	case VM_INHERIT_DONATE_COPY:
		return "DONATE_COPY";
#endif
	default:
		return "unknown";
	}
}

static const char *prot_str(int prot, char s[4])
{
	s[0] = (prot & VM_PROT_READ) ? 'r' : '-';
	s[1] = (prot & VM_PROT_WRITE) ? 'w' : '-';
	s[2] = (prot & VM_PROT_EXECUTE) ? 'x' : '-';
	s[3] = 0;
	return s;
}

/* ---- regions ------------------------------------------------------------------------------------------- */

/*
 * One call of mach_vm_region_recurse() on this task, with struct vm_region_submap_info_64. The fields this
 * program relies on: protection and max_protection; inheritance (VM_INHERIT_*: what fork() does with the
 * region); user_tag (the VM_MEMORY_* tag of the map entry: IOKit's mappings carry VM_MEMORY_IOKIT);
 * share_mode (SM_*); external_pager; is_submap; object_id (a name of the object, not a handle: compared and
 * printed only). Not read: offset, the page counters, ref_count, shadow_depth, behavior, user_wired_count,
 * and the fields later SDKs added (pages_reusable, object_id_full). The count passed in is
 * VM_REGION_SUBMAP_INFO_COUNT_64, the SDK's latest; the kernel fills no more than that. *addr is in and out:
 * the region holding it or the first one above it; *depth is in and out: the deepest submap level to descend
 * to, then the level of the region returned.
 */
static kern_return_t region_query(mach_vm_address_t *addr, mach_vm_size_t *size, natural_t *depth,
				  vm_region_submap_info_data_64_t *info)
{
	mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;

	return mach_vm_region_recurse(mach_task_self(), addr, size, depth, (vm_region_recurse_info_t)info, &count);
}

static void region_fill(struct leaf *r, mach_vm_address_t addr, mach_vm_size_t size, natural_t depth,
			const vm_region_submap_info_data_64_t *info)
{
	r->start = addr;
	r->size = size;
	r->prot = info->protection;
	r->max_prot = info->max_protection;
	r->inherit = info->inheritance;
	r->tag = info->user_tag;
	r->object_id = info->object_id;
	r->depth = depth;
	r->share = info->share_mode;
	r->pager = info->external_pager;
	r->submap = info->is_submap ? 1 : 0;
}

/*
 * The process's leaf regions, in address order: a submap (the shared region, for one) is descended into, so
 * that each entry is a real region; one is kept as a submap only past MAX_DEPTH levels. 0, or -1 after a
 * FAIL line.
 */
static int record_regions(struct regions *rec, const char *when)
{
	mach_vm_address_t addr = 0;
	natural_t depth = 0;

	rec->n = 0;
	for (;;) {
		vm_region_submap_info_data_64_t info;
		mach_vm_address_t pos = addr;	/* where the walk is: the end of the last region recorded */
		mach_vm_size_t size = 0;
		kern_return_t kr = region_query(&addr, &size, &depth, &info);

		if (kr == KERN_INVALID_ADDRESS)
			return 0;		/* no region at or above pos: the end */
		if (kr != KERN_SUCCESS) {
			fprintf(stderr, "FAIL %s: mach_vm_region_recurse() at 0x%llx: %s (%d)\n", when,
				(unsigned long long)pos, mach_error_string(kr), kr);
			return -1;
		}
		if (info.is_submap && depth < MAX_DEPTH) {
			depth++;		/* one level down, from where the walk is */
			if (addr < pos)
				addr = pos;
			continue;
		}
		if (addr + size <= pos) {
			fprintf(stderr, "FAIL %s: the region at 0x%llx ends below 0x%llx, where the walk is\n", when,
				(unsigned long long)addr, (unsigned long long)pos);
			return -1;
		}
		if (addr < pos) {		/* begun below the walk: only its part above is new */
			size -= pos - addr;
			addr = pos;
		}
		if (rec->n == MAX_REGIONS) {
			fprintf(stderr, "FAIL %s: more than %d regions\n", when, MAX_REGIONS);
			return -1;
		}
		region_fill(&rec->r[rec->n++], addr, size, depth, &info);
		if (addr + size < addr)
			return 0;		/* the top of the address space */
		addr += size;
	}
}

/* The region of rec that starts at start, or NULL (rec is in address order). */
static const struct leaf *find_start(const struct regions *rec, uint64_t start)
{
	size_t lo = 0, hi = rec->n;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;

		if (rec->r[mid].start < start)
			lo = mid + 1;
		else if (rec->r[mid].start > start)
			hi = mid;
		else
			return &rec->r[mid];
	}
	return NULL;
}

/*
 * Whether a region that starts where one started at step 1 changed in what decides its fate in fork(): its
 * extent, its protections, its inheritance, its tag, being a submap. The share mode, the object id, the pager
 * flag and the page counters change as memory is touched (an object appears on the first write, a shadow on
 * the first write to a copy) and would list every region the program wrote to: they are printed, not
 * compared.
 */
static int region_changed(const struct leaf *was, const struct leaf *now)
{
	return was->size != now->size || was->prot != now->prot || was->max_prot != now->max_prot ||
	       was->inherit != now->inherit || was->tag != now->tag || was->submap != now->submap;
}

static void print_fields(const struct leaf *r)
{
	char p[4], m[4];

	printf("size 0x%llx prot %s/%s share %s tag %u %s inherit %s submap %u pager %u object 0x%08x depth %u",
	       (unsigned long long)r->size, prot_str(r->prot, p), prot_str(r->max_prot, m), share_str(r->share),
	       r->tag, tag_str(r->tag), inherit_str(r->inherit), (unsigned int)r->submap, (unsigned int)r->pager,
	       r->object_id, r->depth);
}

static void print_listed(const struct listed_region *l)
{
	printf("  %-7s 0x%016llx ", l->was ? "changed" : "new", (unsigned long long)l->now->start);
	print_fields(l->now);
	if (l->was) {
		char p[4], m[4];

		printf(" (was size 0x%llx prot %s/%s inherit %s tag %u)", (unsigned long long)l->was->size,
		       prot_str(l->was->prot, p), prot_str(l->was->max_prot, m), inherit_str(l->was->inherit),
		       l->was->tag);
	}
	printf("\n");
}

/* Step 2: the regions new or changed since step 1, one line each, and the summary. 0, or -1 after a FAIL. */
static int list_changes(void)
{
	unsigned int n_new = 0, n_changed = 0, gone = 0, iokit = 0, none = 0, copy = 0, share = 0, other = 0;
	size_t i;

	printf("# step 2: the regions new or changed since step 1\n");
	n_listed = 0;
	for (i = 0; i < at_step2.n; i++) {
		const struct leaf *now = &at_step2.r[i];
		const struct leaf *was = find_start(&at_step1, now->start);
		struct listed_region *l;

		if (was && !region_changed(was, now))
			continue;
		if (n_listed == MAX_LISTED) {
			fprintf(stderr, "FAIL more than %d regions are new or changed: this program checks at most "
				"that many\n", MAX_LISTED);
			return -1;
		}
		l = &listed[n_listed++];
		l->now = now;
		l->was = was;
		print_listed(l);
		if (was)
			n_changed++;
		else
			n_new++;
		if (now->tag != VM_MEMORY_IOKIT)
			continue;
		iokit++;
		if (now->inherit == VM_INHERIT_NONE)
			none++;
		else if (now->inherit == VM_INHERIT_COPY)
			copy++;
		else if (now->inherit == VM_INHERIT_SHARE)
			share++;
		else
			other++;
	}
	for (i = 0; i < at_step1.n; i++)
		if (!find_start(&at_step2, at_step1.r[i].start))
			gone++;
	OK("step 2: %zu regions (%zu at step 1): %u new and %u changed, listed above, %u gone; tagged "
	   "VM_MEMORY_IOKIT among those listed: %u, inheritance NONE %u, COPY %u, SHARE %u, other %u",
	   at_step2.n, at_step1.n, n_new, n_changed, gone, iokit, none, copy, share, other);
	return 0;
}

/* ---- the child ------------------------------------------------------------------------------------------ */

/*
 * The child's own region holding want, descending into submaps as the walk does: 1 present (l->r filled),
 * 0 absent, -1 the query failed (l->kr). Nothing but queries: the region's memory is not touched.
 */
static int region_holding(uint64_t want, struct child_line *l)
{
	natural_t depth = 0;
	int level;

	for (level = 0; level <= MAX_DEPTH; level++) {
		vm_region_submap_info_data_64_t info;
		mach_vm_address_t addr = want;
		mach_vm_size_t size = 0;

		l->kr = region_query(&addr, &size, &depth, &info);
		if (l->kr == KERN_INVALID_ADDRESS)
			return 0;		/* no region at or above want */
		if (l->kr != KERN_SUCCESS)
			return -1;
		if (addr > want)
			return 0;		/* the first region at or above want begins above it */
		if (info.is_submap && level < MAX_DEPTH) {
			depth++;
			continue;
		}
		region_fill(&l->r, addr, size, depth, &info);
		return 1;
	}
	return -1;
}

/* One line on what the child found at a region of the parent; printf() only. */
static void print_child_line(const struct leaf *parent, const struct child_line *l)
{
	printf("  child   0x%016llx ", (unsigned long long)parent->start);
	if (l->present > 0) {
		printf("present in 0x%016llx ", (unsigned long long)l->r.start);
		print_fields(&l->r);
		printf("\n");
	} else if (!l->present) {
		printf("absent\n");
	} else {
		printf("not known: mach_vm_region_recurse() answered %d\n", l->kr);
	}
}

/*
 * Step 3, the child. It does only this: one query of its own address space at the start of each region
 * listed in step 2, one line per region on stdout, a summary, its answers in the shared report, and
 * _exit(0).
 *
 * It must not read or write any byte of the listed regions. They hold the rings and buffers of the
 * provider's engine, and in one mode a register page that the process writes: a store into that page from a
 * second process is exactly what must not happen, and a read is not known to be safe either. So the child
 * makes no verbs call (the library would reach that memory), does not call exit() (exit handlers would run,
 * the library's among them), and closes no descriptor. Its only calls are mach_vm_region_recurse() on its own
 * task, printf() and fflush() on stdout, and _exit(); the helpers it goes through (region_holding(),
 * region_fill(), print_child_line(), print_fields() and the naming functions) only compute. Its stores go to
 * its own stack, its own copy of this program's static data, stdout's buffer, and the shared report, a
 * mapping of anonymous memory made before step 1 and therefore never among the listed regions.
 *
 * Code that runs in the child before this function is not this program's: fork() runs the pthread_atfork()
 * handlers of the libraries loaded (libSystem's own; this program registers none).
 */
static void __attribute__((noreturn)) child_check(void)
{
	unsigned int present = 0, iokit = 0, iokit_present = 0;
	size_t i;

	for (i = 0; i < n_listed; i++) {
		const struct leaf *r = listed[i].now;
		struct child_line *l = &report->line[i];

		l->present = region_holding(r->start, l);
		report->n = (unsigned int)(i + 1);
		print_child_line(r, l);
		if (l->present > 0)
			present++;
		if (r->tag == VM_MEMORY_IOKIT) {
			iokit++;
			if (l->present > 0)
				iokit_present++;
		}
	}
	printf("  child: %u of the %zu regions present; %u of the %u tagged VM_MEMORY_IOKIT present\n", present,
	       n_listed, iokit_present, iokit);
	fflush(stdout);
	report->done = 1;
	_exit(0);
}

/* Up to CHILD_WAIT_MS for pid: 1 ended (*st), 0 still running, -1 waitpid() failed. */
static int wait_child(pid_t pid, int *st)
{
	int64_t end = now_us() + (int64_t)CHILD_WAIT_MS * 1000;
	struct timespec tick = { 0, 10 * 1000 * 1000 };

	for (;;) {
		pid_t r = waitpid(pid, st, WNOHANG);

		if (r == pid)
			return 1;
		if (r < 0 && errno != EINTR)
			return -1;
		if (now_us() >= end)
			return 0;
		nanosleep(&tick, NULL);
	}
}

static int copied_by_fork(const struct leaf *r)
{
	return r->tag == VM_MEMORY_IOKIT && r->inherit != VM_INHERIT_NONE && r->inherit != VM_INHERIT_SHARE;
}

/* Step 3 and the verdict: 0 when there is an answer (whatever it is), 1 when there is none. */
static int fork_and_check(void)
{
	unsigned int iokit = 0, copied = 0, present = 0, unknown = 0;
	size_t i;
	pid_t pid;
	int st = 0, w;

	for (i = 0; i < n_listed; i++) {
		iokit += listed[i].now->tag == VM_MEMORY_IOKIT;
		copied += copied_by_fork(listed[i].now);
	}
	if (copied) {
		printf("NOTE %u device mappings of the parent would be copied into a child (inheritance neither NONE "
		       "nor SHARE): not forked, since the kernel may make that copy by reading them\n", copied);
		for (i = 0; i < n_listed; i++)
			if (copied_by_fork(listed[i].now))
				print_listed(&listed[i]);
		return 0;
	}

	printf("# step 3: fork(); the child queries its own address space at the %zu regions listed\n", n_listed);
	fflush(stdout);
	fflush(stderr);
	pid = fork();
	if (pid < 0) {
		fprintf(stderr, "FAIL fork(): %s\n", strerror(errno));
		return 1;
	}
	if (!pid)
		child_check();		/* does not return */

	/* The parent prints nothing until the child has ended: the lines do not mix. */
	w = wait_child(pid, &st);
	if (!w) {
		fprintf(stderr, "FAIL the child (pid %d) did not end within %d s; it is left alone, not killed: no "
			"answer\n", (int)pid, CHILD_WAIT_MS / 1000);
		return 1;
	}
	if (w < 0) {
		fprintf(stderr, "FAIL waitpid() on the child (pid %d): %s: no answer\n", (int)pid, strerror(errno));
		return 1;
	}
	if (WIFSIGNALED(st)) {
		fprintf(stderr, "FAIL the child ended on signal %d: no answer\n", WTERMSIG(st));
		return 1;
	}
	if (!WIFEXITED(st) || WEXITSTATUS(st) || report->done != 1 || report->n != n_listed) {
		fprintf(stderr, "FAIL the child ended (wait status 0x%x) without its whole report: no answer\n", st);
		return 1;
	}
	OK("the child ended with status 0 within %d s, its report whole", CHILD_WAIT_MS / 1000);

	for (i = 0; i < n_listed; i++) {
		if (listed[i].now->tag != VM_MEMORY_IOKIT)
			continue;
		if (report->line[i].present > 0)
			present++;
		else if (report->line[i].present < 0)
			unknown++;
	}
	if (!iokit) {
		printf("NOTE no region tagged VM_MEMORY_IOKIT is new or changed since step 1: there is no device "
		       "mapping to judge\n");
		return 0;
	}
	if (unknown) {
		fprintf(stderr, "FAIL the child could not query %u of the %u IOKit-tagged regions: no answer\n",
			unknown, iokit);
		return 1;
	}
	if (!present) {
		OK("no device mapping of the parent exists in the child: a store there would fault");
		return 0;
	}
	printf("NOTE %u device mappings of the parent are present in the child\n", present);
	for (i = 0; i < n_listed; i++)
		if (listed[i].now->tag == VM_MEMORY_IOKIT && report->line[i].present > 0)
			print_child_line(listed[i].now, &report->line[i]);
	return 0;
}

/* ---- the socket ------------------------------------------------------------------------------------------ */

/* 1 when fd is ready for events, 0 when the deadline (now_us()) came first, -1 when poll() failed. */
static int sock_wait(int fd, short events, int64_t deadline)
{
	for (;;) {
		struct pollfd p = { .fd = fd, .events = events };
		int64_t left = (deadline - now_us() + 999) / 1000;
		int n;

		if (left <= 0)
			return 0;
		n = poll(&p, 1, left > INT_MAX ? INT_MAX : (int)left);
		if (n > 0)
			return 1;	/* ready, or an error or hang-up that the read or write then reports */
		if (n < 0 && errno != EINTR)
			return -1;
	}
}

/* A TCP connection to host:port within WAIT_MS, non-blocking: its descriptor, or -1 after a FAIL line. */
static int sock_connect(const char *host, unsigned int port)
{
	struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *res, *t;
	int64_t deadline = now_us() + (int64_t)WAIT_MS * 1000;
	char service[8];
	int fd = -1, err = 0, n;

	snprintf(service, sizeof(service), "%u", port);
	n = getaddrinfo(host, service, &hints, &res);
	if (n) {
		fprintf(stderr, "FAIL %s for %s:%u\n", gai_strerror(n), host, port);
		return -1;
	}
	for (t = res; t; t = t->ai_next) {
		socklen_t len = sizeof(err);
		int one = 1, flags;

		fd = socket(t->ai_family, t->ai_socktype, t->ai_protocol);
		if (fd < 0) {
			err = errno;
			continue;
		}
#ifdef SO_NOSIGPIPE
		/* a write to a closed connection fails with EPIPE instead of raising SIGPIPE */
		setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
		flags = fcntl(fd, F_GETFL);
		if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
			err = errno;
		} else if (!connect(fd, t->ai_addr, t->ai_addrlen)) {
			break;
		} else {
			err = errno;
			if (err == EINPROGRESS) {
				n = sock_wait(fd, POLLOUT, deadline);
				if (!n)
					err = ETIMEDOUT;
				else if (n < 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len))
					err = errno;
				if (!err)
					break;
			}
		}
		close(fd);
		fd = -1;
	}
	freeaddrinfo(res);
	if (fd < 0)
		fprintf(stderr, "FAIL couldn't connect to %s:%u%s: %s\n", host, port,
			err == ETIMEDOUT ? " within 30 s" : "", strerror(err));
	return fd;
}

/* All of buf to fd within WAIT_MS: 0, or 1 after a FAIL line naming what. */
static int sock_write_all(int fd, const void *buf, size_t len, const char *what)
{
	int64_t deadline = now_us() + (int64_t)WAIT_MS * 1000;
	const char *p = buf;

	while (len) {
		int w = sock_wait(fd, POLLOUT, deadline);
		ssize_t n;

		if (w <= 0) {
			if (w)
				fprintf(stderr, "FAIL poll() while sending %s: %s\n", what, strerror(errno));
			else
				fprintf(stderr, "FAIL the socket did not take %s within %d s\n", what, WAIT_MS / 1000);
			return 1;
		}
		n = write(fd, p, len);
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (n <= 0) {
			fprintf(stderr, "FAIL sending %s: %s\n", what, n ? strerror(errno) : "nothing written");
			return 1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

/* All len bytes from fd within WAIT_MS: 0, or 1 after a FAIL line naming what. */
static int sock_read_all(int fd, void *buf, size_t len, const char *what)
{
	int64_t deadline = now_us() + (int64_t)WAIT_MS * 1000;
	char *p = buf;

	while (len) {
		int w = sock_wait(fd, POLLIN, deadline);
		ssize_t n;

		if (w <= 0) {
			if (w)
				fprintf(stderr, "FAIL poll() while waiting for %s: %s\n", what, strerror(errno));
			else
				fprintf(stderr, "FAIL no %s within %d s\n", what, WAIT_MS / 1000);
			return 1;
		}
		n = read(fd, p, len);
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (!n) {
			fprintf(stderr, "FAIL the server closed the connection while %s was awaited\n", what);
			return 1;
		}
		if (n < 0) {
			fprintf(stderr, "FAIL receiving %s: %s\n", what, strerror(errno));
			return 1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

/* ---- upstream's client ------------------------------------------------------------------------------------ */

struct pp {
	struct ibv_context *context;
	struct ibv_pd *pd;
	struct ibv_mr *mr;
	struct ibv_cq *cq;
	struct ibv_qp *qp;
	char *buf;		/* registered: sends leave from it and receives land in it, as upstream's */
	char *expect;		/* what each reply must hold: what the first send carried */
	unsigned int size;
	int send_flags;
	int routs;		/* receives posted */
	int pending;		/* PP_*_WRID still awaited in the current round trip */
	unsigned int rcnt, scnt;
};

struct dest {
	unsigned int lid, qpn, psn;
	union ibv_gid gid;
};

static int hex_digit(char ch)
{
	if (ch >= '0' && ch <= '9')
		return ch - '0';
	if (ch >= 'a' && ch <= 'f')
		return ch - 'a' + 10;
	if (ch >= 'A' && ch <= 'F')
		return ch - 'A' + 10;
	return -1;
}

/*
 * Upstream's gid_to_wire_gid() and wire_gid_to_gid(): it writes the GID as four 32-bit words in big-endian
 * order (htobe32, be32toh), which puts its 16 bytes in the order they are in memory; so do these, byte by
 * byte, without <endian.h>.
 */
static void gid_to_wire(const union ibv_gid *gid, char wire[33])
{
	int i;

	for (i = 0; i < 16; i++)
		snprintf(wire + 2 * i, 3, "%02x", gid->raw[i]);
}

static int wire_to_gid(const char *wire, union ibv_gid *gid)
{
	int i;

	for (i = 0; i < 16; i++) {
		int hi = hex_digit(wire[2 * i]), lo = hex_digit(wire[2 * i + 1]);

		if (hi < 0 || lo < 0)
			return -1;
		gid->raw[i] = (uint8_t)(hi << 4 | lo);
	}
	return 0;
}

/*
 * Upstream's pp_client_exch_dest(): the local address as text, the server's back, then "done" with its
 * terminating zero, at once and before any round trip, as upstream's client sends it: the server reads it
 * before it polls for the first message, so a "done" sent later would stall it. Then the connection is
 * closed, as upstream's client closes it. 0, or 1 after a FAIL line.
 */
static int pp_exchange(const char *server, unsigned int port, const struct dest *my, struct dest *rem)
{
	char msg[sizeof "0000:000000:000000:00000000000000000000000000000000"];
	char gid[33];
	int fd, ret = 1;

	fd = sock_connect(server, port);
	if (fd < 0)
		return 1;
	gid_to_wire(&my->gid, gid);
	snprintf(msg, sizeof(msg), "%04x:%06x:%06x:%s", my->lid, my->qpn, my->psn, gid);
	if (sock_write_all(fd, msg, sizeof(msg), "the local address") ||
	    sock_read_all(fd, msg, sizeof(msg), "address from the server") ||
	    sock_write_all(fd, "done", sizeof("done"), "\"done\""))
		goto out;
	msg[sizeof(msg) - 1] = 0;
	if (sscanf(msg, "%x:%x:%x:%32s", &rem->lid, &rem->qpn, &rem->psn, gid) != 4 || strlen(gid) != 32 ||
	    wire_to_gid(gid, &rem->gid)) {
		fprintf(stderr, "FAIL the server's address is not LID:QPN:PSN:GID: %s\n", msg);
		goto out;
	}
	ret = 0;
out:
	close(fd);
	return ret;
}

/* Upstream's pp_init_ctx() from ibv_open_device() on (the buffer is made already): 0, or 1 after a FAIL
 * line; what was made stays in c for pp_close(). */
static int pp_open(struct pp *c, struct ibv_device *dev)
{
	struct ibv_qp_init_attr init_attr;
	struct ibv_qp_attr attr;

	c->send_flags = IBV_SEND_SIGNALED;
	c->context = ibv_open_device(dev);
	if (!c->context) {
		fprintf(stderr, "FAIL couldn't get context for %s\n", ibv_get_device_name(dev));
		return 1;
	}
	c->pd = ibv_alloc_pd(c->context);
	if (!c->pd) {
		fprintf(stderr, "FAIL couldn't allocate PD\n");
		return 1;
	}
	c->mr = ibv_reg_mr(c->pd, c->buf, c->size, IBV_ACCESS_LOCAL_WRITE);
	if (!c->mr) {
		fprintf(stderr, "FAIL couldn't register MR\n");
		return 1;
	}
	c->cq = ibv_create_cq(c->context, RX_DEPTH + 1, NULL, NULL, 0);
	if (!c->cq) {
		fprintf(stderr, "FAIL couldn't create CQ\n");
		return 1;
	}
	memset(&init_attr, 0, sizeof(init_attr));
	init_attr.send_cq = c->cq;
	init_attr.recv_cq = c->cq;
	init_attr.cap.max_send_wr = 1;
	init_attr.cap.max_recv_wr = RX_DEPTH;
	init_attr.cap.max_send_sge = 1;
	init_attr.cap.max_recv_sge = 1;
	init_attr.qp_type = IBV_QPT_UC;
	c->qp = ibv_create_qp(c->pd, &init_attr);
	if (!c->qp) {
		fprintf(stderr, "FAIL couldn't create QP\n");
		return 1;
	}
	(void)ibv_query_qp(c->qp, &attr, IBV_QP_CAP, &init_attr);	/* unchecked, as upstream */
	if (init_attr.cap.max_inline_data >= c->size)
		c->send_flags |= IBV_SEND_INLINE;

	{
		struct ibv_qp_attr init = {
			.qp_state	 = IBV_QPS_INIT,
			.pkey_index	 = 0,
			.port_num	 = IB_PORT,
			.qp_access_flags = 0,
		};

		if (ibv_modify_qp(c->qp, &init, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT |
				  IBV_QP_ACCESS_FLAGS)) {
			fprintf(stderr, "FAIL failed to modify QP to INIT\n");
			return 1;
		}
	}
	return 0;
}

/* Upstream's pp_close_ctx(), in its order, each object only if it was made: 0, or 1 at the first failure. */
static int pp_close(struct pp *c)
{
	if (c->qp && ibv_destroy_qp(c->qp)) {
		fprintf(stderr, "FAIL couldn't destroy QP\n");
		return 1;
	}
	c->qp = NULL;
	if (c->cq && ibv_destroy_cq(c->cq)) {
		fprintf(stderr, "FAIL couldn't destroy CQ\n");
		return 1;
	}
	c->cq = NULL;
	if (c->mr && ibv_dereg_mr(c->mr)) {
		fprintf(stderr, "FAIL couldn't deregister MR\n");
		return 1;
	}
	c->mr = NULL;
	if (c->pd && ibv_dealloc_pd(c->pd)) {
		fprintf(stderr, "FAIL couldn't deallocate PD\n");
		return 1;
	}
	c->pd = NULL;
	if (c->context && ibv_close_device(c->context)) {
		fprintf(stderr, "FAIL couldn't release context\n");
		return 1;
	}
	c->context = NULL;
	return 0;
}

/* Upstream's pp_connect_ctx(): RTR then RTS, with its attributes and masks. 0, or 1 after a FAIL line. */
static int pp_connect(struct pp *c, unsigned int my_psn, const struct dest *dest, int sgid_idx)
{
	struct ibv_qp_attr attr = {
		.qp_state	= IBV_QPS_RTR,
		.path_mtu	= PP_MTU,
		.dest_qp_num	= dest->qpn,
		.rq_psn		= dest->psn,
		.ah_attr	= {
			.is_global	= 0,
			.dlid		= dest->lid,
			.sl		= PP_SL,
			.src_path_bits	= 0,
			.port_num	= IB_PORT,
		},
	};

	if (dest->gid.global.interface_id) {
		attr.ah_attr.is_global = 1;
		attr.ah_attr.grh.hop_limit = 1;
		attr.ah_attr.grh.dgid = dest->gid;
		attr.ah_attr.grh.sgid_index = sgid_idx;	/* as upstream: -1 without -g */
	}
	if (ibv_modify_qp(c->qp, &attr, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
			  IBV_QP_RQ_PSN)) {
		fprintf(stderr, "FAIL failed to modify QP to RTR\n");
		return 1;
	}
	attr.qp_state = IBV_QPS_RTS;
	attr.sq_psn = my_psn;
	if (ibv_modify_qp(c->qp, &attr, IBV_QP_STATE | IBV_QP_SQ_PSN)) {
		fprintf(stderr, "FAIL failed to modify QP to RTS\n");
		return 1;
	}
	return 0;
}

/* Upstream's pp_post_recv(): the number of receives posted. */
static int pp_post_recv(struct pp *c, int n)
{
	struct ibv_sge list = {
		.addr	= (uintptr_t)c->buf,
		.length = c->size,
		.lkey	= c->mr->lkey,
	};
	struct ibv_recv_wr wr = {
		.wr_id	 = PP_RECV_WRID,
		.sg_list = &list,
		.num_sge = 1,
	};
	struct ibv_recv_wr *bad_wr;
	int i;

	for (i = 0; i < n; ++i)
		if (ibv_post_recv(c->qp, &wr, &bad_wr))
			break;
	return i;
}

/* Upstream's pp_post_send(), and the round trip's two completions awaited. 0, or 1 after a FAIL line. */
static int pp_send(struct pp *c)
{
	struct ibv_sge list = {
		.addr	= (uintptr_t)c->buf,
		.length = c->size,
		.lkey	= c->mr->lkey,
	};
	struct ibv_send_wr wr = {
		.wr_id	    = PP_SEND_WRID,
		.sg_list    = &list,
		.num_sge    = 1,
		.opcode     = IBV_WR_SEND,
		.send_flags = c->send_flags,
	};
	struct ibv_send_wr *bad_wr;

	if (ibv_post_send(c->qp, &wr, &bad_wr)) {
		fprintf(stderr, "FAIL couldn't post send (round trip %u)\n", c->scnt + 1);
		return 1;
	}
	c->pending = PP_RECV_WRID | PP_SEND_WRID;
	return 0;
}

static const char *awaited(int pending)
{
	switch (pending) {
	case PP_RECV_WRID | PP_SEND_WRID:
		return "the send's completion and the server's reply";
	case PP_SEND_WRID:
		return "the send's completion";
	case PP_RECV_WRID:
		return "the server's reply";
	default:
		return "nothing";
	}
}

/* Completions, busy polling as upstream's client polls without -e: n > 0, 0 after WAIT_MS, < 0 failed. */
static int pp_poll(struct pp *c, struct ibv_wc *wc, int max)
{
	int64_t end = now_us() + (int64_t)WAIT_MS * 1000;
	unsigned int spins = 0;

	for (;;) {
		int ne = ibv_poll_cq(c->cq, max, wc);

		if (ne)
			return ne;
		if (!(++spins & 1023) && now_us() >= end)
			return 0;
	}
}

/*
 * A reply must be what was sent, all of it: the server sends back the message it received. Upstream's -c
 * checks the byte at the start of each page only, which PATTERN_STRIDE sets to 0. 0, or 1 after a FAIL line.
 */
static int pp_check(const struct pp *c, const struct ibv_wc *wc)
{
	unsigned int i;

	if (wc->byte_len != c->size) {
		fprintf(stderr, "FAIL round trip %u: a reply of %u bytes, where %u were sent\n", c->rcnt + 1,
			wc->byte_len, c->size);
		return 1;
	}
	if (!memcmp(c->buf, c->expect, c->size))
		return 0;
	for (i = 0; i < c->size && c->buf[i] == c->expect[i]; i++)
		;
	fprintf(stderr, "FAIL round trip %u: byte %u of the reply is 0x%02x, where 0x%02x was sent\n", c->rcnt + 1,
		i, (unsigned char)c->buf[i], (unsigned char)c->expect[i]);
	return 1;
}

/*
 * Upstream's ping-pong loop, up to target round trips in all: a send is posted once the round trip before has
 * both its completions, receives are posted again when one is left, each reply is checked. Between two calls
 * nothing is in flight. 0, or 1 after a FAIL line.
 */
static int pp_run(struct pp *c, unsigned int target)
{
	while (c->rcnt < target || c->scnt < target) {
		struct ibv_wc wc[2];
		int ne, i;

		if (c->scnt < target && !c->pending && pp_send(c))
			return 1;
		ne = pp_poll(c, wc, 2);
		if (ne < 0) {
			fprintf(stderr, "FAIL poll CQ failed %d\n", ne);
			return 1;
		}
		if (!ne) {
			fprintf(stderr, "FAIL no completion within %d s: waiting for %s of round trip %u\n",
				WAIT_MS / 1000, awaited(c->pending), c->rcnt + 1);
			return 1;
		}
		for (i = 0; i < ne; ++i) {
			if (wc[i].status != IBV_WC_SUCCESS) {
				fprintf(stderr, "FAIL failed status %s (%d) for wr_id %d\n",
					ibv_wc_status_str(wc[i].status), (int)wc[i].status, (int)wc[i].wr_id);
				return 1;
			}
			switch ((int)wc[i].wr_id) {
			case PP_SEND_WRID:
				++c->scnt;
				break;
			case PP_RECV_WRID:
				if (--c->routs <= 1) {
					c->routs += pp_post_recv(c, RX_DEPTH - c->routs);
					if (c->routs < RX_DEPTH) {
						fprintf(stderr, "FAIL couldn't post receive (%d)\n", c->routs);
						return 1;
					}
				}
				if (pp_check(c, &wc[i]))
					return 1;
				++c->rcnt;
				break;
			default:
				fprintf(stderr, "FAIL completion for unknown wr_id %d\n", (int)wc[i].wr_id);
				return 1;
			}
			c->pending &= ~(int)wc[i].wr_id;
			if (c->scnt < target && !c->pending && pp_send(c))
				return 1;
		}
	}
	return 0;
}

/* ---- main -------------------------------------------------------------------------------------------------- */

static int parse_uint(const char *s, unsigned long min, unsigned long max, unsigned int *out)
{
	unsigned long v;
	char *end;

	errno = 0;
	v = strtoul(s, &end, 0);
	if (errno || end == s || *end || v < min || v > max)
		return 1;
	*out = (unsigned int)v;
	return 0;
}

static void usage(const char *argv0)
{
	fprintf(stderr, "usage: %s -d <device> [-p <tcp port>] [-s <size>] [-n <round trips, at least 2>] "
		"[-g <gid index>] <server address>\n", argv0);
}

int main(int argc, char **argv)
{
	struct ibv_device **list = NULL, *dev;
	struct ibv_port_attr portinfo;
	struct pp c = { 0 };
	struct dest my = { 0 }, rem = { 0 };
	const char *devname = NULL, *server;
	unsigned int port = 18515, size = 4096, iters = 1000, half, g = 0, i;
	int gidx = -1, bad = 0, fork_ret = 0, child_status, status = 1, opened, opt;
	enum ibv_fork_status fork_status = IBV_FORK_DISABLED;
	char text[INET6_ADDRSTRLEN];
	long page_size;
	int64_t t0;
	void *mem;

	while ((opt = getopt(argc, argv, "d:p:s:n:g:")) != -1) {
		switch (opt) {
		case 'd':
			devname = optarg;
			break;
		case 'p':
			bad |= parse_uint(optarg, 1, 65535, &port);
			break;
		case 's':
			bad |= parse_uint(optarg, 1, 1ul << 30, &size);
			break;
		case 'n':
			bad |= parse_uint(optarg, 2, 1ul << 30, &iters);
			break;
		case 'g':
			bad |= parse_uint(optarg, 0, 255, &g);
			gidx = (int)g;
			break;
		default:
			bad = 1;
		}
	}
	if (bad || !devname || optind != argc - 1) {
		usage(argv[0]);
		return 2;
	}
	server = argv[optind];

	srand48(getpid() * time(NULL));
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGCHLD, SIG_DFL);	/* an inherited SIG_IGN would have the child reaped unseen */
	printf("# fork_check: what a child of fork() inherits of the mappings made for a connected queue pair\n");

	/* This program's own memory is made before step 1, so that the regions new at step 2 are not its own. */
	page_size = sysconf(_SC_PAGESIZE);
	c.size = size;
	if (page_size <= 0 || posix_memalign(&mem, (size_t)page_size, size)) {
		fprintf(stderr, "FAIL couldn't allocate work buf\n");
		return 1;
	}
	c.buf = mem;
	c.expect = malloc(size);
	if (!c.expect) {
		fprintf(stderr, "FAIL couldn't allocate the copy of what is sent\n");
		goto out;
	}
	memset(c.buf, FILL, size);
	for (i = 0; i < size; i += PATTERN_STRIDE)
		c.buf[i] = 0;
	memcpy(c.expect, c.buf, size);
	report = mmap(NULL, sizeof(*report), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (report == MAP_FAILED) {
		report = NULL;
		fprintf(stderr, "FAIL mmap() of the report shared with the child: %s\n", strerror(errno));
		goto out;
	}
	if (minherit(report, sizeof(*report), VM_INHERIT_SHARE)) {
		fprintf(stderr, "FAIL minherit(VM_INHERIT_SHARE) on the report shared with the child: %s\n",
			strerror(errno));
		goto out;
	}
	memset(report, 0, sizeof(*report));

	/* Step 1. ibv_fork_init() first among the verbs calls, after the record so that what it maps is seen. */
	if (record_regions(&at_step1, "step 1"))
		goto out;
	fork_ret = ibv_fork_init();
	fork_status = ibv_is_fork_initialized();
	OK("step 1: %zu regions recorded before any verbs call", at_step1.n);

	list = ibv_get_device_list(NULL);
	if (!list) {
		fprintf(stderr, "FAIL failed to get IB devices list: %s\n", strerror(errno));
		goto out;
	}
	for (i = 0; list[i]; i++)
		if (!strcmp(ibv_get_device_name(list[i]), devname))
			break;
	dev = list[i];
	if (!dev) {
		fprintf(stderr, "FAIL IB device %s not found\n", devname);
		goto out;
	}
	if (pp_open(&c, dev))
		goto out;
	c.routs = pp_post_recv(&c, RX_DEPTH);
	if (c.routs < RX_DEPTH) {
		fprintf(stderr, "FAIL couldn't post receive (%d)\n", c.routs);
		goto out;
	}
	if (ibv_query_port(c.context, IB_PORT, &portinfo)) {
		fprintf(stderr, "FAIL couldn't get port info\n");
		goto out;
	}
	my.lid = portinfo.lid;
	if (portinfo.link_layer != IBV_LINK_LAYER_ETHERNET && !my.lid) {
		fprintf(stderr, "FAIL couldn't get local LID\n");
		goto out;
	}
	if (gidx >= 0 && ibv_query_gid(c.context, IB_PORT, gidx, &my.gid)) {
		fprintf(stderr, "FAIL can't read sgid of index %d\n", gidx);
		goto out;
	}
	my.qpn = c.qp->qp_num;
	my.psn = lrand48() & 0xffffff;
	inet_ntop(AF_INET6, &my.gid, text, sizeof(text));
	printf("  local address:  LID 0x%04x, QPN 0x%06x, PSN 0x%06x, GID %s\n", my.lid, my.qpn, my.psn, text);
	if (pp_exchange(server, port, &my, &rem))
		goto out;
	inet_ntop(AF_INET6, &rem.gid, text, sizeof(text));
	printf("  remote address: LID 0x%04x, QPN 0x%06x, PSN 0x%06x, GID %s\n", rem.lid, rem.qpn, rem.psn, text);
	if (pp_connect(&c, my.psn, &rem, gidx))
		goto out;
	OK("queue pair ready to send: UC, port %d, MTU 1024, %d receives posted, %s sends", IB_PORT, RX_DEPTH,
	   (c.send_flags & IBV_SEND_INLINE) ? "inline" : "non-inline");

	half = iters / 2;
	t0 = now_us();
	if (pp_run(&c, half))
		goto out;
	OK("first half: %u round trips of %u bytes, each reply what was sent; %.2f usec each", half, size,
	   (double)(now_us() - t0) / half);

	/* Step 2. */
	if (record_regions(&at_step2, "step 2") || list_changes())
		goto out;
	printf("# ibv_fork_init(), called before any other verbs call, returned %d: %s\n", fork_ret,
	       fork_ret ? strerror(fork_ret) : "success");
	printf("# ibv_is_fork_initialized(), asked just after it, said %s\n", fork_status_name(fork_status));

	/* Step 3, and the verdict. FORK_CHECK_NO_FORK=1: stop after the list of step 2, for a first run that
	 * only shows what the mappings are before anything is forked. */
	if (getenv("FORK_CHECK_NO_FORK")) {
		printf("# step 3 skipped (FORK_CHECK_NO_FORK is set): nothing is forked\n");
		child_status = 0;
	} else {
		child_status = fork_and_check();
	}

	/* Step 4. */
	t0 = now_us();
	if (pp_run(&c, iters))
		goto out;
	OK("second half: %u round trips, %u in all, each reply what was sent; %.2f usec each", iters - half, iters,
	   (double)(now_us() - t0) / (iters - half));
	status = child_status;
out:
	opened = c.context != NULL;
	if (pp_close(&c))
		status = 1;
	else if (opened)
		OK("closed in upstream's order: queue pair, completion queue, memory region, protection domain, "
		   "device");
	if (list)
		ibv_free_device_list(list);
	if (report)
		munmap(report, sizeof(*report));
	free(c.expect);
	free(c.buf);
	return status;
}

#endif /* __APPLE__ */
