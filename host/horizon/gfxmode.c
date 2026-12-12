/* SPDX-License-Identifier: GPL-2.0-or-later
 * Graphical mode on the console: a real program of the Arch system (KDE
 * Konsole, Kate, Dolphin ...) draws with Qt's linuxfb platform into the
 * guest kernel's /dev/fb0; this loop copies those pixels to the screen and
 * turns USB keyboard, USB mouse and controller into the guest's uinput
 * devices (gfx/). The touchscreen is not needed: the pointer moves with the
 * left stick or a USB mouse. Plus opens the menu; ending the program
 * returns to the terminal, which keeps running.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <switch.h>
#include <lkl.h>

#include "gfx.h"
#include "gfxmode.h"
#include "font.h"
#include "keys.h"
#include "nx2diag.h"
#include "nx2host.h"
#include "osk.h"
#include "render.h"
#include "rt.h"

#define KEY_LEFTCTRL 29
#define KEY_LEFTSHIFT 42
#define KEY_RIGHTALT 100

static struct nx2_osk osk;
static int osk_on, menu_on, menu_sel;
static int layout;
static float px = NX2_GFX_W / 2, py = NX2_GFX_H / 2;

/* Pointer speed. 0.4.1 moved the pointer by up to 24 pixels per pass of the
 * loop (every ~4 ms: ~4800 px/s at full deflection, "far too fast" on the
 * console). Now in pixels per second: a radial dead zone, a curve that keeps
 * small deflections slow (exponent 2.2), five speed levels in the Plus menu,
 * kept on the card. A USB mouse is scaled by the same level. */
#define SPEED_FILE "sdmc:/switch/NX2Linux/pointer-speed.txt"
static const float speed_levels[] = { 0.5f, 0.75f, 1.0f, 1.4f, 2.0f };
static const char *const speed_names[] = { "very slow", "slow", "medium", "fast", "very fast" };
#define SPEED_N ((int)(sizeof(speed_levels) / sizeof(speed_levels[0])))
static int speed_level = 2, speed_loaded;

static void speed_load(void)
{
	if (speed_loaded)
		return;
	speed_loaded = 1;
	FILE *f = fopen(SPEED_FILE, "r");
	int v;
	if (f && fscanf(f, "%d", &v) == 1 && v >= 0 && v < SPEED_N)
		speed_level = v;
	if (f)
		fclose(f);
}

static void speed_save(void)
{
	FILE *f = fopen(SPEED_FILE, "w");
	if (f) {
		fprintf(f, "%d\n", speed_level);
		fclose(f);
	}
	NX2_LOGI(GFX, 16210, "pointer speed level %d (%s)", speed_level, speed_names[speed_level]);
}

/* stick deflection (-1..1) -> pointer movement in pixels for dt seconds */
static int stick_move(float sx, float sy, float dt)
{
	const float dead = 0.12f, slow = 40.0f, fast = 900.0f, gamma = 2.2f;
	float r = sqrtf(sx * sx + sy * sy);
	if (r <= dead)
		return 0;
	float k = (r > 1.0f ? 1.0f : r - dead) / (1.0f - dead);
	if (k > 1.0f)
		k = 1.0f;
	float v = speed_levels[speed_level] * (slow + (fast - slow) * powf(k, gamma));
	px += sx / r * v * dt;
	py += sy / r * v * dt;
	return 1;
}

/* bytes of the terminal key path (keys.c, osk.c) -> one key with modifiers
 * of the layout the program was started with: search the key that makes
 * the same bytes, so XKB in the guest produces the same character */
static int bytes_to_key(const char *b, size_t n, int *mods)
{
	static const int modsets[] = { 0, NX2KM_SHIFT, NX2KM_ALTGR, NX2KM_SHIFT | NX2KM_ALTGR, NX2KM_CTRL };
	char out[16];
	for (unsigned m = 0; m < sizeof(modsets) / sizeof(modsets[0]); m++)
		for (int u = 4; u < 100; u++) {
			size_t k = nx2_key_bytes(u, modsets[m], layout, 0, out);
			if (k == n && !memcmp(out, b, n)) {
				*mods = modsets[m];
				return nx2_hid_to_linux(u);
			}
		}
	return 0;
}

static void tap(int code, int mods)
{
	if (!code)
		return;
	if (mods & NX2KM_CTRL)
		nx2_input_key(KEY_LEFTCTRL, 1);
	if (mods & NX2KM_SHIFT)
		nx2_input_key(KEY_LEFTSHIFT, 1);
	if (mods & NX2KM_ALTGR)
		nx2_input_key(KEY_RIGHTALT, 1);
	nx2_input_key(code, 1);
	nx2_input_key(code, 0);
	if (mods & NX2KM_ALTGR)
		nx2_input_key(KEY_RIGHTALT, 0);
	if (mods & NX2KM_SHIFT)
		nx2_input_key(KEY_LEFTSHIFT, 0);
	if (mods & NX2KM_CTRL)
		nx2_input_key(KEY_LEFTCTRL, 0);
}

static void send_bytes(const char *b, size_t n)
{
	int mods = 0, code = bytes_to_key(b, n, &mods);
	if (code)
		tap(code, mods);
	else
		NX2_LOGD(INPUT, 16010, "on-screen key without a key code (%zu bytes)", n);
}

/* USB keyboard: every change of the 256-bit key state is a key event */
static u64 kb_prev[4];

static void keyboard(void)
{
	HidKeyboardState ks;
	if (hidGetKeyboardStates(&ks, 1) < 1)
		return;
	for (int u = 4; u < 232; u++) {
		int on = (ks.keys[u / 64] >> (u % 64)) & 1, was = (kb_prev[u / 64] >> (u % 64)) & 1;
		if (on != was)
			nx2_input_key(nx2_hid_to_linux(u), on);
	}
	memcpy(kb_prev, ks.keys, sizeof(kb_prev));
}

/* USB mouse: deltas of new samples, buttons, wheel */
static u64 mouse_seen;
static u32 mouse_buttons;

static int mouse(void)
{
	HidMouseState ms[16];
	size_t n = hidGetMouseStates(ms, 16);
	int moved = 0;
	if (!n)
		return 0;
	if (!mouse_seen) {
		mouse_seen = ms[0].sampling_number;
		mouse_buttons = ms[0].buttons;
		return 0;
	}
	for (size_t i = n; i-- > 0;) {
		if (ms[i].sampling_number <= mouse_seen)
			continue;
		if (ms[i].delta_x || ms[i].delta_y) {
			px += ms[i].delta_x * speed_levels[speed_level];
			py += ms[i].delta_y * speed_levels[speed_level];
			moved = 1;
		}
		int wheel = ms[i].wheel_delta_y ? ms[i].wheel_delta_y : ms[i].wheel_delta_x;
		if (wheel)
			nx2_input_wheel(wheel > 0 ? 1 : -1);
	}
	mouse_seen = ms[0].sampling_number;
	u32 b = ms[0].buttons, ch = b ^ mouse_buttons;
	if (ch & HidMouseButton_Left)
		nx2_input_button(0, b & HidMouseButton_Left);
	if (ch & HidMouseButton_Right)
		nx2_input_button(1, b & HidMouseButton_Right);
	if (ch & HidMouseButton_Middle)
		nx2_input_button(2, b & HidMouseButton_Middle);
	mouse_buttons = b;
	return moved;
}

static void clamp_pointer(void)
{
	if (px < 0) px = 0;
	if (py < 0) py = 0;
	if (px > NX2_GFX_W - 1) px = NX2_GFX_W - 1;
	if (py > NX2_GFX_H - 1) py = NX2_GFX_H - 1;
}

static void blit(Framebuffer *fb, const char *title, const char *status, int show_help)
{
	u32 stride;
	u32 *dst = framebufferBegin(fb, &stride);
	struct nx2_canvas c = { dst, (int)(stride / 4), NX2_GFX_W, NX2_GFX_H };
	/* KMS primary plane at its position + KWin's cursor plane, or fb0 */
	if (nx2_gfx_compose(dst, stride / 4, 1) < 0)
		nx2_fill_rect(&c, 0, 0, NX2_GFX_W, NX2_GFX_H, 0x101214);
	if (status && *status) {
		nx2_shade_rect(&c, 0, NX2_GFX_H / 2 - 40, NX2_GFX_W, 80, 0x000000, 190);
		nx2_draw_text(&c, &nx2_font_12x22, 40, NX2_GFX_H / 2 - 11, status, 0xffffff, -1);
	}
	if (show_help) {
		char h[200];
		snprintf(h, sizeof(h), "%s · Stick/Mouse: Move · A/B: Click · X: Enter · Y: Keys · Plus: Menu",
			 title);
		nx2_shade_rect(&c, 0, 0, NX2_GFX_W, 30, 0x000000, 170);
		nx2_draw_text(&c, &nx2_font_12x22, 10, 4, h, 0xe8eaed, -1);
	}
	if (osk_on)
		nx2_osk_draw(&osk, &c, &nx2_font_12x22);
	if (menu_on) {
		char speed_item[64];
		snprintf(speed_item, sizeof(speed_item), "Pointer speed: %s  (\xe2\x86\x90 \xe2\x86\x92)", speed_names[speed_level]);
		const char *items[] = { "Resume Application", "Close Application and Return to Terminal", speed_item };
		int w = 640, h = 64 + 3 * 40 + 50, x = (NX2_GFX_W - w) / 2, y = (NX2_GFX_H - h) / 2;
		nx2_shade_rect(&c, 0, 0, NX2_GFX_W, NX2_GFX_H, 0x000000, 140);
		nx2_fill_rect(&c, x, y, w, h, 0x1b1f26);
		nx2_fill_rect(&c, x, y, w, 2, 0x3d7ad6);
		nx2_draw_text(&c, &nx2_font_12x22, x + 24, y + 18, title, 0xffffff, -1);
		for (int i = 0; i < 3; i++) {
			int iy = y + 60 + i * 40;
			if (i == menu_sel)
				nx2_fill_rect(&c, x + 12, iy - 6, w - 24, 34, 0x3d7ad6);
			nx2_draw_text(&c, &nx2_font_12x22, x + 28, iy, items[i], 0xe8eaed, -1);
		}
		nx2_draw_text(&c, &nx2_font_12x22, x + 28, y + 60 + 3 * 40 + 8, "A: select   B: back   \xe2\x86\x90 \xe2\x86\x92: speed", 0x9aa3ad, -1);
	}
	framebufferEnd(fb);
}

int nx2_gfxmode_run(PadState *pad, Framebuffer *fb, const char *title, const char *command, int kb_layout,
		    int *exit_requested)
{
	layout = kb_layout;
	char status[200] = "";
	NX2_OP(GFX, 16200, "graphics mode: display and input");
	if (nx2_gfx_open()) {
		NX2_LOGE(GFX, 16201, "graphical mode: no display/input devices");
		return -1;
	}
	hidInitializeMouse();
	hidInitializeKeyboard();
	memset(kb_prev, 0, sizeof(kb_prev));
	mouse_seen = 0;
	nx2_osk_init(&osk);
	osk.layout = layout;
	nx2_osk_layout(&osk, NX2_GFX_W, NX2_GFX_H);
	osk_on = menu_on = menu_sel = 0;
	int logfd = (int)lkl_sys_open("/tmp/nx2-graphics.log", LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC | LKL_O_CLOEXEC, 0644);
	NX2_OP(GFX, 16202, "graphics mode: starting the program");
	long pid = nx2_gfx_launch(command, layout == NX2_LAYOUT_DE ? "de" : "us", logfd);
	if (logfd >= 0)
		lkl_sys_close(logfd);
	if (pid < 0)
		snprintf(status, sizeof(status), "%s could not start (%ld). B: back to the terminal", title, pid);
	else
		snprintf(status, sizeof(status), "Starting %s...", title);
	px = NX2_GFX_W / 2;
	py = NX2_GFX_H / 2;
	nx2_input_pointer((int)px, (int)py);

	speed_load();
	u64 t0 = nx2h_monotonic_ns(), last_blit = 0, last_wheel = 0, last_res = t0, last_stick = t0;
	int running = pid > 0, result = 0, st = 0, a_held = 0, b_held = 0;
	u64 dpad_prev = 0;
	for (;;) {
		if (!appletMainLoop()) {
			*exit_requested = 1;
			result = 1;
			break;
		}
		u64 now = nx2h_monotonic_ns();
		if (running && !nx2_gfx_running(pid, &st)) {
			running = 0;
			snprintf(status, sizeof(status), "%s exited (%d). A/B: Back. Log: /tmp/nx2-graphics.log",
				 title, (st >> 8) & 0xff);
		}
		nx2_reap_orphans();
		nx2_reap_threads();
		/* Clear the startup message after the application draws its first frame. */
		if (running && status[0] && now - t0 > 2000000000ULL && nx2_gfx_has_picture())
			status[0] = 0;
		if (now - last_res > 30000000000ULL) {
			last_res = now;
			nx2h_report("graphics");
			nx2_dump_memory("graphics", 40);   /* which programs use the memory */
		}

		padUpdate(pad);
		u64 down = padGetButtonsDown(pad), held = padGetButtons(pad);
		int moved = 0;
		if (menu_on) {
			if (down & (HidNpadButton_Up | HidNpadButton_StickLUp))
				menu_sel = (menu_sel + 2) % 3;
			if (down & (HidNpadButton_Down | HidNpadButton_StickLDown))
				menu_sel = (menu_sel + 1) % 3;
			if (down & (HidNpadButton_B | HidNpadButton_Plus))
				menu_on = 0;
			if (menu_sel == 2 && (down & (HidNpadButton_Left | HidNpadButton_StickLLeft)) && speed_level > 0) {
				speed_level--;
				speed_save();
			}
			if (menu_sel == 2 && (down & (HidNpadButton_Right | HidNpadButton_StickLRight | HidNpadButton_A))) {
				speed_level = (down & HidNpadButton_A) ? (speed_level + 1) % SPEED_N
								     : (speed_level < SPEED_N - 1 ? speed_level + 1 : speed_level);
				speed_save();
			} else if (down & HidNpadButton_A) {
				menu_on = 0;
				if (menu_sel == 1)
					break;
			}
		} else if (!running) {
			if (down & (HidNpadButton_A | HidNpadButton_B | HidNpadButton_Plus))
				break;
		} else if (down & HidNpadButton_Plus) {
			menu_on = 1;
			menu_sel = 0;
			if (a_held)
				nx2_input_button(0, 0), a_held = 0;
			if (b_held)
				nx2_input_button(1, 0), b_held = 0;
		} else if (osk_on) {
			if (down & (HidNpadButton_Up | HidNpadButton_StickLUp)) nx2_osk_move(&osk, 0, -1);
			if (down & (HidNpadButton_Down | HidNpadButton_StickLDown)) nx2_osk_move(&osk, 0, 1);
			if (down & (HidNpadButton_Left | HidNpadButton_StickLLeft)) nx2_osk_move(&osk, -1, 0);
			if (down & (HidNpadButton_Right | HidNpadButton_StickLRight)) nx2_osk_move(&osk, 1, 0);
			if (down & HidNpadButton_A) {
				char out[16];
				int r = nx2_osk_press(&osk, 0, out);
				if (r > 0)
					send_bytes(out, (size_t)r);
				else if (r == -1)
					osk_on = 0;
			}
			if (down & HidNpadButton_B) tap(14 /* KEY_BACKSPACE */, 0);
			if (down & HidNpadButton_X) tap(57 /* KEY_SPACE */, 0);
			if (down & HidNpadButton_L) osk.shift = !osk.shift;
			if (down & HidNpadButton_R) osk.sym = !osk.sym;
			if (down & HidNpadButton_Y) osk_on = 0;
			if (down & HidNpadButton_ZR) tap(1 /* KEY_ESC */, 0);
		} else {
			/* pointer: left stick, pixels per second (stick_move) */
			HidAnalogStickState ls = padGetStickPos(pad, 0);
			float dt = (float)(now - last_stick) / 1e9f;
			if (dt > 0.05f)
				dt = 0.05f;
			moved |= stick_move(ls.x / 32767.0f, -ls.y / 32767.0f, dt);
			/* right stick: wheel */
			HidAnalogStickState rs = padGetStickPos(pad, 1);
			if ((rs.y > 16000 || rs.y < -16000) && now - last_wheel > 120000000ULL) {
				nx2_input_wheel(rs.y > 0 ? 1 : -1);
				last_wheel = now;
			}
			int a = !!(held & HidNpadButton_A), b = !!(held & HidNpadButton_B);
			if (a != a_held)
				nx2_input_button(0, a), a_held = a;
			if (b != b_held)
				nx2_input_button(1, b), b_held = b;
			/* d-pad: arrow keys (held = held: the program repeats) */
			static const struct { u64 bit; int code; } arrows[] = {
				{ HidNpadButton_Up, 103 }, { HidNpadButton_Down, 108 }, { HidNpadButton_Left, 105 }, { HidNpadButton_Right, 106 },
			};
			u64 dpad = held & (HidNpadButton_Up | HidNpadButton_Down | HidNpadButton_Left | HidNpadButton_Right);
			for (int i = 0; i < 4; i++)
				if ((dpad ^ dpad_prev) & arrows[i].bit)
					nx2_input_key(arrows[i].code, !!(dpad & arrows[i].bit));
			dpad_prev = dpad;
			if (down & HidNpadButton_X) tap(28 /* KEY_ENTER */, 0);
			if (down & HidNpadButton_Y) osk_on = 1;
			if (down & HidNpadButton_L) tap(14 /* KEY_BACKSPACE */, 0);
			if (down & HidNpadButton_R) tap(15 /* KEY_TAB */, 0);
			if (down & HidNpadButton_ZL) tap(1 /* KEY_ESC */, 0);
			if (down & HidNpadButton_ZR) tap(46 /* KEY_C */, NX2KM_CTRL);
			if (down & HidNpadButton_Minus) tap(15, NX2KM_SHIFT);
		}
		if (running && !menu_on) {
			keyboard();
			moved |= mouse();
		}
		last_stick = now;
		if (moved) {
			clamp_pointer();
			nx2_input_pointer((int)px, (int)py);
		}
		/* about 30 pictures a second: the rest of the time is the guest's */
		if (now - last_blit > 33000000ULL) {
			last_blit = now;
			blit(fb, title, status, now - t0 < 8000000000ULL);
		} else {
			svcSleepThread(4000000);
		}
	}
	if (a_held)
		nx2_input_button(0, 0);
	if (b_held)
		nx2_input_button(1, 0);
	if (pid > 0) {
		NX2_OP(GFX, 16203, "graphics mode: ending the program");
		nx2_gfx_stop(pid, 3000);
	}
	nx2_gfx_close();
	NX2_LOGI(GFX, 16204, "graphical mode \"%s\" left (%s)", title, result ? "HOME" : "menu");
	return result;
}
