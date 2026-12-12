/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2host for the sandbox: Linux user space (native or qemu-aarch64) that
 * behaves like a Switch 2 game's process as far as NX2Linux can tell.
 *
 * Enforced (an attempt fails as it would on the console):
 *   - memory is never writable and executable at once; images are mapped
 *     only whole, their staging pages become inaccessible;
 *   - the physical memory budget of the host profile;
 *   - RO's table of image mappings (4096) and the thread resource limit;
 *   - the kernel system resource (KSystemResource) budget, with a cost model
 *     of page tables and memory blocks (see COST_* below). This is a model,
 *     calibrated against the console diagnostics.
 *   - a guest fault ends everything (the fault handler reports and exits,
 *     as on the console where the whole game process dies).
 * Fault injection (NX2SIM_FAULTS): see parse_faults().
 */
#define _GNU_SOURCE
#include "nx2host.h"
#include "nx2diag.h"

#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

/* ---------- profiles (values measured on the console) ---------- */
struct profile {
	const char *name, *title;
	uint64_t mem_total, mem_used_by_game, nro_reserve;
	uint64_t sysres_total, sysres_used_at_start;
	int thread_limit;          /* estimate until measured on the console */
	int cores;
};
#define MiB (1024ULL * 1024)
#define KiB 1024ULL
static const struct profile profiles[] = {
	/* Civilization VII: 6869 MB, 4127 MB used at start, 2048 KiB sysres. In use when NX2Linux
	 * started on the console: 1464 KiB (0.2.2, stage 4, after earlier crashed runs) and 320 KiB
	 * (0.2.4, session 000014, 2026-12-09; peak 780 KiB after uname/bash/pacman). Default: the
	 * 0.2.4 value; NX2SIM_SYSRES_START=1464 models the worst case measured. */
	{ "civ7", "0100c3601518c000", 6869 * MiB, 4127 * MiB, 96 * MiB, 2048 * KiB, 330 * KiB, 64, 6 },
	/* Mario Kart World: 9024 MB, 4806 MB used, 65536 KiB sysres (measured) */
	{ "mkw", "0400c3f00006e000", 9024 * MiB, 4806 * MiB, 96 * MiB, 65536 * KiB, 3772 * KiB, 128, 6 },
	/* Unlimited-ish, for functional tests that are not about resources */
	{ "generic", "sim:generic", 16384 * MiB, 0, 0, 1024 * MiB, 0, 1024, 6 },
};

/* Kernel cost model. Horizon allocates page tables and KMemoryBlocks of an
 * application with a system resource from that resource. */
#define COST_L3_TABLE 4096ULL   /* per 2 MiB of address space mapped with 4 KiB pages */
#define COST_L2_TABLE 4096ULL   /* per 1 GiB of address space touched */
#define COST_BLOCK 64ULL        /* per KMemoryBlock (one per run of equal state) */
#define COST_THREAD 1024ULL     /* TLS slot share + stack mapping blocks */

#define DATA_WINDOW (64ULL << 30)
#define IMAGE_WINDOW (64ULL << 30)   /* as host/horizon asks for (0.5.0; was 8 GiB) */
#define MAX_IMAGE_MAPS 4096

static struct {
	const struct profile *p;
	struct nx2h_info info;
	struct nx2h_stats st;
	pthread_mutex_t lock;
	uint64_t data_base, image_base;
	/* page-table bookkeeping: refcounts per 2 MiB and per 1 GiB slot */
	uint16_t *l3_ref;          /* (DATA_WINDOW + IMAGE_WINDOW) / 2 MiB entries */
	uint16_t *l2_ref;
	uint64_t mem_budget;
	/* fault injection */
	struct { int every, after, count; } f_data, f_image, f_thread, f_sysres;
	int f_selfid;
	uint64_t ops;
	char app_dir[512], diag_dir[512], exch_dir[512];
} S = { .lock = PTHREAD_MUTEX_INITIALIZER };

struct image_rec { uint64_t dst, len; void *stage; int64_t blocks; int used; };
static struct image_rec images[MAX_IMAGE_MAPS];

/* stacks the sim allocated (charged to memory), refunded at join */
#define MAX_OWN_STACKS 4096
static struct { uint64_t t, size; } own_stacks[MAX_OWN_STACKS];

const char *nx2h_strerror(int e)
{
	switch (e) {
	case NX2H_OK: return "ok";
	case NX2H_ENOMEM: return "out of memory";
	case NX2H_ERESOURCE: return "kernel system resource exhausted (0xce01)";
	case NX2H_ELIMIT: return "resource limit reached (0x10801)";
	case NX2H_EINVAL: return "invalid argument";
	case NX2H_ENOSPACE: return "no free address range";
	case NX2H_EMAPS: return "RO mapping table full";
	case NX2H_EIO: return "I/O error";
	case NX2H_ETIMEDOUT: return "timed out";
	case NX2H_EAGAIN: return "try again";
	case NX2H_EFAULT_INJECTED: return "injected fault";
	default: return "?";
	}
}

/* ---------- fault injection ----------
 * NX2SIM_FAULTS="data:after=100,image:every=50,thread:after=20,sysres:after=10"
 *   selfid:every=1  nx2h_thread_self() no longer equals what create returned
 *                   (as on Horizon in 0.2.2: kernel bug "unbalanced put")
 *   after=N  the N+1-th call and all later ones fail
 *   every=N  every N-th call fails
 * Each kind fails with the error its real counterpart gives (ENOMEM,
 * EMAPS/ERESOURCE, ELIMIT, ERESOURCE). */
static void parse_faults(void)
{
	const char *f = getenv("NX2SIM_FAULTS");
	if (!f)
		return;
	char buf[256];
	snprintf(buf, sizeof(buf), "%s", f);
	for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
		char kind[16];
		char mode[8];
		int n;
		if (sscanf(tok, "%15[^:]:%7[^=]=%d", kind, mode, &n) != 3)
			continue;
		if (!strcmp(kind, "selfid")) {
			S.f_selfid = n != 0;
			continue;
		}
		typeof(S.f_data) *t = !strcmp(kind, "data") ? &S.f_data : !strcmp(kind, "image") ? &S.f_image :
			!strcmp(kind, "thread") ? &S.f_thread : !strcmp(kind, "sysres") ? &S.f_sysres : NULL;
		if (!t)
			continue;
		if (!strcmp(mode, "after"))
			t->after = n + 1;
		else if (!strcmp(mode, "every"))
			t->every = n;
	}
	NX2_LOGW(SIM, 1101, "fault injection active: %s", f);
}

static int inject(typeof(S.f_data) *t)
{
	t->count++;
	if (t->after && t->count >= t->after)
		return 1;
	if (t->every && t->count % t->every == 0)
		return 1;
	return 0;
}

/* ---------- kernel cost model ---------- */
static uint64_t l3_slots(void) { return (DATA_WINDOW + IMAGE_WINDOW) >> 21; }

static size_t slot_index(uint64_t addr, int shift)
{
	uint64_t off;
	if (addr >= S.image_base && addr < S.image_base + IMAGE_WINDOW)
		off = DATA_WINDOW + (addr - S.image_base);
	else
		off = addr - S.data_base;
	return (size_t)(off >> shift);
}

/* Cost of adding (sign=+1) or removing (-1) the page tables for [addr,len).
 * large=1: 2 MiB aligned data that the kernel can map with block entries. */
static int64_t table_delta(uint64_t addr, uint64_t len, int sign, int large, int apply)
{
	int64_t cost = 0;
	if (!large) {
		for (uint64_t a = addr & ~((1ULL << 21) - 1); a < addr + len; a += 1ULL << 21) {
			size_t i = slot_index(a, 21);
			uint16_t r = S.l3_ref[i];
			if (sign > 0 && r == 0)
				cost += COST_L3_TABLE;
			if (sign < 0 && r == 1)
				cost -= COST_L3_TABLE;
			if (apply)
				S.l3_ref[i] = (uint16_t)(r + sign);
		}
	}
	for (uint64_t a = addr & ~((1ULL << 30) - 1); a < addr + len; a += 1ULL << 30) {
		size_t i = slot_index(a, 30);
		uint16_t r = S.l2_ref[i];
		if (sign > 0 && r == 0)
			cost += COST_L2_TABLE;
		if (sign < 0 && r == 1)
			cost -= COST_L2_TABLE;
		if (apply)
			S.l2_ref[i] = (uint16_t)(r + sign);
	}
	return cost;
}

/* as host/horizon: images, threads and protection changes keep a reserve of
 * the pool for IPC (the console's SD card access fails without it) */
static uint64_t sysres_reserve(void)
{
	uint64_t r = S.p->sysres_total / 32;
	if (r < (64ULL << 10))
		r = 64ULL << 10;
	if (r > (1ULL << 20))
		r = 1ULL << 20;
	return r;
}

static int sysres_charge_kept(int64_t bytes, uint64_t keep)
{
	if (bytes > 0) {
		if (inject(&S.f_sysres) || S.st.sysres_used + (uint64_t)bytes + keep > S.p->sysres_total) {
			S.st.failures_eresource++;
			if (keep && S.st.sysres_used + (uint64_t)bytes <= S.p->sysres_total) {
				static unsigned refused;
				if (!refused++ || refused % 50 == 0)
					NX2_LOGW(RES, 2020, "system resource %llu/%llu KiB: refused (%u so far), %llu KiB stay "
						 "reserved for the SD card", (unsigned long long)(S.st.sysres_used >> 10),
						 (unsigned long long)(S.p->sysres_total >> 10), refused,
						 (unsigned long long)(keep >> 10));
			}
			return NX2H_ERESOURCE;
		}
	}
	S.st.sysres_used = (uint64_t)((int64_t)S.st.sysres_used + bytes);
	if (S.st.sysres_used > S.st.sysres_peak)
		S.st.sysres_peak = S.st.sysres_used;
	return 0;
}

static int sysres_charge(int64_t bytes) { return sysres_charge_kept(bytes, 0); }

static int mem_charge(int64_t bytes)
{
	if (bytes > 0 && S.st.mem_used + (uint64_t)bytes > S.mem_budget) {
		S.st.failures_enomem++;
		return NX2H_ENOMEM;
	}
	S.st.mem_used = (uint64_t)((int64_t)S.st.mem_used + bytes);
	S.st.mem_free = S.mem_budget - S.st.mem_used;
	return 0;
}

/* ---------- the fault handler: a fault ends everything ---------- */
static void on_fault(int sig, siginfo_t *si, void *uc)
{
	char d[256];
#if defined(__aarch64__)
	ucontext_t *u = uc;
	snprintf(d, sizeof(d), "signal %d at %p pc=%#llx lr=%#llx sp=%#llx x16=%#llx (on the console the game's process ends here)",
		 sig, si->si_addr, (unsigned long long)u->uc_mcontext.pc, (unsigned long long)u->uc_mcontext.regs[30],
		 (unsigned long long)u->uc_mcontext.sp, (unsigned long long)u->uc_mcontext.regs[16]);
#else
	snprintf(d, sizeof(d), "signal %d at %p (on the console the game's process ends here)", sig, si->si_addr);
#endif
	nx2diag_crash("fault", d);
	_exit(128 + sig);
}

/* ---------- init ---------- */
static void dirs_init(void)
{
	const char *root = getenv("NX2SIM_SD");
	if (!root)
		root = "./sd";
	snprintf(S.app_dir, sizeof(S.app_dir), "%s/switch/NX2Linux", root);
	snprintf(S.diag_dir, sizeof(S.diag_dir), "%s/NX2Diagnostics/NX2Linux", root);
	snprintf(S.exch_dir, sizeof(S.exch_dir), "%s/NX2Linux", root);
}

int nx2h_init(void)
{
	const char *pn = getenv("NX2SIM_PROFILE");
	S.p = &profiles[1];
	for (size_t i = 0; pn && i < sizeof(profiles) / sizeof(profiles[0]); i++)
		if (!strcmp(pn, profiles[i].name))
			S.p = &profiles[i];
	dirs_init();

	/* Both windows 1 GiB aligned, so the page-table model's slots line up
	 * with the windows (as the kernel's tables line up with addresses). */
	const uint64_t G = 1ULL << 30;
	void *d = mmap(NULL, DATA_WINDOW + G, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	void *im = mmap(NULL, IMAGE_WINDOW + G, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (d == MAP_FAILED || im == MAP_FAILED)
		return NX2H_ENOSPACE;
	S.data_base = ((uint64_t)d + G - 1) & ~(G - 1);
	S.image_base = ((uint64_t)im + G - 1) & ~(G - 1);
	S.l3_ref = calloc(l3_slots(), sizeof(uint16_t));
	S.l2_ref = calloc(((DATA_WINDOW + IMAGE_WINDOW) >> 30) + 1, sizeof(uint16_t));
	if (!S.l3_ref || !S.l2_ref)
		return NX2H_ENOMEM;

	S.mem_budget = S.p->mem_total - S.p->mem_used_by_game - S.p->nro_reserve;
	S.st.mem_free = S.mem_budget;
	S.st.sysres_used = S.st.sysres_peak = S.p->sysres_used_at_start;
	if (getenv("NX2SIM_SYSRES_START"))
		S.st.sysres_used = S.st.sysres_peak = strtoull(getenv("NX2SIM_SYSRES_START"), NULL, 10) * KiB;

	struct nx2h_info *i = &S.info;
	snprintf(i->platform, sizeof(i->platform), "sim");
	snprintf(i->host_title, sizeof(i->host_title), "sim:%s", S.p->name);
	snprintf(i->profile, sizeof(i->profile), "%s", S.p->name);
	i->cores = S.p->cores;
	i->mem_total = S.p->mem_total;
	i->mem_avail_at_start = S.mem_budget;
	i->sysres_total = S.p->sysres_total;
	i->data_lo = S.data_base;
	i->data_hi = S.data_base + DATA_WINDOW;
	i->image_lo = S.image_base;
	i->image_hi = S.image_base + IMAGE_WINDOW;
	i->max_image_maps = MAX_IMAGE_MAPS;
	i->thread_limit = S.p->thread_limit;
	/* Conservative Cortex-A78C set, identical to the console backend:
	 * FP ASIMD AES PMULL SHA1 SHA2 CRC32 ATOMICS FPHP ASIMDHP ASIMDRDM
	 * LRCPC DCPOP ASIMDDP. No CPUID (EL0 ID register reads would fault on
	 * Horizon), no SVE, no PAC/BTI advertised. */
	i->hwcap = (1 << 0) | (1 << 1) | (1 << 3) | (1 << 4) | (1 << 5) | (1 << 6) | (1 << 7) |
		   (1 << 8) | (1 << 9) | (1 << 10) | (1 << 12) | (1 << 15) | (1 << 16) | (1 << 20);
	i->hwcap2 = 0;
	/* NX2SIM_DATA=anywhere: data where the host chooses, as on a console
	 * whose loader gave the heap all memory */
	i->data_anywhere = getenv("NX2SIM_DATA") && !strcmp(getenv("NX2SIM_DATA"), "anywhere");

	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	parse_faults();
	return 0;
}

const struct nx2h_info *nx2h_info(void) { return &S.info; }

void nx2h_stats(struct nx2h_stats *st)
{
	pthread_mutex_lock(&S.lock);
	*st = S.st;
	pthread_mutex_unlock(&S.lock);
}

/* sim: nothing is handed back here; what is still mapped counts as odd,
 * so tests see leaks the console would show as changed heap blocks */
int nx2h_fini(void)
{
	pthread_mutex_lock(&S.lock);
	uint64_t bytes = S.st.data_bytes;
	pthread_mutex_unlock(&S.lock);
	if (bytes)
		NX2_LOGW(MEM, 3050, "%llu data bytes still held at exit", (unsigned long long)bytes);
	return bytes != 0;
}

void nx2h_report(const char *why)
{
	struct nx2h_stats st;
	nx2h_stats(&st);
	NX2_LOGI(RES, 2000, "%s: profile=%s mem used=%llu MiB free=%llu MiB sysres=%llu/%llu KiB (peak %llu) "
		 "images=%d (peak %d)/%d threads=%d (peak %d)/%d data_bytes=%llu fail enomem=%llu eres=%llu elimit=%llu",
		 why, S.p->name, (unsigned long long)(st.mem_used / MiB), (unsigned long long)(st.mem_free / MiB),
		 (unsigned long long)(st.sysres_used / KiB), (unsigned long long)(S.p->sysres_total / KiB),
		 (unsigned long long)(st.sysres_peak / KiB), st.image_maps, st.image_maps_peak, MAX_IMAGE_MAPS,
		 st.threads, st.threads_peak, S.p->thread_limit, (unsigned long long)st.data_bytes,
		 (unsigned long long)st.failures_enomem, (unsigned long long)st.failures_eresource,
		 (unsigned long long)st.failures_elimit);
}

/* ---------- data memory ---------- */
static int in_data(uint64_t a, uint64_t len)
{
	return a >= S.data_base && len <= DATA_WINDOW && a - S.data_base <= DATA_WINDOW - len;
}

/* Simple first-fit cursor; the runtime keeps its own VMA tree and passes
 * addresses for nearly everything. */
static uint64_t data_cursor;

int nx2h_data_map(uint64_t *addr, uint64_t len)
{
	if (!len || len % NX2H_PAGE)
		return NX2H_EINVAL;
	pthread_mutex_lock(&S.lock);
	int rc = 0;
	uint64_t a = *addr;
	if (inject(&S.f_data)) {
		rc = NX2H_ENOMEM;
		S.st.failures_enomem++;
		goto out;
	}
	if (!a) {
		uint64_t align = len >= (2ULL << 20) ? (2ULL << 20) : NX2H_PAGE;
		a = (S.data_base + data_cursor + align - 1) & ~(align - 1);
		if (!in_data(a, len)) {
			rc = NX2H_ENOSPACE;
			goto out;
		}
		/* probe that it is free (PROT_NONE reservation) via mincore is not
		 * reliable under qemu; the runtime passes addresses, and the cursor
		 * only moves forward here. */
		data_cursor = a + len - S.data_base;
	} else if (!in_data(a, len) || a % NX2H_PAGE) {
		rc = NX2H_EINVAL;
		goto out;
	}
	int large = !(a & ((2ULL << 20) - 1)) && !(len & ((2ULL << 20) - 1));
	int64_t cost = table_delta(a, len, +1, large, 0) + (int64_t)COST_BLOCK;
	if ((rc = mem_charge((int64_t)len)))
		goto out;
	if ((rc = sysres_charge(cost))) {
		mem_charge(-(int64_t)len);
		goto out;
	}
	if (mmap((void *)a, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
	    MAP_FAILED) {
		sysres_charge(-cost);
		mem_charge(-(int64_t)len);
		rc = NX2H_ENOMEM;
		goto out;
	}
	table_delta(a, len, +1, large, 1);
	S.st.data_bytes += len;
	*addr = a;
out:
	pthread_mutex_unlock(&S.lock);
	return rc;
}

int nx2h_data_protect(uint64_t addr, uint64_t len, int prot)
{
	if (prot & NX2H_PROT_X)
		return NX2H_EINVAL;      /* data is never executable on Horizon */
	if (!in_data(addr, len) || addr % NX2H_PAGE || len % NX2H_PAGE)
		return NX2H_EINVAL;
	pthread_mutex_lock(&S.lock);
	/* a protection change splits a block into up to three */
	int rc = sysres_charge_kept(2 * (int64_t)COST_BLOCK, sysres_reserve() / 2);
	if (!rc) {
		int p = (prot & NX2H_PROT_R ? PROT_READ : 0) | (prot & NX2H_PROT_W ? PROT_WRITE : 0);
		if (mprotect((void *)addr, len, p) < 0) {
			sysres_charge(-2 * (int64_t)COST_BLOCK);
			rc = NX2H_EINVAL;
		}
	}
	pthread_mutex_unlock(&S.lock);
	return rc;
}

int nx2h_data_unmap(uint64_t addr, uint64_t len)
{
	if (!in_data(addr, len) || addr % NX2H_PAGE || len % NX2H_PAGE)
		return NX2H_EINVAL;
	pthread_mutex_lock(&S.lock);
	if (len > S.st.data_bytes ||
	    mmap((void *)addr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED) {
		pthread_mutex_unlock(&S.lock);
		return NX2H_EINVAL;
	}
	int large = !(addr & ((2ULL << 20) - 1)) && !(len & ((2ULL << 20) - 1));
	int64_t cost = table_delta(addr, len, -1, large, 1) - (int64_t)COST_BLOCK;
	sysres_charge(cost);
	mem_charge(-(int64_t)len);
	S.st.data_bytes -= len;
	pthread_mutex_unlock(&S.lock);
	return 0;
}

/* ---------- images ---------- */
void *nx2h_stage_alloc(uint64_t len)
{
	if (!len || len % NX2H_PAGE)
		return NULL;
	pthread_mutex_lock(&S.lock);
	int rc = mem_charge((int64_t)len);
	pthread_mutex_unlock(&S.lock);
	if (rc)
		return NULL;
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) {
		pthread_mutex_lock(&S.lock);
		mem_charge(-(int64_t)len);
		pthread_mutex_unlock(&S.lock);
		return NULL;
	}
	return p;
}

void nx2h_stage_free(void *p, uint64_t len)
{
	munmap(p, len);
	pthread_mutex_lock(&S.lock);
	mem_charge(-(int64_t)len);
	pthread_mutex_unlock(&S.lock);
}

static uint64_t image_cursor;

int nx2h_image_find(uint64_t len, uint64_t *addr)
{
	pthread_mutex_lock(&S.lock);
	/* first fit over the recorded images, sorted by address on the fly */
	uint64_t a = S.image_base + NX2H_PAGE * 16;
	int moved = 1;
	while (moved) {
		moved = 0;
		for (int i = 0; i < MAX_IMAGE_MAPS; i++) {
			if (!images[i].used)
				continue;
			uint64_t s = images[i].dst, e = s + images[i].len + NX2H_PAGE; /* one page gap */
			if (a < e && a + len > s) {
				a = (e + 0xffff) & ~0xffffULL;   /* 64 KiB alignment like the loader */
				moved = 1;
			}
		}
	}
	int rc = a + len <= S.image_base + IMAGE_WINDOW ? 0 : NX2H_ENOSPACE;
	if (!rc)
		*addr = a;
	(void)image_cursor;
	pthread_mutex_unlock(&S.lock);
	return rc;
}

int nx2h_image_map(uint64_t dst, void *stage, uint64_t len, const struct nx2h_range *r, int count)
{
	if (!len || len % NX2H_PAGE || dst % NX2H_PAGE || (uint64_t)stage % NX2H_PAGE)
		return NX2H_EINVAL;
	if (dst < S.image_base || dst + len > S.image_base + IMAGE_WINDOW)
		return NX2H_EINVAL;
	uint64_t prev_end = 0;
	for (int i = 0; i < count; i++) {
		if (r[i].offset % NX2H_PAGE || r[i].size % NX2H_PAGE || r[i].offset < prev_end ||
		    r[i].offset + r[i].size > len)
			return NX2H_EINVAL;
		if ((r[i].prot & NX2H_PROT_W) && (r[i].prot & NX2H_PROT_X))
			return NX2H_EINVAL;   /* RO never maps a page RWX */
		prev_end = r[i].offset + r[i].size;
	}
	pthread_mutex_lock(&S.lock);
	int rc = 0, slot = -1;
	if (inject(&S.f_image)) {
		rc = NX2H_EMAPS;
		goto out;
	}
	for (int i = 0; i < MAX_IMAGE_MAPS; i++)
		if (!images[i].used) {
			slot = i;
			break;
		}
	if (slot < 0) {
		rc = NX2H_EMAPS;
		goto out;
	}
	/* blocks: one per range plus the uncovered runs, plus the source's
	 * state change */
	int64_t blocks = (int64_t)COST_BLOCK * (2 * count + 2);
	int64_t cost = table_delta(dst, len, +1, 0, 0) + blocks;
	if ((rc = sysres_charge_kept(cost, sysres_reserve())))
		goto out;
	/* The image takes the staging pages' contents: remap them at dst
	 * (mremap keeps the pages, as svcMapProcessCodeMemory aliases them). */
	void *m = mremap(stage, len, len, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP, (void *)dst);
	if (m == MAP_FAILED) {
		/* older kernels / qemu: copy */
		m = mmap((void *)dst, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		if (m == MAP_FAILED) {
			sysres_charge(-cost);
			rc = NX2H_ENOMEM;
			goto out;
		}
		memcpy(m, stage, len);
	}
	/* staging becomes inaccessible while mapped */
	mprotect(stage, len, PROT_NONE);
	mprotect((void *)dst, len, PROT_READ);
	for (int i = 0; i < count; i++) {
		int p = (r[i].prot & NX2H_PROT_R ? PROT_READ : 0) | (r[i].prot & NX2H_PROT_W ? PROT_WRITE : 0) |
			(r[i].prot & NX2H_PROT_X ? PROT_EXEC : 0);
		mprotect((void *)(dst + r[i].offset), r[i].size, p);
	}
	__builtin___clear_cache((char *)dst, (char *)dst + len);
	table_delta(dst, len, +1, 0, 1);
	images[slot] = (struct image_rec){ dst, len, stage, blocks, 1 };
	if (++S.st.image_maps > S.st.image_maps_peak)
		S.st.image_maps_peak = S.st.image_maps;
out:
	pthread_mutex_unlock(&S.lock);
	return rc;
}

int nx2h_image_unmap(uint64_t dst, void *stage, uint64_t len)
{
	pthread_mutex_lock(&S.lock);
	int rc = NX2H_EINVAL;
	for (int i = 0; i < MAX_IMAGE_MAPS; i++) {
		if (!images[i].used || images[i].dst != dst || images[i].len != len || images[i].stage != stage)
			continue;
		/* contents go back to the staging pages */
		mprotect((void *)dst, len, PROT_READ);
		mprotect(stage, len, PROT_READ | PROT_WRITE);
		memcpy(stage, (void *)dst, len);
		mmap((void *)dst, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
		sysres_charge(table_delta(dst, len, -1, 0, 1) - images[i].blocks);
		images[i].used = 0;
		S.st.image_maps--;
		rc = 0;
		break;
	}
	pthread_mutex_unlock(&S.lock);
	return rc;
}

int nx2h_image_write(uint64_t dst, const void *bytes, uint64_t len)
{
	pthread_mutex_lock(&S.lock);
	int rc = NX2H_EINVAL;
	for (int i = 0; i < MAX_IMAGE_MAPS; i++) {
		if (!images[i].used || dst < images[i].dst || dst + len > images[i].dst + images[i].len)
			continue;
		uint64_t pg = dst & ~(NX2H_PAGE - 1), pe = (dst + len + NX2H_PAGE - 1) & ~(NX2H_PAGE - 1);
		/* RO writes through its own alias; emulate by a short RW window
		 * (other threads must not run this code meanwhile: same rule as RO) */
		mprotect((void *)pg, pe - pg, PROT_READ | PROT_WRITE);
		memcpy((void *)dst, bytes, len);
		mprotect((void *)pg, pe - pg, PROT_READ | PROT_EXEC);
		__builtin___clear_cache((char *)dst, (char *)dst + len);
		rc = 0;
		break;
	}
	pthread_mutex_unlock(&S.lock);
	return rc;
}

void nx2h_icache_sync(uint64_t addr, uint64_t len)
{
	__builtin___clear_cache((char *)addr, (char *)(addr + len));
}

/* ---------- threads ---------- */
struct tstart { void (*fn)(void *); void *arg; void *stack; uint64_t size; int own_stack; };

static void *thread_tramp(void *p)
{
	struct tstart t = *(struct tstart *)p;
	free(p);
	t.fn(t.arg);
	return NULL;
}

int nx2h_thread_create(nx2h_thread_t *out, void (*fn)(void *), void *arg, void *stack, uint64_t size,
		       int core_hint)
{
	pthread_mutex_lock(&S.lock);
	int rc = 0;
	if (inject(&S.f_thread) || S.st.threads >= S.p->thread_limit) {
		S.st.failures_elimit++;
		rc = NX2H_ELIMIT;
	} else if ((rc = sysres_charge_kept((int64_t)COST_THREAD, sysres_reserve() / 2)) == 0) {
		if ((rc = mem_charge(stack ? 0 : (int64_t)size)))
			sysres_charge(-(int64_t)COST_THREAD);
	}
	if (!rc && ++S.st.threads > S.st.threads_peak)
		S.st.threads_peak = S.st.threads;
	pthread_mutex_unlock(&S.lock);
	if (rc)
		return rc;
	struct tstart *t = malloc(sizeof(*t));
	*t = (struct tstart){ fn, arg, stack, size, !stack };
	pthread_attr_t a;
	pthread_attr_init(&a);
	if (stack)
		pthread_attr_setstack(&a, stack, size);
	else
		pthread_attr_setstacksize(&a, size);
	pthread_t pt;
	if (pthread_create(&pt, &a, thread_tramp, t)) {
		free(t);
		pthread_attr_destroy(&a);
		pthread_mutex_lock(&S.lock);
		S.st.threads--;
		sysres_charge(-(int64_t)COST_THREAD);
		mem_charge(stack ? 0 : -(int64_t)size);
		pthread_mutex_unlock(&S.lock);
		return NX2H_ELIMIT;
	}
	pthread_attr_destroy(&a);
	*out = (nx2h_thread_t)pt;
	(void)core_hint;
	if (!stack) {
		pthread_mutex_lock(&S.lock);
		for (int i = 0; i < MAX_OWN_STACKS; i++)
			if (!own_stacks[i].t) {
				own_stacks[i].t = (uint64_t)pt;
				own_stacks[i].size = size;
				break;
			}
		pthread_mutex_unlock(&S.lock);
	}
	return 0;
}

void nx2h_thread_exit(void)
{
	pthread_exit(NULL);
}

int nx2h_thread_join(nx2h_thread_t t)
{
	/* as on Horizon: only threads of nx2h_thread_create, never the caller
	 * (LKL joins tid 0 after a failed create, and its own tid at halt) */
	if (!t || t == nx2h_thread_self())
		return NX2H_EINVAL;
	if (pthread_join((pthread_t)t, NULL))
		return NX2H_EINVAL;
	pthread_mutex_lock(&S.lock);
	S.st.threads--;
	sysres_charge(-(int64_t)COST_THREAD);
	/* own stacks were charged; caller-provided stacks were not */
	for (int i = 0; i < MAX_OWN_STACKS; i++)
		if (own_stacks[i].t == t) {
			mem_charge(-(int64_t)own_stacks[i].size);
			own_stacks[i].t = 0;
			break;
		}
	pthread_mutex_unlock(&S.lock);
	return 0;
}

nx2h_thread_t nx2h_thread_self(void)
{
	return (nx2h_thread_t)pthread_self() ^ (S.f_selfid ? 0x10 : 0);
}

static volatile uint64_t probe_seen;
static void probe_entry(void *arg) { (void)arg; probe_seen = nx2h_thread_self(); }
int nx2h_thread_selftest(void)
{
	nx2h_thread_t t = 0;
	probe_seen = 0;
	if (nx2h_thread_create(&t, probe_entry, NULL, NULL, 64 * 1024, -1))
		return -1;
	uint64_t id = t;
	nx2h_thread_join(t);
	return probe_seen == id && id != nx2h_thread_self();
}

uint64_t nx2h_thread_cpu_ns(nx2h_thread_t t)
{
	clockid_t c;
	struct timespec ts;
	if (pthread_getcpuclockid((pthread_t)t, &c) || clock_gettime(c, &ts))
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void nx2h_yield(void) { sched_yield(); }

void nx2h_sleep_ns(uint64_t ns)
{
	struct timespec ts = { (time_t)(ns / 1000000000ULL), (long)(ns % 1000000000ULL) };
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
		;
}

int nx2h_wait_on_address(volatile uint32_t *addr, uint32_t expected, int64_t timeout_ns)
{
	struct timespec ts, *tp = NULL;
	if (timeout_ns >= 0) {
		ts.tv_sec = timeout_ns / 1000000000LL;
		ts.tv_nsec = timeout_ns % 1000000000LL;
		tp = &ts;
	}
	long r = syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expected, tp, NULL, 0);
	if (r < 0 && errno == ETIMEDOUT)
		return NX2H_ETIMEDOUT;
	return 0;
}

int nx2h_wake_address(volatile uint32_t *addr, int count)
{
	long r = syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, count, NULL, NULL, 0);
	return r < 0 ? NX2H_EINVAL : (int)r;
}

/* ---------- thread-local slots ---------- */
int nx2h_tls_alloc(nx2h_tls_key *key, void (*destructor)(void *))
{
	pthread_key_t k;
	if (pthread_key_create(&k, destructor))
		return NX2H_ELIMIT;
	*key = (nx2h_tls_key)k;
	return 0;
}
void nx2h_tls_free(nx2h_tls_key key) { pthread_key_delete((pthread_key_t)key); }
int nx2h_tls_set(nx2h_tls_key key, void *v) { return pthread_setspecific((pthread_key_t)key, v) ? NX2H_EINVAL : 0; }
void *nx2h_tls_get(nx2h_tls_key key) { return pthread_getspecific((pthread_key_t)key); }

/* ---------- time, random, paths, exit ---------- */
uint64_t nx2h_monotonic_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

int64_t nx2h_wall_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

/* ---- network: the PC's sockets; its resolver from /etc/resolv.conf ---- */
static int sim_net_ready;
int nx2h_net_ready(void) { return sim_net_ready; }

int nx2h_net_init(uint32_t *dns, uint32_t *dns2)
{
	*dns = *dns2 = 0;
	if (getenv("NX2SIM_NO_NET"))
		return NX2H_EINVAL;
	FILE *f = fopen("/etc/resolv.conf", "r");
	char line[256];
	while (f && fgets(line, sizeof(line), f)) {
		char ip[64];
		if (sscanf(line, "nameserver %63s", ip) == 1 && strchr(ip, '.')) {
			struct in_addr a;
			if (inet_aton(ip, &a)) {
				if (!*dns)
					*dns = a.s_addr;
				else if (!*dns2)
					*dns2 = a.s_addr;
			}
		}
	}
	if (f)
		fclose(f);
	sim_net_ready = 1;
	return 0;
}

void nx2h_random(void *buf, size_t len)
{
	size_t done = 0;
	while (done < len) {
		ssize_t r = getrandom((char *)buf + done, len - done, 0);
		if (r > 0)
			done += (size_t)r;
	}
}

const char *nx2h_app_dir(void) { return S.app_dir; }
const char *nx2h_diag_dir(void) { return S.diag_dir; }
const char *nx2h_exchange_dir(void) { return S.exch_dir; }

void nx2h_exit(int code)
{
	nx2diag_flush(1);
	_exit(code);
}
