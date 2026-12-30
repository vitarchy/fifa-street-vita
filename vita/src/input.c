/* input.c -- XInput replaced by the console's own buttons
 *
 * Same idea as dah2_input.c of DestroyAllHumans2-Vita (MIT): the game's USB driver never runs.
 */

#include <psp2/ctrl.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/touch.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp_types.h"
#include "taps.h"

#define ARG(n) MEM32(g_esp + 4 + 4 * (n))
#define RET(args, value) do { g_eax = (uint32_t)(value); g_esp += 4 + 4 * (args); } while (0)

#define TYPE_GAMEPAD 0x0026F314
#define PAD_HANDLE 0xDA200001u
#define NOT_CONNECTED 1167

enum { XB_A, XB_B, XB_X, XB_Y, XB_BLACK, XB_WHITE, XB_LT, XB_RT };

// XINPUT_GAMEPAD
typedef struct {
	uint16_t buttons;
	uint8_t analog[8];
	int16_t lx, ly, rx, ry;
} Gamepad;

static int16_t stick(uint8_t v, int invert) {
	int d = v - 128;
	if (d > -16 && d < 16)
		return 0;
	d *= invert ? -256 : 256;
	return d > 32767 ? 32767 : d;
}

// In the menus the d-pad and the left stick move the same row, and a stick resting off its centre would take it back every time. Once
// the d-pad is used, a stick that is away does not count until somebody moves it
static void menu_stick(Gamepad *p, const SceCtrlData *c) {
	static int resting, x, y;
	const int away = p->lx || p->ly;
	if (MEM32(0x2C4210) != 2 || !away) {	// (2: in the menus, not in a match)
		resting = 0;
		return;
	}
	if ((p->buttons & 0x0F) && !resting) {
		resting = 1;
		x = c->lx;
		y = c->ly;
	}
	if (resting && abs(c->lx - x) < 24 && abs(c->ly - y) < 24)
		p->lx = p->ly = 0;
	else
		resting = 0;
}

// Rear touch, left and right halves: White and Black. Each look takes 45 us, so the game's thread does not wait for it
static volatile uint8_t touched[2];
static int touch_thread(SceSize size, void *arguments) {
	(void)size;
	(void)arguments;
	for (;;) {
		SceTouchData t = { 0 };
		uint8_t on[2] = { 0 };
		sceTouchPeek(SCE_TOUCH_PORT_BACK, &t, 1);
		for (int i = 0; i < t.reportNum; i++)
			on[t.report[i].x >= 960] = 255;
		touched[0] = on[0];
		touched[1] = on[1];
		sceKernelDelayThread(8000);
	}
	return 0;
}

static void read_pad(Gamepad *p) {
	static const struct { uint32_t vita; uint16_t xbox; } digital[] = {
		{ SCE_CTRL_UP, 0x01 }, { SCE_CTRL_DOWN, 0x02 }, { SCE_CTRL_LEFT, 0x04 }, { SCE_CTRL_RIGHT, 0x08 },
		{ SCE_CTRL_START, 0x10 }, { SCE_CTRL_SELECT, 0x20 },
	};
	static const struct { uint32_t vita; int xbox; } analog[] = {
		{ SCE_CTRL_CROSS, XB_A }, { SCE_CTRL_CIRCLE, XB_B }, { SCE_CTRL_SQUARE, XB_X }, { SCE_CTRL_TRIANGLE, XB_Y },
		{ SCE_CTRL_LTRIGGER, XB_LT }, { SCE_CTRL_RTRIGGER, XB_RT },
	};
	static int ready;
	static SceCtrlData c = { .lx = 128, .ly = 128, .rx = 128, .ry = 128 };
	if (!ready) {
		sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
		sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
		SceUID thread = sceKernelCreateThread("touch", touch_thread, 100, 0x1000, 0, SCE_KERNEL_CPU_MASK_USER_0, NULL);
		if (thread >= 0)
			sceKernelStartThread(thread, 0, NULL);
		ready = 1;
	}
	memset(p, 0, sizeof(*p));
	// (a look that fails leaves the last one: all zeros would be both sticks pushed to a corner)
	SceCtrlData looks[16];
	static uint64_t seen;
	int got = sceCtrlPeekBufferPositive(0, looks, 16);
	uint32_t any = 0, all = ~0u;
	uint64_t newest = seen;
	for (int i = 0; i < got; i++) {
		if (looks[i].timeStamp > seen) {
			any |= looks[i].buttons;
			all &= looks[i].buttons;
		}
		if (!i || looks[i].timeStamp >= newest) {
			newest = looks[i].timeStamp;
			c = looks[i];
		}
	}
	seen = newest;
	{	// FIFS_TAPS=0: only the newest look, as in 1.1
		static Taps menus;
		static int on = -1;
		if (on < 0) {
			const char *e = getenv("FIFS_TAPS");
			on = !(e && e[0] == '0');
		}
		if (on && MEM32(0x2C4210) == 2)		// (in the menus, not in a match)
			c.buttons = taps(&menus, c.buttons, any | c.buttons, all & c.buttons);
		else
			menus = (Taps){ c.buttons, 0 };
	}
	{	// FIFS_PADLOG=1: every change of the buttons as the console gives them
		static int on = -1;
		static uint32_t last;
		if (on < 0)
			on = getenv("FIFS_PADLOG") != NULL;
		if (on && c.buttons != last) {
			last = c.buttons;
			fprintf(stderr, "[PAD] %08X, %d read, sticks %d,%d %d,%d\n", c.buttons, got, c.lx, c.ly, c.rx, c.ry);
		}
	}
	for (int i = 0; i < sizeof(digital) / sizeof(*digital); i++)
		if (c.buttons & digital[i].vita)
			p->buttons |= digital[i].xbox;
	for (int i = 0; i < sizeof(analog) / sizeof(*analog); i++)
		if (c.buttons & analog[i].vita)
			p->analog[analog[i].xbox] = 255;
	p->lx = stick(c.lx, 0);
	p->ly = stick(c.ly, 1);
	p->rx = stick(c.rx, 0);
	p->ry = stick(c.ry, 1);
	menu_stick(p, &c);
	p->analog[XB_WHITE] = touched[0];
	p->analog[XB_BLACK] = touched[1];
}

// XInitDevices(count, types)
void sub_00270574(void) {
	RET(2, 0);
}

// XGetDevices(type): one gamepad in the first port, no memory units
void sub_00270579(void) {
	RET(1, ARG(0) == TYPE_GAMEPAD);
}

// XGetDeviceChanges(type, inserted, removed)
void sub_0027059B(void) {
	static int reported;
	int inserted = ARG(0) == TYPE_GAMEPAD && !reported;
	if (inserted)
		reported = 1;
	MEM32(ARG(1)) = inserted;
	MEM32(ARG(2)) = 0;
	RET(3, inserted);
}

// XInputOpen(type, port, slot, polling)
void sub_00270272(void) {
	RET(4, ARG(0) == TYPE_GAMEPAD && ARG(1) == 0 ? PAD_HANDLE : 0);
}

// XInputClose(handle)
void sub_002702C8(void) {
	RET(1, 0);
}

// XInputGetCapabilities(handle, out). 25 packed bytes: subtype, reserved, input and rumble masks
void sub_002702D4(void) {
	if (ARG(0) != PAD_HANDLE) {
		RET(2, NOT_CONNECTED);
		return;
	}
	memset((void *)XBOX_PTR(ARG(1)), 0xFF, 25);
	memset((void *)XBOX_PTR(ARG(1)), 0, 3);
	MEM8(ARG(1)) = 1;
	RET(2, 0);
}

// Readings of the pad so far (dpad.c)
uint32_t pad_looks;

// XInputGetState(handle, out)
void sub_002704AC(void) {
	static Gamepad last;
	static uint32_t packet;
	static int unlock = -1;
	Gamepad now;
	// FIFS_UNLOCK=1: every venue, kit, tournament and player. EA's own switches: its tuning menu (FECheats: UnlockAllVenues,
	// UnlockAllKits, UnlockTournaments, UnlockPlayers) and the cheat codes of the main menu set these four bytes
	if (unlock < 0) {
		const char *e = getenv("FIFS_UNLOCK");
		unlock = e && atoi(e);
	}
	if (unlock)
		MEM32(0x2EE5C1) = 0x01010101;
	if (ARG(0) != PAD_HANDLE) {
		RET(2, NOT_CONNECTED);
		return;
	}
	pad_looks++;
	read_pad(&now);
	if (memcmp(&now, &last, sizeof(now))) {
		last = now;
		packet++;
	}
	MEM32(ARG(1)) = packet;
	memcpy((void *)XBOX_PTR(ARG(1) + 4), &now, sizeof(now));
	RET(2, 0);
}

// XInputSetState(handle, feedback): no rumble motors
void sub_0027051F(void) {
	MEM32(ARG(1)) = 0;
	RET(2, 0);
}
