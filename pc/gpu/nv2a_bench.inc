/* nv2a_bench.inc -- fifastreet: the texture bench (desktop only; included at the end of nv2a_pb_exec.c).
 *
 * Two runs of the game never give the same frame, so a setting cannot be judged by running twice. Here the methods of
 * one frame are kept as they arrive (with the state they started from) and, at the flip, drawn again under each of a
 * list of settings: the pictures written out differ in nothing but the setting. A capture of several frames keeps
 * them all first and draws them afterwards, so they are 1/60 s apart whatever the drawing takes.
 *
 *   FIFS_BENCH=<prefix>          where the pictures go; turns the bench on (and keeps the game's own texture beside
 *                                the pack's, to draw with either)
 *   FIFS_BENCH_TRIGGER=<file>    a capture starts when this file appears. Its first line is "<name> <frames>", each
 *                                line after it one setting: "<its name> key=value key=value ...". The file is removed
 *                                when read and "<file>.done" is written when the pictures are.
 *   FIFS_VITA=1                  draw as the console does outside captures too (see bench_init)
 *   FIFS_BENCH_LIVE="k=v ..."    changes to that
 *
 * Keys (BenchVar, nv2a_pb_exec.c): vita cols fit msaa sd bias bias_hd bias_nm tri tri_nm nm cap aniso soft map point game.
 * "bias" also sets bias_hd and bias_nm, and "bias_hd" also bias_nm: give them in that order.
 *
 * Written per frame and setting: <prefix><name>-<setting>-f<nn>.ppm, 960 wide as the flip shows it (the picture is
 * stretched over the screen when it was drawn with fewer columns), or .map for a level map: "BMAP", width, height,
 * 0 and then RGBA, a pixel's R and G being (log2 of the texels a pixel steps over + 8) * 16 along the longer and the
 * shorter of its two steps, B and A the texture's slot (A: 0x80 | slot >> 8; 1022 a render target, 1023 none; any
 * other A: nothing drawn there). <prefix><name>-tex.txt names the slots.
 *
 * Not drawn again: what answers the title (reports, semaphores, the flip counters). What a frame reads from the
 * title's memory (vertex buffers, textures) is read as it is when drawn again; the first setting is drawn twice to
 * say whether that changed (bench_run). */

typedef struct { uint32_t m, p; } BenchWord;
typedef struct { BenchWord *w; uint32_t n; uint8_t *snap; } BenchFrame;
#define BENCH_MAX_FRAMES 96
#define BENCH_MAX_VARS   32
static BenchFrame s_bf[BENCH_MAX_FRAMES];
static int s_bf_n, s_bf_want;               /* frames kept of those the capture asks for (0: no capture) */
static BenchWord *s_bw;                     /* the frame arriving */
static uint32_t s_bw_n, s_bw_cap;
static uint8_t *s_bw_snap;                  /* ... and the state it started from; NULL: not kept */
static BenchVar s_bvars[BENCH_MAX_VARS], s_bv_live;
static int s_nbvars;
static uint32_t s_bench_cap;                /* captures so far */
static char s_bench_prefix[400], s_bench_trig[400], s_bench_name[64];

extern size_t nv2a_vsh_state_size(void);
extern void nv2a_vsh_state_save(void *dst);
extern void nv2a_vsh_state_load(const void *src);

static void bench_parse(const char *s, BenchVar *v)
{
    static const struct { const char *k; size_t off; } keys[] = {
#define BK(f) { #f, offsetof(BenchVar, f) }
        BK(vita), BK(cols), BK(fit), BK(msaa), BK(sd), BK(bias), BK(bias_hd), BK(bias_nm), BK(tri), BK(tri_nm), BK(nm), BK(cap),
        BK(aniso), BK(soft), BK(map), BK(point), BK(game),
#undef BK
    };
    while (*s) {
        char k[24];
        int val, n = 0;
        size_t i;
        while (*s == ' ' || *s == ',' || *s == '\t' || *s == '\r' || *s == '\n') s++;
        if (!*s) break;
        if (sscanf(s, "%23[a-z_]=%d%n", k, &val, &n) == 2 && n > 0) {
            for (i = 0; i < sizeof keys / sizeof keys[0]; i++)
                if (!strcmp(k, keys[i].k)) { *(int *)(void *)((char *)v + keys[i].off) = val; break; }
            if (i == sizeof keys / sizeof keys[0]) fprintf(stderr, "[BENCH] no such key: %s\n", k);
            if (!strcmp(k, "bias")) v->bias_hd = v->bias_nm = val;
            if (!strcmp(k, "bias_hd")) v->bias_nm = val;
            s += n;
        } else
            while (*s && *s != ' ' && *s != ',' && *s != '\n') s++;
    }
    if (v->map) v->msaa = 0;                /* (a map is values, not a picture: one sample, nothing blended) */
}

static void bench_init(void)
{
    const char *e = getenv("FIFS_BENCH"), *v = getenv("FIFS_VITA"), *t = getenv("FIFS_BENCH_TRIGGER");
    s_bench_on = e && e[0];
    memset(&s_bv_live, 0, sizeof s_bv_live);
    snprintf(s_bv_live.name, sizeof s_bv_live.name, "live");
    if (v && v[0] == '1') {
        /* The console as it is today: the 2x buffer stored 960 wide and all of it used, two samples, the nearest
         * level with FIFS_LOD_BIAS=-4 and FIFS_LOD_BIAS_HD=-8, no trilinear. (Until 23 Dec 2026 it was half used,
         * 480 columns stretched by the flip: cols=480 fit=0 bias_hd=-4.) */
        s_bv_live.vita = 1; s_bv_live.cols = 960; s_bv_live.fit = 1; s_bv_live.msaa = 2;
        s_bv_live.bias = -4; s_bv_live.bias_hd = s_bv_live.bias_nm = -8;
    }
    if ((v = getenv("FIFS_BENCH_LIVE"))) bench_parse(v, &s_bv_live);
    s_bv = s_bv_live;
    snprintf(s_bench_prefix, sizeof s_bench_prefix, "%s", s_bench_on ? e : "");
    snprintf(s_bench_trig, sizeof s_bench_trig, "%s", t ? t : "");
    if (s_bench_on || s_bv.vita)
        fprintf(stderr, "[BENCH] %s; drawing with vita=%d cols=%d fit=%d msaa=%d bias=%d/%d/%d\n",
                s_bench_on ? "on" : "off", s_bv.vita, s_bv.cols, s_bv.fit, s_bv.msaa, s_bv.bias, s_bv.bias_hd, s_bv.bias_nm);
}

static void bench_set(const BenchVar *v)
{
    const int re = v->msaa != s_bv.msaa || v->cols != s_bv.cols || v->fit != s_bv.fit;
    s_bv = *v;
    if (re) { s_rs_gen++; s_rt_epoch++; }   /* (the targets are made again, at their next use) */
}

static size_t bench_snap_size(void) { return sizeof s_gpu + sizeof s_tex_reg + sizeof s_tex_set + nv2a_vsh_state_size(); }
static void bench_snap_save(uint8_t *d)
{
    memcpy(d, &s_gpu, sizeof s_gpu); d += sizeof s_gpu;
    memcpy(d, s_tex_reg, sizeof s_tex_reg); d += sizeof s_tex_reg;
    memcpy(d, s_tex_set, sizeof s_tex_set); d += sizeof s_tex_set;
    nv2a_vsh_state_save(d);
}
static void bench_snap_load(const uint8_t *d)
{
    memcpy(&s_gpu, d, sizeof s_gpu); d += sizeof s_gpu;
    memcpy(s_tex_reg, d, sizeof s_tex_reg); d += sizeof s_tex_reg;
    memcpy(s_tex_set, d, sizeof s_tex_set); d += sizeof s_tex_set;
    nv2a_vsh_state_load(d);
}

/* gpu_bind_tex, while a kept frame is drawn: what the title asked of this texture */
static void gpu_bench_note(int st, const Texture *t, GpuTex *e)
{
    if (e->b_cap != s_bench_cap) {
        e->b_cap = s_bench_cap;
        e->b_key = t->cube ? 0u : gpu_hd_key(t);
        e->b_lv = (uint8_t)t->levels;
        memset(e->b_n, 0, sizeof e->b_n);
        e->b_state = 0xFFFFFFFFu; e->b_varies = 0;
    }
    e->b_filter = t->filter;
    e->b_ctl0 = t->control0;
    e->b_addr = t->addr_u | t->addr_v << 8;
    e->b_n[st & 3]++;
}

/* gpu_prepare, likewise: how what carries this texture is drawn (the cut-outs: tested, blended, or both) */
static void gpu_bench_state(GpuTex *e)
{
    const uint32_t s = (s_gpu.alpha_test ? 1u : 0u) | (s_atest_skip ? 2u : 0u) | (s_gpu.alpha_func & 7u) << 2 | (s_gpu.alpha_ref & 0xFFu) << 5
                     | (s_gpu.blend_enable ? 1u << 13 : 0u) | (s_gpu.depth_mask ? 1u << 14 : 0u) | (s_gpu.depth_test ? 1u << 15 : 0u);
    if (e->b_cap != s_bench_cap)
        return;
    if (e->b_state != 0xFFFFFFFFu && (e->b_state != s || e->b_sf != s_gpu.blend_sfactor || e->b_df != s_gpu.blend_dfactor))
        e->b_varies = 1;
    e->b_state = s; e->b_sf = s_gpu.blend_sfactor; e->b_df = s_gpu.blend_dfactor;
}

/* The target the flip would show, read back; *pw, *ph: the part of it shown (640x480 of the title's pixels) */
static uint8_t *bench_read(GpuRT **prt, int *pw, int *ph)
{
    const uint32_t done = s_gpu.drawn_offset ? s_gpu.drawn_offset : s_gpu.color_offset;
    GpuRT *rt;
    uint8_t *px;
    gpu_flush();
    rt = done ? gpu_rt_find(dma_resolve(done)) : NULL;
    *prt = rt;
    if (!rt || !rt->tex)
        return NULL;
    gpu_rt_resolve(rt);
    *pw = (int)((float)(rt->lw < 640 ? rt->lw : 640) * (float)rt->cw / (float)rt->lw + 0.5f);
    *ph = (int)((float)(rt->h < 480 ? rt->h : 480) * (float)rt->ch / (float)rt->h + 0.5f);
    if (!(px = (uint8_t *)malloc((size_t)*pw * (size_t)*ph * 4)))
        return NULL;
    glBindFramebuffer(GL_FRAMEBUFFER, rt->res_fbo ? rt->res_fbo : rt->fbo);
    glReadPixels(0, 0, *pw, *ph, GL_RGBA, GL_UNSIGNED_BYTE, px);       /* (row 0 is the picture's top) */
    glBindFramebuffer(GL_FRAMEBUFFER, s_cur_fbo == 0xFFFFFFFFu ? 0 : s_cur_fbo);
    return px;
}

static void bench_write(const BenchVar *v, int f, const uint8_t *px, int w, int h)
{
    char path[640];
    FILE *fp;
    int x, y;
    snprintf(path, sizeof path, "%s%s-%s-f%02d.%s", s_bench_prefix, s_bench_name, v->name, f, v->map ? "map" : "ppm");
    if (!(fp = fopen(path, "wb"))) { fprintf(stderr, "[BENCH] cannot write %s\n", path); return; }
    if (v->map) {
        const uint32_t hdr[4] = { 0x50414D42u, (uint32_t)w, (uint32_t)h, 0 };
        fwrite(hdr, 4, 4, fp);
        fwrite(px, 4, (size_t)w * (size_t)h, fp);
    } else {
        /* as the flip shows it: the part drawn, over the 960 columns of the screen, between two texels as GL_LINEAR */
        const int ow = 960;
        uint8_t *line = (uint8_t *)malloc((size_t)ow * 3);
        fprintf(fp, "P6\n%d %d\n255\n", ow, h);
        for (y = 0; line && y < h; y++) {
            const uint8_t *row = px + (size_t)y * (size_t)w * 4;
            for (x = 0; x < ow; x++) {
                const float fx = ((float)x + 0.5f) * (float)w / (float)ow - 0.5f;
                int x0 = (int)floorf(fx), x1, c;
                const float t = fx - (float)x0;
                x1 = x0 + 1;
                if (x0 < 0) x0 = 0;
                if (x1 > w - 1) x1 = w - 1;
                for (c = 0; c < 3; c++)
                    line[x * 3 + c] = (uint8_t)((float)row[x0 * 4 + c] * (1.0f - t) + (float)row[x1 * 4 + c] * t + 0.5f);
            }
            fwrite(line, 3, (size_t)ow, fp);
        }
        free(line);
    }
    fclose(fp);
}

static void bench_table(const GpuRT *rt, int w, int h)
{
    char path[640];
    FILE *fp;
    int i;
    snprintf(path, sizeof path, "%s%s-tex.txt", s_bench_prefix, s_bench_name);
    if (!(fp = fopen(path, "w"))) return;
    if (rt)
        fprintf(fp, "# target %08X %dx%d stored %dx%d spans %d format %04X shown %dx%d frames %d\n",
                rt->va, rt->w, rt->h, rt->tw, rt->th, rt->lw, s_gpu.format, w, h, s_bf_n);
    fprintf(fp, "# slot va fmt w h levels key pack pack_w pack_h pack_fmt pack_levels amin pack_amin filter control0 address binds0 binds1 binds2 binds3 atest dropped func ref blend sf df zwrite ztest varies\n");
    for (i = 0; i < s_ntexs; i++) {
        const GpuTex *e = &s_texs[i];
        if (e->b_cap != s_bench_cap) continue;
        fprintf(fp, "%d %08X %02X %u %u %u %08X %d %u %u %02X %u %u %u %08X %08X %04X %u %u %u %u %u %u %u %u %u %X %X %u %u %u\n",
                i, e->va, e->fmt, e->w, e->h, e->b_lv, e->b_key, e->hd, e->hd ? e->hd_w : 0, e->hd ? e->hd_h : 0,
                e->hd ? e->hd_fmt : 0, e->hd ? e->mips : 0, e->tex_sd ? e->amin_sd : e->amin, e->amin,
                e->b_filter, e->b_ctl0, e->b_addr, e->b_n[0], e->b_n[1], e->b_n[2], e->b_n[3],
                e->b_state & 1u, e->b_state >> 1 & 1u, e->b_state >> 2 & 7u, e->b_state >> 5 & 0xFFu, e->b_state >> 13 & 1u,
                e->b_sf, e->b_df, e->b_state >> 14 & 1u, e->b_state >> 15 & 1u, e->b_varies);
    }
    fclose(fp);
}

/* One kept frame drawn again from the state it started with */
static void bench_draw(const BenchFrame *bf)
{
    uint32_t i;
    bench_snap_load(bf->snap);
    for (i = 0; i < bf->n; i++) {
        const uint32_t m = bf->w[i].m;
        if (m == 0x0100 || m == 0x1D70 || m == 0x17D0 || m == NV097_FLIP_INCREMENT_WRITE)
            continue;                       /* (they answer the title: a trap, a semaphore, a report, the flip count) */
        exec_method_inl(0, m, bf->w[i].p);
    }
}

static void bench_run(void)
{
    const uint64_t t0 = gpu_now_us();
    uint8_t *live = (uint8_t *)malloc(bench_snap_size()), *first = NULL, *px;
    GpuRT *rt = NULL;
    int v, f, w = 0, h = 0, same = -1;
    uint32_t words = 0;
    if (!live) return;
    bench_snap_save(live);
    s_bench_replay = 1;
    s_bench_cap++;
    for (f = 0; f < s_bf_n; f++) words += s_bf[f].n;
    for (v = 0; v <= s_nbvars; v++) {
        /* (one more time round with the first setting: the same bytes say the title's memory did not move meanwhile) */
        const BenchVar *bv = &s_bvars[v < s_nbvars ? v : 0];
        bench_set(bv);
        for (f = -1; f < (v < s_nbvars ? s_bf_n : 1); f++) {
            /* (-1: the first frame, unseen: programs compiled, targets made and holding a frame of this setting) */
            bench_draw(&s_bf[f < 0 ? 0 : f]);
            px = bench_read(&rt, &w, &h);
            if (px && f >= 0 && v < s_nbvars) bench_write(bv, f, px, w, h);
            if (px && f == 0 && v == 0) { first = px; px = NULL; }
            if (px && f == 0 && v == s_nbvars && first) same = !memcmp(first, px, (size_t)w * (size_t)h * 4);
            free(px);
            gpu_flip(dma_resolve(s_gpu.drawn_offset ? s_gpu.drawn_offset : s_gpu.color_offset));
        }
    }
    free(first);
    bench_table(rt, w, h);
    bench_set(&s_bv_live);
    bench_draw(&s_bf[s_bf_n - 1]);          /* what the title's next frame expects to find in the targets */
    gpu_flush();
    bench_snap_load(live);
    free(live);
    s_bench_replay = 0;
    fprintf(stderr, "[BENCH] %s: %d frames x %d settings, %u methods, %.0f ms; first setting drawn again: %s\n",
            s_bench_name, s_bf_n, s_nbvars, words, (double)(gpu_now_us() - t0) / 1000.0,
            same < 0 ? "not compared" : same ? "same picture" : "DIFFERENT picture");
    fflush(stderr);
}

static void bench_keep(uint32_t method, uint32_t param)
{
    if (!s_bw_snap)
        return;
    if (s_bw_n == s_bw_cap) {
        const uint32_t cap = s_bw_cap ? s_bw_cap * 2 : 1u << 16;
        BenchWord *w = (BenchWord *)realloc(s_bw, (size_t)cap * sizeof *w);
        if (!w) return;
        s_bw = w; s_bw_cap = cap;
    }
    s_bw[s_bw_n].m = method; s_bw[s_bw_n].p = param;
    s_bw_n++;
}

/* The trigger file, if it is there: the capture it asks for */
static void bench_poll(void)
{
    char line[512];
    FILE *fp;
    int frames = 1;
    if (!s_bench_trig[0] || !(fp = fopen(s_bench_trig, "r")))
        return;
    s_nbvars = 0;
    s_bench_name[0] = 0;
    if (fgets(line, sizeof line, fp))
        sscanf(line, "%63s %d", s_bench_name, &frames);
    while (s_nbvars < BENCH_MAX_VARS && fgets(line, sizeof line, fp)) {
        BenchVar *v = &s_bvars[s_nbvars];
        int n = 0;
        *v = s_bv_live;
        if (sscanf(line, "%31s%n", v->name, &n) != 1 || v->name[0] == '#')
            continue;
        bench_parse(line + n, v);
        s_nbvars++;
    }
    fclose(fp);
    remove(s_bench_trig);
    if (!s_bench_name[0] || !s_nbvars) { fprintf(stderr, "[BENCH] trigger without a name or settings\n"); return; }
    if (frames < 1) frames = 1;
    if (frames > BENCH_MAX_FRAMES) frames = BENCH_MAX_FRAMES;
    s_bf_want = frames;
    s_bf_n = 0;
}

/* NV097_FLIP_STALL as it arrives: the frame before it is whole */
static void bench_flip(uint32_t param)
{
    if (s_bf_want && s_bw_snap) {
        BenchFrame *bf = &s_bf[s_bf_n++];
        bf->w = s_bw; bf->n = s_bw_n; bf->snap = s_bw_snap;
        s_bw = NULL; s_bw_n = s_bw_cap = 0; s_bw_snap = NULL;
        if (s_bf_n == s_bf_want) {
            char done[440];
            FILE *fp;
            int f;
            bench_run();
            for (f = 0; f < s_bf_n; f++) { free(s_bf[f].w); free(s_bf[f].snap); }
            s_bf_n = s_bf_want = 0;
            snprintf(done, sizeof done, "%s.done", s_bench_trig);
            if ((fp = fopen(done, "w"))) { fprintf(fp, "%s\n", s_bench_name); fclose(fp); }
        }
    }
    exec_method_inl(0, NV097_FLIP_STALL, param);
    s_bw_n = 0;
    if (!s_bf_want)
        bench_poll();
    if (s_bf_want && (s_bw_snap = (uint8_t *)malloc(bench_snap_size())))
        bench_snap_save(s_bw_snap);         /* the next frame starts from here */
}
