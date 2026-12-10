/* vstream: vidcap rows -> packets -> non-blocking sink. See vstream.h. */
#include "vstream.h"
#include <string.h>

static unsigned max_height(const vc_config_t *cfg)
{
    return cfg->height_pal > cfg->height_ntsc ? cfg->height_pal : cfg->height_ntsc;
}

size_t vs_memory(const vc_config_t *cfg, unsigned slots)
{
    return max_height(cfg) + (size_t)slots * (VS_HEADER + cfg->width + 2u);
}

uint16_t vs_crc16(const uint8_t *p, size_t n)
{
    uint16_t crc = 0xFFFFu;
    while (n--) {
        crc ^= (uint16_t)(*p++ << 8);
        for (int k = 0; k < 8; ++k) crc = (uint16_t)(crc & 0x8000u ? (crc << 1) ^ 0x1021u : (unsigned)crc << 1);
    }
    return crc;
}

/* Waiting for the DMA or demodulating: keep the sink busy meanwhile. */
static bool idle_pump(void *ctx)
{
    vs_t *s = ctx;
    vs_pump(s);
    return s->outer->idle(s->outer->ctx);
}

static void poll_pump(void *ctx)
{
    vs_t *s = ctx;
    vs_pump(s);
    if (s->outer->poll) s->outer->poll(s->outer->ctx);
}

static uint32_t outer_write_pos(void *ctx)
{
    vs_t *s = ctx;
    return s->outer->write_pos(s->outer->ctx);
}

void vs_init(vs_t *s, const vc_source_t *src, const vc_config_t *cfg, vs_sink_t sink,
             bool four_bit, void *mem, unsigned slots)
{
    memset(s, 0, sizeof(*s));
    s->outer = src;
    s->src = *src;
    s->src.write_pos = outer_write_pos;
    s->src.idle = idle_pump;
    s->src.poll = poll_pump;
    s->src.ctx = s;
    vc_tracker_init(&s->trk, &s->src, cfg);
    s->sink = sink;
    s->four_bit = four_bit;
    s->done = mem;
    memset(s->done, 0, max_height(cfg));
    s->queue = (uint8_t *)mem + max_height(cfg);
    s->slots = slots;
    s->slot_bytes = VS_HEADER + cfg->width + 2u;
    s->pending_row = -1;
}

static void new_frame(vs_t *s)
{
    memset(s->done, 0, max_height(&s->trk.cfg));
    s->done_rows = 0;
    ++s->frame_seq;
}

void vs_pump(vs_t *s)
{
    while (s->count) {
        uint8_t *slot = s->queue + (size_t)s->head * s->slot_bytes;
        size_t len = VS_HEADER + (size_t)(slot[6] | slot[7] << 8) / (s->four_bit ? 2u : 1u) + 2u;
        size_t n = s->sink.write(s->sink.ctx, slot + s->head_sent, len - s->head_sent);
        s->head_sent += n;
        s->bytes += (uint32_t)n;
        if (s->head_sent < len) return;          /* sink full */
        s->head_sent = 0;
        s->head = (s->head + 1u) % s->slots;
        --s->count;
        ++s->packets;
    }
}

static void queue_row(vs_t *s, int row, uint32_t at)
{
    uint8_t *slot = s->queue + (size_t)((s->head + s->count) % s->slots) * s->slot_bytes;
    uint8_t *pix = slot + VS_HEADER;
    if (vc_demod_row(&s->trk, at, pix) != 0) return;
    unsigned w = s->trk.cfg.width, h = vc_height(&s->trk);
    if (s->on_row) s->on_row(s->on_row_ctx, row, at, pix);
    size_t payload = w;
    if (s->four_bit) {
        /* Round to 16 levels; the demodulator noise (~18/255) dithers it. */
        for (unsigned x = 0; x + 1u < w; x += 2u) {
            unsigned a = (pix[x] + 8u) >> 4, b = (pix[x + 1u] + 8u) >> 4;
            pix[x / 2u] = (uint8_t)((a > 15u ? 15u : a) << 4 | (b > 15u ? 15u : b));
        }
        payload = w / 2u;
    }
    slot[0] = VS_MAGIC0;
    slot[1] = VS_MAGIC1;
    slot[2] = (uint8_t)((s->four_bit ? VS_FLAG_4BIT : 0u) | (s->trk.std == VC_STD_PAL ? VS_FLAG_PAL : 0u));
    slot[3] = s->frame_seq;
    slot[4] = (uint8_t)row;
    slot[5] = (uint8_t)(row >> 8);
    slot[6] = (uint8_t)w;
    slot[7] = (uint8_t)(w >> 8);
    slot[8] = (uint8_t)h;
    slot[9] = (uint8_t)(h >> 8);
    uint16_t crc = vs_crc16(slot + 2, VS_HEADER - 2u + payload);
    slot[VS_HEADER + payload] = (uint8_t)crc;
    slot[VS_HEADER + payload + 1u] = (uint8_t)(crc >> 8);
    ++s->count;
    s->done[row] = 1;
    if (++s->done_rows >= h) {
        new_frame(s);
        ++s->frames;
    }
}

int vs_step(vs_t *s)
{
    int r = vc_next_line(&s->trk);
    /* The previous line is complete now that this line's edge was found. */
    int p = s->pending_row;
    s->pending_row = -1;
    if (p >= 0 && r != VC_ERR_OVERRUN && r != VC_ERR_STALLED && !s->done[p] && s->count < s->slots &&
        vc_row_fits(&s->trk, s->pending_at))
        queue_row(s, p, s->pending_at);
    if (r >= 0) {
        if (s->trk.std != s->std) {              /* PAL <-> NTSC: start over */
            s->std = s->trk.std;
            new_frame(s);
        }
        if (!s->done[r] && s->count < s->slots) {
            s->pending_row = r;
            s->pending_at = s->trk.at;
        }
    }
    vs_pump(s);
    return r;
}
