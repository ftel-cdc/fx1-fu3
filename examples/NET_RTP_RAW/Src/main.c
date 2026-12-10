/**
 * @file    main.c
 * @brief   Uncompressed video over RTP (RFC 4175, RGB 8 bit) from DDR4 frame slots, zero copy (neon_rtp).
 * @details A simulated camera task stands in for the ISP: it takes a slot (neon_rtp_acquire), updates
 *          the picture (colour bars and gradient drawn once per slot, then per frame a moving box and a
 *          16-bit frame counter) and publishes it with a 90 kHz timestamp. neon_rtp's streaming task
 *          sends the newest frame; the MAC reads the pixels straight from DDR4.
 *          1. Self test (CONFIG_NET_RTP_SELF_TEST): PHY loopback, the board streams to its own address
 *             and receives the packets through lwIP: RTP sequence without gap, marker per frame, RFC
 *             4175 line headers inside the frame, every pixel equal to the slot, every frame complete.
 *          2. Streaming (CONFIG_NET_RTP_STREAM_SECONDS): on the LAN to CONFIG_NET_RTP_DEST_IP:PORT, the
 *             SDP for the receiver printed on the console; 'q' on the console ends it.
 *          When the ISP output is ready, the camera task becomes: acquire, ISP job into the slot
 *          (640 x 640 RGB888, stride = width * 3), publish.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_net.h"
#include "neon_rtp.h"
#include "neon_freertos_fx1.h"
#include "sdkconfig.h"
#include "fx1_fw.h"
#include "FreeRTOS.h"
#include "task.h"
#include "lwip/ip4_addr.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "lwip/udp.h"
#include <stddef.h>
#include <string.h>

#if !defined(FX1_PLATFORM_FPGA)
#error "NET_RTP_RAW uses the FPGA frame buffers (FX1_FPGA_FRAME_BUF_BASE)"
#endif

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define RAW_WIDTH ((uint32_t)CONFIG_NET_RTP_WIDTH)
#define RAW_HEIGHT ((uint32_t)CONFIG_NET_RTP_HEIGHT)
#define RAW_PIXEL_BYTES 3U
#define RAW_LINE_BYTES (RAW_WIDTH * RAW_PIXEL_BYTES)
#define RAW_FRAME_BYTES (RAW_LINE_BYTES * RAW_HEIGHT)
#define RAW_SLOT_STRIDE ((RAW_FRAME_BYTES + 4095U) & ~4095U)
#define RAW_SLOTS ((uint32_t)CONFIG_NET_RTP_SLOTS)
#define RAW_BOX_PIXELS 64U
#define RAW_BOX_STEP 8U
#define RAW_COUNTER_BITS 16U
#define RAW_COUNTER_CELL 8U
#define RAW_NO_POSITION 0xFFFFFFFFUL
#define RAW_TASK_STACK_WORDS 2048U
#define RAW_TASK_PRIORITY 2U
#define RAW_CAMERA_PRIORITY 3U
#define RAW_STEP_TIMEOUT_MS 10000U
#define RAW_STATS_PERIOD_MS 5000U
#define RAW_FAIL_BASE 0xC400U
#define RAW_RTP_FIXED_BYTES 12U
#define RAW_RTP_EXT_BYTES 2U
#define RAW_LINE_HEADER_BYTES 6U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/** Self test receiver (lwIP UDP callback, tcpip thread). */
typedef struct {
    uint32_t packets;
    uint32_t frames_ok;
    uint32_t frames_bad;
    uint32_t sequence_gaps;
    uint32_t pixel_mismatches;
    uint32_t malformed;
    uint32_t unknown_frames;
    uint32_t have_sequence;
    uint32_t next_sequence;
    uint32_t in_frame;
    uint32_t frame_timestamp;
    uint32_t frame_bytes;
    uint32_t frame_error;
    uint32_t frame_slot;
} raw_rx_t;

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static neon_net_handle_t *net;
static neon_rtp_handle_t *rtp;
static uint32_t checks;
static uint32_t failures;
static uint8_t line_buffer[RAW_LINE_BYTES];
static uint32_t box_position[NEON_RTP_SLOTS_MAX];
/* Timestamp of the frame last published from each slot (self test: packet -> slot). */
static volatile uint32_t slot_timestamp[NEON_RTP_SLOTS_MAX];
static volatile uint32_t slot_published[NEON_RTP_SLOTS_MAX];
static volatile uint32_t camera_run;
static volatile uint32_t camera_alive;
static volatile uint32_t camera_frames;
static volatile uint32_t camera_misses;
static raw_rx_t rx;
static uint8_t rx_packet[1500];

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static int raw_run(void);
static void raw_task(void *argument);
static void raw_log(const char *text);
static void raw_log_value(const char *text, uint32_t value, const char *unit);
static void raw_check(int ok, const char *name);
static int raw_parse_ip(const char *text, uint8_t out[4]);
static uint8_t *raw_slot(uint32_t slot);
static void raw_background_pixel(uint32_t x, uint32_t y, uint8_t *rgb);
static void raw_fill_backgrounds(void);
static void raw_draw_box(uint8_t *frame, uint32_t x0, int on);
static void raw_draw_counter(uint8_t *frame, uint32_t value);
static void raw_camera_task(void *argument);
static int raw_camera_start(void);
static void raw_camera_stop(void);
static neon_status_t raw_bring_up(uint32_t loopback);
static neon_status_t raw_rtp_open(const uint8_t ip[4], const uint8_t mac[6], uint32_t kbps);
static void raw_rtp_close(void);
static void raw_print_stats(const char *what);
static void raw_rx_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port);
static void raw_self_test(void);
static void raw_stream(void);
static void raw_print_sdp(const neon_net_info_t *info);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/**
 * @brief Start the scheduler with the example's task (neon_net starts the tcpip thread).
 * @return Does not return.
 */
int main(void) {
    NEON_FX1_FreeRTOS_Init();
    if (xTaskCreate(raw_task, "net_rtp_raw", RAW_TASK_STACK_WORDS, NULL, RAW_TASK_PRIORITY, NULL) != pdPASS) {
        return (int)RAW_FAIL_BASE;
    }
    vTaskStartScheduler();
    return (int)RAW_FAIL_BASE;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static void raw_task(void *argument) {
    (void)argument;
    fx1_exit(raw_run());
}

/**
 * @brief Prepare the slots, run the self test and the streaming phase.
 * @return 0 when every check passed, otherwise RAW_FAIL_BASE + the number of failed checks.
 */
static int raw_run(void) {
    raw_log("NET_RTP_RAW start: RFC 4175 RGB 8 bit, zero copy from DDR4, FreeRTOS + Ethernet IRQ");
    raw_log_value("width", RAW_WIDTH, " px");
    raw_log_value("height", RAW_HEIGHT, " px");
    raw_log_value("frame", RAW_FRAME_BYTES, " bytes");
    raw_check(RAW_SLOT_STRIDE * RAW_SLOTS <= FX1_FPGA_FRAME_BUF_SIZE, "frame slots fit FX1_FPGA_FRAME_BUF");
    const uint64_t fill_start = fx1_mtime();
    raw_fill_backgrounds();
    raw_log_value("background of every slot drawn in", (uint32_t)((fx1_mtime() - fill_start) / (FX1_MTIME_HZ / 1000U)),
                  " ms");
    raw_check(neon_net_init(&net, NEON_NET0) == NEON_OK, "neon_net_init");
#if defined(CONFIG_NET_RTP_SELF_TEST)
    raw_self_test();
#endif
    if (CONFIG_NET_RTP_STREAM_SECONDS > 0) {
        raw_stream();
    }
    raw_check(neon_net_deinit(net) == NEON_OK, "neon_net_deinit");
    raw_log_value("SUMMARY checks", checks, "");
    raw_log_value("SUMMARY failed", failures, "");
    return failures == 0U ? 0 : (int)(RAW_FAIL_BASE + failures);
}

static void raw_log(const char *text) {
    fx1_puts("[NET_RTP] ");
    fx1_puts(text);
    fx1_putc('\n');
}

static void raw_log_value(const char *text, uint32_t value, const char *unit) {
    fx1_puts("[NET_RTP] ");
    fx1_puts(text);
    fx1_putc('=');
    fx1_putdec(value);
    fx1_puts(unit);
    fx1_putc('\n');
}

static void raw_check(int ok, const char *name) {
    ++checks;
    fx1_puts(ok ? "[NET_RTP] PASS " : "[NET_RTP] FAIL ");
    fx1_putdec(checks);
    fx1_putc(' ');
    fx1_puts(name);
    fx1_putc('\n');
    if (!ok) {
        ++failures;
    }
}

static int raw_parse_ip(const char *text, uint8_t out[4]) {
    ip4_addr_t address;
    if (ip4addr_aton(text, &address) == 0) {
        return 0;
    }
    out[0] = ip4_addr1(&address);
    out[1] = ip4_addr2(&address);
    out[2] = ip4_addr3(&address);
    out[3] = ip4_addr4(&address);
    return 1;
}

static uint8_t *raw_slot(uint32_t slot) {
    return (uint8_t *)(uintptr_t)(FX1_FPGA_FRAME_BUF_BASE + RAW_SLOT_STRIDE * slot);
}

/* Top half: eight colour bars; bottom half: red grows to the right, green downwards, blue fixed. */
static void raw_background_pixel(uint32_t x, uint32_t y, uint8_t *rgb) {
    static const uint8_t bars[8][3] = {{255U, 255U, 255U}, {255U, 255U, 0U}, {0U, 255U, 255U}, {0U, 255U, 0U},
                                       {255U, 0U, 255U},   {255U, 0U, 0U},   {0U, 0U, 255U},   {16U, 16U, 16U}};
    if (y < RAW_HEIGHT / 2U) {
        const uint8_t *bar = bars[(x * 8U) / RAW_WIDTH];
        rgb[0] = bar[0];
        rgb[1] = bar[1];
        rgb[2] = bar[2];
    } else {
        rgb[0] = (uint8_t)((x * 255U) / (RAW_WIDTH - 1U));
        rgb[1] = (uint8_t)(((y - RAW_HEIGHT / 2U) * 255U) / (RAW_HEIGHT - RAW_HEIGHT / 2U));
        rgb[2] = 96U;
    }
}

/* Slot 0 line by line through a line buffer (word copies into DDR4), then copied to the others. */
static void raw_fill_backgrounds(void) {
    uint8_t *first = raw_slot(0U);
    for (uint32_t y = 0U; y < RAW_HEIGHT; ++y) {
        if (y == 0U || y >= RAW_HEIGHT / 2U) {
            for (uint32_t x = 0U; x < RAW_WIDTH; ++x) {
                raw_background_pixel(x, y, &line_buffer[x * RAW_PIXEL_BYTES]);
            }
        }
        memcpy(first + y * RAW_LINE_BYTES, line_buffer, RAW_LINE_BYTES);
    }
    for (uint32_t slot = 1U; slot < RAW_SLOTS; ++slot) {
        memcpy(raw_slot(slot), first, RAW_FRAME_BYTES);
    }
    for (uint32_t slot = 0U; slot < NEON_RTP_SLOTS_MAX; ++slot) {
        box_position[slot] = RAW_NO_POSITION;
    }
}

/* The moving box (white) at column x0, centred vertically, or the background back in its place. */
static void raw_draw_box(uint8_t *frame, uint32_t x0, int on) {
    const uint32_t y0 = (RAW_HEIGHT - RAW_BOX_PIXELS) / 2U;
    for (uint32_t y = y0; y < y0 + RAW_BOX_PIXELS; ++y) {
        for (uint32_t x = x0; x < x0 + RAW_BOX_PIXELS; ++x) {
            uint8_t rgb[3] = {255U, 255U, 255U};
            if (!on) {
                raw_background_pixel(x, y, rgb);
            }
            memcpy(&line_buffer[(x - x0) * RAW_PIXEL_BYTES], rgb, RAW_PIXEL_BYTES);
        }
        memcpy(frame + y * RAW_LINE_BYTES + x0 * RAW_PIXEL_BYTES, line_buffer, RAW_BOX_PIXELS * RAW_PIXEL_BYTES);
    }
}

/* Frame counter in the top-left corner: one 8 x 8 cell per bit, MSB first, white = 1, black = 0. */
static void raw_draw_counter(uint8_t *frame, uint32_t value) {
    for (uint32_t bit = 0U; bit < RAW_COUNTER_BITS; ++bit) {
        const uint8_t level = ((value >> (RAW_COUNTER_BITS - 1U - bit)) & 1U) != 0U ? 255U : 0U;
        memset(&line_buffer[bit * RAW_COUNTER_CELL * RAW_PIXEL_BYTES], level, RAW_COUNTER_CELL * RAW_PIXEL_BYTES);
    }
    for (uint32_t y = 0U; y < RAW_COUNTER_CELL; ++y) {
        memcpy(frame + y * RAW_LINE_BYTES, line_buffer, RAW_COUNTER_BITS * RAW_COUNTER_CELL * RAW_PIXEL_BYTES);
    }
}

/* Stands in for the ISP: one frame per period into the slot neon_rtp hands out, then publish. */
static void raw_camera_task(void *argument) {
    (void)argument;
    const TickType_t period = pdMS_TO_TICKS(1000U / (uint32_t)CONFIG_NET_RTP_FPS);
    TickType_t wake = xTaskGetTickCount();
    while (camera_run != 0U) {
        vTaskDelayUntil(&wake, period);
        uint32_t slot = NEON_RTP_NO_SLOT;
        uint8_t *frame = NULL;
        if (neon_rtp_acquire(rtp, 0U, &slot, &frame) != NEON_OK) {
            ++camera_misses;
            continue;
        }
        /* ISP integration: start the ISP job with output = frame (RGB888, stride RAW_LINE_BYTES)
         * here, wait for it, then publish; the slot content below is the stand-in picture. */
        const uint32_t frame_number = camera_frames;
        const uint32_t span = RAW_WIDTH - RAW_BOX_PIXELS;
        const uint32_t x = (frame_number * RAW_BOX_STEP) % (2U * span);
        const uint32_t box_x = x < span ? x : 2U * span - x;
        if (box_position[slot] != RAW_NO_POSITION) {
            raw_draw_box(frame, box_position[slot], 0);
        }
        raw_draw_box(frame, box_x, 1);
        box_position[slot] = box_x;
        raw_draw_counter(frame, frame_number);
        const uint32_t timestamp = neon_rtp_get_clock();
        slot_timestamp[slot] = timestamp;
        slot_published[slot] = 1U;
        if (neon_rtp_publish(rtp, slot, timestamp) == NEON_OK) {
            ++camera_frames;
        }
    }
    camera_alive = 0U;
    vTaskDelete(NULL);
}

static int raw_camera_start(void) {
    camera_run = 1U;
    camera_alive = 1U;
    if (xTaskCreate(raw_camera_task, "camera", 1024U, NULL, RAW_CAMERA_PRIORITY, NULL) != pdPASS) {
        camera_run = 0U;
        camera_alive = 0U;
        return 0;
    }
    return 1;
}

static void raw_camera_stop(void) {
    camera_run = 0U;
    while (camera_alive != 0U) {
        vTaskDelay(1);
    }
}

/* Static address; loopback: PHY loopback at a forced 100 Mbps (no LAN needed). */
static neon_status_t raw_bring_up(uint32_t loopback) {
    neon_net_config_t config;
    (void)neon_net_get_default_config(&config);
    memcpy(config.hostname, "fx1-net-rtp", sizeof("fx1-net-rtp"));
    config.ipv4_mode = NEON_NET_IPV4_STATIC;
    if (!raw_parse_ip(CONFIG_NET_RTP_STATIC_IP, config.ipv4_address) ||
        !raw_parse_ip(CONFIG_NET_RTP_STATIC_NETMASK, config.ipv4_netmask) ||
        !raw_parse_ip(CONFIG_NET_RTP_STATIC_GATEWAY, config.ipv4_gateway)) {
        return NEON_INVALID_PARAM;
    }
    if (loopback != 0U) {
        config.eth.phy_loopback = 1U;
        config.eth.autonegotiation = 0U;
        config.eth.speed_mbps = 100U;
    }
    neon_status_t status = neon_net_set_config(net, &config);
    if (status == NEON_OK) {
        status = neon_net_start(net);
    }
    if (status == NEON_OK) {
        status = neon_net_wait_ready(net, RAW_STEP_TIMEOUT_MS);
    }
    return status;
}

static neon_status_t raw_rtp_open(const uint8_t ip[4], const uint8_t mac[6], uint32_t kbps) {
    neon_rtp_config_t config;
    (void)neon_rtp_get_default_config(&config);
    config.width = RAW_WIDTH;
    config.height = RAW_HEIGHT;
    config.line_stride_bytes = RAW_LINE_BYTES;
    config.slot_base = raw_slot(0U);
    config.slot_stride_bytes = RAW_SLOT_STRIDE;
    config.slot_count = RAW_SLOTS;
    memcpy(config.destination_ip, ip, 4U);
    if (mac != NULL) {
        memcpy(config.destination_mac, mac, 6U);
    }
    config.destination_port = (uint16_t)CONFIG_NET_RTP_DEST_PORT;
    config.source_port = (uint16_t)CONFIG_NET_RTP_DEST_PORT;
    config.max_rate_kbps = kbps;
    neon_status_t status = neon_rtp_init(&rtp, net, &config);
    if (status == NEON_OK) {
        status = neon_rtp_start(rtp);
    }
    return status;
}

static void raw_rtp_close(void) {
    raw_check(neon_rtp_stop(rtp, RAW_STEP_TIMEOUT_MS) == NEON_OK, "neon_rtp_stop (every slot back from the MAC)");
    raw_check(neon_rtp_deinit(rtp) == NEON_OK, "neon_rtp_deinit");
}

static void raw_print_stats(const char *what) {
    neon_rtp_stats_t stats;
    if (neon_rtp_get_stats(rtp, &stats) != NEON_OK) {
        return;
    }
    fx1_puts("[NET_RTP] ");
    fx1_puts(what);
    fx1_puts(": camera ");
    fx1_putdec(camera_frames);
    fx1_puts(" (no slot ");
    fx1_putdec(camera_misses);
    fx1_puts("), published ");
    fx1_putdec(stats.frames_published);
    fx1_puts(", sent ");
    fx1_putdec(stats.frames_sent);
    fx1_puts(", replaced ");
    fx1_putdec(stats.frames_replaced);
    fx1_puts(", taken back ");
    fx1_putdec(stats.frames_taken_back);
    fx1_puts(", unrouted ");
    fx1_putdec(stats.frames_unrouted);
    fx1_puts(", aborted ");
    fx1_putdec(stats.frames_aborted);
    fx1_puts(", packets ");
    fx1_putdec(stats.packets_sent);
    fx1_puts(", MB ");
    fx1_putdec((uint32_t)(stats.payload_bytes_sent >> 20));
    fx1_puts(", last frame ms ");
    fx1_putdec(stats.last_frame_ms);
    fx1_puts(", ring waits ");
    fx1_putdec(stats.tx_ring_waits);
    fx1_puts(", pacing waits ");
    fx1_putdec(stats.pacing_waits);
    fx1_putc('\n');
}

/* Self test receiver: RTP + RFC 4175 checks, every pixel against the slot that carried the frame. */
static void raw_rx_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
    (void)arg;
    (void)pcb;
    (void)addr;
    (void)port;
    if (p == NULL) {
        return;
    }
    const u16_t length = pbuf_copy_partial(p, rx_packet, sizeof(rx_packet), 0U);
    (void)pbuf_free(p);
    ++rx.packets;
    if (length < RAW_RTP_FIXED_BYTES + RAW_RTP_EXT_BYTES + RAW_LINE_HEADER_BYTES || (rx_packet[0] & 0xC0U) != 0x80U) {
        ++rx.malformed;
        return;
    }
    const uint32_t marker = (rx_packet[1] & 0x80U) != 0U;
    const uint32_t timestamp = ((uint32_t)rx_packet[4] << 24) | ((uint32_t)rx_packet[5] << 16) |
                               ((uint32_t)rx_packet[6] << 8) | rx_packet[7];
    const uint32_t sequence = ((uint32_t)rx_packet[12] << 24) | ((uint32_t)rx_packet[13] << 16) |
                              ((uint32_t)rx_packet[2] << 8) | rx_packet[3];
    if (rx.have_sequence != 0U && sequence != rx.next_sequence) {
        ++rx.sequence_gaps;
        rx.frame_error = 1U;
    }
    rx.have_sequence = 1U;
    rx.next_sequence = sequence + 1U;
    if (rx.in_frame == 0U || timestamp != rx.frame_timestamp) {
        if (rx.in_frame != 0U) {
            ++rx.frames_bad; /* previous frame without its marker */
        }
        rx.in_frame = 1U;
        rx.frame_timestamp = timestamp;
        rx.frame_bytes = 0U;
        rx.frame_error = 0U;
        rx.frame_slot = NEON_RTP_NO_SLOT;
        for (uint32_t slot = 0U; slot < RAW_SLOTS; ++slot) {
            if (slot_published[slot] != 0U && slot_timestamp[slot] == timestamp) {
                rx.frame_slot = slot;
            }
        }
        if (rx.frame_slot == NEON_RTP_NO_SLOT) {
            ++rx.unknown_frames;
            rx.frame_error = 1U;
        }
    }
    /* Line headers (C bit: another follows), then the segments' pixels in the same order. */
    uint32_t header = RAW_RTP_FIXED_BYTES + RAW_RTP_EXT_BYTES;
    uint32_t data = header;
    uint32_t more = 1U;
    while (more != 0U) {
        if (data + RAW_LINE_HEADER_BYTES > length) {
            ++rx.malformed;
            rx.frame_error = 1U;
            return;
        }
        more = (rx_packet[data + 4U] & 0x80U) != 0U;
        data += RAW_LINE_HEADER_BYTES;
    }
    do {
        const uint32_t size = ((uint32_t)rx_packet[header] << 8) | rx_packet[header + 1U];
        const uint32_t line = (((uint32_t)rx_packet[header + 2U] & 0x7FU) << 8) | rx_packet[header + 3U];
        const uint32_t offset = (((uint32_t)rx_packet[header + 4U] & 0x7FU) << 8) | rx_packet[header + 5U];
        more = (rx_packet[header + 4U] & 0x80U) != 0U;
        header += RAW_LINE_HEADER_BYTES;
        if (size == 0U || size % RAW_PIXEL_BYTES != 0U || line >= RAW_HEIGHT ||
            offset + size / RAW_PIXEL_BYTES > RAW_WIDTH || data + size > length) {
            ++rx.malformed;
            rx.frame_error = 1U;
            return;
        }
        if (rx.frame_slot != NEON_RTP_NO_SLOT &&
            memcmp(&rx_packet[data], raw_slot(rx.frame_slot) + line * RAW_LINE_BYTES + offset * RAW_PIXEL_BYTES,
                   size) != 0) {
            ++rx.pixel_mismatches;
            rx.frame_error = 1U;
        }
        data += size;
        rx.frame_bytes += size;
    } while (more != 0U);
    if (marker != 0U) {
        if (rx.frame_error == 0U && rx.frame_bytes == RAW_FRAME_BYTES) {
            ++rx.frames_ok;
        } else {
            ++rx.frames_bad;
        }
        rx.in_frame = 0U;
    }
}

static void raw_self_test(void) {
    raw_log("self test: PHY loopback, stream to the own address, receive and check every pixel");
    raw_check(raw_bring_up(1U) == NEON_OK, "PHY loopback link up, static IPv4");
    neon_net_info_t info;
    (void)neon_net_get_info(net, &info);
    memset(&rx, 0, sizeof(rx));
    memset((void *)slot_published, 0, sizeof(slot_published));
    LOCK_TCPIP_CORE();
    struct udp_pcb *pcb = udp_new_ip_type(IPADDR_TYPE_V4);
    const int bound = pcb != NULL && udp_bind(pcb, IP4_ADDR_ANY, (u16_t)CONFIG_NET_RTP_DEST_PORT) == ERR_OK;
    if (bound) {
        udp_recv(pcb, raw_rx_recv, NULL);
    }
    UNLOCK_TCPIP_CORE();
    raw_check(bound, "receiver UDP port bound");
    raw_check(raw_rtp_open(info.ipv4_address, info.mac_address, CONFIG_NET_RTP_SELF_TEST_KBPS) == NEON_OK,
              "neon_rtp to the own address (own MAC, no ARP)");
    raw_check(raw_camera_start(), "camera task started");
    const uint32_t wanted = (uint32_t)CONFIG_NET_RTP_SELF_TEST_FRAMES;
    const uint32_t frame_ms = RAW_FRAME_BYTES * 8U / (uint32_t)CONFIG_NET_RTP_SELF_TEST_KBPS + 1U;
    const TickType_t start = xTaskGetTickCount();
    while (rx.frames_ok + rx.frames_bad < wanted &&
           xTaskGetTickCount() - start < pdMS_TO_TICKS((wanted + 3U) * (frame_ms + 1000U))) {
        vTaskDelay(pdMS_TO_TICKS(100U));
    }
    raw_camera_stop();
    raw_print_stats("self test");
    raw_rtp_close();
    vTaskDelay(pdMS_TO_TICKS(200U)); /* the last packets through the loopback */
    LOCK_TCPIP_CORE();
    if (pcb != NULL) {
        udp_remove(pcb);
    }
    UNLOCK_TCPIP_CORE();
    raw_log_value("rx packets", rx.packets, "");
    raw_log_value("rx frames complete and equal", rx.frames_ok, "");
    raw_log_value("rx frames bad", rx.frames_bad, "");
    raw_log_value("rx sequence gaps", rx.sequence_gaps, "");
    raw_log_value("rx pixel mismatches (packets)", rx.pixel_mismatches, "");
    raw_log_value("rx malformed", rx.malformed, "");
    raw_log_value("rx frames of unknown timestamp", rx.unknown_frames, "");
    raw_check(rx.frames_ok >= wanted, "frames received complete (every line, every pixel equal to the slot)");
    raw_check(rx.frames_bad == 0U && rx.sequence_gaps == 0U && rx.pixel_mismatches == 0U && rx.malformed == 0U,
              "no bad frame, sequence gap, pixel mismatch or malformed packet");
    neon_net_stats_t net_stats;
    (void)neon_net_get_stats(net, &net_stats);
    raw_log_value("eth rx_frames", net_stats.eth.rx_frames, "");
    raw_log_value("eth tx_frames", net_stats.eth.tx_frames, "");
    raw_log_value("rx_no_buffer", net_stats.rx_no_buffer, "");
    raw_check(neon_net_stop(net) == NEON_OK, "neon_net_stop");
}

/* SDP for ffmpeg/ffplay (RFC 4175 receiver, sampling=RGB). */
static void raw_print_sdp(const neon_net_info_t *info) {
    raw_log("receiver SDP (save as fx1_rtp_raw.sdp; ffplay -protocol_whitelist file,udp,rtp -i fx1_rtp_raw.sdp):");
    fx1_puts("v=0\no=- 0 0 IN IP4 ");
    for (uint32_t i = 0U; i < 4U; ++i) {
        fx1_putdec(info->ipv4_address[i]);
        fx1_putc(i < 3U ? '.' : '\n');
    }
    fx1_puts("s=FX1 NET_RTP_RAW\nc=IN IP4 0.0.0.0\nt=0 0\nm=video ");
    fx1_putdec((uint32_t)CONFIG_NET_RTP_DEST_PORT);
    fx1_puts(" RTP/AVP 96\na=rtpmap:96 raw/90000\na=fmtp:96 sampling=RGB; width=");
    fx1_putdec(RAW_WIDTH);
    fx1_puts("; height=");
    fx1_putdec(RAW_HEIGHT);
    fx1_puts("; depth=8; colorimetry=BT709; exactframerate=");
    fx1_putdec((uint32_t)CONFIG_NET_RTP_FPS);
    fx1_puts("\n");
}

static void raw_stream(void) {
    raw_log("streaming to " CONFIG_NET_RTP_DEST_IP " on the LAN ('q' on the console ends)");
    raw_check(raw_bring_up(0U) == NEON_OK, "link up, static IPv4");
    neon_net_info_t info;
    (void)neon_net_get_info(net, &info);
    raw_log_value("link Mbps", info.speed_mbps, "");
    uint8_t destination[4];
    raw_check(raw_parse_ip(CONFIG_NET_RTP_DEST_IP, destination), "receiver address");
    raw_check(raw_rtp_open(destination, NULL, CONFIG_NET_RTP_MAX_KBPS) == NEON_OK, "neon_rtp to the receiver (ARP)");
    raw_print_sdp(&info);
    camera_frames = 0U;
    camera_misses = 0U;
    raw_check(raw_camera_start(), "camera task started");
    const TickType_t start = xTaskGetTickCount();
    TickType_t report = start;
    neon_rtp_stats_t previous;
    (void)neon_rtp_get_stats(rtp, &previous);
    while (xTaskGetTickCount() - start < pdMS_TO_TICKS((uint32_t)CONFIG_NET_RTP_STREAM_SECONDS * 1000U)) {
        vTaskDelay(pdMS_TO_TICKS(50U));
        if (fx1_getc() == 'q') {
            raw_log("'q' on the console");
            break;
        }
        if (xTaskGetTickCount() - report >= pdMS_TO_TICKS(RAW_STATS_PERIOD_MS)) {
            neon_rtp_stats_t stats;
            (void)neon_rtp_get_stats(rtp, &stats);
            const uint32_t ms = (uint32_t)((xTaskGetTickCount() - report) * portTICK_PERIOD_MS);
            raw_print_stats("stream");
            raw_log_value("  frames/s x10", (stats.frames_sent - previous.frames_sent) * 10000U / ms, "");
            raw_log_value("  kbit/s", (uint32_t)((stats.payload_bytes_sent - previous.payload_bytes_sent) * 8U / ms),
                          "");
            previous = stats;
            report = xTaskGetTickCount();
        }
    }
    raw_camera_stop();
    raw_print_stats("stream end");
    neon_rtp_stats_t stats;
    (void)neon_rtp_get_stats(rtp, &stats);
    raw_check(stats.frames_sent > 0U && stats.frames_aborted == 0U, "frames sent to the receiver, none cut short");
    raw_rtp_close();
    raw_check(neon_net_stop(net) == NEON_OK, "neon_net_stop");
}
