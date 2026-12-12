/* SPDX-License-Identifier: GPL-2.0-or-later
 * Guest memory: mmap, munmap, mprotect, brk, mremap, madvise.
 *
 * Kinds of areas (struct nx2_vma):
 *   ANON/FILE/STACK/BRK  data window: fresh pages (nx2h_data_map), R/RW/none
 *   RESV                 image window: address space reserved, nothing
 *                        mapped (anonymous PROT_NONE mmap). Has hidden
 *                        slack before and after for veneer islands.
 *   IMAGE                an ELF object mapped as one image (rt/elf/image.c)
 *   WDATA                data inside a reservation (malloc's heaps grow by
 *                        mprotect inside a PROT_NONE reservation): mapped as
 *                        an RW-only image, 2 MiB at a time
 *   SHARED               MAP_SHARED of a file: one object per inode at one
 *                        address for every process (single address space)
 * No area is ever writable and executable (Horizon refuses it); PROT_EXEC on
 * anonymous memory (a JIT) is refused with EACCES and reported.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>

#include "../rt.h"
#include "va.h"
#include "nx2diag.h"
#include "../sync/sync.h"

#define PAGE 4096ULL
#define UP(x, a) (((x) + (a) - 1) & ~((uint64_t)(a) - 1))
#define DOWN(x, a) ((x) & ~((uint64_t)(a) - 1))
#define TWO_MB (2ULL << 20)
#define SLACK (1ULL << 20)

#define L_PROT_READ 1
#define L_PROT_WRITE 2
#define L_PROT_EXEC 4
#define L_MAP_SHARED 0x01
#define L_MAP_PRIVATE 0x02
#define L_MAP_FIXED 0x10
#define L_MAP_ANONYMOUS 0x20
#define L_MAP_FIXED_NOREPLACE 0x100000
#define L_MREMAP_MAYMOVE 1
#define L_MADV_DONTNEED 4

enum { RESV = 100, WDATA, };

struct vma {
	uint64_t start, end;
	int kind, prot;
	struct nx2_image *img;
	uint64_t va_lo, va_hi;       /* address space owned (RESV: with slack) */
	void *stage;                 /* WDATA */
	int born_borrowed;           /* made by a fork child in its parent's memory */
	uint64_t born_seq;           /* when (fork snapshots nest)*/
	struct hblock *hb;           /* data_anywhere: the host block behind it */
	struct shobj *sh;            /* NX2_VMA_SHARED */
	struct vma *next;
};

/* ---- MAP_SHARED: one object per file (or per shared anonymous mapping)
 * at one address for every process - the single address space makes that
 * real sharing: a Wayland client's wl_shm pool and its compositor see the
 * same pixels, a fork child's writes reach its parent. Contents are read
 * from the file when the object is made and written back to the file when
 * the last mapping goes (and on msync): a compositor fills a memfd (keymap)
 * through a mapping, unmaps it, and its clients read or map the file. Room
 * for growth is reserved; a mapping beyond it moves the object (logged). */
struct shobj {
	uint64_t dev, ino;           /* 0/0: anonymous or detached */
	uint64_t addr, cap;
	int refs;
	struct shobj *next;
};
static struct shobj *shobjs;
static struct nx2_mutex sh_lock;
static struct shobj *sh_get(int fd, uint64_t off, uint64_t len);
static void sh_put(struct shobj *o);

/* data_anywhere: a host data block may be split between areas by partial
 * munmap; it goes back to the host when the last part goes */
struct hblock { uint64_t addr, len; int refs; };

static int anywhere(void) { return nx2h_info()->data_anywhere; }

static void hb_put(struct hblock *hb)
{
	if (hb && --hb->refs == 0) {
		nx2h_data_unmap(hb->addr, hb->len);
		free(hb);
	}
}

static int hprot(int lprot)
{
	return (lprot & L_PROT_READ ? NX2H_PROT_R : 0) | (lprot & L_PROT_WRITE ? NX2H_PROT_W : 0);
}

static struct nx2_mutex *plock(struct nx2_proc *p) { return (struct nx2_mutex *)p->lock; }

int nx2_mm_init_proc(struct nx2_proc *p)
{
	p->vmas = NULL;
	/* brk: 1 GiB of address space, committed in 2 MiB steps (none when the
	 * host places data: brk then never grows, glibc uses mmap) */
	if (anywhere()) {
		p->brk_start = p->brk_cur = p->brk_end = 0;
		return 0;
	}
	uint64_t b = nx2_va_alloc(NX2_VA_DATA, 1ULL << 30, TWO_MB, 0);
	if (!b)
		return -NX2_ENOMEM;
	p->brk_start = p->brk_cur = b;
	p->brk_end = b;   /* committed end */
	return 0;
}

static struct vma *find(struct nx2_proc *p, uint64_t a)
{
	for (struct vma *v = (struct vma *)p->vmas; v; v = v->next)
		if (a >= v->start && a < v->end)
			return v;
	return NULL;
}

static uint64_t vma_seq;

static void insert(struct nx2_proc *p, struct vma *nv)
{
	if (p->borrowed_by)
		nv->born_borrowed = 1;
	nv->born_seq = __atomic_add_fetch(&vma_seq, 1, __ATOMIC_RELAXED);
	struct vma **pp = (struct vma **)&p->vmas;
	while (*pp && (*pp)->start < nv->start)
		pp = &(*pp)->next;
	nv->next = *pp;
	*pp = nv;
}

static struct vma *new_vma(uint64_t s, uint64_t e, int kind, int prot)
{
	struct vma *v = calloc(1, sizeof(*v));
	if (v) {
		v->start = s;
		v->end = e;
		v->kind = kind;
		v->prot = prot;
		v->va_lo = s;
		v->va_hi = e;
	}
	return v;
}

/* Splits a data area (ANON/FILE/STACK) at `at` (start < at < end): v keeps
 * [start, at), the new area [at, end) gets the same kind, rights, host block
 * (one more reference) and fork bookkeeping. 0.4.1 changed the rights of a
 * whole area when a part was protected: a fork snapshot then copied pages it
 * believed readable that were PROT_NONE on the host (sandbox 0.5.0, Plasma:
 * fault in snap_add, the whole process ended). Lock held. */
static int split_data(struct nx2_proc *p, struct vma *v, uint64_t at)
{
	if (at <= v->start || at >= v->end)
		return 0;
	struct vma *t = new_vma(at, v->end, v->kind, v->prot);
	if (!t)
		return -NX2_ENOMEM;
	t->hb = v->hb;
	if (t->hb)
		t->hb->refs++;
	t->born_borrowed = v->born_borrowed;
	t->born_seq = v->born_seq;
	t->va_hi = v->va_hi > at ? v->va_hi : at;
	v->end = at;
	if (v->va_hi > at)
		v->va_hi = at;
	insert(p, t);
	return 0;
}

/* fresh RW pages in the data window, then the requested rights */
static long commit_data(uint64_t a, uint64_t len, int lprot)
{
	uint64_t at = a;
	int rc = nx2h_data_map(&at, len);
	if (rc) {
		NX2_LOGW(MEM, 3011, "data map %llu KiB failed: %s", (unsigned long long)(len >> 10), nx2h_strerror(rc));
		return -NX2_ENOMEM;
	}
	if (hprot(lprot) != (NX2H_PROT_R | NX2H_PROT_W) && (rc = nx2h_data_protect(a, len, hprot(lprot)))) {
		nx2h_data_unmap(at, len);   /* do not leave the pages mapped */
		return -NX2_ENOMEM;
	}
	return 0;
}

/* data inside a reservation: an RW-only image of fresh staging pages */
static struct vma *commit_wdata(struct nx2_proc *p, uint64_t a, uint64_t len)
{
	void *st = nx2h_stage_alloc(len);
	if (!st)
		return NULL;
	memset(st, 0, len);
	struct nx2h_range r = { 0, len, NX2H_PROT_R | NX2H_PROT_W };
	NX2_OP(CODE, 4110, "image-window data %#llx %llu KiB", (unsigned long long)a, (unsigned long long)(len >> 10));
	if (nx2h_image_map(a, st, len, &r, 1)) {
		nx2h_stage_free(st, len);
		return NULL;
	}
	struct vma *v = new_vma(a, a + len, WDATA, L_PROT_READ | L_PROT_WRITE);
	if (!v) {
		nx2h_image_unmap(a, st, len);
		nx2h_stage_free(st, len);
		return NULL;
	}
	v->stage = st;
	insert(p, v);
	return v;
}

/* Splits RESV v so that [a, a+len) becomes WDATA (2 MiB granules, clipped
 * to the reservation). The pieces of the reservation keep their kind. */
static long resv_commit(struct nx2_proc *p, struct vma *v, uint64_t a, uint64_t len)
{
	uint64_t s = DOWN(a, TWO_MB), e = UP(a + len, TWO_MB);
	if (s < v->start) s = v->start;
	if (e > v->end) e = v->end;
	/* parts already committed inside are separate WDATA vmas: skip them */
	for (uint64_t x = s; x < e;) {
		struct vma *w = find(p, x);
		if (w && w->kind == WDATA) {
			x = w->end;
			continue;
		}
		uint64_t ce = e;
		for (struct vma *q = (struct vma *)p->vmas; q; q = q->next)
			if (q->kind == WDATA && q->start > x && q->start < ce)
				ce = q->start;
		/* cut [x, ce) out of the reservation vma that holds it */
		struct vma *r = find(p, x);
		if (!r || r->kind != RESV)
			return -NX2_EINVAL;
		uint64_t rs = r->start, re = r->end;
		if (x > rs && ce < re) {
			struct vma *tail = new_vma(ce, re, RESV, 0);
			if (!tail)
				return -NX2_ENOMEM;
			tail->va_lo = ce;
			tail->va_hi = r->va_hi;
			r->end = x;
			r->va_hi = x;
			insert(p, tail);
		} else if (x > rs) {
			r->end = x;
			r->va_hi = r->va_hi > re ? r->va_hi : x;
		} else if (ce < re) {
			r->start = ce;
		} else {
			r->end = r->start;   /* empty, removed below */
		}
		if (!commit_wdata(p, x, ce - x))
			return -NX2_ENOMEM;
		x = ce;
	}
	/* drop empty reservations */
	for (struct vma **pp = (struct vma **)&p->vmas; *pp;) {
		if ((*pp)->kind == RESV && (*pp)->start >= (*pp)->end) {
			struct vma *d = *pp;
			*pp = d->next;
			free(d);
		} else {
			pp = &(*pp)->next;
		}
	}
	return 0;
}

/* Is fd an ELF object whose first PT_LOAD starts at file offset off? */
static int elf_first_segment(int fd, uint64_t off, int *first_prot, uint64_t *span)
{
	unsigned char eh[64];
	if (lkl_sys_pread64(fd, (char *)eh, 64, 0) != 64 || memcmp(eh, "\177ELF", 4) || eh[4] != 2)
		return 0;
	uint64_t phoff;
	uint16_t phnum, phentsize, type;
	memcpy(&type, eh + 16, 2);
	memcpy(&phoff, eh + 32, 8);
	memcpy(&phentsize, eh + 54, 2);
	memcpy(&phnum, eh + 56, 2);
	if (type != 3 || phentsize != 56 || phnum > 64)
		return 0;
	unsigned char ph[64 * 56];
	if (lkl_sys_pread64(fd, (char *)ph, (unsigned long)phnum * 56, phoff) != phnum * 56)
		return 0;
	int found = 0;
	uint64_t lo = ~0ULL, hi = 0;
	for (int i = 0; i < phnum; i++) {
		uint32_t pt, pf;
		uint64_t po, pv, pm;
		memcpy(&pt, ph + i * 56, 4);
		memcpy(&pf, ph + i * 56 + 4, 4);
		memcpy(&po, ph + i * 56 + 8, 8);
		memcpy(&pv, ph + i * 56 + 16, 8);
		memcpy(&pm, ph + i * 56 + 40, 8);
		if (pt != 1)
			continue;
		if (!found) {
			found = DOWN(po, PAGE) == off;
			*first_prot = (pf & 4 ? L_PROT_READ : 0) | (pf & 2 ? L_PROT_WRITE : 0) | (pf & 1 ? L_PROT_EXEC : 0);
		}
		if (pv < lo) lo = pv;
		if (pv + pm > hi) hi = pv + pm;
	}
	*span = UP(hi, PAGE) - DOWN(lo, PAGE);
	return found;
}

static long map_image(struct nx2_proc *p, int fd, uint64_t fixed, struct vma *resv)
{
	char path[64];
	snprintf(path, sizeof(path), "fd %d", fd);
	char link[160] = {0};
	char procp[64];
	snprintf(procp, sizeof(procp), "/proc/self/fd/%d", fd);
	if (lkl_sys_readlink(procp, link, sizeof(link) - 1) > 0)
		snprintf(path, sizeof(path), "%s", link);
	struct nx2_image *img;
	long rc = nx2_image_load_fd(fd, link[0] ? link : path, fixed, &img);
	if (rc)
		return rc;
	uint64_t s = DOWN(img->lo, PAGE), e = UP(img->hi, PAGE);
	/* everything that can fail first, so a failure changes nothing */
	struct vma *head = NULL, *v = new_vma(s, e, NX2_VMA_IMAGE, L_PROT_READ | L_PROT_EXEC);
	if (v && resv && resv->start < s && !(head = new_vma(resv->start, s, RESV, 0))) {
		free(v);
		v = NULL;
	}
	if (!v) {
		nx2_image_free(img);
		return -NX2_ENOMEM;
	}
	if (resv) {
		/* the image replaces the part of the reservation it covers; its
		 * islands live in the reservation's slack */
		if (head) {
			head->va_lo = resv->va_lo;
			head->va_hi = s;
			insert(p, head);
		}
		if (resv->end > e) {
			resv->start = e;
			resv->va_lo = e;
		} else {
			resv->end = resv->start;
		}
	}
	v->img = img;
	v->va_lo = img->map_base;
	v->va_hi = img->map_base + img->map_len;
	insert(p, v);
	img->next = p->images;
	p->images = img;
	return (long)s;
}

/* The contents of a private file mapping: from the file, unless the file
 * is mapped shared somewhere - then that object holds the current data (a
 * compositor writes a keymap or a memfd through MAP_SHARED; the client
 * maps it MAP_PRIVATE). */
static long priv_read(int fd, char *dst, uint64_t len, uint64_t off)
{
	struct lkl_stat st;
	if (!lkl_sys_fstat(fd, &st)) {
		nx2_mutex_lock(&sh_lock);
		struct shobj *o = shobjs;
		while (o && !(o->dev == st.st_dev && o->ino == st.st_ino))
			o = o->next;
		if (o) {
			uint64_t have = off < o->cap ? o->cap - off : 0, n = len < have ? len : have;
			memcpy(dst, (const char *)o->addr + off, n);
			if (n < len)
				memset(dst + n, 0, len - n);
			nx2_mutex_unlock(&sh_lock);
			return (long)n;
		}
		nx2_mutex_unlock(&sh_lock);
	}
	return lkl_sys_pread64(fd, dst, len, off);
}

long nx2_mm_mmap(struct nx2_proc *p, uint64_t addr, uint64_t len, int prot, int flags, int fd, uint64_t off)
{
	if (!len || (off & (PAGE - 1)) || (addr & (PAGE - 1)))
		return -NX2_EINVAL;
	len = UP(len, PAGE);
	int fixed = flags & (L_MAP_FIXED | L_MAP_FIXED_NOREPLACE);
	int anon = flags & L_MAP_ANONYMOUS;
	long ret;
	nx2_mutex_lock(plock(p));

	/* ---- MAP_SHARED (not at a fixed address): the one shared object ---- */
	if ((flags & L_MAP_SHARED) && !fixed && !(prot & L_PROT_EXEC)) {
		/* KMS buffers (/dev/dri, major 226): the kernel's own memory, which
		 * the display scans out (nx2drm, syscall nx2_dev_map) */
		struct lkl_stat dst;
		if (!anon && !lkl_sys_fstat(fd, &dst) && (dst.st_mode & 0170000) == 0020000 &&
		    ((dst.st_rdev >> 8) & 0xfff) == 226) {
			long dm[6] = { fd, (long)len, (long)(off >> 12), 0, 0, 0 };
			long k = lkl_syscall(251 /* nx2_dev_map */, dm);
			if (k < 0 && k > -4096) {
				NX2_LOGW(MEM, 3042, "device mapping of %llu KiB at offset %#llx: %ld", (unsigned long long)(len >> 10),
					 (unsigned long long)off, k);
				ret = k;
				goto out;
			}
			struct vma *dv = new_vma((uint64_t)k, (uint64_t)k + len, NX2_VMA_SHARED, prot);
			if (!dv) {
				ret = -NX2_ENOMEM;
				goto out;
			}
			dv->sh = NULL;   /* kernel memory: nothing to release */
			insert(p, dv);
			ret = k;
			goto out;
		}
		struct shobj *o = sh_get(anon ? -1 : fd, anon ? 0 : off, len);
		if (!o) {
			ret = -NX2_ENOMEM;
			goto out;
		}
		uint64_t a = o->addr + (anon ? 0 : off);
		struct vma *nv = new_vma(a, a + len, NX2_VMA_SHARED, prot);
		if (!nv) {
			sh_put(o);
			ret = -NX2_ENOMEM;
			goto out;
		}
		nv->sh = o;
		insert(p, nv);
		ret = (long)a;
		goto out;
	}

	/* ---- an ELF object mapped by ld.so ---- */
	if (!anon && !(flags & L_MAP_SHARED)) {
		int first_prot;
		uint64_t span;
		if (elf_first_segment(fd, off, &first_prot, &span) && first_prot == prot && len >= span) {
			struct vma *r = fixed ? find(p, addr) : NULL;
			if (fixed && (!r || r->kind != RESV || addr + span > r->end)) {
				NX2_LOGW(MEM, 3020, "ELF object at fixed %#llx outside a reservation", (unsigned long long)addr);
				ret = -NX2_ENOMEM;
				goto out;
			}
			ret = map_image(p, fd, fixed ? addr : 0, r);
			goto out;
		}
		/* later segments of an object already mapped: they are there */
		struct vma *v = fixed ? find(p, addr) : NULL;
		if (v && v->kind == NX2_VMA_IMAGE && addr + len <= UP(v->img->hi, PAGE)) {
			ret = (long)addr;
			goto out;
		}
	}
	if ((prot & L_PROT_EXEC) && anon) {
		NX2_LOGW(MEM, 3021, "executable anonymous memory refused (JIT): %llu KiB", (unsigned long long)(len >> 10));
		ret = -NX2_EACCES;
		goto out;
	}

	/* ---- anonymous zero pages over part of an image (ld.so's bss) ---- */
	struct vma *at = fixed ? find(p, addr) : NULL;
	if (at && at->kind == NX2_VMA_IMAGE) {
		if (prot & L_PROT_WRITE)
			memset((void *)addr, 0, len);   /* the image's own RW pages */
		ret = (long)addr;
		goto out;
	}

	/* ---- inside a reservation ---- */
	if (at && at->kind == RESV) {
		if (prot == 0) {
			ret = (long)addr;   /* already reserved */
			goto out;
		}
		if ((ret = resv_commit(p, at, addr, len)))
			goto out;
		if (!anon) {
			long r = lkl_sys_pread64(fd, (char *)addr, len, off);
			if (r < 0) {
				ret = r;
				goto out;
			}
		}
		ret = (long)addr;
		goto out;
	}
	if (at && at->kind == WDATA) {
		memset((void *)addr, 0, len);
		if (!anon)
			lkl_sys_pread64(fd, (char *)addr, len, off);
		ret = (long)addr;
		goto out;
	}

	/* ---- a new reservation (anonymous PROT_NONE) ---- */
	if (anon && prot == 0 && !fixed) {
		uint64_t a = nx2_va_alloc(NX2_VA_IMAGE, len + 2 * SLACK, TWO_MB, SLACK);
		if (!a) {
			ret = -NX2_ENOMEM;
			goto out;
		}
		struct vma *v = new_vma(a + SLACK, a + SLACK + len, RESV, 0);
		if (!v) {
			nx2_va_free(NX2_VA_IMAGE, a, len + 2 * SLACK);
			ret = -NX2_ENOMEM;
			goto out;
		}
		v->va_lo = a;
		v->va_hi = a + SLACK + len + SLACK;
		insert(p, v);
		ret = (long)(a + SLACK);
		goto out;
	}

	/* ---- data window ---- */
	uint64_t a = addr;
	if (fixed) {
		if (nx2_va_window_of(a) != NX2_VA_DATA && !(anywhere() && find(p, a))) {
			NX2_LOGW(MEM, 3022, "fixed mapping outside the guest windows: %#llx", (unsigned long long)a);
			ret = -NX2_ENOMEM;
			goto out;
		}
		struct vma *v = find(p, a);
		if (v && (flags & L_MAP_FIXED_NOREPLACE)) {
			ret = -NX2_EEXIST;
			goto out;
		}
		if (v && a + len <= v->end) {
			/* replacing pages of an existing data area: an area of their own
			 * with the new rights (the snapshot of a fork reads by them) */
			int dk = v->kind == NX2_VMA_ANON || v->kind == NX2_VMA_FILE || v->kind == NX2_VMA_STACK;
			if (dk && (split_data(p, v, a) || (v = find(p, a)) == NULL || split_data(p, v, a + len))) {
				ret = -NX2_ENOMEM;
				goto out;
			}
			if (nx2h_data_protect(DOWN(a, PAGE), len, NX2H_PROT_R | NX2H_PROT_W)) {
				ret = -NX2_ENOMEM;   /* the pages could not be made writable */
				goto out;
			}
			memset((void *)a, 0, len);
			if (!anon)
				priv_read(fd, (char *)a, len, off);
			if (hprot(prot) != (NX2H_PROT_R | NX2H_PROT_W))
				nx2h_data_protect(a, len, hprot(prot));
			if (dk)
				v->prot = prot;
			ret = (long)a;
			goto out;
		}
		if (v || anywhere() || nx2_va_claim(NX2_VA_DATA, a, len)) {
			NX2_LOGW(MEM, 3023, "fixed mapping over foreign pages at %#llx", (unsigned long long)a);
			ret = -NX2_ENOMEM;
			goto out;
		}
	} else if (anywhere()) {
		/* the host chooses: one block of its own */
		struct hblock *hb = calloc(1, sizeof(*hb));
		uint64_t at = 0;
		if (!hb || nx2h_data_map(&at, len)) {
			free(hb);
			ret = -NX2_ENOMEM;
			goto out;
		}
		hb->addr = at;
		hb->len = len;
		hb->refs = 1;
		a = at;
		if (!anon && priv_read(fd, (char *)a, len, off) < 0) {
			hb_put(hb);
			ret = -NX2_EIO;
			goto out;
		}
		if (hprot(prot) != (NX2H_PROT_R | NX2H_PROT_W) && nx2h_data_protect(a, len, hprot(prot))) {
			hb_put(hb);
			ret = -NX2_ENOMEM;
			goto out;
		}
		struct vma *nv = new_vma(a, a + len, anon ? NX2_VMA_ANON : NX2_VMA_FILE, prot);
		if (!nv) {
			hb_put(hb);
			ret = -NX2_ENOMEM;
			goto out;
		}
		nv->hb = hb;
		insert(p, nv);
		ret = (long)a;
		goto out;
	} else {
		a = nx2_va_alloc(NX2_VA_DATA, len, len >= TWO_MB ? TWO_MB : PAGE, 0);
		if (!a) {
			ret = -NX2_ENOMEM;
			goto out;
		}
	}
	if ((ret = commit_data(a, len, L_PROT_READ | L_PROT_WRITE))) {
		nx2_va_free(NX2_VA_DATA, a, len);
		goto out;
	}
	if (!anon) {
		long r = priv_read(fd, (char *)a, len, off);
		if (r < 0) {
			nx2h_data_unmap(a, len);
			nx2_va_free(NX2_VA_DATA, a, len);
			ret = r;
			goto out;
		}
	}
	if (hprot(prot) != (NX2H_PROT_R | NX2H_PROT_W) && nx2h_data_protect(a, len, hprot(prot))) {
		nx2h_data_unmap(a, len);
		nx2_va_free(NX2_VA_DATA, a, len);
		ret = -NX2_ENOMEM;
		goto out;
	}
	struct vma *nv = new_vma(a, a + len, anon ? NX2_VMA_ANON : NX2_VMA_FILE, prot);
	if (!nv) {
		nx2h_data_unmap(a, len);
		nx2_va_free(NX2_VA_DATA, a, len);
		ret = -NX2_ENOMEM;
		goto out;
	}
	insert(p, nv);
	if (flags & L_MAP_SHARED)
		NX2_LOGD(MEM, 3024, "MAP_SHARED handled as private (%llu KiB)", (unsigned long long)(len >> 10));
	ret = (long)a;
out:
	nx2_mutex_unlock(plock(p));
	return ret;
}

static uint64_t sh_mem(uint64_t cap)
{
	uint64_t at = 0;
	if (anywhere())
		return nx2h_data_map(&at, cap) ? 0 : at;
	at = nx2_va_alloc(NX2_VA_DATA, cap, TWO_MB, 0);
	if (at && commit_data(at, cap, L_PROT_READ | L_PROT_WRITE)) {
		nx2_va_free(NX2_VA_DATA, at, cap);
		at = 0;
	}
	return at;
}

static void sh_put(struct shobj *o)
{
	nx2_mutex_lock(&sh_lock);
	if (--o->refs > 0) {
		nx2_mutex_unlock(&sh_lock);
		return;
	}
	for (struct shobj **q = &shobjs; *q; q = &(*q)->next)
		if (*q == o) {
			*q = o->next;
			break;
		}
	nx2_mutex_unlock(&sh_lock);
	nx2h_data_unmap(o->addr, o->cap);
	if (!anywhere())
		nx2_va_free(NX2_VA_DATA, o->addr, o->cap);
	free(o);
}

/* the object for fd (in the calling task's table; fd < 0: anonymous) with
 * at least off+len bytes; a reference is taken */
static struct shobj *sh_get(int fd, uint64_t off, uint64_t len)
{
	uint64_t need = UP(off + len, PAGE), dev = 0, ino = 0, size = 0;
	if (fd >= 0) {
		struct lkl_stat st;
		if (lkl_sys_fstat(fd, &st))
			return NULL;
		dev = st.st_dev;
		ino = st.st_ino;
		size = (uint64_t)st.st_size;
	}
	nx2_mutex_lock(&sh_lock);
	struct shobj *o = NULL;
	if (fd >= 0)
		for (o = shobjs; o && !(o->dev == dev && o->ino == ino); o = o->next)
			;
	if (o && need <= o->cap) {
		o->refs++;
		nx2_mutex_unlock(&sh_lock);
		return o;
	}
	uint64_t want = need > size ? need : UP(size, PAGE);
	uint64_t cap = want < (64ULL << 20) ? UP(want * 2, TWO_MB) : UP(want, TWO_MB);
	struct shobj *n = calloc(1, sizeof(*n));
	uint64_t a = n ? sh_mem(cap) : 0;
	if (!a) {
		free(n);
		nx2_mutex_unlock(&sh_lock);
		NX2_LOGW(MEM, 3040, "shared mapping of %llu KiB: no memory", (unsigned long long)(cap >> 10));
		return NULL;
	}
	n->dev = dev;
	n->ino = ino;
	n->addr = a;
	n->cap = cap;
	n->refs = 1;
	memset((void *)a, 0, cap);
	if (o) {
		/* grew beyond its room: the contents move; mappings made before
		 * keep the old copy (the compositor maps again on a pool resize) */
		memcpy((void *)a, (void *)o->addr, o->cap);
		o->dev = o->ino = 0;
		NX2_LOGW(MEM, 3041, "shared object of inode %llu moved: %llu -> %llu KiB", (unsigned long long)ino,
			 (unsigned long long)(o->cap >> 10), (unsigned long long)(cap >> 10));
	} else if (fd >= 0 && size) {
		lkl_sys_pread64(fd, (char *)a, size < cap ? size : cap, 0);
	}
	n->next = shobjs;
	shobjs = n;
	nx2_mutex_unlock(&sh_lock);
	return n;
}

void *nx2_shared_get(int lkl_fd, uint64_t len)
{
	struct shobj *o = sh_get(lkl_fd, 0, len);
	return o ? (void *)o->addr : NULL;
}

void nx2_shared_put(void *addr)
{
	nx2_mutex_lock(&sh_lock);
	struct shobj *o = shobjs;
	while (o && o->addr != (uint64_t)addr)
		o = o->next;
	nx2_mutex_unlock(&sh_lock);
	if (o)
		sh_put(o);
}

/* writes a file-backed shared object back to its file: through a
 * descriptor of the calling task that refers to the same file (the mapper
 * normally still holds it: map, fill, unmap, then seal or send) */
static void sh_writeback(struct shobj *o)
{
	if (!o || (!o->dev && !o->ino))
		return;
	for (int fd = 0; fd < 1024; fd++) {
		struct lkl_stat st;
		if (lkl_sys_fstat(fd, &st))
			continue;
		if (st.st_dev != o->dev || st.st_ino != o->ino)
			continue;
		uint64_t n = (uint64_t)st.st_size < o->cap ? (uint64_t)st.st_size : o->cap;
		long w = n ? lkl_sys_pwrite64(fd, (const char *)o->addr, n, 0) : 0;
		NX2_LOGD(MEM, 3043, "shared object of inode %llu: %llu bytes written back through fd %d (%ld)",
			 (unsigned long long)o->ino, (unsigned long long)n, fd, w);
		return;
	}
	NX2_LOGD(MEM, 3044, "shared object of inode %llu: no open descriptor, contents not written back",
		 (unsigned long long)o->ino);
}

long nx2_mm_msync(struct nx2_proc *p, uint64_t addr, uint64_t len)
{
	nx2_mutex_lock(plock(p));
	for (struct vma *v = (struct vma *)p->vmas; v; v = v->next)
		if (v->kind == NX2_VMA_SHARED && v->sh && v->start < addr + len && v->end > addr)
			sh_writeback(v->sh);
	nx2_mutex_unlock(plock(p));
	return 0;
}

static void drop_vma(struct nx2_proc *p, struct vma *v)
{
	switch (v->kind) {
	case NX2_VMA_SHARED:
		if (v->sh) {   /* NULL: a device buffer of the kernel */
			if (v->sh->refs == 1 && (v->prot & L_PROT_WRITE))
				sh_writeback(v->sh);   /* the last mapping: the file keeps the data */
			sh_put(v->sh);
		}
		break;
	case NX2_VMA_ANON:
	case NX2_VMA_FILE:
	case NX2_VMA_STACK:
		if (v->hb) {
			hb_put(v->hb);
			break;
		}
		nx2h_data_unmap(v->start, v->end - v->start);
		nx2_va_free(NX2_VA_DATA, v->start, v->end - v->start);
		break;
	case RESV:
		nx2_va_free(NX2_VA_IMAGE, v->va_lo, v->va_hi - v->va_lo);
		break;
	case WDATA:
		nx2h_image_unmap(v->start, v->stage, v->end - v->start);
		nx2h_stage_free(v->stage, v->end - v->start);
		nx2_va_free(NX2_VA_IMAGE, v->start, v->end - v->start);
		break;
	case NX2_VMA_IMAGE: {
		struct nx2_image **pp = &p->images;
		while (*pp && *pp != v->img)
			pp = &(*pp)->next;
		if (*pp)
			*pp = v->img->next;
		nx2_image_free(v->img);
		break;
	}
	}
}

long nx2_mm_munmap(struct nx2_proc *p, uint64_t addr, uint64_t len)
{
	if (addr & (PAGE - 1))
		return -NX2_EINVAL;
	len = UP(len, PAGE);
	uint64_t end = addr + len;
	long n = 0;
	nx2_mutex_lock(plock(p));
	for (struct vma **pp = (struct vma **)&p->vmas; *pp;) {
		struct vma *v = *pp;
		if (v->end <= addr || v->start >= end) {
			pp = &v->next;
			continue;
		}
		/* a fork child in its parent's memory: the parent's areas stay
		 * (their contents come back from the snapshot) */
		if (p->borrowed_by && (!v->born_borrowed || nx2_share_active(p))) {
			NX2_LOGD(MEM, 3032, "fork child: munmap of parent memory %#llx deferred", (unsigned long long)addr);
			pp = &v->next;
			continue;
		}
		int whole = addr <= v->start && end >= v->end;
		if (v->kind == NX2_VMA_SHARED && !whole) {
			/* part of a shared mapping: the object stays until the whole goes */
			pp = &v->next;
			continue;
		}
		if (v->kind == NX2_VMA_IMAGE || v->kind == WDATA) {
			if (!whole) {   /* ld.so trims around images: the image stays */
				pp = &v->next;
				continue;
			}
		} else if (!whole) {
			/* partial unmap of data/reservation: split */
			uint64_t cs = addr > v->start ? addr : v->start, ce = end < v->end ? end : v->end;
			if (v->kind == RESV) {
				/* the address space stays with the reservation's slack bookkeeping
				 * only when the whole reservation goes; parts just shrink it */
				if (cs == v->start)
					v->start = ce;
				else if (ce == v->end)
					v->end = cs;
				else {
					struct vma *tail = new_vma(ce, v->end, RESV, 0);
					if (!tail) {
						n = -NX2_ENOMEM;
						break;
					}
					tail->va_lo = ce;
					tail->va_hi = v->va_hi;
					v->end = cs;
					v->va_hi = cs;
					insert(p, tail);
				}
			} else {
				/* the tail first: a failed split must leave the pages mapped */
				struct vma *tail = NULL;
				if (cs != v->start && ce != v->end && !(tail = new_vma(ce, v->end, v->kind, v->prot))) {
					n = -NX2_ENOMEM;
					break;
				}
				if (!v->hb) {
					nx2h_data_unmap(cs, ce - cs);
					nx2_va_free(NX2_VA_DATA, cs, ce - cs);
				}
				/* host block: the part stays allocated until the block goes */
				if (cs == v->start)
					v->start = ce;
				else if (ce == v->end)
					v->end = cs;
				else {
					tail->hb = v->hb;
					if (tail->hb)
						tail->hb->refs++;
					v->end = cs;
					insert(p, tail);
				}
			}
			pp = &v->next;
			continue;
		}
		*pp = v->next;
		drop_vma(p, v);
		free(v);
	}
	nx2_mutex_unlock(plock(p));
	return n;
}

long nx2_mm_mprotect(struct nx2_proc *p, uint64_t addr, uint64_t len, int prot)
{
	if (addr & (PAGE - 1))
		return -NX2_EINVAL;
	len = UP(len, PAGE);
	long ret = 0;
	nx2_mutex_lock(plock(p));
	for (uint64_t a = addr; a < addr + len;) {
		struct vma *v = find(p, a);
		if (!v) {
			ret = -NX2_ENOMEM;
			break;
		}
		uint64_t e = v->end < addr + len ? v->end : addr + len;
		switch (v->kind) {
		case NX2_VMA_IMAGE:
			ret = nx2_image_protect(v->img, a, e - a, hprot(prot) | (prot & L_PROT_EXEC ? NX2H_PROT_X : 0));
			break;
		case RESV:
			if (prot) {
				ret = resv_commit(p, v, a, e - a);
				if (!ret && hprot(prot) != (NX2H_PROT_R | NX2H_PROT_W))
					NX2_LOGD(MEM, 3025, "reservation data stays RW (prot %d)", prot);
			}
			break;
		case WDATA:
			if (prot & L_PROT_EXEC)
				ret = -NX2_EACCES;
			/* RW-only image: R or none requests keep RW (no rights change
			 * inside RO images); reported at debug level */
			break;
		case NX2_VMA_SHARED:
			/* shared by every mapper: its pages stay RW for all of them */
			if (prot & L_PROT_EXEC)
				ret = -NX2_EACCES;
			else
				v->prot = prot;
			break;
		default:
			if (prot & L_PROT_EXEC) {
				NX2_LOGW(MEM, 3026, "mprotect PROT_EXEC on data refused (JIT)");
				ret = -NX2_EACCES;
			} else if (v->prot == prot) {
				break;   /* nothing changes (also no split) */
			} else if (split_data(p, v, a) || (v = find(p, a)) == NULL || split_data(p, v, e)) {
				ret = -NX2_ENOMEM;
			} else if (nx2h_data_protect(a, e - a, hprot(prot))) {
				ret = -NX2_ENOMEM;
			} else {
				v->prot = prot;   /* exactly [a, e) after the splits */
			}
		}
		if (ret)
			break;
		a = e;
	}
	nx2_mutex_unlock(plock(p));
	return ret;
}

long nx2_mm_brk(struct nx2_proc *p, uint64_t addr)
{
	if (!p->brk_start)
		return 0;   /* no break area (host-placed data): glibc falls back to mmap */
	nx2_mutex_lock(plock(p));
	if (addr < p->brk_start || addr > p->brk_start + (1ULL << 30)) {
		uint64_t cur = p->brk_cur;
		nx2_mutex_unlock(plock(p));
		return (long)cur;
	}
	uint64_t need = UP(addr, TWO_MB);
	if (need > p->brk_end) {
		if (commit_data(p->brk_end, need - p->brk_end, L_PROT_READ | L_PROT_WRITE)) {
			uint64_t cur = p->brk_cur;
			nx2_mutex_unlock(plock(p));
			return (long)cur;   /* Linux: brk returns the old break on failure */
		}
		p->brk_end = need;
	}
	p->brk_cur = addr;
	nx2_mutex_unlock(plock(p));
	return (long)addr;
}

long nx2_mm_madvise(struct nx2_proc *p, uint64_t addr, uint64_t len, int advice)
{
	if (advice != L_MADV_DONTNEED)
		return 0;   /* hints */
	/* DONTNEED on private anonymous memory: the pages read as zero again */
	nx2_mutex_lock(plock(p));
	struct vma *v = find(p, addr);
	if (v && (v->kind == NX2_VMA_ANON || v->kind == NX2_VMA_STACK || v->kind == WDATA) &&
	    addr + len <= v->end && (v->prot & L_PROT_WRITE))
		memset((void *)addr, 0, UP(len, PAGE));
	nx2_mutex_unlock(plock(p));
	return 0;
}

long nx2_mm_mremap(struct nx2_proc *p, uint64_t old, uint64_t oldlen, uint64_t newlen, int flags, uint64_t newaddr)
{
	oldlen = UP(oldlen, PAGE);
	newlen = UP(newlen, PAGE);
	if (newlen <= oldlen) {
		if (newlen < oldlen)
			nx2_mm_munmap(p, old + newlen, oldlen - newlen);
		return (long)old;
	}
	if (!(flags & L_MREMAP_MAYMOVE))
		return -NX2_ENOMEM;
	nx2_mutex_lock(plock(p));
	struct vma *v = find(p, old);
	int prot = v ? v->prot : 0, ok = v && (v->kind == NX2_VMA_ANON || v->kind == NX2_VMA_FILE);
	nx2_mutex_unlock(plock(p));
	if (!ok)
		return -NX2_EINVAL;
	long n = nx2_mm_mmap(p, 0, newlen, prot | L_PROT_READ | L_PROT_WRITE, L_MAP_PRIVATE | L_MAP_ANONYMOUS, -1, 0);
	if (n < 0)
		return n;
	memcpy((void *)n, (void *)old, oldlen);
	if (!(prot & L_PROT_WRITE))
		nx2_mm_mprotect(p, (uint64_t)n, newlen, prot);
	nx2_mm_munmap(p, old, oldlen);
	(void)newaddr;
	return n;
}

/* an image the runtime mapped itself (program and interpreter at exec) */
int nx2_mm_add_image(struct nx2_proc *p, struct nx2_image *img)
{
	nx2_mutex_lock(plock(p));
	struct vma *v = new_vma(DOWN(img->lo, PAGE), UP(img->hi, PAGE), NX2_VMA_IMAGE, L_PROT_READ | L_PROT_EXEC);
	if (!v) {
		NX2_LOGE(MEM, 3013, "no memory for the vma of an image");
		nx2_mutex_unlock(plock(p));
		return -NX2_ENOMEM;
	}
	v->img = img;
	v->va_lo = img->map_base;
	v->va_hi = img->map_base + img->map_len;
	insert(p, v);
	nx2_mutex_unlock(plock(p));
	return 0;
}

uint64_t nx2_mm_alloc_data(struct nx2_proc *p, uint64_t len, int kind)
{
	long a = nx2_mm_mmap(p, 0, len, L_PROT_READ | L_PROT_WRITE, L_MAP_PRIVATE | L_MAP_ANONYMOUS, -1, 0);
	if (a < 0)
		return 0;
	nx2_mutex_lock(plock(p));
	struct vma *v = find(p, (uint64_t)a);
	if (v)
		v->kind = kind;
	nx2_mutex_unlock(plock(p));
	return (uint64_t)a;
}

/* Everything of a process' memory goes (exit, execve). */
void nx2_mm_free_all(struct nx2_proc *p)
{
	nx2_mutex_lock(plock(p));
	struct vma *v = (struct vma *)p->vmas;
	p->vmas = NULL;
	while (v) {
		struct vma *n = v->next;
		drop_vma(p, v);
		free(v);
		v = n;
	}
	if (p->brk_end > p->brk_start)
		nx2h_data_unmap(p->brk_start, p->brk_end - p->brk_start);
	if (p->brk_start)
		nx2_va_free(NX2_VA_DATA, p->brk_start, 1ULL << 30);   /* none when the host places data */
	p->brk_start = p->brk_cur = p->brk_end = 0;
	p->images = NULL;
	nx2_mutex_unlock(plock(p));
}

/* fork by snapshot: the writable memory of p, copied aside */
struct snap_piece { uint64_t addr, len; void *copy; };
struct snapshot { int n, cap; struct snap_piece *v; uint64_t bytes; struct nx2_proc *p; uint64_t brk_cur, brk_end, seq; };

static int snap_add(struct snapshot *s, uint64_t a, uint64_t len)
{
	if (!len)
		return 0;
	if (s->n == s->cap) {
		int cap = s->cap ? s->cap * 2 : 32;
		void *nv = realloc(s->v, (size_t)cap * sizeof(*s->v));
		if (!nv)
			return -1;
		s->v = nv;
		s->cap = cap;
	}
	void *c = malloc(len);
	if (!c)
		return -1;
	memcpy(c, (void *)a, len);
	s->v[s->n++] = (struct snap_piece){ a, len, c };
	s->bytes += len;
	return 0;
}

void *nx2_mm_snapshot(struct nx2_proc *p, uint64_t only_containing)
{
	struct snapshot *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->p = p;
	s->brk_cur = p->brk_cur;
	s->brk_end = p->brk_end;
	s->seq = __atomic_load_n(&vma_seq, __ATOMIC_RELAXED);
	uint64_t t0 = nx2h_monotonic_ns();
	nx2_mutex_lock(plock(p));
	int ok = 1;
	for (struct vma *v = (struct vma *)p->vmas; v && ok; v = v->next) {
		if (only_containing && !(only_containing >= v->start && only_containing < v->end))
			continue;
		switch (v->kind) {
		case NX2_VMA_ANON: case NX2_VMA_FILE: case NX2_VMA_STACK:
			if (v->prot & L_PROT_WRITE) {
				uint64_t a = only_containing ? DOWN(only_containing, PAGE) - 4096 : v->start;
				if (a < v->start)
					a = v->start;
				ok = !snap_add(s, a, v->end - a);
			}
			break;
		case WDATA:
			ok = !snap_add(s, v->start, v->end - v->start);
			break;
		case NX2_VMA_IMAGE:
			for (int i = 0; i < v->img->nranges && ok; i++)
				if (v->img->ranges[i].prot & NX2H_PROT_W)
					ok = !snap_add(s, v->img->map_base + v->img->ranges[i].offset, v->img->ranges[i].size);
			break;
		}
	}
	if (ok && !only_containing && p->brk_end > p->brk_start)
		ok = !snap_add(s, p->brk_start, p->brk_end - p->brk_start);
	nx2_mutex_unlock(plock(p));
	if (!ok) {
		NX2_LOGW(MEM, 3030, "fork snapshot of pid %d failed (%llu KiB)", p->pid, (unsigned long long)(s->bytes >> 10));
		nx2_mm_restore(s);   /* frees */
		return NULL;
	}
	NX2_LOGD(MEM, 3031, "fork snapshot pid %d: %d pieces, %llu KiB, %.2f ms", p->pid, s->n,
		 (unsigned long long)(s->bytes >> 10), (nx2h_monotonic_ns() - t0) / 1e6);
	return s;
}

/* Restore against the current owner of the saved mappings. After exec,
 * the original process may have a different address space view. */
void nx2_mm_swap_restore(struct nx2_proc *p, void *sp)
{
	struct snapshot *s = sp;
	nx2_mutex_lock(plock(p));
	p->brk_cur = s->brk_cur;
	for (int i = 0; i < s->n; i++) {
		struct vma *v = find(p, s->v[i].addr);
		int in_brk = p->brk_end > p->brk_start && s->v[i].addr >= p->brk_start &&
			     s->v[i].addr + s->v[i].len <= p->brk_end;   /* committed up to brk_end, never shrinks */
		int ok = in_brk || (v && s->v[i].addr + s->v[i].len <= v->end &&
				    (v->kind == NX2_VMA_IMAGE || v->kind == WDATA || (v->prot & L_PROT_WRITE)));
		if (ok)
			memcpy((void *)s->v[i].addr, s->v[i].copy, s->v[i].len);
		else
			NX2_LOGW(MEM, 3033, "swap: %#llx+%llu no longer writable, view not restored there",
				 (unsigned long long)s->v[i].addr, (unsigned long long)s->v[i].len);
		free(s->v[i].copy);
	}
	nx2_mutex_unlock(plock(p));
	free(s->v);
	free(s);
}

void nx2_mm_swap_free(void *sp)
{
	struct snapshot *s = sp;
	for (int i = 0; i < s->n; i++)
		free(s->v[i].copy);
	free(s->v);
	free(s);
}

void nx2_mm_restore(void *sp)
{
	struct snapshot *s = sp;
	struct nx2_proc *p = s->p;
	/* what the child made in the parent's memory goes */
	nx2_mutex_lock(plock(p));
	for (struct vma **pp = (struct vma **)&p->vmas; *pp;) {
		struct vma *v = *pp;
		if (v->born_borrowed && v->born_seq > s->seq) {
			*pp = v->next;
			drop_vma(p, v);
			free(v);
		} else {
			pp = &v->next;
		}
	}
	p->brk_cur = s->brk_cur;   /* committed brk pages beyond stay committed */
	nx2_mutex_unlock(plock(p));
	for (int i = 0; i < s->n; i++) {
		memcpy((void *)s->v[i].addr, s->v[i].copy, s->v[i].len);
		free(s->v[i].copy);
	}
	free(s->v);
	free(s);
}

/* memory of one process by kind (diagnostics: which programs fill the
 * budget): code images incl. their data, data areas, reserved image-window
 * data, shared objects (counted for every mapper) */
void nx2_mm_usage(struct nx2_proc *p, uint64_t *images, uint64_t *data, int *nimages)
{
	uint64_t im = 0, d = 0, wdata = 0, stack = 0, shared = 0, anon = 0, file = 0, hsum[5] = { 0 }, tops[8] = { 0 };
	int topc[8] = { 0 };
	int n = 0, nw = 0, hist[5] = { 0 };
	nx2_mutex_lock(plock(p));
	uint64_t brk = p->brk_end - p->brk_start;
	uint64_t reserved = p->brk_start ? (1ULL << 30) - brk : 0;
	d += brk;
	for (struct vma *v = (struct vma *)p->vmas; v; v = v->next) {
		uint64_t len = v->end - v->start;
		switch (v->kind) {
		case NX2_VMA_IMAGE: im += len; n++; break;
		case RESV: reserved += len; break;
		case WDATA: wdata += len; nw++; d += len; break;
		case NX2_VMA_STACK: stack += len; d += len; break;
		case NX2_VMA_SHARED: shared += len; d += len; break;
		case NX2_VMA_FILE: file += len; d += len; break;
		default:
			anon += len;
			d += len;
			for (int k = 0; k < 8; k++)   /* most frequent sizes */
				if (!topc[k] || tops[k] == len) {
					tops[k] = len;
					topc[k]++;
					break;
				}
			hist[len < (1ULL << 20) ? 0 : len < (4ULL << 20) ? 1 : len < (8ULL << 20) ? 2 : len <= (9ULL << 20) ? 3 : 4]++;
			hsum[len < (1ULL << 20) ? 0 : len < (4ULL << 20) ? 1 : len < (8ULL << 20) ? 2 : len <= (9ULL << 20) ? 3 : 4] += len;
			break;
		}
	}
	nx2_mutex_unlock(plock(p));
	if (d >= (40ULL << 20))
		NX2_LOGI(MEM, 3062, "pid %d %s data: image-window %llu MiB (%d pieces), stack %llu, shared %llu, file %llu, "
			 "anonymous %llu MiB, brk %llu MiB, reserved virtual %llu MiB", p->pid, p->exe,
			 (unsigned long long)(wdata >> 20), nw,
			 (unsigned long long)(stack >> 20), (unsigned long long)(shared >> 20), (unsigned long long)(file >> 20),
			 (unsigned long long)(anon >> 20), (unsigned long long)(brk >> 20), (unsigned long long)(reserved >> 20));
	if (d >= (40ULL << 20))
		NX2_LOGI(MEM, 3063, "pid %d anonymous areas: <1 MiB %d (%llu MiB), 1-4 MiB %d (%llu), 4-8 MiB %d (%llu), "
			 "8-9 MiB %d (%llu), larger %d (%llu MiB)", p->pid, hist[0], (unsigned long long)(hsum[0] >> 20),
			 hist[1], (unsigned long long)(hsum[1] >> 20), hist[2], (unsigned long long)(hsum[2] >> 20), hist[3],
			 (unsigned long long)(hsum[3] >> 20), hist[4], (unsigned long long)(hsum[4] >> 20));
	if (d >= (40ULL << 20)) {
		int b = 0;
		for (int k = 1; k < 8; k++)
			if (topc[k] > topc[b])
				b = k;
		NX2_LOGI(MEM, 3064, "pid %d most frequent anonymous size: %llu bytes x %d", p->pid, (unsigned long long)tops[b],
			 topc[b]);
	}
	*images = im;
	*data = d;
	*nimages = n;
}

void nx2_mm_report_shared(void)
{
	uint64_t backed = 0;
	unsigned objects = 0, references = 0;
	nx2_mutex_lock(&sh_lock);
	for (const struct shobj *o = shobjs; o; o = o->next) {
		backed += o->cap;
		objects++;
		references += o->refs;
	}
	nx2_mutex_unlock(&sh_lock);
	NX2_LOGI(MEM, 3065, "shared objects: %u objects, %u references, %llu bytes backed (each object counted once)",
		 objects, references, (unsigned long long)backed);
}
