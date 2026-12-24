/* native.c -- The heaviest functions of the game's engine, written again for this processor
 *
 * Each one leaves the same bytes in memory as the translated code; tools/tests/native
 * compares them. Vector registers are not left as the original does: nobody reads them.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "language.h"
#include "recomp_types.h"

// Not "void sub_" at the start of a line: postgen.py would take them as replaced
extern void sub_0015B2A4(void);
extern void sub_0015B35A(void);
extern void sub_00166F09(void);
extern void sub_00166F18(void);
extern void sub_0018B1A0(void);
extern void sub_00197C70(void);
extern void sub_001A0790(void);
extern void sub_001A07D0(void);
extern void sub_001B1350(void);
extern void sub_001B1F70(void);
extern void sub_001B2BF0(void);
extern void sub_001B2D40(void);
extern void sub_0023D804(void);
extern void sub_0023D857(void);
extern void sub_002514E0(void);
extern void sub_002520E0(void);
extern void sub_002538A0(void);
extern void sub_00258070(void);
extern void sub_00253A50(void);
extern void sub_00255180(void);
extern void sub_00257D40(void);
extern void sub_00257970(void);
extern void sub_0025CF40(void);
extern void sub_0025DF60(void);
extern void sub_00250A70(void);

// The original bodies, which postgen.py keeps
extern void sub_000BEE80_game(void);
extern void sub_00172BF0_game(void);
extern void sub_0019F290_game(void);

// Guest structures: the base is translated once
#define U8(p, o) (*(recomp_m8 *)((p) + (o)))
#define U16(p, o) (*(recomp_m16 *)((p) + (o)))
#define U32(p, o) (*(recomp_m32 *)((p) + (o)))
#define F32(p, o) (*(recomp_ufloat *)((p) + (o)))
#define F64(p, o) (*(recomp_udouble *)((p) + (o)))
#define HOST(va) ((uint8_t *)XBOX_PTR(va))

int g_fifs_ahead = 1; // FIFS_AB: memory asked for before it is needed
#define PUSH(v) (g_esp -= 4, MEM32(g_esp) = (v))
#define CALL(from, function) do { PUSH(from); function(); RECOMP_PROF_BACK(); } while (0)

// Any address will do for load4 and store4
#ifdef __ARM_NEON
#include <arm_neon.h>
typedef float32x4_t v4;
#define load4(p) vreinterpretq_f32_u8(vld1q_u8((const uint8_t *)(p)))
#define store4(p, v) vst1q_u8((uint8_t *)(p), vreinterpretq_u8_f32(v))
#define all4(x) vdupq_n_f32(x)
#define add4(a, b) vaddq_f32(a, b)
#define sub4(a, b) vsubq_f32(a, b)
#define mul4(a, b) vmulq_f32(a, b)
#define half(v, i) ((i) < 2 ? vget_low_f32(v) : vget_high_f32(v))
#define scale4(a, v, i) vmulq_lane_f32(a, half(v, i), (i) & 1)
#define madd4(r, a, v, i) vmlaq_lane_f32(r, a, half(v, i), (i) & 1)
#define lane(p, v, i) vst1q_lane_f32((float *)(p), v, i)
// y z x -
#define turn(v) vcombine_f32(vext_f32(vget_low_f32(v), vget_high_f32(v), 1), vget_low_f32(v))
#define join(a, b, c, d) vcombine_f32(vreinterpret_f32_u64(vcreate_u64((uint64_t)(b) << 32 | (a))), vreinterpret_f32_u64(vcreate_u64((uint64_t)(d) << 32 | (c))))
#define ints4(a, b, c, d) vcvtq_f32_u32(vreinterpretq_u32_f32(join(a, b, c, d)))
// The last value of v in place i, ones in the others
#define ones_but0(v) vcombine_f32(vext_f32(vget_high_f32(v), vdup_n_f32(1), 1), vdup_n_f32(1))
#define ones_but1(v) vcombine_f32(vrev64_f32(vext_f32(vget_high_f32(v), vdup_n_f32(1), 1)), vdup_n_f32(1))
#else
typedef float v4 __attribute__((vector_size(16)));
static inline v4 load4(const void *p) { v4 v; memcpy(&v, p, 16); return v; }
#define store4(p, v) do { v4 _v = (v); memcpy(p, &_v, 16); } while (0)
#define all4(x) ((v4){ x, x, x, x })
#define add4(a, b) ((a) + (b))
#define sub4(a, b) ((a) - (b))
#define mul4(a, b) ((a) * (b))
#define scale4(a, v, i) ((a) * (v)[i])
#define madd4(r, a, v, i) ((r) + (a) * (v)[i])
#define lane(p, v, i) memcpy(p, (float[]){ (v)[i] }, 4)
#define turn(v) ((v4){ (v)[1], (v)[2], (v)[0], (v)[1] })
#define ints4(a, b, c, d) ((v4){ a, b, c, d })
static inline v4 join(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { return load4((uint32_t[]){ a, b, c, d }); }
#define ones_but0(v) ((v4){ (v)[3], 1, 1, 1 })
#define ones_but1(v) ((v4){ 1, (v)[3], 1, 1 })
#endif

static inline recomp_func_t guest_function(uint32_t va, uint32_t site) {
	recomp_func_t f = RECOMP_FLAT_FN(va);
	return f ? f : recomp_icall_slow(va, site, g_esp, 1);
}

/* ---- Matrices: four rows of four, rows times matrix ---- */

static inline v4 row_by(v4 row, const v4 m[4]) {
	v4 r = scale4(m[0], row, 0);
	r = madd4(r, m[1], row, 1);
	r = madd4(r, m[2], row, 2);
	return madd4(r, m[3], row, 3);
}

static inline void multiply(uint32_t to, uint32_t a, uint32_t b) {
	const uint8_t *pa = HOST(a), *pb = HOST(b);
	uint8_t *d = HOST(to);
	const v4 m[4] = { load4(pb), load4(pb + 16), load4(pb + 32), load4(pb + 48) };
	v4 r0 = row_by(load4(pa), m), r1 = row_by(load4(pa + 16), m);
	v4 r2 = row_by(load4(pa + 32), m), r3 = row_by(load4(pa + 48), m);
	store4(d, r0);
	store4(d + 16, r1);
	store4(d + 32, r2);
	store4(d + 48, r3);
	g_eax = g_ecx = to;
}

// to = a * b
void sub_00161416(void) {
	RECOMP_PROF_ENTER(0x00161416u);
	const uint8_t *s = HOST(g_esp);
	multiply(U32(s, 4), U32(s, 8), U32(s, 12));
	g_esp += 16;
}

// The same, a and b swapped
void sub_001A7810(void) {
	RECOMP_PROF_ENTER(0x001A7810u);
	const uint8_t *s = HOST(g_esp);
	multiply(U32(s, 4), U32(s, 12), U32(s, 8));
	g_edx = U32(s, 4);
	g_ebp = g_seh_ebp;
	g_esp += 4;
}

// Transpose(to, from)
void sub_00161514(void) {
	RECOMP_PROF_ENTER(0x00161514u);
	const uint8_t *s = HOST(g_esp);
	g_eax = U32(s, 4);
	g_ecx = U32(s, 8);
	uint8_t *d = HOST(g_eax);
	const uint8_t *m = HOST(g_ecx);
#ifdef __ARM_NEON
	const float32x4x4_t t = vld4q_f32((const float *)m);
	store4(d, t.val[0]);
	store4(d + 16, t.val[1]);
	store4(d + 32, t.val[2]);
	store4(d + 48, t.val[3]);
#else
	uint32_t t[16];
	for (int i = 0; i < 16; i++)
		t[i] = U32(m, (i & 3) * 16 + (i >> 2) * 4);
	memcpy(d, t, 64);
#endif
	g_esp += 12;
}

// Scale and rotation, as three vectors: 00 11 22, 12 20 01 and 02 10 21
struct turned {
	v4 d, p, m;
};

static inline struct turned from_quaternion(v4 q, v4 s) {
	const v4 q2 = add4(q, q);
	const v4 squares = mul4(q2, q);
	const v4 a = turn(mul4(q2, turn(q)));
	const v4 b = scale4(q2, q, 3);
	const v4 one = all4(1);
	struct turned r;
	// xx+yy yy+zz zz+xx, moved one place
	r.d = mul4(sub4(one, turn(add4(squares, turn(squares)))), s);
	r.p = mul4(add4(a, b), turn(s));
	r.m = mul4(turn(sub4(a, b)), s);
	return r;
}

static inline void store_turned(uint8_t *d, const struct turned *t) {
	U32(d, 12) = U32(d, 28) = U32(d, 44) = 0;
	lane(d, t->d, 0);
	lane(d + 4, t->p, 2);
	lane(d + 8, t->m, 0);
	lane(d + 16, t->m, 1);
	lane(d + 20, t->d, 1);
	lane(d + 24, t->p, 0);
	lane(d + 32, t->p, 1);
	lane(d + 36, t->m, 2);
	lane(d + 40, t->d, 2);
	U32(d, 60) = 0x3F800000;
}

// Four rows, written as columns
static inline void store_columns(uint8_t *d, v4 a, v4 b, v4 c, v4 e) {
#ifdef __ARM_NEON
	vst4q_f32((float *)d, ((float32x4x4_t){ { a, b, c, e } }));
#else
	const v4 rows[4] = { a, b, c, e };
	for (int i = 0; i < 16; i++)
		F32(d, i * 4) = rows[i & 3][i >> 2];
#endif
}

// ecx = matrix from scale, quaternion and position
void sub_001A2C80(void) {
	RECOMP_PROF_ENTER(0x001A2C80u);
	const uint8_t *s = HOST(g_esp);
	uint8_t *d = HOST(g_ecx);
	const struct turned t = from_quaternion(load4(s + 16), load4(s + 4));
	const uint32_t x = U32(s, 32), y = U32(s, 36), z = U32(s, 40);
	store_turned(d, &t);
	U32(d, 48) = x;
	U32(d, 52) = y;
	U32(d, 56) = z;
	g_esp += 44;
}

// The matrices every player is drawn with, one after another, and how many there are now
#define PALETTE 0x2EA950u
static uint32_t palette_bones, palette_changed;

// Matrices of a skeleton's bones, each one times its parent's: (from, to, bits of the bones wanted)
void sub_001A4F70(void) {
	RECOMP_PROF_ENTER(0x001A4F70u);
	const uint8_t *s = HOST(g_esp);
	const uint32_t to = U32(s, 8);
	const uint8_t *from = HOST(U32(s, 4));
	const uint8_t *wanted = U32(s, 12) ? HOST(U32(s, 12)) : NULL;
	const uint8_t *bone = HOST(g_ecx);
	const int count = (int)U32(bone, 8);
	const uint32_t product = MEM32(0x2D6670);
	uint8_t *d = HOST(to);
	if (to == PALETTE) {
		palette_bones = (uint32_t)count;
		palette_changed = 1;
	}

	g_ebp = g_seh_ebp;
	for (int i = 0; i < count; i++, from += 0x30, d += 0x40, bone += 0x70) {
		if (wanted && !(U32(wanted, (i >> 5) * 4) >> (i & 31) & 1))
			continue;
		const v4 scale = load4(from), position = load4(from + 32);
		const int parent = (int)U32(bone, 0x1C);
		struct turned t = from_quaternion(load4(from + 16), scale);
		// The fourth scale goes on the first column
		t.d = mul4(t.d, ones_but0(scale));
		t.p = mul4(t.p, ones_but1(scale));
		t.m = mul4(t.m, ones_but1(scale));
		__builtin_prefetch(from + 0x60);
		if (parent >= 0 && product == 0x001A7810) {
			const uint8_t *p = HOST(to + ((uint32_t)parent << 6));
			const v4 p0 = load4(p), p1 = load4(p + 16), p2 = load4(p + 32), p3 = load4(p + 48);
			const v4 none = mul4(p3, all4(0));
			const v4 r0 = add4(madd4(madd4(scale4(p0, t.d, 0), p1, t.p, 2), p2, t.m, 0), none);
			const v4 r1 = add4(madd4(madd4(scale4(p0, t.m, 1), p1, t.d, 1), p2, t.p, 0), none);
			const v4 r2 = add4(madd4(madd4(scale4(p0, t.p, 1), p1, t.m, 2), p2, t.d, 2), none);
			const v4 r3 = add4(madd4(madd4(scale4(p0, position, 0), p1, position, 1), p2, position, 2), p3);
			store4(d, r0);
			store4(d + 16, r1);
			store4(d + 32, r2);
			store4(d + 48, r3);
			continue;
		}
		store_turned(d, &t);
		lane(d + 48, position, 0);
		lane(d + 52, position, 1);
		lane(d + 56, position, 2);
		if (parent >= 0) {
			const uint32_t sp = g_esp;
			PUSH(to + ((uint32_t)i << 6));
			PUSH(to + ((uint32_t)parent << 6));
			PUSH(to + ((uint32_t)i << 6));
			const recomp_func_t f = guest_function(product, 0x001A5028u);
			if (f)
				CALL(0x001A502Eu, f);
			g_esp = sp;
		}
	}
	g_esp += 16;
}

/* ---- Skinning ---- */

// A float holding four bytes as an integer, rounded as cvtss2si does
static inline uint32_t packed_bones(const uint8_t *p) {
	const uint32_t f = U32(p, 0), m = (f & 0x7FFFFF) | 0x800000;
	const int up = (int)(f >> 23) - 150;
	if ((uint32_t)up < 8)
		return m << up;
	if ((uint32_t)-up < 24 && !(m & ((1u << -up) - 1)))
		return m >> -up;
	return f ? (uint32_t)recomp_cvt_si32((double)F32(p, 0), g_mxcsr, 0) : 0;
}

// Up to three weighted bones for each set of weights
static inline void blend(uint8_t *to, const uint8_t *weights, const uint8_t *bones, int count) {
	const v4 last = load4(HOST(0x2D63B0));
	uint32_t next = packed_bones(weights + 12);
	do {
		const uint32_t which = next;
		const uint8_t *b = bones + (which >> 24) * 64;
		const v4 w = load4(weights);
		v4 r0 = scale4(load4(b), w, 0), r1 = scale4(load4(b + 16), w, 0), r2 = scale4(load4(b + 32), w, 0);
		if (--count) {
			next = packed_bones(weights + 28);
			__builtin_prefetch(weights + 96);
			__builtin_prefetch(bones + (next >> 24) * 64);
			__builtin_prefetch(bones + (next >> 24) * 64 + 32);
		}
		if (U32(weights, 4)) {
			b = bones + (which >> 16 & 0xFF) * 64;
			r0 = madd4(r0, load4(b), w, 1);
			r1 = madd4(r1, load4(b + 16), w, 1);
			r2 = madd4(r2, load4(b + 32), w, 1);
			if (U32(weights, 8)) {
				b = bones + (which >> 8 & 0xFF) * 64;
				r0 = madd4(r0, load4(b), w, 2);
				r1 = madd4(r1, load4(b + 16), w, 2);
				r2 = madd4(r2, load4(b + 32), w, 2);
			}
		}
		store4(to, r0);
		store4(to + 16, r1);
		store4(to + 32, r2);
		store4(to + 48, last);
		weights += 16;
		to += 64;
	} while (count);
}

#ifdef __vita__
/* The fourth core (CapUnlocker) mixes the bones while the game goes on: the commands leave room for the result, and
 * the thread that reads them (xbox_memory_layout.c) waits for what was asked before its last position */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#define JOBS 512u

extern uint8_t *d3d_room_for_constants(uint32_t reg, uint32_t words, uint8_t **copy);

static struct job {
	uint8_t *to, *copy;
	const uint8_t *weights, *bones;
	uint32_t sum;
	int sets;
} jobs[JOBS];
static uint32_t jobs_made __attribute__((aligned(64))), jobs_done __attribute__((aligned(64))), skin_asleep;
static SceUID skin_sema;
static int skin_mode = -1; // FIFS_SKIN: 0 off, 1 on, 2 compares with the game's thread
int g_fifs_skin = 1; // FIFS_AB
uint32_t g_fifs_skin_wait_us, g_fifs_skin_game_us, g_fifs_skin_jobs, g_fifs_skin_wrong;

static uint32_t sum_of(const uint8_t *p, uint32_t bytes) {
	uint32_t sum = 0;
	for (uint32_t i = 0; i < bytes; i += 4)
		sum = (sum << 5 | sum >> 27) ^ U32(p, i);
	return sum;
}

// Turns without work before it sleeps. The title's sound threads share this core, below it: turning here holds up whatever lock they have
uint32_t skin_spins = 3000; // about as long as the gap between two pieces of a player: waking it is dearer

static inline void skin_wake(void) {
	if (__atomic_load_n(&skin_asleep, __ATOMIC_SEQ_CST) && __atomic_exchange_n(&skin_asleep, 0, __ATOMIC_SEQ_CST))
		sceKernelSignalSema(skin_sema, 1);
}

static int skin_thread(SceSize size, void *arguments) {
	static uint8_t mixed[256 * 64] __attribute__((aligned(64)));
	uint32_t next = 0, idle = 0;
	(void)size;
	(void)arguments;
	for (;;) {
		if (__atomic_load_n(&jobs_made, __ATOMIC_ACQUIRE) == next) {
			if (++idle < skin_spins)
				continue;
			__atomic_store_n(&skin_asleep, 1, __ATOMIC_SEQ_CST);
			if (__atomic_load_n(&jobs_made, __ATOMIC_SEQ_CST) == next)
				sceKernelWaitSema(skin_sema, 1, NULL);
			__atomic_store_n(&skin_asleep, 0, __ATOMIC_SEQ_CST);
			idle = 0;
			continue;
		}
		idle = 0;
		const struct job *j = &jobs[next % JOBS];
		blend(mixed, j->weights, j->bones, j->sets);
		if (skin_mode == 2 && sum_of(mixed, (uint32_t)j->sets * 64) != j->sum)
			g_fifs_skin_wrong++;
		uint8_t *to = j->to;
		for (int left = j->sets, at = 0; left > 0; left -= 2, at += 128) {
			const uint32_t bytes = left > 1 ? 128 : 64;
			U32(to, 0) = bytes / 4 << 18 | 0xB80;
			memcpy(to + 4, mixed + at, bytes);
			to += 4 + bytes;
		}
		if (j->copy)
			memcpy(j->copy, mixed, (uint32_t)j->sets * 64);
		__atomic_store_n(&jobs_done, ++next, __ATOMIC_RELEASE);
	}
	return 0;
}

static void skin_start(void) {
	const char *e = getenv("FIFS_SKIN");
	skin_mode = e ? atoi(e) : 1;
	if (!skin_mode)
		return;
	if ((e = getenv("FIFS_SKIN_SPINS")))
		skin_spins = (uint32_t)atoi(e);
	skin_sema = sceKernelCreateSema("skin", 0, 0, 0x7FFFFFFF, NULL);
	SceUID thread = sceKernelCreateThread("skin", skin_thread, 90, 0x4000, 0, SCE_KERNEL_CPU_MASK_SYSTEM, NULL);
	if (skin_sema < 0 || thread < 0 || sceKernelGetThreadCpuAffinityMask(thread) != SCE_KERNEL_CPU_MASK_SYSTEM)
		skin_mode = 0; // Without a core to itself it would only be in the way
	else
		sceKernelStartThread(thread, 0, NULL);
	fprintf(stderr, "[SKIN] %s\n", skin_mode ? "on the fourth core" : "on the game's thread");
}

// Called by the reader of the commands, with its new position read
void fifs_skin_wait(void) {
	const uint32_t made = __atomic_load_n(&jobs_made, __ATOMIC_ACQUIRE);
	if ((int32_t)(__atomic_load_n(&jobs_done, __ATOMIC_ACQUIRE) - made) >= 0)
		return;
	skin_wake();
	const uint32_t start = sceKernelGetProcessTimeLow();
	for (uint32_t spins = 0; (int32_t)(__atomic_load_n(&jobs_done, __ATOMIC_ACQUIRE) - made) < 0; )
		if (++spins > 2000)
			sceKernelDelayThread(50);
	g_fifs_skin_wait_us += sceKernelGetProcessTimeLow() - start;
}

// A copy of the matrices for the other core, made once for each player. The first two are also written by hand (0x312CC)
static const uint8_t *palette_copy(void) {
	static uint8_t copies[16][128 * 64] __attribute__((aligned(64)));
	static uint32_t last_job[16], now;
	const uint8_t *from = HOST(PALETTE);
	if (palette_changed || memcmp(copies[now], from, 128)) {
		palette_changed = 0;
		now = (now + 1) % 16;
		if ((int32_t)(__atomic_load_n(&jobs_done, __ATOMIC_ACQUIRE) - last_job[now]) < 0) {
			skin_wake();
			const uint32_t start = sceKernelGetProcessTimeLow();
			while ((int32_t)(__atomic_load_n(&jobs_done, __ATOMIC_ACQUIRE) - last_job[now]) < 0)
				sceKernelDelayThread(20);
			g_fifs_skin_game_us += sceKernelGetProcessTimeLow() - start;
		}
		for (uint32_t i = 0; i < palette_bones * 64; i += 64) {
			__builtin_prefetch(from + i + 192);
			const v4 a = load4(from + i), b = load4(from + i + 16), c = load4(from + i + 32), d = load4(from + i + 48);
			store4(copies[now] + i, a);
			store4(copies[now] + i + 16, b);
			store4(copies[now] + i + 32, c);
			store4(copies[now] + i + 48, d);
		}
	}
	last_job[now] = jobs_made + 1;
	return copies[now];
}

// Leaves the mix to the other core. 0 if it has to be done here
static int blend_later(uint32_t reg, const uint8_t *weights, uint32_t bones, int sets) {
	if (__builtin_expect(skin_mode < 0, 0))
		skin_start();
	if (!skin_mode || !g_fifs_skin || bones != PALETTE || palette_bones < 2 || palette_bones > 128 || sets < 2 || sets > 48 || jobs_made - __atomic_load_n(&jobs_done, __ATOMIC_ACQUIRE) >= JOBS)
		return 0;
	struct job *j = &jobs[jobs_made % JOBS];
	j->to = d3d_room_for_constants(reg + 0x60, (uint32_t)sets * 16, &j->copy);
	if (!j->to)
		return 0;
	j->weights = weights;
	j->bones = palette_copy();
	j->sets = sets;
	if (skin_mode == 2) {
		static uint8_t mixed[48 * 64] __attribute__((aligned(64)));
		blend(mixed, weights, HOST(bones), sets);
		j->sum = sum_of(mixed, (uint32_t)sets * 64);
	}
	g_fifs_skin_jobs++;
	__atomic_store_n(&jobs_made, jobs_made + 1, __ATOMIC_SEQ_CST);
	// Each call to wake it costs 3 us: not for less than four jobs. The reader wakes it for the rest
	if (jobs_made - __atomic_load_n(&jobs_done, __ATOMIC_ACQUIRE) >= 4)
		skin_wake();
	return 1;
}
#else
#define blend_later(reg, weights, bones, sets) 0
#endif

extern int g_fifs_box_wanted;
static void learn_bones(const uint8_t *weights, uint32_t palette, int sets);

// (weights, sets, constant, vectors, second constant, its vectors, bones)
void sub_001A0440(void) {
	RECOMP_PROF_ENTER(0x001A0440u);
	const uint32_t sp = g_esp;
	const uint8_t *s = HOST(sp);
	const uint32_t weights = U32(s, 4), bones = U32(s, 28);
	const int sets = (int)U32(s, 8);
	int first = (int)U32(s, 16) / 4, second = (int)U32(s, 24) / 4;

	g_seh_ebp = g_ebp;
	if (__builtin_expect(g_fifs_box_wanted, 0) && sets > 0)
		learn_bones(HOST(weights), bones, sets);
	if (first >= sets) {
		first = sets;
		second = 0;
	} else if ((int)((uint32_t)first + (uint32_t)second) >= sets)
		second = (int)((uint32_t)sets - (uint32_t)first);
	if (first <= 0 || U32(s, 16) != (uint32_t)first * 4 || !blend_later(U32(s, 12), HOST(weights), bones, first)) {
		if (first > 0)
			blend(HOST(0x2F3E50), HOST(weights), HOST(bones), first);
		PUSH(U32(s, 16));
		PUSH(0x2F3E50);
		PUSH(U32(s, 12));
		CALL(0x001A05B3u, sub_001A0790);
		g_esp = sp;
	}
	if (second > 0) {
		const uint32_t to = 0x2F3E50 + ((uint32_t)first << 6), from = weights + ((uint32_t)first << 4);
		if (U32(s, 24) != (uint32_t)second * 4 || !blend_later(U32(s, 20), HOST(from), bones, second)) {
			blend(HOST(to), HOST(from), HOST(bones), second);
			PUSH(U32(s, 24));
			PUSH(to);
			PUSH(U32(s, 20));
			CALL(0x001A06E8u, sub_001A0790);
		}
	}
	g_esp = sp + 4;
}

// ecx = skeleton, (pose, to, bits of the bones wanted): each bone's matrix, by the one it has at rest, and turned over
void sub_001A5C20(void) {
	RECOMP_PROF_ENTER(0x001A5C20u);
	const uint32_t sp = g_esp, skeleton = g_ecx, from = MEM32(sp + 4), to = MEM32(sp + 8), bits = MEM32(sp + 12);
	const uint8_t *wanted = bits ? HOST(bits) : NULL, *rest = HOST(skeleton + 0x40);
	const int count = (int)MEM32(skeleton + 8);
	const uint32_t product = MEM32(0x2D6670);
	PUSH(0);
	PUSH(to);
	PUSH(from);
	CALL(0x001A5C42u, sub_001A4F70);
	uint8_t *d = HOST(to);
	for (int i = 0; i < count; i++, d += 0x40, rest += 0x70) {
		if (wanted && !(U32(wanted, (i >> 5) * 4) >> (i & 31) & 1))
			continue;
		if (__builtin_expect(product == 0x001A7810, 1)) {
			if (g_fifs_ahead) {
				__builtin_prefetch(rest + 3 * 0x70);
				__builtin_prefetch(rest + 3 * 0x70 + 0x20);
				__builtin_prefetch(rest + 3 * 0x70 + 0x3F);
			} else {
				__builtin_prefetch(rest + 0x70);
				__builtin_prefetch(rest + 0x90);
			}
			const v4 m[4] = { load4(d), load4(d + 16), load4(d + 32), load4(d + 48) };
			store_columns(d, row_by(load4(rest), m), row_by(load4(rest + 16), m), row_by(load4(rest + 32), m), row_by(load4(rest + 48), m));
			continue;
		}
		const uint32_t each = to + ((uint32_t)i << 6);
		PUSH(skeleton + 0x40 + (uint32_t)i * 0x70);
		PUSH(each);
		PUSH(each);
		const recomp_func_t f = guest_function(product, 0x001A5C6Du);
		if (f)
			CALL(0x001A5C73u, f);
		store_columns(d, load4(d), load4(d + 16), load4(d + 32), load4(d + 48));
		g_esp = sp;
	}
	g_ebp = g_seh_ebp;
	g_esp = sp + 16;
}

/* ---- Light ---- */

// ecx = light around a player, (another, how much, colour): adds the second to it. Ten rows of four, a colour each. The original
// goes through the x87 for the first eight values, the 11th and the 12th
void sub_0019BEF0(void) {
	RECOMP_PROF_ENTER(0x0019BEF0u);
	const uint8_t *s = HOST(g_esp), *from = HOST(U32(s, 4));
	uint8_t *to = HOST(g_ecx);
	const float much = F32(s, 8), part = 1 / 255.0f;
	const uint32_t bits = U32(s, 12);
	const uint32_t c[4] = { bits >> 16 & 0xFF, bits >> 8 & 0xFF, bits & 0xFF, bits >> 24 };
	const v4 colour = ints4(c[0], c[1], c[2], c[3]), all = all4(much), parts = all4(part);
	float fine[10];
	for (int i = 0; i < 10; i++) {
		const int at = i < 8 ? i : i + 2;
		fine[i] = (float)((double)c[at & 3] * F32(from, at * 4) * much * part + F32(to, at * 4));
	}
	for (int i = 32; i < 160; i += 16)
		store4(to + i, add4(mul4(mul4(mul4(load4(from + i), colour), all), parts), load4(to + i)));
	memcpy(to, fine, 32);
	memcpy(to + 40, fine + 8, 8);
	g_eax = U32(s, 4);
	g_esp += 16;
}

// ecx = triangles of the ground, (x, y, three weights to fill): the first one with the point inside, or 0. Each has a box
// (from x, to x, from y, to y) and three corners, and there are 64 at most
void sub_00122BE0(void) {
	RECOMP_PROF_ENTER(0x00122BE0u);
	const uint8_t *s = HOST(g_esp), *ground = HOST(g_ecx);
	const uint32_t self = g_ecx;
	const int count = (int)U32(ground, 0x504);
	const float x = F32(s, 4), y = F32(s, 8);
	float *weights[3];
	for (int i = 0; i < 3; i++)
		weights[i] = (float *)HOST(U32(s, 12 + i * 4));
	uint32_t found = 0;
	for (int i = 0; i < count && !found; i += 4) {
		const uint8_t *b = ground + 4 + i * 20;
		const int n = count - i < 4 ? count - i : 4;
		uint16_t inside[4] __attribute__((aligned(8)));
#ifdef __ARM_NEON
		if (n == 4) {
			const float32x4_t b0 = load4(b), b1 = load4(b + 20), b2 = load4(b + 40), b3 = load4(b + 60);
			const float32x4x2_t p = vtrnq_f32(b0, b1), q = vtrnq_f32(b2, b3);
			const float32x4_t px = vdupq_n_f32(x), py = vdupq_n_f32(y);
			const uint32x4_t ax = vandq_u32(vcgtq_f32(px, vcombine_f32(vget_low_f32(p.val[0]), vget_low_f32(q.val[0]))),
				vcltq_f32(px, vcombine_f32(vget_low_f32(p.val[1]), vget_low_f32(q.val[1]))));
			const uint32x4_t ay = vandq_u32(vcgtq_f32(py, vcombine_f32(vget_high_f32(p.val[0]), vget_high_f32(q.val[0]))),
				vcltq_f32(py, vcombine_f32(vget_high_f32(p.val[1]), vget_high_f32(q.val[1]))));
			vst1_u16(inside, vmovn_u32(vandq_u32(ax, ay)));
			__builtin_prefetch(b + 128);
			if (!(U32((uint8_t *)inside, 0) | U32((uint8_t *)inside, 4)))
				continue;
		} else
#endif
			for (int k = 0; k < n; k++)
				inside[k] = x > F32(b, k * 20) && x < F32(b, k * 20 + 4) && y > F32(b, k * 20 + 8) && y < F32(b, k * 20 + 12);
		for (int k = 0; k < n; k++) {
			if (!inside[k])
				continue;
			const uint8_t *t = b + k * 20;
			const uint8_t *c0 = ground + 0x5B8 + U8(t, 16) * 0x160, *c1 = ground + 0x5B8 + U8(t, 17) * 0x160, *c2 = ground + 0x5B8 + U8(t, 18) * 0x160;
			// In double precision, and to single where the original does
			const double ax = F32(c0, 0), ay = F32(c0, 4), bx = F32(c1, 0), by = F32(c1, 4), cx = F32(c2, 0), cy = F32(c2, 4);
			const float area = (float)(1.0 / ((cy - ay) * (bx - ax) - (by - ay) * (cx - ax)));
			const float cy0 = (float)(cy - y), bx0 = (float)(bx - x), cx0 = (float)(cx - x), by0 = (float)(by - y);
			const double ax0 = ax - x, ay0 = ay - y;
			const double last = (ax0 * by0 - ay0 * bx0) * area;
			const float w0 = (float)(((double)bx0 * cy0 - (double)by0 * cx0) * area), w1 = (float)((ay0 * cx0 - ax0 * cy0) * area);
			*weights[0] = w0;
			*weights[1] = w1;
			*weights[2] = (float)last;
			if (w0 > 0 && w1 > 0 && last > 0) {
				found = self + 4 + (uint32_t)(i + k) * 20;
				break;
			}
		}
	}
	g_eax = found;
	g_ebp = g_seh_ebp;
	g_esp += 24;
}

/* ---- The pitch shared out among the players ---- */

// Each player's cell is a ring of sides. All are in one block: the corners, the sides and the cells
#define CORNER(b, i) ((b) + (i) * 16)
#define SIDE(b, i) ((b) + 0x588 + (i) * 0x34)
#define CELL(b, i) ((b) + 0x1BE4 + (i) * 0x34)
#define NONE 0xFF

// A corner where line l meets the edge of the pitch number k
static uint32_t corner_at(uint8_t *b, const uint8_t *l, int k, const float *edge) {
	const double p = F32(l, 0), q = F32(l, 4), r = F32(l, 8);
	float x, y;
	if (k < 2) {
		x = edge[k ? 3 : 0];
		y = q == 0 ? 0.0f : (float)((r - x * p) / q);
	} else {
		y = edge[k - 1];
		x = p == 0 ? 0.0f : (float)((r - y * q) / p);
	}
	const uint32_t i = U32(b, 0);
	uint8_t *c = CORNER(b, i);
	F32(c, 4) = x;
	F32(c, 8) = y;
	U32(c, 12) = NONE;
	U32(b, 0) = i + 1;
	return i;
}

// ecx = block (low x, low y, high y, high x): cuts the cells with the four edges of the pitch
void sub_00015B70(void) {
	RECOMP_PROF_ENTER(0x00015B70u);
	const uint8_t *s = HOST(g_esp);
	uint8_t *b = HOST(g_ecx);
	const float edge[4] = { F32(s, 4), F32(s, 8), F32(s, 12), F32(s, 16) };
	int steps = 0;
	for (int k = 0; k < 4; k++) {
		const float limit = edge[k ? k == 1 ? 3 : k - 1 : 0];
		const int axis = k < 2 ? 4 : 8;
		for (int i = 0; i < (int)U32(b, 0x1BE0); i++) {
			const uint32_t first = U32(CELL(b, i), 0);
			uint32_t in = NONE, out = NONE;
			if (first == NONE)
				continue;
			for (uint32_t n = first;;) {
				uint8_t *side = SIDE(b, n);
				const float from = F32(CORNER(b, U32(side, 0)), axis), to = F32(CORNER(b, U32(side, 4)), axis);
				const int from_in = k & 1 ? from <= limit : from >= limit, to_in = k & 1 ? to <= limit : to >= limit;
				if (from_in && !to_in) {
					U32(side, 4) = corner_at(b, side + 0x18, k, edge);
					out = n;
				} else if (!from_in && to_in) {
					U32(side, 0) = corner_at(b, side + 0x18, k, edge);
					in = n;
				}
				n = U32(side, 12);
				if (n == first)
					break;
				if (++steps > 5000)
					goto done;
			}
			if (out == NONE || in == NONE)
				continue;
			// The new side along the edge, out of the list of free ones
			uint8_t *leaves = SIDE(b, out), *enters = SIDE(b, in);
			const uint32_t start = U32(leaves, 4), end = U32(enters, 0);
			const uint8_t *c0 = CORNER(b, start), *c1 = CORNER(b, end);
			float line[3] = { 0, 0, 0 };
			if (F32(c0, 4) == F32(c1, 4)) {
				line[0] = 1;
				line[2] = F32(c0, 4);
			} else if (F32(c0, 8) == F32(c1, 8)) {
				line[1] = 1;
				line[2] = F32(c0, 8);
			}
			const uint32_t cell = U32(enters, 8), n = U32(HOST(U32(b, 0x1E38)), 0x24);
			uint8_t *side = SIDE(b, n);
			U32(side, 0) = start;
			U32(side, 4) = end;
			U32(side, 8) = cell;
			U32(side, 12) = in;
			U32(side, 16) = out;
			U32(side, 20) = NONE;
			for (int j = 0; j < 3; j++)
				F32(side, 24 + j * 4) = line[j];
			U32(CELL(b, cell), 0) = n;
			U32(CORNER(b, end), 12) = n;
			U32(CORNER(b, start), 12) = n;
			const uint32_t next = U32(HOST(U32(b, 0x1E38)), 0x2C);
			U32(b, 0x1E38) = next;
			U32(HOST(next), 0x30) = 0;
			if ((int)n >= (int)U32(b, 0x584))
				U32(b, 0x584)++;
			U32(leaves, 12) = n;
			U32(enters, 16) = n;
		}
	}
done:
	g_ebp = g_seh_ebp;
	g_esp += 20;
}

// ecx = block (player, cell to start from, distance to it, a cell to leave out): goes from cell to cell to the nearest player
void sub_00014FF0(void) {
	RECOMP_PROF_ENTER(0x00014FF0u);
	const uint8_t *s = HOST(g_esp), *b = HOST(g_ecx);
	const uint8_t *me = CELL(b, U32(s, 4));
	const uint32_t except = U32(s, 16);
	const double x = F32(me, 4), y = F32(me, 8);
	uint32_t best = U32(s, 8), found = NONE;
	float nearest = F32(s, 12);
	uint32_t first = U32(CELL(b, best), 0), n = first;
	int closer = 0;
	for (int steps = 0; steps <= 200; steps++) {
		const uint8_t *side = SIDE(b, n);
		const uint32_t other = U32(SIDE(b, U32(side, 20)), 8);
		if (other != except) {
			const uint8_t *c = CELL(b, other);
			const double dx = x - F32(c, 4), dy = y - F32(c, 8), d = dy * dy + dx * dx;
			if (d == 0) {
				found = other;
				break;
			}
			if (d < nearest) {
				nearest = (float)d;
				best = other;
				closer = 1;
			}
		}
		n = U32(side, 12);
		if (n == first) {
			if (!closer) {
				found = best;
				break;
			}
			n = first = U32(CELL(b, best), 0);
			closer = 0;
		}
	}
	g_eax = found;
	g_ebp = g_seh_ebp;
	g_esp += 20;
}

/* ---- Letters ---- */

static inline uint8_t *room(uint32_t device) {
	uint32_t put = MEM32(device);
	if (__builtin_expect(put >= MEM32(device + 4), 0)) {
		CALL(0x0025CE23u, sub_002520E0);
		put = g_eax;
	}
	return HOST(put);
}

// (font, letters, how many): each one a rectangle, straight into the push buffer. A letter is its picture, x and y
void sub_0019E530(void) {
	RECOMP_PROF_ENTER(0x0019E530u);
	const uint32_t sp = g_esp, letters = MEM32(sp + 8), device = MEM32(0x2612D8);
	const int count = (int)MEM32(sp + 12);
	const uint32_t frame = g_seh_ebp;
	g_ebp = frame;
	g_esp = sp - 0x30;
	CALL(0x0025CF0Cu, sub_00257970);
	uint8_t *p = room(device);
	U32(p, 0) = 0x417FC;
	U32(p, 4) = 8;
	MEM32(device) += 8;
	MEM32(device + 8) |= 0x800;
	p = room(device);
	const uint32_t colour = MEM32(0x2D6320);
	U32(p, 0) = 0x4194C;
	U32(p, 4) = (colour & 0xFF00FF00) | (colour >> 16 & 0xFF) | (colour & 0xFF) << 16;
	MEM32(device) += 8;

	const uint8_t *view = HOST(0x2F3B38), *l = HOST(letters);
	const float left = F32(view, 0), top = F32(view, 4), u0 = F32(view, 0x18), v0 = F32(view, 0x1C), us = F32(view, 0x20), vs = F32(view, 0x24);
	const float xs = F32(view, 0x28), ys = F32(view, 0x2C);
	const uint32_t z = U32(view, 0x30), w = U32(view, 0x34);
	const float across = MEMF(0x2D6198), down = MEMF(0x2D619C);
	for (int i = 0; i < count; i++, l += 12) {
		const uint8_t *g = HOST(U32(l, 0));
		const float width = U8(g, 2) + 1.0f, height = U8(g, 3) + 1.0f;
		const float x = F32(l, 4) * across, y = F32(l, 8) * down;
		const float u = U16(g, 4) - 0.5f, v = U16(g, 6) - 0.5f;
		const float px = (int8_t)U8(g, 9) + left + 0.5f, py = (int8_t)U8(g, 10) + top + 0.5f;
		// The original keeps them where the arguments were
		MEMF(sp + 12) = x;
		MEMF(sp + 8) = y;
		if (width == 0)
			continue;
		const float us2[2] = { (u0 + u) * us, (width + u + u0) * us }, vs2[2] = { (v0 + v) * vs, (height + v + v0) * vs };
		const float xs2[2] = { xs * px + x, (width + px) * xs + x }, ys2[2] = { ys * py + y, (height + py) * ys + y };
		for (int k = 0; k < 4; k++) {
			const int right = k == 1 || k == 2, low = k >> 1;
			p = room(device);
			U32(p, 0) = 0x818C8;
			F32(p, 4) = us2[right];
			F32(p, 8) = vs2[low];
			MEM32(device) += 12;
			p = room(device);
			U32(p, 0) = 0x101518;
			F32(p, 4) = xs2[right];
			F32(p, 8) = ys2[low];
			U32(p, 12) = z;
			U32(p, 16) = w;
			MEM32(device) += 20;
		}
	}
	g_esp = sp;
	g_ebp = frame;
	sub_0025CF40();
}

/* ---- Lists of drawing commands ---- */

#define LIST 0x2F3478u // the list, its arguments (+4) and the command being run (+8)

// The pieces of a model that are off the screen
//
// The game tests one sphere for a whole model (0x1927B0), and a model can be a side of the stadium: if a corner of it is
// seen all of its pieces are sent, a quarter of a frame's draws for nothing. Each piece's box is worked out the first
// time it is drawn, and from then on it is only sent if some of the box is inside the view.
// FIFS_CULL=0 turns it off; 2 sends only the pieces that would be left out, and none of the others with a box or without:
// nothing of them must be seen. It also tells which have no box, and why. 3 leaves out half of them by chance: those that
// are drawn must still have the same indices and texture as ever (RECOMP_GPU_PASSLOG_EVERY). 4 is 3 without what they owe
#define PIECES 1024
#define PIECE_WORDS 16
#define MOST_BONES 30

struct piece {
	uint32_t arguments, list, frame, words[PIECE_WORDS];	// what it is
	float centre[4], extent[4];
	uint32_t positions, stride, samples[4], sum;		// where its vertices are, and what they were
	uint32_t palette;					// with bones: where they are, how many it uses and which
	uint8_t skinned, used, bone[MOST_BONES];
	uint8_t state, seen, changes, age, shorts;		// 0: not known, 1: has a box, 2: always sent
	uint8_t sets;						// 1: something the next ones may use, 2: the shader, and so all of it
	uint16_t has;						// the commands of its own among those that may be left out (kind_of)
	struct piece *next;					// the one that came after it the last time, and what that one reads
	const uint8_t *reads[4];
	uint32_t when;						// the last time it was sent (turn)
	uint8_t beside;						// one of a model with bones
};

int g_fifs_cull = -1, g_fifs_box_wanted;
uint32_t g_fifs_pieces, g_fifs_pieces_out;
int d3d_positions(uint32_t *address, uint32_t *stride, uint32_t *format);
static struct piece pieces[PIECES], *learning;
static struct piece *current; // the one being sent
static float box_low[3], box_high[3];
// Models with bones: their pieces are not where their vertices say, and use the bones an earlier piece has sent
static struct { uint32_t model, when; } boned[256];
static uint32_t model_now, turn = 1;	// turn: how many pieces so far, the clock of both tables
static int model_boned;
static int model_piece; // which of the model's

// Called while a piece with bones is being learnt: which ones it uses. packed: the four of each set of weights
static void learn_bones(const uint8_t *weights, uint32_t palette, int sets) {
	struct piece *p = learning;
	if (p->used) {
		p->state = 2;
		return;
	}
	p->palette = palette;
	for (int i = 0; i < sets; i++, weights += 16) {
		const uint32_t which = packed_bones(weights + 12);
		for (int k = 0; k < 3 && (!k || U32(weights, k * 4)); k++) {
			const uint8_t b = which >> (24 - k * 8);
			int n = 0;
			while (n < p->used && p->bone[n] != b)
				n++;
			if (n < p->used)
				continue;
			if (n == MOST_BONES) {
				p->state = 2;
				return;
			}
			p->bone[p->used++] = b;
		}
	}
}

// Whether a model is in that table. add: it goes there, in the place of the one not seen for longest
static int boned_model(uint32_t model, int add) {
	uint32_t i = (model >> 4 ^ model >> 12) % 256, old = i;
	for (int n = 0; n < 8; n++, i = (i + 1) % 256) {
		if (boned[i].model == model) {
			boned[i].when = turn;
			return 1;
		}
		if (turn - boned[i].when > turn - boned[old].when)
			old = i;
	}
	if (add) {
		boned[old].model = model;
		boned[old].when = turn;
	}
	return add;
}

static uint32_t positions_sum(const struct piece *p) {
	uint32_t sum = 0;
	for (int i = 0; i < 4; i++) {
		const uint8_t *v = HOST(p->positions + p->samples[i] * p->stride);
		sum = (sum ^ U32(v, 0)) * 16777619u;
		sum = (sum ^ U32(v, 4)) * 16777619u;
		sum = (sum ^ U32(v, 8)) * 16777619u;
	}
	return sum;
}

// Called by the draw (d3d.c) while a piece is being learnt
void fifs_box_draw(uint32_t indices, uint32_t count) {
	uint32_t address = 0, stride = 0, format = 0;
	struct piece *p = learning;
	if (g_fifs_box_wanted > 1 || !d3d_positions(&address, &stride, &format) || ((format & 0xFF) != 0x32 && (format & 0xFF) != 0x35) || !count || stride < 6) {
		p->state = 2; // More than one draw, or positions that are neither three floats nor three shorts
		if (g_fifs_cull == 2)
			fprintf(stderr, "[CULL] model %08X list %08X: %s, format %X stride %u, %u indices\n", model_now, p->list,
				g_fifs_box_wanted > 1 ? "more than one draw" : "positions", format, stride, count);
		return;
	}
	g_fifs_box_wanted = 2;
	const uint8_t *index = HOST(indices);
	for (int i = 0; i < 3; i++) {
		box_low[i] = 1e30f;
		box_high[i] = -1e30f;
	}
	p->shorts = (format & 0xFF) == 0x35;
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *v = HOST(address + U16(index, i * 2) * stride);
		for (int k = 0; k < 3; k++) {
			const float at = p->shorts ? (int16_t)U16(v, k * 2) : ((const float *)v)[k];
			if (at < box_low[k])
				box_low[k] = at;
			if (at > box_high[k])
				box_high[k] = at;
		}
	}
	p->positions = address;
	p->stride = stride;
	for (uint32_t i = 0; i < 4; i++)
		p->samples[i] = U16(index, (count - 1) * i / 3 * 2);
	p->sum = positions_sum(p);
	for (int k = 0; k < 3; k++) {
		p->centre[k] = (box_low[k] + box_high[k]) * 0.5f;
		p->extent[k] = (box_high[k] - box_low[k]) * 0.5f;
		if (!(p->extent[k] >= 0 && p->extent[k] < 1e6f))
			p->state = 2;
	}
	if (!p->state)
		p->state = 1;
}

// The four sides of the view for the model being drawn, side by side: x, y, z and the rest of each. Worked out by the first of its pieces
static float sides[16] __attribute__((aligned(16))), sides_length[4] __attribute__((aligned(16)));
static int sides_of; // 0: not yet, 1: there, 2: no matrix with a perspective

static void find_sides(void) {
	// The model has just made two: with the camera (0x2F3640) and with the projection too (0x2F3680). A shadow is its model
	// flattened from a light, a perspective of its own that shows in both: it is always the second. FIFS_SHADOWCULL=1 takes
	// the first one that has a perspective, as before, and most of the shadows are lost
	static int first = -1;
	if (__builtin_expect(first < 0, 0)) {
		const char *e = getenv("FIFS_SHADOWCULL");
		first = e && e[0] == '1';
	}
	const float *m = (const float *)HOST(0x2F3680);
	if (__builtin_expect(first, 0)) {
		const float *camera = (const float *)HOST(0x2F3640);
		if (camera[3] != 0 || camera[7] != 0 || camera[11] != 0)
			m = camera;
	}
	sides_of = m[3] == 0 && m[7] == 0 && m[11] == 0 ? 2 : 1;
	for (int k = 0; k < 4; k++)
		for (int side = 0; side < 4; side++)
			sides[k * 4 + side] = m[k * 4 + 3] * 1.01f + (side & 1 ? -1.0f : 1.0f) * m[k * 4 + (side >> 1)];
	for (int side = 0; side < 4; side++)
		sides_length[side] = __builtin_sqrtf(sides[side] * sides[side] + sides[4 + side] * sides[4 + side] + sides[8 + side] * sides[8 + side]);
}

// Whether a box is wholly outside one of them
static inline int outside(const struct piece *p) {
	if (!sides_of)
		find_sides();
	if (sides_of == 2)
		return 0;
	float centre[4] = { p->centre[0], p->centre[1], p->centre[2] }, extent[4] = { p->extent[0], p->extent[1], p->extent[2] };
	if (p->shorts) {
		const float *unpack = (const float *)HOST(0x2F3DF0); // what the model's shorts are worth: a scale and a place
		for (int k = 0; k < 3; k++) {
			centre[k] = centre[k] * unpack[k * 5] + unpack[12 + k];
			extent[k] *= __builtin_fabsf(unpack[k * 5]);
		}
	}
#if defined(__ARM_NEON)
	const float32x4_t c = vld1q_f32(centre), e = vld1q_f32(extent);
	const float32x4_t x = vld1q_f32(sides), y = vld1q_f32(sides + 4), z = vld1q_f32(sides + 8);
	float32x4_t d = vld1q_f32(sides + 12);
	d = vmlaq_lane_f32(d, x, vget_low_f32(c), 0);
	d = vmlaq_lane_f32(d, y, vget_low_f32(c), 1);
	d = vmlaq_lane_f32(d, z, vget_high_f32(c), 0);
	d = vmlaq_lane_f32(d, vabsq_f32(x), vget_low_f32(e), 0);
	d = vmlaq_lane_f32(d, vabsq_f32(y), vget_low_f32(e), 1);
	d = vmlaq_lane_f32(d, vabsq_f32(z), vget_high_f32(e), 0);
	const float32x2_t least = vpmin_f32(vget_low_f32(d), vget_high_f32(d));
	return vget_lane_f32(vpmin_f32(least, least), 0) < 0;
#else
	for (int side = 0; side < 4; side++) {
		float d = sides[12 + side];
		for (int k = 0; k < 3; k++)
			d += sides[k * 4 + side] * centre[k] + __builtin_fabsf(sides[k * 4 + side]) * extent[k];
		if (d < 0)
			return 1;
	}
	return 0;
#endif
}

// The same for a piece with bones. Wherever they put it, its vertices are between the balls each of its bones would carry
static int outside_bones(const struct piece *p) {
	if (!sides_of)
		find_sides();
	if (sides_of == 2)
		return 0;
	float centre[3], extent[3], most[4] = { -1e30f, -1e30f, -1e30f, -1e30f };
	const float *unpack = (const float *)HOST(0x2F3DF0);
	for (int k = 0; k < 3; k++) {
		centre[k] = p->shorts ? p->centre[k] * unpack[k * 5] + unpack[12 + k] : p->centre[k];
		extent[k] = p->shorts ? p->extent[k] * unpack[k * 5] : p->extent[k];
	}
	// A quarter more, for the bones that stretch
	const float radius = 1.25f * __builtin_sqrtf(extent[0] * extent[0] + extent[1] * extent[1] + extent[2] * extent[2]);
	const uint8_t *bones = HOST(p->palette);
	for (int i = 0; i < p->used; i++) {
		const float *b = (const float *)(bones + p->bone[i] * 64);
		float at[3];
		for (int k = 0; k < 3; k++)
			at[k] = b[k * 4] * centre[0] + b[k * 4 + 1] * centre[1] + b[k * 4 + 2] * centre[2] + b[k * 4 + 3];
		for (int side = 0; side < 4; side++) {
			const float d = sides[side] * at[0] + sides[4 + side] * at[1] + sides[8 + side] * at[2] + sides[12 + side];
			if (d > most[side])
				most[side] = d;
		}
	}
	for (int side = 0; side < 4; side++)
		if (most[side] + radius * sides_length[side] < 0)
			return 1;
	return 0;
}

static inline int same_words(const uint32_t *a, const uint8_t *b) {
#if defined(__ARM_NEON)
	uint32x4_t d = vdupq_n_u32(0);
	for (int i = 0; i < PIECE_WORDS; i += 4)
		d = vorrq_u32(d, veorq_u32(vld1q_u32(a + i), vreinterpretq_u32_u8(vld1q_u8(b + i * 4))));
	const uint32x2_t any = vorr_u32(vget_low_u32(d), vget_high_u32(d));
	return !(vget_lane_u32(any, 0) | vget_lane_u32(any, 1));
#else
	return !memcmp(a, b, PIECE_WORDS * 4);
#endif
}

// The first piece of a model sets what the rest share: shader, texture, matrices and lights. And a piece that is drawn with
// the same indices, vertices or texture as the one before it does not say so again. What the pieces not sent had to say is
// kept here, and the next one that is sent has it run before it, without a draw
#define MOST_OWED 12
static struct { uint32_t list, arguments, has, sets; } owed[MOST_OWED];
static uint32_t owing_kinds;
static int owed_count, owing;

// 1: the piece is not sent. Otherwise *learn is the piece whose box is to be taken while it is drawn
static int piece_out_now(uint32_t list, uint32_t arguments, struct piece **learn, struct piece **found) {
	const uint32_t place = (arguments >> 2) ^ (arguments >> 12);
	struct piece *p = &pieces[place % PIECES];
	for (uint32_t i = 1; i < 8 && p->arguments && p->arguments != arguments; i++)
		p = &pieces[(place + i) % PIECES];
	// All taken by others: those of the matches before never left, and the new ones fought over the last place. Out goes the one
	// not sent for longest, if that is over a second
	if (p->arguments && p->arguments != arguments) {
		struct piece *old = p;
		for (uint32_t i = 0; i < 7; i++)
			if (turn - pieces[(place + i) % PIECES].when > turn - old->when)
				old = &pieces[(place + i) % PIECES];
		if (turn - old->when > 20000)
			p = old;
	}
	*found = p;
	const uint8_t *a = HOST(arguments);
	const uint32_t frame = U32(HOST(LIST), 0x80);
	if (__builtin_expect(g_fifs_cull < 0, 0)) {
		const char *e = getenv("FIFS_CULL");
		g_fifs_cull = e ? atoi(e) : 1;
	}
	if (!g_fifs_cull)
		return 0;
	g_fifs_pieces++;
	if (p->arguments != arguments || p->list != list || p->frame != frame || !same_words(p->words, a)) {
		memset(p, 0, sizeof(*p));
		p->arguments = arguments;
		p->list = list;
		p->frame = frame;
		memcpy(p->words, a, sizeof(p->words));
	}
	p->when = ++turn;
	// Its model has left the table of those with bones (nine at once in one run of it): back it goes, or the pieces
	// beside this one would be judged by their vertices
	if (__builtin_expect(p->skinned && !model_boned && model_now, 0))
		model_boned = boned_model(model_now, 1);
	p->beside |= model_boned;
	// The vertices are looked at every eighth time: a net moves
	if (p->state == 1 && !(++p->seen & 7) && positions_sum(p) != p->sum)
		p->state = ++p->changes < 8 ? 0 : 2, p->used = 0;
	if (!p->state) {
		// Not many in one frame
		static uint32_t last;
		const uint32_t now = sceKernelGetProcessTimeLow();
		if (now - last > 400) {
			last = now;
			*learn = p;
		}
		return 0;
	}
	// Not at once: another piece of the model may still show that it has bones
	if (p->state == 1 && p->age < 30) {
		p->age++;
		return g_fifs_cull == 2;
	}
	if (p->state == 2)
		return g_fifs_cull == 2;
	// Without bones of its own in a model that has them: it may use those of the piece before
	if (p->beside && !p->skinned)
		return g_fifs_cull == 2;
	int out;
	if (__builtin_expect(g_fifs_cull >= 3, 0)) {
		static uint32_t dice = 1;
		dice = dice * 1664525u + 1013904223u;
		out = dice >> 31;
	} else
		out = p->skinned ? outside_bones(p) : outside(p);
	g_fifs_pieces_out += out;
	return g_fifs_cull == 2 ? !out : out;
}

#define DRAW 0x0019FEB0u

// The commands that a piece leaves out if the one before has said the same: a bit for each, 0 for the rest
static inline uint32_t kind_of(uint32_t target, const uint8_t *command, const uint8_t *arguments) {
	switch (target) {
	case 0x0019F690:	// How many indices
		return 1;
	case 0x0019F860:	// Where they are
		return 2;
	case 0x0019FFB0:	// Where its bones are
		return 4;
	case 0x001A02F0:	// Which ones it uses
	case 0x001A0340:
		return 8;
	case 0x0019F820:	// The vertices of a stream
		return 0x10 << (U32(command, 8) & 3);
	case 0x0019F8A0:	// A texture
		return 0x100 << (U32(HOST(U32(command, 4) * U32(HOST(LIST), 0x80) + U32(arguments, 4)), 0) & 3);
	}
	return 0;
}

static int piece_out(uint32_t list, uint32_t arguments, struct piece **learn) {
	struct piece *p;
	int out = piece_out_now(list, arguments, learn, &p);
	int n = 0;
	// The pieces come in the same order in most frames: what the next one reads is asked for now
	static struct piece *before;
	if (g_fifs_ahead) {
		if (before)
			before->next = p;
		before = p;
		p->reads[0] = HOST(arguments);
		p->reads[1] = HOST(MEM32(list));
		const struct piece *next = p->next;
		if (next) {
			__builtin_prefetch(next->reads[0]);
			__builtin_prefetch(next->reads[1]);
			__builtin_prefetch(next->reads[2]);
			__builtin_prefetch(next->reads[3], 1);
			if (next->next) {
				__builtin_prefetch(next->next);
				__builtin_prefetch((const uint8_t *)next->next + 64);
				__builtin_prefetch((const uint8_t *)&next->next->next);
			}
		}
	}
	current = out ? NULL : p;
	// What this one says itself is no longer owed
	for (int i = 0; i < owed_count; i++) {
		if (p->sets == 2)
			owed[i].sets = 0;
		if (out)
			owed[i].has &= ~p->has;
		if (owed[i].sets || (owed[i].has & ~p->has))
			owed[n++] = owed[i];
	}
	owed_count = n;
	if (out && owed_count == MOST_OWED)
		out = 0;
	if (out) {
		owed[owed_count].list = list;
		owed[owed_count].arguments = arguments;
		owed[owed_count].has = p->has;
		owed[owed_count++].sets = p->sets;
	} else
		owing_kinds = g_fifs_cull == 4 ? 0 : ~p->has;
	return out;
}

// Runs what is owed of these kinds, and whatever else those pieces were to set
void sub_0018E6A0(void);
static void pay_owed(void) {
	owing = 1;
	for (int i = 0; i < owed_count; i++) {
		PUSH(owed[i].arguments);
		PUSH(0x0019294Fu);
		g_ecx = owed[i].list;
		sub_0018E6A0();
	}
	owing = owed_count = 0;
}

// ecx = model, (matrix): draws a model, if its sphere is in view
extern void sub_001927B0_game(void);
void sub_001927B0(void) {
	const uint32_t before = model_now;
	const int boned_before = model_boned;
	model_now = g_ecx;
	model_piece = 0;
	sides_of = 0;
	owed_count = 0;
	model_boned = model_now && boned_model(model_now, 0);
	sub_001927B0_game();
	model_now = before;
	sides_of = 0;
	owed_count = 0;
	model_boned = boned_before;
}

// ecx = list, (arguments)
void sub_0018E6A0(void) {
	RECOMP_PROF_ENTER(0x0018E6A0u);
	const uint32_t sp = g_esp, list = g_ecx;
	uint8_t *g = HOST(LIST);
	struct piece *learn = NULL;

	if (!owing && (MEM32(sp) == 0x0019294F || MEM32(sp) == 0x0019298D)) {
		model_piece++;
		if (piece_out(list, MEM32(sp + 4), &learn)) {
			g_esp = sp + 8;
			return;
		}
		if (owed_count)
			pay_owed();
	}
	if (learn) {
		learning = learn;
		g_fifs_box_wanted = 1;
	}
	g_ebp = g_seh_ebp;
	CALL(0x0018E6A8u, sub_00197C70);
	CALL(0x0018E6ADu, sub_00197C70);
	const uint8_t *command = HOST(MEM32(list));
	U32(g, 0) = list;
	U32(g, 8) = MEM32(list);
	U32(g, 4) = MEM32(sp + 4) + 4;
	for (uint32_t word; (word = U32(command, 0)); ) {
		uint32_t target = MEM32(0x2D63C0 + (word >> 16) * 4);
		const uint8_t *arguments = HOST(U32(g, 4));
		if (__builtin_expect(learn != NULL, 0) && (target == 0x001A02F0 || target == 0x001A0340 || target == 0x0019FFB0)) {
			boned_model(model_now, 1);
			model_boned = 1;
			learn->skinned = 1;
		}
		if (__builtin_expect(learn != NULL, 0)) {
			const uint32_t kind = kind_of(target, command, arguments);
			learn->has |= kind;
			if (target == 0x0019F910)
				learn->sets = 2;
			else if (!learn->sets && !kind && target != DRAW)
				learn->sets = 1;
		}
		if (__builtin_expect(owing, 0)) {
			const uint32_t kind = kind_of(target, command, arguments);
			if (kind && !(kind & owing_kinds)) {
				U32(g, 4) += 8;
				target = 0;
			} else if (target == DRAW)
				target = 0;
		}
		__builtin_prefetch(command + 64);
		__builtin_prefetch(arguments + 64);
		switch (target) {
		case 0:
			break;
		case 0x0019F670:
		case 0x0019F680:
			U32(g, 4) += 8;
			break;
		case 0x0019F690: {
			const uint8_t *a = HOST(U32(command, 4) * U32(g, 0x80) + U32(arguments, 4));
			U32(g, 0xC) = U32(a, 0);
			U32(g, 0x10) = U32(a, 12);
			U32(g, 0x14) = U32(a, 8);
			U32(g, 4) += 8;
			break;
		}
		case 0x001A0140: {
			// The vertex and the pixel shader, if they are not the ones there are
			const uint32_t which = (uint32_t)(int16_t)MEM16(U32(command, 4) * U32(g, 0x80) + U32(arguments, 4)) * 4, l = U32(g, 0);
			const uint32_t vertex = MEM32(MEM32(MEM32(l + 0x10) + which)), pixel = MEM32(l + 0x18) + which;
			if (vertex != MEM32(0x2F4A58)) {
				MEM32(0x2F4A58) = vertex;
				PUSH(vertex);
				CALL(0x001A075Bu, sub_00255180);
			}
			const uint32_t wanted = MEM32(MEM32(pixel));
			if (wanted != MEM32(0x2F4A54)) {
				MEM32(0x2F4A54) = wanted;
				PUSH(wanted);
				CALL(0x001A078Bu, sub_0025DF60);
			}
			U32(g, 4) += 8;
			break;
		}
		case 0x0019F820:
			CALL(0x0019F825u, sub_00197C70);
			if (current) {
				const uint8_t *buffer = HOST(U32(command, 4) * U32(g, 0x80) + U32(arguments, 4) - 20);
				current->reads[2] = buffer;
				current->reads[3] = HOST(U32(buffer, 0));
			}
			PUSH(U32(command, 4) * U32(g, 0x80) + U32(arguments, 4) - 20);
			PUSH(U32(command, 8));
			CALL(0x0019F84Bu, sub_001A07D0);
			g_esp += 8;
			CALL(0x0019F853u, sub_00197C70);
			U32(g, 4) += 8;
			break;
		default: {
			const recomp_func_t f = guest_function(target, 0x0018E6DBu);
			if (f)
				CALL(0x0018E6E2u, f);
			else
				g_esp = sp;
		}
		}
		// A command may move the position
		const uint32_t at = U32(g, 8) + (word & 0xFFFF) * 4;
		U32(g, 8) = at;
		command = HOST(at);
	}
	CALL(0x0018E6FBu, sub_00197C70);
	if (learn) {
		if (g_fifs_box_wanted == 1) {
			learn->state = 2; // Nothing drawn, or in some other way
			if (g_fifs_cull == 2)
				fprintf(stderr, "[CULL] model %08X list %08X: no draw of its own\n", model_now, list);
		}
		if (learn->skinned && !learn->used)
			learn->state = 2;
		if (g_fifs_cull >= 3 && (learn->has & 0x113) != 0x113)
			fprintf(stderr, "[LACKS] model %08X list %08X vertices %08X: has %X, sets %d, piece %d\n", model_now, list, learn->positions, learn->has, learn->sets, model_piece);
		if (model_boned && g_fifs_cull == 2)
			fprintf(stderr, "[CULL] model %08X list %08X: bones, %d of its own, state %d, %.0f %.0f %.0f\n", model_now, list, learn->used, learn->state,
				learn->extent[0], learn->extent[1], learn->extent[2]);
		g_fifs_box_wanted = 0;
	}
	g_esp = sp + 8;
}

// Equal as ucomiss sees it
static inline int same(uint32_t a, uint32_t b) {
	return a == b ? (a << 1) <= 0xFF000000u : !((a | b) << 1);
}

// A texture stage's state: what changed goes to the library's copy, with its bit set
static inline void stage_state(uint32_t stage, uint32_t cache, uint32_t copy, uint32_t value) {
	MEM32(cache + stage * 4) = value;
	MEM32(0x260E38) |= 1u << (stage & 31);
	MEM32(copy + stage * 128) = value;
}

static inline void stage_change(uint32_t stage, uint32_t cache, uint32_t copy, uint32_t value) {
	if (MEM32(cache + stage * 4) != value)
		stage_state(stage, cache, copy, value);
}

// ecx = texture stage to set
void sub_00194990(void) {
	RECOMP_PROF_ENTER(0x00194990u);
	const uint8_t *t = HOST(g_ecx);
	const uint8_t *texture = HOST(U32(t, 0x40));
	const uint8_t kind = U8(texture, 0x2C);

	g_ebp = g_seh_ebp;
	if (MEM8(0x2F3570) != kind) {
		PUSH(kind);
		MEM8(0x2F3570) = kind;
		CALL(0x001949AFu, sub_002514E0);
		texture = HOST(U32(t, 0x40));
	}
	uint32_t stage = U32(t, 0);
	stage_change(stage, 0x2D5F20, 0x260E68, U32(texture, 0x30));
	if (MEM8(0x2D5250) && MEM32(0x2F3510 + stage * 4) != U32(texture, 0x24)) {
		MEM32(0x2F3510 + stage * 4) = U32(texture, 0x24);
		PUSH(U32(texture, 0x24));
		PUSH(stage);
		CALL(0x00194A22u, sub_002538A0);
		stage = U32(t, 0);
	}
	const uint32_t palette = U32(t, 0x38);
	if (palette && MEM32(0x2F3530 + stage * 4) != palette) {
		MEM32(0x2F3530 + stage * 4) = palette;
		PUSH(palette);
		PUSH(stage);
		CALL(0x00194A47u, sub_00253A50);
		stage = U32(t, 0);
	}
	stage_change(stage, 0x2D5E60, 0x260E40, U32(t, 8));
	stage_change(stage, 0x2D5E80, 0x260E44, U32(t, 12));
	stage_change(stage, 0x2D5EA0, 0x260E48, U32(t, 16));
	const uint32_t forced = MEM32(0x2D6070), filter = forced == 0xFFFFFFFFu ? U32(t, 20) : forced;
	if (MEM32(0x2D5EC0 + stage * 4) != filter) {
		stage_state(stage, 0x2D5EC0, 0x260E4C, filter);
		MEM32(0x260E50 + stage * 128) = filter;
	}
	stage_change(stage, 0x2D5F00, 0x260E60, U32(t, 0x24));
	uint8_t *bump = HOST(0x2F3578 + stage * 16);
	if (!(same(U32(bump, 0), U32(t, 0x28)) && same(U32(bump, 4), U32(t, 0x2C))
		&& same(U32(bump, 8), U32(t, 0x30)) && same(U32(bump, 12), U32(t, 0x34)))) {
		static const uint8_t state[4] = { 0x16, 0x17, 0x19, 0x18 };
		for (int i = 0; i < 4; i++)
			U32(bump, i * 4) = U32(t, 0x28 + i * 4);
		for (int i = 0; i < 4; i++) {
			PUSH(U32(t, 0x28 + i * 4));
			PUSH(state[i]);
			PUSH(U32(t, 0));
			CALL(0x00194C52u, sub_00250A70);
		}
		stage = U32(t, 0);
	}
	const uint32_t bias = MEM32(0x2F3A8C), wanted = same(bias, 0) ? U32(t, 0x18) : bias;
	if (!same(MEM32(0x2F3550 + stage * 4), wanted))
		stage_state(stage, 0x2F3550, 0x260E58, wanted);
	stage_change(stage, 0x2D5EE0, 0x260E54, U32(t, 0x1C));
	g_esp += 4;
}

/* ---- Animation ---- */

// Three words with 12 bits of a value each and 4 of the fourth
static inline v4 packed_quaternion(const uint8_t *p, float scale) {
	const uint32_t a = U16(p, 0), b = U16(p, 2), c = U16(p, 4);
	const v4 v = ints4(a >> 4, b >> 4, c >> 4, (a & 15) << 8 | (b & 15) << 4 | (c & 15));
	return sub4(mul4(v, all4(scale)), all4(1));
}

// Last key at or before the frame, plus one; starts at the last one used
static inline int find_key(const uint8_t *clip, uint32_t times, int frame, int last) {
	const int keys = U16(clip, 4);
	if (!times)
		return frame < 0 ? 0 : frame < keys ? frame : keys - 1;
	const uint8_t *t = HOST(times);
	if (frame < U16(t, 0))
		return 0;
	int i = last >= 1 ? last - 1 : 0;
	if (U16(t, i * 2) <= frame)
		while (i < keys - 2 && U16(t, i * 2 + 2) <= frame)
			i++;
	else
		while (i > 0 && U16(t, i * 2) > frame)
			i--;
	return i + 1;
}

// ecx = animation being played, (time, pose, options): writes the pose's rotations
void sub_001B2570(void) {
	RECOMP_PROF_ENTER(0x001B2570u);
	const uint32_t sp = g_esp, self = g_ecx;
	const uint8_t *s = HOST(sp);
	uint8_t *a = HOST(self);

	g_ebp = g_seh_ebp;
	if (U32(s, 12)) {
		PUSH(U32(s, 12));
		PUSH(U32(s, 8));
		PUSH(U32(s, 4));
		CALL(0x001B2ADDu, sub_001B1F70);
		g_esp = sp + 16;
		return;
	}
	if (U32(a, 0x3C)) {
		U32(a, 0x1C) = U32(a, 0x28) = 0xFFFFFFFFu;
		U32(a, 0x3C) = 0;
	}
	uint8_t *pose = HOST(U32(s, 8) + 16);
	const uint32_t clip_at = U32(a, 0xC);
	const uint8_t *clip = HOST(clip_at), *bones = HOST(U32(clip, 12));
	const float scale = MEMF(0x2B48A0);
	if (U8(clip, 6)) {
		const float time = F32(s, 4);
		const int frame = recomp_cvt_si32((double)time, g_mxcsr, 1);
		const int last = (int)U32(a, 0x1C);
		const int key = find_key(clip, U32(clip, 8), frame, last);
		const int shift = U8(clip, 16) & 31;
		const int mask = 0x7FFFFFFF >> (31 - shift);
		const int block = key >> shift, inside = key & mask;
		if ((int)U32(a, 0x28) == key) {
			const uint32_t t = U32(a, 0x30);
			U32(a, 0x30) = U32(a, 0x24);
			U32(a, 0x24) = t;
			U32(a, 0x28) = last;
		} else {
			if (last == key + 1) {
				const uint8_t *now = HOST(U32(a, 0x24));
				uint8_t *next = HOST(U32(a, 0x30));
				for (int i = 0; i < U8(clip, 6); i++)
					store4(next + i * 16, load4(now + i * 16));
				U32(a, 0x28) = U32(a, 0x1C);
			}
			const uint32_t base = U32(a, 0x18) * (uint32_t)block + U32(a, 0x14);
			const int whole = key < last && !MEM8(0x2D6638);
			int from = 0;
			if (last != -1 && block == last >> shift && inside && !whole)
				from = last & mask;
			else {
				const uint8_t *q = HOST(base);
				uint8_t *now = HOST(U32(a, 0x24));
				for (int i = 0; i < U8(clip, 6); i++)
					store4(now + i * 16, packed_quaternion(q + i * 6, scale));
			}
			if (from != inside) {
				PUSH(U32(a, 0x24));
				PUSH((uint32_t)inside);
				PUSH((uint32_t)from);
				PUSH(clip_at);
				PUSH(base);
				g_ecx = self;
				if (from < inside)
					CALL(0x001B283Au, sub_001B2BF0);
				else
					CALL(0x001B284Du, sub_001B2D40);
				g_esp = sp;
			}
		}
		U32(a, 0x1C) = (uint32_t)key;
		// How far it is from one key to the next
		float start = 0, length = 1;
		if (!U32(clip, 8))
			start = (float)frame;
		else {
			const uint8_t *t = HOST(U32(clip, 8));
			if (key) {
				start = (float)U16(t, key * 2 - 2);
				length = (float)U16(t, key * 2) - start;
			} else
				length = (float)U16(t, 0);
		}
		if (time != start && key < U16(clip, 4) - 1) {
			const v4 along = all4((time - start) / length);
			PUSH((uint32_t)inside);
			PUSH((uint32_t)block);
			PUSH((uint32_t)key + 1);
			PUSH(clip_at);
			g_ecx = self;
			CALL(0x001B28E9u, sub_001B1350);
			g_esp = sp;
			const uint8_t *now = HOST(U32(a, 0x24)), *next = HOST(U32(a, 0x30));
			for (int i = 0; i < U8(clip, 6); i++) {
				const v4 q = load4(now + i * 16);
				store4(pose + U8(bones, i) * 48, add4(mul4(sub4(load4(next + i * 16), q), along), q));
			}
		} else {
			const uint8_t *now = HOST(U32(a, 0x24));
			for (int i = 0; i < U8(clip, 6); i++)
				store4(pose + U8(bones, i) * 48, load4(now + i * 16));
		}
	}
	// Bones that do not move
	if (U8(clip, 7)) {
		const uint8_t *still = HOST(U32(a, 0x34)), *q = HOST(U32(a, 0x38));
		for (int i = 0; i < U8(clip, 7); i++)
			store4(pose + U8(still, i) * 48, packed_quaternion(q + i * 6, scale));
	}
	g_eax = 1;
	g_esp = sp + 16;
}

// A distance as a byte
static inline uint8_t distance_byte(float d, double add, double scale) {
	double v = ((double)d + add) * scale;
	if (v < (double)MEMF(0x2788C4))
		v = (double)MEMF(0x2788C4);
	else if (v > (double)MEMF(0x279AEC))
		v = (double)MEMF(0x279AEC);
	return (uint8_t)recomp_ftol2(v);
}

// ecx = recording, (where to write): the points that moved, four bytes each
void sub_00024B40(void) {
	RECOMP_PROF_ENTER(0x00024B40u);
	const uint8_t *a = HOST(g_ecx);

	g_ebp = g_seh_ebp;
	g_eax = 0;
	if (U32(a, 0x2D0)) {
		const int points = (int)MEM32(U32(a, 0x2D0) + 0x14EC);
		uint8_t *at = HOST(MEM32(g_esp + 4));
		const uint32_t to = U32(at, 0);
		uint8_t *out = HOST(to) + 8;
		const float near = MEMF(0x279E40);
		const double least = MEMF(0x27974C), add = MEMF(0x2779B0), scale = MEMF(0x2DC8F0);
		uint32_t moved = 0;
		if (points > 0) {
			const uint8_t *was = HOST(U32(a, 0x2C0)) + 8;
			const uint8_t *now = a + U32(a, 0x2F0) * 0x4B0 + 0x2F4;
			for (int i = 0; i < points; i++, was += 12, now += 12) {
				const float x = F32(now, 0) - F32(was, 0);
				if (!(fabsf(x) > near))
					continue;
				const float y = F32(now, 4) - F32(was, 4), z = F32(now, 8) - F32(was, 8);
				if (!((double)z * z + (double)y * y + (double)x * x > least))
					continue;
				U8(out, 0) = (uint8_t)i;
				U8(out, 1) = distance_byte(x, add, scale);
				U8(out, 2) = distance_byte(y, add, scale);
				U8(out, 3) = distance_byte(z, add, scale);
				out += 4;
				moved++;
			}
		}
		U32(HOST(to), 0) = moved;
		U32(HOST(to), 4) = U32(a, 0x2F0);
		U32(at, 0) = to + 8 + moved * 4;
		g_eax = 1;
	}
	g_esp += 8;
}

/* ---- Compiler library ---- */

#define EXPONENT(high) ((high) >> 20 & 0x7FF)

// _ftol2: st0 to edx:eax, towards zero
void sub_00239EA0(void) {
	RECOMP_PROF_ENTER(0x00239EA0u);
	const int top = g_fp_top & 7;
	const double v = g_fp_stack[top];
	uint32_t high;
	memcpy(&high, (const uint8_t *)&g_fp_stack[top] + 4, 4);
	if (__builtin_expect(EXPONENT(high) < 1023 + 31, 1)) {
		const int32_t r = (int32_t)v;
		g_eax = (uint32_t)r;
		g_edx = (uint32_t)(r >> 31);
	} else {
		const uint64_t r = (uint64_t)recomp_ftol2(v);
		g_eax = (uint32_t)r;
		g_edx = (uint32_t)(r >> 32);
	}
	g_fp_top = (top + 1) & 7;
	g_seh_ebp = g_ebp;
	g_esp += 4;
}

// To a whole number, as frndint does with that control word
static inline double whole(double v, uint32_t high, uint32_t control) {
	const uint32_t way = control >> 10 & 3;
	if (EXPONENT(high) < 1023 + 31 && (way == 1 || way == 2)) {
		double r = (double)(int32_t)v;
		if (way == 1 ? r > v : r < v)
			r += way == 1 ? -1 : 1;
		return r == 0 ? copysign(0, v) : r;
	}
	return recomp_frndint(v, (uint16_t)control);
}

static inline void push_x87(double v) {
	g_fp_top = (g_fp_top + 7) & 7;
	g_fp_stack[g_fp_top] = v;
}

// frndint of a double
void sub_0023D8F7(void) {
	RECOMP_PROF_ENTER(0x0023D8F7u);
	const uint8_t *s = HOST(g_esp);
	push_x87(whole(F64(s, 4), U32(s, 8), g_fp_control_word));
	g_esp += 4;
}

// The library's error handlers get the operands, and give back the control word
static __attribute__((noinline)) void floor_error(double v, double r, uint32_t kind, uint32_t control) {
	const uint32_t sp = g_esp;
	RECOMP_PROF_ENTER(0x00239B47u);
	g_fp_control_word = (uint16_t)MEM32(0x2DB028);
	PUSH(control);
	if (kind) {
		g_esp -= 8;
		MEMD(g_esp) = r;
	}
	g_esp -= 8;
	MEMD(g_esp) = v;
	PUSH(0xB);
	if (kind) {
		PUSH(kind);
		CALL(0x00239C13u, sub_0023D857);
	} else
		CALL(0x00239B9Du, sub_0023D804);
	g_esp = sp + 4;
}

// floor
void sub_00239B47(void) {
	RECOMP_PROF_ENTER(0x00239B47u);
	const uint8_t *s = HOST(g_esp);
	const double v = F64(s, 4);
	const uint32_t low = U32(s, 4), high = U32(s, 8);
	const uint32_t control = (uint32_t)(int32_t)(int16_t)g_fp_control_word;

	g_seh_ebp = g_ebp;
	if (__builtin_expect(EXPONENT(high) == 0x7FF, 0) && (low || high << 12)) {
		// Not a number, quiet or not
		if (high & 0x80000)
			floor_error(v, 0, 0, control);
		else
			floor_error(v, v + MEMD(0x29D470), 8, control);
		return;
	}
	const double r = whole(v, high, MEM32(0x2DB028));
	if (r != v && !(control & 0x20)) {
		floor_error(v, r, 0x10, control);
		return;
	}
	push_x87(r);
	g_esp += 4;
}

/* ---- The sound mixer: it keeps the sound lock while it works, and the game waits ---- */

// Linear resampling: (count, from, to, &position, &fraction, step, fraction step)
void sub_00188FE0(void) {
	RECOMP_PROF_ENTER(0x00188FE0u);
	const uint8_t *s = HOST(g_esp);
	int n = (int)U32(s, 4);
	const uint8_t *from = HOST(U32(s, 8));
	uint8_t *to = HOST(U32(s, 12));
	uint8_t *position = HOST(U32(s, 16)), *fraction = HOST(U32(s, 20));
	const uint32_t step = U32(s, 24), fraction_step = U32(s, 28);
	uint32_t at = U32(position, 0), f = U32(fraction, 0);
	const v4 unit = load4(HOST(0x2D44D0));
	const float unit1 = F32(HOST(0x2D44D0), 0);

// The lowest bit of the fraction is lost at every step
#define NEXT() do { const uint32_t _f = (f & ~1u) + fraction_step; at += step + (_f < fraction_step); f = _f; } while (0)
	for (; n >= 8; n -= 8)
		for (int half = 0; half < 2; half++, to += 16) {
			uint32_t a[4], b[4], part[4];
#pragma GCC unroll 4
			for (int i = 0; i < 4; i++) {
				const uint8_t *p = from + (int32_t)(at * 4);
				a[i] = U32(p, 0);
				b[i] = U32(p, 4);
				part[i] = f >> 1;
				NEXT();
			}
			const v4 first = join(a[0], a[1], a[2], a[3]);
			const v4 slope = sub4(join(b[0], b[1], b[2], b[3]), first);
			store4(to, add4(mul4(slope, mul4(ints4(part[0], part[1], part[2], part[3]), unit)), first));
		}
	for (n &= 7; n; n--, to += 4) {
		const uint8_t *p = from + (int32_t)(at * 4);
		const float first = F32(p, 0);
		F32(to, 0) = first + (F32(p, 4) - first) * ((float)(int32_t)(f >> 1) * unit1);
		NEXT();
	}
#undef NEXT
	U32(fraction, 0) = f;
	U32(position, 0) = at;
	g_seh_ebp = g_ebp;
	g_esp += 4;
}

// EA XA: 15 bytes give 28 samples, each from the two before it
void sub_0018B350(void) {
	RECOMP_PROF_ENTER(0x0018B350u);
	const uint32_t decoder = MEM32(g_esp + 4);
	uint8_t *d = HOST(decoder);
	const uint8_t *scale1 = HOST(0x2D49B8), *scale2 = HOST(0x2D49C8), *steps = HOST(0x2D49D8);

	while ((int32_t)U32(d, 0) > 0) {
		const uint8_t *from = HOST(U32(d, 12));
		const uint32_t kind = U8(from, 0);
		U32(d, 0) -= 28;
		if (kind == 0xEE) {
			// The samples as they are
			const uint32_t eax = g_eax, ecx = g_ecx, edx = g_edx, ebx = g_ebx, esi = g_esi, edi = g_edi, ebp = g_ebp, seh_ebp = g_seh_ebp;
			PUSH(decoder);
			CALL(0x0018B38Du, sub_0018B1A0);
			g_esp += 4;
			g_eax = eax, g_ecx = ecx, g_edx = edx, g_ebx = ebx, g_esi = esi, g_edi = edi, g_ebp = ebp, g_seh_ebp = seh_ebp;
			continue;
		}
		uint8_t *to = HOST(U32(d, 16));
		const float k1 = F32(scale1, (kind >> 4) * 4), k2 = F32(scale2, (kind >> 4) * 4);
		const uint8_t *step = steps + (kind & 15) * 64;
		float y1 = F32(d, 4), y2 = F32(d, 8);
		for (int i = 0; i < 14; i++) {
			const uint32_t pair = U8(from, 1 + i);
			y2 = (y1 * k1 + F32(step, (pair >> 4) * 4)) + y2 * k2;
			F32(to, i * 8) = y2;
			y1 = (y2 * k1 + F32(step, (pair & 15) * 4)) + y1 * k2;
			F32(to, i * 8 + 4) = y1;
		}
		F32(d, 4) = y1;
		F32(d, 8) = y2;
		U32(d, 12) += 15;
		U32(d, 16) += 112;
	}
	g_ebp = g_seh_ebp;
	g_esp += 4;
}

// to += from * volume: (count, volume, from, to)
void sub_00180C10(void) {
	RECOMP_PROF_ENTER(0x00180C10u);
	const uint8_t *s = HOST(g_esp);
	int n = (int)U32(s, 4);
	const float volume = F32(s, 8);
	const uint8_t *from = HOST(U32(s, 12));
	uint8_t *to = HOST(U32(s, 16));
	const v4 volumes = all4(volume);

	while (n & 15) {
		n--;
		F32(to, n * 4) = F32(from, n * 4) * volume + F32(to, n * 4);
	}
	for (n -= 4; n >= 0; n -= 4)
		store4(to + n * 4, add4(mul4(load4(from + n * 4), volumes), load4(to + n * 4)));
	g_seh_ebp = g_ebp;
	g_esp += 4;
}

// Asks a source for its samples and leaves them as 16 bits: (sound, count, samples, to)
void sub_00181690(void) {
	RECOMP_PROF_ENTER(0x00181690u);
	const uint32_t sp = g_esp;
	const uint8_t *s = HOST(sp), *sound = HOST(U32(s, 4));
	const uint32_t source = U32(sound, 8), count = U32(s, 8), samples = U32(s, 12), out = U32(s, 16);

	const uint32_t ebp = g_ebp = g_seh_ebp;
	if (source) {
		const uint32_t ebx = g_ebx, esi = g_esi, edi = g_edi;
		PUSH(ebx);
		PUSH(esi);
		PUSH(edi);
		g_ebx = count, g_esi = samples, g_edi = out, g_edx = out, g_eax = source;
		g_ecx = U8(sound, 0x1A);
		PUSH(g_ecx);
		PUSH(samples);
		PUSH(out);
		PUSH(count);
		PUSH(source);
		recomp_func_t read = guest_function(MEM32(source), 0x001816B5u);
		if (read)
			CALL(0x001816B7u, read);
		else
			g_eax = 0;
		g_esp = sp;
		g_ebx = ebx, g_esi = esi, g_edi = edi, g_ebp = g_seh_ebp = ebp;
		if ((int32_t)g_eax <= 0) {
			g_esp = sp + 4;
			return;
		}
	}
	uint8_t *p = HOST(samples), *to = HOST(out);
	const float round = F32(HOST(0x2A5B8C), 0);
	for (uint32_t i = 0; i < count; i++) {
		// Adding this number leaves the sample in the 20 low bits
		union { float f; int32_t i; } v = { F32(p, i * 4) + round };
		F32(p, i * 4) = v.f;
		const int32_t sample = (int32_t)((uint32_t)v.i << 12) >> 12;
		U16(to, i * 2) = sample > 32767 ? 32767 : sample < -32768 ? -32768 : sample;
	}
	g_eax = count;
	g_esp = sp + 4;
}

/* ---- Animation ---- */

// Between two rotations, the short way, and made unit again: (amount, a, b, to)
void sub_00014150(void) {
	RECOMP_PROF_ENTER(0x00014150u);
	const uint8_t *s = HOST(g_esp);
	const v4 a = load4(HOST(U32(s, 8))), b = load4(HOST(U32(s, 12))), t = all4(F32(s, 4));
	uint8_t *to = HOST(U32(s, 16));
	float p[4] __attribute__((aligned(16)));

	store4(p, mul4(a, b));
	// Not greater than zero: also what is not a number
	const v4 r = p[0] + p[2] + p[1] + p[3] > 0 ? add4(mul4(sub4(b, a), t), a) : sub4(a, mul4(add4(a, b), t));
	store4(p, mul4(r, r));
	store4(to, mul4(r, all4(1 / sqrtf(p[2] + p[3] + p[1] + p[0]))));
	g_ecx = U32(s, 8);
	g_edx = U32(s, 12);
	g_eax = U32(s, 16);
	g_esp += 4;
}

/* ---- Videos: EA's MAD decoder ---- */

// Until the translated code is generated again without these functions

#define COEFFICIENTS 0x308C80u // the block being read, eight rows of eight
#define HALFWAY 0x308B80u // the same block between the two passes
#define QUANTIZER 0x307568u
#define ZIGZAG 0x2BA180u
#define CLAMP 0x308978u // 512 bytes: a sample of 9 bits with sign to a byte
#define STREAM 0x308B78u // where the next 16 bits come from
#define BITS 0x307D68u // the next ones, from the top
#define BITS_LEFT 0x307160u

// The transform's factors, 16 bits of fraction
static const int32_t factors[4] __attribute__((aligned(16))) = { 0x61F8, 0x8A8C, 0xB505, 0x14E7B };

#ifdef __ARM_NEON
typedef int32x4_t i4;
#define iload4(p) vreinterpretq_s32_u8(vld1q_u8((const uint8_t *)(p)))
#define istore4(p, v) vst1q_u8((uint8_t *)(p), vreinterpretq_u8_s32(v))
#define iadd(a, b) vaddq_s32(a, b)
#define isub(a, b) vsubq_s32(a, b)
// (v * factor + 0x8000) >> 16 from the whole 64-bit product, as the game's imul, shr and adc do.
// The factors stay in a vector register: f is that register
#define fixed_half(half, f, n) vrshrn_n_s64(vmull_lane_s32(half, (n) < 2 ? vget_low_s32(f) : vget_high_s32(f), (n) & 1), 16)
#define fixed(v, f, n) vcombine_s32(fixed_half(vget_low_s32(v), f, n), fixed_half(vget_high_s32(v), f, n))
#else
typedef uint32_t i4;
#define iadd(a, b) ((a) + (b))
#define isub(a, b) ((a) - (b))
#define fixed(v, f, n) ((uint32_t)(((int64_t)(int32_t)(v) * factors[n] + 0x8000) >> 16))
#endif

struct eight {
	i4 v[8];
};

// One pass of the inverse transform over eight values
static inline __attribute__((always_inline)) struct eight idct8(const struct eight x, const i4 f) {
	const i4 d53 = isub(x.v[5], x.v[3]), s53 = iadd(x.v[5], x.v[3]), d17 = isub(x.v[1], x.v[7]), s17 = iadd(x.v[1], x.v[7]);
	const i4 both = iadd(d17, d53), d = isub(s17, s53), d26 = isub(x.v[2], x.v[6]);
	const i4 z = fixed(both, f, 0);
	const i4 a = iadd(fixed(d53, f, 1), z);
	const i4 b = fixed(d, f, 2);
	const i4 c = isub(fixed(d17, f, 3), z);
	const i4 p0 = iadd(iadd(s53, s17), c), p1 = iadd(c, b), p2 = iadd(b, a);
	const i4 e0 = iadd(x.v[0], x.v[4]), e1 = isub(x.v[0], x.v[4]);
	const i4 m = fixed(d26, f, 2);
	const i4 n = iadd(iadd(x.v[2], x.v[6]), m);
	const i4 q0 = iadd(e0, n), q1 = iadd(e1, m), q2 = isub(e1, m), q3 = isub(e0, n);
	const struct eight r = { { iadd(q0, p0), iadd(q1, p1), iadd(q2, p2), iadd(q3, a), isub(q3, a), isub(q2, p2), isub(q1, p1), isub(q0, p0) } };
	return r;
}

#ifdef __ARM_NEON
// Four rows of four to four columns, twice
#define TURN4(v, i) do { \
		const int32x4x2_t _a = vtrnq_s32(v[i], v[i + 1]), _b = vtrnq_s32(v[i + 2], v[i + 3]); \
		v[i] = vcombine_s32(vget_low_s32(_a.val[0]), vget_low_s32(_b.val[0])); \
		v[i + 1] = vcombine_s32(vget_low_s32(_a.val[1]), vget_low_s32(_b.val[1])); \
		v[i + 2] = vcombine_s32(vget_high_s32(_a.val[0]), vget_high_s32(_b.val[0])); \
		v[i + 3] = vcombine_s32(vget_high_s32(_a.val[1]), vget_high_s32(_b.val[1])); \
	} while (0)
static inline __attribute__((always_inline)) struct eight columns(struct eight x) {
	TURN4(x.v, 0);
	TURN4(x.v, 4);
	return x;
}

// Four rows of coefficients, each through the first pass: their four columns of the block halfway
static inline __attribute__((always_inline)) struct eight first_pass(const uint8_t *from, uint8_t *half, const i4 f) {
	const struct eight rows = { { iload4(from), iload4(from + 32), iload4(from + 64), iload4(from + 96),
		iload4(from + 16), iload4(from + 48), iload4(from + 80), iload4(from + 112) } };
	const struct eight x = idct8(columns(rows), f);
	istore4(half, x.v[0]);
	istore4(half + 32, x.v[1]);
	istore4(half + 64, x.v[2]);
	istore4(half + 96, x.v[3]);
	istore4(half + 128, x.v[4]);
	istore4(half + 160, x.v[5]);
	istore4(half + 192, x.v[6]);
	istore4(half + 224, x.v[7]);
	return x;
}

// Four rows of the block halfway, given as their left and right halves, to four of the result
static inline __attribute__((always_inline)) void second_pass(i4 l0, i4 l1, i4 l2, i4 l3, i4 r0, i4 r1, i4 r2, i4 r3, uint8_t *to, int32_t step, const i4 f) {
	const struct eight rows = { { l0, l1, l2, l3, r0, r1, r2, r3 } };
	const struct eight x = columns(idct8(columns(rows), f));
	istore4(to, x.v[0]);
	istore4(to + 16, x.v[4]);
	istore4(to + step, x.v[1]);
	istore4(to + step + 16, x.v[5]);
	istore4(to + step * 2, x.v[2]);
	istore4(to + step * 2 + 16, x.v[6]);
	istore4(to + step * 3, x.v[3]);
	istore4(to + step * 3 + 16, x.v[7]);
}
#endif

// The block's inverse transform: (to, ints from one row to the next). Each row of coefficients
// goes through first and lands as a column; the rows of that give the rows of the result
void sub_00246930(void) {
	RECOMP_PROF_ENTER(0x00246930u);
	const uint8_t *s = HOST(g_esp), *from = HOST(COEFFICIENTS);
	uint8_t *half = HOST(HALFWAY), *to = HOST(U32(s, 4));
	const int32_t step = (int32_t)(U32(s, 8) * 4);
#ifdef __ARM_NEON
	const i4 f = vld1q_s32(factors);
	const struct eight l = first_pass(from, half, f), r = first_pass(from + 128, half + 16, f);
	second_pass(l.v[0], l.v[1], l.v[2], l.v[3], r.v[0], r.v[1], r.v[2], r.v[3], to, step, f);
	second_pass(l.v[4], l.v[5], l.v[6], l.v[7], r.v[4], r.v[5], r.v[6], r.v[7], to + step * 4, step, f);
#else
	for (int i = 0; i < 8; i++) {
		struct eight x;
		for (int k = 0; k < 8; k++)
			x.v[k] = U32(from, i * 32 + k * 4);
		x = idct8(x, 0);
		for (int k = 0; k < 8; k++)
			U32(half, k * 32 + i * 4) = x.v[k];
	}
	for (int i = 0; i < 8; i++) {
		struct eight x;
		for (int k = 0; k < 8; k++)
			x.v[k] = U32(half, i * 32 + k * 4);
		x = idct8(x, 0);
		for (int k = 0; k < 8; k++)
			U32(to, step * i + k * 4) = x.v[k];
	}
#endif
	// What the last row left in them
	to += step * 7;
	g_eax = U32(to, 12);
	g_ecx = U32(to, 16);
	g_edx = U32(to, 20);
	g_ebp = g_seh_ebp;
	g_esp += 4;
}

// A block with only its first coefficient: eax = to, ecx = ints from one row to the next
void sub_00246086(void) {
	RECOMP_PROF_ENTER(0x00246086u);
	uint8_t *to = HOST(g_eax);
	const uint32_t step = g_ecx << 2, value = MEM32(COEFFICIENTS);

	for (int i = 0; i < 8; i++, to += (int32_t)step) {
#ifdef __ARM_NEON
		const uint8x16_t v = vreinterpretq_u8_u32(vdupq_n_u32(value));
		vst1q_u8(to, v);
		vst1q_u8(to + 16, v);
#else
		for (int k = 0; k < 8; k++)
			U32(to, k * 4) = value;
#endif
	}
	g_eax += step * 8;
	g_ecx = step;
	g_edx = 0;
	g_esp += 4;
}

// A block kept from the frame before: eax = its bytes, ecx = to, edx = added to each, (bytes to the next row)
static inline void block_from_bytes(int row) {
	const uint8_t *from = HOST(g_eax);
	uint8_t *to = HOST(g_ecx);
	const uint32_t step = MEM32(g_esp + 4), add = g_edx;

	for (int i = 0; i < 8; i++, from += (int32_t)step, to += row) {
#ifdef __ARM_NEON
		// Only the low 16 bits of the sum stay, as the high half of each int
		const uint16x8_t v = vaddq_u16(vmovl_u8(vld1_u8(from)), vdupq_n_u16((uint16_t)add));
		const uint16x8x2_t wide = vzipq_u16(vdupq_n_u16(0), v);
		vst1q_u8(to, vreinterpretq_u8_u16(wide.val[0]));
		vst1q_u8(to + 16, vreinterpretq_u8_u16(wide.val[1]));
#else
		for (int k = 0; k < 8; k++)
			U32(to, k * 4) = (U8(from, k) + add) << 16;
#endif
	}
	g_eax += step * 8;
	g_ecx += (uint32_t)row * 8;
	g_esp += 4;
}

// Luma: the block is a quarter of 16 by 16
void sub_002460DB(void) {
	RECOMP_PROF_ENTER(0x002460DBu);
	block_from_bytes(0x40);
}

// Chroma
void sub_0024614B(void) {
	RECOMP_PROF_ENTER(0x0024614Bu);
	block_from_bytes(0x20);
}

#ifdef __ARM_NEON
// The table as the game fills it, which the vector code works out instead of reading it.
// Nothing else writes it. Byte 255 is the one the game leaves out: whatever is there
static inline int plain_clamp(const uint8_t *table) {
	static uint8_t seen;
	if (!seen) {
		for (int i = 0; i < 512; i++)
			if (i != 255 && table[i] != (i < 128 ? i + 128 : i < 256 ? 255 : i < 384 ? 0 : i - 384))
				return 0;
		seen = 1;
	}
	return 1;
}

// Eight ints to eight bytes: bits 16 to 24 of each
static inline uint8x8_t clamp8(const uint8_t *p, uint8x8_t odd) {
	const int16x8_t high = vreinterpretq_s16_u16(vld2q_u16((const uint16_t *)p).val[1]);
	const int16x8_t v = vshrq_n_s16(vshlq_n_s16(high, 7), 7);
	return vbsl_u8(vmovn_u16(vceqq_s16(v, vdupq_n_s16(255))), odd, vqmovun_s16(vaddq_s16(v, vdupq_n_s16(128))));
}
#endif

// A square of ints to bytes: ecx = from, eax = to, (bytes to the next row)
static inline void block_to_bytes(int size) {
	const uint8_t *from = HOST(g_ecx), *table = HOST(CLAMP);
	uint8_t *to = HOST(g_eax);
	const int32_t step = (int32_t)MEM32(g_esp + 4);

#ifdef __ARM_NEON
	if (__builtin_expect(plain_clamp(table), 1)) {
		const uint8x8_t odd = vdup_n_u8(table[255]);
		for (int i = 0; i < size; i++, from += size * 4, to += step)
			for (int k = 0; k < size; k += 8)
				vst1_u8(to + k, clamp8(from + k * 4, odd));
	} else
#endif
	for (int i = 0; i < size; i++, from += size * 4, to += step)
		for (int k = 0; k < size; k++)
			U8(to, k) = U8(table, U16(from, k * 4 + 2) & 0x1FF);
	const uint32_t last = U16(from, -2) & 0x1FF;
	g_eax = 0x1FF;
	g_ecx += (uint32_t)(size * size * 4);
	g_edx = (last & 0x100) | U8(table, last);
	g_esp += 4;
}

// Luma, 16 by 16
void sub_002461BB(void) {
	RECOMP_PROF_ENTER(0x002461BBu);
	block_to_bytes(16);
}

// Chroma, 8 by 8
void sub_002462E7(void) {
	RECOMP_PROF_ENTER(0x002462E7u);
	block_to_bytes(8);
}

// Reads a block's coefficients, already scaled; eax = one past the last one's place
void sub_00246A95(void) {
	RECOMP_PROF_ENTER(0x00246A95u);
	uint8_t *block = HOST(COEFFICIENTS);
	const uint8_t *scale = HOST(QUANTIZER), *order = HOST(ZIGZAG);
	const uint8_t *codes = HOST(0x307D70), *long_codes = HOST(0x307868), *more_codes = HOST(0x308578);
	uint32_t stream = MEM32(STREAM), bits = MEM32(BITS), left = MEM32(BITS_LEFT);
	const uint8_t *from = HOST(stream);
	uint32_t at = 1, entry, ecx;

// The shift takes five bits of the count; the bits left, all of it
#define SKIP(n) do { \
		ecx = (n); \
		bits <<= ecx & 31; \
		left -= ecx; \
		if ((int32_t)left < 16) { \
			ecx = 16 - left; \
			left += 16; \
			bits |= (uint32_t)U16(from, 0) << (ecx & 31); \
			from += 2; \
			stream += 2; \
		} \
	} while (0)
	U32(block, 0) = (uint32_t)(int8_t)(bits >> 24) * U32(scale, 0);
	SKIP(8);
	memset(block + 4, 0, 63 * 4);
	for (;;) {
		entry = U32(codes, (bits >> 23) * 4);
		uint32_t length = entry & 0xFF;
		if (length > 9) {
			if (!(length & 0x20)) {
				// A longer code: its table goes by the eight bits after the first ones
				if (length & 0x10) {
					SKIP(6);
					entry = U32(more_codes, (bits >> 24) * 4);
				} else {
					SKIP(9);
					entry = U32(long_codes, (bits >> 24) * 4);
				}
				length = entry & 0xFF;
			} else if (length & 0x10) {
				SKIP(2);
				break;
			} else {
				// Run and level as they are
				SKIP(6);
				entry = bits;
				length = 16;
			}
		}
		SKIP(length);
		at += (uint32_t)((int32_t)entry >> 16) & 0x3F;
		const uint32_t level = (uint32_t)((int32_t)entry >> 22);
		if (__builtin_expect(at < 64 && U32(order, at * 4) < 64, 1)) {
			const uint32_t place = U32(order, at * 4) * 4;
			U32(block, place) = level * U32(scale, place);
		} else {
			// A broken stream writes anywhere, the reader's own state too
			MEM32(STREAM) = stream;
			MEM32(BITS) = bits;
			MEM32(BITS_LEFT) = left;
			const uint32_t place = MEM32(ZIGZAG + at * 4) << 2;
			MEM32(COEFFICIENTS + place) = level * MEM32(QUANTIZER + place);
			stream = MEM32(STREAM);
			bits = MEM32(BITS);
			left = MEM32(BITS_LEFT);
			from = HOST(stream);
		}
		at++;
	}
#undef SKIP
	MEM32(STREAM) = stream;
	MEM32(BITS) = bits;
	MEM32(BITS_LEFT) = left;
	g_eax = at;
	g_ecx = ecx;
	g_edx = entry;
	g_ebp = g_seh_ebp;
	g_esp += 4;
}

// The frame's planes to the texture, two pixels in each word: (y, u, v, to, end of to)
void sub_001C1A07(void) {
	RECOMP_PROF_ENTER(0x001C1A07u);
	const uint8_t *s = HOST(g_esp);
	const uint8_t *y = HOST(U32(s, 4)), *u = HOST(U32(s, 8)), *v = HOST(U32(s, 12));
	uint8_t *to = HOST(U32(s, 16));
	// It writes before it compares
	const uint32_t words = ((U32(s, 20) - U32(s, 16) - 4) >> 2) + 1;
	uint32_t n = words;

#ifdef __ARM_NEON
	for (; n >= 16; n -= 16, y += 32, u += 16, v += 16, to += 64) {
		const uint8x16x2_t luma = vld2q_u8(y);
		const uint8x16x4_t pixels = { { luma.val[0], vld1q_u8(u), luma.val[1], vld1q_u8(v) } };
		__builtin_prefetch(y + 128);
		__builtin_prefetch(u + 64);
		__builtin_prefetch(v + 64);
		vst4q_u8(to, pixels);
	}
#endif
	for (; n; n--, y += 2, u++, v++, to += 4)
		U32(to, 0) = (uint32_t)U8(v, 0) << 24 | U8(y, 1) << 16 | U8(u, 0) << 8 | U8(y, 0);
	g_eax = U32(s, 20);
	g_ecx = U32(s, 4) + words * 2;
	g_edx = U32(s, 8) + words;
	g_ebp = g_seh_ebp;
	g_esp += 4;
}

/* ---- Streams from the disc ---- */

// The next chunk of a stream (request): 0 if there is none yet. The original looks at how much there is and where without the
// lock, and the reading thread writes them in that order: with a core for each, an old place came with a new amount, and
// the search below never ended. One processor hid it on the Xbox
void sub_002389C1(void) {
	RECOMP_PROF_ENTER(0x002389C1u);
	const uint32_t request = MEM32(g_esp + 4), stream = request ? MEM32(request) : 0;
	uint32_t chunk = 0;
	if (stream && MEM32(stream) == 0x4D525453) {
		PUSH(stream + 4);
		CALL(0x00238A0Cu, sub_00166F09);
		g_esp += 4;
		if (MEM32(request + 8)) {
			chunk = MEM32(request + 12);
			const uint32_t size = MEM32(chunk + 4) & 0xFFFFFF, left = MEM32(request + 8) - size;
			MEM32(chunk + 4) = size;
			MEM32(request + 8) = left;
			if ((int32_t)left > 0) {
				const uint32_t mark = MEM32(request + 4) << 24;
				uint32_t next = chunk + size, word;
				while (((word = MEM32(next + 4)) & 0xFF000000u) != mark)
					next = MEM32(next) == 0xFFFFFFFFu ? MEM32(stream + 0x40) : next + (word & 0xFFFFFF);
				MEM32(request + 12) = next;
			}
		}
		PUSH(stream + 4);
		CALL(0x00238A20u, sub_00166F18);
		g_esp += 4;
	}
	g_eax = chunk;
	g_esp += 4;
}

/* ---- Waits the game can do without ---- */

// The sound library's mutex, if nobody has it. Its thread keeps it while it mixes: about 1 ms of each frame went in waiting
static int sound_free(void) {
	const uint32_t sp = g_esp;
	PUSH(0);
	PUSH(MEM32(0x2F7B1C));
	CALL(0x001C236Du, sub_0015B35A);
	g_esp = sp;
	return !g_eax;
}

static void sound_done(void) {
	const uint32_t sp = g_esp;
	PUSH(MEM32(0x2F7B1C));
	CALL(0x001C237Bu, sub_0015B2A4);
	g_esp = sp;
}

// Feeds the streams, once a frame. Busy: the next frame will do, up to three times
void sub_00172BF0(void) {
	static int skipped;
	if (skipped < 3 && !sound_free()) {
		skipped++;
		g_eax = 0;
		g_esp += 4;
		return;
	}
	const int held = skipped < 3;
	skipped = 0;
	sub_00172BF0_game();
	if (held)
		sound_done();
}

// ecx = voice: is it still playing? Busy: what it answered the last time, up to three times. A yes is good for a tenth of a
// second: the game asks more than once a frame, and with the mixer at work it was soon waiting again. FIFS_VOICE_WAIT=1: not so
void sub_000BEE80(void) {
	static struct {
		uint32_t voice, answer, times;
		int64_t when;
	} last[128];
	static int strict = -1;
	if (strict < 0) {
		const char *e = getenv("FIFS_VOICE_WAIT");
		strict = e && e[0] == '1';
	}
	const uint32_t voice = g_ecx, i = strict ? voice >> 4 & 31 : voice * 0x9E3779B1u >> 25;
	int held = 0;
	const int fresh = !strict && (last[i].answer & 0xFF) && (int64_t)xbox_ReadTimeStampCounter() - last[i].when < 73333333;
	// A no is only good while nothing has been started since (+0x1C, its state: 0 finished): remembered from the sound before, it
	// would say that the new one is over
	const int known = (last[i].answer & 0xFF) || !MEM32(voice + 0x1C);
	if (last[i].voice == voice && !MEM32(voice + 0x20) && known && (fresh || last[i].times < 3)) {
		held = sound_free();
		if (!held) {
			last[i].times++;
			g_eax = last[i].answer;
			g_esp += 4;
			return;
		}
	}
	g_ecx = voice;
	sub_000BEE80_game();
	last[i].voice = voice;
	last[i].answer = g_eax;
	last[i].times = 0;
	last[i].when = xbox_ReadTimeStampCounter();
	if (held) {
		sound_done();
		g_eax = last[i].answer;
	}
}

#define IN_USE(p) (MEM32(p) & 0x780000)

static inline int gpu_pending(uint32_t device, uint32_t fence) {
	const uint32_t now = MEM32(device + 0x2C);
	return fence && now - fence < now - MEM32(MEM32(device + 0x30));
}

// A vertex buffer about to be filled that is still to be drawn: it changes places with a spare one of its size. The spare ones
// are shared by all of that size: each match has its buffers in other places, and kept by address they were all given out in the first
static void fresh_buffer(uint32_t buffer, uint32_t size) {
	static struct {
		uint32_t size, count, next, used, extra[32];
	} spare[48];
	static uint32_t kept;	// bytes
	const uint32_t device = MEM32(0x2612D8);
	uint32_t found = 0;
	if (!device || !buffer || !size || size > 0x40000 || IN_USE(buffer) || !gpu_pending(device, MEM32(buffer + 8)))
		return;
	const uint32_t now = sceKernelGetProcessTimeWide() >> 20;	// seconds, more or less
	int i = 0, old = 0;
	for (; i < 48 && spare[i].size && spare[i].size != size; i++)
		if (spare[i].used < spare[old].used)
			old = i;
	if (i == 48 || (!spare[i].size && kept >= 0x300000)) {	// the size not asked for in the longest time leaves
		if (now - spare[old].used < 30)
			return;
		const uint32_t sp = g_esp;
		for (uint32_t k = 0; k < spare[old].count; k++) {
			PUSH(spare[old].extra[k]);
			CALL(0x0019F104u, sub_00257D40);
			g_esp = sp;
		}
		kept -= spare[old].size * spare[old].count;
		i = old;
		memset(&spare[i], 0, sizeof(spare[i]));
	}
	spare[i].size = size;
	spare[i].used = now;
	for (uint32_t k = 0; k < spare[i].count && !found; k++) {	// from the one given longest ago
		const uint32_t at = (spare[i].next + k) % spare[i].count;
		if (!gpu_pending(device, MEM32(spare[i].extra[at] + 8))) {
			found = spare[i].extra[at];
			spare[i].next = at + 1;
		}
	}
	if (!found && spare[i].count < 32 && kept < 0x300000) {
		const uint32_t sp = g_esp;
		PUSH(size);
		CALL(0x0019F172u, sub_00258070);
		g_esp = sp;
		if (!(found = g_eax))
			return;
		spare[i].extra[spare[i].count++] = found;
		spare[i].next = 0;
		kept += size;
		static uint32_t told;
		if (kept >> 18 != told) {
			told = kept >> 18;
			fprintf(stderr, "[GAME] spare vertex buffers: %u KB\n", kept >> 10);
		}
	}
	if (found)
		for (int k = 4; k <= 8; k += 4) {
			const uint32_t t = MEM32(buffer + k);
			MEM32(buffer + k) = MEM32(found + k);
			MEM32(found + k) = t;
		}
}

// ecx = three vertex buffers that take turns, (offset, size, address): the next one, to be filled
void sub_0019F290(void) {
	const uint32_t set = g_ecx;
	if (!MEM8(set + 0x28)) {
		fresh_buffer(MEM32(set + 4 + (MEM32(set + 0x1C) + 1) % 3 * 4), MEM32(set + 0x20));
		g_ecx = set;
	}
	sub_0019F290_game();
}

extern void sub_0019A220_game(void);

// The replays, after the faces in the bars: wait until the chip has drawn everything so far. What follows only draws the
// names, in order anyway, and the wait kept the three threads from overlapping (38 fps). FIFS_BLOCK=1 leaves it
void sub_0019A220(void) {
	static int keep = -1;
	if (keep < 0) {
		const char *value = getenv("FIFS_BLOCK");
		keep = value && value[0] == '1';
	}
	if (keep) {
		sub_0019A220_game();
		return;
	}
	g_eax = (g_eax & ~0xFFu) | 1;
	g_esp += 8;
}

/* ---- Menus ---- */

// A screen opens on the row in tokenTabIndex (100 the first; 99, none), which the game sends when it hears that the screen is
// there, and its buttons look at it as they load. Off a memory card the screen may start before the answer, and it took the row
// meant for another: LOAD SAVED GAME had no row 5 to highlight, and its buttons did nothing. Now the number is forgotten when
// the game says where to go next, and is not sent to a screen that has already highlighted a row
extern void sub_0022BB40(void);
extern void sub_0022B900_game(void);
extern void sub_0022B980_game(void);
extern void sub_0009B0B0_game(void);
extern void sub_0008CF30_game(void);
static uint32_t screen_open;	// The last one that highlighted a row
static int answer_late;

// Which screen a message is about
static uint32_t menu_screen(uint32_t message) {
	g_esp -= 8;
	MEM32(g_esp + 4) = MEM32(0x2BF3E8);
	MEM32(g_esp) = 0;
	g_ecx = message;
	sub_0022BB40();
	return g_eax ? MEM32(g_eax + 4) : 0;
}

// ecx = answer, (name, text)
void sub_0022B900(void) {
	const uint32_t answer = g_ecx;
	const int leaving = MEM32(g_esp + 4) == MEM32(0x2BF3C8);
	sub_0022B900_game();
	if (leaving) {
		g_esp -= 12;
		MEM32(g_esp + 8) = 99;
		MEM32(g_esp + 4) = MEM32(0x2BF3F8);
		MEM32(g_esp) = 0;
		g_ecx = answer;
		sub_0022B980_game();
	}
}

// ecx = answer, (name, number)
void sub_0022B980(void) {
	if (answer_late && MEM32(g_esp + 4) == MEM32(0x2BF3F8))
		MEM32(g_esp + 8) = 99;
	sub_0022B980_game();
}

// ecx = message, (answer): a screen is there
void sub_0009B0B0(void) {
	const uint32_t message = g_ecx, screen = menu_screen(message);
	answer_late = screen && screen == screen_open;
	if (!answer_late)
		screen_open = 0;
	g_ecx = message;
	sub_0009B0B0_game();
	answer_late = 0;
}

// ecx = message, (answer): a row has been highlighted
void sub_0008CF30(void) {
	const uint32_t message = g_ecx;
	screen_open = menu_screen(message);
	g_ecx = message;
	sub_0008CF30_game();
}

/* ---- Time ---- */

// On the Xbox the main loop waits for the screen, so every frame moves the game by one refresh. Here the game runs ahead of
// the drawing and a frame takes 13 ms or 19 to prepare, though the screen shows them 16.7 ms apart: with the time it measures,
// the ball in the air and the players moved in small jerks. Give it one refresh per frame. FIFS_STEADY=0: its own measure
#define XBOX_CLOCK 733333333LL
#define REFRESH    (XBOX_CLOCK / 60)     // (and one step of the physics)

typedef struct {
	int64_t before;   // when the last frame was
	int64_t late;     // how far the game is behind the real time
} pace;

static int pace_on(void) {
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("FIFS_STEADY");
		on = !(e && e[0] == '0');
	}
	return on;
}

// How long this frame lasts for the game. A frame that comes late now and then is not made up for: the picture already waited,
// and a double step after it is a jump. Only when the game is slow for a while, so that it does not go in slow motion
static int64_t pace_step(pace *p, int64_t now) {
	const int64_t took = now - p->before;
	int64_t step = REFRESH;
	p->before = now;
	if (took > REFRESH * 6) {      // back from a load
		p->late = 0;
		return took;
	}
	p->late += took - REFRESH;
	p->late -= p->late / 64;       // forgets it in a second
	if (p->late < 0)
		p->late = 0;
	if (p->late > REFRESH * 3) {
		p->late -= REFRESH;
		step += REFRESH;
	}
	return step;
}

// ecx = the main loop's timer (menus, sound). It adds what has passed since +0x18 and counts its milliseconds from +0x20
extern void sub_0022BF50_game(void);
void sub_0022BF50(void) {
	static pace p;
	static int64_t start, start_set, given;     // given: the time the game has been told
	const uint32_t timer = g_ecx;
	if (pace_on()) {
		const int64_t now = xbox_ReadTimeStampCounter();
		const int64_t base = (int64_t)((uint64_t)MEM32(timer + 0x24) << 32 | MEM32(timer + 0x20));
		if (!start_set || base != start_set) {     // the game has just set it to zero
			start = base;
			given = p.before = (int64_t)((uint64_t)MEM32(timer + 0x1C) << 32 | MEM32(timer + 0x18));
		}
		const int64_t step = pace_step(&p, now);
		const int64_t last = now - step;
		given += step;
		start_set = start + now - given;
		MEM32(timer + 0x18) = (uint32_t)last;
		MEM32(timer + 0x1C) = (uint32_t)(last >> 32);
		MEM32(timer + 0x20) = (uint32_t)start_set;
		MEM32(timer + 0x24) = (uint32_t)(start_set >> 32);
	}
	g_ecx = timer;
	sub_0022BF50_game();
}

// (float *seconds): the match has a clock of its own, for the physics, the players and the ball
extern void sub_00111DA0_game(void);
void sub_00111DA0(void) {
	static pace p;
	const uint32_t seconds = MEM32(g_esp + 4);
	sub_00111DA0_game();
	if (pace_on()) {
		const float most = MEMF(0x2797EC);
		const float s = (float)pace_step(&p, xbox_ReadTimeStampCounter()) / XBOX_CLOCK;
		MEMF(seconds) = s < most ? s : most;
	}
}

/* ---- Language ---- */

// ecx = the texts, (number): opens those of a language. The first call is the game's own at the start, with what it made of the
// Xbox's language, where Spanish does not exist
extern void sub_000E7630_game(void);
void sub_000E7630(void) {
	static int started;
	if (!started++) {
		MEM32(g_esp + 4) = language_now();
		// One saved game for every language. The game names it in each one ("Partie sauvegardée", "Spielstand", "Partida guardada",
		// "Saved Game"), so another language would not see it, and the console refuses the file with that accent
		static const uint32_t names[] = {0x294D30, 0x294D44, 0x294D50};
		for (int i = 0; i < 3; i++)
			memcpy((void *)XBOX_PTR(names[i]), (void *)XBOX_PTR(0x294D64), sizeof("Saved Game"));
	}
	sub_000E7630_game();
}

// Puts a text in the answer that takes the menus to another screen
static void answer_text(uint32_t answer, uint32_t name, const char *text) {
	const uint32_t room = (strlen(text) + 4) & ~3u;
	g_esp -= room;
	const uint32_t at = g_esp;
	memcpy((void *)XBOX_PTR(at), text, strlen(text) + 1);
	g_esp -= 12;
	MEM32(g_esp + 8) = at;
	MEM32(g_esp + 4) = MEM32(name);
	MEM32(g_esp) = 0;
	g_ecx = answer;
	sub_0022B900();
	g_esp += room;
}

// ecx = menus, (answer, key): where to go next. The game looks it up in database/xdbnavto.adf by "<screen>_b<button>_<mode>".
// Its screen to choose the language can be opened from the start too, but no key leads there: the first time it goes between the
// legal notice and the film
#define LEGAL_DONE    0x6ACDB95C	// f_BOOT_0500_bdone_BOOT
#define LANGUAGE_NEXT 0x301AE6B2	// f_BOOT_0200_bnext_BOOT
#define LANGUAGE_PREV 0x66836710	// f_BOOT_0200_bprev_BOOT
#define OPTIONS_NEXT  0xDBBACCAA	// f_BOOT_0200_bnext_OPTIONS
#define CAREER_NEXT   0x4F08D757	// f_BOOT_0200_bnext_RTS
extern void sub_000A3180_game(void);
void sub_000A3180(void) {
	const uint32_t answer = MEM32(g_esp + 4), key = MEM32(g_esp + 8);
	if (key == LEGAL_DONE && !language_chosen()) {
		answer_text(answer, 0x2BF3C8, "BOOT");
		answer_text(answer, 0x2BF3CC, "0200");
		answer_text(answer, 0x2BF3D4, "BOOT");
		answer_text(answer, 0x2BF3D0, "f_bg_default");
		answer_text(answer, 0x2BF3D8, "f_BOOT_0500");
		g_eax = 1;
		g_esp += 12;
		return;
	}
	if (key == LANGUAGE_NEXT || key == LANGUAGE_PREV || key == OPTIONS_NEXT || key == CAREER_NEXT)
		language_choose(MEM32(MEM32(0x2E3724)));
	if (key == LANGUAGE_NEXT || key == LANGUAGE_PREV)
		MEM32(g_esp + 8) = LEGAL_DONE;
	sub_000A3180_game();
}

// (packed, unpacked): EA's RefPack. The language screen has rows, flags and scripts for seven languages, all seven on a European PS2
// and three on the Xbox. Its script takes the first way, with the list ended after Spanish, and then the Xbox's own to hide the
// rows it does not use, from Italian on. Only if the file is the one known
extern void sub_0016F836_game(void);
void sub_0016F836(void) {
	static const struct { uint32_t at, from, to; } change[] = {	// f_BOOT_i_0200.apt, numbers of its .const
		{ 25456,   57,  136 },	// if (_root.console == "ps2"                    -> "xbox"
		{ 25560,   83,   74 },	// P0tabArray0[107] = "DON'T LEAVE"              -> [104]
		{ 22228, 1309,  500 },	// the end of that way: to the end               -> to the rows to hide
		{ 25936,  177,   38 },	// for (i = 3; i < 8; i++) hide                  -> i = 4
	};
	const uint32_t from = MEM32(g_esp + 4), to = MEM32(g_esp + 8);
	const uint8_t *head = (const uint8_t *)XBOX_PTR(from);
	const int screen = head[0] == 0x10 && head[1] == 0xFB && (head[2] << 16 | head[3] << 8 | head[4]) == 453808;
	sub_0016F836_game();
	if (screen && language_have(3)) {
		const uint32_t apt = to + 128;
		unsigned i, known = 0;
		for (i = 0; i < sizeof change / sizeof *change; i++)
			known += MEM32(apt + change[i].at) == change[i].from;
		if (known == sizeof change / sizeof *change)
			for (i = 0; i < known; i++)
				MEM32(apt + change[i].at) = change[i].to;
		fprintf(stderr, "[LANG] the screen to choose: %s\n", known == sizeof change / sizeof *change ? "with Spanish" : "another one, as it is");
	}
}

/* ---- Start-up ---- */

// XAPI looks for the kernel's INIT section, by its header at 0x80010000, to size the processor's cache. There is no kernel
void sub_0015CBD3(void) {
	RECOMP_PROF_ENTER(0x0015CBD3u);
	g_esp += 4;
}

// fifastreet: the guard of EA's music engine (Pathfinder). The game takes it by adding one to a plain counter
// and seeing that it is the only one, and gives it back by taking one away. That is safe on the Xbox's single
// processor; here the game and its sound threads run on different cores, one of the sums gets lost, the
// counter never comes back to zero and the engine turns down every order from then on: no more music in the
// menus, and one song title after another. So nobody touches the counter unless it is free, and an order that
// finds it taken by another thread waits a little instead of being lost. FIFS_MUSIC_GUARD=0 is the game's own
#define MUSIC_GUARD 0x002FC244
#define MUSIC_READY 0x002FC268	// (byte: the engine has been set up)
#define GUARD_WAIT  20000	// us
// The engine's turn in each mix comes with the sound lock taken, and whoever has the guard may be waiting for that lock: the two
// stood still for the 20 ms. That one does not wait: the next mix brings another
#define MIXER_ORDER 0x002234A3
extern void sub_002200FB_game(void);
uint32_t guard_waits, guard_lost;
void sub_002200FB(void) {
	static int on = -1;
	static volatile SceUID owner;
	if (on < 0) {
		const char *s = getenv("FIFS_MUSIC_GUARD");
		on = !s || atoi(s);
	}
	if (!on) {
		sub_002200FB_game();
		return;
	}
	uint32_t *count = (uint32_t *)XBOX_PTR(MUSIC_GUARD);
	const int mixer = MEM32(g_esp) == MIXER_ORDER;
	SceUID self = sceKernelGetThreadId();
	SceUInt64 start = 0;
	int mine = 0;
	for (;;) {
		uint32_t is_free = 0;
		if (__atomic_compare_exchange_n(count, &is_free, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			break;
		if (mixer) {
			guard_lost++;
			g_eax = 0;
			g_esp += 4;
			return;
		}
		if (owner == self && ++mine > 1) {	// (an order from inside another one: turned down, as in the game)
			g_eax = 0;
			g_esp += 4;
			return;
		}
		SceUInt64 now = sceKernelGetProcessTimeWide();
		if (!start) {
			start = now;
			guard_waits++;
		} else if (now - start > GUARD_WAIT) {
			guard_lost++;
			g_eax = 0;
			g_esp += 4;
			return;
		}
		sceKernelDelayThread(50);
	}
	if (!MEM8(MUSIC_READY)) {
		__atomic_store_n(count, 0, __ATOMIC_SEQ_CST);
		g_eax = 0;
		g_esp += 4;
		return;
	}
	owner = self;
	g_eax = 1;
	g_esp += 4;
}
