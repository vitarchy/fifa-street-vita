/* test.c -- src/d3d.c against the translated code it replaces
 *
 * Two copies of the guest's memory start equal. Every turn gives both the same random call: the
 * original runs on one, ours on the other, and then registers and memory must match. State is never
 * reset, so the pushbuffer wraps, references run out and dirty flags pile up as in the game.
 * What the original leaves below the stack pointer, mmx and xmm registers do not count.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "recomp_types.h"

#define RAM 0x4000000u
#define DEV 0x2612E0u
#define RING 0x80500000u
#define RING_SIZE 0x20000u
#define RECORD 0x80540000u
#define NV 0x1000000u
#define USER 0x1800000u
#define SEMAPHORE 0x1900000u
#define BUFFERS 0x400000u
#define TEXTURES 0x401000u
#define OBJECTS 0x402000u
#define PIXEL 0x404000u
#define VERTEX 0x410000u
#define DATA 0x430000u
#define STACK 0x700000u

RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp, g_seh_ebp;
RECOMP_TLS int g_df;
RECOMP_TLS uint64_t g_mm0, g_mm1, g_mm2, g_mm3, g_mm4, g_mm5, g_mm6, g_mm7;
RECOMP_TLS RecompXmm g_xmm0;
uintptr_t g_xbox_bias[256];
extern int d3d_index_ref;
int nv2a_pb_idxref_ok(void) { return 1; }
struct file file = { 2, 0x1F80 }, *g_recomp_ctx = &file;

#define EACH(X) X(0025CBB0) X(00254C60) X(00254D40) X(00254BB0) X(00254B50) X(001A0790) X(002579F0) \
	X(00254D80) X(001A07D0) X(002538A0) X(00254E10) X(0025DF60) X(0025E160) X(002520F0)
#define DECLARE(f) void old_##f(void); void sub_##f(void);
EACH(DECLARE)
#define ENTRY(f) { #f, old_##f, sub_##f },
static const struct { const char *name; void (*old)(void), (*new)(void); } functions[] = { EACH(ENTRY) };
#define FUNCTIONS (int)(sizeof(functions) / sizeof(functions[0]))

static uint8_t *ram[2];
static uint32_t trail[2][64], steps[2], calls[5];
static int side;

static uint64_t seed = 88172645463325252ull;
static uint32_t rnd(void) {
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return (uint32_t)(seed >> 16);
}
static uint32_t below(uint32_t n) { return rnd() % n; }
static int chance(uint32_t n) { return !below(n); }

static void use(int s) {
	side = s;
	for (int i = 0; i < 4; i++) {
		g_xbox_bias[i] = (uintptr_t)ram[s];
		g_xbox_bias[0x80 + i] = (uintptr_t)ram[s] - 0x80000000u;
	}
}

static void set(uint32_t address, uint32_t value) {
	for (int s = 0; s < 2; s++)
		memcpy(ram[s] + (address & 0x3FFFFFF), &value, 4);
}
static uint32_t get(uint32_t address) {
	uint32_t v;
	memcpy(&v, ram[0] + (address & 0x3FFFFFF), 4);
	return v;
}
static void fill(uint32_t address, uint32_t bytes) {
	for (uint32_t i = 0; i < bytes; i += 4)
		set(address + i, rnd());
}

// Functions neither side has here: they note their arguments and leave rubbish in the scratch registers
static void note(int which, int arguments) {
	uint32_t mix = 0x9E3779B9u * (which + 1);
	calls[which] += side;
	for (int i = 0; i <= arguments; i++) {
		uint32_t v = i ? MEM32(g_esp + i * 4) : which;
		mix = (mix ^ v) * 0x01000193u;
		trail[side][steps[side]++ & 63] = v;
	}
	g_eax = mix;
	g_ecx = mix * 3;
	g_edx = mix * 7;
	g_esp += 4 + arguments * 4;
}

// D3D_BlockOnTime: the GPU is always up to date
void sub_00251E30(void) { note(0, 2); }

// Frees a resource. Here it comes back with new references
void sub_00257BE0(void) {
	MEM32(MEM32(g_esp + 4)) += 0x80000 * 3;
	note(1, 1);
}

void sub_00254650(void) { note(2, 2); }

// The lazy flush: puts some words and clears the flags, sometimes leaving a new shader
void sub_00257970(void) {
	uint32_t dirty = MEM32(0x260E38), put = MEM32(DEV);
	for (uint32_t i = 0; i < (dirty >> 8 & 7); i++, put += 4)
		MEM32(put) = dirty + i;
	MEM32(DEV) = put;
	MEM32(0x260E38) = dirty & 0xC0000070;
	if ((dirty & 0x3000) == 0x3000)
		MEM32(DEV + 0x20) = dirty >> 20 & 3;
	note(3, 0);
}

static void compare(const char *name, long turn, uint32_t from, uint32_t to) {
	if (!memcmp(ram[0] + from, ram[1] + from, to - from))
		return;
	int shown = 0;
	for (uint32_t i = from; i < to && shown < 12; i += 4) {
		uint32_t a, b;
		memcpy(&a, ram[0] + i, 4);
		memcpy(&b, ram[1] + i, 4);
		if (a != b && ++shown)
			printf("turn %ld, %s: memory %08X original %08X ours %08X\n", turn, name, i, a, b);
	}
	exit(1);
}

static void setup(void) {
	static const uint32_t constants[] = { 0x3F800000, 0x3F800000, 0x3F800000, 0x3F800000, 0x437F0000, 0x437F0000, 0x437F0000, 0x437F0000 };
	fill(0x260000, 0x4000);
	fill(DATA, 0x20000);
	for (int i = 0; i < 16; i++) {
		set(0x2CEB50 + i, 0);
		set(0x2DBE30 + i * 4, 0x11111111u * i);
	}
	for (int s = 0; s < 2; s++)
		for (int i = 0; i < 32; i++)
			ram[s][0x2CEB50 + i] = i < 16 ? i : (i * 7) & 15;
	for (int i = 0; i < 8; i++)
		set(0x2DBE10 + i * 4, constants[i]);
	set(0x2F3B28, 0x12345678);
	set(0x2612D8, DEV);
	set(0x263A88, 0x2000);
	set(0x263A8C, RING_SIZE);
	set(DEV, RING);
	set(DEV + 4, RING + 0x2000 - 0x204);
	set(DEV + 0x24, RING);
	set(DEV + 0x28, RING + RING_SIZE);
	set(DEV + 0x2C, 1000);
	set(DEV + 0x30, SEMAPHORE);
	set(DEV + 0x34, 0);
	set(DEV + 0x38, 0x3F);
	set(DEV + 0x40, 0);
	set(DEV + 0x44, RING_SIZE);
	set(DEV + 0x48, 0x480000);
	set(DEV + 0x5C, RING);
	set(DEV + 0x60, 0);
	set(DEV + 0x764, 0x403000);
	set(0x403004, RECORD);
	set(DEV + 0x934, NV);
	set(DEV + 0x1C28, NV);
	for (int i = 0; i < 16; i++) {
		set(BUFFERS + i * 32, 0x01000000 + (i & 1) + (1 + below(3)) * 0x80000);
		set(BUFFERS + i * 32 + 4, rnd() & 0x3FFFFFF);
		set(TEXTURES + i * 32, 0x04000000 + (i & 1) + (1 + below(3)) * 0x80000);
		set(0x263798 + i * 12, below(64));
		set(0x2637A0 + i * 12, chance(3) ? 0 : BUFFERS + below(16) * 32);
	}
	for (int i = 0; i < 4; i++)
		set(DEV + 0xF88 + i * 4, 0);
	set(DEV + 0x784, PIXEL);
	set(DEV + 0x794, VERTEX);
	for (int i = 0; i < 8; i++) {
		set(PIXEL + i * 0x200 + 8, PIXEL + i * 0x200 + 0x40);
		fill(PIXEL + i * 0x200 + 0x40, 0xF0);
		fill(VERTEX + i * 0x1000, 0x1000);
		set(VERTEX + i * 0x1000 + 4, below(2) * 0x10 + below(2));
		set(VERTEX + i * 0x1000 + 12, i ? below(620) : 0);
		if (i & 1)
			set(PIXEL + i * 0x200 + 0x60, 0), set(PIXEL + i * 0x200 + 0x64, 0);
	}
}

// The next release of this one is its last
static void last(uint32_t resource) {
	if (resource && chance(6))
		set(resource, (get(resource) & 0xFF870000) | 0x80000);
}

static uint32_t rough(uint32_t address) { return chance(3) ? address + below(4) : address; }

// Arguments and state for the next call
static void prepare(int which) {
	static const uint32_t lazy[] = { 0, 0, 0, 0x40, 0x70, 0x10, 0x4000, 0x4840, 0x70 + 0x200, 0x40000000, 0x40000040, 0x3010 };
	static const uint32_t formats[] = { 0x2A00, 0x2B00, 0x3000, 0x3100, 0x3200, 0x2900, 0, 0x600 };
	uint32_t a[4] = { rnd(), rnd(), rnd(), rnd() }, put = get(DEV);
	const char *name = functions[which].name;
#define IS(f) !strcmp(name, f)

	set(DEV + 8, (rnd() & 0x100C8) | (chance(4) ? 0x10 : 0) | (chance(6) ? 0x1000 : 0) | (chance(20) ? 0x2000 : 0) | (chance(5) ? 0x800 : 0));
	if (chance(40)) {
		// Recording a pushbuffer object: room is made by starting over
		set(DEV + 8, get(DEV + 8) | 4);
		set(DEV, RECORD + below(0x400) * 4);
		set(DEV + 4, RECORD + 0x1000);
	} else if (put >= RECORD) {
		set(DEV, RING);
		set(DEV + 4, RING + 0x2000 - 0x204);
	}
	put = get(DEV);
	set(DEV + 0x1C20, USER);
	// Now and then the GPU is behind, somewhere in the ring
	set(USER + 0x44, (chance(10) ? RING + below(RING_SIZE / 4) * 4 : put) & 0xFFFFFFF);
	set(NV + 0x400B10, rnd() & 0xFFF);
	set(0x260E38, chance(3) ? rnd() : lazy[below(12)]);
	if (chance(3))
		set(DEV + 0x20, get(DEV + 0x1C));
	if (chance(5))
		set(DEV + 0x1C, chance(2) ? 0 : below(5000));
	if (chance(20))
		set(DEV + 0x788, 0);
	set(DEV + 0x794, VERTEX + below(8) * 0x1000);
	uint32_t shader = get(DEV + 0x794);
	for (int i = 0; i < 16; i++) {
		set(shader + 0x14 + i * 16, below(chance(2) ? 1 : 16));
		set(shader + 0x18 + i * 16, below(64));
		set(shader + 0x1C + i * 16, chance(2) ? 2 : below(128));
	}

	if (IS("0025CBB0")) {
		a[1] = chance(3) ? below(80) : chance(3) ? 0x3FE * below(8) + below(140) : below(6000);
		a[2] = rough(DATA + below(0x2000) * 2);
	} else if (IS("00254C60") || IS("00254D40")) {
		a[0] = chance(3) ? below(80) : chance(8) ? 0 : 4 * below(120);
		g_ecx = below(192 - (a[0] + 3) / 4);
		g_edx = chance(20) ? 0x260220 + below(700) * 4 : rough(DATA + below(0x4000) * 4);
	} else if (IS("00254BB0") || IS("00254B50")) {
		g_ecx = below(188);
		g_edx = chance(20) ? 0x260220 + below(700) * 4 : rough(DATA + below(0x4000) * 4);
	} else if (IS("001A0790")) {
		a[2] = chance(3) ? 1 : chance(3) ? 4 : below(90);
		a[0] = below(96 - a[2]) - (chance(2) ? 0x60 : 0);
		a[1] = rough(DATA + below(0x4000) * 4);
	} else if (IS("002579F0")) {
		g_ecx = DEV;
		a[0] = chance(3) ? get(DEV + 0x20) : chance(2) ? 0 : below(5000);
	} else if (IS("00254D80")) {
		a[0] = below(16);
		a[1] = chance(6) ? 0 : BUFFERS + below(16) * 32;
		a[2] = chance(2) ? get(0x263798 + a[0] * 12) : below(64);
		last(get(0x2637A0 + a[0] * 12));
	} else if (IS("001A07D0")) {
		a[0] = below(16);
		a[1] = OBJECTS + below(8) * 16;
		set(a[1], chance(8) ? 0 : BUFFERS + below(16) * 32);
		set(a[1] + 8, below(3) * 16);
		if (chance(3))
			set(0x2F4A60 + a[0] * 4, get(a[1])), set(0x2F4AA0 + a[0] * 4, get(a[1] + 8));
		last(get(0x2637A0 + a[0] * 12));
	} else if (IS("002538A0")) {
		a[0] = below(4);
		a[1] = chance(5) ? 0 : TEXTURES + below(16) * 32;
		last(get(DEV + 0xF88 + a[0] * 4));
		if (a[1]) {
			set(a[1] + 4, rnd());
			set(a[1] + 12, (rnd() & 0xFFFF20FF) | formats[below(8)] | (chance(3) ? 0x2000 : 0));
			set(a[1] + 16, chance(3) ? rnd() : 0);
			if (chance(3))
				set(DEV + 0xC + a[0] * 4, get(a[1] + 12) & 0x20F4);
		}
	} else if (IS("00254E10"))
		a[0] = VERTEX + below(8) * 0x1000 + 1;
	else if (IS("0025DF60"))
		a[0] = chance(4) ? 0 : PIXEL + below(8) * 0x200;
	else if (IS("0025E160")) {
		if (!get(DEV + 0x784))
			set(DEV + 0x784, PIXEL + 0x200);
		a[2] = below(5);
		a[0] = below(17 - a[2]);
		a[1] = rough(DATA + 0x1F000 + below(200) * 4);
		static const float some[] = { 0, -0.f, 1, 2, -3, 0.5f, 0.00196f, 0.998f, __builtin_nanf(""), __builtin_inff() };
		for (int i = 0; i < 16; i++) {
			float f = chance(2) ? some[below(10)] : (rnd() & 0xFFFFFF) / 16777216.f;
			uint32_t bits;
			memcpy(&bits, &f, 4);
			set(a[1] + i * 4, bits);
		}
	} else if (IS("002520F0"))
		a[0] = below(chance(4) ? 0xA00 : 0x210);
	for (int i = 0; i < 4; i++)
		set(g_esp + 4 + i * 4, a[i]);
}

// What the graphics thread makes of a draw: the primitive and its indices, wherever they are
static uint32_t decode(uint32_t from, uint32_t to, uint16_t *indices, uint32_t *primitive) {
	uint32_t n = 0, w;
	int open = 0;
	while (from != to) {
		w = MEM32(from);
		if ((w & 3) == 1) {
			from = 0x80000000 | (w & ~3u);
			continue;
		}
		uint32_t count = w >> 18 & 0x7FF, method = w & 0xFFFC;
		from += 4;
		if (method == 0x17FC && MEM32(from)) {
			*primitive = MEM32(from);
			open = 1;
		} else if (method == 0x17FC)
			return n;
		else if (open && method == 0x1800)
			for (uint32_t i = 0; i < count * 2; i++)
				indices[n++] = MEM16(from + i * 2);
		else if (open && method == 0x1808)
			indices[n++] = MEM32(from);
		else if (open && method == 0xFFF8)
			for (uint32_t i = 0; i < MEM32(from + 4); i++)
				indices[n++] = MEM16(MEM32(from) + i * 2);
		from += count * 4;
	}
	return 0xFFFFFFFF;
}

// D3D_INDEX_REF: the draw must decode to the same thing. It takes less room, so the rest may differ
static int references(long turns) {
	static uint16_t indices[2][8192];
	d3d_index_ref = 1;
	for (long turn = 0; turn < turns; turn++) {
		uint32_t n[2], primitive[2], left[2];
		g_ebp = g_seh_ebp = STACK + 0xC000;
		uint32_t esp = g_esp = STACK + 0x8000;
		prepare(0);
		set(esp + 4, 1 + below(10));
		set(DEV + 8, get(DEV + 8) & ~0x1004u);
		if (get(DEV) >= RECORD)
			set(DEV, RING), set(DEV + 4, RING + 0x2000 - 0x204);
		// A flush that puts nothing, so that the walk only meets whole commands
		set(0x260E38, get(0x260E38) & 0x70);
		uint32_t from = get(DEV);
		set(USER + 0x44, from & 0xFFFFFFF);
		for (int s = 0; s < 2; s++) {
			use(s);
			g_esp = esp;
			functions[0].new();
			d3d_index_ref = 0;
			n[s] = decode(from, MEM32(DEV), indices[s], &primitive[s]);
			left[s] = g_esp;
		}
		d3d_index_ref = 1;
		if (left[0] != left[1] || primitive[0] != primitive[1] || memcmp(indices[0], indices[1], n[0] * 2)
				|| n[0] != get(esp + 8)) {
			printf("by reference, turn %ld: %u and %u indices of %u\n", turn, n[0], n[1], get(esp + 8));
			return 1;
		}
		memcpy(ram[0] + 0x260000, ram[1] + 0x260000, 0x4000);
		memcpy(ram[0] + 0x500000, ram[1] + 0x500000, 0x50000);
	}
	printf("%ld draws by reference decode to the same\n", turns);
	return 0;
}

int main(int argc, char **argv) {
	long turns = argc > 1 ? atol(argv[1]) : 1000000, wraps = 0;
	if (argc > 2)
		seed ^= strtoull(argv[2], NULL, 0) * 0x9E3779B97F4A7C15ull;
	for (int s = 0; s < 2; s++)
		ram[s] = mmap(NULL, RAM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	setup();
	d3d_index_ref = 0;

	for (long turn = 0; turn < turns; turn++) {
		int which = chance(3) ? 0 : below(FUNCTIONS);
		uint32_t before = get(DEV);
		g_eax = rnd(), g_ecx = rnd(), g_edx = rnd(), g_ebx = rnd(), g_esi = rnd(), g_edi = rnd();
		g_ebp = g_seh_ebp = STACK + 0xC000 + below(64) * 4;
		// A tail call leaves only the second one up to date. These two are never reached by one
		if (which && strcmp(functions[which].name, "0025E160") && chance(8))
			g_ebp = rnd();
		g_esp = STACK + 0x8000 + below(64) * 4;
		prepare(which);
		uint32_t r[9] = { g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp, g_seh_ebp };
		memset(steps, 0, sizeof(steps));

		use(0);
		functions[which].old();
		uint32_t left[9] = { g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp, g_seh_ebp };
		g_eax = r[0], g_ecx = r[1], g_edx = r[2], g_esp = r[3], g_ebx = r[4], g_esi = r[5], g_edi = r[6], g_ebp = r[7], g_seh_ebp = r[8];
		use(1);
		functions[which].new();
		uint32_t right[9] = { g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp, g_seh_ebp };

		static const char *const names[] = { "eax", "ecx", "edx", "esp", "ebx", "esi", "edi", "ebp", "seh_ebp" };
		int bad = steps[0] != steps[1] || memcmp(trail[0], trail[1], sizeof(trail[0]));
		if (bad)
			printf("turn %ld, %s: not the same calls (%u and %u words)\n", turn, functions[which].name, steps[0], steps[1]);
		for (int i = 0; i < 9; i++)
			if (left[i] != right[i] && ++bad)
				printf("turn %ld, %s: %s original %08X ours %08X\n", turn, functions[which].name, names[i], left[i], right[i]);
		for (int s = 0; s < 2; s++)
			memset(ram[s] + STACK, 0, left[3] - STACK);
		compare(functions[which].name, turn, 0x260000, 0x264000);
		compare(functions[which].name, turn, 0x2F4000, 0x2F5000);
		compare(functions[which].name, turn, 0x400000, 0x450000);
		compare(functions[which].name, turn, 0x480000, 0x481000);
		compare(functions[which].name, turn, 0x500000, 0x550000);
		compare(functions[which].name, turn, STACK, STACK + 0x10000);
		if (turn % 20000 == 0 || turn == turns - 1)
			compare(functions[which].name, turn, 0, RAM);
		if (bad)
			return 1;
		wraps += get(DEV) < before && before < RECORD;
	}
	printf("%ld calls equal. The pushbuffer wrapped %ld times; waits %u, frees %u, shader loads %u, state flushes %u\n",
		turns, wraps, calls[0], calls[1], calls[2], calls[3]);
	return references(turns / 10);
}
