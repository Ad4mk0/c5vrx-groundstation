/* vidcap: greyscale video rows from the C5VRX raw IQ ring, with the CPU.
 *
 * The C5VRX realtime path (PARLIO RX -> ring -> BitScrambler U85Q -> DAC)
 * is untouched; this only reads the 40 MS/s raw ring behind the DMA.
 * Raw byte = I (signed 4 bit, high nibble) | Q (signed 4 bit, low nibble).
 *
 * Demodulator: each aligned sample pair (A = even byte, B = odd byte) gives
 * the phase step phase(B) - phase(A) over 25 ns, from a 256-entry phase
 * table. Steps inside pairs have independent quantisation noise, so their
 * sum averages; steps across pairs would only telescope. Only pairs needed
 * for sync tracking and the requested rows are read, so the cost is per
 * output pixel, not per 40 MS/s sample.
 *
 * Use: vc_tracker_init(), then call vc_next_line() once per video line; it
 * returns the output row of that line (or VC_NO_ROW), and vc_demod_row()
 * may then demodulate that row. The tracker locks, finds the field start,
 * and coasts over gaps when the caller was away (other tasks, USB).
 *
 * Portable C: no ESP-IDF headers; the same file builds in the host test. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const uint8_t *ring;          /* raw IQ ring, power-of-two size */
    uint32_t mask;                /* ring size - 1 */
    uint32_t safe_bytes;          /* max lag behind write_pos before data may be overwritten */
    /* Absolute count of completed bytes (wraps at 2^32). Byte at absolute
     * position p lives at ring[p & mask]. Called in a spin loop. */
    uint32_t (*write_pos)(void *ctx);
    /* Called while spinning for data; return false to give up (stalled
     * transport, menu open, ...). */
    bool (*idle)(void *ctx);
    /* Optional: called every 64 pixels while demodulating (feed a FIFO). */
    void (*poll)(void *ctx);
    void *ctx;
} vc_source_t;

typedef enum { VC_STD_UNKNOWN = 0, VC_STD_PAL = 1, VC_STD_NTSC = 2 } vc_std_t;

typedef struct {
    uint16_t width;               /* output pixels per line */
    uint16_t height_pal;          /* output rows per field */
    uint16_t height_ntsc;
    uint8_t  skip_pal;            /* lines after the last broad-pulse line before row 0 */
    uint8_t  skip_ntsc;
    uint8_t  avg;                 /* sample pairs summed per pixel (1..8) */
} vc_config_t;

typedef struct {
    uint32_t lines;               /* lines tracked */
    uint32_t edge_misses;         /* lines whose sync edge was not trusted */
    uint32_t coasted;             /* lines skipped because the caller fell behind */
    uint32_t fields;              /* field starts found */
    uint32_t locks;               /* successful acquisitions */
    uint32_t lost;                /* lock losses */
    uint32_t overruns;            /* DMA lapped the reader */
    uint32_t rows;                /* rows demodulated */
} vc_counters_t;

enum {
    VC_NO_ROW = -100,             /* line tracked; not a picture row */
    VC_ERR_NO_HSYNC = -1,         /* no periodic sync found (no signal?) */
    VC_ERR_OVERRUN = -3,          /* the DMA lapped the reader; relocking */
    VC_ERR_LOST = -4,             /* too many missed edges; relocking */
    VC_ERR_STALLED = -5,          /* source idle() gave up */
};

typedef struct {
    vc_config_t cfg;
    const vc_source_t *src;
    bool locked;
    uint32_t edge;                /* last sync edge, absolute */
    int32_t frac_q8;              /* fraction of a sample beyond edge */
    uint32_t period_q8;           /* line period, samples * 256 */
    uint32_t at;                  /* edge rounded to a pair: this line's origin */
    int32_t sync_q8, blank_q8;    /* demod levels, phase steps per pair * 256 */
    vc_std_t std;                 /* from the line period; valid once a field was found */
    bool in_field;                /* line_in_field is meaningful */
    unsigned broad, misses;
    uint32_t line_in_field;       /* lines since the last broad-pulse line */
    uint32_t row_cost;            /* DMA bytes that arrive while one row is demodulated */
    uint8_t broad_lines;          /* PAL: 3 = first field, 2 = second */
    vc_counters_t n;
} vc_tracker_t;

void vc_default_config(vc_config_t *cfg);

/* Builds the phase tables (static, 512 bytes). Call once before use. */
void vc_init(void);

void vc_tracker_init(vc_tracker_t *t, const vc_source_t *src, const vc_config_t *cfg);

/* Track the next line. Returns its output row (0 .. vc_height()-1),
 * VC_NO_ROW, or a VC_ERR_* (the tracker then relocks on the next call). */
int vc_next_line(vc_tracker_t *t);

/* Rows per field for the current standard (0 before the first field). */
unsigned vc_height(const vc_tracker_t *t);

/* Whether the line at `at` (t->at after vc_next_line() returned its row)
 * can be demodulated now without the DMA lapping the reader (depends on how
 * far behind the caller is and on the measured CPU cost). */
bool vc_row_fits(const vc_tracker_t *t, uint32_t at);

/* Demodulate the line at `at` into dst (width bytes, 0 = blanking level,
 * 255 = 100 IRE). Best called one line later, when the line is complete:
 * otherwise this waits for it. Returns 0 or a VC_ERR_*. */
int vc_demod_row(vc_tracker_t *t, uint32_t at, uint8_t *dst);

/* Pair lookups since boot (CPU cost; the host test clocks the DMA by it). */
extern volatile uint32_t vc_lookups;

#ifdef __cplusplus
}
#endif
