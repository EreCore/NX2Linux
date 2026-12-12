/* SPDX-License-Identifier: GPL-2.0-or-later
 * Tests of the sandbox host (host/sim): Horizon rules, resource model,
 * fault injection. Runs on the laptop natively and as aarch64 under qemu;
 * the code-execution test only runs where the host is aarch64.
 *
 *   test_sim <scratch dir>                 all functional tests (profile generic)
 *   test_sim <scratch dir> capacity        capacity of the civ7/mkw model (report)
 */
#include "nx2host.h"
#include "nx2diag.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
	fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); \
	fputc('\n', stderr); } } while (0)

static void open_diag(const char *dir, const char *name)
{
	char d[512];
	snprintf(d, sizeof(d), "%s/%s", dir, name);
	struct nx2diag_options o = { .directory = d, .app = "NX2Linux", .version = NX2_VERSION,
				     .build_id = NX2_BUILD_ID, .host_title = nx2h_info()->host_title };
	nx2diag_open(&o, NULL);
}

static void test_wx_rules(void)
{
	uint64_t a = 0;
	CHECK(nx2h_data_map(&a, 64 * 1024) == 0 && a, "data map");
	memset((void *)a, 0x5a, 64 * 1024);
	CHECK(nx2h_data_protect(a, 4096, NX2H_PROT_R | NX2H_PROT_X) == NX2H_EINVAL, "data became executable");
	CHECK(nx2h_data_protect(a, 4096, NX2H_PROT_R) == 0, "data R");
	CHECK(nx2h_data_unmap(a, 64 * 1024) == 0, "data unmap");

	void *st = nx2h_stage_alloc(3 * 4096);
	CHECK(st != NULL, "stage");
	uint64_t dst;
	CHECK(nx2h_image_find(3 * 4096, &dst) == 0, "find");
	struct nx2h_range rwx[] = { { 0, 4096, NX2H_PROT_R | NX2H_PROT_W | NX2H_PROT_X } };
	CHECK(nx2h_image_map(dst, st, 3 * 4096, rwx, 1) == NX2H_EINVAL, "RWX image accepted");
	struct nx2h_range overlap[] = { { 0, 8192, NX2H_PROT_R | NX2H_PROT_X }, { 4096, 4096, NX2H_PROT_R } };
	CHECK(nx2h_image_map(dst, st, 3 * 4096, overlap, 2) == NX2H_EINVAL, "overlapping ranges accepted");

	/* A real function: mov w0, #42; ret (aarch64). */
	uint32_t *code = st;
	code[0] = 0x52800540;
	code[1] = 0xd65f03c0;
	memcpy((char *)st + 4096, "data", 5);
	struct nx2h_range ok[] = { { 0, 4096, NX2H_PROT_R | NX2H_PROT_X }, { 4096, 4096, NX2H_PROT_R | NX2H_PROT_W } };
	CHECK(nx2h_image_map(dst, st, 3 * 4096, ok, 2) == 0, "image map");
#if defined(__aarch64__)
	int (*fn)(void) = (int (*)(void))dst;
	CHECK(fn() == 42, "mapped code did not run");
	/* WriteCode: patch to mov w0, #7 */
	uint32_t patch = 0x528000e0;
	CHECK(nx2h_image_write(dst, &patch, 4) == 0, "image write");
	CHECK(fn() == 7, "patched code did not run");
#endif
	CHECK(!strcmp((char *)dst + 4096, "data"), "image data");
	strcpy((char *)dst + 4096, "changed");
	CHECK(nx2h_image_unmap(dst, st, 3 * 4096) == 0, "image unmap");
	CHECK(!strcmp((char *)st + 4096, "changed"), "staging did not get the image's contents back");
	nx2h_stage_free(st, 3 * 4096);
}

static volatile uint32_t word;
static void sleeper(void *arg)
{
	while (__atomic_load_n(&word, __ATOMIC_ACQUIRE) == 0)
		nx2h_wait_on_address(&word, 0, -1);
	*(int *)arg = 1;
}

static void test_threads_and_wait(void)
{
	int done = 0;
	nx2h_thread_t t;
	CHECK(nx2h_thread_create(&t, sleeper, &done, NULL, 256 * 1024, -1) == 0, "thread");
	nx2h_sleep_ns(20 * 1000000ULL);
	CHECK(!done, "woke too early");
	__atomic_store_n(&word, 1, __ATOMIC_RELEASE);
	nx2h_wake_address(&word, 1);
	CHECK(nx2h_thread_join(t) == 0 && done, "join/wake");
	CHECK(nx2h_wait_on_address(&word, 1, 1000000) == NX2H_ETIMEDOUT, "timeout");
}

static void idle(void *arg)
{
	volatile uint32_t *stop = arg;
	while (!*stop)
		nx2h_wait_on_address(stop, 0, -1);
}

static int thread_limit_probe(void)
{
	static volatile uint32_t stop;
	nx2h_thread_t ts[2048];
	int n = 0, rc = 0;
	stop = 0;
	while (n < 2048 && (rc = nx2h_thread_create(&ts[n], idle, (void *)&stop, NULL, 64 * 1024, -1)) == 0)
		n++;
	stop = 1;
	nx2h_wake_address(&stop, 1 << 30);
	for (int i = 0; i < n; i++)
		nx2h_thread_join(ts[i]);
	return rc == NX2H_ELIMIT ? n : -n;
}

/* Fault injection: images fail from the 4th on. */
static void test_injection(void)
{
	void *st = nx2h_stage_alloc(4096);
	int okc = 0, rc = 0;
	uint64_t dsts[8];
	for (int i = 0; i < 6; i++) {
		struct nx2h_range r[] = { { 0, 4096, NX2H_PROT_R } };
		if (nx2h_image_find(4096, &dsts[i]))
			break;
		rc = nx2h_image_map(dsts[i], st, 4096, r, 1);
		if (rc)
			break;
		okc++;
		nx2h_image_unmap(dsts[i], st, 4096);
	}
	CHECK(okc == 3 && rc == NX2H_EMAPS, "injection: %d ok, rc %d", okc, rc);
	nx2h_stage_free(st, 4096);
}

/* One capacity phase per process (fresh model each time). */
static void cap_images(int packed)
{
	const struct nx2h_info *in = nx2h_info();
	struct nx2h_stats st;
	int images = 0, rc = 0;
	uint64_t bytes = 0, next = in->image_lo;
	for (;;) {
		void *s = nx2h_stage_alloc(256 * 1024);
		if (!s) {
			rc = NX2H_ENOMEM;
			break;
		}
		/* packed: back to back (64 KiB aligned) as the NX2Linux loader puts
		 * them; scattered: one per 2 MiB slot, as an ASLR-style loader would */
		uint64_t dst = packed ? next : in->image_lo + (uint64_t)images * (2ULL << 20);
		next = dst + 256 * 1024;
		struct nx2h_range r[] = { { 0, 192 * 1024, NX2H_PROT_R | NX2H_PROT_X },
					  { 192 * 1024, 64 * 1024, NX2H_PROT_R | NX2H_PROT_W } };
		if (dst + 256 * 1024 > in->image_hi || (rc = nx2h_image_map(dst, s, 256 * 1024, r, 2))) {
			if (!rc)
				rc = NX2H_ENOSPACE;
			nx2h_stage_free(s, 256 * 1024);
			break;
		}
		images++;
		bytes += 256 * 1024;
	}
	nx2h_stats(&st);
	printf("CAPACITY profile=%s images_256KiB_%s=%d (%llu MiB) end=\"%s\" sysres=%llu/%llu KiB\n",
	       in->profile, packed ? "packed" : "scattered", images, (unsigned long long)(bytes >> 20),
	       nx2h_strerror(rc), (unsigned long long)(st.sysres_used >> 10),
	       (unsigned long long)(in->sysres_total >> 10));
	NX2_LOGI(SIM, 1200, "capacity images %s: %d (%llu MiB), end: %s", packed ? "packed" : "scattered",
		 images, (unsigned long long)(bytes >> 20), nx2h_strerror(rc));
}

static void cap_data(int large)
{
	const struct nx2h_info *in = nx2h_info();
	struct nx2h_stats st;
	int n = 0, rc = 0;
	uint64_t sz = large ? (2ULL << 20) : (1ULL << 20);
	for (;;) {
		/* small: 1 MiB at 4 KiB-aligned addresses 3 MiB apart (no sharing of
		 * tables); large: 2 MiB aligned 2 MiB pieces (block entries) */
		uint64_t a = large ? in->data_lo + (uint64_t)n * sz : in->data_lo + 4096 + (uint64_t)n * (3ULL << 20);
		if ((rc = nx2h_data_map(&a, sz)))
			break;
		n++;
	}
	nx2h_stats(&st);
	printf("CAPACITY profile=%s data_%s=%d (%llu MiB) end=\"%s\" sysres=%llu KiB\n", in->profile,
	       large ? "2MiB_aligned" : "1MiB_4KiB_scattered", n, (unsigned long long)((n * sz) >> 20),
	       nx2h_strerror(rc), (unsigned long long)(st.sysres_used >> 10));
}

static void cap_threads(void)
{
	int threads = thread_limit_probe();
	printf("CAPACITY profile=%s threads=%d (limit %d is an estimate until measured on hardware)\n",
	       nx2h_info()->profile, threads, nx2h_info()->thread_limit);
}

static void capacity(const char *scratch)
{
	void (*phases[])(void) = { NULL };
	(void)phases;
	for (int ph = 0; ph < 5; ph++) {
		pid_t p = fork();
		if (p == 0) {
			if (nx2h_init())
				_exit(1);
			open_diag(scratch, nx2h_info()->profile);
			switch (ph) {
			case 0: cap_images(0); break;
			case 1: cap_images(1); break;
			case 2: cap_data(0); break;
			case 3: cap_data(1); break;
			case 4: cap_threads(); break;
			}
			nx2h_report("capacity phase");
			nx2diag_close("capacity");
			fflush(stdout);
			_exit(0);
		}
		int status;
		waitpid(p, &status, 0);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "capacity phase %d: %d", ph, status);
	}
}

static void test_fault_is_fatal(const char *scratch)
{
	pid_t p = fork();
	if (p == 0) {
		open_diag(scratch, "fault");
		NX2_OP(SIM, 1300, "about to touch an unmapped page");
		*(volatile int *)(nx2h_info()->data_hi - 4096) = 1;   /* reserved, not mapped */
		_exit(0);
	}
	int status = 0;
	waitpid(p, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 128 + 11, "fault did not end the process: %d", status);
}

int main(int argc, char **argv)
{
	if (argc < 2)
		return 2;
	if (argc == 3 && !strcmp(argv[2], "capacity")) {
		capacity(argv[1]);
		return failures != 0;
	}
	if (argc == 3 && !strcmp(argv[2], "inject")) {
		setenv("NX2SIM_FAULTS", "image:after=3", 1);
		setenv("NX2SIM_PROFILE", "generic", 1);
		if (nx2h_init())
			return 1;
		open_diag(argv[1], "inject");
		test_injection();
		nx2diag_close(NULL);
		printf("%s: %d checks, %d failures\n", failures ? "FAILED" : "OK", checks, failures);
		return failures != 0;
	}
	setenv("NX2SIM_PROFILE", "generic", 0);
	if (nx2h_init())
		return 1;
	open_diag(argv[1], "functional");
	test_wx_rules();
	test_threads_and_wait();
	int n = thread_limit_probe();
	CHECK(n == nx2h_info()->thread_limit, "thread limit: %d of %d", n, nx2h_info()->thread_limit);
	test_fault_is_fatal(argv[1]);
	nx2h_report("functional");
	nx2diag_close(NULL);
	printf("%s: %d checks, %d failures\n", failures ? "FAILED" : "OK", checks, failures);
	return failures != 0;
}
