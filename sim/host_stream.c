/* Host harness: the firmware streaming loop (vstream + vidcap) on a raw IQ
 * file, with the C5 ring, DMA timing and USB modelled.
 *
 * usage: host_stream in.bin out_prefix [width] [avg] [bytes_per_lookup] [usb_kBps] [four_bit]
 *
 * DMA: every pair lookup lets bytes_per_lookup bytes arrive (40 MB/s divided
 * by lookups per second: ~3.4 for ~12 M lookups/s); spinning lets 64 bytes
 * arrive; the write position is reported per 4092-byte GDMA descriptor.
 * The task yields 1 ms every 20 ms like the firmware task.
 * USB: the sink takes at most usb_kBps, through a 64-byte FIFO.
 * Console text is injected into the stream every 100 ms (resync test).
 *
 * Outputs: out_prefix.stream (the USB byte stream), and per completed frame
 * out_prefix_N.pgm + out_prefix_N.edges (rows as queued, for scoring). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vstream.h"

#define RING 32768u
#define DESC 4092u
#define FS 40e6

typedef struct {
    const uint8_t *file;
    uint32_t total;
    double now;                 /* bytes the DMA has written = time * 40 MHz */
    uint32_t copied, last_lookups;
    double per_lookup;
    uint8_t ring[RING];
} dma_t;

static dma_t dma;

static void advance(double bytes)
{
    dma.now += bytes;
    if (dma.now >= dma.total) dma.now = dma.total;
    uint32_t to = (uint32_t)dma.now;
    for (; dma.copied < to; ++dma.copied) dma.ring[dma.copied % RING] = dma.file[dma.copied];
}

static uint32_t wp(void *ctx)
{
    (void)ctx;
    uint32_t l = vc_lookups;
    advance((l - dma.last_lookups) * dma.per_lookup);
    dma.last_lookups = l;
    return (uint32_t)dma.now / DESC * DESC;
}

static bool idle(void *ctx)
{
    (void)ctx;
    advance(64.0);
    return dma.now < dma.total;
}

typedef struct {
    FILE *out;
    double rate;                /* bytes per DMA byte */
    double credit, last;
    double next_text;
} usb_t;

static size_t usb_write(void *ctx, const uint8_t *buf, size_t len)
{
    usb_t *u = ctx;
    u->credit += (dma.now - u->last) * u->rate;
    u->last = dma.now;
    if (u->credit > 64.0) u->credit = 64.0;      /* FIFO */
    size_t n = len < (size_t)u->credit ? len : (size_t)u->credit;
    fwrite(buf, 1, n, u->out);
    u->credit -= (double)n;
    return n;
}

typedef struct {
    const char *prefix;
    unsigned width, frame;
    uint8_t *img;
    uint32_t *edges;
} frames_t;

static void on_row(void *ctx, int row, uint32_t edge, const uint8_t *pix)
{
    frames_t *f = ctx;
    memcpy(f->img + (size_t)row * f->width, pix, f->width);
    f->edges[row] = edge;
}

static void dump(frames_t *f, unsigned height)
{
    char name[512];
    snprintf(name, sizeof name, "%s_%u.pgm", f->prefix, f->frame);
    FILE *o = fopen(name, "wb");
    fprintf(o, "P5\n%u %u\n255\n", f->width, height);
    fwrite(f->img, 1, (size_t)f->width * height, o);
    fclose(o);
    snprintf(name, sizeof name, "%s_%u.edges", f->prefix, f->frame);
    o = fopen(name, "wb");
    fwrite(f->edges, sizeof(uint32_t), height, o);
    fclose(o);
    ++f->frame;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s in.bin out_prefix [width] [avg] [bytes_per_lookup] [usb_kBps] [four_bit]\n", argv[0]);
        return 2;
    }
    FILE *fin = fopen(argv[1], "rb");
    if (!fin) { perror(argv[1]); return 1; }
    fseek(fin, 0, SEEK_END);
    long n = ftell(fin);
    fseek(fin, 0, SEEK_SET);
    uint8_t *file = malloc((size_t)n);
    if (fread(file, 1, (size_t)n, fin) != (size_t)n) { perror("read"); return 1; }
    fclose(fin);

    vc_init();
    vc_config_t cfg;
    vc_default_config(&cfg);
    if (argc > 3) cfg.width = (uint16_t)atoi(argv[3]);
    if (argc > 4) cfg.avg = (uint8_t)atoi(argv[4]);
    dma.file = file;
    dma.total = (uint32_t)n;
    dma.per_lookup = argc > 5 ? atof(argv[5]) : 3.4;
    double usb_kBps = argc > 6 ? atof(argv[6]) : 800.0;
    bool four = argc > 7 && atoi(argv[7]);
    advance(RING);

    char name[512];
    snprintf(name, sizeof name, "%s.stream", argv[2]);
    usb_t usb = { .out = fopen(name, "wb"), .rate = usb_kBps * 1e3 / FS, .last = dma.now, .next_text = 0 };
    vc_source_t src = { .ring = dma.ring, .mask = RING - 1u, .safe_bytes = RING - 3u * DESC,
                        .write_pos = wp, .idle = idle, .ctx = NULL };
    static vs_t vs;
    void *mem = malloc(vs_memory(&cfg, 16));
    vs_init(&vs, &src, &cfg, (vs_sink_t){ usb_write, &usb }, four, mem, 16);
    frames_t fr = { .prefix = argv[2], .width = cfg.width, .img = calloc((size_t)cfg.width * 288, 1),
                    .edges = calloc(288, sizeof(uint32_t)) };
    vs.on_row = on_row;
    vs.on_row_ctx = &fr;

    double last_yield = dma.now;
    uint32_t frames = 0;
    int errors[8] = {0};
    while (dma.now < dma.total) {
        int r = vs_step(&vs);
        if (r < 0 && r != VC_NO_ROW) {
            ++errors[-r & 7];
            advance(5e-3 * FS);                       /* firmware: vTaskDelay(5 ms) */
        }
        if (vs.frames != frames) { dump(&fr, vc_height(&vs.trk)); frames = vs.frames; }
        if (dma.now - last_yield > 20e-3 * FS) { advance(1e-3 * FS); last_yield = dma.now; }
        if (dma.now >= usb.next_text) {
            fprintf(usb.out, "HB t_s=%.0f stage=live gain=70 menu=0\n", dma.now / FS);
            usb.next_text = dma.now + 0.1 * FS;
        }
    }
    const vc_counters_t *c = &vs.trk.n;
    printf("seconds=%.3f frames=%u fps=%.1f packets=%u kB=%.0f lines=%u rows=%u coasted=%u misses=%u fields=%u "
           "locks=%u lost=%u overruns=%u nohsync=%d stalled=%d row_cost=%u std=%s\n",
           dma.total / FS, vs.frames, vs.frames / (dma.total / FS), vs.packets, vs.bytes / 1e3, c->lines, c->rows,
           c->coasted, c->edge_misses, c->fields, c->locks, c->lost, c->overruns, errors[1], errors[5],
           vs.trk.row_cost, vs.trk.std == VC_STD_PAL ? "PAL" : vs.trk.std == VC_STD_NTSC ? "NTSC" : "?");
    fclose(usb.out);
    return 0;
}
