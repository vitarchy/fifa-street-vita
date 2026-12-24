/* test.c -- The vector code of native.c's video functions against their plain code, as real ARM code (qemu)
 *
 * The plain code is the one ../test.c compares with the game's. Here both run on the same
 * random input, each in its own copy of guest memory.
 */

#include "guest.h"

static int sys(int nr, int a, int b, int c) {
	register int r7 __asm__("r7") = nr, r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c;
	__asm__ volatile("svc 0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2) : "memory");
	return r0;
}
static void say(const char *s) { int n = 0; while (s[n]) n++; sys(4, 1, (int)s, n); }
static void num(uint32_t v) { char b[12]; int i = 11; b[i] = 0; do b[--i] = '0' + v % 10; while (v /= 10); say(b + i); }
void *memset(void *to, int value, size_t n) { uint8_t *p = to; while (n--) *p++ = value; return to; }
void *memcpy(void *to, const void *from, size_t n) { uint8_t *p = to; const uint8_t *q = from; while (n--) *p++ = *q++; return to; }

uint8_t *guest;
uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebp, g_seh_ebp;
static uint8_t memory[2][WINDOW_SIZE] __attribute__((aligned(16)));

#define SUBJECTS(X) X(00246930) X(00246086) X(002460DB) X(0024614B) X(002461BB) X(002462E7) X(001C1A07)
#define DECLARE(n) void plain_##n(void); void neon_##n(void);
SUBJECTS(DECLARE)

static uint32_t seed = 2463;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }
static uint32_t below(uint32_t n) { return rnd() % n; }
static uint32_t extreme(void) {
	static const uint32_t value[] = { 0, 1, 0xFFFFFFFF, 0x7FFFFFFF, 0x80000000, 0x80000001, 0x7FFF, 0x8000, 0xFFFF, 0x10000,
		0xFFFF8000, 0xFFFF7FFF, 0x40000000, 0xC0000000, 0x55555555, 0xAAAAAAAA };
	return value[below(16)];
}
static void put32(uint32_t a, uint32_t v) { for (int i = 0; i < 2; i++) *(recomp_m32 *)(memory[i] + (a - WINDOW)) = v; }
static void put8(uint32_t a, uint32_t v) { memory[0][a - WINDOW] = memory[1][a - WINDOW] = v; }

#define SCRATCH 0x307000u // to 0x309000: the decoder's own
#define FROM 0x310000u
#define TO 0x318000u // rows may go 0x3000 either way
#define STACK 0x31F000u

static struct { uint32_t eax, ecx, edx; } in;
static uint32_t low, high, differences;
// What the rows of a block cover
static void covers(uint32_t to, uint32_t step, int rows, int width) {
	low = high = to;
	for (int i = 0; i < rows; i++) {
		const uint32_t a = to + step * i;
		if ((int32_t)(a - low) < 0) low = a;
		if ((int32_t)(a + width - high) > 0) high = a + width;
	}
	low -= 64;
	high += 64;
}
static int differ(uint32_t from, uint32_t to) {
	for (uint32_t a = from - WINDOW; a < to - WINDOW; a++)
		if (memory[0][a] != memory[1][a])
			return 1;
	return 0;
}
static void check(void (*plain)(void), void (*neon)(void)) {
	uint32_t r[2][6];
	for (int i = 0; i < 2; i++) {
		guest = memory[i];
		g_eax = in.eax, g_ecx = in.ecx, g_edx = in.edx, g_esp = STACK, g_ebp = 0x1111, g_seh_ebp = 0x2222;
		(i ? neon : plain)();
		r[i][0] = g_eax, r[i][1] = g_ecx, r[i][2] = g_edx, r[i][3] = g_esp, r[i][4] = g_ebp, r[i][5] = g_seh_ebp;
	}
	int bad = differ(low, high) || differ(0x308B80, 0x308D80);
	for (int i = 0; i < 6; i++)
		bad |= r[0][i] != r[1][i];
	if (bad) {
		differences++;
		// So that one mistake is not counted again
		memcpy(memory[1], memory[0], WINDOW_SIZE);
	}
}
static uint32_t block_step(void) { return below(4) ? below(2) ? 8 : 16 : below(8) ? below(40) : -(8 + below(8)); }
static uint32_t to_anywhere(void) { return TO + (below(3) ? below(16) * 4 : below(64)); }

static void do_00246930(void) {
	const int kind = below(8);
	const uint32_t to = to_anywhere(), step = block_step();
	for (int i = 0; i < 64; i++) {
		uint32_t v = 0;
		switch (kind) {
		case 0: v = rnd(); break;
		case 1: v = extreme(); break;
		case 2: v = below(3) ? ((int)below(2048) - 1024) * (int)below(4096) : 0; break;
		case 3: v = i < 8 || !below(12) ? ((int)below(2048) - 1024) * (int)below(256) : 0; break;
		case 4: v = i % 8 == 0 || !below(12) ? rnd() : 0; break;
		case 5: v = i ? 0 : below(2) ? rnd() : 0; break;
		case 6: v = below(4) ? 0 : below(2) ? extreme() : rnd(); break;
		default: v = ((int)below(2048) - 1024) * (int)below(64);
		}
		put32(0x308C80 + i * 4, v);
	}
	put32(STACK + 4, to);
	put32(STACK + 8, step);
	covers(to, step * 4, 8, 32);
	check(plain_00246930, neon_00246930);
}

static void do_00246086(void) {
	put32(0x308C80, below(4) ? rnd() : extreme());
	in.eax = to_anywhere();
	in.ecx = block_step();
	covers(in.eax, in.ecx * 4, 8, 32);
	check(plain_00246086, neon_00246086);
}

static void from_bytes(int row) {
	const int kind = below(6);
	const uint32_t step = below(4) ? below(2) ? 640 : 320 : below(8) ? below(40) : -(8 + below(200));
	in.eax = FROM + 0x2000 + below(64);
	for (int i = 0; i < 8; i++)
		for (int k = 0; k < 8; k++)
			put8(in.eax + step * i + k, kind == 0 ? 0 : kind == 1 ? 255 : rnd());
	in.ecx = to_anywhere();
	in.edx = below(3) ? (uint32_t)((int)below(0x300) - 0x180) : below(2) ? rnd() : extreme();
	put32(STACK + 4, step);
	covers(in.ecx, row, 8, 32);
}
static void do_002460DB(void) { from_bytes(0x40); check(plain_002460DB, neon_002460DB); }
static void do_0024614B(void) { from_bytes(0x20); check(plain_0024614B, neon_0024614B); }

static void to_bytes(int size) {
	static const uint16_t edge[] = { 0, 1, 126, 127, 128, 129, 254, 255, 256, 257, 382, 383, 384, 385, 510, 511 };
	const uint32_t from = FROM + (below(3) ? 0 : below(8));
	const uint32_t step = below(4) ? below(2) ? 640 : 320 : below(8) ? below(40) : -((below(2) ? 640 : 320) + below(8));
	const int kind = below(5);
	for (int i = 0; i < size * size + 2; i++)
		put32(from + i * 4, kind == 0 ? edge[below(16)] << 16 | (rnd() & 0xFE00FFFF) : kind == 1 ? (below(2) ? 255 : 254 + below(4)) << 16 : rnd());
	put8(0x308978 + 255, below(3) ? 0 : rnd());
	in.ecx = from;
	in.eax = to_anywhere();
	put32(STACK + 4, step);
	covers(in.eax, step, size, size);
}
static void do_002461BB(void) { to_bytes(16); check(plain_002461BB, neon_002461BB); }
static void do_002462E7(void) { to_bytes(8); check(plain_002462E7, neon_002462E7); }

static void do_001C1A07(void) {
	const uint32_t y = FROM + below(16), u = FROM + 0x1000 + below(16), v = FROM + 0x2000 + below(16);
	const uint32_t to = TO + (below(3) ? below(4) * 4 : below(16));
	const int words = below(4) ? 1 + below(80) : below(2) ? 320 : 1 + below(700), kind = below(6);
	for (int i = 0; i < words * 2 + 4; i += 4) {
		put32(y + i, kind == 0 ? 0 : kind == 1 ? 0xFFFFFFFF : rnd());
		put32(u + i / 2, kind == 0 ? 0 : kind == 1 ? 0xFFFFFFFF : rnd());
		put32(v + i / 2, kind == 0 ? 0 : kind == 1 ? 0xFFFFFFFF : rnd());
	}
	put32(STACK + 4, y);
	put32(STACK + 8, u);
	put32(STACK + 12, v);
	put32(STACK + 16, to);
	put32(STACK + 20, to + words * 4);
	covers(to, 0, 1, words * 4);
	check(plain_001C1A07, neon_001C1A07);
}

void _start(void) {
	const uint32_t count = 200000;
	uint32_t all = 0;
	for (uint32_t i = 0; i < WINDOW_SIZE; i += 4)
		put32(WINDOW + i, rnd());
	// The table as the game leaves it
	for (int i = 0; i < 512; i++)
		put8(0x308978 + i, i < 128 ? i + 128 : i < 256 ? 255 : i < 384 ? 0 : i - 384);
#define RUN(n) { const uint32_t before = differences; \
		for (uint32_t i = 0; i < count; i++) do_##n(); \
		say(#n "  "); num(count); say(" cases, "); num(differences - before); say(" different\n"); all += count; }
	SUBJECTS(RUN)
	num(all); say(" cases as ARM code, "); num(differences); say(" differences\n");
	sys(1, differences != 0, 0, 0);
	for (;;);
}
