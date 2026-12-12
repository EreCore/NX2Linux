/* SPDX-License-Identifier: GPL-2.0-or-later
 * NX2Linux bring-up ladder: separate, separately linked NROs that each add
 * one layer, so a crash before main() or before the first log line can be
 * pinned to the first layer that brings it (a run-time switch inside one
 * big NRO cannot do that: its loader-time faults hit every stage).
 *
 *   PROBE_LEVEL 1  libounce only: console, pad, one stdio file, exit
 *   PROBE_LEVEL 2  + NX2Diagnostics (session log, lastop, crash report)
 *   PROBE_LEVEL 3  + NX2Linux host layer: nx2h_init, limits, heap report
 *   PROBE_LEVEL 4  + kaiHEN RO: MapJitImage, run mapped code, unmap
 *   PROBE_LEVEL 5  + the whole runtime and the LKL kernel linked in (its
 *                    .data/.data.lkl_rodata relocated by the start code), not
 *                    started
 * The full NX2Linux-dev.nro is the next rung (kernel, disk, programs,
 * bridge), with its stage markers 0-8 in the session log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <switch.h>

#if PROBE_LEVEL >= 2
#include "nx2diag.h"
#endif
#if PROBE_LEVEL >= 3
#include "nx2host.h"
void nx2h_report_limits(void);
void nx2h_log_heap(void);
#endif
#if PROBE_LEVEL >= 4
#include "rt.h"
#include "mm/va.h"
#endif
#if PROBE_LEVEL >= 5
#include <lkl.h>
#include "nx2kernel.h"
/* keeps the kernel and the runtime in the link without running them */
void *volatile nx2probe_keep[] = { (void *)nx2k_start, (void *)nx2_spawn, (void *)lkl_sys_mount };
#endif

/* own folder: the ladder must not touch the main build's lastop/active.session */
#define PROBE_DIR "sdmc:/NX2Diagnostics/NX2Linux/Stages"
#define XSTR(x) STR(x)
#define STR(x) #x

static FILE *plain;   /* level 1's own record, written with stdio only */

static void mark(const char *fmt, ...)
{
	char b[300];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	printf("%s\n", b);
	consoleUpdate(NULL);
	if (plain) {
		fprintf(plain, "%s\n", b);
		fflush(plain);
		fsync(fileno(plain));
	}
#if PROBE_LEVEL >= 2
	NX2_OP(BOOT, 2400, "%s", b);
#endif
}

#if PROBE_LEVEL >= 4
static int ro_test(void)
{
	void *st = nx2h_stage_alloc(2 * 4096);
	if (!st)
		return -1;
	memset(st, 0, 2 * 4096);
	((uint32_t *)st)[0] = 0x52800540;   /* mov w0, #42 */
	((uint32_t *)st)[1] = 0xd65f03c0;   /* ret */
	uint64_t dst = nx2_va_alloc(NX2_VA_IMAGE, 2 * 4096, 65536, 0);
	struct nx2h_range r[] = { { 0, 4096, NX2H_PROT_R | NX2H_PROT_X }, { 4096, 4096, NX2H_PROT_R | NX2H_PROT_W } };
	if (!dst || nx2h_image_map(dst, st, 2 * 4096, r, 2)) {
		nx2h_stage_free(st, 2 * 4096);
		return -1;
	}
	mark("RO: code mapped at %#llx, calling it", (unsigned long long)dst);
	int v = ((int (*)(void))dst)();
	*(volatile uint32_t *)(dst + 4096) = 7;
	int rc = nx2h_image_unmap(dst, st, 2 * 4096);
	nx2h_stage_free(st, 2 * 4096);
	nx2_va_free(NX2_VA_IMAGE, dst, 2 * 4096);
	mark("RO: result %d (expected 42), unmap %s", v, rc ? "error" : "ok");
	return v == 42 && !rc ? 0 : -1;
}
#endif

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	mkdir("sdmc:/NX2Diagnostics", 0777);
	mkdir("sdmc:/NX2Diagnostics/NX2Linux", 0777);
	mkdir(PROBE_DIR, 0777);
	plain = fopen(PROBE_DIR "/stage" XSTR(PROBE_LEVEL) ".txt", "w");
	consoleInit(NULL);
	padConfigureInput(1, HidNpadStyleSet_NpadStandard);
	PadState pad;
	padInitializeDefault(&pad);
	mark("NX2Linux stage %d (%s) – main reached", PROBE_LEVEL, NX2_BUILD_ID);
	u64 heap = 0, used = 0, total = 0;
	svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&heap, InfoType_HeapRegionSize, CUR_PROCESS_HANDLE, 0);
	mark("memory %llu/%llu MiB, heap region %llu MiB", (unsigned long long)(used >> 20),
	     (unsigned long long)(total >> 20), (unsigned long long)(heap >> 20));

#if PROBE_LEVEL >= 2
	struct nx2diag_options o = { .directory = PROBE_DIR, .app = "NX2Linux-Stage" XSTR(PROBE_LEVEL),
				     .version = NX2_VERSION, .build_id = NX2_BUILD_ID, .host_title = "?", .ops_to_log = 1 };
	struct nx2diag_previous prev;
	nx2diag_open(&o, &prev);
	mark("Diagnostics ready");
	if (prev.unclean)
		mark("Previous session ended unexpectedly. Last operation: %s", prev.last_op[0] ? prev.last_op : "?");
#endif
#if PROBE_LEVEL >= 3
	int hrc = nx2h_init();
	const struct nx2h_info *hi = nx2h_info();
	mark("host layer: %s, host %s (%s), data %s", hrc ? "error" : "ok", hi->host_title, hi->profile,
	     hi->data_anywhere ? "from the heap" : "svcMapPhysicalMemory");
	nx2h_report_limits();
	nx2h_log_heap();
	nx2h_report("probe");
	{
		int tst = nx2h_thread_selftest();
		mark("Thread identity: %s", tst > 0 ? "ok" : tst == 0 ? "BROKEN (create != self)" : "no thread");
	}
#endif
#if PROBE_LEVEL >= 4
	if (!hrc) {
		nx2_va_init(hi->data_lo, hi->data_hi, hi->image_lo, hi->image_hi);
		mark("RO test %s", ro_test() ? "FAILED" : "passed");
	}
#endif
#if PROBE_LEVEL >= 5
	mark("kernel and runtime linked (not started): %p", nx2probe_keep[0]);
#endif
	mark("stage %d passed. Plus: back to Sphaira", PROBE_LEVEL);
	while (appletMainLoop()) {
		padUpdate(&pad);
		if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
			break;
		svcSleepThread(16000000);
	}
#if PROBE_LEVEL >= 3
	int odd = nx2h_fini();
	mark("heap after exit: %d unexpected blocks", odd);
#endif
#if PROBE_LEVEL >= 2
	nx2diag_close("Plus");
#endif
	if (plain)
		fclose(plain);
	static const char menu[] = "sdmc:/hbmenu.nro";
	FILE *f = envHasNextLoad() ? fopen(menu, "rb") : NULL;
	if (f) {
		fclose(f);
		envSetNextLoad(menu, menu);
	}
	consoleExit(NULL);
	return 0;
}
