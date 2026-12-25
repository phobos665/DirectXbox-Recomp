/*
 * hle_d3d8_interp.c -- frame interpolation: frames shown between the
 * title's own, drawn by the toolkit.
 *
 * A title that steps its logic once a frame cannot run faster than 60
 * without running fast. This leaves the title at 60 and draws n-1 more
 * frames in each period (RECOMP_FRAME_INTERP=n, `frame_interp = n`): the
 * newest frame's draws again, with the matrices in their vertex constants
 * blended part of the way back toward the frame before.
 *
 * Where the time comes from. The flip gate (xbox_memory_layout.h) holds a
 * finished frame until its vblank -- TimeSplitters 2 finishes in about 5 ms
 * and waits about 11 -- and lends that wait here
 * (xbox_Nv2aFlipGateSetIdle). So frame N is complete before the moment
 * halfway between N-1 and N, and the in-between frame can be drawn from
 * N-1 and N with no added latency: N is still shown at its vblank, as it
 * always was. The newest frame is drawn into a second image
 * (xbox_D3D8InterpBegin), because the scene target still holds N.
 *
 * What is kept (hle_d3d8_record.c, hle_d3d8_interp_rec). Every host call
 * that changes state or draws, as an op of the deferred queue's kind, from
 * the frame's start; the frame starts with a snapshot of the state set
 * before it (hle_d3d8_interp_snapshot), so drawing the list again draws the
 * frame again. A draw is kept with its key -- a hash of its vertex and index
 * bytes, its program and shape, its textures and target -- and the values
 * of the registers this blends, as src/hle set them. Releases and program
 * deletes the list may still name wait until the list is done with.
 *
 * Matching (match_frames), frame N's draws to N-1's, in three tiers:
 *   1. the same bytes, program, shape and target. Of several (the same mesh
 *      drawn twice), the one nearest in translation;
 *   2. the same program, shape, textures and target: a mesh the CPU
 *      rewrites;
 *   3. the same program, stride, primitive type and target: a batch the CPU
 *      builds, whose count and texture change every frame (particles).
 * Unmatched draws are drawn as N drew them.
 *
 * Blending (the registers: xbox_D3D8SetInterpRegisters, interp_projection,
 * interp_affine). The projection is blended term by term, if both frames
 * have the same kind. Each 4-register affine matrix is split into rotation,
 * scale and translation; the rotation is blended as a quaternion and the
 * other two linearly, so a turning object keeps its size. A matrix that
 * turned more than 45 degrees or moved by half its distance in one frame
 * is a cut, and drawn as N has it. Only draws whose program goes through
 * the projection are blended: screen-space draws are N's exactly, so the
 * HUD does not shimmer. Fixed-function draws are blended for a title in world
 * space only, through their transforms (set_draw_transforms).
 *
 * A frame is not interpolated (it is "held": the display keeps showing
 * N-1, as at 60) when it has no 3D, when less than 60% of its 3D
 * primitives matched, when more than half were cut, when a movie went
 * over it, while a capture is being written, or when the redraw would not
 * be done before the vblank.
 *
 * Limits: draws from push buffers the title fills itself never reach the
 * host, so cannot be redrawn. Particles the CPU positions stay at 60. A
 * title that does not clear the depth buffer each frame is not handled.
 * The deferred-frames mode (RECOMP_HLE_D3D8_DEFER) is not combined with
 * this; interpolation stays off there.
 *
 * Windows only, like the rest of shadow mode.
 */
#include "platform/xbox_winnt.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#include "d3d8_xbox.h"
#include "d3d8_internal.h"
#include "d3d8_vsh.h"
#include "hle_d3d8_record.h"
#include "recomp_config.h"
#include "../kernel/xbox_memory_layout.h"

IDirect3DDevice8 *hle_d3d8_shadow_device(void);          /* hle_d3d8.c */

#define INTERP_MAX_MULTIPLE  8
#define INTERP_MAX_AFFINE    84                  /* registers */
#define INTERP_MAX_REGS      (4 + INTERP_MAX_AFFINE)
#define INTERP_LIST_LIMIT    (96u * 1024u * 1024u)
#define INTERP_ALIGN(n)      (((n) + 15u) & ~(size_t)15u)

#define MIN_MATCHED          0.60                /* of the 3D primitives */
#define MAX_CUT              0.50
#define MAX_TURN_COS         0.92387953          /* cos(45 deg / 2) */
#define MAX_MOVE             0.5                 /* of the distance */

typedef struct {
    uint32_t size;                               /* payload bytes */
    int32_t  draw;                               /* index into draws, or -1 */
    void (*fn)(const void *arg);
} op_header;

typedef struct {
    HleInterpDrawKey key;
    int match;                                   /* draw in the frame before, or -1 */
    int tier;
    int cut;                                     /* matched, but a matrix jumped */
    int reads_proj;                              /* its program reads the projection */
    uint32_t groups;                             /* the affine matrices it reads */
    int cam;                                     /* world space: a draw of the frame before
                                                  * through the same camera, or -1 */
    int ff;                                      /* world space: fixed function in
                                                  * perspective; its matrices are in ff[] */
    int proj, aff;                               /* automatic: this program's projection and
                                                  * first affine matrix, or -1 */
} InterpDraw;

/* What a fixed-function draw is transformed by, as the title set it, and view
 * times projection laid out as the title's register is (a row each for x, y, z
 * and w), which is what the cameras are compared by. */
typedef struct {
    D3DMATRIX view, proj, world;
    float     vp[16];
} InterpTransforms;

typedef struct {
    uint8_t   *ops;
    size_t     len, cap;
    InterpDraw *draws;
    float     *regs;                             /* g_nregs float4s a draw */
    InterpTransforms *ff;                        /* one a draw; set where draw.ff */
    int        ndraws, cap_draws;
    uint8_t   *retire;                           /* ops run when the list is done */
    size_t     rlen, rcap;
    int        whole;                            /* began at a frame start, all kept */
} InterpList;

/* A matrix ready to blend: rotation (a quaternion each side, the second
 * turned to the same hemisphere), the rest of the 3x3, the translation. */
typedef struct {
    int    ok;
    double qa[4], qb[4];
    double sa[9], sb[9];
    double ta[3], tb[3];
    int    seen;                                 /* ta and tb are where the camera is, seen
                                                  * from the object */
} Prepared;

static int        g_multiple;                    /* frames shown a frame drawn; <2 off */
static int        g_on;
static int        g_proj = -1, g_aff_first = -1, g_aff_count, g_nregs, g_groups;
/* A title that draws in world space (xbox_D3D8SetInterpWorldSpace): g_proj is
 * view times projection, and moving further than g_jump in a frame is a cut. */
static int        g_world, g_rows = 4;
static float      g_jump;
/* A title whose programs each have their own registers
 * (xbox_D3D8SetInterpAuto): a draw's are in it, the projection kept first and
 * the affine matrices after, as g_proj's and g_aff_first's are. */
static int        g_auto;
#define KEEPS_PROJ           (g_proj >= 0 || g_auto)
static double     g_move_max;                    /* the camera, in one frame */
/* Automatic mode: how far matched matrices moved, those over g_jump too, or
 * the report could never say that g_jump is too small. */
static const double MOVE_STEP[] = { 1, 5, 10, 15, 25, 50, 100, 200, 400 };
#define MOVE_STEPS (sizeof MOVE_STEP / sizeof *MOVE_STEP)
static unsigned long g_moves[MOVE_STEPS + 1], g_moves_all, g_moves_over;
/* Off for a mesh's later bones: the slots past the ones it has hold another
 * mesh's, and how far those are apart is not motion. */
static int           g_moves_count = 1;
static InterpList g_list[2];
static int        g_cur;                         /* the list being kept */
static Prepared  *g_prep;                        /* g_groups a draw of the current list */
static int        g_prep_cap;

/* This frame, in the gate. */
static int        g_prepared, g_frame_ok, g_slot;
static LONGLONG   g_last_present, g_qpf, g_redraw_est, g_presented_at;

/* RECOMP_INTERP_DUMP=<prefix>: in-between frames from swap
 * RECOMP_INTERP_DUMP_FROM on, as <prefix>_i<swap>_<k>.bmp, the k-th of the
 * frames shown before that swap's frame; at most 24, as the frame dumps.
 * Beside RECOMP_HLE_D3D8_DUMP_EVERY=1 from the same swap, the frames either
 * side. */
static const char   *g_dump_prefix;
static unsigned long g_dump_from, g_swaps;
static int           g_dumped;

/* For the report. */
static unsigned long g_frames, g_shown, g_late, g_held_2d, g_held_match, g_held_cut,
                     g_held_other, g_presents_total;
static double        g_matched_sum, g_redraw_ms_sum, g_redraw_ms_max;
static double        g_alpha_sum, g_off_ms_sum, g_off_ms_max;
static unsigned long g_redraws, g_matched_frames;

unsigned long hle_d3d8_interp_presents(void)
{
    return g_presents_total;
}

/* ------------------------------------------------------------- the lists */

static int grow(uint8_t **buf, size_t *cap, size_t need)
{
    size_t c = *cap ? *cap : (size_t)1 << 20;
    uint8_t *b;

    if (need <= *cap)
        return 1;
    while (c < need)
        c *= 2;
    b = (uint8_t *)realloc(*buf, c);
    if (!b)
        return 0;
    *buf = b;
    *cap = c;
    return 1;
}

static void push(uint8_t **buf, size_t *len, size_t *cap, void (*fn)(const void *),
                 const void *arg, size_t size, int draw, int *whole)
{
    size_t need = sizeof(op_header) + INTERP_ALIGN(size);
    op_header *h;

    if (*len + need > INTERP_LIST_LIMIT || !grow(buf, cap, *len + need)) {
        if (whole)
            *whole = 0;                          /* not the whole frame: not drawn again */
        return;
    }
    h = (op_header *)(*buf + *len);
    h->size = (uint32_t)size;
    h->draw = draw;
    h->fn = fn;
    if (size)
        memcpy(h + 1, arg, size);
    *len += need;
}

void hle_d3d8_interp_op(void (*fn)(const void *arg), const void *arg, size_t size)
{
    InterpList *l = &g_list[g_cur];

    push(&l->ops, &l->len, &l->cap, fn, arg, size, -1, &l->whole);
}

/* A fixed-function draw's transforms, as they are now. 0 when it is not in
 * perspective -- a HUD or a menu -- which is shown as frame N has it. */
static int keep_transforms(InterpTransforms *t)
{
    const D3DMATRIX *v = d3d8_GetTransform(D3DTS_VIEW);
    const D3DMATRIX *p = d3d8_GetTransform(D3DTS_PROJECTION);
    const D3DMATRIX *w = d3d8_GetTransform(D3DTS_WORLD);
    const float *fv = (const float *)v, *fp = (const float *)p;
    int r, c, k;

    if (!v || !p || !w)
        return 0;
    for (r = 0; r < 4; r++)
        for (c = 0; c < 4; c++) {
            float x = 0.0f;
            for (k = 0; k < 4; k++)
                x += fv[r * 4 + k] * fp[k * 4 + c];
            t->vp[c * 4 + r] = x;
        }
    if (fabsf(t->vp[12]) + fabsf(t->vp[13]) + fabsf(t->vp[14]) < 1e-9f)
        return 0;
    t->view = *v;
    t->proj = *p;
    t->world = *w;
    return 1;
}

/* A D3DMATRIX as four rows of column vectors, the form the blending takes, and
 * back: the same operation. */
static void transpose(const float *m, float out[16])
{
    int r, c;

    for (r = 0; r < 4; r++)
        for (c = 0; c < 4; c++)
            out[c * 4 + r] = m[r * 4 + c];
}

void hle_d3d8_interp_draw(void (*fn)(const void *arg), const void *arg, size_t size,
                          const HleInterpDrawKey *key)
{
    InterpList *l = &g_list[g_cur];
    const float *c = hle_d3d8_interp_constants();
    float *r;

    if (l->ndraws >= l->cap_draws) {
        int n = l->cap_draws ? l->cap_draws * 2 : 1024;
        InterpDraw *d = (InterpDraw *)realloc(l->draws, (size_t)n * sizeof *d);
        float *g;

        if (!d) {
            l->whole = 0;
            return;
        }
        l->draws = d;
        g = (float *)realloc(l->regs, (size_t)n * (size_t)(g_nregs ? g_nregs : 1) * 4 *
                             sizeof(float));
        if (!g) {
            l->whole = 0;
            return;
        }
        l->regs = g;
        if (g_world || g_auto) {
            InterpTransforms *t = (InterpTransforms *)realloc(l->ff, (size_t)n * sizeof *t);
            if (!t) {
                l->whole = 0;
                return;
            }
            l->ff = t;
        }
        l->cap_draws = n;
    }
    l->draws[l->ndraws].key = *key;
    l->draws[l->ndraws].match = -1;
    l->draws[l->ndraws].tier = 0;
    l->draws[l->ndraws].cut = 0;
    l->draws[l->ndraws].cam = -1;
    l->draws[l->ndraws].ff = (g_world || g_auto) && key->ff && l->ff && keep_transforms(&l->ff[l->ndraws]);
    /* Only what the program reads is the draw's: a register it never reads
     * holds whatever was last put there, and may jump about. Asked now,
     * while the draw's program is the one bound. */
    l->draws[l->ndraws].reads_proj =
        key->uses_proj && g_proj >= 0 && (d3d8_vsh_bound_reads(g_proj, 4, 4) & 1u);
    l->draws[l->ndraws].groups =
        key->uses_proj && g_aff_count ?
            d3d8_vsh_bound_reads(g_aff_first, g_aff_count, g_rows) : 0;
    r = l->regs + (size_t)l->ndraws * (size_t)g_nregs * 4;
    if (g_auto) {
        InterpDraw *d = &l->draws[l->ndraws];
        int indexed;

        d3d8_vsh_bound_matrices(&d->proj, &d->aff, &indexed);
        if (!key->uses_proj)
            d->proj = d->aff = -1;
        else if (indexed && g_aff_count)
            d->aff = g_aff_first;
        else
            indexed = 0;
        d->reads_proj = d->proj >= 0;
        d->groups = d->aff < 0 ? 0 : indexed ? (1u << g_groups) - 1u : 1u;
        memset(r, 0, (size_t)g_nregs * 4 * sizeof(float));
        if (d->proj >= 0)
            memcpy(r, c + d->proj * 4, 16 * sizeof(float));
        if (d->aff >= 0)
            memcpy(r + 16, c + d->aff * 4, (indexed ? (size_t)g_aff_count : 4) * 4 * sizeof(float));
    } else if (g_proj >= 0) {
        memcpy(r, c + g_proj * 4, 16 * sizeof(float));
        r += 16;
    }
    if (g_aff_count && !g_auto)
        memcpy(r, c + g_aff_first * 4, (size_t)g_aff_count * 4 * sizeof(float));
    push(&l->ops, &l->len, &l->cap, fn, arg, size, l->ndraws, &l->whole);
    l->ndraws++;
}

/* Run what the list put off, with nothing kept while it runs: these are the
 * real releases now. */
static void list_retire(InterpList *l)
{
    int rec = hle_d3d8_interp_rec;
    size_t off;

    hle_d3d8_interp_rec = 0;
    for (off = 0; off < l->rlen; ) {
        op_header *h = (op_header *)(l->retire + off);
        h->fn(h->size ? (const void *)(h + 1) : NULL);
        off += sizeof(op_header) + INTERP_ALIGN(h->size);
    }
    hle_d3d8_interp_rec = rec;
    l->rlen = 0;
    l->len = 0;
    l->ndraws = 0;
    l->whole = 0;
}

void hle_d3d8_interp_retire(void (*fn)(const void *arg), const void *arg, size_t size)
{
    InterpList *l = &g_list[g_cur];
    size_t before = l->rlen;

    push(&l->retire, &l->rlen, &l->rcap, fn, arg, size, -1, NULL);
    if (l->rlen == before) {
        /* No room to put it off: do it now, and let the list go. */
        int rec = hle_d3d8_interp_rec;
        l->whole = 0;
        hle_d3d8_interp_rec = 0;
        fn(arg);
        hle_d3d8_interp_rec = rec;
    }
}

/* ------------------------------------------------------------- matching */

typedef uint64_t (*key_fn)(const HleInterpDrawKey *k);

static uint64_t mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h;
}

static uint64_t key_same(const HleInterpDrawKey *k)
{
    uint64_t h = mix(k->content, k->vs);
    h = mix(h, ((uint64_t)k->stride << 32) | k->prims);
    h = mix(h, ((uint64_t)k->prim_type << 32) | k->index_format);
    return mix(h, (uint64_t)(uintptr_t)k->target);
}

static uint64_t key_shape(const HleInterpDrawKey *k)
{
    uint64_t h = mix(0x51ED270B27A3C1D5ull, k->vs);
    int s;

    h = mix(h, ((uint64_t)k->stride << 32) | k->prims);
    h = mix(h, ((uint64_t)k->prim_type << 32) | k->index_format);
    for (s = 0; s < 4; s++)
        h = mix(h, (uint64_t)(uintptr_t)k->tex[s]);
    return mix(h, (uint64_t)(uintptr_t)k->target);
}

static uint64_t key_batch(const HleInterpDrawKey *k)
{
    uint64_t h = mix(0x2545F4914F6CDD1Dull, k->vs);
    h = mix(h, ((uint64_t)k->stride << 32) | k->prim_type);
    return mix(h, (uint64_t)(uintptr_t)k->target);
}

/* The translation of a draw's first affine matrix, to choose between
 * copies of one mesh. */
static const float *draw_translation(const InterpList *l, int i, float out[3])
{
    const float *r;

    if (l->draws[i].ff) {
        memcpy(out, (const float *)&l->ff[i].world + 12, 3 * sizeof *out);
        return out;
    }
    if (!g_aff_count)
        return NULL;
    r = l->regs + (size_t)i * (size_t)g_nregs * 4 + (KEEPS_PROJ ? 16 : 0);
    if (g_auto && l->draws[i].aff < 0)           /* one matrix: where it puts the origin */
        r -= 16;
    out[0] = r[3];
    out[1] = r[7];
    out[2] = r[11];
    return out;
}

static void match_tier(InterpList *cur, const InterpList *prev, key_fn key, int tier,
                       uint8_t *used, uint64_t *keys, int *head, int *next, int size)
{
    int i, j;

    for (i = 0; i < size; i++)
        head[i] = -1;
    /* Chains in draw order: insert from the end. */
    for (j = prev->ndraws - 1; j >= 0; j--) {
        int slot;
        if (used[j])
            continue;
        keys[j] = key(&prev->draws[j].key);
        slot = (int)(keys[j] & (uint64_t)(size - 1));
        next[j] = head[slot];
        head[slot] = j;
    }
    for (i = 0; i < cur->ndraws; i++) {
        InterpDraw *d = &cur->draws[i];
        uint64_t k;
        int best = -1, c;
        float ti[3], tc[3];
        double best_dist = 0.0;
        const float *t;

        if (d->match >= 0)
            continue;
        k = key(&d->key);
        t = tier == 1 ? draw_translation(cur, i, ti) : NULL;
        for (c = head[(int)(k & (uint64_t)(size - 1))]; c >= 0; c = next[c]) {
            double dist;
            if (used[c] || keys[c] != k)
                continue;
            if (!t) {
                best = c;
                break;
            }
            /* Of several copies, the nearest: two identical crates must not
             * trade places halfway. */
            draw_translation(prev, c, tc);
            dist = (tc[0] - t[0]) * (tc[0] - t[0]) + (tc[1] - t[1]) * (tc[1] - t[1]) +
                   (tc[2] - t[2]) * (tc[2] - t[2]);
            if (best < 0 || dist < best_dist) {
                best = c;
                best_dist = dist;
            }
        }
        if (best >= 0) {
            used[best] = 1;
            d->match = best;
            d->tier = tier;
        }
    }
}

static void match_frames(InterpList *cur, const InterpList *prev)
{
    static uint8_t  *used;
    static uint64_t *keys;
    static int      *next, *head, cap, head_cap;
    int size = 1, i;

    while (size < prev->ndraws * 2)
        size <<= 1;
    if (prev->ndraws > cap) {
        cap = prev->ndraws * 2;
        used = (uint8_t *)realloc(used, (size_t)cap);
        keys = (uint64_t *)realloc(keys, (size_t)cap * sizeof *keys);
        next = (int *)realloc(next, (size_t)cap * sizeof *next);
    }
    if (size > head_cap) {
        head_cap = size;
        head = (int *)realloc(head, (size_t)head_cap * sizeof *head);
    }
    for (i = 0; i < cur->ndraws; i++) {
        cur->draws[i].match = -1;
        cur->draws[i].tier = 0;
        cur->draws[i].cut = 0;
    }
    if (!used || !keys || !next || !head || !prev->ndraws)
        return;
    memset(used, 0, (size_t)prev->ndraws);
    match_tier(cur, prev, key_same, 1, used, keys, head, next, size);
    match_tier(cur, prev, key_shape, 2, used, keys, head, next, size);
    match_tier(cur, prev, key_batch, 3, used, keys, head, next, size);
}

/* ------------------------------------------------------------- blending */

static double det3(const double *m)
{
    return m[0] * (m[4] * m[8] - m[5] * m[7]) -
           m[1] * (m[3] * m[8] - m[5] * m[6]) +
           m[2] * (m[3] * m[7] - m[4] * m[6]);
}

/* The rotation nearest m (its polar factor), by Higham's iteration:
 * R <- (R + R^-T) / 2. A few steps for any matrix a title draws with. */
static int polar_rotation(const double *m, double *r)
{
    int k, i;

    memcpy(r, m, 9 * sizeof(double));
    for (k = 0; k < 24; k++) {
        double d = det3(r), cof[9], change = 0.0;

        if (fabs(d) < 1e-12)
            return 0;
        cof[0] =  (r[4] * r[8] - r[5] * r[7]);
        cof[1] = -(r[3] * r[8] - r[5] * r[6]);
        cof[2] =  (r[3] * r[7] - r[4] * r[6]);
        cof[3] = -(r[1] * r[8] - r[2] * r[7]);
        cof[4] =  (r[0] * r[8] - r[2] * r[6]);
        cof[5] = -(r[0] * r[7] - r[1] * r[6]);
        cof[6] =  (r[1] * r[5] - r[2] * r[4]);
        cof[7] = -(r[0] * r[5] - r[2] * r[3]);
        cof[8] =  (r[0] * r[4] - r[1] * r[3]);
        for (i = 0; i < 9; i++) {
            double n = 0.5 * (r[i] + cof[i] / d);  /* R^-T = cof(R) / det(R) */
            change += fabs(n - r[i]);
            r[i] = n;
        }
        if (change < 1e-9)
            break;
    }
    return 1;
}

static void quat_from(const double *r, double *q)
{
    double w = sqrt(fmax(0.0, 1.0 + r[0] + r[4] + r[8])) * 0.5;
    double x = sqrt(fmax(0.0, 1.0 + r[0] - r[4] - r[8])) * 0.5;
    double y = sqrt(fmax(0.0, 1.0 - r[0] + r[4] - r[8])) * 0.5;
    double z = sqrt(fmax(0.0, 1.0 - r[0] - r[4] + r[8])) * 0.5;
    double n;

    x = copysign(x, r[7] - r[5]);
    y = copysign(y, r[2] - r[6]);
    z = copysign(z, r[3] - r[1]);
    n = sqrt(w * w + x * x + y * y + z * z);
    q[0] = w / n;
    q[1] = x / n;
    q[2] = y / n;
    q[3] = z / n;
}

static void quat_to(const double *q, double *r)
{
    double w = q[0], x = q[1], y = q[2], z = q[3];

    r[0] = 1 - 2 * (y * y + z * z); r[1] = 2 * (x * y - z * w);     r[2] = 2 * (x * z + y * w);
    r[3] = 2 * (x * y + z * w);     r[4] = 1 - 2 * (x * x + z * z); r[5] = 2 * (y * z - x * w);
    r[6] = 2 * (x * z - y * w);     r[7] = 2 * (y * z + x * w);     r[8] = 1 - 2 * (x * x + y * y);
}

static int is_affine(const float *g)
{
    return fabsf(g[12]) < 1e-4f && fabsf(g[13]) < 1e-4f && fabsf(g[14]) < 1e-4f &&
           fabsf(g[15] - 1.0f) < 1e-4f;
}

/* One side: rotation as a quaternion, S = R^T M, translation. A mirror is
 * kept in S, so the rotation is a proper one. */
static int split(const float *g, double *q, double *s, double *t, int *mirror)
{
    double m[9], r[9];
    int i, j, k;

    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++)
            m[i * 3 + j] = g[i * 4 + j];
        t[i] = g[i * 4 + 3];
    }
    *mirror = det3(m) < 0.0;
    if (*mirror)
        for (i = 0; i < 9; i++)
            m[i] = -m[i];
    if (!polar_rotation(m, r))
        return 0;
    for (i = 0; i < 3; i++)
        for (j = 0; j < 3; j++) {
            double v = 0.0;
            for (k = 0; k < 3; k++)
                v += r[k * 3 + i] * m[k * 3 + j];
            s[i * 3 + j] = *mirror ? -v : v;
        }
    quat_from(r, q);
    return 1;
}

static void prepare_group(Prepared *p, const float *a, const float *b, int *cut)
{
    int ma, mb;
    double dot, da, db, dt;

    p->ok = 0;
    if (memcmp(a, b, 16 * sizeof(float)) == 0)
        return;                                  /* nothing moved: drawn as it is */
    if (!is_affine(a) || !is_affine(b))
        return;
    if (!split(a, p->qa, p->sa, p->ta, &ma) || !split(b, p->qb, p->sb, p->tb, &mb) ||
        ma != mb) {
        *cut = 1;
        return;
    }
    dot = p->qa[0] * p->qb[0] + p->qa[1] * p->qb[1] + p->qa[2] * p->qb[2] +
          p->qa[3] * p->qb[3];
    if (dot < 0.0) {
        int i;
        for (i = 0; i < 4; i++)
            p->qb[i] = -p->qb[i];
        dot = -dot;
    }
    da = sqrt(p->ta[0] * p->ta[0] + p->ta[1] * p->ta[1] + p->ta[2] * p->ta[2]);
    db = sqrt(p->tb[0] * p->tb[0] + p->tb[1] * p->tb[1] + p->tb[2] * p->tb[2]);
    dt = sqrt((p->tb[0] - p->ta[0]) * (p->tb[0] - p->ta[0]) +
              (p->tb[1] - p->ta[1]) * (p->tb[1] - p->ta[1]) +
              (p->tb[2] - p->ta[2]) * (p->tb[2] - p->ta[2]));
    p->seen = 0;
    if (g_auto) {
        /* Where the camera is, seen from the object: what stays put when the
         * object only turns about itself is ta, and when the camera only
         * turns, this. Whichever moved less is the one that goes in a
         * straight line; the other goes round. */
        double m[2][9], at[2][3], dc = 0.0;
        int s, i, k, flat = 0;

        for (s = 0; s < 2; s++) {
            const float *g = s ? b : a;
            const double *t = s ? p->tb : p->ta;
            double x[9], d;

            for (i = 0; i < 3; i++)
                for (k = 0; k < 3; k++)
                    m[s][i * 3 + k] = g[i * 4 + k];
            d = det3(m[s]);
            flat |= fabs(d) < 1e-12;             /* no place to see it from */
            for (k = 0; k < 3; k++) {
                memcpy(x, m[s], sizeof x);
                for (i = 0; i < 3; i++)
                    x[i * 3 + k] = -t[i];
                at[s][k] = fabs(d) < 1e-12 ? 0.0 : det3(x) / d;
            }
        }
        /* In the camera's units, whatever the object is scaled by. */
        for (i = 0; i < 3; i++) {
            double v = 0.0;
            for (k = 0; k < 3; k++)
                v += m[1][i * 3 + k] * (at[1][k] - at[0][k]);
            dc += v * v;
        }
        dc = sqrt(dc);
        if (dc < dt && !flat) {
            memcpy(p->ta, at[0], sizeof p->ta);
            memcpy(p->tb, at[1], sizeof p->tb);
            p->seen = 1;
            dt = dc;
        }
        if (dot >= MAX_TURN_COS && g_moves_count) {
            size_t n = 0;
            while (n < MOVE_STEPS && dt > MOVE_STEP[n])
                n++;
            g_moves[n]++;
            g_moves_all++;
            if (dt > g_jump)
                g_moves_over++;
            else if (dt > g_move_max)
                g_move_max = dt;
        }
    }
    if (dot < MAX_TURN_COS ||
        dt > (g_jump > 0.0f ? (double)g_jump : MAX_MOVE * fmax(da, db) + 1e-3)) {
        *cut = 1;                                /* a jump, not motion */
        return;
    }
    p->ok = 1;
}

static void blend_group(const Prepared *p, double a, float *out)
{
    double q[4], r[9], s[9], n;
    int i, j, k;

    for (i = 0; i < 4; i++)
        q[i] = (1.0 - a) * p->qa[i] + a * p->qb[i];
    n = sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (i = 0; i < 4; i++)
        q[i] /= n;
    quat_to(q, r);
    for (i = 0; i < 9; i++)
        s[i] = (1.0 - a) * p->sa[i] + a * p->sb[i];
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++) {
            double v = 0.0;
            for (k = 0; k < 3; k++)
                v += r[i * 3 + k] * s[k * 3 + j];
            out[i * 4 + j] = (float)v;
        }
        out[i * 4 + 3] = (float)((1.0 - a) * p->ta[i] + a * p->tb[i]);
    }
    if (p->seen) {
        double at[3];

        for (i = 0; i < 3; i++)
            at[i] = (1.0 - a) * p->ta[i] + a * p->tb[i];
        for (i = 0; i < 3; i++)
            out[i * 4 + 3] = (float)-(out[i * 4] * at[0] + out[i * 4 + 1] * at[1] +
                                      out[i * 4 + 2] * at[2]);
    }
    out[12] = 0.0f;
    out[13] = 0.0f;
    out[14] = 0.0f;
    out[15] = 1.0f;
}

/* A matrix as 4 rows, whichever way the title loads it. */
static const float *four_rows(const float *m, float out[16])
{
    if (g_rows == 4)
        return m;
    memcpy(out, m, 12 * sizeof(float));
    out[12] = out[13] = out[14] = 0.0f;
    out[15] = 1.0f;
    return out;
}

/* Where a view-projection's camera is: the point its x, y and w rows all send
 * to 0. FALSE when they do not meet in one, as with an orthographic one. */
static int camera_at(const float *m, double out[3])
{
    const float *r[3];
    double a[9], b[9], d;
    int i, k;

    r[0] = m;
    r[1] = m + 4;
    r[2] = m + 12;
    for (i = 0; i < 3; i++)
        for (k = 0; k < 3; k++)
            a[i * 3 + k] = r[i][k];
    d = det3(a);
    if (fabs(d) < 1e-12)
        return 0;
    for (k = 0; k < 3; k++) {
        memcpy(b, a, sizeof b);
        for (i = 0; i < 3; i++)
            b[i * 3 + k] = -(double)r[i][3];
        out[k] = det3(b) / d;
    }
    return 1;
}

/* Whether the camera moved from a to b, or was put somewhere else. Between
 * the frames of a motion the rows are close enough to blend as they are: over
 * a turn of 3 degrees that is out by 0.03% in size, for every draw alike. */
static int camera_cut(const float *a, const float *b)
{
    double pa[3], pb[3], la, lb, dot, d2 = 0.0;
    int ca = camera_at(a, pa), cb = camera_at(b, pb), i;

    if (ca != cb)
        return 1;
    if (!ca)
        return memcmp(a + 12, b + 12, 4 * sizeof(float)) != 0;
    dot = (double)a[12] * b[12] + (double)a[13] * b[13] + (double)a[14] * b[14];
    la = (double)a[12] * a[12] + (double)a[13] * a[13] + (double)a[14] * a[14];
    lb = (double)b[12] * b[12] + (double)b[13] * b[13] + (double)b[14] * b[14];
    if (dot < 0.70710678 * sqrt(la * lb))
        return 1;                                /* turned over 45 degrees */
    for (i = 0; i < 3; i++)
        d2 += (pb[i] - pa[i]) * (pb[i] - pa[i]);
    return g_jump > 0.0f && d2 > (double)g_jump * g_jump;
}

static const float *regs_of(const InterpList *l, int i)
{
    return l->regs + (size_t)i * (size_t)g_nregs * 4;
}

/* The cameras of a frame in world space: each view-projection drawn through,
 * by target. */
#define MAX_CAMERAS 32
typedef struct {
    const float *vp;
    const void  *target;
    int          ff;                             /* fixed function: paired with its kind,
                                                  * whose transforms it is blended from */
    int          draw;                           /* the first through it */
    int          pair;                           /* that draw's in the frame before */
} InterpCamera;

static int camera_of(InterpCamera *cams, int *n, const InterpList *l, int i)
{
    int ff = l->draws[i].ff, c;
    const float *vp = ff ? l->ff[i].vp : regs_of(l, i);
    const void *target = l->draws[i].key.target;

    for (c = *n - 1; c >= 0; c--)
        if (cams[c].target == target && cams[c].ff == ff &&
            memcmp(cams[c].vp, vp, 16 * sizeof(float)) == 0)
            return c;
    if (*n >= MAX_CAMERAS)
        return -1;
    cams[*n].vp = vp;
    cams[*n].target = target;
    cams[*n].ff = ff;
    cams[*n].draw = i;
    cams[*n].pair = -1;
    return (*n)++;
}

/* World space: where each draw's camera was in the frame before. The camera is
 * all that moves a piece of the level, so a piece needs no match of its own,
 * and must not depend on one: a title that clips its level on the CPU sends
 * different vertices every frame, and drawn through the new camera among
 * neighbours drawn through a blended one they come apart. Nor is a match's
 * camera the draw's: with a split screen one mesh is drawn through each
 * player's. A camera goes with the nearest of the frame before, on the same
 * target, that motion could have brought here. */
static void pair_cameras(InterpList *cur, const InterpList *prev)
{
    InterpCamera now[MAX_CAMERAS], was[MAX_CAMERAS];
    int nnow = 0, nwas = 0, i, c, k;

    for (i = 0; i < prev->ndraws; i++)
        if (prev->draws[i].reads_proj || prev->draws[i].ff)
            camera_of(was, &nwas, prev, i);
    for (i = 0; i < cur->ndraws; i++) {
        InterpDraw *d = &cur->draws[i];
        int had = nnow;

        d->cam = -1;
        if (!d->reads_proj && !d->ff)
            continue;
        c = camera_of(now, &nnow, cur, i);
        if (c < 0)
            continue;
        if (nnow > had) {
            double best = 0.0;

            for (k = 0; k < nwas; k++) {
                double pa[3], pb[3], far2 = 0.0;
                int j;

                if (was[k].target != now[c].target || was[k].ff != now[c].ff ||
                    camera_cut(was[k].vp, now[c].vp))
                    continue;
                if (camera_at(was[k].vp, pa) && camera_at(now[c].vp, pb))
                    for (j = 0; j < 3; j++)
                        far2 += (pb[j] - pa[j]) * (pb[j] - pa[j]);
                else
                    for (j = 0; j < 16; j++)
                        far2 += (double)(now[c].vp[j] - was[k].vp[j]) *
                                (now[c].vp[j] - was[k].vp[j]);
                if (now[c].pair < 0 || far2 < best) {
                    best = far2;
                    now[c].pair = was[k].draw;
                }
            }
            if (now[c].pair >= 0 && sqrt(best) > g_move_max &&
                fabs(now[c].vp[14]) + fabs(now[c].vp[13]) + fabs(now[c].vp[12]) > 0.0)
                g_move_max = sqrt(best);
        }
        d->cam = now[c].pair;
    }
}

/* Automatic: each fixed-function draw's own transforms, against the draw it was
 * matched with. A piece of the level that was not drawn in the frame before
 * has none, but moves as the pieces beside it do, which share its matrix. */
static void prepare_transforms(InterpList *cur, const InterpList *prev)
{
    int i, j, pass;

    if (g_groups < 1)
        return;
    for (pass = 0; pass < 2; pass++)
        for (i = 0; i < cur->ndraws; i++) {
            InterpDraw *d = &cur->draws[i];
            Prepared *p = &g_prep[i * g_groups];

            if (!d->ff)
                continue;
            if (!pass) {
                float ta[16], tb[16];
                int jump = 0;

                d->cam = -1;
                p->ok = 0;
                if (d->match < 0 || !prev->draws[d->match].ff)
                    continue;
                transpose((const float *)&prev->ff[d->match].world, ta);
                transpose((const float *)&cur->ff[i].world, tb);
                prepare_group(p, ta, tb, &jump);
                if (jump || camera_cut(prev->ff[d->match].vp, cur->ff[i].vp))
                    d->cut = 1;
                else
                    d->cam = d->match;
            } else if (d->cam < 0) {
                for (j = 0; j < cur->ndraws; j++)
                    if (cur->draws[j].ff && cur->draws[j].cam >= 0 &&
                        cur->draws[j].cam == cur->draws[j].match &&
                        cur->draws[j].key.target == d->key.target &&
                        memcmp(&cur->ff[j].world, &cur->ff[i].world, sizeof cur->ff[i].world) == 0 &&
                        memcmp(cur->ff[j].vp, cur->ff[i].vp, sizeof cur->ff[i].vp) == 0) {
                        d->cam = cur->draws[j].cam;
                        *p = g_prep[j * g_groups];
                        d->cut = 0;
                        break;
                    }
            }
        }
}

/* Match frame N (the list kept) to N-1 and get every matched 3D draw's
 * matrices ready; decide whether the frame can be interpolated. */
static int prepare_frame(void)
{
    InterpList *cur = &g_list[g_cur], *prev = &g_list[g_cur ^ 1];
    double prims3d = 0.0, matched = 0.0, cut = 0.0;
    int i, g;

    if (!cur->ndraws) {
        g_held_2d++;                             /* nothing drawn: a load, a fade */
        return 0;
    }
    if (!cur->whole || !prev->whole) {
        if (getenv("RECOMP_INTERP_DEBUG"))
            fprintf(stderr, "[INTERP] swap %lu held: this frame %s, %d draws; the one "
                    "before %s, %d draws\n", g_swaps + 1, cur->whole ? "whole" : "not whole",
                    cur->ndraws, prev->whole ? "whole" : "not whole", prev->ndraws);
        g_held_other++;
        return 0;
    }
    if (cur->ndraws * g_groups > g_prep_cap) {
        int n = cur->ndraws * g_groups * 2;
        Prepared *p = (Prepared *)realloc(g_prep, (size_t)n * sizeof *p);
        if (!p) {
            g_held_other++;
            return 0;
        }
        g_prep = p;
        g_prep_cap = n;
    }
    match_frames(cur, prev);
    if (g_world)
        pair_cameras(cur, prev);
    if (g_auto)
        prepare_transforms(cur, prev);
    for (i = 0; i < cur->ndraws; i++) {
        InterpDraw *d = &cur->draws[i];

        if (!d->key.uses_proj && !d->ff)
            continue;
        prims3d += d->key.prims;
        if (g_auto && d->ff) {
            if (d->cam >= 0 || d->cut)
                matched += d->key.prims;
            if (d->cut)
                cut += d->key.prims;
            continue;
        }
        if (g_world && (d->reads_proj || d->ff) && d->cam < 0) {
            matched += d->key.prims;             /* seen from somewhere new */
            cut += d->key.prims;
            d->cut = 1;
            continue;
        }
        if (d->ff) {                             /* the camera, and its own world matrix */
            matched += d->key.prims;
            if (g_groups > 0) {
                float ta[16], tb[16];
                int jump = 0;

                g_prep[i * g_groups].ok = 0;
                if (d->match >= 0 && prev->draws[d->match].ff) {
                    transpose((const float *)&prev->ff[d->match].world, ta);
                    transpose((const float *)&cur->ff[i].world, tb);
                    prepare_group(&g_prep[i * g_groups], ta, tb, &jump);
                }
            }
            continue;
        }
        if (g_world && !d->groups) {
            matched += d->key.prims;             /* the camera is all that moves it */
            continue;
        }
        if (d->match < 0)
            continue;
        matched += d->key.prims;
        {
            const float *a = regs_of(prev, d->match) + (KEEPS_PROJ ? 16 : 0);
            const float *b = regs_of(cur, i) + (KEEPS_PROJ ? 16 : 0);
            if (g_auto && d->proj >= 0 &&
                camera_cut(regs_of(prev, d->match), regs_of(cur, i)))
                d->cut = 1;
            for (g = 0; g < g_groups; g++) {
                float ta[16], tb[16];
                int jump = 0;
                if (g_auto) {
                    /* A bone past the ones a mesh has holds another's: only
                     * the first says the whole mesh jumped. */
                    g_prep[i * g_groups + g].ok = 0;
                    g_moves_count = g == 0;
                    if ((d->groups >> g) & 1u)
                        prepare_group(&g_prep[i * g_groups + g], a + g * 16, b + g * 16, &jump);
                    g_moves_count = 1;
                    if (jump && g == 0)
                        d->cut = 1;
                    continue;
                }
                if ((d->groups >> g) & 1u)
                    prepare_group(&g_prep[i * g_groups + g],
                                  four_rows(a + g * g_rows * 4, ta),
                                  four_rows(b + g * g_rows * 4, tb), &d->cut);
                else
                    g_prep[i * g_groups + g].ok = 0;
            }
        }
        if (d->cut)
            cut += d->key.prims;
    }
    if (prims3d <= 0.0) {
        g_held_2d++;
        return 0;
    }
    g_matched_sum += matched / prims3d;
    g_matched_frames++;
    if (matched / prims3d < MIN_MATCHED) {
        g_held_match++;
        return 0;
    }
    if (cut / prims3d > MAX_CUT) {
        static int debug = -1, said;
        if (debug < 0)
            debug = getenv("RECOMP_INTERP_DEBUG") != NULL;
        if (debug && said < 40) {
            fprintf(stderr, "[INTERP] swap %lu held as a cut: %.0f of %.0f 3D primitives\n",
                    g_swaps + 1, cut, prims3d);
            for (i = 0; i < cur->ndraws && said < 40; i++) {
                const InterpDraw *d = &cur->draws[i];
                if (d->cut) {
                    const float *a, *b;
                    if (d->match < 0)
                        continue;
                    a = regs_of(prev, d->match) + (KEEPS_PROJ ? 16 : 0);
                    b = regs_of(cur, i) + (KEEPS_PROJ ? 16 : 0);
                    fprintf(stderr, "[INTERP]   draw %d tier %d vs %lx prims %u: "
                            "t (%.2f %.2f %.2f) -> (%.2f %.2f %.2f)\n", i, d->tier,
                            (unsigned long)d->key.vs, d->key.prims, a[3], a[7], a[11],
                            b[3], b[7], b[11]);
                    said++;
                }
            }
        }
        g_held_cut++;
        return 0;
    }
    return 1;
}

/* Automatic: a draw's matrices into the registers its program reads. */
static void put_draw_registers(const InterpDraw *d, const float *regs)
{
    if (d->aff >= 0)
        d3d8_vsh_set_constant(d->aff, regs + 16, d->groups == 1u ? 4 : g_aff_count);
    if (d->proj >= 0)
        d3d8_vsh_set_constant(d->proj, regs, 4);
}

/* Draw i's registers at a: blended where it was matched and is 3D, N's
 * own otherwise -- set either way, since the draw before may have left
 * blended ones. */
static void set_draw_registers(int i, double a)
{
    const InterpList *cur = &g_list[g_cur], *prev = &g_list[g_cur ^ 1];
    const InterpDraw *d = &cur->draws[i];
    const float *b = regs_of(cur, i);
    float out[INTERP_MAX_REGS * 4];
    int blend = d->key.uses_proj && d->match >= 0 && !d->cut;
    int g, k;

    memcpy(out, b, (size_t)g_nregs * 4 * sizeof(float));
    if (g_world && d->cam >= 0) {
        const float *pa = regs_of(prev, d->cam);
        for (k = 0; k < 16; k++)
            out[k] = (float)((1.0 - a) * pa[k] + a * b[k]);
    }
    if (blend) {
        const float *pa = regs_of(prev, d->match);
        float *o = out;

        if (g_auto) {
            if (d->proj >= 0 && d->proj == prev->draws[d->match].proj)
                for (k = 0; k < 16; k++)
                    o[k] = (float)((1.0 - a) * pa[k] + a * b[k]);
            o += 16;
        } else if (g_proj >= 0) {
            /* The same kind of projection both sides (the last row says
             * perspective or not), or it is a change of view, not motion. */
            if (!g_world && d->reads_proj &&
                memcmp(pa + 12, b + 12, 4 * sizeof(float)) == 0)
                for (k = 0; k < 16; k++)
                    o[k] = (float)((1.0 - a) * pa[k] + a * b[k]);
            o += 16;
        }
        for (g = 0; g < g_groups; g++) {
            const Prepared *p = &g_prep[i * g_groups + g];
            if (p->ok) {
                float m[16];
                blend_group(p, a, m);
                memcpy(o + g * g_rows * 4, m, (size_t)g_rows * 4 * sizeof(float));
            }
        }
    }
    if (g_auto) {
        if (blend)
            put_draw_registers(d, out);
    } else if (g_proj >= 0) {
        d3d8_vsh_set_constant(g_proj, out, 4);
        if (g_aff_count)
            d3d8_vsh_set_constant(g_aff_first, out + 16, g_aff_count);
    } else if (g_aff_count) {
        d3d8_vsh_set_constant(g_aff_first, out, g_aff_count);
    }
}

static void lerp16(const D3DMATRIX *from, const D3DMATRIX *to, double a, D3DMATRIX *out)
{
    const float *f = (const float *)from, *t = (const float *)to;
    float *o = (float *)out;
    int k;

    for (k = 0; k < 16; k++)
        o[k] = (float)((1.0 - a) * f[k] + a * t[k]);
}

/* A fixed-function draw's transforms at a: the view and the projection term by
 * term, as the level's register is, so the two stay together; its world matrix
 * as an object's. */
static void set_draw_transforms(int i, double a)
{
    const InterpList *cur = &g_list[g_cur], *prev = &g_list[g_cur ^ 1];
    const InterpDraw *d = &cur->draws[i];
    IDirect3DDevice8 *dev = hle_d3d8_shadow_device();
    D3DMATRIX m;

    if (d->cam < 0)
        return;
    lerp16(&prev->ff[d->cam].view, &cur->ff[i].view, a, &m);
    host_SetTransform(dev, D3DTS_VIEW, &m);
    lerp16(&prev->ff[d->cam].proj, &cur->ff[i].proj, a, &m);
    host_SetTransform(dev, D3DTS_PROJECTION, &m);
    if (g_groups > 0 && g_prep[i * g_groups].ok) {
        float rows[16];

        blend_group(&g_prep[i * g_groups], a, rows);
        transpose(rows, (float *)&m);
        host_SetTransform(dev, D3DTS_WORLD, &m);
    }
}

/* Frame N's own back: the draws after it that are not blended use them, and so
 * does the title's next frame. */
static void restore_draw_transforms(int i)
{
    const InterpList *cur = &g_list[g_cur];
    IDirect3DDevice8 *dev = hle_d3d8_shadow_device();

    if (cur->draws[i].cam < 0)
        return;
    host_SetTransform(dev, D3DTS_VIEW, &cur->ff[i].view);
    host_SetTransform(dev, D3DTS_PROJECTION, &cur->ff[i].proj);
    host_SetTransform(dev, D3DTS_WORLD, &cur->ff[i].world);
}

/* ---------------------------------------------------------- drawing it */

static void redraw(double a)
{
    InterpList *cur = &g_list[g_cur];
    const float *c = hle_d3d8_interp_constants();
    int rec = hle_d3d8_interp_rec;
    size_t off;

    if (!xbox_D3D8InterpBegin()) {
        static int said;
        if (!said++) {
            fprintf(stderr, "[INTERP] the renderer has no second target; frame "
                    "interpolation off\n");
            fflush(stderr);
        }
        g_on = 0;
        return;
    }
    hle_d3d8_interp_rec = 0;                     /* what is drawn now is not kept */
    for (off = 0; off < cur->len; ) {
        op_header *h = (op_header *)(cur->ops + off);
        int ff = h->draw >= 0 && cur->draws[h->draw].ff;
        if (ff)
            set_draw_transforms(h->draw, a);
        else if (h->draw >= 0)
            set_draw_registers(h->draw, a);
        h->fn(h->size ? (const void *)(h + 1) : NULL);
        if (ff)
            restore_draw_transforms(h->draw);
        else if (g_auto && h->draw >= 0)
            put_draw_registers(&cur->draws[h->draw], regs_of(cur, h->draw));
        off += sizeof(op_header) + INTERP_ALIGN(h->size);
    }
    if (g_dump_prefix && g_swaps + 1 >= g_dump_from && g_dumped < 24) {
        char path[512];
        snprintf(path, sizeof path, "%s_i%05lu_%d.bmp", g_dump_prefix, g_swaps + 1, g_slot);
        if (hle_d3d8_dump_back_buffer(path) == 0) {
            g_dumped++;
            fprintf(stderr, "[INTERP] in-between frame %d before swap %lu (blend %.3f) "
                    "-> %s\n", g_slot, g_swaps + 1, a, path);
        }
    }
    /* Back to frame N's registers as it left them. */
    if (g_proj >= 0)
        d3d8_vsh_set_constant(g_proj, c + g_proj * 4, 4);
    if (g_aff_count)
        d3d8_vsh_set_constant(g_aff_first, c + g_aff_first * 4, g_aff_count);
    hle_d3d8_overlay_redraw();
    {
        /* The moment it goes to the screen. A present can then block --
         * a Vulkan swap chain waits there for an image to draw the next
         * frame into -- but this one is already on its way. */
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        g_presented_at = t.QuadPart;
    }
    xbox_D3D8InterpPresent();
    xbox_D3D8InterpEnd();
    hle_d3d8_interp_rec = rec;
    g_presents_total++;
    g_shown++;
}

/* The gate's wait, lent (xbox_Nv2aFlipGateSetIdle). In-between frame k of
 * n is due k/n of the way from the last frame shown to the vblank that
 * shows this one; it is started early by what a redraw has been costing,
 * so it lands on time, and given up if it would not be done before the
 * vblank. Its blend is for the moment it is shown. */
static long long gate_idle(long long now, long long release)
{
    LONGLONG span = release - g_last_present;

    if (!g_on || !g_last_present)
        return 0;
    if (!g_prepared) {
        g_prepared = 1;
        g_frame_ok = 0;
        if (hle_d3d8_capture_active() || hle_d3d8_movie_layer_shown())
            g_held_other++;
        else
        {
            unsigned long was[MOVE_STEPS + 1], over = g_moves_over;
            memcpy(was, g_moves, sizeof was);
            g_frame_ok = prepare_frame();
            /* Which frames went over the limit, and whether all of them did
             * (a cut) or the tail did (the limit is too low). */
            if (g_moves_over - over > 50 && getenv("RECOMP_INTERP_DEBUG")) {
                size_t n;
                fprintf(stderr, "[INTERP]   frame before swap %lu:", g_swaps + 1);
                for (n = 0; n < MOVE_STEPS; n++)
                    fprintf(stderr, " <=%g: %lu", MOVE_STEP[n], g_moves[n] - was[n]);
                fprintf(stderr, " more: %lu\n", g_moves[MOVE_STEPS] - was[MOVE_STEPS]);
            }
        }
    }
    if (!g_frame_ok || span <= g_qpf / 1000 || span > g_qpf / 10)
        return 0;
    while (g_slot < g_multiple) {
        LONGLONG due = g_last_present + span * g_slot / g_multiple;
        LONGLONG start = due - g_redraw_est;
        LARGE_INTEGER a, b;
        double alpha, ms;

        if (now < start)
            return start;
        if (now + g_redraw_est > release - g_qpf / 2000) {
            g_late += g_multiple - g_slot;       /* too late for the rest */
            g_slot = g_multiple;
            /* Nothing measured, so the estimate cannot correct itself: let
             * it fall back, or one slow redraw would hold every frame. */
            g_redraw_est -= g_redraw_est / 4;
            return 0;
        }
        alpha = (double)((now + g_redraw_est > due ? now + g_redraw_est : due) -
                         g_last_present) / (double)span;
        if (alpha > 1.0)
            alpha = 1.0;
        QueryPerformanceCounter(&a);
        redraw(alpha);
        QueryPerformanceCounter(&b);
        /* What a redraw costs up to its present, followed slowly, and never
         * taken as more than a quarter of the period: a frame that stalled
         * (a pipeline built, a page fault) is not what the next one costs. */
        {
            LONGLONG cost = g_presented_at - a.QuadPart;
            if (cost > span / 4)
                cost = span / 4;
            g_redraw_est = (g_redraw_est * 7 + cost) / 8;
        }
        ms = (double)(g_presented_at - a.QuadPart) * 1000.0 / (double)g_qpf;
        g_redraw_ms_sum += ms;
        g_redraws++;
        if (ms > g_redraw_ms_max)
            g_redraw_ms_max = ms;
        /* How far from its moment it reached the screen. */
        ms = fabs((double)(g_presented_at - due)) * 1000.0 / (double)g_qpf;
        g_off_ms_sum += ms;
        if (ms > g_off_ms_max)
            g_off_ms_max = ms;
        g_alpha_sum += alpha;
        g_slot++;
        if (!g_on)
            return 0;
        now = b.QuadPart;
    }
    return 0;
}

/* ---------------------------------------------------------- frame edges */

/* The registers: what the title or the settings say now. A change drops
 * what was kept, since its draws carry the old ones. */
static void follow_registers(void)
{
    int proj, first, count, rows, world, own;
    float jump, own_jump;

    d3d8_vsh_interp_registers(&proj, &first, &count);
    world = d3d8_vsh_interp_world_space(&rows, &jump);
    own = d3d8_vsh_interp_auto(&own_jump);
    if (own) {
        proj = -1;
        jump = own_jump;
    }
    if (count > INTERP_MAX_AFFINE)
        count = INTERP_MAX_AFFINE - INTERP_MAX_AFFINE % rows;
    g_jump = jump;
    if (own == g_auto && world == g_world && rows == g_rows && proj == g_proj && first == g_aff_first && count == g_aff_count && g_nregs)
        return;
    g_proj = proj;
    g_aff_first = first;
    g_aff_count = count;
    g_world = world;
    g_auto = own;
    g_rows = rows;
    g_groups = count / rows;
    g_nregs = (proj >= 0 || own ? 4 : 0) + count;
    list_retire(&g_list[0]);
    list_retire(&g_list[1]);
    {
        int i;
        for (i = 0; i < 2; i++) {
            free(g_list[i].regs);
            free(g_list[i].draws);
            free(g_list[i].ff);
            g_list[i].ff = NULL;
            g_list[i].regs = NULL;
            g_list[i].draws = NULL;
            g_list[i].cap_draws = 0;
        }
    }
    if (own) {
        fprintf(stderr, "[INTERP] blending the matrices each program reads, and %d "
                "bones from c%d\n", g_groups, first);
        fflush(stderr);
        return;
    }
    fprintf(stderr, "[INTERP] blending c%d-c%d as the %s, %s%d affine "
            "matrices of %d rows from c%d\n", proj, proj + 3,
            world ? "view and projection" : "projection", proj < 0 ? "(none) " : "",
            g_groups, rows, first);
    fflush(stderr);
}

void hle_d3d8_interp_init(void)
{
    static int done;
    LARGE_INTEGER f;
    int n;

    if (done)
        return;
    done = 1;
    n = recomp_config_int("RECOMP_FRAME_INTERP", "frame_interp", 0);
    if (n < 2)
        return;
    if (n > INTERP_MAX_MULTIPLE)
        n = INTERP_MAX_MULTIPLE;
    if (hle_d3d8_defer_on()) {
        fprintf(stderr, "[INTERP] frame interpolation is not combined with deferred "
                "frames (RECOMP_HLE_D3D8_DEFER); off\n");
        fflush(stderr);
        return;
    }
    QueryPerformanceFrequency(&f);
    g_qpf = f.QuadPart;
    g_redraw_est = g_qpf / 500;                  /* 2 ms until measured */
    g_multiple = n;
    g_on = 1;
    g_dump_prefix = getenv("RECOMP_INTERP_DUMP");
    if (g_dump_prefix && !*g_dump_prefix)
        g_dump_prefix = NULL;
    {
        const char *from = getenv("RECOMP_INTERP_DUMP_FROM");
        g_dump_from = from ? (unsigned long)atol(from) : 0;
    }
    xbox_Nv2aFlipGateSetIdle(gate_idle);
    fprintf(stderr, "[INTERP] frame interpolation: %d frames shown for each the title "
            "draws (RECOMP_FRAME_INTERP)\n", n);
    fflush(stderr);
}

void hle_d3d8_interp_frame_end(void)
{
    LARGE_INTEGER now;

    if (!g_multiple)
        return;
    QueryPerformanceCounter(&now);
    g_last_present = now.QuadPart;
    g_frames++;
    g_swaps++;
    if (!g_on) {
        if (hle_d3d8_interp_rec) {
            hle_d3d8_interp_rec = 0;
            list_retire(&g_list[0]);
            list_retire(&g_list[1]);
        }
        return;
    }
    follow_registers();
    /* The frame just shown becomes the one before; what the one before it
     * put off can happen now, since neither will be drawn again. */
    list_retire(&g_list[g_cur ^ 1]);
    g_cur ^= 1;
    list_retire(&g_list[g_cur]);
    g_list[g_cur].whole = 1;
    hle_d3d8_interp_rec = 1;
    hle_d3d8_interp_snapshot();
    g_prepared = 0;
    g_frame_ok = 0;
    g_slot = 1;
}

void hle_d3d8_interp_report(void)
{
    unsigned long held = g_held_2d + g_held_match + g_held_cut + g_held_other;

    if (!g_multiple)
        return;
    fprintf(stderr, "[INTERP] %dx: %lu frames, %lu in-between shown, %lu late; held "
            "%lu (%lu no 3D, %lu matched too little, %lu cut, %lu other); matched "
            "%.0f%% of 3D primitives; redraw %.2f ms average, %.2f worst; shown "
            "%.2f ms from its moment on average, %.2f worst; blend %.2f average%s\n",
            g_multiple, g_frames, g_shown, g_late, held, g_held_2d, g_held_match,
            g_held_cut, g_held_other,
            g_matched_frames ? g_matched_sum * 100.0 / (double)g_matched_frames : 0.0,
            g_redraws ? g_redraw_ms_sum / (double)g_redraws : 0.0, g_redraw_ms_max,
            g_redraws ? g_off_ms_sum / (double)g_redraws : 0.0, g_off_ms_max,
            g_redraws ? g_alpha_sum / (double)g_redraws : 0.0,
            g_on ? "" : " (off)");
    if (g_auto) {
        fprintf(stderr, "[INTERP]   matrices moved up to %.4g units in a frame; %lu of "
                "%lu moved over %.4g and were cut\n", g_move_max, g_moves_over,
                g_moves_all, (double)g_jump);
        if (getenv("RECOMP_INTERP_DEBUG")) {
            size_t n;
            fprintf(stderr, "[INTERP]   moves:");
            for (n = 0; n < MOVE_STEPS; n++)
                fprintf(stderr, " <=%g: %lu", MOVE_STEP[n], g_moves[n]);
            fprintf(stderr, " more: %lu\n", g_moves[MOVE_STEPS]);
        }
        memset(g_moves, 0, sizeof g_moves);
        g_moves_all = g_moves_over = 0;
    } else if (g_world)
        fprintf(stderr, "[INTERP]   the camera moved up to %.4g units in a frame (over "
                "%.4g is a cut)\n", g_move_max, (double)g_jump);
    fflush(stderr);
    g_move_max = 0.0;
    g_frames = g_shown = g_late = g_held_2d = g_held_match = g_held_cut = 0;
    g_held_other = 0;
    g_matched_sum = g_redraw_ms_sum = g_redraw_ms_max = 0.0;
    g_alpha_sum = g_off_ms_sum = g_off_ms_max = 0.0;
    g_redraws = g_matched_frames = 0;
}

