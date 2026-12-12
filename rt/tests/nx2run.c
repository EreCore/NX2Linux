/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2run - sandbox runner: boots NX2Linux's kernel from the segmented root
 * disk and runs one guest program with the runtime, as NX2Linux.nro will on
 * the console. Guest stdout/stderr go through a kernel pipe to the host.
 *
 *   NX2SIM_SD=<sd root> NX2SIM_PROFILE=mkw|civ7 qemu-aarch64 nx2run /usr/bin/echo hello
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <lkl.h>

#include "rt.h"
#include "mm/va.h"
#include "nx2diag.h"
#include "nx2kernel.h"
#include "nx2blk.h"
#ifdef NX2_WITH_BRIDGE
#include "bridge.h"
#endif

static int out_pipe[2];
static volatile int pump_done;

static void pump(void *arg)
{
	(void)arg;
	char buf[4096];
	for (;;) {
		long n = lkl_sys_read(out_pipe[0], buf, sizeof(buf));
		if (n <= 0)
			break;
		if (write(1, buf, (size_t)n) < 0)
			break;
	}
	pump_done = 1;
}

static void must(long r, const char *what)
{
	if (r < 0 && r != -17) {
		fprintf(stderr, "nx2run: %s: %ld\n", what, r);
		NX2_LOGF(BOOT, 2099, "%s failed: %ld", what, r);
		nx2diag_close("setup failed");
		exit(1);
	}
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: nx2run <guest program> [args]\n");
		return 2;
	}
	if (nx2h_init())
		return 1;
	extern int nx2_trace;
	nx2_trace = getenv("NX2_TRACE") != NULL;
	const struct nx2h_info *hi = nx2h_info();
	struct nx2diag_options o = { .directory = nx2h_diag_dir(), .app = "NX2Linux", .version = NX2_VERSION,
				     .build_id = NX2_BUILD_ID, .host_title = hi->host_title,
				     .echo_stderr = getenv("NX2_ECHO") != NULL, .min_level = getenv("NX2_DEBUG") ? -1 : 0 };
	nx2diag_open(&o, NULL);
	nx2_va_init(hi->data_lo, hi->data_hi, hi->image_lo, hi->image_hi);

	char disk[512];
	snprintf(disk, sizeof(disk), "%s/disk/root", nx2h_app_dir());
	struct nx2_blk *b = nx2_blk_open(disk, 0);
	if (!b)
		return 1;
	int id = nx2_blk_add(b);
	must(id, "disk add");
	uint64_t t0 = nx2h_monotonic_ns();
	/* as main.c on the console: 128 MB of kernel memory with the civ7
	 * profile, 256 otherwise (NX2RUN_KERNEL_MB overrides) */
	uint64_t kmem = !strcmp(hi->profile, "civ7") ? (128ULL << 20) : (256ULL << 20);
	if (getenv("NX2RUN_KERNEL_MB"))
		kmem = (uint64_t)strtoull(getenv("NX2RUN_KERNEL_MB"), NULL, 10) << 20;
	must(nx2k_start(kmem, NULL), "kernel start");
	char mnt[64];
	must(nx2k_mount_root(id, mnt, sizeof(mnt)), "mount root");
	must(lkl_sys_chroot(mnt), "chroot");
	must(lkl_sys_chdir("/"), "chdir");
	must(lkl_sys_mount("proc", "/proc", "proc", 0, NULL), "mount /proc");
	must(lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL), "mount /sys");
	must(lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL), "mount /dev");
	lkl_sys_mkdir("/dev/pts", 0755);
	must(lkl_sys_mount("devpts", "/dev/pts", "devpts", 0, "ptmxmode=0666"), "mount /dev/pts");
	nx2k_dev_setup();
	must(lkl_sys_mount("tmpfs", "/tmp", "tmpfs", 0, NULL), "mount /tmp");
	must(lkl_sys_mount("tmpfs", "/run", "tmpfs", 0, NULL), "mount /run");
	/* NX2RUN_COPY=host=guest[,host=guest]: files of the PC into the guest
	 * system (sandbox development only), mode 0755 */
	if (getenv("NX2RUN_COPY")) {
		char list[2048];
		snprintf(list, sizeof(list), "%s", getenv("NX2RUN_COPY"));
		for (char *save = NULL, *it = strtok_r(list, ",", &save); it; it = strtok_r(NULL, ",", &save)) {
			char *eq = strchr(it, '=');
			if (!eq)
				continue;
			*eq = 0;
			FILE *in = fopen(it, "rb");
			int out = (int)lkl_sys_open(eq + 1, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0755);
			long total = 0, n;
			char cb[65536];
			while (in && out >= 0 && (n = (long)fread(cb, 1, sizeof(cb), in)) > 0)
				total += lkl_sys_write(out, cb, (size_t)n);
			if (in)
				fclose(in);
			if (out >= 0)
				lkl_sys_close(out);
			fprintf(stderr, "nx2run: copied %s -> %s (%ld bytes)\n", it, eq + 1, in && out >= 0 ? total : -1L);
		}
	}
	double boot_ms = (nx2h_monotonic_ns() - t0) / 1e6;
	if (getenv("NX2RUN_NET")) {   /* the guest network as on the console (stage 9) */
		if (nx2k_net_start() == 0) {
			nx2k_net_guest_config();
			nx2k_time_sync("pool.ntp.org", NULL);
		} else {
			fprintf(stderr, "nx2run: no network\n");
		}
	}

	/* stdio: 0 = /dev/null, 1 and 2 = a pipe to the host (the pipe is made
	 * after 0-2 are taken, so its descriptors are 3 and up) */
	for (int i = 0; i < 3; i++)
		must(lkl_sys_open("/dev/null", LKL_O_RDWR, 0), "open /dev/null");
	must(lkl_sys_pipe2(out_pipe, LKL_O_CLOEXEC), "pipe");
	must(lkl_sys_dup3(out_pipe[1], 1, 0), "dup stdout");
	must(lkl_sys_dup3(out_pipe[1], 2, 0), "dup stderr");
	lkl_sys_close(out_pipe[1]);
	nx2h_thread_t pt;
	nx2h_thread_create(&pt, pump, NULL, NULL, 64 * 1024, -1);

	char *envp[] = { "PATH=/usr/local/sbin:/usr/local/bin:/usr/bin", "HOME=/root", "TERM=dumb",
			 "LANG=C.UTF-8", "USER=root", NULL };
#ifdef NX2_WITH_BRIDGE
	/* NX2_BRIDGE_TEST=<seconds>: the Development Bridge instead of a program */
	if (getenv("NX2_BRIDGE_TEST")) {
		struct { uint64_t h, f, m; } dfl0 = { 0, 0, 0 };
		long sa0[6] = { 17, (long)&dfl0, 0, 8, 0, 0 };
		lkl_syscall(134, sa0);
		static const struct nx2_bridge_ops ops = { nx2_guest_exec, NULL };
		mkdir(nx2h_app_dir(), 0755);
		if (nx2_bridge_start(&ops, nx2h_app_dir(), nx2h_diag_dir(), 10)) {
			fprintf(stderr, "nx2run: bridge start failed\n");
			return 1;
		}
		const char *code = nx2_bridge_pairing_code();
		fprintf(stderr, "BRIDGE %s %s\n", nx2_bridge_state(), code ? code : "(paired)");
		int secs = atoi(getenv("NX2_BRIDGE_TEST"));
		for (int i = 0; i < secs * 2; i++) {
			nx2h_sleep_ns(500000000ULL);
			nx2_reap_threads();
		}
		nx2_bridge_stop();
		lkl_sys_sync();
		nx2k_stop();
		nx2diag_close("bridge test");
		return 0;
	}
#endif
	/* LKL lets host0's group ignore SIGCHLD (auto-reaping); the runner waits */
	struct { uint64_t h, f, m; } dfl = { 0, 0, 0 };
	long sa[6] = { 17, (long)&dfl, 0, 8, 0, 0 };
	lkl_syscall(134, sa);
	uint64_t te = nx2h_monotonic_ns();
	long pid = nx2_spawn(argv[1], argv + 1, envp);
	if (pid < 0) {
		fprintf(stderr, "nx2run: %s: %ld\n", argv[1], pid);
		return 1;
	}
	int wst = 0;
	NX2_LOGD(PROC, 8021, "runner waits for pid %ld", pid);
	long w;
	uint64_t last = 0, still = 0;
	while ((w = nx2_wait_child(pid, &wst, 1 /* WNOHANG */)) == 0) {
		nx2_reap_orphans();
		nx2h_sleep_ns(500000000ULL);
		uint64_t n = nx2_live_syscalls();
		if (n == last) {
			if (++still == 20)
				nx2_dump_threads("no syscalls for 10 s");
		} else {
			still = 0;
		}
		last = n;
		nx2diag_flush(0);
		nx2_reap_threads();
	}
	NX2_LOGD(PROC, 8022, "runner: wait4 = %ld status %#x", w, wst);
	int status = (wst & 0x7f) ? 128 + (wst & 0x7f) : (wst >> 8) & 0xff;
	double run_ms = (nx2h_monotonic_ns() - te) / 1e6;
	if (w != pid)
		fprintf(stderr, "nx2run: wait4: %ld\n", w);
	lkl_sys_close(1);
	lkl_sys_close(2);
	NX2_LOGD(PROC, 8023, "runner: stdout closed, joining the pump");
	nx2h_thread_join(pt);
	uint32_t kt, kp;
	nx2k_stats(&kt, &kp);
	fprintf(stderr, "nx2run: %s exited with %d; kernel+mount %.0f ms, program %.0f ms, %llu syscalls, "
		"kernel threads: %u\n", argv[1], status, boot_ms, run_ms, 0ULL, kt);
	NX2_LOGI(PROC, 8020, "%s exited %d, boot %.0f ms, run %.0f ms", argv[1], status, boot_ms, run_ms);
	nx2h_report("nx2run end");
	lkl_sys_sync();
	nx2_blk_report(b);
	nx2k_stop();
	nx2diag_close("normal");
	return status;
}
