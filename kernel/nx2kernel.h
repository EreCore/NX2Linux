/* SPDX-License-Identifier: GPL-2.0-or-later
 * The Linux kernel of NX2Linux: LKL (upstream lkl/linux) started on nx2host. */
#ifndef NX2KERNEL_H
#define NX2KERNEL_H
#include <stdint.h>

int nx2k_start(uint64_t mem_bytes, const char *extra_cmdline);
void nx2k_stop(void);
/* the guest's network (kernel/net): virtio-net + NAT of host sockets, added
 * after boot; 0 or an NX2H_ error. Stopped by nx2k_stop. */
int nx2k_net_start(void);
void nx2k_net_stop(void);
int nx2k_net_up(void);
void nx2k_net_guest_config(void);   /* /etc/resolv.conf (after chroot) */
/* SNTP from the host side: sets the guest's wall clock; 0 on success */
int nx2k_time_sync(const char *server, int64_t *offset_ns);
/* Wall clock the kernel uses: host clock plus the offset found by time
 * synchronisation (the console's clock can be months off). */
int64_t nx2k_wall_ns(void);
void nx2k_set_wall_offset(int64_t ns);
/* The guest's CLOCK_MONOTONIC: the kernel's monotonic clock (counts from the
 * kernel's boot), computed from the host counter without a system call. */
uint64_t nx2k_mono_ns(void);
void nx2k_stats(uint32_t *kernel_threads, uint32_t *peak);
/* Mounts the root disk (disk_id from nx2_blk_add) as ext4; mnt receives the
 * mount point. Falls back to devtmpfs' /dev/vda and logs a diagnosis. */
long nx2k_mount_root(int disk_id, char *mnt, unsigned mnt_len);
/* NX2Linux's own guest files (kernel/overlay.c): written below root (the
 * mount point) when the disk's stamp differs; called by nx2k_mount_root */
long nx2k_overlay_apply(const char *root);
/* /dev/fd, /dev/std{in,out,err}, /dev/shm (in the guest's root, after /dev) */
void nx2k_dev_setup(void);

/* the buffer the guest's KMS device (nx2drm) shows: set by the kernel on
 * each plane update; vaddr NULL while no buffer is shown. seq counts updates. */
/* vaddr is the first visible pixel, shown at x,y with width x height pixels
 * (the primary plane may be smaller than the screen: black around it) */
struct nx2k_scanout { const void *vaddr; unsigned pitch, width, height, fourcc; int x, y; unsigned long seq;
	/* the cursor plane (ARGB8888), drawn by the host over the picture; NULL: none */
	const void *cur; unsigned cur_pitch, cur_w, cur_h; int cur_x, cur_y; };
/* Buffer addresses are valid only until nx2k_scanout_release(). */
void nx2k_scanout_acquire(struct nx2k_scanout *out);
void nx2k_scanout_release(void);
#endif
