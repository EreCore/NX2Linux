/* SPDX-License-Identifier: GPL-2.0-or-later
 * Mounting the root disk, shared by the console (host/horizon/main.c) and
 * the sandbox (rt/tests/nx2run.c) so both run the same path.
 *
 * 0.2.3 on the console (Civ VII, 21.01 console clock, 3 of 3 starts): the
 * kernel found vda (16777216 sectors), lkl_mount_dev made /dev/0000fe00
 * (254:0) and mount said "Can't open blockdev", -ENXIO. The same disk
 * (copied from the card) mounts in the sandbox, e2fsck -n finds it clean.
 * ENXIO there means the block layer did not find 254:0 or found the disk
 * not live. So: the usual way first; then the node the kernel made itself
 * (devtmpfs /dev/vda), and if that fails too everything that tells which
 * of the two it was goes to the log.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lkl.h>
#include <lkl_host.h>

#include "nx2diag.h"
#include "nx2host.h"
#include "nx2kernel.h"

static void log_file(const char *path)
{
	char buf[512];
	long fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
	if (fd < 0) {
		NX2_LOGW(BLK, 11030, "root disk: %s: open %ld", path, fd);
		return;
	}
	long n = lkl_sys_read((int)fd, buf, sizeof(buf) - 1);
	lkl_sys_close((int)fd);
	if (n < 0) {
		NX2_LOGW(BLK, 11030, "root disk: %s: read %ld", path, n);
		return;
	}
	buf[n] = 0;
	for (long i = 0; i < n; i++)
		if (buf[i] == '\n')
			buf[i] = ' ';
	NX2_LOGI(BLK, 11031, "root disk: %s: %s", path, buf);
}

/* Opens a block node and reads the ext4 superblock's magic (offset 0x438). */
static void probe_node(const char *node)
{
	long fd = lkl_sys_open(node, LKL_O_RDONLY, 0);
	if (fd < 0) {
		NX2_LOGW(BLK, 11032, "root disk: open %s: %ld", node, fd);
		return;
	}
	unsigned char sb[2048];
	long n = lkl_sys_read((int)fd, (char *)sb, sizeof(sb));
	lkl_sys_close((int)fd);
	NX2_LOGI(BLK, 11033, "root disk: read %s: %ld bytes, ext4 magic %02x%02x", node, n,
		 n >= 0x43a ? sb[0x439] : 0, n >= 0x43a ? sb[0x438] : 0);
}

static void diagnose(int disk_id, long first, long second)
{
	uint32_t dev = 0;
	long g = lkl_get_virtio_blkdev(disk_id, 0, &dev);
	NX2_LOGE(BLK, 11034, "root disk not mounted: mount %ld, devtmpfs mount %ld; sysfs device %ld -> %u:%u", first,
		 second, g, (unsigned)(dev >> 8) & 0xfff, (unsigned)((dev & 0xff) | ((dev >> 12) & 0xfff00)));
	if (lkl_mount_fs("proc") >= 0)
		log_file("/proc/partitions");
	log_file("/sysfs/block/vda/dev");
	log_file("/sysfs/block/vda/size");
	log_file("/sysfs/block/vda/stat");
	log_file("/sysfs/block/vda/ro");
	probe_node("/kdevtmpfs/vda");
}

long nx2k_mount_root(int disk_id, char *mnt, unsigned mnt_len)
{
	/* NX2_ROOT_VIA_DEVTMPFS=1: the second way only (tests it in the sandbox) */
	long r = getenv("NX2_ROOT_VIA_DEVTMPFS") ? -LKL_ENXIO
					       : lkl_mount_dev((unsigned)disk_id, 0, "ext4", 0, NULL, mnt, mnt_len);
	if (r >= 0) {
		nx2k_overlay_apply(mnt);
		return r;
	}
	NX2_LOGW(BLK, 11035, "root disk: lkl_mount_dev %ld, trying the kernel's own node /dev/vda", r);
	/* the kernel's own node for the disk, from devtmpfs */
	long s = lkl_sys_mkdir("/kdevtmpfs", 0755);
	if (s >= 0 || s == -LKL_EEXIST)
		s = lkl_sys_mount("devtmpfs", "/kdevtmpfs", "devtmpfs", 0, NULL);
	if (s >= 0 || s == -LKL_EBUSY) {
		lkl_sys_mkdir("/mnt", 0700);
		lkl_sys_mkdir("/mnt/vda", 0700);
		s = lkl_sys_mount("/kdevtmpfs/vda", "/mnt/vda", "ext4", 0, NULL);
		if (s >= 0) {
			snprintf(mnt, mnt_len, "/mnt/vda");
			NX2_LOGI(BLK, 11036, "root disk mounted from /dev/vda (devtmpfs)");
			nx2k_overlay_apply(mnt);
			return 0;
		}
	}
	diagnose(disk_id, r, s);
	return r;
}

/* What udev and systemd would add to devtmpfs' nodes: /dev/fd and the std
 * links (bash's process substitution <(...) opens /dev/fd/63, 0.4.1 had
 * none) and /dev/shm for POSIX shared memory (shm_open). Called in the guest's
 * root after /dev is mounted. */
void nx2k_dev_setup(void)
{
	lkl_sys_symlink("/proc/self/fd", "/dev/fd");
	lkl_sys_symlink("/proc/self/fd/0", "/dev/stdin");
	lkl_sys_symlink("/proc/self/fd/1", "/dev/stdout");
	lkl_sys_symlink("/proc/self/fd/2", "/dev/stderr");
	lkl_sys_mkdir("/dev/shm", 01777);
	long r = lkl_sys_mount("tmpfs", "/dev/shm", "tmpfs", LKL_MS_NOSUID | LKL_MS_NODEV, "mode=1777");
	if (r < 0 && r != -LKL_EBUSY)
		NX2_LOGW(BLK, 11037, "/dev/shm not mounted: %ld", r);
}
