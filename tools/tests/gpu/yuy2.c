// The NEON YUY2 row against the plain conversion, as real ARM code (qemu)
#include <stdint.h>
#include <stddef.h>
#include <arm_neon.h>
static int sys(int nr, int a, int b, int c)
{
	register int r7 __asm__("r7") = nr, r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c;
	__asm__ volatile("svc 0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2) : "memory");
	return r0;
}
static void say(const char *s) { int n = 0; while (s[n]) n++; sys(4, 1, (int)s, n); }
static void num(uint32_t v) { char b[12]; int i = 11; b[i] = 0; do b[--i] = '0' + v % 10; while (v /= 10); say(b + i); }
#include "yuy2.inc"
static uint32_t seed = 777;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }
static uint8_t in[4 * 64 + 8];
static uint32_t out[80];

void _start(void)
{
	uint32_t bad = 0, cases = 400000, px = 0;
	for (uint32_t t = 0; t < cases; t++) {
		uint32_t w = (rnd() & 7) ? 32 : 2 + 2 * (rnd() % 31), how = rnd() % 5, off = rnd() & 3;
		for (uint32_t i = 0; i < w * 2 + 4; i++)
			in[i] = how == 0 ? 0 : how == 1 ? 255 : how == 2 ? (rnd() & 1 ? 0 : 255) : rnd();
		out[w] = 0xDEADBEEF;
		yuy2_row_neon(in + off, out, w);
		for (uint32_t u = 0; u < w; u++, px++) {
			const uint8_t *g = in + off + (size_t)(u & ~1u) * 2;
			int c = (int)g[(u & 1u) ? 2 : 0] - 16, cu = (int)g[1] - 128, cv = (int)g[3] - 128;
			int r = (298 * c + 409 * cv + 128) >> 8, gg = (298 * c - 100 * cu - 208 * cv + 128) >> 8, b = (298 * c + 516 * cu + 128) >> 8;
			r = r < 0 ? 0 : r > 255 ? 255 : r; gg = gg < 0 ? 0 : gg > 255 ? 255 : gg; b = b < 0 ? 0 : b > 255 ? 255 : b;
			uint32_t argb = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)gg << 8) | (uint32_t)b;
			bad += out[u] != ((argb & 0xFF00FF00u) | ((argb >> 16) & 0xFFu) | ((argb & 0xFFu) << 16));
		}
		bad += out[w] != 0xDEADBEEF;
	}
	num(px); say(" texels, "); num(bad); say(" different\n");
	sys(1, bad != 0, 0, 0);
	for (;;);
}
