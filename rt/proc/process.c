/* SPDX-License-Identifier: GPL-2.0-or-later
 * Guest processes: fork, vfork/posix_spawn, execve, exit.
 *
 * Every guest process and thread has a kernel task of its own (LKL with
 * kernel/patches/0002), so descriptors, credentials, ids, sessions and
 * wait() are Linux's. Memory is the runtime's, and all processes share one
 * address space without an MMU to give a child copies. Hence:
 *
 *  vfork, posix_spawn (CLONE_VM|CLONE_VFORK): exactly Linux's semantics - the
 *    child runs in the parent's memory, the parent waits until it execs or
 *    exits.
 *  fork: "fork by snapshot". The parent's writable memory is copied aside,
 *    the child runs in the parent's memory, the parent waits; when the child
 *    execs (into memory of its own) or exits, the parent's memory is copied
 *    back and the parent continues. Correct for the fork-then-exec pattern
 *    and for children that exit; a child that keeps running without exec
 *    keeps its parent waiting (reported after 5 s). A multi-threaded parent
 *    is not stopped as a whole: only the calling thread's stack is saved,
 *    the pattern there is always fork-then-exec.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>

#include "../rt.h"
#include "../sync/sync.h"
#include "nx2diag.h"

#define CSIGNAL 0xff
#define CLONE_VM 0x100
#define CLONE_FS 0x200
#define CLONE_FILES 0x400
#define CLONE_SIGHAND 0x800
#define CLONE_VFORK 0x4000
#define CLONE_PARENT 0x8000
#define CLONE_THREAD 0x10000
#define CLONE_SYSVSEM 0x40000
#define CLONE_SETTLS 0x80000
#define CLONE_PARENT_SETTID 0x100000
#define CLONE_CHILD_CLEARTID 0x200000
#define CLONE_CHILD_SETTID 0x1000000

struct nx2_proc *nx2_mm_owner(struct nx2_proc *p) { return p->borrow ? p->borrow : p; }

/* every live guest thread, for the watchdog's report */
#define MAX_LIVE 1024
static struct nx2_thread *live[MAX_LIVE];
static struct nx2_mutex live_lock;
static int live_ready;

static void live_add(struct nx2_thread *t)
{
	if (!live_ready) {
		nx2_mutex_init(&live_lock, 0);
		live_ready = 1;
	}
	nx2_mutex_lock(&live_lock);
	for (int i = 0; i < MAX_LIVE; i++)
		if (!live[i]) {
			live[i] = t;
			break;
		}
	nx2_mutex_unlock(&live_lock);
}

static void live_del(struct nx2_thread *t)
{
	nx2_mutex_lock(&live_lock);
	for (int i = 0; i < MAX_LIVE; i++)
		if (live[i] == t)
			live[i] = NULL;
	nx2_mutex_unlock(&live_lock);
}

uint64_t nx2_live_syscalls(void)
{
	uint64_t n = 0;
	if (!live_ready)
		return 0;
	nx2_mutex_lock(&live_lock);
	for (int i = 0; i < MAX_LIVE; i++)
		if (live[i])
			n += live[i]->syscalls;
	nx2_mutex_unlock(&live_lock);
	return n;
}

void nx2_dump_threads(const char *why)
{
	if (!live_ready)
		return;
	nx2_mutex_lock(&live_lock);
	for (int i = 0; i < MAX_LIVE; i++) {
		struct nx2_thread *t = live[i];
		if (!t)
			continue;
		NX2_LOGW(WATCHDOG, 12001, "%s: pid %d tid %d (%s) in syscall %ld, %llu syscalls, borrow=%d borrowed_by=%d",
			 why, t->proc->pid, t->tid, t->proc->exe, t->cur_nr, (unsigned long long)t->syscalls,
			 t->proc->borrow ? t->proc->borrow->pid : 0, t->proc->borrowed_by);
	}
	nx2_mutex_unlock(&live_lock);
}

/* memory per process (owners only: fork children in their parent's memory
 * are part of it); programs below min_mib are summed up */
void nx2_dump_memory(const char *why, int min_mib)
{
	if (!live_ready)
		return;
	struct nx2_proc *seen[256];
	int n = 0;
	nx2_mutex_lock(&live_lock);
	for (int i = 0; i < MAX_LIVE && n < 256; i++) {
		struct nx2_thread *t = live[i];
		if (!t || t->proc->borrow)
			continue;
		int k = 0;
		while (k < n && seen[k] != t->proc)
			k++;
		if (k == n)
			seen[n++] = t->proc;
	}
	uint64_t rest = 0, total = 0;
	int rest_n = 0;
	for (int i = 0; i < n; i++) {
		uint64_t im, d;
		int ni;
		nx2_mm_usage(seen[i], &im, &d, &ni);
		total += im + d;
		if ((im + d) >> 20 < (uint64_t)min_mib) {
			rest += im + d;
			rest_n++;
			continue;
		}
		NX2_LOGI(MEM, 3060, "%s: pid %d %s: %llu MiB (images %d, %llu MiB; data %llu MiB)", why, seen[i]->pid,
			 seen[i]->exe, (unsigned long long)((im + d) >> 20), ni, (unsigned long long)(im >> 20),
			 (unsigned long long)(d >> 20));
	}
	nx2_mutex_unlock(&live_lock);
	NX2_LOGI(MEM, 3061, "%s: %d processes, %llu MiB in all (%d smaller ones: %llu MiB)", why, n,
		 (unsigned long long)(total >> 20), rest_n, (unsigned long long)(rest >> 20));
	nx2_mm_report_shared();
}

static long kcall(long nr, long a0, long a1)
{
	long a[6] = { a0, a1, 0, 0, 0, 0 };
	return lkl_syscall(nr, a);
}

int nx2_signal_session(int sid, int sig)
{
	if (sid <= 0)
		return 0;
	/* A PTY shell can start a Linux session of its own. The inherited mark
	 * keeps it in the host-managed session even if its parent exits. */
	int pids[MAX_LIVE], n = 0;
	nx2_mutex_lock(&live_lock);
	for (int i = 0; i < MAX_LIVE; i++) {
		if (live[i] && live[i]->proc->managed_session == sid) {
			int pid = live[i]->proc->pid;
			int j = 0;
			while (j < n && pids[j] != pid)
				j++;
			if (j == n)
				pids[n++] = pid;
		}
	}
	nx2_mutex_unlock(&live_lock);
	if (sig)
		for (int i = 0; i < n; i++)
			lkl_sys_kill(pids[i], sig);
	return n;
}

int nx2_thread_bind_kernel(struct nx2_thread *t)
{
	if (t->clone_parent) {
		int pid = lkl_task_clone_from(t->clone_parent, (unsigned long)t->clone_flags);
		if (pid < 0) {
			NX2_LOGW(PROC, 8041, "kernel task clone from %d failed: %d", t->clone_parent, pid);
			return pid;
		}
		t->clone_parent = 0;
	}
	t->tid = (int)lkl_sys_gettid();
	t->kflags = (volatile unsigned long *)kcall(NX2K_SYS_FLAGS_ADDR, 0, 0);
	return 0;
}

/* ---- leaving ---- */
/* The child has memory of its own now (exec) or is gone: the process that
 * forked it - not necessarily the memory's owner, forks nest - goes on. */
static void release_parent(struct nx2_proc *p)
{
	if (p->borrow && p->share) {   /* taking turns (share.c): no parent waits on it */
		__atomic_fetch_sub(&p->borrow->borrowed_by, 1, __ATOMIC_SEQ_CST);
		nx2_share_leave(p);
		p->borrow = NULL;
		p->forker = NULL;
		return;
	}
	if (p->borrow) {
		struct nx2_proc *par = p->forker;
		p->borrow = NULL;
		p->forker = NULL;
		nx2_sem_up((struct nx2_sem *)par->released);
	}
}

void nx2_thread_exit(struct nx2_thread *t, int code)
{
	if (t->clear_child_tid && !t->proc->borrow) {
		volatile uint32_t *w = (volatile uint32_t *)t->clear_child_tid;
		*w = 0;
		nx2h_wake_address(w, 1 << 30);
	}
	t->exit_code = code;
	longjmp(t->exit_jb, 1);
}

/* the whole process: other threads leave at their next system call */
void nx2_proc_exit(struct nx2_thread *t, int wait_status)
{
	struct nx2_proc *p = t->proc;
	p->exit_status = wait_status;
	p->dying = 1;
	int others = 0;
	nx2_mutex_lock(p->lock);
	for (struct nx2_thread *o = p->threads; o; o = o->next_in_proc)
		if (o != t) {
			others++;
			if (o->waiting_on)
				nx2h_wake_address(o->waiting_on, 1 << 30);
		}
	nx2_mutex_unlock(p->lock);
	/* threads blocked in a system call of the kernel (ppoll, read, ...)
	 * only notice the exit when the kernel interrupts them: group exit with
	 * this status and SIGKILL for the others (patch 0008) */
	if (others) {
		long za[6] = { wait_status, 0, 0, 0, 0, 0 };
		long n = lkl_syscall(252 /* nx2_zap_threads */, za);
		NX2_LOGD(PROC, 8031, "pid %d exits with %d other threads (%ld interrupted)", p->pid, others, n);
	}
	nx2_thread_exit(t, wait_status);
}

/* After nx2_run_thread returned on the host thread that ran t. */
static void thread_gone(struct nx2_thread *t, int last)
{
	struct nx2_proc *p = t->proc;
	if (last) {
		release_parent(p);
		if (!p->borrow && !nx2_share_owner_exit(p))
			nx2_mm_free_all(p);
		NX2_LOGI(PROC, 8030, "pid %d (%s) ended, status %#x, %llu syscalls in its last thread", p->pid,
			 p->exe, p->exit_status, (unsigned long long)t->syscalls);
		/* Close every descriptor with an ordinary system call first: the
		 * final close of a file may wait for I/O, which do_exit() on a host
		 * task must not do (lkl_task_exit leaves at its first schedule()). */
		long cr[6] = { 0, ~0L & 0xffffffffL, 0, 0, 0, 0 };
		lkl_syscall(436 /* close_range */, cr);
		lkl_task_exit(p->exit_status, 1);
	} else {
		lkl_task_exit(t->exit_code << 8, 0);
	}
}

/* ---- finished host threads are joined, or Horizon keeps their kernel
 * objects and the thread limit (0x10801) runs out after some hundred
 * processes ---- */
struct reap { nx2h_thread_t h; volatile int done; int session; struct reap *next; };
static struct reap *reap_list;
static struct nx2_mutex reap_lock;

static struct reap *reap_new(void)
{
	return calloc(1, sizeof(struct reap));
}

static void reap_add(struct reap *r, nx2h_thread_t h)
{
	r->h = h;
	nx2_mutex_lock(&reap_lock);
	r->next = reap_list;
	reap_list = r;
	nx2_mutex_unlock(&reap_lock);
}

int nx2_reap_threads(void)
{
	int n = 0;
	nx2_mutex_lock(&reap_lock);
	struct reap **pp = &reap_list, *done = NULL;
	while (*pp) {
		struct reap *r = *pp;
		if (__atomic_load_n(&r->done, __ATOMIC_ACQUIRE)) {
			*pp = r->next;
			r->next = done;
			done = r;
		} else {
			pp = &r->next;
		}
	}
	nx2_mutex_unlock(&reap_lock);
	while (done) {
		struct reap *r = done;
		done = r->next;
		nx2h_thread_join(r->h);   /* it has finished or is about to */
		free(r);
		n++;
	}
	return n;
}

int nx2_session_pending(int session)
{
	int pending = 0;
	nx2_mutex_lock(&reap_lock);
	for (const struct reap *r = reap_list; r; r = r->next) {
		if (__atomic_load_n(&r->session, __ATOMIC_RELAXED) == session) {
			pending = 1;
			break;
		}
	}
	nx2_mutex_unlock(&reap_lock);
	return pending;
}

/* ---- threads and processes on host threads ---- */
struct start { struct nx2_thread *t; struct nx2_sem ready; int flags; uint64_t ptid, ctid; int tid; struct reap *reap; };

static int unlink_thread(struct nx2_thread *t)
{
	struct nx2_proc *p = t->proc;
	struct nx2_mutex *lock = p->lock;
	nx2_mutex_lock(lock);
	for (struct nx2_thread **pp = &p->threads; *pp; pp = &(*pp)->next_in_proc) {
		if (*pp == t) {
			*pp = t->next_in_proc;
			break;
		}
	}
	int last = --p->nthreads == 0;
	nx2_mutex_unlock(lock);
	return last;
}

static void finish_thread(struct nx2_thread *t)
{
	struct nx2_proc *p = t->proc;
	live_del(t);
	int last = unlink_thread(t);
	thread_gone(t, last);
	free(t);
	if (last)
		free(p->released);
}

static void entry(void *arg)
{
	struct start *st = arg;
	struct nx2_thread *t = st->t;
	int rc = nx2_thread_bind_kernel(t);
	if (!rc) {
		if (!(st->flags & CLONE_THREAD))
			t->proc->pid = t->tid;
		if (st->flags & CLONE_PARENT_SETTID)
			*(uint32_t *)st->ptid = (uint32_t)t->tid;
		if (st->flags & CLONE_CHILD_SETTID)
			*(uint32_t *)st->ctid = (uint32_t)t->tid;
	}
	st->tid = rc ? rc : t->tid;
	struct reap *myreap = st->reap;
	nx2_sem_up(&st->ready);   /* st is the parent's from here on */
	if (rc) {
		__atomic_store_n(&myreap->done, 1, __ATOMIC_RELEASE);
		return;
	}
	live_add(t);
	nx2_run_thread(t);
	finish_thread(t);
	__atomic_store_n(&myreap->done, 1, __ATOMIC_RELEASE);
}

/* A proc that could not start has never been published to a guest thread. */
static void free_unstarted_proc(struct nx2_proc *p)
{
	if (!p)
		return;
	free(p->lock);
	free(p->released);
	free(p);
}

static struct nx2_proc *new_proc(struct nx2_proc *parent)
{
	struct nx2_proc *p = calloc(1, sizeof(*p));
	if (!p)
		return NULL;
	p->lock = calloc(1, sizeof(struct nx2_mutex));
	p->released = calloc(1, sizeof(struct nx2_sem));
	if (!p->lock || !p->released) {
		free_unstarted_proc(p);
		return NULL;
	}
	nx2_mutex_init((struct nx2_mutex *)p->lock, 1);
	nx2_sem_init((struct nx2_sem *)p->released, 0);
	p->parent = parent;
	p->share_off = getenv("NX2_NO_SHARE") != NULL;
	if (parent) {
		p->managed_session = parent->managed_session;
		memcpy(p->restorer, parent->restorer, sizeof(p->restorer));
		snprintf(p->exe, sizeof(p->exe), "%s", parent->exe);
	}
	return p;
}

/* the child never ran: the parent is in place again, its saved view unneeded */
static void undo_turns(struct nx2_proc *pp, struct nx2_proc *cp)
{
	nx2_share_leave(cp);       /* hands the memory back to the waiting parent */
	nx2_share_wait_turn(pp);   /* immediate: consumes that turn */
}

long nx2_sys_clone(struct nx2_thread *parent, long *a)
{
	/* aarch64: clone(flags, newsp, parent_tid, tls, child_tid) */
	long flags = a[0];
	int thread = (flags & CLONE_THREAD) != 0;
	int vm = (flags & CLONE_VM) != 0;
	if (thread && !(vm && (flags & CLONE_SIGHAND)))
		return -NX2_EINVAL;
	if (vm && !thread && !(flags & CLONE_VFORK)) {
		NX2_LOGW(PROC, 8003, "clone(CLONE_VM) without CLONE_VFORK: a process sharing memory, not supported");
		return -NX2_ENOSYS;
	}
	struct nx2_proc *pp = parent->proc;
	/* fork in a multi-threaded process: glibc's child handlers write the
	 * parent's memory before exec (malloc arenas: attached_threads), so the
	 * whole memory is saved and given back - with the other threads waiting
	 * at a system call boundary meanwhile (0.3.0 saved only the calling
	 * stack: pacman's gpgme fork ended in "arena.c: attached_threads > 0") */
	int stopped = 0;
	if (!thread && pp->nthreads > 1 && !vm) {
		stopped = !nx2_quiesce(pp, parent, 3000000000ULL);
		NX2_LOGD(PROC, 8004, "fork in a %d-thread process: %s", pp->nthreads,
			 stopped ? "other threads stopped, whole memory saved" : "only the calling stack is saved");
	}

	long kflags = flags & (CSIGNAL | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM |
			       CLONE_PARENT);
	NX2_OP(PROC, 8040, "%s pid %d", thread ? "thread" : vm ? "vfork" : "fork", pp->pid);
	struct nx2_thread *t = calloc(1, sizeof(*t));
	struct nx2_proc *cp = thread ? pp : new_proc(pp);
	struct start *st = calloc(1, sizeof(*st));
	if (!t || !cp || !st) {
		free(t);
		free(st);
		if (!thread)
			free_unstarted_proc(cp);
		if (stopped)
			nx2_unquiesce(pp);
		return -NX2_ENOMEM;
	}
	t->f = parent->f;
	t->f.x[0] = 0;
	if (a[1])
		t->f.sp = (uint64_t)a[1];
	if (flags & CLONE_SETTLS)
		t->f.tpidr = (uint64_t)a[3];
	if (flags & CLONE_CHILD_CLEARTID)
		t->clear_child_tid = (uint64_t)a[4];
	t->cur_nr = -1;
	t->clone_parent = parent->tid;
	t->clone_flags = kflags;
	t->ss_sp = parent->ss_sp;
	t->ss_size = parent->ss_size;
	t->ss_flags = parent->ss_flags;
	t->proc = cp;
	st->t = t;
	st->flags = (int)flags;
	st->ptid = (uint64_t)a[2];
	st->ctid = (uint64_t)a[4];
	nx2_sem_init(&st->ready, 0);

	void *snap = NULL;
	int turns = 0;   /* parent and child take turns in memory (share.c) */
	if (!thread) {
		cp->borrow = nx2_mm_owner(pp);
		cp->forker = pp;
		__atomic_fetch_add(&nx2_mm_owner(pp)->borrowed_by, 1, __ATOMIC_SEQ_CST);
		cp->threads = t;
		cp->nthreads = 1;
		if (!vm) {
			snap = nx2_mm_snapshot(nx2_mm_owner(pp), pp->nthreads > 1 && !stopped ? parent->f.sp : 0);
			if (!snap) {
				__atomic_fetch_sub(&nx2_mm_owner(pp)->borrowed_by, 1, __ATOMIC_SEQ_CST);
				if (stopped)
					nx2_unquiesce(pp);
				free(t);
				free(st);
				free_unstarted_proc(cp);
				return -NX2_ENOMEM;
			}
			/* registered before the child can run: it may park at once */
			if (nx2_share_eligible(pp, vm, stopped) && !nx2_share_fork(pp, cp, snap))
				turns = 1;
		}
	} else {
		nx2_mutex_lock((struct nx2_mutex *)pp->lock);
		t->next_in_proc = pp->threads;
		pp->threads = t;
		pp->nthreads++;
		nx2_mutex_unlock((struct nx2_mutex *)pp->lock);
	}

	nx2_reap_threads();
	st->reap = reap_new();
	if (st->reap)
		st->reap->session = cp->managed_session;
	nx2h_thread_t ht;
	int rc = st->reap ? nx2h_thread_create(&ht, entry, st, NULL, 256 * 1024, -1) : NX2H_ENOMEM;
	int tid;
	if (rc) {
		NX2_LOGW(THREAD, 5002, "pid %d: host thread not created: %s", pp->pid, nx2h_strerror(rc));
		free(st->reap);
		tid = -NX2_EAGAIN;
	} else {
		reap_add(st->reap, ht);
		nx2_sem_down(&st->ready);
		tid = st->tid;
	}
	free(st);
	if (tid <= 0) {
		if (turns)
			undo_turns(pp, cp);
		else if (snap)
			nx2_mm_restore(snap);
		if (!thread)
			__atomic_fetch_sub(&nx2_mm_owner(pp)->borrowed_by, 1, __ATOMIC_SEQ_CST);
		if (thread)
			unlink_thread(t);
		else
			free_unstarted_proc(cp);
		free(t);
		if (stopped)
			nx2_unquiesce(pp);
		return tid ? tid : -NX2_EAGAIN;
	}
	if (thread)
		return tid;
	long kpid = tid;

	if (turns) {
		/* the child runs; the parent goes on when the child blocks (parks),
		 * execs or exits - whichever lets it in first */
		uint64_t tw = nx2h_monotonic_ns();
		nx2_share_wait_turn(pp);
		NX2_LOGD(PROC, 8044, "pid %d: fork of %ld, parent's turn after %.1f ms", pp->pid, kpid,
			 (nx2h_monotonic_ns() - tw) / 1e6);
		return kpid;
	}
	/* fork/vfork: the parent waits until the child has memory of its own */
	struct nx2_proc *owner = nx2_mm_owner(pp);
	uint64_t t0 = nx2h_monotonic_ns();
	int warned = 0;
	while (nx2_sem_down_timeout((struct nx2_sem *)pp->released, 5000000000LL) != 0) {
		if (!warned++)
			NX2_LOGW(PROC, 8042, "pid %d waits: child %ld runs in its memory without exec for %.0f s",
				 pp->pid, kpid, (nx2h_monotonic_ns() - t0) / 1e9);
	}
	if (snap)
		nx2_mm_restore(snap);
	if (stopped)
		nx2_unquiesce(pp);   /* the other threads go on in their own memory */
	__atomic_fetch_sub(&owner->borrowed_by, 1, __ATOMIC_SEQ_CST);
	NX2_LOGD(PROC, 8043, "pid %d: child %ld released the memory after %.1f ms", pp->pid, kpid,
		 (nx2h_monotonic_ns() - t0) / 1e6);
	return (long)kpid;
}

/* ---- execve ---- */
static char **copy_strv(char *const *v, size_t *bytes)
{
	size_t n = 0, sz = 0;
	if (v)
		while (v[n]) {
			sz += strlen(v[n]) + 1;
			n++;
		}
	char **out = malloc((n + 1) * sizeof(char *) + sz);
	if (!out)
		return NULL;
	char *s = (char *)(out + n + 1);
	for (size_t i = 0; i < n; i++) {
		size_t l = strlen(v[i]) + 1;
		memcpy(s, v[i], l);
		out[i] = s;
		s += l;
	}
	out[n] = NULL;
	*bytes += sz;
	return out;
}

long nx2_sys_execve(struct nx2_thread *t, const char *upath, char *const *uargv, char *const *uenvp)
{
	struct nx2_proc *p = t->proc;
	char path[256];
	if (!upath || strlen(upath) >= sizeof(path))
		return -NX2_EFAULT;
	strcpy(path, upath);
	/* check before the point of no return */
	int fd = (int)lkl_sys_open(path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
	if (fd < 0)
		return fd;
	long acc = lkl_sys_faccessat(LKL_AT_FDCWD, path, 1 /* X_OK */);
	if (acc < 0) {
		lkl_sys_close(fd);
		return acc;
	}
	int kind = nx2_image_check_fd(fd);
	if (kind < 0) {
		lkl_sys_close(fd);
		return kind;
	}
	size_t bytes = 0;
	char **argv = copy_strv(uargv, &bytes), **envp = copy_strv(uenvp, &bytes);
	if (!argv || !envp || bytes > (2u << 20)) {
		free(argv);
		free(envp);
		lkl_sys_close(fd);
		return -NX2_ENOMEM;
	}
	/* scripts: #!interpreter [arg] */
	if (kind == 2) {
		char line[256] = { 0 };
		lkl_sys_pread64(fd, line, sizeof(line) - 1, 0);
		lkl_sys_close(fd);
		char *nl = strchr(line, '\n');
		if (nl)
			*nl = 0;
		char *interp = line + 2;
		while (*interp == ' ' || *interp == '\t')
			interp++;
		char *arg = interp;
		while (*arg && *arg != ' ' && *arg != '\t')
			arg++;
		if (*arg) {
			*arg++ = 0;
			while (*arg == ' ' || *arg == '\t')
				arg++;
		}
		int n = 0;
		while (argv[n])
			n++;
		char *nv[n + 4];
		int k = 0;
		nv[k++] = interp;
		if (*arg)
			nv[k++] = arg;
		nv[k++] = path;
		for (int i = 1; i < n; i++)
			nv[k++] = argv[i];
		nv[k] = NULL;
		long r = nx2_sys_execve(t, interp, nv, envp);
		free(argv);
		free(envp);
		return r;
	}

	/* other threads go first (Linux: de_thread) */
	if (p->nthreads > 1) {
		p->exec_pending = 1;
		nx2_mutex_lock(p->lock);
		for (struct nx2_thread *o = p->threads; o; o = o->next_in_proc)
			if (o != t && o->waiting_on)
				nx2h_wake_address(o->waiting_on, 1 << 30);
		nx2_mutex_unlock(p->lock);
		for (int i = 0; i < 500 && p->nthreads > 1; i++)
			nx2h_sleep_ns(2000000);
		p->exec_pending = 0;
		if (p->nthreads > 1)
			NX2_LOGW(PROC, 8051, "pid %d exec with %d threads still running", p->pid, p->nthreads);
	}

	/* point of no return: the old memory goes (or goes back to the parent) */
	NX2_OP(PROC, 8050, "execve pid %d %s", p->pid, path);
	const char *base = strrchr(path, '/');
	kcall(NX2K_SYS_EXEC, fd, (long)(base ? base + 1 : path));
	lkl_sys_close(fd);
	if (p->borrow) {
		p->vmas = NULL;
		p->images = NULL;
		release_parent(p);
	} else {
		int moved = nx2_share_owner_exec(p);   /* children still in this memory keep it */
		if (moved < 0)
			nx2_proc_exit(t, 9);
		if (!moved)
			nx2_mm_free_all(p);
	}
	if (nx2_mm_init_proc(p)) {
		nx2_proc_exit(t, 9);   /* killed: no memory for the new program */
	}
	t->clear_child_tid = 0;
	t->ss_sp = t->ss_size = 0;
	t->ss_flags = 2;   /* SS_DISABLE */
	memset(p->restorer, 0, sizeof(p->restorer));
	long rc = nx2_exec_first(p, t, path, argv, envp);
	free(argv);
	free(envp);
	if (rc) {
		NX2_LOGE(PROC, 8052, "pid %d: %s failed after the point of no return (%ld)", p->pid, path, rc);
		nx2_proc_exit(t, 9);
	}
	t->frame_replaced = 1;
	return 0;
}

/* The first guest process: a child of the calling (host) task, like init's
 * children. Returns its pid; the caller reaps it with wait4. */
struct spawn {
	struct nx2_thread *t;
	const char *path;
	char *const *argv, *const *envp;
	struct nx2_sem ready;
	long result;
	struct reap *reap;
	int manage_session;
};

static void spawn_entry(void *arg)
{
	struct spawn *sp = arg;
	struct nx2_thread *t = sp->t;
	struct nx2_proc *p = t->proc;
	int rc = nx2_thread_bind_kernel(t);
	int bound = rc == 0;
	p->pid = t->tid;
	if (sp->manage_session)
		p->managed_session = p->pid;
	__atomic_store_n(&sp->reap->session, p->managed_session, __ATOMIC_RELAXED);
	if (!rc)
		rc = nx2_mm_init_proc(p);
	if (!rc)
		rc = nx2_exec_first(p, t, sp->path, sp->argv, sp->envp);
	if (!rc) {
		const char *b = strrchr(sp->path, '/');
		int fd = (int)lkl_sys_open(sp->path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
		if (fd >= 0) {
			kcall(NX2K_SYS_EXEC, fd, (long)(b ? b + 1 : sp->path));
			lkl_sys_close(fd);
		}
	}
	sp->result = rc ? rc : t->tid;
	struct reap *myreap = sp->reap;
	nx2_sem_up(&sp->ready);
	if (rc) {
		if (bound) {
			nx2_mm_free_all(p);
			lkl_task_exit(127 << 8, 1);
		}
		free_unstarted_proc(p);
		free(t);
		__atomic_store_n(&myreap->done, 1, __ATOMIC_RELEASE);
		return;
	}
	live_add(t);
	nx2_run_thread(t);
	finish_thread(t);
	__atomic_store_n(&myreap->done, 1, __ATOMIC_RELEASE);
}

/* ---- children of host tasks and orphans ---- */
#define AWAIT_MAX 64
static struct { long pid; int status; int done; } awaited[AWAIT_MAX];
static struct nx2_mutex await_lock;
static int await_ready;

static void await_init(void)
{
	if (!await_ready) {
		nx2_mutex_init(&await_lock, 0);
		await_ready = 1;
	}
}

static void await_add(long pid)
{
	await_init();
	nx2_mutex_lock(&await_lock);
	for (int i = 0; i < AWAIT_MAX; i++)
		if (!awaited[i].pid) {
			awaited[i].pid = pid;
			awaited[i].done = 0;
			break;
		}
	nx2_mutex_unlock(&await_lock);
}

/* 1 if pid is one we wait for (its status stored when done) */
static int await_store(long pid, int status)
{
	int found = 0;
	nx2_mutex_lock(&await_lock);
	for (int i = 0; i < AWAIT_MAX; i++)
		if (awaited[i].pid == pid) {
			awaited[i].status = status;
			awaited[i].done = 1;
			found = 1;
		}
	nx2_mutex_unlock(&await_lock);
	return found;
}

long nx2_wait_child(long pid, int *status, int options)
{
	await_init();
	for (;;) {
		nx2_mutex_lock(&await_lock);
		for (int i = 0; i < AWAIT_MAX; i++)
			if (awaited[i].pid == pid && awaited[i].done) {
				if (status)
					*status = awaited[i].status;
				awaited[i].pid = 0;
				nx2_mutex_unlock(&await_lock);
				return pid;
			}
		nx2_mutex_unlock(&await_lock);
		int st = 0;
		long w = lkl_sys_wait4((int)pid, &st, options, NULL);
		if (w == pid) {
			nx2_mutex_lock(&await_lock);
			for (int i = 0; i < AWAIT_MAX; i++)
				if (awaited[i].pid == pid)
					awaited[i].pid = 0;
			nx2_mutex_unlock(&await_lock);
			if (status)
				*status = st;
			return w;
		}
		if (w == -10 /* ECHILD */) {
			/* reaped meanwhile by nx2_reap_orphans: look again once */
			nx2_mutex_lock(&await_lock);
			int done = 0;
			for (int i = 0; i < AWAIT_MAX; i++)
				if (awaited[i].pid == pid && awaited[i].done)
					done = 1;
			nx2_mutex_unlock(&await_lock);
			if (done)
				continue;
		}
		if (w == -4 && !(options & 1))
			continue;   /* EINTR while blocking */
		return w;
	}
}

void nx2_reap_orphans(void)
{
	await_init();
	for (int i = 0; i < 64; i++) {
		int st = 0;
		long w = lkl_sys_wait4(-1, &st, 1 /* WNOHANG */, NULL);
		if (w <= 0)
			return;
		if (!await_store(w, st))
			NX2_LOGD(PROC, 8031, "orphan pid %ld reaped, status %#x", w, st);
	}
}

static long spawn_process(const char *path, char *const argv[], char *const envp[], int manage_session)
{
	struct nx2_proc *p = new_proc(NULL);
	struct nx2_thread *t = calloc(1, sizeof(*t));
	if (!p || !t) {
		free_unstarted_proc(p);
		free(t);
		return -NX2_ENOMEM;
	}
	struct spawn sp = { .t = t, .path = path, .argv = argv, .envp = envp, .manage_session = manage_session };
	nx2_sem_init(&sp.ready, 0);
	t->proc = p;
	t->clone_parent = (int)lkl_sys_gettid();
	t->clone_flags = 17;   /* SIGCHLD: a child of the caller */
	t->cur_nr = -1;
	t->ss_flags = 2;
	nx2_reap_threads();
	sp.reap = reap_new();
	nx2h_thread_t ht;
	if (!sp.reap || nx2h_thread_create(&ht, spawn_entry, &sp, NULL, 512 * 1024, -1)) {
		free(sp.reap);
		free(t);
		free_unstarted_proc(p);
		return -NX2_EAGAIN;
	}
	reap_add(sp.reap, ht);
	nx2_sem_down(&sp.ready);
	if (sp.result > 0)
		await_add(sp.result);
	return sp.result;
}

long nx2_spawn(const char *path, char *const argv[], char *const envp[])
{
	return spawn_process(path, argv, envp, 0);
}

long nx2_spawn_session(const char *path, char *const argv[], char *const envp[])
{
	return spawn_process(path, argv, envp, 1);
}
