/* SPDX-License-Identifier: GPL-2.0-or-later
 * futex on the host's address arbiter (Horizon svcWaitForAddress /
 * svcSignalToAddress; the sandbox: the host futex). Waking more threads than
 * asked is always allowed by futex semantics (waiters re-check), so the
 * bitset and requeue variants wake every waiter; never fewer.
 * PI futexes are not supported (ENOSYS, reported once).
 */
#include <stdint.h>
#include "../rt.h"
#include "nx2diag.h"
#include "nx2kernel.h"

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_REQUEUE 3
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_WAKE_OP 5
#define FUTEX_LOCK_PI 6
#define FUTEX_UNLOCK_PI 7
#define FUTEX_TRYLOCK_PI 8
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_CMP_REQUEUE_PI 12
#define FUTEX_LOCK_PI2 13
#define FUTEX_CMD_MASK 0x7f
#define FUTEX_CLOCK_REALTIME 256
#define ALL (1 << 30)

static int64_t timeout_ns(int cmd, int op, uint64_t utime)
{
	if (!utime)
		return -1;
	const uint64_t *ts = (const uint64_t *)utime;
	int64_t ns = (int64_t)(ts[0] * 1000000000ULL + ts[1]);
	if (cmd == FUTEX_WAIT_BITSET) {   /* absolute */
		int64_t now = (op & FUTEX_CLOCK_REALTIME) ? nx2k_wall_ns() : (int64_t)nx2k_mono_ns();
		ns -= now;
		if (ns < 0)
			ns = 0;
	}
	return ns;
}

long nx2_futex(struct nx2_thread *t, uint32_t *uaddr, int op, uint32_t val, uint64_t utime, uint32_t *uaddr2,
	       uint32_t val3)
{
	int cmd = op & FUTEX_CMD_MASK;
	switch (cmd) {
	case FUTEX_WAIT:
	case FUTEX_WAIT_BITSET: {
		if (__atomic_load_n(uaddr, __ATOMIC_SEQ_CST) != val)
			return -NX2_EAGAIN;
		int64_t ns = timeout_ns(cmd, op, utime);
		t->waiting_on = uaddr;
		int rc = nx2h_wait_on_address(uaddr, val, ns);
		t->waiting_on = NULL;
		if (rc == NX2H_ETIMEDOUT)
			return -NX2_ETIMEDOUT;
		return 0;
	}
	case FUTEX_WAKE:
	case FUTEX_WAKE_BITSET:
		return nx2h_wake_address(uaddr, (int)(val > (uint32_t)ALL ? ALL : val));
	case FUTEX_REQUEUE:
	case FUTEX_CMP_REQUEUE:
		if (cmd == FUTEX_CMP_REQUEUE && __atomic_load_n(uaddr, __ATOMIC_SEQ_CST) != val3)
			return -NX2_EAGAIN;
		return nx2h_wake_address(uaddr, ALL);
	case FUTEX_WAKE_OP: {
		/* *uaddr2 = *uaddr2 OP oparg; wake uaddr; if (old CMP cmparg) wake uaddr2 */
		uint32_t opf = (val3 >> 28) & 0xf, cmp = (val3 >> 24) & 0xf;
		uint32_t oparg = (val3 >> 12) & 0xfff, cmparg = val3 & 0xfff;
		if (opf & 8) {
			oparg = 1u << (oparg & 31);
			opf &= 7;
		}
		uint32_t old = __atomic_load_n(uaddr2, __ATOMIC_SEQ_CST), nv;
		do {
			switch (opf) {
			case 0: nv = oparg; break;
			case 1: nv = old + oparg; break;
			case 2: nv = old | oparg; break;
			case 3: nv = old & ~oparg; break;
			case 4: nv = old ^ oparg; break;
			default: return -NX2_ENOSYS;
			}
		} while (!__atomic_compare_exchange_n(uaddr2, &old, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
		long n = nx2h_wake_address(uaddr, (int)val);
		int c;
		switch (cmp) {
		case 0: c = old == cmparg; break;
		case 1: c = old != cmparg; break;
		case 2: c = (int)old < (int)cmparg; break;
		case 3: c = (int)old <= (int)cmparg; break;
		case 4: c = (int)old > (int)cmparg; break;
		case 5: c = (int)old >= (int)cmparg; break;
		default: c = 0;
		}
		if (c)
			n += nx2h_wake_address(uaddr2, (int)(utime > (uint64_t)ALL ? ALL : utime));
		return n;
	}
	default: {
		static int warned;
		if (!warned++)
			NX2_LOGW(SYS, 9010, "futex op %d (priority inheritance) not supported", cmd);
		return -NX2_ENOSYS;
	}
	}
}
