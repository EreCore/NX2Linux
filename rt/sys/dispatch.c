/* SPDX-License-Identifier: GPL-2.0-or-later
 * The system call dispatcher. aarch64 Linux and LKL both use the generic
 * system call table (asm-generic/unistd.h), and guest pointers are valid
 * kernel pointers (one address space), so everything the runtime does not
 * own is passed to LKL unchanged.
 *
 * Owned by the runtime: memory, threads/processes, futexes, signals' frames,
 * time (the host clock plus synchronisation), randomness, and the few places
 * where LKL's answer describes LKL rather than the guest (uname machine,
 * /proc/self/exe, CPU affinity).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>

#include "../rt.h"
#include "../sync/sync.h"
#include "../elf/rewrite.h"
#include "nx2diag.h"
#include "nx2kernel.h"

/* generic syscall numbers */
enum {
	SYS_getcwd = 17, SYS_ioctl = 29, SYS_readlinkat = 78, SYS_exit = 93, SYS_exit_group = 94,
	SYS_set_tid_address = 96, SYS_futex = 98, SYS_set_robust_list = 99, SYS_nanosleep = 101,
	SYS_clock_gettime = 113, SYS_clock_getres = 114, SYS_clock_nanosleep = 115,
	SYS_sched_setaffinity = 122, SYS_sched_getaffinity = 123, SYS_sched_yield = 124,
	SYS_rt_sigreturn = 139, SYS_uname = 160, SYS_getcpu = 168, SYS_gettimeofday = 169,
	SYS_brk = 214, SYS_munmap = 215, SYS_mremap = 216, SYS_clone = 220, SYS_execve = 221,
	SYS_mmap = 222, SYS_mprotect = 226, SYS_msync = 227, SYS_mlock = 228, SYS_munlock = 229,
	SYS_mlockall = 230, SYS_munlockall = 231, SYS_mincore = 232, SYS_madvise = 233,
	SYS_getrandom = 278, SYS_membarrier = 283, SYS_rseq = 293, SYS_clone3 = 435,
	SYS_execveat = 281, SYS_pkey_mprotect = 288, SYS_openat = 56, SYS_openat2 = 437,
	SYS_open_by_handle_at = 265, SYS_fcntl = 25,
};

#define NX2_SYS_TRAP_MARK 0xd503201fu   /* svc veneers end with a NOP at V+20 */

static const char *trap_name(uint32_t insn)
{
	if ((insn & 0xffe0001fu) == 0xd4200000u)
		return "brk";
	if ((insn & 0xff000000u) == 0xd4000000u)
		return "hvc/smc/hlt";
	return "privileged system register";
}

/* The guest thread's pc after the svc (or of the trap), from its veneer. */
static uint64_t site_pc(struct nx2_frame *f)
{
	uint32_t b;
	memcpy(&b, (void *)(f->resume + 4), 4);
	return nx2_dec_b_target(f->resume + 4, b);
}

static long now_time(int clk, uint64_t *ts)
{
	/* CLOCK_REALTIME(0), CLOCK_MONOTONIC(1), PROCESS/THREAD_CPUTIME (2,3),
	 * MONOTONIC_RAW(4), REALTIME_COARSE(5), MONOTONIC_COARSE(6), BOOTTIME(7) */
	uint64_t ns;
	switch (clk) {
	case 0: case 5: case 8: case 11:
		ns = (uint64_t)nx2k_wall_ns();
		break;
	case 1: case 4: case 6: case 7: case 9:
		ns = nx2k_mono_ns();   /* the kernel's time base (timerfd, DRM, evdev) */
		break;
	case 2: case 3:
		ns = nx2h_thread_cpu_ns(nx2h_thread_self());
		break;
	default:
		return -NX2_EINVAL;
	}
	ts[0] = ns / 1000000000ULL;
	ts[1] = ns % 1000000000ULL;
	return 0;
}

static long do_uname(long *a)
{
	long r = lkl_syscall(SYS_uname, a);
	if (r == 0) {
		char *u = (char *)a[0];   /* struct utsname: 6 x 65 bytes */
		strcpy(u + 4 * 65, "aarch64");
	}
	return r;
}

static long do_readlinkat(struct nx2_thread *t, long *a)
{
	const char *path = (const char *)a[1];
	if (path && (!strcmp(path, "/proc/self/exe") || !strcmp(path, "/proc/thread-self/exe"))) {
		size_t n = strlen(t->proc->exe);
		if (n > (size_t)a[3])
			n = (size_t)a[3];
		memcpy((void *)a[2], t->proc->exe, n);
		return (long)n;
	}
	return lkl_syscall(SYS_readlinkat, a);
}

static long sched_affinity(long *a)
{
	uint64_t mask = (1ULL << nx2h_info()->cores) - 1;
	size_t len = (size_t)a[1];
	if (len < 8)
		return -NX2_EINVAL;
	memset((void *)a[2], 0, len);
	memcpy((void *)a[2], &mask, 8);
	return 8;
}

/* aarch64 encodes four open flags differently from asm-generic, which LKL
 * uses: O_DIRECTORY 0x4000/0x10000, O_NOFOLLOW 0x8000/0x20000,
 * O_DIRECT 0x10000/0x4000, O_LARGEFILE 0x20000/0x8000. */
static long oflags_to_kernel(long f)
{
	long r = f & ~0x3c000L;
	if (f & 0x4000) r |= 0x10000;
	if (f & 0x8000) r |= 0x20000;
	if (f & 0x10000) r |= 0x4000;
	if (f & 0x20000) r |= 0x8000;
	return r;
}
static long oflags_to_guest(long f)
{
	long r = f & ~0x3c000L;
	if (f & 0x10000) r |= 0x4000;
	if (f & 0x20000) r |= 0x8000;
	if (f & 0x4000) r |= 0x10000;
	if (f & 0x8000) r |= 0x20000;
	return r;
}

int nx2_trace;

/* ---- system calls that park (share.c) ----
 * A process taking turns in memory with fork relatives lets another one in
 * while it blocks here. The kernel works on bounce buffers meanwhile; the
 * guest's memory is read before parking and written after the process is in
 * place again. */
#define PARK_MAX (256 * 1024)

static int parks(long nr)
{
	switch (nr) {
	case 63: case 64: case 65: case 66: case 67: case 68:   /* read write readv writev pread64 pwrite64 */
	case 72: case 73:                                       /* pselect6 ppoll */
	case 95: case 260:                                      /* waitid wait4 */
	case 101: case 115:                                     /* nanosleep clock_nanosleep */
	case 133:                                               /* rt_sigsuspend */
	case 22: case 441:                                      /* epoll_pwait epoll_pwait2 */
		return 1;
	}
	return 0;
}

struct kiov { void *base; size_t len; };

/* ---- fork in a multi-threaded process (process.c): the other threads
 * stop at the boundary of a system call and wait here ---- */
static void gate(struct nx2_thread *t)
{
	struct nx2_proc *p = t->proc;
	if (!__atomic_load_n(&p->quiesce, __ATOMIC_ACQUIRE) || p->quiescer == t)
		return;
	uint32_t was = t->qstate;
	__atomic_store_n(&t->qstate, Q_GATED, __ATOMIC_RELEASE);
	if (p->share && p->stash)
		nx2_share_want(p);   /* swapped out (share.c): ask for a turn */
	while (__atomic_load_n(&p->quiesce, __ATOMIC_ACQUIRE))
		nx2h_wait_on_address(&p->quiesce, 1, 100000000LL);
	__atomic_store_n(&t->qstate, was, __ATOMIC_RELEASE);
}

int nx2_quiesce(struct nx2_proc *p, struct nx2_thread *self, uint64_t timeout_ns)
{
	p->quiescer = self;
	__atomic_store_n(&p->quiesce, 1, __ATOMIC_RELEASE);
	uint64_t t0 = nx2h_monotonic_ns();
	for (;;) {
		int busy = 0;
		nx2_mutex_lock((struct nx2_mutex *)p->lock);
		for (struct nx2_thread *o = p->threads; o; o = o->next_in_proc) {
			uint32_t s = __atomic_load_n(&o->qstate, __ATOMIC_ACQUIRE);
			if (o != self && (s == Q_USER || s == Q_UNSAFE))
				busy++;
		}
		nx2_mutex_unlock((struct nx2_mutex *)p->lock);
		if (!busy)
			return 0;
		if (nx2h_monotonic_ns() - t0 > timeout_ns) {
			NX2_LOGW(PROC, 8005, "pid %d: %d thread(s) did not reach a system call in %.1f s: fork saves only the calling stack",
				 p->pid, busy, timeout_ns / 1e9);
			nx2_unquiesce(p);
			return -1;
		}
		nx2h_sleep_ns(200000);
	}
}

int nx2_try_quiesce(struct nx2_proc *p)
{
	p->quiescer = NULL;
	__atomic_store_n(&p->quiesce, 1, __ATOMIC_SEQ_CST);
	int busy = 0;
	nx2_mutex_lock((struct nx2_mutex *)p->lock);
	for (struct nx2_thread *o = p->threads; o && !busy; o = o->next_in_proc) {
		uint32_t s = __atomic_load_n(&o->qstate, __ATOMIC_SEQ_CST);
		busy = s == Q_USER || s == Q_UNSAFE;
	}
	nx2_mutex_unlock((struct nx2_mutex *)p->lock);
	if (busy) {
		nx2_unquiesce(p);
		return -1;
	}
	return 0;
}

void nx2_unquiesce(struct nx2_proc *p)
{
	__atomic_store_n(&p->quiesce, 0, __ATOMIC_RELEASE);
	p->quiescer = NULL;
	nx2h_wake_address(&p->quiesce, 1 << 30);
}

/* mode 0: share.c parking; mode 1: a thread of a multi-threaded process
 * (bounce buffers, so a fork elsewhere in it can go on meanwhile) */
static long parked_call(struct nx2_thread *t, long nr, long *a, int mode)
{
	struct nx2_proc *p = t->proc;
	long b[6] = { a[0], a[1], a[2], a[3], a[4], a[5] };
	char *buf = NULL;
	size_t n = 0;
	uint64_t ts[2], ts2[2], mask[16], sigarg[2];
	char sets[3][128], ru[144], info[128];
	struct { int32_t fd; int16_t ev, rev; } *pfd = NULL;
	long r;

	switch (nr) {
	case 63: case 67: case 64: case 68:   /* read/pread64, write/pwrite64 */
		n = (size_t)a[2] < PARK_MAX ? (size_t)a[2] : PARK_MAX;
		buf = malloc(n ? n : 1);
		if (!buf)
			return -NX2_ENOMEM;
		if (nr == 64 || nr == 68)
			memcpy(buf, (void *)a[1], n);
		b[1] = (long)buf;
		b[2] = (long)n;
		break;
	case 65: case 66: {   /* readv, writev: through one buffer */
		struct kiov *iov = (struct kiov *)a[1];
		long cnt = a[2];
		if (cnt < 0 || cnt > 1024)
			return -NX2_EINVAL;
		for (long i = 0; i < cnt && n < PARK_MAX; i++)
			n += iov[i].len < PARK_MAX - n ? iov[i].len : PARK_MAX - n;
		buf = malloc(n ? n : 1);
		if (!buf)
			return -NX2_ENOMEM;
		if (nr == 66) {
			size_t o = 0;
			for (long i = 0; i < cnt && o < n; i++) {
				size_t l = iov[i].len < n - o ? iov[i].len : n - o;
				memcpy(buf + o, iov[i].base, l);
				o += l;
			}
		}
		nr = nr == 65 ? 63 : 64;   /* as read/write of the gathered bytes */
		b[1] = (long)buf;
		b[2] = (long)n;
		break;
	}
	case 72: {   /* pselect6(n, in, out, ex, ts, sig) */
		size_t sb = (size_t)((a[0] + 63) / 64) * 8;
		if (a[0] < 0 || sb > sizeof(sets[0]))
			return -NX2_EINVAL;
		for (int i = 0; i < 3; i++)
			if (a[1 + i]) {
				memcpy(sets[i], (void *)a[1 + i], sb);
				b[1 + i] = (long)sets[i];
			}
		if (a[4]) {
			memcpy(ts, (void *)a[4], 16);
			b[4] = (long)ts;
		}
		if (a[5]) {
			memcpy(sigarg, (void *)a[5], 16);
			if (sigarg[0]) {
				memcpy(mask, (void *)sigarg[0], 8);
				sigarg[0] = (uint64_t)mask;
			}
			b[5] = (long)sigarg;
		}
		break;
	}
	case 73:   /* ppoll(fds, nfds, ts, mask, size) */
		if ((uint64_t)a[1] > 4096)
			return -NX2_EINVAL;
		pfd = malloc((size_t)a[1] * 8 + 8);
		if (!pfd)
			return -NX2_ENOMEM;
		memcpy(pfd, (void *)a[0], (size_t)a[1] * 8);
		b[0] = (long)pfd;
		if (a[2]) {
			memcpy(ts, (void *)a[2], 16);
			b[2] = (long)ts;
		}
		if (a[3]) {
			memcpy(mask, (void *)a[3], 8);
			b[3] = (long)mask;
		}
		break;
	case 95:   /* waitid(type, id, info, options, ru) */
		if (a[2]) b[2] = (long)info;
		if (a[4]) b[4] = (long)ru;
		break;
	case 260:   /* wait4(pid, status, options, ru) */
		if (a[1]) b[1] = (long)mask;
		if (a[3]) b[3] = (long)ru;
		break;
	case 101:   /* nanosleep(req, rem) */
		memcpy(ts, (void *)a[0], 16);
		b[0] = (long)ts;
		if (a[1]) b[1] = (long)ts2;
		break;
	case 115:   /* clock_nanosleep(clk, flags, req, rem) */
		memcpy(ts, (void *)a[2], 16);
		b[2] = (long)ts;
		if (a[3]) b[3] = (long)ts2;
		break;
	case 133:   /* rt_sigsuspend(mask, size) */
		memcpy(mask, (void *)a[0], 8);
		b[0] = (long)mask;
		break;
	case 22: case 441:   /* epoll_pwait(fd, events, max, timeout, mask, size), epoll_pwait2: timeout = timespec* */
		if (a[2] <= 0 || a[2] > 4096)
			return -NX2_EINVAL;
		n = (size_t)a[2] * 16;   /* struct epoll_event on arm64: u32 + u64, 16 bytes */
		buf = malloc(n);
		if (!buf)
			return -NX2_ENOMEM;
		b[1] = (long)buf;
		if (nr == 441 && a[3]) {
			memcpy(ts, (void *)a[3], 16);
			b[3] = (long)ts;
		}
		if (a[4]) {
			memcpy(mask, (void *)a[4], 8);
			b[4] = (long)mask;
		}
		break;
	}

	if (mode == 0) {
		nx2_share_park(p);
		r = lkl_syscall(nr, b);
		nx2_share_unpark(p);
	} else {
		__atomic_store_n(&t->qstate, Q_SAFE, __ATOMIC_RELEASE);
		r = lkl_syscall(nr, b);
		__atomic_store_n(&t->qstate, Q_UNSAFE, __ATOMIC_RELEASE);
		gate(t);   /* the memory is the process's own again before the copy back */
	}

	switch (nr) {
	case 63: case 67:
		if (r > 0) {
			if (t->cur_nr == 65) {   /* readv: scatter */
				struct kiov *iov = (struct kiov *)a[1];
				size_t o = 0;
				for (long i = 0; i < a[2] && o < (size_t)r; i++) {
					size_t l = iov[i].len < (size_t)r - o ? iov[i].len : (size_t)r - o;
					memcpy(iov[i].base, buf + o, l);
					o += l;
				}
			} else {
				memcpy((void *)a[1], buf, (size_t)r);
			}
		}
		break;
	case 72:
		if (r >= 0)
			for (int i = 0; i < 3; i++)
				if (a[1 + i])
					memcpy((void *)a[1 + i], sets[i], (size_t)((a[0] + 63) / 64) * 8);
		if (a[4])
			memcpy((void *)a[4], ts, 16);
		break;
	case 73:
		if (r >= 0)
			memcpy((void *)a[0], pfd, (size_t)a[1] * 8);
		if (a[2])
			memcpy((void *)a[2], ts, 16);
		break;
	case 95:
		if (r == 0) {
			if (a[2]) memcpy((void *)a[2], info, sizeof(info));
			if (a[4]) memcpy((void *)a[4], ru, sizeof(ru));
		}
		break;
	case 260:
		if (r > 0) {
			if (a[1]) memcpy((void *)a[1], mask, 4);
			if (a[3]) memcpy((void *)a[3], ru, sizeof(ru));
		}
		break;
	case 101:
		if (r == -NX2_EINTR && a[1]) memcpy((void *)a[1], ts2, 16);
		break;
	case 115:
		if (r == -NX2_EINTR && a[3]) memcpy((void *)a[3], ts2, 16);
		break;
	case 22: case 441:
		if (r > 0)
			memcpy((void *)a[1], buf, (size_t)r * 16);
		break;
	}
	free(buf);
	free(pfd);
	return r;
}

long nx2_sys_redo(struct nx2_thread *t, long nr, long *args)
{
	if (parks(nr) && t->proc->share && t->proc->nthreads <= 1 && nx2_share_active(t->proc))
		return parked_call(t, nr, args, 0);
	if (parks(nr) && t->proc->nthreads > 1)
		return parked_call(t, nr, args, 1);
	return lkl_syscall(nr, args);
}

struct nx2_thread *nx2_dispatch(struct nx2_thread *t)
{
	struct nx2_frame *f = &t->f;
	uint32_t mark;
	gate(t);   /* a fork elsewhere in this process: wait before touching memory */
	__atomic_store_n(&t->qstate, Q_UNSAFE, __ATOMIC_RELEASE);
	memcpy(&mark, (void *)(f->resume + 8), 4);   /* V+20 relative to resume V+12 */
	t->frame_replaced = 0;
	if (mark != NX2_SYS_TRAP_MARK) {
		/* a trapping instruction: pc stays on it, as Linux reports it */
		f->pc = site_pc(f);
		int sig = (mark & 0xffe0001fu) == 0xd4200000u ? 5 /* SIGTRAP */ : 4 /* SIGILL */;
		(void)trap_name;
		nx2_signal_trap(t, sig, f->pc, mark);
		long none[6] = { 0 };
		long r0 = nx2_signal_after(t, -1, none, (long)f->x[0]);
		if (!t->frame_replaced)
			f->x[0] = (uint64_t)r0;
		__atomic_store_n(&t->qstate, Q_USER, __ATOMIC_RELEASE);
		return t;
	}
	f->pc = site_pc(f);
	long nr = (long)f->x[8];
	long a[6] = { (long)f->x[0], (long)f->x[1], (long)f->x[2], (long)f->x[3], (long)f->x[4], (long)f->x[5] };
	long r;
	t->cur_nr = nr;
	t->syscalls++;
	if (parks(nr) && t->proc->share && t->proc->nthreads <= 1 && nx2_share_active(t->proc)) {
		r = parked_call(t, nr, a, 0);
		goto done;
	}
	if (parks(nr) && t->proc->nthreads > 1) {
		r = parked_call(t, nr, a, 1);
		goto done;
	}
	if (nr == SYS_futex && ((a[1] & 127) == 0 || (a[1] & 127) == 9))
		__atomic_store_n(&t->qstate, Q_SAFE, __ATOMIC_RELEASE);   /* a wait writes no guest memory */
	switch (nr) {
	case 244 ... 259:   /* the kernel's internal NX2Linux calls are not the guest's */
		r = -NX2_ENOSYS;
		break;
	case SYS_mmap:
		r = nx2_mm_mmap(nx2_mm_owner(t->proc), (uint64_t)a[0], (uint64_t)a[1], (int)a[2], (int)a[3], (int)a[4], (uint64_t)a[5]);
		break;
	case SYS_munmap: r = nx2_mm_munmap(nx2_mm_owner(t->proc), (uint64_t)a[0], (uint64_t)a[1]); break;
	case SYS_mprotect: case SYS_pkey_mprotect:
		r = nx2_mm_mprotect(nx2_mm_owner(t->proc), (uint64_t)a[0], (uint64_t)a[1], (int)a[2]);
		break;
	case SYS_brk: r = nx2_mm_brk(nx2_mm_owner(t->proc), (uint64_t)a[0]); break;
	case SYS_mremap:
		r = nx2_mm_mremap(nx2_mm_owner(t->proc), (uint64_t)a[0], (uint64_t)a[1], (uint64_t)a[2], (int)a[3], (uint64_t)a[4]);
		break;
	case SYS_madvise: r = nx2_mm_madvise(nx2_mm_owner(t->proc), (uint64_t)a[0], (uint64_t)a[1], (int)a[2]); break;
	case SYS_msync: r = nx2_mm_msync(nx2_mm_owner(t->proc), (uint64_t)a[0], (uint64_t)a[1]); break;
	case SYS_mlock: case SYS_munlock: case SYS_mlockall: case SYS_munlockall:
		r = 0;   /* no swap, no page cache behind private copies */
		break;
	case SYS_mincore: r = -NX2_ENOSYS; break;
	case SYS_futex:
		r = nx2_futex(t, (uint32_t *)a[0], (int)a[1], (uint32_t)a[2], (uint64_t)a[3], (uint32_t *)a[4], (uint32_t)a[5]);
		break;
	case SYS_set_tid_address:
		t->clear_child_tid = (uint64_t)a[0];
		r = t->tid;
		break;
	case SYS_set_robust_list: r = 0; break;   /* recorded nowhere: threads die only by exit */
	case SYS_rseq: case SYS_membarrier: case SYS_clone3:
		r = -NX2_ENOSYS;   /* glibc falls back (clone3 -> clone) */
		break;
	case SYS_clone: r = nx2_sys_clone(t, a); break;
	case SYS_exit:
		if (nx2_trace)
			NX2_LOGI(SYS, 9100, "pid %d tid %d exit(%ld)", t->proc->pid, t->tid, a[0]);
		t->cur_nr = -1;
		if (t->proc->nthreads <= 1)
			nx2_proc_exit(t, (int)((a[0] & 0xff) << 8));
		nx2_thread_exit(t, (int)(a[0] & 0xff));
		r = 0;
		break;
	case SYS_exit_group:
		if (nx2_trace)
			NX2_LOGI(SYS, 9100, "pid %d tid %d exit_group(%ld)", t->proc->pid, t->tid, a[0]);
		t->cur_nr = -1;
		nx2_proc_exit(t, (int)((a[0] & 0xff) << 8));
		r = 0;
		break;
	case 134: r = nx2_sys_rt_sigaction(t, a); break;
	case 132: r = nx2_sys_sigaltstack(t, a); break;
	case SYS_clock_gettime: r = now_time((int)a[0], (uint64_t *)a[1]); break;
	case SYS_clock_getres:
		if (a[1]) {
			((uint64_t *)a[1])[0] = 0;
			((uint64_t *)a[1])[1] = 1;
		}
		r = 0;
		break;
	case SYS_gettimeofday: {
		uint64_t ts[2];
		now_time(0, ts);
		if (a[0]) {
			((uint64_t *)a[0])[0] = ts[0];
			((uint64_t *)a[0])[1] = ts[1] / 1000;
		}
		r = 0;
		break;
	}
	case SYS_sched_yield: nx2h_yield(); r = 0; break;
	case SYS_sched_getaffinity: r = sched_affinity(a); break;
	case SYS_sched_setaffinity: r = 0; break;
	case SYS_getcpu:
		if (a[0]) *(uint32_t *)a[0] = 0;
		if (a[1]) *(uint32_t *)a[1] = 0;
		r = 0;
		break;
	case SYS_getrandom:
		nx2h_random((void *)a[0], (size_t)a[1]);
		r = a[1];
		break;
	case SYS_uname: r = do_uname(a); break;
	case SYS_readlinkat: r = do_readlinkat(t, a); break;
	case SYS_openat:
		a[2] = oflags_to_kernel(a[2]);
		r = lkl_syscall(nr, a);
		break;
	case SYS_openat2: {
		/* struct open_how { u64 flags, mode, resolve } */
		uint64_t how[3] = { 0, 0, 0 };
		memcpy(how, (void *)a[2], a[3] < 24 ? (size_t)a[3] : 24);
		how[0] = (uint64_t)oflags_to_kernel((long)how[0]);
		long b[6] = { a[0], a[1], (long)how, 24, 0, 0 };
		r = lkl_syscall(nr, b);
		break;
	}
	case SYS_open_by_handle_at:
		a[2] = oflags_to_kernel(a[2]);
		r = lkl_syscall(nr, a);
		break;
	case SYS_fcntl:
		if (a[1] == 4)   /* F_SETFL */
			a[2] = oflags_to_kernel(a[2]);
		r = lkl_syscall(nr, a);
		if (a[1] == 3 && r >= 0)   /* F_GETFL */
			r = oflags_to_guest(r);
		break;
	case SYS_execve:
		r = nx2_sys_execve(t, (const char *)a[0], (char *const *)a[1], (char *const *)a[2]);
		break;
	case SYS_execveat:
		if (a[0] == -100 && a[4] == 0)   /* AT_FDCWD, no flags */
			r = nx2_sys_execve(t, (const char *)a[1], (char *const *)a[2], (char *const *)a[3]);
		else
			r = -NX2_ENOSYS;
		break;
	case SYS_rt_sigreturn:
		r = nx2_sys_rt_sigreturn(t);
		break;
	default:
		r = lkl_syscall(nr, a);
		if (r == -NX2_ENOSYS) {
			static uint8_t warned[512];
			if (nr >= 0 && nr < 512 && !warned[nr]) {
				warned[nr] = 1;
				NX2_LOGW(SYS, 9001, "unsupported syscall %ld (first use, pid %d)", nr, t->proc->pid);
			}
		}
	}
done:
	__atomic_store_n(&t->qstate, Q_UNSAFE, __ATOMIC_RELEASE);
	gate(t);
	if (!t->frame_replaced)
		f->x[0] = (uint64_t)r;
	if (nx2_trace)
		NX2_LOGI(SYS, 9100, "pid %d tid %d sys %ld (%#lx, %#lx, %#lx, %#lx) = %ld", t->proc->pid, t->tid, nr,
			 a[0], a[1], a[2], a[3], r);
	t->cur_nr = -1;
	if (t->proc->dying || (t->proc->exec_pending && nr != SYS_execve))
		nx2_thread_exit(t, t->proc->exit_status);
	r = nx2_signal_after(t, nr, a, t->frame_replaced ? (long)f->x[0] : r);
	if (!t->frame_replaced)
		f->x[0] = (uint64_t)r;
	__atomic_store_n(&t->qstate, Q_USER, __ATOMIC_RELEASE);
	return t;
}
