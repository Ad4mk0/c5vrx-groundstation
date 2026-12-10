/* vidcap: CPU video rows from the C5VRX raw IQ ring. See vidcap.h. */
#include "vidcap.h"
#include <math.h>
#include <string.h>

#define PAIR_LIMIT 56            /* clamp per-pair step: |f| <= 8.75 MHz (FM clicks) */
#define EDGE_L 32                /* edge filter arm, pairs (1.6 us; front porch is 1.5-1.65 us) */
#define TRACK_HALF 12            /* tracking window, pairs each side (+-0.6 us) */
#define ACQ_HALF 24
#define SYNC_OFF 24              /* sync level window, samples after the edge */
#define SYNC_PAIRS 32            /* inside an equalising pulse too (2.35 us) */
#define BLANK_OFF 200            /* back porch window (burst averages out in FM) */
#define BLANK_PAIRS 80
#define MID_OFF 600              /* 15..18 us: inside a broad pulse, picture otherwise */
#define MID_PAIRS 64
#define MAX_MISSES 40
#define LINE_MAX 2600u
#define PERIOD_MIN (2500u << 8)
#define PERIOD_MAX (LINE_MAX << 8)
#define PERIOD_SPLIT (2551u << 8) /* NTSC 2542.2, PAL 2560.0 samples */
#define MAX_COAST 3000u          /* lines; beyond that relock instead */

volatile uint32_t vc_lookups;

static uint8_t s_phase[256];     /* phase of an I/Q byte, 256 = 2 pi */
static int8_t s_step[256];       /* wrapped phase difference -> clamped step */

void vc_default_config(vc_config_t *cfg)
{
    cfg->width = 320;
    cfg->height_pal = 288;
    cfg->height_ntsc = 240;
    cfg->skip_pal = 19;
    cfg->skip_ntsc = 13;
    cfg->avg = 4;
}

void vc_init(void)
{
    for (int b = 0; b < 256; ++b) {
        /* Nibbles are two's complement and floor-quantised: centre +0.5. */
        float i = (float)(((b >> 4) ^ 8) - 8) + .5f, q = (float)(((b & 15) ^ 8) - 8) + .5f;
        s_phase[b] = (uint8_t)((int)lrintf(atan2f(q, i) * (128.f / 3.14159265f)) & 255);
        int v = (int8_t)(uint8_t)b;
        s_step[b] = (int8_t)(v > PAIR_LIMIT ? PAIR_LIMIT : v < -PAIR_LIMIT ? -PAIR_LIMIT : v);
    }
}

static inline int32_t pair_step(const uint8_t *r, uint32_t m, uint32_t p)
{
    uint32_t w = *(const uint16_t *)(r + (p & m));
    return s_step[(uint8_t)(s_phase[w >> 8] - s_phase[w & 255u])];
}

/* Sum of n pair steps starting at even absolute position p. */
static int32_t psum(const vc_tracker_t *t, uint32_t p, int n)
{
    const uint8_t *r = t->src->ring;
    const uint32_t m = t->src->mask;
    int32_t s = 0;
    for (int k = 0; k < n; ++k, p += 2u) s += pair_step(r, m, p);
    vc_lookups += (uint32_t)n;
    return s;
}

static int need(const vc_tracker_t *t, uint32_t end, uint32_t oldest)
{
    const vc_source_t *s = t->src;
    uint32_t w;
    while ((int32_t)((w = s->write_pos(s->ctx)) - end) < 0)
        if (!s->idle(s->ctx)) return VC_ERR_STALLED;
    return w - oldest > s->safe_bytes ? VC_ERR_OVERRUN : 0;
}

/* Falling sync edge near centre: maximise level(before) - level(after),
 * each over EDGE_L pairs, with before-arm pairs capped at clamp (blank) so
 * the end of a bright line (picture -> front porch) cannot win.
 * Returns the edge, *strength in pair-step sums. */
static uint32_t edge_find(const vc_tracker_t *t, uint32_t centre, int half, int32_t clamp, int32_t *strength)
{
    enum { MAXN = 2 * ACQ_HALF + 2 * EDGE_L + 2 };
    int32_t cum[MAXN], cap[MAXN];
    int n = 2 * half + 2 * EDGE_L + 1;
    uint32_t base = (centre & ~1u) - 2u * (uint32_t)(half + EDGE_L);
    const uint8_t *r = t->src->ring;
    const uint32_t m = t->src->mask;
    int32_t s = 0, sc = 0;
    cum[0] = cap[0] = 0;
    for (int k = 0; k < n; ++k) {
        int32_t v = pair_step(r, m, base + 2u * (uint32_t)k);
        s += v;
        sc += v < clamp ? v : clamp;
        cum[k + 1] = s;
        cap[k + 1] = sc;
    }
    vc_lookups += (uint32_t)n;
    int32_t best = INT32_MIN;
    int bj = EDGE_L;
    for (int j = EDGE_L; j <= EDGE_L + 2 * half; ++j) {
        int32_t f = (cap[j] - cap[j - EDGE_L]) - (cum[j + EDGE_L] - cum[j]);
        if (f > best) { best = f; bj = j; }
    }
    *strength = best;
    return base + 2u * (uint32_t)bj;
}

/* Find H sync from p: lowest 4.8 us window over two lines, confirmed by
 * edges one and two lines later. */
static bool acquire(vc_tracker_t *t, uint32_t p)
{
    /* Cells are 8 pairs apart; half of each is read, enough to find sync. */
    enum { CELL = 8, READ = 4, CELLS = 2 * LINE_MAX / (2 * CELL), WIN = 12 };
    enum { EDGE_SPAN = 2u * (ACQ_HALF + EDGE_L) + 2u };
    int32_t cell[CELLS];
    p &= ~1u;
    if (need(t, p + CELLS * CELL * 2u, p) != 0) return false;
    for (int k = 0; k < CELLS; ++k) cell[k] = psum(t, p + (uint32_t)k * CELL * 2u, READ);
    int32_t run = 0, best = INT32_MAX;
    int bk = 0;
    for (int k = 0; k < CELLS; ++k) {
        run += cell[k];
        if (k >= WIN) run -= cell[k - WIN];
        if (k >= WIN - 1 && run < best) { best = run; bk = k - WIN + 1; }
    }
    /* Blank estimate for the edge clamp: the 20th percentile cell. Sync
     * is ~7 % of a line, porches ~10 %, picture sits at or above blank. */
    uint16_t hist[2 * PAIR_LIMIT + 1] = {0};
    for (int k = 0; k < CELLS; ++k) ++hist[cell[k] / READ + PAIR_LIMIT];
    int32_t clamp = -PAIR_LIMIT;
    for (unsigned acc = 0; clamp < PAIR_LIMIT && (acc += hist[clamp + PAIR_LIMIT]) < CELLS / 5u; ++clamp) {}
    /* Sync sits ~12 steps per pair below blank (-2.9 vs -1 MHz). */
    int32_t s1, s2, s3;
    uint32_t c1 = p + (uint32_t)bk * CELL * 2u;
    if (need(t, c1 + EDGE_SPAN, c1 - EDGE_SPAN) != 0) return false;
    uint32_t e1 = edge_find(t, c1, ACQ_HALF, clamp, &s1);
    if (s1 < EDGE_L * 4) return false;
    if (need(t, e1 + 2551u + EDGE_SPAN, e1 + 2551u - EDGE_SPAN) != 0) return false;
    uint32_t e2 = edge_find(t, e1 + 2551u, ACQ_HALF, clamp, &s2);
    int32_t d = (int32_t)(e2 - e1);
    if (s2 < EDGE_L * 4 || d < 2500 || d > (int32_t)LINE_MAX) return false;
    if (need(t, e2 + (uint32_t)d + EDGE_SPAN + BLANK_OFF + 2u * BLANK_PAIRS, e2 + (uint32_t)d - EDGE_SPAN) != 0)
        return false;
    uint32_t e3 = edge_find(t, e2 + (uint32_t)d, ACQ_HALF / 2, clamp, &s3);
    int32_t d2 = (int32_t)(e3 - e2);
    if (s3 < EDGE_L * 4 || d2 - d > 6 || d - d2 > 6) return false;
    t->edge = t->at = e3;
    t->frac_q8 = 0;
    t->period_q8 = (uint32_t)(d + d2) << 7;
    t->sync_q8 = (psum(t, e3 + SYNC_OFF, SYNC_PAIRS) << 8) / SYNC_PAIRS;
    t->blank_q8 = (psum(t, e3 + BLANK_OFF, BLANK_PAIRS) << 8) / BLANK_PAIRS;
    return true;
}

void vc_tracker_init(vc_tracker_t *t, const vc_source_t *src, const vc_config_t *cfg)
{
    memset(t, 0, sizeof(*t));
    t->cfg = *cfg;
    if (t->cfg.avg < 1) t->cfg.avg = 1;
    if (t->cfg.avg > 8) t->cfg.avg = 8;
    t->src = src;
    t->row_cost = 2u * LINE_MAX;   /* pessimistic until measured */
}

static int unlock(vc_tracker_t *t, int err)
{
    t->locked = false;
    t->in_field = false;
    if (err == VC_ERR_OVERRUN) ++t->n.overruns;
    if (err == VC_ERR_LOST) ++t->n.lost;
    return err;
}

unsigned vc_height(const vc_tracker_t *t)
{
    return t->std == VC_STD_PAL ? t->cfg.height_pal : t->std == VC_STD_NTSC ? t->cfg.height_ntsc : 0u;
}

int vc_next_line(vc_tracker_t *t)
{
    const vc_source_t *src = t->src;
    if (!t->locked) {
        uint32_t back = src->safe_bytes / 4u;
        if (back > 8192u) back = 8192u;
        if (!acquire(t, src->write_pos(src->ctx) - back)) return VC_ERR_NO_HSYNC;
        t->locked = true;
        t->in_field = false;
        t->broad = t->misses = 0;
        ++t->n.locks;
    }

    /* Caller was away (other tasks, USB): coast whole lines to recent data. */
    uint32_t lag = src->write_pos(src->ctx) - (t->edge + (t->period_q8 >> 8));
    if ((int32_t)lag > (int32_t)(src->safe_bytes - 3u * LINE_MAX)) {
        uint32_t lines = (lag - src->safe_bytes / 2u) / (t->period_q8 >> 8) + 1u;
        if (lines > MAX_COAST) return unlock(t, VC_ERR_OVERRUN);
        int32_t skip = t->frac_q8 + (int32_t)(lines * t->period_q8);   /* < 2^31 for MAX_COAST */
        t->edge += (uint32_t)(skip >> 8);
        t->frac_q8 = skip & 255;
        t->line_in_field += lines;
        t->n.coasted += lines;
    }
    int32_t rel = t->frac_q8 + (int32_t)t->period_q8;     /* Q8, from the last edge */
    uint32_t pred = (t->edge + (uint32_t)(rel >> 8)) & ~1u;
    uint32_t oldest = pred - 2u * (TRACK_HALF + EDGE_L) - 2u;
    int err = need(t, pred + 2u * (TRACK_HALF + EDGE_L) + 2u, oldest);
    if (err) return unlock(t, err);

    int32_t strength;
    uint32_t e = edge_find(t, pred, TRACK_HALF, t->blank_q8 >> 8, &strength);
    int32_t depth = t->blank_q8 - t->sync_q8;
    /* Trust an edge at half the expected step (EDGE_L pairs x depth). */
    if (depth > 256 && strength * 512 > EDGE_L * depth) {
        int32_t err_q8 = (int32_t)(e - t->edge) * 256 - rel;
        rel += err_q8 / 2;
        int32_t np = (int32_t)t->period_q8 + err_q8 / 32;
        t->period_q8 = np < (int32_t)PERIOD_MIN ? PERIOD_MIN : np > (int32_t)PERIOD_MAX ? PERIOD_MAX : (uint32_t)np;
        t->misses = 0;
    } else {
        ++t->n.edge_misses;
        if (++t->misses > MAX_MISSES) return unlock(t, VC_ERR_LOST);
    }
    t->edge += (uint32_t)(rel >> 8);
    t->frac_q8 = rel & 255;
    t->at = t->edge & ~1u;
    ++t->n.lines;

    /* Vertical: a broad pulse covers 15..18 us of the line. */
    if ((err = need(t, t->at + MID_OFF + 2u * MID_PAIRS, oldest)) != 0) return unlock(t, err);
    int32_t mid_q8 = (psum(t, t->at + MID_OFF, MID_PAIRS) << 8) / MID_PAIRS;
    if (mid_q8 < t->sync_q8 + depth / 2) {
        ++t->broad;
        return VC_NO_ROW;
    }
    /* Normal or equalising line: track the levels (IIR 1/8). */
    int32_t s = (psum(t, t->at + SYNC_OFF, SYNC_PAIRS) << 8) / SYNC_PAIRS;
    int32_t b = (psum(t, t->at + BLANK_OFF, BLANK_PAIRS) << 8) / BLANK_PAIRS;
    t->sync_q8 += (s - t->sync_q8) / 8;
    t->blank_q8 += (b - t->blank_q8) / 8;

    if (t->broad >= 2 && t->broad <= 4) {
        t->broad_lines = (uint8_t)t->broad;
        t->std = t->period_q8 < PERIOD_SPLIT ? VC_STD_NTSC : VC_STD_PAL;
        t->in_field = true;
        t->line_in_field = 0;
        ++t->n.fields;
    } else {
        ++t->line_in_field;
    }
    t->broad = 0;
    if (!t->in_field) return VC_NO_ROW;
    uint32_t skip = t->std == VC_STD_PAL ? t->cfg.skip_pal : t->cfg.skip_ntsc;
    uint32_t row = t->line_in_field - skip;
    return t->line_in_field >= skip && row < vc_height(t) ? (int)row : VC_NO_ROW;
}

bool vc_row_fits(const vc_tracker_t *t, uint32_t at)
{
    const vc_source_t *s = t->src;
    /* + one 4092-byte GDMA step: write_pos is only known per descriptor. */
    return s->write_pos(s->ctx) - at + t->row_cost + LINE_MAX + 4096u <= s->safe_bytes;
}

int vc_demod_row(vc_tracker_t *t, uint32_t at, uint8_t *dst)
{
    const vc_source_t *src = t->src;
    bool pal = t->std == VC_STD_PAL;
    uint32_t act_off = pal ? 420u : 376u, act_len = pal ? 2080u : 2104u;
    uint32_t start = at + act_off;
    int avg = t->cfg.avg;
    uint32_t w0 = src->write_pos(src->ctx);
    int err = need(t, start + act_len + 2u * (uint32_t)avg, at);
    if (err) return unlock(t, err);
    uint32_t step_q8 = (act_len << 8) / t->cfg.width;
    /* pixel = (level - blank) * 102 / (blank - sync): sync depth is 40 IRE, 255 = 100 IRE */
    int32_t dq = t->blank_q8 - t->sync_q8;
    if (dq < 64) dq = 64;
    int32_t mult = (102 << 16) / (dq * avg);
    int32_t off = t->blank_q8 * avg;
    const uint8_t *r = src->ring;
    const uint32_t m = src->mask;
    uint32_t x_q8 = 0;
    for (unsigned x = 0; x < t->cfg.width; ++x, x_q8 += step_q8) {
        uint32_t p = (start + (x_q8 >> 8)) & ~1u;
        int32_t s = 0;
        for (int k = 0; k < avg; ++k, p += 2u) s += pair_step(r, m, p);
        int32_t v = ((s * 256 - off) * mult) >> 16;
        dst[x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        if ((x & 63u) == 63u && src->poll) src->poll(src->ctx);
    }
    vc_lookups += (uint32_t)avg * t->cfg.width;
    /* The data must still be there after reading it. */
    uint32_t w1 = src->write_pos(src->ctx);
    if (w1 - at > src->safe_bytes) return unlock(t, VC_ERR_OVERRUN);
    /* write_pos moves per descriptor: the average of the steps is unbiased. */
    t->row_cost = (t->row_cost * 7u + (w1 - w0) + 4u) / 8u;
    ++t->n.rows;
    return 0;
}
