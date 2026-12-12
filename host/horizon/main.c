/* SPDX-License-Identifier: GPL-2.0-or-later
 * NX2Linux.nro, development build: the first hardware stage.
 *
 * It is a self-test, not yet the desktop: it measures what the host game
 * really allows and checks every layer that the sandbox could only model -
 * kaiHEN RO image mapping and executing mapped code, data memory, threads,
 * the kernel, the root disk on the card, and real Arch Linux ARM programs.
 * Every step is logged to sdmc:/NX2Diagnostics/NX2Linux/ before it runs
 * (a fault ends the game's process without a word), and shown on screen.
 * Plus opens "Close NX2Linux?"; closing stops the guest programs,
 * syncs and unmounts the disk and halts the kernel before returning to the
 * homebrew menu.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <lkl.h>

#include "nx2host.h"
#include "nx2diag.h"
#include "nx2kernel.h"
#include "nx2blk.h"
#include "rt.h"
#include "mm/va.h"
#include "terminal.h"
#ifdef NX2_WITH_BRIDGE
#include "bridge.h"
#include <arpa/inet.h>
#endif

void nx2h_report_limits(void);
void nx2h_log_heap(void);

static PadState pad;
static int lines_shown;
static int exit_requested;   /* appletMainLoop() said the system wants us gone */
static int console_ok;

static void say(const char *fmt, ...)
{
	char b[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	NX2_LOGI(BOOT, 2100, "%s", b);
	if (console_ok) {
		printf("%s\n", b);
		consoleUpdate(NULL);
	}
	lines_shown++;
}

static int plus_dialog(void)
{
	if (!console_ok)
		return 1;
	printf("\n\x1b[7m Quit NX2Linux? \x1b[0m   A: Quit   B: Cancel\n");
	consoleUpdate(NULL);
	for (;;) {
		if (!appletMainLoop()) {
			exit_requested = 1;   /* HOME → close: shut down in order */
			return 1;
		}
		padUpdate(&pad);
		u64 d = padGetButtonsDown(&pad);
		if (d & HidNpadButton_A)
			return 1;
		if (d & HidNpadButton_B) {
			say("Resuming NX2Linux");
			return 0;
		}
		svcSleepThread(16000000);
	}
}

/* runs a guest program, its output to screen and log */
static int out_pipe[2];
static int run_guest(const char *path, char *const argv[])
{
	char *envp[] = { "PATH=/usr/local/sbin:/usr/local/bin:/usr/bin", "HOME=/root", "TERM=dumb", "LANG=C.UTF-8", NULL };
	uint64_t t0 = nx2h_monotonic_ns();
	long pid = nx2_spawn(path, argv, envp);
	if (pid < 0) {
		say("  %s: start failed (%ld)", path, pid);
		return -1;
	}
	int wst = 0;
	char buf[1024];
	uint64_t killed_at = 0;
	for (int killed = 0;;) {
		if (!killed && !appletMainLoop()) {
			/* the system asks to exit: stop the program, then shut down */
			lkl_sys_kill((int)pid, 9);
			exit_requested = killed = 1;
			killed_at = nx2h_monotonic_ns();
		}
		if (killed && nx2h_monotonic_ns() - killed_at > 5000000000ULL) {
			NX2_LOGW(BOOT, 2102, "%s: still running after SIGKILL, ends with the kernel", path);
			return -1;
		}
		long n = lkl_sys_read(out_pipe[0], buf, sizeof(buf) - 1);
		if (n > 0) {
			buf[n] = 0;
			if (console_ok) {
				printf("%s", buf);
				consoleUpdate(NULL);
			}
			NX2_LOGI(BOOT, 2101, "Output: %s", buf);
			continue;
		}
		nx2_reap_orphans();
		long w = nx2_wait_child(pid, &wst, 1 /* WNOHANG */);
		if (w == pid)
			break;
		nx2_reap_threads();
		svcSleepThread(20000000);
	}
	int status = (wst & 0x7f) ? 128 + (wst & 0x7f) : (wst >> 8) & 0xff;
	say("  -> %s exited with %d after %.0f ms", path, status, (nx2h_monotonic_ns() - t0) / 1e6);
	return status;
}

/* The guest's network (terminal menu): virtio-net + NAT of the host's
 * sockets, the guest's resolver, the clock by SNTP. */
static void net_on(char *msg, size_t size)
{
	if (nx2k_net_up()) {
		snprintf(msg, size, "Network is already on (10.0.2.15)");
		return;
	}
	int nr = nx2k_net_start();
	if (nr) {
		snprintf(msg, size, "Network not available (%s)", nx2h_strerror(nr));
		return;
	}
	nx2k_net_guest_config();
	int64_t off = 0;
	if (!nx2k_time_sync("pool.ntp.org", &off) || !nx2k_time_sync("162.159.200.1", &off))
		snprintf(msg, size, "Network on (10.0.2.15), clock set (offset %.0f s)", off / 1e9);
	else
		snprintf(msg, size, "Network on (10.0.2.15), clock not synchronised");
}

#ifdef NX2_WITH_BRIDGE
/* Development Bridge on (Y in the self-test screen, or the terminal's menu).
 * Every step is an op on the card: 0.2.4 ended without a line after
 * socketInitializeDefault on the console. */
static int net_ok;
static void bridge_on(char *msg, size_t size)
{
	if (!net_ok) {
		/* the same sockets as the guest network (ops net 14010-14015) */
		uint32_t d1, d2;
		NX2_OP(BRIDGE, 13050, "host sockets");
		int nr = nx2h_net_init(&d1, &d2);
		NX2_OP(BRIDGE, 13051, "host sockets = %d", nr);
		if (nr) {
			snprintf(msg, size, "Network not available (%s)", nx2h_strerror(nr));
			return;
		}
		net_ok = 1;
	}
	static const struct nx2_bridge_ops ops = { nx2_guest_exec, NULL };
	NX2_OP(BRIDGE, 13052, "nx2_bridge_start");
	if (nx2_bridge_start(&ops, nx2h_app_dir(), nx2h_diag_dir(), 60)) {
		snprintf(msg, size, "Bridge could not start (see the log)");
		return;
	}
	NX2_OP(BRIDGE, 13053, "gethostid");
	struct in_addr ip = { (in_addr_t)gethostid() };
	const char *code = nx2_bridge_pairing_code();
	NX2_OP(BRIDGE, 13054, "bridge on, %s", code ? "pairing open" : "paired");
	if (code)
		snprintf(msg, size, "%s:%d  Pairing code: %.13s-%s", inet_ntoa(ip), NX2_BRIDGE_PORT, code, code + 13);
	else
		snprintf(msg, size, "%s:%d  already paired", inet_ntoa(ip), NX2_BRIDGE_PORT);
}

static void bridge_revoke(char *msg, size_t size)
{
	nx2_bridge_stop();
	nx2_bridge_revoke();
	snprintf(msg, size, "Pairing revoked, bridge off");
}

static const char *bridge_state(void) { return nx2_bridge_state(); }
#endif

/* code mapped through RO and run: the one thing the sandbox cannot prove */
static int test_ro_image(void)
{
	const struct nx2h_info *in = nx2h_info();
	void *st = nx2h_stage_alloc(2 * 4096);
	if (!st)
		return -1;
	memset(st, 0, 2 * 4096);
	uint32_t *code = st;
	code[0] = 0x52800540;   /* mov w0, #42 */
	code[1] = 0xd65f03c0;   /* ret */
	uint64_t dst = nx2_va_alloc(NX2_VA_IMAGE, 2 * 4096, 65536, 0);
	if (!dst) {
		nx2h_stage_free(st, 2 * 4096);
		say("  RO image: no free address range");
		return -1;
	}
	struct nx2h_range r[] = { { 0, 4096, NX2H_PROT_R | NX2H_PROT_X }, { 4096, 4096, NX2H_PROT_R | NX2H_PROT_W } };
	NX2_OP(CODE, 4200, "selftest MapJitImage dst=%#llx stage=%p", (unsigned long long)dst, st);
	int rc = nx2h_image_map(dst, st, 2 * 4096, r, 2);
	if (rc) {
		nx2h_stage_free(st, 2 * 4096);
		nx2_va_free(NX2_VA_IMAGE, dst, 2 * 4096);
		say("  RO MapJitImage: error %s", nx2h_strerror(rc));
		return -1;
	}
	NX2_OP(CODE, 4201, "selftest call mapped code");
	int v = ((int (*)(void))dst)();
	NX2_OP(CODE, 4202, "selftest write RW page of the image (code returned %d)", v);
	*(volatile uint32_t *)(dst + 4096) = 7;   /* the RW page */
	NX2_OP(CODE, 4203, "selftest UnmapJitCode");
	rc = nx2h_image_unmap(dst, st, 2 * 4096);
	nx2h_stage_free(st, 2 * 4096);
	nx2_va_free(NX2_VA_IMAGE, dst, 2 * 4096);
	(void)in;
	say("  RO image: code ran, result %d (expected 42), unmap %s", v, rc ? "error" : "ok");
	return v == 42 && !rc ? 0 : -1;
}

/* Last steps of every exit: hand back what the platform layer still holds
 * (heap pages with changed rights, ldr:ro), check that the heap is plain
 * again, ask the loader for Sphaira, close the log. */
static void finish(const char *why)
{
	/* the console's framebuffer first, so the heap check sees only ours */
	if (console_ok)
		consoleExit(NULL);
	console_ok = 0;
	NX2_OP(SHUTDOWN, 30010, "releasing the platform");
	int odd = nx2h_fini();
	if (odd)
		NX2_LOGW(SHUTDOWN, 30011, "heap after exit: %d blocks not free/RW (details above)", odd);
	else
		NX2_LOGI(SHUTDOWN, 30012, "heap after exit: all free and RW");
	/* back to Sphaira only on our own exit; on HOME the system wants the
	 * process gone and another program loaded would fight that */
	static const char menu[] = "sdmc:/hbmenu.nro";
	FILE *f = !exit_requested && envHasNextLoad() ? fopen(menu, "rb") : NULL;
	if (f) {
		fclose(f);
		Result rc = envSetNextLoad(menu, menu);
		NX2_LOGI(SHUTDOWN, 30013, "Sphaira as the next program: %#x", rc);
	}
	nx2diag_close(why);
}

/* Bring-up stages: each is written to the card (synced) before and after
 * it runs, so the last line on the card names the step a crash happened in.
 * sdmc:/switch/NX2Linux/stage.txt with a number stops after that stage. */
static int max_stage = 99;
static int stage(int n, const char *what)
{
	NX2_OP(BOOT, 2300 + n, "stage %d: %s", n, what);
	if (n > max_stage) {
		NX2_LOGW(BOOT, 2399, "stopped before stage %d (stage.txt)", n);
		return 0;
	}
	return 1;
}
static void stage_done(int n) { NX2_OP(BOOT, 2350 + n, "stage %d done", n); }

int main(int argc, char **argv)
{
	/* Stage 0: diagnostics first, before anything that touches the GPU,
	 * the heap layout or kaiHEN. fsdev is mounted by libounce's __appInit. */
	u64 host_pid = 0;
	char host_title[20] = "?";
	if (R_SUCCEEDED(svcGetInfo(&host_pid, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)))
		snprintf(host_title, sizeof(host_title), "%016llx", (unsigned long long)host_pid);
	struct nx2diag_options o = { .directory = nx2h_diag_dir(), .app = "NX2Linux", .version = NX2_VERSION,
				     .build_id = NX2_BUILD_ID, .host_title = host_title, .ops_to_log = 1 };
	struct nx2diag_previous prev;
	nx2diag_open(&o, &prev);
	NX2_OP(BOOT, 2300, "stage 0: main reached, diagnostics open");
#ifdef NX2_WITH_BRIDGE
	nx2_bridge_apply_staged_update(nx2h_app_dir(), "NX2Linux-dev.nro");
#endif
	FILE *sf = fopen("sdmc:/switch/NX2Linux/stage.txt", "r");
	if (sf) {
		if (fscanf(sf, "%d", &max_stage) != 1)
			max_stage = 99;
		fclose(sf);
		NX2_LOGW(BOOT, 2398, "stage.txt: at most stage %d", max_stage);
	}
	if (stage(1, "consoleInit")) {
		consoleInit(NULL);
		console_ok = 1;
		stage_done(1);
	}
	if (stage(2, "input")) {
		padConfigureInput(8, HidNpadStyleSet_NpadStandard);
		padInitializeAny(&pad);
		stage_done(2);
	}
	if (console_ok) {
		printf("\x1b[1mNX2Linux %s\x1b[0m  (startup checks)\n\n", NX2_BUILD_ID);
		consoleUpdate(NULL);
	}
	if (prev.unclean)
		say("The last session ended unexpectedly: %s", prev.last_op[0] ? prev.last_op : "?");

	/* guests reading CNTFRQ_EL0 get the counter CNTPCT_EL0 really runs at */
	extern uint64_t nx2_rewrite_cntfrq;
	nx2_rewrite_cntfrq = armGetSystemTickFreq();
	int hrc = NX2H_EINVAL;
	if (stage(3, "platform (memory regions, ldr:ro)")) {
		hrc = nx2h_init();
		stage_done(3);
	}
	const struct nx2h_info *hi = nx2h_info();
	say("Host game %s (profile %s), memory %llu MiB, kernel resource %llu KiB", hi->host_title, hi->profile,
	    (unsigned long long)(hi->mem_total >> 20), (unsigned long long)(hi->sysres_total >> 10));
	if (stage(4, "resource limits and heap")) {
		nx2h_report_limits();
		nx2h_log_heap();
		nx2h_report("start");
		int tst = nx2h_thread_selftest();
		say("Thread identity: %s", tst > 0 ? "ok" : tst == 0 ? "BROKEN (create != self)" : "no thread");
		if (tst <= 0) {
			NX2_LOGE(BOOT, 2391, "thread id self-test failed (%d): the kernel would stop at once", tst);
			hrc = hrc ? hrc : NX2H_EINVAL;
		}
		stage_done(4);
	}
	if (hrc) {
		say("Platform not available (%s): without ldr:ro from hbloader no program can run", nx2h_strerror(hrc));
		goto wait_exit;
	}
	say("data window %#llx-%#llx, code window %#llx-%#llx, data %s", (unsigned long long)hi->data_lo,
	    (unsigned long long)hi->data_hi, (unsigned long long)hi->image_lo, (unsigned long long)hi->image_hi,
	    hi->data_anywhere ? "from the heap" : "per svcMapPhysicalMemory");
	nx2_va_init(hi->data_lo, hi->data_hi, hi->image_lo, hi->image_hi);

	if (!stage(5, "map and run an RO image"))
		goto wait_exit;
	say("1/5 RO image mapping");
	if (test_ro_image())
		goto wait_exit;
	stage_done(5);
	if (!stage(6, "open the root disk"))
		goto wait_exit;
	say("2/5 root disk");
	char disk[256];
	snprintf(disk, sizeof(disk), "%s/disk/root", nx2h_app_dir());
	struct nx2_blk *b = nx2_blk_open(disk, 0);
	if (!b) {
		say("  no disk at %s.NNN", disk);
		goto wait_exit;
	}
	int id = nx2_blk_add(b);
	stage_done(6);
	if (!stage(7, "start the kernel"))
		goto wait_exit;
	say("3/5 Kernel");
	uint64_t mem = !strcmp(hi->profile, "civ7") ? (128ULL << 20) : (256ULL << 20);
	uint64_t t0 = nx2h_monotonic_ns();
	if (nx2k_start(mem, NULL)) {
		say("  kernel start failed");
		goto wait_exit;
	}
	char mnt[64];
	long r = nx2k_mount_root(id, mnt, sizeof(mnt));
	if (r < 0) {
		say("  ext4 not mounted (%ld)", r);
		goto stop_kernel;
	}
	lkl_sys_chroot(mnt);
	lkl_sys_chdir("/");
	lkl_sys_mount("proc", "/proc", "proc", 0, NULL);
	lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL);
	lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	lkl_sys_mkdir("/dev/pts", 0755);
	lkl_sys_mount("devpts", "/dev/pts", "devpts", 0, "ptmxmode=0666");
	nx2k_dev_setup();
	lkl_sys_mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
	lkl_sys_mount("tmpfs", "/run", "tmpfs", 0, NULL);
	say("  Kernel + Disk in %.0f ms", (nx2h_monotonic_ns() - t0) / 1e6);
	stage_done(7);
	nx2h_report("kernel up");
	{
		struct { uint64_t h, f, m; } dfl = { 0, 0, 0 };
		long sa[6] = { 17, (long)&dfl, 0, 8, 0, 0 };
		lkl_syscall(134, sa);
	}
	for (int i = 0; i < 3; i++)
		lkl_sys_open("/dev/null", LKL_O_RDWR, 0);
	lkl_sys_pipe2(out_pipe, LKL_O_CLOEXEC | LKL_O_NONBLOCK);
	lkl_sys_dup3(out_pipe[1], 1, 0);
	lkl_sys_dup3(out_pipe[1], 2, 0);
	lkl_sys_close(out_pipe[1]);

	if (!stage(8, "Arch Linux ARM programs"))
		goto stop_kernel_wait;
	say("4/5 Arch Linux ARM programs");
	char *a1[] = { "uname", "-a", NULL };
	run_guest("/usr/bin/uname", a1);
	if (exit_requested)
		goto stop_kernel_wait;
	char *a2[] = { "bash", "-c", "id; echo \"6*7=$((6*7))\"; ls /usr | wc -l; pacman --version | head -2", NULL };
	run_guest("/usr/bin/bash", a2);
	nx2h_report("programs");
	stage_done(8);
	say("5/5 done");

	/* Stage 9: the interactive terminal (login bash on a pty). The network
	 * is switched on from its menu: the terminal comes first, whatever the
	 * sockets do (0.2.4 ended without a line after socketInitializeDefault). */
	if (!exit_requested && stage(9, "Terminal")) {
#ifdef NX2_WITH_BRIDGE
		static const struct nx2_term_host th = { net_on, bridge_on, bridge_revoke, bridge_state };
#else
		static const struct nx2_term_host th = { net_on, NULL, NULL, NULL };
#endif
		if (console_ok)
			consoleExit(NULL);
		console_ok = 0;
		int tr = nx2_terminal_run(&pad, &th, &exit_requested);
		consoleInit(NULL);
		console_ok = 1;
		stage_done(9);
		if (tr >= 0)
			goto shutdown;
		say("Terminal not available (see the log)");
	}
	say("Plus: close NX2Linux");
stop_kernel_wait:
#ifdef NX2_WITH_BRIDGE
	say("Y: start the Development Bridge (60 min)   X: revoke pairing");
#endif
	for (;;) {
		if (exit_requested || !appletMainLoop()) {
			exit_requested = 1;
			break;
		}
		padUpdate(&pad);
		u64 down = padGetButtonsDown(&pad);
		if ((down & HidNpadButton_Plus) && plus_dialog())
			break;
#ifdef NX2_WITH_BRIDGE
		if (down & (HidNpadButton_Y | HidNpadButton_X)) {
			char msg[200];
			if (down & HidNpadButton_Y)
				bridge_on(msg, sizeof(msg));
			else
				bridge_revoke(msg, sizeof(msg));
			say("%s", msg);
		}
#endif
		svcSleepThread(16000000);
	}
shutdown:
#ifdef NX2_WITH_BRIDGE
	nx2_bridge_stop();
#endif
	say("Exit: syncing the file system");
	NX2_OP(SHUTDOWN, 30001, "sync");
	lkl_sys_sync();
	lkl_sys_umount("/run", 0);
	lkl_sys_umount("/tmp", 0);
	lkl_sys_umount("/dev/pts", 0);
	lkl_sys_umount("/dev", 0);
	lkl_sys_umount("/sys", 0);
	lkl_sys_umount("/proc", 0);
	/* the root read-only: ext4 writes its journal out and marks itself
	 * clean, so the next mount needs no recovery */
	NX2_OP(SHUTDOWN, 30002, "remount / read-only");
	long ro = lkl_sys_mount(NULL, "/", NULL, 32 | 1 /* MS_REMOUNT | MS_RDONLY */, NULL);
	if (ro)
		NX2_LOGW(SHUTDOWN, 30003, "remount / read-only: %ld (journal replayed at the next start)", ro);
	nx2_blk_report(b);
stop_kernel:
	say("stopping the kernel");
	nx2k_stop();   /* stops the network device (NAT) first */
	if (nx2h_net_ready())
		socketExit();
	nx2h_report("end");
	finish(exit_requested ? "HOME" : "Plus");
	return 0;

wait_exit:
	say("Plus: close NX2Linux");
	for (;;) {
		if (!appletMainLoop()) {
			exit_requested = 1;
			break;
		}
		padUpdate(&pad);
		if ((padGetButtonsDown(&pad) & HidNpadButton_Plus) && plus_dialog())
			break;
		svcSleepThread(16000000);
	}
	finish(exit_requested ? "HOME" : "selftest stopped");
	return 0;
}
