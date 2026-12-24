// The NEON constant loader against the plain one, run as real ARM code (qemu)
#include <stdint.h>
#include <arm_neon.h>
#define NV2A_VSH_CONSTANTS 192
#define N NV2A_VSH_CONSTANTS

void *memcpy(void *d, const void *s, unsigned n) { char *a = d; const char *b = s; while (n--) { *a++ = *b++; __asm__ volatile(""); } return d; }
void *memset(void *d, int c, unsigned n) { char *a = d; while (n--) { *a++ = c; __asm__ volatile(""); } return d; }
void __aeabi_memcpy(void *d, const void *s, unsigned n) { memcpy(d, s, n); }
void __aeabi_memclr8(void *d, unsigned n) { memset(d, 0, n); }

static int sys(int nr, int a, int b, int c)
{
	register int r7 __asm__("r7") = nr, r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c;
	__asm__ volatile("svc 0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2) : "memory");
	return r0;
}
static void say(const char *s) { int n = 0; while (s[n]) n++; sys(4, 1, (int)s, n); }
static void num(uint32_t v) { char b[12]; int i = 11; b[i] = 0; do b[--i] = '0' + v % 10; while (v /= 10); say(b + i); }

static float s_const[N][4] __attribute__((aligned(16)));
static uint32_t s_cblk_gen[N / 8];
#include "loader.inc"

static uint32_t seed = 12345;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }

static uint32_t c1[N][4], g1[N / 8], run[N * 4 + 4];
static uint32_t plain(uint32_t first, const uint32_t *src, uint32_t n, uint32_t gen)
{
	uint32_t any = 0;
	for (uint32_t c = 0; c < n; c++, src += 4)
		if (c1[first + c][0] != src[0] || c1[first + c][1] != src[1] || c1[first + c][2] != src[2] || c1[first + c][3] != src[3]) {
			for (int i = 0; i < 4; i++) c1[first + c][i] = src[i];
			g1[(first + c) >> 3] = gen;
			any = 1;
		}
	return any;
}

void _start(void)
{
	uint32_t bad = 0, same = 0, cases = 300000;
	for (uint32_t t = 0; t < cases; t++) {
		uint32_t first = rnd() % N, n = 1 + rnd() % (rnd() & 3 ? 12 : N), how = rnd() % 4;
		if (n > N - first) n = N - first;
		uint32_t *w = run + (rnd() & 3);        // the pushbuffer is only aligned to a word
		for (uint32_t i = 0; i < n * 4; i++)
			w[i] = how == 0 ? rnd() : c1[first + i / 4][i % 4];
		if (how == 1) w[rnd() % (n * 4)] ^= 1u << (rnd() & 31);      // one bit; -0 and NaN are only bits here
		if (how == 2) w[rnd() % (n * 4)] = rnd() & 1 ? 0x80000000u : 0x7FC00000u;
		uint32_t a = plain(first, w, n, t + 1), b = consts_load_neon(first, w, n, t + 1), wrong = a != b;
		same += !a;
		for (int i = 0; i < N * 4; i++) wrong |= ((uint32_t *)s_const)[i] != ((uint32_t *)c1)[i];
		for (int i = 0; i < N / 8; i++) wrong |= s_cblk_gen[i] != g1[i];
		bad += wrong;
	}
	num(cases); say(" runs, "); num(same); say(" unchanged, "); num(bad); say(" different\n");
	sys(1, bad != 0, 0, 0);
	for (;;);
}
