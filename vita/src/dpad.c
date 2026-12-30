/* dpad.c -- The d-pad in the menus
 *
 * The menus keep one direction at a time for each controller, and the d-pad and the left stick share it: until that one is let
 * go, any other is ignored. So with the left stick resting off its centre (40 % is enough) the d-pad did nothing at all, while the
 * buttons worked; and a direction pressed a moment before letting go of the last one was lost. Now the last one pressed on the
 * d-pad wins, also over the same direction held by the stick or never let go (1.1 missed that). FIFS_DPAD=0: as the game has it
 */

#include <stdint.h>
#include <stdlib.h>

#include "recomp_types.h"

#define NOW(menus, port) MEM32((menus) + 0x530 + 4 * (port))	// the row of the direction held, of the table at 0x2800A0; -1, none
#define PADS             MEM32(0x2E3508)
#define BUTTON(pad, n)   ((pad) + 0xC + 0x1C * (n))		// +0 just pressed, +1 just let go, +2 held
enum { PRESSED = 0, HELD = 2, D_PAD = 1, STICK = 0x11 };	// (up, down, left and right from there; the stick has its own order)

// Rows 0-7 and 19-26 of the table: up, down, left and right, each with a row for the press and another for letting go
static int direction(int row) {
	return row >= 0 && row < 8 ? row >> 1 : row >= 19 && row < 27 ? (row - 19) >> 1 : -1;
}

static int held(uint32_t pad, int dir) {
	static const uint8_t stick[] = {2, 3, 1, 0};	// (right, left, up, down)
	return MEM8(BUTTON(pad, D_PAD + dir) + HELD) || MEM8(BUTTON(pad, STICK + stick[dir]) + HELD);
}

// ecx = menus, (port, row, 2: pressed or repeated, 1: let go). The game takes one direction in each look at the pad, the first in its table
extern uint32_t pad_looks;	// readings of the pad so far: a press counts once in each
extern void sub_00089230_game(void);
void sub_00089230(void) {
	static int on = -1;
	static uint32_t taken[4];
	const uint32_t menus = g_ecx, port = MEM8(g_esp + 4);
	int row = (int8_t)MEM8(g_esp + 8), dir = direction(row);
	if (on < 0) {
		const char *e = getenv("FIFS_DPAD");
		on = !(e && e[0] == '0');
	}
	const uint32_t pad = on && port < 4 && dir >= 0 && MEM32(g_esp + 12) == 2 && PADS ? MEM32(PADS + 0xC + 4 * port) : 0;
	if (pad) {
		int pressed = MEM8(BUTTON(pad, D_PAD + dir) + PRESSED);
		for (int i = 0; i < 4 && !pressed; i++)
			if (MEM8(BUTTON(pad, D_PAD + i) + PRESSED)) {	// (the stick repeats just when the d-pad is pressed)
				row += 2 * (i - dir);
				dir = i;
				MEM32(g_esp + 8) = row;
				pressed = 1;
			}
		const int now = (int32_t)NOW(menus, port), before = direction(now);
		if (before >= 0 && (pressed ? before != dir || pad_looks != taken[port] : before != dir && !held(pad, before))) {
			// The menus hear that the last one has been let go, as they would from the game
			g_esp -= 16;
			MEM32(g_esp + 12) = 1;
			MEM32(g_esp + 8) = now + 1;
			MEM32(g_esp + 4) = port;
			MEM32(g_esp) = 0;
			g_ecx = menus;
			sub_00089230_game();
			g_ecx = menus;
		}
		if (pressed)
			taken[port] = pad_looks;
	}
	sub_00089230_game();
}
