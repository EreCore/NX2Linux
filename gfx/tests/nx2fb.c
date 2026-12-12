/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2fb - sandbox test of the first graphical stage: a real Qt/KDE program
 * of the Arch system draws with Qt's linuxfb platform into /dev/fb0 (vfb);
 * the host reads the pixels from the runtime's shared object of the device
 * (what the console will put on the screen) and writes them as PPM.
 *
 *   NX2SIM_SD=<sd> NX2SIM_PROFILE=mkw qemu-aarch64 nx2fb <program> <seconds> <out.ppm>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <lkl.h>

#include "rt.h"
#include "mm/va.h"
#include "nx2diag.h"
#include "nx2kernel.h"
#include "nx2blk.h"
#include "gfx.h"

/* US key positions for the test's typed text */
static int us_key(char c, int *shift)
{
	static const char *lower = "1234567890-=\tqwertyuiop[]\nasdfghjkl;'`\\zxcvbnm,./ ";
	static const char *upper = "!@#$%^&*()_+\tQWERTYUIOP{}\nASDFGHJKL:\"~\\ZXCVBNM<>? ";
	static const unsigned char code[] = { 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 15, 16, 17, 18, 19, 20, 21, 22,
		23, 24, 25, 26, 27, 28, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 43, 44, 45, 46, 47, 48, 49, 50,
		51, 52, 53, 57 };
	*shift = 0;
	if (c == '\n')
		return 28;
	for (int i = 0; lower[i]; i++) {
		if (lower[i] == c)
			return code[i];
		if (upper[i] == c) {
			*shift = 1;
			return code[i];
		}
	}
	return 0;
}

/* NX2FB_SCRIPT="<s>:<action>:<arg>;..." - at <s> seconds after the start:
 *   click:X,Y   left click (pointer moved there)    rclick:X,Y  right click
 *   move:X,Y    pointer only                         type:TEXT   US key positions ('\n' = Enter)
 *   key:CODE    one Linux key code (tap)             shot:FILE   picture as PPM (as the console shows it)
 *   drag:X,Y,X,Y   drag with the primary button      chord:MOD,KEY   press a modifier and tap a key
 * Actions run in order; each fires once. */
struct act { int at; char kind[8]; char arg[200]; int done; };
static struct act acts[32];
static int nacts;

static void script_parse(const char *s)
{
	char *copy = strdup(s), *save = NULL;
	for (char *it = strtok_r(copy, ";", &save); it && nacts < 32; it = strtok_r(NULL, ";", &save)) {
		struct act *a = &acts[nacts];
		char *c1 = strchr(it, ':');
		if (!c1)
			continue;
		char *c2 = strchr(c1 + 1, ':');
		if (!c2)
			continue;
		*c1 = *c2 = 0;
		a->at = atoi(it);
		snprintf(a->kind, sizeof(a->kind), "%s", c1 + 1);
		/* "\n" in the text: Enter */
		char *d = a->arg;
		for (const char *q = c2 + 1; *q && d < a->arg + sizeof(a->arg) - 1; q++) {
			if (q[0] == '\\' && q[1] == 'n') {
				*d++ = '\n';
				q++;
			} else {
				*d++ = *q;
			}
		}
		*d = 0;
		nacts++;
	}
	free(copy);
}

static void save_ppm(const char *file)
{
	uint32_t *b = malloc((size_t)NX2_GFX_W * NX2_GFX_H * 4);
	if (!b || nx2_gfx_compose(b, NX2_GFX_W, 0) < 0) {
		free(b);
		return;
	}
	FILE *f = fopen(file, "wb");
	if (f) {
		fprintf(f, "P6\n%u %u\n255\n", NX2_GFX_W, NX2_GFX_H);
		for (size_t i = 0; i < (size_t)NX2_GFX_W * NX2_GFX_H; i++) {
			unsigned char rgb[3] = { (unsigned char)(b[i] >> 16), (unsigned char)(b[i] >> 8), (unsigned char)b[i] };
			fwrite(rgb, 1, 3, f);
		}
		fclose(f);
	}
	free(b);
}

static int us_key(char c, int *shift);
static void type_text(const char *t)
{
	for (const char *c = t; *c; c++) {
		int shift = 0, k = us_key(*c, &shift);
		if (!k)
			continue;
		if (shift)
			nx2_input_key(42, 1);
		nx2_input_key(k, 1);
		nx2_input_key(k, 0);
		if (shift)
			nx2_input_key(42, 0);
		nx2h_sleep_ns(40000000);
	}
}

static void script_run(double now)
{
	for (int i = 0; i < nacts; i++) {
		struct act *a = &acts[i];
		if (a->done || now < a->at)
			continue;
		a->done = 1;
		int x = 0, y = 0;
		sscanf(a->arg, "%d,%d", &x, &y);
		fprintf(stderr, "nx2fb: %.0f s: %s %s\n", now, a->kind, a->arg);
		if (!strcmp(a->kind, "click") || !strcmp(a->kind, "rclick")) {
			int b = a->kind[0] == 'r';
			nx2_input_pointer(x, y);
			nx2h_sleep_ns(100000000);
			nx2_input_button(b, 1);
			nx2h_sleep_ns(80000000);
			nx2_input_button(b, 0);
		} else if (!strcmp(a->kind, "move")) {
			nx2_input_pointer(x, y);
		} else if (!strcmp(a->kind, "drag")) {
			int end_x, end_y;
			if (sscanf(a->arg, "%d,%d,%d,%d", &x, &y, &end_x, &end_y) == 4) {
				nx2_input_pointer(x, y);
				nx2h_sleep_ns(100000000);
				nx2_input_button(0, 1);
				for (int step = 1; step <= 12; step++) {
					nx2_input_pointer(x + (end_x - x) * step / 12, y + (end_y - y) * step / 12);
					nx2h_sleep_ns(50000000);
				}
				nx2_input_button(0, 0);
			}
		} else if (!strcmp(a->kind, "type")) {
			type_text(a->arg);
		} else if (!strcmp(a->kind, "key")) {
			nx2_input_key(atoi(a->arg), 1);
			nx2_input_key(atoi(a->arg), 0);
		} else if (!strcmp(a->kind, "chord") && x && y) {
			nx2_input_key(x, 1);
			nx2_input_key(y, 1);
			nx2_input_key(y, 0);
			nx2_input_key(x, 0);
		} else if (!strcmp(a->kind, "shot")) {
			save_ppm(a->arg);
		}
	}
}

static void must(long r, const char *what)
{
	if (r < 0 && r != -17) {
		fprintf(stderr, "nx2fb: %s: %ld\n", what, r);
		exit(1);
	}
}

static int run_picture(const char *command, int secs, const char *picture, int pipe_in, struct nx2h_stats baseline);

int main(int argc, char **argv)
{
	if (argc < 4)
		return 2;
	int secs = atoi(argv[2]);
	const char *repeat_env = getenv("NX2FB_REPEAT");
	int repeat = repeat_env ? atoi(repeat_env) : 1;
	if (secs < 1 || repeat < 1 || repeat > 10)
		return 2;
	if (nx2h_init())
		return 1;
	extern int nx2_trace;
	nx2_trace = getenv("NX2_TRACE") != NULL;
	const struct nx2h_info *hi = nx2h_info();
	struct nx2diag_options o = { .directory = nx2h_diag_dir(), .app = "NX2Linux", .version = NX2_VERSION,
				     .build_id = NX2_BUILD_ID, .host_title = hi->host_title, .min_level = 0 };
	nx2diag_open(&o, NULL);
	nx2_va_init(hi->data_lo, hi->data_hi, hi->image_lo, hi->image_hi);
	char disk[512];
	snprintf(disk, sizeof(disk), "%s/disk/root", nx2h_app_dir());
	struct nx2_blk *b = nx2_blk_open(disk, 0);
	if (!b)
		return 1;
	int id = nx2_blk_add(b);
	must(nx2k_start(!strcmp(hi->profile, "civ7") ? (128ULL << 20) : (256ULL << 20), NULL), "kernel");
	char mnt[64];
	must(nx2k_mount_root(id, mnt, sizeof(mnt)), "mount");
	must(lkl_sys_chroot(mnt), "chroot");
	lkl_sys_chdir("/");
	lkl_sys_mount("proc", "/proc", "proc", 0, NULL);
	lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL);
	lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	lkl_sys_mkdir("/dev/pts", 0755);
	lkl_sys_mount("devpts", "/dev/pts", "devpts", 0, "ptmxmode=0666");
	nx2k_dev_setup();
	lkl_sys_mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
	lkl_sys_mount("tmpfs", "/run", "tmpfs", 0, NULL);
	lkl_sys_mkdir("/run/user", 0755);
	lkl_sys_mkdir("/run/user/0", 0700);
	int out[2];
	for (int i = 0; i < 3; i++)
		lkl_sys_open("/dev/null", LKL_O_RDWR, 0);
	lkl_sys_pipe2(out, LKL_O_CLOEXEC | LKL_O_NONBLOCK);
	lkl_sys_dup3(out[1], 1, 0);
	lkl_sys_dup3(out[1], 2, 0);
	lkl_sys_close(out[1]);
	struct { uint64_t h, f, m; } dfl = { 0, 0, 0 };
	long sa[6] = { 17, (long)&dfl, 0, 8, 0, 0 };
	lkl_syscall(134, sa);
	/* This shared, permanent image is created lazily in an interactive
	 * run. Include it in the baseline for per-session accounting. */
	nx2_sigtramp();
	int result = 0;
	for (int i = 0; i < repeat; i++) {
		char picture[PATH_MAX];
		if (repeat > 1) {
			if (snprintf(picture, sizeof(picture), "%s.%d.ppm", argv[3], i + 1) >= (int)sizeof(picture)) {
				result = 1;
				break;
			}
			fprintf(stderr, "nx2fb: session %d/%d\n", i + 1, repeat);
		}
		struct nx2h_stats baseline;
		nx2h_stats(&baseline);
		nx2h_report("nx2fb before session");
		if (run_picture(argv[1], secs, repeat > 1 ? picture : argv[3], out[0], baseline))
			result = 1;
	}
	lkl_sys_kill(-1, 9);
	nx2_reap_orphans();
	lkl_sys_close(out[0]);
	lkl_sys_sync();
	long ro = lkl_sys_mount(NULL, "/", NULL, LKL_MS_REMOUNT | LKL_MS_RDONLY, NULL);
	if (ro) {
		fprintf(stderr, "nx2fb: remount / read-only failed: %ld\n", ro);
		result = 1;
	}
	nx2k_stop();
	nx2diag_close("nx2fb");
	return result;
}

static int run_picture(const char *command, int secs, const char *picture, int pipe_in, struct nx2h_stats baseline)
{
	if (nx2_gfx_open()) {
		fprintf(stderr, "nx2fb: graphics not available\n");
		return 1;
	}
	fprintf(stderr, "nx2fb: input %s %s\n", nx2_input_keyboard_node(), nx2_input_pointer_node());
	const char *layout = getenv("NX2FB_LAYOUT") ? getenv("NX2FB_LAYOUT") : "us";
	const char *check_file = getenv("NX2FB_CHECK");
	if (check_file)
		lkl_sys_unlink(check_file);
	uint64_t t0 = nx2h_monotonic_ns();
	long pid = nx2_gfx_launch(command, layout, 1);   /* fd 1 is the pipe */
	fprintf(stderr, "nx2fb: %s pid %ld\n", command, pid);
	if (pid <= 0) {
		nx2_gfx_close();
		return 1;
	}
	/* NX2FB_TYPE=<text> is typed (US key positions; '\n' = Enter) at
	 * NX2FB_TYPE_AT seconds; NX2FB_CHECK=<file> must exist afterwards */
	nacts = 0;
	memset(acts, 0, sizeof(acts));
	if (getenv("NX2FB_SCRIPT"))
		script_parse(getenv("NX2FB_SCRIPT"));
	const char *type = getenv("NX2FB_TYPE");
	int type_at = getenv("NX2FB_TYPE_AT") ? atoi(getenv("NX2FB_TYPE_AT")) : secs / 2;
	const char *probe_at = getenv("NX2FB_PROBE_AT"), *dump_at = getenv("NX2FB_DUMP");
	long probe_pid = 0;
	char buf[4096];
	int ended = 0;
	uint64_t first_pic = 0, ui_seen = 0;   /* when the program first drew / drew its interface */
	uint32_t *ui_buf = malloc((size_t)NX2_GFX_W * NX2_GFX_H * 4);
	while (nx2h_monotonic_ns() - t0 < (uint64_t)secs * 1000000000ULL) {
		long n;
		while ((n = lkl_sys_read(pipe_in, buf, sizeof(buf) - 1)) > 0) {
			buf[n] = 0;
			fputs(buf, stderr);
		}
		int st;
		if (!nx2_gfx_running(pid, &st)) {
			fprintf(stderr, "nx2fb: program ended early, status %#x\n", st);
			ended = 1;
			break;
		}
		nx2_reap_orphans();
		nx2_reap_threads();
		if (!first_pic && nx2_gfx_has_picture()) {
			first_pic = nx2h_monotonic_ns();
			fprintf(stderr, "nx2fb: first picture after %.1f s\n", (first_pic - t0) / 1e9);
		}
		/* start-up time: the picture shows a drawn interface (text and icons
		 * give >= 64 colours on a 160x90 grid; an empty window has 1-3) */
		if (!ui_seen && ui_buf && nx2_gfx_compose(ui_buf, NX2_GFX_W, 0) >= 0) {
			uint32_t seen[64];
			int n = 0;
			for (int y = 4; y < NX2_GFX_H && n < 64; y += 8)
				for (int x = 4; x < NX2_GFX_W && n < 64; x += 8) {
					uint32_t v = ui_buf[(size_t)y * NX2_GFX_W + x] & 0xffffff;
					int k = 0;
					while (k < n && seen[k] != v)
						k++;
					if (k == n)
						seen[n++] = v;
				}
			if (n >= 64) {
				ui_seen = nx2h_monotonic_ns();
				fprintf(stderr, "nx2fb: interface drawn after %.1f s\n", (ui_seen - t0) / 1e9);
			}
		}
		if (type && nx2h_monotonic_ns() - t0 > (uint64_t)type_at * 1000000000ULL) {
			fprintf(stderr, "nx2fb: typing %zu characters\n", strlen(type));
			nx2_input_pointer(640, 360);
			nx2_input_button(0, 1);
			nx2_input_button(0, 0);
			for (const char *c = type; *c; c++) {
				int shift = 0, k = us_key(*c, &shift);
				if (!k)
					continue;
				if (shift)
					nx2_input_key(42, 1);
				nx2_input_key(k, 1);
				nx2_input_key(k, 0);
				if (shift)
					nx2_input_key(42, 0);
				nx2h_sleep_ns(30000000);
			}
			type = NULL;
		}
		/* NX2FB_PROBE=<shell command>, NX2FB_PROBE_AT=<seconds>: a second
		 * program started by the host (no fork of the session's shells), its
		 * output in the same pipe */
		if (getenv("NX2FB_PROBE") && probe_at &&
		    nx2h_monotonic_ns() - t0 > (uint64_t)atoi(probe_at) * 1000000000ULL) {
			char *pav[] = { "bash", "-c", getenv("NX2FB_PROBE"), NULL };
			char *penv[] = { "PATH=/usr/local/sbin:/usr/local/bin:/usr/bin", "HOME=/root", "LANG=C.UTF-8",
					 "USER=root", "XDG_RUNTIME_DIR=/run/user/0", "TERM=dumb", NULL };
			probe_pid = nx2_spawn_session("/usr/bin/bash", pav, penv);
			fprintf(stderr, "nx2fb: probe pid %ld\n", probe_pid);
			probe_at = NULL;
		}
		if (nacts)
			script_run((nx2h_monotonic_ns() - t0) / 1e9);
		if (dump_at && nx2h_monotonic_ns() - t0 > (uint64_t)atoi(dump_at) * 1000000000ULL) {
			nx2_dump_threads("nx2fb");
			nx2_dump_memory("nx2fb", 20);
			dump_at = NULL;
		}
		nx2h_sleep_ns(200000000);
	}
	unsigned pitch = NX2_GFX_W;
	struct nx2k_scanout so;
	nx2k_scanout_acquire(&so);
	nx2k_scanout_release();
	/* as the console shows it: primary plane at its position, cursor plane */
	uint32_t *copy = malloc((size_t)NX2_GFX_W * NX2_GFX_H * 4);
	int kms = copy ? nx2_gfx_compose(copy, NX2_GFX_W, 0) : -1;
	const uint32_t *px = kms >= 0 ? copy : NULL;
	fprintf(stderr, "nx2fb: source %s, %lu KMS updates\n", kms == 1 ? "KMS scanout (nx2drm)" : "/dev/fb0", so.seq);
	int colours = 0, nonblack = 0;
	FILE *f = px ? fopen(picture, "wb") : NULL;
	int written = 0;
	if (f) {
		fprintf(f, "P6\n%u %u\n255\n", NX2_GFX_W, NX2_GFX_H);
		uint32_t first = px[0];
		for (uint64_t i = 0; i < (uint64_t)NX2_GFX_W * NX2_GFX_H; i++) {
			uint32_t v = px[(i / NX2_GFX_W) * pitch + i % NX2_GFX_W];   /* XRGB8888 */
			unsigned char rgb[3] = { (unsigned char)(v >> 16), (unsigned char)(v >> 8), (unsigned char)v };
			fwrite(rgb, 1, 3, f);
			if ((v & 0xffffff) != (first & 0xffffff))
				colours = 1;
			if (v & 0xffffff)
				nonblack++;
		}
		written = !ferror(f);
		if (fclose(f))
			written = 0;
	}
	fprintf(stderr, "nx2fb: picture %s, %d non-black pixels, %s, after %.1f s\n", px ? "read" : "MISSING", nonblack,
		colours ? "more than one colour" : "one colour", (nx2h_monotonic_ns() - t0) / 1e9);
	int checked = 1;
	free(copy);
	free(ui_buf);
	if (check_file) {
		char got[256] = "";
		int fd = (int)lkl_sys_open(check_file, LKL_O_RDONLY, 0);
		long n = fd >= 0 ? lkl_sys_read(fd, got, sizeof(got) - 1) : -1;
		if (fd >= 0)
			lkl_sys_close(fd);
		got[n > 0 ? n : 0] = 0;
		const char *expected = getenv("NX2FB_EXPECT");
		checked = n >= 0 && (!expected || !strcmp(expected, got));
		fprintf(stderr, "nx2fb: check file %s: %s%s", check_file, checked ? "present, " : "FAILED, ", got);
		if (n <= 0)
			fputc('\n', stderr);
	}
	/* NX2FB_SAVE=<guest file>=<host file>[,...]: guest files (logs of the
	 * session) copied to the PC before the session is stopped */
	if (getenv("NX2FB_SAVE")) {
		char *list = strdup(getenv("NX2FB_SAVE")), *save = NULL;
		for (char *it = strtok_r(list, ",", &save); it; it = strtok_r(NULL, ",", &save)) {
			char *eq = strchr(it, '=');
			if (!eq)
				continue;
			*eq = 0;
			int gfd = (int)lkl_sys_open(it, LKL_O_RDONLY, 0);
			FILE *hf = gfd >= 0 ? fopen(eq + 1, "wb") : NULL;
			long total = 0, n;
			while (hf && (n = lkl_sys_read(gfd, buf, sizeof(buf))) > 0) {
				fwrite(buf, 1, (size_t)n, hf);
				total += n;
			}
			if (hf)
				fclose(hf);
			if (gfd >= 0)
				lkl_sys_close(gfd);
			fprintf(stderr, "nx2fb: saved %s -> %s (%ld bytes)%s\n", it, eq + 1, total, gfd < 0 ? " MISSING" : "");
		}
		free(list);
	}
	nx2_dump_memory("nx2fb end", 20);
	nx2h_report("nx2fb");
	uint64_t s0 = nx2h_monotonic_ns();
	int stop = nx2_gfx_stop(pid, 3000);
	if (probe_pid > 0 && nx2_gfx_stop(probe_pid, 1500))
		stop = -1;
	fprintf(stderr, "nx2fb: program stopped in %.1f s\n", (nx2h_monotonic_ns() - s0) / 1e9);
	nx2_gfx_close();
	nx2h_report("nx2fb after session");
	struct nx2h_stats after;
	nx2h_stats(&after);
	int drained = after.image_maps == baseline.image_maps && after.mem_used <= baseline.mem_used &&
		      after.data_bytes == baseline.data_bytes;
	fprintf(stderr, "nx2fb: before/after: images %d/%d, backed memory %llu/%llu bytes, data %llu/%llu bytes\n",
		baseline.image_maps, after.image_maps, (unsigned long long)baseline.mem_used,
		(unsigned long long)after.mem_used, (unsigned long long)baseline.data_bytes, (unsigned long long)after.data_bytes);
	return written && colours && checked && !ended && !stop && drained ? 0 : 1;
}
