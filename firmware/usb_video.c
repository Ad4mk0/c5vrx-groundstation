/* C5VRX USB video: greyscale rows over the USB Serial/JTAG port.
 *
 * The receiver path (MODEM_DIAG -> PARLIO RX ring -> U85Q -> DAC) is not
 * touched. A lowest-priority task reads the raw IQ ring behind the RX DMA,
 * demodulates rows on the CPU (vidcap.c) and feeds them to the USB FIFO
 * (vstream.c); the PC rebuilds the picture (host/c5vrx_usbcam.py) and
 * writes it to a v4l2loopback /dev/videoN.
 *
 * Console: V stream on/off, B 8-bit <-> 4-bit pixels (restarts the stream). */
#include "receiver.h"
#include <stdio.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/usb_serial_jtag_ll.h"
#include "soc/ahb_dma_struct.h"
#include "vstream.h"

#define USBV_SLOTS 12                    /* queued rows: 12 x 332 B */
#define USBV_STALL_US 5000               /* no DMA progress: transport stopped */
#define USBV_YIELD_US 20000              /* let lower tasks and IDLE run (1 tick) */

static volatile bool s_on, s_four, s_restart;
static TaskHandle_t s_task;
static vs_t *s_vs;

/* Absolute RX byte count from the active ring descriptor. The descriptor
 * only gives the position modulo the ring, so the absolute value is the one
 * nearest to the timer estimate (40 bytes per us): a gap longer than the
 * ring (task preempted, 1-tick yield) cannot slip a whole ring. */
static uint32_t s_abs;
static int64_t s_abs_us, s_moved_us;

static uint32_t usbv_write_pos(void *ctx)
{
    (void)ctx;
    int64_t now = esp_timer_get_time();
    if (s_rx_dma_ch < 0 || s_rx_node_count < 4) return s_abs;
    int k = ring_node_index(AHB_DMA.channel[s_rx_dma_ch].in.in_dscr_bf0.val);
    if (k < 0) return s_abs;
    uint32_t off = (uint32_t)(s_rx_nodes[k].buffer - s_raw_ring);
    uint32_t est = s_abs + (uint32_t)((now - s_abs_us) * (IQ_RATE_HZ / 1000000u));
    uint32_t delta = (off - est) & (RAW_RING_BYTES - 1u);
    uint32_t abs = delta > RAW_RING_BYTES / 2u ? est + delta - RAW_RING_BYTES : est + delta;
    if ((int32_t)(abs - s_abs) <= 0) {
        abs = s_abs;                         /* never backwards */
    } else {
        s_moved_us = now;
    }
    s_abs = abs;
    s_abs_us = now;
    return abs;
}

static bool usbv_idle(void *ctx)
{
    (void)ctx;
    return s_on && !s_restart && esp_timer_get_time() - s_moved_us < USBV_STALL_US;
}

/* Non-blocking: whatever fits in the 64-byte FIFO now. Console printf from
 * other tasks may land between our chunks; the PC drops packets whose CRC
 * fails and prints the text. */
static size_t usbv_sink(void *ctx, const uint8_t *buf, size_t len)
{
    (void)ctx;
    if (!usb_serial_jtag_ll_txfifo_writable()) return 0;
    uint32_t n = usb_serial_jtag_ll_write_txfifo(buf, (uint32_t)len);
    usb_serial_jtag_ll_txfifo_flush();
    return n;
}

static void usbv_task(void *arg)
{
    (void)arg;
    vc_init();
    for (;;) {
        if (!s_on) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        vc_config_t cfg;
        vc_default_config(&cfg);
        bool four = s_four;
        size_t bytes = vs_memory(&cfg, USBV_SLOTS);
        void *mem = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        vs_t *vs = heap_caps_malloc(sizeof(*vs), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!mem || !vs) {
            printf("USBVIDEO refused memory need=%u free=%u\n", (unsigned)(bytes + sizeof(*vs)),
                   (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
            heap_caps_free(mem);
            heap_caps_free(vs);
            s_on = false;
            continue;
        }
        const vc_source_t src = { .ring = s_raw_ring, .mask = RAW_RING_BYTES - 1u,
                                  .safe_bytes = RAW_RING_BYTES - 3u * CONTROL_BYTES,
                                  .write_pos = usbv_write_pos, .idle = usbv_idle };
        s_abs_us = s_moved_us = esp_timer_get_time();
        vs_init(vs, &src, &cfg, (vs_sink_t){ usbv_sink, NULL }, four, mem, USBV_SLOTS);
        s_vs = vs;
        s_restart = false;
        printf("USBVIDEO on %ux%u/%u %s\n", cfg.width, cfg.height_pal, cfg.height_ntsc, four ? "4bit" : "8bit");
        int64_t yielded = esp_timer_get_time();
        while (s_on && !s_restart) {
            int r = vs_step(vs);
            int64_t now = esp_timer_get_time();
            if (r < 0 && r != VC_NO_ROW) {
                /* No signal, transport stopped (menu, calibration) or relock. */
                vTaskDelay(pdMS_TO_TICKS(5));
                yielded = now;
            } else if (now - yielded > USBV_YIELD_US) {
                vTaskDelay(1);
                yielded = esp_timer_get_time();
            }
        }
        s_vs = NULL;
        vTaskDelay(pdMS_TO_TICKS(20));        /* let the FIFO drain before text */
        printf("USBVIDEO off frames=%lu packets=%lu kB=%lu\n", (unsigned long)vs->frames,
               (unsigned long)vs->packets, (unsigned long)(vs->bytes / 1000u));
        heap_caps_free(mem);
        heap_caps_free(vs);
    }
}

void usb_video_toggle(void)
{
    s_on = !s_on;
    if (s_on && s_task) xTaskNotifyGive(s_task);
}

void usb_video_toggle_depth(void)
{
    s_four = !s_four;
    if (s_on) s_restart = true;
    else printf("USBVIDEO depth=%s (V to start)\n", s_four ? "4bit" : "8bit");
}

void usb_video_print(void)
{
    vs_t *vs = s_vs;
    if (!vs) { printf("USBVIDEO off depth=%s\n", s_four ? "4bit" : "8bit"); return; }
    const vc_counters_t *n = &vs->trk.n;
    printf("USBVIDEO on std=%s depth=%s frames=%lu packets=%lu kB=%lu lines=%lu rows=%lu coasted=%lu "
           "misses=%lu fields=%lu locks=%lu lost=%lu overruns=%lu row_cost=%lu sync_q8=%ld blank_q8=%ld\n",
           vs->trk.std == VC_STD_PAL ? "PAL" : vs->trk.std == VC_STD_NTSC ? "NTSC" : "?", s_four ? "4bit" : "8bit",
           (unsigned long)vs->frames, (unsigned long)vs->packets, (unsigned long)(vs->bytes / 1000u),
           (unsigned long)n->lines, (unsigned long)n->rows, (unsigned long)n->coasted,
           (unsigned long)n->edge_misses, (unsigned long)n->fields, (unsigned long)n->locks,
           (unsigned long)n->lost, (unsigned long)n->overruns, (unsigned long)vs->trk.row_cost,
           (long)vs->trk.sync_q8, (long)vs->trk.blank_q8);
}

void usb_video_start(void)
{
    /* Priority 1: below every receiver task; it only uses spare CPU. */
    ESP_ERROR_CHECK(xTaskCreate(usbv_task, "usb_video", 5120, NULL, 1, &s_task) == pdPASS ? ESP_OK :
                    ESP_ERR_NO_MEM);
}
