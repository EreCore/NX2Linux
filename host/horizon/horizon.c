/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2host for Horizon (Nintendo Switch 2, libounce, under kaiHEN).
 *
 * Memory, as a game's process under kaiHEN may use it:
 *   data   page-aligned heap memory, svcSetMemoryPermission R/RW/none.
 *          The kaiHEN process (kaihen/bin/hen/exefs.nsp, main.npdm ACI0)
 *          permits only SVC 01-29, 34, 35, 40-45, 51, 52: no
 *          svcMapPhysicalMemory (2C/2D) and no resource-limit queries
 *          (30/31). Calling a SVC the process lacks ends it at once; that
 *          killed every 0.2.1 start in stage 4 (resource limits). hbloader's
 *          syscall hints claim nearly every SVC, so they cannot tell.
 *          tools/check-svc.py refuses NROs that contain a forbidden SVC.
 *   images kaiHEN's RO on the ldr:ro session hbloader hands every NRO:
 *          MapJitImage (65017), UnmapJitCode (65011), WriteCode (65018).
 *          Protocol: kaiHEN libkaihen/include/kaihen/protocol.h (ISC);
 *          this is an independent client of it.
 * Every resource the game's process has is reported at start
 * (system resource, memory, heap) - the sandbox's profiles are corrected
 * from these lines.
 */
#include <errno.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <switch.h>
#include <switch2/memory/heap.h>


#include "nx2host.h"
#include "nx2diag.h"

#define GiB (1ULL << 30)
#define RO_MAP_JIT_IMAGE 65017
#define RO_UNMAP_JIT_CODE 65011
#define RO_WRITE_CODE 65018

static struct nx2h_info info;
static struct nx2h_stats st;
static Mutex lock;
static Service ro;
static int ro_ok;
static uint64_t mem_budget;
extern char *fake_heap_start, *fake_heap_end;   /* libounce's heap (its __libnx_initheap) */

typedef struct { u64 offset, size; u32 permission, reserved; } RoImageRange;
typedef struct { u64 address; u32 size, flags; } RoCodeWrite;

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
	default: return "?";
	}
}

static int map_rc(Result rc)
{
	if (R_SUCCEEDED(rc))
		return 0;
	if (rc == 0xce01)
		return NX2H_ERESOURCE;
	if (rc == 0x10801)
		return NX2H_ELIMIT;
	if (R_DESCRIPTION(rc) == KernelError_OutOfMemory || rc == 0xd001)
		return NX2H_ENOMEM;
	return NX2H_EINVAL;
}

static u64 get_info(u32 id, Handle h, u64 sub)
{
	u64 v = 0;
	svcGetInfo(&v, id, h, sub);
	return v;
}

static void log_limits(void)
{
	/* svcGetResourceLimitLimitValue/CurrentValue (30/31) are not in the
	 * kaiHEN process' SVC list: report what svcGetInfo gives instead */
	info.thread_limit = 0;
	NX2_LOGI(RES, 2010, "resource limits: not queried (SVC 30/31 not permitted for the kaiHEN process); memory %llu/%llu MiB, "
		 "system resource %llu/%llu KiB",
		 (unsigned long long)(get_info(InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0) >> 20),
		 (unsigned long long)(info.mem_total >> 20),
		 (unsigned long long)(get_info(InfoType_SystemResourceSizeUsed, CUR_PROCESS_HANDLE, 0) >> 10),
		 (unsigned long long)(info.sysres_total >> 10));
}

int nx2h_init(void)
{
	mutexInit(&lock);
	NX2_OP(BOOT, 2201, "nx2h_init: svcGetInfo program/memory");
	Handle self = CUR_PROCESS_HANDLE;
	snprintf(info.platform, sizeof(info.platform), "horizon");
	u64 pid = get_info(InfoType_ProgramId, self, 0);
	snprintf(info.host_title, sizeof(info.host_title), "%016llx", (unsigned long long)pid);
	snprintf(info.profile, sizeof(info.profile), "%s",
		 pid == 0x0100c3601518c000ULL ? "civ7" : pid == 0x0400c3f00006e000ULL ? "mkw" : "generic");
	info.cores = 6;
	info.mem_total = get_info(InfoType_TotalMemorySize, self, 0);
	u64 used = get_info(InfoType_UsedMemorySize, self, 0);
	info.sysres_total = get_info(InfoType_SystemResourceSizeTotal, self, 0);
	/* guest data always comes from the heap (no svcMapPhysicalMemory in
	 * the kaiHEN process): what the heap has left, less a reserve for the
	 * host side (console, sockets, the platform's own allocations) */
	(void)used;
	info.data_anywhere = 1;
	u64 hf = heapGetFreeSize();
	mem_budget = hf > (256ULL << 20) ? hf - (256ULL << 20) : 0;
	info.mem_avail_at_start = mem_budget;
	st.mem_free = mem_budget;

	NX2_OP(BOOT, 2202, "nx2h_init: alias region");
	/* data window: the alias region is the game's process' and unused by
	 * libnx; take up to 64 GiB of it */
	u64 alias = get_info(InfoType_AliasRegionAddress, self, 0), alias_sz = get_info(InfoType_AliasRegionSize, self, 0);
	u64 dsz = alias_sz > 2 * GiB ? alias_sz - 2 * GiB : alias_sz / 2;
	if (dsz > 64 * GiB)
		dsz = 64 * GiB;
	info.data_lo = alias + GiB;
	info.data_hi = info.data_lo + dsz;

	/* image window: code memory address space, reserved from libnx */
	NX2_OP(BOOT, 2203, "nx2h_init: virtmemFindCodeMemory");
	virtmemLock();
	void *im = NULL;
	u64 isz;
	/* every library takes ~4-5 MiB of this window (2 MiB pieces for its RW
	 * backing plus veneer slack): 16 GiB held ~3300, a Plasma session alone
	 * needs ~2000 (sandbox 0.5.0, 8 GiB: full after 1658). 64 GiB if the
	 * process' address space has it; RO's table (4096 images) is the limit. */
	for (isz = 64 * GiB; isz >= GiB && !im; isz /= 2)
		im = virtmemFindCodeMemory(isz, 0x10000);
	if (im) {
		isz *= 2;   /* the loop halved once after finding */
		virtmemAddReservation(im, isz);
	}
	virtmemUnlock();
	if (!im)
		return NX2H_ENOSPACE;
	info.image_lo = (u64)im;
	info.image_hi = (u64)im + isz;
	info.max_image_maps = 4096;

	NX2_OP(BOOT, 2204, "nx2h_init: ldr:ro override (image window %#llx, %llu GiB)", (unsigned long long)info.image_lo,
	       (unsigned long long)((info.image_hi - info.image_lo) >> 30));
	Handle s = smGetServiceOverride(smEncodeName("ldr:ro"));
	if (s != INVALID_HANDLE) {
		serviceCreate(&ro, s);
		ro.own_handle = 0;   /* hbloader's session: never closed here */
		ro_ok = 1;
	}
	/* conservative A78C capabilities, the same as host/sim (no CPUID: EL0
	 * reads of ID registers would end the process) */
	info.hwcap = (1 << 0) | (1 << 1) | (1 << 3) | (1 << 4) | (1 << 5) | (1 << 6) | (1 << 7) | (1 << 8) |
		     (1 << 9) | (1 << 10) | (1 << 12) | (1 << 15) | (1 << 16) | (1 << 20);
	info.hwcap2 = 0;
	return ro_ok ? 0 : NX2H_EINVAL;
}

void nx2h_log_heap(void)
{
	NX2_LOGI(MEM, 3050, "heap %p-%p (%llu MiB), malloc total %llu MiB free %llu MiB, override %d; unclaimed memory %llu MiB "
		 "-> guest data from %s", fake_heap_start, fake_heap_end,
		 (unsigned long long)((u64)(fake_heap_end - fake_heap_start) >> 20),
		 (unsigned long long)(heapGetTotalSize() >> 20), (unsigned long long)(heapGetFreeSize() >> 20),
		 envHasHeapOverride(), (unsigned long long)(mem_budget >> 20),
		 info.data_anywhere ? "the heap" : "svcMapPhysicalMemory");
}

const struct nx2h_info *nx2h_info(void) { return &info; }

void nx2h_stats(struct nx2h_stats *out)
{
	mutexLock(&lock);
	st.sysres_used = get_info(InfoType_SystemResourceSizeUsed, CUR_PROCESS_HANDLE, 0);
	if (st.sysres_used > st.sysres_peak)
		st.sysres_peak = st.sysres_used;
	*out = st;
	mutexUnlock(&lock);
}

void nx2h_report(const char *why)
{
	struct nx2h_stats s;
	nx2h_stats(&s);
	u64 used = get_info(InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
	NX2_LOGI(RES, 2000, "%s: title=%s process memory %llu/%llu MiB, NX2Linux data+images %llu MiB, sysres %llu/%llu KiB "
		 "(peak %llu), images %d (peak %d), threads %d (peak %d), fail enomem=%llu eres=%llu elimit=%llu",
		 why, info.host_title, (unsigned long long)(used >> 20), (unsigned long long)(info.mem_total >> 20),
		 (unsigned long long)(s.mem_used >> 20), (unsigned long long)(s.sysres_used >> 10),
		 (unsigned long long)(info.sysres_total >> 10), (unsigned long long)(s.sysres_peak >> 10), s.image_maps,
		 s.image_maps_peak, s.threads, s.threads_peak, (unsigned long long)s.failures_enomem,
		 (unsigned long long)s.failures_eresource, (unsigned long long)s.failures_elimit);
}

void nx2h_report_limits(void) { log_limits(); }

/* The kernel's resource pool of the process (KSystemResource) also holds the
 * memory blocks and page tables that every IPC call with mapped buffers
 * needs - the fs reads and writes of the disk and of the diagnostics log.
 * 0.4.1 under Civ VII (2048 KiB) used it up to 2040 KiB with KDE programs:
 * then SD card reads and writes failed (EIO), ext4 aborted its journal and
 * KDE's System Settings hung. New code images, threads and protection changes
 * are refused (as if the kernel had refused them) while less than a reserve
 * is left: a program may fail to load a library, the disk keeps working. */
static uint64_t sysres_reserve(void)
{
	/* an IPC call needs at most one or two 4 KiB pages of the pool (memory
	 * block objects); 64 KiB = 16 pages leave room for the disk, log and
	 * network threads at once. Civ VII: 64 of 2048 KiB, MKW: 1 MiB. */
	uint64_t r = info.sysres_total / 32;
	if (r < (64ULL << 10))
		r = 64ULL << 10;
	if (r > (1ULL << 20))
		r = 1ULL << 20;
	return r;
}

static int sysres_guard(uint64_t need, uint64_t reserve, const char *what)
{
	static unsigned refused;
	if (!info.sysres_total)
		return 0;
	u64 used = get_info(InfoType_SystemResourceSizeUsed, CUR_PROCESS_HANDLE, 0);
	if (used + need + reserve <= info.sysres_total)
		return 0;
	mutexLock(&lock);
	st.failures_eresource++;
	if (used > st.sysres_peak)
		st.sysres_peak = used;
	unsigned n = ++refused;
	mutexUnlock(&lock);
	if (n == 1 || n % 50 == 0)
		NX2_LOGW(RES, 2020, "system resource %llu/%llu KiB: %s refused (%u so far), %llu KiB stay reserved "
			 "for the SD card", (unsigned long long)(used >> 10), (unsigned long long)(info.sysres_total >> 10),
			 what, n, (unsigned long long)(reserve >> 10));
	return NX2H_ERESOURCE;
}

static int charge(int64_t bytes)
{
	if (bytes > 0 && st.mem_used + (uint64_t)bytes > mem_budget) {
		st.failures_enomem++;
		return NX2H_ENOMEM;
	}
	st.mem_used = (uint64_t)((int64_t)st.mem_used + bytes);
	st.mem_free = mem_budget - st.mem_used;
	return 0;
}

/* ---- the heap ----
 * 0.1.0 replaced libounce's __libnx_initheap to cut the loader's heap down
 * before main(); the first console start crashed before anything was shown,
 * and that code ran before any diagnostics could. Since 0.1.1 the heap is
 * libounce's, unchanged. When the process has too little unclaimed memory
 * for svcMapPhysicalMemory, the guest's data comes from the heap instead
 * (info.data_anywhere: the host chooses the address). */

#define MAX_HEAP_DATA 16384
static struct { u64 addr, len; } heap_data[MAX_HEAP_DATA];
static int heap_data_n;

static int heap_data_find(u64 addr)
{
	for (int i = 0; i < heap_data_n; i++)
		if (heap_data[i].addr == addr)
			return i;
	return -1;
}

/* ---- data ---- */
int nx2h_data_map(uint64_t *addr, uint64_t len)
{
	if (len % NX2H_PAGE)
		return NX2H_EINVAL;
	if (!*addr) {
		/* data_anywhere: page-aligned heap memory */
		if (!info.data_anywhere)
			return NX2H_EINVAL;
		mutexLock(&lock);
		int crc = heap_data_n >= MAX_HEAP_DATA ? NX2H_ENOMEM : charge((int64_t)len);
		mutexUnlock(&lock);
		if (crc)
			return crc;
		void *p = aligned_alloc(NX2H_PAGE, len);
		mutexLock(&lock);
		if (!p || heap_data_n >= MAX_HEAP_DATA) {
			charge(-(int64_t)len);
			st.failures_enomem++;
			mutexUnlock(&lock);
			free(p);
			return NX2H_ENOMEM;
		}
		heap_data[heap_data_n].addr = (u64)p;
		heap_data[heap_data_n].len = len;
		heap_data_n++;
		st.data_maps++;
		st.data_bytes += len;
		mutexUnlock(&lock);
		memset(p, 0, len);
		*addr = (u64)p;
		return 0;
	}
	/* a fixed address would need svcMapPhysicalMemory, which the kaiHEN
	 * process may not call */
	return NX2H_EINVAL;
}

int nx2h_data_protect(uint64_t addr, uint64_t len, int prot)
{
	if (prot & NX2H_PROT_X)
		return NX2H_EINVAL;
	/* splits memory blocks: half the reserve must stay */
	int g = sysres_guard(4096, sysres_reserve() / 2, "protection change");
	if (g)
		return g;
	u32 perm = (prot & NX2H_PROT_W) ? Perm_Rw : (prot & NX2H_PROT_R) ? Perm_R : Perm_None;
	return map_rc(svcSetMemoryPermission((void *)addr, len, perm));
}

int nx2h_data_unmap(uint64_t addr, uint64_t len)
{
	mutexLock(&lock);
	int hi = heap_data_find(addr);
	if (hi >= 0) {
		u64 l = heap_data[hi].len;
		heap_data[hi] = heap_data[--heap_data_n];
		st.data_maps--;
		st.data_bytes -= l;
		charge(-(int64_t)l);
		mutexUnlock(&lock);
		/* RW again before the allocator writes its free list into it;
		 * if that fails the block is leaked rather than faulting in free() */
		Result pr = svcSetMemoryPermission((void *)addr, l, Perm_Rw);
		if (R_SUCCEEDED(pr))
			free((void *)addr);
		else
			NX2_LOGE(MEM, 3052, "block %#llx not RW again (%#x): leaked", (unsigned long long)addr, pr);
		(void)len;
		return 0;
	}
	mutexUnlock(&lock);
	return NX2H_EINVAL;   /* not a heap block: nothing else is ever mapped */
}

/* ---- images ---- */
/* staging pages come from the heap (RO maps heap pages); the heap limits them */
void *nx2h_stage_alloc(uint64_t len)
{
	if (!len || len % NX2H_PAGE)
		return NULL;
	void *p = aligned_alloc(NX2H_PAGE, len);
	if (!p) {
		mutexLock(&lock);
		st.failures_enomem++;
		mutexUnlock(&lock);
		NX2_LOGW(MEM, 3041, "heap exhausted: no %llu KiB for an image (free %llu MiB)",
			 (unsigned long long)(len >> 10), (unsigned long long)(heapGetFreeSize() >> 20));
	}
	return p;
}

void nx2h_stage_free(void *p, uint64_t len)
{
	(void)len;
	free(p);
}

int nx2h_image_find(uint64_t len, uint64_t *addr) { (void)len; (void)addr; return NX2H_ENOSPACE; }

int nx2h_image_map(uint64_t dst, void *stage, uint64_t len, const struct nx2h_range *r, int count)
{
	if (!ro_ok || count > 32)
		return NX2H_EINVAL;
	/* page tables of the image (one per 2 MiB) and of its staging pages,
	 * memory blocks */
	int g = sysres_guard(16384 + ((len + (2ULL << 20) - 1) >> 21) * 2 * 4096, sysres_reserve(), "code image");
	if (g)
		return g;
	RoImageRange rr[32];
	for (int i = 0; i < count; i++) {
		if ((r[i].prot & NX2H_PROT_W) && (r[i].prot & NX2H_PROT_X))
			return NX2H_EINVAL;
		rr[i].offset = r[i].offset;
		rr[i].size = r[i].size;
		rr[i].permission = (r[i].prot & NX2H_PROT_X) ? Perm_Rx : (r[i].prot & NX2H_PROT_W) ? Perm_Rw : Perm_R;
		rr[i].reserved = 0;
	}
	armDCacheFlush(stage, len);
	const struct { u64 pid, dst, src, size, count; } in = { 0, dst, (u64)stage, len, (u64)count };
	Result rc = serviceDispatchIn(&ro, RO_MAP_JIT_IMAGE, in,
				      .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
				      .buffers = { { rr, (size_t)count * sizeof(rr[0]) } }, .in_send_pid = true);
	if (R_FAILED(rc)) {
		mutexLock(&lock);
		if (rc == 0xce01)
			st.failures_eresource++;
		mutexUnlock(&lock);
		NX2_LOGW(CODE, 4120, "RO MapJitImage %#llx %llu KiB: %#x", (unsigned long long)dst,
			 (unsigned long long)(len >> 10), rc);
		return map_rc(rc) == NX2H_EINVAL ? NX2H_EMAPS : map_rc(rc);
	}
	armICacheInvalidate((void *)dst, len);
	mutexLock(&lock);
	if (++st.image_maps > st.image_maps_peak)
		st.image_maps_peak = st.image_maps;
	mutexUnlock(&lock);
	return 0;
}

int nx2h_image_unmap(uint64_t dst, void *stage, uint64_t len)
{
	const struct { u64 pid, dst, src, size; } in = { 0, dst, (u64)stage, len };
	Result rc = serviceDispatchIn(&ro, RO_UNMAP_JIT_CODE, in, .in_send_pid = true);
	if (R_SUCCEEDED(rc)) {
		mutexLock(&lock);
		st.image_maps--;
		mutexUnlock(&lock);
	}
	return map_rc(rc);
}

int nx2h_image_write(uint64_t dst, const void *bytes, uint64_t len)
{
	RoCodeWrite w = { dst, (u32)len, 0 };
	const struct { u64 pid, count; } in = { 0, 1 };
	Result rc = serviceDispatchIn(&ro, RO_WRITE_CODE, in,
				      .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
							SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
				      .buffers = { { &w, sizeof(w) }, { bytes, len } }, .in_send_pid = true);
	if (R_SUCCEEDED(rc))
		armICacheInvalidate((void *)dst, len);
	return map_rc(rc);
}

void nx2h_icache_sync(uint64_t addr, uint64_t len) { armICacheInvalidate((void *)addr, len); }

/* ---- threads ---- */
#define TSTART_MAGIC 0x4e58325448524431ULL   /* "NX2THRD1" */
struct tstart { uint64_t magic; Thread t; void (*fn)(void *); void *arg; };

/* The identity nx2h_thread_create hands out must be what nx2h_thread_self
 * says inside that thread: LKL stores the first as a kernel thread's owner
 * (lkl_cpu_change_owner on every switch) and compares it with the second
 * (lkl_cpu_put). 0.2.2 returned the start block from create and the TLS
 * address from self, and every console start ended right after the kernel
 * came up: "kernel bug: lkl_cpu_put: unbalanced put?" (Civ VII and MKW,
 * 21.01 console clock). Threads not made here (main, libnx's) keep their
 * TLS address, which no create ever returns. */
static __thread uint64_t self_id;

static void tentry(void *p)
{
	struct tstart *s = p;
	self_id = (uint64_t)(uintptr_t)s;
	s->fn(s->arg);
}

int nx2h_thread_create(nx2h_thread_t *out, void (*fn)(void *), void *arg, void *stack, uint64_t size, int core)
{
	/* a thread's local storage page comes from the resource pool too;
	 * half the reserve, so kernel threads still get theirs first */
	int g = sysres_guard(4096, sysres_reserve() / 2, "thread");
	if (g)
		return g;
	struct tstart *s = calloc(1, sizeof(*s));
	if (!s)
		return NX2H_ENOMEM;
	s->magic = TSTART_MAGIC;
	s->fn = fn;
	s->arg = arg;
	Result rc = threadCreate(&s->t, tentry, s, stack, size, 0x2C, -2);
	if (R_SUCCEEDED(rc))
		rc = threadStart(&s->t);
	if (R_FAILED(rc)) {
		mutexLock(&lock);
		if (rc == 0xce01) st.failures_eresource++;
		if (rc == 0x10801) st.failures_elimit++;
		mutexUnlock(&lock);
		NX2_LOGW(THREAD, 5010, "thread not created: %#x (%d threads)", rc, st.threads);
		threadClose(&s->t);
		free(s);
		return map_rc(rc);
	}
	mutexLock(&lock);
	if (++st.threads > st.threads_peak)
		st.threads_peak = st.threads;
	mutexUnlock(&lock);
	*out = (nx2h_thread_t)s;
	(void)core;
	return 0;
}

void nx2h_thread_exit(void) { threadExit(); }

int nx2h_thread_join(nx2h_thread_t t)
{
	/* Only threads made here, never the caller itself: LKL's halt joins
	 * the tid of the calling host thread (on POSIX EDEADLK, harmless);
	 * read as a start block, the TLS address of the main thread would
	 * have been closed and freed (0.2.2). */
	struct tstart *s = (struct tstart *)(uintptr_t)t;
	if (!t || t == nx2h_thread_self() || t == (nx2h_thread_t)(uintptr_t)armGetTls() || s->magic != TSTART_MAGIC) {
		NX2_LOGW(THREAD, 5011, "join of %#llx refused: not a thread of nx2h_thread_create or the caller itself",
			 (unsigned long long)t);
		return NX2H_EINVAL;
	}
	threadWaitForExit(&s->t);
	threadClose(&s->t);
	s->magic = 0;
	free(s);
	mutexLock(&lock);
	st.threads--;
	mutexUnlock(&lock);
	return 0;
}

nx2h_thread_t nx2h_thread_self(void) { return self_id ? self_id : (nx2h_thread_t)(uintptr_t)armGetTls(); }

uint64_t nx2h_thread_cpu_ns(nx2h_thread_t t)
{
	(void)t;
	u64 ticks = 0;
	svcGetInfo(&ticks, InfoType_ThreadTickCount, CUR_THREAD_HANDLE, (u64)-1);
	return armTicksToNs(ticks);
}

void nx2h_yield(void) { svcSleepThread(YieldType_ToAnyThread); }
void nx2h_sleep_ns(uint64_t ns) { svcSleepThread((s64)ns); }

int nx2h_wait_on_address(volatile uint32_t *addr, uint32_t expected, int64_t timeout_ns)
{
	Result rc = svcWaitForAddress((void *)addr, ArbitrationType_WaitIfEqual, (s32)expected, timeout_ns);
	if (R_VALUE(rc) == KERNELRESULT(TimedOut))
		return NX2H_ETIMEDOUT;
	return 0;
}

int nx2h_wake_address(volatile uint32_t *addr, int count)
{
	svcSignalToAddress((void *)addr, SignalType_Signal, 0, count);
	return count;
}

int nx2h_tls_alloc(nx2h_tls_key *key, void (*destructor)(void *))
{
	s32 slot = threadTlsAlloc(destructor);
	if (slot < 0)
		return NX2H_ELIMIT;
	*key = slot;
	return 0;
}
void nx2h_tls_free(nx2h_tls_key key) { threadTlsFree(key); }
int nx2h_tls_set(nx2h_tls_key key, void *v) { threadTlsSet(key, v); return 0; }
void *nx2h_tls_get(nx2h_tls_key key) { return threadTlsGet(key); }

uint64_t nx2h_monotonic_ns(void) { return armTicksToNs(armGetSystemTick()); }

/* Horizon's clock (whole seconds) once, then the monotonic counter: a wall
 * clock that never steps back within a second (0.2.x mixed the two clocks'
 * parts). The guest's offset comes from SNTP (kernel/net/net.c). */
int64_t nx2h_wall_ns(void)
{
	static int64_t base;
	static uint64_t mono0;
	static int have;
	if (!have) {
		u64 t = 0;
		uint64_t m = nx2h_monotonic_ns();
		if (R_FAILED(timeGetCurrentTime(TimeType_Default, &t)))
			t = (u64)time(NULL);
		base = (int64_t)t * 1000000000LL;
		mono0 = m;
		__atomic_store_n(&have, 1, __ATOMIC_RELEASE);
	}
	return base + (int64_t)(nx2h_monotonic_ns() - mono0);
}

void nx2h_random(void *buf, size_t len) { randomGet(buf, len); }

/* ---- network ---- */
static int net_ready;

int nx2h_net_ready(void) { return net_ready; }

int nx2h_net_init(uint32_t *dns, uint32_t *dns2)
{
	if (net_ready)
		goto resolvers;
	/* Firefox Ounce's settings (gx/host_nx.c), working on the console under
	 * Civ VII and MKW: room for a browser's connections; else the default */
	SocketInitConfig config = *socketGetDefaultInitConfig();
	config.tcp_tx_buf_size = 0x4000;
	config.tcp_rx_buf_size = 0x8000;
	config.tcp_tx_buf_max_size = 0x100000;
	config.tcp_rx_buf_max_size = 0x100000;
	config.sb_efficiency = 8;
	NX2_OP(NET, 14010, "socketInitialize (large buffers)");
	Result rc = socketInitialize(&config);
	NX2_OP(NET, 14011, "socketInitialize = %#x", rc);
	if (R_FAILED(rc)) {
		NX2_OP(NET, 14012, "socketInitializeDefault");
		rc = socketInitializeDefault();
		NX2_OP(NET, 14013, "socketInitializeDefault = %#x", rc);
	}
	if (R_FAILED(rc)) {
		NX2_LOGW(NET, 14014, "no sockets: %#x", rc);
		return NX2H_EINVAL;
	}
	net_ready = 1;
resolvers:
	*dns = *dns2 = 0;
	NX2_OP(NET, 14015, "nifm: resolvers");
	if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
		u32 addr = 0, mask = 0, gw = 0, d1 = 0, d2 = 0;
		if (R_SUCCEEDED(nifmGetCurrentIpConfigInfo(&addr, &mask, &gw, &d1, &d2))) {
			*dns = d1;
			*dns2 = d2;
		}
		nifmExit();
	}
	return 0;
}

const char *nx2h_app_dir(void) { return "sdmc:/switch/NX2Linux"; }
const char *nx2h_diag_dir(void) { return "sdmc:/NX2Diagnostics/NX2Linux"; }
const char *nx2h_exchange_dir(void) { return "sdmc:/NX2Linux"; }

/* Hands back what is left (guest data in the heap may still carry changed
 * rights) and checks that every block of the heap is plain RW heap memory
 * again, as the loader and the next program expect. Returns the number of
 * heap blocks that are not. */
int nx2h_fini(void)
{
	mutexLock(&lock);
	int left = heap_data_n, kept = 0;
	while (heap_data_n) {
		heap_data_n--;
		u64 a = heap_data[heap_data_n].addr, l = heap_data[heap_data_n].len;
		if (R_SUCCEEDED(svcSetMemoryPermission((void *)a, l, Perm_Rw)))
			free((void *)a);
		else
			kept++;
		st.data_maps--;
		st.data_bytes -= l;
		charge(-(int64_t)l);
	}
	mutexUnlock(&lock);
	if (left)
		NX2_LOGW(MEM, 3050, "%d guest data blocks still held at exit, released (%d could not be made RW)", left,
			 kept);
	/* Only the heap libounce gave this program (fake_heap), not the game's
	 * own: every block there should be plain RW heap again. Device-mapped
	 * blocks (the console's framebuffer until consoleExit) do not count. */
	int odd = kept;
	for (u64 a = (u64)fake_heap_start; a < (u64)fake_heap_end;) {
		MemoryInfo mi = { 0 };
		u32 pi;
		if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !mi.size)
			break;
		if ((mi.type & 0xff) == MemType_Heap && (mi.perm != Perm_Rw || (mi.attr & ~MemAttr_IsDeviceMapped))) {
			if (odd < 16)
				NX2_LOGW(MEM, 3051, "heap block %#llx+%#llx type %#x attr %#x perm %#x",
					 (unsigned long long)mi.addr, (unsigned long long)mi.size, mi.type, mi.attr, mi.perm);
			odd++;
		}
		a = mi.addr + mi.size;
	}
	if (ro_ok) {
		serviceClose(&ro);
		ro_ok = 0;
	}
	return odd;
}

/* Fatal end (kernel bug/panic, a guest fault). exit() would run libnx's
 * teardown (services, fs, heap) under the feet of LKL's other threads and
 * take the host game down with a crash report. With threads of ours alive
 * the process ends at once instead (svcExitProcess, SVC 07): the log is on
 * the card, the game closes to HOME. Without any (before the kernel): as
 * before, back to the loader. */
void nx2h_exit(int code)
{
	nx2diag_flush(1);
	/* no lock: the fatal path may come from inside one of ours */
	int alive = __atomic_load_n(&st.threads, __ATOMIC_RELAXED);
	if (alive > 0 || self_id) {
		NX2_LOGF(BOOT, 2390, "fatal end with %d threads alive (code %d): svcExitProcess", alive, code);
		nx2diag_flush(1);
		svcExitProcess();
	}
	exit(code);
}

/* Contract check on the console: the id create hands out is the id the
 * thread sees as its own (LKL relies on it). 1: holds, 0: broken. */
static volatile uint64_t probe_seen;
static void probe_entry(void *arg) { (void)arg; probe_seen = nx2h_thread_self(); }
int nx2h_thread_selftest(void)
{
	nx2h_thread_t t = 0;
	probe_seen = 0;
	if (nx2h_thread_create(&t, probe_entry, NULL, NULL, 16 * 1024, -1))
		return -1;
	uint64_t id = t;
	nx2h_thread_join(t);
	return probe_seen == id && id != nx2h_thread_self();
}

/* the trampoline's thread lookup key on Horizon: the thread's TLS region */
uint64_t nx2_host_key(void) { return (uint64_t)(uintptr_t)armGetTls(); }
