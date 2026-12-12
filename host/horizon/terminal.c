/* SPDX-License-Identifier: GPL-2.0-or-later
 * The interactive terminal on the console: a login bash of the Arch Linux
 * ARM system on a pty of the kernel (term/session.c), shown by the terminal
 * emulator (term/vt.c) in a 1280x720 framebuffer. Input: USB keyboard
 * (German or US layout), controller, on-screen keyboard (controller and
 * touch). Plus opens the menu: Development Bridge, layout, close NX2Linux.
 */
#include <stdio.h>
#include <string.h>
#include <switch.h>
#include <lkl.h>

#include "terminal.h"
#include "gfxmode.h"
#include "font.h"
#include "keys.h"
#include "nx2diag.h"
#include "nx2host.h"
#include "osk.h"
#include "render.h"
#include "rt.h"
#include "session.h"
#include "vt.h"

#define SW 1280
#define SH 720
#define COLS 106
#define ROWS 32
#define X0 ((SW - COLS * 12) / 2)
#define Y0 ((SH - ROWS * 22) / 2)
#define REPEAT_DELAY_NS 380000000ULL
#define REPEAT_NS 45000000ULL

static struct nx2vt vt;
static struct nx2_session ses;
static struct nx2_osk osk;
static Framebuffer fb;
static int layout = NX2_LAYOUT_US;
static int osk_on, menu_on, menu_sel, help_on = 1;
static char menu_msg[200];

static void reply(void *ctx, const char *d, size_t n)
{
	(void)ctx;
	nx2_session_write(&ses, d, n);
}

static void tsend(const char *b, size_t n)
{
	if (n && !ses.ended) {
		if (vt.view)
			nx2vt_scroll_view(&vt, -vt.view);   /* typing returns to the live screen */
		nx2_session_write(&ses, b, n);
	}
}

static void note(const char *s) { nx2vt_write(&vt, s, strlen(s)); }

/* ---- drawing ---- */
enum { M_BACK, M_NET, M_BRIDGE_ON, M_BRIDGE_REVOKE, M_LAYOUT, M_HELP, M_EXIT, M_GFX };
static const struct { const char *label; int act; const char *cmd; } menu[] = {
	{ "Back to Terminal", M_BACK, NULL },
	/* the whole desktop: KWin on the KMS device nx2drm + Plasma's session
	 * (rootfs-build/overlay/usr/lib/nx2linux/nx2-plasma.sh, gfxmode.c) */
	{ "Start KDE Plasma", M_GFX, "/usr/lib/nx2linux/nx2-plasma.sh" },
	/* graphical programs (Qt linuxfb on /dev/fb0, gfxmode.c) */
	{ "Graphical: KDE Konsole", M_GFX, "konsole --nofork -qwindowgeometry 1280x720+0+0" },
	{ "Graphical: Kate (text editor)", M_GFX, "kate --new -qwindowgeometry 1280x720+0+0" },
	{ "Graphical: Dolphin (file manager)", M_GFX, "dolphin --new-window -qwindowgeometry 1280x720+0+0 /root" },
	{ "Graphical: KDE System Settings", M_GFX, "systemsettings -qwindowgeometry 1280x720+0+0" },
	{ "Enable Networking", M_NET, NULL },
#ifdef NX2_DEV_BUILD   /* release builds carry nothing of the Development Bridge */
	{ "Start Development Bridge (60 min)", M_BRIDGE_ON, NULL },
	{ "Revoke Bridge Pairing", M_BRIDGE_REVOKE, NULL },
#endif
	{ "Keyboard layout", M_LAYOUT, NULL },
	{ "Show or Hide Controls", M_HELP, NULL },
	{ "Quit NX2Linux", M_EXIT, NULL },
};
#define MENU_N ((int)(sizeof(menu) / sizeof(menu[0])))

static void draw(int cursor_on, const struct nx2_term_host *host)
{
	u32 stride;
	u32 *px = framebufferBegin(&fb, &stride);
	struct nx2_canvas c = { px, (int)(stride / 4), SW, SH };
	nx2_fill_rect(&c, 0, 0, SW, SH, NX2_BG);
	int shift = 0;
	if (osk_on) {
		/* keep the cursor line above the keyboard */
		int bottom = Y0 + (vt.c.y + 1) * 22;
		if (bottom > osk.y - 4)
			shift = bottom - (osk.y - 4);
	}
	nx2_render_vt(&c, &nx2_font_12x22, &vt, X0, Y0 - shift, cursor_on && !menu_on);
	if (osk_on)
		nx2_osk_draw(&osk, &c, &nx2_font_12x22);
	if (menu_on) {
		int w = 880, h = 64 + MENU_N * 40 + 120, x = (SW - w) / 2, y = (SH - h) / 2;
		nx2_shade_rect(&c, 0, 0, SW, SH, 0x000000, 140);
		nx2_fill_rect(&c, x, y, w, h, 0x1b1f26);
		nx2_fill_rect(&c, x, y, w, 2, 0x3d7ad6);
		nx2_draw_text(&c, &nx2_font_12x22, x + 24, y + 18, "NX2Linux " NX2_VERSION " · Menu", 0xffffff, -1);
		for (int i = 0; i < MENU_N; i++) {
			int iy = y + 60 + i * 40;
			if (i == menu_sel)
				nx2_fill_rect(&c, x + 12, iy - 6, w - 24, 34, 0x3d7ad6);
			char line[120];
			if (menu[i].act == M_LAYOUT)
				snprintf(line, sizeof(line), "%s: %s", menu[i].label, layout == NX2_LAYOUT_DE ? "German" : "US");
			else
				snprintf(line, sizeof(line), "%s", menu[i].label);
			nx2_draw_text(&c, &nx2_font_12x22, x + 28, iy, line, 0xe8eaed, -1);
		}
		int iy = y + 60 + MENU_N * 40 + 12;
#ifdef NX2_DEV_BUILD
		const char *bs = host && host->bridge_state ? host->bridge_state() : "";
		char l2[160];
		snprintf(l2, sizeof(l2), "Bridge: %s", bs && *bs ? bs : "off");
		nx2_draw_text(&c, &nx2_font_12x22, x + 28, iy, l2, 0x9aa3ad, -1);
#else
		(void)host;
#endif
		if (menu_msg[0])
			nx2_draw_text(&c, &nx2_font_12x22, x + 28, iy + 30, menu_msg, 0xffdd55, -1);
		nx2_draw_text(&c, &nx2_font_12x22, x + 28, iy + 62, "A: select   B: back", 0x9aa3ad, -1);
	}
	framebufferEnd(&fb);
}

/* ---- input ---- */
struct rep { u64 next; int active; };

static int repeat(struct rep *r, int held, int down, u64 now)
{
	if (down) {
		r->active = 1;
		r->next = now + REPEAT_DELAY_NS;
		return 1;
	}
	if (!held) {
		r->active = 0;
		return 0;
	}
	if (r->active && now >= r->next) {
		r->next = now + REPEAT_NS;
		return 1;
	}
	return 0;
}

static int kb_mods(const HidKeyboardState *ks)
{
	u64 m = ks->modifiers;
	int r = 0;
	if (m & HidKeyboardModifier_Shift) r |= NX2KM_SHIFT;
	if (m & HidKeyboardModifier_Control) r |= NX2KM_CTRL;
	if (m & HidKeyboardModifier_LeftAlt) r |= NX2KM_ALT;
	if (m & HidKeyboardModifier_RightAlt) r |= layout == NX2_LAYOUT_DE ? NX2KM_ALTGR : NX2KM_ALT;
	if (m & HidKeyboardModifier_CapsLock) r |= NX2KM_CAPS;
	return r;
}

/* USB keyboard: newly pressed keys, and repeat of the last one held */
static u64 kb_prev[4];
static int kb_last;
static u64 kb_next;

static void keyboard(u64 now)
{
	HidKeyboardState ks;
	if (hidGetKeyboardStates(&ks, 1) < 1)
		return;
	int mods = kb_mods(&ks);
	char out[16];
	for (int u = 4; u < 224; u++) {
		int on = hidKeyboardStateGetKey(&ks, (HidKeyboardKey)u);
		int was = (kb_prev[u / 64] >> (u % 64)) & 1;
		if (on && !was) {
			/* Shift+PageUp/Down: scroll back, as in most terminals */
			if ((mods & NX2KM_SHIFT) && (u == NX2K_PAGEUP || u == NX2K_PAGEDOWN)) {
				nx2vt_scroll_view(&vt, u == NX2K_PAGEUP ? ROWS / 2 : -ROWS / 2);
			} else {
				tsend(out, nx2_key_bytes(u, mods, layout, vt.app_cursor, out));
			}
			kb_last = u;
			kb_next = now + REPEAT_DELAY_NS;
		}
	}
	if (kb_last && hidKeyboardStateGetKey(&ks, (HidKeyboardKey)kb_last)) {
		if (now >= kb_next) {
			tsend(out, nx2_key_bytes(kb_last, mods, layout, vt.app_cursor, out));
			kb_next = now + REPEAT_NS;
		}
	} else {
		kb_last = 0;
	}
	for (int i = 0; i < 4; i++)
		kb_prev[i] = ks.keys[i];
}

static int touch_was;

static void touch(void)
{
	HidTouchScreenState ts;
	if (hidGetTouchScreenStates(&ts, 1) < 1)
		return;
	int now_on = ts.count > 0;
	if (now_on && !touch_was && osk_on) {
		char out[16];
		int r = nx2_osk_touch(&osk, (int)ts.touches[0].x, (int)ts.touches[0].y, vt.app_cursor, out);
		if (r > 0)
			tsend(out, (size_t)r);
		else if (r == -1)
			osk_on = 0;
	} else if (now_on && !touch_was && !osk_on && !menu_on) {
		osk_on = 1;   /* a tap anywhere brings the on-screen keyboard */
	}
	touch_was = now_on;
}

static int start_shell(void)
{
	nx2vt_reset(&vt);
	if (help_on)
		note("\x1b[90mNX2Linux terminal   Y: Keyboard   A: Enter   B: Backspace   X: Tab\r\n"
		     "ZL: Ctrl+C   ZR: Esc   L/R: Scroll   Plus: Menu\x1b[0m\r\n");
	int rc = nx2_session_start(&ses, COLS, ROWS, "/usr/bin/bash");
	if (rc) {
		char m[120];
		snprintf(m, sizeof(m), "\r\nThe shell could not start (%d). Plus: menu\r\n", rc);
		note(m);
	}
	return rc;
}

int nx2_terminal_run(PadState *pad, const struct nx2_term_host *host, int *exit_requested)
{
	NX2_OP(BOOT, 2310, "Terminal: framebufferCreate");
	if (R_FAILED(framebufferCreate(&fb, nwindowGetDefault(), SW, SH, PIXEL_FORMAT_RGBA_8888, 2))) {
		NX2_LOGE(BOOT, 2311, "terminal: framebuffer not created");
		return -1;
	}
	framebufferMakeLinear(&fb);
	if (nx2vt_init(&vt, COLS, ROWS, 2000)) {
		framebufferClose(&fb);
		return -1;
	}
	nx2vt_set_reply(&vt, reply, NULL);
	nx2_osk_init(&osk);
	nx2_osk_layout(&osk, SW, SH);
	hidInitializeKeyboard();
	hidInitializeTouchScreen();
	if (R_SUCCEEDED(setsysInitialize())) {
		SetKeyboardLayout kl;
		if (R_SUCCEEDED(setsysGetKeyboardLayout(&kl)))
			layout = kl == SetKeyboardLayout_German ? NX2_LAYOUT_DE : NX2_LAYOUT_US;
		setsysExit();
	}
	osk.layout = layout;
	nx2_set_hostname();
	NX2_OP(BOOT, 2312, "Terminal: starting the shell");
	start_shell();
	NX2_LOGI(BOOT, 2313, "terminal open, layout %s", layout == NX2_LAYOUT_DE ? "de" : "us");

	struct rep rup = { 0, 0 }, rdown = { 0, 0 }, rleft = { 0, 0 }, rright = { 0, 0 }, rbs = { 0, 0 };
	unsigned drawn = ~0u;
	int cursor_on = 1, ui_dirty = 1, result = 0, ended_shown = 0;
	u64 blink = nx2h_monotonic_ns();
	char buf[4096];
	for (;;) {
		if (!appletMainLoop()) {
			*exit_requested = 1;
			result = 1;
			break;
		}
		u64 now = nx2h_monotonic_ns();
		/* guest output */
		for (int i = 0; i < 16; i++) {
			long n = nx2_session_read(&ses, buf, sizeof(buf));
			if (n <= 0)
				break;
			nx2vt_write(&vt, buf, (size_t)n);
		}
		if (!ses.ended && nx2_session_poll(&ses) && !ended_shown) {
			char m[160];
			snprintf(m, sizeof(m), "\r\n\x1b[33m[Shell ended, status %d. A: new shell · Plus: menu]\x1b[0m\r\n", ses.status);
			note(m);
			ended_shown = 1;
		}
		nx2_reap_threads();

		padUpdate(pad);
		u64 down = padGetButtonsDown(pad), held = padGetButtons(pad);
		char out[16];
		if (menu_on) {
			if (down & (HidNpadButton_Up | HidNpadButton_StickLUp))
				menu_sel = (menu_sel + MENU_N - 1) % MENU_N;
			if (down & (HidNpadButton_Down | HidNpadButton_StickLDown))
				menu_sel = (menu_sel + 1) % MENU_N;
			if (down & (HidNpadButton_B | HidNpadButton_Plus))
				menu_on = 0;
			if (down & HidNpadButton_A) {
				switch (menu[menu_sel].act) {
				case M_BACK: menu_on = 0; break;
				case M_NET:
					snprintf(menu_msg, sizeof(menu_msg), "Enabling networking...");
					draw(0, host);
					if (host && host->net_on)
						host->net_on(menu_msg, sizeof(menu_msg));
					break;
				case M_BRIDGE_ON:
					if (host && host->bridge_on)
						host->bridge_on(menu_msg, sizeof(menu_msg));
					break;
				case M_BRIDGE_REVOKE:
					if (host && host->bridge_revoke)
						host->bridge_revoke(menu_msg, sizeof(menu_msg));
					break;
				case M_LAYOUT:
					layout = layout == NX2_LAYOUT_DE ? NX2_LAYOUT_US : NX2_LAYOUT_DE;
					osk.layout = layout;
					break;
				case M_HELP: help_on = !help_on; break;
				case M_EXIT: goto leave;
				case M_GFX: {
					/* Plasma needs ~700 code images (KWin, shell, services); under Civ VII
					 * the 2 MiB kernel resource holds ~200 (hardware 0.4.1: Dolphin alone
					 * reached 2040 KiB). NX2Linux keeps a reserve for the SD card, so
					 * Plasma would start without libraries: not offered there. */
					if (strstr(menu[menu_sel].cmd, "nx2-plasma") && !strcmp(nx2h_info()->profile, "civ7")) {
						snprintf(menu_msg, sizeof(menu_msg),
							 "To run KDE Plasma, launch NX2Linux from Mario Kart World.");
						break;
					}
					menu_on = 0;
					const char *t = menu[menu_sel].label;
					if (!strncmp(t, "Graphical: ", 11))
						t += 11;
					int r = nx2_gfxmode_run(pad, &fb, t, menu[menu_sel].cmd, layout, exit_requested);
					if (r == 1) {
						result = 1;
						goto leave;
					}
					if (r < 0) {
						menu_on = 1;
						snprintf(menu_msg, sizeof(menu_msg), "Graphics not available (see the log)");
					}
					ui_dirty = 1;
					break;
				}
				}
			}
			if (down)
				ui_dirty = 1;
		} else {
			if (down & HidNpadButton_Plus) {
				menu_on = 1;
				menu_sel = 0;
				menu_msg[0] = 0;
				ui_dirty = 1;
			}
			if (ses.ended && (down & HidNpadButton_A)) {
				nx2_session_stop(&ses, 500);
				ended_shown = 0;
				start_shell();
			} else if (osk_on) {
				int moved = 0;
				if (repeat(&rup, held & (HidNpadButton_Up | HidNpadButton_StickLUp), down & (HidNpadButton_Up | HidNpadButton_StickLUp), now))
					nx2_osk_move(&osk, 0, -1), moved = 1;
				if (repeat(&rdown, held & (HidNpadButton_Down | HidNpadButton_StickLDown), down & (HidNpadButton_Down | HidNpadButton_StickLDown), now))
					nx2_osk_move(&osk, 0, 1), moved = 1;
				if (repeat(&rleft, held & (HidNpadButton_Left | HidNpadButton_StickLLeft), down & (HidNpadButton_Left | HidNpadButton_StickLLeft), now))
					nx2_osk_move(&osk, -1, 0), moved = 1;
				if (repeat(&rright, held & (HidNpadButton_Right | HidNpadButton_StickLRight), down & (HidNpadButton_Right | HidNpadButton_StickLRight), now))
					nx2_osk_move(&osk, 1, 0), moved = 1;
				if (down & HidNpadButton_A) {
					int r = nx2_osk_press(&osk, vt.app_cursor, out);
					if (r > 0)
						tsend(out, (size_t)r);
					else if (r == -1)
						osk_on = 0;
					moved = 1;
				}
				if (repeat(&rbs, held & HidNpadButton_B, down & HidNpadButton_B, now))
					tsend(out, nx2_key_bytes(NX2K_BACKSPACE, 0, layout, vt.app_cursor, out));
				if (down & HidNpadButton_X)
					tsend(" ", 1);
				if (down & HidNpadButton_L)
					osk.shift = !osk.shift, moved = 1;
				if (down & HidNpadButton_R)
					osk.sym = !osk.sym, moved = 1;
				if (down & HidNpadButton_Y)
					osk_on = 0, moved = 1;
				if (down & HidNpadButton_ZL)
					tsend("\x03", 1);
				if (down & HidNpadButton_ZR)
					tsend("\x1b", 1);
				if (moved)
					ui_dirty = 1;
			} else {
				if (repeat(&rup, held & (HidNpadButton_Up | HidNpadButton_StickLUp), down & (HidNpadButton_Up | HidNpadButton_StickLUp), now))
					tsend(out, nx2_key_bytes(NX2K_UP, 0, layout, vt.app_cursor, out));
				if (repeat(&rdown, held & (HidNpadButton_Down | HidNpadButton_StickLDown), down & (HidNpadButton_Down | HidNpadButton_StickLDown), now))
					tsend(out, nx2_key_bytes(NX2K_DOWN, 0, layout, vt.app_cursor, out));
				if (repeat(&rleft, held & (HidNpadButton_Left | HidNpadButton_StickLLeft), down & (HidNpadButton_Left | HidNpadButton_StickLLeft), now))
					tsend(out, nx2_key_bytes(NX2K_LEFT, 0, layout, vt.app_cursor, out));
				if (repeat(&rright, held & (HidNpadButton_Right | HidNpadButton_StickLRight), down & (HidNpadButton_Right | HidNpadButton_StickLRight), now))
					tsend(out, nx2_key_bytes(NX2K_RIGHT, 0, layout, vt.app_cursor, out));
				if (down & HidNpadButton_A)
					tsend("\r", 1);
				if (repeat(&rbs, held & HidNpadButton_B, down & HidNpadButton_B, now))
					tsend(out, nx2_key_bytes(NX2K_BACKSPACE, 0, layout, vt.app_cursor, out));
				if (down & HidNpadButton_X)
					tsend("\t", 1);
				if (down & HidNpadButton_Y)
					osk_on = 1, ui_dirty = 1;
				if (down & HidNpadButton_ZL)
					tsend("\x03", 1);
				if (down & HidNpadButton_ZR)
					tsend("\x1b", 1);
				if (down & HidNpadButton_L)
					nx2vt_scroll_view(&vt, ROWS / 2);
				if (down & HidNpadButton_R)
					nx2vt_scroll_view(&vt, -ROWS / 2);
				if (held & HidNpadButton_StickRUp)
					nx2vt_scroll_view(&vt, 1);
				if (held & HidNpadButton_StickRDown)
					nx2vt_scroll_view(&vt, -1);
			}
			keyboard(now);
			touch();
		}

		if (now - blink > 530000000ULL) {
			blink = now;
			cursor_on = !cursor_on;
			ui_dirty = 1;
		}
		if (vt.changes != drawn || ui_dirty) {
			drawn = vt.changes;
			ui_dirty = 0;
			draw(cursor_on, host);   /* waits for a free buffer: paces the loop */
		} else {
			svcSleepThread(8000000);
		}
	}
leave:
	NX2_OP(SHUTDOWN, 30005, "Terminal: ending the shell");
	nx2_session_stop(&ses, 3000);
	nx2vt_free(&vt);
	framebufferClose(&fb);
	NX2_LOGI(BOOT, 2314, "terminal closed (%s)", result ? "HOME" : "menu");
	return result;
}
