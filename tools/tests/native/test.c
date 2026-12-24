/* test.c -- native.c against the translated functions it replaces
 *
 * Two copies of guest memory start equal. Each side runs on its own with the same random
 * input; memory, registers and the calls made to other functions must come out the same.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "recomp_types.h"

#define SIZE 0x4000000u
#define DATA 0x260000u // the title's own data, from the XBE
#define HEAP 0x400000u
#define HEAP_SIZE 0x40000u
#define STACK 0x500000u
#define STACK_SIZE 0x8000u

/* ---- What the runtime gives ---- */

RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp, g_fs_base, g_seh_ebp;
static struct pc_context context;
struct pc_context *g_recomp_ctx = &context;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top, g_df, g_fp_cmp;
RECOMP_TLS uint16_t g_fp_control_word, g_fp_cc;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3, g_xmm4, g_xmm5, g_xmm6, g_xmm7;
uintptr_t g_xbox_bias[256];
ptrdiff_t g_xbox_mem_offset;
int g_force_return;
uint32_t g_xbox_code_lo, g_xbox_code_hi;
volatile uint32_t g_icall_trace[ICALL_TRACE_SIZE], g_icall_trace_idx;
volatile uint64_t g_icall_count;
const uint32_t g_flat_base = 0x11000, g_flat_span = 0x250000;
void (*g_flat_static[0x250000])(void);
void (**g_flat_table)(void) = g_flat_static;
recomp_func_t recomp_lookup(uint32_t va) { return 0; }
recomp_func_t recomp_lookup_manual(uint32_t va) { return 0; }
recomp_func_t recomp_lookup_kernel(uint32_t va) { return 0; }
void recomp_icall_fail_log(uint32_t va) { }
void recomp_icall_not_code_log(uint32_t va) { }
void recomp_icall_not_code_site(uint32_t va, uint32_t site, uint32_t sp) { }

/* ---- Random input ---- */

static uint64_t state = 1;
static uint32_t rnd(void) {
	state ^= state << 13;
	state ^= state >> 7;
	state ^= state << 17;
	return (uint32_t)(state >> 16);
}
static uint32_t below(uint32_t n) { return rnd() % n; }
static int strange; // one value in this many is a special one; 0, none
static uint32_t bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint32_t number(void) {
	static const uint32_t special[] = { 0, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7FC00000,
		0xFFC12345, 0x7F7FFFFF, 0x00000001, 0x80000001, 0x00800000, 0x4F000000, 0xCF000000, 0x5F000000, 0x7FA00000 };
	if (strange && !below(strange))
		return special[below(16)];
	switch (below(4)) {
	case 0: return bits(((int)below(2001) - 1000) / 1000.0f);
	case 1: return bits(((int)rnd()) * 0x1p-31f);
	case 2: return bits(((int)rnd()) * 0x1p-20f);
	default: return (rnd() & 0x807FFFFF) | (0x70 + below(0x20)) << 23;
	}
}

/* ---- Two memories ---- */

static uint8_t *memory[2];
static void side(int n) {
	for (int i = 0; i < 4; i++)
		g_xbox_bias[i] = (uintptr_t)memory[n];
}
static void put32(uint32_t a, uint32_t v) { memcpy(memory[0] + a, &v, 4); memcpy(memory[1] + a, &v, 4); }
static void put16(uint32_t a, uint32_t v) { memcpy(memory[0] + a, &v, 2); memcpy(memory[1] + a, &v, 2); }
static void put8(uint32_t a, uint32_t v) { memory[0][a] = memory[1][a] = v; }
static uint32_t get32(uint32_t a) { uint32_t v; memcpy(&v, memory[0] + a, 4); return v; }
// Doubling these must not overflow: native.c multiplies in another order
static void halve(uint32_t a, int n) { while (n--) { if ((get32(a) & 0x7FFFFFFF) == 0x7F7FFFFF) put32(a, 0x7E000000); a += 4; } }
static void numbers(uint32_t a, int n) { while (n--) put32(a, number()), a += 4; }
static void noise(uint32_t a, int n) { while (n--) put32(a, rnd()), a += 4; }

unsigned int sceKernelGetProcessTimeLow(void) { return 0; }
int d3d_positions(uint32_t *address, uint32_t *stride, uint32_t *format) { return 0; }

/* ---- Functions called: they note what they got and leave garbage in the volatile registers ---- */

static uint64_t trail;
static uint32_t calls, garbage;
static void note(uint32_t v) { trail = (trail ^ v) * 0x100000001B3ull + 7; }
static int nan32(uint32_t v) { return (v << 1) > 0xFF000000u; }
static void note_value(uint32_t v) { note(nan32(v) ? 0x7FC00000 : v); }
static uint32_t junk(void) { garbage = garbage * 1664525 + 1013904223; return garbage ^ garbage >> 13; }
static void stub(uint32_t id, int arguments, int popped) {
	calls++;
	note(id);
	for (int i = 1; i <= arguments; i++)
		note(MEM32(g_esp + i * 4));
	// 1, 2, 3 and 6 are called with a frame native.c does not make; they only save it
	if (id > 3 && id != 6) {
		note(g_ebx);
		note(g_ebp);
		note(g_seh_ebp);
	}
	note(g_fp_control_word);
	g_esp += 4 + popped;
	g_eax = junk();
	g_ecx = junk();
	g_edx = junk();
}
#define STUB(name, arguments, popped) void name(void) { stub(__LINE__, arguments, popped); }
STUB(sub_001A07D0, 2, 0)
STUB(sub_001B1F70, 3, 12)
STUB(sub_002514E0, 1, 4)
STUB(sub_002538A0, 2, 8)
STUB(sub_00253A50, 2, 8)
STUB(sub_00250A70, 3, 12)
STUB(sub_00255180, 1, 4)
STUB(sub_00257970, 0, 0)
STUB(sub_0025CF40, 0, 0)
STUB(sub_0025DF60, 1, 4)
// No room for the next command: from the start again
void sub_002520E0(void) {
	stub(1, 0, 0);
	const uint32_t device = MEM32(0x2612D8);
	g_eax = MEM32(device) = MEM32(device + 12);
}
// Plain samples: moves on as the real one does
void sub_0018B1A0(void) {
	const uint32_t d = MEM32(g_esp + 4);
	MEM32(d + 4) = MEM32(d + 8);
	MEM32(d + 12) += 61;
	MEM32(d + 16) += 112;
	stub(1, 1, 0);
	g_ebx = junk();
}
// A sound source: how many samples, or none
static void source_stub(void) {
	const uint32_t to = MEM32(g_esp + 12);
	for (int i = 0; i < 8; i++)
		MEM32(to + i * 4) ^= 0x100;
	const int n = (int)MEM32(g_esp + 4 * 5) - 8;
	stub(1, 5, 0);
	g_eax = n;
}
void sub_001A0790(void) {
	uint32_t from = MEM32(g_esp + 8);
	int n = (int)MEM32(g_esp + 12);
	for (int i = 0; i < n * 4 && i < 4096; i++)
		note_value(MEM32(from + i * 4));
	stub(1, 3, 0);
}
// The error handlers leave a value and give back the control word
static void error_stub(uint32_t id, int arguments, int control) {
	uint16_t back = MEM16(g_esp + control);
	for (int i = 0; i < arguments; i++)
		note(MEM32(g_esp + 4 + i * 4));
	stub(id, 1, 0);
	g_fp_control_word = back;
	g_fp_top = (g_fp_top + 7) & 7;
	g_fp_stack[g_fp_top] = 1234.5;
}
void sub_0023D804(void) { error_stub(2, 4, 16); }
void sub_0023D857(void) { error_stub(3, 7, 28); }
// Drawing commands: some move the position and the arguments
static void command_stub(void) {
	stub(4, 0, 0);
	MEM32(0x2F347C) += 8;
}
static void moving_stub(void) {
	stub(5, 0, 0);
	MEM32(0x2F347C) += 16;
	MEM32(0x2F3480) += 4;
}
static void product_stub(void) {
	uint32_t to = MEM32(g_esp + 4);
	for (int i = 0; i < 16; i++)
		note_value(MEM32(to + i * 4));
	MEM32(to) = 0x40000000;
	stub(6, 3, 0);
}

/* ---- Running and comparing ---- */

#define SUBJECTS(X) X(00015B70) X(00014FF0) X(00122BE0) X(0019BEF0) X(001A5C20) X(0019E530) X(00161416) X(001A7810) X(00161514) X(001A2C80) X(001A4F70) X(001A0440) X(0018E6A0) X(00194990) \
	X(001B2570) X(00024B40) X(00239EA0) X(0023D8F7) X(00239B47) \
	X(00188FE0) X(0018B350) X(00180C10) X(00181690) X(00014150) \
	X(00246930) X(00246086) X(002460DB) X(0024614B) X(002461BB) X(002462E7) X(00246A95) X(001C1A07)
#define DECLARE(n) extern void orig_##n(void); extern void sub_##n(void);
SUBJECTS(DECLARE)
extern void orig_001A0140(void), orig_0019F670(void), orig_0019F680(void), orig_0019F690(void), orig_0019F820(void);
extern void orig_00245E61(void);

struct registers {
	uint32_t eax, ecx, edx, esp, ebx, esi, edi, ebp, seh_ebp;
	int top;
	uint16_t control;
	double stack[8];
};
static void load(const struct registers *r) {
	g_eax = r->eax; g_ecx = r->ecx; g_edx = r->edx; g_esp = r->esp; g_ebx = r->ebx; g_esi = r->esi; g_edi = r->edi;
	g_ebp = r->ebp; g_seh_ebp = r->seh_ebp; g_fp_top = r->top; g_fp_control_word = r->control;
	memcpy(g_fp_stack, r->stack, 64);
}
static struct registers save(void) {
	struct registers r = { g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp, g_seh_ebp, g_fp_top & 7, g_fp_control_word };
	memcpy(r.stack, g_fp_stack, 64);
	return r;
}
static struct registers in;
static uint64_t cases, called, differences, nans;
static const char *subject;

static void wrong(const char *what, uint32_t where, uint32_t a, uint32_t b) {
	// Worked out in single precision: the last figures of a unit rotation may differ
	if (!strcmp(subject, "00014150") && *what == 'm') {
		float x, y;
		memcpy(&x, &a, 4);
		memcpy(&y, &b, 4);
		if (fabsf(x - y) <= 2e-6f)
			return;
	}
	static uint64_t shown;
	static const char *last;
	differences++;
	if (last != subject)
		last = subject, shown = 0;
	if (shown++ < 6)
		printf("  %s case %llu: %s %08X original %08X native %08X\n", subject, (unsigned long long)cases, what, where, a, b);
}

static void begin(void) {
	uint32_t *r = &in.eax;
	for (int i = 0; i < 9; i++)
		r[i] = rnd();
	in.esp = STACK + STACK_SIZE - 0x400 + below(64) * 4;
	in.ebp = in.esp + 0x40 + below(16) * 4;
	in.seh_ebp = in.esp + 0x40 + below(16) * 4;
	in.top = 4 + below(4); // room for what they push
	in.control = 0x023F;
	for (int i = 0; i < 8; i++)
		in.stack[i] = (int)rnd() / 1000.0;
}
static void argument(int n, uint32_t v) { put32(in.esp + 4 + n * 4, v); }

static void compare(uint32_t from, uint32_t to) {
	if (!memcmp(memory[0] + from, memory[1] + from, to - from))
		return;
	for (uint32_t a = from; a < to; a += 4) {
		uint32_t x, y;
		memcpy(&x, memory[0] + a, 4);
		memcpy(&y, memory[1] + a, 4);
		if (x != y) {
			if (nan32(x) && nan32(y))
				nans++;
			else
				wrong("memory", a, x, y);
			memcpy(memory[1] + a, &x, 4);
		}
	}
}

static int nothing_pushed; // for those that use all of the x87's stack: what is left in it is nobody's

// Results: 1 eax, 2 edx, 4 al, 8 ecx
static void check(void (*original)(void), void (*native)(void), int results) {
	struct registers r[2];
	uint64_t t[2];
	uint32_t c[2];
	const uint32_t seed = rnd();
	for (int i = 0; i < 2; i++) {
		side(i);
		load(&in);
		trail = calls = 0;
		garbage = seed;
#define ORIGINAL(n) g_flat_static[0x##n - 0x11000] = i ? sub_##n : orig_##n;
		SUBJECTS(ORIGINAL)
		(i ? native : original)();
		r[i] = save();
		t[i] = trail;
		c[i] = calls;
	}
	cases++;
	called += c[0];
#define SAME(field) if (r[0].field != r[1].field) wrong(#field, 0, r[0].field, r[1].field)
	SAME(esp); SAME(ebx); SAME(esi); SAME(edi); SAME(ebp); SAME(seh_ebp); SAME(top); SAME(control);
	if (results & 1) SAME(eax);
	if (results & 2) SAME(edx);
	if (results & 4 && (uint8_t)r[0].eax != (uint8_t)r[1].eax) wrong("al", 0, r[0].eax, r[1].eax);
	if (results & 8) SAME(ecx);
	for (int i = nothing_pushed ? 8 : r[0].top; i < 8; i++)
		if (memcmp(&r[0].stack[i], &r[1].stack[i], 8) && !(r[0].stack[i] != r[0].stack[i] && r[1].stack[i] != r[1].stack[i]))
			wrong("x87", i, (uint32_t)(int)r[0].stack[i], (uint32_t)(int)r[1].stack[i]);
	if (c[0] != c[1]) wrong("calls", 0, c[0], c[1]);
	else if (t[0] != t[1]) wrong("call arguments", 0, (uint32_t)t[0], (uint32_t)t[1]);
	// Below the final esp there is only what the functions left behind
	const uint32_t live = r[0].esp > STACK && r[0].esp < STACK + STACK_SIZE ? r[0].esp : STACK;
	compare(live, STACK + STACK_SIZE);
	memcpy(memory[1] + STACK, memory[0] + STACK, live - STACK);
	// The original resampler's scratch, which nothing else reads
	memcpy(memory[1] + 0x2D44E0, memory[0] + 0x2D44E0, 0x50);
	compare(DATA, 0x310000);
	compare(HEAP, HEAP + HEAP_SIZE);
	side(0);
}

/* ---- Inputs for each function ---- */

static uint32_t place(uint32_t n) { return HEAP + n * 0x1000; }

static void matrices(void) {
	numbers(place(0), 48);
	argument(0, place(0) + below(3) * 64);
	argument(1, place(0) + below(3) * 64);
	argument(2, place(0) + below(3) * 64);
}
static void do_00161416(void) { matrices(); check(orig_00161416, sub_00161416, 1); }
static void do_001A7810(void) { matrices(); check(orig_001A7810, sub_001A7810, 1); }
static void do_00161514(void) { matrices(); check(orig_00161514, sub_00161514, 9); }

static void do_001A2C80(void) {
	for (int i = 0; i < 10; i++)
		argument(i, number());
	halve(in.esp + 4, 10);
	in.ecx = place(0) + below(8) * 4;
	check(orig_001A2C80, sub_001A2C80, 0);
}

static void do_001A4F70(void) {
	const int bones = (int)below(70) - 2, other = !below(4);
	in.ecx = place(0) + below(4) * 4;
	put32(in.ecx + 8, bones);
	for (int i = 0; i < bones; i++)
		put32(in.ecx + 0x1C + i * 0x70, i && below(8) ? below(i) : 0xFFFFFFFFu);
	numbers(place(8), 70 * 12 + 4);
	halve(place(8), 70 * 12 + 4);
	numbers(place(16), 70 * 16);
	noise(place(24), 3);
	argument(0, place(8) + below(4) * 4);
	argument(1, place(16));
	argument(2, below(2) ? place(24) : 0);
	put32(0x2D6670, other ? 0x00012340 : 0x001A7810);
	check(orig_001A4F70, sub_001A4F70, 0);
	put32(0x2D6670, 0x001A7810);
}

static void do_001A5C20(void) {
	const int bones = (int)below(70) - 2, other = !below(6);
	in.ecx = place(0) + below(4) * 4;
	numbers(in.ecx + 0x40, 70 * 0x70 / 4);
	put32(in.ecx + 8, bones);
	for (int i = 0; i < bones; i++)
		put32(in.ecx + 0x1C + i * 0x70, i && below(8) ? below(i) : 0xFFFFFFFFu);
	numbers(place(8), 70 * 12 + 4);
	halve(place(8), 70 * 12 + 4);
	numbers(place(16), 70 * 16);
	noise(place(24), 3);
	argument(0, place(8) + below(4) * 4);
	argument(1, place(16));
	argument(2, below(2) ? place(24) : 0);
	put32(0x2D6670, other ? 0x00012340 : 0x001A7810);
	check(orig_001A5C20, sub_001A5C20, 0);
	put32(0x2D6670, 0x001A7810);
}

// Up to 8 cells of 3 to 6 sides around their players, each side with the line through its corners
static uint32_t cells(void) {
	const uint32_t block = place(0) + below(4) * 4;
	const int count = below(30) ? 1 + below(8) : 0;
	int corners = 0, sides = 0;
	numbers(block, 0x1E40 / 4);
	for (int i = 0; i < count; i++) {
		const uint32_t cell = block + 0x1BE4 + i * 0x34;
		const int n = 3 + below(4), first = sides;
		float x[7], y[7];
		const float cx = below(400) / 10.0f - 20, cy = below(400) / 10.0f - 20;
		for (int k = 0; k < n; k++) {
			const float a = (k + below(100) / 150.0f) * 6.2831853f / n, r = 1 + below(200) / 10.0f;
			x[k] = below(12) ? cx + cosf(a) * r : -10;
			y[k] = below(12) ? cy + sinf(a) * r : 10;
			if (k && !below(12)) x[k] = x[k - 1];
			if (k && !below(12)) y[k] = y[k - 1];
		}
		x[n] = x[0];
		y[n] = y[0];
		put32(cell, below(20) ? first + below(n) : 0xFF);
		put32(cell + 4, bits(cx));
		put32(cell + 8, bits(cy));
		for (int k = 0; k < n; k++, sides++, corners++) {
			const uint32_t corner = block + corners * 16, side = block + 0x588 + sides * 0x34;
			const float p = y[k + 1] - y[k], q = x[k] - x[k + 1];
			put32(corner + 4, below(200) ? bits(x[k]) : number());
			put32(corner + 8, below(200) ? bits(y[k]) : number());
			put32(corner + 12, sides);
			put32(side, corners);
			put32(side + 4, first + (k + 1) % n);
			put32(side + 8, i);
			put32(side + 12, first + (k + 1) % n);
			put32(side + 16, first + (k + n - 1) % n);
			put32(side + 20, 0xFF);
			put32(side + 24, below(200) ? bits(p) : number());
			put32(side + 28, below(200) ? bits(q) : number());
			put32(side + 32, below(200) ? bits(p * x[k] + q * y[k]) : number());
		}
	}
	put32(block, corners);
	put32(block + 0x584, below(3) ? sides : below(110));
	put32(block + 0x1BE0, count);
	put32(block + 0x1E38, block + 0x588 + sides * 0x34);
	for (int i = sides; i < 110; i++) {
		const uint32_t side = block + 0x588 + i * 0x34;
		put32(side + 0x24, i);
		put32(side + 0x2C, i < 109 ? side + 0x34 : side);
	}
	in.ecx = block;
	in.top = 0;
	// Every side has another cell's on the other side
	for (int i = 0; i < sides; i++)
		put32(block + 0x588 + i * 0x34 + 20, below(sides));
	return block;
}

static void do_00015B70(void) {
	cells();
	argument(0, below(100) ? bits(below(8) ? -(int)below(200) / 10.0f : -10) : number());
	argument(1, below(100) ? bits(-(int)below(200) / 10.0f) : number());
	argument(2, below(100) ? bits(below(8) ? below(200) / 10.0f : 10) : number());
	argument(3, below(100) ? bits(below(200) / 10.0f) : number());
	nothing_pushed = 1;
	check(orig_00015B70, sub_00015B70, 0);
	nothing_pushed = 0;
}

static void do_00014FF0(void) {
	const uint32_t block = cells();
	const int count = get32(block + 0x1BE0);
	// The new player is the last cell, and has no sides yet
	put32(block + 0x1BE4 + count * 0x34, 0xFF);
	put32(block + 0x1BE8 + count * 0x34, below(100) ? below(10) || !count ? bits(below(400) / 10.0f - 20) : get32(block + 0x1BE8) : number());
	put32(block + 0x1BEC + count * 0x34, below(100) ? below(10) || !count ? bits(below(400) / 10.0f - 20) : get32(block + 0x1BEC) : number());
	if (!count)
		return;
	for (int i = 0; i < count; i++) // all with sides
		if (get32(block + 0x1BE4 + i * 0x34) == 0xFF)
			for (int k = 0; k < 110; k++)
				if (get32(block + 0x590 + k * 0x34) == (uint32_t)i) {
					put32(block + 0x1BE4 + i * 0x34, k);
					break;
				}
	argument(0, count);
	argument(1, below(count));
	argument(2, below(20) ? bits(below(4000) / 10.0f) : number());
	argument(3, below(2) ? 0xFF : below(count));
	nothing_pushed = 1;
	check(orig_00014FF0, sub_00014FF0, 1);
	nothing_pushed = 0;
}

static void do_00122BE0(void) {
	const uint32_t ground = place(0) + below(4) * 4;
	const int count = below(40) ? (int)below(65) : -1;
	in.ecx = ground;
	put32(ground + 0x504, count);
	// Corners on a small grid and a few anywhere
	for (int i = 0; i < 40; i++) {
		put32(ground + 0x5B8 + i * 0x160, below(20) ? bits((int)below(40) * 0.25f + below(1000) / 5000.0f) : number());
		put32(ground + 0x5BC + i * 0x160, below(20) ? bits((int)below(40) * 0.25f + below(1000) / 5000.0f) : number());
	}
	for (int i = 0; i < count; i++) {
		const uint32_t box = ground + 4 + i * 20;
		float low[2] = { 1e9f, 1e9f }, high[2] = { -1e9f, -1e9f };
		for (int k = 0; k < 3; k++) {
			const uint32_t corner = below(40);
			put8(box + 16 + k, corner);
			for (int j = 0; j < 2; j++) {
				uint32_t u = get32(ground + 0x5B8 + corner * 0x160 + j * 4);
				float f;
				memcpy(&f, &u, 4);
				if (f < low[j]) low[j] = f;
				if (f > high[j]) high[j] = f;
			}
		}
		for (int j = 0; j < 2; j++) {
			put32(box + j * 8, below(30) ? bits(low[j]) : number());
			put32(box + j * 8 + 4, below(30) ? bits(high[j]) : number());
		}
	}
	argument(0, below(30) ? bits(below(1000) / 100.0f) : number());
	argument(1, below(30) ? bits(below(1000) / 100.0f) : number());
	argument(2, place(20));
	argument(3, place(20) + 8);
	argument(4, place(20) + 16);
	in.top = 0;
	nothing_pushed = 1;
	check(orig_00122BE0, sub_00122BE0, 1);
	nothing_pushed = 0;
}

static void do_0019BEF0(void) {
	numbers(place(0), 48);
	numbers(place(1), 48);
	in.ecx = place(0) + below(4) * 4;
	argument(0, below(12) ? place(1) + below(4) * 4 : in.ecx);
	argument(1, number());
	argument(2, rnd());
	check(orig_0019BEF0, sub_0019BEF0, 0);
}

static void do_0019E530(void) {
	const int letters = (int)below(12) - 1;
	noise(place(1), 64);
	for (int i = 0; i < 12; i++) {
		put32(place(0) + i * 12, place(1) + below(20) * 12);
		numbers(place(0) + i * 12 + 4, 2);
	}
	numbers(0x2F3B38, 14);
	put32(0x2D6198, below(2) ? 0x3F800000 : number());
	put32(0x2D619C, below(2) ? 0x3F800000 : number());
	put32(0x2D6320, rnd());
	put32(0x2612D8, place(2));
	put32(place(2), place(4) + below(8) * 4);
	put32(place(2) + 4, place(4) + 64 + (below(3) ? 0xF00 : below(400) * 4));
	put32(place(2) + 8, rnd());
	put32(place(2) + 12, place(4));
	argument(1, place(0));
	argument(2, letters);
	check(orig_0019E530, sub_0019E530, 0);
}

static void do_001A0440(void) {
	const int sets = below(60);
	const uint32_t weights = place(0) + below(4) * 4;
	for (int i = 0; i < sets; i++) {
		uint32_t f;
		numbers(weights + i * 16, 3);
		if (!below(3)) put32(weights + i * 16 + 8, 0);
		if (!below(4)) put32(weights + i * 16 + 4, below(4) ? 0 : 0x80000000);
		switch (below(strange ? 8 : 4)) {
		case 0: f = bits((float)(below(127) << 24 | below(256) << 16 | below(256) << 8)); break;
		case 1: f = bits((float)(below(256) << 16 | below(256) << 8 | below(256))); break;
		case 2: f = bits((float)(below(60) << 24)); break;
		case 3: f = bits(below(1 << 20) / 16.0f); break;
		case 4: f = number(); break;
		case 5: f = bits(-(float)below(1 << 30)); break;
		case 6: f = bits(below(1000) + 0.5f); break;
		default: f = bits((float)rnd());
		}
		put32(weights + i * 16 + 12, f);
	}
	if (!below(50))
		numbers(place(4), 256 * 16);
	argument(0, weights);
	argument(1, sets);
	argument(2, rnd());
	argument(3, below(3) ? below(200) : (uint32_t)(sets * 4 + (int)below(9) - 4));
	argument(4, rnd());
	argument(5, below(3) ? below(200) : 0);
	argument(6, place(4));
	check(orig_001A0440, sub_001A0440, 0);
}

static void do_0018E6A0(void) {
	static const uint8_t common[] = { 0, 1, 2, 3, 9, 3, 9, 10, 12, 13 };
	uint32_t at = place(4), list = place(3);
	const int commands = below(40);
	for (int i = 0; i < commands; i++) {
		const uint32_t which = below(3) ? common[below(10)] : below(42), words = 3 + below(4);
		put32(at, which << 16 | words);
		put32(at + 4, below(6));
		put32(at + 8, below(16));
		// The one that moves the position four bytes on lands on the next command
		if (which == 0xF)
			put32(at, which << 16 | (words - 1));
		at += words * 4;
	}
	put32(at, 0);
	for (int i = 0; i < 100; i++) {
		put32(place(6) + i * 8, rnd());
		put32(place(6) + i * 8 + 4, place(7) + below(64) * 4);
	}
	put32(0x2F34F8, below(20) * 4);
	in.ecx = list;
	put32(list, place(4));
	// The shaders: which, and from which place of two tables
	for (int i = 0; i < 0x400; i += 2)
		put16(place(7) + i, (i & 2) ? rnd() : below(4));
	put32(list + 0x10, place(9));
	put32(list + 0x18, place(9) + 0x40);
	for (int i = 0; i < 4; i++) {
		put32(place(9) + i * 4, place(9) + 0x80 + i * 4);
		put32(place(9) + 0x40 + i * 4, place(9) + 0xC0 + i * 4);
		put32(place(9) + 0x80 + i * 4, below(3));
		put32(place(9) + 0xC0 + i * 4, below(3));
	}
	put32(0x2F4A58, below(3));
	put32(0x2F4A54, below(3));
	argument(0, place(6) - 4);
	check(orig_0018E6A0, sub_0018E6A0, 0);
}

static void do_00194990(void) {
	const uint32_t t = place(0), texture = place(1);
	static const uint32_t cache[] = { 0x2D5F20, 0x2F3510, 0x2F3530, 0x2D5E60, 0x2D5E80, 0x2D5EA0, 0x2D5EC0, 0x2D5F00, 0x2F3550, 0x2D5EE0 };
	static const uint8_t from[] = { 0, 0, 0x38, 8, 12, 16, 20, 0x24, 0x18, 0x1C };
	const uint32_t stage = below(4);
	noise(t, 16);
	noise(texture, 16);
	put32(t, stage);
	put32(t + 0x18, number());
	numbers(t + 0x28, 4);
	if (!below(4)) put32(t + 0x38, 0);
	put32(t + 0x40, texture);
	in.ecx = t;
	put8(0x2D5250, below(2));
	put32(0x2F3A8C, below(2) ? number() : below(2) ? 0 : 0x80000000);
	put32(0x2D6070, below(3) ? 0xFFFFFFFFu : rnd());
	put32(0x260E38, rnd());
	put8(0x2F3570, below(2) ? rnd() : get32(texture + 0x2C));
	for (int i = 0; i < 10; i++)
		put32(cache[i] + stage * 4, below(3) == 0 ? rnd() : i == 0 ? get32(texture + 0x30) : i == 1 ? get32(texture + 0x24) : get32(t + from[i]));
	if (below(3) == 0) put32(0x2D5EC0 + stage * 4, get32(0x2D6070));
	if (below(3) == 0) put32(0x2F3550 + stage * 4, get32(0x2F3A8C));
	for (int i = 0; i < 4; i++)
		put32(0x2F3578 + stage * 16 + i * 4, below(12) ? get32(t + 0x28 + i * 4) : number());
	check(orig_00194990, sub_00194990, 0);
}

static void do_001B2570(void) {
	const uint32_t a = place(0), clip = place(1), times = place(2);
	const int keys = 1 + below(40), moving = below(5) ? below(9) : 0, still = below(6);
	int limit = keys, shift = below(5);
	noise(a, 16);
	noise(clip, 5);
	put16(clip + 4, keys);
	put8(clip + 6, moving);
	put8(clip + 7, still);
	put8(clip + 16, shift);
	put32(clip + 8, 0);
	if (below(2)) {
		put32(clip + 8, times);
		int t = below(4);
		for (int i = 0; i < keys; i++, t += 1 + below(3))
			put16(times + i * 2, t);
		limit = t;
	}
	put32(clip + 12, clip + 0x40);
	for (int i = 0; i < 16; i++)
		put8(clip + 0x40 + i, below(24));
	if (!below(20)) {
		noise(place(16), 0x3000);
		numbers(place(12), 9 * 8);
	}
	put32(a + 0xC, clip);
	put32(a + 0x10, place(12));
	put32(a + 0x14, place(16) + below(32) * 2);
	put32(a + 0x18, below(100) * 2);
	numbers(place(8), 36);
	numbers(place(9), 36);
	put32(a + 0x24, place(8));
	put32(a + 0x30, place(9));
	const int at = below(limit + 3);
	put32(a + 0x1C, below(5) ? (uint32_t)(at + (int)below(5) - 2) : (uint32_t)((int)below(keys + 1) - 1));
	if ((int)get32(a + 0x1C) < -1 || (int)get32(a + 0x1C) > keys) put32(a + 0x1C, 0xFFFFFFFFu);
	put32(a + 0x28, below(3) ? (uint32_t)(at + (int)below(3) - 1) : 0xFFFFFFFFu);
	put32(a + 0x3C, !below(6));
	put32(a + 0x34, clip + 0x48);
	put32(a + 0x38, place(16) + below(32) * 2);
	put8(0x2D6638, below(2));
	in.ecx = a;
	numbers(place(5), 24 * 12 + 4);
	argument(0, bits(below(4) ? at + below(100) / 100.0f : (float)at));
	if (!below(20)) argument(0, bits(-(float)below(100) / 10));
	argument(1, place(5));
	argument(2, below(20) ? 0 : rnd());
	check(orig_001B2570, sub_001B2570, 4);
	put8(0x2D6638, 1);
}

static void do_00024B40(void) {
	const uint32_t a = place(0), player = place(4), out = place(6);
	const int points = (int)below(80) - 3, which = below(3);
	noise(a, 0x2D0 / 4 + 9);
	put32(a + 0x2D0, below(10) ? player - 0x1000 : 0);
	put32(player - 0x1000 + 0x14EC, points);
	put32(a + 0x2C0, place(8));
	put32(a + 0x2F0, which);
	put32(0x2DC8F0, bits(255 / 42.0f));
	for (int i = 0; i < points * 3 + 6; i++) {
		const uint32_t v = number();
		const float step = ((int)below(2001) - 1000) / (below(3) ? 40.0f : 4000.0f);
		put32(place(8) + i * 4, v);
		if (below(4)) {
			float f;
			memcpy(&f, &v, 4);
			put32(a + which * 0x4B0 + 0x2EC + i * 4, i < 2 ? get32(a + which * 0x4B0 + 0x2EC + i * 4) : bits(f + step));
		} else if (i >= 2)
			put32(a + which * 0x4B0 + 0x2EC + i * 4, number());
	}
	put32(a + 0x2F0, which);
	argument(0, out);
	put32(out, out + 0x40 + below(16));
	in.ecx = a;
	check(orig_00024B40, sub_00024B40, 4);
}

static double wide(void) {
	static const double special[] = { 0.0, -0.0, 0.5, -0.5, 1.5, 2.5, -1.5, 0.49999999999999994, 2147483647.0, 2147483648.0,
		-2147483648.0, -2147483649.0, 2147483647.5, 4294967296.0, -4294967295.5, 9223372036854775807.0, -9223372036854775808.0,
		1e300, -1e300, INFINITY, -INFINITY, 4.9e-324, -1e-320, 4503599627370495.5, 9007199254740993.0 };
	union { uint64_t u; double d; } v;
	switch (below(6)) {
	case 0: return special[below(25)];
	case 1: return (int)rnd() / 65536.0;
	case 2: return (int)rnd() * 0.5;
	case 3: return (double)(int64_t)((uint64_t)rnd() << 32 | rnd()) * (1.0 / (1ull << below(64)));
	case 4: return (int)below(200) - 100;
	default:
		v.u = (uint64_t)rnd() << 32 | rnd();
		return v.d;
	}
}
static void do_00239EA0(void) {
	static const uint16_t control[] = { 0x023F, 0x037F, 0x0E3F, 0x0A3F, 0x173F };
	in.top = 4 + below(3);
	in.stack[in.top] = wide();
	in.control = control[below(5)];
	check(orig_00239EA0, sub_00239EA0, 3);
}
static void with_double(void) {
	double v = wide();
	uint32_t w[2];
	memcpy(w, &v, 8);
	if (!below(20)) w[1] = 0x7FF00000 | rnd() & 0x800FFFFF;
	argument(0, w[0]);
	argument(1, w[1]);
	in.top = 4 + below(4);
}
static void do_0023D8F7(void) {
	with_double();
	in.control = 0x023F | below(4) << 10;
	check(orig_0023D8F7, sub_0023D8F7, 0);
}
static void do_00239B47(void) {
	with_double();
	in.control = below(4) ? 0x023F : 0x021F;
	check(orig_00239B47, sub_00239B47, 0);
}

static uint32_t sample(void) { return strange && !below(strange) ? number() & 0xBFFFFFFF : bits((int)rnd() * 0x1p-31f * (below(8) ? 32768 : 200000)); }
static void samples(uint32_t a, int n) { while (n--) put32(a, sample()), a += 4; }
static void do_00188FE0(void) {
	samples(place(0), 2048);
	noise(place(16), 256);
	const uint32_t step = below(4);
	argument(0, below(200));
	argument(1, place(0));
	argument(2, place(16) + below(4) * 16);
	argument(3, place(24));
	argument(4, place(24) + 8);
	argument(5, step);
	argument(6, rnd());
	put32(place(24), below(64));
	put32(place(24) + 8, rnd());
	check(orig_00188FE0, sub_00188FE0, 11);
}
static void do_0018B350(void) {
	const uint32_t d = place(24) + below(4) * 4;
	noise(place(0), 256);
	for (int i = 0; i < 8; i++)
		put8(place(0) + i * 15, below(5) ? below(4) << 4 | below(16) : 0xEE);
	put32(d, (int)below(200) - 5);
	samples(d + 4, 2);
	put32(d + 12, place(0) + below(4) * 15);
	put32(d + 16, place(16) + below(4) * 4);
	argument(0, d);
	check(orig_0018B350, sub_0018B350, 11);
}
static void do_00180C10(void) {
	samples(place(0), 300);
	samples(place(1), 300);
	argument(0, 1 + below(260));
	argument(1, bits(below(1001) / 1000.0f));
	argument(2, place(0) + below(4) * 4 * (below(2)));
	argument(3, place(1) + below(4) * 4 * (below(2)));
	check(orig_00180C10, sub_00180C10, 11);
}
static void do_00181690(void) {
	samples(place(0), 300);
	put32(place(24) + 8, below(4) ? place(25) : 0);
	put32(place(24) + 0x18, rnd());
	put32(place(25), 0x012380);
	argument(0, place(24));
	argument(1, below(260));
	argument(2, place(0));
	argument(3, below(3) ? place(8) : place(0));
	check(orig_00181690, sub_00181690, 1);
}

static void do_00014150(void) {
	strange = 0; // A square too large for single precision is not a rotation
	numbers(place(0), 12);
	argument(0, bits(below(1001) / 1000.0f));
	argument(1, place(0) + below(3) * 16);
	argument(2, place(0) + below(3) * 16);
	argument(3, place(0) + below(3) * 16);
	in.top = 7;
	check(orig_00014150, sub_00014150, 0);
}

/* ---- The video decoder ---- */

static uint32_t extreme(void) {
	static const uint32_t value[] = { 0, 1, 0xFFFFFFFF, 0x7FFFFFFF, 0x80000000, 0x80000001, 0x7FFF, 0x8000, 0xFFFF, 0x10000,
		0xFFFF8000, 0xFFFF7FFF, 0x40000000, 0xC0000000, 0x55555555, 0xAAAAAAAA };
	return value[below(16)];
}
// A step from one row to the next: the usual ones, short ones that overlap, and backwards
static uint32_t row_step(uint32_t usual, uint32_t other) { return below(4) ? usual : below(8) ? below(other) : -(usual + below(8)); }
static uint32_t anywhere(uint32_t n) { return place(n) + 0x800 + (below(3) ? below(16) * 4 : below(64)); }

static void do_00246930(void) {
	const int kind = below(8);
	for (int i = 0; i < 64; i++) {
		uint32_t v = 0;
		switch (kind) {
		case 0: v = rnd(); break;
		case 1: v = extreme(); break;
		case 2: v = below(3) ? ((int)below(2048) - 1024) * (int)below(4096) : 0; break;
		case 3: v = i < 8 || !below(12) ? ((int)below(2048) - 1024) * (int)below(256) : 0; break; // rows of zeros
		case 4: v = i % 8 == 0 || !below(12) ? rnd() : 0; break; // only the first of each row: the short way
		case 5: v = i ? 0 : below(2) ? rnd() : 0; break;
		case 6: v = below(4) ? 0 : below(2) ? extreme() : rnd(); break;
		default: v = ((int)below(2048) - 1024) * (int)below(64);
		}
		put32(0x308C80 + i * 4, v);
	}
	argument(0, anywhere(8));
	argument(1, below(4) ? below(2) ? 8 : 16 : below(8) ? below(40) : -(8 + below(8)));
	check(orig_00246930, sub_00246930, 11);
}

static void do_00246086(void) {
	put32(0x308C80, below(4) ? rnd() : extreme());
	in.eax = anywhere(8);
	in.ecx = below(4) ? below(2) ? 8 : 16 : below(8) ? below(40) : -(8 + below(8));
	check(orig_00246086, sub_00246086, 11);
}

static void from_bytes(void) {
	const int kind = below(6);
	for (int i = 0; i < 0x1800; i += 4)
		put32(place(0) + i, kind == 0 ? 0 : kind == 1 ? 0xFFFFFFFF : rnd());
	in.eax = place(0) + 0x800 + below(64);
	in.ecx = anywhere(8);
	in.edx = below(3) ? (uint32_t)((int)below(0x300) - 0x180) : below(2) ? rnd() : extreme();
	argument(0, below(4) ? below(2) ? 640 : 320 : below(8) ? below(40) : -(8 + below(200)));
}
static void do_002460DB(void) { from_bytes(); check(orig_002460DB, sub_002460DB, 11); }
static void do_0024614B(void) { from_bytes(); check(orig_0024614B, sub_0024614B, 11); }

// The byte the game's table gives; 255 is the one it never writes
static uint8_t clamped(int i) { return i < 128 ? i + 128 : i < 256 ? 255 : i < 384 ? 0 : i - 384; }
static int other_tables; // before the game's table is in place: native.c must not take it for granted
static void to_bytes(int size) {
	static const uint16_t edge[] = { 0, 1, 126, 127, 128, 129, 254, 255, 256, 257, 382, 383, 384, 385, 510, 511 };
	const uint32_t from = place(0) + (below(3) ? 0 : below(8));
	const int kind = below(5);
	for (int i = 0; i < size * size + 2; i++)
		put32(from + i * 4, kind == 0 ? edge[below(16)] << 16 | (rnd() & 0xFE00FFFF) : kind == 1 ? (below(2) ? 255 : 254 + below(4)) << 16 : rnd());
	if (other_tables) {
		const int how = below(3);
		for (int i = 0; i < 512; i++)
			put8(0x308978 + i, how ? clamped(i) : rnd());
		// One byte off, never only the one the game leaves alone
		if (how) {
			const int i = (255 + 1 + below(511)) & 511;
			put8(0x308978 + i, clamped(i) ^ (1 + below(255)));
		}
		if (how == 2) put8(0x308978 + 255, rnd());
	} else
		put8(0x308978 + 255, below(3) ? 0 : rnd());
	in.ecx = from;
	in.eax = anywhere(8);
	argument(0, row_step(below(2) ? 640 : 320, 40));
}
static void do_002461BB(void) { to_bytes(16); check(orig_002461BB, sub_002461BB, 11); }
static void do_002462E7(void) { to_bytes(8); check(orig_002462E7, sub_002462E7, 11); }

// A stream the reader gets to the end of: each code is drawn again until it fits in the block
static uint8_t stream_bit[4096 + 64];
static uint32_t peek(int at, int n) { uint32_t v = 0; while (n--) v = v << 1 | stream_bit[at++]; return v; }
static void draw(int at, int n) { while (n--) stream_bit[at++] = rnd() & 1; }
static void do_00246A95(void) {
	const int wanted = below(4) ? below(20) : below(64), stray = !below(8), valid = 16 + below(17);
	const uint32_t from = place(0) + below(4) * 2 + !below(4);
	int at = 8, place_ = 1, codes = 0;
	draw(0, 4096);
	if (!below(6)) for (int i = 0; i < 8; i++) stream_bit[i] = below(2) ? i == 0 : i != 0; // -128 and 127
	for (;;) {
		int tries = 0, next, run;
		for (;; draw(at, 48)) {
			uint32_t entry = get32(0x307D70 + peek(at, 9) * 4), length = entry & 0xFF;
			next = at;
			run = -1;
			if (tries++ > 60 || codes >= wanted || place_ >= 64 && !stray || at > 3900) {
				stream_bit[at] = 1;
				stream_bit[at + 1] = 0;
				break;
			}
			if (length > 9) {
				if (!(length & 0x20)) {
					next += length & 0x10 ? 6 : 9;
					entry = get32((length & 0x10 ? 0x308578 : 0x307868) + peek(next, 8) * 4);
					length = entry & 0xFF;
				} else if (length & 0x10)
					continue;
				else {
					next += 6;
					entry = peek(next, 32);
					length = 16;
				}
			}
			// No code has that many bits, and none has none: a hole in the tables
			if (length > 16 || !length)
				continue;
			next += length;
			run = entry >> 16 & 0x3F;
			// Past the end only where the game's data happens to send it back inside the block
			if (place_ + run < 64 || stray && place_ + run < 96 && get32(0x2BA180 + (place_ + run) * 4) < 64)
				break;
		}
		if (run < 0)
			break;
		at = next;
		place_ += run + 1;
		codes++;
	}
	put32(0x307D68, peek(0, valid) << (32 - valid));
	put32(0x307160, valid);
	put32(0x308B78, from);
	for (int i = 0; i < 256; i++)
		put16(from + i * 2, peek(valid + i * 16, 16));
	for (int i = 0; i < 64; i++)
		put32(0x307568 + i * 4, below(3) ? below(1 << (1 + below(14))) : below(2) ? rnd() : extreme());
	noise(0x308C80, 64);
	check(orig_00246A95, sub_00246A95, 11);
}

static void do_001C1A07(void) {
	const uint32_t y = place(0) + below(16), u = place(2) + below(16), v = place(3) + below(16);
	const uint32_t to = place(8) + (below(3) ? below(4) * 4 : below(16));
	const int words = below(4) ? 1 + below(80) : below(2) ? 320 : 1 + below(700), kind = below(6);
	for (int i = 0; i < 0x4000; i += 4)
		put32(place(0) + i, kind == 0 ? 0 : kind == 1 ? 0xFFFFFFFF : rnd());
	argument(0, y);
	argument(1, u);
	argument(2, v);
	argument(3, to);
	argument(4, to + words * 4);
	check(orig_001C1A07, sub_001C1A07, 11);
}

// The game's own tables, on both sides
static void video_tables(void) {
	begin();
	side(0);
	load(&in);
	orig_00245E61();
	memcpy(memory[1] + 0x307000, memory[0] + 0x307000, 0x2000);
	// And what it left on the stack
	memcpy(memory[1] + STACK, memory[0] + STACK, STACK_SIZE);
}

static void load_xbe(const char *path) {
	FILE *f = fopen(path, "rb");
	static uint8_t file[16 << 20];
	const size_t size = f ? fread(file, 1, sizeof file, f) : 0;
	if (size < 0x1000) {
		fprintf(stderr, "cannot read %s\n", path);
		exit(2);
	}
#define WORD(o) (*(uint32_t *)(file + (o)))
	const uint32_t base = WORD(0x104);
	for (uint32_t i = 0; i < WORD(0x11C); i++) {
		const uint32_t s = WORD(0x120) - base + i * 0x38;
		if (WORD(s + 4) < SIZE && WORD(s + 16) <= WORD(s + 8))
			for (int n = 0; n < 2; n++)
				memcpy(memory[n] + WORD(s + 4), file + WORD(s + 12), WORD(s + 16));
	}
}

int main(int argc, char **argv) {
	const uint64_t count = argc > 2 ? strtoull(argv[2], 0, 0) : 20000;
	if (argc > 3) state = strtoull(argv[3], 0, 0) | 1;
	for (int i = 0; i < 2; i++)
		memory[i] = mmap(0, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	load_xbe(argv[1]);
	side(0);
	g_mxcsr = 0x1F80;
	for (int i = 0; i < 42; i++)
		g_flat_static[get32(0x2D63C0 + i * 4) - 0x11000] = i == 0xF ? moving_stub : command_stub;
	g_flat_static[0x19F670 - 0x11000] = orig_0019F670;
	g_flat_static[0x19F680 - 0x11000] = orig_0019F680;
	g_flat_static[0x19F690 - 0x11000] = orig_0019F690;
	g_flat_static[0x19F820 - 0x11000] = orig_0019F820;
	g_flat_static[0x1A0140 - 0x11000] = orig_001A0140;
	g_flat_static[0x012340 - 0x11000] = product_stub;
	g_flat_static[0x012380 - 0x11000] = source_stub;
	noise(HEAP, HEAP_SIZE / 4);
	uint64_t all = 0;
#define RUN(n) subject = #n; cases = called = nans = 0; { const uint64_t before = differences; \
		for (uint64_t i = 0; i < count; i++) { strange = i & 1 ? 0 : 12; begin(); do_##n(); } \
		printf("%s  %llu cases, %llu calls, %llu different (NaN with other bits: %llu)\n", subject, (unsigned long long)cases, \
			(unsigned long long)called, (unsigned long long)(differences - before), (unsigned long long)nans); all += cases; }
	other_tables = 1;
#define VIDEO_FIRST(X) X(002461BB) X(002462E7)
	VIDEO_FIRST(RUN)
	other_tables = 0;
	video_tables();
	SUBJECTS(RUN)
	printf("%llu cases, %llu differences\n", (unsigned long long)all, (unsigned long long)differences);
	return differences != 0;
}
