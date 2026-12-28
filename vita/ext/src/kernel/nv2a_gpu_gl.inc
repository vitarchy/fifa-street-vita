/*
 * nv2a_gpu_gl.inc - draw the pushbuffer executor's triangles on a real GPU.
 *
 * Included at the end of nv2a_pb_exec.c (it reads s_gpu and the executor's
 * texture helpers directly). Enabled with RECOMP_GPU=1.
 *
 * Division of labour, first version:
 *   CPU  - vertex programs (nv2a_vsh_run), near-plane clipping: unchanged.
 *   GPU  - rasterisation, texturing, the register combiners (compiled to a
 *          fragment shader per combiner setup), alpha test, depth, blending.
 *
 * Render targets live on the GPU: each colour surface the title draws into is
 * a texture + framebuffer object keyed by its guest address, and a texture
 * fetch from that address samples the FBO instead of guest memory. The flip
 * draws the finished surface to the screen.
 *
 * Desktop OpenGL (libepoxy) on the PC harness; vitaGL on the PS Vita. Kept
 * to the GL ES 2 / GLSL 1.20 subset both accept.
 */
#if defined(__vita__)
#include <vitaGL.h>
#include <psp2/kernel/processmgr.h>
#else
#include <epoxy/gl.h>
#include <SDL2/SDL.h>
#include <sys/stat.h>
#endif
#include <stdarg.h>
#include <time.h>
#if !defined(__vita__) && !defined(GLQ_DESKTOP) && !defined(GLQ_TEST)
/* build 126: the desktop's direct GL -- the visibility tests' queries are made here (else in nv2a_glq.c) */
#include "nv2a_vis.inc"
void glq_vis_begin(uint32_t key) { vis_exec_begin(key); }
void glq_vis_end(float scale) { vis_exec_end(scale); }
#endif
#if 0
#endif

#define GPU_MAX_VERTS   (3 * 8192)
#define GPU_VFLOATS     29          /* pos4 d0 4 d1 4 fog1 t0..t3 16 */
#define GPU_MAX_RT      48
#define GPU_MAX_TEX     1024
#define GPU_MAX_PROG    512

int g_fifs_const_pf = 1, g_fifs_const_range = 1, g_fifs_neon = 1, g_fifs_draw = 1, g_fifs_const_blk = 0;   // the two switches FIFS_AB turns off and on
#if defined(__vita__)
static void chk_frame(void);
#endif

static int g_gpu_on = -1;
const char *nv2a_gpu_phase_name(uint32_t p)
{
    static const char *const n[GPU_PH_N] = {
        "waiting for the game", "reading the pushbuffer", "vertex program lookup", "alpha-test index range",
        "render target", "texture lookup", "texture upload", "alpha-test analysis", "pixel program lookup",
        "fixed-function GL state", "program pair", "uniforms", "vertex constants", "index copy",
        "vertex layout", "vertex cache lookup", "vertex packing", "vertex upload", "vertex array object",
        "index upload", "GL draw call", "clear", "present", "fixed-function batch", "draw setup",
        "state methods (fast path)", "alpha test: combiner ranges", "alpha test: vertex program ranges",
        "alpha test: vertex ranges", "alpha test: memo keys", "pushbuffer: next command word" };
    return p < GPU_PH_N ? n[p] : "?";
}
static int gpu_ready;
static float s_gv[GPU_MAX_VERTS * GPU_VFLOATS];
static uint32_t s_gv_count;
static int s_gv_screen;           /* batch came from the pre-transformed path */
static uint32_t s_gpu_frame;
uint32_t nv2a_gpu_frame_count(void) { return s_gpu_frame; }
static uint32_t s_gpu_draws;     /* host draw calls, for the frame-rate line */
uint32_t nv2a_gpu_draws(void) { return s_gpu_draws; }	// fifastreet: for src/tune.c
/* Where the GPU thread's time goes, in microseconds, for the [FPS] line. */
static uint64_t s_t_vsh, s_t_prep, s_t_tex, s_t_unif, s_t_attr, s_t_draw, s_t_flip, s_t_flush;
/* Inside "draw": the index upload, and the GL draw call itself (where vitaGL
 * blocks when the GPU is behind); and how far behind the GPU is at a flip,
 * sampled with a glFinish once every 32 frames. */
static uint64_t s_t_idx, s_t_gldraw, s_t_gpuwait;
static uint64_t s_t_surf, s_t_atest, s_t_progf, s_t_ff, s_t_pair;   /* inside "state" */
static int s_vc_stagger = -1;         /* build 96: staggered vertex cache checks (see VcEntry) */
static int s_rcm_on = 1;              /* build 98: combiner answers remembered (at_rc_eval); RECOMP_GPU_RCMEMO[_AB] */
static uint32_t s_gpuwait_n;
/* build 131: equality of word arrays (state keys, uniforms). These were memcmp calls, and newlib's
 * memcmp took them a byte at a time: 4.0% of the GPU thread in 127-4's profile. bytes: a multiple of 4,
 * both sides word-aligned (uint32_t / float arrays). */
static inline __attribute__((always_inline)) int gpu_weq(const void *a, const void *b, size_t bytes)
{
    const uint32_t *x = (const uint32_t *)a, *y = (const uint32_t *)b;
    const size_t n = bytes >> 2;
    size_t i;
    uint32_t d = 0;
    for (i = 0; i + 4 <= n; i += 4)
        if ((x[i] ^ y[i]) | (x[i + 1] ^ y[i + 1]) | (x[i + 2] ^ y[i + 2]) | (x[i + 3] ^ y[i + 3]))
            return 0;
    for (; i < n; i++) d |= x[i] ^ y[i];
    return d == 0;
}

static inline uint64_t gpu_now_us(void);
/* build 132: RECOMP_GPU_TRILINEAR=1 -- textures the title filters trilinearly (NV2A min filter 6) get
 * blended between mip levels again (since build 9 the Vita took the nearest level: half the texture
 * reads, but visible bands where the level changes on roads and lawns). RECOMP_GPU_TRILINEAR_AB=<s>:
 * on and off every s seconds, for the SGX's time. */
static uint32_t s_tri_binds;
static __attribute__((unused)) int gpu_trilinear(void)
{
    static int mode = -1, ab;
    static uint64_t t0;
    if (mode < 0) {
        const char *e = getenv("RECOMP_GPU_TRILINEAR"), *a = getenv("RECOMP_GPU_TRILINEAR_AB");
        mode = e && e[0] == '1';
        ab = a ? atoi(a) : 0;
        fprintf(stderr, "[GPU] trilinear filtering (the title's min filter 6): %s\n", ab > 0 ? "A/B" : mode ? "on" : "off (nearest mip level)");
    }
    if (ab > 0) {
        const uint64_t now = gpu_now_us();
        int on;
        if (!t0) t0 = now;
        on = (((now - t0) / 1000000u / (uint64_t)ab) & 1u) == 0;
        if (on != mode) {
            mode = on;
            fprintf(stderr, "[GPU] trilinear %s from now (t=%.1f s; %u trilinear texture binds so far)\n",
                    on ? "on" : "off", now / 1e6, s_tri_binds);
        }
    }
    return mode;
}

static inline uint64_t gpu_now_us(void)
{
#if defined(__vita__)
    /* build 97: the microsecond clock itself; clock_gettime (vita_sdkfix's wrapper) made a timespec
     * of it with a 64-bit division and this undid that with another (__udivmoddi4, ~1% of the GPU
     * thread in 95-2's profile) */
    return sceKernelGetProcessTimeWide();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
}
/* Stage timing costs a clock read per stage per draw -- a few milliseconds a
 * frame on the Vita at 600 draws -- so only one frame in eight is timed. */
static int s_tmeasure = 1;
static uint32_t s_tframes;
static int s_tmeasure_on = -1;            /* build 108: RECOMP_GPU_TIMING's period (0: stage timing off) */
#define GPU_T_DECL(t) uint64_t t = 0
#define GPU_T_NOW(t) ((t) = s_tmeasure ? gpu_now_us() : 0)
#define GPU_T_ADD(t, acc) do { if (s_tmeasure) { uint64_t _n = gpu_now_us(); (acc) += _n - (t); (t) = _n; } } while (0)
static GLuint s_white_tex, s_present_prog, s_present_vbo_dummy;
static int s_scr_w = 640, s_scr_h = 480;
static int s_vc_on = -1;                       /* static vertex cache (below) */
static uint32_t s_vc_head, s_vc_hits, s_vc_miss, s_vc_dyn;
static uint32_t s_vc_rec_head, s_vc_rec_n;   /* the arena's record queue (below) */
static uint32_t s_vc_nofit, s_vc_noentry, s_vc_recs_full;   /* why a draw was packed and not kept */
static int s_ic_on = -1;                       /* build 115: index cache (below the vertex cache) */
static uint32_t s_ic_hits, s_ic_miss, s_ic_changed, s_ic_dyn, s_ic_nofit;
/* what the vertex packer did, for the [FPS] line: draws packed (inline
 * vertex data, data changed since cached, or not cacheable), vertices and
 * bytes packed, and the vertices those draws' indices actually use */
static uint32_t s_pk_draws, s_pk_inline, s_pk_verts, s_pk_bytes, s_pk_used, s_pk_max, s_pk_direct;
static uint32_t s_rcm_hits, s_rcm_miss;
static uint32_t s_atm_hits, s_atm_miss;   /* alpha test: material answers remembered / worked out */   /* at_rc_eval memo */
static int s_vdirect = 1;           /* RECOMP_GPU_VDIRECT=0 turns the direct block path off */

/* Fixed-function state, sent to GL only when it changes. vitaGL does real
 * work for some of these even when nothing changed: an enabled scissor test
 * re-applied before a draw costs two full-surface stencil passes on the
 * Vita's GPU, and that was happening before every one of ~600 draws a frame.
 * Code that sets GL state directly calls gpu_state_forget() afterwards. */
static struct {
    int scis, sx, sy, sw, sh, vx, vy, vw, vh;
    int blend, bsf, bdf, beq, dt, df, dm, cm, cull;
    int st, sfn, sref, sfm, sops, swm;          /* stencil */
    int poff;                                   /* build 110: polygon offset: 0 off, shadow volumes 1 toward, 2 away, 3 (139) blended overlays */
} s_gls;
/* build 100: texture bindings, sent only when they change. Every draw bound all four stages
 * (glActiveTexture + glBindTexture each, ~8 of the GL queue's ~14 records a draw) and the textures
 * are the draw before's in ~65% of draws (desktop RECOMP_STATE_SURVEY). Every bind and unit change
 * here goes through these; a deleted texture or GL state set elsewhere forgets them. */
static int s_tb_unit = -1;
static GLuint s_tb_tex[4];
static GLenum s_tb_tgt[4];
static uint32_t s_tb_sent, s_tb_kept;
static int s_tb_on = -1;           /* RECOMP_GPU_TEXBIND=0: every bind sent, as before */
static void gpu_tb_forget(void) { s_tb_unit = -1; memset(s_tb_tgt, 0, sizeof s_tb_tgt); }
static void gpu_tb_active(int unit)
{
    if (s_tb_on < 0) { const char *e = getenv("RECOMP_GPU_TEXBIND"); s_tb_on = !(e && e[0] == '0'); }
    if (!s_tb_on || unit != s_tb_unit) {
        glActiveTexture(GL_TEXTURE0 + unit);
        s_tb_unit = unit;
    }
}
static void gpu_tb_bind(GLenum tgt, GLuint tex)
{
    const int u = s_tb_unit;
    if (s_tb_on > 0 && u >= 0 && u < 4 && s_tb_tgt[u] == tgt && s_tb_tex[u] == tex) { s_tb_kept++; return; }
    glBindTexture(tgt, tex);
    s_tb_sent++;
    if (u >= 0 && u < 4) { s_tb_tgt[u] = tgt; s_tb_tex[u] = tex; }
}
static void gpu_state_forget(void) { memset(&s_gls, 0xFF, sizeof s_gls); gpu_tb_forget(); }
static uint32_t s_scissor_changes;   /* for the [FPS] line: each costs vitaGL a full-surface pass */
static int s_plog;                   /* (tentative; below) */
static void gpu_scissor(int on, int x, int y, int w, int h)
{
    if (s_gls.scis != on) {
        if (on) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
        s_gls.scis = on;
        s_scissor_changes++;
#if !defined(__vita__)
        if (s_plog) fprintf(stderr, "[PASS]   scissor %s %d,%d %dx%d\n", on ? "on" : "off", x, y, w, h);
#endif
    }
    if (on && (s_gls.sx != x || s_gls.sy != y || s_gls.sw != w || s_gls.sh != h)) {
        glScissor(x, y, w, h);
        s_gls.sx = x; s_gls.sy = y; s_gls.sw = w; s_gls.sh = h;
        s_scissor_changes++;
#if !defined(__vita__)
        if (s_plog) fprintf(stderr, "[PASS]   scissor region %d,%d %dx%d\n", x, y, w, h);
#endif
    }
}
static void gpu_viewport(int x, int y, int w, int h)
{
    if (s_gls.vx != x || s_gls.vy != y || s_gls.vw != w || s_gls.vh != h) {
        glViewport(x, y, w, h);
        s_gls.vx = x; s_gls.vy = y; s_gls.vw = w; s_gls.vh = h;
    }
}
static GLuint s_cur_fbo = 0xFFFFFFFFu;
static GLuint s_cur_prog;   /* see gpu_use_program */
/* RECOMP_GPU_DBGVIEW=<secs>: a diagnostic view for screenshots. Once the
 * game draws real frames, every <secs> seconds the picture switches to the
 * next of: 0 normal, 1 diffuse colour (v_d0.rgb), 2 diffuse alpha, 3 texture 0
 * colour, 4 texture 0 alpha, 5 texture coordinates 0 -- with no alpha test, so
 * missing geometry shows up too -- 6 (build 113) normal but without the shadow
 * volumes. The mode is drawn as that many white squares at the top left of
 * the screen. */
static int s_dbg_period = -1;
#define MEM32_HOST(va) (*(const uint32_t *)XBOX_HOSTPTR(va))
static float s_dbg_mode;
/* RECOMP_GPU_EXPT=<secs>: where the GPU's time goes, measured on the device
 * in one run. Once the game draws real frames, every <secs> seconds the
 * renderer switches to the next of these and the [FPS] lines show what each
 * one costs (the picture is wrong in all but the first, on purpose):
 *   0 normal
 *   1 no textures (every stage samples a 1x1 white texture)
 *   2 plain fragment shader (texture 0 x diffuse, no combiner maths, no discard)
 *   3 the real fragment shaders without the alpha test's discard
 *   4 every draw scissored to one pixel (geometry and draw calls only)
 *   5 no draws at all (clears, render target switches and the present) */
static int s_expt_period = -1, s_expt_mode;
static uint32_t s_fbo_switches;      /* render target changes, for the [FPS] line */
static uint32_t s_gpu_clears;        /* glClear calls, likewise */
/* The host's game thread CPU time in microseconds (0 = not known): how busy
 * the guest's own code keeps its core, for the [FPS] line. */
__attribute__((weak)) uint64_t host_game_thread_cpu_us(void) { return 0; }
/* The host can ask for a 4:3 present while the title is otherwise widescreen
 * (DAH2: while a 4:3 movie plays). */
__attribute__((weak)) int host_present_43(void) { return 0; }
static int s_plog;                   /* this draw is in the RECOMP_GPU_PASSLOG frame */
static int s_pdv_match = -1;         /* RECOMP_GPU_PASSDUMP_VSH: this logged draw's program is the one (-1: not set) */

static uint8_t s_stage_amin[4];      /* lowest alpha of each stage's bound texture (0 = not known) */
static int s_atest_skip;             /* this draw's alpha test is dropped (gpu_atest_never_fails) */
static uint32_t s_at_tested, s_at_skip_blend, s_at_skip_proof;   /* per [FPS] report */
static uint32_t s_at_glow;           /* (139) glow passes drawn without their alpha test (gpu_glow_pass_dead) */
#if !defined(__vita__)
static void gpu_repro_flip(void);   /* (build 146, below gpu_draw_program) */
#endif
static int s_opaque_now;           // fifastreet: this draw blends by its alpha, and its alpha is 1 everywhere
static int s_glow_opaque_now;        /* (141) this draw is such a pass, drawn opaque (RECOMP_GPU_GLOW_PASS=2) */
static uint32_t s_at_early_pass, s_at_early_fail, s_at_noscan;
static uint32_t s_range_hits, s_range_scans, s_range_changed;      /* vertex range scan cache */
static uint32_t s_slm_hits, s_slm_miss;                            /* alpha slice memo */
static uint32_t s_range_verts;                                     /* vertices scanned */
static uint32_t s_at_mini, s_at_maxi;   /* the vertex range this draw's indices reach */
/* build 100: worked out only when the alpha-test analysis reads vertices (most draws settle before:
 * blended, remembered, or from constants) -- it was an index pass over every alpha-tested draw */
static const uint16_t *s_at_idx;
static uint32_t s_at_nidx;
static int s_at_range_due;
/* Lowest and highest index of a draw, and the indices rebased to the lowest:
 * every draw's indices go through these (two range passes and a rebase),
 * 8 at a time with NEON. */
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#include <malloc.h>
#endif
static void idx_range(const uint16_t *p, uint32_t n, uint32_t *plo, uint32_t *phi)
{
    uint32_t i = 0, lo = 0xFFFFu, hi = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    if (n >= 8) {
        uint16x8_t vlo = vdupq_n_u16(0xFFFFu), vhi = vdupq_n_u16(0);
        uint16x4_t l, h;
        for (; i + 8 <= n; i += 8) {
            uint16x8_t x = vld1q_u16(p + i);
            vlo = vminq_u16(vlo, x);
            vhi = vmaxq_u16(vhi, x);
        }
        l = vpmin_u16(vget_low_u16(vlo), vget_high_u16(vlo)); l = vpmin_u16(l, l); l = vpmin_u16(l, l);
        h = vpmax_u16(vget_low_u16(vhi), vget_high_u16(vhi)); h = vpmax_u16(h, h); h = vpmax_u16(h, h);
        lo = vget_lane_u16(l, 0);
        hi = vget_lane_u16(h, 0);
    }
#endif
    for (; i < n; i++) {
        if (p[i] < lo) lo = p[i];
        if (p[i] > hi) hi = p[i];
    }
    *plo = lo;
    *phi = hi;
}
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
// fifastreet: a row of YUY2 (the videos) as RGBA bytes, 16 pixels at a time; the numbers are sample_tex's
void yuy2_row_neon(const uint8_t *src, uint32_t *out, uint32_t w)
{
	const int16x8_t c16 = vdupq_n_s16(16), c128 = vdupq_n_s16(128);
	const int32x4_t half = vdupq_n_s32(128);
	const uint8x8_t alpha = vdup_n_u8(255);
	uint32_t x;
	for (x = 0; x + 16 <= w; x += 16, src += 32, out += 16) {
		const uint8x8x4_t in = vld4_u8(src);
		const int16x8_t y0 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(in.val[0])), c16);
		const int16x8_t y1 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(in.val[2])), c16);
		const int16x8_t cu = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(in.val[1])), c128);
		const int16x8_t cv = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(in.val[3])), c128);
		uint8x8_t rgb[2][3];
		int half_of, k;
		for (k = 0; k < 2; k++) {
			const int16x8_t y = k ? y1 : y0;
			int16x4_t r[2], g[2], b[2];
			for (half_of = 0; half_of < 2; half_of++) {
				const int16x4_t yy = half_of ? vget_high_s16(y) : vget_low_s16(y);
				const int16x4_t uu = half_of ? vget_high_s16(cu) : vget_low_s16(cu);
				const int16x4_t vv = half_of ? vget_high_s16(cv) : vget_low_s16(cv);
				const int32x4_t base = vaddq_s32(vmull_n_s16(yy, 298), half);
				r[half_of] = vqmovn_s32(vshrq_n_s32(vmlal_n_s16(base, vv, 409), 8));
				g[half_of] = vqmovn_s32(vshrq_n_s32(vmlsl_n_s16(vmlsl_n_s16(base, uu, 100), vv, 208), 8));
				b[half_of] = vqmovn_s32(vshrq_n_s32(vmlal_n_s16(base, uu, 516), 8));
			}
			rgb[k][0] = vqmovun_s16(vcombine_s16(r[0], r[1]));
			rgb[k][1] = vqmovun_s16(vcombine_s16(g[0], g[1]));
			rgb[k][2] = vqmovun_s16(vcombine_s16(b[0], b[1]));
		}
		{
			// Even and odd pixels back in order, then R, G, B, A bytes
			uint8x16x4_t px;
			const uint8x8x2_t r = vzip_u8(rgb[0][0], rgb[1][0]), g = vzip_u8(rgb[0][1], rgb[1][1]), b = vzip_u8(rgb[0][2], rgb[1][2]);
			px.val[0] = vcombine_u8(r.val[0], r.val[1]);
			px.val[1] = vcombine_u8(g.val[0], g.val[1]);
			px.val[2] = vcombine_u8(b.val[0], b.val[1]);
			px.val[3] = vcombine_u8(alpha, alpha);
			vst4q_u8((uint8_t *)out, px);
		}
	}
	for (; x < w; x++, out++) {
		const uint8_t *g = src + (size_t)((x & ~1u) - (x & ~15u)) * 2;
		int c = (int)g[(x & 1u) ? 2 : 0] - 16, cu = (int)g[1] - 128, cv = (int)g[3] - 128;
		int r = (298 * c + 409 * cv + 128) >> 8, gg = (298 * c - 100 * cu - 208 * cv + 128) >> 8, b = (298 * c + 516 * cu + 128) >> 8;
		r = r < 0 ? 0 : r > 255 ? 255 : r; gg = gg < 0 ? 0 : gg > 255 ? 255 : gg; b = b < 0 ? 0 : b > 255 ? 255 : b;
		*out = 0xFF000000u | ((uint32_t)b << 16) | ((uint32_t)gg << 8) | (uint32_t)r;
	}
}
#endif
static void idx_rebase(uint16_t *p, uint32_t n, uint16_t k)
{
    uint32_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    uint16x8_t vk = vdupq_n_u16(k);
    for (; i + 8 <= n; i += 8)
        vst1q_u16(p + i, vsubq_u16(vld1q_u16(p + i), vk));
#endif
    for (; i < n; i++)
        p[i] = (uint16_t)(p[i] - k);
}
static int s_plog_request;           /* log the next frame (RECOMP_GPU_EXPT asks, 10 s in) */

static int gpu_on(void)
{
    if (g_gpu_on < 0) {
        const char *e = getenv("RECOMP_GPU");
        g_gpu_on = e && atoi(e) > 0;
        if (g_gpu_on)
            fprintf(stderr, "  [GPU] hardware renderer on (GL)\n");
    }
    return g_gpu_on;
}

/* ---- context ------------------------------------------------------------ */

#if !defined(__vita__)
static SDL_Window *s_win;
static SDL_GLContext s_glctx;
#if defined(GLQ_DESKTOP)
static void gpu_desktop_swap(void) { SDL_GL_SwapWindow(s_win); }
#endif
#endif

/* GLSL -> Cg, for the Vita.
 *
 * vitaGL can take GLSL, but its translator runs inside glLinkProgram, prepends
 * an 11 KB header to every shader, and on the device it crashed there on the
 * very first program (build 5). Sony's compiler takes Cg directly, and the
 * GLSL this file generates is a small, regular subset, so it is rewritten
 * here instead: types and built-ins become Cg by macro, `attribute` becomes a
 * `varying in` (vitaGL binds those by name), and each varying gets a fixed
 * TEXCOORD by name so both stages of a program agree on it. Compile errors
 * then come back through glGetShaderInfoLog instead of taking the process. */
static int gpu_cg_slot(const char *name, size_t len)
{
    static const char *const names[] = { "v_d0", "v_d1", "v_fog", "v_t0", "v_t1", "v_t2", "v_t3" };
    int i;
    for (i = 0; i < 7; i++)
        if (strlen(names[i]) == len && !memcmp(names[i], name, len))
            return i;
    return len == 4 && !memcmp(name, "v_uv", 4) ? 0 : 7;
}

/* Fragment shaders can do their colour maths at half precision (vec2-4 and
 * float become half2-4 and half; the colour pipeline is 8 bits a channel and
 * the NV2A's own combiners only 9), which the Vita's shader units run at up
 * to twice the rate of full precision. Texture coordinates, which need the
 * full 32 bits, are written as fvec2/fvec4 and stay float. */
/* build 136: the Vita Cg compiler's options for every program, RECOMP_SHC_FAST=<fastmath><fastint>
 * (default "11", vitaGL's own). A program compiled with other options gets "// cg<m><i>" in front of
 * its source, so the shader cache keeps the two apart. */
static int s_cg_fm = -1, s_cg_fi = 1;
static void gpu_cg_opts(void)
{
    if (s_cg_fm < 0) {
        const char *e = getenv("RECOMP_SHC_FAST");
        s_cg_fi = !(e && e[0] && e[1] == '0');
        s_cg_fm = !(e && e[0] == '0');
    }
}
static char *gpu_glsl_to_cg_p(const char *src, int vs, int half)
{
    static const char *const pre_f =
        "#define vec2 float2\n#define vec3 float3\n#define vec4 float4\n"
        "#define fvec2 float2\n#define fvec4 float4\n#define ffloat float\n"
        "#define mix(a,b,c) lerp(a,b,c)\n#define fract(x) frac(x)\n"
        "#define inversesqrt rsqrt\n#define samplerCube samplerCUBE\n"
        "#define texture2D tex2D\n#define textureCube texCUBE\n";
    static const char *const pre_h =
        "#define vec2 half2\n#define vec3 half3\n#define vec4 half4\n#define float half\n"
        "#define fvec2 float2\n#define fvec4 float4\n#define ffloat float1\n"
        "#define mix(a,b,c) lerp(a,b,c)\n#define fract(x) frac(x)\n"
        "#define inversesqrt rsqrt\n#define samplerCube samplerCUBE\n"
        "#define texture2D tex2D\n#define textureCube texCUBE\n";
    const char *pre = (half && !vs) ? pre_h : pre_f;
    const char *body = strstr(src, "void main(");
    size_t cap = strlen(src) * 2 + 4096, n = 0;
    char *o = (char *)malloc(cap);
    const char *p = src;
    if (!o)
        return NULL;
    if (!body)
        body = src + strlen(src);
#define CG_PUT(str, len) do { size_t _l = (len); if (n + _l + 1 < cap) { memcpy(o + n, (str), _l); n += _l; } } while (0)
    gpu_cg_opts();
    if (s_cg_fm != 1 || s_cg_fi != 1) {
        char tag[16];
        const int tl = snprintf(tag, sizeof tag, "// cg%d%d\n", s_cg_fm, s_cg_fi);
        CG_PUT(tag, (size_t)tl);
    }
    CG_PUT(pre, strlen(pre));
    {
        // fifastreet: the colour already drawn comes and goes as the target's own bytes (needs vitaShaRK's extensions)
        const char *gl = vs ? "varying out float4 gl_Position : POSITION;\n"
                       : strstr(src, "gl_LastColor") ? "__regformat varying out unsigned char4 n_out : COLOR;\n"
                                                       "__regformat varying in unsigned char4 n_in : FRAGCOLOR;\n"
                                                       "#define gl_LastColor (float4(n_in) * (1.0 / 255.0))\n"
                            : "varying out float4 gl_FragColor : COLOR;\n";
        CG_PUT(gl, strlen(gl));
        if (!vs && strstr(src, "gl_FragCoord")) CG_PUT("varying in float4 gl_FragCoord : WPOS;\n", strlen("varying in float4 gl_FragCoord : WPOS;\n"));
    }
    /* Declarations: everything before main(), statement by statement. */
    while (p < body) {
        const char *e = memchr(p, ';', (size_t)(body - p));
        const char *st = p, *q;
        size_t sl;
        if (!e)
            break;
        while (st < e && (*st == ' ' || *st == '\n' || *st == '\t' || *st == '\r'))
            st++;
        sl = (size_t)(e - st);
        if (sl > 10 && !memcmp(st, "attribute ", 10)) {
            CG_PUT("varying in ", strlen("varying in "));
            CG_PUT(st + 10, sl - 10);
            CG_PUT(";\n", 2);
        } else if (sl > 8 && !memcmp(st, "varying ", 8)) {
            /* "varying <type> <name>" */
            char sem[32];
            const char *nm = st + sl;
            while (nm > st && nm[-1] != ' ')
                nm--;
            snprintf(sem, sizeof sem, " : TEXCOORD%d;\n", gpu_cg_slot(nm, (size_t)(st + sl - nm)));
            CG_PUT(vs ? "varying out " : "varying in ", strlen(vs ? "varying out " : "varying in "));
            CG_PUT(st + 8, sl - 8);
            CG_PUT(sem, strlen(sem));
        } else if (sl) {
            CG_PUT(st, sl);
            CG_PUT(";\n", 2);
        }
        p = e + 1;
        q = p;
        (void)q;
    }
    {
        static const char mainv[] = "void main()", out[] = "gl_FragColor = o;";
        const char *end = !vs && strstr(src, "gl_LastColor") && !strncmp(body, mainv, sizeof mainv - 1) ? strstr(body, out) : NULL;
        if (end) {
            const char *in = body + sizeof mainv - 1;
            CG_PUT("void __nativecolor main()", strlen("void __nativecolor main()"));
            CG_PUT(in, (size_t)(end - in));
            CG_PUT("n_out = unsigned char4(float4(o) * 255.0 + 0.5);", strlen("n_out = unsigned char4(float4(o) * 255.0 + 0.5);"));
            body = end + sizeof out - 1;
        }
    }
    CG_PUT(body, strlen(body));
#undef CG_PUT
    o[n] = 0;
    return o;
}
static char *gpu_glsl_to_cg(const char *src, int vs) { return gpu_glsl_to_cg_p(src, vs, 0); }
static int s_gpu_half = -1;          /* RECOMP_GPU_HALF=0: fragment shaders at full precision */
/* Texture coordinates (build 88, from the Vita compiler's own counts, shcomp in Vita3K):
 *  - s_tsv: the per-texture scale (u_ts.xy: 1/size for linear textures, the render target's
 *    dynamic-resolution scale) is applied in the vertex shader (u_tsv) instead of per pixel;
 *  - s_tdirect: where the vertex program never writes oTn.w (w stays 1), the fragment shader
 *    samples v_tN.xy as it arrives -- a non-dependent read the SGX fetches before the shader
 *    runs -- instead of dividing by w first. Every texture read was dependent before: 543 ->
 *    380 pixel shader instructions over the game's 20 programs, and the reads' latency hidden.
 * RECOMP_GPU_TSV=0 / RECOMP_GPU_TDIRECT=0 turn them off (the first also turns off the second). */
static int s_tsv = -1, s_tdirect = -1;
/* build 127: stages whose texture is a rendered surface read through a format without alpha (u_ts[st].z = 1:
 * the sampled alpha is replaced by 1); the others have u_ts[st].z = 0, where max(a, 0) is a. The fragment
 * programs are generated for the mask instead of taking the max from a uniform: 1-2 instructions a pixel. */
static uint8_t s_aone;
static const char *const k_aone[4] = { " R8.a = 1.0;", " R9.a = 1.0;", " R10.a = 1.0;", " R11.a = 1.0;" };
#define AONE(st) (((s_aone >> (st)) & 1u) ? k_aone[st] : "")
static uint8_t s_cur_d1z;            /* build 127: this draw's vertex program leaves oD1 at (0,0,0,1) */
static uint8_t s_cur_tw = 0xFF;      /* this draw's vertex program's oTn.w writes (0xFF: not a vertex program) */
static void gpu_tc_flags(void)
{
    if (s_tsv < 0) {
        const char *e = getenv("RECOMP_GPU_TSV"), *d = getenv("RECOMP_GPU_TDIRECT");
        s_tsv = !e || e[0] != '0';
        s_tdirect = s_tsv && (!d || d[0] != '0');
    }
}

static char s_dump_tag[32] = "x";
static int s_fetch_bad;      // fifastreet: the console's compiler does not take the colour already drawn: scenes instead
static GLuint gpu_compile_body(GLenum type, const char *src)
{
    GLuint s;
    GLint ok = 0;
#if defined(__vita__)
    char *cg;
    int half;
    if (s_gpu_half < 0) {
        const char *e = getenv("RECOMP_GPU_HALF");
        s_gpu_half = !e || e[0] != '0';
    }
    half = s_gpu_half && type == GL_FRAGMENT_SHADER && strstr(src, "fvec4") != NULL;
    cg = gpu_glsl_to_cg_p(src, type == GL_VERTEX_SHADER, half);
    s = glCreateShader(type == GL_VERTEX_SHADER ? GL_CG_VERTEX_SHADER_EXT : GL_CG_FRAGMENT_SHADER_EXT);
#else
    s = glCreateShader(type);
    if (getenv("RECOMP_GPU_CG_TEST")) {     /* show what the Vita would compile */
        char *cg = gpu_glsl_to_cg_p(src, type == GL_VERTEX_SHADER, strstr(src, "fvec4") != NULL);
        static int shown;
        if (cg && strstr(src, "fvec4") && shown++ < 2) fprintf(stderr, "---- Cg ----\n%s\n------------\n", cg);
        free(cg);
    }
#endif
    {   /* RECOMP_GPU_SRC_DUMP=dir: every shader source, for checking them
         * against the Vita's GLSL translator off the device. */
        static int n;
        const char *dir = getenv("RECOMP_GPU_SRC_DUMP");
        if (dir) {
            char path[512];
            FILE *f;
            snprintf(path, sizeof path, "%s/%04d_%s_%s.glsl", dir, n,
                     type == GL_VERTEX_SHADER ? "vs" : "fs", s_dump_tag);
            if ((f = fopen(path, "w"))) { fputs(src, f); fclose(f); }
            {
                /* as the Vita compiles it: fragment shaders in half precision unless RECOMP_GPU_HALF=0 */
                const char *he = getenv("RECOMP_GPU_HALF");
                char *cg = gpu_glsl_to_cg_p(src, type == GL_VERTEX_SHADER,
                                            (!he || he[0] != '0') && type == GL_FRAGMENT_SHADER &&
                                            strstr(src, "fvec4") != NULL);
                snprintf(path, sizeof path, "%s/%04d_%s_%s.cg", dir, n,
                         type == GL_VERTEX_SHADER ? "vs" : "fs", s_dump_tag);
                if (cg && (f = fopen(path, "w"))) { fputs(cg, f); fclose(f); }
                free(cg);
            }
            n++;
        }
    }
#if defined(__vita__)
    {
        const char *srcs[1] = { cg ? cg : src };
        glShaderSource(s, 1, srcs, NULL);
    }
#else
    const char *srcs[2] = { "#version 120\n#define fvec2 vec2\n#define fvec4 vec4\n#define ffloat float\n", src };
    glShaderSource(s, 2, srcs, NULL);
#endif
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
#if defined(__vita__)
    if (!ok && half) {
        /* the half-precision form did not compile: say why once, and use
         * the full-precision one instead */
        static int told;
        char log[1024];
        GLsizei ln = 0;
        log[0] = 0;
        glGetShaderInfoLog(s, sizeof log, &ln, log);
        if (told++ < 3)
            fprintf(stderr, "  [GPU] half-precision shader did not compile, using full precision:\n%s\n", log);
        glDeleteShader(s);
        free(cg);
        cg = gpu_glsl_to_cg_p(src, 0, 0);
        s = glCreateShader(GL_CG_FRAGMENT_SHADER_EXT);
        {
            const char *srcs[1] = { cg ? cg : src };
            glShaderSource(s, 1, srcs, NULL);
        }
        glCompileShader(s);
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    }
#endif
    if (!ok) {
        static int shown;
        char log[2048];
        GLsizei n = 0;
        log[0] = 0;
        if (strstr(src, "gl_LastColor")) s_fetch_bad = 1;
        glGetShaderInfoLog(s, sizeof log, &n, log);
        if (shown++ < 6)
#if defined(__vita__)
            fprintf(stderr, "  [GPU] shader compile failed:\n%s\n--- source ---\n%s\n", log, cg ? cg : src);
#else
            fprintf(stderr, "  [GPU] shader compile failed:\n%s\n--- source ---\n%s\n", log, src);
#endif
    }
#if defined(__vita__)
    free(cg);
#endif
    return s;
}

static GLuint gpu_link_body(GLuint vs, GLuint fs)
{
    GLuint p = glCreateProgram();
    GLint ok = 0;
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "a_pos");
    glBindAttribLocation(p, 1, "a_d0");
    glBindAttribLocation(p, 2, "a_d1");
    glBindAttribLocation(p, 3, "a_fog");
    glBindAttribLocation(p, 4, "a_t0");
    glBindAttribLocation(p, 5, "a_t1");
    glBindAttribLocation(p, 6, "a_t2");
    glBindAttribLocation(p, 7, "a_t3");
    {   /* translated vertex programs read the title's arrays as a0..a15 */
        int i;
        for (i = 0; i < 16; i++) {
            char nm[8];
            snprintf(nm, sizeof nm, "a%d", i);
            glBindAttribLocation(p, (GLuint)i, nm);
        }
    }
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        GLsizei n = 0;
        glGetProgramInfoLog(p, sizeof log, &n, log);
        fprintf(stderr, "  [GPU] program link failed: %s\n", log);
    }
    return p;
}

/* build 102: shader compiles and links timed, for the hitch report (nv2a_gpu_hitch_info): vitaGL compiles
 * Cg at the first use of a program a run has not cached yet, tens of milliseconds on the GPU thread */
static uint32_t s_hf_sh_n, s_hf_sh_us;
// fifastreet: FIFS_LATE=1 writes a [LATE] line for every frame that took more than 20 ms, with what the GPU thread did in it
enum { LT_UP, LT_KEY, LT_ONCE, LT_PUT, LT_N };
static uint32_t s_lt_us[LT_N], s_lt_n[LT_N];
static int s_lt_on;
#define LT_BEGIN(t) const uint64_t t = s_lt_on ? gpu_now_us() : 0
#define LT_END(t, k) do { if (s_lt_on) { s_lt_us[k] += (uint32_t)(gpu_now_us() - (t)); s_lt_n[k]++; } } while (0)
static uint32_t s_tw_div, s_tw_direct, s_tw_form3; static uint32_t s_hf_tex_n, s_hf_tex_kb;   /* texture uploads, never reset (the [FPS] line's counters are) */ static void pw_cg(const char *cg), pw_seen(GLenum type, const char *src, GLuint id), pw_ask(const char *name), pw_step(void); static GLuint pw_shader(GLenum type, const char *src), pw_compile(GLenum type, const char *src), pw_link(GLuint vs, GLuint fs); static int pw_write(void);   // fifastreet: at the end of the file
#include "nv2a_shc.inc"     /* build 130: shaders compiled off the GPU thread */
/* lock: the compile may run the Vita's compiler, which the compiler thread may be running (nv2a_shc.inc) */
static GLuint gpu_compile_x(GLenum type, const char *src, int lock)
{
    const uint64_t t0 = gpu_now_us();
    GLuint s;
    if (lock) shc_lock();
    s = gpu_compile_body(type, src);
    if (lock) shc_unlock(); pw_seen(type, src, s);
    s_hf_sh_n++;
    s_hf_sh_us += (uint32_t)(gpu_now_us() - t0);
    return s;
}
static GLuint gpu_compile(GLenum type, const char *src) { return gpu_compile_x(type, src, 1); }
/* (the cache has it: vitaGL reads the file and does not compile) */
static GLuint gpu_compile_nolock(GLenum type, const char *src) { return gpu_compile_x(type, src, 0); }
static GLuint gpu_link(GLuint vs, GLuint fs)
{
    const uint64_t t0 = gpu_now_us();
    const GLuint p = gpu_link_body(vs, fs);
    s_hf_sh_us += (uint32_t)(gpu_now_us() - t0);
    return p;
}

static volatile uint32_t s_hflip[8];       /* the last flips' intervals, us, by s_gpu_frame & 7 */
/* build 108: microseconds the GPU thread spent in its periodic reports ([FPS] every 5 s here, the
 * pushbuffer survey's [GPU]/[PB] every 10 s in xbox_memory_layout.c) -- 106-1's hitches came every 5
 * and 10 s, right after those reports */
volatile uint32_t g_gpu_report_us;
/* build 102: what the GPU thread did since the last call, for the game thread's [HITCH] line: [0] frames
 * flipped, [1] the longest flip interval among them (us, last 8 at most), [2] draws, [3] texture uploads,
 * [4] their KB, [5] shader compiles, [6] compile + link us, [7] executor busy us, [8] (108) report us.
 * Counters only grow here, so the reader's deltas need no lock. */
void nv2a_gpu_hitch_info(uint32_t out[10])
{
    extern volatile uint64_t g_pb_busy_us;
    static uint32_t prev[7], prev_frame;
    const uint32_t f = s_gpu_frame;
    uint32_t cur[7], i, n, mx = 0;
    cur[0] = s_gpu_draws; cur[1] = s_hf_tex_n; cur[2] = s_hf_tex_kb;
    cur[3] = s_hf_sh_n; cur[4] = s_hf_sh_us; cur[5] = (uint32_t)g_pb_busy_us; cur[6] = g_gpu_report_us;
    n = f - prev_frame;
    for (i = 0; i < n && i < 8u; i++) { const uint32_t v = s_hflip[(f - i) & 7u]; if (v > mx) mx = v; }
    out[0] = n; out[1] = mx;
    for (i = 0; i < 7; i++) { out[2 + i] = cur[i] - prev[i]; prev[i] = cur[i]; }
    out[9] = 0;
    prev_frame = f;
}

static const char *k_present_vs =
    "attribute vec4 a_pos;\n"
    "varying vec2 v_uv;\n"
    "void main() { v_uv = a_pos.zw; gl_Position = vec4(a_pos.xy, 0.0, 1.0); }\n";
// fifastreet: how strong the colours are shown, K_LOOK: FIFS_COLOR=<n> per cent of their saturation and FIFS_DIM=<n> per cent
// of the way to a curve that lowers the middle tones and leaves black and white where they are. The Vita 1000's OLED shows
// a television's colours much stronger than they were meant. 100 and 0: as the title draws them
// Written out in main: vitaGL's translator takes no other function next to the varyings. %.2f: the two values, gpu_look_fs
#define K_LOOK "  c = mix(vec3(dot(c, vec3(0.299, 0.587, 0.114))), c, %.2f);\n  c = mix(c, c * c, %.2f);\n"
static const char *k_present_fs =
    "uniform sampler2D u_tex;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  vec3 c = texture2D(u_tex, v_uv).rgb;\n"
    K_LOOK
    "  gl_FragColor = vec4(c, 1.0);\n"
    "}\n";
/* Build 113: the title's gamma ramp (the Xbox's video DAC passes every pixel shown through it): the same
 * present with a 256x1 lookup per channel (u_lut, texture unit 1). The title's port reads the ramp out of
 * guest memory (xbox_host_gamma_ramp, dah2_d3d.c); an identity ramp keeps the plain present. */
static const char *k_present_gfs =
    "uniform sampler2D u_tex;\n"
    "uniform sampler2D u_lut;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  vec3 c = texture2D(u_tex, v_uv).rgb * (255.0/256.0) + (0.5/256.0);\n"
    "  c = vec3(texture2D(u_lut, vec2(c.r, 0.5)).r, texture2D(u_lut, vec2(c.g, 0.5)).g, texture2D(u_lut, vec2(c.b, 0.5)).b);\n"
    K_LOOK
    "  gl_FragColor = vec4(c, 1.0);\n"
    "}\n";
static const char *gpu_look_fs(const char *fs)
{
    static char src[1200];
    const char *c = getenv("FIFS_COLOR"), *d = getenv("FIFS_DIM");
    const int color = c ? atoi(c) : 85, dim = d ? atoi(d) : 12;
    snprintf(src, sizeof src, fs, color / 100.0, dim / 100.0);
    return src;
}
__attribute__((weak)) int xbox_host_gamma_ramp(uint8_t out[768]) { (void)out; return 0; }
static GLuint s_present_gprog, s_gamma_tex;
static GLint s_present_gloc = -1;
static int s_gamma_on;
static uint8_t s_gamma_cur[768];
/* Build 123: the port's brightness (the settings panel's BRIGHTNESS, dah2_settings.c): a gamma lift
 * out = in^(1/g) through the same lookup. The game's colours on the Xbox were made for a TV, and the
 * Xbox captures of the sunny streets read like this render lifted by about 1.6-2.0 (sunlit pavement
 * 0.5 -> 0.75, shaded walls 0.2 -> 0.45, the player's suit in shade 0.2 -> 0.45): the lift brings up
 * what is dark against what is bright, which is the player against the street. 1.0 = as drawn. */
static volatile float s_port_gamma = 1.0f;
void nv2a_gpu_set_brightness(float g) { s_port_gamma = (g >= 0.5f && g <= 3.0f) ? g : 1.0f; }
GLuint g_fg_present_lut;               /* (nv2a_glq_fg.inc: the generated frames' present uses it too) */
/* At a present, now and then: the title's ramp and the port's lift, into the lookup texture when
 * either changed. */
static void gpu_gamma_poll(void)
{
    static int env = -1, have;
    static float applied_g = 1.0f;
    uint8_t r[768];
    int i, ident = 1, title, use_title;
    const float g = s_port_gamma;
    /* Opt-in (RECOMP_GAMMA=1): DAH2's ramp turned out to DARKEN (0 32 64 128 192 255 -> 0 18 49 117
     * 189 255, gamma ~1.15, set at the start of play) -- a TV-era curve; on the Vita's screen it only makes
     * dark scenes and the player darker, which is what the user asked to fix. Off, the port still logs it. */
    if (env < 0) { const char *e = getenv("RECOMP_GAMMA"); env = e && e[0] == '1'; }
    if (!s_present_gprog || (s_gpu_frame % 30u) != 1u)
        return;
    title = xbox_host_gamma_ramp(r);
    if (!title)
        for (i = 0; i < 256; i++) r[i] = r[256 + i] = r[512 + i] = (uint8_t)i;
    if (have && !memcmp(r, s_gamma_cur, sizeof r) && g == applied_g)
        return;
    if (title && (!have || memcmp(r, s_gamma_cur, sizeof r))) {
        int tid = 1;
        for (i = 0; i < 256; i++)
            if (r[i] != i || r[256 + i] != i || r[512 + i] != i) { tid = 0; break; }
        /* (only when the ramp changed: the title sets it rarely) */
        fprintf(stderr, "[GPU] gamma ramp from the title: %s (R 0:%u 32:%u 64:%u 128:%u 192:%u 255:%u, G 128:%u, B 128:%u)\n",
                tid ? "identity" : env ? "applied at the present" : "not applied (RECOMP_GAMMA=1 applies it)", r[0], r[32], r[64], r[128], r[192], r[255], r[256 + 128], r[512 + 128]);
    }
    if (g != applied_g || !have)
        fprintf(stderr, "[GPU] brightness %.2f%s\n", (double)g, g == 1.0f ? " (as drawn)" : " (a lift at the present)");
    have = 1;
    memcpy(s_gamma_cur, r, sizeof r);
    applied_g = g;
    use_title = 0;
    if (title && env)
        for (i = 0; i < 256; i++)
            if (r[i] != i || r[256 + i] != i || r[512 + i] != i) { use_title = 1; break; }
    ident = !use_title && g == 1.0f;
    if (!ident) {
        uint8_t px[256 * 4];
        const float inv = 1.0f / g;
        int c;
        for (i = 0; i < 256; i++) {
            for (c = 0; c < 3; c++) {
                const float base = (float)(use_title ? r[c * 256 + i] : i) / 255.0f;
                float v = powf(base, inv) * 255.0f + 0.5f;
                px[i * 4 + c] = (uint8_t)(v > 255.0f ? 255.0f : v);
            }
            px[i * 4 + 3] = 255;
        }
        if (!s_gamma_tex) glGenTextures(1, &s_gamma_tex);
        gpu_tb_active(1);
        gpu_tb_bind(GL_TEXTURE_2D, s_gamma_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gpu_tb_active(0);
    }
    s_gamma_on = !ident;
    g_fg_present_lut = s_gamma_on ? s_gamma_tex : 0;
}

/* ---- the port's settings panel (build 105) ---------------------------------
 * Text over the picture, drawn after the present: lines from xbox_host_overlay (the
 * title's port provides it -- dah2_settings.c), in a 5x7 pixel font of our own, from a 512x32
 * atlas (rows 0-7 white glyphs, 8-15 yellow, 16-23 grey; the panel's translucent black at
 * 504..511 x 24..31), blended with the present's vertex program and a fragment program that
 * keeps the texture's alpha. */
typedef struct { char text[48]; uint8_t color; } HostOverlayLine;
__attribute__((weak)) int xbox_host_overlay(HostOverlayLine *out, int max) { (void)out; (void)max; return 0; }
static const char *k_overlay_fs =
    "uniform sampler2D u_tex;\n"
    "varying vec2 v_uv;\n"
    "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";
static const char k_ov_chars[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:.-/()'<>,";
/* each glyph: 7 rows of 5 bits, top row first, leftmost pixel = bit 4 */
static const uint8_t k_ov_font[][7] = {
    {0,0,0,0,0,0,0},                                   /* space */
    {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30}, {14,17,16,16,16,17,14}, {30,17,17,17,17,17,30},   /* A B C D */
    {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16}, {14,17,16,23,17,17,15}, {17,17,17,31,17,17,17},   /* E F G H */
    {14,4,4,4,4,4,14}, {7,2,2,2,2,18,12}, {17,18,20,24,20,18,17}, {16,16,16,16,16,16,31},              /* I J K L */
    {17,27,21,21,17,17,17}, {17,17,25,21,19,17,17}, {14,17,17,17,17,17,14}, {30,17,17,30,16,16,16},    /* M N O P */
    {14,17,17,17,21,18,13}, {30,17,17,30,20,18,17}, {15,16,16,14,1,1,30}, {31,4,4,4,4,4,4},            /* Q R S T */
    {17,17,17,17,17,17,14}, {17,17,17,17,17,10,4}, {17,17,17,21,21,21,10}, {17,17,10,4,10,17,17},      /* U V W X */
    {17,17,10,4,4,4,4}, {31,1,2,4,8,16,31},                                                            /* Y Z */
    {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31}, {31,2,4,2,1,17,14},                 /* 0 1 2 3 */
    {2,6,10,18,31,2,2}, {31,16,30,1,1,17,14}, {6,8,16,30,17,17,14}, {31,1,2,4,8,8,8},                  /* 4 5 6 7 */
    {14,17,17,14,17,17,14}, {14,17,17,15,1,2,12},                                                      /* 8 9 */
    {0,12,12,0,12,12,0}, {0,0,0,0,0,12,12}, {0,0,0,31,0,0,0}, {1,1,2,4,8,16,16},                      /* : . - / */
    {2,4,8,8,8,4,2}, {8,4,2,2,2,4,8}, {12,4,8,0,0,0,0}, {2,4,8,16,8,4,2}, {8,4,2,1,2,4,8},            /* ( ) ' < > */
    {0,0,0,0,12,4,8},                                                                                  /* , */
};
static GLuint s_ov_prog, s_ov_tex;
static GLint s_ov_loc = -1;
static void gpu_use_program(GLuint prog);
static void gpu_overlay_init(void)
{
    static uint32_t px[32 * 512];
    static const uint32_t cols[3] = { 0xFFFFFFFFu, 0xFF40E0FFu, 0xFFB0B0B0u };   /* RGBA bytes, little-endian */
    int g, r, x, c;
    memset(px, 0, sizeof px);
    for (c = 0; c < 3; c++)
        for (g = 0; g < (int)(sizeof k_ov_font / sizeof k_ov_font[0]); g++)
            for (r = 0; r < 7; r++)
                for (x = 0; x < 5; x++)
                    if (k_ov_font[g][r] & (16 >> x)) px[(c * 8 + r) * 512 + g * 6 + x] = cols[c];
    for (r = 24; r < 32; r++)
        for (x = 504; x < 512; x++) px[r * 512 + x] = 0xC0000000u;          /* black, alpha 0.75 */
    glGenTextures(1, &s_ov_tex);
    gpu_tb_bind(GL_TEXTURE_2D, s_ov_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 512, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}
static int ov_glyph(char ch)
{
    const char *p;
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
    p = strchr(k_ov_chars, ch);
    return (p && ch) ? (int)(p - k_ov_chars) : 0;
}
static void gpu_overlay_draw(void)
{
    static float v[(2 + 12 * 48) * 6 * 4];
    HostOverlayLine lines[12];
    const int n = xbox_host_overlay(lines, 12);
    const int S = s_scr_h >= 540 ? 3 : 2, cw = 6 * S, lh = 10 * S;
    int i, j, maxc = 1, nv = 0, pw, ph, x0, y0;
    if (n <= 0 || !s_ov_prog || !s_ov_tex) return;
    for (i = 0; i < n; i++) { int l = (int)strlen(lines[i].text); if (l > maxc) maxc = l; }
    pw = (maxc + 4) * cw; ph = (n + 2) * lh;
    if (pw > s_scr_w) pw = s_scr_w;
    x0 = (s_scr_w - pw) / 2; y0 = (s_scr_h - ph) / 2;
#define OV_QUAD(X0, Y0, X1, Y1, U0, V0, U1, V1) do { \
        const float ax = -1.0f + 2.0f * (float)(X0) / (float)s_scr_w, bx = -1.0f + 2.0f * (float)(X1) / (float)s_scr_w; \
        const float ay = 1.0f - 2.0f * (float)(Y0) / (float)s_scr_h, by = 1.0f - 2.0f * (float)(Y1) / (float)s_scr_h; \
        const float q_[24] = { ax, ay, (U0), (V0),  bx, ay, (U1), (V0),  ax, by, (U0), (V1), \
                               bx, ay, (U1), (V0),  bx, by, (U1), (V1),  ax, by, (U0), (V1) }; \
        memcpy(&v[nv * 4], q_, sizeof q_); nv += 6; } while (0)
    OV_QUAD(x0, y0, x0 + pw, y0 + ph, 507.5f / 512.0f, 27.5f / 32.0f, 508.5f / 512.0f, 28.5f / 32.0f);
    for (i = 0; i < n; i++) {
        const int col = lines[i].color < 3 ? lines[i].color : 0;
        for (j = 0; lines[i].text[j] && j < 47; j++) {
            const int g = ov_glyph(lines[i].text[j]);
            const int x = x0 + 2 * cw + j * cw, y = y0 + lh + i * lh + (lh - 7 * S) / 2;
            if (!g) continue;
            OV_QUAD(x, y, x + 5 * S, y + 7 * S, (float)(g * 6) / 512.0f, (float)(col * 8) / 32.0f,
                    (float)(g * 6 + 5) / 512.0f, (float)(col * 8 + 7) / 32.0f);
        }
    }
#undef OV_QUAD
    glViewport(0, 0, s_scr_w, s_scr_h);
    gpu_use_program(s_ov_prog);
    gpu_tb_active(0);
    gpu_tb_bind(GL_TEXTURE_2D, s_ov_tex);
    glUniform1i(s_ov_loc, 0);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    for (i = 1; i < 8; i++) glDisableVertexAttribArray(i);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, v);
    glDrawArrays(GL_TRIANGLES, 0, nv);
    glDisable(GL_BLEND);
}


/* ---- renderer self-test ----------------------------------------------------
 *
 * A few tiny draws into a 16x16 target at start-up, each read back and
 * checked: vertex attribute formats, uniform arrays (indexed by a value from
 * a vertex, the way skinning indexes them), and the texture formats the title
 * uses. Mesa passes all of them; on the Vita a failure here names the part of
 * the GPU path that renders differently, straight from the log. On by default
 * on the Vita (RECOMP_GPU_SELFTEST=0 turns it off), opt-in elsewhere. */
/* Set when the self-test or a texture check finds the GPU's DXT path wrong:
 * from then on DXT textures are decoded on the CPU like everything else. */
static int s_dxt_broken;
static GLuint s_st_fbo, s_st_ptex;      /* kept for the texture checks (gpu_tex_check) */
static uint8_t s_st_dxt5big[2048];      /* 64x32 DXT5, all green opaque */
static int gpu_selftest_px(GLuint prog, const float *pos2, const void *attr, GLenum type,
                           GLint size, GLboolean norm, GLsizei astride, uint8_t *out, int full)
{
    glUseProgram(prog);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    {
        int a;
        for (a = 2; a < 16; a++) glDisableVertexAttribArray(a);
    }
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, pos2);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, size, type, norm, astride, attr);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    memset(out, 0, full ? 16 * 16 * 4 : 4);
    if (full) glReadPixels(0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, out);
    else      glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
    glDisableVertexAttribArray(1);
    return 1;
}

static int gpu_selftest_check(const char *what, const uint8_t got[4], const uint8_t want[4], int tol)
{
    int c, ok = 1;
    for (c = 0; c < 4; c++)
        if (abs((int)got[c] - (int)want[c]) > tol) ok = 0;
    fprintf(stderr, "[GPU] selftest %-22s got %3u %3u %3u %3u  want %3u %3u %3u %3u  %s\n", what,
            got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3], ok ? "ok" : "FAIL");
    return ok;
}

static void gpu_selftest(void)
{
    static const char *vs_attr =
        "attribute vec4 a0;\nattribute vec4 a1;\nvarying vec4 v_d0;\n"
        "void main() { v_d0 = a1; gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
    static const char *fs_attr =
        "varying vec4 v_d0;\nvoid main() { gl_FragColor = v_d0 * 0.5 + 0.5; }\n";
    static const char *vs_arr =
        "attribute vec4 a0;\nattribute vec4 a1;\nuniform vec4 c[8];\nvarying vec4 v_d0;\n"
        "void main() { v_d0 = c[int(a1.x + 0.5)]; gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
    static const char *fs_tex =
        "uniform sampler2D u_tex;\nvarying vec4 v_d0;\n"
        "void main() { gl_FragColor = texture2D(u_tex, v_d0.xy); }\n";
    static const float tri[6] = { -1, -1, 3, -1, -1, 3 };
    const char *e = getenv("RECOMP_GPU_SELFTEST");
    GLuint tex, fbo, p_attr, p_arr, p_tex;
    int fails = 0, i;
    uint8_t got[4];
#if defined(__vita__) && !defined(DAH2_RELEASE) && !defined(RECOMP_RELEASE)
    if (e && e[0] == '0') return;
#else
    /* build 132: off in release builds -- every hardware run has passed it (the cube note aside), and it
     * cost ~1.2 s of every boot (a GPU sync per check) plus, on a player's first run, compiling its
     * eight programs. RECOMP_GPU_SELFTEST=1 runs it. */
    if (!e || e[0] == '0') return;
#endif
    glGenTextures(1, &tex);
    gpu_tb_bind(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glViewport(0, 0, 16, 16);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    p_attr = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_attr), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
    p_arr = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_arr), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
    p_tex = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_attr), gpu_compile(GL_FRAGMENT_SHADER, fs_tex));

    {   /* attribute formats: (0.5, -0.5, 0.25, w) -> colour v*0.5+0.5 */
        static const float f4[3][4] = { { 0.5f, -0.5f, 0.25f, 1.0f }, { 0.5f, -0.5f, 0.25f, 1.0f },
                                        { 0.5f, -0.5f, 0.25f, 1.0f } };
        static const int16_t s4[3][4] = { { 16384, -16384, 8192, 32767 }, { 16384, -16384, 8192, 32767 },
                                          { 16384, -16384, 8192, 32767 } };
        static const int16_t s3[3][3] = { { 16384, -16384, 8192 }, { 16384, -16384, 8192 }, { 16384, -16384, 8192 } };
        static const int16_t si[3][4] = { { 1, 0, -1, 0 }, { 1, 0, -1, 0 }, { 1, 0, -1, 0 } };
        static const uint8_t u4[3][4] = { { 255, 0, 128, 255 }, { 255, 0, 128, 255 }, { 255, 0, 128, 255 } };
        static const struct { const char *name; const void *d; GLenum type; GLint size; GLboolean norm;
                              GLsizei stride; uint8_t want[4]; } t[] = {
            { "attr F32 x4",    f4, GL_FLOAT,         4, GL_FALSE, 16, { 191,  64, 159, 255 } },
            { "attr F32 x3",    f4, GL_FLOAT,         3, GL_FALSE, 16, { 191,  64, 159, 255 } },
            { "attr S16N x4",   s4, GL_SHORT,         4, GL_TRUE,   8, { 191,  64, 159, 255 } },
            { "attr S16N x3",   s3, GL_SHORT,         3, GL_TRUE,   6, { 191,  64, 159, 255 } },
            { "attr S16N x3 s8", s4, GL_SHORT,        3, GL_TRUE,   8, { 191,  64, 159, 255 } },
            { "attr S16N x2",   s4, GL_SHORT,         2, GL_TRUE,   8, { 191,  64, 128, 255 } },
            { "attr S16 x3",    si, GL_SHORT,         3, GL_FALSE,  8, { 255, 128,   0, 255 } },
            { "attr U8N x4",    u4, GL_UNSIGNED_BYTE, 4, GL_TRUE,   4, { 255, 128, 191, 255 } },
            { "attr U8N x3",    u4, GL_UNSIGNED_BYTE, 3, GL_TRUE,   4, { 255, 128, 191, 255 } },
        };
        for (i = 0; i < (int)(sizeof t / sizeof t[0]); i++) {
            gpu_selftest_px(p_attr, tri, t[i].d, t[i].type, t[i].size, t[i].norm, t[i].stride, got, 0);
            fails += !gpu_selftest_check(t[i].name, got, t[i].want, 3);
        }
    }
    {   /* a uniform array indexed by a vertex value */
        static const float idx[3][4] = { { 5, 0, 0, 0 }, { 5, 0, 0, 0 }, { 5, 0, 0, 0 } };
        float cv[8][4];
        static const uint8_t want[4] = { 255, 0, 128, 191 };
        for (i = 0; i < 8; i++) { cv[i][0] = -1; cv[i][1] = -1; cv[i][2] = -1; cv[i][3] = -1; }
        cv[5][0] = 1; cv[5][1] = -1; cv[5][2] = 0; cv[5][3] = 0.5f;
        glUseProgram(p_arr);
        glUniform4fv(glGetUniformLocation(p_arr, "c"), 8, &cv[0][0]);
        gpu_selftest_px(p_arr, tri, idx, GL_FLOAT, 4, GL_FALSE, 16, got, 0);
        fails += !gpu_selftest_check("uniform array c[i]", got, want, 3);
        {   /* the same array read at a fixed index, and indexed with the
             * whole attribute in use: which half of the above goes wrong */
            static const char *vs_fix =
                "attribute vec4 a0;\nattribute vec4 a1;\nuniform vec4 c[8];\nvarying vec4 v_d0;\n"
                "void main() { v_d0 = c[5] + a1*0.0; gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
            static const char *vs_dyn =
                "attribute vec4 a0;\nattribute vec4 a1;\nuniform vec4 c[8];\nvarying vec4 v_d0;\n"
                "void main() { int i = int(clamp(a1.x + 0.5, 0.0, 7.0)); v_d0 = c[i] + vec4(a1.yzw, 0.0)*0.0;"
                " gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
            GLuint p_fix = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_fix), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
            GLuint p_dyn = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_dyn), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
            glUseProgram(p_fix);
            glUniform4fv(glGetUniformLocation(p_fix, "c"), 8, &cv[0][0]);
            gpu_selftest_px(p_fix, tri, idx, GL_FLOAT, 4, GL_FALSE, 16, got, 0);
            fails += !gpu_selftest_check("uniform array c[5]", got, want, 3);
            glUseProgram(p_dyn);
            glUniform4fv(glGetUniformLocation(p_dyn, "c"), 8, &cv[0][0]);
            gpu_selftest_px(p_dyn, tri, idx, GL_FLOAT, 4, GL_FALSE, 16, got, 0);
            fails += !gpu_selftest_check("uniform array c[clamp]", got, want, 3);
        }
    }
    {   /* The packed vertex layout of a lit, textured mesh (the ground's):
         * float3 position, float2 texcoord, D3DCOLOR, 24 bytes a vertex, in
         * a buffer object behind a vertex array object and drawn indexed --
         * the way gpu_draw_program feeds the GPU. The colour must come out
         * per vertex, in RGBA order. */
        static const char *vs_mesh =
            "attribute vec4 a0;\nattribute vec4 a1;\nattribute vec4 a2;\nvarying vec4 v_d0;\n"
            "void main() { vec4 V0 = vec4(a0.xyz, 1.0); vec4 V1 = vec4(a1.xy, 0.0, 1.0); vec4 V2 = a2.bgra;\n"
            " v_d0 = V2 * 2.0 - 1.0 + V1 * 0.0; gl_Position = vec4(V0.xy, 0.0, 1.0); }\n";
        static const uint8_t want[4] = { 224, 192, 32, 255 };
        uint8_t vb[3 * 28];
        static const uint16_t ib[3] = { 0, 1, 2 };
        GLuint p_mesh = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_mesh), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
        int variant;
        for (variant = 0; variant < 3; variant++) {
            /* 0: stride 24 (float3 position), 1: stride 28 (float4
             * position, as the HUD's), 2: stride 24 from client memory */
            uint32_t stride = variant == 1 ? 28 : 24, pos_n = variant == 1 ? 4 : 3, k;
            GLuint vbo = 0, ibo = 0, vao = 0;
            static const char *names[3] = { "mesh f3/f2/color s24", "mesh f4/f2/color s28", "mesh s24 client" };
            memset(vb, 0, sizeof vb);
            for (k = 0; k < 3; k++) {
                float pos[4] = { tri[k * 2], tri[k * 2 + 1], 0.5f, 1.0f }, uv[2] = { 0.25f, 0.75f };
                uint8_t *v = vb + k * stride;
                memcpy(v, pos, pos_n * 4);
                memcpy(v + pos_n * 4, uv, 8);
                v[pos_n * 4 + 8] = 0x20; v[pos_n * 4 + 9] = 0xC0;      /* B G R A */
                v[pos_n * 4 + 10] = 0xE0; v[pos_n * 4 + 11] = 0xFF;
            }
            glUseProgram(p_mesh);
            if (variant != 2) {
                glGenBuffers(1, &vbo);
                glGenBuffers(1, &ibo);
                glBindBuffer(GL_ARRAY_BUFFER, vbo);
                glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(3 * stride), vb, GL_STATIC_DRAW);
            } else
                glBindBuffer(GL_ARRAY_BUFFER, 0);
            glGenVertexArrays(1, &vao);
            glBindVertexArray(vao);
            if (variant != 2) glBindBuffer(GL_ARRAY_BUFFER, vbo);
            {
                const uint8_t *base = variant != 2 ? NULL : vb;
                glVertexAttribPointer(0, (GLint)pos_n, GL_FLOAT, GL_FALSE, (GLsizei)stride, base);
                glEnableVertexAttribArray(0);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, (GLsizei)stride, base + pos_n * 4);
                glEnableVertexAttribArray(1);
                glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, (GLsizei)stride, base + pos_n * 4 + 8);
                glEnableVertexAttribArray(2);
            }
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
            if (variant != 2) {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
                glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof ib, ib, GL_STREAM_DRAW);
                glDrawRangeElements(GL_TRIANGLES, 0, 2, 3, GL_UNSIGNED_SHORT, (const void *)0);
            } else {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
                glDrawRangeElements(GL_TRIANGLES, 0, 2, 3, GL_UNSIGNED_SHORT, ib);
            }
            memset(got, 0, 4);
            glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
            fails += !gpu_selftest_check(names[variant], got, want, 3);
            glBindVertexArray(0);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            glDeleteVertexArrays(1, &vao);
            if (vbo) glDeleteBuffers(1, &vbo);
            if (ibo) glDeleteBuffers(1, &ibo);
        }
    }
    {   /* build 119: the head's vertex layout -- nine inputs at generic indices 0-4 and 10-13 (float3
         * position, float3 normal, two D3DCOLORs, float2, four float3 morph targets), interleaved in one
         * buffer behind a VAO, linked with gpu_link's a0..a15 bindings. One program, a selector uniform
         * picks the input that comes out as the colour: each input must arrive as itself. (The player's
         * head is drawn this way and reads dark on the Vita; a normal arriving as another input would
         * do exactly that.) */
        static const char *vs_9 =
            "attribute vec4 a0;\nattribute vec4 a1;\nattribute vec4 a2;\nattribute vec4 a3;\nattribute vec4 a4;\n"
            "attribute vec4 a10;\nattribute vec4 a11;\nattribute vec4 a12;\nattribute vec4 a13;\n"
            "uniform vec4 u_sa;\nuniform vec4 u_sb;\nvarying vec4 v_d0;\n"
            "void main() { vec3 v = a1.xyz*u_sa.x + a2.xyz*u_sa.y + a3.xyz*u_sa.z + vec3(a4.xy, 0.0)*u_sa.w\n"
            "  + a10.xyz*u_sb.x + a11.xyz*u_sb.y + a12.xyz*u_sb.z + a13.xyz*u_sb.w;\n"
            "  v_d0 = vec4(v, 1.0); gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
        static const float f1[3] = { 0.5f, -0.5f, 0.25f }, f4[2] = { -0.5f, 0.75f };
        static const float f10[3] = { 0.25f, 0.0f, -0.25f }, f11[3] = { -0.25f, 0.5f, 0.0f };
        static const float f12[3] = { 0.0f, -0.75f, 0.5f }, f13[3] = { 0.75f, 0.25f, -0.5f };
        static const uint8_t c2[4] = { 255, 0, 128, 255 }, c3[4] = { 0, 255, 64, 255 };
        static const uint8_t want9[8][4] = { { 191, 64, 159, 255 }, { 255, 128, 191, 255 }, { 128, 255, 160, 255 },
                                             { 64, 223, 128, 255 }, { 159, 128, 96, 255 }, { 96, 191, 128, 255 },
                                             { 128, 32, 191, 255 }, { 223, 159, 64, 255 } };
        static const char *const nm9[8] = { "9 inputs: a1 float3", "9 inputs: a2 color", "9 inputs: a3 color",
                                            "9 inputs: a4 float2", "9 inputs: a10 float3", "9 inputs: a11 float3",
                                            "9 inputs: a12 float3", "9 inputs: a13 float3" };
        static const uint16_t ib9[3] = { 0, 1, 2 };
        enum { S9 = 88 };                    /* 12 + 12 + 4 + 4 + 8 + 4 * 12 */
        uint8_t vb9[3 * S9];
        GLuint p9 = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_9), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
        GLuint vbo9 = 0, ibo9 = 0, vao9 = 0;
        GLint lsa = glGetUniformLocation(p9, "u_sa"), lsb = glGetUniformLocation(p9, "u_sb");
        int k, s;
        for (k = 0; k < 3; k++) {
            uint8_t *v = vb9 + k * S9;
            float pos[3] = { tri[k * 2], tri[k * 2 + 1], 0.5f };
            memcpy(v, pos, 12); memcpy(v + 12, f1, 12); memcpy(v + 24, c2, 4); memcpy(v + 28, c3, 4);
            memcpy(v + 32, f4, 8); memcpy(v + 40, f10, 12); memcpy(v + 52, f11, 12); memcpy(v + 64, f12, 12);
            memcpy(v + 76, f13, 12);
        }
        glUseProgram(p9);
        glGenBuffers(1, &vbo9); glGenBuffers(1, &ibo9);
        glBindBuffer(GL_ARRAY_BUFFER, vbo9);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof vb9, vb9, GL_STATIC_DRAW);
        glGenVertexArrays(1, &vao9);
        glBindVertexArray(vao9);
        glBindBuffer(GL_ARRAY_BUFFER, vbo9);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, S9, (const void *)0);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, S9, (const void *)12);
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, S9, (const void *)24);
        glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, S9, (const void *)28);
        glVertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, S9, (const void *)32);
        glVertexAttribPointer(10, 3, GL_FLOAT, GL_FALSE, S9, (const void *)40);
        glVertexAttribPointer(11, 3, GL_FLOAT, GL_FALSE, S9, (const void *)52);
        glVertexAttribPointer(12, 3, GL_FLOAT, GL_FALSE, S9, (const void *)64);
        glVertexAttribPointer(13, 3, GL_FLOAT, GL_FALSE, S9, (const void *)76);
        for (k = 0; k < 16; k++)
            if (k <= 4 || (k >= 10 && k <= 13)) glEnableVertexAttribArray((GLuint)k);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo9);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof ib9, ib9, GL_STREAM_DRAW);
        for (s = 0; s < 8; s++) {
            float sa[4] = { 0, 0, 0, 0 }, sb[4] = { 0, 0, 0, 0 };
            if (s < 4) sa[s] = 1.0f; else sb[s - 4] = 1.0f;
            glUniform4fv(lsa, 1, sa);
            glUniform4fv(lsb, 1, sb);
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawRangeElements(GL_TRIANGLES, 0, 2, 3, GL_UNSIGNED_SHORT, (const void *)0);
            memset(got, 0, 4);
            glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
            fails += !gpu_selftest_check(nm9[s], got, want9[s], 3);
        }
        glBindVertexArray(0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        glDeleteVertexArrays(1, &vao9);
        glDeleteBuffers(1, &vbo9); glDeleteBuffers(1, &ibo9);
        for (k = 2; k < 16; k++) glDisableVertexAttribArray((GLuint)k);
    }
    {   /* build 119: the skinned programs' own pattern -- c[192], a bone index from a D3DCOLOR input times
         * c[191], areg = int(clamp(floor(x + 0.001), -86, 103)), rows c[areg + 86..88] -- next to fixed
         * reads of c[187] and c[190] (the head's ambient terms). Bone 5: c[101..103]. */
        static const char *vs_sk =
            "attribute vec4 a0;\nattribute vec4 a1;\nuniform vec4 c[192];\nuniform vec4 u_sa;\nuniform vec4 u_sb;\n"
            "varying vec4 v_d0;\n"
            "void main() { vec4 V3 = a1.bgra; vec4 R10 = V3 * c[191];\n"
            "  int areg = int(clamp(floor(R10.x + 0.001), -86.0, 103.0));\n"
            "  v_d0 = c[areg + 86]*u_sa.x + c[areg + 87]*u_sa.y + c[areg + 88]*u_sa.z + c[187]*u_sa.w + c[190]*u_sb.x;\n"
            "  gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
        static float cv[192][4];
        static const uint8_t bone[3][4] = { { 0, 0, 5, 0 }, { 0, 0, 5, 0 }, { 0, 0, 5, 0 } };   /* .bgra.x = byte 2 */
        static const char *const nm[5] = { "skin c[areg+86]", "skin c[areg+87]", "skin c[areg+88]", "skin c[187]", "skin c[190]" };
        static const float val[5][4] = { { 0.5f, -0.5f, 0.25f, 0.0f }, { -0.25f, 0.75f, 0.0f, 0.5f }, { 0.0f, 0.25f, -0.75f, -0.5f },
                                         { 0.75f, 0.0f, -0.25f, 0.25f }, { -0.5f, 0.5f, 0.5f, -0.25f } };
        GLuint psk = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_sk), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
        GLint lc = glGetUniformLocation(psk, "c"), lsa = glGetUniformLocation(psk, "u_sa"), lsb = glGetUniformLocation(psk, "u_sb");
        int k, s;
        for (k = 0; k < 192; k++) { cv[k][0] = -1; cv[k][1] = -1; cv[k][2] = -1; cv[k][3] = -1; }
        cv[191][0] = 765.0f; cv[191][1] = cv[191][2] = cv[191][3] = 765.0f;   /* 5/255 * 765 = 15 = 5 * 3 */
        memcpy(cv[101], val[0], 16); memcpy(cv[102], val[1], 16); memcpy(cv[103], val[2], 16);
        memcpy(cv[187], val[3], 16); memcpy(cv[190], val[4], 16);
        glUseProgram(psk);
        glUniform4fv(lc, 192, &cv[0][0]);
        for (s = 0; s < 5; s++) {
            float sa[4] = { 0, 0, 0, 0 }, sb[4] = { 0, 0, 0, 0 };
            uint8_t want[4];
            if (s < 4) sa[s] = 1.0f; else sb[0] = 1.0f;
            glUniform4fv(lsa, 1, sa);
            glUniform4fv(lsb, 1, sb);
            for (k = 0; k < 4; k++) want[k] = (uint8_t)((val[s][k] * 0.5f + 0.5f) * 255.0f + 0.5f);
            gpu_selftest_px(psk, tri, bone, GL_UNSIGNED_BYTE, 4, GL_TRUE, 4, got, 0);
            fails += !gpu_selftest_check(nm[s], got, want, 3);
        }
    }
    {   /* build 139: the skinned programs as the title's really run -- the address register set four times
         * (one bone per weight slot, R10.x .y .z .w), three rows read after each, c[191] = 128 and index
         * bytes 6m (the player's meshes: bones 0..25, rows 86..163), every bone in every slot. Each row holds
         * its own number; a wrong row or a zero shows as a mismatch. Only the failures and a total print. */
        static const char *vs_s4 =
            "attribute vec4 a0;\nattribute vec4 a1;\nuniform vec4 c[192];\nuniform vec4 u_sa;\nuniform vec4 u_sb;\n"
            "varying vec4 v_d0;\n"
            "void main() { vec4 V3 = a1.bgra; vec4 R10 = V3 * c[191]; vec4 r0; vec4 r1; vec4 r2; vec4 r3;\n"
            "  int areg = int(clamp(floor(R10.x + 0.001), -86.0, 103.0));\n"
            "  r0 = c[areg + 86]*u_sb.x + c[areg + 87]*u_sb.y + c[areg + 88]*u_sb.z;\n"
            "  areg = int(clamp(floor(R10.y + 0.001), -86.0, 103.0));\n"
            "  r1 = c[areg + 86]*u_sb.x + c[areg + 87]*u_sb.y + c[areg + 88]*u_sb.z;\n"
            "  areg = int(clamp(floor(R10.z + 0.001), -86.0, 103.0));\n"
            "  r2 = c[areg + 86]*u_sb.x + c[areg + 87]*u_sb.y + c[areg + 88]*u_sb.z;\n"
            "  areg = int(clamp(floor(R10.w + 0.001), -86.0, 103.0));\n"
            "  r3 = c[areg + 86]*u_sb.x + c[areg + 87]*u_sb.y + c[areg + 88]*u_sb.z;\n"
            "  v_d0 = r0*u_sa.x + r1*u_sa.y + r2*u_sa.z + r3*u_sa.w;\n"
            "  gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
        static float cv[192][4];
        GLuint ps4 = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_s4), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
        GLint lc = glGetUniformLocation(ps4, "c"), lsa = glGetUniformLocation(ps4, "u_sa"), lsb = glGetUniformLocation(ps4, "u_sb");
        int k, m, slot, row, bad = 0, total = 0;
        for (k = 0; k < 192; k++) {          /* row k: (k, 191 - k, k * 5 mod 192, 96) / 191, as -1..1 */
            cv[k][0] = (float)k / 191.0f * 2.0f - 1.0f;
            cv[k][1] = (float)(191 - k) / 191.0f * 2.0f - 1.0f;
            cv[k][2] = (float)((k * 5) % 192) / 191.0f * 2.0f - 1.0f;
            cv[k][3] = 0.0f;
        }
        cv[191][0] = cv[191][1] = cv[191][2] = cv[191][3] = 128.0f;
        glUseProgram(ps4);
        glUniform4fv(lc, 192, &cv[0][0]);
        for (m = 0; m <= 25; m++)
            for (slot = 0; slot < 4; slot++)
                for (row = 0; row < 3; row++) {
                    /* the slot's own bone m, the other slots other bones (m+7, m+13, m+19 mod 26) */
                    uint8_t bone[3][4], want[4];
                    float sa[4] = { 0, 0, 0, 0 }, sb[4] = { 0, 0, 0, 0 };
                    int j, v3[4];
                    const int kk = 86 + 3 * m + row;
                    for (j = 0; j < 4; j++) v3[j] = 6 * ((m + ((j - slot + 4) % 4) * 7 + (j != slot ? 6 : 0)) % 26);
                    v3[slot] = 6 * m;
                    for (j = 0; j < 3; j++) { bone[j][2] = (uint8_t)v3[0]; bone[j][1] = (uint8_t)v3[1]; bone[j][0] = (uint8_t)v3[2]; bone[j][3] = (uint8_t)v3[3]; }
                    sa[slot] = 1.0f; sb[row] = 1.0f;
                    glUniform4fv(lsa, 1, sa);
                    glUniform4fv(lsb, 1, sb);
                    want[0] = (uint8_t)((cv[kk][0] * 0.5f + 0.5f) * 255.0f + 0.5f);
                    want[1] = (uint8_t)((cv[kk][1] * 0.5f + 0.5f) * 255.0f + 0.5f);
                    want[2] = (uint8_t)((cv[kk][2] * 0.5f + 0.5f) * 255.0f + 0.5f);
                    want[3] = 128;
                    gpu_selftest_px(ps4, tri, bone, GL_UNSIGNED_BYTE, 4, GL_TRUE, 4, got, 0);
                    total++;
                    if (abs((int)got[0] - (int)want[0]) > 2 || abs((int)got[1] - (int)want[1]) > 2 || abs((int)got[2] - (int)want[2]) > 2) {
                        if (bad++ < 24) {
                            char nm4[40];
                            snprintf(nm4, sizeof nm4, "skin4 b%d s%d r%d", m, slot, row);
                            gpu_selftest_check(nm4, got, want, 2);
                        }
                    }
                }
        fprintf(stderr, "[GPU] selftest skin4 (26 bones x 4 slots x 3 rows): %d of %d wrong\n", bad, total);
        fails += bad != 0;
    }
    {   /* texture formats, sampled at the centre */
        static const float uv[3][4] = { { 0.5f, 0.5f, 0, 0 }, { 0.5f, 0.5f, 0, 0 }, { 0.5f, 0.5f, 0, 0 } };
        uint8_t dxt1[4 * 8], dxt5[4 * 16], rgba[16 * 16 * 4];
        static const uint8_t red[4] = { 255, 0, 0, 255 }, green[4] = { 0, 255, 0, 255 },
                             blue_a[4] = { 0, 0, 255, 128 };
        GLuint t2;
        for (i = 0; i < 4; i++) {            /* DXT1 8x8: four solid red blocks */
            uint8_t *b = dxt1 + i * 8;
            b[0] = 0x00; b[1] = 0xF8; b[2] = 0x1F; b[3] = 0x00; b[4] = b[5] = b[6] = b[7] = 0;
        }
        for (i = 0; i < 4; i++) {            /* DXT5 8x8: alpha 255, green */
            uint8_t *b = dxt5 + i * 16;
            memset(b, 0, 16);
            b[0] = 255; b[1] = 0;
            b[8] = 0xE0; b[9] = 0x07; b[10] = 0x1F; b[11] = 0x00;
        }
        for (i = 0; i < 128; i++) {          /* 16x8 blocks of the DXT5 green block */
            uint8_t *b = s_st_dxt5big + i * 16;
            memset(b, 0, 16);
            b[0] = 255; b[1] = 0;
            b[8] = 0xE0; b[9] = 0x07; b[10] = 0x1F; b[11] = 0x00;
        }
        for (i = 0; i < 16 * 16; i++) { rgba[i * 4] = 0; rgba[i * 4 + 1] = 0; rgba[i * 4 + 2] = 255; rgba[i * 4 + 3] = 128; }
        glGenTextures(1, &t2);
        gpu_tb_active(0);
        glUseProgram(p_tex);
        glUniform1i(glGetUniformLocation(p_tex, "u_tex"), 0);
#define GPU_ST_TEX(label, upload, want) do { \
            gpu_tb_bind(GL_TEXTURE_2D, t2); upload; \
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); \
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST); \
            gpu_selftest_px(p_tex, tri, uv, GL_FLOAT, 4, GL_FALSE, 16, got, 0); \
            fails += !gpu_selftest_check(label, got, want, 8); } while (0)
        {
            int f0 = fails;
            GPU_ST_TEX("tex DXT1 8x8", glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 8, 8, 0, 32, dxt1), red);
            GPU_ST_TEX("tex DXT5 8x8", glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 8, 8, 0, 64, dxt5), green);
            GPU_ST_TEX("tex DXT1 8x4", glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 8, 4, 0, 16, dxt1), red);
            GPU_ST_TEX("tex DXT5 64x32", glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 64, 32, 0, 2048, s_st_dxt5big), green);
            if (fails != f0) {
                s_dxt_broken = 1;
                fprintf(stderr, "[GPU] DXT textures render wrong on this GPU path: decoding them on the CPU\n");
            }
        }
        GPU_ST_TEX("tex RGBA 16x16", glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba), blue_a);
        GPU_ST_TEX("tex RGBA 12x10", glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 12, 10, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba), blue_a);
#undef GPU_ST_TEX
        { glDeleteTextures(1, &t2); gpu_tb_forget(); }
    }
    {   /* build 115: cube maps (the player's suit reflects one: prog 00061, a 64x64 DXT1 cube) -- which face
         * and which quarter of it a direction samples, against GL's table (the desktop's answer), for an
         * RGBA cube and a DXT1 one. A face or a flip off here = the reflection shows the wrong part of the sky. */
        static const char *fs_cube =
            "uniform samplerCube u_cube;\nvarying vec4 v_d0;\n"
            "void main() { gl_FragColor = textureCube(u_cube, v_d0.xyz); }\n";
        GLuint p_cube = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_attr), gpu_compile(GL_FRAGMENT_SHADER, fs_cube));
        GLuint tc;
        int kind;
        for (kind = 0; kind < 2 && p_cube; kind++) {
            int f, qd, bad = 0;
            char rep[24 * 12 + 1];
            size_t rl = 0;
            rep[0] = 0;
            glGenTextures(1, &tc);
            gpu_tb_active(0);
            gpu_tb_bind(GL_TEXTURE_CUBE_MAP, tc);
            for (f = 0; f < 6; f++) {
                if (kind == 0) {             /* RGBA 8x8: quarter q = (y/4)*2 + x/4 -> (40f+20, 60q+30, 77) */
                    uint8_t px[8 * 8 * 4];
                    int x, y;
                    for (y = 0; y < 8; y++)
                        for (x = 0; x < 8; x++) {
                            uint8_t *p = px + (y * 8 + x) * 4;
                            p[0] = (uint8_t)(40 * f + 20); p[1] = (uint8_t)(60 * ((y / 4) * 2 + x / 4) + 30); p[2] = 77; p[3] = 255;
                        }
                    glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
                } else {                     /* DXT1 8x8: block q solid, r5 = 5f+2, g6 = 15q+5 */
                    uint8_t blk[4 * 8];
                    int b;
                    for (b = 0; b < 4; b++) {
                        const uint16_t c0 = (uint16_t)(((5 * f + 2) << 11) | ((15 * b + 5) << 5) | 9);
                        uint8_t *p = blk + b * 8;
                        p[0] = (uint8_t)c0; p[1] = (uint8_t)(c0 >> 8); p[2] = p[3] = 0; p[4] = p[5] = p[6] = p[7] = 0;
                    }
                    glCompressedTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 8, 8, 0, 32, blk);
                }
            }
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glUseProgram(p_cube);
            glUniform1i(glGetUniformLocation(p_cube, "u_cube"), 0);
            for (f = 0; f < 6; f++)
                for (qd = 0; qd < 4; qd++) {
                    /* GL's table inverted: sc, tc = -0.5 / +0.5 for the quarter's column / row, |major| = 1 */
                    const float sc = (qd & 1) ? 0.5f : -0.5f, tcv = (qd & 2) ? 0.5f : -0.5f;
                    float d[3][4];
                    int v, gf, gq;
                    float rx = 0, ry = 0, rz = 0;
                    switch (f) {
                    case 0: rx = 1;  rz = -sc; ry = -tcv; break;
                    case 1: rx = -1; rz = sc;  ry = -tcv; break;
                    case 2: ry = 1;  rx = sc;  rz = tcv;  break;
                    case 3: ry = -1; rx = sc;  rz = -tcv; break;
                    case 4: rz = 1;  rx = sc;  ry = -tcv; break;
                    default: rz = -1; rx = -sc; ry = -tcv; break;
                    }
                    for (v = 0; v < 3; v++) { d[v][0] = rx; d[v][1] = ry; d[v][2] = rz; d[v][3] = 1.0f; }
                    gpu_selftest_px(p_cube, tri, d, GL_FLOAT, 4, GL_FALSE, 16, got, 0);
                    if (kind == 0) {
                        gf = ((int)got[0] - 20 + 20) / 40; gq = ((int)got[1] - 30 + 30) / 60;
                    } else {
                        const int r5 = ((int)got[0] * 31 + 127) / 255, g6 = ((int)got[1] * 63 + 127) / 255;
                        gf = (r5 - 2 + 2) / 5; gq = (g6 - 5 + 7) / 15;
                    }
                    if (gf != f || gq != qd) {
                        bad++;
                        if (rl + 12 < sizeof rep) rl += (size_t)snprintf(rep + rl, sizeof rep - rl, " %d%d>%d%d", f, qd, gf, gq);
                    }
                }
            fprintf(stderr, "[GPU] selftest cube %s: %d of 24 directions sample a different face/quarter than GL's table%s%s\n",
                    kind ? "DXT1" : "RGBA", bad, bad ? " (face quarter > got):" : "", rep);
            fails += bad != 0;
            glDeleteTextures(1, &tc);
            gpu_tb_forget();
        }
    }
    fprintf(stderr, "[GPU] selftest: %d failed\n", fails);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    s_st_fbo = fbo;                 /* kept: the game's textures are checked in it */
    s_st_ptex = p_tex;
    (void)tex;
    glUseProgram(0);
    s_cur_prog = 0;
    s_cur_fbo = 0xFFFFFFFFu;
    gpu_state_forget();
    glViewport(0, 0, s_scr_w, s_scr_h);
}

static void gpu_init(void)
{
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    if (gpu_ready)
        return;
    gpu_state_forget();
#if defined(__vita__)
    extern void vita_gpu_init_display(int *w, int *h);
    vita_gpu_init_display(&s_scr_w, &s_scr_h);
#else
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "  [GPU] SDL video init failed: %s\n", SDL_GetError());
        g_gpu_on = 0;
        return;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    s_win = SDL_CreateWindow("DAH2 (GPU)", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                             s_scr_w, s_scr_h, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!s_win || !(s_glctx = SDL_GL_CreateContext(s_win))) {
        fprintf(stderr, "  [GPU] GL context failed: %s\n", SDL_GetError());
        g_gpu_on = 0;
        return;
    }
    SDL_GL_SetSwapInterval(0);
    fprintf(stderr, "  [GPU] GL %s / %s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER));
#endif
    glGenTextures(1, &s_white_tex);
    gpu_tb_bind(GL_TEXTURE_2D, s_white_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    s_present_prog = gpu_link(gpu_compile(GL_VERTEX_SHADER, k_present_vs),
                              gpu_compile(GL_FRAGMENT_SHADER, gpu_look_fs(k_present_fs)));
    s_present_gprog = gpu_link(gpu_compile(GL_VERTEX_SHADER, k_present_vs),
                               gpu_compile(GL_FRAGMENT_SHADER, gpu_look_fs(k_present_gfs)));     /* build 113: gamma */
    if (s_present_gprog) {
        s_present_gloc = glGetUniformLocation(s_present_gprog, "u_tex");
        glUseProgram(s_present_gprog);
        glUniform1i(glGetUniformLocation(s_present_gprog, "u_lut"), 1);
        glUseProgram(0);
    }
    s_ov_prog = gpu_link(gpu_compile(GL_VERTEX_SHADER, k_present_vs),
                         gpu_compile(GL_FRAGMENT_SHADER, k_overlay_fs));     /* build 105: the settings panel */
    if (s_ov_prog) { s_ov_loc = glGetUniformLocation(s_ov_prog, "u_tex"); gpu_overlay_init(); }
    (void)s_present_vbo_dummy;
    gpu_selftest();
    shc_start();                  /* build 130: after the first compiles (vitaGL has started the compiler) */
#if defined(GLQ_DESKTOP)
    glq_set_swap_hook(gpu_desktop_swap);
#endif
    gpu_ready = 1; glq_start();   /* build 29: from here GL calls go to the GL thread (nv2a_glq.h) */
}

/* ---- render targets ----------------------------------------------------- */

typedef struct {
    uint32_t va;            /* colour surface guest address */
    int w, h;               /* its size in the title's pixels */
    int lw;                 // fifastreet: the width its positions are in: half of w for the wide (anti-aliased) back buffer
    GLuint tex, fbo;
    uint32_t zva;           /* depth surface currently attached */
    GLuint depth;
    uint32_t last_frame;
    int tw, th;             /* the GL texture's size (render scale, below) */
    int cw, ch;             /* the part of it the last frame drew into (dynamic resolution) */
    uint32_t rs_gen;        /* the render scale it was made for */
    // fifastreet: draws into it this frame and the one before; the wide back buffer that stands for it (below)
    uint32_t last_read;     // fifastreet: the last frame it was sampled or shown (gpu_rt_forget)
    uint32_t n_draws, n_draws_before, alias_va, alias_frame, alias_split, clear_due, clear_color;   // (n_draws: the ones that are not copies of the back buffer)
} GpuRT;

/* ---- render scale and dynamic resolution (Nov 12) ------------------------
 * Screen-sized targets (the title's width >= 512: the back buffers and the
 * full-screen effect surfaces) can be stored larger or smaller than the
 * title made them; smaller ones (reflections, shadows, glows) keep their
 * size. Positions reach GL in the title's pixels (u_vp divides by the
 * title's size), so only the viewport, the scissor, the depth buffer's size
 * and the scale a target is sampled with change.
 *   RECOMP_GPU_RSCALE=native: the Vita's screen, 960x544 for 640x480 (the
 *     title renders anamorphic 16:9) -- sharper, 1.7 times the pixels;
 *     =<x> or <x>x<y>: other factors (0.25..2).
 *   RECOMP_GPU_RDYN=1 (Killzone: Mercenary's dynamic resolution, horizontal
 *     only): while the GPU is still busy with the frame before when the next
 *     one is handed over (vitaGL's scene fence, nv2a_glq.c), screen-sized
 *     targets draw into a narrower part of their texture -- down to
 *     RECOMP_GPU_RDYN_MIN (0.75) of the width, in steps of 32 pixels -- and
 *     back up when it keeps up; the present stretches that part over the
 *     screen. RECOMP_GPU_RDYN_AB=<s> switches it on and off every s seconds;
 *     RECOMP_GPU_RDYN_TEST=<s> (desktop) steps through fixed widths. */
static float s_rs_x = 1.0f, s_rs_y = 1.0f, s_rs_k = 1.0f, s_rs_kmin = 0.75f;
static int s_rs_ready, s_rs_dyn, s_rs_ab, s_rs_test;
static uint32_t s_rs_gen = 1;
static uint32_t s_rt_epoch = 1;          /* build 101: bumped whenever a target or depth buffer changes */
static uint64_t s_rs_t0;
static float s_rs_busy;                 /* EMA of "the GPU was behind at the hand-over" */
static uint32_t s_rs_steps_dn, s_rs_steps_up, s_rs_kframes;
static double s_rs_ksum;
static void rs_setup(void)
{
    const char *e, *d, *m;
    if (s_rs_ready) return;
    s_rs_ready = 1;
    e = getenv("RECOMP_GPU_RSCALE");
#if defined(__vita__)
    /* Build 89: the Vita's own 960x544 with dynamic width by default (87-3: 22.6-23.9 fps against
     * 22.8 at 640x480; the GPU fell behind in heavy scenes only with dynamic width off).
     * RECOMP_GPU_RSCALE=1 (and RECOMP_GPU_RDYN=0) for the old 640x480. */
    if (!e) {
        e = "native";
        // fifastreet: off, always 960 columns (it narrowed close-ups and replays down to 643)
        if (!getenv("RECOMP_GPU_RDYN")) setenv("RECOMP_GPU_RDYN", "0", 0);
        if (!getenv("RECOMP_GPU_RDYN_MIN")) setenv("RECOMP_GPU_RDYN_MIN", "0.67", 0);
    }
#endif
    if (e && !strcmp(e, "native")) { s_rs_x = 960.0f / 640.0f; s_rs_y = 544.0f / 480.0f; }
    else if (e) {
        float x = (float)atof(e), y = x;
        const char *xs = strchr(e, 'x');
        if (xs) y = (float)atof(xs + 1);
        if (x >= 0.25f && x <= 2.0f) s_rs_x = x;
        if (y >= 0.25f && y <= 2.0f) s_rs_y = y;
    }
    d = getenv("RECOMP_GPU_RDYN");
    s_rs_dyn = d && d[0] == '1';
    m = getenv("RECOMP_GPU_RDYN_MIN");
    if (m) { s_rs_kmin = (float)atof(m); if (s_rs_kmin < 0.4f) s_rs_kmin = 0.4f; if (s_rs_kmin > 1.0f) s_rs_kmin = 1.0f; }
    if ((e = getenv("RECOMP_GPU_RDYN_AB"))) s_rs_ab = atoi(e);
    if ((e = getenv("RECOMP_GPU_RDYN_TEST"))) s_rs_test = atoi(e);
    if (s_rs_ab > 0 || s_rs_test > 0) s_rs_dyn = 1;
    if (s_rs_x != 1.0f || s_rs_y != 1.0f || s_rs_dyn)
        fprintf(stderr, "[GPU] render scale %.3f x %.3f for screen-sized targets (640x480 -> %dx%d)%s\n",
                (double)s_rs_x, (double)s_rs_y, (int)(640 * s_rs_x + 0.5f), (int)(480 * s_rs_y + 0.5f),
                s_rs_dyn ? "; dynamic width on" : "");
}
static inline int rs_screen(int gw) { return gw >= 512; }
/* the frame just handed over: was the GPU still busy with the one before? */
extern int nv2a_gpu_behind(void) __attribute__((weak));
/* build 105: the settings screen's switch (dah2_settings.c) */
void nv2a_gpu_set_fg_user(int on) { glq_fg_user(on); }
int nv2a_gpu_fg_available(void) { return glq_fg_mode() > 0; }
/* build 104: frame generation's governor. On while the title presents every second refresh
 * (30 fps: each frame becomes two); off for RECOMP_FG_REST seconds (15) when the GPU stays
 * behind with the width already at its frame-generation minimum (RECOMP_FG_RMIN, 0.55) for
 * three seconds -- then 30 fps at the usual width, and another try. */
static float s_rs_kmin_fg = 0.55f;
/* build 106: and off when it costs the game frames -- the executor waiting at its swaps for the GL
 * thread (which makes both drawings) more than RECOMP_FG_WAITMS (3) ms a frame on average (105-1: 23 ms,
 * the game at 18 fps): the GL thread is the limit, not the GPU, and nothing narrower helps. Rests grow
 * 15 -> 30 -> 60 -> 120 s while it keeps failing; a minute on without trouble resets them. */
static void rs_fg_governor(uint64_t now, float *k)
{
    static int init, rest = 15, fails;
    static float waitms = 3.0f, wait_ema;
    static uint64_t at_min_since, off_until, last_wait, on_since;
    extern int xbox_host_present_interval(void);
    int want;
    if (glq_fg_mode() <= 0) return;
    if (!init) {
        const char *e = getenv("RECOMP_FG_RMIN");
        init = 1;
        if (e) { s_rs_kmin_fg = (float)atof(e); if (s_rs_kmin_fg < 0.4f) s_rs_kmin_fg = 0.4f; if (s_rs_kmin_fg > 1.0f) s_rs_kmin_fg = 1.0f; }
        if ((e = getenv("RECOMP_FG_REST"))) rest = atoi(e);
        if ((e = getenv("RECOMP_FG_WAITMS"))) waitms = (float)atof(e);
        last_wait = glq_swap_wait_total_us();
    }
    want = xbox_host_present_interval() == 2 && now >= off_until;
    {
        const uint64_t tw = glq_swap_wait_total_us();
        const float w = (float)(tw - last_wait) / 1000.0f;
        last_wait = tw;
        if (glq_fg_engaged()) {
            if (!on_since) on_since = now;
            wait_ema += (w - wait_ema) * 0.1f;
            if (now - on_since > 60000000u) fails = 0;
            if (rest > 0 && now - on_since > 1000000u && wait_ema > waitms) {
                const int r = rest << (fails < 3 ? fails : 3);
                fprintf(stderr, "[FG] the GL thread cannot make both drawings in time (the game waited %.1f ms a frame): "
                                "30 fps for %d s (t=%.1f s)\n", (double)wait_ema, r, now / 1e6);
                off_until = now + (uint64_t)r * 1000000u;
                fails++;
                want = 0;
            }
        } else {
            on_since = 0;
            wait_ema = 0.0f;
        }
    }
    if (want && glq_fg_engaged() && s_rs_dyn) {
        if (*k <= s_rs_kmin_fg + 0.001f && s_rs_busy > 0.6f) {
            if (!at_min_since) at_min_since = now;
            else if (now - at_min_since > 3000000u && rest > 0) {
                fprintf(stderr, "[FG] the GPU cannot draw two frames per frame at width %.2f: 30 fps for %d s (t=%.1f s)\n",
                        (double)*k, rest, now / 1e6);
                off_until = now + (uint64_t)rest * 1000000u;
                want = 0;
                s_rs_busy = 0.0f;
                at_min_since = 0;
            }
        } else
            at_min_since = 0;
    }
    {
        static int set = 1;                /* (what the governor last asked for; the player's setting is apart) */
        if (want != set) {
            if (want && off_until) fprintf(stderr, "[FG] frame generation on again (t=%.1f s)\n", now / 1e6);
            glq_fg_engage(want);
            set = want;
        }
    }
}
static void rs_tick(void)
{
    static const float steps[4] = { 1.0f, 0.75f, 0.875f, 0.625f };
    uint64_t now;
    float k = s_rs_k;
    rs_setup();
    if (!s_rs_dyn && !s_rs_ab) {
        // fifastreet: how often the chip is what a late frame waits for
        static uint64_t last;
        static uint32_t frames, late, chip;
        now = gpu_now_us();
        if (last && now - last > 16683u + 3000u) { late++; chip += nv2a_gpu_behind && nv2a_gpu_behind() ? 1u : 0u; }
        last = now;
        if (++frames == 300u) {
            fprintf(stderr, "[GPU] 300 frames at full width: %u late, %u of them with the chip behind\n", late, chip);
            frames = late = chip = 0;
        }
        rs_fg_governor(now, &k);
        return;
    }
    now = gpu_now_us();
    if (!s_rs_t0) s_rs_t0 = now;
    if (s_rs_test > 0) {
        k = steps[((now - s_rs_t0) / 1000000u / (uint64_t)s_rs_test) % 4u];
    } else {
        if (s_rs_ab > 0) {
            const int on = (((now - s_rs_t0) / 1000000u / (uint64_t)s_rs_ab) & 1u) == 0;
            if (on != s_rs_dyn) {
                s_rs_dyn = on;
                fprintf(stderr, "[GPU] dynamic resolution %s from now (t=%.1f s)\n", on ? "on" : "off", now / 1e6);
            }
        }
        if (!s_rs_dyn) k = 1.0f;
        else {
            /* narrower only while frames miss the title's rate (its present
             * interval of 60 Hz refreshes) with the GPU behind: a steady
             * 30 fps keeps its full width even when the GPU is near its limit */
            static uint64_t last;
            extern int xbox_host_present_interval(void);
            const int iv = xbox_host_present_interval();
            const uint64_t dt = last ? now - last : 0, target = (uint64_t)(iv > 0 ? iv : 1) * 16683u;
            const int behind = nv2a_gpu_behind ? nv2a_gpu_behind() : 0;
            const int late = dt > target + 3000u;
            last = now;
            /* (build 106: the same rule with frame generation on -- 104's "behind at the swap"
             * alone narrowed the picture to 0.60 while the GL thread, not the GPU, was the limit) */
            s_rs_busy += ((behind && late ? 1.0f : 0.0f) - s_rs_busy) * 0.1f;
            if (s_rs_busy > 0.35f) { k -= 0.01f; s_rs_steps_dn++; }
            else if (s_rs_busy < 0.05f) { k += 0.004f; s_rs_steps_up++; }
        }
    }
    rs_fg_governor(now, &k);
    if (k < (glq_fg_engaged() ? s_rs_kmin_fg : s_rs_kmin)) k = glq_fg_engaged() ? s_rs_kmin_fg : s_rs_kmin;
    if (k > 1.0f) k = 1.0f;
    s_rs_k = k;
    s_rs_ksum += k; s_rs_kframes++;
    if (s_rs_kframes >= 600u) {
        fprintf(stderr, "[GPU] dynamic resolution: mean width %.2f of %d (now %.2f), frames late with the GPU behind %.0f%% (EMA), %u steps down, %u up%s\n",
                s_rs_ksum / s_rs_kframes, (int)(640 * s_rs_x + 0.5f), (double)s_rs_k, (double)(s_rs_busy * 100.0f),
                s_rs_steps_dn, s_rs_steps_up, glq_fg_engaged() ? " (frame generation on: GPU behind at the swap)" : "");
        s_rs_ksum = 0; s_rs_kframes = 0; s_rs_steps_dn = s_rs_steps_up = 0;
    }
}
/* the viewport and scissor for a target: the title's clip rectangle in its
 * pixels, onto the part of the texture this frame draws into */
static void rs_view(GpuRT *rt)
{
    int cw = rt->tw, ch = rt->th;
    if (rs_screen(rt->w) && s_rs_k < 1.0f) {
        cw = ((int)(rt->tw * s_rs_k) + 16) & ~31;
        if (cw > rt->tw) cw = rt->tw;
        if (cw < 64) cw = 64;
    }
    rt->cw = cw; rt->ch = ch;
    gpu_viewport(0, 0, cw, ch);
    if (s_gpu.clip_x == 0 && s_gpu.clip_y == 0 && (int)s_gpu.clip_w >= rt->lw && (int)s_gpu.clip_h >= rt->h)
        gpu_scissor(0, 0, 0, 0, 0);
    else if (cw == rt->lw && ch == rt->h)
        gpu_scissor(1, (int)s_gpu.clip_x, (int)s_gpu.clip_y, (int)s_gpu.clip_w, (int)s_gpu.clip_h);
    else {
        /* build 102: the pixels whose centres fall inside the scaled clip
         * rectangle -- the ones a quad over that rectangle covers. Rounding
         * outwards (floor/ceil, before 102) let a clear reach one row or
         * column more than the title's mask quads, which then showed: the
         * radar's thin dark square at 960x544. */
        static uint32_t last[8];                 // fifastreet: the same rectangle comes back for most draws
        static int x0, y0, x1, y1;
        const uint32_t now[8] = { s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h, (uint32_t)cw, (uint32_t)ch, (uint32_t)rt->lw, (uint32_t)rt->h };
        if (memcmp(last, now, sizeof now)) {
            const float fx = (float)cw / (float)rt->lw, fy = (float)ch / (float)rt->h;
            x0 = (int)ceilf((float)s_gpu.clip_x * fx - 0.5f); y0 = (int)ceilf((float)s_gpu.clip_y * fy - 0.5f);
            x1 = (int)ceilf((float)(s_gpu.clip_x + s_gpu.clip_w) * fx - 0.5f);
            y1 = (int)ceilf((float)(s_gpu.clip_y + s_gpu.clip_h) * fy - 0.5f);
            memcpy(last, now, sizeof now);
        }
        gpu_scissor(1, x0, y0, x1 - x0, y1 - y0);
    }
}
/* texture coordinates in the title's pixels -> this target's GL texture */
static inline float rs_fx(const GpuRT *rt) { return (float)rt->cw / ((float)rt->lw * (float)rt->tw); }
static inline float rs_fy(const GpuRT *rt) { return (float)rt->ch / ((float)rt->h * (float)rt->th); }
static GpuRT s_rts[GPU_MAX_RT];
static int s_nrts;
/* build 116: a render target's size by its framebuffer, for the GL thread's GPU scene profile
 * (nv2a_glq.c, RECOMP_GPU_SCENEPROF): read without a lock, rarely, for a report */
int nv2a_gpu_fbo_info(unsigned fbo, int *w, int *h, unsigned *va)
{
    int i;
    for (i = 0; i < s_nrts && i < GPU_MAX_RT; i++)
        if (s_rts[i].fbo == fbo) { *w = s_rts[i].tw; *h = s_rts[i].th; *va = s_rts[i].va; return 1; }
    return 0;
}

typedef struct { uint32_t va; int w, h; GLuint rb; } GpuDepth;
static GpuDepth s_depths[16];
static int s_ndepths;

static GLuint gpu_depth_for(uint32_t zva, int w, int h)
{
    int i;
    for (i = 0; i < s_ndepths; i++)
        if (s_depths[i].va == zva && s_depths[i].w >= w && s_depths[i].h >= h)
            return s_depths[i].rb;
    for (i = 0; i < s_ndepths; i++)
        if (s_depths[i].va == zva)
            break;
    if (i == s_ndepths) {
        if (s_ndepths == 16) { i = (int)(zva >> 12) & 15; glDeleteRenderbuffers(1, &s_depths[i].rb); s_rt_epoch++; } else s_ndepths++;
    } else {
        glDeleteRenderbuffers(1, &s_depths[i].rb);
        s_rt_epoch++;
    }
    s_depths[i].va = zva;
    s_depths[i].w = w;
    s_depths[i].h = h;
    glGenRenderbuffers(1, &s_depths[i].rb);
    glBindRenderbuffer(GL_RENDERBUFFER, s_depths[i].rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    return s_depths[i].rb;
}

/* build 96: addresses that have ever been a render target, by a small hash: most lookups (every
 * texture stage of every draw) are for ordinary textures and now stop here instead of scanning all
 * the targets. A mark is never cleared: a stale one only costs the scan. */
static uint8_t s_rt_mark[1024];
#define GPU_RT_MARK(va) s_rt_mark[(((va) >> 12) ^ ((va) >> 22)) & 1023u]
static GpuRT *gpu_rt_find(uint32_t va)
{
    int i;
    static int on = -1;
    if (on < 0) { const char *e = getenv("RECOMP_GPU_RT_MARK"); on = !e || e[0] != '0'; }
#if !defined(__vita__)
    if (on && !GPU_RT_MARK(va)) {  /* (desktop: check the shortcut) */
        static int bad;
        for (i = 0; i < s_nrts; i++)
            if (s_rts[i].va == va && bad++ < 20)
                fprintf(stderr, "[RTMARK] %08X is target %d but not marked\n", va, i);
        return NULL;
    }
#else
    if (on && !GPU_RT_MARK(va))
        return NULL;
#endif
    for (i = 0; i < s_nrts; i++)
        if (s_rts[i].va == va)
            return &s_rts[i];
    return NULL;
}
// fifastreet: the back buffer standing for this target, if the copy into it was skipped this frame or the last
static GpuRT *gpu_rt_alias(GpuRT *rt)
{
    if (rt && rt->alias_va && s_gpu_frame - rt->alias_frame <= 2u) {
        GpuRT *from = gpu_rt_find(rt->alias_va);
        if (from && from->tex) return from;
    }
    return rt;
}

#if defined(__vita__)
// fifastreet: the glow's three small targets came to be in the middle of play, the first time the glow showed, and each GL name asked
// for waits for the GL thread to finish all it has: 45 ms once a match. Made when the venue's first small one is (it is still loading),
// drawn once so the chip's side of them exists too, and handed out by size. FIFS_RT_SPARE=0: as before
static struct { int w, h; GLuint tex, fbo; } s_spare[4] = { { 320, 240, 0, 0 }, { 320, 240, 0, 0 }, { 160, 120, 0, 0 }, { 96, 60, 0, 0 } };
static void gpu_rt_spares(void)
{
    static int on = -1;
    int i, n = 0;
    if (on < 0) { const char *e = getenv("FIFS_RT_SPARE"); on = !(e && e[0] == '0'); }
    if (!on) return;
    for (i = 0; i < 4; i++) {
        if (s_spare[i].tex) continue;
        glGenTextures(1, &s_spare[i].tex);
        gpu_tb_bind(GL_TEXTURE_2D, s_spare[i].tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, s_spare[i].w, s_spare[i].h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &s_spare[i].fbo);
        glq_fg_fbo_class(s_spare[i].fbo, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, s_spare[i].fbo);
        s_cur_fbo = s_spare[i].fbo;
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_spare[i].tex, 0);
        gpu_scissor(0, 0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        n++;
    }
    if (n) fprintf(stderr, "[GPU] f%u %d small targets made ahead\n", s_gpu_frame, n);
}
static int gpu_rt_spare(GpuRT *rt)
{
    int i;
    for (i = 0; i < 4; i++)
        if (s_spare[i].tex && s_spare[i].w == rt->tw && s_spare[i].h == rt->th) {
            rt->tex = s_spare[i].tex; rt->fbo = s_spare[i].fbo;
            s_spare[i].tex = s_spare[i].fbo = 0;
            return 1;
        }
    return 0;
}
#endif

static GpuRT *gpu_rt_for(uint32_t va, int w, int h)
{
    GpuRT *rt = gpu_rt_find(va);
    rs_setup();
    s_rt_epoch++;                  /* (only reached on a miss of gpu_bind_surface's draw-before cache) */
    if (rt && rt->tex && rt->rs_gen != s_rs_gen) {          /* made for another render scale */
        glDeleteFramebuffers(1, &rt->fbo);
        { glDeleteTextures(1, &rt->tex); gpu_tb_forget(); }
        rt->fbo = rt->tex = 0;
    }
    if (rt && rt->tex && (rt->w < w || rt->h < h)) {
        glDeleteFramebuffers(1, &rt->fbo);
        { glDeleteTextures(1, &rt->tex); gpu_tb_forget(); }
        rt->fbo = rt->tex = 0;
    }
    if (!rt) {
        int i, oldest = 0;
        for (i = 0; i < s_nrts && s_rts[i].va != 0xFFFFFFFFu; i++) { }
        if (i < s_nrts)
            rt = &s_rts[i];                     // fifastreet: one that gpu_rt_forget let go
        else if (s_nrts < GPU_MAX_RT)
            rt = &s_rts[s_nrts++];
        else {
            for (i = 1; i < s_nrts; i++)
                if (s_rts[i].last_frame < s_rts[oldest].last_frame) oldest = i;
            rt = &s_rts[oldest];
            glDeleteFramebuffers(1, &rt->fbo);
            { glDeleteTextures(1, &rt->tex); gpu_tb_forget(); }
        }
        memset(rt, 0, sizeof *rt);
        rt->va = va;
        GPU_RT_MARK(va) = 1;
    }
    if (!rt->tex) {
        rt->w = w > rt->w ? w : rt->w;
        rt->h = h > rt->h ? h : rt->h;
        rt->lw = rt->w;
        rt->tw = rs_screen(rt->w) ? (int)((float)rt->w * s_rs_x + 0.5f) : rt->w;
#if defined(__vita__)
        {   // fifastreet: the title's back buffer is twice as wide as the picture (the Xbox's supersampling). Stored at the
            // screen's width, not twice it: half the pixels to fill, to store and to filter down. FIFS_SSAA=1: as the title asks
            static int ssaa = -1;
            if (ssaa < 0) { const char *e = getenv("FIFS_SSAA"); ssaa = e && e[0] == '1'; }
            if (!ssaa && rt->w >= 1024 && s_rs_x > 1.0f) rt->tw = (int)(640.0f * s_rs_x + 0.5f);
        }
#endif
        rt->th = rs_screen(rt->w) ? (int)((float)rt->h * s_rs_y + 0.5f) : rt->h;
        if (rt->tw > 2048) rt->tw = 2048;
        if (rt->th > 2048) rt->th = 2048;
        rt->cw = rt->tw; rt->ch = rt->th;
        rt->rs_gen = s_rs_gen;
#if defined(__vita__)
        // (while a match runs a spare is taken; a small one with no spare is the venue's first: the rest are made now)
        if (rt->tw <= 320 && gpu_rt_spare(rt)) {
            rt->zva = 0;
            rt->depth = 0;
            fprintf(stderr, "  [GPU] render target %08X %dx%d, made ahead\n", va, rt->w, rt->h);
            return rt;
        }
        if (rt->tw <= 320) gpu_rt_spares();
#endif
        glGenTextures(1, &rt->tex);
        gpu_tb_bind(GL_TEXTURE_2D, rt->tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, rt->tw, rt->th, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &rt->fbo);
        glq_fg_fbo_class(rt->fbo, rs_screen(rt->w));   /* build 104: small targets are not drawn again */
        glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
        s_cur_fbo = rt->fbo;
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt->tex, 0);
        rt->zva = 0;
        rt->depth = 0;
        if (rt->tw != rt->w || rt->th != rt->h)
            fprintf(stderr, "  [GPU] render target %08X %dx%d (stored %dx%d)\n", va, rt->w, rt->h, rt->tw, rt->th);
        else
            fprintf(stderr, "  [GPU] render target %08X %dx%d\n", va, rt->w, rt->h);
    }
    return rt;
}


/* Stencil written as colour. For its shadow volumes the title points the
 * colour surface at its own Z24S8 depth buffer, enables only the blue byte
 * -- the stencil byte -- and blends +1 / -1 into it (two-sided colour, signed
 * add), then tests that stencil under a full-screen darkening quad. A GL
 * colour target cannot alias a depth buffer, so such a draw goes to the
 * surface that owns the depth buffer with colour writes off, and its blend
 * becomes stencil increments and decrements (gpu_sv_ops). Without this the
 * volumes landed in a texture nobody read and the darkening covered the
 * whole screen: the dark sky and dim lighting of build 15. */
static int s_sv_alias;                 /* this draw: colour surface == depth buffer */
static GpuRT *s_zrt;                   /* the surface the depth buffer was last bound to */

// fifastreet: a full clear of the back buffer that waits for the first thing drawn into it (gpu_clear, below)
static struct { GpuRT *rt; uint32_t va, param, color, zs, zf; } s_cl_due;
static GpuRT *s_rt_bound;              // (the target the last bind left)
static void gpu_clear_due(GpuRT *rt);

// A new match: the title makes its targets again at other addresses, and the ones of the match before (5 to 6 MB the 640x480
// one, with its depth) were never let go. A texture put where one of them was would be drawn with its old picture, too. Not
// the back buffer, nor what has been drawn, read or shown in the last two seconds. FIFS_RT_KEEP=1: as before
static void gpu_rt_forget(void)
{
	int i, k, n = 0;
	{ const char *e = getenv("FIFS_RT_KEEP"); if (e && e[0] == '1') return; }
	for (i = 0; i < s_nrts; i++) {
		GpuRT *rt = &s_rts[i];
		if (!rt->tex || rt->w >= 1024 || rt == s_cl_due.rt || s_gpu_frame - rt->last_frame <= 120 || s_gpu_frame - rt->last_read <= 120) continue;
		glDeleteFramebuffers(1, &rt->fbo);
		glDeleteTextures(1, &rt->tex);
		gpu_tb_forget();
		if (s_zrt == rt) s_zrt = NULL;
		if (s_rt_bound == rt) s_rt_bound = NULL;
		memset(rt, 0, sizeof(*rt));
		rt->va = 0xFFFFFFFFu;
		n++;
	}
#if defined(__vita__)
	gpu_rt_spares();                        // (a venue is loading: the ones the last match took)
#endif
	if (!n) return;
	for (i = 0; i < s_ndepths; ) {          // and the depth buffers no target has
		for (k = 0; k < s_nrts && !(s_rts[k].tex && s_rts[k].depth == s_depths[i].rb); k++) { }
		if (k < s_nrts) { i++; continue; }
		glDeleteRenderbuffers(1, &s_depths[i].rb);
		s_depths[i] = s_depths[--s_ndepths];
	}
	s_rt_epoch++;
	fprintf(stderr, "[GPU] a new venue: %d render targets let go\n", n);
}

static GpuRT *s_rt_force;               // fifastreet: the draw goes here, whatever the title has bound (gpu_blur_before)
/* Bind the surface the title is drawing into, with its depth buffer. */
static GpuRT *gpu_bind_surface_now(int want_depth)
{
    uint32_t bpp, va;
    int w, h;
    GpuRT *rt;
    if (s_rt_force) {
        s_sv_alias = 0;
        if (s_cur_fbo != s_rt_force->fbo) {
            glBindFramebuffer(GL_FRAMEBUFFER, s_rt_force->fbo);
            s_cur_fbo = s_rt_force->fbo;
            s_fbo_switches++;
        }
        rs_view(s_rt_force);
        return s_rt_force;
    }
    /* build 101: the same surface state as the draw before (the target changes a few times a
     * frame): its target, without the address lookups. Any target or depth buffer made, resized or
     * dropped since (s_rt_epoch), or a new render scale, and it is looked up again. */
    {   // fifastreet: FIFS_NO256=1 (a test) draws nothing into the small targets, so the frame is one scene
        static int no = -1;
        if (no < 0) no = getenv("FIFS_NO256") != NULL;
        if (no && s_gpu.pitch && s_gpu.pitch / surface_bpp() < 512) return NULL;
    }
    static struct { uint32_t k[11]; GpuRT *rt; } lc;
    const uint32_t key[11] = { s_gpu.color_offset, s_gpu.zeta_offset, s_gpu.pitch, s_gpu.format,
                               s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h,
                               (uint32_t)want_depth, s_rt_epoch, s_rs_gen };
    if (lc.rt && gpu_weq(lc.k, key, sizeof key)) {
        rt = lc.rt;
        s_sv_alias = 0;
        rt->last_frame = s_gpu_frame;
        if (s_cur_fbo != rt->fbo) {
            glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
            s_cur_fbo = rt->fbo;
            s_fbo_switches++;
        }
        if (want_depth && s_gpu.zeta_offset)
            s_zrt = rt;
#if !defined(__vita__)
        {   /* desktop: the target the lookup would give */
            static uint32_t n, bad;
            const uint32_t cva = dma_resolve(s_gpu.color_offset);
            if ((rt->va != cva || (want_depth && s_gpu.zeta_offset && rt->zva != dma_resolve(s_gpu.zeta_offset))) && bad++ < 20)
                fprintf(stderr, "[SURFCACHE] kept target %08X (depth %08X) for %08X\n", rt->va, rt->zva, cva);
            if ((++n & 0xFFFFFu) == 0)
                fprintf(stderr, "[SURFCACHE] %u kept, %u wrong\n", n, bad);
        }
#endif
        rs_view(rt);
        return rt;
    }
    lc.rt = NULL;
    bpp = surface_bpp();
    s_sv_alias = 0;
    if (!s_gpu.color_offset || !s_gpu.pitch || (bpp != 2 && bpp != 4))
        return NULL;
    va = dma_resolve(s_gpu.color_offset);
    if (s_gpu.zeta_offset && va == dma_resolve(s_gpu.zeta_offset)) {
        rt = s_zrt;
        if (!rt || rt->zva != va || !rt->fbo || ((s_gpu.format >> 4) & 0xF) != 2)
            return NULL;                   /* no stencil to write into */
        s_sv_alias = 1;
        rt->last_frame = s_gpu_frame;
        if (s_cur_fbo != rt->fbo) {
            glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
            s_cur_fbo = rt->fbo;
            s_fbo_switches++;
        }
        rs_view(rt);
        return rt;
    }
    w = (int)(s_gpu.pitch / bpp);
    h = (int)(s_gpu.clip_y + s_gpu.clip_h);
    if (w > 2048) w = 2048;
    if (h < 1) h = 1;
    if (h > 2048) h = 2048;
    rt = gpu_rt_for(va, w, h);
    {   // fifastreet: the surface's anti-aliasing mode (bits 12-15 of its format) makes the surface twice as wide as the
        // picture: the title's clip and positions stay in the picture's pixels and the chip doubled them. Without this the
        // scene went into the left half of the target (480 of the Vita's 960 columns) and the flip stretched it.
        // FIFS_HALFW=0: as before; =1: for every surface of 1024 or more across
        static int half = -1;
        const uint32_t aa = (s_gpu.format >> 12) & 0xF;
        if (half < 0) { const char *e = getenv("FIFS_HALFW"); half = e ? atoi(e) : 2; }
        rt->lw = (half == 1 ? rt->w >= 1024 : half && (aa == 1 || aa == 2)) ? rt->w / 2 : rt->w;
        if (rt->w >= 1024) {
            static uint32_t said;
            if (said != (aa << 16 | (uint32_t)rt->lw)) {
                said = aa << 16 | (uint32_t)rt->lw;
                fprintf(stderr, "  [GPU] surface %08X: %dx%d, anti-aliasing mode %u, clip %u+%u: positions in %d columns\n", va, rt->w, rt->h, aa,
                        s_gpu.clip_x, s_gpu.clip_w, rt->lw);
            }
        }
    }
    rt->last_frame = s_gpu_frame;
    if (s_cur_fbo != rt->fbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
        s_cur_fbo = rt->fbo;
        s_fbo_switches++;
    }
    if (want_depth && s_gpu.zeta_offset) {
        uint32_t zva = dma_resolve(s_gpu.zeta_offset);
        GLuint rb = gpu_depth_for(zva, rt->tw, rt->th);
        if (rt->zva != zva || rt->depth != rb) {
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
            rt->zva = zva;
            rt->depth = rb;
        }
        s_zrt = rt;
    }
    /* (a clip rectangle covering the whole surface needs no scissor at all) */
    rs_view(rt);
    {   /* (the key as it stands now: gpu_rt_for / gpu_depth_for may have moved the epoch) */
        const uint32_t k2[11] = { s_gpu.color_offset, s_gpu.zeta_offset, s_gpu.pitch, s_gpu.format,
                                  s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h,
                                  (uint32_t)want_depth, s_rt_epoch, s_rs_gen };
        memcpy(lc.k, k2, sizeof k2);
        lc.rt = rt;
    }
    return rt;
}
static GpuRT *gpu_bind_surface(int want_depth)
{
    GpuRT *rt = gpu_bind_surface_now(want_depth);
    s_rt_bound = rt;
    if (s_cl_due.rt && rt == s_cl_due.rt) gpu_clear_due(rt);
    return rt;
}

/* ---- textures ------------------------------------------------------------ */

typedef struct {
    uint32_t va, fmt, w, h, pitch, palette, cube, filter;
    uint32_t hash, checked_frame, last_frame;
    GLuint tex;
    uint32_t params;           /* filter/wrap last set on it (0 = none yet) */
    uint32_t mips;             /* mip levels it has on the GPU */
    uint8_t amin;              /* lowest alpha in it (0 = not known) */
    uint8_t stable;            /* checks in a row that found it unchanged */
    uint8_t quick_ok;          // fifastreet: quick holds the hash of a quarter of the samples
    uint32_t quick;
    uint8_t hd_new;            // fifastreet: just uploaded
    uint64_t t2;               // fifastreet: the line of text at twice its size it waits for
    uint8_t hd, hd_wait;       // fifastreet: its picture is the HD pack's; the pack is to be asked once it settles
    uint16_t hd_kb;
    uint32_t hd_req;           /* the request its picture will answer (0 = none) */
    const void *hd_ent;        // fifastreet: the pack's picture it has
} GpuTex;
static GpuTex s_texs[GPU_MAX_TEX]; static int chk_tex_due(GpuTex *e, const Texture *t);
static int s_ntexs;
static uint32_t *s_decode;

static size_t s_decode_cap;

/* fifastreet: menus, loading screens and every match leave their textures behind, and with the GPU
 * memory used up a match's render targets could not be made (a black scene under the scoreboard).
 * Below 20 MB free, the textures not drawn for two seconds go, the oldest first. */
static int s_ntexs_free;                /* entries of s_texs without a texture */
static uint32_t s_warm_left;            // room the stadium's pictures will need (gpu_hd_warm_step)
static uint32_t s_tex_new;              // textures uploaded or taken from the pack, ever
static void gpu_tex_trim(void)
{
#if defined(__vita__)
    static uint32_t next;
    static uint32_t total, last, seen;
    int n, i;
    if ((int32_t)(s_gpu_frame - next) < 0) return;
    next = s_gpu_frame + 8;             /* (vitaGL frees them a few frames later) */
    // Asking for the free memory walks the whole heap, and it is longer after each match: from the eighth on, one frame in eight
    // was late for it. Nothing new, nothing to ask (but for every ten seconds)
    if (s_tex_new == seen && !s_warm_left && s_gpu_frame - last < 600) return;
    last = s_gpu_frame;
    seen = s_tex_new;
    if (vglMemFree(VGL_MEM_RAM) + vglMemFree(VGL_MEM_VRAM) > (20u << 20) + s_warm_left) return;
    for (n = 0; n < 48; n++) {
        int oldest = -1;
        for (i = 0; i < s_ntexs; i++)
            if (s_texs[i].tex && s_gpu_frame - s_texs[i].last_frame > 120
                && (oldest < 0 || s_texs[i].last_frame < s_texs[oldest].last_frame)) oldest = i;
        if (oldest < 0) break;
        glDeleteTextures(1, &s_texs[oldest].tex);
        gpu_tb_forget();
        memset(&s_texs[oldest], 0, sizeof s_texs[oldest]);
        s_texs[oldest].va = 0xFFFFFFFFu;
        s_ntexs_free++;
    }
    if (n == 48) seen--;                // there may be more
    else last -= 480;                   // the rest are too recent: in two seconds
    if (n) {
        total += (uint32_t)n;
        fprintf(stderr, "[GPU] low memory: %d idle textures freed (%u so far)\n", n, total);
    }
#endif
}

static uint32_t gpu_tex_bytes(const Texture *t)
{
    uint32_t block = d3d8_format_dxt_block_bytes(t->color);
    uint32_t w = t->width ? t->width : 1, h = t->height ? t->height : 1;
    if (!tex_size_from_format(t->color))
        return t->pitch * h;
    if (block)
        return ((w + 3) / 4) * ((h + 3) / 4) * block;
    return w * h * tex_texel_bytes(t->color);
}

/* Sparse content hash: enough to notice a texture that was rewritten, cheap
 * enough to do once per texture per frame. */
int g_fifs_text_hash = 1;               // FIFS_AB
static uint32_t s_p8_checks, s_p8_words;
static uint32_t gpu_tex_hash_of(const Texture *t, uint32_t skip)
{
    uint32_t bytes = gpu_tex_bytes(t), h = 2166136261u, i, step, n;
    const uint8_t *p = XBOX_HOSTPTR(t->offset);
    if (t->cube)
        bytes = tex_face_stride(t) * 6;
    n = bytes / 4;
    if (!n) return h;
    /* 128 words spread over the texture: enough to see a video frame or a
     * reloaded level texture change; every texture in use is checked once a
     * frame, so on the Vita this was ~150k scattered reads a frame at 512. */
    step = n > 128 ? n / 128 : 1;
    if (t->color == 0x24 && n > 4096) step = n / 4096;      // fifastreet: (a video: two pictures taking turns, a missed change shows the one before the last)
    // fifastreet: a line of text is one of these, and a new one is written over the old. With a power of two for a step, a swizzled
    // texture was always looked at in the same corner of each block, usually empty: the old words stayed on the screen
    if (t->color == 0x0B && g_fifs_text_hash) {
        step = n > 2048 ? (n / 2048) | 1u : 1;
        skip = 1;
        s_p8_checks++;
        s_p8_words += n / step;
    }
    step *= skip;
    /* each sample is usually a cache miss of its own: ask for all of them
     * first, so the misses overlap instead of following one another */
    if (step >= 8)
        for (i = 0; i < n; i += step)
            __builtin_prefetch((const void *)((const uint32_t *)p + i));
    for (i = 0; i < n; i += step)
        h = (h ^ ((const uint32_t *)p)[i]) * 16777619u;
    h = (h ^ ((const uint32_t *)p)[n - 1]) * 16777619u;
    if (t->color == 0x0B && t->palette) {
        const uint32_t *pal = (const uint32_t *)XBOX_HOSTPTR(t->palette);
        for (i = 0; i < 256; i += 7)
            h = (h ^ pal[i]) * 16777619u;
    }
    return h;
}
static uint32_t gpu_tex_hash(const Texture *t)
{
    return gpu_tex_hash_of(t, 1);
}

/* Texture replacement (RECOMP_TEX_REPLACE=file).
 *
 * Built by a script from the user's own disc: dah2_ps2glyphs.py turns the PS2
 * version's button pictures into replacements for the Xbox ones. Each entry is
 * keyed by an FNV-1a checksum of the Xbox texture's bytes, so a picture is
 * swapped wherever the title loads it -- every level carries its own copy --
 * and nothing else is ever touched. Rectangles listed as "keep" stay as the
 * Xbox drew them (icons the PS2 sheet has no twin for). */
typedef struct {
    uint32_t key;
    uint16_t w, h, nkeep;
    const uint16_t *keep;               /* nkeep * (x0, y0, x1, y1) */
    const uint8_t *rgba;                /* w * h * 4, RGBA */
} GpuRepl;
static GpuRepl *s_repl;
static int s_nrepl = -1;

static void gpu_repl_load(void)
{
    const char *path = getenv("RECOMP_TEX_REPLACE");
    uint8_t *buf;
    long n;
    uint32_t i, cnt, off;
    FILE *f;

    s_nrepl = 0;
    if (!path || !(f = fopen(path, "rb")))
        return;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (uint8_t *)malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n || n < 8 || memcmp(buf, "DGL1", 4)) {
        fclose(f);
        free(buf);
        return;
    }
    fclose(f);
    memcpy(&cnt, buf + 4, 4);
    s_repl = (GpuRepl *)calloc(cnt ? cnt : 1, sizeof *s_repl);
    for (i = 0, off = 8; i < cnt && off + 12 <= (uint32_t)n; i++) {
        GpuRepl *r = &s_repl[s_nrepl];
        memcpy(&r->key, buf + off, 4);
        memcpy(&r->w, buf + off + 4, 2);
        memcpy(&r->h, buf + off + 6, 2);
        memcpy(&r->nkeep, buf + off + 8, 2);
        off += 12;
        r->keep = (const uint16_t *)(buf + off);
        off += 8u * r->nkeep;
        r->rgba = buf + off;
        off += (uint32_t)r->w * r->h * 4u;
        if (off > (uint32_t)n)
            break;
        s_nrepl++;
    }
    fprintf(stderr, "[GPU] %d texture replacements from %s\n", s_nrepl, path);
}

/* a title's own picture patches (DAH2: dah2_glyphs.c); 1 = it changed rgba (w * h, RGBA) */
__attribute__((weak)) int recomp_tex_patch(uint32_t key, uint32_t w, uint32_t h, uint8_t *rgba)
{
    (void)key; (void)w; (void)h; (void)rgba;
    return 0;
}

static void gpu_repl_apply(const Texture *t, uint32_t w, uint32_t h)
{
    uint32_t key = 0, i, x, y;
    int have = 0, k;
    if (s_nrepl < 0)
        gpu_repl_load();
#if !defined(__vita__)
    {   /* desktop RECOMP_TEX_DUMPKEYS=<prefix>: the three Xbox button sheets, decoded, as <prefix><key>.rgba */
        static const char *pre; static int init;
        if (!init) { init = 1; pre = getenv("RECOMP_TEX_DUMPKEYS"); }
        if (pre && tex_texel_bytes(t->color) == 4 && !t->cube && w <= 256 && h <= 256) {
            const uint8_t *p = XBOX_HOSTPTR(t->offset);
            uint32_t j, nb = w * h * 4u, kk = 2166136261u;
            for (j = 0; j < nb; j++) kk = (kk ^ p[j]) * 16777619u;
            if (kk == 0x90A5CF34u || kk == 0x5E3F4A8Bu || kk == 0x687AD3ABu) {
                char path[512]; FILE *f;
                snprintf(path, sizeof path, "%s%08X_%ux%u.rgba", pre, kk, w, h);
                if ((f = fopen(path, "rb"))) fclose(f);
                else if ((f = fopen(path, "wb"))) { fwrite(s_decode, 4, (size_t)w * h, f); fclose(f); fprintf(stderr, "[GPU] dumped button sheet %s\n", path); }
            }
        }
    }
#endif
    if (tex_texel_bytes(t->color) != 4 || t->cube)
        return;
    for (i = 0; i < (uint32_t)s_nrepl; i++) {
        const GpuRepl *r = &s_repl[i];
        if (r->w != w || r->h != h)
            continue;
        if (!have) {
            const uint8_t *p = XBOX_HOSTPTR(t->offset);
            uint32_t j, nb = w * h * 4u;
            key = 2166136261u;
            for (j = 0; j < nb; j++)
                key = (key ^ p[j]) * 16777619u;
            have = 1;
        }
        if (key != r->key)
            continue;
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                int kept = 0;
                for (k = 0; k < r->nkeep && !kept; k++) {
                    const uint16_t *q = r->keep + 4 * k;
                    kept = x >= q[0] && y >= q[1] && x < q[2] && y < q[3];
                }
                if (!kept)
                    memcpy(&s_decode[(size_t)y * w + x], r->rgba + ((size_t)y * w + x) * 4, 4);
            }
        {
            static int shown;
            if (shown++ < 16)
                fprintf(stderr, "[GPU] texture %08X %ux%u replaced (key %08X)\n", t->offset, w, h, key);
        }
        return;
    }
    /* build 147: no picture from the file for it -- the title's own patches (dah2_glyphs.c: the port's
     * PlayStation-style button pictures, drawn without either disc), if it has any */
    if (w == 128 && (h == 128 || h == 80)) {
        if (!have) {
            const uint8_t *p = XBOX_HOSTPTR(t->offset);
            uint32_t j, nb = w * h * 4u;
            key = 2166136261u;
            for (j = 0; j < nb; j++)
                key = (key ^ p[j]) * 16777619u;
        }
        if (recomp_tex_patch(key, w, h, (uint8_t *)s_decode)) {
            static int shown;
            if (shown++ < 16)
                fprintf(stderr, "[GPU] texture %08X %ux%u: the port's button pictures (key %08X)\n", t->offset, w, h, key);
#if !defined(__vita__)
            {   const char *pre = getenv("RECOMP_TEX_DUMPKEYS");
                if (pre) { char path[512]; FILE *f; snprintf(path, sizeof path, "%s%08X_%ux%u_patched.rgba", pre, key, w, h);
                    if ((f = fopen(path, "wb"))) { fwrite(s_decode, 4, (size_t)w * h, f); fclose(f); } } }
#endif
        }
    }
}

static uint32_t s_up_levels;     /* mip levels the last gpu_tex_upload gave the GPU */
static uint8_t s_up_amin;        /* ... and the lowest alpha in what it gave (0 = not known) */
static uint32_t s_tex_up_n, s_tex_up_kb;   /* uploads, for the [FPS] line */

/* Lowest alpha in DXT data (n blocks of `block` bytes, format fmt). */
static uint8_t dxt_alpha_min(const uint8_t *b, uint32_t n, uint32_t block, uint32_t fmt)
{
    uint32_t k, q, amin = 255;
    for (k = 0; k < n && amin; k++, b += block) {
        if (fmt == 0x0C) {                           /* DXT1: see-through texels */
            uint32_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
            uint32_t bits = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
            if (c0 <= c1)
                for (q = 0; q < 16; q++)
                    if (((bits >> (2 * q)) & 3) == 3) { amin = 0; break; }
        } else if (fmt == 0x0E) {                    /* DXT3: explicit 4-bit alpha */
            for (q = 0; q < 8; q++) {
                uint32_t lo = (b[q] & 15u) * 17u, hi = (b[q] >> 4) * 17u;
                if (lo < amin) amin = lo;
                if (hi < amin) amin = hi;
            }
        } else {                                     /* DXT5: interpolated alpha */
            uint32_t a0 = b[0], a1 = b[1], pal[8];
            uint64_t idx = 0;
            for (q = 0; q < 6; q++) idx |= (uint64_t)b[2 + q] << (8 * q);
            pal[0] = a0; pal[1] = a1;
            if (a0 > a1)
                for (q = 2; q < 8; q++) pal[q] = ((8 - q) * a0 + (q - 1) * a1) / 7;
            else {
                for (q = 2; q < 6; q++) pal[q] = ((6 - q) * a0 + (q - 1) * a1) / 5;
                pal[6] = 0; pal[7] = 255;
            }
            for (q = 0; q < 16; q++) {
                uint32_t a = pal[(idx >> (3 * q)) & 7];
                if (a < amin) amin = a;
            }
        }
    }
    return (uint8_t)(amin ? amin : 0);
}
static void gpu_tex_upload_inner(const Texture *t, GLenum target, uint32_t face_off);
static void gpu_tex_upload(const Texture *t, GLenum target, uint32_t face_off)
{
    uint32_t ph = g_gpu_phase;
    GPU_PH(GPU_PH_TEXUP);
    gpu_tex_upload_inner(t, target, face_off);
    GPU_PH(ph);
}
/* fifastreet: a line of text at twice its size (RGBA). The title draws every string into a texture of its own, one texel a
 * pixel at 640x480: enlarged by the chip it is soft. Here each texel becomes four by a cubic curve, pushed away from the
 * average round it and kept between the darkest and the lightest of the four texels it comes from, so edges get steeper and no halo
 * appears. A see-through texel's colour does not count: colours go in multiplied by their alpha. */
static void gpu_text2x(const uint32_t *src, uint32_t w, uint32_t h, uint32_t *dst)
{
    /* Catmull-Rom at a quarter of a texel, in 1/128 */
    static const int16_t K[4] = { -9, 111, 29, -3 };
    int16_t *pre = (int16_t *)malloc((size_t)(w + 4) * 4 * 2 * (h + 4));
    int16_t *row = (int16_t *)malloc((size_t)(w + 4) * 4 * 2);
    const uint32_t line = (w + 4) * 4;
    uint32_t x, y, c;
    if (!pre || !row) {
        for (y = 0; y < 2 * h; y++)
            for (x = 0; x < 2 * w; x++) dst[y * 2 * w + x] = src[(y >> 1) * w + (x >> 1)];
        free(pre); free(row);
        return;
    }
    for (y = 0; y < h + 4; y++) {
        const uint32_t *s = src + (size_t)(y < 2 ? 0 : y - 2 >= h ? h - 1 : y - 2) * w;
        int16_t *o = pre + (size_t)y * line;
        for (x = 0; x < w + 4; x++, o += 4) {
            const uint32_t p = s[x < 2 ? 0 : x - 2 >= w ? w - 1 : x - 2], a = p >> 24;
            o[0] = (int16_t)(((p & 0xFF) * a + 127) / 255);
            o[1] = (int16_t)(((p >> 8 & 0xFF) * a + 127) / 255);
            o[2] = (int16_t)(((p >> 16 & 0xFF) * a + 127) / 255);
            o[3] = (int16_t)a;
        }
    }
    for (y = 0; y < 2 * h; y++) {
        const int down = y & 1;                          /* (the lower half of a texel leans on the next one) */
        const int16_t *r[4], *n0, *n1;
        for (c = 0; c < 4; c++) r[c] = pre + (size_t)((y >> 1) + 2 + (down ? (int)c - 1 : 1 - (int)c)) * line;
        n0 = r[1]; n1 = r[2];
        for (x = 0; x < line; x++)
            row[x] = (int16_t)((r[0][x] * K[0] + r[1][x] * K[1] + r[2][x] * K[2] + r[3][x] * K[3] + 64) >> 7);
        for (x = 0; x < 2 * w; x++) {
            const int s = (x & 1) ? 4 : -4;
            const uint32_t at = ((x >> 1) + 2) * 4;
            int v[4], a;
            for (c = 0; c < 4; c++) {
                const uint32_t i = at + c;
                const int cub = (row[i - s] * K[0] + row[i] * K[1] + row[i + s] * K[2] + row[i + 2 * s] * K[3] + 64) >> 7;
                const int avg = (row[i - s] + 2 * row[i] + row[i + s] + n0[i] + n1[i] + n0[i + s] + n1[i + s]) >> 3;
                int lo = n0[i], hi = lo, z = cub + (cub - avg) * 5 / 4;
                if (n1[i] < lo) lo = n1[i];
                if (n1[i] > hi) hi = n1[i];
                if (n0[i + s] < lo) lo = n0[i + s];
                if (n0[i + s] > hi) hi = n0[i + s];
                if (n1[i + s] < lo) lo = n1[i + s];
                if (n1[i + s] > hi) hi = n1[i + s];
                v[c] = z < lo ? lo : z > hi ? hi : z;
            }
            a = v[3];
            if (a) for (c = 0; c < 3; c++) { v[c] = (v[c] * 255 + a / 2) / a; if (v[c] > 255) v[c] = 255; }
            dst[y * 2 * w + x] = (uint32_t)v[0] | (uint32_t)v[1] << 8 | (uint32_t)v[2] << 16 | (uint32_t)a << 24;
        }
    }
    free(pre);
    free(row);
}

/* fifastreet: the lines of text already made, and the new ones made by a thread of their own. gpu_text2x takes about 10 ms for a line
 * of 256x32 on the console, and the title draws the same names again and again into new textures: eight at once at a gamebreaker
 * stopped the picture for 80 to 110 ms. A line that is here goes up as it is; a new one goes up as the title drew it and changes to the large one
 * when that is ready, some frames later. FIFS_TEXT2X_LATER=0: made while drawing, as before */
#include <pthread.h>
#define T2_LINES 48
#define T2_BYTES (4u << 20)
static struct t2_line { uint64_t key; uint32_t *px; uint32_t w, h, used; int state; } s_t2[T2_LINES]; /* state: 0 free, 1 asked, 2 being made, 3 made */
static pthread_mutex_t s_t2_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_t2_wake = PTHREAD_COND_INITIALIZER;
static uint32_t s_t2_bytes, s_t2_ready, s_t2_put, s_t2_made, s_t2_again;
static uint64_t s_up_t2;             /* the line the last upload is waiting for */

static void *t2_thread(void *arg)
{
    (void)arg;
#if defined(__vita__)
    /* (the fourth core, behind the bones and the sound) */
    sceKernelChangeThreadCpuAffinityMask(0, SCE_KERNEL_CPU_MASK_SYSTEM);
    sceKernelChangeThreadPriority(0, 175);
#endif
    pthread_mutex_lock(&s_t2_lock);
    for (;;) {
        struct t2_line *l = NULL;
        uint32_t *big;
        int i;
        for (i = 0; i < T2_LINES; i++)
            if (s_t2[i].state == 1 && (!l || (int32_t)(s_t2[i].used - l->used) < 0)) l = &s_t2[i];
        if (!l) { pthread_cond_wait(&s_t2_wake, &s_t2_lock); continue; }
        l->state = 2;
        pthread_mutex_unlock(&s_t2_lock);
        big = (uint32_t *)malloc((size_t)l->w * l->h * 16);
        if (big) gpu_text2x(l->px, l->w, l->h, big);
        free(l->px);
        pthread_mutex_lock(&s_t2_lock);
        l->px = big;
        s_t2_bytes -= l->w * l->h * 4;
        if (big) { l->state = 3; s_t2_bytes += l->w * l->h * 16; s_t2_made++; s_t2_ready++; }
        else l->state = 0;
    }
    return NULL;
}

static uint64_t t2_key(const Texture *t, uint32_t w, uint32_t h)
{
    const uint32_t *p = (const uint32_t *)XBOX_HOSTPTR(t->offset), *pal = (const uint32_t *)XBOX_HOSTPTR(t->palette);
    uint64_t k = 14695981039346656037ull ^ ((uint64_t)w << 32 | h);
    uint32_t i;
    for (i = 0; i < w * h / 4; i++) k = (k ^ p[i]) * 1099511628211ull;
    for (i = 0; i < 256; i++) k = (k ^ pal[i]) * 1099511628211ull;
    return k ? k : 1;
}

/* 1: the large line has gone up. 0: the title's own has to go, and s_up_t2 says what it waits for, if anything */
static int t2_upload(const Texture *t, const uint32_t *rgba, uint32_t w, uint32_t h)
{
    static int started;
    const uint64_t key = t2_key(t, w, h);
    struct t2_line *l = NULL, *room = NULL;
    uint32_t *copy;
    int i;
    if (!started) {
        pthread_t th;
        started = pthread_create(&th, NULL, t2_thread, NULL) ? -1 : 1;
    }
    if (started < 0) return -1;
    pthread_mutex_lock(&s_t2_lock);
    for (i = 0; i < T2_LINES; i++)
        if (s_t2[i].state && s_t2[i].key == key) { l = &s_t2[i]; break; }
    if (l) {
        const int made = l->state == 3;
        l->used = s_gpu_frame;
        pthread_mutex_unlock(&s_t2_lock);       /* (only this thread lets a made line go) */
        s_t2_again++;
        if (!made) { s_up_t2 = key; return 0; }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)(2 * w), (GLsizei)(2 * h), 0, GL_RGBA, GL_UNSIGNED_BYTE, l->px);
        return 1;
    }
    for (;;) {      /* a free place and enough memory, letting go of the ones not used for longest */
        struct t2_line *old = NULL;
        for (room = NULL, i = 0; i < T2_LINES; i++) {
            if (!s_t2[i].state) room = &s_t2[i];
            else if (s_t2[i].state == 3 && (!old || (int32_t)(s_t2[i].used - old->used) < 0)) old = &s_t2[i];
        }
        if (room && s_t2_bytes + w * h * 20 <= T2_BYTES) break;
        if (!old) { room = NULL; break; }
        free(old->px);
        s_t2_bytes -= old->w * old->h * 16;
        memset(old, 0, sizeof *old);
    }
    if (room && (copy = (uint32_t *)malloc((size_t)w * h * 4))) {
        memcpy(copy, rgba, (size_t)w * h * 4);
        room->key = key; room->px = copy; room->w = w; room->h = h; room->used = s_gpu_frame; room->state = 1;
        s_t2_bytes += w * h * 4;
        s_up_t2 = key;
        pthread_cond_signal(&s_t2_wake);
    }
    pthread_mutex_unlock(&s_t2_lock);
    return 0;
}

/* Once a frame: the lines made since, into the textures that wait for them */
static void t2_poll(void)
{
    static uint32_t seen, told;
    int i, k, left = 2;                 /* (a large one is 1 MB to copy) */
    if (__atomic_load_n(&s_t2_ready, __ATOMIC_ACQUIRE) == seen) return;
    pthread_mutex_lock(&s_t2_lock);
    {
        const uint32_t ready = s_t2_ready;
        for (i = 0; i < s_ntexs && left; i++) {
            GpuTex *e = &s_texs[i];
            if (!e->tex || !e->t2) continue;
            for (k = 0; k < T2_LINES; k++)
                if (s_t2[k].state == 3 && s_t2[k].key == e->t2) {
                    const struct t2_line *l = &s_t2[k];
                    gpu_tb_bind(GL_TEXTURE_2D, e->tex);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)(2 * l->w), (GLsizei)(2 * l->h), 0, GL_RGBA, GL_UNSIGNED_BYTE, l->px);
                    e->t2 = 0;
                    s_t2_put++;
                    left--;
                    break;
                }
        }
        if (left) seen = ready;         /* (else there may be more: next frame) */
    }
    pthread_mutex_unlock(&s_t2_lock);
    if (s_lt_on && s_t2_made - told >= 20) {
        told = s_t2_made;
        fprintf(stderr, "[TEXT] %u lines made, %u wanted again, %u put in later; %u KB kept\n", s_t2_made, s_t2_again, s_t2_put, s_t2_bytes >> 10);
    }
}

static void gpu_tex_upload_inner(const Texture *t, GLenum target, uint32_t face_off)
{
    uint32_t w = t->width, h = t->height, x, y;
    s_up_levels = 1;
    s_up_amin = 0;
    s_up_t2 = 0;
    s_tex_up_n++;
    s_tex_new++;
    s_tex_up_kb += gpu_tex_bytes(t) >> 10;
    s_hf_tex_n++;
    s_hf_tex_kb += gpu_tex_bytes(t) >> 10;
    if (!w || !h || w > 4096 || h > 4096)
        return;
    /* DXT goes to the GPU as it is: both GPUs sample S3TC natively. Decoding
     * it to RGBA here cost a function call per texel at every level load and
     * four to eight times the memory -- most of this title's textures are
     * DXT, and on the Vita that is the difference between fitting and not. */
    {
        static int dxt_ok = -1;
        uint32_t block = d3d8_format_dxt_block_bytes(t->color);
        if (dxt_ok < 0)
            dxt_ok = !getenv("RECOMP_GPU_NO_DXT") && !getenv("RECOMP_TEX_DUMP");
        if (block && dxt_ok && !s_dxt_broken) {
            GLenum ifmt = t->color == 0x0C ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
                        : t->color == 0x0E ? GL_COMPRESSED_RGBA_S3TC_DXT3_EXT
                                           : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
            const uint8_t *p = XBOX_HOSTPTR(t->offset) + face_off;
            uint32_t sz = ((w + 3) / 4) * ((h + 3) / 4) * block;
            static int mips_on = -1;
            glCompressedTexImage2D(target, 0, ifmt, (GLsizei)w, (GLsizei)h, 0, (GLsizei)sz, p);
            s_up_levels = 1;
            s_up_amin = dxt_alpha_min(p, sz / block, block, t->color);
            /* The smaller levels, where the title has them (they follow level
             * 0 in memory). Without them every distant or sloping surface
             * samples the full-size image -- slow on any GPU's texture cache
             * and a shimmer on screen. Down to 4x4: one whole DXT block. */
            if (mips_on < 0) {
                const char *e = getenv("RECOMP_GPU_MIPS");
                mips_on = !e || e[0] != '0';
            }
            if (mips_on && target == GL_TEXTURE_2D && t->levels > 1) {
                uint32_t lw = w, lh = h, off = sz, lv;
                for (lv = 1; lv < t->levels; lv++) {
                    uint32_t lsz;
                    lw >>= 1; lh >>= 1;
                    if (lw < 4 || lh < 4)
                        break;
                    lsz = (lw / 4) * (lh / 4) * block;
                    glCompressedTexImage2D(target, (GLint)lv, ifmt, (GLsizei)lw, (GLsizei)lh, 0, (GLsizei)lsz, p + off);
                    if (s_up_amin) {
                        uint8_t am = dxt_alpha_min(p + off, lsz / block, block, t->color);
                        if (am < s_up_amin) s_up_amin = am;
                    }
                    off += lsz;
                    s_up_levels++;
                }
            }
#if !defined(__vita__)
            if (target == GL_TEXTURE_2D)
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)s_up_levels - 1);
#endif
            return;
        }
    }
    if ((size_t)w * h > s_decode_cap) {
        free(s_decode);
        s_decode_cap = (size_t)w * h;
        s_decode = (uint32_t *)malloc(s_decode_cap * 4);
    }
    /* The common 32-bit and palettised formats, a row at a time: Morton
     * order walked with the masked increment instead of a sample_tex call
     * (and a full swizzle_offset) per texel. Level loads on the Vita spent
     * most of their GPU-thread time here. */
    {
        uint32_t f = t->color, lf;
        int sw = d3d8_format_is_swizzled(f);
        lf = sw ? linear_twin(f) : f;
        if ((lf == 0x12 || lf == 0x1E || (f == 0x0B && t->palette))
            && (!sw || ((w & (w - 1)) == 0 && (h & (h - 1)) == 0))) {
            const uint8_t *src = XBOX_HOSTPTR(t->offset) + face_off;
            const uint32_t *pal = f == 0x0B ? (const uint32_t *)XBOX_HOSTPTR(t->palette) : NULL;
            uint32_t mx = 0, my = 0, oy = 0, orx = lf == 0x1E ? 0xFF000000u : 0u;
            if (sw)
                xbox_swizzle_masks(w, h, &mx, &my);
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            if (sw && !pal && w >= 4 && h >= 4) {
                // fifastreet: four by four texels at a time, which are 64 bytes in a row: along the rows every texel was a jump in
                // memory, and the 512x512 picture that comes up at every kick-off cost a frame
                const uint32_t bx = mx & ~15u, by = my & ~15u;
                const uint32x4_t ga = vdupq_n_u32(0xFF00FF00u), ones = vdupq_n_u32(orx);
                for (y = 0; y < h; y += 4) {
                    uint32_t ox = 0, *out = &s_decode[(size_t)y * w];
                    for (x = 0; x < w; x += 4, out += 4) {
                        const uint32_t *in = (const uint32_t *)src + oy + ox;
                        uint32x4_t q[4];
                        int k;
                        for (k = 0; k < 4; k++) {
                            const uint32x4_t v = vorrq_u32(vld1q_u32(in + k * 4), ones);
                            q[k] = vbslq_u32(ga, v, vreinterpretq_u32_u16(vrev32q_u16(vreinterpretq_u16_u32(v))));
                        }
                        vst1q_u32(out, vcombine_u32(vget_low_u32(q[0]), vget_low_u32(q[1])));
                        vst1q_u32(out + w, vcombine_u32(vget_high_u32(q[0]), vget_high_u32(q[1])));
                        vst1q_u32(out + w * 2, vcombine_u32(vget_low_u32(q[2]), vget_low_u32(q[3])));
                        vst1q_u32(out + w * 3, vcombine_u32(vget_high_u32(q[2]), vget_high_u32(q[3])));
                        __builtin_prefetch(in + 64);
                        ox = (ox - bx) & bx;
                    }
                    oy = (oy - by) & by;
                }
            } else
#endif
            for (y = 0; y < h; y++) {
                uint32_t ox = 0, *out = &s_decode[(size_t)y * w];
                const uint8_t *row = sw ? src : src + (size_t)y * t->pitch;
                for (x = 0; x < w; x++) {
                    uint32_t idx = sw ? oy + ox : x, argb;
                    argb = pal ? pal[row[idx]] : ((const uint32_t *)row)[idx];
                    argb |= orx;
                    out[x] = (argb & 0xFF00FF00u) | ((argb >> 16) & 0xFFu) | ((argb & 0xFFu) << 16);
                    if (sw) ox = (ox - mx) & mx;
                }
                if (sw) oy = (oy - my) & my;
            }
            {   /* RECOMP_TEX_VERIFY: check the fast path against sample_tex */
                static int verify = -1, bad;
                if (verify < 0) verify = getenv("RECOMP_TEX_VERIFY") != NULL;
                if (verify) {
                    Texture tt = *t;
                    uint32_t nbad = 0;
                    tt.addr_u = tt.addr_v = 1;
                    for (y = 0; y < h; y++)
                        for (x = 0; x < w; x++) {
                            uint32_t argb = 0xFFFF00FFu, c;
                            sample_tex(&tt, face_off, x, y, &argb);
                            c = (argb & 0xFF00FF00u) | ((argb >> 16) & 0xFFu) | ((argb & 0xFFu) << 16);
                            if (c != s_decode[(size_t)y * w + x]) nbad++;
                        }
                    if (nbad && bad++ < 20)
                        fprintf(stderr, "[TEXV] fmt %02X %ux%u: %u texels differ\n", f, w, h, nbad);
                    else if (!nbad && verify++ < 6)
                        fprintf(stderr, "[TEXV] fmt %02X %ux%u ok\n", f, w, h);
                }
            }
            goto decoded;
        }
    }
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    if (t->color == 0x24 && g_fifs_neon) {
        const uint8_t *src = XBOX_HOSTPTR(t->offset) + face_off;
#if defined(__vita__)
        {   // fifastreet: the SGX reads YUY2 itself (and converts as BT.601): the picture goes up as it is, 2 bytes a
            // pixel, instead of 18 ms of conversion a frame on the CPU. FIFS_YUY2_GPU=0: converted here
            static int native = -1;
            if (native < 0) { const char *n = getenv("FIFS_YUY2_GPU"); native = !(n && n[0] == '0'); }
            if (native && target == GL_TEXTURE_2D && t->pitch == w * 2u && !(w & 7u)) {
                glCompressedTexImage2D(GL_TEXTURE_2D, 0, 0x18E78 /* VGL_YUYV422_BT601 */, (GLsizei)w, (GLsizei)h, 0, (GLsizei)(w * h * 2u), src);
                s_up_levels = 1;
                s_up_amin = 255;
                return;
            }
        }
#endif
        for (y = 0; y < h; y++)
            yuy2_row_neon(src + (size_t)y * t->pitch, &s_decode[(size_t)y * w], w);
        goto decoded;
    }
#endif
    /* sample_tex already knows every format the executor understands
     * (swizzled, DXT, palettised, linear); wrap mode 0 never folds a
     * coordinate inside the image. */
    {   // fifastreet: which formats still take the slow way, a texel at a time
        static uint8_t told[256];
        if (told[t->color & 255] < 2) {
            told[t->color & 255]++;
            fprintf(stderr, "[GPU] slow texture upload: format %02X %ux%u pitch %u levels %u\n", t->color, w, h, t->pitch, t->levels);
        }
    }
    {
        Texture tt = *t;
        tt.addr_u = tt.addr_v = 1;
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                uint32_t argb = 0xFFFF00FFu;
                sample_tex(&tt, face_off, x, y, &argb);
                /* ARGB -> RGBA bytes */
                s_decode[(size_t)y * w + x] = (argb & 0xFF00FF00u)
                                            | ((argb >> 16) & 0xFFu) | ((argb & 0xFFu) << 16);
            }
    }
decoded:
    if (target == GL_TEXTURE_2D)
        gpu_repl_apply(t, w, h);
    {   /* RECOMP_TEX_DUMP=dir: every decoded texture as raw RGBA, for
         * finding a texture by eye (button glyphs, fonts). */
        static const char *dir = (const char *)-1;
        if (dir == (const char *)-1) dir = getenv("RECOMP_TEX_DUMP");
        if (dir && target == GL_TEXTURE_2D) {
            char path[512];
            FILE *f;
            snprintf(path, sizeof path, "%s/%08X_%ux%u_f%02X_%08X.rgba", dir, t->offset, w, h,
                     t->color, gpu_tex_hash(t));
            if ((f = fopen(path, "wb"))) { fwrite(s_decode, 4, (size_t)w * h, f); fclose(f); }
        }
    }
    // fifastreet: lines of text, at twice their size (FIFS_TEXT2X=0: as the title draws them)
    if (t->color == 0x0B && target == GL_TEXTURE_2D && h >= 16 && h <= 64 && w >= 4 * h && w <= 1024) {
        static int on = -1, later;
        uint32_t *big;
        if (on < 0) {
            const char *e = getenv("FIFS_TEXT2X"), *l = getenv("FIFS_TEXT2X_LATER");
            on = !(e && e[0] == '0');
            later = !(l && l[0] == '0');
        }
        if (on && later) {
            const int up = t2_upload(t, s_decode, w, h);
            if (up > 0) return;
            if (!up) {
                glTexImage2D(target, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, s_decode);
                return;
            }
        }
        if (on && (big = (uint32_t *)malloc((size_t)w * h * 16))) {
            gpu_text2x(s_decode, w, h, big);
            glTexImage2D(target, 0, GL_RGBA, (GLsizei)(2 * w), (GLsizei)(2 * h), 0, GL_RGBA, GL_UNSIGNED_BYTE, big);
            free(big);
            return;
        }
    }
    glTexImage2D(target, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, s_decode);
    {   /* lowest alpha in it */
        uint32_t i2, n2 = w * h, am = 255;
        for (i2 = 0; i2 < n2 && am; i2++) {
            uint32_t a = s_decode[i2] >> 24;
            if (a < am) am = a;
        }
        s_up_amin = (uint8_t)am;
    }
}

/* fifastreet: HD texture pack (FIFS_HD_PACK=file; on the Vita ux0:data/fifastreet/hd.pak when it is there).
 *
 * Built by tools/hd.py from the user's own disc. One file: an index kept in memory (28 bytes a
 * texture) and, after it, each picture as DXT1 or DXT5 with its smaller levels, most of them packed
 * with LZ4. A texture is looked up once, when it has stayed the same for six frames (videos and textures
 * still being read never get there): a checksum of all of its level 0 and, for the palettised ones,
 * of its palette. Its picture is read by a thread of its own while the game's one is drawn, and
 * handed over at the end of a frame. Without a pack none of this runs.
 *
 * The threads that draw only hand it on: the pack's thread adds the texture up, reads and unpacks its picture (HD_ASKED to
 * HD_READ), the GL thread reserves the memory (HD_ROOM), the pack's thread writes the picture there in the chip's order
 * (HD_READY) and the GL thread puts it in the texture. Done while drawing, one picture took 5 to 37 ms of a frame. */
#include <pthread.h>

typedef struct {
    uint32_t key, dims;                 /* dims: the game's texture, format << 24 | width << 12 | height */
    uint32_t off, zsize, size;
    uint16_t w, h;
    uint8_t fmt, levels, amin, flags;   /* fmt: 0x0C DXT1, 0x0F DXT5; flags & 1: LZ4, & 2: seen from the texture's first frame */
} HdEnt;
enum { HD_FREE, HD_ASKED, HD_FOUND, HD_BUSY, HD_READ, HD_ROOM, HD_READY };
typedef struct {
    volatile int state;
    uint32_t slot, serial, at;
    Texture t;
    const HdEnt *ent, *flag[2];         /* flag: the scoreboard's */
    uint8_t *data;                      /* the picture as the pack has it */
    void *gpu;                          /* and where the chip reads it */
    GLuint tex;
    uint32_t levels, size;
    uint8_t one;                        /* the title has it at one size only */
    struct HdWarm *warm;                /* read ahead for this one, no texture has asked yet */
    uint8_t data_none;                  /* it was in the chip's memory already */
} HdJob;
// The stadium's pictures, read while the loading screen is up (hd.lst, next to the pack, says which: tools/hd.py). A match used
// to start with 170 of them to read: six seconds of the title's own textures, most without smaller levels, and a slower chip
typedef struct HdWarm {
	const HdEnt *ent;
	void *gpu;
	uint32_t levels;
	volatile int state;             // 0: to be read, 1: on its way, 2: in the chip's memory, 3: handed over or let go
} HdWarm;
#define HD_WARM 256
static HdWarm s_warm[HD_WARM];
static int s_warm_n, s_warm_next, s_warm_flying;
static uint32_t s_warm_frame;           // when the last list was begun
static uint32_t s_warm_used, s_warm_t0;
static char s_warm_ask[16];
static volatile int s_warm_asked;
#define HD_QUEUE 256
static HdEnt *s_hd_ents;
static int s_hd_n = -1;                 /* -1: not looked for yet; 0: no pack */
static uint32_t s_hd_dims[1024];        /* the sizes and formats the pack has pictures for */
static FILE *s_hd_file;
static FILE *s_hd_now;                  /* the same file, for the pictures read at once */
static const HdEnt *s_hd_sheet;         /* the scoreboard's buttons (gpu_hd_sheet) */
static int s_hd_walls;                  /* the loading screens' console (gpu_hd_wall) */
static uint32_t s_hd_now_dims[16];      /* their sizes and formats: few, so the rest are not added up at every upload */
static const char *s_hd_dump;           /* desktop FIFS_HD_DUMP=dir: the textures a pack could replace, as <key>_<w>x<h>_f<fmt>.rgba */
static HdJob s_hd_jobs[HD_QUEUE];
static uint32_t s_hd_waiting, s_hd_done_bytes;        /* jobs under way; unpacked pictures in memory */
static pthread_mutex_t s_hd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_hd_wake = PTHREAD_COND_INITIALIZER;
static uint32_t s_hd_serial, s_hd_looked, s_hd_found, s_hd_loaded, s_hd_failed, s_hd_nomem;
static uint32_t s_hd_ms_read, s_hd_ms_unpack, s_hd_kb_read, s_hd_late;   /* the thread's work, and the longest wait of a picture */

static uint32_t gpu_hd_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000);
}

/* An LZ4 block (lz4.org's format, written from its description) into exactly dn bytes; 0 = damaged. */
static int gpu_hd_lz4(const uint8_t *s, uint32_t sn, uint8_t *d, uint32_t dn)
{
    const uint8_t *se = s + sn;
    uint8_t *d0 = d, *de = d + dn;
    while (s < se) {
        uint32_t tok = *s++, len = tok >> 4, off, b;
        if (len == 15)
            do { if (s >= se) return 0; b = *s++; len += b; } while (b == 255);
        if (len > (uint32_t)(se - s) || len > (uint32_t)(de - d)) return 0;
        memcpy(d, s, len);
        d += len; s += len;
        if (s >= se) break;                 /* (the last sequence is literals only) */
        if (se - s < 2) return 0;
        off = s[0] | (uint32_t)s[1] << 8;
        s += 2;
        len = tok & 15;
        if (len == 15)
            do { if (s >= se) return 0; b = *s++; len += b; } while (b == 255);
        len += 4;
        if (!off || off > (uint32_t)(d - d0) || len > (uint32_t)(de - d)) return 0;
        if (off >= len) { memcpy(d, d - off, len); d += len; }
        else for (; len; len--, d++) *d = d[-(int)off];
    }
    return d == de;
}

/* A picture of the pack, unpacked; NULL if it cannot be read. */
static uint8_t *gpu_hd_read(FILE *f, const HdEnt *n)
{
    uint8_t *d = (uint8_t *)malloc(n->size), *z = NULL;
    uint32_t t0 = gpu_hd_ms(), t1;
    int ok;
    if (d && (n->flags & 1))
        z = (uint8_t *)malloc(n->zsize);
#if defined(__vita__)
    /* (the thread waits for the card nearly all of this time; at its own priority it would then wait for a core too) */
    const int prio = f == s_hd_file ? sceKernelGetThreadCurrentPriority() : 0;
    if (prio > 100) sceKernelChangeThreadPriority(0, 100);
#endif
    ok = d && (z || !(n->flags & 1)) && !fseek(f, (long)n->off, SEEK_SET) && fread(z ? z : d, 1, n->zsize, f) == n->zsize;
#if defined(__vita__)
    if (prio > 100) sceKernelChangeThreadPriority(0, prio);
#endif
    t1 = gpu_hd_ms();
    if (!ok || (!z && n->zsize != n->size) || (z && !gpu_hd_lz4(z, n->zsize, d, n->size))) {
        free(d);
        d = NULL;
    }
    free(z);
    s_hd_ms_read += t1 - t0;
    s_hd_ms_unpack += gpu_hd_ms() - t1;
    s_hd_kb_read += n->zsize >> 10;
    return d;
}

static uint32_t gpu_hd_key(const Texture *t);
static const HdEnt *gpu_hd_find(uint32_t key, uint32_t d);
void *vglHdAlloc(uint32_t size);        /* (vitaGL's gpu_utils.c) */
void vglHdFill(void *dst, const void *src, uint32_t w, uint32_t h, uint32_t levels, int dxt5);
void vglHdAdopt(GLuint id, void *data, uint32_t w, uint32_t h, uint32_t levels, int dxt5);

/* The levels of a picture that will be used, and their bytes. A picture the title has at one size only (kits, shoes) is read
 * at that size however far it is: the pack's smaller levels would be softer than the game's own. */
static void gpu_hd_levels(HdJob *j)
{
    const HdEnt *n = j->ent;
    const uint32_t block = n->fmt == 0x0C ? 8 : 16;
    uint32_t w = n->w, h = n->h;
    j->size = j->levels = 0;
    while (j->levels < n->levels && w && h) {
        const uint32_t sz = ((w + 3) / 4) * ((h + 3) / 4) * block;
        if (j->size + sz > n->size || (j->one && w < j->t.width))
            break;
        j->size += sz;
        j->levels++;
        w >>= 1; h >>= 1;
    }
}

/* The scoreboard's sheet, which the title puts together for each match: drawings that never change in its top half (stored in
 * Morton order, so its first half) and both teams' flags at (256,256) and (256,336). The pack has the sheet and every flag
 * apart, twice their size; they are joined here, block by block (on the pack's thread). Returns 0 if a part is not in the pack. */
static const uint16_t s_board_at[2] = { 256, 336 };
static int gpu_hd_board(HdJob *j)
{
    const uint32_t *p = (const uint32_t *)XBOX_HOSTPTR(j->t.offset);
    const HdEnt *n;
    uint32_t h = 2166136261u, i, x, y;
    for (i = 0; i < 512u * 256u; i++)
        h = (h ^ p[i]) * 16777619u;
    if (!(n = gpu_hd_find(h, 0x86u << 24 | 512u << 12 | 512u)) || n->fmt != 0x0F || n->w != 1024)
        return 0;
    for (i = 0; i < 2; i++) {
        h = 2166136261u;
        for (y = s_board_at[i]; y < s_board_at[i] + 64u; y++)
            for (x = 256; x < 320; x++) {
                uint32_t m = 0, b;
                for (b = 0; b < 9; b++) m |= (x >> b & 1u) << (2 * b) | (y >> b & 1u) << (2 * b + 1);
                h = (h ^ (p[m] >> 24 == 255u ? p[m] : 0u)) * 16777619u;     /* (the title multiplies the rest by their alpha) */
            }
        j->flag[i] = gpu_hd_find(h, 0x86u << 24 | 64u << 12 | 64u);
        if (!j->flag[i] || j->flag[i]->fmt != 0x0F || j->flag[i]->w != 128) {
            static int said;
            if (said++ < 6) fprintf(stderr, "[HD] scoreboard: flag %u (%08X) is not in the pack\n", i, h);
            j->flag[0] = NULL;
            return 0;
        }
    }
    j->ent = n;
    return 1;
}

static void gpu_hd_flags(HdJob *j)
{
    uint32_t i, y;
    for (i = 0; i < 2; i++) {
        uint8_t *f = gpu_hd_read(s_hd_file, j->flag[i]);
        for (y = 0; f && y < 32; y++)                   /* (a row of the sheet is 256 blocks, one of a flag 32) */
            memcpy(j->data + ((s_board_at[i] / 2 + y) * 256 + 128) * 16, f + y * 32 * 16, 32 * 16);
        free(f);
    }
}

// The one read ahead for an entry, if any
static HdWarm *gpu_hd_warm_of(const HdEnt *n)
{
	int i;
	for (i = 0; i < s_warm_n; i++)
		if (s_warm[i].ent == n) return &s_warm[i];
	return NULL;
}

// A texture asks for a picture that is in the chip's memory already
static int gpu_hd_warm_take(HdJob *j)
{
	HdWarm *w;
	int ok = 0;
	pthread_mutex_lock(&s_hd_lock);
	w = gpu_hd_warm_of(j->ent);
	if (w && w->state == 2 && !j->flag[0]) {
		gpu_hd_levels(j);
		if (j->levels && j->levels <= w->levels) {
			j->gpu = w->gpu;
			j->data_none = 1;
			w->state = 3;
			s_warm_used++;
			ok = 1;
		}
	}
	pthread_mutex_unlock(&s_hd_lock);
	return ok;
}

static void *gpu_hd_thread(void *arg)
{
    (void)arg;
    /* (the fourth core, where there is one to be had: the other three have the game, the GPU thread and the GL thread) */
    if (!getenv("FIFS_HD_ANYCORE")) sceKernelChangeThreadCpuAffinityMask(0, SCE_KERNEL_CPU_MASK_SYSTEM);
    for (;;) {
        HdJob *j;
        int i, state;
        pthread_mutex_lock(&s_hd_lock);
        for (;;) {
            /* first what is nearly done, then what has to be looked up, and of the pictures to read the largest: the pitch
             * and the walls fill the screen, and a match starts with a hundred. (No more than 3 MB of them wait unpacked) */
            for (j = NULL, i = 0; i < HD_QUEUE; i++) {
                HdJob *c = &s_hd_jobs[i];
                if (c->state != HD_ASKED && c->state != HD_ROOM && (c->state != HD_FOUND || s_hd_done_bytes > 3u << 20)) continue;
                if (c->state == HD_FOUND && !c->warm) {
                    const HdWarm *w = gpu_hd_warm_of(c->ent);
                    if (w && w->state == 1) continue;       // on its way already
                }
                if (!j || (c->state != j->state ? c->state == HD_ROOM || (c->state == HD_ASKED && j->state == HD_FOUND)
                                                : c->state == HD_FOUND && c->ent->size > j->ent->size)) j = c;
            }
            if (j) break;
            pthread_cond_wait(&s_hd_wake, &s_hd_lock);
        }
        state = j->state;
        j->state = HD_BUSY;
        pthread_mutex_unlock(&s_hd_lock);
        if (state == HD_ASKED) {
            const int sheet = j->t.color == 0x06 && j->t.width == 512 && j->t.height == 512;
            const uint32_t key = sheet && gpu_hd_board(j) ? 0 : gpu_hd_key(&j->t);
            if (!j->ent) j->ent = gpu_hd_find(key, (j->t.color & 0xFFu) << 24 | (j->t.width & 0xFFFu) << 12 | (j->t.height & 0xFFFu));
            if (j->ent) s_hd_found++;
            else {      // fifastreet: FIFS_HD_MISS=1 lists what the pack has no picture for
                static int miss = -1;
                if (miss < 0) miss = getenv("FIFS_HD_MISS") != NULL;
                if (miss) fprintf(stderr, "[HD] miss %08X %ux%u f%02X\n", key, j->t.width, j->t.height, j->t.color);
            }
            state = j->ent ? HD_FOUND : HD_FREE;
        } else if (state == HD_FOUND && !j->warm && gpu_hd_warm_take(j))
            state = HD_READY;
        else if (state == HD_FOUND) {
            j->data = gpu_hd_read(s_hd_file, j->ent);
            if (j->data && j->flag[0]) gpu_hd_flags(j);
            gpu_hd_levels(j);
            state = HD_READ;
        } else {
            vglHdFill(j->gpu, j->data, j->ent->w, j->ent->h, j->levels, j->ent->fmt != 0x0C);
            free(j->data);
            j->data = NULL;
            state = HD_READY;
        }
        pthread_mutex_lock(&s_hd_lock);
        if (state == HD_READ && j->data) s_hd_done_bytes += j->ent->size;
        if (state == HD_READY && !j->data_none) s_hd_done_bytes -= j->ent->size;
        if (state == HD_FREE) s_hd_waiting--;
        j->state = state;
        pthread_mutex_unlock(&s_hd_lock);
    }
    return NULL;
}

/* On the GL thread */
static void gpu_hd_room(void *arg)
{
    HdJob *j = (HdJob *)arg;
    j->gpu = vglHdAlloc(j->size);
    pthread_mutex_lock(&s_hd_lock);
    if (j->gpu)
        j->state = HD_ROOM;
    else {
        free(j->data);
        j->data = NULL;
        s_hd_done_bytes -= j->ent->size;
        if (j->warm) { j->warm->state = 3; s_warm_flying--; }
        else s_hd_nomem++;
        s_hd_waiting--;
        j->state = HD_FREE;
    }
    pthread_cond_signal(&s_hd_wake);
    pthread_mutex_unlock(&s_hd_lock);
}

static void gpu_hd_let_go(void *arg)
{
	vglFree(arg);
}

// The ones no texture has asked for. (Not under the lock: the GL thread takes it too, and its queue may be full)
static int gpu_hd_warm_drop(int most)
{
	int i, n = 0;
	for (i = 0; i < s_warm_n && n < most; i++) {
		void *gone = NULL;
		pthread_mutex_lock(&s_hd_lock);
		if (s_warm[i].state == 2) { gone = s_warm[i].gpu; s_warm[i].state = 3; }
		pthread_mutex_unlock(&s_hd_lock);
		if (gone) { glq_call(gpu_hd_let_go, gone); n++; }
	}
	return n;
}

// What the kernel says when the title opens a stadium
void nv2a_hd_warm(const char *name)
{
	pw_ask(name); if (s_warm_asked) return;
	snprintf(s_warm_ask, sizeof(s_warm_ask), "%s", name);
	__atomic_store_n(&s_warm_asked, 1, __ATOMIC_RELEASE);
}

static void vc_forget(void);

// Once a frame: the list of a stadium just opened, and the next ones of it on their way
static void gpu_hd_warm_step(void)
{
	static char now[16];
	int k;
	if (__atomic_load_n(&s_warm_asked, __ATOMIC_ACQUIRE)) {
		// (the title opens it four times in a row)
		if ((strcmp(now, s_warm_ask) || s_gpu_frame - s_warm_frame > 600) && !s_warm_flying) {
			const char *path = getenv("FIFS_HD_PACK");
			char at[256], name[16];
			FILE *f;
			unsigned key, dims;
			vc_forget();
			gpu_rt_forget();
			gpu_hd_warm_drop(HD_WARM);
			pthread_mutex_lock(&s_hd_lock);
			s_warm_n = s_warm_next = 0;
			s_warm_left = s_warm_used = 0;
			pthread_mutex_unlock(&s_hd_lock);
			snprintf(now, sizeof(now), "%s", s_warm_ask);
			s_warm_frame = s_gpu_frame;
			s_warm_t0 = gpu_hd_ms();
#if defined(__vita__)
			if (!path) path = "ux0:data/fifastreet/hd.pak";
#endif
			snprintf(at, sizeof(at), "%s", path ? path : "");
			if (strlen(at) > 4) strcpy(at + strlen(at) - 4, ".lst");
			if ((f = fopen(at, "r"))) {
				while (fscanf(f, "%15s %x %x", name, &key, &dims) == 3 && s_warm_n < HD_WARM) {
					const HdEnt *n = strcmp(name, now) ? NULL : gpu_hd_find(key, dims);
					if (!n) continue;
					// (one still there from the last match counts for nothing: it is the first to go for want of memory, and was
					// read again once the match was on: 6 MB of them, up to 5 s, whenever a stadium came twice in a row)
					s_warm[s_warm_n].ent = n;
					s_warm[s_warm_n].gpu = NULL;
					s_warm[s_warm_n].state = 0;
					s_warm_left += n->size;
					s_warm_n++;
				}
				fclose(f);
			}
			fprintf(stderr, "[HD] %s: %d pictures to read ahead, %u KB\n", now, s_warm_n, s_warm_left >> 10);
		}
		if (!s_warm_flying) __atomic_store_n(&s_warm_asked, 0, __ATOMIC_RELEASE);
	}
	if (s_warm_next < s_warm_n && !s_warm_asked) {
		pthread_mutex_lock(&s_hd_lock);
		for (k = 0; s_warm_next < s_warm_n && s_warm_flying < 48; s_warm_next++) {
			HdJob *j;
			while (k < HD_QUEUE && s_hd_jobs[k].state != HD_FREE) k++;
			if (k == HD_QUEUE) break;
			j = &s_hd_jobs[k];
			memset(j, 0, sizeof(*j));
			j->ent = s_warm[s_warm_next].ent;
			j->warm = &s_warm[s_warm_next];
			j->warm->state = 1;
			j->at = gpu_hd_ms();
			j->state = HD_FOUND;
			s_hd_waiting++;
			s_warm_flying++;
		}
		pthread_cond_signal(&s_hd_wake);
		pthread_mutex_unlock(&s_hd_lock);
		if (s_warm_next == s_warm_n) s_warm_left = 0;
	}
	// Forty seconds of play: what nobody has asked for goes, one a frame (all at once took 26 ms)
	if (s_warm_n && s_warm_next == s_warm_n && !s_warm_flying && s_gpu_frame - s_warm_frame > 2400) {
		if (gpu_hd_warm_drop(1)) return;
		fprintf(stderr, "[HD] %s: %u of %d read ahead were used, the rest let go\n", now, s_warm_used, s_warm_n);
		pthread_mutex_lock(&s_hd_lock);
		s_warm_n = s_warm_next = 0;
		pthread_mutex_unlock(&s_hd_lock);
	}
}

static void gpu_hd_adopt(void *arg)
{
    HdJob *j = (HdJob *)arg;
    if (j->tex) vglHdAdopt(j->tex, j->gpu, j->ent->w, j->ent->h, j->levels, j->ent->fmt != 0x0C);
    else vglFree(j->gpu);
    pthread_mutex_lock(&s_hd_lock);
    s_hd_waiting--;
    j->state = HD_FREE;
    pthread_mutex_unlock(&s_hd_lock);
}

static void gpu_hd_open(void)
{
    const char *path = getenv("FIFS_HD_PACK");
    uint32_t head[4] = { 0 }, i;
    pthread_t th;
    pthread_attr_t attr;
    s_hd_n = 0;
#if defined(__vita__)
    if (!path) path = "ux0:data/fifastreet/hd.pak";
#else
    s_hd_dump = getenv("FIFS_HD_DUMP");
#endif
#if defined(__vita__)
    /* Without the HD pack, the small one inside the game's package: our drawings of the Vita and its buttons (tools/padart.py own) */
    if (!(s_hd_file = fopen(path, "rb"))) path = "app0:buttons.pak";
#endif
    if (!path || !path[0] || (!s_hd_file && !(s_hd_file = fopen(path, "rb"))))
        return;
    setvbuf(s_hd_file, NULL, _IONBF, 0);
    if (fread(head, 4, 4, s_hd_file) != 4 || memcmp(head, "FSHD", 4) || head[1] != 1 || !head[2] || head[2] > 65536
        || !(s_hd_ents = (HdEnt *)malloc(head[2] * sizeof *s_hd_ents))
        || fread(s_hd_ents, sizeof *s_hd_ents, head[2], s_hd_file) != head[2]) {
        fprintf(stderr, "[HD] %s is not a texture pack\n", path);
        fclose(s_hd_file);
        return;
    }
    for (i = 0; i < head[2]; i++) {
        uint32_t d = s_hd_ents[i].dims, k = (d * 2654435761u) >> 22;
        while (s_hd_dims[k] && s_hd_dims[k] != d) k = (k + 1) & 1023u;
        s_hd_dims[k] = d;
        if (s_hd_ents[i].fmt == 0x06) { s_hd_sheet = &s_hd_ents[i]; continue; }
        if (s_hd_ents[i].fmt == 0x07) { s_hd_walls = 1; continue; }
        if (s_hd_ents[i].flags & 2) {
            for (k = 0; k < 15 && s_hd_now_dims[k] && s_hd_now_dims[k] != d; k++) { }
            s_hd_now_dims[k] = d;
        }
    }
    if (s_hd_now_dims[0]) s_hd_now = fopen(path, "rb");
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 128 << 10);
    /* (a small stack is refused where the program's thread-local data is large: the default then) */
    if (pthread_create(&th, &attr, gpu_hd_thread, NULL) && pthread_create(&th, NULL, gpu_hd_thread, NULL)) {
        fprintf(stderr, "[HD] no thread for the texture pack\n");
        return;
    }
    s_hd_n = (int)head[2];
    fprintf(stderr, "[HD] %d textures in %s\n", s_hd_n, path);
}

/* The checksum the pack is keyed by: FNV-1a over the words of level 0, then the palette's. */
static uint32_t gpu_hd_key(const Texture *t)
{
    const uint32_t *p = (const uint32_t *)XBOX_HOSTPTR(t->offset);
    uint32_t n = gpu_tex_bytes(t) / 4, h = 2166136261u, i;
    for (i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    if (t->color == 0x0B) {
        p = (const uint32_t *)XBOX_HOSTPTR(t->palette);
        for (i = 0; i < 256; i++)
            h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

static const HdEnt *gpu_hd_find(uint32_t key, uint32_t d)
{
    int lo = 0, hi = s_hd_n - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        const HdEnt *n = &s_hd_ents[mid];
        if (n->key < key || (n->key == key && n->dims < d)) lo = mid + 1;
        else if (n->key > key || n->dims > d) hi = mid - 1;
        else return n;
    }
    return NULL;
}

/* fifastreet: whether the pack has a picture that takes the game's place from its first frame. kernel_file.c asks before it
 * changes what is drawn over one (pads.h: the lines of the control diagrams go with the picture of the Vita) */
int gpu_hd_has(uint32_t key, uint32_t dims)
{
    const HdEnt *n = s_hd_now && !s_dxt_broken ? gpu_hd_find(key, dims) : NULL;
    return n && (n->flags & 2);
}

/* The scoreboard's sheet with the small pack: EA's drawing cannot be in it, so the pack has only our buttons, texel by texel in the
 * chip's order, and they are put on the sheet the title has in memory before it is uploaded. 0x00123456: the title's own texel */
static void gpu_hd_sheet(const Texture *t)
{
    uint32_t *p, *d, h = 2166136261u, i;
    if (!s_hd_sheet || !s_hd_now || t->cube || t->color != 0x06 || t->width != 512 || t->height != 512)
        return;
    p = (uint32_t *)XBOX_HOSTPTR(t->offset);
    for (i = 0; i < 512u * 256u; i++)
        h = (h ^ p[i]) * 16777619u;
    if (h != s_hd_sheet->key || s_hd_sheet->size != 512u * 256u * 4u || !(d = (uint32_t *)gpu_hd_read(s_hd_now, s_hd_sheet)))
        return;
    for (i = 0; i < 512u * 256u; i++)
        if (d[i] != 0x00123456u) p[i] = d[i];
    free(d);
    fprintf(stderr, "[HD] the Vita's buttons are on the scoreboard's sheet\n");
}

/* The loading screens with the small pack: the Xbox pad is painted on EA's wall, which cannot be in it. The pack has our drawing of the
 * console and where the pad was; here the pad goes, the wall is carried in from round the hole, coarse to fine, with the grain
 * of a piece of it, and the console is put on top, in the picture's own 256 colours (the same as tools/padart.py: fill) */
typedef struct { int16_t x0, y0, x1, y1, gx, gy, gw, gh, frame, x, y, w, h, none; } HdWall;
static uint32_t gpu_hd_wall_at(uint32_t x, uint32_t y)      /* 1024 x 512 in the chip's order */
{
    uint32_t m = 0, b;
    for (b = 0; b < 9; b++) m |= (x >> b & 1u) << (2 * b) | (y >> b & 1u) << (2 * b + 1);
    return m | (x >> 9 & 1u) << 18;
}

static void gpu_hd_wall(const Texture *t)
{
    enum { AROUND = 32, LEVELS = 8 };
    const HdEnt *n;
    HdWall *wall;
    uint8_t *tex, *over, *near5;
    uint32_t *pal, t0;
    float *c[LEVELS + 1], *grain, *soft;
    int w[LEVELS + 1], h[LEVELS + 1], x0, y0, x, y, k, l, last, gw, gh;
    if (!s_hd_walls || !s_hd_now || t->cube || t->color != 0x0B || t->width != 1024 || t->height != 512 || !t->palette)
        return;
    t0 = gpu_hd_ms();
    n = gpu_hd_find(gpu_hd_key(t), 0x0Bu << 24 | 1024u << 12 | 512u);
    if (!n || n->fmt != 0x07 || !(wall = (HdWall *)gpu_hd_read(s_hd_now, n)))
        return;
    tex = (uint8_t *)XBOX_HOSTPTR(t->offset);
    pal = (uint32_t *)XBOX_HOSTPTR(t->palette);
    over = (uint8_t *)(wall + 1);
#define WALL(x, y) pal[tex[gpu_hd_wall_at((uint32_t)(x), (uint32_t)(y))]]
    x0 = wall->x0 - AROUND; y0 = wall->y0 - AROUND;
    memset(c, 0, sizeof c);
    for (l = 0; l <= LEVELS; l++) {
        w[l] = l ? (w[l - 1] + 1) / 2 : wall->x1 - wall->x0 + 2 * AROUND;
        h[l] = l ? (h[l - 1] + 1) / 2 : wall->y1 - wall->y0 + 2 * AROUND;
        c[l] = (float *)calloc((size_t)w[l] * h[l] * 4, sizeof(float));
    }
    gw = wall->gw; gh = wall->gh;
    grain = (float *)malloc((size_t)gw * gh * 3 * sizeof(float));
    soft = (float *)calloc((size_t)(gw / 14 + 1) * (gh / 14 + 1) * 4, sizeof(float));
    near5 = (uint8_t *)calloc(32768, 2);
    for (l = 0; l <= LEVELS && c[l]; l++) { }
    if (l <= LEVELS || !grain || !soft || !near5) goto out;
    /* Each level: the mean of the four texels under it that are known (the fourth number: known or not) */
    for (y = 0; y < h[0]; y++)
        for (x = 0; x < w[0]; x++) {
            const int tx = x + x0, ty = y + y0;
            float *o = c[0] + 4 * (y * w[0] + x);
            uint32_t v;
            if (tx >= wall->x0 && tx < wall->x1 && ty >= wall->y0 && ty < wall->y1) continue;
            /* (the frame of the picture beside it, under the right grip: it goes straight down) */
            v = wall->frame && ty >= 90 && ty < 256 && tx >= 281 && tx < 304 ? tx < 291 ? WALL(tx, 258 + (ty & 15)) : WALL(607 - tx, ty) : WALL(tx, ty);
            for (k = 0; k < 3; k++) o[k] = (float)(v >> (16 - 8 * k) & 255u);
            o[3] = 1;
        }
    for (l = 1; l <= LEVELS; l++)
        for (y = 0; y < h[l]; y++)
            for (x = 0; x < w[l]; x++) {
                float *o = c[l] + 4 * (y * w[l] + x);
                for (k = 0; k < 4; k++) {
                    const int sx = 2 * x + (k & 1), sy = 2 * y + (k >> 1);
                    const float *i = c[l - 1] + 4 * (sy * w[l - 1] + sx);
                    if (sx < w[l - 1] && sy < h[l - 1] && i[3] > 0) { o[0] += i[0]; o[1] += i[1]; o[2] += i[2]; o[3] += 1; }
                }
                if (o[3] > 0) { o[0] /= o[3]; o[1] /= o[3]; o[2] /= o[3]; o[3] = 1; }
            }
    for (last = LEVELS - 1; last >= 0; last--)
        for (y = 0; y < h[last]; y++)
            for (x = 0; x < w[last]; x++) {
                float *o = c[last] + 4 * (y * w[last] + x), sum = 0;
                if (o[3] > 0) continue;
                for (k = 0; k < 4; k++) {
                    int ux = (x - 1) / 2 + (k & 1), uy = (y - 1) / 2 + (k >> 1);
                    const float fx = (x & 1) ? (k & 1 ? .25f : .75f) : (k & 1 ? .75f : .25f), fy = (y & 1) ? (k >> 1 ? .25f : .75f) : (k >> 1 ? .75f : .25f);
                    const float *i;
                    if (!x) ux = 0;
                    if (!y) uy = 0;
                    if (ux >= w[last + 1]) ux = w[last + 1] - 1;
                    if (uy >= h[last + 1]) uy = h[last + 1] - 1;
                    i = c[last + 1] + 4 * (uy * w[last + 1] + ux);
                    if (i[3] <= 0) continue;
                    o[0] += i[0] * fx * fy; o[1] += i[1] * fx * fy; o[2] += i[2] * fx * fy; sum += fx * fy;
                }
                if (sum > 0) { o[0] /= sum; o[1] /= sum; o[2] /= sum; o[3] = 1; }
            }
    /* The grain: a piece of the wall without its broad colours */
    for (y = 0; y < gh; y++)
        for (x = 0; x < gw; x++) {
            const uint32_t v = WALL(wall->gx + x, wall->gy + y);
            float *o = soft + 4 * (y / 14 * (gw / 14 + 1) + x / 14);
            for (k = 0; k < 3; k++) { grain[3 * (y * gw + x) + k] = (float)(v >> (16 - 8 * k) & 255u); o[k] += grain[3 * (y * gw + x) + k]; }
            o[3] += 1;
        }
    for (y = 0; y < gh; y++)
        for (x = 0; x < gw; x++) {
            const float *o = soft + 4 * (y / 14 * (gw / 14 + 1) + x / 14);
            for (k = 0; k < 3; k++) grain[3 * (y * gw + x) + k] -= o[k] / o[3];
        }
    for (y = wall->y0; y < wall->y1; y++)
        for (x = wall->frame ? 88 : wall->x0; x < (wall->frame ? 304 : wall->x1); x++) {
            const int in = x < wall->x1, ox = x - wall->x, oy = y - wall->y;
            const float *i = c[0] + 4 * ((y - y0) * w[0] + x - x0);
            int gx = (x - wall->x0) % (2 * gw), gy = (y - wall->y0) % (2 * gh), v[3], best = 0, d, near;
            const uint8_t *q = ox >= 0 && oy >= 0 && ox < wall->w && oy < wall->h ? over + 4 * (oy * wall->w + ox) : NULL;
            if (!in && (y < 90 || y >= 256 || x < 281)) continue;
            if (gx >= gw) gx = 2 * gw - 1 - gx;
            if (gy >= gh) gy = 2 * gh - 1 - gy;
            for (k = 0; k < 3; k++) {
                float a = i[k] + (in ? grain[3 * (gy * gw + gx) + k] : 0);
                if (q) a += ((float)q[k] - a) * (float)q[3] / 255.f;
                v[k] = a < 0 ? 0 : a > 255 ? 255 : (int)(a + .5f);
            }
            near = v[0] >> 3 << 10 | v[1] >> 3 << 5 | v[2] >> 3;
            if (!near5[32768 + near]) {
                for (k = 0, d = 1 << 30; k < 256; k++) {
                    const int r = (int)(pal[k] >> 16 & 255u) - v[0], g = (int)(pal[k] >> 8 & 255u) - v[1], b = (int)(pal[k] & 255u) - v[2], e = 2 * r * r + 4 * g * g + b * b;
                    if (e < d) { d = e; best = k; }
                }
                near5[near] = (uint8_t)best;
                near5[32768 + near] = 1;
            }
            tex[gpu_hd_wall_at((uint32_t)x, (uint32_t)y)] = near5[near];
        }
    fprintf(stderr, "[HD] the Vita on a loading screen: %u ms\n", (unsigned)(gpu_hd_ms() - t0));
#undef WALL
out:
    for (l = 0; l <= LEVELS; l++) free(c[l]);
    free(grain); free(soft); free(near5); free(wall);
}

/* A texture that has settled: asks for its picture if the pack has one. */
static void gpu_hd_want(GpuTex *e, const Texture *t)
{
    uint32_t d = (t->color & 0xFFu) << 24 | (t->width & 0xFFFu) << 12 | (t->height & 0xFFFu), k;
    e->hd_wait = 0;
    if (t->cube || t->width > 4095 || t->height > 4095 || (t->color == 0x0B && !t->palette))
        return;
#if !defined(__vita__)
    if (s_hd_dump && !d3d8_format_dxt_block_bytes(t->color) && t->width >= 16 && t->height >= 16) {
        char path[512];
        FILE *f;
        snprintf(path, sizeof path, "%s/%08X_%ux%u_f%02X.rgba", s_hd_dump, gpu_hd_key(t), t->width, t->height, t->color);
        if ((f = fopen(path, "rb")))
            fclose(f);
        else if ((f = fopen(path, "wb"))) {
            gpu_tb_bind(GL_TEXTURE_2D, e->tex);
            gpu_tex_upload(t, GL_TEXTURE_2D, 0);       /* (decodes it again, into s_decode) */
            fwrite(s_decode, 4, (size_t)t->width * t->height, f);
            fclose(f);
        }
    }
#endif
    if (s_hd_n <= 0 || s_dxt_broken)
        return;
    for (k = (d * 2654435761u) >> 22; s_hd_dims[k] != d && d != (0x06u << 24 | 512u << 12 | 512u); k = (k + 1) & 1023u)
        if (!s_hd_dims[k])
            return;
    pthread_mutex_lock(&s_hd_lock);
    for (k = 0; k < HD_QUEUE && s_hd_jobs[k].state != HD_FREE; k++) { }
    if (k < HD_QUEUE) {
        HdJob *j = &s_hd_jobs[k];
        memset(j, 0, sizeof *j);
        j->t = *t;
        j->slot = (uint32_t)(e - s_texs);
        j->serial = e->hd_req = ++s_hd_serial;
        j->at = gpu_hd_ms();
        j->one = !e->hd && e->mips <= 1;
        j->state = HD_ASKED;
        s_hd_waiting++;
        s_hd_looked++;
        pthread_cond_signal(&s_hd_wake);
    } else
        e->hd_wait = 1;                            /* (all in use: asked again at the next check) */
    pthread_mutex_unlock(&s_hd_lock);
}

/* A picture of the pack into its texture. Returns its bytes. */
static uint32_t gpu_hd_put(GpuTex *e, const HdEnt *n, const uint8_t *data)
{
    const GLenum ifmt = n->fmt == 0x0C ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
    const uint32_t block = n->fmt == 0x0C ? 8 : 16;
    // A picture the title has at one size only (kits, shoes) is read at that size however far it is: the pack's smaller levels
    // would be softer than the game's own
    const int one = !e->hd && e->mips <= 1;
    uint32_t w = n->w, h = n->h, off = 0, lv;
    gpu_tb_active(0);
    gpu_tb_bind(GL_TEXTURE_2D, e->tex);
    for (lv = 0; lv < n->levels; lv++) {
        const uint32_t sz = ((w + 3) / 4) * ((h + 3) / 4) * block;
        if (off + sz > n->size || (one && w < e->w))
            break;
        glCompressedTexImage2D(GL_TEXTURE_2D, (GLint)lv, ifmt, (GLsizei)w, (GLsizei)h, 0, (GLsizei)sz, data + off);
        off += sz;
        w >>= 1; h >>= 1;
    }
#if !defined(__vita__)
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)lv - 1);
#endif
    e->mips = lv;
    e->params = 0;
    e->amin = n->amin;
    e->hd = 1;
    e->hd_kb = (uint16_t)((off + 1023) >> 10);
    return off;
}

/* A texture just uploaded: the pictures that stand for another thing than the game's (the Vita for the Xbox pad, its buttons)
 * are read here and now, or the game's own would be seen for some frames. */
static void gpu_hd_at_once(GpuTex *e, const Texture *t)
{
    const uint32_t d = (t->color & 0xFFu) << 24 | (t->width & 0xFFFu) << 12 | (t->height & 0xFFFu);
    const HdEnt *n;
    uint8_t *data;
    int k;
    e->hd_new = 0;
    if (!s_hd_now || s_dxt_broken || t->cube || (t->color == 0x0B && !t->palette))
        return;
    for (k = 0; s_hd_now_dims[k] != d; k++)
        if (k == 15 || !s_hd_now_dims[k])
            return;
    n = gpu_hd_find(gpu_hd_key(t), d);
    if (!n || !(n->flags & 2) || !(data = gpu_hd_read(s_hd_now, n)))
        return;
    e->hd_wait = 0;
    gpu_hd_put(e, n, data);
    s_hd_loaded++;
    free(data);
}

/* Once a frame: the next step of the pictures that have arrived. */
static void gpu_hd_poll(void)
{
    int i;
    if (s_hd_n > 0) gpu_hd_warm_step();
    else if (__atomic_load_n(&s_warm_asked, __ATOMIC_ACQUIRE)) {   // (no HD pictures: only the meshes)
        vc_forget();
        gpu_rt_forget();
        __atomic_store_n(&s_warm_asked, 0, __ATOMIC_RELEASE);
    }
    if (s_hd_n <= 0 || !s_hd_waiting)
        i = HD_QUEUE;
    else
        i = 0;
    for (; i < HD_QUEUE; i++) {
        HdJob *j = &s_hd_jobs[i];
        const int state = __atomic_load_n(&j->state, __ATOMIC_ACQUIRE);
        GpuTex *e = &s_texs[j->slot];
        static uint32_t asked, left;                    /* (asking vitaGL goes through its whole heap: once a frame) */
        int wanted;
        if (state != HD_READ && state != HD_READY) continue;
        wanted = j->warm || (e->tex && e->hd_req == j->serial);      /* (else the texture went or changed meanwhile) */
        if (state == HD_READY && j->warm) {
            pthread_mutex_lock(&s_hd_lock);
            j->warm->gpu = j->gpu;
            j->warm->levels = j->levels;
            j->warm->state = 2;
            s_hd_waiting--;
            if (!--s_warm_flying && s_warm_next == s_warm_n)
                fprintf(stderr, "[HD] read ahead in %u ms, %u frames; %u asked for meanwhile\n", gpu_hd_ms() - s_warm_t0, s_gpu_frame - s_warm_frame, s_warm_used);
            j->state = HD_FREE;
            pthread_cond_signal(&s_hd_wake);        // (a texture may be waiting for it)
            pthread_mutex_unlock(&s_hd_lock);
            continue;
        }
        if (state == HD_READ) {
            /* (below 6 MB free the game's own picture stays: a match's render targets come first) */
            int room;
            if (asked != s_gpu_frame) { asked = s_gpu_frame; left = (uint32_t)(vglMemFree(VGL_MEM_RAM) + vglMemFree(VGL_MEM_VRAM)); }
            room = left >= (6u << 20) + j->ent->size;
            if (wanted && j->data && j->levels && room) {
                j->state = HD_BUSY;
                left -= j->size;
                glq_call(gpu_hd_room, j);
                continue;
            }
            if (!j->data) s_hd_failed++;
            else if (wanted && !room && !j->warm) s_hd_nomem++;
            pthread_mutex_lock(&s_hd_lock);
            if (j->warm) { j->warm->state = 3; s_warm_flying--; }
            if (j->data) s_hd_done_bytes -= j->ent->size;
            free(j->data);
            j->data = NULL;
            s_hd_waiting--;
            j->state = HD_FREE;
            pthread_cond_signal(&s_hd_wake);
            pthread_mutex_unlock(&s_hd_lock);
            continue;
        }
        j->tex = wanted ? e->tex : 0;
        if (wanted) {
            e->mips = j->levels;
            e->params = 0;
            e->amin = j->ent->amin;
            e->hd = 1;
            e->hd_kb = (uint16_t)((j->size + 1023) >> 10);
            e->hd_ent = j->ent;
            s_hd_loaded++;
            s_tex_new++;
            if (gpu_hd_ms() - j->at > s_hd_late) s_hd_late = gpu_hd_ms() - j->at;
        }
        j->state = HD_BUSY;
        glq_call(gpu_hd_adopt, j);
    }
    if (s_hd_n <= 0)
        return;
    {   /* every ten seconds: what the textures drawn in those ten seconds take, and what the pack's ones would without it */
        static uint32_t next, last;
        if ((int32_t)(s_gpu_frame - next) >= 0) {
            uint32_t all = 0, hd = 0, was = 0, n = 0, nhd = 0;
            int i;
            next = s_gpu_frame + 600;
            for (i = 0; i < s_ntexs; i++) {
                const GpuTex *c = &s_texs[i];
                uint32_t b = d3d8_format_dxt_block_bytes(c->fmt), kb;
                if (!c->tex || s_gpu_frame - c->last_frame > 600) continue;
                kb = (b ? ((c->w + 3) / 4) * ((c->h + 3) / 4) * b * (c->mips > 1 ? 4 : 3) / 3 : c->w * c->h * 4u) * (c->cube ? 6u : 1u) >> 10;
                n++;
                if (c->hd) { nhd++; hd += c->hd_kb; was += kb; all += c->hd_kb; }
                else all += kb;
            }
            if (s_hd_loaded + s_hd_looked != last)
            {
#if defined(__vita__)
                fprintf(stderr, "[HD] free on the GPU: %u KB of main memory, %u KB of video memory, %u KB contiguous\n", (unsigned)(vglMemFree(VGL_MEM_RAM) >> 10),
                (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 10), (unsigned)(vglMemFree(VGL_MEM_PHYCONT) >> 10));
#endif
        fprintf(stderr, "[HD] %u looked up, %u in the pack, %u loaded, %u failed, %u without memory; in use %u of %u textures from the pack: %u KB (%u KB as the game's), all in use %u KB\n",
                        s_hd_looked, s_hd_found, s_hd_loaded, s_hd_failed, s_hd_nomem, nhd, n, hd, was, all);
        fprintf(stderr, "[HD] at %u ms: %u KB read in %u ms, unpacked in %u ms; %u waiting, the longest wait %u ms\n", gpu_hd_ms(), s_hd_kb_read, s_hd_ms_read, s_hd_ms_unpack,
                        s_hd_waiting, s_hd_late);
                s_hd_kb_read = s_hd_ms_read = s_hd_ms_unpack = s_hd_late = 0;
            }
            last = s_hd_loaded + s_hd_looked;
        }
    }
}

static GLenum gpu_wrap(uint32_t m)
{
    switch (m) {
    case 1:  return GL_REPEAT;
    case 2:  return GL_MIRRORED_REPEAT;
    default: return GL_CLAMP_TO_EDGE;
    }
}

/* Texture for stage st, bound to unit st. Returns 1 if it is a cube map. */

/* The first textures of each format the title uses, drawn into the self-test
 * target as soon as they are uploaded and compared texel by texel with what
 * the CPU decodes (RECOMP_GPU_TEXCHECK=<n> per format, default 3 on the Vita
 * when the self-test runs, 0 = off). A format the GPU path gets wrong shows
 * up as "[GPU] texcheck ... differ" in the log. */
static void gpu_tex_check(int st, const Texture *t)
{
    static int per = -2, seen[64], lines;
    static const float tri[6] = { -1, -1, 3, -1, -1, 3 };
    static const float uv[3][4] = { { 0, 0, 0, 0 }, { 2, 0, 0, 0 }, { 0, 2, 0, 0 } };
    uint8_t got[16 * 16 * 4];
    uint32_t w = t->width, h = t->height, fmt = t->color & 63, bad = 0, firstbad = 0xFFFFFFFFu;
    uint32_t want_first = 0;
    int dxt, px, py;
    GLuint fbo = s_cur_fbo;
    if (per == -2) {
        const char *e = getenv("RECOMP_GPU_TEXCHECK");
        /* every hardware run so far: 0 differ; each check is a GPU sync
         * (glReadPixels) in the first minutes of play -- off in release */
#if defined(DAH2_RELEASE) || defined(RECOMP_RELEASE)
        per = e ? atoi(e) : 0;
#else
        per = e ? atoi(e) : 3;
#endif
    }
    if (per <= 0 || !s_st_fbo || t->cube || !w || !h || w > 4096 || h > 4096 || seen[fmt] >= per)
        return;
    seen[fmt]++;
    dxt = d3d8_format_dxt_block_bytes(t->color) && !getenv("RECOMP_GPU_NO_DXT") && !getenv("RECOMP_TEX_DUMP");
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, s_st_fbo);
    glViewport(0, 0, 16, 16);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(s_st_ptex);
    glUniform1i(glGetUniformLocation(s_st_ptex, "u_tex"), st);
    gpu_selftest_px(s_st_ptex, tri, uv, GL_FLOAT, 4, GL_FALSE, 16, got, 1);
    for (py = 0; py < 16; py++)
        for (px = 0; px < 16; px++) {
            const uint8_t *g = &got[(py * 16 + px) * 4];
            float fu = (px + 0.5f) / 16.0f * (float)w, fv = (py + 0.5f) / 16.0f * (float)h;
            int ok = 0, k;
            uint32_t want = 0;
            for (k = 0; k < 4 && !ok; k++) {       /* either texel next to a boundary */
                int tx = (int)(fu + ((k & 1) ? 0.25f : -0.25f)), ty = (int)(fv + ((k & 2) ? 0.25f : -0.25f)), c;
                if (tx < 0) tx = 0;
                if (ty < 0) ty = 0;
                if (tx >= (int)w) tx = (int)w - 1;
                if (ty >= (int)h) ty = (int)h - 1;
                if (dxt) {
                    Texture tt = *t;
                    uint32_t argb = 0;
                    tt.addr_u = tt.addr_v = 1;
                    sample_tex(&tt, 0, (uint32_t)tx, (uint32_t)ty, &argb);
                    want = (argb & 0xFF00FF00u) | ((argb >> 16) & 0xFFu) | ((argb & 0xFFu) << 16);
                } else
                    want = s_decode[(size_t)ty * w + (size_t)tx];
                ok = 1;
                for (c = 0; c < 4; c++)
                    if (abs((int)g[c] - (int)((want >> (8 * c)) & 0xFF)) > 12) ok = 0;
            }
            if (!ok) {
                if (!bad) { firstbad = (uint32_t)(py * 16 + px); want_first = want; }
                bad++;
            }
        }
    if (dxt && bad > 64 && !s_dxt_broken) {
        s_dxt_broken = 1;
        fprintf(stderr, "[GPU] DXT texture %08X came out wrong: DXT is decoded on the CPU from now on\n", t->offset);
    }
    if (lines++ < 160) {
        if (bad) {
            const uint8_t *g = &got[firstbad * 4];
            fprintf(stderr, "[GPU] texcheck fmt %02X %ux%u at %08X: %u/256 differ (e.g. got %u %u %u %u, want %u %u %u %u)\n",
                    t->color, w, h, t->offset, bad, g[0], g[1], g[2], g[3], want_first & 0xFF,
                    (want_first >> 8) & 0xFF, (want_first >> 16) & 0xFF, want_first >> 24);
        } else
            fprintf(stderr, "[GPU] texcheck fmt %02X %ux%u at %08X: ok\n", t->color, w, h, t->offset);
    }
    if (dxt && s_dxt_broken)                /* this one again, decoded */
        gpu_tex_upload(t, GL_TEXTURE_2D, 0);
    {   /* back to the title's target and state */
        int vx = s_gls.vx, vy = s_gls.vy, vw = s_gls.vw, vh = s_gls.vh;
        int sc = s_gls.scis, sx = s_gls.sx, sy = s_gls.sy, sw = s_gls.sw, sh = s_gls.sh;
        if (fbo != 0xFFFFFFFFu) glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        gpu_state_forget();
        s_cur_prog = s_st_ptex;
        if (vw >= 0) gpu_viewport(vx, vy, vw, vh);
        if (sc == 0 || sc == 1) gpu_scissor(sc, sx, sy, sw, sh);
    }
}

static int gpu_bind_tex(int st, float scale[2])
{
    const Texture *t = &s_gpu.texs[st];
    GpuRT *rt;
    GpuTex *e = NULL;
    int i, swz = tex_size_from_format(t->color);
    uint32_t mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
    GLenum filt = (mag == 2 || min == 2 || min == 4 || min == 6) ? GL_LINEAR : GL_NEAREST;

    gpu_tb_active(st);
    scale[0] = scale[1] = 1.0f;
    s_stage_amin[st & 3] = 0;
    if (!t->valid || !t->offset || s_expt_mode == 1) {
        gpu_tb_bind(GL_TEXTURE_2D, s_white_tex);
        s_stage_amin[st & 3] = 255;
        return 0;
    }
    /* A surface the GPU rendered: sample it where it is. Read through a
     * format with no alpha (X8R8G8B8, R5G6B5, X1R5G5B5) the sampler returns
     * alpha 1, whatever the surface's alpha bytes hold; the GL texture keeps
     * real alpha, so the shader is told to override it (u_ts[st].z). The
     * title screen copies its frame through LIN_X8R8G8B8 with an alpha
     * test: with the frame's own alpha, every place a subtractive smoke
     * sprite had cleared it was dropped -- the black blocks over the
     * explosion. */
    rt = gpu_rt_alias(gpu_rt_find(t->offset));
    if (rt && rt->tex && s_cl_due.rt == rt && s_cur_fbo != rt->fbo) {      // (read by another target before anything was drawn into it)
        const GLuint was = s_cur_fbo;
        glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
        gpu_clear_due(rt);
        glBindFramebuffer(GL_FRAMEBUFFER, was);
        s_cur_fbo = was;
        if (s_rt_bound && s_rt_bound->fbo == was) rs_view(s_rt_bound);
    }
    if (rt && rt->tex) {
        uint32_t c = t->color;
        rt->last_read = s_gpu_frame;
        if (c == 0x07 || c == 0x1E || c == 0x05 || c == 0x11 || c == 0x03 || c == 0x1C) {
            scale[2] = 1.0f;
            s_stage_amin[st & 3] = 255;
        }
        gpu_tb_bind(GL_TEXTURE_2D, rt->tex);
        if (swz) { scale[0] = (float)t->width * rs_fx(rt); scale[1] = (float)t->height * rs_fy(rt); }
        else     { scale[0] = rs_fx(rt); scale[1] = rs_fy(rt); }
        // fifastreet: the wide back buffer read by its own name (the glow, the blur of the replays) comes with coordinates of its whole
        // width, 0 to 1280, not of the picture's 640: the glow and the blur came out squeezed into the left half, the rest black.
        // FIFS_WIDEREAD=0: as before
        if (rt->lw < rt->w && (int)t->width >= rt->w && rt == gpu_rt_find(t->offset)) {
            static int on = -1;
            if (on < 0) { const char *e = getenv("FIFS_WIDEREAD"); on = !(e && e[0] == '0'); }
            if (on) scale[0] *= (float)rt->lw / (float)rt->w;
        }
        {   // fifastreet: FIFS_RTNEAR=1 reads the frame without filtering when the title copies it to the screen; =2 says what is read
            static int near = -1;
            if (near < 0) { const char *e = getenv("FIFS_RTNEAR"); near = e ? atoi(e) : 0; }
            if (near > 1) {
                static uint32_t seen[16];
                static int n;
                int i;
                const uint32_t k = t->offset ^ (uint32_t)filt << 28 ^ s_gpu.color_offset * 31u;
                for (i = 0; i < n && seen[i] != k; i++) { }
                if (i == n && n < 16) {
                    seen[n++] = k;
                    fprintf(stderr, "[RTTEX] stage %d reads target %08X %dx%d (stored %dx%d) format %02X %s, %s, into %08X\n", st, t->offset, rt->w, rt->h,
                            rt->tw, rt->th, c, filt == GL_LINEAR ? "filtered" : "unfiltered", swz ? "normalised" : "in texels", s_gpu.color_offset);
                }
            }
            if ((near & 1) && rs_screen(rt->w)) filt = GL_NEAREST;
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
        return 0;
    }
    if (!swz) { scale[0] = 1.0f / (float)(t->width ? t->width : 1); scale[1] = 1.0f / (float)(t->height ? t->height : 1); }
    /* A direct-mapped index in front of the list: hundreds of textures and
     * hundreds of draws a frame made the linear search a real cost. A slot
     * that went stale (its entry was reused) fails the match and falls back. */
    {
        static int16_t slot[4096];
        // fifastreet: the pitch register says something only of the linear formats. The title leaves another value in it when the
        // match begins: all of its textures were taken for new ones there, uploaded again (350 ms) and their HD pictures read again
        const uint32_t pitch = tex_size_from_format(t->color) ? 0 : t->pitch;
        uint32_t sk = ((t->offset >> 8) ^ (t->offset >> 20) ^ t->color * 31u ^ t->width) & 4095u;
        int si = slot[sk] - 1;
#define GPU_TEX_MATCH(c) ((c)->va == t->offset && (c)->fmt == t->color && (c)->w == t->width \
            && (c)->h == t->height && (c)->pitch == pitch && (c)->palette == (t->color == 0x0B ? t->palette : 0) \
            && (c)->cube == (uint32_t)t->cube)
        if (si >= 0 && si < s_ntexs && GPU_TEX_MATCH(&s_texs[si]))
            e = &s_texs[si];
        else
            for (i = 0; i < s_ntexs; i++)
                if (GPU_TEX_MATCH(&s_texs[i])) {
                    e = &s_texs[i];
                    slot[sk] = (int16_t)(i + 1);
                    break;
                }
#undef GPU_TEX_MATCH
    }
    /* Whether the texture's memory changed: sampled once a frame -- a few
     * hundred cache misses per texture on the Vita. One that has stayed the
     * same for a while is looked at every fourth frame instead (staggered),
     * and goes back to every frame as soon as it is seen to change. */
    if (e && e->checked_frame != s_gpu_frame
        && (e->stable < 16 || e->fmt == 0x24 || chk_tex_due(e, t))) {
        // fifastreet: one that has stayed the same for long gets a quarter of the samples three times out of four
        const int quick = e->stable >= 32 && e->quick_ok && g_fifs_draw && ((s_gpu_frame >> 2) & 3u) && !(e->fmt == 0x0B && g_fifs_text_hash);
        uint32_t h = quick ? gpu_tex_hash_of(t, 4) : gpu_tex_hash(t);
        e->checked_frame = s_gpu_frame;
        if (quick && h != e->quick) {
            h = gpu_tex_hash(t);
            if (h == e->hash) e->quick_ok = 0;
        } else if (quick)
            h = e->hash;
        if (h == e->hash) {
            if (e->stable >= 31 && !e->quick_ok) { e->quick = gpu_tex_hash_of(t, 4); e->quick_ok = 1; }
            if (e->stable < 255) e->stable++;
            if (e->hd_wait && e->stable >= 6) { LT_BEGIN(t0); gpu_hd_want(e, t); LT_END(t0, LT_KEY); }   // fifastreet: (a video holds a frame for 2 to 4)
        } else {
            e->stable = 0;
            e->quick_ok = 0;
            e->hash = h;
            if (e->hd) {    // fifastreet: the HD picture's size and levels are not the game's: a new texture
                glDeleteTextures(1, &e->tex);
                gpu_tb_forget();
                glGenTextures(1, &e->tex);
                e->hd = 0; e->hd_ent = NULL; e->mips = 0; e->params = 0;
            }
            e->hd_req = 0;
            e->hd_wait = e->hd_new = s_hd_n > 0 || s_hd_dump;
            gpu_tb_bind(t->cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, e->tex);
            if (t->cube) {
                uint32_t f, stride = tex_face_stride(t);
                for (f = 0; f < 6; f++)
                    gpu_tex_upload(t, GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, f * stride);
            } else
                { LT_BEGIN(t0); gpu_hd_sheet(t); gpu_hd_wall(t); gpu_tex_upload(t, GL_TEXTURE_2D, 0); LT_END(t0, LT_UP); e->t2 = s_up_t2; }
            if (!t->cube && s_up_levels != e->mips) {
                e->mips = s_up_levels;
                e->params = 0;                 /* the min filter depends on it */
            }
            e->amin = t->cube ? 0 : s_up_amin;
        }
    }
    if (!e) {
        for (i = 0; s_ntexs_free && i < s_ntexs; i++)
            if (!s_texs[i].tex) { e = &s_texs[i]; s_ntexs_free--; break; }
        if (e)
            ;
        else if (s_ntexs < GPU_MAX_TEX)
            e = &s_texs[s_ntexs++];
        else {
            int oldest = 0;
            for (i = 1; i < s_ntexs; i++)
                if (s_texs[i].last_frame < s_texs[oldest].last_frame) oldest = i;
            e = &s_texs[oldest];
            { glDeleteTextures(1, &e->tex); gpu_tb_forget(); }
        }
        memset(e, 0, sizeof *e);
        e->va = t->offset; e->fmt = t->color; e->w = t->width; e->h = t->height;
        e->pitch = tex_size_from_format(t->color) ? 0 : t->pitch; e->palette = t->color == 0x0B ? t->palette : 0; /* the register keeps its last value */ e->cube = (uint32_t)t->cube;
        e->hash = gpu_tex_hash(t);
        e->checked_frame = s_gpu_frame;
        glGenTextures(1, &e->tex);
        gpu_tb_bind(t->cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, e->tex);
        if (s_lt_on && s_gpu_draws > 5000) {     // fifastreet: is it a copy of one that is there?
            static int said;
            int same = -1;
            for (i = 0; i < s_ntexs; i++)
                if (&s_texs[i] != e && s_texs[i].tex && s_texs[i].hash == e->hash && s_texs[i].w == e->w && s_texs[i].h == e->h && s_texs[i].fmt == e->fmt) { same = i; break; }
            if (said++ < 600) fprintf(stderr, "[NEWTEX] f%u %08X %ux%u f%02X levels %u hash %08X%s last %u\n", s_gpu_frame, t->offset, t->width, t->height, t->color, t->levels, e->hash,
                                      same < 0 ? "" : " SAME", same < 0 ? 0 : s_gpu_frame - s_texs[same].last_frame);
        }
        if (t->cube) {
            uint32_t f, stride = tex_face_stride(t);
            static int shown;
            if (shown++ < 8)
                fprintf(stderr, "[GPU] cube map %ux%u fmt %02X at %08X\n", t->width, t->height, t->color, t->offset);
            for (f = 0; f < 6; f++)
                gpu_tex_upload(t, GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, f * stride);
        } else {
            { LT_BEGIN(t0); gpu_hd_sheet(t); gpu_hd_wall(t); gpu_tex_upload(t, GL_TEXTURE_2D, 0); LT_END(t0, LT_UP); e->t2 = s_up_t2; }
            e->mips = s_up_levels;
            e->amin = s_up_amin;
            gpu_tex_check(st, t);     /* leaves e->params at 0: filters are set below */
            if (s_hd_n < 0) gpu_hd_open();     // fifastreet
            e->hd_wait = e->hd_new = s_hd_n > 0 || s_hd_dump;
        }
    }
    if (e->hd_new) { LT_BEGIN(t0); gpu_hd_at_once(e, t); LT_END(t0, LT_ONCE); }     // fifastreet
    e->last_frame = s_gpu_frame;
    s_stage_amin[st & 3] = e->amin;
    {
        GLenum tgt = t->cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
        // fifastreet: the title reads its menu pictures and text without filtering, one texel a pixel at 640x480; at
        // 960x544 that repeats texels and leaves jagged edges. FIFS_POINT=1: as the title asks
        static int point = -1;
        if (point < 0) { const char *p = getenv("FIFS_POINT"); point = p && p[0] == '1'; }
        if (!point) filt = GL_LINEAR;
        GLenum minf = filt;
        if (e->mips > 1 && min >= 3 && min <= 6) {
            /* NV2A 3-6: nearest/linear within a level, nearest/linear between
             * levels. Between-level blending doubles the texture reads; the
             * Vita takes the nearest level instead. */
#if defined(__vita__)
            minf = (min == 3 || min == 5) ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_NEAREST;
            if (min == 6) {        /* build 132: the title's trilinear kept when the SGX has the time (gpu_trilinear) */
                s_tri_binds++;
                if (gpu_trilinear()) minf = GL_LINEAR_MIPMAP_LINEAR;
            }
#else
            static const GLenum mm[4] = { GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_NEAREST,
                                          GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR_MIPMAP_LINEAR };
            minf = mm[min - 3];
#endif
        }
        else if (e->hd && e->mips > 1 && filt == GL_LINEAR)   // fifastreet: twice the texels and no smaller levels shimmers
            minf = GL_LINEAR_MIPMAP_NEAREST;
        uint32_t params = 0x80000000u | (filt == GL_LINEAR ? 1u : 0u) | ((uint32_t)(minf != filt) << 8) | (min << 9)
                        | (uint32_t)(minf == GL_LINEAR_MIPMAP_LINEAR || minf == GL_NEAREST_MIPMAP_LINEAR) << 20 | (uint32_t)(e->hd != 0) << 21
                        | (t->cube ? 0u : ((t->addr_u & 7u) << 1) | ((t->addr_v & 7u) << 4));
        gpu_tb_bind(tgt, e->tex);
        if (e->params != params) {
            e->params = params;
            glTexParameteri(tgt, GL_TEXTURE_MIN_FILTER, minf);
            glTexParameteri(tgt, GL_TEXTURE_MAG_FILTER, filt);
#if defined(__vita__)
            {   // fifastreet: FIFS_LOD_BIAS=<eighths of a level> (default -4), the smaller levels taken later (negative) or sooner: the
                // pitch and the walls keep their detail further away, at the price of some shimmer
                // A picture of the pack has two more levels than the title's: FIFS_LOD_BIAS_HD (default -8, one level) keeps the grain
                // that its smaller levels lose (seen on the console: at -4 the pitch was smoother with the pack than without)
                static int bias = 0x7FFF, bias_hd;
                if (bias == 0x7FFF) {
                    const char *b = getenv("FIFS_LOD_BIAS"), *h = getenv("FIFS_LOD_BIAS_HD");
                    bias = b ? atoi(b) : -4; if (bias < -16) bias = -16; if (bias > 16) bias = 16;
                    bias_hd = h ? atoi(h) : b ? bias : -8; if (bias_hd < -16) bias_hd = -16; if (bias_hd > 16) bias_hd = 16;
                }
                if (minf != filt && (e->hd ? bias_hd : bias)) glTexParameteri(tgt, GL_TEXTURE_LOD_BIAS, e->hd ? bias_hd : bias);
            }
#endif
            if (t->cube) {
                glTexParameteri(tgt, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(tgt, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            } else {
                glTexParameteri(tgt, GL_TEXTURE_WRAP_S, gpu_wrap(t->addr_u));
                glTexParameteri(tgt, GL_TEXTURE_WRAP_T, gpu_wrap(t->addr_v));
            }
        }
    }
    return t->cube;
}

/* ---- shaders: register combiners -> GLSL --------------------------------- */

typedef struct {
    GLint u_vp, u_c0, u_c1, u_fc0, u_fc1, u_fogc, u_aref, u_ts, u_s[4], u_c, u_fogp, u_dbg, u_tsv, u_vdbg;
    float dbg_last;
    /* The values last given to this program. GL keeps uniforms per program,
     * so a value that has not changed is not sent again -- on the Vita every
     * glUniform marks the program's whole uniform block for re-upload. */
    float last[30][4];
    int have;
    uint32_t raw[40];          /* the NV2A state those values were made from */
} GpuLocs;

/* glUseProgram only when it changes: vitaGL re-sends every uniform of the
 * program after one. */
static void gpu_use_program(GLuint prog)
{
    if (prog != s_cur_prog) {
        glUseProgram(prog);
        s_cur_prog = prog;
    }
}

typedef struct {
    uint32_t key[48];
    int nkey;
    GLuint prog, fs;
    uint32_t need; int fs_job;                /* (need: gpu_trim_fs) build 130: fs still compiling on the compiler thread (nv2a_shc.inc) */
    GpuLocs l;
} GpuProg;
struct GpuVsh;
static int gpu_shc_ready(struct GpuVsh *v, GpuProg *f);

static void pw_locs(GLuint prog, GpuLocs *l); static void gpu_get_locs(GLuint prog, GpuLocs *l)
{
    int st;
    l->u_vp = glGetUniformLocation(prog, "u_vp");
    l->u_c0 = glGetUniformLocation(prog, "u_c0");
    l->u_c1 = glGetUniformLocation(prog, "u_c1");
    l->u_fc0 = glGetUniformLocation(prog, "u_fc0");
    l->u_fc1 = glGetUniformLocation(prog, "u_fc1");
    l->u_fogc = glGetUniformLocation(prog, "u_fogc");
    l->u_aref = glGetUniformLocation(prog, "u_aref");
    l->u_ts = glGetUniformLocation(prog, "u_ts");
    l->u_tsv = glGetUniformLocation(prog, "u_tsv");
    l->u_c = glGetUniformLocation(prog, "c");
    l->u_fogp = glGetUniformLocation(prog, "u_fogp");
    l->u_dbg = glGetUniformLocation(prog, "u_dbg");
    l->u_vdbg = glGetUniformLocation(prog, "u_vdbg");
    l->dbg_last = -1.0f;
    for (st = 0; st < 4; st++) {
        char nm[8];
        snprintf(nm, sizeof nm, "u_s%d", st);
        l->u_s[st] = glGetUniformLocation(prog, nm);
    }
    gpu_use_program(prog);
    for (st = 0; st < 4; st++)
        if (l->u_s[st] >= 0) glUniform1i(l->u_s[st], st);
}
static GpuProg s_progs[GPU_MAX_PROG];
#define GPU_PROG_HT 2048
static int16_t s_prog_ht[GPU_PROG_HT];   /* index + 1 into s_progs, by key hash */
static int s_nprogs;

static const char *k_vs =
    "attribute vec4 a_pos; attribute vec4 a_d0; attribute vec4 a_d1; attribute float a_fog;\n"
    "attribute vec4 a_t0; attribute vec4 a_t1; attribute vec4 a_t2; attribute vec4 a_t3;\n"
    "uniform vec4 u_vp; uniform vec4 u_tsv[4];\n"
    "varying vec4 v_d0; varying vec4 v_d1; varying float v_fog;\n"
    "varying vec4 v_t0; varying vec4 v_t1; varying vec4 v_t2; varying vec4 v_t3;\n"
    "void main() {\n"
    "  float w = a_pos.w;\n"
    "  gl_Position = vec4((a_pos.x * u_vp.x - 1.0) * w, (a_pos.y * u_vp.y - 1.0) * w,\n"
    "                     (a_pos.z * u_vp.z * 2.0 - 1.0) * w, w);\n"
    "  v_d0 = a_d0; v_d1 = a_d1; v_fog = a_fog;\n"
    "  v_t0 = vec4(a_t0.xy*u_tsv[0].xy, a_t0.zw); v_t1 = vec4(a_t1.xy*u_tsv[1].xy, a_t1.zw);\n"
    "  v_t2 = vec4(a_t2.xy*u_tsv[2].xy, a_t2.zw); v_t3 = vec4(a_t3.xy*u_tsv[3].xy, a_t3.zw);\n"
    "}\n";

typedef struct { char *p; size_t n, cap; } Sb; static int gpu_trim_on(void); static GLuint gpu_trim_fs(Sb *b, GpuProg *p), gpu_trim_kvs(GpuProg *p), gpu_vs_for(struct GpuVsh *v, GpuProg *f); static void gpu_vsh_pick(struct GpuVsh *v, uint32_t need);   // fifastreet: at the end of the file, so that the line numbers GCC's counts go by stay as they were
static void sb_add(Sb *b, const char *fmt, ...)
{
    va_list ap;
    int k;
    if (!b->p) { b->cap = 16384; b->p = (char *)malloc(b->cap); b->n = 0; b->p[0] = 0; }
    for (;;) {
        va_start(ap, fmt);
        k = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
        va_end(ap);
        if (k >= 0 && (size_t)k < b->cap - b->n) { b->n += (size_t)k; return; }
        b->cap *= 2;
        b->p = (char *)realloc(b->p, b->cap);
    }
}

static const char *k_rn[16] = { "R0","R1","R2","R3","R4","R5","R6","R7",
                                "R8","R9","R10","R11","R12","R13","R14","R15" };

/* map_in, as an expression over x */
static void sb_map_in(Sb *b, const char *x, uint32_t byte, int vec3)
{
    const char *z = vec3 ? "vec3(0.0)" : "0.0";
    const char *one = vec3 ? "vec3(1.0)" : "1.0";
    switch ((byte >> 5) & 7) {
    case 0: sb_add(b, "max(%s,%s)", x, z); break;
    case 1: sb_add(b, "(%s-clamp(%s,0.0,1.0))", one, x); break;
    case 2: sb_add(b, "(2.0*max(%s,%s)-%s)", x, z, one); break;
    case 3: sb_add(b, "(-2.0*max(%s,%s)+%s)", x, z, one); break;
    case 4: sb_add(b, "(max(%s,%s)-0.5)", x, z); break;
    case 5: sb_add(b, "(-max(%s,%s)+0.5)", x, z); break;
    case 6: sb_add(b, "(%s)", x); break;
    default: sb_add(b, "(-(%s))", x); break;
    }
}

static void sb_rgb(Sb *b, uint32_t byte)
{
    char x[24];
    snprintf(x, sizeof x, (byte & 0x10) ? "vec3(%s.a)" : "%s.rgb", k_rn[byte & 0xF]);
    sb_map_in(b, x, byte, 1);
}

static void sb_alpha(Sb *b, uint32_t byte)
{
    char x[24];
    snprintf(x, sizeof x, (byte & 0x10) ? "%s.a" : "%s.b", k_rn[byte & 0xF]);
    sb_map_in(b, x, byte, 0);
}

static void sb_map_out(Sb *b, const char *x, uint32_t mapping)
{
    switch (mapping) {
    case 0x08: sb_add(b, "clamp(%s-0.5,-1.0,1.0)", x); break;
    case 0x10: sb_add(b, "clamp(%s*2.0,-1.0,1.0)", x); break;
    case 0x18: sb_add(b, "clamp((%s-0.5)*2.0,-1.0,1.0)", x); break;
    case 0x20: sb_add(b, "clamp(%s*4.0,-1.0,1.0)", x); break;
    case 0x30: sb_add(b, "clamp(%s*0.5,-1.0,1.0)", x); break;
    default:   sb_add(b, "clamp(%s,-1.0,1.0)", x); break;
    }
}

static int s_fetch;     // fifastreet: this draw's first texture is the colour already there
// The blend's constant colour, which the Vita's chip does not have: the shader writes it as its alpha and the factors become those of
// the source's alpha. For a grey (or the constant's alpha), with no factor and no alpha test that needs the real one. The glow of the sunny
// venues is ONE and the constant: vitaGL refused it and left the blend of the draw before. FIFS_KBLEND=0: as before
static int s_kblend, s_kb_sf, s_kb_df;
// A constant that is a colour (Brazil's 0.88 0.85 0.75) takes two draws: what is there times the constant (s_kblend 2: the shader gives the
// constant, ZERO and the source's colour), then the draw itself added to it. gpu_draw_program goes round again for them
static int s_kb_pass, s_kb_swap;       // (s_kb_swap: in a target of its own, gpu_glow_swap: s_kblend 4)
static struct { GpuRT *rt; GLuint tex, fbo, depth; int tw, th; GLuint a_tex, a_fbo, a_depth; int on; } s_gs;
static int gpu_glow_swap(GpuRT *rt);
static void gpu_glow_under(GpuRT *rt);
static GLenum gpu_stencil_op(uint32_t v);
static int gpu_kb_two(void)
{
    static int on = -1;
    const uint32_t c = s_gpu.blend_color, sf = s_gpu.blend_sfactor;
    if (!s_gpu.blend_enable || s_gpu.blend_dfactor != 0x8001 || !(sf == 1 || (sf >= 0x300 && sf <= 0x303)) || s_sv_alias) return 0;
    if ((c & 0xFF) == (c >> 8 & 0xFF) && (c & 0xFF) == (c >> 16 & 0xFF) && sf != 0x302 && sf != 0x303) return 0;   // a grey: one draw does
    if ((s_gpu.blend_equation && s_gpu.blend_equation != 0x8006) || s_gpu.alpha_test || s_gpu.depth_mask) return 0;
    if (s_gpu.stencil_enable && (gpu_stencil_op(s_gpu.stencil_fail) != GL_KEEP || gpu_stencil_op(s_gpu.stencil_zfail) != GL_KEEP
                                 || gpu_stencil_op(s_gpu.stencil_zpass) != GL_KEEP)) return 0;
    if (on < 0) { const char *e = getenv("FIFS_KBLEND"); on = !(e && e[0] == '0'); }
    return on;
}
static uint32_t s_kb_c;
static void gpu_const_blend(void)
{
    static int on = -1;
    const uint32_t sf = s_gpu.blend_sfactor, df = s_gpu.blend_dfactor, c = s_gpu.blend_color;
    const int ks = sf - 0x8001u < 4u, kd = df - 0x8001u < 4u;
    s_kblend = 0;
    if (s_kb_swap) { s_kb_c = c; s_kblend = 4; return; }
    if (s_kb_pass) {
        s_kb_c = c;
        s_kblend = s_kb_pass == 1 ? 2 : 3;
        s_kb_sf = s_kb_pass == 1 ? GL_ZERO : (int)sf;
        s_kb_df = s_kb_pass == 1 ? GL_SRC_COLOR : GL_ONE;
        return;
    }
    if ((!ks && !kd) || !s_gpu.blend_enable || s_sv_alias) return;
    if (on < 0) { const char *e = getenv("FIFS_KBLEND"); on = !(e && e[0] == '0'); }
    if (!on || (s_gpu.alpha_test && !s_atest_skip)) return;
    if ((ks && sf < 0x8003u) || (kd && df < 0x8003u)) {
        if ((c & 0xFF) != (c >> 8 & 0xFF) || (c & 0xFF) != (c >> 16 & 0xFF)) return;
        if (((ks && sf >= 0x8003u) || (kd && df >= 0x8003u)) && c >> 24 != (c & 0xFF)) return;
        s_kb_c = c & 0xFF;
    } else
        s_kb_c = c >> 24;
    if (sf == 0x302 || sf == 0x303 || sf == 0x308 || df == 0x302 || df == 0x303) return;
    s_kb_sf = ks ? (sf & 1 ? GL_SRC_ALPHA : GL_ONE_MINUS_SRC_ALPHA) : (int)(sf ? sf : GL_ONE);
    s_kb_df = kd ? (df & 1 ? GL_SRC_ALPHA : GL_ONE_MINUS_SRC_ALPHA) : (int)df;
    s_kblend = 1;
}
// The combiners' program written with what each register can hold in view (0 or 1 for certain, inside [0,1] or [-1,1]), so the limits that
// cannot act are left out: "texture times colour" was coming out with a dozen of them for each pixel. The same picture.
// FIFS_LEAN=0: as before; 1: without what the vertex program says of the diffuse colour (a plain D3DCOLOR is in [0,1])
typedef struct { float lo, hi; int pend; } LnR;       // pend: what the register holds is still to be limited to [-1,1]
static LnR s_ln[16][2];                               // [register][0 rgb, 1 alpha]
static uint8_t s_cur_d0u;                             // this draw's diffuse is a D3DCOLOR passed on
static int gpu_lean(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("FIFS_LEAN"); on = e && e[0] ? atoi(e) : 2; }
    return on;
}
/* A sum that picks one side by the alpha's bits jumps with the last bit of a rounding: those programs stay as they were */
static int gpu_lean_ok(const Nv2aCombiner *rc)
{
    uint32_t i, n = rc->control & 0xFF;
    if (!gpu_lean()) return 0;
    for (i = 0; i < n && i < 8; i++)
        if ((rc->color_ocw[i] >> 14 & 1 && rc->color_ocw[i] >> 8 & 0xF) || (rc->alpha_ocw[i] >> 14 & 1 && rc->alpha_ocw[i] >> 8 & 0xF)) return 0;
    return 1;
}
/* The alpha test against its limit halfway between two levels, worked out once a draw, instead of taking each pixel to 0..255 and
 * rounding it: 4 instructions of 11 in the programs that test. FIFS_ATLIM=0: each pixel */
static int gpu_atlim(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("FIFS_ATLIM"); on = !(e && e[0] == '0'); }
    return on;
}
/* "Not (a >= limit)" costs the Vita's compiler three instructions more than "a < limit": it keeps the case of a that is not a number.
 * Where the alpha comes from textures, constants and a D3DCOLOR it cannot be; the others stay. FIFS_ATLESS=0: all stay */
static uint32_t s_a1; static GpuProg *gpu_prog_a1(int use_rc, int cube_mask); static int gpu_atless(const Nv2aCombiner *rc)
{
    static int on = -1;
    int i;
    if (on < 0) { const char *e = getenv("FIFS_ATLESS"); on = !(e && e[0] == '0'); }
    if (!on || !s_cur_d0u || !s_cur_d1z || (s_gpu.fog_enable && !s_gv_screen)) return 0;
    for (i = 0; i < 4; i++) if (((rc->stage_program >> (i * 5)) & 0x1F) > 3) return 0;
    return 1;
}
/* What is never under 0 only needs its top limited. FIFS_LEANMIN=0: both ends */
static int gpu_leanmin(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("FIFS_LEANMIN"); on = !(e && e[0] == '0'); }
    return on;
}
static LnR ln_r(float lo, float hi) { LnR r = { lo, hi, 0 }; return r; }
static int ln_is(LnR r, float v) { return r.lo == v && r.hi == v; }
static void ln_num(char *o, size_t cap, float v, int vec3) { snprintf(o, cap, vec3 ? "vec3(%.6f)" : "%.6f", v); }
/* A combiner's input: its expression in o, its range back */
static LnR ln_in(char *o, size_t cap, uint32_t byte, int vec3)
{
    const int r = byte & 0xF, al = (byte >> 4) & 1, m = (byte >> 5) & 7;
    LnR x = s_ln[r][al];
    char s[32], p[64];
    const char *one = vec3 ? "vec3(1.0)" : "1.0";
    if (vec3) snprintf(s, sizeof s, al ? "vec3(%s.a)" : "%s.rgb", k_rn[r]);
    else snprintf(s, sizeof s, al ? "%s.a" : "%s.b", k_rn[r]);
    if (m < 6) {                                      /* the ones that start at 0 */
        const float hi = m == 1 && x.hi > 1.0f ? 1.0f : x.hi, lo = x.lo < 0.0f ? 0.0f : x.lo;
        if ((x.pend || (m == 1 && x.hi > 1.0f)) && x.lo >= 0.0f && gpu_leanmin()) snprintf(p, sizeof p, vec3 ? "min(%s,vec3(1.0))" : "min(%s,1.0)", s);
        else if (x.pend || (m == 1 && x.hi > 1.0f)) snprintf(p, sizeof p, "clamp(%s,0.0,1.0)", s);
        else if (x.lo < 0.0f) snprintf(p, sizeof p, vec3 ? "max(%s,vec3(0.0))" : "max(%s,0.0)", s);
        else snprintf(p, sizeof p, "%s", s);
        x.lo = lo; x.hi = hi < 0.0f ? 0.0f : hi; x.pend = 0;
        if (x.lo > x.hi) x.lo = x.hi;
        if (x.lo == x.hi) ln_num(p, sizeof p, x.lo, vec3);
        switch (m) {
        case 0: snprintf(o, cap, "%s", p); return x;
        case 1: snprintf(o, cap, "(%s-%s)", one, p); x = ln_r(1.0f - x.hi, 1.0f - x.lo); break;
        case 2: snprintf(o, cap, "(2.0*%s-%s)", p, one); x = ln_r(2.0f * x.lo - 1.0f, 2.0f * x.hi - 1.0f); break;
        case 3: snprintf(o, cap, "(-2.0*%s+%s)", p, one); x = ln_r(1.0f - 2.0f * x.hi, 1.0f - 2.0f * x.lo); break;
        case 4: snprintf(o, cap, "(%s-0.5)", p); x = ln_r(x.lo - 0.5f, x.hi - 0.5f); break;
        default: snprintf(o, cap, "(-%s+0.5)", p); x = ln_r(0.5f - x.hi, 0.5f - x.lo); break;
        }
    } else {
        if (x.pend) snprintf(p, sizeof p, "clamp(%s,-1.0,1.0)", s);
        else snprintf(p, sizeof p, "%s", s);
        x.pend = 0;
        if (m == 6) snprintf(o, cap, "(%s)", p);
        else { snprintf(o, cap, "(-(%s))", p); x = ln_r(-x.hi, -x.lo); }
    }
    if (x.lo == x.hi) ln_num(o, cap, x.lo, vec3);
    return x;
}
/* a*b, or their dot product */
static LnR ln_mul(char *o, size_t cap, const char *a, LnR ra, const char *b, LnR rb, int dot, int vec3)
{
    float c[4]; LnR r; int i;
    c[0] = ra.lo * rb.lo; c[1] = ra.lo * rb.hi; c[2] = ra.hi * rb.lo; c[3] = ra.hi * rb.hi;
    if (ln_is(ra, 0.0f) || ln_is(rb, 0.0f)) { ln_num(o, cap, 0.0f, vec3); return ln_r(0.0f, 0.0f); }
    r = ln_r(c[0], c[0]);
    for (i = 1; i < 4; i++) { if (c[i] < r.lo) r.lo = c[i]; if (c[i] > r.hi) r.hi = c[i]; }
    if (dot) { r.lo *= 3.0f; r.hi *= 3.0f; snprintf(o, cap, "vec3(dot(%s,%s))", a, b); }
    else if (ln_is(ra, 1.0f)) snprintf(o, cap, "%s", b);
    else if (ln_is(rb, 1.0f)) snprintf(o, cap, "%s", a);
    else snprintf(o, cap, "%s*%s", a, b);
    return r;
}
static LnR ln_add(char *o, size_t cap, const char *a, LnR ra, const char *b, LnR rb)
{
    if (ln_is(rb, 0.0f)) { snprintf(o, cap, "%s", a); return ra; }
    else if (ln_is(ra, 0.0f)) { snprintf(o, cap, "%s", b); return rb; }
    else snprintf(o, cap, "%s + %s", a, b);
    return ln_r(ra.lo + rb.lo, ra.hi + rb.hi);
}
/* The output mapping; the limits to [-1,1] wait for whoever reads it (pend) */
static LnR ln_out(char *o, size_t cap, const char *x, LnR r, uint32_t map, int vec3)
{
    if (ln_is(r, 0.0f) && map != 0x08 && map != 0x18) { ln_num(o, cap, 0.0f, vec3); return r; }
    switch (map) {
    case 0x08: snprintf(o, cap, "%s-0.5", x); r.lo -= 0.5f; r.hi -= 0.5f; break;
    case 0x10: snprintf(o, cap, "(%s)*2.0", x); r.lo *= 2.0f; r.hi *= 2.0f; break;
    case 0x18: snprintf(o, cap, "((%s)-0.5)*2.0", x); r.lo = r.lo * 2.0f - 1.0f; r.hi = r.hi * 2.0f - 1.0f; break;
    case 0x20: snprintf(o, cap, "(%s)*4.0", x); r.lo *= 4.0f; r.hi *= 4.0f; break;
    case 0x30: snprintf(o, cap, "(%s)*0.5", x); r.lo *= 0.5f; r.hi *= 0.5f; break;
    default:   snprintf(o, cap, "%s", x); break;
    }
    r.pend = r.lo < -1.0f || r.hi > 1.0f;
    if (r.pend) {
        if (r.lo < -1.0f) r.lo = -1.0f; if (r.hi > 1.0f) r.hi = 1.0f;
        if (r.lo > 1.0f) r.lo = 1.0f; if (r.hi < -1.0f) r.hi = -1.0f;
        if (r.lo == r.hi) { ln_num(o, cap, r.lo, vec3); r.pend = 0; }
    }
    return r;
}
/* What the registers hold after the texture stages (the generator has written them) */
static void ln_begin(const Nv2aCombiner *rc)
{
    int i;
    for (i = 0; i < 16; i++) s_ln[i][0] = s_ln[i][1] = ln_r(0.0f, 0.0f);
    s_ln[1][0] = s_ln[1][1] = s_ln[2][0] = s_ln[2][1] = s_ln[3][0] = s_ln[3][1] = ln_r(0.0f, 1.0f);
    if (!s_gpu.fog_enable || s_gv_screen) s_ln[3][1] = ln_r(1.0f, 1.0f);
    s_ln[4][0] = s_ln[4][1] = s_cur_d0u && gpu_lean() > 1 ? ln_r(0.0f, 1.0f) : ln_r(-1e9f, 1e9f);
    if (s_cur_d1z) s_ln[5][1] = ln_r(1.0f, 1.0f);
    else s_ln[5][0] = s_ln[5][1] = ln_r(-1e9f, 1e9f);
    for (i = 0; i < 4; i++) {
        const uint32_t mode = (rc->stage_program >> (i * 5)) & 0x1F;
        if (mode == 0) s_ln[8 + i][1] = ln_r(1.0f, 1.0f);
        else if (mode != 5) s_ln[8 + i][0] = s_ln[8 + i][1] = ln_r(0.0f, 1.0f);
        if ((mode >= 1 && mode <= 3) && (s_aone >> i & 1)) s_ln[8 + i][1] = ln_r(1.0f, 1.0f);
    }
    s_ln[12][1] = (rc->stage_program & 0x1F) ? s_ln[8][1] : ln_r(1.0f, 1.0f);
}
static void ln_stage(Sb *b, uint32_t icw, uint32_t ocw, uint32_t aicw, uint32_t aocw, uint32_t flags, uint32_t s)
{
    const uint32_t fl = ocw >> 12, afl = aocw >> 12;
    const uint32_t rab = (ocw >> 4) & 0xF, rcd = ocw & 0xF, rms = (ocw >> 8) & 0xF;
    const uint32_t qab = (aocw >> 4) & 0xF, qcd = aocw & 0xF, qms = (aocw >> 8) & 0xF;
    char in[4][112], p[2][256], sum[560], out[600];
    LnR r[4], rp[2], o3[3], oa[3];
    int i;
    s_ln[1][0] = s_ln[1][1] = s_ln[2][0] = s_ln[2][1] = ln_r(0.0f, 1.0f); if (s_a1 >> s & 1) s_ln[1][1] = ln_r(1.0f, 1.0f);
    sb_add(b, "  { R1 = u_c0[%u]; R2 = u_c1[%u];\n", (flags & 0x010) ? s : 0, (flags & 0x100) ? s : 0);
    for (i = 0; i < 4; i++) r[i] = ln_in(in[i], sizeof in[i], icw >> (24 - 8 * i) & 0xFF, 1);
    rp[0] = ln_mul(p[0], sizeof p[0], in[0], r[0], in[1], r[1], fl & 2, 1);
    rp[1] = ln_mul(p[1], sizeof p[1], in[2], r[2], in[3], r[3], fl & 1, 1);
    if (rab) { o3[0] = ln_out(out, sizeof out, p[0], rp[0], fl & 0x38, 1); sb_add(b, "    vec3 ab = %s;\n", out); }
    if (rcd) { o3[1] = ln_out(out, sizeof out, p[1], rp[1], fl & 0x38, 1); sb_add(b, "    vec3 cd = %s;\n", out); }
    if (rms) { const LnR t = ln_add(sum, sizeof sum, p[0], rp[0], p[1], rp[1]);
               o3[2] = ln_out(out, sizeof out, sum, t, fl & 0x38, 1); sb_add(b, "    vec3 ms = %s;\n", out); }
    for (i = 0; i < 4; i++) r[i] = ln_in(in[i], sizeof in[i], aicw >> (24 - 8 * i) & 0xFF, 0);
    rp[0] = ln_mul(p[0], sizeof p[0], in[0], r[0], in[1], r[1], 0, 0);
    rp[1] = ln_mul(p[1], sizeof p[1], in[2], r[2], in[3], r[3], 0, 0);
    if (qab) { oa[0] = ln_out(out, sizeof out, p[0], rp[0], afl & 0x38, 0); sb_add(b, "    float aab = %s;\n", out); }
    if (qcd) { oa[1] = ln_out(out, sizeof out, p[1], rp[1], afl & 0x38, 0); sb_add(b, "    float acd = %s;\n", out); }
    if (qms) { const LnR t = ln_add(sum, sizeof sum, p[0], rp[0], p[1], rp[1]);
               oa[2] = ln_out(out, sizeof out, sum, t, afl & 0x38, 0); sb_add(b, "    float ams = %s;\n", out); }
#define LN_SET(reg, a, name, rr) do { sb_add(b, "    %s.%s = %s;\n", k_rn[reg], (a) ? "a" : "rgb", name); s_ln[reg][a] = rr; } while (0)
    if (rab) { LN_SET(rab, 0, "ab", o3[0]); if (fl & 0x80) LN_SET(rab, 1, "ab.b", o3[0]); }
    if (rcd) { LN_SET(rcd, 0, "cd", o3[1]); if (fl & 0x40) LN_SET(rcd, 1, "cd.b", o3[1]); }
    if (rms) LN_SET(rms, 0, "ms", o3[2]);
    if (qab) LN_SET(qab, 1, "aab", oa[0]);
    if (qcd) LN_SET(qcd, 1, "acd", oa[1]);
    if (qms) LN_SET(qms, 1, "ams", oa[2]);
#undef LN_SET
    sb_add(b, "    R0 = vec4(0.0); }\n");
    s_ln[0][0] = s_ln[0][1] = ln_r(0.0f, 0.0f);
}
/* A register as it is (the final combiner's sum) */
static LnR ln_raw(char *o, size_t cap, int r, int inv)
{
    LnR x = s_ln[r][0];
    char s[48];
    snprintf(s, sizeof s, x.pend ? "clamp(%s.rgb,-1.0,1.0)" : "%s.rgb", k_rn[r]);
    x.pend = 0;
    if (inv) { snprintf(o, cap, "(vec3(1.0)-%s)", s); x = ln_r(1.0f - x.hi, 1.0f - x.lo); }
    else snprintf(o, cap, "%s", s);
    if (x.lo == x.hi) ln_num(o, cap, x.lo, 1);
    return x;
}
static void ln_final(Sb *b, uint32_t f0, uint32_t f1)
{
    const uint32_t ff = f1 & 0xFF;
    char in[4][112], p[2][256], sum[560], ia[128];
    LnR r[4], rp[2], t, u;
    int i;
    s_ln[1][0] = s_ln[1][1] = s_ln[2][0] = s_ln[2][1] = ln_r(0.0f, 1.0f);
    sb_add(b, "  R1 = u_fc0; R2 = u_fc1;\n  { ");
    r[0] = ln_raw(in[0], sizeof in[0], 5, ff & 0x40);
    r[1] = ln_raw(in[1], sizeof in[1], 12, ff & 0x20);
    t = ln_add(sum, sizeof sum, in[0], r[0], in[1], r[1]);
    if ((ff & 0x80) && (t.lo < 0.0f || t.hi > 1.0f)) {
        sb_add(b, "R14 = vec4(clamp(%s,0.0,1.0), 0.0);\n", sum);
        t.lo = t.lo < 0.0f ? 0.0f : t.lo > 1.0f ? 1.0f : t.lo; t.hi = t.hi > 1.0f ? 1.0f : t.hi < 0.0f ? 0.0f : t.hi;
    } else
        sb_add(b, "R14 = vec4(%s, 0.0);\n", sum);
    s_ln[14][0] = t; s_ln[14][1] = ln_r(0.0f, 0.0f);
    for (i = 0; i < 2; i++) r[i] = ln_in(in[i], sizeof in[i], f1 >> (24 - 8 * i) & 0xFF, 1);
    s_ln[15][0] = ln_mul(sum, sizeof sum, in[0], r[0], in[1], r[1], 0, 1); s_ln[15][1] = ln_r(0.0f, 0.0f);
    sb_add(b, "    R15 = vec4(%s, 0.0);\n", sum);
    for (i = 0; i < 4; i++) r[i] = ln_in(in[i], sizeof in[i], f0 >> (24 - 8 * i) & 0xFF, 1);
    if (ln_is(r[0], 0.0f)) { snprintf(ia, sizeof ia, "vec3(1.0)"); u = ln_r(1.0f, 1.0f); }
    else { snprintf(ia, sizeof ia, "(vec3(1.0)-%s)", in[0]); u = ln_r(1.0f - r[0].hi, 1.0f - r[0].lo); }
    rp[0] = ln_mul(p[0], sizeof p[0], in[2], r[2], ia, u, 0, 1);              /* C*(1-A) */
    rp[1] = ln_mul(p[1], sizeof p[1], in[1], r[1], in[0], r[0], 0, 1);        /* B*A */
    if (ln_is(rp[0], 0.0f) && ln_is(rp[1], 0.0f)) { snprintf(sum, sizeof sum, "%s", in[3]); t = r[3]; }
    else {
        t = ln_add(sum, sizeof sum, p[0], rp[0], p[1], rp[1]);
        if (!ln_is(r[3], 0.0f)) { char k[560]; snprintf(k, sizeof k, "%s", sum); snprintf(sum, sizeof sum, "%s + %.430s", in[3], k); }
        /* a blend of two that are in [0,1] by a third that is too stays there */
        if (r[0].lo >= 0.0f && r[0].hi <= 1.0f && r[1].lo >= 0.0f && r[1].hi <= 1.0f && r[2].lo >= 0.0f && r[2].hi <= 1.0f) t = ln_r(0.0f, 1.0f);
        t.lo += r[3].lo; t.hi += r[3].hi;
    }
    r[0] = ln_in(in[0], sizeof in[0], f1 >> 8 & 0xFF, 0);
    sb_add(b, "    R12 = vec4(%s, %s); }\n", sum, in[0]);
    s_ln[12][0] = t; s_ln[12][1] = r[0];
}
static void ln_end(Sb *b)
{
    const LnR c = s_ln[12][0], a = s_ln[12][1];
    const int cc = c.pend || c.lo < 0.0f || c.hi > 1.0f, ca = a.pend || a.lo < 0.0f || a.hi > 1.0f;
    if (cc && ca) sb_add(b, "  vec4 o = clamp(R12, 0.0, 1.0);\n");
    else if (cc) sb_add(b, "  vec4 o = vec4(clamp(R12.rgb, 0.0, 1.0), R12.a);\n");
    else if (ca) sb_add(b, "  vec4 o = vec4(R12.rgb, clamp(R12.a, 0.0, 1.0));\n");
    else sb_add(b, "  vec4 o = R12;\n");
}
static GpuProg *gpu_prog_for(int use_rc, int cube_mask)
{
    uint32_t key[48];
    int nk = 0, i, st, lean = 0;
    const Nv2aCombiner *rc = &s_gpu.rc;
    GpuProg *p;
    Sb b = {0};

    uint32_t direct;
    gpu_tc_flags();
    /* stages whose coordinates arrive with w = 1 (the vertex program never writes oTn.w): sampled
     * as they come (s_tdirect). Only known for vertex programs (s_cur_tw, set by gpu_draw_program). */
    direct = (s_tdirect && s_cur_tw != 0xFF) ? (~(uint32_t)s_cur_tw & 0xFu) & ~(uint32_t)cube_mask : 0u;
    key[nk++] = (uint32_t)use_rc | (uint32_t)cube_mask << 4 | (uint32_t)s_gv_screen << 8 | direct << 12
              | (uint32_t)s_tsv << 16 | (uint32_t)s_aone << 20 | (uint32_t)s_cur_d1z << 24
              | (uint32_t)(!s_gpu.fog_enable || s_gv_screen) << 25 | (uint32_t)s_fetch << 26 | (uint32_t)(s_kblend == 3 ? 0 : s_kblend) << 27;
    if (s_kblend == 4) key[nk++] = (uint32_t)s_gs.tw << 16 | (uint32_t)s_gs.th;
    if (gpu_lean() && s_cur_d0u) key[0] |= 1u << 30; if (s_a1) key[0] |= 1u << 31;
    key[nk++] = ((s_gpu.alpha_test && !s_atest_skip) ? (0x100u | (s_gpu.alpha_func & 0xFF)) : 0)
              | ((s_expt_mode == 2 || s_expt_mode == 3) ? (uint32_t)s_expt_mode << 12 : 0u);
    if (use_rc) {
        uint32_t n = rc->control & 0xFF;
        if (n > 8) n = 8;
        if (s_a1) key[nk++] = s_a1; key[nk++] = rc->control;
        key[nk++] = rc->stage_program;
        key[nk++] = s_gpu.clip_plane_mode;
        key[nk++] = rc->final0;
        key[nk++] = rc->final1;
        for (i = 0; i < (int)n; i++) {
            key[nk++] = rc->color_icw[i]; key[nk++] = rc->color_ocw[i];
            key[nk++] = rc->alpha_icw[i]; key[nk++] = rc->alpha_ocw[i];
        }
    } else {
        key[nk++] = s_gpu.texs[0].valid;
    }
    /* build 100: the same key as the draw before (combiners unchanged in ~90% of draws, desktop
     * RECOMP_STATE_SURVEY): its program, without the hash and the probe */
    {
        static uint32_t lkey[48];
        static int lnk;
        static GpuProg *lp;
        if (lp && lnk == nk && gpu_weq(lkey, key, (size_t)nk * 4)) {
            p = lp;
            return p;
        }
        p = NULL;
        {
            /* Looked up by a hash of the key: a linear search compared the key with
             * every program made so far, for every draw. */
            uint32_t h = 2166136261u, slot;
            for (i = 0; i < nk; i++) { h = (h ^ key[i]) * 16777619u; h ^= h >> 15; }
            slot = h & (GPU_PROG_HT - 1);
            while (s_prog_ht[slot]) {
                GpuProg *q = &s_progs[s_prog_ht[slot] - 1];
                if (q->nkey == nk && gpu_weq(q->key, key, (size_t)nk * 4)) { p = q; break; }
                slot = (slot + 1) & (GPU_PROG_HT - 1);
            }
        }
        if (p) {
            memcpy(lkey, key, (size_t)nk * 4); lnk = nk; lp = p;
            return p;
        }
        lp = NULL;
    }
    {
        uint32_t h = 2166136261u, slot;
        for (i = 0; i < nk; i++) { h = (h ^ key[i]) * 16777619u; h ^= h >> 15; }
        slot = h & (GPU_PROG_HT - 1);
        while (s_prog_ht[slot]) {
            GpuProg *q = &s_progs[s_prog_ht[slot] - 1];
            if (q->nkey == nk && gpu_weq(q->key, key, (size_t)nk * 4))
                return q;
            slot = (slot + 1) & (GPU_PROG_HT - 1);
        }
        if (s_nprogs >= GPU_MAX_PROG)
            return &s_progs[0];
        s_prog_ht[slot] = (int16_t)(s_nprogs + 1);
    }
    snprintf(s_dump_tag, sizeof s_dump_tag, "prog%d", s_nprogs);

    sb_add(&b, "uniform fvec4 u_c0[8]; uniform fvec4 u_c1[8]; uniform fvec4 u_fc0; uniform fvec4 u_fc1;\n"
               "uniform fvec4 u_fogc; uniform ffloat u_aref; uniform fvec4 u_ts[4];\n");
    if (s_dbg_period < 0) {
        const char *e = getenv("RECOMP_GPU_DBGVIEW");
        s_dbg_period = e ? atoi(e) : 0;
    }
    if (s_dbg_period > 0)
        sb_add(&b, "uniform ffloat u_dbg;\n");
    for (st = 0; st < 4; st++)
        sb_add(&b, "uniform %s u_s%d;\n", (cube_mask >> st) & 1 ? "samplerCube" : "sampler2D", st);
    sb_add(&b, "varying vec4 v_d0; varying vec4 v_d1; varying float v_fog;\n"
               "varying fvec4 v_t0; varying fvec4 v_t1; varying fvec4 v_t2; varying fvec4 v_t3;\n"
               "void main() {\n"
               "  vec4 R0=vec4(0.0),R1=vec4(0.0),R2=vec4(0.0),R3,R4=v_d0,R5=%s,R6=vec4(0.0),R7=vec4(0.0);\n"
               "  vec4 R8,R9,R10,R11,R12=vec4(0.0),R13=vec4(0.0),R14=vec4(0.0),R15=vec4(0.0);\n"
               "  fvec4 tc[4]; tc[0]=v_t0; tc[1]=v_t1; tc[2]=v_t2; tc[3]=v_t3;\n"
               "  R3 = vec4(u_fogc.rgb, %s);\n",
               /* build 127: the specular colour the vertex program never writes, and the fog factor when fog is
                * off (the vertex shaders give exactly 1 then), as constants: the final combiner's sum and fog
                * blend fold away */
               s_cur_d1z ? "vec4(0.0,0.0,0.0,1.0)" : "v_d1",
               (!s_gpu.fog_enable || s_gv_screen) ? "1.0" : "v_fog");
    if (!use_rc) {
        if (s_gpu.texs[0].valid && (direct & 1))
            sb_add(&b, "  vec4 o = texture2D(u_s0, v_t0.xy);\n"
                       "  %so = v_d0 * o;\n", (s_aone & 1u) ? "o.a = 1.0; " : "");
        else if (s_gpu.texs[0].valid)
            sb_add(&b, "  vec4 o = texture2D(u_s0, (v_t0.xy/(v_t0.w!=0.0?v_t0.w:1.0))%s);\n"
                       "  %so = v_d0 * o;\n", s_tsv ? "" : "*u_ts[0].xy", (s_aone & 1u) ? "o.a = 1.0; " : "");
        else
            sb_add(&b, "  vec4 o = v_d0;\n");
    } else {
        uint32_t n = rc->control & 0xFF, flags = rc->control >> 8, s;
        if (n > 8) n = 8;
        /* texture stages */
        for (st = 0; st < 4; st++) {
            uint32_t mode = (rc->stage_program >> (st * 5)) & 0x1F;
            switch (mode) {
            case 0:
                sb_add(&b, "  R%d = vec4(0.0,0.0,0.0,1.0);\n", 8 + st);
                break;
            case 1: case 2:
                if (s_fetch && !st)
                    sb_add(&b, "  R8 = vec4(gl_LastColor.rgb, 1.0);\n");
                else if ((cube_mask >> st) & 1)
                    sb_add(&b, "  R%d = textureCube(u_s%d, tc[%d].xyz);\n", 8 + st, st, st);
                else if ((direct >> st) & 1)    /* w is 1: a non-dependent read */
                    sb_add(&b, "  R%d = texture2D(u_s%d, v_t%d.xy);%s\n", 8 + st, st, st, AONE(st));
                else if (s_tsv)                 /* scaled in the vertex shader */
                    sb_add(&b, "  R%d = texture2D(u_s%d, tc[%d].xy/(tc[%d].w!=0.0?tc[%d].w:1.0));%s\n",
                           8 + st, st, st, st, st, AONE(st));
                else
                    sb_add(&b, "  R%d = texture2D(u_s%d, (tc[%d].xy/(tc[%d].w!=0.0?tc[%d].w:1.0))*u_ts[%d].xy);%s\n",
                           8 + st, st, st, st, st, st, AONE(st));
                break;
            case 3:
                if ((cube_mask >> st) & 1)
                    sb_add(&b, "  R%d = textureCube(u_s%d, tc[%d].xyz);\n", 8 + st, st, st);
                else if (s_tsv)                 /* no divide: as it arrives, scaled in the vertex shader */
                    sb_add(&b, "  R%d = texture2D(u_s%d, v_t%d.xy);%s\n", 8 + st, st, st, AONE(st));
                else
                    sb_add(&b, "  R%d = texture2D(u_s%d, tc[%d].xy*u_ts[%d].xy);%s\n", 8 + st, st, st, st, AONE(st));
                break;
            case 4:
                sb_add(&b, "  R%d = clamp(tc[%d],0.0,1.0);\n", 8 + st, st);
                break;
            case 5: {
                int j;
                sb_add(&b, "  R%d = vec4(0.0);\n", 8 + st);
                for (j = 0; j < 4; j++) {
                    int ge = (s_gpu.clip_plane_mode >> (st * 4 + j)) & 1;
                    sb_add(&b, "  if (tc[%d][%d] %s 0.0) discard;\n", st, j, ge ? ">=" : "<");
                }
                break;
            }
            case 9:     // fifastreet: DOT_ST, after a DOT_PRODUCT stage: two products of the first texture's colour, as coordinates
                if (st > 1 && ((rc->stage_program >> (st * 5 - 5)) & 0x1F) == 17) {
                    sb_add(&b, "  R%d = texture2D(u_s%d, fvec2(dot(tc[%d].xyz, R8.rgb), dot(tc[%d].xyz, R8.rgb)));\n", 8 + st, st, st - 1, st);
                    break;
                }   // fall through
            default:
                sb_add(&b, "  R%d = vec4(0.0);\n", 8 + st);
                break;
            }
        }
        sb_add(&b, "  R12.a = %s;\n", (rc->stage_program & 0x1F) ? "R8.a" : "1.0");
        lean = gpu_lean_ok(rc);
        if (lean) ln_begin(rc);
        for (s = 0; s < n; s++) {
            uint32_t icw = rc->color_icw[s], ocw = rc->color_ocw[s];
            uint32_t aicw = rc->alpha_icw[s], aocw = rc->alpha_ocw[s];
            uint32_t fl = ocw >> 12, afl = aocw >> 12;
            if (lean) { ln_stage(&b, icw, ocw, aicw, aocw, flags, s); continue; }
            sb_add(&b, "  { R1 = u_c0[%u]; R2 = u_c1[%u];\n",
                   (flags & 0x010) ? s : 0, (flags & 0x100) ? s : 0);
            if (flags & 1)
                sb_add(&b, "    bool mux = R12.a >= 0.5;\n");
            else
                sb_add(&b, "    float muxb = floor(R12.a*255.0); bool mux = muxb - 2.0*floor(muxb*0.5) >= 1.0;\n");
            sb_add(&b, "    vec3 A="); sb_rgb(&b, icw >> 24);
            sb_add(&b, "; vec3 B="); sb_rgb(&b, icw >> 16);
            sb_add(&b, "; vec3 C="); sb_rgb(&b, icw >> 8);
            sb_add(&b, "; vec3 D="); sb_rgb(&b, icw);
            sb_add(&b, ";\n    float aA="); sb_alpha(&b, aicw >> 24);
            sb_add(&b, "; float aB="); sb_alpha(&b, aicw >> 16);
            sb_add(&b, "; float aC="); sb_alpha(&b, aicw >> 8);
            sb_add(&b, "; float aD="); sb_alpha(&b, aicw);
            sb_add(&b, ";\n");
            sb_add(&b, "    vec3 pab = %s; vec3 pcd = %s;\n",
                   (fl & 2) ? "vec3(dot(A,B))" : "A*B", (fl & 1) ? "vec3(dot(C,D))" : "C*D");
            sb_add(&b, "    vec3 psum = %s;\n", (fl & 4) ? "(mux ? pcd : pab)" : "pab + pcd");
            sb_add(&b, "    vec3 ab = "); sb_map_out(&b, "pab", fl & 0x38);
            sb_add(&b, "; vec3 cd = "); sb_map_out(&b, "pcd", fl & 0x38);
            sb_add(&b, "; vec3 ms = "); sb_map_out(&b, "psum", fl & 0x38);
            sb_add(&b, ";\n    float qab = aA*aB, qcd = aC*aD; float qsum = %s;\n",
                   (afl & 4) ? "(mux ? qcd : qab)" : "qab + qcd");
            sb_add(&b, "    float aab = "); sb_map_out(&b, "qab", afl & 0x38);
            sb_add(&b, "; float acd = "); sb_map_out(&b, "qcd", afl & 0x38);
            sb_add(&b, "; float ams = "); sb_map_out(&b, "qsum", afl & 0x38);
            sb_add(&b, ";\n");
            if ((ocw >> 4) & 0xF) {
                sb_add(&b, "    %s.rgb = ab;\n", k_rn[(ocw >> 4) & 0xF]);
                if (fl & 0x80) sb_add(&b, "    %s.a = ab.b;\n", k_rn[(ocw >> 4) & 0xF]);
            }
            if (ocw & 0xF) {
                sb_add(&b, "    %s.rgb = cd;\n", k_rn[ocw & 0xF]);
                if (fl & 0x40) sb_add(&b, "    %s.a = cd.b;\n", k_rn[ocw & 0xF]);
            }
            if ((ocw >> 8) & 0xF)
                sb_add(&b, "    %s.rgb = ms;\n", k_rn[(ocw >> 8) & 0xF]);
            if ((aocw >> 4) & 0xF) sb_add(&b, "    %s.a = aab;\n", k_rn[(aocw >> 4) & 0xF]);
            if (aocw & 0xF)        sb_add(&b, "    %s.a = acd;\n", k_rn[aocw & 0xF]);
            if ((aocw >> 8) & 0xF) sb_add(&b, "    %s.a = ams;\n", k_rn[(aocw >> 8) & 0xF]);
            sb_add(&b, "    R0 = vec4(0.0); }\n");
        }
        if (lean && (rc->final0 || rc->final1)) ln_final(&b, rc->final0, rc->final1);
        else if (rc->final0 || rc->final1) {
            uint32_t f0 = rc->final0, f1 = rc->final1, ff = f1 & 0xFF;
            sb_add(&b, "  R1 = u_fc0; R2 = u_fc1;\n");
            sb_add(&b, "  { vec3 fa = %s; vec3 fb = %s; R14 = vec4(%s, 0.0);\n",
                   (ff & 0x40) ? "vec3(1.0)-R5.rgb" : "R5.rgb",
                   (ff & 0x20) ? "vec3(1.0)-R12.rgb" : "R12.rgb",
                   (ff & 0x80) ? "clamp(fa+fb,0.0,1.0)" : "fa+fb");
            sb_add(&b, "    vec3 E="); sb_rgb(&b, f1 >> 24);
            sb_add(&b, "; vec3 F="); sb_rgb(&b, f1 >> 16);
            sb_add(&b, "; R15 = vec4(E*F, 0.0);\n");
            sb_add(&b, "    vec3 A="); sb_rgb(&b, f0 >> 24);
            sb_add(&b, "; vec3 B="); sb_rgb(&b, f0 >> 16);
            sb_add(&b, "; vec3 C="); sb_rgb(&b, f0 >> 8);
            sb_add(&b, "; vec3 D="); sb_rgb(&b, f0);
            sb_add(&b, ";\n    float G="); sb_alpha(&b, f1 >> 8);
            sb_add(&b, ";\n    R12 = vec4(D + C*(vec3(1.0)-A) + B*A, G); }\n");
        }
        if (lean) ln_end(&b);
        else sb_add(&b, "  vec4 o = clamp(R12, 0.0, 1.0);\n");
    }
    if (s_dbg_period > 0) {
        if ((cube_mask & 1) || !s_gpu.texs[0].valid)
            sb_add(&b, "  vec4 dt = vec4(1.0);\n");
        else
            sb_add(&b, "  vec4 dt = texture2D(u_s0, (v_t0.xy/(v_t0.w!=0.0?v_t0.w:1.0))%s);\n", s_tsv ? "" : "*u_ts[0].xy");
        /* build 121: 7 = texture 1 as sampled (R9), 8 = r1 after the general combiners (R13: the body's
         * env-map term), 9 = the fog factor (R3.a); 6 stays the picture without shadow volumes */
        sb_add(&b, "  if (u_dbg > 0.5 && (u_dbg < 5.5 || u_dbg > 6.5)) {\n"
                   "    if (u_dbg < 1.5) o = vec4(clamp(v_d0.rgb, 0.0, 1.0), 1.0);\n"
                   "    else if (u_dbg < 2.5) o = vec4(vec3(clamp(v_d0.a, 0.0, 1.0)), 1.0);\n"
                   "    else if (u_dbg < 3.5) o = vec4(dt.rgb, 1.0);\n"
                   "    else if (u_dbg < 4.5) o = vec4(vec3(dt.a), 1.0);\n"
                   "    else if (u_dbg < 5.5) o = vec4(fract(v_t0.xy), 0.0, 1.0);\n"
                   "    else if (u_dbg < 7.5) o = vec4(clamp(R9.rgb, 0.0, 1.0), 1.0);\n"
                   "    else if (u_dbg < 8.5) o = vec4(clamp(R13.rgb, 0.0, 1.0), 1.0);\n"
                   "    else o = vec4(vec3(clamp(R3.a, 0.0, 1.0)), 1.0);\n"
                   "  } else {\n");
    }
    if (s_expt_mode == 2) {            /* RECOMP_GPU_EXPT: the plain shader */
        if ((cube_mask & 1) || !s_gpu.texs[0].valid)
            sb_add(&b, "  o = v_d0;\n");
        else
            sb_add(&b, "  o = texture2D(u_s0, v_t0.xy%s) * v_d0;\n", s_tsv ? "" : "*u_ts[0].xy");
    }
    if (s_gpu.alpha_test && !s_atest_skip && s_expt_mode != 2 && s_expt_mode != 3) {
        static const char *ops[8] = { "false", "<", "==", "<=", ">", "!=", ">=", "true" };
        uint32_t f = s_gpu.alpha_func & 7;
        if (f == 0)
            sb_add(&b, "  discard;\n");
        else if (lean && gpu_atlim() && f != 2 && f != 5 && f != 7 && gpu_atless(rc))
            sb_add(&b, "  float lim = (u_aref %s 0.5) * (1.0/255.0);\n  if (o.a %s lim) discard;\n", f == 3 || f == 4 ? "+" : "-", f & 1 ? ">=" : "<");
        else if (gpu_lean() && gpu_atlim() && f != 2 && f != 5 && f != 7)
            sb_add(&b, "  float lim = (u_aref %s 0.5) * (1.0/255.0);\n  if (!(o.a %s lim)) discard;\n", f == 3 || f == 4 ? "+" : "-", f & 1 ? "<" : ">=");
        else if (gpu_lean() && f != 2 && f != 5 && f != 7)    /* floor(x) < n is x < n, floor(x) > n is x >= n + 1 */
            sb_add(&b, "  if (!(ffloat(o.a*255.0+0.5) %s u_aref%s)) discard;\n", f & 1 ? "<" : ">=", f == 3 || f == 4 ? " + 1.0" : "");
        else if (f != 7)
            sb_add(&b, "  if (!(floor(o.a*255.0+0.5) %s u_aref)) discard;\n", ops[f]);
    }
    if (s_dbg_period > 0)
        sb_add(&b, "  }\n");
    if (s_kblend == 1)
        sb_add(&b, "  o.a = u_aref;\n");
    if (s_kblend == 2)
        sb_add(&b, "  o = u_fogc;\n");
    if (s_kblend == 4)
        sb_add(&b, "  o = clamp(o, 0.0, 1.0) + texture2D(u_s3, gl_FragCoord.xy * fvec2(%.9f, %.9f)) * u_c0[7];\n", 1.0 / s_gs.tw, 1.0 / s_gs.th);
    sb_add(&b, "  gl_FragColor = o;\n}\n");

    p = &s_progs[s_nprogs++];
    memset(p, 0, sizeof *p);
    memcpy(p->key, key, (size_t)nk * 4);
    p->nkey = nk;
    p->fs = gpu_trim_fs(&b, p);
    p->prog = 0;               /* the screen-space pairing is linked on first use */
    free(b.p);
    if (s_nprogs % 16 == 1)
        fprintf(stderr, "  [GPU] %d shader programs\n", s_nprogs);
    return p;
}

/* ---- batching ------------------------------------------------------------ */

static void gpu_put_vertex(const Nv2aVshOutput *v)
{
    float *o;
    int k;
    if (s_gv_count >= GPU_MAX_VERTS)
        return;
    o = &s_gv[s_gv_count++ * GPU_VFLOATS];
    for (k = 0; k < 4; k++) o[k] = v->pos[k];
    if (o[3] <= 0.0f) o[3] = 1e-6f;
    for (k = 0; k < 4; k++) o[4 + k] = v->d0[k];
    for (k = 0; k < 4; k++) o[8 + k] = v->d1[k];
    o[12] = s_gv_screen ? 1.0f : fog_factor(v->fog[0]);
    for (k = 0; k < 16; k++) o[13 + k] = (&v->tex[0][0])[k];
}

static void gpu_flush(void);

static void gpu_tri(const Nv2aVshOutput *a, const Nv2aVshOutput *b, const Nv2aVshOutput *c)
{
    if (s_gv_count + 3 > GPU_MAX_VERTS)
        gpu_flush();
    gpu_put_vertex(a);
    gpu_put_vertex(b);
    gpu_put_vertex(c);
    s_gpu.tris_drawn++;
}

/* Everything a draw needs apart from its vertices and vertex shader: the
 * surface, the textures, the fragment program and the fixed-function state. */
static int gpu_atest_never_fails(int use_rc);
static int gpu_blend_is_opaque(int use_rc);

/* Stencil ops for a shadow-volume draw (s_sv_alias): what the blend would
 * have done to the blue byte, per face. [0] front faces, [1] back faces --
 * different when two-sided colour gives them different diffuse colours.
 * s_sv_two: the two differ, so the draw goes out twice (gpu_sv_face). */
static GLenum s_sv_op[2];
static int s_sv_ref[2], s_sv_two;
struct GpuVsh;
static const struct GpuVsh *s_at_vsh;
static int s_cull_mode = -1;           /* RECOMP_GPU_CULL: 0 off, 1 normal, 2 flipped */
static int gpu_sv_blue(const struct GpuVsh *v, int i, float *out);   /* after GpuVsh */

static void gpu_sv_ops(void)
{
    int f;
    for (f = 0; f < 2; f++) {
        float x;
        int b, d;
        int known = gpu_sv_blue(s_at_vsh, f && s_gpu.two_side_light ? 1 : 0, &x);
        s_sv_ref[f] = 0;
        if (!known) {                     /* the usual convention: front +1, back -1 */
            s_sv_op[f] = !s_gpu.two_side_light ? GL_INCR : f ? GL_DECR : GL_INCR;
            continue;
        }
        if (x < 0.0f) x = 0.0f;
        if (x > 1.0f) x = 1.0f;
        b = (int)(x * 255.0f + 0.5f);
        if (!s_gpu.blend_enable) {        /* written as it is */
            s_sv_op[f] = GL_REPLACE;
            s_sv_ref[f] = b;
            continue;
        }
        d = 0;
        if (s_gpu.blend_sfactor == GL_ONE && s_gpu.blend_dfactor == GL_ONE) {
            switch (s_gpu.blend_equation) {
            case 0xF006: d = b - 128; break;           /* FUNC_ADD_SIGNED: src + dst - 0.5 */
            case 0xF005: d = 128 - b; break;           /* REVERSE_SUBTRACT_SIGNED */
            case 0x800B: d = -b; break;                /* REVERSE_SUBTRACT: dst - src */
            case 0x8006: case 0: d = b; break;         /* ADD */
            default: break;
            }
        }
        s_sv_op[f] = d > 0 ? GL_INCR : d < 0 ? GL_DECR : GL_KEEP;
    }
    s_sv_two = s_sv_op[0] != s_sv_op[1] || s_sv_ref[0] != s_sv_ref[1];
}

/* One face set of a two-pass shadow-volume draw: f 0 draws the faces the
 * NV2A calls front, 1 the back ones, each with its own stencil op. Facing
 * is decided the same way as for culling (gpu_prepare). */
static int gpu_sv_face(int f)
{
    int cw = s_gpu.front_face != GL_CCW;
    if (s_gpu.cull_enable) {              /* the title's own culling still applies */
        uint32_t cf = s_gpu.cull_face;
        if (cf == GL_FRONT_AND_BACK || (f == 0 && cf == GL_FRONT) || (f == 1 && cf == GL_BACK))
            return 0;
    }
    if (s_cull_mode != 2) cw = !cw;
    if (f) cw = !cw;
    glEnable(GL_CULL_FACE);
    glFrontFace(cw ? GL_CW : GL_CCW);
    glCullFace(GL_BACK);
    glStencilFunc(GL_ALWAYS, s_sv_ref[f], 0xFF);
    glStencilOp(GL_KEEP, GL_KEEP, s_sv_op[f]);
    s_gls.cull = -1;
    s_gls.sfn = s_gls.sops = -1;
    return 1;
}
/* (build 113: RECOMP_GPU_DBGVIEW mode 6 leaves the shadow volumes out -- no stencil marks, so the darkening
 * quad darkens nothing: whether the shadows are what makes a character dark in the sun) */
#define GPU_SV_DRAW(stmt) do { \
        if (s_sv_alias && s_dbg_period > 0 && s_dbg_mode == 6.0f) break; \
        if (s_sv_two) { if (gpu_sv_face(0)) { stmt; } if (gpu_sv_face(1)) { stmt; } } \
        else { stmt; } } while (0)

static GLenum gpu_stencil_op(uint32_t v)
{
    switch (v) {
    case 0x1E00: case 0: case 0x1E01: case 0x1E02: case 0x1E03:
    case 0x150A: case 0x8507: case 0x8508:
        return (GLenum)v;
    default:
        return GL_KEEP;
    }
}

#if defined(__vita__)
// fifastreet: the front buffer when nothing but copies of the back buffer went into it the last time: it is not bound for
// its clear or for the copy, since going there and back ends the back buffer's scene (~10 ms). NULL: any other surface
static GpuRT *front_idle(void)
{
    static int keep = -1;
    GpuRT *rt;
    if (keep < 0) { const char *e = getenv("FIFS_RESOLVE"); keep = e && e[0] == '1'; }
    if (keep || !s_gpu.color_offset || s_gpu.zeta_offset) return NULL;
    rt = gpu_rt_find(dma_resolve(s_gpu.color_offset));
    if (!rt || !rs_screen(rt->w) || rt->w >= 1024 || !rt->alias_va || s_gpu_frame - rt->alias_frame > 1u || rt->n_draws || rt->n_draws_before)
        return NULL;
    return rt;
}
#endif

// fifastreet: the reference of the alpha test. The title's cut-outs (fences, nets) blend with what is behind and drop
// what is under half opaque: FIFS_AREF=<n> (a test) drops only what is under n, for a softer edge
static inline uint32_t gpu_alpha_ref(void)
{
    static int cap = -1;
    const uint32_t ref = s_gpu.alpha_ref & 0xFF;
    if (cap < 0) { const char *e = getenv("FIFS_AREF"); cap = e ? atoi(e) & 0xFF : 0; }
    if (cap && ref >= 64 && ref > (uint32_t)cap && s_gpu.blend_enable && s_gpu.blend_sfactor == 0x302 && s_gpu.blend_dfactor == 0x303
        && (s_gpu.alpha_func & 7) == 4)
        return (uint32_t)cap;
    return ref;
}

// fifastreet: the glow (Brazil, Cameroon, Amsterdam, Westway) leaves the back buffer for three small targets and comes back to add
// itself and the score. What comes after needs nothing of the scene's depth and stencil, so they are cleared then: vitaGL (gxm.c,
// dah2_ds_modes) neither loads them there nor, once it has seen it, stores them before: 5 MB each way. FIFS_GLOWDS=0: as before
static uint32_t s_st_bits;              // the stencil bits this frame's draws into the back buffer may have set
static uint32_t s_n_glowds;
static void gpu_glow_ds(GpuRT *rt)
{
    static int on = -1;
    const uint32_t df = s_gpu.blend_dfactor;
    if (rt->w < 1024 || !s_gpu.blend_enable || (df != 0x8001 && df != GL_ONE) || !s_gpu.zeta_offset || s_sv_alias
        || (s_gpu.depth_test && s_gpu.depth_func != 0x207) || s_gpu.depth_mask || s_gpu.alpha_test || !s_gpu.texs[0].valid)
        return;
    if (s_gpu.stencil_enable && (s_st_bits & s_gpu.stencil_fmask)) return;
    {   // the picture it adds: one of the small targets
        const GpuRT *from = gpu_rt_find(s_gpu.texs[0].offset);
        if (!from || from->w > 320 || from->last_frame != s_gpu_frame) return;
    }
    if (on < 0) { const char *e = getenv("FIFS_GLOWDS"); on = !(e && e[0] == '0'); }
    if (!on) return;
    s_kb_swap = gpu_glow_swap(rt);
    gpu_scissor(0, 0, 0, 0, 0);
    glDepthMask(GL_TRUE);
    glClearDepthf(1.0f);
    glStencilMask(0xFF);
    glClearStencil(0);
    glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    s_gls.dm = s_gls.swm = -1;
    if (s_kb_swap) gpu_glow_under(rt);
    rs_view(rt);
    if (!s_n_glowds++) fprintf(stderr, "[GPU] f%u the glow's second half of the scene starts without the depth\n", s_gpu_frame);
}

// fifastreet: that second half drawn into another texture of the same size, with one sample: its first draw covers all of it and works
// out "itself + constant x scene" in the shader, the scene read as a texture, so nothing is loaded. From there on that texture is the back
// buffer for whoever reads it, until the next full clear (gpu_clear). FIFS_GLOWSWAP=0: the scene goes on in its own; =2: with the
// samples of the rest
#if defined(__vita__)
extern void *vgl_one_sample_fb;         // (vitaGL's gxm.c)
#endif
static int transform_vertex(uint32_t index, Nv2aVshOutput *out);

static int gpu_glow_covers(const GpuRT *rt)
{
    Nv2aVshOutput o;
    int k, seen = 0;
    if (s_gpu.idx_count != 4 || s_gpu.clip_x || s_gpu.clip_y || (int)s_gpu.clip_w < rt->lw || (int)s_gpu.clip_h < rt->h) return 0;
    for (k = 0; k < 4; k++) {
        if (!transform_vertex(s_idxp[k], &o)) return 0;
        const int l = o.pos[0] <= 1.0f, r = o.pos[0] >= (float)rt->lw - 1.0f, u = o.pos[1] <= 1.0f, d = o.pos[1] >= (float)rt->h - 1.0f;
        if (l + r != 1 || u + d != 1) {
            static int told;
            if (told++ < 4) fprintf(stderr, "[GPU] f%u the glow's corner %d at %.3f %.3f: the scene goes on in its own target\n", s_gpu_frame, k, o.pos[0], o.pos[1]);
            return 0;
        }
        seen |= 1 << (r | d << 1);
    }
    return seen == 15;
}

static void gpu_glow_unswap(GpuRT *rt)
{
    if (!s_gs.on || s_gs.rt != rt) return;
    s_gs.on = 0;
    if (rt->fbo != s_gs.fbo) { s_gs.tex = s_gs.fbo = 0; return; }        // (made again at another size meanwhile)
    if (rt->depth != s_gs.a_depth) { rt->zva = 0; s_rt_epoch++; }
    s_gs.depth = rt->depth;
    rt->tex = s_gs.a_tex; rt->fbo = s_gs.a_fbo; rt->depth = s_gs.a_depth;
}

// The title's quad ends at 639.56 of 640: the last column keeps the scene as it was. A copy goes under it (both opaque: the chip shades
// only what shows)
static void gpu_glow_under(GpuRT *rt)
{
    static const float q[16] = { -1, -1, 0, 0,   1, -1, 1, 0,   -1, 1, 0, 1,   1, 1, 1, 1 };
    static GLuint prog;
    static GLint loc;
    static int tw, th;
    int a;
    if (!prog || tw != rt->tw || th != rt->th) {
        char fs[256];
        tw = rt->tw; th = rt->th;
        snprintf(fs, sizeof fs, "uniform sampler2D u_tex;\nvoid main() { gl_FragColor = texture2D(u_tex, gl_FragCoord.xy * vec2(%.9f, %.9f)); }\n", 1.0 / tw, 1.0 / th);
        prog = gpu_link(gpu_compile(GL_VERTEX_SHADER, k_present_vs), gpu_compile(GL_FRAGMENT_SHADER, fs));
        if (!prog) fprintf(stderr, "[GPU] the copy under the glow does not compile\n");
        loc = prog ? glGetUniformLocation(prog, "u_tex") : -1;
    }
    if (!prog) return;
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    gpu_use_program(prog);
    gpu_tb_active(0);
    gpu_tb_bind(GL_TEXTURE_2D, s_gs.a_tex);
    glUniform1i(loc, 0);
    for (a = 1; a < 8; a++) glDisableVertexAttribArray(a);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, q);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    gpu_state_forget();
}

static int gpu_glow_swap(GpuRT *rt)
{
    static int mode = -1;
    if (mode < 0) { const char *e = getenv("FIFS_GLOWSWAP"); mode = e ? atoi(e) : 0; }
    if (!mode || s_gs.on || s_gpu.blend_dfactor != 0x8001 || s_gpu.blend_sfactor != 1 || !s_gpu.rc_seen
        || (s_gpu.rc.control & 0xFF) > 7 || (s_gpu.rc.stage_program >> 15 & 0x1F) || (s_gpu.blend_equation && s_gpu.blend_equation != 0x8006)
        || s_gpu.color_mask != 0x01010101u || s_gpu.cull_enable || rt->cw != rt->tw || rt->ch != rt->th
        || (s_gpu.stencil_enable && (s_gpu.stencil_func != 0x205 || !(s_gpu.stencil_ref & s_gpu.stencil_fmask & 0xFF)))
        || !gpu_glow_covers(rt))
        return 0;
    if (s_gs.fbo && (s_gs.rt != rt || s_gs.tw != rt->tw || s_gs.th != rt->th)) {
        glDeleteFramebuffers(1, &s_gs.fbo);
        glDeleteTextures(1, &s_gs.tex);
        gpu_tb_forget();
        s_gs.fbo = s_gs.tex = 0;
    }
    s_gs.a_tex = rt->tex; s_gs.a_fbo = rt->fbo; s_gs.a_depth = rt->depth;
    if (!s_gs.fbo) {
        s_gs.rt = rt; s_gs.tw = rt->tw; s_gs.th = rt->th; s_gs.depth = 0;
        glGenTextures(1, &s_gs.tex);
        gpu_tb_bind(GL_TEXTURE_2D, s_gs.tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, rt->tw, rt->th, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &s_gs.fbo);
#if defined(__vita__)
        if (mode != 2) vgl_one_sample_fb = (void *)(uintptr_t)s_gs.fbo;
#endif
        glq_fg_fbo_class(s_gs.fbo, 1);
        glBindFramebuffer(GL_FRAMEBUFFER, s_gs.fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_gs.tex, 0);
        fprintf(stderr, "[GPU] f%u the glow's second half in a texture of its own, %dx%d\n", s_gpu_frame, rt->tw, rt->th);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s_gs.fbo);
    s_cur_fbo = s_gs.fbo;
    if (s_gs.depth != rt->depth) {
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rt->depth);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rt->depth);
        s_gs.depth = rt->depth;
    }
    rt->tex = s_gs.tex; rt->fbo = s_gs.fbo;
    s_gs.on = 1;
    return 1;
}

static GpuRT *gpu_prepare(GpuProg **pp, float ts[4][4])
{
    GpuRT *rt;
    int st, cube_mask = 0, use_rc;
    static int no_rc = -1;
    GPU_T_DECL(tp);

    if (!gpu_ready) gpu_init();
    if (!gpu_ready) return NULL;
    if (no_rc < 0) no_rc = getenv("RECOMP_NO_COMBINERS") != NULL;
    GPU_T_NOW(tp);
    GPU_PH(GPU_PH_SURF);
#if defined(__vita__)
    if (s_gpu.texs[0].valid && (rt = front_idle()) != NULL) {
        GpuRT *from = gpu_rt_find(s_gpu.texs[0].offset);
        if (from && from != rt && from->tex && from->w >= 1024 && from->tw == rt->tw && from->th == rt->th) {
            rt->alias_va = from->va;
            rt->alias_frame = rt->last_frame = s_gpu_frame;
            rt->clear_due = 0;
            from->alias_split = 1;
            return NULL;
        }
    }
#endif
    const uint32_t switches = s_fbo_switches;
    rt = gpu_bind_surface(1);
    GPU_T_ADD(tp, s_t_surf);
    GPU_PH(GPU_PH_TEX);
    if (!rt) return NULL;
    s_kb_swap = 0;
    if (switches != s_fbo_switches && !s_rt_force) gpu_glow_ds(rt);
#if defined(__vita__)
    static uint32_t s_quad_frame = 0xFFFFFFFFu;     // (FIFS_PASSLOG: this frame's copies in full)
    if (s_quad_frame == s_gpu_frame && s_gpu.idx_count <= 6 && s_gpu.texs[0].valid && gpu_rt_find(s_gpu.texs[0].offset)) {   // a copy of a target: its corners
        int k;
        for (k = 0; k < 16; k++) {
            const VertexAttr *v = &s_gpu.attr[k];
            int c;
            if (!v->size) continue;
            fprintf(stderr, "[QATTR] f%u %d: type %u size %u stride %u at %08X shade %X inline %d prim %u |", s_gpu_frame, k, v->type, v->size, v->stride, v->offset, s_gpu.shade_mode, s_gpu.inline_active, s_gpu.prim);
            for (c = 0; c < (int)s_gpu.idx_count; c++) {
                const uint32_t at = v->offset + s_idxp[c] * v->stride;
                const uint32_t *w = s_gpu.inline_active ? &s_gpu.inline_buf[at / 4] : (const uint32_t *)XBOX_HOSTPTR(at);
                fprintf(stderr, " [%u] %08X %08X", s_idxp[c], w[0], v->type == 2 && v->size > 1 ? w[1] : 0);
            }
            fputc('\n', stderr);
        }
        fprintf(stderr, "[QUAD] f%u -> %08X tex %08X size %ux%u blendcolor %08X clip %u,%u %ux%u |", s_gpu_frame, rt->va, s_gpu.texs[0].offset, s_gpu.texs[0].width, s_gpu.texs[0].height,
                s_gpu.blend_color, s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h);
        for (k = 0; k < (int)s_gpu.idx_count; k++) {
            Nv2aVshOutput o;
            if (transform_vertex(s_idxp[k], &o)) fprintf(stderr, " %.2f,%.2f uv %.3f,%.3f col %.3f %.3f %.3f %.3f;", o.pos[0], o.pos[1], o.tex[0][0], o.tex[0][1], o.d0[0], o.d0[1], o.d0[2], o.d0[3]);
        }
        fprintf(stderr, " combiners %X color %08X>%08X alpha %08X>%08X final %08X %08X c0 %08X c1 %08X\n", s_gpu.rc.control, s_gpu.rc.color_icw[0], s_gpu.rc.color_ocw[0], s_gpu.rc.alpha_icw[0], s_gpu.rc.alpha_ocw[0],
                s_gpu.rc.final0, s_gpu.rc.final1, s_gpu.rc.factor0[0], s_gpu.rc.factor1[0]);
    }
    {   // FIFS_PASSLOG=<n>: every n frames, what each pass of one frame starts with
        static int every = -1;
        static uint32_t draws;
        if (every < 0) { const char *e = getenv("FIFS_PASSLOG"); every = e ? atoi(e) : 0; }
        if (every > 0) {
            if (s_gpu_frame % (uint32_t)every == 0 && (switches != s_fbo_switches || s_gpu_draws - draws > 100000u)) {
                fprintf(stderr, "[PASS] f%u draw %u -> %08X %dx%d | blend %u %X/%X depth %u write %u stencil %u alpha %u | stages %05X |", s_gpu_frame, s_gpu_draws, rt->va, rt->w, rt->h,
                        s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor, s_gpu.depth_test, s_gpu.depth_mask, s_gpu.stencil_enable, s_gpu.alpha_test, s_gpu.rc.stage_program);
                for (st = 0; st < 4; st++)
                    if (s_gpu.texs[st].valid) {
                        const GpuRT *of = gpu_rt_find(s_gpu.texs[st].offset);
                        fprintf(stderr, " %d:%08X%s", st, s_gpu.texs[st].offset, of ? " (target)" : "");
                    }
                fputc('\n', stderr);
            }
            draws = s_gpu_draws;
            // and, in any frame, each time a small target is read by a draw of the back buffer after two seconds without
            for (st = 0; st < 4; st++) {
                static struct { uint32_t va, frame; } seen[8];
                const GpuRT *of = s_gpu.texs[st].valid && ((s_gpu.rc.stage_program >> (st * 5)) & 0x1F) ? gpu_rt_find(s_gpu.texs[st].offset) : NULL;
                int k = 0;
                if (!of || of->w >= 512) continue;
                while (k < 7 && seen[k].va && seen[k].va != of->va) k++;
                if (s_gpu_frame - seen[k].frame > 120)
                    fprintf(stderr, "[PASSREAD] f%u draw %u of %08X reads %08X (drawn in f%u) | blend %u %X/%X stages %05X stage %d, last read f%u\n", s_gpu_frame, s_gpu_draws, rt->va,
                            of->va, of->last_frame, s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor, s_gpu.rc.stage_program, st, seen[k].frame);
                {   // the one that reads what the frame before left (the blur of a replay): that frame's draws in full, twice
                    static int told;
                    if (of->last_frame != s_gpu_frame && s_gpu_frame - seen[k].frame > 60 && told < 2) { told++; s_quad_frame = s_gpu_frame + 1; }
                }
                seen[k].va = of->va;
                seen[k].frame = s_gpu_frame;
            }
        }
    }
#endif
#if defined(__vita__)
    {   // fifastreet: the only draw into the front buffer is the copy of the wide back buffer (the Xbox's supersampling
        // filtered down). Both are stored at the screen's size here, so the copy is skipped and the back buffer stands
        // for the front one, at the flip and wherever it is sampled: one scene less a frame. FIFS_RESOLVE=1: copy
        static int keep = -1;
        if (keep < 0) { const char *e = getenv("FIFS_RESOLVE"); keep = e && e[0] == '1'; }
        if (!keep && rs_screen(rt->w) && rt->w < 1024) {
            GpuRT *from = s_gpu.texs[0].valid ? gpu_rt_find(s_gpu.texs[0].offset) : NULL;
            if (from && from != rt && from->tex && from->w >= 1024 && from->tw == rt->tw && from->th == rt->th) {
                if (!rt->n_draws_before) {      // (nothing but such copies went into it the last time)
                    rt->alias_va = from->va;
                    rt->alias_frame = s_gpu_frame;
                    from->alias_split = 1;
                    return NULL;
                }
            } else {
                rt->n_draws++;
                if (rt->clear_due) {            // the clear left out, now that something is drawn here
                    float c[4];
                    nv2a_rc_unpack(rt->clear_color, c);
                    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                    glClearColor(c[0], c[1], c[2], c[3]);
                    glClear(GL_COLOR_BUFFER_BIT);
                    s_gls.cm = -1;
                    rt->clear_due = 0;
                }
            }
        }
        s_fetch = 0;
        if (rt->alias_split) {
            // The back buffer sampled while it is drawn into (the title drew over it with its copy): what it holds is
            // what the last scene stored, so the scene ends here and another begins
            // Not for the bars of a replay: they tint what is under them, pixel by pixel, and the chip can hand the
            // shader the colour drawn so far. Each scene more was 10 ms of loading and storing. FIFS_FETCH=0: the scenes
            static int fetch = -1;
            if (fetch < 0) { const char *e = getenv("FIFS_FETCH"); fetch = !(e && e[0] == '0'); }
            s_fetch = fetch && !s_fetch_bad && s_gpu.rc_seen && (s_gpu.rc.stage_program & 0x7FFF) == (1 | 17 << 5 | 9 << 10) && s_gpu.texs[0].valid
                   && gpu_rt_alias(gpu_rt_find(s_gpu.texs[0].offset)) == rt;
            if (s_fetch) {
                static uint32_t told;
                if (!told++) fprintf(stderr, "[SPLIT] f%u the colour already drawn read in the shader\n", s_gpu_frame);
#if defined(__vita__)
                // With multisampling the chip takes no program that reads it (FIFS_SHTEST): the faces in the bars stay in colour
                static int msaa = -1;
                if (msaa < 0) { const char *e = getenv("FIFS_MSAA"); msaa = !(e && e[0] == '0'); }
                if (msaa) { s_fetch = 0; return NULL; }
#endif
            }
            for (st = 0; st < 4 && !s_fetch; st++)
                if (s_gpu.texs[st].valid && (s_gpu.rc_seen && !no_rc ? (s_gpu.rc.stage_program >> (st * 5)) & 0x1F : st == 0)   // (left bound, not read)
                        && gpu_rt_alias(gpu_rt_find(s_gpu.texs[st].offset)) == rt) {
                    extern void glFlush(void);
                    rt->alias_split = 0;
                    {   // which programs still cost a scene: each one named once
                        static uint32_t seen[16];
                        static int n;
                        int q = 0;
                        const uint32_t sp = s_gpu.rc.stage_program ^ (uint32_t)st << 24;
                        while (q < n && seen[q] != sp) q++;
                        if (q == n && n < 16) {
                            seen[n++] = sp;
                            fprintf(stderr, "[SPLIT] f%u stage %d reads its own target %08X: stages %05X, rc %u, final %08X, blend %u %X/%X, %u indices\n", s_gpu_frame, st,
                                    rt->va, s_gpu.rc.stage_program, s_gpu.rc_seen, s_gpu.rc.final0, s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor, s_gpu.idx_count);
                        }
                    }
                    glq_sync();
                    glFlush();
                    break;
                }
        }
    }
#endif
    use_rc = s_gpu.rc_seen && !no_rc;

    memset(ts, 0, sizeof(float) * 16);
    for (st = 0; st < 4; st++) {
        uint32_t mode = use_rc ? (s_gpu.rc.stage_program >> (st * 5)) & 0x1F : (st == 0);
        // fifastreet: DOT_ST reads its texture too, and its coordinates are not to be scaled
        if (use_rc && mode == 9 && st > 1 && ((s_gpu.rc.stage_program >> (st * 5 - 5)) & 0x1F) == 17) {
            gpu_bind_tex(st, ts[st]);
            ts[st][0] = ts[st][1] = 1.0f;
            continue;
        }
        if (!mode || mode >= 4 || (s_fetch && !st)) {
            gpu_tb_active(st);
            gpu_tb_bind(GL_TEXTURE_2D, s_white_tex);
            ts[st][0] = ts[st][1] = 1.0f;
            s_stage_amin[st] = 255;
            continue;
        }
        {
            GPU_T_DECL(tt);
            GPU_T_NOW(tt);
            if (gpu_bind_tex(st, ts[st])) {
                cube_mask |= 1 << st;
                ts[st][3] = 1.0f;      /* (u_ts.w: no scale in the vertex shader for a cube map) */
            }
            GPU_T_ADD(tt, s_t_tex);
        }
    }
#if !defined(__vita__)
    {   /* desktop RECOMP_STAGESTAT=1: the texture-stage modes, formats and combiner setups in use (which
         * stage programs the shader generator leaves black: modes 6-18) */
        static int on = -1, n;
        static uint32_t key[256], cnt[256];
        if (on < 0) on = getenv("RECOMP_STAGESTAT") != NULL;
        if (on && use_rc) {
            uint32_t k = s_gpu.rc.stage_program & 0xFFFFFu, i;
            for (st = 0; st < 4; st++)
                if ((s_gpu.rc.stage_program >> (st * 5)) & 0x1F)
                    k = k * 31u + (s_gpu.texs[st].color | (uint32_t)s_gpu.texs[st].cube << 8);
            for (i = 0; i < (uint32_t)n && key[i] != k; i++) { }
            if (i == (uint32_t)n && n < 256) {
                key[n] = k; cnt[n] = 0; n++;
                fprintf(stderr, "[STAGESTAT] new: prog %05X stages %u fin %08X %08X",
                        s_gpu.rc.stage_program, s_gpu.rc.control & 0xFF, s_gpu.rc.final0, s_gpu.rc.final1);
                for (st = 0; st < 4; st++) {
                    uint32_t m = (s_gpu.rc.stage_program >> (st * 5)) & 0x1F;
                    if (m) fprintf(stderr, " | t%d mode %u fmt %02X %ux%u%s", st, m, s_gpu.texs[st].color,
                                   s_gpu.texs[st].width, s_gpu.texs[st].height, s_gpu.texs[st].cube ? " cube" : "");
                }
                fputc(10, stderr);
                {   /* the general stages and the combiner constants */
                    uint32_t k2;
                    for (k2 = 0; k2 < (s_gpu.rc.control & 0xFF) && k2 < 8; k2++)
                        fprintf(stderr, "[STAGESTAT]   s%u icw %08X %08X ocw %08X %08X c %08X %08X\n", k2,
                                s_gpu.rc.color_icw[k2], s_gpu.rc.alpha_icw[k2], s_gpu.rc.color_ocw[k2],
                                s_gpu.rc.alpha_ocw[k2], s_gpu.rc.factor0[k2], s_gpu.rc.factor1[k2]);
                }
            }
            if (i < (uint32_t)n) cnt[i]++;
            if ((s_gpu_draws & 0x1FFFFu) == 0)
                for (i = 0; i < (uint32_t)n; i++)
                    fprintf(stderr, "[STAGESTAT] #%u: %u draws\n", i, cnt[i]);
        }
    }
#endif
    GPU_T_NOW(tp);
    GPU_PH(GPU_PH_ATEST);
    s_glow_opaque_now = 0;
    s_opaque_now = gpu_blend_is_opaque(use_rc);
    s_atest_skip = s_opaque_now || gpu_atest_never_fails(use_rc);
    GPU_T_ADD(tp, s_t_atest);
    GPU_PH(GPU_PH_PROGF);
    s_aone = 0;
    for (st = 0; st < 4; st++)
        if (ts[st][2] == 1.0f && !((cube_mask >> st) & 1)) s_aone |= (uint8_t)(1u << st);
    gpu_const_blend();
    if (s_kblend == 4) { gpu_tb_active(3); gpu_tb_bind(GL_TEXTURE_2D, s_gs.a_tex); }
    *pp = gpu_prog_a1(use_rc, cube_mask);
    GPU_T_ADD(tp, s_t_progf);
    GPU_PH(GPU_PH_FF);

    /* fixed-function state */
    // fifastreet: FIFS_SOFT=1 -- a cut-out (fences, nets: a texture with holes, drawn solid behind an alpha test) blends
    // its edge with what is behind instead of ending in steps; =2 says which textures
    int soft = 0;
    {
        static int on = -1;
        if (on < 0) { const char *e = getenv("FIFS_SOFT"); on = e ? atoi(e) : 0; }
        soft = on && s_gpu.alpha_test && !s_atest_skip && !s_gpu.blend_enable && !s_sv_alias && !s_gv_screen
            && ((s_gpu.alpha_func & 7) == 4 || (s_gpu.alpha_func & 7) == 6) && s_gpu.texs[0].valid && s_stage_amin[0] < 32;
        if (soft && on > 1) {
            static uint32_t seen[64];
            static int n;
            int i;
            for (i = 0; i < n && seen[i] != s_gpu.texs[0].offset; i++) { }
            if (i == n && n < 64) {
                seen[n++] = s_gpu.texs[0].offset;
                fprintf(stderr, "[SOFT] texture %08X %ux%u f%02X alpha from %u, test %u ref %u, depth write %u\n", s_gpu.texs[0].offset,
                        s_gpu.texs[0].width, s_gpu.texs[0].height, s_gpu.texs[0].color, s_stage_amin[0], s_gpu.alpha_func & 7, s_gpu.alpha_ref & 0xFF, s_gpu.depth_mask);
            }
        }
    }
    if (soft) {
        if (s_gls.blend != 1) { glEnable(GL_BLEND); s_gls.blend = 1; }
        if (s_gls.bsf != GL_SRC_ALPHA || s_gls.bdf != GL_ONE_MINUS_SRC_ALPHA) {
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            s_gls.bsf = GL_SRC_ALPHA; s_gls.bdf = GL_ONE_MINUS_SRC_ALPHA;
        }
        if (s_gls.beq != GL_FUNC_ADD) { glBlendEquation(GL_FUNC_ADD); s_gls.beq = GL_FUNC_ADD; }
    } else
    if (s_gpu.blend_enable && !s_sv_alias && !s_glow_opaque_now && !s_opaque_now && s_kblend != 4) {
        int sf = (int)(s_gpu.blend_sfactor ? s_gpu.blend_sfactor : GL_ONE), df = (int)s_gpu.blend_dfactor;
        if (s_kblend) { sf = s_kb_sf; df = s_kb_df; }
#if !defined(__vita__)
        {   /* desktop RECOMP_BLENDSTAT=1: which blend factor pairs (and equations, colours) the title draws with */
            static int on = -1, n;
            static uint32_t key[64], cnt[64], col[64];
            if (on < 0) on = getenv("RECOMP_BLENDSTAT") != NULL;
            if (on) {
                const uint32_t k = ((uint32_t)sf & 0xFFFFu) << 16 | ((uint32_t)df & 0xFFFFu);
                int i;
                for (i = 0; i < n && key[i] != k; i++) { }
                if (i == n && n < 64) { key[n] = k; cnt[n] = 0; n++; }
                if (i < n) { cnt[i]++; col[i] = s_gpu.blend_color; }
                if ((s_gpu_draws & 0xFFFFu) == 0)
                    for (i = 0; i < n; i++)
                        fprintf(stderr, "[BLENDSTAT] src %04X dst %04X: %u draws (eq %04X, colour %08X)\n",
                                key[i] >> 16, key[i] & 0xFFFFu, cnt[i], (unsigned)s_gpu.blend_equation, col[i]);
            }
        }
#endif
        if (s_gls.blend != 1) { glEnable(GL_BLEND); s_gls.blend = 1; }
        if (s_gls.bsf != sf || s_gls.bdf != df) {
            glBlendFunc((GLenum)sf, (GLenum)df);
            s_gls.bsf = sf; s_gls.bdf = df;
        }
        if (s_gpu.blend_equation) {
            /* NV2A's two signed equations have no GL twin; the unsigned ones
             * are the nearest, and an unknown enum left the previous one. */
            GLenum eq = s_gpu.blend_equation == 0xF006 ? GL_FUNC_ADD
                      : s_gpu.blend_equation == 0xF005 ? GL_FUNC_REVERSE_SUBTRACT
                      : (GLenum)s_gpu.blend_equation;
            if (s_gls.beq != (int)eq) { glBlendEquation(eq); s_gls.beq = (int)eq; }
        }
#if !defined(__vita__)   /* vitaGL has no constant blend colour */
        {
            float bc[4];
            nv2a_rc_unpack(s_gpu.blend_color, bc);
            glBlendColor(bc[0], bc[1], bc[2], bc[3]);
        }
#endif
    } else if (s_gls.blend != 0) {
        glDisable(GL_BLEND);
        s_gls.blend = 0;
    }
    {
        int dt = 0, df = 0, dm, cm;
        if (!s_gv_screen && s_gpu.depth_test && s_gpu.zeta_offset) {
            dt = 1; df = (int)(s_gpu.depth_func ? s_gpu.depth_func : GL_LESS);
        } else if (!s_gv_screen && s_gpu.depth_mask && s_gpu.zeta_offset) {
            dt = 1; df = GL_ALWAYS;
        }
#if !defined(__vita__)
        {   static int noz = -1;
            if (noz < 0) noz = getenv("RECOMP_GPU_DBG_NOZ") != NULL;
            if (noz && s_plog) dt = 0; }
#endif
        if (s_gls.dt != dt) {
            if (dt) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
            s_gls.dt = dt;
        }
        if (dt && s_gls.df != df) { glDepthFunc((GLenum)df); s_gls.df = df; }
        dm = (!s_gv_screen && s_gpu.depth_mask) ? 1 : 0;
        if (s_gls.dm != dm) { glDepthMask(dm ? GL_TRUE : GL_FALSE); s_gls.dm = dm; }
        cm = ((s_gpu.color_mask >> 16) & 0xFF ? 1 : 0) | ((s_gpu.color_mask >> 8) & 0xFF ? 2 : 0)
           | (s_gpu.color_mask & 0xFF ? 4 : 0) | ((s_gpu.color_mask >> 24) & 0xFF ? 8 : 0);
        if (s_sv_alias) cm = 0;            /* the "colour" is the stencil byte */
        if (s_gls.cm != cm) {
            glColorMask(cm & 1 ? GL_TRUE : GL_FALSE, cm & 2 ? GL_TRUE : GL_FALSE,
                        cm & 4 ? GL_TRUE : GL_FALSE, cm & 8 ? GL_TRUE : GL_FALSE);
            s_gls.cm = cm;
        }
        {   /* Back-face culling, as the title sets it. Without it every
             * transparent closed shape (shields, glows, the tractor beam)
             * blended its far side over its near side, and the Vita's GPU
             * drew every back face of everything. RECOMP_GPU_CULL=0 turns
             * it off; 2 flips the facing (diagnostic). */
            int key = 0, mode;
            if (s_cull_mode < 0) { const char *e = getenv("RECOMP_GPU_CULL"); s_cull_mode = e ? atoi(e) : 1; }
            mode = s_cull_mode;
            if (mode && s_gpu.cull_enable && !s_gv_screen
                && (s_gpu.cull_face == GL_FRONT || s_gpu.cull_face == GL_BACK || s_gpu.cull_face == GL_FRONT_AND_BACK)) {
                /* The title's coordinates arrive y-down and are drawn as
                 * they are, so a winding that is clockwise for the NV2A is
                 * counter-clockwise for GL. */
                int cw = s_gpu.front_face != GL_CCW;
                GLenum face = (GLenum)s_gpu.cull_face;
                if (mode == 1) cw = !cw;
                /* culling front faces is culling back faces of the other
                 * winding (vitaGL only implements GL_BACK) */
                if (face == GL_FRONT) { face = GL_BACK; cw = !cw; }
                key = 1 | (cw ? 2 : 0) | (face == GL_BACK ? 8 : 12);
                if (s_gls.cull != key) {
                    if (s_gls.cull <= 0) glEnable(GL_CULL_FACE);
                    glFrontFace(cw ? GL_CW : GL_CCW);
                    glCullFace(face);
                    s_gls.cull = key;
                }
            } else if (s_gls.cull != 0) { glDisable(GL_CULL_FACE); s_gls.cull = 0; }
        }
        {   /* Stencil test, as the title sets it -- or, for a shadow volume
             * drawn as colour into the depth buffer, the stencil writes its
             * blend stood for. */
            int st = 0, fn = GL_ALWAYS, ref = 0, fm = 0xFF, wm = 0xFF, ops = 0;
            GLenum sf = GL_KEEP, zf = GL_KEEP, zp = GL_KEEP;
            s_sv_two = 0;
            if (s_sv_alias) {
                gpu_sv_ops();
                st = 1;
                zp = s_sv_op[0];
                ref = s_sv_ref[0];
            } else if (s_gpu.stencil_enable && s_gpu.zeta_offset && ((s_gpu.format >> 4) & 0xF) == 2) {
                st = 1;
                fn = s_gpu.stencil_func >= 0x200 && s_gpu.stencil_func <= 0x207 ? (int)s_gpu.stencil_func : GL_ALWAYS;
                ref = (int)(s_gpu.stencil_ref & 0xFF);
                fm = (int)(s_gpu.stencil_fmask & 0xFF);
                wm = (int)(s_gpu.stencil_wmask & 0xFF);
                sf = gpu_stencil_op(s_gpu.stencil_fail);
                zf = gpu_stencil_op(s_gpu.stencil_zfail);
                zp = gpu_stencil_op(s_gpu.stencil_zpass);
                if ((sf && sf != GL_KEEP) || (zf && zf != GL_KEEP) || (zp && zp != GL_KEEP))
                    s_st_bits |= (sf | zf | zp) & ~(GL_KEEP | GL_REPLACE) ? (uint32_t)wm : (uint32_t)(wm & ref);
            }
            {   /* Build 110: a depth offset for the shadow volumes. The title draws them with the depth test
                 * GREATER (counted where they lie behind the scene), from the caster's own triangles: the
                 * ones facing the light stay where the caster is, at exactly its depth on the Xbox (both
                 * vertex programs compute the position with the same instructions), so they never count.
                 * The Vita's shader compiler gives no such guarantee between two programs; where the
                 * volume lands a hair behind the caster it counts, and the darkening quad shades the
                 * caster's lit side -- the player's character dark in full sun (the user, 109). Pulled a
                 * little toward the viewer (pushed away for a LESS/LEQUAL test) they no longer do.
                 * RECOMP_GPU_SV_BIAS=factor,units (default 1,8 on the Vita, 0,0 = off; the desktop's
                 * default is off: its programs agree). */
                static float sv_f = -1.0f, sv_u = -1.0f;
                int po = 0;
                if (sv_f < 0.0f) {
                    const char *e = getenv("RECOMP_GPU_SV_BIAS");
#if defined(__vita__)
                    sv_f = 1.0f; sv_u = 8.0f;
#else
                    sv_f = 0.0f; sv_u = 0.0f;
#endif
                    if (e) { sv_f = (float)atof(e); sv_u = strchr(e, ',') ? (float)atof(strchr(e, ',') + 1) : 0.0f; }
                    if (sv_f < 0.0f) sv_f = -sv_f;
                    if (sv_u < 0.0f) sv_u = -sv_u;
                    fprintf(stderr, "[GPU] shadow volumes: depth offset %.1f, %.1f units\n", sv_f, sv_u);
                }
                static int sv_ab = -1;   /* RECOMP_GPU_SV_BIAS_AB=1: offset on even frames only (A/B pairs) */
                if (sv_ab < 0) sv_ab = getenv("RECOMP_GPU_SV_BIAS_AB") != NULL;
                if (s_sv_alias && dt && (sv_f > 0.0f || sv_u > 0.0f) && !(sv_ab && (s_gpu_frame & 1u))) {
                    if (df == GL_GREATER || df == GL_GEQUAL) po = 1;
                    else if (df == GL_LESS || df == GL_LEQUAL) po = 2;
                }
                {   /* Build 139 (diagnostic, off): the same offset for blended overlays -- draws with blend on,
                     * no depth write and depth test LEQUAL (glows and decals drawn over a surface by another
                     * vertex program). Tried for the player's dark collar, which turned out to be the glow
                     * pass's alpha test (gpu_glow_pass_dead), not depth. RECOMP_GPU_DECAL_BIAS=factor,units
                     * turns it on (negative = pushed away instead). */
                    static float dc_f = -1.0f, dc_u, dc_sg = -1.0f;
                    if (dc_f < 0.0f) {
                        const char *e = getenv("RECOMP_GPU_DECAL_BIAS");
                        dc_f = 0.0f; dc_u = 0.0f;
                        if (e) { dc_f = (float)atof(e); dc_u = strchr(e, ',') ? (float)atof(strchr(e, ',') + 1) : 0.0f; }
                        if (dc_f < 0.0f || dc_u < 0.0f) dc_sg = 1.0f;
                        if (dc_f < 0.0f) dc_f = -dc_f;
                        if (dc_u < 0.0f) dc_u = -dc_u;
                        if (e) fprintf(stderr, "[GPU] blended overlays: depth offset %.1f, %.1f units%s\n", dc_f, dc_u,
                                       dc_sg > 0.0f ? " (pushed away: diagnostic)" : "");
                    }
                    if (!po && !s_sv_alias && dt && df == GL_LEQUAL && !dm && s_gpu.blend_enable && !s_gv_screen
                        && (dc_f > 0.0f || dc_u > 0.0f))
                        po = 3;
                    if (s_gls.poff != po) {
                        if (po == 3) {
                            glPolygonOffset(dc_sg * dc_f, dc_sg * dc_u);
                            if (s_gls.poff <= 0) glEnable(GL_POLYGON_OFFSET_FILL);
                        } else if (po) {
                            const float sg = po == 1 ? -1.0f : 1.0f;
                            glPolygonOffset(sg * sv_f, sg * sv_u);
                            if (s_gls.poff <= 0) glEnable(GL_POLYGON_OFFSET_FILL);
                        } else
                            glDisable(GL_POLYGON_OFFSET_FILL);
                        s_gls.poff = po;
                    }
                }
            }
            if (s_gls.st != st) {
                if (st) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);
                s_gls.st = st;
            }
            if (st) {
                ops = (int)(((sf & 0xFFFF) * 31u + (zf & 0xFFFF)) * 31u + (zp & 0xFFFF));
                if (s_gls.sfn != fn || s_gls.sref != ref || s_gls.sfm != fm) {
                    glStencilFunc((GLenum)fn, ref, (GLuint)fm);
                    s_gls.sfn = fn; s_gls.sref = ref; s_gls.sfm = fm;
                }
                if (s_gls.sops != ops) {
                    glStencilOp(sf, zf, zp);
                    s_gls.sops = ops;
                }
                if (s_gls.swm != wm) { glStencilMask((GLuint)wm); s_gls.swm = wm; }
            }
        }
    }
    GPU_T_ADD(tp, s_t_ff);
    return rt;
}

static void gpu_set_uniforms(GpuLocs *l, const GpuRT *rt, float ts[4][4])
{
    float u[30][4];
    uint32_t zf = (s_gpu.format >> 4) & 0xF;
    int st, all = !l->have;
    gpu_tc_flags();
    if (s_dbg_period > 0 && l->u_dbg >= 0) {
        /* build 119: RECOMP_GPU_DBGVIEW_ONLY=<final combiner word, hex> limits modes 1-5 to the draws
         * with that final combiner (130E0300: the player and the other lit characters); the rest of
         * the picture stays normal, so a screenshot shows the character against the real scene */
        static int only_set;
        static uint32_t only;
        float m = s_dbg_mode;
        if (!only_set) { const char *e = getenv("RECOMP_GPU_DBGVIEW_ONLY"); only = e ? (uint32_t)strtoul(e, NULL, 16) : 0; only_set = 1; }
        if (only && s_gpu.rc.final0 != only && (m < 5.5f || m > 6.5f)) m = 0.0f;
        if (l->dbg_last != m) {
            glUniform1f(l->u_dbg, m);
            l->dbg_last = m;
        }
    }
    {   /* Nothing this program's uniforms come from has changed since it
         * last drew: nothing to unpack, compare or send. */
        uint32_t raw[40];
        memcpy(raw, s_gpu.rc.factor0, 32);
        memcpy(raw + 8, s_gpu.rc.factor1, 32);
        if (s_kblend == 4) raw[7] = s_kb_c;
        raw[16] = s_gpu.rc.final_c0; raw[17] = s_gpu.rc.final_c1;
        raw[18] = s_kblend == 2 ? s_kb_c : s_gpu.fog_color;
        raw[19] = (s_kblend == 1 ? s_kb_c | 0x80000000u : s_kblend == 2 ? 0x40000000u : gpu_alpha_ref()) | zf << 8;
        raw[20] = s_gpu.fog_enable;
        memcpy(raw + 21, s_gpu.fog_param, 8);
        raw[23] = (uint32_t)rt->lw | (uint32_t)rt->h << 16;
        memcpy(raw + 24, ts, 64);
        if (l->have && gpu_weq(raw, l->raw, sizeof raw))
            return;
        memcpy(l->raw, raw, sizeof raw);
    }
    u[0][0] = 2.0f / (float)rt->lw; u[0][1] = 2.0f / (float)rt->h;
    u[0][2] = 1.0f / (zf == 1 ? 65535.0f : 16777215.0f); u[0][3] = 0.0f;
    for (st = 0; st < 8; st++) {
        nv2a_rc_unpack(s_gpu.rc.factor0[st], u[1 + st]);
        nv2a_rc_unpack(s_gpu.rc.factor1[st], u[9 + st]);
    }
    if (s_kblend == 4) nv2a_rc_unpack(s_kb_c, u[8]);
    nv2a_rc_unpack(s_gpu.rc.final_c0, u[17]);
    nv2a_rc_unpack(s_gpu.rc.final_c1, u[18]);
    nv2a_rc_unpack(s_gpu.fog_color, u[19]);
    { float r = u[19][2]; u[19][2] = u[19][0]; u[19][0] = r; }
    if (s_kblend == 2) nv2a_rc_unpack(s_kb_c, u[19]);
    u[20][0] = s_kblend == 1 ? (float)s_kb_c / 255.0f : (float)gpu_alpha_ref(); u[20][1] = u[20][2] = u[20][3] = 0.0f;
    memcpy(u[21], ts, sizeof(float) * 16);
    u[25][0] = s_gpu.fog_enable ? 1.0f : 0.0f; u[25][1] = s_gpu.fog_param[0];
    u[25][2] = s_gpu.fog_param[1]; u[25][3] = 0.0f;
    for (st = 0; st < 4; st++) {   /* u_tsv: the scale the vertex shader applies (ts[st][3] set: not this stage) */
        const int vs_scaled = s_tsv && ts[st][3] == 0.0f;
        u[26 + st][0] = vs_scaled ? ts[st][0] : 1.0f; u[26 + st][1] = vs_scaled ? ts[st][1] : 1.0f;
        u[26 + st][2] = u[26 + st][3] = 0.0f;
    }
#define GPU_UNIF(loc, i, n, call) \
    if ((loc) >= 0 && (all || !gpu_weq(l->last[i], u[i], sizeof(float) * 4 * (n)))) { \
        call; memcpy(l->last[i], u[i], sizeof(float) * 4 * (n)); }
    GPU_UNIF(l->u_vp, 0, 1, glUniform4fv(l->u_vp, 1, u[0]))
    GPU_UNIF(l->u_c0, 1, 8, glUniform4fv(l->u_c0, 8, u[1]))
    GPU_UNIF(l->u_c1, 9, 8, glUniform4fv(l->u_c1, 8, u[9]))
    GPU_UNIF(l->u_fc0, 17, 1, glUniform4fv(l->u_fc0, 1, u[17]))
    GPU_UNIF(l->u_fc1, 18, 1, glUniform4fv(l->u_fc1, 1, u[18]))
    GPU_UNIF(l->u_fogc, 19, 1, glUniform4fv(l->u_fogc, 1, u[19]))
    GPU_UNIF(l->u_aref, 20, 1, glUniform1f(l->u_aref, u[20][0]))
    GPU_UNIF(l->u_ts, 21, 4, glUniform4fv(l->u_ts, 4, u[21]))
    GPU_UNIF(l->u_fogp, 25, 1, glUniform4fv(l->u_fogp, 1, u[25]))
    GPU_UNIF(l->u_tsv, 26, 4, glUniform4fv(l->u_tsv, 4, u[26]))
#undef GPU_UNIF
    l->have = 1;
}

#if !defined(__vita__)
/* build 141, desktop RECOMP_GPU_KEY_T0=<texture address, hex>[,1]: before the first draw of a frame that
 * samples that texture in a screen-sized target, the colour is cleared to magenta (depth kept); with ",1"
 * every later draw into a screen-sized target that does not sample it is left out -- whatever of the
 * scene behind that mesh is not drawn again shows magenta: a see-through hole. 1 = leave the draw out. */
static int gpu_key_t0(const GpuRT *rt)
{
    static int on = -1, only;
    static uint32_t key, done = 0xFFFFFFFFu;
    const int mine = s_gpu.texs[0].valid && s_gpu.texs[0].offset == key;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_KEY_T0");
        on = e != NULL; key = e ? (uint32_t)strtoul(e, NULL, 16) : 0;
        only = e && strchr(e, ',') != NULL;
    }
    if (!on || !rs_screen(rt->w)) return 0;
    if (done == s_gpu_frame) return only && !mine;
    if (mine) {
        GLboolean sc, cm[4];
        sc = glIsEnabled(GL_SCISSOR_TEST);
        glGetBooleanv(GL_COLOR_WRITEMASK, cm);
        done = s_gpu_frame;
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(1.0f, 0.0f, 1.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glClearColor(0, 0, 0, 1);
        if (sc) glEnable(GL_SCISSOR_TEST);
        glColorMask(cm[0], cm[1], cm[2], cm[3]);
    }
    return 0;
}
#endif
static void gpu_flush_inner(void);
#if !defined(__vita__)
static void gpu_repro_draw(const struct GpuVsh *v, const GpuRT *rt);   /* (build 146) */
#endif
static void gpu_flush(void)
{
    uint32_t ph = g_gpu_phase;
    GPU_T_DECL(t);
    GPU_T_NOW(t);
    GPU_PH(GPU_PH_FLUSH);
    gpu_flush_inner();
    GPU_PH(ph);
    GPU_T_ADD(t, s_t_flush);
}

static void gpu_flush_inner(void)
{
    GpuRT *rt;
    GpuProg *p;
    float ts[4][4];
    int a;

    if (!s_gv_count)
        return;
    rt = gpu_prepare(&p, ts);
    if (!rt) { s_gv_count = 0; return; }
    if (p->fs_job && !gpu_shc_ready(NULL, p)) { s_gv_count = 0; return; }   /* build 130: still compiling */
#if !defined(__vita__)
    if (gpu_key_t0(rt)) { s_gv_count = 0; return; }
    gpu_repro_draw(NULL, rt);
#endif
    if (!p->prog) {
        GLuint kvs;            /* build 130: one shader for every pairing (was compiled again for each); fifastreet: with what it reads */
        kvs = gpu_trim_kvs(p);
        p->prog = pw_link(kvs, p->fs);
        pw_locs(p->prog, &p->l);
    }
    gpu_use_program(p->prog);
    gpu_set_uniforms(&p->l, rt, ts);
    {
        const float *base = s_gv;
        GLsizei stride = GPU_VFLOATS * sizeof(float);
        for (a = 8; a < 16; a++) glDisableVertexAttribArray(a);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, stride, base + 0);
        glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, stride, base + 4);
        glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, base + 8);
        glEnableVertexAttribArray(3); glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, stride, base + 12);
        glEnableVertexAttribArray(4); glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, stride, base + 13);
        glEnableVertexAttribArray(5); glVertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, stride, base + 17);
        glEnableVertexAttribArray(6); glVertexAttribPointer(6, 4, GL_FLOAT, GL_FALSE, stride, base + 21);
        glEnableVertexAttribArray(7); glVertexAttribPointer(7, 4, GL_FLOAT, GL_FALSE, stride, base + 25);
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)s_gv_count);
        s_gpu_draws++;
    }
    s_gv_count = 0;
    note_drawn();
}

/* Build 126: one of the title's visibility tests (nv2a_pb_exec.c vis_report). Its points -- screen
 * position and depth from the vertex program, size in the title's pixels -- become the squares the NV2A's
 * point sprites cover (texture coordinates 0..1 across, as a sprite's), drawn with the title's state
 * (depth test, textures, alpha test) but no colour or depth writes, inside an occlusion query whose result
 * is counted back in the title's pixels. No points (all behind the eye): an empty query, so the offset's
 * answer becomes 0. */
static void gpu_vis_test(uint32_t key, const Nv2aVshOutput *pt, const float *size, int n)
{
    GpuRT *rt;
    const uint32_t cm = s_gpu.color_mask, dm = s_gpu.depth_mask, dt = s_gpu.depth_test;
    const int scr = s_gv_screen;
    float scale = 1.0f;
    int i, drawn = 0;
    static int keepmask = -1, nodepth;  /* build 128 diagnostics: RECOMP_VIS_KEEPMASK=1, RECOMP_VIS_DEPTH=0 */
    static float vis_bias;              /* RECOMP_VIS_BIAS=<depth units>: the squares that much nearer (z-fighting check) */
    if (keepmask < 0) {
        const char *e = getenv("RECOMP_VIS_KEEPMASK"), *d = getenv("RECOMP_VIS_DEPTH");
        keepmask = e && e[0] == '1'; nodepth = d && d[0] == '0';
        if (getenv("RECOMP_VIS_BIAS")) vis_bias = (float)atof(getenv("RECOMP_VIS_BIAS"));
        if (keepmask || nodepth) fprintf(stderr, "[VIS] diagnostics:%s%s\n", keepmask ? " the title's colour mask kept" : "", nodepth ? " no depth test" : "");
    }
    if (!gpu_ready) gpu_init();
    if (!gpu_ready) return;
    gpu_flush();
    rt = gpu_bind_surface(1);
    if (!rt) return;
    if (rt->w > 0 && rt->h > 0 && rt->cw > 0 && rt->ch > 0)
        scale = (float)rt->cw / (float)rt->lw * ((float)rt->ch / (float)rt->h);
    if (!keepmask) s_gpu.color_mask = 0;
    if (nodepth) s_gpu.depth_test = 0;
    s_gpu.depth_mask = 0; s_gv_screen = 0;
    for (i = 0; i < n; i++) {
        Nv2aVshOutput c[4];
        const float h = size[i] * 0.5f, x = pt[i].pos[0], y = pt[i].pos[1];
        int k, t;
        if (x + h <= 0.0f || y + h <= 0.0f || x - h >= (float)rt->lw || y - h >= (float)rt->h)
            continue;                             /* wholly off the target: no pixels, nothing to draw */
        for (k = 0; k < 4; k++) {                 /* 0 top left, 1 top right, 2 bottom right, 3 bottom left */
            const float u = (k == 1 || k == 2) ? 1.0f : 0.0f, v = k >= 2 ? 1.0f : 0.0f;
            c[k] = pt[i];
            c[k].pos[0] = x + (u * 2.0f - 1.0f) * h;
            c[k].pos[1] = y + (v * 2.0f - 1.0f) * h;
            c[k].pos[2] -= vis_bias;
            for (t = 0; t < 4; t++) { c[k].tex[t][0] = u; c[k].tex[t][1] = v; c[k].tex[t][2] = 0.0f; c[k].tex[t][3] = 1.0f; }
        }
        gpu_tri(&c[0], &c[1], &c[2]);
        gpu_tri(&c[0], &c[2], &c[3]);
        drawn++;
    }
#if !defined(__vita__)
    if (s_vis_log > 0)
        fprintf(stderr, "[VIS] state: depth %u func %X mask %u | alpha test %u func %X ref %u | stencil %u | blend %u | cull %u | rc %d stages %05X | colour %08X zeta %08X | %d of %d drawn\n",
                s_gpu.depth_test, s_gpu.depth_func, dm, s_gpu.alpha_test, s_gpu.alpha_func, s_gpu.alpha_ref, s_gpu.stencil_enable,
                s_gpu.blend_enable, s_gpu.cull_enable, s_gpu.rc_seen, s_gpu.rc.stage_program, s_gpu.color_offset, s_gpu.zeta_offset, drawn, n);
#endif
    glq_vis_begin(key);                           /* (nothing drawn: an empty query, the answer becomes 0) */
    if (drawn) gpu_flush();
    glq_vis_end(scale);
    s_gpu.color_mask = cm; s_gpu.depth_mask = dm; s_gpu.depth_test = dt; s_gv_screen = scr;
}

// fifastreet: the clear that waited, into the target now bound
static void gpu_clear_due(GpuRT *rt)
{
    GLbitfield bits = GL_COLOR_BUFFER_BIT;
    float c[4];
    const uint32_t param = s_cl_due.param, zs = s_cl_due.zs;
    s_cl_due.rt = NULL;
    if (rt->va != s_cl_due.va) return;            // (the slot went to another surface)
    s_cur_fbo = rt->fbo;
    nv2a_rc_unpack(s_cl_due.color, c);
    if (param & 2) s_st_bits = zs & 0xFF;
    gpu_scissor(0, 0, 0, 0, 0);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(c[0], c[1], c[2], c[3]);
    if (param & 1) {
        glDepthMask(GL_TRUE);
        glClearDepthf(s_cl_due.zf == 1 ? (float)(zs & 0xFFFF) / 65535.0f : (float)(zs >> 8) / 16777215.0f);
        bits |= GL_DEPTH_BUFFER_BIT;
    }
    if (param & 2) {
        glStencilMask(0xFF);
        glClearStencil((GLint)(zs & 0xFF));
        bits |= GL_STENCIL_BUFFER_BIT;
    }
    glClear(bits);
    s_gpu_clears++;
    s_gls.cm = s_gls.dm = s_gls.swm = -1;
    rs_view(rt);
}

/* CLEAR_SURFACE: colour (bits 4-7), depth (0) and stencil (1), inside the
 * clip rectangle. */
static void gpu_clear(uint32_t param)
{
    GpuRT *rt;
    GLbitfield bits = 0;
    uint32_t zf = (s_gpu.format >> 4) & 0xF;
    gpu_flush();
    if (!gpu_ready) gpu_init();
    if (!gpu_ready) return;
#if defined(__vita__)
    if ((param & 0xF0) == 0xF0 && (rt = front_idle()) != NULL) {
        rt->clear_due = 1;
        rt->clear_color = s_gpu.clear_color;
        s_gpu.clears++;
        return;
    }
#endif
#if defined(__vita__)
    {   // fifastreet: in some venues the title clears its back buffer, draws a 256x256 target and only then the scene. Binding
        // the back buffer for the clear alone made two scenes of it, with a store and a load of colour and depth between them
        // (~7 ms of the chip at 960x544 with 2 samples). A clear of all of it waits until something is drawn there, is read
        // from it or the frame is shown. FIFS_LAZYCLEAR=0: at once
        static int lazy = -1;
        if (lazy < 0) { const char *e = getenv("FIFS_LAZYCLEAR"); lazy = !(e && e[0] == '0'); }
        if (lazy && (param & 0xF0) == 0xF0 && s_gpu.color_offset && s_gpu.zeta_offset && !s_gpu.clip_x && !s_gpu.clip_y) {
            const uint32_t va = dma_resolve(s_gpu.color_offset);
            GpuRT *t = gpu_rt_find(va);
            if (t && t->tex && t->fbo && t->w >= 1024 && rs_screen(t->w) && (int)s_gpu.clip_w >= t->lw && (int)s_gpu.clip_h >= t->h
                && t->zva == dma_resolve(s_gpu.zeta_offset) && t->zva != va) {
                if ((param & 3) == 3) gpu_glow_unswap(t);
                s_cl_due.rt = t; s_cl_due.va = va; s_cl_due.param = param;
                s_cl_due.color = s_gpu.clear_color; s_cl_due.zs = s_gpu.zstencil_clear; s_cl_due.zf = zf;
                if (s_plog) fprintf(stderr, "[PASS] f%u clear %02X rt %08X waits\n", s_gpu_frame, param, va);
                s_gpu.clears++;
                note_drawn();
                return;
            }
        }
    }
#endif
    rt = gpu_bind_surface((param & 3) != 0);
    if (!rt) return;
    if (s_sv_alias && (param & 0xF0)) {
        /* colour clear of the depth buffer: blue is the stencil byte,
         * red/green/alpha the depth */
        if (param & 0x80) param |= 2;
        if ((param & 0x70) == 0x70) param |= 1;
        s_gpu.zstencil_clear = s_gpu.clear_color;
        param &= ~0xF0u;
    }
    if (param & 0xF0) {
        float c[4];
        nv2a_rc_unpack(s_gpu.clear_color, c);
        glColorMask((param & 0x20) != 0, (param & 0x40) != 0, (param & 0x80) != 0, (param & 0x10) != 0);
        glClearColor(c[0], c[1], c[2], c[3]);
        bits |= GL_COLOR_BUFFER_BIT;
    }
    if ((param & 1) && s_gpu.zeta_offset) {
        glDepthMask(GL_TRUE);
        glClearDepthf(zf == 1 ? (float)(s_gpu.zstencil_clear & 0xFFFF) / 65535.0f
                              : (float)(s_gpu.zstencil_clear >> 8) / 16777215.0f);
        bits |= GL_DEPTH_BUFFER_BIT;
    }
    if ((param & 2) && s_gpu.zeta_offset) {
        glStencilMask(0xFF);
        glClearStencil((GLint)(s_gpu.zstencil_clear & 0xFF));
        s_st_bits |= s_gpu.zstencil_clear & 0xFF;
        bits |= GL_STENCIL_BUFFER_BIT;
    }
    if (s_plog)
        fprintf(stderr, "[PASS] f%u clear %02X rt %08X %dx%d zeta %08X clip %u,%u %ux%u color %08X z %08X\n",
                s_gpu_frame, param, rt->va, rt->w, rt->h, s_gpu.zeta_offset, s_gpu.clip_x, s_gpu.clip_y,
                s_gpu.clip_w, s_gpu.clip_h, s_gpu.clear_color, s_gpu.zstencil_clear);
    if (bits) {
        glClear(bits);
        s_gpu_clears++;
    }
    s_gls.cm = s_gls.dm = s_gls.swm = -1;          /* set directly above */
    s_gpu.clears++;
    note_drawn();
}

/* ---- present ------------------------------------------------------------- */

static int s_probe_final;              /* build 122: the probed draw's pixels to be read again at the frame's end */
static GLuint s_probe_final_fbo;
static uint8_t *s_probe_fmask;          /* (the first object-sized probed draw of the frame: its pixels) */
static uint32_t s_probe_fhash, s_probe_ft0, s_probe_fframe = 0xFFFFFFFFu;
static double s_probe_fpic[3];
static void gpu_probe_final_read(GpuRT *rt);
static int s_probe_flipdump;
static void gpu_dump_rt(GpuRT *rt, const char *prefix)
{
    static int seq;
    char path[512];
    int w = rt->cw ? rt->cw : rt->w, h = rt->ch ? rt->ch : rt->h, y, x, x0 = 0, y0 = 0;
    uint8_t *px, hdr[54];
    uint32_t row, pad, size;
    FILE *f;
    {   /* build 138: RECOMP_GPU_PASSDUMP_CROP=x,y,w,h -- only that part of the surface (its own pixels, top-left
         * origin), to keep the Vita's dumps small */
        const char *e = getenv("RECOMP_GPU_PASSDUMP_CROP");
        int cx, cy, cw, ch;
        if (e && sscanf(e, "%d,%d,%d,%d", &cx, &cy, &cw, &ch) == 4 && cx >= 0 && cy >= 0 && cw > 0 && ch > 0) {
            if (cx + cw > w) cw = w - cx;
            if (cy + ch > h) ch = h - cy;
            if (cw > 0 && ch > 0) { x0 = cx; y0 = cy; w = cw; h = ch; }
        }
    }
    px = (uint8_t *)malloc((size_t)w * h * 4);
    row = (uint32_t)w * 3; pad = (4 - (row & 3)) & 3; size = 54 + (row + pad) * (uint32_t)h;
    if (!px) return;
    glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
    s_cur_fbo = rt->fbo;
    glReadPixels(x0, y0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    snprintf(path, sizeof path, "%s%05d.bmp", prefix, seq++);
    f = fopen(path, "wb");
    if (!f) {                                  /* (138) the prefix's folder, made once if missing */
        char dir[512];
        char *sl;
        snprintf(dir, sizeof dir, "%s", prefix);
        if ((sl = strrchr(dir, '/')) != NULL) {
            *sl = 0;
#if defined(__vita__)
            sceIoMkdir(dir, 0777);
#else
            mkdir(dir, 0777);
#endif
            f = fopen(path, "wb");
        }
    }
    if (f) {
        memset(hdr, 0, sizeof hdr);
        hdr[0] = 'B'; hdr[1] = 'M'; memcpy(hdr + 2, &size, 4); hdr[10] = 54; hdr[14] = 40;
        memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4); hdr[26] = 1; hdr[28] = 24;
        fwrite(hdr, 1, 54, f);
        /* GL row 0 is the Xbox's top row (we render y-down); BMP is bottom-up */
        for (y = h - 1; y >= 0; y--) {
            uint8_t line[2048 * 3 + 4];
            for (x = 0; x < w; x++) {
                const uint8_t *p = px + ((size_t)y * w + x) * 4;
                line[x * 3 + 0] = p[2]; line[x * 3 + 1] = p[1]; line[x * 3 + 2] = p[0];
            }
            memset(line + row, 0, pad);
            fwrite(line, 1, row + pad, f);
        }
        fclose(f);
    }
    free(px);
}

/* The flip: the finished surface to the screen. Returns 1 when handled. */
static int gpu_flip_inner(uint32_t fb_va);
static int gpu_flip(uint32_t fb_va)
{
    GPU_T_DECL(t);
    int r;
    GPU_T_NOW(t);
    r = gpu_flip_inner(fb_va);
    GPU_T_ADD(t, s_t_flip);
    s_tframes += (uint32_t)s_tmeasure;      /* the frame just finished was timed */
    {   /* build 40: one in 32 (a clock read is ~0.9 us on the Vita). build 97: RECOMP_GPU_TIMING=N,
         * one frame in N (0: none); by default one in 32 for test runs (DAH2_PHASES=1) and none
         * otherwise -- a timed frame takes a clock read per stage of every draw, a few ms more than
         * the others, which players would see as a stumble every second for a report they never read */
        static int every = -1;
        if (every < 0) {
            const char *e = getenv("RECOMP_GPU_TIMING"), *ph = getenv("DAH2_PHASES");
            every = e ? atoi(e) : (ph && ph[0] == '1') ? 32 : 0;
            if (every < 0) every = 0;
            s_tmeasure_on = every;
        }
        s_tmeasure = every > 0 && (s_gpu_frame % (uint32_t)every) == 0;
    }
    return r;
}

static void gpu_blur_end(void);
static int gpu_flip_inner(uint32_t fb_va)
{
    GpuRT *rt;
    gpu_flush();
#if defined(__vita__)
    gpu_blur_end();
#endif
#if !defined(__vita__)
    {   /* RECOMP_FLIPLOG=a-b: when each flip of frames a..b happened, with
         * its draw count (debug: frames that arrive in bursts) */
        static int fa = -2, fb;
        static uint32_t last_draws;
        if (fa == -2) {
            const char *e = getenv("RECOMP_FLIPLOG");
            fa = e ? atoi(e) : -1;
            fb = e && strchr(e, '-') ? atoi(strchr(e, '-') + 1) : fa;
        }
        if (fa >= 0 && (int)s_gpu_frame >= fa && (int)s_gpu_frame <= fb) {
            extern int xbox_cs_try_fail_count(void);
            fprintf(stderr, "[FLIP] f%u t %.1f ms draws %u fb %08X tryfail %d\n", s_gpu_frame, gpu_now_us() / 1000.0,
                    s_gpu_draws - last_draws, fb_va, xbox_cs_try_fail_count());
            if (getenv("RECOMP_FLIPLOG_DUMP") && s_gpu_draws - last_draws > 1 && gpu_rt_find(fb_va))
                gpu_dump_rt(gpu_rt_find(fb_va), getenv("RECOMP_FLIPLOG_DUMP"));
        }
        last_draws = s_gpu_draws;
    }
#endif
    s_gpu_frame++;
#if defined(__vita__)
    chk_frame();
#endif
    { LT_BEGIN(t0); gpu_hd_poll(); LT_END(t0, LT_PUT); }      // fifastreet
    gpu_tex_trim(); t2_poll(); pw_step();
    {   /* build 102: flip-to-flip time on the GPU thread, for the hitch report */
        static uint64_t last;
        const uint64_t now = gpu_now_us();
        s_hflip[s_gpu_frame & 7u] = last ? (uint32_t)(now - last) : 0;
        {   // fifastreet
            extern uint64_t glq_sync_us(void);
            extern volatile uint64_t g_pb_busy_us;
            static uint32_t sh, busy, sync, draws, lines;
            const uint32_t b = (uint32_t)g_pb_busy_us, y = (uint32_t)glq_sync_us();
            if (!lines) { s_lt_on = getenv("FIFS_LATE") != NULL; lines = 1; }
            if (s_lt_on && last && now - last > 20000 && lines++ < 1500)
                fprintf(stderr, "[LATE] %.2f s: %u ms, busy %u, %u draws | uploads %u in %u us, keys %u in %u, at once %u in %u, pack %u in %u | shaders %u us, syncs %u us\n",
                        now / 1e6, (unsigned)((now - last) / 1000), (b - busy) / 1000, s_gpu_draws - draws, s_lt_n[LT_UP], s_lt_us[LT_UP], s_lt_n[LT_KEY], s_lt_us[LT_KEY],
                        s_lt_n[LT_ONCE], s_lt_us[LT_ONCE], s_lt_n[LT_PUT], s_lt_us[LT_PUT], s_hf_sh_us - sh, y - sync);
#if defined(__vita__)
            { extern void fifs_waits_frame(int late) __attribute__((weak)); if (s_lt_on && fifs_waits_frame) fifs_waits_frame(last && now - last > 19000); }
#endif
            memset(s_lt_us, 0, sizeof s_lt_us); memset(s_lt_n, 0, sizeof s_lt_n);
            sh = s_hf_sh_us; busy = b; sync = y; draws = s_gpu_draws;
        }
        last = now;
    }
    if (!gpu_ready)
        return 0;
    rt = gpu_rt_find(fb_va);
    if (rt) rt->last_read = s_gpu_frame;
    {   // fifastreet: the draw counts of every target, for the next frame
        int k;
        for (k = 0; k < s_nrts && k < GPU_MAX_RT; k++)   // (the two front buffers take turns: a frame without draws does not count)
            { if (s_rts[k].n_draws || s_rts[k].alias_frame != s_gpu_frame) s_rts[k].n_draws_before = s_rts[k].n_draws; s_rts[k].n_draws = 0; s_rts[k].alias_split = 0; }
    }
    rt = gpu_rt_alias(rt);
    if (!rt || !rt->tex)
        return 1;
    if (s_cl_due.rt == rt) {                      // fifastreet: nothing was drawn after its clear
        glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
        gpu_clear_due(rt);
    }
    {
        static const char *dump = (const char *)-1;
        static int every = 1;
        if (dump == (const char *)-1) {
            dump = getenv("RECOMP_FB_DUMP_FLIPS") ? getenv("RECOMP_FB_DUMP") : NULL;
            if (getenv("RECOMP_FB_DUMP_EVERY")) every = atoi(getenv("RECOMP_FB_DUMP_EVERY"));
            if (every < 1) every = 1;
        }
        if (s_probe_final) gpu_probe_final_read(rt);
#if !defined(__vita__)
        gpu_repro_flip();
#endif
        {   /* desktop RECOMP_RT_DUMP=<hex addr>,<prefix>: that render target too, whenever the frame is dumped */
            static int have = -1; static uint32_t addr; static char pre[400];
            if (have < 0) { const char *e = getenv("RECOMP_RT_DUMP"); have = 0; if (e && strchr(e, ',')) { addr = (uint32_t)strtoul(e, NULL, 16); snprintf(pre, sizeof pre, "%s", strchr(e, ',') + 1); have = 1; } }
            if (have && dump && (s_gpu_frame % (uint32_t)every) == 0) { GpuRT *r2 = gpu_rt_find(addr); if (r2 && r2->tex) gpu_dump_rt(r2, pre); }
        }
        if (s_probe_flipdump) {   /* RECOMP_PROBE_FRAMES=dir: the frame each probe ran in */
            const char *pf = getenv("RECOMP_PROBE_FRAMES");
            s_probe_flipdump = 0;
            if (pf) { gpu_dump_rt(rt, pf); fprintf(stderr, "[PROBE] frame %u dumped\n", s_gpu_frame); }
        }
        if (dump && (s_gpu_frame % (uint32_t)every) == 0) {
            gpu_dump_rt(rt, dump);
            if (s_dbg_period > 0) fprintf(stderr, "[FBDUMP] frame %u debug view %.0f\n", s_gpu_frame, s_dbg_mode);
        }
    }
    /* build 104: frame generation's marker -- the present that follows goes to its frame image */
    gpu_gamma_poll();                      /* build 113 */
    if (s_gamma_on)
        glq_fg_present(s_present_gprog, s_present_gloc, s_scr_w, s_scr_h);
    else
        glq_fg_present(s_present_prog, glq_present_loc(s_present_prog), s_scr_w, s_scr_h);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glViewport(0, 0, s_scr_w, s_scr_h);
    glClear(GL_COLOR_BUFFER_BIT);
    {
        /* 4:3 in the middle of the screen, full height -- or, when the
         * title renders anamorphic 16:9 (the kernel reports a widescreen
         * set-up, RECOMP_WIDESCREEN), stretched across the whole screen. */
        static int wide = -1;
        int dw, dx;
        if (wide < 0) { const char *e = getenv("RECOMP_WIDESCREEN"); wide = !(e && e[0] == '0'); }
        dw = (wide && !host_present_43()) ? s_scr_w : s_scr_h * 4 / 3;
        dx = (s_scr_w - dw) / 2;
        /* the title's 640x480 (or less) of the target, as far as it was drawn */
        float u1 = (float)(rt->lw < 640 ? rt->lw : 640) * rs_fx(rt), v1 = (float)(rt->h < 480 ? rt->h : 480) * rs_fy(rt);
        float q[16] = { -1, -1, 0, v1,   1, -1, u1, v1,   -1, 1, 0, 0,   1, 1, u1, 0 };
        if (rt->cw < rt->tw) u1 -= 0.5f / (float)rt->tw;   /* (not the column past the drawn part) */
        q[3] = v1; q[6] = u1; q[7] = v1; q[14] = u1;
        glViewport(dx, 0, dw, s_scr_h);
        if (s_gamma_on) {                  /* build 113: through the title's gamma ramp */
            gpu_use_program(s_present_gprog);
            gpu_tb_active(1);
            gpu_tb_bind(GL_TEXTURE_2D, s_gamma_tex);
            gpu_tb_active(0);
            gpu_tb_bind(GL_TEXTURE_2D, rt->tex);
            glUniform1i(s_present_gloc, 0);
        } else {
            gpu_use_program(s_present_prog);
            gpu_tb_active(0);
            gpu_tb_bind(GL_TEXTURE_2D, rt->tex);
            glUniform1i(glq_present_loc(s_present_prog), 0);     /* the location, looked up once */
        }
        for (int a = 1; a < 8; a++) glDisableVertexAttribArray(a);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, q);
        {   // fifastreet: FIFS_NOPRESENT=1 (a test: black screen) leaves the picture out, to see what showing it costs
            static int no = -1;
            if (no < 0) no = getenv("FIFS_NOPRESENT") != NULL;
            if (!no) glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        gpu_overlay_draw();                /* build 105: the settings panel, when open */
#if !defined(__vita__)
        {   /* desktop RECOMP_PRESENT_DUMP=<prefix>: what the screen shows (after the brightness lift), with
             * RECOMP_FB_DUMP_EVERY's spacing, as PPM */
            static const char *pd = (const char *)-1;
            static int seq;
            if (pd == (const char *)-1) pd = getenv("RECOMP_PRESENT_DUMP");
            static uint32_t pd_every;           /* RECOMP_PRESENT_DUMP_EVERY=<frames> (150) */
            if (!pd_every) { const char *e = getenv("RECOMP_PRESENT_DUMP_EVERY"); pd_every = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 150u; }
            if (pd && ((s_gpu_frame % pd_every) == 0 || ((s_gpu_frame % pd_every) == 1 && getenv("RECOMP_GPU_DBGVIEW_ALT")))) {
                uint8_t *px = (uint8_t *)malloc((size_t)s_scr_w * s_scr_h * 3);
                if (px) {
                    char path[512];
                    FILE *f;
                    int y;
                    glPixelStorei(GL_PACK_ALIGNMENT, 1);
                    glReadPixels(0, 0, s_scr_w, s_scr_h, GL_RGB, GL_UNSIGNED_BYTE, px);
                    snprintf(path, sizeof path, "%s%04d_f%05u.ppm", pd, seq++, s_gpu_frame);
                    if ((f = fopen(path, "wb"))) {
                        fprintf(f, "P6\n%d %d\n255\n", s_scr_w, s_scr_h);
                        for (y = s_scr_h - 1; y >= 0; y--) fwrite(px + (size_t)y * s_scr_w * 3, 1, (size_t)s_scr_w * 3, f);
                        fclose(f);
                    }
                    free(px);
                }
            }
        }
#endif
        if (s_dbg_period > 0) {        /* RECOMP_GPU_DBGVIEW: next mode, and its marker */
            static uint64_t t_start;
            static uint32_t draws_last;
            uint64_t tn = gpu_now_us();
            int k, mode = 0;
            if (!t_start && s_gpu_draws - draws_last >= 300) t_start = tn;
            draws_last = s_gpu_draws;
            static int ml[8], nml = -1;
            if (nml < 0) {     /* build 120: RECOMP_GPU_DBGVIEW_MODES="0,6" -- only these, in turn */
                const char *e = getenv("RECOMP_GPU_DBGVIEW_MODES");
                nml = 0;
                while (e && *e && nml < 8) { ml[nml++] = atoi(e) % 10; e = strchr(e, ','); if (!e) break; e++; }
            }
            if (t_start) {
                const uint64_t step = (tn - t_start) / 1000000u / (uint64_t)s_dbg_period;
                mode = nml ? ml[step % (uint64_t)nml] : (int)(step % 7u);
                /* RECOMP_GPU_DBGVIEW_ALT=1 (desktop A/B): even frames the first listed mode, odd the second */
                { static int alt = -1; if (alt < 0) alt = getenv("RECOMP_GPU_DBGVIEW_ALT") != NULL;
                  if (alt && nml >= 2) mode = ml[(s_gpu_frame + 1u) & 1u]; }
            }
            if ((float)mode != s_dbg_mode) {
                fprintf(stderr, "[GPU] debug view %d\n", mode);
                s_dbg_mode = (float)mode;
            }
            glEnable(GL_SCISSOR_TEST);
            glClearColor(1, 1, 1, 1);
            for (k = 0; k < mode; k++) {
                glScissor(dx + 8 + k * 24, s_scr_h - 26, 16, 16);
                glClear(GL_COLOR_BUFFER_BIT);
            }
            glDisable(GL_SCISSOR_TEST);
            glClearColor(0, 0, 0, 1);
        }
    }
    if (s_expt_period < 0) {
        const char *e = getenv("RECOMP_GPU_EXPT");
        s_expt_period = e ? atoi(e) : 0;
    }
    if (s_expt_period > 0) {                /* RECOMP_GPU_EXPT: next experiment */
        static const char *names[6] = { "normal", "no textures", "plain fragment shader",
                                        "no alpha-test discard", "draws scissored to 1 pixel", "no draws" };
        static uint64_t t_start;
        static uint32_t draws_last;
        uint64_t tn = gpu_now_us();
        int mode = 0;
        if (!t_start && s_gpu_draws - draws_last >= 300) t_start = tn;
        draws_last = s_gpu_draws;
        if (t_start)
            mode = (int)(((tn - t_start) / 1000000u / (uint64_t)s_expt_period) % 6u);
        {   /* RECOMP_GPU_EXPT_MODE=<n>: stay in one experiment once it starts */
            static int fixed = -2;
            if (fixed == -2) fixed = getenv("RECOMP_GPU_EXPT_MODE") ? atoi(getenv("RECOMP_GPU_EXPT_MODE")) : -1;
            if (fixed >= 0 && t_start) mode = fixed % 6;
        }
        {   /* one frame's draws logged in the first normal period */
            static int logged;
            if (t_start && !logged && tn - t_start >= 10000000u) {
                logged = 1;
                s_plog_request = 1;
            }
        }
        if (mode != s_expt_mode) {
            fprintf(stderr, "[EXPT] mode %d: %s\n", mode, names[mode]);
            s_expt_mode = mode;
        }
    }
    /* How far behind is the GPU? A glFinish -- through the GL queue a sync plus vitaGL's finish: the
     * executor waits for the GL thread to make every queued call and the GPU to draw them, and the
     * whole pipeline starts again from empty. Build 108: only with stage timing on (test runs). */
    if (s_tmeasure_on > 0 && (s_gpu_frame & 255u) == 7u) {
        uint64_t tw = gpu_now_us();
        glFinish();
        s_t_gpuwait += gpu_now_us() - tw;
        s_gpuwait_n++;
    }
#if defined(__vita__) || defined(GLQ_DESKTOP)
    vglSwapBuffers(GL_FALSE);              /* (the GL queue's swap record) */
#else
    vis_exec_poll();                       /* (build 126: the GL queue polls at its swap record) */
    SDL_GL_SwapWindow(s_win);
#endif
    rs_tick();                             /* the next frame's drawn width (dynamic resolution) */
    s_cur_fbo = 0xFFFFFFFFu;               /* the present above set state directly */
    gpu_state_forget();
    {   /* Real frame rate, every 5 seconds of wall time, with the share of
         * that time the pushbuffer executor was busy -- if it is near 100%,
         * the GPU thread is the bottleneck; if low, the game's own code is. */
        extern volatile uint64_t g_pb_busy_us;
        static uint64_t t0, busy0;
        static uint32_t frames, draws0;
        struct timespec ts;
        uint64_t now;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        now = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
        frames++;
        static uint64_t game0;
        if (!t0) { t0 = now; busy0 = g_pb_busy_us; draws0 = s_gpu_draws; frames = 0; game0 = host_game_thread_cpu_us(); }
        else if (now - t0 >= 5000000u) {
            const uint64_t t_rep = gpu_now_us();     /* build 108: what this report costs the GPU thread */
            double secs = (double)(now - t0) / 1e6;
            uint64_t game1 = glq_game_cpu_us(secs, frames);     /* (prints the GL thread's line first) */
            fprintf(stderr, "[FPS] %.1f fps | %u draws/frame | GPU thread busy %.0f%% | game thread busy %.0f%% (%.1f ms/frame) | "
                            "%d shaders, %d textures\n",
                    frames / secs, frames ? (s_gpu_draws - draws0) / frames : 0,
                    (double)(g_pb_busy_us - busy0) / (double)(now - t0) * 100.0,
                    (double)(game1 - game0) / (double)(now - t0) * 100.0,
                    frames ? (double)(game1 - game0) / 1000.0 / frames : 0.0,
                    s_nprogs, s_ntexs);
            game0 = game1;
#if defined(__vita__)
            {   // fifastreet: FIFS_AB=1 the constants' prefetch, 2 their range, 4 the NEON code, 8 indices by reference (D3D_INDEX_REF), 16 joined constants (D3D_CONST_MERGE), 32 the draw's shortcuts, 64 the bones on the fourth core, 128 whole blocks of constants without comparing, 256 depth loaded and stored only where needed, 512 only its load, 1024 the closer look at the texts, 2048 the pieces off the screen left out, or a sum: off and on by turns
                static int ab = -1, on = 1;
                extern int d3d_index_ref, d3d_const_merge, nv2a_pb_idxref_ok(void), g_fifs_skin, g_fifs_cull, g_fifs_ahead;
                extern uint32_t g_fifs_skin_wait_us, g_fifs_skin_game_us, g_fifs_skin_jobs, g_fifs_skin_wrong;
                fprintf(stderr, "[SKIN] %u jobs a frame, reader waited %.2f ms a frame, game %.2f, %u wrong\n", frames ? g_fifs_skin_jobs / frames : 0,
                        frames ? g_fifs_skin_wait_us / 1000.0 / frames : 0.0,
                        frames ? g_fifs_skin_game_us / 1000.0 / frames : 0.0, g_fifs_skin_wrong);
                g_fifs_skin_jobs = g_fifs_skin_wait_us = g_fifs_skin_game_us = 0;
                fprintf(stderr, "[TEXT] %.1f looks a frame at 8-bit textures, %u words\n", frames ? (double)s_p8_checks / frames : 0.0, frames ? s_p8_words / frames : 0);
                s_p8_checks = s_p8_words = 0;
                {
                    extern uint32_t g_fifs_pieces, g_fifs_pieces_out;
                    fprintf(stderr, "[CULL] %.0f pieces a frame, %.0f off the screen\n", frames ? (double)g_fifs_pieces / frames : 0.0, frames ? (double)g_fifs_pieces_out / frames : 0.0);
                    g_fifs_pieces = g_fifs_pieces_out = 0;
                }
                if (ab < 0) {
                    const char *e = getenv("FIFS_AB");
                    ab = e ? atoi(e) : 0;
                    if (ab & 8) d3d_index_ref = nv2a_pb_idxref_ok();
                }
                if (ab) {
                    fprintf(stderr, "[AB] %d was %s\n", ab, on ? "on" : "off");
                    on = !on;
                    if (ab & 1) g_fifs_const_pf = on;
                    if (ab & 2) g_fifs_const_range = on;
                    if (ab & 4) g_fifs_neon = on;
                    if (ab & 8) d3d_index_ref = on && nv2a_pb_idxref_ok();
                    if (ab & 16) d3d_const_merge = on;
                    if (ab & 32) g_fifs_draw = on;
                    if (ab & 64) g_fifs_skin = on;
                    if (ab & 128) g_fifs_const_blk = on;
                    if (ab & 256) vglDah2DepthPolicy(on);
                    if (ab & 512) vglDah2DepthPolicy(on ? 2 : 0);
                    if (ab & 1024) g_fifs_text_hash = on;
                    if (ab & 2048) g_fifs_cull = on;
                    if (ab & 4096) g_fifs_ahead = on;
                    if (ab & 8192) { extern uint32_t skin_spins; skin_spins = on ? 15000 : 3000; } if (ab & 16384) { extern int g_fifs_walk; g_fifs_walk = on; }
                }
            }
#endif
            {   /* build 94: the pushbuffer prefetch distance (RECOMP_PB_PF, RECOMP_PB_PF_AB) */
                extern uint32_t g_pb_pf_dist;
                static int ab = -1;
                static uint64_t t_ab;
                static int ab_i;
                if (ab < 0) {
                    const char *e = getenv("RECOMP_PB_PF");
                    if (e) g_pb_pf_dist = (uint32_t)atoi(e) & ~31u;
                    e = getenv("RECOMP_PB_PF_AB");
                    ab = e ? atoi(e) : 0;
                    t_ab = now;
                }
                fprintf(stderr, "[FPS]   pushbuffer prefetch: %u bytes ahead\n", (unsigned)g_pb_pf_dist);
                {   /* build 96: RECOMP_GPU_VC_STAGGER_AB */
                    static int vab = -1;
                    static uint64_t t_vab;
                    if (vab < 0) { const char *e = getenv("RECOMP_GPU_VC_STAGGER_AB"); vab = e ? atoi(e) : 0; t_vab = now; }
                    fprintf(stderr, "[FPS]   vertex cache checks: %s\n", s_vc_stagger > 0 ? "staggered" : "every draw");
                    if (vab > 0 && now - t_vab >= (uint64_t)vab * 1000000u) {
                        t_vab = now;
                        s_vc_stagger = s_vc_stagger > 0 ? 0 : 1;
                        fprintf(stderr, "[VCAB] staggered vertex cache checks %s from now\n", s_vc_stagger ? "on" : "off");
                    }
                }
                {   /* build 98: RECOMP_GPU_RCMEMO (default 1), RECOMP_GPU_RCMEMO_AB=<s> */
                    static int rab = -1;
                    static uint64_t t_rab;
                    if (rab < 0) {
                        const char *e = getenv("RECOMP_GPU_RCMEMO");
                        if (e) s_rcm_on = e[0] != '0';
                        e = getenv("RECOMP_GPU_RCMEMO_AB");
                        rab = e ? atoi(e) : 0;
                        t_rab = now;
                    }
                    fprintf(stderr, "[FPS]   combiner answers: %s\n", s_rcm_on ? "remembered" : "worked out each time");
                    if (rab > 0 && now - t_rab >= (uint64_t)rab * 1000000u) {
                        t_rab = now;
                        s_rcm_on = !s_rcm_on;
                        fprintf(stderr, "[RCAB] remembered combiner answers %s from now\n", s_rcm_on ? "on" : "off");
                    }
                }
                {   /* build 97: RECOMP_PB_FASTRUN (default 1), RECOMP_PB_FASTRUN_AB=<s> */
                    extern int g_pb_fastrun;
                    static int fab = -1;
                    static uint64_t t_fab;
                    if (fab < 0) {
                        const char *e = getenv("RECOMP_PB_FASTRUN");
                        if (e) g_pb_fastrun = e[0] != '0';
                        e = getenv("RECOMP_PB_FASTRUN_AB");
                        fab = e ? atoi(e) : 0;
                        t_fab = now;
                    }
                    fprintf(stderr, "[FPS]   pushbuffer state runs: %s\n", g_pb_fastrun ? "one call" : "a call per command");
                    if (frames) {
                        fprintf(stderr, "[FPS]   textures read with a division in each pixel: %u a frame, as they come %u (%u of them by the product)\n", s_tw_div / frames, s_tw_direct / frames, s_tw_form3 / frames); s_tw_div = s_tw_direct = s_tw_form3 = 0;
                        fprintf(stderr, "[FPS]   texture binds per frame: %u sent, %u already bound%s\n", s_tb_sent / frames,
                                s_tb_kept / frames, s_tb_on > 0 ? "" : " (RECOMP_GPU_TEXBIND=0)");
                    }
                    s_tb_sent = s_tb_kept = 0;
                    if (fab > 0 && now - t_fab >= (uint64_t)fab * 1000000u) {
                        t_fab = now;
                        g_pb_fastrun = !g_pb_fastrun;
                        fprintf(stderr, "[PBFR] pushbuffer state runs %s from now\n", g_pb_fastrun ? "on" : "off");
                    }
                }
                if (ab > 0 && now - t_ab >= (uint64_t)ab * 1000000u) {
                    static const uint32_t dist[3] = { 0, 512, 1024 };
                    t_ab = now;
                    ab_i = (ab_i + 1) % 3;
                    g_pb_pf_dist = dist[ab_i];
                    fprintf(stderr, "[PBPF] prefetch distance %u from now\n", (unsigned)g_pb_pf_dist);
                } else if (ab > 0 && ab_i == 0 && g_pb_pf_dist != 0 && now - t_ab < 6000000u) {
                    g_pb_pf_dist = 0;          /* the A/B starts with the old behaviour */
                    fprintf(stderr, "[PBPF] prefetch distance 0 from now\n");
                }
            }
            if (s_tframes) {
                /* Milliseconds per frame on the GPU thread, by stage. */
                double f = 1000.0 * s_tframes;
                fprintf(stderr, "[FPS]   ms/frame: vsh %.2f  state %.2f (textures %.2f)  uniforms %.2f"
                                "  attribs %.2f  draw %.2f  cpu-raster %.2f  present %.2f  | executor total %.2f\n",
                        s_t_vsh / f, (s_t_prep - s_t_tex) / f, s_t_tex / f, s_t_unif / f,
                        s_t_attr / f, s_t_draw / f, s_t_flush / f, s_t_flip / f,
                        (double)(g_pb_busy_us - busy0) / (1000.0 * frames));
                fprintf(stderr, "[FPS]   draw stage: index upload %.2f  GL draw call %.2f ms/frame | GPU behind at flip: %.1f ms"
                                " | %.1f target switches, %.1f scissor changes, %.1f clears/frame%s%s\n",
                        s_t_idx / f, s_t_gldraw / f, s_gpuwait_n ? (double)s_t_gpuwait / 1000.0 / s_gpuwait_n : 0.0,
                        frames ? (double)s_fbo_switches / frames : 0.0,
                        frames ? (double)s_scissor_changes / frames : 0.0,
                        frames ? (double)s_gpu_clears / frames : 0.0,
                        s_expt_period > 0 ? " | experiment " : "",
                        s_expt_period > 0 ? (const char *[]){ "0", "1", "2", "3", "4", "5" }[s_expt_mode] : "");
            }
            {
                extern uint32_t g_pb_words_idx, g_pb_words_const, g_pb_words_prog, g_pb_words_other, g_pb_cmds;
                if (frames)
                    fprintf(stderr, "[FPS]   pushbuffer per frame: %u commands; words: %u index, %u constants, %u program, %u other\n",
                            g_pb_cmds / frames, g_pb_words_idx / frames, g_pb_words_const / frames,
                            g_pb_words_prog / frames, g_pb_words_other / frames);
                g_pb_words_idx = g_pb_words_const = g_pb_words_prog = g_pb_words_other = g_pb_cmds = 0;
                if (frames && s_vc_on > 0)
                    fprintf(stderr, "[FPS]   vertex cache per frame: %u reused, %u stored, %u dynamic, %u no room, %u no slot;"
                                    " %u records, allocation at %u KB (%u record-table fulls)"
                                    " | textures uploaded: %.1f/frame, %u KB/frame\n",
                            s_vc_hits / frames, s_vc_miss / frames, s_vc_dyn / frames, s_vc_nofit / frames,
                            s_vc_noentry / frames, s_vc_rec_n, (unsigned)(s_vc_head >> 10), s_vc_recs_full,
                            (double)s_tex_up_n / frames, s_tex_up_kb / frames);
                s_tex_up_n = s_tex_up_kb = 0;
                s_vc_hits = s_vc_miss = s_vc_dyn = 0;
                s_vc_nofit = s_vc_noentry = s_vc_recs_full = 0;
                if (s_ic_hits + s_ic_miss)
                    fprintf(stderr, "[FPS]   index cache per frame: %u reused, %u stored or changed (%u changed since stored), %u left uncached as changing, %u no room\n",
                            s_ic_hits / frames, s_ic_miss / frames, s_ic_changed / frames, s_ic_dyn / frames, s_ic_nofit / frames);
                s_ic_hits = s_ic_miss = s_ic_changed = s_ic_dyn = s_ic_nofit = 0;
                if (frames)
                    fprintf(stderr, "[FPS]   vertex packing per frame: %u draws (%u inline, %u sent as they are), %u vertices (%u indices), %u KB; largest %u vertices\n",
                            s_pk_draws / frames, s_pk_inline / frames, s_pk_direct / frames, s_pk_verts / frames, s_pk_used / frames,
                            (s_pk_bytes / frames) >> 10, s_pk_max);
                s_pk_draws = s_pk_inline = s_pk_verts = s_pk_bytes = s_pk_used = s_pk_max = s_pk_direct = 0;
            }
#if defined(__vita__)
            {   /* vitaGL's uniform pool (one 4 MB segment per display buffer) */
                extern uint32_t vgl_unif_frame_peak, vgl_unif_overflows;
                extern uint32_t vgl_layout_hits, vgl_layout_misses;   /* vitaGL's vertex layout cache */
                fprintf(stderr, "[FPS]   uniform data: peak %u KB/frame, %u overflows | vertex layouts: %u reused, %u rebuilt per frame\n",
                        vgl_unif_frame_peak >> 10, vgl_unif_overflows,
                        frames ? vgl_layout_hits / frames : 0, frames ? vgl_layout_misses / frames : 0);
                vgl_unif_frame_peak = 0;
                vgl_layout_hits = vgl_layout_misses = 0;
            }
#endif
            s_t_vsh = s_t_prep = s_t_tex = s_t_unif = s_t_attr = s_t_draw = s_t_flip = s_t_flush = 0;
            if (frames && s_at_tested)
                fprintf(stderr, "[FPS]   alpha test: %u draws/frame have it, %u drop it as blended effects, %u as provably passing; vertex range scans %u/frame (%u vertices; %u reused, %u rescanned after a change); slice evaluations %u/frame (%u remembered); settled early %u pass / %u fail, %u without reading vertices\n",
                        s_at_tested / frames, s_at_skip_blend / frames, s_at_skip_proof / frames,
                        s_range_scans / frames, s_range_verts / frames, s_range_hits / frames, s_range_changed / frames,
                        s_slm_miss / frames, s_slm_hits / frames, s_at_early_pass / frames, s_at_early_fail / frames, s_at_noscan / frames);
            if (frames && s_at_glow)
                fprintf(stderr, "[FPS]   glow passes drawn without an alpha test that discards them whole: %.2f/frame\n",
                        (double)s_at_glow / frames);
            s_at_glow = 0;
            if (frames && (s_rcm_hits + s_rcm_miss))
                fprintf(stderr, "[FPS]   alpha test combiner range evaluations: %u/frame (%u remembered); material answers %u remembered, %u worked out\n",
                        (s_rcm_hits + s_rcm_miss) / frames, s_rcm_hits / frames, s_atm_hits / frames, s_atm_miss / frames);
            s_rcm_hits = s_rcm_miss = 0;
            s_atm_hits = s_atm_miss = 0;
            if (frames && s_vis_tests) {   /* build 126: the title's visibility tests (flares, glare) */
                uint32_t vs[3];
                glq_vis_stats(vs);
                fprintf(stderr, "[FPS]   visibility tests: %u/frame, %u%% answered (mean %u px); queries made %u, read %u, none free %u\n",
                        s_vis_tests / frames, s_vis_known * 100u / s_vis_tests, s_vis_known ? s_vis_px / s_vis_known : 0,
                        vs[0], vs[1], vs[2]);
                s_vis_tests = s_vis_known = s_vis_px = 0;
            }
            shc_report();          /* build 130 */
            s_at_tested = s_at_skip_blend = s_at_skip_proof = 0;
            s_at_early_pass = s_at_early_fail = s_at_noscan = 0;
            s_range_scans = s_range_hits = s_range_changed = 0; s_slm_hits = s_slm_miss = 0; s_range_verts = 0;
            if (s_tframes) {
                double f2 = (double)s_tframes * 1000.0;
                fprintf(stderr, "[FPS]   state detail ms/frame: surface %.2f  alpha-test analysis %.2f  program lookup %.2f  fixed-function %.2f  pair %.2f\n",
                        s_t_surf / f2, s_t_atest / f2, s_t_progf / f2, s_t_ff / f2, s_t_pair / f2);
            }
            s_t_surf = s_t_atest = s_t_progf = s_t_ff = s_t_pair = 0;
            s_t_idx = s_t_gldraw = s_t_gpuwait = 0; s_gpuwait_n = 0; s_fbo_switches = 0;
            s_scissor_changes = 0; s_gpu_clears = 0;
            s_tframes = 0;
#if defined(__linux__)
            { extern void thread_prof_dump_now(void); thread_prof_dump_now(); }
#endif
#if !defined(__vita__)
            slowm_report(frames);
#endif
            t0 = now; busy0 = g_pb_busy_us; draws0 = s_gpu_draws; frames = 0;
            /* (build 108: the auto-suspend tick moved to the log writer, vita_main.c -- off this thread) */
            {
                const uint32_t d = (uint32_t)(gpu_now_us() - t_rep);
                g_gpu_report_us += d;
                fprintf(stderr, "[FPS]   (this report: %.2f ms on the GPU thread)\n", d / 1000.0);
            }
        }
    }
    return 1;
}

/* ======================================================================
 * Vertex programs on the GPU (RECOMP_GPU_VSH, default on with RECOMP_GPU)
 *
 * The NV2A vertex program is translated to a GLSL vertex shader -- the same
 * decode as nv2a_vsh_interp.c, emitted as code instead of executed -- and
 * the title's vertex arrays go to the GPU as they are. The program's own
 * epilogue leaves oPos in screen space divided by w; multiplying back by w
 * (as the fragment path's vertex shader does) gives the GPU homogeneous
 * coordinates, so it clips and interpolates perspective-correctly by itself.
 * ====================================================================== */

typedef struct GpuVsh {
    uint32_t hash, gen, attr_fmt, fog_key, attr_sz;
    GLuint vs;                 /* compiled vertex shader */
    int used_inputs;
    /* Constants the program reads, in the order of its c[] array: a program
     * that indexes c[] relative to a0 gets all 192 (ncon < 0). The rest get
     * only what they read -- typically a dozen vec4s instead of 192, which
     * is what the Vita copies into its uniform ring for every draw. */
    int ncon;
    uint8_t con[192];
    uint8_t tw_written;        /* bit n: the program writes oTn.w (else it stays 1: see s_tdirect) */
    /* build 127: an oTn.w that is 1 for some constant values (vsh_alpha_analyze): form 1 = c[tw_c].comp
     * (1 when that is 1.0), form 2 = 1 + c[tw_c].comp (1 when that is 0) -- the game's bloom passes write
     * oTn = (uv, 0, 1) + c[n] with c[n].w = 0; checked per draw (gpu_draw_program) */
    uint8_t tw_f[4], tw_c[4], tw_comp[4];
    uint8_t d0_unit;           /* oD0 is a D3DCOLOR (or 0, 1) as it came: inside [0,1] (gpu_lean) */
    uint8_t d1_zero;           /* build 127: oD1 is (0,0,0,1) whatever the inputs (vsh_alpha_analyze) */
    int vs_job; char *src; uint32_t need; int nvars; struct { uint32_t need; GLuint vs; int job; } vars[8];   /* (gpu_vsh_pick; vs_job -1: nobody asked yet) build 130: vs still compiling on the compiler thread (nv2a_shc.inc) */
    /* Where oD0.w and oD1.w (diffuse and specular alpha) come from, worked
     * out once per program (vsh_alpha_analyze): for skipping an alpha test
     * that cannot fail. kind: 0 never written (1.0), 1 a constant c[a].comp b,
     * 2 input V[a] component b, 3 anything else. neg: negated on the way. */
    uint8_t dw_kind[2], dw_a[2], dw_b[2], dw_neg[2];
    /* The same for the blue of oD0 and oB0 (front and back diffuse): what a
     * shadow-volume pass adds to the stencil byte (gpu_sv_ops). */
    uint8_t sb_kind[2], sb_a[2], sb_b[2], sb_neg[2];
    /* The instructions oD0.w/oD1.w depend on (program slots, in order), for
     * evaluating them over value ranges per draw (vsh_alpha_slice_eval). */
    uint8_t slice[NV2A_VSH_SLOTS];
    uint8_t slice_need[NV2A_VSH_SLOTS];  /* result components wanted: MAC low nibble, ILU high */
    uint8_t noscan_fail, noscan_skip;  /* gpu_atest_never_fails: how the no-scan try has gone */
    uint8_t nslice, slice_ok, dw_set[2];
    /* What the slice reads, for memoising its evaluation: constant slots
     * and input (register << 2 | component) pairs. sl_state: 0 not listed
     * yet, 1 listed, 2 not memoisable (relative addressing, too many). */
    uint8_t sl_state, nsl_c, nsl_in;
    uint8_t sl_c[48], sl_in[48];
    /* The slice decoded once (build 26): its evaluation used to take every
     * field out of the instruction words again for every draw, and work
     * out all four components of every result where one was wanted. */
    uint8_t sl_ncomp;                    /* instructions in sl_ins, 0: use the words */
    struct GpuSlIns {
        uint8_t mac, ilu, mac_mask, ilu_mask, tdst, it, oslot, omask, out_il;
        uint8_t need_m, need_il;          /* components wanted from MAC and ILU */
        uint8_t sm[3];                    /* source components read */
        uint8_t mux[3], reg[3], neg[3], vin[3], rel[3];
        uint8_t swz[3][4];
        uint8_t ci[3];
    } sl_ins[48];
} GpuVsh;

/* The blue of oD0 (i 0) or oB0 (i 1) when it is a constant (gpu_sv_ops). */
static int gpu_sv_blue(const struct GpuVsh *v, int i, float *out)
{
    float x;
    if (!v) return 0;
    switch (v->sb_kind[i]) {
    case 0: x = 1.0f; break;
    case 1: x = v->sb_a[i] == 0xFF ? 0.0f : nv2a_vsh_constant(v->sb_a[i])[v->sb_b[i] & 3]; break;
    default: return 0;
    }
    *out = v->sb_neg[i] ? -x : x;
    return 1;
}
static int s_vsh_cmap[192];    /* constant -> slot while a program is translated */
static int s_vsh_cfull;        /* ... or 1: the program keeps all 192 */
/* Relative constants (c[a0.x + K]): the offsets K the program uses, and whether a0 is clamped once
 * where it is set, so that every c[areg + K] is in range, instead of clamping each access (build
 * 88: the skinned programs' palette reads spent ~230 of their 340-387 Vita instructions on
 * per-access float clamps; 106-151 with one clamp). The same values for every in-range index.
 * RECOMP_GPU_RELONCE=0: per access as before. */
static int s_vsh_kmin, s_vsh_kmax, s_vsh_relonce; static int vsh_viewport_end(uint32_t start, uint32_t *pmul, uint32_t *pmad); static void vsh_end_text(Sb *b); static uint32_t s_vsh_lit_k, gpu_vsh_lit(uint32_t gen, uint32_t start); static void vsh_lit_text(Sb *b, size_t at, int vend); enum { VSH_LIT = 0x10000 };   // (at the end of the file)
#define GPU_MAX_VSH 256
static GpuVsh s_vshs[GPU_MAX_VSH];
#define GPU_VSH_HT 1024
static int16_t s_vsh_ht[GPU_VSH_HT];     /* index + 1 into s_vshs */
static int s_nvshs;
static uint32_t s_vsh_cur_gen = 0xFFFFFFFFu, s_vsh_cur_hash;

static int gpu_vsh_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_VSH");
        on = e ? atoi(e) > 0 : 1;
    }
    return on;
}

static uint32_t vfield(const uint32_t *ins, int dw, int lo, int width)
{
    return (ins[dw] >> lo) & ((1u << width) - 1u);
}

static void vsh_src(Sb *b, const uint32_t *ins, int which)
{
    static const char sw[] = "xyzw";
    uint32_t neg, swz, mux, reg;
    if (which == 0) {
        neg = vfield(ins, 1, 8, 1); swz = vfield(ins, 1, 0, 8);
        mux = vfield(ins, 2, 26, 2); reg = vfield(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = vfield(ins, 2, 25, 1); swz = vfield(ins, 2, 17, 8);
        mux = vfield(ins, 2, 11, 2); reg = vfield(ins, 2, 13, 4);
    } else {
        neg = vfield(ins, 2, 10, 1); swz = vfield(ins, 2, 2, 8);
        mux = vfield(ins, 3, 28, 2);
        reg = (vfield(ins, 2, 0, 2) << 2) | vfield(ins, 3, 30, 2);
    }
    sb_add(b, neg ? "(-" : "(");
    if (mux == 1)
        sb_add(b, reg == 12 ? "oPos" : "R%u", reg < 12 ? reg : 0);
    else if (mux == 2)
        sb_add(b, "V%u", vfield(ins, 1, 9, 4));
    else {
        uint32_t ci = vfield(ins, 1, 13, 8);
        if (vfield(ins, 3, 1, 1)) {
            if (s_vsh_relonce)          /* areg is clamped where it is set (case 13) */
                sb_add(b, "c[areg + %u]", ci - (uint32_t)s_vsh_kmin);
            else
                sb_add(b, "c[int(clamp(float(areg + %u), 0.0, 191.0))]", ci);
        }
        else if (s_vsh_cfull)
            sb_add(b, "c[%u]", ci < 192 ? ci : 0);
        else
            sb_add(b, "c[%d]", s_vsh_cmap[ci < 192 ? ci : 0]);
    }
    sb_add(b, ".%c%c%c%c)", sw[(swz >> 6) & 3], sw[(swz >> 4) & 3], sw[(swz >> 2) & 3], sw[swz & 3]);
}

static const char *k_vreg[13] = { "R0","R1","R2","R3","R4","R5","R6","R7","R8","R9","R10","R11","oPos" };

static const char *vsh_mask(uint32_t m)
{
    static char s[6];
    int n = 0;
    if (m & 8) s[n++] = 'x';
    if (m & 4) s[n++] = 'y';
    if (m & 2) s[n++] = 'z';
    if (m & 1) s[n++] = 'w';
    s[n] = 0;
    return s;
}

/* Which of an instruction's three sources its operations actually read
 * (bit 0 = A, 1 = B, 2 = C). The others are not emitted at all, so a stale
 * register or constant field in an unused source costs nothing. */
static unsigned vsh_reads(const uint32_t *ins)
{
    uint32_t mac = vfield(ins, 1, 21, 4), ilu = vfield(ins, 1, 25, 3);
    unsigned r = 0;
    if (mac >= 1 && mac <= 13) r |= 1;
    if (mac == 2 || (mac >= 4 && mac <= 12)) r |= 2;
    if (mac == 3 || mac == 4 || ilu) r |= 4;
    return r;
}

static uint32_t vsh_src_mux(const uint32_t *ins, int which)
{
    return which == 0 ? vfield(ins, 2, 26, 2) : which == 1 ? vfield(ins, 2, 11, 2) : vfield(ins, 3, 28, 2);
}

static GLuint gpu_vsh_compile(uint32_t start, uint32_t attr_fmt, uint32_t fog_key, uint32_t attr_sz, int *used,
                              GpuVsh *vo)
{
    static const char *outs[13] = { "oPos", 0, 0, "oD0", "oD1", "oFog", "oPts", "oB0", "oB1",
                                    "oT0", "oT1", "oT2", "oT3" };
    Sb b = {0};
    gpu_tc_flags();
    vo->tw_written = 0;
    uint32_t s, used_in = 0;
    GLuint sh;
    int i;

    /* which inputs and constants are read */
    s_vsh_kmin = 1 << 20; s_vsh_kmax = -1;
    {
        int rel = 0, w;
        uint8_t usedc[192];
        memset(usedc, 0, sizeof usedc);
        for (s = start; s < NV2A_VSH_SLOTS; s++) {
            const uint32_t *ins = nv2a_vsh_slot(s);
            unsigned rd = vsh_reads(ins);
            for (w = 0; w < 3; w++) {
                uint32_t mux = vsh_src_mux(ins, w);
                if (!(rd & (1u << w)))
                    continue;
                if (mux == 2)
                    used_in |= 1u << vfield(ins, 1, 9, 4);
                else if (mux != 1) {
                    uint32_t ci = vfield(ins, 1, 13, 8);
                    if (vfield(ins, 3, 1, 1)) {
                        rel = 1;
                        if ((int)ci < s_vsh_kmin) s_vsh_kmin = (int)ci;
                        if ((int)ci > s_vsh_kmax) s_vsh_kmax = (int)ci;
                    }
                    else usedc[ci < 192 ? ci : 0] = 1;
                }
            }
            if (vfield(ins, 3, 0, 1)) break;
        }
        vo->ncon = 0;
        s_vsh_cfull = rel;
        {
            const char *e = getenv("RECOMP_GPU_RELONCE");
            s_vsh_relonce = rel && (!e || e[0] != '0') && s_vsh_kmax >= s_vsh_kmin && s_vsh_kmax - s_vsh_kmin <= 191;
        }
        if (rel)
            vo->ncon = -1;
        else
            for (i = 0; i < 192; i++)
                if (usedc[i]) {
                    s_vsh_cmap[i] = vo->ncon;
                    vo->con[vo->ncon++] = (uint8_t)i;
                }
    }
    *used = (int)used_in;
    for (i = 0; i < 16; i++)
        if (used_in & (1u << i))
            sb_add(&b, "attribute vec4 a%d;\n", i);
    sb_add(&b, "uniform vec4 c[%d];\n", vo->ncon < 0 ? 192 : vo->ncon > 0 ? vo->ncon : 1);
    if (s_dbg_period > 0) sb_add(&b, "uniform vec4 u_vdbg;\n");    /* build 121: the probe's register view */
    sb_add(&b, "uniform vec4 u_vp;\nuniform vec4 u_fogp;\nuniform vec4 u_tsv[4];\n"
               "varying vec4 v_d0; varying vec4 v_d1; varying float v_fog;\n"
               "varying vec4 v_t0; varying vec4 v_t1; varying vec4 v_t2; varying vec4 v_t3;\n"
               "void main() {\n"
               "  vec4 R0=vec4(0.0),R1=vec4(0.0),R2=vec4(0.0),R3=vec4(0.0),R4=vec4(0.0),R5=vec4(0.0);\n"
               "  vec4 R6=vec4(0.0),R7=vec4(0.0),R8=vec4(0.0),R9=vec4(0.0),R10=vec4(0.0),R11=vec4(0.0);\n"
               "  vec4 oPos=vec4(0.0), oD0=vec4(0.0,0.0,0.0,1.0), oD1=vec4(0.0,0.0,0.0,1.0), oFog=vec4(0.0);\n"
               "  vec4 oPts=vec4(0.0), oB0=vec4(0.0), oB1=vec4(0.0);\n"
               "  vec4 oT0=vec4(0.0,0.0,0.0,1.0), oT1=vec4(0.0,0.0,0.0,1.0), oT2=vec4(0.0,0.0,0.0,1.0), oT3=vec4(0.0,0.0,0.0,1.0);\n"
               "  int areg = 0;\n");
    for (i = 0; i < 16; i++)
        if (used_in & (1u << i))
        {
            /* Components the vertex buffer does not supply read as 0,0,0,1
             * in GL. The Vita's GPU leaves them undefined, and a position
             * fed as xyz with a stray w makes every 4x4 transform wrong --
             * the "exploded" world of build 6 -- so pad them here. */
            uint32_t sz = ((attr_sz >> (2 * i)) & 3u) + 1u;
            if ((attr_fmt >> i) & 1)
                sb_add(&b, "  vec4 V%d = a%d.bgra;\n", i, i);
            else if (sz == 1)
                sb_add(&b, "  vec4 V%d = vec4(a%d.x, 0.0, 0.0, 1.0);\n", i, i);
            else if (sz == 2)
                sb_add(&b, "  vec4 V%d = vec4(a%d.xy, 0.0, 1.0);\n", i, i);
            else if (sz == 3)
                sb_add(&b, "  vec4 V%d = vec4(a%d.xyz, 1.0);\n", i, i);
            else
                sb_add(&b, "  vec4 V%d = a%d;\n", i, i);
        }
    const size_t lit_at = b.n; const int lit = (fog_key & VSH_LIT) != 0; fog_key &= ~(uint32_t)VSH_LIT; uint32_t vmul = NV2A_VSH_SLOTS, vmad = NV2A_VSH_SLOTS; const int vend = vsh_viewport_end(start, &vmul, &vmad); for (s = start; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = nv2a_vsh_slot(s);
        uint32_t mac = vfield(ins, 1, 21, 4), ilu = vfield(ins, 1, 25, 3);
        uint32_t mac_mask = vfield(ins, 3, 24, 4), ilu_mask = vfield(ins, 3, 16, 4);
        uint32_t tdst = vfield(ins, 3, 20, 4);
        uint32_t omask = vfield(ins, 3, 12, 4), oaddr = vfield(ins, 3, 3, 8);
        unsigned rd = vsh_reads(ins);
        sb_add(&b, "  { vec4 A="); if (rd & 1) vsh_src(&b, ins, 0); else sb_add(&b, "vec4(0.0)");
        sb_add(&b, "; vec4 B="); if (rd & 2) vsh_src(&b, ins, 1); else sb_add(&b, "vec4(0.0)");
        sb_add(&b, "; vec4 C="); if (rd & 4) vsh_src(&b, ins, 2); else sb_add(&b, "vec4(0.0)");
        sb_add(&b, ";\n    vec4 m = A; vec4 il = C; float x = C.x;\n");
        switch (mac) {
        case 2: sb_add(&b, "    m = A*B;\n"); break;
        case 3: sb_add(&b, "    m = A+C;\n"); break;
        case 4: sb_add(&b, "    m = A*B+C;\n"); break;
        case 5: sb_add(&b, "    m = vec4(dot(A.xyz,B.xyz));\n"); break;
        case 6: sb_add(&b, "    m = vec4(dot(A.xyz,B.xyz)+B.w);\n"); break;
        case 7: sb_add(&b, "    m = vec4(dot(A,B));\n"); break;
        case 8: sb_add(&b, "    m = vec4(1.0, A.y*B.y, A.z, B.w);\n"); break;
        case 9: sb_add(&b, "    m = min(A,B);\n"); break;
        case 10: sb_add(&b, "    m = max(A,B);\n"); break;
        case 11: sb_add(&b, "    m = vec4(1.0)-step(B,A);\n"); break;
        case 12: sb_add(&b, "    m = step(B,A);\n"); break;
        case 13:
        {   /* build 136: RECOMP_GPU_ARL_EPS=<x> -- the margin added before the floor (default 0.001) */
            static char eps[24];
            if (!eps[0]) {
                const char *e = getenv("RECOMP_GPU_ARL_EPS");
                snprintf(eps, sizeof eps, "%s", e && atof(e) > 0.0 && atof(e) < 1.0 ? e : "0.001");
            }
            if (s_vsh_relonce)
                /* fifastreet: the lowest offset is added here -- this title's indices go down to -96, and
                 * the Vita read the wrong row for a negative index (c[areg + 96]) */
                sb_add(&b, "    areg = int(clamp(floor(A.x+%d.0+%s), 0.0, %d.0));\n", s_vsh_kmin, eps, 191 - s_vsh_kmax + s_vsh_kmin);
            else
                sb_add(&b, "    areg = int(floor(A.x+%s));\n", eps);
        }
            break;
        default: break;
        }
        switch (ilu) {
        case 2: sb_add(&b, "    il = vec4(1.0/x);\n"); break;
        case 3: sb_add(&b, "    { float f = 1.0/x; il = vec4(sign(f)*clamp(abs(f), 5.42101e-20, 1.884467e19)); }\n"); break;
        case 4: sb_add(&b, "    il = vec4(inversesqrt(abs(x)));\n"); break;
        case 5: sb_add(&b, "    il = vec4(exp2(floor(x)), x-floor(x), exp2(x), 1.0);\n"); break;
        case 6: sb_add(&b, "    { float ax = abs(x); float e = floor(log2(ax)); il = vec4(e, ax/exp2(e), log2(ax), 1.0); }\n"); break;
        case 7: sb_add(&b, "    il = vec4(1.0, max(C.x,0.0), C.x > 0.0 ? pow(max(C.y,0.0), clamp(C.w,-127.9961,127.9961)) : 0.0, 1.0);\n"); break;
        default: break;
        }
        if (s == vmul || s == vmad) { if (tdst == 12) mac_mask = 0; if (vfield(ins, 3, 11, 1) && !oaddr) omask = 0; }   if (mac && mac != 13 && mac_mask && tdst <= 12)
            sb_add(&b, "    %s.%s = m.%s;\n", k_vreg[tdst], vsh_mask(mac_mask), vsh_mask(mac_mask));
        if (ilu && ilu_mask) {
            uint32_t it = mac ? 1u : tdst;
            if (it <= 12)
                sb_add(&b, "    %s.%s = il.%s;\n", k_vreg[it], vsh_mask(ilu_mask), vsh_mask(ilu_mask));
        }
        if (omask && vfield(ins, 3, 11, 1) && oaddr < 13 && outs[oaddr]) {
            const char *src = vfield(ins, 3, 2, 1) ? "il" : "m";
            if (oaddr >= 9 && (omask & 1)) vo->tw_written |= (uint8_t)(1u << (oaddr - 9));
            sb_add(&b, "    %s.%s = %s.%s;\n", outs[oaddr], vsh_mask(omask), src, vsh_mask(omask));
        }
        sb_add(&b, "  }\n");
        if (vfield(ins, 3, 0, 1)) break;
    }
    if (lit) vsh_lit_text(&b, lit_at, vend);   /* fog factor as fog_factor() computes it: u_fogp = (enable, px, py, -) */
    sb_add(&b, "  float d = oFog.x, f;\n");
    switch (fog_key) {
    case 0x800: case 0x802: sb_add(&b, "  f = u_fogp.y + exp2(d*u_fogp.z*16.0) - 1.5;\n"); break;
    case 0x801: case 0x803: sb_add(&b, "  f = u_fogp.y + exp2(-d*d*u_fogp.z*u_fogp.z*32.0) - 1.5;\n"); break;
    default:                sb_add(&b, "  f = u_fogp.y + d*u_fogp.z - 1.0;\n"); break;
    }
    if (fog_key == 0x802 || fog_key == 0x803 || fog_key == 0x804)
        sb_add(&b, "  f = abs(f);\n");
    char vdbg[640] = "";
    if (s_dbg_period > 0)              /* build 121: u_vdbg.x = 1 + register (R0..R11; 13 = input 1) as v_d0 */
        snprintf(vdbg, sizeof vdbg,
                 "  if (u_vdbg.x > 0.5) { float k_ = u_vdbg.x - 1.0;\n"
                 "    vec4 r_ = k_ < 0.5 ? R0 : k_ < 1.5 ? R1 : k_ < 2.5 ? R2 : k_ < 3.5 ? R3 : k_ < 4.5 ? R4 : k_ < 5.5 ? R5 :\n"
                 "              k_ < 6.5 ? R6 : k_ < 7.5 ? R7 : k_ < 8.5 ? R8 : k_ < 9.5 ? R9 : k_ < 10.5 ? R10 : k_ < 11.5 ? R11 : %s;\n"
                 "    oD0 = vec4(clamp(r_.xyz*0.5+0.5, 0.0, 1.0), clamp(length(r_.xyz)*0.25, 0.004, 1.0)); }\n",
                 (used_in & 2u) ? "V1" : "vec4(0.0)");
    sb_add(&b, "  v_fog = u_fogp.x > 0.5 ? clamp(f, 0.0, 1.0) : 1.0;\n"); if (vend) vsh_end_text(&b); else sb_add(&b,
               "  float w = oPos.w;\n"
               "  gl_Position = vec4((oPos.x * u_vp.x - 1.0) * w, (oPos.y * u_vp.y - 1.0) * w,\n"
               "                     (oPos.z * u_vp.z * 2.0 - 1.0) * w, w);\n"); sb_add(&b,
               "%s"
               "  v_d0 = oD0; v_d1 = oD1;\n"
               "  v_t0 = vec4(oT0.xy*u_tsv[0].xy, oT0.zw); v_t1 = vec4(oT1.xy*u_tsv[1].xy, oT1.zw);\n"
               "  v_t2 = vec4(oT2.xy*u_tsv[2].xy, oT2.zw); v_t3 = vec4(oT3.xy*u_tsv[3].xy, oT3.zw);\n}\n",
               vdbg);
    if (gpu_trim_on() && (vo->src = strdup(b.p))) { sh = 0; vo->vs_job = -1; } else sh = gpu_compile_or_queue(GL_VERTEX_SHADER, b.p, vo ? &vo->vs_job : NULL);
    free(b.p);
    return sh;
}

/* Symbolic run of the vertex program for the w components of oD0/oD1: each
 * register component is "zero", "one", "constant c[i].j", "input V[n].j" or
 * "unknown"; moves carry them, a multiply by one or zero and an add of zero
 * are seen through, everything else is unknown. Most programs set the
 * diffuse alpha from a material constant or from the vertex colour, which
 * this follows; a lit or computed alpha comes out unknown. */
enum { VS_ZERO, VS_ONE, VS_CREF, VS_ATTR, VS_UNK };
typedef struct { uint8_t k, a, b, neg; } VSym;
static VSym vsym_mul(VSym x, VSym y)
{
    VSym u = { VS_UNK, 0, 0, 0 };
    if (x.k == VS_ZERO || y.k == VS_ZERO) { VSym z = { VS_ZERO, 0, 0, 0 }; return z; }
    if (x.k == VS_ONE && !x.neg) return y;
    if (y.k == VS_ONE && !y.neg) return x;
    return u;
}
static VSym vsym_add(VSym x, VSym y)
{
    VSym u = { VS_UNK, 0, 0, 0 };
    if (x.k == VS_ZERO) return y;
    if (y.k == VS_ZERO) return x;
    return u;
}
static void vsh_alpha_analyze(uint32_t start, uint32_t attr_fmt, uint32_t attr_sz, GpuVsh *vo)
{
    VSym R[13][4], od[3][4], otw[4];
    uint32_t s;
    int i, j;
    memset(R, 0, sizeof R);                              /* VS_ZERO */
    for (i = 0; i < 4; i++) { otw[i].k = VS_ONE; otw[i].a = otw[i].b = otw[i].neg = 0; }   /* oTn.w starts at 1 */
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 4; j++) { od[i][j].k = VS_ZERO; od[i][j].a = od[i][j].b = od[i][j].neg = 0; }
        if (i < 2) od[i][3].k = VS_ONE;                  /* oD0/oD1 start at (0,0,0,1), oB0 at 0 */
    }
    for (j = 0; j < 4; j++) R[12][j].k = VS_UNK;         /* oPos */
    for (s = start; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = nv2a_vsh_slot(s);
        uint32_t mac = vfield(ins, 1, 21, 4), ilu = vfield(ins, 1, 25, 3);
        uint32_t mac_mask = vfield(ins, 3, 24, 4), ilu_mask = vfield(ins, 3, 16, 4);
        uint32_t tdst = vfield(ins, 3, 20, 4);
        uint32_t omask = vfield(ins, 3, 12, 4), oaddr = vfield(ins, 3, 3, 8);
        VSym src[3][4], m[4], il[4];
        int w;
        for (w = 0; w < 3; w++) {
            uint32_t neg, swz, mux, reg;
            if (w == 0) { neg = vfield(ins, 1, 8, 1); swz = vfield(ins, 1, 0, 8); mux = vfield(ins, 2, 26, 2); reg = vfield(ins, 2, 28, 4); }
            else if (w == 1) { neg = vfield(ins, 2, 25, 1); swz = vfield(ins, 2, 17, 8); mux = vfield(ins, 2, 11, 2); reg = vfield(ins, 2, 13, 4); }
            else { neg = vfield(ins, 2, 10, 1); swz = vfield(ins, 2, 2, 8); mux = vfield(ins, 3, 28, 2);
                   reg = (vfield(ins, 2, 0, 2) << 2) | vfield(ins, 3, 30, 2); }
            for (j = 0; j < 4; j++) {
                uint32_t c = (swz >> (6 - 2 * j)) & 3;
                VSym x = { VS_UNK, 0, 0, 0 };
                if (mux == 1)
                    x = R[reg < 12 ? reg : 12][c];
                else if (mux == 2) {
                    uint32_t n = vfield(ins, 1, 9, 4), sz = ((attr_sz >> (2 * n)) & 3u) + 1u;
                    if ((attr_fmt >> n) & 1) {            /* D3DCOLOR: V = a.bgra */
                        static const uint8_t bgra[4] = { 2, 1, 0, 3 };
                        x.k = VS_ATTR; x.a = (uint8_t)n; x.b = bgra[c];
                    } else if (c >= sz)
                        x.k = c == 3 ? VS_ONE : VS_ZERO;
                    else { x.k = VS_ATTR; x.a = (uint8_t)n; x.b = (uint8_t)c; }
                } else if (!vfield(ins, 3, 1, 1)) {
                    x.k = VS_CREF; x.a = (uint8_t)vfield(ins, 1, 13, 8); x.b = (uint8_t)c;
                }
                if (neg && x.k != VS_ZERO) {
                    if (x.k == VS_ONE) x.k = VS_UNK; else x.neg ^= 1;
                }
                src[w][j] = x;
            }
        }
        for (j = 0; j < 4; j++) {
            VSym u = { VS_UNK, 0, 0, 0 };
            switch (mac) {
            case 1: m[j] = src[0][j]; break;
            case 2: m[j] = vsym_mul(src[0][j], src[1][j]); break;
            case 3: m[j] = vsym_add(src[0][j], src[2][j]); break;
            case 4: m[j] = vsym_add(vsym_mul(src[0][j], src[1][j]), src[2][j]); break;
            default: m[j] = u; break;
            }
            il[j] = ilu == 1 ? src[2][j] : u;          /* ILU MOV passes C through */
        }
        if (mac && mac != 13 && mac_mask && tdst <= 12)
            for (j = 0; j < 4; j++) if (mac_mask & (8u >> j)) R[tdst][j] = m[j];
        if (ilu && ilu_mask) {
            uint32_t it = mac ? 1u : tdst;
            if (it <= 12)
                for (j = 0; j < 4; j++) if (ilu_mask & (8u >> j)) R[it][j] = il[j];
        }
        if (omask && vfield(ins, 3, 11, 1) && (oaddr == 3 || oaddr == 4 || oaddr == 7)) {
            const VSym *sv = vfield(ins, 3, 2, 1) ? il : m;
            int o = oaddr == 7 ? 2 : (int)oaddr - 3;
            for (j = 0; j < 4; j++) if (omask & (8u >> j)) od[o][j] = sv[j];
        }
        if (omask && vfield(ins, 3, 11, 1) && oaddr >= 9 && oaddr <= 12 && (omask & 1)) {
            const int from_il = vfield(ins, 3, 2, 1) != 0, t = (int)oaddr - 9;
            VSym x = { VS_UNK, 0, 0, 0 }, y = { VS_UNK, 0, 0, 0 };
            otw[t] = (from_il ? il : m)[3];
            vo->tw_f[t] = 0;
            if (from_il ? ilu == 1 : mac == 1) {               /* MOV */
                x = from_il ? src[2][3] : src[0][3];
                if (x.k == VS_CREF && !x.neg) { vo->tw_f[t] = 1; vo->tw_c[t] = x.a; vo->tw_comp[t] = x.b; }
            } else if (!from_il && mac == 2) {                 /* fifastreet: MUL by a constant that is 1 (from Shrek 2) */
                x = vsym_mul(src[0][3], src[1][3]);
                if (x.k == VS_CREF && !x.neg) { vo->tw_f[t] = 3; vo->tw_c[t] = x.a; vo->tw_comp[t] = x.b; }
            } else if (!from_il && (mac == 3 || mac == 4)) {    /* ADD, MAD: one + a constant */
                x = mac == 3 ? src[0][3] : vsym_mul(src[0][3], src[1][3]);
                y = src[2][3];
                if (y.k == VS_ONE && !y.neg) { VSym z = x; x = y; y = z; }
                if (x.k == VS_ONE && !x.neg && y.k == VS_CREF && !y.neg) {
                    vo->tw_f[t] = 2; vo->tw_c[t] = y.a; vo->tw_comp[t] = y.b;
                }
            }
        }

        if (vfield(ins, 3, 0, 1)) break;
    }
    for (i = 0; i < 2; i++) {
        VSym x = od[i][3];
        vo->dw_neg[i] = x.neg; vo->dw_a[i] = x.a; vo->dw_b[i] = x.b;
        vo->dw_kind[i] = x.k == VS_ONE && !x.neg ? 0 : x.k == VS_CREF ? 1 : x.k == VS_ATTR ? 2 : 3;
        if (x.k == VS_ZERO) { vo->dw_kind[i] = 1; vo->dw_a[i] = 0xFF; }   /* constant 0 */
    }
    for (vo->d0_unit = 1, i = 0; i < 4; i++) {
        const VSym x = od[0][i];
        if (x.neg || !(x.k == VS_ZERO || x.k == VS_ONE || (x.k == VS_ATTR && (attr_fmt >> (x.a & 15) & 1)))) vo->d0_unit = 0;
    }
    vo->d1_zero = od[1][0].k == VS_ZERO && od[1][1].k == VS_ZERO && od[1][2].k == VS_ZERO
               && od[1][3].k == VS_ONE && !od[1][3].neg;          /* build 127: oD1 left at (0,0,0,1) */
    /* oTn.w that is 1 whatever the program writes there (a mov of an input padded to w = 1, ...):
     * the stage can be sampled directly (s_tdirect). Refines gpu_vsh_compile's "written at all". */
    for (i = 0; i < 4; i++)
        if (otw[i].k == VS_ONE && !otw[i].neg) vo->tw_written &= (uint8_t)~(1u << i);
    for (i = 0; i < 2; i++) {
        VSym x = od[i ? 2 : 0][2];
        vo->sb_neg[i] = x.neg; vo->sb_a[i] = x.a; vo->sb_b[i] = x.b;
        vo->sb_kind[i] = x.k == VS_ONE && !x.neg ? 0 : x.k == VS_CREF ? 1 : x.k == VS_ATTR ? 2 : 3;
        if (x.k == VS_ZERO) { vo->sb_kind[i] = 1; vo->sb_a[i] = 0xFF; }
    }
}

/* Per result component j of an instruction, which components of its sources
 * A, B, C it reads (bitmask over x=8,y=4,z=2,w=1 of the *swizzled* source). */
static void vsh_comp_reads(uint32_t mac, uint32_t ilu, int from_ilu, int j, unsigned rd[3])
{
    unsigned b = 8u >> j;
    rd[0] = rd[1] = rd[2] = 0;
    if (from_ilu) {
        if (ilu == 1) rd[2] = b;                     /* MOV */
        else if (ilu == 7) rd[2] = 8 | 4 | 1;        /* LIT: x, y, w */
        else rd[2] = 8;                              /* scalar ops read C.x */
        return;
    }
    switch (mac) {
    case 1: rd[0] = b; break;
    case 2: rd[0] = rd[1] = b; break;
    case 3: rd[0] = rd[2] = b; break;
    case 4: rd[0] = rd[1] = rd[2] = b; break;
    case 5: rd[0] = rd[1] = 14; break;               /* DP3 */
    case 6: rd[0] = 14; rd[1] = 15; break;           /* DPH */
    case 7: rd[0] = rd[1] = 15; break;               /* DP4 */
    case 8: rd[0] = 6; rd[1] = 5; break;             /* DST: A.yz, B.yw */
    case 9: case 10: case 11: case 12: rd[0] = rd[1] = b; break;
    default: break;
    }
}
static uint32_t vsh_src_swz(const uint32_t *ins, int w)
{
    return w == 0 ? vfield(ins, 1, 0, 8) : w == 1 ? vfield(ins, 2, 17, 8) : vfield(ins, 2, 2, 8);
}
static uint32_t vsh_src_reg(const uint32_t *ins, int w)
{
    return w == 0 ? vfield(ins, 2, 28, 4) : w == 1 ? vfield(ins, 2, 13, 4)
                  : ((vfield(ins, 2, 0, 2) << 2) | vfield(ins, 3, 30, 2));
}
/* Decode the slice for vsh_alpha_slice_eval_full (fields as it reads them). */
static void vsh_slice_compile(GpuVsh *v)
{
    uint32_t k;
    int w, j;
    v->sl_ncomp = 0;
    if (v->nslice > sizeof v->sl_ins / sizeof v->sl_ins[0])
        return;
    for (k = 0; k < v->nslice; k++) {
        const uint32_t *ins = nv2a_vsh_slot(v->slice[k]);
        struct GpuSlIns *q = &v->sl_ins[k];
        uint8_t nd = v->slice_need[k];
        unsigned rd[3];
        uint32_t omask = vfield(ins, 3, 12, 4), oaddr = vfield(ins, 3, 3, 8);
        memset(q, 0, sizeof *q);
        q->mac = (uint8_t)vfield(ins, 1, 21, 4);
        q->ilu = (uint8_t)vfield(ins, 1, 25, 3);
        q->mac_mask = (uint8_t)vfield(ins, 3, 24, 4);
        q->ilu_mask = (uint8_t)vfield(ins, 3, 16, 4);
        q->tdst = (uint8_t)vfield(ins, 3, 20, 4);
        q->it = q->mac ? 1u : q->tdst;
        q->out_il = (uint8_t)vfield(ins, 3, 2, 1);
        if (omask && vfield(ins, 3, 11, 1) && (oaddr == 3 || oaddr == 4)) {
            q->omask = (uint8_t)omask;
            q->oslot = (uint8_t)(oaddr - 3);
        }
        q->need_m = nd & 0xF;
        q->need_il = nd >> 4;
        for (j = 0; j < 4; j++) {
            if (nd & (8u >> j)) { vsh_comp_reads(q->mac, q->ilu, 0, j, rd); q->sm[0] |= rd[0]; q->sm[1] |= rd[1]; q->sm[2] |= rd[2]; }
            if ((nd >> 4) & (8u >> j)) { vsh_comp_reads(q->mac, q->ilu, 1, j, rd); q->sm[0] |= rd[0]; q->sm[1] |= rd[1]; q->sm[2] |= rd[2]; }
        }
        for (w = 0; w < 3; w++) {
            uint32_t swz = vsh_src_swz(ins, w), reg = vsh_src_reg(ins, w), ci = vfield(ins, 1, 13, 8);
            q->neg[w] = (uint8_t)(w == 0 ? vfield(ins, 1, 8, 1) : w == 1 ? vfield(ins, 2, 25, 1) : vfield(ins, 2, 10, 1));
            q->mux[w] = (uint8_t)vsh_src_mux(ins, w);
            q->reg[w] = (uint8_t)(reg < 12 ? reg : 12);
            q->vin[w] = (uint8_t)vfield(ins, 1, 9, 4);
            q->rel[w] = (uint8_t)vfield(ins, 3, 1, 1);
            q->ci[w] = (uint8_t)(ci < 192 ? ci : 255);
            for (j = 0; j < 4; j++)
                q->swz[w][j] = (uint8_t)((swz >> (6 - 2 * j)) & 3);
        }
    }
    v->sl_ncomp = v->nslice;
}

/* Backward slice from oD0.w and oD1.w. */
static void vsh_alpha_slice(uint32_t start, GpuVsh *vo)
{
    uint8_t need[13] = { 0 }, outneed[2] = { 1, 1 }, order[NV2A_VSH_SLOTS], oneed[NV2A_VSH_SLOTS];
    uint32_t s, end = start, n = 0;
    int k;
    for (s = start; s < NV2A_VSH_SLOTS; s++) { end = s; if (vfield(nv2a_vsh_slot(s), 3, 0, 1)) break; }
    vo->dw_set[0] = vo->dw_set[1] = 0;
    for (k = (int)end; k >= (int)start; k--) {
        const uint32_t *ins = nv2a_vsh_slot((uint32_t)k);
        uint32_t mac = vfield(ins, 1, 21, 4), ilu = vfield(ins, 1, 25, 3);
        uint32_t mac_mask = vfield(ins, 3, 24, 4), ilu_mask = vfield(ins, 3, 16, 4);
        uint32_t tdst = vfield(ins, 3, 20, 4), it = mac ? 1u : tdst;
        uint32_t omask = vfield(ins, 3, 12, 4), oaddr = vfield(ins, 3, 3, 8);
        int out_il = vfield(ins, 3, 2, 1), used = 0, j, w;
        unsigned need_m = 0, need_il = 0;               /* result components wanted */
        if (omask && vfield(ins, 3, 11, 1) && (oaddr == 3 || oaddr == 4) && (omask & 1) && outneed[oaddr - 3]) {
            outneed[oaddr - 3] = 0;
            vo->dw_set[oaddr - 3] = 1;
            if (out_il) need_il |= 1; else need_m |= 1;
        }
        if (mac && mac != 13 && mac_mask && tdst <= 12 && (need[tdst] & mac_mask)) {
            need_m |= need[tdst] & mac_mask;
            need[tdst] &= (uint8_t)~mac_mask;
        }
        if (ilu && ilu_mask && it <= 12 && (need[it] & ilu_mask)) {
            need_il |= need[it] & ilu_mask;
            need[it] &= (uint8_t)~ilu_mask;
        }
        if (!need_m && !need_il)
            continue;
        if (mac == 13 || (mac >= 8 && mac != 9 && mac != 10 && mac != 11 && mac != 12) || (need_il && ilu >= 2 && ilu != 7))
            used = 1;                                 /* still evaluated (as unknown where it must be) */
        for (j = 0; j < 4; j++) {
            unsigned rd[3];
            int pass;
            for (pass = 0; pass < 2; pass++) {
                if (!(((pass ? need_il : need_m) >> (3 - j)) & 1)) continue;
                vsh_comp_reads(mac, ilu, pass, j, rd);
                for (w = 0; w < 3; w++) {
                    uint32_t c, swz = vsh_src_swz(ins, w);
                    if (!rd[w] || vsh_src_mux(ins, w) != 1) continue;
                    for (c = 0; c < 4; c++)
                        if (rd[w] & (8u >> c)) {
                            uint32_t reg = vsh_src_reg(ins, w), comp = (swz >> (6 - 2 * c)) & 3;
                            if (reg < 13) need[reg] |= (uint8_t)(8u >> comp);
                        }
                }
            }
        }
        (void)used;
        oneed[n] = (uint8_t)(need_m | need_il << 4);
        order[n++] = (uint8_t)k;
    }
    vo->nslice = (uint8_t)n;
    for (k = 0; k < (int)n; k++) {                    /* program order */
        vo->slice[k] = order[n - 1 - (uint32_t)k];
        vo->slice_need[k] = oneed[n - 1 - (uint32_t)k];
    }
    vo->slice_ok = 1;
    vsh_slice_compile(vo);
}

/* Evaluate the slice over value ranges: constants exact, vertex inputs the
 * range this draw's vertices span, registers starting at zero. Returns the
 * range of oD0.w (which 0) or oD1.w (1). */
typedef struct { float lo, hi; } VIv;
#define VIV_BIG 1e30f
static VIv viv(float lo, float hi) { VIv r; r.lo = lo; r.hi = hi; return r; }
static VIv viv_sane(VIv a)
{
    if (!(a.lo >= -VIV_BIG)) a.lo = -VIV_BIG;
    if (!(a.hi <= VIV_BIG)) a.hi = VIV_BIG;
    if (a.lo > a.hi) { a.lo = -VIV_BIG; a.hi = VIV_BIG; }
    return a;
}
static VIv viv_add(VIv a, VIv b) { return viv_sane(viv(a.lo + b.lo, a.hi + b.hi)); }
static VIv viv_mul(VIv a, VIv b)
{
    float p[4] = { a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi }, lo = p[0], hi = p[0];
    int i;
    if (a.lo == 0 && a.hi == 0) return viv(0, 0);
    if (b.lo == 0 && b.hi == 0) return viv(0, 0);
    for (i = 1; i < 4; i++) { if (!(p[i] >= lo)) lo = p[i]; if (!(p[i] <= hi)) hi = p[i]; }
    return viv_sane(viv(lo, hi));
}
static VIv s_vin[16][4];          /* this draw's input ranges, filled on demand */
#define RANGE_SLOTS 4096
typedef struct { uint32_t key[5], chk; VIv r; uint8_t used; } RangeEnt;
static RangeEnt s_range[RANGE_SLOTS];
static RangeEnt *s_range_pending;
static uint32_t s_range_key[5], s_range_chk;
static uint32_t s_vin_have[16];
static int s_vin_noscan;          /* inputs read as unknown, without scanning (first try) */
static int s_at_reference;        /* debug (RECOMP_ATEST_VERIFY): the plain analysis, for comparison */
static VIv vsh_input_range_x(uint32_t n, uint32_t comp, const GpuVsh *v);
static VIv vsh_input_range(uint32_t n, uint32_t comp, const GpuVsh *v)
{
    uint32_t _ph = g_gpu_phase;
    VIv _r;
    g_gpu_phase = GPU_PH_AT_SCAN;
    _r = vsh_input_range_x(n, comp, v);
    g_gpu_phase = _ph;
    return _r;
}
static VIv vsh_input_range_x(uint32_t n, uint32_t comp, const GpuVsh *v)
{
    const VertexAttr *a = &s_gpu.attr[n & 15];
    uint32_t sz = ((v->attr_sz >> (2 * n)) & 3u) + 1u, c = comp, i, cnt;
    const uint8_t *base;
    if (s_vin_noscan) return viv(-VIV_BIG, VIV_BIG);
    if (s_vin_have[n] & (1u << comp)) return s_vin[n][comp];
    s_vin_have[n] |= 1u << comp;
    s_vin[n][comp] = viv(-VIV_BIG, VIV_BIG);
    if (!a->size) {                                    /* the current-value register */
        float f = s_gpu.imm_attr[n & 15][comp];
        s_vin[n][comp] = viv(f, f);
        return s_vin[n][comp];
    }
    if ((v->attr_fmt >> n) & 1) {                      /* D3DCOLOR, V = a.bgra */
        static const uint8_t bgra[4] = { 2, 1, 0, 3 };
        c = bgra[comp];
    } else if (comp >= sz) {
        s_vin[n][comp] = comp == 3 ? viv(1, 1) : viv(0, 0);
        return s_vin[n][comp];
    }
    if (s_at_range_due) {
        uint32_t lo, hi;
        idx_range(s_at_idx, s_at_nidx, &lo, &hi);
        s_at_mini = lo; s_at_maxi = hi;
        s_at_range_due = 0;
    }
    if (!a->stride || (!s_gpu.inline_active && !a->offset) || s_at_maxi < s_at_mini || s_at_maxi - s_at_mini > 8192)
        return s_vin[n][comp];
    base = s_gpu.inline_active ? (const uint8_t *)s_gpu.inline_buf + a->offset : XBOX_HOSTPTR(a->offset);
    base += (size_t)s_at_mini * a->stride;
    cnt = s_at_maxi - s_at_mini + 1;
    /* The same static mesh is scanned every frame: remember each scan,
     * keyed by where and how it read, and checked against a few sampled
     * values so a rewritten buffer is scanned again. On the Vita a scan is
     * one cache miss per vertex -- thousands per alpha-tested draw. */
    {
        uint32_t key[5], chk = 2166136261u, slot, w, step = cnt > 8 ? cnt / 8 : 1, bytes;
        RangeEnt *e;
        bytes = (a->type == 2) ? 4u : (a->type == 1 ? 2u : 1u);
        key[0] = s_gpu.inline_active ? 0xFFFFFFFFu : a->offset;
        key[1] = a->stride | (uint32_t)a->type << 16 | c << 24;
        key[2] = s_at_mini; key[3] = cnt; key[4] = 0;
        for (i = 0; i < cnt; i += step) {
            uint32_t x = 0;
            memcpy(&x, base + (size_t)i * a->stride + c * bytes, bytes);
            chk = (chk ^ x) * 16777619u;
        }
        { uint32_t x = 0; memcpy(&x, base + (size_t)(cnt - 1) * a->stride + c * bytes, bytes); chk = (chk ^ x) * 16777619u; }
        {   /* aligned offsets and similar meshes differ only in a few
             * bits: mix everything, take the top bits */
            uint32_t hh = 2166136261u;
            for (w = 0; w < 4; w++) { hh ^= key[w]; hh *= 16777619u; hh ^= hh >> 13; }
            hh *= 2654435761u;
            slot = hh >> (32 - 12);
        }
        for (w = 0; w < 4; w++) {
            e = &s_range[(slot + w) & (RANGE_SLOTS - 1)];
            if (e->used && gpu_weq(e->key, key, sizeof key)) {
                if (e->chk == chk && !s_gpu.inline_active) {
                    s_range_hits++;
                    s_vin[n][comp] = e->r;
                    return e->r;
                }
                s_range_changed++;
                break;
            }
            if (!e->used) break;
        }
        if (w == 4) e = &s_range[slot];
        s_range_pending = e;
        memcpy(s_range_key, key, sizeof key);
        s_range_chk = chk;
        s_range_verts += cnt;
#if !defined(__vita__)
        {   static int dbg = -1; static uint32_t lastf, nf;
            if (dbg < 0) dbg = getenv("RECOMP_RANGE_DBG") ? atoi(getenv("RECOMP_RANGE_DBG")) : 0;
            if (dbg && s_gpu_frame >= (uint32_t)dbg && s_gpu_frame < (uint32_t)dbg + 2) {
                if (lastf != s_gpu_frame) { lastf = s_gpu_frame; nf = 0; }
                if (nf++ < 12)
                    fprintf(stderr, "[RANGE] f%u miss key %08X %08X %u %u inline %d chk %08X slot %u used %d\n",
                            s_gpu_frame, key[0], key[1], key[2], key[3], s_gpu.inline_active, chk, slot, e->used);
            }
        }
#endif
    }
    /* Each vertex is usually a cache line of its own, so the scans below
     * ask for the line eight vertices ahead while they read this one: the
     * misses overlap instead of following each other (a prefetch past the
     * end of the buffer is only a hint and never faults). */
#define RANGE_PF(p) __builtin_prefetch((const void *)((p) + 8u * a->stride))
    if (a->type == 0 || a->type == 4) {                /* unsigned bytes, normalised */
        uint32_t bl = 255, bh = 0;
        const uint8_t *p = base + c;
        for (i = 0; i < cnt; i++, p += a->stride) { RANGE_PF(p); if (*p < bl) bl = *p; if (*p > bh) bh = *p; }
        s_vin[n][comp] = viv(bl / 255.0f, bh / 255.0f);
    } else if (a->type == 2) {
        float lo = VIV_BIG, hi = -VIV_BIG;
        const uint8_t *p = base + c * 4;
        for (i = 0; i < cnt; i++, p += a->stride) {
            float f;
            RANGE_PF(p);
            memcpy(&f, p, 4);
            if (!(f >= lo)) lo = f;
            if (!(f <= hi)) hi = f;
        }
        s_vin[n][comp] = viv_sane(viv(lo, hi));
    } else if (a->type == 1) {                         /* signed shorts, normalised */
        int lo = 32767, hi = -32768;
        const uint8_t *p = base + c * 2;
        for (i = 0; i < cnt; i++, p += a->stride) {
            int16_t q;
            RANGE_PF(p);
            memcpy(&q, p, 2);
            if (q < lo) lo = q;
            if (q > hi) hi = q;
        }
        s_vin[n][comp] = viv(lo / 32767.0f, hi / 32767.0f);
    }
#undef RANGE_PF
    if (s_range_pending) {
        RangeEnt *e = s_range_pending;
        e->used = 1;
        memcpy(e->key, s_range_key, sizeof e->key);
        e->chk = s_range_chk;
        e->r = s_vin[n][comp];
        s_range_pending = NULL;
        s_range_scans++;
    }
    return s_vin[n][comp];
}
/* The slice's result depends only on the constants and input ranges it
 * reads; the same mesh drawn with the same material gives the same answer
 * every frame, so remember it. */
#define SLM_SLOTS 2048
typedef struct { uint32_t key, chk; const GpuVsh *v; VIv r; } SliceMemo;
static SliceMemo s_slm[SLM_SLOTS];
static void vsh_slice_list(GpuVsh *v)
{
    uint32_t k;
    int w, j;
    v->sl_state = 2;
    v->nsl_c = v->nsl_in = 0;
    for (k = 0; k < v->nslice; k++) {
        const uint32_t *ins = nv2a_vsh_slot(v->slice[k]);
        for (w = 0; w < 3; w++) {
            uint32_t swz = vsh_src_swz(ins, w), mux = vsh_src_mux(ins, w);
            if (mux == 2) {
                uint32_t n = vfield(ins, 1, 9, 4);
                for (j = 0; j < 4; j++) {
                    uint8_t e = (uint8_t)(n << 2 | ((swz >> (6 - 2 * j)) & 3));
                    int q, have = 0;
                    for (q = 0; q < v->nsl_in; q++) if (v->sl_in[q] == e) have = 1;
                    if (!have) { if (v->nsl_in >= 48) return; v->sl_in[v->nsl_in++] = e; }
                }
            } else if (mux != 1) {
                uint32_t ci = vfield(ins, 1, 13, 8);
                int q, have = 0;
                if (vfield(ins, 3, 1, 1)) continue;          /* relative: unknown range anyway */
                if (ci >= 192) continue;
                for (q = 0; q < v->nsl_c; q++) if (v->sl_c[q] == ci) have = 1;
                if (!have) { if (v->nsl_c >= 48) return; v->sl_c[v->nsl_c++] = (uint8_t)ci; }
            }
        }
    }
    v->sl_state = 1;
}
static VIv vsh_alpha_slice_eval_full(const GpuVsh *v, int which);
static VIv vsh_alpha_slice_eval_x(const GpuVsh *v, int which);
static VIv vsh_alpha_slice_eval(const GpuVsh *v, int which)
{
    uint32_t _ph = g_gpu_phase;
    VIv _r;
    g_gpu_phase = GPU_PH_AT_KEY;
    _r = vsh_alpha_slice_eval_x(v, which);
    g_gpu_phase = _ph;
    return _r;
}
static VIv vsh_alpha_slice_eval_x(const GpuVsh *v, int which)
{
    uint32_t h = 2166136261u ^ (uint32_t)which, chk = 0x9E3779B9u, q;
    const float *cst = nv2a_vsh_constants();
    SliceMemo *e;
    VIv r;
    if (!v->sl_state)
        vsh_slice_list((GpuVsh *)v);
    if (v->sl_state != 1)
        return vsh_alpha_slice_eval_full(v, which);
    memset(s_vin_have, 0, sizeof s_vin_have);
    h = (h ^ (uint32_t)(uintptr_t)v) * 16777619u;
    for (q = 0; q < v->nsl_c; q++) {
        uint32_t w[4];
        memcpy(w, &cst[v->sl_c[q] * 4], 16);
        h = (h ^ w[0]) * 16777619u; h = (h ^ w[1]) * 16777619u;
        h = (h ^ w[2]) * 16777619u; h = (h ^ w[3]) * 16777619u;
        chk = (chk + w[0] + w[1] * 3u + w[2] * 5u + w[3] * 7u) * 2654435761u;
    }
    h = (h ^ (uint32_t)s_vin_noscan ^ ((uint32_t)s_at_reference << 1)) * 16777619u;
    for (q = 0; q < v->nsl_in && !s_vin_noscan; q++) {
        VIv x = vsh_input_range(v->sl_in[q] >> 2, v->sl_in[q] & 3, v);
        uint32_t w[2];
        memcpy(w, &x, 8);
        h = (h ^ w[0]) * 16777619u; h = (h ^ w[1]) * 16777619u;
        chk = (chk + w[0] + w[1] * 3u) * 2654435761u;
    }
    e = &s_slm[h & (SLM_SLOTS - 1)];
    if (e->v == v && e->key == h && e->chk == chk) {
        s_slm_hits++;
        return e->r;
    }
    s_slm_miss++;
    r = vsh_alpha_slice_eval_full(v, which);
    e->v = v; e->key = h; e->chk = chk; e->r = r;
    return r;
}
static VIv vsh_alpha_slice_eval_full_x(const GpuVsh *v, int which);
static VIv vsh_alpha_slice_eval_fast(const GpuVsh *v, int which);
static int s_slice_slow;          /* RECOMP_SLICE_CHECK: the word-decoding evaluation, for comparison */
static VIv vsh_alpha_slice_eval_full(const GpuVsh *v, int which)
{
    uint32_t _ph = g_gpu_phase;
    VIv _r;
    g_gpu_phase = GPU_PH_AT_SLICE;
    _r = (v->sl_ncomp && v->sl_ncomp == v->nslice && !s_at_reference && !s_slice_slow)
         ? vsh_alpha_slice_eval_fast(v, which) : vsh_alpha_slice_eval_full_x(v, which);
#if !defined(__vita__)
    {   /* RECOMP_SLICE_CHECK: the decoded evaluation against the original */
        static int chk = -1;
        static uint32_t n, bad;
        if (chk < 0) chk = getenv("RECOMP_SLICE_CHECK") != NULL;
        if (chk && v->sl_ncomp && !s_at_reference) {
            VIv r2 = vsh_alpha_slice_eval_full_x(v, which);
            n++;
            if (memcmp(&r2, &_r, sizeof r2)) {
                if (bad++ < 10)
                    fprintf(stderr, "[SLICE] mismatch: fast %g..%g, words %g..%g (vsh %d, %u instructions)\n",
                            _r.lo, _r.hi, r2.lo, r2.hi, (int)(v - s_vshs), v->nslice);
            }
            if ((n & 0x3FFF) == 0)
                fprintf(stderr, "[SLICE] check: %u evaluations, %u mismatches\n", n, bad);
        }
    }
#endif
    g_gpu_phase = _ph;
    return _r;
}
static VIv vsh_alpha_slice_eval_fast(const GpuVsh *v, int which)
{
    VIv R[13][4], od[2][4];
    const float *cst = nv2a_vsh_constants();
    const VIv big = viv(-VIV_BIG, VIV_BIG);
    uint32_t k;
    int i, j;
    for (i = 0; i < 12; i++) for (j = 0; j < 4; j++) R[i][j] = viv(0, 0);
    for (j = 0; j < 4; j++) R[12][j] = big;
    for (i = 0; i < 2; i++) { for (j = 0; j < 3; j++) od[i][j] = viv(0, 0); od[i][3] = viv(1, 1); }
    memset(s_vin_have, 0, sizeof s_vin_have);
    for (k = 0; k < v->sl_ncomp; k++) {
        const struct GpuSlIns *q = &v->sl_ins[k];
        VIv src[3][4], m[4], il[4];
        int w;
        for (w = 0; w < 3; w++) {
            unsigned sm = q->sm[w];
            for (j = 0; j < 4; j++) {
                uint32_t c = q->swz[w][j];
                VIv x;
                if (!(sm & (8u >> j))) { src[w][j] = big; continue; }
                if (q->mux[w] == 1) x = R[q->reg[w]][c];
                else if (q->mux[w] == 2) x = vsh_input_range(q->vin[w], c, v);
                else if (q->rel[w]) x = big;
                else { float f = q->ci[w] != 255 ? cst[q->ci[w] * 4 + c] : 0; x = viv_sane(viv(f, f)); }
                if (q->neg[w]) x = viv(-x.hi, -x.lo);
                src[w][j] = x;
            }
        }
        /* only the components the slice wants; a dot product once */
        if (q->need_m) {
            switch (q->mac) {
            case 5: case 6: case 7: {
                VIv d = viv_add(viv_add(viv_mul(src[0][0], src[1][0]), viv_mul(src[0][1], src[1][1])), viv_mul(src[0][2], src[1][2]));
                if (q->mac == 6) d = viv_add(d, src[1][3]);
                else if (q->mac == 7) d = viv_add(d, viv_mul(src[0][3], src[1][3]));
                for (j = 0; j < 4; j++) m[j] = d;
                break;
            }
            default:
                for (j = 0; j < 4; j++) {
                    if (!(q->need_m & (8u >> j))) { m[j] = big; continue; }
                    switch (q->mac) {
                    case 1: m[j] = src[0][j]; break;
                    case 2: m[j] = viv_mul(src[0][j], src[1][j]); break;
                    case 3: m[j] = viv_add(src[0][j], src[2][j]); break;
                    case 4: m[j] = viv_add(viv_mul(src[0][j], src[1][j]), src[2][j]); break;
                    case 9:  m[j] = viv(src[0][j].lo < src[1][j].lo ? src[0][j].lo : src[1][j].lo, src[0][j].hi < src[1][j].hi ? src[0][j].hi : src[1][j].hi); break;
                    case 10: m[j] = viv(src[0][j].lo > src[1][j].lo ? src[0][j].lo : src[1][j].lo, src[0][j].hi > src[1][j].hi ? src[0][j].hi : src[1][j].hi); break;
                    case 11: case 12: m[j] = viv(0, 1); break;
                    default: m[j] = big; break;
                    }
                }
                break;
            }
        } else
            for (j = 0; j < 4; j++) m[j] = big;
        for (j = 0; j < 4; j++) il[j] = q->ilu == 1 ? src[2][j] : big;
        if (q->mac && q->mac != 13 && q->mac_mask && q->tdst <= 12)
            for (j = 0; j < 4; j++) if (q->mac_mask & (8u >> j)) R[q->tdst][j] = m[j];
        if (q->ilu && q->ilu_mask && q->it <= 12)
            for (j = 0; j < 4; j++) if (q->ilu_mask & (8u >> j)) R[q->it][j] = il[j];
        if (q->omask) {
            const VIv *sv = q->out_il ? il : m;
            for (j = 0; j < 4; j++) if (q->omask & (8u >> j)) od[q->oslot][j] = sv[j];
        }
    }
    return od[which][3];
}

static VIv vsh_alpha_slice_eval_full_x(const GpuVsh *v, int which)
{
    VIv R[13][4], od[2][4];
    const float *cst = nv2a_vsh_constants();
    uint32_t k;
    int i, j;
    for (i = 0; i < 13; i++) for (j = 0; j < 4; j++) R[i][j] = viv(0, 0);
    for (j = 0; j < 4; j++) R[12][j] = viv(-VIV_BIG, VIV_BIG);
    for (i = 0; i < 2; i++) { for (j = 0; j < 3; j++) od[i][j] = viv(0, 0); od[i][3] = viv(1, 1); }
    memset(s_vin_have, 0, sizeof s_vin_have);
    for (k = 0; k < v->nslice; k++) {
        const uint32_t *ins = nv2a_vsh_slot(v->slice[k]);
        uint32_t mac = vfield(ins, 1, 21, 4), ilu = vfield(ins, 1, 25, 3);
        uint32_t mac_mask = vfield(ins, 3, 24, 4), ilu_mask = vfield(ins, 3, 16, 4);
        uint32_t tdst = vfield(ins, 3, 20, 4);
        uint32_t omask = vfield(ins, 3, 12, 4), oaddr = vfield(ins, 3, 3, 8);
        VIv src[3][4], m[4], il[4];
        unsigned sm[3] = { 0, 0, 0 };
        int w;
        {   /* which source components the wanted results read: an input
             * component nobody needs is never scanned */
            uint8_t nd = v->slice_need[k];
            unsigned rd[3];
            for (j = 0; j < 4; j++) {
                if (nd & (8u >> j)) { vsh_comp_reads(mac, ilu, 0, j, rd); sm[0] |= rd[0]; sm[1] |= rd[1]; sm[2] |= rd[2]; }
                if ((nd >> 4) & (8u >> j)) { vsh_comp_reads(mac, ilu, 1, j, rd); sm[0] |= rd[0]; sm[1] |= rd[1]; sm[2] |= rd[2]; }
            }
        }
        for (w = 0; w < 3; w++) {
            uint32_t neg = w == 0 ? vfield(ins, 1, 8, 1) : w == 1 ? vfield(ins, 2, 25, 1) : vfield(ins, 2, 10, 1);
            uint32_t swz = vsh_src_swz(ins, w), mux = vsh_src_mux(ins, w), reg = vsh_src_reg(ins, w);
            for (j = 0; j < 4; j++) {
                uint32_t c = (swz >> (6 - 2 * j)) & 3;
                VIv x;
                if (!(sm[w] & (8u >> j)) && !s_at_reference) { src[w][j] = viv(-VIV_BIG, VIV_BIG); continue; }
                if (mux == 1) x = R[reg < 12 ? reg : 12][c];
                else if (mux == 2) x = vsh_input_range(vfield(ins, 1, 9, 4), c, v);
                else if (vfield(ins, 3, 1, 1)) x = viv(-VIV_BIG, VIV_BIG);
                else { uint32_t ci = vfield(ins, 1, 13, 8); float f = ci < 192 ? cst[ci * 4 + c] : 0; x = viv_sane(viv(f, f)); }
                if (neg) x = viv(-x.hi, -x.lo);
                src[w][j] = x;
            }
        }
        for (j = 0; j < 4; j++) {
            VIv u = viv(-VIV_BIG, VIV_BIG);
            switch (mac) {
            case 1: m[j] = src[0][j]; break;
            case 2: m[j] = viv_mul(src[0][j], src[1][j]); break;
            case 3: m[j] = viv_add(src[0][j], src[2][j]); break;
            case 4: m[j] = viv_add(viv_mul(src[0][j], src[1][j]), src[2][j]); break;
            case 5: m[j] = viv_add(viv_add(viv_mul(src[0][0], src[1][0]), viv_mul(src[0][1], src[1][1])), viv_mul(src[0][2], src[1][2])); break;
            case 6: m[j] = viv_add(viv_add(viv_add(viv_mul(src[0][0], src[1][0]), viv_mul(src[0][1], src[1][1])), viv_mul(src[0][2], src[1][2])), src[1][3]); break;
            case 7: m[j] = viv_add(viv_add(viv_add(viv_mul(src[0][0], src[1][0]), viv_mul(src[0][1], src[1][1])), viv_mul(src[0][2], src[1][2])), viv_mul(src[0][3], src[1][3])); break;
            case 9:  m[j] = viv(src[0][j].lo < src[1][j].lo ? src[0][j].lo : src[1][j].lo, src[0][j].hi < src[1][j].hi ? src[0][j].hi : src[1][j].hi); break;
            case 10: m[j] = viv(src[0][j].lo > src[1][j].lo ? src[0][j].lo : src[1][j].lo, src[0][j].hi > src[1][j].hi ? src[0][j].hi : src[1][j].hi); break;
            case 11: case 12: m[j] = viv(0, 1); break;
            default: m[j] = u; break;
            }
            il[j] = ilu == 1 ? src[2][j] : u;
        }
        if (mac && mac != 13 && mac_mask && tdst <= 12)
            for (j = 0; j < 4; j++) if (mac_mask & (8u >> j)) R[tdst][j] = m[j];
        if (ilu && ilu_mask) {
            uint32_t it = mac ? 1u : tdst;
            if (it <= 12) for (j = 0; j < 4; j++) if (ilu_mask & (8u >> j)) R[it][j] = il[j];
        }
        if (omask && vfield(ins, 3, 11, 1) && (oaddr == 3 || oaddr == 4)) {
            const VIv *sv = vfield(ins, 3, 2, 1) ? il : m;
            for (j = 0; j < 4; j++) if (omask & (8u >> j)) od[oaddr - 3][j] = sv[j];
        }
    }
    return od[which][3];
}

static GpuVsh *gpu_vsh_current(uint32_t attr_fmt, uint32_t attr_sz)
{
    uint32_t gen = nv2a_vsh_program_gen(), start = nv2a_vsh_start(), s;
    uint32_t fog_key = s_gpu.fog_mode | gpu_vsh_lit(gen, start);
    GpuVsh *v;
    int i, found_final = 0;

    if (gen != s_vsh_cur_gen) {
        uint32_t h = 2166136261u ^ start;
        for (s = start; s < NV2A_VSH_SLOTS; s++) {
            const uint32_t *ins = nv2a_vsh_slot(s);
            for (i = 0; i < 4; i++) h = (h ^ ins[i]) * 16777619u;
            if (vfield(ins, 3, 0, 1)) { found_final = 1; break; }
        }
        s_vsh_cur_hash = found_final ? h : 0;
        s_vsh_cur_gen = gen;
    }
    if (!s_vsh_cur_hash)
        return NULL;
    {
        static GpuVsh *last;
        static uint32_t slot;
        if (last && last->hash == s_vsh_cur_hash && last->attr_fmt == attr_fmt && last->fog_key == fog_key
            && last->attr_sz == attr_sz)
            return last;
        slot = (s_vsh_cur_hash ^ attr_fmt * 2654435761u ^ fog_key * 40503u ^ attr_sz * 97u) & (GPU_VSH_HT - 1);
        while (s_vsh_ht[slot]) {
            v = &s_vshs[s_vsh_ht[slot] - 1];
            if (v->hash == s_vsh_cur_hash && v->attr_fmt == attr_fmt && v->fog_key == fog_key
                && v->attr_sz == attr_sz)
                return last = v;
            slot = (slot + 1) & (GPU_VSH_HT - 1);
        }
        if (s_nvshs >= GPU_MAX_VSH)
            return NULL;
        s_vsh_ht[slot] = (int16_t)(s_nvshs + 1);
        last = &s_vshs[s_nvshs];
    }
    v = &s_vshs[s_nvshs++];
    memset(v, 0, sizeof *v);
    v->hash = s_vsh_cur_hash;
    v->attr_fmt = attr_fmt;
    v->fog_key = fog_key;
    v->attr_sz = attr_sz;
    snprintf(s_dump_tag, sizeof s_dump_tag, "vsh%d", (int)(v - s_vshs));
    v->vs = gpu_vsh_compile(start, attr_fmt, fog_key, attr_sz, &v->used_inputs, v);
    vsh_alpha_analyze(start, attr_fmt, attr_sz, v);
    vsh_alpha_slice(start, v);
    if (s_nvshs % 16 == 1)
        fprintf(stderr, "  [GPU] %d vertex programs translated\n", s_nvshs);
    return v;
}

/* ---- alpha tests that cannot fail ----------------------------------------
 *
 * The title leaves the alpha test on for nearly everything it draws (GREATER
 * 64 for solid geometry, GREATER 1 for blended effects). On the Vita's GPU a
 * shader that may discard defeats its hidden-surface removal: every such
 * fragment is shaded, hidden or not, and build 11 measured the GPU's backlog
 * at ~250 ms with the discard and ~30 ms without. So a draw whose alpha test
 * provably always passes is drawn with a shader that has none. Two proofs:
 *
 *  - blended with SRC_ALPHA (over or additive), no depth writes, testing
 *    only for alpha above 1/255: a discarded fragment would have added
 *    nothing to the target anyway;
 *  - the combiners' alpha arithmetic evaluated over value ranges -- texture
 *    alpha from what was uploaded (an opaque DXT1 is 1.0 everywhere), vertex
 *    alpha from where the vertex program takes it (a constant, or the alpha
 *    byte of this draw's vertex colours) -- giving an output range that
 *    always passes the test.
 *
 * RECOMP_GPU_ATEST_ELIM=0 turns it off. */
typedef struct { float lo, hi; } AIv;
/* s_at_vsh (declared above gpu_sv_ops): this draw's vertex program (NULL: not known) */
static AIv aiv(float lo, float hi) { AIv r; r.lo = lo; r.hi = hi; return r; }
static AIv aiv_mul(AIv a, AIv b)
{
    float p[4] = { a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi }, lo = p[0], hi = p[0];
    int i;
    for (i = 1; i < 4; i++) { if (p[i] < lo) lo = p[i]; if (p[i] > hi) hi = p[i]; }
    return aiv(lo, hi);
}
static AIv aiv_clamp(AIv a, float lo, float hi)
{
    a.lo = a.lo < lo ? lo : a.lo > hi ? hi : a.lo;
    a.hi = a.hi < lo ? lo : a.hi > hi ? hi : a.hi;
    return a;
}
static AIv aiv_map_in(AIv x, uint32_t byte)
{
    float l0 = x.lo > 0 ? x.lo : 0, h0 = x.hi > 0 ? x.hi : 0;
    AIv c = aiv_clamp(x, 0, 1);
    switch ((byte >> 5) & 7) {
    case 0: return aiv(l0, h0);
    case 1: return aiv(1 - c.hi, 1 - c.lo);
    case 2: return aiv(2 * l0 - 1, 2 * h0 - 1);
    case 3: return aiv(-2 * h0 + 1, -2 * l0 + 1);
    case 4: return aiv(l0 - 0.5f, h0 - 0.5f);
    case 5: return aiv(-h0 + 0.5f, -l0 + 0.5f);
    case 6: return x;
    default: return aiv(-x.hi, -x.lo);
    }
}
static AIv aiv_map_out(AIv x, uint32_t mapping)
{
    switch (mapping) {
    case 0x08: x = aiv(x.lo - 0.5f, x.hi - 0.5f); break;
    case 0x10: x = aiv(x.lo * 2, x.hi * 2); break;
    case 0x18: x = aiv((x.lo - 0.5f) * 2, (x.hi - 0.5f) * 2); break;
    case 0x20: x = aiv(x.lo * 4, x.hi * 4); break;
    case 0x30: x = aiv(x.lo * 0.5f, x.hi * 0.5f); break;
    default: break;
    }
    return aiv_clamp(x, -1, 1);
}
/* Range of the diffuse (which 0) or specular (1) alpha the vertex program
 * hands the fragment stage for this draw. */
static AIv at_vertex_alpha(int which)
{
    const GpuVsh *v = s_at_vsh;
    AIv r = aiv(0, 1);
    float sg;
    if (!v)
        return r;
    if (v->slice_ok && v->dw_kind[which] == 3) {      /* computed: evaluate it */
        VIv x = vsh_alpha_slice_eval(v, which);
        float lo = x.lo < 0.0f ? 0.0f : x.lo, hi = x.hi > 1.0f ? 1.0f : x.hi;   /* outputs are clamped */
        return lo <= hi ? aiv(lo, hi) : r;
    }
    sg = v->dw_neg[which] ? -1.0f : 1.0f;
    switch (v->dw_kind[which]) {
    case 0:
        return aiv(1, 1);
    case 1: {
        float c;
        if (v->dw_a[which] == 0xFF) return aiv(0, 0);
        c = sg * nv2a_vsh_constants()[v->dw_a[which] * 4 + v->dw_b[which]];
        return aiv(c, c);
    }
    case 2: {
        /* a vertex attribute passed through: its range over this draw's
         * vertices, from the same remembered scans the slices use (this
         * used to read every vertex again for every draw) */
        VIv x = vsh_input_range(v->dw_a[which] & 15, v->dw_b[which] & 3, v);
        float lo = sg > 0 ? x.lo : -x.hi, hi = sg > 0 ? x.hi : -x.lo;
        if (lo < 0.0f) lo = 0.0f;
        if (hi > 1.0f) hi = 1.0f;
        return lo <= hi ? aiv(lo, hi) : r;
    }
    default:
        return r;
    }
}
/* The combiners' alpha output range, given the vertex colours' alpha
 * ranges va[0] (diffuse) and va[1] (specular). */
static AIv at_rc_eval_x(AIv va0, AIv va1);
/* build 97: the combiners' answer for given vertex alpha ranges, remembered. at_rc_eval_x reads
 * only the combiner words and the stages' lowest texture alpha -- all in the material hash
 * gpu_atest_never_fails_x makes for the draw (s_atk_*) -- and the two ranges. The same materials
 * and ranges come back every frame: ~250 evaluations a frame, ~3% of the GPU thread (95-2). */
static uint32_t s_atk_h1, s_atk_h2;
static int s_atk_ok;               /* the hash above is this draw's (set per draw, never for the reference) */
#define RCM_SLOTS 1024
typedef struct { uint32_t h1, h2, v[4]; AIv r; uint8_t used; } RcMemo;
static RcMemo s_rcm[RCM_SLOTS];
static AIv at_rc_eval(AIv va0, AIv va1)
{
    uint32_t _ph = g_gpu_phase, v[4], k = 0, i;
    RcMemo *e = NULL;
    AIv _r;
    if (s_atk_ok) {
        memcpy(&v[0], &va0, 8);
        memcpy(&v[2], &va1, 8);
        k = s_atk_h1 ^ (s_atk_h2 * 0x9E3779B1u);
        for (i = 0; i < 4; i++) k = (k ^ v[i]) * 16777619u;
        e = &s_rcm[(k ^ (k >> 15)) & (RCM_SLOTS - 1)];
        if (e->used && e->h1 == s_atk_h1 && e->h2 == s_atk_h2 && !memcmp(e->v, v, 16)) {
            s_rcm_hits++;
#if !defined(__vita__)
            {   /* desktop: RECOMP_RCM_VERIFY=1 works it out again and compares */
                static int vf = -1;
                static uint32_t n, bad;
                if (vf < 0) vf = getenv("RECOMP_RCM_VERIFY") != NULL;
                if (vf) {
                    AIv r2 = at_rc_eval_x(va0, va1);
                    if (memcmp(&r2, &e->r, sizeof r2) && bad++ < 20)
                        fprintf(stderr, "[RCMVERIFY] remembered %g..%g, worked out %g..%g\n", e->r.lo, e->r.hi, r2.lo, r2.hi);
                    if ((++n & 0xFFFFu) == 0)
                        fprintf(stderr, "[RCMVERIFY] %u remembered answers checked, %u wrong\n", n, bad);
                }
            }
#endif
            return e->r;
        }
    }
    g_gpu_phase = GPU_PH_AT_RC;
    s_rcm_miss++;
    _r = at_rc_eval_x(va0, va1);
    g_gpu_phase = _ph;
    if (e) {
        e->h1 = s_atk_h1; e->h2 = s_atk_h2; memcpy(e->v, v, 16); e->r = _r; e->used = 1;
    }
    return _r;
}
static AIv at_rc_eval_x(AIv va0, AIv va1)
{
    const Nv2aCombiner *rc = &s_gpu.rc;
    uint32_t n = rc->control & 0xFF, flags = rc->control >> 8, st, sidx;
    AIv A[16], B[16];
    float c[4];
    int i;
    if (n > 8) n = 8;
    for (i = 0; i < 16; i++) { A[i] = aiv(0, 0); B[i] = aiv(0, 0); }
    A[3] = aiv(0, 1);
    B[3] = aiv(0, 1);
    A[4] = va0; B[4] = aiv(-1, 1);
    A[5] = va1; B[5] = aiv(-1, 1);
    for (st = 0; st < 4; st++) {
        uint32_t mode = (rc->stage_program >> (st * 5)) & 0x1F;
        switch (mode) {
        case 0: A[8 + st] = aiv(1, 1); B[8 + st] = aiv(0, 0); break;
        case 1: case 2: case 3:
            A[8 + st] = aiv(s_stage_amin[st] / 255.0f, 1); B[8 + st] = aiv(0, 1); break;
        case 4: A[8 + st] = aiv(0, 1); B[8 + st] = aiv(0, 1); break;
        default: A[8 + st] = aiv(0, 0); B[8 + st] = aiv(0, 0); break;
        }
    }
    A[12] = (rc->stage_program & 0x1F) ? A[8] : aiv(1, 1);
    B[12] = aiv(0, 0);
    for (sidx = 0; sidx < n; sidx++) {
        uint32_t aicw = rc->alpha_icw[sidx], aocw = rc->alpha_ocw[sidx], ocw = rc->color_ocw[sidx];
        uint32_t fl = ocw >> 12, afl = aocw >> 12, k;
        AIv in[4], qab, qcd, qs;
        nv2a_rc_unpack(rc->factor0[(flags & 0x010) ? sidx : 0], c); A[1] = aiv(c[3], c[3]); B[1] = aiv(-1, 1);
        nv2a_rc_unpack(rc->factor1[(flags & 0x100) ? sidx : 0], c); A[2] = aiv(c[3], c[3]); B[2] = aiv(-1, 1);
        for (k = 0; k < 4; k++) {
            uint32_t byte = (aicw >> (24 - 8 * k)) & 0xFF, reg = byte & 0xF;
            in[k] = aiv_map_in((byte & 0x10) ? A[reg] : B[reg], byte);
        }
        qab = aiv_mul(in[0], in[1]);
        qcd = aiv_mul(in[2], in[3]);
        if (afl & 4)
            qs = aiv(qab.lo < qcd.lo ? qab.lo : qcd.lo, qab.hi > qcd.hi ? qab.hi : qcd.hi);
        else
            qs = aiv(qab.lo + qcd.lo, qab.hi + qcd.hi);
        qab = aiv_map_out(qab, afl & 0x38);
        qcd = aiv_map_out(qcd, afl & 0x38);
        qs = aiv_map_out(qs, afl & 0x38);
        /* the colour half: its destinations' blue is no longer known,
         * nor their alpha where a blue-to-alpha flag copies it there */
        if ((ocw >> 4) & 0xF) { B[(ocw >> 4) & 0xF] = aiv(-1, 1); if (fl & 0x80) A[(ocw >> 4) & 0xF] = aiv(-1, 1); }
        if (ocw & 0xF) { B[ocw & 0xF] = aiv(-1, 1); if (fl & 0x40) A[ocw & 0xF] = aiv(-1, 1); }
        if ((ocw >> 8) & 0xF) B[(ocw >> 8) & 0xF] = aiv(-1, 1);
        if ((aocw >> 4) & 0xF) A[(aocw >> 4) & 0xF] = qab;
        if (aocw & 0xF) A[aocw & 0xF] = qcd;
        if ((aocw >> 8) & 0xF) A[(aocw >> 8) & 0xF] = qs;
        A[0] = aiv(0, 0); B[0] = aiv(0, 0);
    }
    if (rc->final0 || rc->final1) {
        uint32_t g = (rc->final1 >> 8) & 0xFF, reg = g & 0xF;
        nv2a_rc_unpack(rc->final_c0, c); A[1] = aiv(c[3], c[3]); B[1] = aiv(-1, 1);
        nv2a_rc_unpack(rc->final_c1, c); A[2] = aiv(c[3], c[3]); B[2] = aiv(-1, 1);
        A[14] = A[15] = aiv(0, 0);
        return aiv_map_in((g & 0x10) ? A[reg] : B[reg], g);
    }
    return A[12];
}

/* Whether an alpha output range always passes the test. */
static int at_passes(AIv out, uint32_t func, uint32_t ref)
{
    float qlo, qhi;
    out = aiv_clamp(out, 0, 1);
    qlo = floorf(out.lo * 255.0f + 0.5f);
    qhi = floorf(out.hi * 255.0f + 0.5f);
    return (func == 4 && qlo > (float)ref) || (func == 6 && qlo >= (float)ref)
        || (func == 1 && qhi < (float)ref) || (func == 3 && qhi <= (float)ref)
        || (func == 5 && (qlo > (float)ref || qhi < (float)ref));
}

#define AT_MEMO_SLOTS 2048
typedef struct { uint32_t h1, h2; uint8_t used, pass_unknown, can_pass; } AtMemo;
static AtMemo s_atm[AT_MEMO_SLOTS];
/* Build 139: a character's glow pass that its own alpha test would discard whole.
 * The title draws glowing parts of a skinned model a second time, additively (ONE/ONE, no depth write),
 * colour = 2 x the model's texture x a pulsing constant, alpha = vertex alpha x the texture's alpha, with
 * the transparent pass's alpha test (GREATER 1). Its glow textures are DXT1 (alpha 1 everywhere). The
 * player's suit is DXT5 with a gloss mask in its alpha, 0 over the yellow lining of the collar -- the part
 * its glow mesh (30 indices) covers -- so the test discards every pixel and the lining stays unlit: the
 * dark opening under the chin (the user, 134-138, with captures of the game where it glows).
 * Where the texture's alpha is too low to pass anywhere on the mesh -- the draw would draw nothing at
 * all -- it is drawn without the test, the glow the mesh was made for. Only such draws: one that can
 * pass somewhere keeps its test and its mask.
 * On by default (off in 143 only); RECOMP_GPU_GLOW_PASS=0 turns it off.
 * RECOMP_GPU_GLOW_PASS=2: such a pass drawn opaque (blending off; 141's default, a dark collar -- 142 back to
 * 140's additive draw). */
static int gpu_glow_pass_dead(uint32_t func, uint32_t ref)
{
    static int on = -1;
    const Nv2aCombiner *rc = &s_gpu.rc;
    const Texture *t = &s_gpu.texs[0];
    const VertexAttr *uv = &s_gpu.attr[4];
    const float *c;
    float u0 = 2.0f, u1 = -1.0f, v0 = 2.0f, v1 = -1.0f;
    uint32_t i, bx0, bx1, by0, by1, bx, by, amax = 0;
    const uint8_t *px;
    /* build 143 turned it off (the yellow inside the collar was the suit's last 161 indices, dropped by the
     * executor's old 4096-index limit, not this pass); 144: on again by default, additive -- the user wants the
     * glow round the neck it gives (Dec 2, 143-1). RECOMP_GPU_GLOW_PASS=0 off, 2 opaque (141). */
    if (on < 0) { const char *e = getenv("RECOMP_GPU_GLOW_PASS"); on = !(e && e[0] == '0'); }
    if (!on || !s_gpu.blend_enable || s_gpu.blend_sfactor != 1 || s_gpu.blend_dfactor != 1 || s_gpu.depth_mask
        || func != 4 || ref > 1 || s_gpu.inline_active || !s_at_vsh || s_at_vsh->ncon >= 0)
        return 0;                       /* (ncon < 0: c[] read relative to a0 -- a skinned mesh) */
    /* one combiner stage, alpha = diffuse alpha x texture 0 alpha, out through the final combiner */
    if ((rc->control & 0xFF) != 1 || (rc->alpha_icw[0] & 0x1F1FFFFFu) != 0x14181010u
        || ((rc->final1 >> 8) & 0x1F) != 0x1C)
        return 0;
    if (((rc->alpha_icw[0] >> 24) & 0xE0) != 0xC0 && ((rc->alpha_icw[0] >> 24) & 0xE0) != 0x00)
        return 0;                       /* (the inputs as they are: unsigned or signed identity) */
    if (((rc->alpha_icw[0] >> 16) & 0xE0) != 0xC0 && ((rc->alpha_icw[0] >> 16) & 0xE0) != 0x00)
        return 0;
    if (!t->valid || !t->offset || t->color != 0x0F || t->cube || t->width < 4 || t->height < 4
        || t->width > 1024 || t->height > 1024)
        return 0;
    /* the texture coordinates: input 4, two floats, through c[78]/c[79] left at the identity */
    if (uv->type != 2 || uv->size != 2 || !uv->stride || !uv->offset || !s_at_idx || !s_at_nidx || s_at_nidx > 1024)
        return 0;
    c = nv2a_vsh_constants();
    if (c[78 * 4] != 1.0f || c[78 * 4 + 1] != 0.0f || c[78 * 4 + 3] != 0.0f
        || c[79 * 4] != 0.0f || c[79 * 4 + 1] != 1.0f || c[79 * 4 + 3] != 0.0f)
        return 0;
    for (i = 0; i < s_at_nidx; i++) {
        const float *q = (const float *)XBOX_HOSTPTR(uv->offset + (uint32_t)s_at_idx[i] * uv->stride);
        if (!(q[0] >= 0.0f && q[0] <= 1.0f && q[1] >= 0.0f && q[1] <= 1.0f)) return 0;
        if (q[0] < u0) u0 = q[0];
        if (q[0] > u1) u1 = q[0];
        if (q[1] < v0) v0 = q[1];
        if (q[1] > v1) v1 = q[1];
    }
    /* the texels inside the mesh's rectangle of the texture; small patches only -- a mesh that spans the
     * texture is no glow patch. "Would draw nothing": at most one texel in 16 there can pass (the player's
     * lining: 3 of 182, gloss on the rim of the neighbouring part at one corner of the rectangle). */
    {
        int x0 = (int)(u0 * (float)t->width), x1 = (int)(u1 * (float)t->width);
        int y0 = (int)(v0 * (float)t->height), y1 = (int)(v1 * (float)t->height);
        int x, y;
        if (x1 > (int)t->width - 1) x1 = (int)t->width - 1;
        if (y1 > (int)t->height - 1) y1 = (int)t->height - 1;
        if (x1 - x0 > 96 || y1 - y0 > 96) return 0;
        px = XBOX_HOSTPTR(t->offset);
        bx0 = (uint32_t)x0 / 4; bx1 = (uint32_t)x1 / 4; by0 = (uint32_t)y0 / 4; by1 = (uint32_t)y1 / 4;
        for (by = by0; by <= by1; by++)
            for (bx = bx0; bx <= bx1; bx++) {
                const uint8_t *b = px + ((size_t)by * ((t->width + 3) / 4) + bx) * 16;
                const uint32_t a0 = b[0], a1 = b[1];
                uint64_t bits = (uint64_t)b[2] | (uint64_t)b[3] << 8 | (uint64_t)b[4] << 16 | (uint64_t)b[5] << 24
                              | (uint64_t)b[6] << 32 | (uint64_t)b[7] << 40;
                uint32_t k;
                for (k = 0; k < 16; k++, bits >>= 3) {
                    const uint32_t ix = (uint32_t)(bits & 7u);
                    uint32_t a;
                    x = (int)(bx * 4 + (k & 3)); y = (int)(by * 4 + (k >> 2));
                    if (x < x0 || x > x1 || y < y0 || y > y1) continue;
                    if (ix == 0) a = a0;
                    else if (ix == 1) a = a1;
                    else if (a0 > a1) a = ((8 - ix) * a0 + (ix - 1) * a1) / 7;
                    else if (ix < 6) a = ((6 - ix) * a0 + (ix - 1) * a1) / 5;
                    else a = ix == 6 ? 0 : 255;
                    if (a > ref) amax++;             /* (amax: the texels that can pass) */
                }
            }
        if (amax * 16u > (uint32_t)((x1 - x0 + 1) * (y1 - y0 + 1)))
            return 0;                                /* a real mask: the test and the mask stay */
    }
    {   /* each mesh once in the log (the first 16) */
        static uint32_t seen[16][2]; static int nseen;
        int k;
        for (k = 0; k < nseen && !(seen[k][0] == uv->offset && seen[k][1] == s_at_nidx); k++) { }
        if (k == nseen && nseen < 16) {
            seen[nseen][0] = uv->offset; seen[nseen][1] = s_at_nidx; nseen++;
            fprintf(stderr, "[GPU] glow pass drawn without its alpha test: vsh %08X, %u indices, texture %08X %ux%u, "
                            "u %.3f..%.3f v %.3f..%.3f (texels there that could pass: %u)\n", s_at_vsh->hash, s_at_nidx,
                    t->offset, t->width, t->height, (double)u0, (double)u1, (double)v0, (double)v1, amax);
        }
    }
    return 1;
}

static int gpu_atest_never_fails_x(int use_rc)
{
    static int on = -1;
    uint32_t ref = s_gpu.alpha_ref & 0xFF, func = s_gpu.alpha_func & 7;
    AIv out;
    int ok;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_ATEST_ELIM");
        on = !e || e[0] != '0';
    }
    s_atk_ok = 0;
    if (!on || !s_gpu.alpha_test)
        return 0;
    s_at_tested++;
    memset(s_vin_have, 0, sizeof s_vin_have);       /* this draw's input ranges */
    if (func == 7)
        return 1;
    /* blended effects: a discarded fragment would not have changed anything */
    if (s_gpu.blend_enable && s_gpu.blend_sfactor == 0x302
        && (s_gpu.blend_dfactor == 0x303 || s_gpu.blend_dfactor == 1)
        && (s_gpu.blend_equation == 0 || s_gpu.blend_equation == 0x8006)
        && !s_gpu.depth_mask && ((func == 4 && ref <= 1) || (func == 6 && ref <= 1))) {
        s_at_skip_blend++;
        return 1;
    }
    if (gpu_glow_pass_dead(func, ref)) {
        static int opaque = -1;
        if (opaque < 0) {   /* build 141 drew it opaque by default; 142: only with =2 (the texture there is a
                             * dark khaki, so opaque it was a black collar on the Vita -- the user, 141) */
            const char *e = getenv("RECOMP_GPU_GLOW_PASS");
            opaque = e && e[0] == '2';
        }
        s_glow_opaque_now = opaque;
        s_at_glow++;
        return 1;
    }
    /* Before the vertex colours' alpha is worked out -- scanning vertices
     * and running the vertex program over value ranges, most of this
     * analysis's cost on the Vita -- see whether it can matter. With it
     * unknown (0..1) the output may already always pass; and if it fails
     * even with the vertex alpha pinned at 0 and at 1 (a cut-out texture
     * with fully transparent texels, say), no range of it will do better.
     * Both shortcuts only ever give up a proof or skip work: an alpha
     * test is never dropped that the full analysis would have kept. */
    if (s_at_reference) {
        if (!use_rc) {
            AIv t = s_gpu.texs[0].valid ? aiv(s_stage_amin[0] / 255.0f, 1) : aiv(1, 1);
            return at_passes(aiv_mul(at_vertex_alpha(0), t), func, ref);
        }
        return at_passes(at_rc_eval(at_vertex_alpha(0), at_vertex_alpha(1)), func, ref);
    }
    if (!use_rc) {
        AIv t = s_gpu.texs[0].valid ? aiv(s_stage_amin[0] / 255.0f, 1) : aiv(1, 1);
        if (at_passes(aiv_mul(aiv(0, 1), t), func, ref)) { s_at_early_pass++; s_at_skip_proof++; return 1; }
        if (!at_passes(aiv_mul(aiv(1, 1), t), func, ref)) { s_at_early_fail++; return 0; }
        out = aiv_mul(at_vertex_alpha(0), t);
    } else {
        const Nv2aCombiner *rc = &s_gpu.rc;
        uint32_t n = rc->control & 0xFF, sidx, i;
        int need4 = 0, need5 = 0;
        uint32_t g = (rc->final1 >> 8) & 0xFF;
        if (n > 8) n = 8;
        /* the vertex colours' alpha only where the alpha combiners read it */
        for (sidx = 0; sidx < n; sidx++)
            for (i = 0; i < 4; i++) {
                uint32_t byte = (rc->alpha_icw[sidx] >> (24 - 8 * i)) & 0xFF;
                if (byte & 0x10) { if ((byte & 0xF) == 4) need4 = 1; if ((byte & 0xF) == 5) need5 = 1; }
            }
        if ((rc->final0 || rc->final1) && (g & 0x10)) {
            if ((g & 0xF) == 4) need4 = 1;
            if ((g & 0xF) == 5) need5 = 1;
        }
        {   /* What does not depend on this draw's vertices -- does it pass
             * with the vertex alpha unknown, and can it pass at all -- depends
             * only on the combiners, the textures' lowest alpha and the test.
             * The same materials come back every frame, so remember it
             * (build 26: these were most of the combiner evaluations). */
            uint32_t h1 = 2166136261u, h2 = 0x9E3779B9u, wd[8], nw = 0, q;
            AtMemo *am;
            int pass_unknown, can_pass = 1;
            wd[nw++] = rc->control; wd[nw++] = rc->stage_program;
            wd[nw++] = rc->final0; wd[nw++] = rc->final1;
            wd[nw++] = rc->final_c0; wd[nw++] = rc->final_c1;
            wd[nw++] = func | ref << 8 | (uint32_t)(need4 | need5 << 1) << 16;
            wd[nw++] = (uint32_t)s_stage_amin[0] | (uint32_t)s_stage_amin[1] << 8
                     | (uint32_t)s_stage_amin[2] << 16 | (uint32_t)s_stage_amin[3] << 24;
            {   /* build 100: the words hashed, in one array; the same as the draw before's (combiners
                 * and the alpha test unchanged in ~90% of draws): its hashes */
                static uint32_t lin[48], lh1, lh2, lnin;
                uint32_t in[48], nin = 0;
                for (q = 0; q < nw; q++) in[nin++] = wd[q];
                for (sidx = 0; sidx < n; sidx++) {
                    in[nin++] = rc->alpha_icw[sidx]; in[nin++] = rc->alpha_ocw[sidx]; in[nin++] = rc->color_ocw[sidx];
                    in[nin++] = rc->factor0[((rc->control >> 8) & 0x010) ? sidx : 0];
                    in[nin++] = rc->factor1[((rc->control >> 8) & 0x100) ? sidx : 0];
                }
                if (lnin && lnin == nin && gpu_weq(lin, in, nin * 4u)) {
                    h1 = lh1; h2 = lh2;
                } else {
                    for (q = 0; q < nin; q++) { h1 = (h1 ^ in[q]) * 16777619u; h2 = (h2 + in[q]) * 2654435761u; h2 ^= h2 >> 15; }
                    memcpy(lin, in, nin * 4u); lnin = nin; lh1 = h1; lh2 = h2;
                }
            }
            s_atk_h1 = h1; s_atk_h2 = h2; s_atk_ok = !s_at_reference && s_rcm_on;
            am = &s_atm[(h1 ^ (h1 >> 16)) & (AT_MEMO_SLOTS - 1)];
            if (am->used && am->h1 == h1 && am->h2 == h2) {
                s_atm_hits++;
                pass_unknown = am->pass_unknown;
                can_pass = am->can_pass;
            } else {
                s_atm_miss++;
                out = at_rc_eval(aiv(0, 1), aiv(0, 1));
                pass_unknown = at_passes(out, func, ref);
                if (!pass_unknown && (need4 || need5)) {
                    int best = 0, a, b;
                    for (a = 0; a < 2 && !best; a++)
                        for (b = 0; b < 2 && !best; b++)
                            if ((need4 || !a) && (need5 || !b))
                                best = at_passes(at_rc_eval(need4 ? aiv((float)a, (float)a) : aiv(0, 1),
                                                            need5 ? aiv((float)b, (float)b) : aiv(0, 1)), func, ref);
                    can_pass = best;
                }
                am->used = 1; am->h1 = h1; am->h2 = h2;
                am->pass_unknown = (uint8_t)pass_unknown; am->can_pass = (uint8_t)can_pass;
            }
            if (pass_unknown) { s_at_early_pass++; s_at_skip_proof++; return 1; }
            if (!need4 && !need5) return 0;      /* nothing more to know */
            if (!can_pass) { s_at_early_fail++; return 0; }
        }
        /* First without reading any vertices: a vertex program whose alpha
         * is a material constant, its lighting terms multiplied away by
         * zero constants, settles here. Programs for which that never
         * works stop being tried (retried now and then). */
        if (s_at_vsh) {
            GpuVsh *vw = (GpuVsh *)s_at_vsh;
            int tryit = vw->noscan_fail < 16;
            if (!tryit && ++vw->noscan_skip == 0) { vw->noscan_fail = 15; tryit = 1; }
            if (tryit) {
                s_vin_noscan = 1;
                out = at_rc_eval(need4 ? at_vertex_alpha(0) : aiv(0, 1), need5 ? at_vertex_alpha(1) : aiv(0, 1));
                s_vin_noscan = 0;
                if (at_passes(out, func, ref)) { vw->noscan_fail = 0; s_at_noscan++; s_at_skip_proof++; return 1; }
                if (vw->noscan_fail < 255) vw->noscan_fail++;
            }
        }
        out = at_rc_eval(need4 ? at_vertex_alpha(0) : aiv(0, 1), need5 ? at_vertex_alpha(1) : aiv(0, 1));
    }
    ok = at_passes(out, func, ref);
    if (ok) s_at_skip_proof++;
    return ok;
}

static int gpu_atest_never_fails(int use_rc)
{
    int r;
    {   /* build 129: RECOMP_GPU_ATEST=0 -- no analysis (every alpha test kept: a discard in the shader);
         * RECOMP_GPU_ATEST_AB=<s> -- the analysis on and off every s seconds (the 127 profile: ~10% of the
         * executor's time; what it buys is the SGX's hidden surface removal on those draws) */
        static int mode = -1, ab;
        static uint64_t t0;
        if (mode < 0) {
            const char *e = getenv("RECOMP_GPU_ATEST"), *a = getenv("RECOMP_GPU_ATEST_AB");
            mode = !(e && e[0] == '0');
            ab = a ? atoi(a) : 0;
            if (!mode || ab > 0) fprintf(stderr, "[GPU] alpha-test analysis: %s\n", ab > 0 ? "A/B" : "off");
        }
        if (ab > 0) {
            const uint64_t now = gpu_now_us();
            int on;
            if (!t0) t0 = now;
            on = (((now - t0) / 1000000u / (uint64_t)ab) & 1u) == 0;
            if (on != mode) { mode = on; fprintf(stderr, "[GPU] alpha-test analysis %s from now (t=%.1f s)\n", on ? "on" : "off", now / 1e6); }
        }
        if (!mode) return 0;
    }
    r = gpu_atest_never_fails_x(use_rc);
#if !defined(__vita__)
    {   /* RECOMP_ATEST_VERIFY: run the plain analysis too and count where
         * the shortcuts disagree with it (lost proofs, and -- never
         * acceptable -- proofs it would not have given) */
        static int vf = -1;
        static uint32_t n, lost, extra;
        if (vf < 0) vf = getenv("RECOMP_ATEST_VERIFY") != NULL;
        if (vf && s_gpu.alpha_test) {
            int r2;
            uint32_t t = s_at_tested, sb = s_at_skip_blend, sp = s_at_skip_proof;
            s_at_reference = 1;
            r2 = gpu_atest_never_fails_x(use_rc);
            s_at_reference = 0;
            s_at_tested = t; s_at_skip_blend = sb; s_at_skip_proof = sp;
            n++;
            if (r2 && !r) lost++;
            if (r && !r2) {
                extra++;
                if (extra < 10) fprintf(stderr, "[ATEST] extra proof: vsh %d func %u ref %u\n",
                                        s_at_vsh ? (int)(s_at_vsh - s_vshs) : -1, s_gpu.alpha_func & 7, s_gpu.alpha_ref & 0xFF);
            }
            if ((n & 0xFFFF) == 0)
                fprintf(stderr, "[ATEST] verify: %u draws, %u proofs lost, %u extra\n", n, lost, extra);
        }
    }
#endif
    return r;
}

// fifastreet: the title draws most of a venue and its players blended by the source's alpha, with textures and colours whose alpha
// is 1: the pixel is the source's. Drawn without the blend the picture is the same and the chip can leave out what they hide. The
// alpha test's own analysis proves it (alpha never under 255); the test then passes too. FIFS_OPAQUE=0: as before
static int gpu_blend_is_opaque(int use_rc)
{
    static int on = -1;
    const uint32_t func = s_gpu.alpha_func, ref = s_gpu.alpha_ref;
    GpuVsh *v = (GpuVsh *)s_at_vsh;
    int r;
    if (!s_gpu.blend_enable || !s_gpu.alpha_test || s_gpu.blend_sfactor != 0x302 || s_gpu.blend_dfactor != 0x303 || s_sv_alias || !v
        || (s_gpu.blend_equation && s_gpu.blend_equation != 0x8006) || !(((func & 7) == 4 && (ref & 0xFF) < 255) || (func & 7) >= 6))
        return 0;
    if (on < 0) { const char *e = getenv("FIFS_OPAQUE"), *a = getenv("RECOMP_GPU_ATEST"); on = !(e && e[0] == '0') && !(a && a[0] == '0'); }
    if (!on) return 0;
    const uint8_t nf = v->noscan_fail, ns = v->noscan_skip;
    s_gpu.alpha_func = 0x206; s_gpu.alpha_ref = 255;
    r = gpu_atest_never_fails_x(use_rc);
    s_gpu.alpha_func = func; s_gpu.alpha_ref = ref;
    if (!r) { v->noscan_fail = nf; v->noscan_skip = ns; }
    return r;
}

typedef struct { GpuVsh *v; GpuProg *f; GLuint prog; GpuLocs l; uint32_t const_gen; float *clast; } GpuPair;
#define GPU_MAX_PAIR 2048
static GpuPair s_pairs[GPU_MAX_PAIR];
static int s_npairs;

#define GPU_PAIR_HT 4096
static int16_t s_pair_ht[GPU_PAIR_HT];      /* index + 1 into s_pairs, by (v, f) */
/* build 130: the shaders of v and f when one was still compiling (nv2a_shc.inc): taken once done, and
 * waited for while many compiles are waiting (a level's first frame wants dozens) or once a draw has been
 * left out for RECOMP_SHC_MAXSKIP ms (build 131, 1000); otherwise 0, and the draw is left out */
static int gpu_shc_ready(struct GpuVsh *v, GpuProg *f)
{
    const int wait = (int)shc_pending() >= s_shc_burst || s_kblend == 4;     // (the first draw of a target nobody cleared)
    if (v && v->src && v->need != f->need) gpu_vsh_pick(v, f->need); if (v && v->vs_job) v->vs = shc_take(GL_VERTEX_SHADER, &v->vs_job, wait || shc_overdue(v->vs_job));
    if (f && f->fs_job) f->fs = shc_take(GL_FRAGMENT_SHADER, &f->fs_job, wait || shc_overdue(f->fs_job));
    if ((v && v->vs_job) || (f && f->fs_job)) { s_shc_n_skip++; return 0; }
    return 1;
}

static GpuPair *gpu_pair_for(GpuVsh *v, GpuProg *f)
{
    GpuPair *pr;
    static GpuPair *last;                  /* build 100: the draw before's pair */
    if (last && last->v == v && last->f == f)
        return last;
    uint32_t slot = ((uint32_t)(v - s_vshs) * 2654435761u ^ (uint32_t)(f - s_progs) * 40503u) & (GPU_PAIR_HT - 1);
    while (s_pair_ht[slot]) {
        pr = &s_pairs[s_pair_ht[slot] - 1];
        if (pr->v == v && pr->f == f)
            return last = pr;
        slot = (slot + 1) & (GPU_PAIR_HT - 1);
    }
    if (s_npairs >= GPU_MAX_PAIR)
        return NULL;
    s_pair_ht[slot] = (int16_t)(s_npairs + 1);
    pr = &s_pairs[s_npairs++];
    pr->v = v;
    pr->f = f;
    pr->prog = pw_link(gpu_vs_for(v, f), f->fs);
    pr->const_gen = 0xFFFFFFFFu;
    pw_locs(pr->prog, &pr->l);
    return last = pr;
}

static uint16_t s_gidx[NV_MAX_INDICES * 2];

/* The vertex program's constants, as its c[] array holds them. Sent only
 * when they differ from what this program last had.
 * build 97: pr->clast is the program's copy (what it last sent). Only the constants in blocks of 8
 * written since that send (nv2a_vsh_const_blk_gen) are compared, and copied into it when they
 * differ, in one pass; the copy is what is sent. Before: every constant gathered into a temporary,
 * the whole of it compared with the copy, copied again and sent from the temporary -- 3 KB four
 * times a draw for a program that reads all 192 (the indexed ones). */
static inline int gpu_c4_update(float *dst, const float *src)
{
    uint32_t a[4], b[4];
    memcpy(a, dst, 16);
    memcpy(b, src, 16);
    if (!((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3])))
        return 0;
    memcpy(dst, b, 16);
    return 1;
}
#if defined(__vita__)
float *glq_uniform_at_begin(GLint loc, GLint first, GLsizei n);
void glq_uniform_at_end(void);
#endif
static void gpu_vsh_constants_upload(GpuPair *pr)
{
    const GpuVsh *v = pr->v;
    const float *all;
    const uint32_t *bg;
    uint32_t g = nv2a_vsh_const_gen(), pg = pr->const_gen;
    int n, i, diff = 0, every, lo = 192, hi = -1;
    if (pr->l.u_c < 0 || pg == g)
        return;
    pr->const_gen = g;
    all = nv2a_vsh_constants();
    n = v->ncon < 0 ? 192 : v->ncon;
    if (!n)
        return;
    if (!pr->clast) {
#if defined(__vita__)
        pr->clast = (float *)memalign(16, sizeof(float) * 4 * (size_t)n);   // fifastreet: for the NEON copies below
#else
        pr->clast = (float *)malloc(sizeof(float) * 4 * (size_t)n);
#endif
        if (!pr->clast) {
            static float tmp[192 * 4];
            if (v->ncon < 0) { glUniform4fv(pr->l.u_c, n, all); return; }
            for (i = 0; i < n; i++)
                memcpy(&tmp[i * 4], &all[v->con[i] * 4], sizeof(float) * 4);
            glUniform4fv(pr->l.u_c, n, tmp);
            return;
        }
        if (v->ncon < 0)
            memcpy(pr->clast, all, sizeof(float) * 4 * 192);
        else
            for (i = 0; i < n; i++)
                memcpy(&pr->clast[i * 4], &all[v->con[i] * 4], sizeof(float) * 4);
        glUniform4fv(pr->l.u_c, n, pr->clast);
        return;
    }
    bg = nv2a_vsh_const_blk_gen();
    /* a copy from long ago (generations wrap): compare everything */
    every = pg == 0xFFFFFFFFu || g - pg >= 0x40000000u;
#define CBLK_NEW(b) (every || (int32_t)(bg[b] - pg) > 0)
#if defined(__vita__)
    {   // fifastreet: the load has already compared: the new blocks go from the registers straight into the GL thread's queue, a
        // send for each run of them. A gap of one old block is cheaper sent than a second send
        if (v->ncon < 0) {
            int b = 0;
            while (b < 192 / 8) {
                int e;
                float *d;
                if (!CBLK_NEW(b)) { b++; continue; }
                for (e = b + 1; e < 192 / 8 && (CBLK_NEW(e) || (e + 1 < 192 / 8 && CBLK_NEW(e + 1))); e++) ;
                d = glq_uniform_at_begin(pr->l.u_c, b * 8, (e - b) * 8);
                if (b < lo) lo = b;
                hi = e;
                diff += e - b;
                for (; b < e; b++, d += 32) {        // a block: 128 bytes
                    const float *from = &all[b * 32];
                    __asm__ volatile("vldmia %0, {d16-d31}\n\tvstmia %1, {d16-d31}" : : "r"(from), "r"(d)
                        : "q8", "q9", "q10", "q11", "q12", "q13", "q14", "q15", "memory");
                }
                glq_uniform_at_end();
            }
            {   // FIFS_CSTAT=1: blocks sent, and those the one send from the first to the last would have been
                static int on = -1;
                static uint32_t sends, sent, whole;
                if (on < 0) on = getenv("FIFS_CSTAT") != NULL;
                if (on && hi >= 0) {
                    sent += (uint32_t)diff; whole += (uint32_t)(hi - lo);
                    if (++sends % 50000u == 0) fprintf(stderr, "[CSTAT] %u sends, %.1f blocks each, %.1f in one piece\n", sends, (double)sent / sends, (double)whole / sends);
                }
            }
        } else {
            float *d;
            for (i = 0; i < n && !CBLK_NEW(v->con[i] >> 3); i++) ;
            if (i == n) return;
            lo = i;
            for (i = n - 1; !CBLK_NEW(v->con[i] >> 3); i--) ;
            hi = i;
            d = glq_uniform_at_begin(pr->l.u_c, lo, hi - lo + 1);
            for (i = lo; i <= hi; i++, d += 4)
                vst1q_f32(d, vld1q_f32(&all[v->con[i] * 4]));
            glq_uniform_at_end();
        }
        return;
    }
#endif
    if (v->ncon < 0) {
        int b, c;
        for (b = 0; b < 192 / 8; b++)
            if (CBLK_NEW(b))
                for (c = b * 8; c < b * 8 + 8; c++)
                    if (gpu_c4_update(&pr->clast[c * 4], &all[c * 4])) {
                        if (lo > c) lo = c;
                        hi = c;
                    }
    } else {
        for (i = 0; i < n; i++) {
            const int k = v->con[i];
            if (CBLK_NEW(k >> 3))
                if (gpu_c4_update(&pr->clast[i * 4], &all[k * 4])) {
                    if (lo > i) lo = i;
                    hi = i;
                }
        }
    }
#undef CBLK_NEW
#if !defined(__vita__)
    {   /* desktop: the copy must now hold exactly what the program reads (RECOMP_CONST_VERIFY=1) */
        static int vf = -1;
        static uint32_t bad, checked;
        if (vf < 0) vf = getenv("RECOMP_CONST_VERIFY") != NULL;
        if (vf) {
            for (i = 0; i < n; i++) {
                const int k = v->ncon < 0 ? i : v->con[i];
                if (memcmp(&pr->clast[i * 4], &all[k * 4], 16) && bad++ < 20)
                    fprintf(stderr, "[CVERIFY] pair %d constant %d differs after the update\n", (int)(pr - s_pairs), k);
            }
            if ((++checked & 0x3FFFu) == 0)
                fprintf(stderr, "[CVERIFY] %u uploads checked, %u constants wrong\n", checked, bad);
        }
    }
#endif
    diff = hi >= lo;
    if (diff)
        glUniform4fv(pr->l.u_c, n, pr->clast);
}

/* Vertex data for one draw, gathered into a single interleaved buffer: only
 * the attributes the program reads, only the vertices the indices reach
 * (rebased to start at 0), each attribute at its own size. The title's
 * arrays come from several streams with wide strides; handed to vitaGL as
 * they are, each attribute was copied whole-stride from vertex 0 to the
 * highest index -- several MB a frame -- and its "one interleaved buffer"
 * guess got multi-stream layouts wrong (the spiky world of builds 6-7).
 * One stream-draw buffer in the GPU's scratch ring needs no further copy. */
static uint8_t *s_vpack;
static size_t s_vpack_cap;
static GLuint s_vbo, s_ibo;

typedef struct {
    const uint8_t *src;
    uint32_t sstride, bytes, off;
    GLenum type;
    GLint size;
    GLboolean norm;
    int cmp;
    uint32_t sbytes;     /* bytes read per vertex when the attribute is widened */
} GpuPackAttr;

#if defined(__vita__)
/* One vertex array object per packed layout, its attribute pointers set
 * once. Re-pointing the default VAO for every draw made vitaGL treat each
 * draw as a new layout and re-patch the vertex program; a VAO that never
 * changes lets its layout cache hit. */
typedef struct { uint32_t key[17]; GLuint vao; } GpuVao;
#define GPU_MAX_VAO 256
static GpuVao s_vaos[GPU_MAX_VAO];
static int s_nvaos;
#define GPU_VAO_SLOTS 1024
static int16_t s_vao_slot[GPU_VAO_SLOTS];
#endif

/* ---- static vertex data cache --------------------------------------------
 *
 * Most of what a frame draws is the same vertex buffers at the same guest
 * addresses as the frame before. Each draw's packed vertices are kept in a
 * GPU-visible arena keyed by where they came from (attribute addresses,
 * formats, vertex range), checked each use against a few sampled vertices,
 * and reused without being repacked or copied. On the Vita that removed
 * ~50 ms a frame of uncached memory writes. Data that changes between uses
 * is marked dynamic after a few misses and repacked every draw instead.
 * The arena is a ring: allocation evicts the oldest entries, never one the
 * GPU may still be reading (used in the last few frames). */
typedef struct {
    uint32_t key[5];          /* layout hash, first attribute address, nv, pstride, na */
    uint32_t check;           /* sampled content hash of the copy */
    int32_t rec;              /* its arena record, -1 = none */
    uint32_t last_frame;
    uint8_t used, dyn;
    uint8_t stable;           /* build 96: uses in a row whose sampled check matched */
    uint32_t check2;          /* build 115: index entries -- the second half of their content hash */
    uint16_t imin, imax;      /*   and the index range (the copy is rebased by imin) */
} VcEntry;
/* build 96 (RECOMP_GPU_VC_STAGGER, default 1): an entry whose sampled vertices matched 16 uses in a row
 * is sampled on every fourth frame only (staggered by slot), as textures are: the samples are cache
 * misses in the title's vertex buffers, ~5 a draw per attribute. RECOMP_GPU_VC_STAGGER_AB=<s>: on and
 * off every s seconds ([FPS] "vertex cache checks:" says which). s_vc_stagger: near the top. */
typedef struct {              /* one arena allocation, in allocation order */
    uint32_t off, bytes, last_frame;
    int32_t entry;            /* -1 once the entry moved on */
} VcRec;
#define VC_SLOTS 8192
#define VC_RECS 32768
static VcEntry s_vc[VC_SLOTS];
static VcRec s_vc_rec[VC_RECS];
static uint8_t *s_vc_arena;
static uint32_t s_vc_size;

static uint32_t vc_fnv(uint32_t h, const uint8_t *p, uint32_t n)
{
    /* a word at a time (FNV-style mixing): this runs for every attribute of
     * every draw, and a byte at a time was a visible share of the GPU thread */
    while (n >= 4) {
        uint32_t w;
        memcpy(&w, p, 4);
        h = (h ^ w) * 16777619u;
        h ^= h >> 13;
        p += 4; n -= 4;
    }
    while (n--) h = (h ^ *p++) * 16777619u;
    return h;
}

static void vc_init(void)
{
    const char *e = getenv("RECOMP_GPU_VCACHE");
    s_vc_on = e ? atoi(e) != 0 : 1;
    {
        const char *d = getenv("RECOMP_GPU_VDIRECT");
        s_vdirect = !(d && d[0] == '0');
    }
    if (!s_vc_on)
        return;
    s_vc_size = 16u << 20;
    {   /* RECOMP_GPU_VCACHE_MB: arena size (testing the ring under pressure) */
        const char *m = getenv("RECOMP_GPU_VCACHE_MB");
        if (m && atoi(m) > 0 && atoi(m) <= 64) s_vc_size = (uint32_t)atoi(m) << 20;
    }
#if defined(__vita__)
    s_vc_arena = (uint8_t *)vglAlloc(s_vc_size, VGL_MEM_VRAM);
    if (!s_vc_arena) s_vc_arena = (uint8_t *)vglAlloc(s_vc_size, VGL_MEM_RAM);
#else
    s_vc_arena = (uint8_t *)malloc(s_vc_size);
#endif
    if (!s_vc_arena) { s_vc_on = 0; return; }
    fprintf(stderr, "  [GPU] static vertex cache: %u MB\n", s_vc_size >> 20);
}

// fifastreet: the table never forgot a mesh, and ten matches in a row filled it: a third of the draws were packed again at every
// frame. The one to give up among the 16 places a mesh can be in: the one drawn longest ago, never in the last two seconds.
// One not drawn for a minute goes even if there is a free place, so that the runs stay short
static inline VcEntry *vc_older(VcEntry *old, VcEntry *e)
{
	const uint32_t idle = s_gpu_frame - e->last_frame;
	return idle > 120 && (!old || idle > s_gpu_frame - old->last_frame) ? e : old;
}
static inline VcEntry *vc_place(VcEntry *old, VcEntry *unused)
{
	if (unused && (!old || s_gpu_frame - old->last_frame < 3600)) return unused;
	if (old && old->rec >= 0 && s_vc_rec[old->rec].entry == (int32_t)(old - s_vc)) s_vc_rec[old->rec].entry = -1;	// its copy leaves with the ring
	return old;
}

// A new match: the meshes of the one before are in other places of the memory by now, and only made every search longer. Their copies
// stay in the ring until it comes round, as the chip may still be reading them. FIFS_VC_KEEP=1: as before
static void vc_forget(void)
{
	{ const char *e = getenv("FIFS_VC_KEEP"); if (s_vc_on <= 0 || (e && e[0] == '1')) return; }
	uint32_t i, n = 0;
	for (i = 0; i < VC_SLOTS; i++) n += s_vc[i].used;
	memset(s_vc, 0, sizeof(s_vc));
	for (i = 0; i < s_vc_rec_n; i++) s_vc_rec[(s_vc_rec_head + i) % VC_RECS].entry = -1;
	fprintf(stderr, "[GPU] a new venue: %u meshes forgotten\n", n);
}

/* The record at the front of the queue -- the next one in arena order from
 * the allocation point -- leaves it: a stale one (not drawn in the last
 * few frames, so the GPU is done with it) is retired; one still in use
 * stays where it is in the arena and goes to the back of the queue, the
 * allocation point moving past it. Records stay in arena order from the
 * allocation point either way.
 *
 * Retiring only, as before, stopped the ring at the first record still
 * in use: data drawn every frame (Crypto, the HUD, the sky) sat in front
 * of the allocation point for good, and once the ring had gone round once
 * nothing new was cached again -- after the first area of a level every
 * new mesh was repacked for every draw it made (half the draws of a frame
 * on the Vita). */
static void vc_front_leave(uint32_t *off)
{
    VcRec *r = &s_vc_rec[s_vc_rec_head];
    uint32_t i = s_vc_rec_head;
    if (s_gpu_frame - r->last_frame < 6) {     /* GPU may still read it (6: the GL thread is up to a frame behind) */
        uint32_t j = (s_vc_rec_head + s_vc_rec_n) % VC_RECS;     /* the back: free since n < VC_RECS */
        s_vc_rec[j] = *r;
        if (r->entry >= 0 && s_vc[r->entry].rec == (int32_t)i)
            s_vc[r->entry].rec = (int32_t)j;
        *off = r->off + r->bytes;
    } else {
        if (r->entry >= 0 && s_vc[r->entry].rec == (int32_t)i)
            s_vc[r->entry].rec = -1;
        s_vc_rec_n--;
    }
    s_vc_rec_head = (s_vc_rec_head + 1) % VC_RECS;
}

static uint8_t *vc_alloc(VcEntry *e, uint32_t bytes)
{
    uint32_t off, ri, moved = 0, n0;
    bytes = (bytes + 15u) & ~15u;
    if (bytes > s_vc_size / 8)
        return NULL;
    if (s_vc_rec_n >= VC_RECS - 1) {
        /* Every record slot taken. This used to give up straight away --
         * and since records only ever leave while an allocation goes
         * round the ring, nothing was cached again for the rest of the
         * session (build 25 on the Vita: 300 draws a frame repacked).
         * Let the front go instead, as an allocation would: retired if
         * the GPU is done with it, otherwise to the back with the
         * allocation point moved past it. */
        uint32_t o = s_vc_head, tries = 0, n1 = s_vc_rec_n;
        s_vc_recs_full++;
        while (s_vc_rec_n >= VC_RECS - 1 && tries++ <= n1) {
            if (s_vc_rec[s_vc_rec_head].off < o) {
                /* the front is behind the allocation point: the ring
                 * wrapped, so everything up to the end is free */
                o = 0;
            }
            vc_front_leave(&o);
        }
        s_vc_head = o;
        if (s_vc_rec_n >= VC_RECS - 1)
            return NULL;
    }
    off = s_vc_head;
    n0 = s_vc_rec_n;
    /* s_vc_head follows every record that leaves the front, so the queue
     * stays in arena order from it even when this gives up part way */
    for (;;) {
        VcRec *r;
        if (moved > n0 + 1)                     /* gone all the way round: all in use */
            return NULL;
        if (off + bytes > s_vc_size) {
            /* too little room before the end: everything recorded there
             * leaves the front, then the ring starts again at 0 */
            while (s_vc_rec_n && s_vc_rec[s_vc_rec_head].off >= off) {
                uint32_t o = off;
                vc_front_leave(&o);
                if (o > off) s_vc_head = off = o;
                if (++moved > n0 + 1) return NULL;
            }
            s_vc_head = off = 0;
            continue;
        }
        if (!s_vc_rec_n)
            break;
        r = &s_vc_rec[s_vc_rec_head];
        if (r->off >= off + bytes || r->off + r->bytes <= off)
            break;                              /* the front record is clear of it */
        vc_front_leave(&off);
        s_vc_head = off;
        moved++;
    }
    s_vc_head = off + bytes;
    ri = (s_vc_rec_head + s_vc_rec_n) % VC_RECS;
    s_vc_rec[ri].off = off;
    s_vc_rec[ri].bytes = bytes;
    s_vc_rec[ri].last_frame = s_gpu_frame;
    s_vc_rec[ri].entry = (int32_t)(e - s_vc);
    s_vc_rec_n++;
    if (e->rec >= 0 && s_vc_rec[e->rec].entry == (int32_t)(e - s_vc))
        s_vc_rec[e->rec].entry = -1;            /* the old copy is orphaned */
    e->rec = (int32_t)ri;
    return s_vc_arena + off;
}

/* ---- build 115: index cache ------------------------------------------------
 * A draw whose indices are one IDXREF run (D3D's DrawIndexedVertices: an address in the title's
 * index buffer and a count) keeps its rebased copy in the vertex cache's arena, keyed by that address
 * and count, and checked each use against a hash of the whole run (any one changed index always
 * changes it): no copy into the draw's own index array, no range scan, no rebase, no copy into the GL
 * queue and none by vitaGL -- the Vita's element buffer is pointed at the arena copy. A run that
 * changes between uses three times is left uncached. RECOMP_GPU_ICACHE=0 turns it off. */
#if defined(__vita__)
static GLuint s_ibc;                  /* the element buffer pointed at a cached copy */
#endif
static void ic_hash(const uint16_t *p, uint32_t n, uint32_t *h1, uint32_t *h2)
{
    /* four lanes of h = (h ^ w) * K over 32-bit words (each step a bijection in h and in w) */
    uint32_t i = 0, nw = n >> 1, a0 = 0x811C9DC5u ^ n, a1 = 0x01000193u, a2 = 0x9E3779B9u, a3 = 0x85EBCA6Bu ^ n;
    const uint32_t K = 0x01000193u;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    {
        uint32x4_t h = { a0, a1, a2, a3 };
        const uint32x4_t k = vdupq_n_u32(K);
        for (; i + 8u <= nw; i += 8u) {
            const uint32x4_t w0 = vld1q_u32((const uint32_t *)p + i), w1 = vld1q_u32((const uint32_t *)p + i + 4);
            h = vmulq_u32(veorq_u32(h, w0), k);
            h = vmulq_u32(veorq_u32(h, w1), k);
        }
        a0 = vgetq_lane_u32(h, 0); a1 = vgetq_lane_u32(h, 1); a2 = vgetq_lane_u32(h, 2); a3 = vgetq_lane_u32(h, 3);
    }
#else
    for (; i + 8u <= nw; i += 8u) {
        const uint32_t *w = (const uint32_t *)p + i;
        a0 = (a0 ^ w[0]) * K; a1 = (a1 ^ w[1]) * K; a2 = (a2 ^ w[2]) * K; a3 = (a3 ^ w[3]) * K;
        a0 = (a0 ^ w[4]) * K; a1 = (a1 ^ w[5]) * K; a2 = (a2 ^ w[6]) * K; a3 = (a3 ^ w[7]) * K;
    }
#endif
    for (; i < nw; i++) a0 = (a0 ^ ((const uint32_t *)p)[i]) * K;
    if (n & 1u) a1 = (a1 ^ p[n - 1]) * K;
    a0 ^= a0 >> 15; a1 ^= a1 >> 13; a2 ^= a2 >> 16; a3 ^= a3 >> 14;
    *h1 = a0 ^ (a2 * 0x27D4EB2Du);
    *h2 = a1 ^ (a3 * 0x165667B1u);
}

static void gpu_pack_attr(uint8_t *dst, uint32_t dstride, const GpuPackAttr *pa, uint32_t nv)
{
    const uint8_t *sp = pa->src;
    uint8_t *dp = dst + pa->off;
    uint32_t k;
    if (pa->cmp) {                                   /* packed 11:11:10 -> float3 */
        for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) {
            uint32_t w;
            float f[3];
            memcpy(&w, sp, 4);
            f[0] = (float)((int32_t)(w << 21) >> 21) / 1023.0f;
            f[1] = (float)((int32_t)(w << 10) >> 21) / 1023.0f;
            f[2] = (float)((int32_t)w >> 22) / 511.0f;
            memcpy(dp, f, 12);
        }
        return;
    }
    if (pa->sbytes && pa->sbytes != pa->bytes) {      /* widen: copy, then fill */
        uint8_t fill[8];
        uint32_t sb = pa->sbytes, nb = pa->bytes;
        memset(fill, 0, sizeof fill);
        if (pa->type == GL_UNSIGNED_BYTE) fill[3] = 0xFF;                    /* w = 1.0 */
        else if (pa->norm) { fill[6] = 0xFF; fill[7] = 0x7F; }               /* w = 32767 -> 1.0 */
        else fill[6] = 1;                                                    /* w = 1 */
        for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) {
            memcpy(dp, fill, nb);
            memcpy(dp, sp, sb);
        }
        return;
    }
#define PACK_PF() __builtin_prefetch((const void *)(sp + 8u * pa->sstride))
    switch (pa->bytes) {
    case 4:  for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) { PACK_PF(); memcpy(dp, sp, 4); }  break;
    case 8:  for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) { PACK_PF(); memcpy(dp, sp, 8); }  break;
    case 12: for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) { PACK_PF(); memcpy(dp, sp, 12); } break;
    case 16: for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) { PACK_PF(); memcpy(dp, sp, 16); } break;
    default: for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) memcpy(dp, sp, pa->bytes); break;
    }
#undef PACK_PF
}

/* Draw the current program batch with its vertex program on the GPU.
 * Returns 0 to fall back to the CPU path. */
/* build 121, RECOMP_PROBE=<vertex program hash, hex>[:<every s, default 15>] (both platforms; needs
 * RECOMP_GPU_DBGVIEW on for the debug outputs, e.g. RECOMP_GPU_DBGVIEW=60 RECOMP_GPU_DBGVIEW_MODES=0):
 * right after a draw of that vertex program, the same draw again into a scratch target of the render
 * target's size, with no depth, stencil, blending or scissor, once per debug output -- the picture,
 * v_d0, texture 0, texture 1, r1 and the fog factor -- each read back and averaged over the pixels the
 * draw covered: "[PROBE]" numbers the Vita and the desktop can be compared by, for one draw with the
 * same inputs (the player looks dark on the Vita only). */
static uint32_t s_probe_hash;        /* (the one being probed, for the log) */
static const GpuVsh *s_probe_vp;      /* (and its program: the constants it reads) */
static uint32_t s_probe_hh[4], s_probe_t[4], s_probe_nidx[4];   /* hash@t0#indices */   /* RECOMP_PROBE=hash[@t0][,hash[@t0]...][:every] */
static int s_probe_nh;
static int s_probe_every = -2;
static uint64_t s_probe_next[4];
static GLuint s_probe_fbo, s_probe_tex;
static int s_probe_w, s_probe_h;
static uint8_t *s_probe_px;
static double s_probe_sum[8][4];
static uint32_t s_probe_n[8];
static uint8_t *s_probe_mask;
static const int s_probe_modes[8] = { 1, 0, 3, 7, 8, 9, 1, 2 };  /* the last two: a VS register in v_d0 (xyz, length) */
static int s_probe_vreg = -2;           /* RECOMP_PROBE_VREG: 0-11 = R0-R11, 12 = input 1 (the normal) */
static int gpu_probe_want(const GpuVsh *v)
{
    if (s_probe_every == -2) {
        const char *e = getenv("RECOMP_PROBE");
        s_probe_every = -1;
        if (e && s_dbg_period > 0) {
            const char *c = strchr(e, ':');
            int i;
            s_probe_every = c ? atoi(c + 1) : 15;
            if (s_probe_every < 1) s_probe_every = 1;
            while (*e && *e != ':' && s_probe_nh < 4) {
                char *end;
                s_probe_hh[s_probe_nh] = (uint32_t)strtoul(e, &end, 16);
                s_probe_t[s_probe_nh] = *end == '@' ? (uint32_t)strtoul(end + 1, &end, 16) : 0;
                s_probe_nidx[s_probe_nh] = *end == '#' ? (uint32_t)strtoul(end + 1, &end, 10) : 0;
                s_probe_nh++;
                e = end;
                if (*e == ',') e++; else break;
            }
            for (i = 0; i < 4; i++) s_probe_next[i] = gpu_now_us() + 30000000u;
        }
    }
    if (s_probe_every < 0) return 0;
    {
        int i;
        for (i = 0; i < s_probe_nh; i++) {
            if (!s_probe_hh[i] && !s_probe_t[i]) continue;                  /* (0 alone: none) */
            if ((s_probe_hh[i] && v->hash != s_probe_hh[i]) || (s_probe_t[i] && s_gpu.texs[0].offset != s_probe_t[i])) continue;
            if (s_probe_nidx[i] && s_gpu.idx_count != s_probe_nidx[i]) continue;
            if (gpu_now_us() < s_probe_next[i]) return 0;
            s_probe_next[i] = gpu_now_us() + (uint64_t)s_probe_every * 1000000u;
            s_probe_hash = v->hash; s_probe_vp = v;
            s_probe_flipdump = 1;
            return 1;
        }
    }
    return 0;
}
static void gpu_probe_begin(const GpuRT *rt, const GpuPair *pr, int k)
{
    const int w = rt->tw, h = rt->th;
    if (k == 0 && (!s_probe_fbo || s_probe_w != w || s_probe_h != h)) {
        if (!s_probe_fbo) { glGenFramebuffers(1, &s_probe_fbo); glGenTextures(1, &s_probe_tex); }
        glActiveTexture(GL_TEXTURE0 + 7);      /* (not a unit the draw samples) */
        glBindTexture(GL_TEXTURE_2D, s_probe_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, s_probe_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_probe_tex, 0);
        glActiveTexture(GL_TEXTURE0);
        gpu_tb_forget();
        free(s_probe_px); free(s_probe_mask);
        s_probe_px = (uint8_t *)malloc((size_t)w * h * 4);
        s_probe_mask = (uint8_t *)malloc((size_t)w * h);
        s_probe_w = w; s_probe_h = h;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s_probe_fbo);
    glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND); glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    if (pr->l.u_dbg >= 0) glUniform1f(pr->l.u_dbg, (float)s_probe_modes[k]);
    if (pr->l.u_vdbg >= 0) {
        float vv[4] = { 0, 0, 0, 0 };
        if (s_probe_vreg == -2) { const char *e = getenv("RECOMP_PROBE_VREG"); s_probe_vreg = e ? atoi(e) : 9; }
        if (k >= 6) vv[0] = (float)(s_probe_vreg + 1);
        glUniform4fv(pr->l.u_vdbg, 1, vv);
    }
}
static void gpu_probe_end(int k)
{
    const int n = s_probe_w * s_probe_h;
    int i;
    if (!s_probe_px) return;
    glReadPixels(0, 0, s_probe_w, s_probe_h, GL_RGBA, GL_UNSIGNED_BYTE, s_probe_px);
    s_probe_sum[k][0] = s_probe_sum[k][1] = s_probe_sum[k][2] = s_probe_sum[k][3] = 0; s_probe_n[k] = 0;
    for (i = 0; i < n; i++) {
        const uint8_t *q = s_probe_px + 4 * i;
        int in;
        if (k == 0) s_probe_mask[i] = q[3] != 0;          /* v_d0 view writes alpha 1 wherever drawn */
        in = s_probe_mask[i] != 0;
        if (!in) continue;
        s_probe_sum[k][0] += q[0]; s_probe_sum[k][1] += q[1]; s_probe_sum[k][2] += q[2]; s_probe_sum[k][3] += q[3];
        s_probe_n[k]++;
    }
}

#if !defined(__vita__)
/* Desktop debugging (RECOMP_WATCH_FILL=1): find in guest memory the 16 bytes a skinned draw's c54
 * came from (fill colour + the int in its w) and log every write to that word: the faulting host
 * address, relative to the binary's load base, for nm. One page is write-protected at a time; a
 * helper thread re-protects it 20 ms after each fault. */
#include <signal.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
static uintptr_t s_watch_addr, s_watch_page, s_watch_addr2, s_watch_page2;
static volatile int s_watch_armed;
static int s_watch_read;          /* RECOMP_WATCH_READ: every access within 16 bytes, reads too */
static struct sigaction s_watch_prev;
static uint32_t s_watch_hits;
/* Each write fault in the watched page(s): unprotect, remember the word, single-step the store
 * (TF), and in SIGTRAP compare the word: a change names the instruction that made it. */
static __thread uint32_t s_watch_old, s_watch_stepping;
static __thread uintptr_t s_watch_rip;
static __thread void *s_watch_bt[8];
static __thread int s_watch_nbt;
static void watch_protect(int prot)
{
    mprotect((void *)s_watch_page, 4096, prot);
    if (s_watch_page2) mprotect((void *)s_watch_page2, 4096, prot);
}
static void watch_trap(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    (void)sig; (void)si;
    if (!s_watch_stepping) return;
    s_watch_stepping = 0;
    uc->uc_mcontext.gregs[REG_EFL] &= ~0x100;
    if (s_watch_read) { watch_protect(PROT_NONE); return; }
    {
        uint32_t now = *(volatile uint32_t *)s_watch_addr;
        if (now != s_watch_old && s_watch_hits < 300) {
            Dl_info di;
            int i;
            s_watch_hits++;
            fprintf(stderr, "[WATCH] %08X -> %08X", s_watch_old, now);
            if (dladdr((void *)s_watch_rip, &di))
                fprintf(stderr, " at rip off %lx (%s)", (unsigned long)(s_watch_rip - (uintptr_t)di.dli_fbase), di.dli_sname ? di.dli_sname : "?");
            for (i = 2; i < s_watch_nbt; i++)
                if (dladdr(s_watch_bt[i], &di))
                    fprintf(stderr, " <- %lx", (unsigned long)((uintptr_t)s_watch_bt[i] - (uintptr_t)di.dli_fbase));
            fprintf(stderr, "\n");
        }
    }
    watch_protect(PROT_READ);
}
static void watch_handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    uintptr_t a = (uintptr_t)si->si_addr;
    if ((s_watch_page && a >= s_watch_page && a < s_watch_page + 4096) ||
        (s_watch_page2 && a >= s_watch_page2 && a < s_watch_page2 + 4096)) {
        watch_protect(PROT_READ | PROT_WRITE);
        s_watch_old = *(volatile uint32_t *)s_watch_addr;
        s_watch_rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
        s_watch_nbt = backtrace(s_watch_bt, 8);
        if (s_watch_read && ((a >= s_watch_addr - 16 && a < s_watch_addr + 16) ||
                             (s_watch_addr2 && a >= s_watch_addr2 - 16 && a < s_watch_addr2 + 16))) {
            static uintptr_t seen[64][2]; static int ns;
            const uintptr_t k1 = s_watch_rip, k2 = s_watch_nbt > 3 ? (uintptr_t)s_watch_bt[3] : 0;
            int i;
            for (i = 0; i < ns && !(seen[i][0] == k1 && seen[i][1] == k2); i++) ;
            if (i == ns && ns < 64) {
                Dl_info di;
                seen[ns][0] = k1; seen[ns][1] = k2; ns++;
                fprintf(stderr, "[WATCH] access +%d (word %08X)", (int)((a >= s_watch_addr - 16 && a < s_watch_addr + 16) ? (intptr_t)(a - s_watch_addr) : (intptr_t)(a - s_watch_addr2)), s_watch_old);
                if (dladdr((void *)s_watch_rip, &di))
                    fprintf(stderr, " at rip off %lx (%s)", (unsigned long)(s_watch_rip - (uintptr_t)di.dli_fbase), di.dli_sname ? di.dli_sname : "?");
                for (i = 2; i < s_watch_nbt; i++)
                    if (dladdr(s_watch_bt[i], &di))
                        fprintf(stderr, " <- %lx", (unsigned long)((uintptr_t)s_watch_bt[i] - (uintptr_t)di.dli_fbase));
                fprintf(stderr, "\n");
            }
        }
        s_watch_stepping = 1;
        uc->uc_mcontext.gregs[REG_EFL] |= 0x100;
        return;
    }
    if (s_watch_prev.sa_flags & SA_SIGINFO) s_watch_prev.sa_sigaction(sig, si, ucv);
    else if (s_watch_prev.sa_handler != SIG_DFL && s_watch_prev.sa_handler != SIG_IGN) s_watch_prev.sa_handler(sig);
    else { signal(sig, SIG_DFL); raise(sig); }
}
static void *watch_thread(void *arg)
{
    (void)arg;
    for (;;) {
        struct timespec ts = { 0, 20000000 };
        nanosleep(&ts, NULL);
        if (!s_watch_armed && s_watch_page) {
            struct sigaction st;
            memset(&st, 0, sizeof st);
            st.sa_sigaction = watch_trap;
            st.sa_flags = SA_SIGINFO;
            sigaction(SIGTRAP, &st, NULL);
            s_watch_armed = 1;
            if (mprotect((void *)s_watch_page, 4096, s_watch_read ? PROT_NONE : PROT_READ)) { static int e; if (!e++) perror("[WATCH] mprotect"); }
            if (s_watch_page2) mprotect((void *)s_watch_page2, 4096, s_watch_read ? PROT_NONE : PROT_READ);
        }
    }
    return NULL;
}
void nv2a_dbg_watch_arm(uint32_t va);
void nv2a_dbg_watch_read_arm(uint32_t va);
void nv2a_dbg_watch_read_arm(uint32_t va) { s_watch_read = 1; nv2a_dbg_watch_arm(va); }
void nv2a_dbg_watch_arm(uint32_t va)
{
    pthread_t th;
    struct sigaction sa;
    if (s_watch_page) return;
    s_watch_addr = (uintptr_t)XBOX_HOSTPTR(va);
    s_watch_page = s_watch_addr & ~(uintptr_t)4095;
    if ((va & 0xF0000000u) == 0x80000000u) {   /* the contiguous window's low alias too */
        s_watch_addr2 = (uintptr_t)XBOX_HOSTPTR(va & 0x0FFFFFFFu);
        s_watch_page2 = s_watch_addr2 & ~(uintptr_t)4095;
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = watch_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, &s_watch_prev);
    pthread_create(&th, NULL, watch_thread, NULL);
    fprintf(stderr, "[WATCH] watching va %08X\n", va);
}
static void watch_find_fill(const float *c54)
{
    static int done;
    uint32_t want[3], va;
    int found = 0;
    if (done || !getenv("RECOMP_WATCH_FILL")) return;
    {   /* only once the int in w has settled at 8 (the copy in memory may be a frame ahead) */
        uint32_t w; memcpy(&w, c54 + 3, 4);
        if (w != 8u) return;
    }
    done = 1;
    memcpy(want, c54, 12);
    for (va = 0x00010000u; va < 0x04000000u - 16; va += 4) {
        const uint32_t *q = (const uint32_t *)(const void *)XBOX_HOSTPTR(va);
        if (q[0] == want[0] && q[1] == want[1] && q[2] == want[2]) {
            int k;
            found++;
            fprintf(stderr, "[WATCH] c54 found at va %08X (w %u):", va, q[3]);
            for (k = -24; k < 24; k++) {
                const uint32_t *r = (const uint32_t *)(const void *)XBOX_HOSTPTR(va + 4 * k);
                float f; memcpy(&f, r, 4);
                fprintf(stderr, "%s%d:%g", k == -24 ? " " : " ", k, (r[0] < 0x100u) ? (double)r[0] : (double)f);
            }
            fprintf(stderr, "\n");
            if (found == 1 && q[3] < 0x100u) {
                pthread_t th;
                struct sigaction sa;
                s_watch_addr = (uintptr_t)(q + 3);
                s_watch_page = s_watch_addr & ~(uintptr_t)4095;
                memset(&sa, 0, sizeof sa);
                sa.sa_sigaction = watch_handler;
                sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
                sigaction(SIGSEGV, &sa, &s_watch_prev);
                pthread_create(&th, NULL, watch_thread, NULL);
                fprintf(stderr, "[WATCH] watching va %08X\n", va + 12);
            }
        }
    }
    if (!found) fprintf(stderr, "[WATCH] c54 %08X %08X %08X not in guest memory\n", want[0], want[1], want[2]);
}
/* RECOMP_WATCH_VEC=<constant index> (desktop, Dec 1): find that constant's x,y,z in guest memory at the
 * probed draw and watch the first copy's x for writes (who computes it) */
static void watch_find_vec(const float *all)
{
    static int done, ci = -2;
    uint32_t want[3], va;
    int found = 0;
    if (ci == -2) { const char *e = getenv("RECOMP_WATCH_VEC"); ci = e ? atoi(e) : -1; }
    if (done || ci < 0 || ci > 191) return;
    memcpy(want, all + ci * 4, 12);
    if (!want[0] && !want[1] && !want[2]) return;
    done = 1;
    for (va = 0x00010000u; va < 0x04000000u - 16; va += 4) {
        const uint32_t *q = (const uint32_t *)(const void *)XBOX_HOSTPTR(va);
        if (q[0] == want[0] && q[1] == want[1] && q[2] == want[2]) {
            found++;
            fprintf(stderr, "[WATCH] c%d found at va %08X\n", ci, va);
            if (found == 1) {
                pthread_t th;
                struct sigaction sa;
                s_watch_addr = (uintptr_t)q;
                s_watch_page = s_watch_addr & ~(uintptr_t)4095;
                memset(&sa, 0, sizeof sa);
                sa.sa_sigaction = watch_handler;
                sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
                sigaction(SIGSEGV, &sa, &s_watch_prev);
                pthread_create(&th, NULL, watch_thread, NULL);
                fprintf(stderr, "[WATCH] watching va %08X\n", va);
            }
        }
    }
    if (!found) fprintf(stderr, "[WATCH] c%d %08X %08X %08X not in guest memory\n", ci, want[0], want[1], want[2]);
}
#else
static void watch_find_fill(const float *c54) { (void)c54; }
static void watch_find_vec(const float *all) { (void)all; }
#endif
static void gpu_probe_finish(const GpuRT *rt, GpuPair *pr)
{
    static const char *const nm[6] = { "v_d0", "picture", "texture0", "texture1", "r1", "fog" };
    char line[640];
    int o = 0, k;
    o += snprintf(line + o, sizeof line - (size_t)o, "[PROBE] f%u hash %08X t0 %08X %d px:", s_gpu_frame, s_probe_hash,
                  s_gpu.texs[0].offset, (int)s_probe_n[0]);
    for (k = 0; k < 6; k++) {
        const double d = s_probe_n[k] ? 255.0 * s_probe_n[k] : 1.0;
        o += snprintf(line + o, sizeof line - (size_t)o, " %s %.3f %.3f %.3f%s", nm[k], s_probe_sum[k][0] / d,
                      s_probe_sum[k][1] / d, s_probe_sum[k][2] / d, k < 5 ? " |" : "");
    }
    if (pr->l.u_vdbg >= 0 && s_probe_n[6]) {
        const double d = 255.0 * s_probe_n[6];
        o += snprintf(line + o, sizeof line - (size_t)o, " | VS %s%d mean %.3f %.3f %.3f length %.3f",
                      s_probe_vreg == 12 ? "input " : "R", s_probe_vreg == 12 ? 1 : s_probe_vreg,
                      2.0 * s_probe_sum[6][0] / d - 1.0, 2.0 * s_probe_sum[6][1] / d - 1.0, 2.0 * s_probe_sum[6][2] / d - 1.0,
                      s_probe_n[7] ? 4.0 * s_probe_sum[7][0] / (255.0 * s_probe_n[7]) : -1.0);
        { float z[4] = { 0, 0, 0, 0 }; glUniform4fv(pr->l.u_vdbg, 1, z); }
    }
    fprintf(stderr, "%s\n", line);
    if (s_probe_vp && s_probe_vp->ncon < 0) {   /* the skinned programs' lighting constants (0-191 numbering) */
        static const int ci[26] = { 19, 20, 46, 47, 52, 53, 54, 55, 76, 77, 187, 190, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 48, 86, 87, 88 };
        const float *all = nv2a_vsh_constants();
        watch_find_fill(all + 54 * 4);
        watch_find_vec(all);
        char cl[1600];
        int co = 0, q;
        co += snprintf(cl + co, sizeof cl - (size_t)co, "[PROBE]   constants:");
        for (q = 0; q < 26; q++)
            co += snprintf(cl + co, sizeof cl - (size_t)co, " c%d=%.4g,%.4g,%.4g,%.4g", ci[q], all[ci[q] * 4],
                           all[ci[q] * 4 + 1], all[ci[q] * 4 + 2], all[ci[q] * 4 + 3]);
        fprintf(stderr, "%s\n", cl);
        {
            const Nv2aCombiner *rc = &s_gpu.rc;
            int q2;
            fprintf(stderr, "[PROBE]   combiner: control %08X stages %08X final %08X %08X fc %08X %08X\n",
                    rc->control, rc->stage_program, rc->final0, rc->final1, rc->final_c0, rc->final_c1);
            for (q2 = 0; q2 < 8 && q2 < (int)(rc->control & 0xF); q2++)
                fprintf(stderr, "[PROBE]   stage %d: color icw %08X ocw %08X | alpha icw %08X ocw %08X | f0 %08X f1 %08X\n",
                        q2, rc->color_icw[q2], rc->color_ocw[q2], rc->alpha_icw[q2], rc->alpha_ocw[q2], rc->factor0[q2], rc->factor1[q2]);
        }
    }
    {   /* RECOMP_PROBE_DUMP=<prefix>: the probed draw's picture (pass 1) as a BMP, to see what was probed */
        static const char *pd = (const char *)-1;
        if (pd == (const char *)-1) pd = getenv("RECOMP_PROBE_DUMP");
        if (pd && s_probe_px) {
            static int seq;
            char path[512];
            FILE *f;
            snprintf(path, sizeof path, "%s%03d_%08X.ppm", pd, seq++, s_probe_hash);
            f = fopen(path, "wb");
            if (f) {
                int y, x;
                fprintf(f, "P6\n%d %d\n255\n", s_probe_w, s_probe_h);
                for (y = 0; y < s_probe_h; y++)
                    for (x = 0; x < s_probe_w; x++) {
                        const uint8_t m = s_probe_mask[y * s_probe_w + x] ? 255 : 0;
                        const uint8_t c[3] = { m, (uint8_t)(m / 2), m };
                        fwrite(c, 1, 3, f);
                    }
                fclose(f);
            }
        }
    }
    if (s_probe_n[0] && s_probe_n[0] < (uint32_t)(s_probe_w * s_probe_h / 4) && s_probe_fframe != s_gpu_frame) {
        if (!s_probe_fmask) s_probe_fmask = (uint8_t *)malloc((size_t)s_probe_w * s_probe_h);
        if (s_probe_fmask) {
            memcpy(s_probe_fmask, s_probe_mask, (size_t)s_probe_w * s_probe_h);
            s_probe_fframe = s_gpu_frame; s_probe_fhash = s_probe_hash; s_probe_ft0 = s_gpu.texs[0].offset;
            for (k = 0; k < 3; k++) s_probe_fpic[k] = s_probe_n[1] ? s_probe_sum[1][k] / (255.0 * s_probe_n[1]) : 0.0;
            s_probe_final = 1; s_probe_final_fbo = rt->fbo;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
    glClearColor(0, 0, 0, 1);
    if (pr->l.u_dbg >= 0) { glUniform1f(pr->l.u_dbg, 0.0f); pr->l.dbg_last = 0.0f; }
    gpu_state_forget();
}
/* build 122: at the frame's end (the flip), the same pixels of the render target the probed draw went
 * to -- with all that came after it (shadow volumes, effects, whatever covers it) -- averaged */
static void gpu_probe_final_read(GpuRT *rt)
{
    const int n = s_probe_w * s_probe_h;
    double sm[3] = { 0, 0, 0 };
    uint32_t c = 0;
    int i;
    s_probe_final = 0;
    if (!s_probe_px || !s_probe_fmask || rt->fbo != s_probe_final_fbo || rt->tw != s_probe_w || rt->th != s_probe_h) {
        fprintf(stderr, "[PROBE] final: the flipped target is another one (fbo %u, probed %u)\n", rt->fbo, s_probe_final_fbo);
        return;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
    s_cur_fbo = rt->fbo;
    glReadPixels(0, 0, s_probe_w, s_probe_h, GL_RGBA, GL_UNSIGNED_BYTE, s_probe_px);
    {   double a = 0; for (i = 0; i < n; i++) a += s_probe_px[4 * i + 1];
        fprintf(stderr, "[PROBE] final: whole target %dx%d mean green %.3f (rt %dx%d, cw %d ch %d)\n", s_probe_w, s_probe_h,
                a / (255.0 * n), rt->tw, rt->th, rt->cw, rt->ch); }
    for (i = 0; i < n; i++) {
        if (!s_probe_fmask[i]) continue;
        sm[0] += s_probe_px[4 * i]; sm[1] += s_probe_px[4 * i + 1]; sm[2] += s_probe_px[4 * i + 2]; c++;
    }
    if (c) fprintf(stderr, "[PROBE] final f%u: hash %08X t0 %08X drew %.3f %.3f %.3f; at the flip the frame there %.3f %.3f %.3f (%u px)\n",
                   s_gpu_frame, s_probe_fhash, s_probe_ft0, s_probe_fpic[0], s_probe_fpic[1], s_probe_fpic[2],
                   sm[0] / (255.0 * c), sm[1] / (255.0 * c), sm[2] / (255.0 * c), c);
}
/* build 122, RECOMP_PROBE_POINT=fx,fy (fractions of the target, y from the top; needs RECOMP_PROBE set,
 * e.g. RECOMP_PROBE=0): one frame every RECOMP_PROBE's period, every draw ending in the characters' final
 * combiner (130E0300) that covers that point of the screen -- where the player stands -- is probed */
static int s_probe_pt = -2;
static float s_probe_fx, s_probe_fy;
static uint32_t s_probe_pt_frame = 0xFFFFFFFFu;
static uint64_t s_probe_pt_next;
static int gpu_probe_pt_on(const GpuVsh *v)
{
    if (s_probe_pt == -2) {
        const char *e = getenv("RECOMP_PROBE_POINT");
        s_probe_pt = -1;
        if (e && s_dbg_period > 0 && strchr(e, ',')) {
            s_probe_fx = (float)atof(e); s_probe_fy = (float)atof(strchr(e, ',') + 1);
            s_probe_pt = 1;
            s_probe_pt_next = gpu_now_us() + 30000000u;
        }
    }
    if (s_probe_pt < 0 || s_gpu.rc.final0 != 0x130E0300u) return 0;
    if (s_probe_pt_frame != s_gpu_frame && gpu_now_us() >= s_probe_pt_next) {
        s_probe_pt_frame = s_gpu_frame;
        s_probe_pt_next = gpu_now_us() + (uint64_t)(s_probe_every > 0 ? s_probe_every : 15) * 1000000u;
        fprintf(stderr, "[PROBE] point %.2f,%.2f: frame %u\n", s_probe_fx, s_probe_fy, s_gpu_frame);
    }
    if (s_probe_pt_frame != s_gpu_frame) return 0;
    s_probe_hash = v->hash; s_probe_vp = v;
    return 1;
}
static int gpu_probe_covers(void)
{
    uint8_t box[9 * 9 * 4];
    const int x = (int)(s_probe_fx * s_probe_w) - 4, y = (int)(s_probe_fy * s_probe_h) - 4;
    int i;
    if (x < 0 || y < 0 || x + 9 > s_probe_w || y + 9 > s_probe_h) return 0;
    glReadPixels(x, y, 9, 9, GL_RGBA, GL_UNSIGNED_BYTE, box);
    for (i = 0; i < 81; i++) if (box[4 * i + 3]) return 1;
    return 0;
}
static void gpu_probe_restore(const GpuRT *rt, GpuPair *pr)
{
    glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
    glClearColor(0, 0, 0, 1);
    if (pr->l.u_dbg >= 0) { glUniform1f(pr->l.u_dbg, 0.0f); pr->l.dbg_last = 0.0f; }
    if (pr->l.u_vdbg >= 0) { float z[4] = { 0, 0, 0, 0 }; glUniform4fv(pr->l.u_vdbg, 1, z); }
    gpu_state_forget();
}
#define GPU_PROBE(stmt) do { \
        int pall_ = 0; \
        if (s_probe_every == -1) break; \
        if (gpu_probe_want(v)) pall_ = 1; \
        else if (s_probe_pt != -1 && gpu_probe_pt_on(v)) { \
            gpu_probe_begin(rt, pr, 0); stmt; \
            if (gpu_probe_covers()) pall_ = 1; else gpu_probe_restore(rt, pr); \
        } \
        if (pall_) { \
            int pk_; \
            for (pk_ = 0; pk_ < 8; pk_++) { gpu_probe_begin(rt, pr, pk_); stmt; gpu_probe_end(pk_); } \
            gpu_probe_finish(rt, pr); \
        } } while (0)

#if !defined(__vita__)
/* build 146, desktop: is reprojection a way to make in-between frames? RECOMP_REPRO_LOG=1: each frame, the
 * largest draw into a screen-sized target whose program is not skinned (c[] not indexed): 16 of its vertices
 * through the CPU vertex program (transform_vertex: screen x, y, z and clip w), logged at the flip as
 * "[REPRO] f<frame> key <program>/<vertex buffer>/<indices> x y z w x y z w ..." -- the camera's move between
 * frames is fitted offline from the same key's points (tools/repro_fit.py). RECOMP_REPRO_DUMP=<prefix>,<from>,
 * <count>: from frame <from>, <count> frames of the main target's colour and depth as they are when the main
 * scene ends (the first draw into a small target after it), raw: <prefix>c<frame>.bin / d<frame>.bin, each
 * with a 3-word header (width, height, bytes per pixel). */
static struct { uint32_t frame, key[3], have; float score, p[16][4]; } s_rp;
static int s_rp_on = -1;
static uint32_t s_rp_dfrom, s_rp_dn, s_rp_dumped = 0xFFFFFFFFu;
static char s_rp_pre[400];
static const GpuRT *s_rp_last;
static void gpu_repro_draw(const GpuVsh *v, const GpuRT *rt)
{
    uint32_t i, n = s_gpu.idx_count;
    if (s_rp_on < 0) {
        const char *e = getenv("RECOMP_REPRO_LOG"), *d = getenv("RECOMP_REPRO_DUMP");
        s_rp_on = (e && e[0] == '1') ? 1 : 0;
        if (d) {
            const char *c1 = strchr(d, ',');
            if (c1) {
                size_t l = (size_t)(c1 - d) < sizeof s_rp_pre - 1 ? (size_t)(c1 - d) : sizeof s_rp_pre - 1;
                memcpy(s_rp_pre, d, l); s_rp_pre[l] = 0;
                s_rp_dfrom = (uint32_t)atoi(c1 + 1);
                s_rp_dn = strchr(c1 + 1, ',') ? (uint32_t)atoi(strchr(c1 + 1, ',') + 1) : 1;
                s_rp_on |= 2;
            }
        }
    }
    if (s_rp_on && s_rp_on < 4) { fprintf(stderr, "[REPRO] on: mode %d, dumps of frames %u..%u to %s\n", s_rp_on, s_rp_dfrom, s_rp_dfrom + s_rp_dn, s_rp_pre); s_rp_on |= 4; }
    if (!s_rp_on) return;
    if ((s_rp_on & 2) && s_rp_last && rs_screen(s_rp_last->w) && !rs_screen(rt->w) && s_gpu_frame % 500u == 0u) {
        static uint32_t lastp; if (lastp != s_gpu_frame) { lastp = s_gpu_frame; fprintf(stderr, "[REPRO] change to a small target at f%u (dumps %u..%u)\n", s_gpu_frame, s_rp_dfrom, s_rp_dfrom + s_rp_dn); }
    }
    if ((s_rp_on & 2) && s_rp_last && rs_screen(s_rp_last->w) && !rs_screen(rt->w) && s_rp_dumped != s_gpu_frame
        && s_gpu_frame >= s_rp_dfrom && s_gpu_frame < s_rp_dfrom + s_rp_dn) {
        const GpuRT *m = s_rp_last;
        const int w = m->tw, h = m->th;
        void *buf = malloc((size_t)w * h * 4);
        char path[512];
        FILE *f;
        uint32_t hd[3];
        s_rp_dumped = s_gpu_frame;
        fprintf(stderr, "[REPRO] dump f%u: %dx%d (%s)\n", s_gpu_frame, w, h, buf ? "ok" : "no memory");
        if (buf) {
            glBindFramebuffer(GL_FRAMEBUFFER, m->fbo);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, buf);
            snprintf(path, sizeof path, "%sc%05u.bin", s_rp_pre, s_gpu_frame);
            if ((f = fopen(path, "wb"))) { hd[0] = (uint32_t)w; hd[1] = (uint32_t)h; hd[2] = 4; fwrite(hd, 4, 3, f); fwrite(buf, 4, (size_t)w * h, f); fclose(f); }
            glReadPixels(0, 0, w, h, GL_DEPTH_COMPONENT, GL_FLOAT, buf);
            snprintf(path, sizeof path, "%sd%05u.bin", s_rp_pre, s_gpu_frame);
            if ((f = fopen(path, "wb"))) { hd[0] = (uint32_t)w; hd[1] = (uint32_t)h; hd[2] = 4; fwrite(hd, 4, 3, f); fwrite(buf, 4, (size_t)w * h, f); fclose(f); }
            free(buf);
            glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
            s_cur_fbo = rt->fbo;
        }
    }
    if (s_rp_last && s_rp_last != rt) {   /* (each kind of target change once, to see the frame's order) */
        static uint32_t seen[32]; static int ns;
        const uint32_t k = ((uint32_t)s_rp_last->w << 16) | (uint32_t)rt->w;
        int q;
        for (q = 0; q < ns && seen[q] != k; q++) ;
        if (q == ns && ns < 32) { seen[ns++] = k; fprintf(stderr, "[REPRO] target change %dx%d -> %dx%d (frame %u)\n", s_rp_last->w, s_rp_last->h, rt->w, rt->h, s_gpu_frame); }
    }
    s_rp_last = rt;
    if (!(s_rp_on & 1) || !rs_screen(rt->w) || !v || v->ncon < 0 || n < 300 || s_gpu.inline_active) return;
    {   /* the frame's draw whose points spread most in depth (the sky, at one depth, tells nothing of a move) */
        Nv2aVshOutput o;
        float p[16][4], mw = 0.0f, sw = 0.0f, score;
        for (i = 0; i < 16; i++) {
            if (!transform_vertex(s_gpu.idx[(uint64_t)i * (n - 1) / 15u], &o)) return;
            memcpy(p[i], o.pos, sizeof p[i]);
            mw += o.pos[3];
        }
        mw /= 16.0f;
        if (!(mw > 0.0f)) return;
        for (i = 0; i < 16; i++) sw += (p[i][3] - mw) * (p[i][3] - mw);
        score = sqrtf(sw / 16.0f) / mw;
        if (s_rp.frame == s_gpu_frame && s_rp.have && s_rp.score >= score) return;
        s_rp.frame = s_gpu_frame; s_rp.have = 1; s_rp.score = score;
        s_rp.key[0] = v->hash; s_rp.key[1] = s_gpu.attr[0].offset; s_rp.key[2] = n;
        memcpy(s_rp.p, p, sizeof p);
    }
}
static void gpu_repro_flip(void)
{
    uint32_t i;
    if (s_rp_on <= 0 || !(s_rp_on & 1) || !s_rp.have || s_rp.frame + 1u < s_gpu_frame) return;
    fprintf(stderr, "[REPRO] f%u key %08X/%08X/%u", s_rp.frame, s_rp.key[0], s_rp.key[1], s_rp.key[2]);
    for (i = 0; i < 16; i++) fprintf(stderr, " %.6g %.6g %.8g %.6g", s_rp.p[i][0], s_rp.p[i][1], s_rp.p[i][2], s_rp.p[i][3]);
    fputc('\n', stderr);
    s_rp.have = 0;
}
#endif
#if defined(__vita__)
// fifastreet: the cached copies that have matched for long are checked against the title's memory by a thread of
// the fourth core, a frame's worth at a time: those reads are nearly all cache misses. The reader takes the answers
// at the next frame, and a copy that no longer matches is checked by the draw itself from then on. FIFS_CHK=0: off
#define CHK_WORDS 0x6000                // (and CHK_TEX: from here on the entry is a texture's)
typedef struct {
	uint32_t n;                    // words in use
	uint32_t w[CHK_WORDS];         // jobs: entry | size << 16, key, check, check2 or attributes, address, count...
} ChkList;
static ChkList s_chk[2];
static int s_chk_fill, s_chk_on = -1;
static volatile int s_chk_state;       // 0 nothing given, 1 with the thread, 2 answered
static SceUID s_chk_sema;
static uint32_t s_chk_given, s_chk_lost, s_chk_changed, s_chk_tex_changed; enum { CHK_TEX = 0xF000 }; static void chk_tex_again(const uint32_t *j, uint32_t stable);

static int chk_thread(SceSize args, void *argp) {
	for (;;) {
		sceKernelWaitSema(s_chk_sema, 1, NULL);
		__sync_synchronize();
		ChkList *l = &s_chk[s_chk_fill ^ 1];
		for (uint32_t at = 0; at < l->n; at += l->w[at] >> 16) {
			uint32_t *j = &l->w[at];
			if (j[3] == 4) j[3] = gpu_tex_hash_of((const Texture *)&j[5], j[4]) == j[2] ? 2 : 3; else if (j[3] == 0) {       // (a texture: samples left out, and the Texture) vertices: na, nv, then address, stride and bytes of each attribute
				const uint32_t na = j[4], nv = j[5], samp[5] = { 0, nv - 1, nv / 2, nv / 4, (nv * 3) / 4 };
				uint32_t check = 0;
				for (uint32_t k = 0; k < na; k++)
					for (uint32_t kk = 0; kk < 5; kk++)
						check = vc_fnv(check ^ 0x9E3779B9u, (const uint8_t *)j[6 + k * 3] + (size_t)samp[kk] * j[7 + k * 3], j[8 + k * 3]);
				j[3] = check == j[2] ? 2 : 3;
			} else {               // indices: address, count, second half of the hash
				uint32_t h1, h2;
				ic_hash((const uint16_t *)j[4], j[5], &h1, &h2);
				j[3] = h1 == j[2] && h2 == j[6] ? 2 : 3;
			}
		}
		__sync_synchronize();
		s_chk_state = 2;
	}
	return 0;
}

static void chk_init(void) {
	const char *e = getenv("FIFS_CHK");
	s_chk_on = 0;
	if (e && e[0] == '0')
		return;
	s_chk_sema = sceKernelCreateSema("chk", 0, 0, 1, NULL);
	SceUID thread = sceKernelCreateThread("chk", chk_thread, 160, 0x4000, 0, SCE_KERNEL_CPU_MASK_SYSTEM, NULL);
	if (s_chk_sema >= 0 && thread >= 0 && sceKernelStartThread(thread, 0, NULL) >= 0)
		s_chk_on = 1;
	fprintf(stderr, "[CHK] checks of the cached copies on the fourth core: %s\n", s_chk_on ? "on" : "off");
}

// A job of this many words, or NULL: the draw checks for itself
static inline uint32_t *chk_job(const VcEntry *e, uint32_t words) {
	ChkList *l = &s_chk[s_chk_fill];
	uint32_t *j = &l->w[l->n];
	if (s_chk_on <= 0 || l->n + words > CHK_WORDS)
		return NULL;
	l->n += words;
	j[0] = (uint32_t)(e - s_vc) | words << 16;
	j[1] = e->key[0];
	j[2] = e->check;
	return j;
}

static void chk_frame(void) {
	ChkList *l;
	if (s_chk_on < 0)
		chk_init();
	if (!s_chk_on)
		return;
	if (s_chk_state == 1) {        // still at it: this frame's go unasked
		for (l = &s_chk[s_chk_fill]; l->n; l->n = 0) for (uint32_t at = 0; at < l->n; at += l->w[at] >> 16) if ((l->w[at] & 0xFFFFu) >= CHK_TEX) chk_tex_again(&l->w[at], 16);
		s_chk_lost++;
		return;
	}
	__sync_synchronize();
	l = &s_chk[s_chk_fill ^ 1];
	if (s_chk_state == 2)
		for (uint32_t at = 0; at < l->n; at += l->w[at] >> 16) {
			const uint32_t *j = &l->w[at];
			if ((j[0] & 0xFFFFu) >= CHK_TEX) { if (j[3] == 3) chk_tex_again(j, 0); continue; } VcEntry *e = &s_vc[j[0] & 0xFFFFu];
			if (j[3] == 3 && e->used && e->key[0] == j[1] && e->check == j[2]) {
				e->stable = 0;
				s_chk_changed++;
			}
		}
	l->n = 0;
	s_chk_state = 0;
	if (!s_chk[s_chk_fill].n)
		return;
	s_chk_fill ^= 1;
	s_chk_state = 1;
	s_chk_given++;
	__sync_synchronize();
	sceKernelSignalSema(s_chk_sema, 1);
	if (!(s_chk_given & 4095u))
		fprintf(stderr, "[CHK] %u frames checked, %u left out, %u copies and %u textures found changed\n", s_chk_given, s_chk_lost, s_chk_changed, s_chk_tex_changed);
}
#endif

static int gpu_draw_program_x(void);
static int gpu_draw_program(void);
#if defined(__vita__)
// fifastreet: the blur of the replays and gamebreakers. The title adds the glow to the back buffer, mixes the small picture of the frame
// before into it, copies the result to that small picture and goes on with the score: the back buffer is left and taken up again for that
// one copy, 3 ms of the chip. Nobody reads it before the next frame, so it is put together at the end of this one instead, out of
// a small copy of the scene taken while the back buffer was out anyway (before the glow), with the title's own glow drawn over it too:
//     new = old x K + (scene x G + glow) x (1 - K)
// FIFS_BLUR=0: as the title does; 2: both ways, and both pictures written to blur*.bmp after 60 frames
static struct { GpuRT pre, test; uint32_t va, k, seen, ready, due; int run, on; } s_bl = { .on = -1, .seen = 0xFFFFFF00u, .ready = 0xFFFFFF00u, .due = 0xFFFFFF00u };

static void gpu_blur_target(GpuRT *rt)
{
    if (rt->fbo) return;
    memset(rt, 0, sizeof *rt);
    rt->w = 1280; rt->h = 480; rt->lw = 640;            // (the positions of what is drawn into it are the back buffer's)
    rt->tw = rt->cw = 320; rt->th = rt->ch = 240;
    glGenTextures(1, &rt->tex);
    gpu_tb_bind(GL_TEXTURE_2D, rt->tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 320, 240, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &rt->fbo);
    glq_fg_fbo_class(rt->fbo, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
    s_cur_fbo = rt->fbo;
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt->tex, 0);
}

/* The whole of `tex` over the whole of a target of w x h: as it is (part < 0), or that part of it and the rest of what is there */
static int gpu_blur_quad(GLuint fbo, GLuint tex, float part, int w, int h)
{
    static const float q[16] = { -1, -1, 0, 0,   1, -1, 1, 0,   -1, 1, 0, 1,   1, 1, 1, 1 };
    static GLuint prog;
    static GLint loc, loc_a, loc_s;
    static int bad;
    int a;
    if (bad) return 0;
    if (!prog) {
        prog = gpu_link(gpu_compile(GL_VERTEX_SHADER, k_present_vs), gpu_compile(GL_FRAGMENT_SHADER,
            "uniform sampler2D u_tex;\nuniform float u_a;\nuniform vec2 u_s;\nvoid main() { vec4 c = texture2D(u_tex, gl_FragCoord.xy * u_s); gl_FragColor = vec4(c.rgb, u_a); }\n"));
        if (!prog) { bad = 1; fprintf(stderr, "[GPU] the blur's copy does not compile\n"); return 0; }
        loc = glGetUniformLocation(prog, "u_tex"); loc_a = glGetUniformLocation(prog, "u_a"); loc_s = glGetUniformLocation(prog, "u_s");
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    s_cur_fbo = fbo;
    gpu_viewport(0, 0, w, h);
    gpu_scissor(0, 0, 0, 0, 0);
    if (part >= 0.0f) { glEnable(GL_BLEND); glBlendEquation(GL_FUNC_ADD); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); } else glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    gpu_use_program(prog);
    gpu_tb_active(0);
    gpu_tb_bind(GL_TEXTURE_2D, tex);
    glUniform1i(loc, 0);
    glUniform1f(loc_a, part >= 0.0f ? part : 1.0f);
    glUniform2f(loc_s, 1.0f / (float)w, 1.0f / (float)h);
    for (a = 1; a < 16; a++) glDisableVertexAttribArray(a);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, q);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    gpu_state_forget();
    return 1;
}

// The drops of water: the title copies the scene to a 256x256 picture once everything else is drawn, and up to 28 drops show it bent.
// That copy, too, leaves the back buffer and takes it up again. From the second frame on it is made a little later, before the glow's,
// when the back buffer is out anyway, and the drops show the picture of the frame before. FIFS_LATECOPY=0: as the title does
static struct { uint32_t va, seen, due, n; int on; } s_lc = { .on = -1, .seen = 0xFFFFFF00u, .due = 0xFFFFFF00u };

static void gpu_late_now(void)
{
    GpuRT *to = gpu_rt_find(s_lc.va);
    const GpuRT *scene = NULL;
    int i;
    s_lc.due = s_gpu_frame - 1000u;
    for (i = 0; i < s_nrts; i++)
        if (s_rts[i].tex && s_rts[i].w >= 1024 && s_rts[i].last_frame == s_gpu_frame) scene = &s_rts[i];
    if (!to || !to->tex || !scene) return;
    gpu_blur_quad(to->fbo, scene->tex, -1.0f, to->tw, to->th);
    to->last_frame = s_gpu_frame;
    if (!s_lc.n++) fprintf(stderr, "[GPU] f%u the copy for the drops made with the glow's, %dx%d\n", s_gpu_frame, to->tw, to->th);
}

static int gpu_late_before(void)
{
    const GpuRT *from;
    GpuRT *to;
    if (s_lc.on < 0) { const char *e = getenv("FIFS_LATECOPY"); s_lc.on = !(e && e[0] == '0'); }
    if (!s_lc.on || s_gpu.blend_enable || s_gpu.idx_count != 4 || !s_gpu.pitch || s_gpu.pitch / surface_bpp() > 320) return 0;
    from = gpu_rt_find(s_gpu.texs[0].offset);
    if (!from || from->w < 1024) return 0;
    if (s_lc.due == s_gpu_frame) { gpu_late_now(); return 0; }          // (the glow's copy: now)
    to = gpu_rt_find(dma_resolve(s_gpu.color_offset));
    if (!to || !to->tex || to->w != 256 || s_gpu.clip_w != 256 || s_gpu.clip_h != 256) return 0;
    if (s_gpu_frame - s_lc.seen != 1u || s_lc.va != to->va) { s_lc.va = to->va; s_lc.seen = s_gpu_frame; return 0; }
    s_lc.seen = s_lc.due = s_gpu_frame;
    return 1;
}

/* Before each draw. 1: it is not to be drawn */
static int gpu_blur_before(void)
{
    if (!s_rt_force && s_gpu.texs[0].valid && gpu_late_before()) return 1;
    if (s_bl.on < 0) { const char *e = getenv("FIFS_BLUR"); s_bl.on = e ? atoi(e) : 1; }
    if (!s_bl.on || s_rt_force || !s_gpu.texs[0].valid) return 0;
    if (s_gpu.blend_enable) {
        if (s_gpu.blend_sfactor == 1 && s_gpu.blend_dfactor == 0x8001) {        // the glow
            GpuRT *scene;
            const GpuRT *from;
            if (s_gpu_frame - s_bl.seen != 1u || s_bl.ready == s_gpu_frame || s_gpu.idx_count != 4) return 0;
            from = gpu_rt_find(s_gpu.texs[0].offset);
            scene = gpu_rt_find(dma_resolve(s_gpu.color_offset));
            if (!from || from->w > 320 || from->last_frame != s_gpu_frame || !scene || scene->w < 1024 || !scene->tex || s_cur_fbo == scene->fbo) return 0;
            if (!s_bl.pre.fbo) { gpu_blur_target(&s_bl.pre); if (s_bl.on == 2) gpu_blur_target(&s_bl.test); }
            if (!gpu_blur_quad(s_bl.pre.fbo, scene->tex, -1.0f, 320, 240)) { s_bl.on = 0; return 0; }
            {   // (no depth nor stencil there, and what the title tests them for always passes: gpu_glow_ds)
                const uint32_t dt = s_gpu.depth_test, se = s_gpu.stencil_enable, draws = s_gpu_draws;
                static int told;
                s_rt_force = &s_bl.pre;
                s_gpu.depth_test = 0; s_gpu.stencil_enable = 0;
                if (gpu_draw_program() && s_gpu_draws != draws) s_bl.ready = s_gpu_frame;
                s_gpu.depth_test = dt; s_gpu.stencil_enable = se;
                s_rt_force = NULL;
                if (!told++) fprintf(stderr, "[GPU] f%u the glow over the small copy of the scene: %u draws, depth %u/%X stencil %u/%X ref %X\n", s_gpu_frame, s_gpu_draws - draws, dt, s_gpu.depth_func, se, s_gpu.stencil_func, s_gpu.stencil_ref);
            }
        } else if (s_gpu.blend_sfactor == 0x8001 && s_gpu.blend_dfactor == 0x8002) {   // the frame before, mixed in
            const GpuRT *from = gpu_rt_find(s_gpu.texs[0].offset);
            const uint32_t c = s_gpu.blend_color & 0xFFFFFF;
            if (!from || from->tw != 320 || from->th != 240 || s_gpu_frame - from->last_frame != 1u || (c & 0xFF) * 0x10101u != c) return 0;
            s_bl.run = s_gpu_frame - s_bl.seen == 1u ? s_bl.run + 1 : 0;
            s_bl.seen = s_gpu_frame; s_bl.va = from->va; s_bl.k = c & 0xFF;
        }
    } else if (s_bl.seen == s_gpu_frame && s_bl.ready == s_gpu_frame && s_bl.due != s_gpu_frame && dma_resolve(s_gpu.color_offset) == s_bl.va) {     // its copy
        const GpuRT *from = gpu_rt_find(s_gpu.texs[0].offset);
        GpuRT *to = gpu_rt_find(s_bl.va);
        if (!from || from->w < 1024 || !to || !to->tex || s_gpu.idx_count != 4) return 0;
        s_bl.due = s_gpu_frame;
        if (s_bl.on == 2) return 0;
        to->last_frame = s_gpu_frame;
        return 1;
    }
    return 0;
}

/* At the flip */
static void gpu_blur_end(void)
{
    static uint32_t n;
    GpuRT *to;
    if (s_lc.due == s_gpu_frame) gpu_late_now();
    if (s_bl.due != s_gpu_frame) return;
    s_bl.due = s_gpu_frame - 1000u;
    to = s_bl.on == 2 ? &s_bl.test : gpu_rt_find(s_bl.va);
    if (!to || !to->tex) return;
    gpu_blur_quad(to->fbo, s_bl.pre.tex, 1.0f - (float)s_bl.k / 255.0f, 320, 240);
    if (!n++) fprintf(stderr, "[GPU] f%u the blur's copy at the end of the frame, %u of 255 of the one before\n", s_gpu_frame, s_bl.k);
    if (s_bl.on == 2 && s_bl.run == 60 && (to = gpu_rt_find(s_bl.va)) != NULL) {
        glFinish();
        gpu_dump_rt(&s_bl.test, "ux0:data/fifastreet/blur_skip");        // (the first one read may still be being drawn)
        gpu_dump_rt(to, "ux0:data/fifastreet/blur_title");
        gpu_dump_rt(&s_bl.test, "ux0:data/fifastreet/blur_ours");
        gpu_dump_rt(&s_bl.pre, "ux0:data/fifastreet/blur_pre");
    }
}
#endif
static int gpu_draw_program(void)
{
#if defined(__vita__)
    if (gpu_blur_before()) return 1;
#endif
    if (gpu_kb_two()) {
        const uint32_t draws = s_gpu_draws;
        int r;
        s_kb_pass = 1; r = gpu_draw_program_x();
        // (its shader still compiling: neither)
        if (r && s_gpu_draws != draws && !s_kb_swap) { s_kb_pass = 2; r = gpu_draw_program_x(); }
        s_kb_pass = 0;
        return r;
    }
    return gpu_draw_program_x();
}
static int gpu_draw_program_x(void)
{
    GpuRT *rt;
    GpuProg *f;
    GpuVsh *v;
    GpuPair *pr;
    float ts[4][4];
    uint32_t n = s_gpu.idx_count, i, attr_fmt = 0, attr_sz = 0, maxi = 0, gn = 0;
    GLenum mode;
    GPU_T_DECL(t0);

    if (n < 3)
        return 1;
    GPU_T_NOW(t0);
    for (i = 0; i < 16; i++) {
        const VertexAttr *a = &s_gpu.attr[i];
        uint32_t sz = a->size ? (a->size > 4 ? 4 : a->size) : 4;
        if (a->size && a->type == 0)
            attr_fmt |= 1u << i;
        if (a->type == 6) sz = 3;                  /* CMP arrives as float3 */
        attr_sz |= (sz - 1u) << (2 * i);
    }
    v = gpu_vsh_current(attr_fmt, attr_sz);
    if (!v)
        return 0;
#if !defined(__vita__)
    {   /* desktop RECOMP_STATE_SURVEY=1: how often each kind of state differs from the draw before
         * (what a per-group dirty flag would let a draw skip) */
        static int on = -1;
        static uint32_t last[8], nchg[8], ndraws;
        if (on < 0) on = getenv("RECOMP_STATE_SURVEY") != NULL;
        if (on) {
            uint32_t h[8], k;
            const uint32_t *w;
            static const char *nm[8] = { "combiners", "blend/depth/stencil/cull", "alpha test", "fog",
                                         "texture stages", "vertex program", "constants", "attr layout" };
#define SV_H(dst, ptr, bytes) do { uint32_t _h = 2166136261u, _i; w = (const uint32_t *)(const void *)(ptr); \
            for (_i = 0; _i < (bytes) / 4u; _i++) _h = (_h ^ w[_i]) * 16777619u; dst = _h; } while (0)
            SV_H(h[0], &s_gpu.rc, sizeof s_gpu.rc);
            {   uint32_t ff[16] = { s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor, s_gpu.blend_equation,
                    s_gpu.blend_color, s_gpu.color_mask, s_gpu.depth_test, s_gpu.depth_func, s_gpu.depth_mask,
                    s_gpu.stencil_enable, s_gpu.stencil_func ^ s_gpu.stencil_ref, s_gpu.stencil_zpass ^ s_gpu.stencil_fail,
                    s_gpu.cull_enable, s_gpu.cull_face, s_gpu.front_face, s_gpu.stencil_wmask };
                SV_H(h[1], ff, sizeof ff); }
            {   uint32_t at[3] = { s_gpu.alpha_test, s_gpu.alpha_func, s_gpu.alpha_ref }; SV_H(h[2], at, sizeof at); }
            {   uint32_t fg[5] = { s_gpu.fog_enable, s_gpu.fog_mode, s_gpu.fog_color, 0, 0 };
                memcpy(&fg[3], s_gpu.fog_param, 8); SV_H(h[3], fg, sizeof fg); }
            SV_H(h[4], s_gpu.texs, sizeof s_gpu.texs);
            h[5] = (uint32_t)(uintptr_t)v;
            h[6] = nv2a_vsh_const_gen();
            h[7] = attr_fmt * 31u + attr_sz;
#undef SV_H
            for (k = 0; k < 8; k++) { if (h[k] != last[k]) nchg[k]++; last[k] = h[k]; }
            if (++ndraws % 50000u == 0) {
                fprintf(stderr, "[SURVEY] %u draws, changed from the draw before:", ndraws);
                for (k = 0; k < 8; k++) fprintf(stderr, " %s %.0f%%%s", nm[k], 100.0 * nchg[k] / ndraws, k < 7 ? "," : "\n");
            }
        }
    }
#endif
    s_gv_screen = 0;
    GPU_T_ADD(t0, s_t_vsh);
    GPU_PH(GPU_PH_ARANGE);
    if (s_gpu.alpha_test) {        /* for gpu_atest_never_fails: vertex range, when it is read */
        s_at_idx = s_idxp; s_at_nidx = n; s_at_range_due = 1;
    }
    s_at_vsh = v;
    s_cur_tw = v->tw_written;
    if (s_cur_tw & 0xFu) {     /* build 127: oTn.w = c.w or 1 + c.w, 1 with this draw's constants */
        int t;
        for (t = 0; t < 4; t++)
            if (((s_cur_tw >> t) & 1u) && v->tw_f[t]) {
                const float cw = nv2a_vsh_constant(v->tw_c[t])[v->tw_comp[t] & 3];
                if (v->tw_f[t] == 3) {      // (0 too: the fragment program divides by 1 then) FIFS_TMUL=0: divided as before
                    static int on = -1;
                    if (on < 0) { const char *e = getenv("FIFS_TMUL"); on = !(e && e[0] == '0'); }
                    if (on && (cw == 1.0f || cw == 0.0f)) s_cur_tw &= (uint8_t)~(1u << t), s_tw_form3++;
                } else if (v->tw_f[t] == 1 ? cw == 1.0f : cw == 0.0f) s_cur_tw &= (uint8_t)~(1u << t);
            }
    }
    for (int t = 0; t < 4; t++) if (s_gpu.texs[t].valid) { if ((s_cur_tw >> t) & 1u) s_tw_div++; else s_tw_direct++; }
    s_cur_d1z = v->d1_zero;
    s_cur_d0u = v->d0_unit;
    rt = gpu_prepare(&f, ts);
    s_at_range_due = 0;
    s_at_vsh = NULL;
    s_cur_tw = 0xFF;
    s_cur_d1z = 0;
    s_cur_d0u = 0;
    GPU_T_ADD(t0, s_t_prep);
    if (!rt)
        return 1;
#if !defined(__vita__)
    if (gpu_key_t0(rt))
        return 1;
    gpu_repro_draw(v, rt);
#endif
    if ((v->vs_job || f->fs_job) && !gpu_shc_ready(v, f))
        return 1;                  /* build 130: a shader still compiling: this draw is left out */
    GPU_PH(GPU_PH_PAIR);
    pr = gpu_pair_for(v, f);
    GPU_T_ADD(t0, s_t_pair);
    if (!pr)
        return 0;
    // fifastreet: one look for all the diagnostics below, not one for each and draw
    static int diag = -1;
#if defined(__vita__)
    if (diag < 0) {
        static const char *const names[] = { "RECOMP_GPU_PASSLOG", "RECOMP_GPU_PASSLOG_EVERY", "RECOMP_GPU_EXPT", "RECOMP_GPU_FX_HIDE",
                                             "RECOMP_GPU_SKIP_VSH", "RECOMP_LIGHTSTAT", "RECOMP_LIGHTSTAT_HASH" };
        diag = 0;
        for (i = 0; i < sizeof names / sizeof *names; i++)
            if (getenv(names[i])) diag = 1;
    }
#else
    diag = 1;
#endif
    if (diag) {
    {   /* RECOMP_GPU_PASSLOG=<frame>: every draw of that frame, to see how
         * a frame is built (render targets, which textures each pass reads) */
        static int want = -2;
        static uint32_t last_frame, frame_draws, armed;
        static double at_secs = -1, t_start;
        static int range_to = -1;      /* RECOMP_GPU_PASSLOG=<a>-<b>: every frame a..b */
        if (want == -2) {
            const char *e = getenv("RECOMP_GPU_PASSLOG");
            want = e ? atoi(e) : -1;
            if (e && strchr(e, '-')) range_to = atoi(strchr(e, '-') + 1);
            /* RECOMP_GPU_PASSLOG=s<secs>: the first frame <secs> after this point */
            if (e && e[0] == 's') { at_secs = atof(e + 1); want = -1; t_start = (gpu_now_us() * 1e-6); }
        }
        if (at_secs >= 0 && (gpu_now_us() * 1e-6) - t_start >= at_secs) {
            want = (int)s_gpu_frame + 1;
            at_secs = -1;
        }
        {   /* RECOMP_GPU_PASSLOG_EVERY=<secs>: a logged frame every so often */
            static double every = -1, last_t;
            if (every < 0) { const char *e = getenv("RECOMP_GPU_PASSLOG_EVERY"); every = e ? atof(e) : 0; last_t = gpu_now_us() * 1e-6; }
            if (every > 0 && gpu_now_us() * 1e-6 - last_t >= every) { last_t = gpu_now_us() * 1e-6; s_plog_request = 1; }
        }
        {   /* fifastreet: FIFS_WATCH=1 (vitaGL's gxm.c) asks for one */
            extern volatile int fifs_plog_now;
            if (fifs_plog_now) { fifs_plog_now = 0; s_plog_request = 1; }
        }
        if (s_plog_request) {
            want = (int)s_gpu_frame + 1;
            s_plog_request = 0;
        }
        /* RECOMP_GPU_PASSLOG=0: the first frame after one with 400+ draws */
        if (want == 0 && !armed) {
            if (s_gpu_frame != last_frame) {
                if (frame_draws >= 400) { want = (int)s_gpu_frame + 1; armed = 1; }
                frame_draws = 0;
                last_frame = s_gpu_frame;
            }
            frame_draws++;
        }
        s_plog = 0;
        if (range_to >= 0 && want >= 0 && (int)s_gpu_frame > want && (int)s_gpu_frame <= range_to)
            want = (int)s_gpu_frame;
        if (want >= 0 && (int)s_gpu_frame == want) {
            int st;
            s_plog = 1;
            {   /* build 136: RECOMP_GPU_PASSDUMP_VSH=<hash>[,<hash>] -- with RECOMP_GPU_PASSDUMP, only the draws of
                 * those vertex programs, and the surface once before the first of them in the frame (138: the Vita
                 * too -- each dump ends the GPU scene there and waits for it, so it changes the frame's timing) */
                static int pdv = -1; static uint32_t pdv_hash, pdv_hash2, pdv_frame = 0xFFFFFFFFu;
                if (pdv < 0) { const char *e = getenv("RECOMP_GPU_PASSDUMP_VSH"); pdv = e != NULL; pdv_hash = e ? (uint32_t)strtoul(e, NULL, 16) : 0;
                               pdv_hash2 = e && strchr(e, ',') ? (uint32_t)strtoul(strchr(e, ',') + 1, NULL, 16) : pdv_hash; }
                s_pdv_match = pdv ? (v->hash == pdv_hash || v->hash == pdv_hash2) : -1;
                {   /* (139) RECOMP_GPU_PASSDUMP_N=<indices>: only that program's draws of this many indices, each
                     * with the surface just before it */
                    static int pdn = -2;
                    if (pdn == -2) { const char *e = getenv("RECOMP_GPU_PASSDUMP_N"); pdn = e ? atoi(e) : -1; }
                    if (pdn >= 0 && s_pdv_match > 0) {
                        if ((int)n != pdn) s_pdv_match = 0;
                        else pdv_frame = 0xFFFFFFFFu;
                    }
                }
                if (pdv && s_pdv_match && pdv_frame != s_gpu_frame && getenv("RECOMP_GPU_PASSDUMP")) {
                    pdv_frame = s_gpu_frame;
                    gpu_dump_rt(rt, getenv("RECOMP_GPU_PASSDUMP"));
                    fprintf(stderr, "[PASS]   (dumped before the first %08X draw)\n", v->hash);
                }
            }
            if (s_sv_alias) {
                float b0 = -1, b1 = -1;
                gpu_sv_blue(v, 0, &b0); gpu_sv_blue(v, 1, &b1);
                fprintf(stderr, "[PASS]   stencil volume: blue %.4f/%.4f (kind %u/%u) ops %X/%X ref %d/%d two-side %u\n",
                        b0, b1, v->sb_kind[0], v->sb_kind[1], s_sv_op[0], s_sv_op[1], s_sv_ref[0], s_sv_ref[1],
                        s_gpu.two_side_light);
            }
            fprintf(stderr, "[PASS] f%u rt %08X %dx%d prog %d vsh %d (%08X) n %u prim %u blend %u %X/%X eq %X depth %u/%X z %08X mask %u cmask %08X atest %u/%X ref %u%s fog %u fogc %08X",
                    s_gpu_frame, rt->va, rt->w, rt->h, (int)(f - s_progs), (int)(v - s_vshs), v->hash, n, s_gpu.prim,
                    s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor, s_gpu.blend_equation,
                    s_gpu.depth_test, s_gpu.depth_func, s_gpu.zeta_offset, s_gpu.depth_mask, s_gpu.color_mask,
                    s_gpu.alpha_test, s_gpu.alpha_func, s_gpu.alpha_ref & 0xFF, s_atest_skip ? " (dropped)" : "",
                    s_gpu.fog_enable, s_gpu.fog_color);
            {   /* build 135: cull, front face and the pixel program's key on every line (the see-through
                 * player: compare a draw's lines between the Vita and the desktop) */
                uint32_t kh = 2166136261u;
                int ki;
                for (ki = 0; ki < f->nkey; ki++) kh = (kh ^ f->key[ki]) * 16777619u;
                fprintf(stderr, " cull %u/%X/%X%s fkey %08X aone %X d1z %u tw %02X screen %u", s_gpu.cull_enable,
                        s_gpu.cull_face, s_gpu.front_face, s_gpu.two_side_light ? " 2side" : "", kh, s_aone,
                        s_cur_d1z, s_cur_tw, s_gv_screen);
            }
            if (s_gpu.stencil_enable) fprintf(stderr, " stencil %X/%X/%X ops %X/%X/%X wm %X", s_gpu.stencil_func, s_gpu.stencil_ref,
                                              s_gpu.stencil_fmask, s_gpu.stencil_fail, s_gpu.stencil_zfail, s_gpu.stencil_zpass, s_gpu.stencil_wmask);
            for (st = 0; st < 4; st++) {
                const Texture *t = &s_gpu.texs[st];
                if (t->valid && t->offset) {
                    fprintf(stderr, " | t%d %08X f%02X %ux%u L%u%s", st, t->offset, t->color, t->width, t->height,
                            t->levels, gpu_rt_find(t->offset) ? " RT" : "");
                    if (t->color == 0x0C && !t->cube && t->width >= 4 && t->height >= 4) {
                        /* DXT1: how many 4x4 blocks have see-through texels */
                        const uint8_t *b = XBOX_HOSTPTR(t->offset);
                        uint32_t nb = (t->width / 4) * (t->height / 4), k, holes = 0;
                        for (k = 0; k < nb; k++, b += 8) {
                            uint32_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8, bits = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24, q;
                            if (c0 > c1) continue;
                            for (q = 0; q < 16; q++)
                                if (((bits >> (2 * q)) & 3) == 3) { holes++; break; }
                        }
                        fprintf(stderr, " (%u/%u blocks see-through)", holes, nb);
                    }
#if !defined(__vita__)
                    {   /* (139) RECOMP_GPU_RAWTEX=<address, hex>:<file> -- that texture's level 0 as the title
                         * holds it, once: 16 bytes (format, width, height, bytes) and the data */
                        static int rt_done; static uint32_t rt_va; static const char *rt_path = (const char *)-1;
                        if (rt_path == (const char *)-1) {
                            const char *e = getenv("RECOMP_GPU_RAWTEX");
                            rt_path = e && strchr(e, ':') ? strchr(e, ':') + 1 : NULL;
                            rt_va = e ? (uint32_t)strtoul(e, NULL, 16) : 0;
                        }
                        if (rt_path && !rt_done && t->offset == rt_va) {
                            const uint32_t blk = d3d8_format_dxt_block_bytes(t->color);
                            const uint32_t sz = blk ? ((t->width + 3) / 4) * ((t->height + 3) / 4) * blk : t->width * t->height * 4;
                            const uint32_t hd[4] = { t->color, t->width, t->height, sz };
                            FILE *rf = fopen(rt_path, "wb");
                            if (rf) { fwrite(hd, 1, sizeof hd, rf); fwrite(XBOX_HOSTPTR(t->offset), 1, sz, rf); fclose(rf); }
                            rt_done = 1;
                        }
                    }
#endif
                }
            }
            fprintf(stderr, " | view %d,%d %dx%d clip %d %d,%d %dx%d", s_gls.vx, s_gls.vy, s_gls.vw, s_gls.vh, s_gls.scis, s_gls.sx, s_gls.sy, s_gls.sw, s_gls.sh);
            fprintf(stderr, " | in %04X:", (unsigned)v->used_inputs);
            for (st = 0; st < 16; st++)
                if (((uint32_t)v->used_inputs >> st) & 1u) {
                    if (s_gpu.attr[st].size) {
                        fprintf(stderr, " %d=t%u s%u/%u@%08X", st, s_gpu.attr[st].type, s_gpu.attr[st].size, s_gpu.attr[st].stride,
                                (unsigned)s_gpu.attr[st].offset);   /* (build 137: the array's address) */
                        if (s_gpu.attr[st].type == 0 && s_gpu.attr[st].offset && !s_gpu.inline_active)
                            fprintf(stderr, "[%08X %08X]", MEM32_HOST(s_gpu.attr[st].offset + s_gpu.idx[0] * s_gpu.attr[st].stride),
                                    MEM32_HOST(s_gpu.attr[st].offset + s_gpu.idx[1] * s_gpu.attr[st].stride));
                    }
                    else
                        fprintf(stderr, " %d=imm(%.2f %.2f %.2f %.2f)", st, s_gpu.imm_attr[st][0],
                                s_gpu.imm_attr[st][1], s_gpu.imm_attr[st][2], s_gpu.imm_attr[st][3]);
                }
            fprintf(stderr, "\n");
            {   /* build 138: RECOMP_GPU_PASSLOG_C=<i>[,<j>...] -- those vertex constants (c[0..191]) with each logged draw */
                static int nci = -1, ci[96];
                if (nci < 0) {
                    const char *e = getenv("RECOMP_GPU_PASSLOG_C");
                    nci = 0;
                    while (e && *e && nci < 96) { ci[nci++] = atoi(e); e = strchr(e, ','); if (!e) break; e++; }
                }
                if (nci && s_gpu.attr[4].size == 1) {
                    const float *cst = nv2a_vsh_constants();
                    int k;
                    fprintf(stderr, "[PASS]   c:");
                    for (k = 0; k < nci; k++)
                        if (ci[k] >= 0 && ci[k] < 192)
                            fprintf(stderr, " c%d=(%g %g %g %g)", ci[k], cst[ci[k] * 4], cst[ci[k] * 4 + 1], cst[ci[k] * 4 + 2], cst[ci[k] * 4 + 3]);
                    fprintf(stderr, "\n");
                }
            }
        }
    }
    {   /* RECOMP_GPU_FX_HIDE=<mask> (a look at what the effect draws are):
         * blended, depth-tested, no depth write, into a screen-sized target,
         * not reading a render target -- 1 the alpha-blended ones, 2 the
         * additive ones -- left out every other 10 s */
        static int hide = -2;
        static uint32_t post_frame = 0xFFFFFFFFu;
        if (hide == -2) hide = getenv("RECOMP_GPU_FX_HIDE") ? atoi(getenv("RECOMP_GPU_FX_HIDE")) : 0;
        if (hide && (!rs_screen(rt->w) || (s_gpu.texs[0].valid && gpu_rt_find(s_gpu.texs[0].offset))))
            post_frame = s_gpu_frame;                 /* post-processing has begun: the HUD follows */
        if (hide && post_frame != s_gpu_frame && s_gpu.blend_enable && s_gpu.depth_test && !s_gpu.depth_mask && rs_screen(rt->w)
                && !(s_gpu.texs[0].valid && gpu_rt_find(s_gpu.texs[0].offset))
                && ((gpu_now_us() / 10000000u) & 1u)) {
            const int add = s_gpu.blend_dfactor == 1u;
            if (hide & 8) {                           /* 8: drawn opaque instead, to show where they are */
                if (((hide & 1) && !add) || ((hide & 2) && add)) { glDisable(GL_BLEND); s_gls.blend = 0; }
            } else {
                if ((hide & 1) && !add) return 1;
                if ((hide & 2) && add) return 1;
            }
        }
    }
    {   /* RECOMP_GPU_SKIP_VSH=<n>: leave out every draw with vertex program n
         * (to see what a scene looks like without it) */
        static int skip = -2;
        /* build 119: a list "a,b,c" takes turns, RECOMP_GPU_SKIP_SECS (8) each, with nothing left out
         * between them; each change logged with its frame ("[SKIP]"), to match against frame dumps */
        static int list[16], nlist, phase = -1;
        static uint64_t t_phase;
        if (skip == -2) {
            const char *e = getenv("RECOMP_GPU_SKIP_VSH");
            skip = e ? atoi(e) : -1;
            if (e && strchr(e, ','))
                while (*e && nlist < 16) { list[nlist++] = atoi(e); e = strchr(e, ','); if (!e) break; e++; }
            if (nlist) skip = -1;
            t_phase = gpu_now_us();
        }
        if (nlist) {
            static int secs = -1;
            if (secs < 0) { const char *e = getenv("RECOMP_GPU_SKIP_SECS"); secs = e ? atoi(e) : 8; if (secs < 1) secs = 1; }
            if (gpu_now_us() - t_phase >= (uint64_t)secs * 1000000u) {
                t_phase = gpu_now_us();
                phase = (phase + 1) % (2 * nlist);
                skip = (phase & 1) ? -1 : list[phase / 2];
                fprintf(stderr, "[SKIP] f%u: %s %d\n", s_gpu_frame, skip >= 0 ? "leaving out vsh" : "nothing left out, after", skip >= 0 ? skip : list[phase / 2]);
            }
        }
        if (skip >= 0 && (int)(v - s_vshs) == skip) return 1;
    }
#if !defined(__vita__)
    {   /* desktop RECOMP_STAGESTAT=1: which vertex programs go with which combiner setups, and whether they
         * read c[] relative to a0 (ncon -1: the whole c[192] array indexed at run time -- the pattern the
         * Vita's selftest "uniform array c[i]" reads as 0) */
        static int on = -1, n;
        static uint32_t seen[512];
        if (on < 0) on = getenv("RECOMP_STAGESTAT") != NULL;
        if (on) {
            const uint32_t k = ((uint32_t)(v - s_vshs) << 20) ^ (s_gpu.rc.stage_program & 0xFFFFFu);
            int i;
            for (i = 0; i < n && seen[i] != k; i++) { }
            if (i == n && n < 512) {
                seen[n++] = k;
                fprintf(stderr, "[STAGESTAT] vsh %d (ncon %d%s) with prog %05X fin %08X\n", (int)(v - s_vshs), v->ncon,
                        v->ncon < 0 ? ": relative addressing" : "", s_gpu.rc.stage_program, s_gpu.rc.final0);
            }
        }
    }
#endif
    {   /* build 119, RECOMP_LIGHTSTAT=<secs> (both platforms): the inputs of the fogged character draws
         * (final combiner 130E0300 -- the player's suit and head) every <secs> per combiner setup: the
         * vertex colours' mean (D3DCOLOR attribute 2), fog state, and the constants the program reads.
         * The same scene on the Vita and the desktop then shows which input differs (the dark player). */
        static int secs = -2;
        static uint32_t prg[8]; static uint64_t last[8];
        if (secs == -2) { const char *e = getenv("RECOMP_LIGHTSTAT"); secs = e ? atoi(e) : -1; }
        if (secs > 0 && s_gpu.rc.final0 == 0x130E0300u && !s_gpu.inline_active) {
            const uint64_t now = gpu_now_us();
            int k;
            for (k = 0; k < 8 && prg[k] && prg[k] != s_gpu.rc.stage_program + 1u; k++) { }
            if (k < 8 && (!prg[k] || now - last[k] >= (uint64_t)secs * 1000000u)) {
                const VertexAttr *a2 = &s_gpu.attr[2], *a0 = &s_gpu.attr[0];
                const float *all = nv2a_vsh_constants();
                double sum[4] = { 0, 0, 0, 0 };
                uint32_t m = 0, j;
                char line[1600];
                int o = 0;
                prg[k] = s_gpu.rc.stage_program + 1u; last[k] = now;
                if (a2->size == 4 && a2->type == 0 && a2->offset)
                    for (j = 0; j < n && j < 4096; j++, m++) {
                        const uint8_t *c = XBOX_HOSTPTR(a2->offset + s_gpu.idx[j] * a2->stride);
                        sum[0] += c[2]; sum[1] += c[1]; sum[2] += c[0]; sum[3] += c[3];   /* B G R A in memory */
                    }
                o += snprintf(line + o, sizeof line - (size_t)o,
                              "[LIGHTSTAT] f%u prog %05X vsh %d (ncon %d, hash %08X) n %u | d0 attr t%u s%u/%u mean %.1f %.1f %.1f %.1f",
                              s_gpu_frame, s_gpu.rc.stage_program, (int)(v - s_vshs), v->ncon, v->hash, n,
                              a2->type, a2->size, a2->stride, m ? sum[0] / m : -1.0, m ? sum[1] / m : -1.0,
                              m ? sum[2] / m : -1.0, m ? sum[3] / m : -1.0);
                if (a0->offset && a0->type == 2 && a0->size >= 3) {
                    const float *p = (const float *)(const void *)XBOX_HOSTPTR(a0->offset + s_gpu.idx[0] * a0->stride);
                    o += snprintf(line + o, sizeof line - (size_t)o, " | pos0 %.3g %.3g %.3g", p[0], p[1], p[2]);
                }
                {   /* build 120: the normals (attribute 1) as the vertex program reads them -- their length
                     * (a lit surface wants 1) and mean, decoded the way the draw sends them */
                    const VertexAttr *a1 = &s_gpu.attr[1];
                    double ls = 0, lmin = 1e9, lmax = 0, ns[3] = { 0, 0, 0 };
                    uint32_t q = 0;
                    if (a1->offset && a1->size >= 3 && (a1->type == 1 || a1->type == 2 || a1->type == 6 || a1->type == 5))
                        for (j = 0; j < n && j < 4096; j++, q++) {
                            const uint8_t *b = XBOX_HOSTPTR(a1->offset + s_gpu.idx[j] * a1->stride);
                            float x, y, z;
                            double l;
                            if (a1->type == 2) { const float *f = (const float *)(const void *)b; x = f[0]; y = f[1]; z = f[2]; }
                            else if (a1->type == 1 || a1->type == 5) {
                                const int16_t *h = (const int16_t *)(const void *)b;
                                const float sc = a1->type == 1 ? 1.0f / 32767.0f : 1.0f;
                                x = h[0] * sc; y = h[1] * sc; z = h[2] * sc;
                            } else {
                                uint32_t w; memcpy(&w, b, 4);
                                x = (float)((int32_t)(w << 21) >> 21) / 1023.0f;
                                y = (float)((int32_t)(w << 10) >> 21) / 1023.0f;
                                z = (float)((int32_t)w >> 22) / 511.0f;
                            }
                            l = sqrt((double)x * x + (double)y * y + (double)z * z);
                            ls += l; if (l < lmin) lmin = l; if (l > lmax) lmax = l;
                            ns[0] += x; ns[1] += y; ns[2] += z;
                        }
                    {   int ai;
                        o += snprintf(line + o, sizeof line - (size_t)o, " | inputs");
                        for (ai = 0; ai < 16; ai++) {
                            const VertexAttr *aa = &s_gpu.attr[ai];
                            if (!aa->offset || !aa->size) continue;
                            o += snprintf(line + o, sizeof line - (size_t)o, " %d:t%u s%u @%+d/%u", ai, aa->type, aa->size,
                                          (int)(aa->offset - s_gpu.attr[0].offset), aa->stride);
                        }
                    }
                    o += snprintf(line + o, sizeof line - (size_t)o, " | n attr t%u s%u/%u", a1->type, a1->size, a1->stride);
                    if (q) o += snprintf(line + o, sizeof line - (size_t)o, " length mean %.3f min %.3f max %.3f, mean %.2f %.2f %.2f",
                                         ls / q, lmin, lmax, ns[0] / q, ns[1] / q, ns[2] / q);
                }
                o += snprintf(line + o, sizeof line - (size_t)o, " | fog %u mode %X colour %08X p %.4g %.4g | t0 %08X f%02X t1 %08X f%02X%s |",
                              s_gpu.fog_enable, s_gpu.fog_mode, s_gpu.fog_color, s_gpu.fog_param[0], s_gpu.fog_param[1],
                              s_gpu.texs[0].offset, s_gpu.texs[0].color, s_gpu.texs[1].offset, s_gpu.texs[1].color,
                              s_gpu.texs[1].cube ? " cube" : "");
                for (j = 0; v->ncon > 0 && j < (uint32_t)v->ncon && o < (int)sizeof line - 80; j++) {
                    const float *c = &all[v->con[j] * 4];
                    o += snprintf(line + o, sizeof line - (size_t)o, " c%d=%.3g,%.3g,%.3g,%.3g", v->con[j] - 96,
                                  c[0], c[1], c[2], c[3]);
                }
                if (v->ncon < 0) {   /* (Dec 1) the skinned programs' sun / fills (0-191 numbering) */
                    static const int lc[5] = { 46, 47, 54, 55, 76 };
                    for (j = 0; j < 5; j++)
                        o += snprintf(line + o, sizeof line - (size_t)o, " c%d=%.3g,%.3g,%.3g,%.3g", lc[j],
                                      all[lc[j] * 4], all[lc[j] * 4 + 1], all[lc[j] * 4 + 2], all[lc[j] * 4 + 3]);
                }
                fprintf(stderr, "%s\n", line);
            }
        }
        {   /* (Dec 1) RECOMP_LIGHTSTAT_HASH=<program hash>: that program's sun colour (c47) and shadow level
             * (c54.w's bits) every 15th frame it draws in -- the player's body is 85DCE688 */
            static int hs = -1; static uint32_t hh, lastf;
            if (hs < 0) { const char *e = getenv("RECOMP_LIGHTSTAT_HASH"); hs = e != NULL; hh = e ? (uint32_t)strtoul(e, NULL, 16) : 0; }
            if (hs && v->hash == hh && s_gpu_frame - lastf >= 15u) {
                const float *all = nv2a_vsh_constants();
                uint32_t w; memcpy(&w, &all[54 * 4 + 3], 4);
                lastf = s_gpu_frame;
                {   extern void nv2a_vsh_dump_loads(const char *tag);
                    static uint32_t nd;
                    if (nd++ < 4) nv2a_vsh_dump_loads("before the body draw"); }
                fprintf(stderr, "[BODYLIGHT] f%u t0 %08X sun c47 %.3f %.3f %.3f | fills c54 %.3f %.3f %.3f (w bits %08X) c55 %.3f %.3f %.3f | c46 %.3f %.3f %.3f | c76 %.3f\n",
                        s_gpu_frame, s_gpu.texs[0].offset, all[47 * 4], all[47 * 4 + 1], all[47 * 4 + 2],
                        all[54 * 4], all[54 * 4 + 1], all[54 * 4 + 2], w, all[55 * 4], all[55 * 4 + 1], all[55 * 4 + 2],
                        all[46 * 4], all[46 * 4 + 1], all[46 * 4 + 2], all[76 * 4]);
            }
        }
    }
    }
    GPU_PH(GPU_PH_UNIF);
    gpu_use_program(pr->prog);
    gpu_set_uniforms(&pr->l, rt, ts);
    GPU_PH(GPU_PH_CONST);
    gpu_vsh_constants_upload(pr);
    GPU_T_ADD(t0, s_t_unif);
    GPU_PH(GPU_PH_IDX);

    switch (s_gpu.prim) {
    case NV_PRIM_TRIANGLES:      mode = GL_TRIANGLES;      n -= n % 3; break;
    case NV_PRIM_TRIANGLE_STRIP: mode = GL_TRIANGLE_STRIP; break;
    case NV_PRIM_QUAD_STRIP:     mode = GL_TRIANGLE_STRIP; n &= ~1u; break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:        mode = GL_TRIANGLE_FAN;   break;
    case NV_PRIM_QUADS:          mode = GL_TRIANGLES;      break;
    default:
        return 1;                                  /* points and lines: not yet */
    }
    {   /* build 115: the index cache (above vc_init's users: the arena must exist) */
        if (s_ic_on < 0) {
            const char *e = getenv("RECOMP_GPU_ICACHE");
            s_ic_on = !(e && e[0] == '0');
        }
        if (s_vc_on < 0) vc_init();
    }
    {
        const uint16_t *icp = NULL;           /* the cached, rebased copy this draw uses */
        VcEntry *ie = NULL;
        uint32_t ih1 = 0, ih2 = 0;
        if (s_ic_on && s_vc_on > 0 && s_gpu.iref_ok && s_gpu.iref_n == s_gpu.idx_count
                && s_gpu.prim != NV_PRIM_QUADS && n >= 3) {
            const uint32_t va = s_gpu.iref_va;
            uint32_t h = (va * 2654435761u) ^ (n * 40503u) ^ 0x1D1D1D1Du, probe;
            VcEntry *old = NULL, *unused = NULL;
            h ^= h >> 15;
            for (probe = 0; probe < 16; probe++) {
                VcEntry *e = &s_vc[(h + probe) & (VC_SLOTS - 1)];
                if (e->used && e->key[0] == h && e->key[1] == va && e->key[2] == n && e->key[3] == 0xFFFFFFFFu) { ie = e; break; }
                if (!e->used) { unused = e; break; }
                old = vc_older(old, e);
            }
            if (!ie && (ie = vc_place(old, unused)) != NULL) {
                memset(ie, 0, sizeof *ie);
                ie->key[0] = h; ie->key[1] = va; ie->key[2] = n; ie->key[3] = 0xFFFFFFFFu; ie->key[4] = 0xFFFFFFFFu;
                ie->rec = -1; ie->used = 1;
            }
            if (ie) {
                ie->last_frame = s_gpu_frame;
                // fifastreet: a long run that has matched 16 times is read again one frame in four
                int later = 0;
                if (g_fifs_draw && n >= 48 && ie->stable >= 16) {
#if defined(__vita__)
                    uint32_t *j = NULL;
                    if (s_chk_on > 0) {
                        later = (s_gpu_frame + (uint32_t)(ie - s_vc)) & 1u;    // every other frame, by the fourth core
                        if (!later && (j = chk_job(ie, 7)) != NULL) {
                            j[3] = 1; j[4] = (uint32_t)(uintptr_t)XBOX_HOSTPTR(va); j[5] = n; j[6] = ie->check2;
                            later = 1;
                        }
                    } else
#endif
                    later = ((s_gpu_frame + (uint32_t)(ie - s_vc)) & 3u) != 0;
                }
                if (later) {
                    ih1 = ie->check; ih2 = ie->check2;
                } else {
                    ic_hash(s_idxp, n, &ih1, &ih2);
                    if (ie->check == ih1 && ie->check2 == ih2) { if (ie->stable < 255) ie->stable++; }
                    else ie->stable = 0;
                }
                if (ie->rec >= 0 && s_vc_rec[ie->rec].entry == (int32_t)(ie - s_vc) && ie->check == ih1 && ie->check2 == ih2) {
                    icp = (const uint16_t *)(s_vc_arena + s_vc_rec[ie->rec].off);
                    s_vc_rec[ie->rec].last_frame = s_gpu_frame;
                    s_ic_hits++;
                } else {
                    if (ie->rec >= 0) { s_ic_changed++; if (ie->dyn < 255) ie->dyn++; }
                    s_ic_miss++;
                }
            }
        }
        if (icp) {
            gn = n;
        } else if (s_gpu.prim == NV_PRIM_QUADS) {
            for (i = 0; i + 3 < n; i += 4) {
                s_gidx[gn++] = s_idxp[i];     s_gidx[gn++] = s_idxp[i + 1]; s_gidx[gn++] = s_idxp[i + 2];
                s_gidx[gn++] = s_idxp[i];     s_gidx[gn++] = s_idxp[i + 2]; s_gidx[gn++] = s_idxp[i + 3];
            }
        } else {
            memcpy(s_gidx, s_idxp, n * sizeof(uint16_t));
            gn = n;
        }
        if (gn < 3)
            return 1;
    {
        uint32_t mini = 0xFFFFu, nv, pstride = 0, na = 0, k;
        GpuPackAttr pa[16];
        int slot[16];
        uint8_t *dst, *base;
        if (icp) {
            mini = ie->imin;
            if (ie->imax > maxi) maxi = ie->imax;
        } else {
            uint32_t lo, hi;
            idx_range(s_gidx, gn, &lo, &hi);
            if (hi > maxi) maxi = hi;
            if (lo < mini) mini = lo;
        }
        nv = maxi - mini + 1;
        if (mini && !icp)
            idx_rebase(s_gidx, gn, (uint16_t)mini);
        if (ie && !icp && ie->dyn < 3) {      /* keep this run's rebased copy */
            uint8_t *cp = vc_alloc(ie, gn * (uint32_t)sizeof(uint16_t));
            if (cp) {
                memcpy(cp, s_gidx, gn * sizeof(uint16_t));
                ie->check = ih1; ie->check2 = ih2;
                ie->imin = (uint16_t)mini; ie->imax = (uint16_t)maxi;
                icp = (const uint16_t *)cp;
            } else
                s_ic_nofit++;
        } else if (ie && !icp)
            s_ic_dyn++;
        const uint16_t *const gidx = icp ? icp : s_gidx;   /* this draw's indices from here on */

        /* layout: ascending attribute index, each at a 4-byte boundary */
        GPU_PH(GPU_PH_LAYOUT);
        memset(slot, 0xFF, sizeof slot);
        for (uint32_t left = (uint32_t)v->used_inputs & 0xFFFFu; left; left &= left - 1u) {   // fifastreet: the inputs in use, not all 16
            i = (uint32_t)__builtin_ctz(left);
            const VertexAttr *a = &s_gpu.attr[i];
            GpuPackAttr *q = &pa[na];
            uint32_t sz = a->size > 4 ? 4 : a->size;
#if !defined(__vita__)
            {   /* build 138: RECOMP_GPU_DROP_INPUT=<vsh hash>:<input> -- that program's input read from the current
                 * value instead of its array (to see what a missing stream does) */
                static int dk = -2; static uint32_t dh;
                if (dk == -2) { const char *e = getenv("RECOMP_GPU_DROP_INPUT"); dk = -1;
                                if (e && strchr(e, ':')) { dh = (uint32_t)strtoul(e, NULL, 16); dk = atoi(strchr(e, ':') + 1); } }
                if (dk == i && v->hash == dh)
                    continue;
            }
#endif
            if (!a->size || !a->stride || (!s_gpu.inline_active && !a->offset)) {
                static int told;          /* build 137: a used input with no array (the current value instead) */
                if (a->size && told < 12) {
                    told++;
                    fprintf(stderr, "[GPU] vsh %08X reads input %u (t%u s%u/%u at %08X) with no array: the current value %.3g %.3g %.3g %.3g\n",
                            v->hash, (unsigned)i, (unsigned)a->type, (unsigned)a->size, (unsigned)a->stride, (unsigned)a->offset, s_gpu.imm_attr[i][0],
                            s_gpu.imm_attr[i][1], s_gpu.imm_attr[i][2], s_gpu.imm_attr[i][3]);
                }
                continue;
            }
            memset(q, 0, sizeof *q);
            q->src = (s_gpu.inline_active ? (const uint8_t *)s_gpu.inline_buf + a->offset
                                          : XBOX_HOSTPTR(a->offset)) + (size_t)mini * a->stride;
            q->sstride = a->stride;
            switch (a->type) {
            case 0: q->type = GL_UNSIGNED_BYTE; q->size = 4;  q->norm = GL_TRUE;  q->bytes = 4;      break;
            case 2: q->type = GL_FLOAT;         q->size = (GLint)sz; q->norm = GL_FALSE; q->bytes = sz * 4; break;
            /* Byte and short attributes are widened to a whole number of
             * words (the missing components filled the way GL fills them:
             * 0 for y and z, 1 for w). The Vita's GPU read the 3-component
             * NORMSHORT normals of every lit model as nothing -- Crypto,
             * trees and the pause-menu icons came out black. */
            case 4: q->type = GL_UNSIGNED_BYTE; q->size = 4; q->norm = GL_TRUE; q->bytes = 4;
                    q->sbytes = sz; break;
            case 1: q->type = GL_SHORT; q->size = sz == 1 ? 2 : sz == 3 ? 4 : (GLint)sz; q->norm = GL_TRUE;  q->bytes = q->size * 2;
                    q->sbytes = sz * 2; break;
            case 5: q->type = GL_SHORT; q->size = sz == 1 ? 2 : sz == 3 ? 4 : (GLint)sz; q->norm = GL_FALSE; q->bytes = q->size * 2;
                    q->sbytes = sz * 2; break;
            case 6: q->type = GL_FLOAT;         q->size = 3;  q->norm = GL_FALSE; q->bytes = 12; q->cmp = 1; break;
            default: continue;
            }
            q->off = pstride;
            pstride += (q->bytes + 3u) & ~3u;
            slot[i] = (int)na++;
        }
        if (!pstride)
            pstride = 4;

        {
            const uint8_t *data = NULL;          /* where this draw's packed vertices are */
            const uint8_t *vdirect = NULL;       /* or the guest's own block, sent as it is */
            uint32_t bytes = nv * pstride;
            VcEntry *ce = NULL;
            uint32_t check = 0;
            int vc_hit = 0;
            if (s_vc_on < 0) vc_init();
            GPU_PH(GPU_PH_VCACHE);
            if (s_vc_on && !s_gpu.inline_active && na) {
                /* key: layout and source addresses; check: sampled vertices */
                uint32_t h = 2166136261u, slotn, probe, kk;
                uint32_t samp[5] = { 0, nv - 1, nv / 2, nv / 4, (nv * 3) / 4 };
                int sample = 1;
                // fifastreet: the scoreboard is one long run where only a bar moves, and five vertices do not see it:
                // what does not write depth (2D, effects) is compared whole, at every draw
                const int whole = !s_gpu.depth_test || !s_gpu.depth_mask;
                for (k = 0; k < na; k++) {
                    uint32_t w[5] = { (uint32_t)(uintptr_t)pa[k].src, pa[k].sstride, pa[k].bytes,
                                      (uint32_t)pa[k].type ^ ((uint32_t)pa[k].size << 16), pa[k].off };
                    h = vc_fnv(h, (const uint8_t *)w, sizeof w);
                }
                VcEntry *old = NULL, *unused = NULL;
                slotn = h % VC_SLOTS;
                for (probe = 0; probe < 16; probe++) {
                    VcEntry *e = &s_vc[(slotn + probe) % VC_SLOTS];
                    if (e->used && e->key[0] == h && e->key[1] == (uint32_t)(uintptr_t)pa[0].src
                        && e->key[2] == nv && e->key[3] == pstride && e->key[4] == na) { ce = e; break; }
                    if (!e->used) { unused = e; break; }
                    old = vc_older(old, e);
                }
                if (!ce && (ce = vc_place(old, unused)) != NULL) {
                    memset(ce, 0, sizeof *ce);
                    ce->used = 1;
                    ce->rec = -1;
                    ce->key[0] = h; ce->key[1] = (uint32_t)(uintptr_t)pa[0].src;
                    ce->key[2] = nv; ce->key[3] = pstride; ce->key[4] = na;
                }
                if (s_vc_stagger < 0) {
                    /* off by default: a desktop run with it on drew a stale translucent panel over
                     * gameplay (a quad's buffer reused for another element while its entry counted as
                     * stable); RECOMP_GPU_VC_STAGGER=1 to try it */
                    const char *e = getenv("RECOMP_GPU_VC_STAGGER");
                    s_vc_stagger = e && e[0] == '1';
                }
                if (ce && ce->rec >= 0 && ce->stable >= 16 && !whole && (s_vc_stagger || (g_fifs_draw && nv >= 48))
                        ) {
#if defined(__vita__)
                    uint32_t *j;
                    if (s_chk_on > 0) {
                        if ((s_gpu_frame + (uint32_t)(ce - s_vc)) & 1u)
                            sample = 0;
                        else if ((j = chk_job(ce, 6 + na * 3)) != NULL) {
                            j[3] = 0; j[4] = na; j[5] = nv;
                            for (k = 0; k < na; k++) {
                                j[6 + k * 3] = (uint32_t)(uintptr_t)pa[k].src;
                                j[7 + k * 3] = pa[k].sstride;
                                j[8 + k * 3] = pa[k].sbytes ? pa[k].sbytes : pa[k].bytes;
                            }
                            sample = 0;
                        }
                    } else
#endif
                    if (((s_gpu_frame + (uint32_t)(ce - s_vc)) & 3u) != 0u)
                        sample = 0;              /* build 96: a stable entry, not this frame */
                }
                if (sample && whole) {
                    const uint8_t *lo = pa[0].src, *hi = lo;
                    int one = 1;
                    for (k = 0; k < na; k++) {
                        const uint8_t *end = pa[k].src + (pa[k].sbytes ? pa[k].sbytes : pa[k].bytes);
                        if (pa[k].sstride != pa[0].sstride) one = 0;
                        if (pa[k].src < lo) lo = pa[k].src;
                        if (end > hi) hi = end;
                    }
                    if (one && (uint32_t)(hi - lo) <= pa[0].sstride) {      // one block of vertices: all of it at once
                        uint32_t h1, h2;
                        ic_hash((const uint16_t *)(const void *)lo, (uint32_t)(((nv - 1) * (size_t)pa[0].sstride + (size_t)(hi - lo)) >> 1), &h1, &h2);
                        check = h1 ^ h2 * 0x9E3779B1u;
                    } else
                        for (k = 0; k < na; k++)
                            for (kk = 0; kk < nv; kk++)
                                check = vc_fnv(check ^ 0x9E3779B9u, pa[k].src + (size_t)kk * pa[k].sstride, pa[k].sbytes ? pa[k].sbytes : pa[k].bytes);
                } else if (sample) {
                    /* the sampled vertices are usually all cache misses: ask
                     * for every line first, so they overlap */
                    for (k = 0; k < na; k++)
                        for (kk = 0; kk < 5; kk++)
                            __builtin_prefetch((const void *)(pa[k].src + (size_t)samp[kk] * pa[k].sstride));
                    for (k = 0; k < na; k++)
                        for (kk = 0; kk < 5; kk++)
                            check = vc_fnv(check ^ 0x9E3779B9u, pa[k].src + (size_t)samp[kk] * pa[k].sstride,
                                           pa[k].sbytes ? pa[k].sbytes : pa[k].bytes);
                }
                if (ce) {
                    ce->last_frame = s_gpu_frame;
                    if (ce->rec >= 0 && (!sample || ce->check == check)) {
                        data = s_vc_arena + s_vc_rec[ce->rec].off;
                        s_vc_rec[ce->rec].last_frame = s_gpu_frame;
                        s_vc_hits++;
                        vc_hit = 1;
                        if (sample && ce->stable < 255) ce->stable++;
                    } else if (ce->rec >= 0) {
                        /* changed since it was cached: stop caching it after a few */
                        if (ce->dyn < 3) ce->dyn++;
                        ce->stable = 0;
                    }
                }
            }
            if ((size_t)bytes > s_vpack_cap) {
                free(s_vpack);
                s_vpack_cap = (size_t)bytes * 2;
                s_vpack = (uint8_t *)malloc(s_vpack_cap);
            }
            if (!data && na && (!ce || ce->dyn >= 3) && s_vdirect) {
                /* Not cacheable (inline vertex data, or a buffer the game
                 * rewrites every frame): if the vertices are already in a
                 * form GL reads -- one stride, every attribute inside it at
                 * a 4-byte offset, nothing to widen or unpack -- send the
                 * block as it is, one copy, instead of packing attribute by
                 * attribute and copying again. */
                const uint8_t *lo = pa[0].src;
                uint32_t S = pa[0].sstride, end = 0;
                int ok = (S & 3u) == 0 && S <= 512;
                for (k = 0; k < na && ok; k++) {
                    if (pa[k].cmp || (pa[k].sbytes && pa[k].sbytes != pa[k].bytes) || pa[k].sstride != S)
                        ok = 0;
                    else if (pa[k].src < lo)
                        lo = pa[k].src;
                }
                for (k = 0; k < na && ok; k++) {
                    uint32_t o = (uint32_t)(pa[k].src - lo);
                    if ((o & 3u) || o + pa[k].bytes > S) ok = 0;
                    else if (o + pa[k].bytes > end) end = o + pa[k].bytes;
                }
                if (ok) {
                    for (k = 0; k < na; k++)
                        pa[k].off = (uint32_t)(pa[k].src - lo);
                    pstride = S;
                    bytes = (nv - 1) * S + end;          /* through the last attribute of the last vertex */
                    vdirect = lo;
                    s_pk_direct++;
                    s_pk_draws++; s_pk_verts += nv; s_pk_bytes += bytes; s_pk_used += gn;
                    if (s_gpu.inline_active) s_pk_inline++;
                    if (nv > s_pk_max) s_pk_max = nv;
                    if (ce) s_vc_dyn++;
                }
            }
            if (!data && !vdirect) {
                /* pack into cached memory first: strided small writes to the
                 * GPU's (uncached) memory were the slowest part of a draw */
                GPU_PH(GPU_PH_PACK);
                for (k = 0; k < na; k++)
                    gpu_pack_attr(s_vpack, pstride, &pa[k], nv);
                s_pk_draws++; s_pk_verts += nv; s_pk_bytes += bytes; s_pk_used += gn;
                if (s_gpu.inline_active) s_pk_inline++;
                if (nv > s_pk_max) s_pk_max = nv;
                if (ce && ce->dyn < 3) {
                    uint8_t *dstc = vc_alloc(ce, bytes);
                    if (dstc) {
                        memcpy(dstc, s_vpack, bytes);
                        ce->check = check;
                        data = dstc;
                        s_vc_miss++;
                    } else
                        s_vc_nofit++;
                } else if (ce)
                    s_vc_dyn++;
                else if (s_vc_on && !s_gpu.inline_active && na)
                    s_vc_noentry++;
            }
#if !defined(__vita__)
            if (s_plog && getenv("RECOMP_GPU_DRAWDUMP")) {   /* raw draw for offline replay */
                static int dn;
                char path[512];
                FILE *df;
                snprintf(path, sizeof path, "%s%04d.bin", getenv("RECOMP_GPU_DRAWDUMP"), dn++);
                if ((df = fopen(path, "wb"))) {
                    uint32_t hdr[8] = { 0x31444441u, gn, nv, pstride, na, (uint32_t)s_gpu.prim, (uint32_t)(v - s_vshs), s_gpu_frame };
                    fwrite(hdr, 4, 8, df);
                    for (k = 0; k < na; k++) { uint32_t q[4] = { pa[k].off, (uint32_t)pa[k].type, (uint32_t)pa[k].size, (uint32_t)pa[k].norm }; fwrite(q, 4, 4, df); }
                    fwrite(gidx, 2, gn, df);
                    fwrite(data ? data : vdirect ? vdirect : s_vpack, 1, (size_t)nv * pstride, df);
                    fwrite(nv2a_vsh_constants(), 4, 192 * 4, df);
                    { int32_t nc = v->ncon; fwrite(&nc, 4, 1, df);
                      for (k = 0; (int)k < v->ncon; k++) { uint32_t cc = (uint32_t)v->con[k]; fwrite(&cc, 4, 1, df); } }
                    fclose(df);
                }
            }
#endif
            if (s_plog) {            /* RECOMP_GPU_PASSLOG: the first vertex as the GPU receives it */
                const uint8_t *v0 = data ? data : vdirect ? vdirect : s_vpack;
                fprintf(stderr, "[PASS]   %s, stride %u, %u vertices, vertex 0:", data ? (vc_hit ? "cached" : "stored") : "packed",
                        pstride, nv);
                for (k = 0; k < na; k++) {
                    uint32_t kk;
                    fprintf(stderr, " [@%u t%04X x%d%s:", pa[k].off, (unsigned)pa[k].type, pa[k].size, pa[k].norm ? "n" : "");
                    for (kk = 0; kk < pa[k].bytes && kk < 16; kk++) fprintf(stderr, "%02X", v0[pa[k].off + kk]);
                    fprintf(stderr, "]");
                }
                fprintf(stderr, "\n");
            }
#if defined(__vita__)
            GPU_PH(GPU_PH_VUP);
            if (!s_vbo) {
                glGenBuffers(1, &s_vbo); glGenBuffers(1, &s_ibo);
                glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
                glBufferData(GL_ARRAY_BUFFER, 64, NULL, GL_STREAM_DRAW);
            }
            glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
            if (data) {
                /* The buffer object's storage is pointed straight at the
                 * cached copy (vitaGL keeps it as the vbo struct's first
                 * field and reads it when the draw is issued). The buffer
                 * stays flagged as scratch, so vitaGL never frees it. */
                glq_vbo_storage(s_vbo, data);
            } else {
                uint8_t *dst = NULL;     /* with the GL thread: a queue record the vertices go into */
                glq_vbo_begin(GL_ARRAY_BUFFER, (GLsizeiptr)bytes);
                dst = (uint8_t *)glq_vbo_dst();
                if (!dst) {
                    glBindBuffer(GL_ARRAY_BUFFER, 0);
                    return 1;
                }
                memcpy(dst, vdirect ? vdirect : s_vpack, bytes);
                glq_vbo_commit(GL_ARRAY_BUFFER);
            }
            base = NULL;                       /* offsets into the bound buffer */
            (void)dst;
#else
            base = data ? (uint8_t *)data : vdirect ? (uint8_t *)vdirect : s_vpack;   /* desktop GL: plain client arrays */
            (void)dst;
#endif
        }
#if defined(__vita__)
        GPU_PH(GPU_PH_VAO);
        {
            uint32_t key[17];
            int hit = -1, j;
            key[16] = pstride;
            memset(key, 0, 16 * sizeof key[0]);
            uint32_t vh = (2166136261u ^ pstride) * 16777619u, vi;
            for (uint32_t left = (uint32_t)v->used_inputs & 0xFFFFu; left; left &= left - 1u) {
                i = (uint32_t)__builtin_ctz(left);
                if (slot[i] < 0) continue;
                const GpuPackAttr *q = &pa[slot[i]];
                key[i] = 0x80000000u | (q->off << 12) | (((uint32_t)q->type - GL_BYTE) << 4) | ((uint32_t)q->size << 1) | (uint32_t)q->norm;
                vh = (vh ^ key[i] ^ i) * 16777619u;
            }
            /* a direct-mapped index in front of the list: hundreds of draws
             * a frame each searched up to 256 VAOs by memcmp */
            vi = (vh ^ (vh >> 15)) & (GPU_VAO_SLOTS - 1);
            j = s_vao_slot[vi] - 1;
            if (j >= 0 && j < s_nvaos && gpu_weq(s_vaos[j].key, key, sizeof key))
                hit = j;
            else
                for (j = 0; j < s_nvaos; j++)
                    if (gpu_weq(s_vaos[j].key, key, sizeof key)) { hit = j; break; }
            if (hit < 0) {
                GpuVao *e;
                if (s_nvaos < GPU_MAX_VAO)
                    e = &s_vaos[s_nvaos++];
                else {
                    e = &s_vaos[(s_gpu_draws * 7u) % GPU_MAX_VAO];
                    glDeleteVertexArrays(1, &e->vao);
                }
                memcpy(e->key, key, sizeof key);
                glGenVertexArrays(1, &e->vao);
                glBindVertexArray(e->vao);
                glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
                for (i = 0; i < 16; i++) {
                    if (slot[i] < 0) {
                        glDisableVertexAttribArray(i);
                        continue;
                    }
                    glVertexAttribPointer(i, pa[slot[i]].size, pa[slot[i]].type, pa[slot[i]].norm,
                                          (GLsizei)pstride, base + pa[slot[i]].off);
                    glEnableVertexAttribArray(i);
                }
                hit = (int)(e - s_vaos);
            } else
                glBindVertexArray(s_vaos[hit].vao);
            s_vao_slot[vi] = (int16_t)(hit + 1);   /* a reused entry fails the memcmp next time */
            /* an input the program reads but no array supplies: the
             * current-value register (SET_VERTEX_DATA*), as the NV2A does */
            for (uint32_t left = (uint32_t)v->used_inputs & 0xFFFFu; left; left &= left - 1u) {
                i = (uint32_t)__builtin_ctz(left);
                if (slot[i] < 0)
                    glVertexAttrib4fv(i, s_gpu.imm_attr[i]);
            }
        }
#else
        for (i = 0; i < 16; i++) {
            if (slot[i] < 0) {
                if ((uint32_t)v->used_inputs & (1u << i)) {
                    static int noimm = -1;
                    if (noimm < 0) noimm = getenv("RECOMP_GPU_NO_IMM") != NULL;
                    glDisableVertexAttribArray(i);
                    if (noimm) glVertexAttrib4f(i, 0, 0, 0, 0); else
                    glVertexAttrib4fv(i, s_gpu.imm_attr[i]);
                } else
                    glDisableVertexAttribArray(i);
                continue;
            }
            {
                const GpuPackAttr *q = &pa[slot[i]];
                glVertexAttribPointer(i, q->size, q->type, q->norm, (GLsizei)pstride,
                                      base + q->off);
                glEnableVertexAttribArray(i);
            }
        }
#endif
        GPU_T_ADD(t0, s_t_attr);
        {
            GPU_T_DECL(td);
            GPU_T_NOW(td);
#if defined(__vita__)
            GPU_PH(GPU_PH_IUP);
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            if (icp) {                         /* build 115: the element buffer pointed at the cached copy */
                if (!s_ibc) {
                    glGenBuffers(1, &s_ibc);
                    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibc);
                    glBufferData(GL_ELEMENT_ARRAY_BUFFER, 64, NULL, GL_STREAM_DRAW);
                } else
                    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibc);
                glq_buf_storage(s_ibc, icp);
            } else {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibo);
                glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(gn * sizeof(uint16_t)), s_gidx, GL_STREAM_DRAW);
            }
            GPU_T_ADD(td, s_t_idx);
            GPU_PH(GPU_PH_GLDRAW);
            if (s_expt_mode == 4) gpu_scissor(1, 0, 0, 1, 1);
            if (s_expt_mode != 5)
                GPU_SV_DRAW(glDrawRangeElements(mode, 0, nv - 1, (GLsizei)gn, GL_UNSIGNED_SHORT, (const void *)0));
            GPU_PROBE(glDrawRangeElements(mode, 0, nv - 1, (GLsizei)gn, GL_UNSIGNED_SHORT, (const void *)0));
            GPU_T_ADD(td, s_t_gldraw);
            glBindVertexArray(0);              /* the other paths use the default VAO */
#else
            GPU_PH(GPU_PH_GLDRAW);
            if (s_expt_mode == 4) gpu_scissor(1, 0, 0, 1, 1);
            {   /* RECOMP_GPU_PASSLOG (desktop): the fragments each logged draw made */
                static GLuint q;
                if (s_plog && !q) glGenQueries(1, &q);
                if (s_plog) glBeginQuery(GL_SAMPLES_PASSED, q);
                if (s_expt_mode != 5)
                    GPU_SV_DRAW(glDrawRangeElements(mode, 0, nv - 1, (GLsizei)gn, GL_UNSIGNED_SHORT, gidx));
                GPU_PROBE(glDrawRangeElements(mode, 0, nv - 1, (GLsizei)gn, GL_UNSIGNED_SHORT, gidx));
                if (s_plog) {
                    GLuint frags = 0;
                    glEndQuery(GL_SAMPLES_PASSED);
                    glGetQueryObjectuiv(q, GL_QUERY_RESULT, &frags);
                    fprintf(stderr, "[PASSFRAG] %u\n", frags);
                }
            }
            GPU_T_ADD(td, s_t_gldraw);
#endif
        }
    }
    }
    GPU_T_ADD(t0, s_t_draw);
    s_gpu_draws++;
    s_gpu.tris_drawn += gn / 3;
    if (s_plog && s_pdv_match > 0 && getenv("RECOMP_GPU_PASSDUMP")) {   /* RECOMP_GPU_PASSDUMP_VSH (138: both) */
        gpu_dump_rt(rt, getenv("RECOMP_GPU_PASSDUMP"));
        fprintf(stderr, "[PASS]   (dumped after it)\n");
    }
#if !defined(__vita__)
    if (s_plog && s_pdv_match < 0) {          /* RECOMP_GPU_PASSDUMP=<prefix>: the surface after each logged draw */
        static const char *pd = (const char *)-1;
        if (pd == (const char *)-1) pd = getenv("RECOMP_GPU_PASSDUMP");
        static int maxd = -2; static uint32_t dframe, dn;
        if (maxd == -2) maxd = getenv("RECOMP_GPU_PASSDUMP_MAX") ? atoi(getenv("RECOMP_GPU_PASSDUMP_MAX")) : -1;
        if (dframe != s_gpu_frame) { dframe = s_gpu_frame; dn = 0; }
        static int skipd = -2;
        if (skipd == -2) skipd = getenv("RECOMP_GPU_PASSDUMP_SKIP") ? atoi(getenv("RECOMP_GPU_PASSDUMP_SKIP")) : 0;
        if (pd && (int)dn++ >= skipd && (maxd < 0 || (int)dn <= skipd + maxd)) { gpu_dump_rt(rt, pd); fprintf(stderr, "[PASS]   (dumped %u)\n", dn - 1); }
    }
#endif
    note_drawn();
    return 1;
}

// fifastreet: whether a texture that has matched for long is to be compared with the title's memory by this draw. The samples (~200 a
// texture, nearly all cache misses) are read by the fourth core's thread, as the copies of vertices are (chk_thread): one in two frames,
// and the answer is taken two frames later, so a change is seen at most as late (3 frames) as when the draw looked itself one in four. A texture
// that no longer matches is looked at by the draws from then on, and sent again then. The videos (0x24) stay with the draw. FIFS_CHKTEX=0: as before. Down here so that the line numbers GCC's counts go by stay as they were
#if defined(__vita__)
static void chk_tex_again(const uint32_t *j, uint32_t stable) {
	GpuTex *e = &s_texs[(j[0] & 0xFFFFu) - CHK_TEX];
	if (e->tex && e->va == ((const Texture *)&j[5])->offset && e->hash == j[1] && e->stable > stable) {
		e->stable = (uint8_t)stable;
		if (!stable) {
			e->quick_ok = 0;       // (or it was only the quarter of the samples: they are taken again)
			s_chk_tex_changed++;
		}
	}
}
#endif
static int chk_tex_due(GpuTex *e, const Texture *t) {
	const uint32_t i = (uint32_t)(e - s_texs);
#if defined(__vita__)
	enum { WORDS = 5 + sizeof(Texture) / 4 };
	static int on = -1;
	if (__builtin_expect(on < 0, 0)) {
		const char *s = getenv("FIFS_CHKTEX");
		on = !(s && s[0] == '0');
	}
	if (on && s_chk_on > 0 && e->stable >= 32 && e->quick_ok && !e->hd_wait) {
		ChkList *l = &s_chk[s_chk_fill];
		if ((s_gpu_frame + i) & 1u)
			return 0;
		if (l->n + WORDS <= CHK_WORDS) {
			uint32_t *j = &l->w[l->n];
			const int quick = g_fifs_draw && ((s_gpu_frame >> 2) & 3u) && !(e->fmt == 0x0B && g_fifs_text_hash);
			l->n += WORDS;
			j[0] = (CHK_TEX + i) | (uint32_t)WORDS << 16;
			j[1] = e->hash;
			j[2] = quick ? e->quick : e->hash;
			j[3] = 4;
			j[4] = quick ? 4 : 1;
			memcpy(&j[5], t, sizeof *t);
			e->checked_frame = s_gpu_frame;
			return 0;
		}
	}
#endif
	return ((s_gpu_frame + i) & 3u) == 0;
}

// fifastreet: every vertex shader left 29 floats for each vertex -- two colours, the fog and four texture coordinates of four --
// and most fragment shaders read five to eight of them. The chip writes all of them to its parameter buffer, vertex by vertex, and
// reads them again tile by tile. The fragment shader is written first and looked through: what it does not read is not declared, and
// each vertex shader is made to leave just that. 3 bits each, the floats kept: v_d0, v_d1, v_fog, v_t0..v_t3. FIFS_VTRIM=0: as before
#define VS_NEED_SET (1u << 31)          // (so that "nothing" is not "not known yet")
#define VS_NEED_ALL (VS_NEED_SET | 4u | 4u << 3 | 1u << 6 | 4u << 9 | 4u << 12 | 4u << 15 | 4u << 18)
static const char *const k_vary[7] = { "v_d0", "v_d1", "v_fog", "v_t0", "v_t1", "v_t2", "v_t3" };
static int gpu_trim_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("FIFS_VTRIM"); on = !(e && e[0] == '0'); }
    return on && s_dbg_period <= 0;
}
// The first `from` becomes `to`
static void sb_swap(Sb *b, const char *from, const char *to)
{
    char *at = strstr(b->p, from), *rest;
    if (!at) { fprintf(stderr, "[GPU] shader trim: no \"%s\"\n", from); return; }
    rest = strdup(at + strlen(from));
    b->n = (size_t)(at - b->p); *at = 0;
    sb_add(b, "%s%s", to, rest);
    free(rest);
}
static uint32_t gpu_trim_reads(Sb *b)
{
    uint32_t need = VS_NEED_SET;
    int i;
    if (!gpu_trim_on() || !strstr(b->p, "  R3 = vec4(u_fogc.rgb, ")) return VS_NEED_ALL;
    for (i = 0; i < 7; i++) {
        const char *head = strstr(b->p, "  R3 = vec4(u_fogc.rgb, "), *body = strchr(head, '\n'), *q;
        char k[12], from[48], to[64];
        uint32_t c = strstr(body, k_vary[i]) ? 4 : 0;
        if (i == 2) {
            if (!strncmp(body - 8, " v_fog);", 8)) need |= 1u << 6;
            else sb_swap(b, " varying float v_fog;", "");
            continue;
        }
        if (i < 2) {            // the colours, read through R4 and R5
            snprintf(k, sizeof k, "R%d.", 4 + i);
            if (!c && strstr(body, k)) c = 3;
            snprintf(k, sizeof k, "R%d.a", 4 + i);
            if (strstr(body, k)) c = 4;
            snprintf(from, sizeof from, "R%d=%s", 4 + i, k_vary[i]);
            if (!strstr(b->p, from)) c = 0;                     // (a constant in its place)
            else if (c < 4) { snprintf(to, sizeof to, c ? "R%d=vec4(%s,1.0)" : "R%d=vec4(0.0,0.0,0.0,1.0)", 4 + i, k_vary[i]); sb_swap(b, from, to); }
            snprintf(from, sizeof from, "varying vec4 %s;", k_vary[i]);
        } else {
            if (c) {            // only as v_tN.xy?
                c = 2;
                for (q = strstr(body, k_vary[i]); q; q = strstr(q + 4, k_vary[i])) if (strncmp(q + 4, ".xy", 3)) c = 4;
            }
            snprintf(k, sizeof k, "tc[%d]", i - 3);
            if (strstr(body, k)) c = 4;
            if (c < 4) {
                snprintf(from, sizeof from, "%s=%s;", k, k_vary[i]);
                snprintf(to, sizeof to, c ? "%s=fvec4(%s,0.0,1.0);" : "%s=fvec4(0.0,0.0,0.0,1.0);", k, k_vary[i]);
                sb_swap(b, from, to);
            }
            snprintf(from, sizeof from, "varying fvec4 %s;", k_vary[i]);
        }
        to[0] = 0;
        if (c) snprintf(to, sizeof to, i < 2 ? "varying vec3 %s;" : "varying fvec2 %s;", k_vary[i]);
        if (c < 4) sb_swap(b, from, to);
        need |= c << (3 * i);
    }
    return need;
}
// The vertex shader `src` with the outputs of `need` only
static GLuint gpu_trim_vs(const char *src, uint32_t need, int *job)
{
    Sb b = {0};
    GLuint s;
    int i;
    sb_add(&b, "%s", src);
    for (i = 0; i < 7; i++) {
        const uint32_t c = (need >> (3 * i)) & 7u;
        char from[32], to[32], *at, *end;
        if (c == (i == 2 ? 1u : 4u)) continue;
        snprintf(from, sizeof from, "varying %s %s;", i == 2 ? "float" : "vec4", k_vary[i]);
        to[0] = 0;
        if (c) snprintf(to, sizeof to, "varying vec%u %s;", (unsigned)c, k_vary[i]);
        sb_swap(&b, from, to);
        snprintf(from, sizeof from, "%s = ", k_vary[i]);
        if (!(at = strstr(b.p, from)) || !(end = strchr(at, ';'))) continue;
        {   // "v_x = <e>;" goes, or becomes "v_x = (<e>).xy;"
            const size_t fl = strlen(from), el = (size_t)(end - at) - fl;
            char *e = (char *)malloc(el + 1), *rest = strdup(end + 1);
            memcpy(e, at + fl, el); e[el] = 0;
            b.n = (size_t)(at - b.p); *at = 0;
            if (c) sb_add(&b, "%s(%s).%s;", from, e, c == 2 ? "xy" : "xyz");
            sb_add(&b, "%s", rest);
            free(e); free(rest);
        }
    }
    s = job ? gpu_compile_or_queue(GL_VERTEX_SHADER, b.p, job) : pw_compile(GL_VERTEX_SHADER, b.p);
    free(b.p);
    return s;
}

static GLuint gpu_trim_fs(Sb *b, GpuProg *p)
{
    p->need = gpu_trim_reads(b);
    return gpu_compile_or_queue(GL_FRAGMENT_SHADER, b->p, &p->fs_job);
}
// The vertex shader of the batches transformed here, for this fragment shader
static GLuint gpu_trim_kvs(GpuProg *p)
{
    static struct { uint32_t need; GLuint vs; } kvs[16];
    int k = 0;
    while (k < 15 && kvs[k].need && kvs[k].need != p->need) k++;
    if (kvs[k].need != p->need) { kvs[k].need = p->need; kvs[k].vs = gpu_trim_vs(k_vs, p->need, NULL); }
    return kvs[k].vs;
}
// Some things are drawn twice, the second time only where the depth is the same (Barra's floor), and with another fragment shader.
// Two trimmed vertex shaders compiled apart could round the position differently: so what the program does write stays, read or not,
// and both get the same one. FIFS_VSAME=0: only what is read
static int gpu_vsame(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("FIFS_VSAME"); on = !(e && e[0] == '0'); }
    return on;
}
static uint32_t gpu_vs_writes(const char *src, uint32_t need)
{
    static const char *const out[7] = { "oD0", "oD1", "oFog", "oT0", "oT1", "oT2", "oT3" };
    int i;
    for (i = 0; i < 7; i++) {
        char a[16], b[16];
        if (i == 2 || (need >> (3 * i) & 7u)) continue;
        snprintf(a, sizeof a, "    %s.", out[i]); snprintf(b, sizeof b, "  %s = ", out[i]);
        if (strstr(src, a) || strstr(src, b)) need |= (i == 0 ? 4u : i == 1 ? 3u : 2u) << (3 * i);
    }
    return need;
}
// The vertex shader with the outputs this fragment shader reads
static void gpu_vsh_pick(GpuVsh *v, uint32_t need)
{
    int i;
    if (gpu_vsame()) need = gpu_vs_writes(v->src, need);
    if (v->need == need) return;
    for (i = 0; i < v->nvars; i++)
        if (v->vars[i].need == v->need) { v->vars[i].vs = v->vs; v->vars[i].job = v->vs_job; }
    for (i = 0; i < v->nvars && v->vars[i].need != need; i++) ;
    if (i == v->nvars) {
        if (i == 8) i = 7; else v->nvars++;                  // (the pairs already linked do not need it any more)
        v->vars[i].need = need; v->vars[i].job = 0;
        snprintf(s_dump_tag, sizeof s_dump_tag, "%08X_%X", v->hash, need & ~VS_NEED_SET);
        v->vars[i].vs = gpu_trim_vs(v->src, need, &v->vars[i].job);
    }
    v->need = need; v->vs = v->vars[i].vs; v->vs_job = v->vars[i].job;
}

// For a pair that is new: its vertex shader, waited for if it is still compiling (gpu_shc_ready has usually seen to it before)
static GLuint gpu_vs_for(GpuVsh *v, GpuProg *f)
{
    if (v->src && v->need != f->need) gpu_vsh_pick(v, f->need);
    if (v->vs_job > 0) v->vs = shc_take(GL_VERTEX_SHADER, &v->vs_job, 1);
    return v->vs;
}

// fifastreet: Direct3D ends every vertex program with the viewport: oPos.xyz = oPos.xyz * c58 * (1 / oPos.w) + c59. The chip wants
// the position before the divide, so the end of ours took that out again: some ten instructions a vertex, a reciprocal among them,
// that come to a product and a sum. The slots of those two instructions, when the program ends that way. FIFS_VSPOS=0: as before
static int vsh_viewport_end(uint32_t start, uint32_t *pmul, uint32_t *pmad)
{
    static int on = -1;
    uint32_t s, mul = 0, mad = 0, end = 0, rcc = 0xFF;
    int w, nmul = 0, nmad = 0;
    if (on < 0) { const char *e = getenv("FIFS_VSPOS"); on = !(e && e[0] == '0'); }
    if (!on || s_dbg_period > 0) return 0;
#define F(dw, lo, n) vfield(ins, dw, lo, n)
    for (s = start; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = nv2a_vsh_slot(s);
        const uint32_t mac = F(1, 21, 4), ilu = F(1, 25, 3), con = F(1, 13, 8), rel = F(3, 1, 1);
        const uint32_t out = F(3, 11, 1) && !F(3, 3, 8) ? F(3, 12, 4) : 0;                                  // to oPos as an output
        const uint32_t pm = (mac && F(3, 20, 4) == 12 ? F(3, 24, 4) : 0) | (F(3, 2, 1) ? 0 : out);         // its components written by the MAC
        const uint32_t pi = (ilu && !mac && F(3, 20, 4) == 12 ? F(3, 16, 4) : 0) | (F(3, 2, 1) ? out : 0);  // and by the ILU
        const uint32_t to = ilu ? mac ? 1u : F(3, 20, 4) : 0xFFu;                                           // the ILU's register
        const int pa = F(2, 26, 2) == 1 && F(2, 28, 4) == 12 && !F(1, 8, 1) && F(1, 2, 6) == 0x06u;        // A is oPos.xyz_
        if (mac == 2 && pm == 0xE && !pi && pa && !nmul && F(2, 11, 2) == 3 && con == 58 && !rel && !F(2, 25, 1) && F(2, 19, 6) == 0x06u) {
            nmul++; mul = s;
        } else if (mac == 4 && pm == 0xE && !pi && !ilu && pa && nmul && rcc != 0xFF && F(3, 28, 2) == 3 && con == 59 && !rel && !F(2, 10, 1)
                   && F(2, 4, 6) == 0x06u && F(2, 11, 2) == 1 && F(2, 13, 4) == rcc && !F(2, 25, 1) && F(2, 17, 8) == 0) {
            nmad++; mad = s;
        } else {
            if (nmul && (pm | pi)) return 0;
            if (nmul)           // the position, read half way?
                for (w = 0; w < 3; w++)
                    if ((vsh_reads(ins) >> w & 1u) && vsh_src_mux(ins, w) == 1
                        && (w == 0 ? F(2, 28, 4) : w == 1 ? F(2, 13, 4) : F(2, 0, 2) << 2 | F(3, 30, 2)) == 12 && !(w == 2 && ilu == 3 && mac != 3 && mac != 4))
                        return 0;
            // another value for the reciprocal's register, or another w after it
            if (rcc != 0xFF && ((mac && mac != 13 && F(3, 20, 4) == rcc && (F(3, 24, 4) & 8u)) || (to == rcc && (F(3, 16, 4) & 8u)) || ((pm | pi) & 1u))) return 0;
        }
        // 1 / oPos.w to the x of a register
        if (ilu == 3 && F(3, 28, 2) == 1 && (F(2, 0, 2) << 2 | F(3, 30, 2)) == 12 && F(2, 2, 8) == 0xFFu && !F(2, 10, 1) && (F(3, 16, 4) & 8u) && !((pm | pi) & 1u))
            rcc = to;
        end = s;
        if (F(3, 0, 1)) break;
    }
#undef F
    if (nmul != 1 || nmad != 1 || (mad != end && !gpu_vsame())) return 0;     // (what follows it neither reads nor writes the position)
    *pmul = mul; *pmad = mad;
    return 1;
}

static void vsh_end_text(Sb *b)
{
    sb_add(b, "  vec3 vps = vec3(u_vp.xy, u_vp.z*2.0); vec3 vpm = c[%d].xyz*vps; vec3 vpa = c[%d].xyz*vps - vec3(1.0);\n"
              "  gl_Position = vec4(oPos.xyz*vpm + vpa*oPos.w, oPos.w);\n",
           s_vsh_cfull ? 58 : s_vsh_cmap[58], s_vsh_cfull ? 59 : s_vsh_cmap[59]);
}

// fifastreet: the players' three programs -- one bone, four lights, a power for each -- are two thirds of a match's vertices, and
// each power is a logarithm and an exponential. The powers the title gives are whole, 1 to 6: a few products, for the four lights
// at once. When they are not (gpu_vsh_lit), the program as it is. The constants, K = 164 or 140: K-8 the view, K-4 the world,
// K (0,1,2,3), K+1 the ambient, K+2 the powers, K+3 the directions, K+7 the colours, K+11 what one of them adds to the texture's
// coordinates. FIFS_VSLIT=0: as before
// s_vsh_lit_k: K when the program loaded is one of them, else 0; +1000: the one with K+11. VSH_LIT, in fog_key: the short form
static uint32_t vsh_lit_find(uint32_t start)
{
    static int on = -1;
    uint32_t s, lo = 192, h = 2166136261u, n = 0;
    int w, pass;
    if (on < 0) { const char *e = getenv("FIFS_VSLIT"); on = e ? atoi(e) : 1; }     // (2: with a line for each program)
    if (!on || s_dbg_period > 0) return 0;
    for (pass = 0; pass < 2; pass++)
        for (s = start, n = 1; s < NV2A_VSH_SLOTS; s++, n++) {
            const uint32_t *ins = nv2a_vsh_slot(s);
            const unsigned rd = vsh_reads(ins);
            uint32_t con = vfield(ins, 1, 13, 8), k;
            int c = 0;
            for (w = 0; w < 3; w++) if ((rd >> w & 1u) && vsh_src_mux(ins, w) == 3) c = 1;
            c = c && !vfield(ins, 3, 1, 1) && con != 58 && con != 59;
            if (!pass) { if (c && con < lo) lo = con; }
            else                        // what it does, wherever its constants are
                for (w = 0; w < 4; w++) {
                    k = w == 1 ? (ins[1] & ~(0xFFu << 13)) | (c ? con - lo + 128u : con) << 13 : ins[w];
                    h = (h ^ k) * 16777619u;
                }
            if (vfield(ins, 3, 0, 1)) break;
        }
    if (on == 2) fprintf(stderr, "[VSLIT] program of %u instructions, constants from %u: %08X\n", n, lo, h);
    if (h == 0x9374681Cu && lo + 18 < 192) return lo + 8;
    if (h == 0x56AEB189u && lo + 19 < 192) return lo + 8 + 1000;
    return 0;
}
// Are this draw's powers whole numbers, 1 to 7, and the numbers in K the usual ones?
static uint32_t gpu_vsh_lit(uint32_t gen, uint32_t start)
{
    static uint32_t seen = 0xFFFFFFFFu, at;
    const float *c;
    int i;
    if (gen != seen || start != at) { seen = gen; at = start; s_vsh_lit_k = vsh_lit_find(start); }
    if (!s_vsh_lit_k) return 0;
    c = nv2a_vsh_constants() + (s_vsh_lit_k % 1000u) * 4;
    if (c[0] != 0.0f || c[1] != 1.0f) return 0;
    for (i = 8; i < 12; i++) if (!(c[i] > 0.99999f && c[i] < 7.00001f && fabsf(c[i] - (float)(int)(c[i] + 0.5f)) < 0.00001f)) return 0;
    return VSH_LIT;
}
static void vsh_lit_body(Sb *b, uint32_t k)
{
    const int off = k >= 1000u;
    k %= 1000u;
    sb_add(b, "  areg = int(clamp(floor(V4.x+96.0+0.001), 0.0, 189.0));\n"
              "  vec4 b0 = c[areg], b1 = c[areg + 1], b2 = c[areg + 2];\n"
              "  R2 = vec4(dot(V0,b0), dot(V0,b1), dot(V0,b2), 1.0);\n"
              "  vec3 n = vec3(dot(V3.xyz,b0.xyz), dot(V3.xyz,b1.xyz), dot(V3.xyz,b2.xyz));\n"
              "  oPos = vec4(dot(R2,c[%u]), dot(R2,c[%u]), dot(R2,c[%u]), dot(R2,c[%u]));\n", k - 8, k - 7, k - 6, k - 5);
    sb_add(b, "  n = vec3(dot(n,c[%u].xyz), dot(n,c[%u].xyz), dot(n,c[%u].xyz));\n"
              "  n = n*inversesqrt(dot(n,n));\n", k - 4, k - 3, k - 2);
    sb_add(b, "  vec4 l = max(vec4(dot(n,c[%u].xyz), dot(n,c[%u].xyz), dot(n,c[%u].xyz), dot(n,c[%u].xyz)), vec4(0.0));\n",
           k + 3, k + 4, k + 5, k + 6);
    // to a whole power, by its bits: p1, p2 and p4 are 0 or 1, the same for the whole draw
    sb_add(b, "  vec4 pw = floor(c[%u]+vec4(0.5)); vec4 p4 = step(vec4(3.5), pw); pw = pw-p4*4.0; vec4 p2 = step(vec4(1.5), pw); vec4 p1 = pw-p2*2.0;\n"
              "  vec4 n1 = vec4(1.0)-p1; vec4 n2 = vec4(1.0)-p2; vec4 n4 = vec4(1.0)-p4; vec4 q = l*l;\n"
              "  l = (l*p1 + n1)*(q*p2 + n2)*(q*q*p4 + n4);\n", k + 2);
    sb_add(b, "  oD0 = c[%u]*l.x + c[%u]*l.y + c[%u]*l.z + c[%u]*l.w + c[%u];\n"
              "  oD1.xyz = oD0.www;\n", k + 7, k + 8, k + 9, k + 10, k + 1);
    if (off) sb_add(b, "  oT0 = V1 + c[%u];\n", k + 11);
    else sb_add(b, "  oT0 = V1;\n");
}

static void vsh_lit_text(Sb *b, size_t at, int vend)
{
    b->n = at; b->p[at] = 0;
    vsh_lit_body(b, s_vsh_lit_k);
    if (!vend) sb_add(b, "  R1.x = 1.0/oPos.w; oPos.xyz = oPos.xyz*c[58].xyz*R1.x + c[59].xyz;\n");
}

// Most programs end with "the alpha is this constant", and in a match the constant is 1: written as 1 the opaque ones go from three
// instructions a pixel to two. The stages whose first constant is read for its alpha and has it at 255. Two cases a program, 1 or not,
// whatever the values of a fade; and both are made at once, so that the other is there when it is asked for. While this one is still
// compiling, the general one draws. FIFS_ALPHA1=0: always the general one
static uint32_t ln_ones(const Nv2aCombiner *rc)
{
    const uint32_t flags = rc->control >> 8;
    uint32_t n = rc->control & 0xFF, m = 0, s;
    if (n > 8) n = 8;
    for (s = 0; s < n; s++) {
        const uint32_t c = rc->color_icw[s], a = rc->alpha_icw[s];
        int i;
        for (i = 0; i < 32; i += 8)
            if ((c >> i & 0x1F) == 0x11 || (a >> i & 0x1F) == 0x11) m |= 1u << s;
        if ((m >> s & 1) && rc->factor0[(flags & 0x010) ? s : 0] >> 24 != 0xFF) return 0;       // (all of them, or the general one)
    }
    return m && gpu_lean_ok(rc) ? m : 0;
}
static GpuProg *gpu_prog_a1(int use_rc, int cube_mask)
{
    static int on = -1;
    const int made = s_nprogs;
    GpuProg *p;
    if (on < 0) { const char *e = getenv("FIFS_ALPHA1"); on = !(e && e[0] == '0'); }
    s_a1 = on && use_rc ? ln_ones(&s_gpu.rc) : 0;
    p = gpu_prog_for(use_rc, cube_mask);
    if (s_a1) {
        s_a1 = 0;
        if (p->fs_job) p->fs = shc_take(GL_FRAGMENT_SHADER, &p->fs_job, 0);
        if (p->fs_job || s_nprogs != made) {
            GpuProg *q = gpu_prog_for(use_rc, cube_mask);
            if (p->fs_job) p = q;
        }
    }
    return p;
}

// fifastreet: the pairs of shaders a match draws with, linked while its stadium loads. An effect that comes up for the first time
// had its two shaders read from the cache and linked there and then: 4 to 7 ms, a late frame. Every pair linked once a stadium has
// been opened goes on a list (ux0:data/fifastreet/pairs.lst, one for all the stadiums, last used first), and the next runs link
// the whole list behind the loading screen, PW_FRAME_US a frame and FIFS_PAIRS_MS (1000) in all. A shader goes by the hash of its
// source as gpu_compile takes it, so each trimmed form and each form of a combiner is its own; what the list holds is hashes, and
// one whose shader is not in vitaGL's cache is left out: nothing is compiled here. No list, or one that is not whole: as before.
// FIFS_PAIRS=0: off
#define PW_MAX 512
#define PW_SHADERS 1024
#define PW_VERSION 1u
#define PW_FRAME_US 400000u       // (a loading screen gives only three or four frames, and each pair is about 37 ms on the console)
#define PW_DRAWS 150u           /* a frame with more is the match's own */
#define PW_IDLE 30u             /* runs with a match that did not use it, and it goes */
typedef struct { uint64_t v, f, cv, cf; uint32_t idle, zero; } PwRec;                         // as in the file: hashes of the sources and of their Cg
typedef struct { uint32_t magic, version, n, size; uint64_t sum; } PwHead;                    // "FS2P"
typedef struct { uint64_t src, cg; GLuint id; int vs; } PwShader;
static PwRec s_pw[PW_MAX];
static struct { GLuint prog, vs, fs; GpuLocs *l; uint8_t state; } s_pw_at[PW_MAX];            // state: 0 not looked at, 1 linked here, 2 in use, 3 cannot be
static PwShader s_pw_sh[PW_SHADERS];
static int s_pw_n, s_pw_nsh, s_pw_taken = -1, s_pw_read, s_pw_dirty;
static uint64_t s_pw_cg;                 // the Cg of the shader about to be made
static char s_pw_name[16], s_pw_ask[16];
static volatile int s_pw_asked;
static uint32_t s_pw_t0, s_pw_new_at, s_pw_got, s_pw_late, s_pw_new;
static struct { void *data; size_t n; } s_pw_out;
static volatile int s_pw_out_ready;

static int pw_on(void)
{
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("FIFS_PAIRS");
		on = !(e && e[0] == '0') && !getenv("RECOMP_SHC_FORCE");
#if !defined(__vita__)
		on = on && getenv("FIFS_PAIRS_FILE");
#endif
	}
	return on;
}
static const char *pw_path(void)
{
	const char *e = getenv("FIFS_PAIRS_FILE");
	return e ? e : "ux0:data/fifastreet/pairs.lst";
}
static uint64_t pw_hash(const void *p, size_t n)
{
#if defined(__vita__)
	return VITAGL_XXH3_64bits(p, n);
#else
	const uint8_t *b = (const uint8_t *)p;
	uint64_t h = 14695981039346656037ull;
	while (n--) h = (h ^ *b++) * 1099511628211ull;
	return h;
#endif
}
static void pw_cg(const char *cg) { s_pw_cg = pw_on() && cg ? pw_hash(cg, strlen(cg)) : 0; }

// A shader made anywhere: its source's hash beside its name
static void pw_seen(GLenum type, const char *src, GLuint id)
{
	const uint64_t cg = s_pw_cg;
	PwShader *s;
	s_pw_cg = 0;
	if (!pw_on() || !id || s_pw_nsh == PW_SHADERS) return;
	s = &s_pw_sh[s_pw_nsh++];
	s->src = pw_hash(src, strlen(src)); s->cg = cg; s->id = id; s->vs = type == GL_VERTEX_SHADER;
#if !defined(__vita__)
	{   // the PC has no cache of shaders: their sources in a folder beside the list stand for it
		char path[512];
		FILE *f;
		s->cg = s->src;
		if (s_pw_nsh == 1) { snprintf(path, sizeof(path), "%s.d", pw_path()); mkdir(path, 0777); }
		snprintf(path, sizeof(path), "%s.d/%c%016llX", pw_path(), s->vs ? 'v' : 'f', (unsigned long long)s->src);
		if (access(path, F_OK) && (f = fopen(path, "w"))) { fputs(src, f); fclose(f); }
	}
#endif
}
static const PwShader *pw_shader_of(uint64_t src, int vs)
{
	int i;
	for (i = 0; i < s_pw_nsh; i++)
		if (s_pw_sh[i].src == src && s_pw_sh[i].vs == vs) return &s_pw_sh[i];
	return NULL;
}
static GLuint pw_shader(GLenum type, const char *src)
{
	const PwShader *s = pw_on() ? pw_shader_of(pw_hash(src, strlen(src)), type == GL_VERTEX_SHADER) : NULL;
	return s ? s->id : 0;
}
static GLuint pw_compile(GLenum type, const char *src)
{
	GLuint s = pw_shader(type, src);
	if (s) return s;
#if defined(__vita__)
	if (pw_on()) {
		char *cg = gpu_glsl_to_cg_p(src, type == GL_VERTEX_SHADER, shc_half(type, src));
		pw_cg(cg);          // (pw_seen takes it)
		free(cg);
	}
#endif
	return gpu_compile(type, src);
}

// A shader from the cache, or 0
static GLuint pw_from_cache(uint64_t src, uint64_t cg, int vs)
{
	const PwShader *have = pw_shader_of(src, vs);
	char path[512], *b;
	GLuint s = 0;
	GLint ok = 0;
	long n;
	FILE *f;
	if (have) return have->id;
	if (s_pw_nsh == PW_SHADERS) return 0;
#if defined(__vita__)
	snprintf(path, sizeof(path), "%s/%s/%02X/%llX.gxp", vgl_shader_cache_path, vs ? "v" : "f", (unsigned)(cg >> 56), (unsigned long long)cg);
#else
	snprintf(path, sizeof(path), "%s.d/%c%016llX", pw_path(), vs ? 'v' : 'f', (unsigned long long)cg);
#endif
	if (!(f = fopen(path, "rb"))) return 0;
	fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
	b = n > 0 && n < 1 << 20 ? (char *)malloc((size_t)n + 1) : NULL;
	if (b && fread(b, 1, (size_t)n, f) == (size_t)n) {
		b[n] = 0;
#if defined(__vita__)
		{   // vitaGL's form: how many matrices, their indices, the program
			uint32_t nmat;
			memcpy(&nmat, b, 4);
			if (nmat <= 16 && (long)(4 + 4 * nmat + 64) < n && !memcmp(b + 4 + 4 * nmat, "GXP", 4)) {
				s = glCreateShader(vs ? GL_CG_VERTEX_SHADER_EXT : GL_CG_FRAGMENT_SHADER_EXT);
				glShaderBinary(1, &s, 0, b, (GLsizei)n);
				glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
			}
		}
#else
		if (pw_hash(b, (size_t)n) == src) { s = gpu_compile_body(vs ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER, b); ok = 1; }
#endif
	}
	free(b);
	fclose(f);
	if (!ok) return 0;
	s_pw_sh[s_pw_nsh].src = src; s_pw_sh[s_pw_nsh].cg = cg; s_pw_sh[s_pw_nsh].id = s; s_pw_sh[s_pw_nsh++].vs = vs;
	return s;
}

static int pw_find(uint64_t v, uint64_t f)
{
	int i;
	for (i = 0; i < s_pw_n; i++)
		if (s_pw[i].v == v && s_pw[i].f == f) return i;
	return -1;
}

// In place of gpu_link and gpu_get_locs for a pair the game draws with: the one made ready, or a new one, which goes on the list
static GLuint pw_link(GLuint vs, GLuint fs)
{
	const PwShader *v = NULL, *f = NULL;
	int i;
	s_pw_taken = -1;
	if (!pw_on()) return gpu_link(vs, fs);
	for (i = 0; i < s_pw_nsh; i++) {
		if (s_pw_sh[i].vs && s_pw_sh[i].id == vs) v = &s_pw_sh[i];
		if (!s_pw_sh[i].vs && s_pw_sh[i].id == fs) f = &s_pw_sh[i];
	}
	i = v && f ? pw_find(v->src, f->src) : -1;
	if (i >= 0) {
		s_pw[i].idle = 0;
		if (s_pw_at[i].state == 1 && s_pw_at[i].vs == vs && s_pw_at[i].fs == fs) {
			s_pw_at[i].state = 2;
			s_pw_taken = i;
			s_pw_got++;
			return s_pw_at[i].prog;
		}
		if (s_pw_at[i].state != 1) s_pw_at[i].state = 2;
	} else if (v && f && v->cg && f->cg && s_pw_name[0] && s_pw_n < PW_MAX) {
		PwRec *r = &s_pw[s_pw_n];
		r->v = v->src; r->f = f->src; r->cv = v->cg; r->cf = f->cg;
		r->idle = r->zero = 0;
		s_pw_at[s_pw_n++].state = 2;
		s_pw_dirty = 1;
		s_pw_new_at = s_gpu_frame;
		s_pw_new++;
	}
	if (s_pw_name[0]) s_pw_late++;
	return gpu_link(vs, fs);
}
static void pw_locs(GLuint prog, GpuLocs *l)
{
	if (s_pw_taken < 0) { gpu_get_locs(prog, l); return; }
	*l = *s_pw_at[s_pw_taken].l;
	free(s_pw_at[s_pw_taken].l);
	s_pw_at[s_pw_taken].l = NULL;
	s_pw_taken = -1;
}

static void pw_load(void)
{
	PwHead h;
	FILE *f = fopen(pw_path(), "rb");
	int i;
	s_pw_read = 1;
	if (!f) { fprintf(stderr, "[PAIRS] no list yet (%s)\n", pw_path()); return; }
	if (fread(&h, sizeof(h), 1, f) == 1 && h.magic == 0x50325346u && h.version == PW_VERSION && h.size == sizeof(PwRec) && h.n <= PW_MAX
	    && fread(s_pw, sizeof(PwRec), h.n, f) == h.n && fgetc(f) == EOF && pw_hash(s_pw, h.n * sizeof(PwRec)) == h.sum) {
		s_pw_n = (int)h.n;
		for (i = 0; i < s_pw_n; i++) s_pw[i].idle++;
	} else
		fprintf(stderr, "[PAIRS] the list is not whole, or of another version: a new one\n");
	fclose(f);
}

// The list as a file in memory, for the compiler thread to write (pw_write)
static void pw_save(void)
{
	PwHead h = { 0x50325346u, PW_VERSION, 0, sizeof(PwRec), 0 };
	PwRec *r;
	uint8_t *b;
	uint32_t idle;
	int i;
	if (__atomic_load_n(&s_pw_out_ready, __ATOMIC_ACQUIRE) || !(b = (uint8_t *)malloc(sizeof(h) + (size_t)s_pw_n * sizeof(PwRec)))) return;
	r = (PwRec *)(b + sizeof(h));
	for (idle = 0; idle < PW_IDLE; idle++)              // last used first
		for (i = 0; i < s_pw_n; i++)
			if (s_pw[i].idle == idle) r[h.n++] = s_pw[i];
	h.sum = pw_hash(r, h.n * sizeof(PwRec));
	memcpy(b, &h, sizeof(h));
	s_pw_dirty = 0;
	s_pw_out.data = b;
	s_pw_out.n = sizeof(h) + h.n * sizeof(PwRec);
	__atomic_store_n(&s_pw_out_ready, 1, __ATOMIC_RELEASE);
#if defined(__vita__)
	if (s_shc_up) shc_kick();
#else
	pw_write();
#endif
}
static int pw_write(void)
{
	char tmp[300];
	FILE *f;
	int ok = 0;
	if (!__atomic_load_n(&s_pw_out_ready, __ATOMIC_ACQUIRE)) return 0;
	snprintf(tmp, sizeof(tmp), "%s.new", pw_path());
	if ((f = fopen(tmp, "wb"))) {
		ok = fwrite(s_pw_out.data, 1, s_pw_out.n, f) == s_pw_out.n;
		ok &= !fclose(f);
		if (ok) { remove(pw_path()); ok = !rename(tmp, pw_path()); }
	}
	if (!ok) fprintf(stderr, "[PAIRS] could not write %s\n", pw_path());
	free(s_pw_out.data);
	__atomic_store_n(&s_pw_out_ready, 0, __ATOMIC_RELEASE);
	return 1;
}

// The title opens a stadium (another thread)
static void pw_ask(const char *name)
{
	if (__atomic_load_n(&s_pw_asked, __ATOMIC_ACQUIRE)) return;
	snprintf(s_pw_ask, sizeof(s_pw_ask), "%s", name);
	__atomic_store_n(&s_pw_asked, 1, __ATOMIC_RELEASE);
}

// Once a frame
static void pw_step(void)
{
	static uint32_t draws, begun, frames, us, made, there, missing;
	static int phase, at;           // 0 nothing to do, 1 waiting for the frames of the loading screen, 2 linking
	static uint32_t cap;
	const uint32_t drawn = s_gpu_draws - draws;
	uint64_t t0;
	draws = s_gpu_draws;
	if (!pw_on()) return;
	if (__atomic_load_n(&s_pw_asked, __ATOMIC_ACQUIRE)) {
		// (it opens it four times in a row)
		if (strcmp(s_pw_name, s_pw_ask) || s_gpu_frame - begun > 600) {
			if (!cap) { const char *e = getenv("FIFS_PAIRS_MS"); cap = (e ? (uint32_t)atoi(e) : 1600u) * 1000u + 1u; }
			if (!s_pw_read) pw_load();
			else if (s_pw_dirty) pw_save();
			snprintf(s_pw_name, sizeof(s_pw_name), "%s", s_pw_ask);
			begun = s_gpu_frame;
			phase = 1;
			at = 0;
			frames = us = made = there = missing = 0;
			s_pw_got = s_pw_late = s_pw_new = 0;
		}
		__atomic_store_n(&s_pw_asked, 0, __ATOMIC_RELEASE);
	}
	if (phase == 1) {
		if (drawn < PW_DRAWS) phase = 2;
		else if (s_gpu_frame - begun > 120) phase = 3;
	}
	if (phase == 2) {
		t0 = gpu_now_us();
		if (drawn < PW_DRAWS && at < s_pw_n && us < cap) frames++;
		while (drawn < PW_DRAWS && at < s_pw_n && us < cap && gpu_now_us() - t0 < PW_FRAME_US) {
			const uint64_t t1 = gpu_now_us();
			const int i = at++;
			if (s_pw_at[i].state) { there++; continue; }
			s_pw_at[i].state = 3;
			s_pw_at[i].vs = pw_from_cache(s_pw[i].v, s_pw[i].cv, 1);
			s_pw_at[i].fs = s_pw_at[i].vs ? pw_from_cache(s_pw[i].f, s_pw[i].cf, 0) : 0;
			if (s_pw_at[i].fs && (s_pw_at[i].l = (GpuLocs *)calloc(1, sizeof(GpuLocs)))) {
				s_pw_at[i].prog = gpu_link(s_pw_at[i].vs, s_pw_at[i].fs);
				gpu_get_locs(s_pw_at[i].prog, s_pw_at[i].l);
				s_pw_at[i].state = 1;
				made++;
			} else
				missing++;
			us += (uint32_t)(gpu_now_us() - t1);
		}
		if (drawn >= PW_DRAWS || at >= s_pw_n || us >= cap) phase = 3;
	}
	if (phase == 3) {
		phase = 4;
		fprintf(stderr, "[PAIRS] %s: %u pairs of shaders linked ahead in %u ms (%u frames); %u were there, %u not in the cache, %d left; %d on the list\n",
				s_pw_name, made, us / 1000, frames, there, missing, s_pw_n - at, s_pw_n);
	}
	// Ten seconds after the last new one, and a minute into the match
	if (s_pw_dirty && s_gpu_frame - s_pw_new_at > 600) pw_save();
	if (phase == 4 && s_gpu_frame - begun > 3600) {
		phase = 0;
		fprintf(stderr, "[PAIRS] %s: %u of the pairs linked ahead used so far, %u linked when drawn (%u new to the list)\n", s_pw_name, s_pw_got, s_pw_late, s_pw_new);
		if (s_pw_got || s_pw_new) pw_save();
	}
}

// ---- A target the title reads with the processor ----
// FIFA Street 2 draws a created player into a texture and copies its pixels out of memory (the photograph of the career and the
// squads). Ours stay in the chip: the game's thread asks for them here and waits, and the thread that reads the commands, once it has
// none left, writes them where the title is going to look, in the surface's own format
static volatile uint32_t s_back_surface;

// (the game's thread) surface: the D3DSurface: +4 data, +0xC format, +0x10 size
void nv2a_readback(uint32_t surface) {
    if (!gpu_on())
        return;
    s_back_surface = surface;
    __sync_synchronize();
    for (int i = 0; s_back_surface && i < 5000; i++) {
        struct timespec ts = { 0, 200000L };
        nanosleep(&ts, NULL);
    }
    s_back_surface = 0;
}

static void gpu_readback(uint32_t surface) {
    const uint32_t *s = (const uint32_t *)XBOX_HOSTPTR(surface);
    const uint32_t va = dma_resolve(s[1] & 0x0FFFFFFFu), kind = s[3] >> 8 & 0xFF, size = s[4];
    GpuRT *rt = gpu_rt_find(va);
    const int swizzled = kind == 0x05 || kind == 0x06 || kind == 0x07, small = kind == 0x05 || kind == 0x11;
    const int w = size ? (int)(size & 0xFFF) + 1 : 1 << (s[3] >> 20 & 15), h = size ? (int)(size >> 12 & 0xFFF) + 1 : 1 << (s[3] >> 24 & 15);
    const uint32_t bytes = small ? 2 : 4, pitch = size && !swizzled ? ((size >> 24) + 1) * 64 : (uint32_t)w * bytes;
    fprintf(stderr, "[BACK] surface %08X at %08X: %dx%d kind %02X pitch %u, target %dx%d\n", surface, va, w, h, kind, pitch, rt ? rt->w : 0, rt ? rt->h : 0);
    if (!rt || !(swizzled || small || kind == 0x12 || kind == 0x1E) || w > 2048 || h > 2048)
        return;
    const int rw = rt->cw ? rt->cw : rt->tw ? rt->tw : rt->w, rh = rt->ch ? rt->ch : rt->th ? rt->th : rt->h;
    uint8_t *px = (uint8_t *)malloc((size_t)rw * rh * 4), *to = (uint8_t *)XBOX_HOSTPTR(va);
    if (!px)
        return;
    glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
    s_cur_fbo = rt->fbo;
    glReadPixels(0, 0, rw, rh, GL_RGBA, GL_UNSIGNED_BYTE, px);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            // The mean of what falls in the pixel, when the target is drawn larger or smaller than the title thinks
            const int x0 = x * rw / w, y0 = y * rh / h, x1 = (x + 1) * rw / w > x0 ? (x + 1) * rw / w : x0 + 1, y1 = (y + 1) * rh / h > y0 ? (y + 1) * rh / h : y0 + 1;
            uint32_t sum[4] = {0}, n = 0, at = 0;
            for (int j = y0; j < y1; j++)
                for (int i = x0; i < x1; i++, n++)
                    for (int c = 0; c < 4; c++)
                        sum[c] += px[((size_t)j * rw + i) * 4 + c];
            for (int c = 0; c < 4; c++)
                sum[c] /= n;
            if (swizzled) {
                for (int bit = 0, out = 0; 1 << bit < w || 1 << bit < h; bit++) {
                    if (1 << bit < w)
                        at |= (uint32_t)(x >> bit & 1) << out++;
                    if (1 << bit < h)
                        at |= (uint32_t)(y >> bit & 1) << out++;
                }
                at *= bytes;
            } else
                at = (uint32_t)y * pitch + (uint32_t)x * bytes;
            if (small) {
                const uint16_t v = (uint16_t)(sum[0] >> 3 << 11 | sum[1] >> 2 << 5 | sum[2] >> 3);
                memcpy(to + at, &v, 2);
            } else {
                const uint32_t v = sum[3] << 24 | sum[0] << 16 | sum[1] << 8 | sum[2];
                memcpy(to + at, &v, 4);
            }
        }
    free(px);
}

// (the thread that reads the commands, with none left)
void nv2a_readback_poll(void) {
    const uint32_t surface = s_back_surface;
    if (__builtin_expect(!surface, 1))
        return;
    gpu_readback(surface);
    __sync_synchronize();
    s_back_surface = 0;
}
