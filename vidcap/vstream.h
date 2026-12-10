/* vstream: vidcap rows -> packets -> a non-blocking byte sink (USB FIFO).
 *
 * One loop does everything on the single C5 core: vs_step() tracks one
 * video line, demodulates that line's row when the packet queue has room
 * and the row is still missing from the current frame, and pushes queued
 * bytes into the sink. The sink's speed therefore sets the frame rate;
 * rows a slow sink cannot take are simply picked up in later fields.
 *
 * Packet (little endian), one per row:
 *   0  u8  0xC5, u8 0x56            magic
 *   2  u8  flags: bit0 4-bit pixels (two per byte, high nibble first),
 *              bit1 PAL (else NTSC)
 *   3  u8  frame sequence (increments when every row was sent once)
 *   4  u16 row   6 u16 width   8 u16 height
 *   10 payload: width bytes (8-bit) or width/2 bytes (4-bit)
 *   .. u16 CRC-16/CCITT-FALSE over bytes 2 .. end of payload
 * Console text from other tasks may appear between packets; receivers
 * resynchronise on the magic and drop packets whose CRC fails. */
#pragma once
#include <stddef.h>
#include "vidcap.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VS_MAGIC0 0xC5u
#define VS_MAGIC1 0x56u
#define VS_HEADER 10u
#define VS_FLAG_4BIT 1u
#define VS_FLAG_PAL 2u

typedef struct {
    /* Non-blocking: accept up to len bytes, return how many were taken. */
    size_t (*write)(void *ctx, const uint8_t *buf, size_t len);
    void *ctx;
} vs_sink_t;

typedef struct {
    vc_tracker_t trk;
    vc_source_t src;              /* caller's source, idle/poll also feed the sink */
    const vc_source_t *outer;
    vs_sink_t sink;
    bool four_bit;
    uint8_t frame_seq;
    vc_std_t std;                 /* standard of the frame being filled */
    uint8_t *done;                /* per row: sent in this frame */
    unsigned done_rows;
    uint8_t *queue;               /* slots of slot_bytes */
    unsigned slots, slot_bytes, head, count;
    size_t head_sent;
    int pending_row;              /* row of the previous line, demodulated one line later */
    uint32_t pending_at;
    uint32_t frames, packets, bytes;
    /* Test hook (NULL in firmware): every queued row as 8-bit pixels. */
    void (*on_row)(void *ctx, int row, uint32_t edge, const uint8_t *pix);
    void *on_row_ctx;
} vs_t;

/* Memory needed for a configuration with `slots` queued rows. */
size_t vs_memory(const vc_config_t *cfg, unsigned slots);

/* mem: vs_memory() bytes, any alignment, owned by the caller. */
void vs_init(vs_t *s, const vc_source_t *src, const vc_config_t *cfg, vs_sink_t sink,
             bool four_bit, void *mem, unsigned slots);

/* Track one line, maybe queue its row, push bytes. Returns the
 * vc_next_line() result (row, VC_NO_ROW or VC_ERR_*); on an error the caller
 * should yield briefly (no signal, transport stopped). */
int vs_step(vs_t *s);

/* Push queued bytes only (e.g. while no signal). */
void vs_pump(vs_t *s);

uint16_t vs_crc16(const uint8_t *p, size_t n);

#ifdef __cplusplus
}
#endif
