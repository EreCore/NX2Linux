/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2BLK_H
#define NX2BLK_H
struct nx2_blk;
/* base: path without the ".NNN" suffix of the segment files */
struct nx2_blk *nx2_blk_open(const char *base, int readonly);
int nx2_blk_add(struct nx2_blk *b);           /* LKL disk id, call before nx2k_start */
void nx2_blk_report(struct nx2_blk *b);
void nx2_blk_close(struct nx2_blk *b);
#endif
