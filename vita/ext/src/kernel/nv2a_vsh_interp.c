/**
 * NV2A vertex program interpreter. See nv2a_vsh_interp.h for why it exists.
 *
 * Encoding. An instruction is four dwords; dword 0 is unused. Fields, as
 * (dword, lowest bit, width):
 *
 *   ILU op        1 25 3      MAC op        1 21 4
 *   const index   1 13 8      input index   1  9 4   (shared by A, B, C)
 *   A negate      1  8 1      A swizzle     1  0 8   (x y z w, 2 bits each,
 *   A temp        2 28 4      A mux         2 26 2    x highest)
 *   B negate      2 25 1      B swizzle     2 17 8
 *   B temp        2 13 4      B mux         2 11 2
 *   C negate      2 10 1      C swizzle     2  2 8
 *   C temp        2 0 2 (high) : 3 30 2 (low)          C mux 3 28 2
 *   MAC temp mask 3 24 4      temp dest     3 20 4
 *   ILU temp mask 3 16 4      out mask      3 12 4
 *   out to o[]    3 11 1      out address   3  3 8   (0: to c[])
 *   out from ILU  3  2 1      a0.x relative 3  1 1   final 3 0 1
 *
 * Masks are x=8 y=4 z=2 w=1. A source mux of 1 reads a temp, 2 an input,
 * 3 a constant. Temp 12 is oPos. When an instruction carries both a MAC and
 * an ILU op, the ILU's temp write goes to R1 whatever the temp field says,
 * and both units read their sources before either writes.
 *
 * The layout is checked against real programs rather than taken on trust:
 * RECOMP_VSH_DUMP disassembles each program the title uploads, and an Xbox
 * D3D program is recognisable -- DP4s against the matrix constants, ending in
 * the runtime's screen-space epilogue (RCC of R12.w, then a MAD into oPos).
 */
#include "nv2a_vsh_interp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif
static uint32_t s_program[NV2A_VSH_SLOTS][4];
// fifastreet: on 16 bytes, so NEON reads it with the alignment given (1 cycle, not 2: ARM DDI 0409, table 3-9)
static float    s_const[NV2A_VSH_CONSTANTS][4] __attribute__((aligned(16)));
static uint32_t s_load_slot, s_load_word, s_start_slot;
static uint32_t s_const_load, s_const_word;
static int s_c46i = -2;                         /* RECOMP_C46LOG (below) */
static uint32_t s_c46last[4], s_c46n, s_c46loads;
static uint32_t s_cxt_write;
/* Bumped on every program / constant write, so a GPU backend can tell when
 * its copy is stale without comparing 3 KB of constants per draw. */
static volatile uint32_t s_prog_gen, s_const_gen;
uint32_t nv2a_vsh_program_gen(void) { return s_prog_gen; }
uint32_t nv2a_vsh_const_gen(void) { return s_const_gen; }
/* build 97: per block of 8 constants, the generation that last wrote one of them (the value
 * s_const_gen takes at the end of that write), so a backend that last sent its copy at generation
 * G compares only the blocks written after G instead of all its constants per draw. */
static uint32_t s_cblk_gen[NV2A_VSH_CONSTANTS / 8];
#define CBLK_MARK(k) do { if ((uint32_t)(k) < NV2A_VSH_CONSTANTS) s_cblk_gen[(uint32_t)(k) >> 3] = s_const_gen + 1u; } while (0)
const uint32_t *nv2a_vsh_const_blk_gen(void) { return s_cblk_gen; }
uint32_t nv2a_vsh_start(void) { return s_start_slot; }
const uint32_t *nv2a_vsh_slot(uint32_t slot) { return s_program[slot < NV2A_VSH_SLOTS ? slot : 0]; }
const float *nv2a_vsh_constants(void) { return &s_const[0][0]; }

static uint32_t field(const uint32_t *ins, int dw, int lo, int width)
{
    return (ins[dw] >> lo) & ((1u << width) - 1u);
}

/* ---- uploads ------------------------------------------------------------ */

void nv2a_vsh_set_load_slot(uint32_t slot)
{
    s_load_slot = slot;
    s_load_word = 0;
}

void nv2a_vsh_program_word(uint32_t word)
{
    if (s_load_slot < NV2A_VSH_SLOTS)
        s_program[s_load_slot][s_load_word] = word;
    s_prog_gen++;
    if (++s_load_word == 4) {
        s_load_word = 0;
        s_load_slot++;
    }
}

void nv2a_vsh_set_start_slot(uint32_t slot) { if (s_start_slot != slot) { s_start_slot = slot; s_prog_gen++; } }
void nv2a_vsh_set_cxt_write(uint32_t enable) { s_cxt_write = enable; }

/* (Dec 1) the last 32 constant loads (start index, the constant there just before) for RECOMP_C46LOG */
static uint32_t s_cl_ring[32][6], s_cl_pos;
void nv2a_vsh_dump_loads(const char *tag)
{
    uint32_t k;
    for (k = 0; k < 32; k++) {
        const uint32_t *e = s_cl_ring[(s_cl_pos + k) & 31u];
        float f[4];
        if (!e[5]) continue;
        memcpy(f, &e[1], 16);
        fprintf(stderr, "[C46] %s: load at c%u (#%u) [then c%u held %.3f %.3f %.3f %.3f]\n", tag, e[0], e[5], e[0], f[0], f[1], f[2], f[3]);
    }
}
static void cl_note(void)
{
    /* called when the next load starts: the previous load's first constant as it ended up */
    uint32_t *e = s_cl_ring[(s_cl_pos - 1u) & 31u];
    if (e[5] && e[0] < NV2A_VSH_CONSTANTS) memcpy(&e[1], s_const[e[0]], 16);
}

void nv2a_vsh_set_constant_load(uint32_t index)
{
    static uint32_t nl;
    s_const_load = index;
    s_const_word = 0;
#if !defined(__vita__)
    if (s_c46i >= 0) {
        if (index == (uint32_t)s_c46i) s_c46loads++;
        cl_note();
        s_cl_ring[s_cl_pos & 31u][0] = index;
        s_cl_ring[s_cl_pos & 31u][5] = ++nl;
        s_cl_pos++;
    }
#else
    (void)nl;
#endif
}

/* (Dec 1) RECOMP_C46LOG=<constant index>: log that constant's changes (the first 60, then every 500th) and
 * every load that starts at it -- the Vita's player body had c46 (the sun's direction) at zero */
static void c46_check(void)
{
    if (s_c46i == -2) { const char *e = getenv("RECOMP_C46LOG"); s_c46i = e ? atoi(e) : -1; }
    if (s_c46i < 0 || s_c46i >= NV2A_VSH_CONSTANTS) return;
    if (memcmp(s_c46last, s_const[s_c46i], 16)) {
        float f[4];
        memcpy(s_c46last, s_const[s_c46i], 16);
        memcpy(f, s_c46last, 16);
        s_c46n++;
        if (s_c46n <= 60 || s_c46n % 500 == 0)
            fprintf(stderr, "[C46] change %u (loads at it %u): c%d = %.4f %.4f %.4f %.4f\n", s_c46n, s_c46loads, s_c46i, f[0], f[1], f[2], f[3]);
    }
}

void nv2a_vsh_constant_word(uint32_t word)
{
    if (s_const_load < NV2A_VSH_CONSTANTS)
        memcpy(&s_const[s_const_load][s_const_word], &word, 4);
    CBLK_MARK(s_const_load);
    s_const_gen++;
    if (++s_const_word == 4) {
        s_const_word = 0;
        s_const_load++;
    }
#if !defined(__vita__)
    if (s_c46i != -1) c46_check();
#endif
}

/* Many words at once (the pushbuffer walker's bulk path): same effect as
 * calling the one-word versions in order. */
void nv2a_vsh_program_words(const uint32_t *w, uint32_t n)
{
    /* Build 41: the program counts as changed only if a word did. D3D sends
     * the vertex program again with every draw that sets it (~16000 words a
     * frame); unchanged, the GPU thread's program lookup (a hash over every
     * slot) and what hangs off it stay as they are. */
    uint32_t i = 0, diff = 0;
#if defined(__vita__)
    if (!s_load_word && s_load_slot < NV2A_VSH_SLOTS) {     // fifastreet: whole instructions, four words at a time
        uint32_t whole = n / 4u, k;
        uint32x4_t d = vdupq_n_u32(0);
        uint32x2_t m;
        if (whole > NV2A_VSH_SLOTS - s_load_slot) whole = NV2A_VSH_SLOTS - s_load_slot;
        for (k = 0; k < whole; k++) {
            const uint32x4_t a = vld1q_u32(w + 4 * k);
            uint32_t *p = &s_program[s_load_slot + k][0];
            d = vorrq_u32(d, veorq_u32(vld1q_u32(p), a));
            vst1q_u32(p, a);
        }
        m = vorr_u32(vget_low_u32(d), vget_high_u32(d));
        diff = vget_lane_u32(vpmax_u32(m, m), 0);
        s_load_slot += whole;
        i = whole * 4u;
    }
#endif
    for (; i < n; i++) {
        if (s_load_slot < NV2A_VSH_SLOTS) {
            diff |= s_program[s_load_slot][s_load_word] ^ w[i];
            s_program[s_load_slot][s_load_word] = w[i];
        } else
            diff = 1;
        if (++s_load_word == 4) {
            s_load_word = 0;
            s_load_slot++;
        }
    }
    if (diff || !n)
        s_prog_gen++;
}

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
// fifastreet: the constants of one block of 8 are compared and copied together, and its generation is
// picked with a mask: no branch, and nothing goes from NEON to the integer side until the end (slow on the A9)
// Whole blocks are not compared: 17.3 of the 17.6 a draw sends are new, and the few that are not cost less sent again
extern int g_fifs_neon, g_fifs_const_blk;
uint32_t consts_load_neon(uint32_t first, const uint32_t *src, uint32_t n, uint32_t gen)
{
	uint32_t *dst = (uint32_t *)__builtin_assume_aligned(s_const[first], 16);
	uint32x4_t all = vdupq_n_u32(0);
	const uint32x2_t vgen = vdup_n_u32(gen);
	uint32_t at = first, end = first + n, whole = 0;
	while (at < end) {
		if (!(at & 7u) && at + 8 <= end && g_fifs_const_blk) {
			__asm__ volatile("vldmia %0!, {d16-d31}\n\tvstmia %1!, {d16-d31}" : "+r"(src), "+r"(dst) :
				: "q8", "q9", "q10", "q11", "q12", "q13", "q14", "q15", "memory");
			s_cblk_gen[at >> 3] = gen;
			at += 8;
			whole = 1;
			continue;
		}
		uint32_t *g = &s_cblk_gen[at >> 3];
		uint32_t stop = (at | 7u) + 1u;
		uint32x4_t d = vdupq_n_u32(0);
		uint32x2_t m;
		if (stop > end)
			stop = end;
		for (; at + 2 <= stop; at += 2, src += 8, dst += 8) {
			const uint32x4_t b0 = vld1q_u32(src), b1 = vld1q_u32(src + 4);
			d = vorrq_u32(d, veorq_u32(vld1q_u32(dst), b0));
			d = vorrq_u32(d, veorq_u32(vld1q_u32(dst + 4), b1));
			vst1q_u32(dst, b0);
			vst1q_u32(dst + 4, b1);
		}
		if (at < stop) {
			const uint32x4_t b = vld1q_u32(src);
			d = vorrq_u32(d, veorq_u32(vld1q_u32(dst), b));
			vst1q_u32(dst, b);
			at++, src += 4, dst += 4;
		}
		all = vorrq_u32(all, d);
		m = vorr_u32(vget_low_u32(d), vget_high_u32(d));
		m = vpmax_u32(m, m);
		m = vtst_u32(m, m);
		vst1_lane_u32(g, vbsl_u32(m, vgen, vld1_dup_u32(g)), 0);
	}
	{
		uint32x2_t m = vorr_u32(vget_low_u32(all), vget_high_u32(all));
		if (whole)
			return 1;
		return vget_lane_u32(vpmax_u32(m, m), 0) != 0;
	}
}
#endif

void nv2a_vsh_constant_words(const uint32_t *w, uint32_t n)
{
    uint32_t i = 0, whole;
#if defined(__vita__)
    {   /* fifastreet: the other core wrote this run, so each line is a miss: asked for all together,
         * with the next run's (matrices come in runs of 32 words). FIFS_CONST_PF=0: off */
        extern int g_fifs_const_pf;
        if (g_fifs_const_pf) {
            const char *l = (const char *)w + 32, *end = (const char *)(w + n) + 128;
            for (; l < end; l += 32) __builtin_prefetch(l);
        }
    }
#endif
#define CONST_STEP(word) do { \
        if (s_const_load < NV2A_VSH_CONSTANTS) \
            memcpy(&s_const[s_const_load][s_const_word], &(word), 4); \
        CBLK_MARK(s_const_load); \
        if (++s_const_word == 4) { s_const_word = 0; s_const_load++; } \
    } while (0)
    for (; i < n && s_const_word; i++)
        CONST_STEP(w[i]);
    /* whole constants, one copy (tens of thousands of words a frame) */
    whole = (n - i) / 4;
    if (whole) {
        if (s_const_load < NV2A_VSH_CONSTANTS) {
            uint32_t k = NV2A_VSH_CONSTANTS - s_const_load;
            if (k > whole) k = whole;
            /* build 97: compared and copied a constant at a time, in one pass: only the blocks
             * whose values actually changed are marked (s_cblk_gen), so the backend compares
             * only those. build 41: constants that come again unchanged are not a change. */
            uint32_t c, any = 0;
            const uint32_t gnext = s_const_gen + 1u;
            const uint32_t *src = &w[i];
#if defined(__vita__) && !defined(RECOMP_NO_PROF_HOOKS)
            uint8_t now_changed[NV2A_VSH_CONSTANTS] = { 0 };
#endif
#if defined(__vita__) && defined(RECOMP_NO_PROF_HOOKS)
            if (g_fifs_neon) {
                any = consts_load_neon(s_const_load, src, k, gnext);
                c = k;
            } else
#endif
            for (c = 0; c < k; c++, src += 4) {
                uint32_t a[4], b[4];
                memcpy(a, s_const[s_const_load + c], 16);
                memcpy(b, src, 16);
                if ((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3])) {
                    memcpy(s_const[s_const_load + c], b, 16);
                    s_cblk_gen[(s_const_load + c) >> 3] = gnext;
                    any = 1;
#if defined(__vita__) && !defined(RECOMP_NO_PROF_HOOKS)
                    now_changed[c] = 1;
#endif
                }
            }
#if defined(__vita__) && !defined(RECOMP_NO_PROF_HOOKS)
            {   // fifastreet: how many constants, and runs of them, come again unchanged
                static uint32_t runs, same_runs, all, same;
                uint32_t changed = 0;
                for (c = 0; c < k; c++) changed += now_changed[c];
                runs++; same_runs += !changed; all += k; same += k - changed;
                if (runs >= 200000) {
                    fprintf(stderr, "[CONST] %u runs of %.1f constants, %.0f%% the same whole; constants the same %.0f%%\n",
                        runs, (double)all / runs, 100.0 * same_runs / runs, 100.0 * same / all);
                    runs = same_runs = all = same = 0;
                }
            }
#endif
            if (!any && i == 0 && whole * 4 == n && k == whole) {
                s_const_load += whole;
#if !defined(__vita__)
                if (s_c46i != -1) c46_check();
#endif
                return;
            }
        }
        s_const_load += whole;
        i += whole * 4;
    }
    for (; i < n; i++)
        CONST_STEP(w[i]);
#undef CONST_STEP
    s_const_gen++;
#if !defined(__vita__)
    if (s_c46i != -1) c46_check();
#endif
}

void nv2a_vsh_set_constant(uint32_t index, const float v[4])
{
    if (index < NV2A_VSH_CONSTANTS)
        memcpy(s_const[index], v, sizeof s_const[index]);
    CBLK_MARK(index);
    s_const_gen++;
}

void nv2a_vsh_set_instruction(uint32_t slot, const uint32_t words[4])
{
    if (slot < NV2A_VSH_SLOTS)
        memcpy(s_program[slot], words, sizeof s_program[slot]);
    s_prog_gen++;
}

/* ---- disassembly (RECOMP_VSH_DUMP) --------------------------------------- */

static const char *const k_mac[16] = {
    "nop", "mov", "mul", "add", "mad", "dp3", "dph", "dp4",
    "dst", "min", "max", "slt", "sge", "arl", "mac14", "mac15"
};
static const char *const k_ilu[8] = {
    "nop", "mov", "rcp", "rcc", "rsq", "exp", "log", "lit"
};

static void dis_src(char *b, size_t n, const uint32_t *ins, int which)
{
    static const char sw[] = "xyzw";
    uint32_t neg, swz, mux, reg;

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }
    if (mux == 1)
        snprintf(b, n, "%sR%u", neg ? "-" : "", reg);
    else if (mux == 2)
        snprintf(b, n, "%sv%u", neg ? "-" : "", field(ins, 1, 9, 4));
    else
        snprintf(b, n, "%sc[%s%u]", neg ? "-" : "",
                 field(ins, 3, 1, 1) ? "a0.x+" : "", field(ins, 1, 13, 8));
    {
        size_t l = strlen(b);
        if (l + 6 < n)
            snprintf(b + l, n - l, ".%c%c%c%c", sw[(swz >> 6) & 3],
                     sw[(swz >> 4) & 3], sw[(swz >> 2) & 3], sw[swz & 3]);
    }
}

static void dump_program(uint32_t start)
{
    uint32_t s;
    fprintf(stderr, "  [VSH] program at slot %u:\n", start);
    for (s = start; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        char a[40], bb[40], c[40];
        dis_src(a, sizeof a, ins, 0);
        dis_src(bb, sizeof bb, ins, 1);
        dis_src(c, sizeof c, ins, 2);
        fprintf(stderr, "  [VSH] %3u %-4s %-4s A=%s B=%s C=%s  R%u mac%X ilu%X"
                " out%s%u m%X%s%s\n", s,
                k_mac[field(ins, 1, 21, 4)], k_ilu[field(ins, 1, 25, 3)],
                a, bb, c, field(ins, 3, 20, 4), field(ins, 3, 24, 4),
                field(ins, 3, 16, 4), field(ins, 3, 11, 1) ? "o" : "c",
                field(ins, 3, 3, 8), field(ins, 3, 12, 4),
                field(ins, 3, 2, 1) ? " ilu" : " mac",
                field(ins, 3, 0, 1) ? " FINAL" : "");
        if (field(ins, 3, 0, 1))
            break;
    }
    fflush(stderr);
}

const float *nv2a_vsh_constant(uint32_t index)
{
    return s_const[index < NV2A_VSH_CONSTANTS ? index : 0];
}

void nv2a_vsh_constant_component(uint32_t index, uint32_t comp, uint32_t word)
{
    if (index < NV2A_VSH_CONSTANTS && comp < 4) { if (!memcmp(&s_const[index][comp], &word, 4)) return;     // fifastreet: the same again is not a change
        memcpy(&s_const[index][comp], &word, 4); }
    CBLK_MARK(index);
    s_const_gen++;
}

/* ---- execution ----------------------------------------------------------- */

typedef struct { float v[4]; } vec4;

static vec4 read_src(const uint32_t *ins, int which,
                     const float in[NV2A_VSH_INPUTS][4],
                     const vec4 *temp, const vec4 *opos, int a0)
{
    uint32_t neg, swz, mux, reg;
    const float *s;
    vec4 r;

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }

    if (mux == 1)
        s = (reg == 12) ? opos->v : (reg < 12 ? temp[reg].v : temp[0].v);
    else if (mux == 2)
        s = in[field(ins, 1, 9, 4)];
    else {
        int ci = (int)field(ins, 1, 13, 8);
        if (field(ins, 3, 1, 1))
            ci += a0;
        if (ci < 0 || ci >= NV2A_VSH_CONSTANTS)
            ci = 0;
        s = s_const[ci];
    }
    r.v[0] = s[(swz >> 6) & 3];
    r.v[1] = s[(swz >> 4) & 3];
    r.v[2] = s[(swz >> 2) & 3];
    r.v[3] = s[swz & 3];
    if (neg) {
        r.v[0] = -r.v[0]; r.v[1] = -r.v[1];
        r.v[2] = -r.v[2]; r.v[3] = -r.v[3];
    }
    return r;
}

static void write_masked(float *dst, const vec4 *src, uint32_t mask)
{
    if (mask & 8) dst[0] = src->v[0];
    if (mask & 4) dst[1] = src->v[1];
    if (mask & 2) dst[2] = src->v[2];
    if (mask & 1) dst[3] = src->v[3];
}

static vec4 splat(float f)
{
    vec4 r;
    r.v[0] = r.v[1] = r.v[2] = r.v[3] = f;
    return r;
}

static vec4 run_mac(uint32_t op, vec4 a, vec4 b, vec4 c, int *a0)
{
    vec4 r = a;
    int i;

    switch (op) {
    case 1: break;                                            /* mov */
    case 2: for (i = 0; i < 4; i++) r.v[i] = a.v[i] * b.v[i]; break;
    case 3: for (i = 0; i < 4; i++) r.v[i] = a.v[i] + c.v[i]; break;
    case 4: for (i = 0; i < 4; i++) r.v[i] = a.v[i] * b.v[i] + c.v[i]; break;
    case 5: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]); break;
    case 6: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]
                      + b.v[3]); break;                        /* dph */
    case 7: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]
                      + a.v[3]*b.v[3]); break;
    case 8: r.v[0] = 1.0f; r.v[1] = a.v[1] * b.v[1];            /* dst */
            r.v[2] = a.v[2]; r.v[3] = b.v[3]; break;
    case 9: for (i = 0; i < 4; i++) r.v[i] = a.v[i] < b.v[i] ? a.v[i] : b.v[i]; break;
    case 10: for (i = 0; i < 4; i++) r.v[i] = a.v[i] >= b.v[i] ? a.v[i] : b.v[i]; break;
    case 11: for (i = 0; i < 4; i++) r.v[i] = a.v[i] < b.v[i] ? 1.0f : 0.0f; break;
    case 12: for (i = 0; i < 4; i++) r.v[i] = a.v[i] >= b.v[i] ? 1.0f : 0.0f; break;
    case 13: *a0 = (int)floorf(a.v[0] + 0.001f); break;         /* arl */
    default: break;
    }
    return r;
}

static vec4 run_ilu(uint32_t op, vec4 c)
{
    float x = c.v[0];
    vec4 r = c;

    switch (op) {
    case 1: break;                                            /* mov */
    case 2: r = splat(x == 0.0f ? INFINITY : 1.0f / x); break;  /* rcp */
    case 3: {                                                  /* rcc */
        float f = 1.0f / x;
        if (fabsf(f) < 5.42101e-20f) f = f < 0 ? -5.42101e-20f : 5.42101e-20f;
        if (fabsf(f) > 1.884467e19f) f = f < 0 ? -1.884467e19f : 1.884467e19f;
        r = splat(f);
        break;
    }
    case 4: r = splat(1.0f / sqrtf(fabsf(x))); break;           /* rsq */
    case 5: {                                                  /* exp */
        float fl = floorf(x);
        r.v[0] = exp2f(fl); r.v[1] = x - fl; r.v[2] = exp2f(x); r.v[3] = 1.0f;
        break;
    }
    case 6: {                                                  /* log */
        float ax = fabsf(x);
        if (ax == 0.0f) {
            r.v[0] = r.v[2] = -INFINITY; r.v[1] = 1.0f;
        } else {
            float e = floorf(log2f(ax));
            r.v[0] = e; r.v[1] = ax / exp2f(e); r.v[2] = log2f(ax);
        }
        r.v[3] = 1.0f;
        break;
    }
    case 7: {                                                  /* lit */
        float nl = c.v[0] > 0.0f ? c.v[0] : 0.0f;
        float nh = c.v[1] > 0.0f ? c.v[1] : 0.0f;
        float p = c.v[3] < -127.9961f ? -127.9961f
                : (c.v[3] > 127.9961f ? 127.9961f : c.v[3]);
        r.v[0] = 1.0f; r.v[1] = nl;
        r.v[2] = c.v[0] > 0.0f ? powf(nh, p) : 0.0f; r.v[3] = 1.0f;
        break;
    }
    default: break;
    }
    return r;
}

int nv2a_vsh_run(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out)
{
    static int dump = -1;
    static uint32_t dumped[16];
    static int ndumped;
    vec4 temp[12], opos;
    float outregs[13][4];
    int a0 = 0;
    uint32_t s;

    if (dump < 0)
        dump = getenv("RECOMP_VSH_DUMP") != NULL;
    if (dump && ndumped < 16) {
        /* By content: titles reload different programs into the same slot. */
        uint32_t h = 2166136261u, t;
        int i, seen = 0;
        for (t = s_start_slot; t < NV2A_VSH_SLOTS; t++) {
            for (i = 0; i < 4; i++)
                h = (h ^ s_program[t][i]) * 16777619u;
            if (field(s_program[t], 3, 0, 1))
                break;
        }
        for (i = 0; i < ndumped; i++)
            if (dumped[i] == h) seen = 1;
        if (!seen) {
            dumped[ndumped++] = h;
            dump_program(s_start_slot);
        }
    }

    memset(temp, 0, sizeof temp);
    memset(&opos, 0, sizeof opos);
    memset(outregs, 0, sizeof outregs);
    outregs[3][3] = outregs[4][3] = 1.0f;      /* colours default opaque */
    /* Unwritten texture coordinates are (0,0,0,1), as xemu initialises them:
     * a projective stage divides by q, and q = 0 would put every texel of an
     * unwritten stage at infinity. */
    outregs[9][3] = outregs[10][3] = outregs[11][3] = outregs[12][3] = 1.0f;

    for (s = s_start_slot; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        uint32_t mac = field(ins, 1, 21, 4), ilu = field(ins, 1, 25, 3);
        uint32_t mac_mask = field(ins, 3, 24, 4), ilu_mask = field(ins, 3, 16, 4);
        uint32_t tdst = field(ins, 3, 20, 4);
        uint32_t omask = field(ins, 3, 12, 4), oaddr = field(ins, 3, 3, 8);
        vec4 a = read_src(ins, 0, in, temp, &opos, a0);
        vec4 b = read_src(ins, 1, in, temp, &opos, a0);
        vec4 c = read_src(ins, 2, in, temp, &opos, a0);
        vec4 mres = {{0, 0, 0, 0}}, ires = {{0, 0, 0, 0}};

        if (mac)
            mres = run_mac(mac, a, b, c, &a0);
        if (ilu)
            ires = run_ilu(ilu, c);

        if (mac && mac != 13 && mac_mask) {
            float *d = tdst == 12 ? opos.v : (tdst < 12 ? temp[tdst].v : NULL);
            if (d) write_masked(d, &mres, mac_mask);
        }
        if (ilu && ilu_mask) {
            /* Paired with any MAC op, the ILU can only write R1 -- even when
             * the MAC half writes no temp at all. The D3D epilogue is exactly
             * that: `mul o[0].xyz` beside `rcc R1.x`, then `mad` with R1.x.
             * Sending the rcc to the temp field (R7 there) left R1.x at 0 and
             * put every vertex of every 3D batch at c[59]. */
            uint32_t it = mac ? 1u : tdst;
            float *d = it == 12 ? opos.v : (it < 12 ? temp[it].v : NULL);
            if (d) write_masked(d, &ires, ilu_mask);
        }
        if (omask) {
            const vec4 *src = field(ins, 3, 2, 1) ? &ires : &mres;
            if (!field(ins, 3, 11, 1)) {                  /* to c[] */
                if (s_cxt_write && oaddr < NV2A_VSH_CONSTANTS) {
                    write_masked(s_const[oaddr], src, omask);
                    CBLK_MARK(oaddr);
                    s_const_gen++;
                }
            } else if (oaddr == 0) {
                write_masked(opos.v, src, omask);
            } else if (oaddr < 13) {
                write_masked(outregs[oaddr], src, omask);
            }
        }
        if (field(ins, 3, 0, 1)) {
            memcpy(out->pos, opos.v, sizeof out->pos);
            memcpy(out->d0, outregs[3], sizeof out->d0);
            memcpy(out->d1, outregs[4], sizeof out->d1);
            memcpy(out->fog, outregs[5], sizeof out->fog);
            memcpy(out->tex[0], outregs[9], sizeof out->tex[0]);
            memcpy(out->tex[1], outregs[10], sizeof out->tex[1]);
            memcpy(out->tex[2], outregs[11], sizeof out->tex[2]);
            memcpy(out->tex[3], outregs[12], sizeof out->tex[3]);
            memcpy(out->pts, outregs[6], sizeof out->pts);
            return 1;
        }
    }
    return 0;
}

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
// fifastreet: the constants as the title sends them, a register and then commands of up to 32 words one after another, all in one
// call (nv2a_pb_exec_run): the same comparing and copying as consts_load_neon, but the words are walked once, a block of 8 that two
// commands share is marked once, and only the next command's lines are asked for. Down here so that the line numbers GCC's
// counts go by (pgo/gcda) stay as they were
// Returns the words taken, 0 if this is for the long way. Counts the commands and the words that are constants
uint32_t nv2a_vsh_const_run(const uint32_t *p, const uint32_t *he, uint32_t *cmds, uint32_t *cwords)
{
	const uint32_t *const from = p;
	uint32_t load = s_const_load, n_cmds = 0, n_words = 0, pending = 0;
	const uint32_t gnext = s_const_gen + 1u;
	const uint32x2_t vgen = vdup_n_u32(gnext);
	uint32x4_t d = vdupq_n_u32(0), all = d;
	if (__builtin_expect(s_const_word != 0 || load > NV2A_VSH_CONSTANTS, 0))
		return 0;
#define MARK(b) do { \
		uint32_t *const g = &s_cblk_gen[b]; \
		uint32x2_t m = vorr_u32(vget_low_u32(d), vget_high_u32(d)); \
		all = vorrq_u32(all, d); \
		m = vpmax_u32(m, m); \
		m = vtst_u32(m, m); \
		vst1_lane_u32(g, vbsl_u32(m, vgen, vld1_dup_u32(g)), 0); \
		d = vdupq_n_u32(0); \
		pending = 0; \
	} while (0)
	__builtin_prefetch(p + 9);
	__builtin_prefetch(p + 17);
	__builtin_prefetch(p + 25);
	__builtin_prefetch(p + 33);
	while (he - p >= 2) {
		const uint32_t w = *p, n = w >> 18;
		if ((w & 0xE003FFFFu) != 0x0B80u) {
			if (w != 0x00041EA4u || p[1] > NV2A_VSH_CONSTANTS)
				break;
			if (pending)
				MARK(load >> 3);
			load = p[1];
			p += 2;
			n_cmds++;
			continue;
		}
		if (__builtin_expect(w != 0x00800B80u && (n - 1u > 31u || (n & 3u)), 0))
			break;
		if (__builtin_expect(load + n / 4u > NV2A_VSH_CONSTANTS || he - p <= (int32_t)n, 0))
			break;
		{
			const uint32_t end = load + n / 4u;
			const uint32_t *src = p + 1;
			uint32_t *dst = (uint32_t *)__builtin_assume_aligned(s_const[load], 16);
			p += n + 1;
			__builtin_prefetch(p + 8);
			__builtin_prefetch(p + 16);
			__builtin_prefetch(p + 24);
			__builtin_prefetch(p + 32);
			do {
				uint32_t k = 8u - (load & 7u);
				if (k > end - load)
					k = end - load;
				load += k;
				if (k & 4u || k == 8u) do
					__asm__ volatile(
						"vldmia %0!, {d16-d23}\n\tvldmia %1, {d24-d31}\n\t"
						"veor q12, q12, q8\n\tveor q13, q13, q9\n\tveor q14, q14, q10\n\tveor q15, q15, q11\n\t"
						"vstmia %1!, {d16-d23}\n\t"
						"vorr q12, q12, q13\n\tvorr q14, q14, q15\n\tvorr %q2, %q2, q12\n\tvorr %q2, %q2, q14"
						: "+r"(src), "+r"(dst), "+w"(d) : : "q8", "q9", "q10", "q11", "q12", "q13", "q14", "q15", "memory");
				while ((k -= 4) >= 4u);
				for (; k; k--, src += 4, dst += 4) {
					const uint32x4_t b = vld1q_u32(src);
					d = vorrq_u32(d, veorq_u32(vld1q_u32(dst), b));
					vst1q_u32(dst, b);
				}
				pending = 1;
				if (!(load & 7u))
					MARK((load - 1u) >> 3);
			} while (load < end);
			n_cmds++;
			n_words += n;
		}
	}
	if (pending)
		MARK(load >> 3);
#undef MARK
	if (p == from)
		return 0;
	s_const_load = load;
	{
		const uint32x2_t m = vorr_u32(vget_low_u32(all), vget_high_u32(all));
		if (vget_lane_u32(vpmax_u32(m, m), 0))
			s_const_gen = gnext;
	}
	*cmds += n_cmds;
	*cwords += n_words;
	return (uint32_t)(p - from);
}
#endif
