/* SPDX-License-Identifier: GPL-2.0-or-later
 * Address-space allocator for the two windows every process shares:
 *   data window   (Horizon alias region: svcMapPhysicalMemory, RW/R/none)
 *   image window  (Horizon code region: RO image mappings, and address
 *                  reservations that may later hold an image)
 * Free ranges per window in a sorted array; first fit with alignment and an
 * optional "offset below alignment" for ld.so's reservation pattern. */
#include <stdlib.h>
#include <string.h>
#include "va.h"
#include "nx2diag.h"
#include "../sync/sync.h"

#define MAXR 8192
struct win { uint64_t lo, hi; uint64_t s[MAXR], e[MAXR]; int n; uint64_t used; };
static struct win W[2];
static struct nx2_mutex lock;

void nx2_va_init(uint64_t data_lo, uint64_t data_hi, uint64_t image_lo, uint64_t image_hi)
{
	nx2_mutex_init(&lock, 0);
	W[NX2_VA_DATA] = (struct win){ .lo = data_lo, .hi = data_hi, .n = 1 };
	W[NX2_VA_DATA].s[0] = data_lo;
	W[NX2_VA_DATA].e[0] = data_hi;
	W[NX2_VA_IMAGE] = (struct win){ .lo = image_lo, .hi = image_hi, .n = 1 };
	W[NX2_VA_IMAGE].s[0] = image_lo;
	W[NX2_VA_IMAGE].e[0] = image_hi;
}

int nx2_va_window_of(uint64_t addr)
{
	for (int w = 0; w < 2; w++)
		if (addr >= W[w].lo && addr < W[w].hi)
			return w;
	return -1;
}

static void remove_at(struct win *w, int i)
{
	memmove(&w->s[i], &w->s[i + 1], (size_t)(w->n - i - 1) * sizeof(uint64_t));
	memmove(&w->e[i], &w->e[i + 1], (size_t)(w->n - i - 1) * sizeof(uint64_t));
	w->n--;
}

static int insert_at(struct win *w, int i, uint64_t s, uint64_t e)
{
	if (w->n >= MAXR)
		return -1;
	memmove(&w->s[i + 1], &w->s[i], (size_t)(w->n - i) * sizeof(uint64_t));
	memmove(&w->e[i + 1], &w->e[i], (size_t)(w->n - i) * sizeof(uint64_t));
	w->s[i] = s;
	w->e[i] = e;
	w->n++;
	return 0;
}

/* take [a, a+len) out of free range i */
static int carve(struct win *w, int i, uint64_t a, uint64_t len)
{
	uint64_t s = w->s[i], e = w->e[i];
	if (a == s && a + len == e)
		remove_at(w, i);
	else if (a == s)
		w->s[i] = a + len;
	else if (a + len == e)
		w->e[i] = a;
	else {
		w->e[i] = a;
		if (insert_at(w, i + 1, a + len, e) < 0) {
			w->e[i] = e;
			return -1;
		}
	}
	w->used += len;
	return 0;
}

uint64_t nx2_va_alloc(int win, uint64_t len, uint64_t align, uint64_t below)
{
	struct win *w = &W[win];
	nx2_mutex_lock(&lock);
	for (int i = 0; i < w->n; i++) {
		uint64_t a = ((w->s[i] + below + align - 1) & ~(align - 1)) - below;
		if (a < w->s[i])
			a += align;
		if (a + len <= w->e[i] && a + len > a) {
			if (carve(w, i, a, len) < 0)
				break;
			nx2_mutex_unlock(&lock);
			return a;
		}
	}
	nx2_mutex_unlock(&lock);
	NX2_LOGE(MEM, 3001, "no %s address range of %llu KiB (align %llu)", win ? "image" : "data",
		 (unsigned long long)(len >> 10), (unsigned long long)align);
	return 0;
}

int nx2_va_claim(int win, uint64_t a, uint64_t len)
{
	struct win *w = &W[win];
	int rc = -1;
	nx2_mutex_lock(&lock);
	for (int i = 0; i < w->n; i++)
		if (a >= w->s[i] && a + len <= w->e[i]) {
			rc = carve(w, i, a, len);
			break;
		}
	nx2_mutex_unlock(&lock);
	return rc;
}

void nx2_va_free(int win, uint64_t a, uint64_t len)
{
	struct win *w = &W[win];
	nx2_mutex_lock(&lock);
	int i = 0;
	while (i < w->n && w->s[i] < a)
		i++;
	/* merge with neighbours */
	int merged = 0;
	if (i > 0 && w->e[i - 1] == a) {
		w->e[i - 1] += len;
		merged = 1;
		if (i < w->n && w->s[i] == a + len) {
			w->e[i - 1] = w->e[i];
			remove_at(w, i);
		}
	} else if (i < w->n && w->s[i] == a + len) {
		w->s[i] = a;
		merged = 1;
	}
	if (!merged && insert_at(w, i, a, a + len) < 0)
		NX2_LOGW(MEM, 3002, "address allocator full, %llu KiB lost", (unsigned long long)(len >> 10));
	w->used -= len;
	nx2_mutex_unlock(&lock);
}

void nx2_va_stats(int win, uint64_t *used, int *fragments)
{
	*used = W[win].used;
	*fragments = W[win].n;
}
