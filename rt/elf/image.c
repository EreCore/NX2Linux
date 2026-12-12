/* SPDX-License-Identifier: GPL-2.0-or-later
 * ELF image loader: reads an aarch64 ELF object through the kernel (LKL),
 * lays out its PT_LOAD segments in a staging buffer, rewrites every
 * instruction that would trap to Horizon (rewrite.c) into a branch to a
 * veneer, and maps the whole object - code, data and veneers - as one image
 * (kaiHEN RO MapJitImage, via nx2h_image_map).
 *
 * Layout of a mapping:  [pre-island][PT_LOAD span][post-island]
 * Islands hold veneers. A site uses the post-island when it is within the
 * 128 MiB reach of a B instruction, else the pre-island (images larger than
 * 128 MiB, such as libxul or libLLVM).
 */
#include <elf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lkl.h>

#include "../rt.h"
#include "rewrite.h"
#include "nx2diag.h"
#include "../mm/va.h"

#define PAGE 4096ULL
#define UP(x, a) (((x) + (a) - 1) & ~((uint64_t)(a) - 1))
#define DOWN(x, a) ((x) & ~((uint64_t)(a) - 1))
#define VENEER 32
#define REACH (120ULL << 20)   /* stay well inside the 128 MiB of B */

static long rd(int fd, void *buf, uint64_t n, uint64_t off)
{
	uint64_t done = 0;
	while (done < n) {
		long r = lkl_sys_pread64(fd, (char *)buf + done, n - done, off + done);
		if (r <= 0)
			return r < 0 ? r : -NX2_EIO;
		done += (uint64_t)r;
	}
	return (long)done;
}

struct sites { struct nx2_site *v; int n, cap; };
static int add_site(void *ctx, const struct nx2_site *s)
{
	struct sites *ss = ctx;
	if (s->kind == NX2_SITE_INPLACE)
		return 0;
	if (ss->n == ss->cap) {
		int cap = ss->cap ? ss->cap * 2 : 256;
		void *nv = realloc(ss->v, (size_t)cap * sizeof(*ss->v));
		if (!nv)
			return -1;
		ss->v = nv;
		ss->cap = cap;
	}
	ss->v[ss->n++] = *s;
	return 0;
}

static int prot_of(uint32_t pf)
{
	return (pf & PF_R ? NX2H_PROT_R : 0) | (pf & PF_W ? NX2H_PROT_W : 0) | (pf & PF_X ? NX2H_PROT_X : 0);
}

/* trap veneers enter the runtime like a syscall with this number in x8;
 * nx2_dispatch turns it into SIGTRAP/SIGILL for the guest process */
#define NX2_SYS_TRAP 0x4e5801

static void write_veneer(uint8_t *v, uint64_t v_addr_off, uint64_t site_off, const struct nx2_site *s)
{
	uint32_t *w = (uint32_t *)v;
	int ok;
	switch (s->kind) {
	case NX2_SITE_SVC:
		w[0] = NX2_INSN_STP_X16_X30_PRE;
		w[1] = nx2_enc_ldr_lit(16, v_addr_off + 4, v_addr_off + 24, &ok);
		w[2] = NX2_INSN_BLR_X16;
		w[3] = NX2_INSN_LDP_X16_X30_POST;
		w[4] = nx2_enc_b(v_addr_off + 16, site_off + 4, &ok);
		w[5] = NX2_INSN_NOP;
		*(uint64_t *)(v + 24) = (uint64_t)nx2_tramp;
		break;
	case NX2_SITE_MRS_EMU:
		/* ldr xRt, V+8 ; b S+4 ; .quad value   (xzr destination: just b) */
		if (s->rt == 31) {
			w[0] = nx2_enc_b(v_addr_off, site_off + 4, &ok);
		} else {
			w[0] = nx2_enc_ldr_lit(s->rt, v_addr_off, v_addr_off + 8, &ok);
			w[1] = nx2_enc_b(v_addr_off + 4, site_off + 4, &ok);
			*(uint64_t *)(v + 8) = s->value;
		}
		break;
	case NX2_SITE_TRAP:
	default:
		/* like a syscall NX2_SYS_TRAP: x8 is saved by... the runtime needs
		 * the original x8 back, so the trap number goes in the veneer's
		 * literal slot and the dispatcher recognises the veneer by it. */
		w[0] = NX2_INSN_STP_X16_X30_PRE;
		w[1] = nx2_enc_ldr_lit(16, v_addr_off + 4, v_addr_off + 24, &ok);
		w[2] = NX2_INSN_BLR_X16;
		w[3] = NX2_INSN_LDP_X16_X30_POST;
		w[4] = nx2_enc_b(v_addr_off + 16, site_off, &ok);   /* back to the trapping insn */
		w[5] = s->insn;   /* the original, for diagnostics (never executed) */
		*(uint64_t *)(v + 24) = (uint64_t)nx2_tramp;
		break;
	}
}

int nx2_image_load_fd(int fd, const char *path, uint64_t fixed, struct nx2_image **out)
{
	Elf64_Ehdr eh;
	Elf64_Phdr *ph = NULL;
	Elf64_Shdr *sh = NULL;
	struct sites ss = { 0 };
	struct nx2_image *img = calloc(1, sizeof(*img));
	int rc = -NX2_ENOEXEC;
	if (!img)
		return -NX2_ENOMEM;
	snprintf(img->path, sizeof(img->path), "%s", path);

	if (rd(fd, &eh, sizeof(eh), 0) != sizeof(eh) || memcmp(eh.e_ident, ELFMAG, SELFMAG) ||
	    eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_machine != EM_AARCH64 ||
	    (eh.e_type != ET_DYN && eh.e_type != ET_EXEC) || eh.e_phentsize != sizeof(Elf64_Phdr) ||
	    eh.e_phnum == 0 || eh.e_phnum > 64)
		goto fail;
	img->type = eh.e_type;
	ph = malloc(eh.e_phnum * sizeof(*ph));
	if (!ph || rd(fd, ph, eh.e_phnum * sizeof(*ph), eh.e_phoff) < 0)
		goto fail;

	uint64_t lo = ~0ULL, hi = 0, align = PAGE;
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_LOAD) {
			if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
			if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
			if (ph[i].p_align > align) align = ph[i].p_align;
			if ((ph[i].p_flags & PF_W) && (ph[i].p_flags & PF_X)) {
				NX2_LOGE(ELF, 6010, "%s: writable and executable segment, Horizon cannot map it", path);
				rc = -NX2_ENOEXEC;
				goto fail;
			}
		} else if (ph[i].p_type == PT_INTERP && ph[i].p_filesz < sizeof(img->interp)) {
			if (rd(fd, img->interp, ph[i].p_filesz, ph[i].p_offset) < 0)
				goto fail;
			img->interp[ph[i].p_filesz] = 0;
		}
	}
	if (hi <= lo)
		goto fail;
	if (eh.e_type == ET_EXEC) {
		NX2_LOGE(ELF, 6011, "%s: not position independent (ET_EXEC at %#llx): not supported", path,
			 (unsigned long long)lo);
		goto fail;
	}
	if (align > (2ULL << 20))
		align = 2ULL << 20;
	uint64_t lo_p = DOWN(lo, PAGE), span = UP(hi, PAGE) - lo_p;

	/* read segments into a temporary span buffer to find the sites */
	uint8_t *tmp = calloc(1, span);
	if (!tmp) {
		rc = -NX2_ENOMEM;
		goto fail;
	}
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD || !ph[i].p_filesz)
			continue;
		if (rd(fd, tmp + (ph[i].p_vaddr - lo_p), ph[i].p_filesz, ph[i].p_offset) < 0) {
			free(tmp);
			rc = -NX2_EIO;
			goto fail;
		}
	}
	/* code = SHF_EXECINSTR sections (executable segments also hold data) */
	struct nx2_rewrite_stats st = { 0 };
	int have_sections = 0;
	if (eh.e_shoff && eh.e_shentsize == sizeof(Elf64_Shdr) && eh.e_shnum && eh.e_shnum < 4096) {
		sh = malloc(eh.e_shnum * sizeof(*sh));
		if (sh && rd(fd, sh, eh.e_shnum * sizeof(*sh), eh.e_shoff) >= 0) {
			for (int i = 0; i < eh.e_shnum; i++) {
				if (sh[i].sh_type != SHT_PROGBITS || !(sh[i].sh_flags & SHF_EXECINSTR) ||
				    !(sh[i].sh_flags & SHF_ALLOC) || sh[i].sh_addr < lo_p ||
				    sh[i].sh_addr + sh[i].sh_size > lo_p + span)
					continue;
				if (nx2_scan(tmp + (sh[i].sh_addr - lo_p), sh[i].sh_size & ~3ULL, sh[i].sh_addr - lo_p,
					     add_site, &ss, &st) < 0) {
					free(tmp);
					rc = -NX2_ENOMEM;
					goto fail;
				}
				have_sections = 1;
			}
		}
	}
	if (!have_sections) {
		NX2_LOGW(ELF, 6012, "%s: no section headers, scanning whole executable segments", path);
		for (int i = 0; i < eh.e_phnum; i++)
			if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X))
				nx2_scan(tmp + (ph[i].p_vaddr - lo_p), ph[i].p_filesz & ~3ULL, ph[i].p_vaddr - lo_p,
					 add_site, &ss, &st);
	}

	/* islands */
	int npre = 0, npost = 0;
	for (int i = 0; i < ss.n; i++) {
		if (span - ss.v[i].offset < REACH)
			npost++;
		else if (ss.v[i].offset < REACH)
			npre++;
		else {
			NX2_LOGE(ELF, 6013, "%s: site at +%#llx out of reach of both veneer islands", path,
				 (unsigned long long)ss.v[i].offset);
			free(tmp);
			goto fail;
		}
	}
	uint64_t pre = UP((uint64_t)npre * VENEER, align), post = UP((uint64_t)npost * VENEER, PAGE);
	uint64_t total = pre + span + post;

	/* staging = the image's pages */
	img->stage = nx2h_stage_alloc(total);
	if (!img->stage) {
		free(tmp);
		rc = -NX2_ENOMEM;
		NX2_LOGE(MEM, 3010, "%s: no memory for a %llu KiB image", path, (unsigned long long)(total >> 10));
		goto fail;
	}
	uint8_t *S = img->stage;
	memset(S, 0, pre);
	memcpy(S + pre, tmp, span);
	memset(S + pre + span, 0, post);
	free(tmp);
	/* bss tails beyond file contents are zero already (calloc) */

	int ipre = 0, ipost = 0;
	for (int i = 0; i < ss.n; i++) {
		uint64_t site = pre + ss.v[i].offset, v;
		if (span - ss.v[i].offset < REACH)
			v = pre + span + (uint64_t)ipost++ * VENEER;
		else
			v = (uint64_t)ipre++ * VENEER;
		write_veneer(S + v, v, site, &ss.v[i]);
		int ok;
		uint32_t b = nx2_enc_b(site, v, &ok);
		memcpy(S + site, &b, 4);
	}
	img->nsites = ss.n;

	/* ranges: islands RX, segments by their flags, the rest R */
	int nr = 0;
	if (pre)
		img->ranges[nr++] = (struct nx2h_range){ 0, pre, NX2H_PROT_R | NX2H_PROT_X };
	for (int i = 0; i < eh.e_phnum && nr < NX2_MAX_RANGES - 1; i++) {
		if (ph[i].p_type != PT_LOAD)
			continue;
		uint64_t a = DOWN(ph[i].p_vaddr, PAGE) - lo_p, e = UP(ph[i].p_vaddr + ph[i].p_memsz, PAGE) - lo_p;
		if (nr && img->ranges[nr - 1].offset + img->ranges[nr - 1].size > pre + a) {
			/* shares a page with the previous segment */
			struct nx2h_range *pr = &img->ranges[nr - 1];
			if (pr->prot != prot_of(ph[i].p_flags)) {
				NX2_LOGE(ELF, 6014, "%s: segments with different rights share a page", path);
				goto fail;
			}
			pr->size = pre + e - pr->offset;
			continue;
		}
		img->ranges[nr++] = (struct nx2h_range){ pre + a, e - a, prot_of(ph[i].p_flags) };
	}
	if (post)
		img->ranges[nr++] = (struct nx2h_range){ pre + span, post, NX2H_PROT_R | NX2H_PROT_X };
	img->nranges = nr;

	uint64_t dst;
	if (fixed) {
		/* inside a reservation of the caller (ld.so's MAP_FIXED pattern):
		 * the islands go into the reservation's hidden slack */
		dst = fixed - pre;
	} else {
		dst = nx2_va_alloc(NX2_VA_IMAGE, total, align, pre);
		if (!dst) {
			rc = -NX2_ENOMEM;
			goto fail_stage;
		}
		img->owns_va = 1;
	}
	NX2_OP(CODE, 4100, "MapJitImage %s at %#llx, %llu KiB, %d sites", path, (unsigned long long)dst,
	       (unsigned long long)(total >> 10), ss.n);
	if ((rc = nx2h_image_map(dst, S, total, img->ranges, nr))) {
		NX2_LOGE(CODE, 4101, "%s: image not mapped: %s", path, nx2h_strerror(rc));
		rc = rc == NX2H_ERESOURCE || rc == NX2H_EMAPS || rc == NX2H_ENOMEM ? -NX2_ENOMEM : -NX2_EINVAL;
		if (img->owns_va)
			nx2_va_free(NX2_VA_IMAGE, dst, total);
		goto fail_stage;
	}
	img->map_base = dst;
	img->pre = pre;
	img->map_len = total;
	img->bias = dst + pre - lo_p;
	img->lo = img->bias + lo;
	img->hi = img->bias + hi;
	img->entry = img->bias + eh.e_entry;
	img->phnum = eh.e_phnum;
	img->phdr = 0;
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_PHDR)
			img->phdr = img->bias + ph[i].p_vaddr;
		if (ph[i].p_type == PT_GNU_RELRO) {
			img->relro_lo = img->bias + DOWN(ph[i].p_vaddr, PAGE);
			img->relro_hi = img->bias + DOWN(ph[i].p_vaddr + ph[i].p_memsz, PAGE);
		}
	}
	if (!img->phdr) {   /* phdrs inside the first segment */
		for (int i = 0; i < eh.e_phnum; i++)
			if (ph[i].p_type == PT_LOAD && ph[i].p_offset <= eh.e_phoff &&
			    eh.e_phoff < ph[i].p_offset + ph[i].p_filesz)
				img->phdr = img->bias + ph[i].p_vaddr + (eh.e_phoff - ph[i].p_offset);
	}
	img->refs = 1;
	NX2_LOGI(ELF, 6001, "loaded %s base=%#llx span=%lluK sites: svc=%u trap=%u mrs=%u inplace=%u",
		 path, (unsigned long long)img->lo, (unsigned long long)((img->hi - img->lo) >> 10), st.svc,
		 st.brk + st.hvc_smc + st.msr_trap + st.sysreg_unknown, st.mrs_emu, st.inplace);
	free(ph);
	free(sh);
	free(ss.v);
	*out = img;
	return 0;

fail_stage:
	nx2h_stage_free(img->stage, total);
fail:
	if (rc == -NX2_ENOEXEC)
		NX2_LOGW(ELF, 6002, "%s: not a loadable aarch64 ELF object", path);
	free(ph);
	free(sh);
	free(ss.v);
	free(img);
	return rc;
}

void nx2_image_free(struct nx2_image *img)
{
	if (!img || --img->refs > 0)
		return;
	nx2h_image_unmap(img->map_base, img->stage, img->map_len);
	nx2h_stage_free(img->stage, img->map_len);
	if (img->owns_va)
		nx2_va_free(NX2_VA_IMAGE, img->map_base, img->map_len);
	free(img);
}

/* RELRO: ld.so makes [relro_lo, relro_hi) read-only after relocating. RO
 * sets rights only when mapping, so the image is mapped again with the new
 * rights. This is done once, while the object's constructors have not run
 * yet (ld.so protects RELRO before calling them), so no thread executes the
 * object's code during the short window. Any other change of rights inside
 * an image is refused. */
int nx2_image_protect(struct nx2_image *img, uint64_t addr, uint64_t len, int prot)
{
	uint64_t off_lo = addr - img->map_base, off_hi = off_lo + len;
	if (img->relro_lo && addr == img->relro_lo && addr + len == img->relro_hi && prot == NX2H_PROT_R) {
		if (img->relro_done)
			return 0;
		struct nx2h_range nr[NX2_MAX_RANGES + 2];
		int n = 0;
		for (int i = 0; i < img->nranges && n < NX2_MAX_RANGES + 1; i++) {
			struct nx2h_range r = img->ranges[i];
			uint64_t rs = r.offset, re = r.offset + r.size;
			if (re <= off_lo || rs >= off_hi) {
				nr[n++] = r;
				continue;
			}
			if (rs < off_lo)
				nr[n++] = (struct nx2h_range){ rs, off_lo - rs, r.prot };
			nr[n++] = (struct nx2h_range){ rs > off_lo ? rs : off_lo,
						       (re < off_hi ? re : off_hi) - (rs > off_lo ? rs : off_lo),
						       NX2H_PROT_R };
			if (re > off_hi)
				nr[n++] = (struct nx2h_range){ off_hi, re - off_hi, r.prot };
		}
		NX2_OP(CODE, 4102, "remap %s for RELRO", img->path);
		int rc = nx2h_image_unmap(img->map_base, img->stage, img->map_len);
		if (!rc)
			rc = nx2h_image_map(img->map_base, img->stage, img->map_len, nr, n);
		if (rc) {
			NX2_LOGF(CODE, 4103, "%s: RELRO remap failed: %s", img->path, nx2h_strerror(rc));
			return -NX2_ENOMEM;
		}
		memcpy(img->ranges, nr, (size_t)n * sizeof(nr[0]));
		img->nranges = n;
		img->relro_done = 1;
		return 0;
	}
	/* Same rights as mapped: nothing to do. PROT_NONE on gaps between
	 * segments: those pages stay readable (RO maps uncovered pages R);
	 * reported, no effect on a correct program. */
	for (int i = 0; i < img->nranges; i++) {
		struct nx2h_range r = img->ranges[i];
		if (off_lo >= r.offset && off_hi <= r.offset + r.size && r.prot == prot)
			return 0;
	}
	if (prot == NX2H_PROT_NONE) {
		NX2_LOGD(CODE, 4104, "%s: PROT_NONE inside image kept readable (+%#llx, %llu)", img->path,
			 (unsigned long long)off_lo, (unsigned long long)len);
		return 0;
	}
	NX2_LOGW(CODE, 4105, "%s: rights change inside image refused (+%#llx len %llu prot %d)", img->path,
		 (unsigned long long)off_lo, (unsigned long long)len, prot);
	return -NX2_EACCES;
}

/* execve's check: 1 = aarch64 ELF object, 2 = script (#!), else -ENOEXEC */
int nx2_image_check_fd(int fd)
{
	unsigned char h[20];
	long n = lkl_sys_pread64(fd, (char *)h, sizeof(h), 0);
	if (n >= 2 && h[0] == '#' && h[1] == '!')
		return 2;
	if (n == (long)sizeof(h) && !memcmp(h, ELFMAG, SELFMAG) && h[4] == ELFCLASS64 && h[18] == EM_AARCH64)
		return 1;
	return -NX2_ENOEXEC;
}
