/* SPDX-License-Identifier: GPL-2.0-or-later
 * Segmented block device for LKL: one disk = files <name>.000, <name>.001, ...
 * of SEG bytes each (FAT32 holds at most 4 GiB - 1 per file; 1 GiB keeps
 * copies and backups manageable). LKL sees a virtio-blk disk (upstream
 * tools/lkl/lib/virtio_blk.c); the requests land here.
 *
 * Integrity: ext4 (with its journal) orders its writes with flush requests;
 * a flush fsyncs every segment written since the last flush, so what ext4
 * considers durable is on the card. Writes are pwrite-style (lseek+write,
 * per-segment lock) because Horizon's newlib has no preadv/pwritev.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <lkl.h>
#include <lkl_host.h>

#include "nx2diag.h"
#include "nx2host.h"
#include "../rt/sync/sync.h"
#include "nx2blk.h"

#define MAXSEG 256

struct seg { int fd; int dirty; struct nx2_mutex lock; };
struct nx2_blk {
	char base[256];
	uint64_t seg_size, capacity;
	int nseg, readonly;
	struct seg seg[MAXSEG];
	uint64_t reads, writes, flushes, rbytes, wbytes, errors;
};

static int seg_path(const struct nx2_blk *b, int i, char *out, size_t n)
{
	return snprintf(out, n, "%s.%03d", b->base, i);
}

struct nx2_blk *nx2_blk_open(const char *base, int readonly)
{
	struct nx2_blk *b = calloc(1, sizeof(*b));
	if (!b)
		return NULL;
	snprintf(b->base, sizeof(b->base), "%s", base);
	b->readonly = readonly;
	for (int i = 0; i < MAXSEG; i++) {
		char p[300];
		seg_path(b, i, p, sizeof(p));
		struct stat sb;
		if (stat(p, &sb) != 0)
			break;
		if (i == 0)
			b->seg_size = (uint64_t)sb.st_size;
		else if ((uint64_t)sb.st_size != b->seg_size && i != b->nseg) {
			NX2_LOGE(BLK, 11001, "segment %s has %lld bytes, expected %llu", p, (long long)sb.st_size,
				 (unsigned long long)b->seg_size);
		}
		b->seg[i].fd = open(p, readonly ? O_RDONLY : O_RDWR);
		if (b->seg[i].fd < 0) {
			NX2_LOGE(BLK, 11002, "segment %s: open failed (%d)", p, errno);
			break;
		}
		nx2_mutex_init(&b->seg[i].lock, 0);
		b->capacity += (uint64_t)sb.st_size;
		b->nseg = i + 1;
	}
	if (!b->nseg || !b->seg_size || b->seg_size % 4096) {
		NX2_LOGE(BLK, 11003, "disk %s: no usable segments", base);
		for (int i = 0; i < b->nseg; i++)
			close(b->seg[i].fd);
		free(b);
		return NULL;
	}
	NX2_LOGI(BLK, 11000, "disk %s: %d segments of %llu MiB, %llu MiB in all%s", base, b->nseg,
		 (unsigned long long)(b->seg_size >> 20), (unsigned long long)(b->capacity >> 20),
		 readonly ? ", read-only" : "");
	return b;
}

static int get_capacity(struct lkl_disk disk, unsigned long long *res)
{
	*res = ((struct nx2_blk *)disk.handle)->capacity;
	return 0;
}

static int io(struct nx2_blk *b, int wr, uint64_t off, char *buf, uint64_t len)
{
	while (len) {
		int i = (int)(off / b->seg_size);
		uint64_t so = off % b->seg_size, n = b->seg_size - so;
		if (n > len)
			n = len;
		if (i >= b->nseg)
			return -1;
		struct seg *s = &b->seg[i];
		nx2_mutex_lock(&s->lock);
		/* lseek + read/write under the segment's lock (newlib has no pread) */
		int ok = lseek(s->fd, (off_t)so, SEEK_SET) == (off_t)so;
		uint64_t done = 0;
		while (ok && done < n) {
			ssize_t r = wr ? (ssize_t)write(s->fd, buf + done, n - done)
					  : (ssize_t)read(s->fd, buf + done, n - done);
			if (r <= 0) {
				if (r < 0 && errno == EINTR)
					continue;
				ok = 0;
				break;
			}
			done += (uint64_t)r;
		}
		if (wr && ok)
			s->dirty = 1;
		nx2_mutex_unlock(&s->lock);
		if (!ok) {
			b->errors++;
			NX2_LOGE(BLK, 11010, "%s segment %d at %llu: %s failed (errno %d)", b->base, i,
				 (unsigned long long)so, wr ? "write" : "read", errno);
			return -1;
		}
		off += n;
		buf += n;
		len -= n;
	}
	return 0;
}

static int request(struct lkl_disk disk, struct lkl_blk_req *req)
{
	struct nx2_blk *b = disk.handle;
	uint64_t off = req->sector * 512ULL;
	switch (req->type) {
	case LKL_DEV_BLK_TYPE_READ:
	case LKL_DEV_BLK_TYPE_WRITE: {
		int w = req->type == LKL_DEV_BLK_TYPE_WRITE;
		if (w && b->readonly)
			return LKL_DEV_BLK_STATUS_IOERR;
		for (int i = 0; i < req->count; i++) {
			if (io(b, w, off, req->buf[i].iov_base, req->buf[i].iov_len))
				return LKL_DEV_BLK_STATUS_IOERR;
			off += req->buf[i].iov_len;
			if (w) b->wbytes += req->buf[i].iov_len; else b->rbytes += req->buf[i].iov_len;
		}
		if (w) b->writes++; else b->reads++;
		return LKL_DEV_BLK_STATUS_OK;
	}
	case LKL_DEV_BLK_TYPE_FLUSH:
	case LKL_DEV_BLK_TYPE_FLUSH_OUT:
		b->flushes++;
		for (int i = 0; i < b->nseg; i++) {
			struct seg *s = &b->seg[i];
			if (!s->dirty)
				continue;
			nx2_mutex_lock(&s->lock);
			s->dirty = 0;
			int rc = fsync(s->fd);
			nx2_mutex_unlock(&s->lock);
			if (rc) {
				b->errors++;
				NX2_LOGE(BLK, 11011, "%s segment %d: fsync failed (errno %d)", b->base, i, errno);
				return LKL_DEV_BLK_STATUS_IOERR;
			}
		}
		return LKL_DEV_BLK_STATUS_OK;
	default:
		return LKL_DEV_BLK_STATUS_UNSUP;
	}
}

struct lkl_dev_blk_ops lkl_dev_blk_ops = {
	.get_capacity = get_capacity,
	.request = request,
};

int nx2_blk_add(struct nx2_blk *b)
{
	struct lkl_disk d = { .handle = b, .ops = &lkl_dev_blk_ops };
	int id = lkl_disk_add(&d);
	if (id < 0)
		NX2_LOGE(BLK, 11004, "lkl_disk_add failed: %d", id);
	return id;
}

void nx2_blk_report(struct nx2_blk *b)
{
	NX2_LOGI(BLK, 11020, "%s: reads=%llu (%llu MiB) writes=%llu (%llu MiB) flushes=%llu errors=%llu", b->base,
		 (unsigned long long)b->reads, (unsigned long long)(b->rbytes >> 20), (unsigned long long)b->writes,
		 (unsigned long long)(b->wbytes >> 20), (unsigned long long)b->flushes, (unsigned long long)b->errors);
}

void nx2_blk_close(struct nx2_blk *b)
{
	for (int i = 0; i < b->nseg; i++) {
		if (b->seg[i].dirty)
			fsync(b->seg[i].fd);
		close(b->seg[i].fd);
	}
	free(b);
}
