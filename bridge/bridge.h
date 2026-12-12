/* SPDX-License-Identifier: GPL-2.0-or-later
 * NX2Linux Development Bridge - only in development builds (NX2_DEV_BUILD;
 * the release build does not compile bridge/ at all, tools/check-release.sh).
 *
 * Security:
 *  - off until it is switched on at the console; stops after a time limit
 *    and when NX2Linux ends
 *  - TLS 1.2 ECDHE-PSK-CHACHA20-POLY1305 (mbedTLS), forward secrecy
 *  - pairing: the console shows a one-time 128-bit code; inside a TLS
 *    session keyed with it the laptop receives a 256-bit key, which is kept
 *    on both sides; no built-in credentials anywhere
 *  - only NX2Linux's own directories (app/, diag/); guest commands run inside
 *    Linux, never on Horizon; every command is logged (without contents)
 *  - the pairing can be revoked at the console (the key is deleted)
 */
#ifndef NX2_BRIDGE_H
#define NX2_BRIDGE_H
#include <stddef.h>

#define NX2_BRIDGE_PORT 47360
#define NX2_BRIDGE_BEACON_PORT 47361

struct nx2_bridge_ops {
	/* Runs cmd in the guest (bash -c), its output into out (truncated);
	 * returns the exit status or a negative error. NULL: not available. */
	int (*guest_exec)(const char *cmd, char *out, size_t out_size);
	const char *(*status_text)(void);   /* resources etc., key=value lines */
};

/* app_dir: "sdmc:/switch/NX2Linux"; diag_dir: "sdmc:/NX2Diagnostics/NX2Linux" */
int nx2_bridge_start(const struct nx2_bridge_ops *ops, const char *app_dir, const char *diag_dir,
		     int session_minutes);
void nx2_bridge_stop(void);
/* The pairing code while unpaired (26 characters, base32), else NULL. */
const char *nx2_bridge_pairing_code(void);
int nx2_bridge_paired(void);
int nx2_bridge_revoke(void);
/* One line for the screen: "off", "waiting on 192.168.1.5:47360", ... */
const char *nx2_bridge_state(void);
/* Apply an update staged by the bridge for the program itself (call at start). */
int nx2_bridge_apply_staged_update(const char *app_dir, const char *nro_name);
#endif
