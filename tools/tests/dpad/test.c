#include "head.inc"
#define MENUS 0x300000u
#define PADOBJ 0x310000u
#define PAD 0x320000u
#define SP 0x508000u
uint32_t pad_looks = 1;
static int moves[4];
void sub_00089120(void) { uint32_t row = (MEM32(g_esp + 8) - 0x2800A0) / 20; if (row < 8 && !(row & 1)) moves[row >> 1]++; else if (row >= 19 && !((row - 19) & 1)) moves[(row - 19) >> 1] += 100; g_esp += 12; }
void sub_00089230(void);
static const int st[4] = {2, 3, 1, 0};
static int was[8];
static int send(int row, int kind) { g_ecx = MENUS; g_esp = SP; MEM32(SP) = 0; MEM32(SP + 4) = 0; MEM32(SP + 8) = row; MEM32(SP + 12) = kind; sub_00089230(); return 1; }
/* one reading of the pad, looks: how many times the menus look at it (0: not in that frame) */
static void frame(int dpad, int stick, int looks) {
	int now[8]; pad_looks++;
	for (int i = 0; i < 4; i++) { now[i] = dpad == i; now[4 + i] = stick == i; }
	for (int i = 0; i < 8; i++) { uint32_t b = PAD + 0xC + 0x1C * (i < 4 ? 1 + i : 0x11 + st[i - 4]); MEM8(b) = now[i] && !was[i]; MEM8(b + 1) = !now[i] && was[i]; MEM8(b + 2) = now[i]; }
	while (looks--) { int took = 0; for (int i = 0; i < 8; i++) { int row = i < 4 ? i * 2 : 19 + (i - 4) * 2; if (now[i] && !was[i] && !took) took = send(row, 2); if (!now[i] && was[i]) send(row + 1, 1); } }
	memcpy(was, now, sizeof(was));
}
static void start(void) { memset(moves, 0, sizeof(moves)); memset(was, 0, sizeof(was)); memset((void *)XBOX_PTR(MENUS), 0, 0x1000); MEM32(MENUS + 0x530) = -1; }
static void tap(int d, int s) { for (int i = 0; i < 5; i++) frame(d, s, 1); for (int i = 0; i < 5; i++) frame(-1, s, 1); }
int main(int argc, char **argv) {
	char *m = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); g_xbox_mem_offset = (ptrdiff_t)m;
	for (int i = 0; i < 256; i++) g_xbox_bias[i] = (uintptr_t)m;
	FILE *f = fopen(argv[1], "rb"); static uint8_t x[0x400000]; fread(x, 1, sizeof(x), f);
	uint32_t base = *(uint32_t *)(x + 0x104), n = *(uint32_t *)(x + 0x11C), h = *(uint32_t *)(x + 0x120) - base;
	for (uint32_t i = 0; i < n; i++) { uint32_t *s = (uint32_t *)(x + h + i * 0x38); if (s[1] <= 0x2800A0 && 0x2800A0 < s[1] + s[2]) memcpy((void *)XBOX_PTR(0x280000), x + s[3] + 0x280000 - s[1], 0x1000); }
	MEM32(0x2E3508) = PADOBJ; MEM32(PADOBJ + 0xC) = PAD;
	start(); for (int i = 0; i < 8; i++) tap(0, -1); printf("plain, up x8:                         %d\n", moves[0]);
	start(); for (int i = 0; i < 8; i++) tap(i & 1, -1); printf("plain, up/down x4 each:               %d %d\n", moves[0], moves[1]);
	start(); for (int i = 0; i < 8; i++) { frame(1, -1, 1); frame(1, -1, 1); frame(-1, -1, 0); frame(-1, -1, 1); } printf("down x8, every let-go missed:         %d\n", moves[1]);
	start(); for (int i = 0; i < 8; i++) { frame(i & 1, -1, 1); frame(i & 1, -1, 1); frame(-1, -1, 0); frame(-1, -1, 1); } printf("up/down x4, every let-go missed:      %d %d\n", moves[0], moves[1]);
	start(); frame(-1, 0, 1); for (int i = 0; i < 8; i++) tap(1, 0); printf("stick resting up, down x8:            %d\n", moves[1] % 100);
	start(); frame(-1, 0, 1); for (int i = 0; i < 8; i++) tap(0, 0); printf("stick resting up, up x8:              %d\n", moves[0] % 100);
	start(); for (int i = 0; i < 8; i++) { for (int k = 0; k < 5; k++) frame(0, -1, 2); for (int k = 0; k < 5; k++) frame(-1, -1, 2); } printf("menus look twice at each reading, x8: %d\n", moves[0]);
}
