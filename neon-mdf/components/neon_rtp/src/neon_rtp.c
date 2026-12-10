/**
 * @file    neon_rtp.c
 * @brief   Neon RTP: RFC 4175 video from DRAM frame slots over UDP, zero copy (see neon_rtp.h).
 * @details Contexts:
 *          - producer task(s): neon_rtp_acquire/publish/cancel; slot state changes in short critical
 *            sections, free slots travel through a FreeRTOS queue of slot indices (created at init);
 *          - streaming task: takes the newest READY slot and hands it to its neon_rtp_stream (RFC 4175
 *            packetizer, neon_rtp_stream.c), pumping it under LOCK_TCPIP_CORE() (neon_net's driver
 *            owner) a batch at a time; it releases a slot once the driver's TX retirement counter passed
 *            the ticket of its last packet.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_rtp.h"
#include "neon_rtp_stream.h"
#include "fx1_fw.h"
#include "task.h"
#include "queue.h"
#include "lwip/netif.h"
#include "lwip/tcpip.h"
#include <stddef.h>
#include <string.h>

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
/* RFC 4175 RGB 8 bit: one pixel per 3-byte pgroup. */
#define RTP_PGROUP_BYTES 3U
/* Packets queued per core-lock hold: keeps the tcpip thread's latency low. */
#define RTP_BATCH_PACKETS 8U
#define RTP_IDLE_WAIT_MS 50U
/* A frame that cannot make progress for this long (TX halted, link down) is cut short. */
#define RTP_STALL_LIMIT_MS 2000U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef enum {
    RTP_SLOT_FREE = 0,
    RTP_SLOT_FILLING,
    RTP_SLOT_READY,
    RTP_SLOT_SENDING
} rtp_slot_state_t;

typedef struct {
    rtp_slot_state_t state;
    uint32_t timestamp;
    uint32_t ticket; /**< TX ticket of the frame's last packet. */
    uint32_t sealed; /**< every packet queued: the ticket is final. */
} rtp_slot_t;

struct neon_rtp_handle_s {
    uint32_t acquired;
    volatile uint32_t started;
    volatile uint32_t stop_requested;
    volatile uint32_t task_running;
    neon_rtp_config_t config;
    neon_net_handle_t *net;
    TaskHandle_t task;
    QueueHandle_t free_queue; /**< free slot indices (uint8_t), created at init */
    rtp_slot_t slots[NEON_RTP_SLOTS_MAX];
    uint32_t ready;   /**< newest READY slot or NEON_RTP_NO_SLOT */
    uint32_t sending; /**< slots in state SENDING */
    neon_rtp_stats_t stats;
    /* streaming task only (under the core lock) */
    neon_rtp_stream_t *stream; /**< RFC 4175 packetizer towards the receiver */
};

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static neon_rtp_handle_t rtp_handle;

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static int rtp_valid(const neon_rtp_handle_t *handle);
static uint8_t *rtp_slot_buffer(const neon_rtp_handle_t *handle, uint32_t slot);
static uint32_t rtp_slot_bytes(const neon_rtp_handle_t *handle);
static uint32_t rtp_now_ms(void);
static void rtp_free_slot(neon_rtp_handle_t *handle, uint32_t slot);
static void rtp_retire(neon_rtp_handle_t *handle, uint32_t retired);
static void rtp_publish_stats(neon_rtp_handle_t *handle, const neon_rtp_stream_stats_t *stream_stats);
static void rtp_send_frame(neon_rtp_handle_t *handle, uint32_t slot);
static void rtp_task(void *argument);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/** @copydoc neon_rtp_get_default_config */
neon_status_t neon_rtp_get_default_config(neon_rtp_config_t *config) {
    if (config == NULL) {
        return NEON_INVALID_PARAM;
    }
    memset(config, 0, sizeof(*config));
    config->format = NEON_RTP_FORMAT_RGB24;
    config->width = 640U;
    config->height = 480U;
    config->line_stride_bytes = 640U * RTP_PGROUP_BYTES;
    config->slot_stride_bytes = 640U * 480U * RTP_PGROUP_BYTES;
    config->slot_count = 4U;
    config->destination_port = NEON_RTP_DEFAULT_PORT;
    config->source_port = NEON_RTP_DEFAULT_PORT;
    config->payload_type = NEON_RTP_DEFAULT_PAYLOAD_TYPE;
    config->ssrc = 0x46583152UL; /* "FX1R" */
    config->max_rate_kbps = 80000U;
    config->task_priority = 3U;
    config->task_stack_words = 1024U;
    return NEON_OK;
}

/** @copydoc neon_rtp_init */
neon_status_t neon_rtp_init(neon_rtp_handle_t **handle, neon_net_handle_t *net, const neon_rtp_config_t *config) {
    if (handle == NULL || net == NULL || config == NULL) {
        return NEON_INVALID_PARAM;
    }
    *handle = NULL;
    const uint64_t line_bytes = (uint64_t)config->width * RTP_PGROUP_BYTES;
    if (config->format != NEON_RTP_FORMAT_RGB24 || config->width == 0U ||
        config->width > NEON_RTP_DIMENSION_MAX || config->height == 0U || config->height > NEON_RTP_DIMENSION_MAX ||
        config->line_stride_bytes < line_bytes ||
        config->slot_stride_bytes < (uint64_t)config->line_stride_bytes * config->height ||
        config->slot_base == NULL || config->slot_count < 2U || config->slot_count > NEON_RTP_SLOTS_MAX ||
        (uint64_t)(uintptr_t)config->slot_base + (uint64_t)config->slot_stride_bytes * config->slot_count >
            0x100000000ULL ||
        (config->destination_ip[0] | config->destination_ip[1] | config->destination_ip[2] |
         config->destination_ip[3]) == 0U ||
        config->destination_port == 0U || config->source_port == 0U || config->payload_type < 96U ||
        config->payload_type > 127U || config->task_priority >= (UBaseType_t)configMAX_PRIORITIES ||
        config->task_stack_words < (uint32_t)configMINIMAL_STACK_SIZE) {
        return NEON_INVALID_PARAM;
    }
    taskENTER_CRITICAL();
    const uint32_t taken = rtp_handle.acquired;
    rtp_handle.acquired = 1U;
    taskEXIT_CRITICAL();
    if (taken != 0U) {
        return NEON_BUSY;
    }
    neon_rtp_handle_t *rtp = &rtp_handle;
    memset((uint8_t *)rtp + sizeof(rtp->acquired), 0, sizeof(*rtp) - sizeof(rtp->acquired));
    rtp->config = *config;
    rtp->net = net;
    rtp->ready = NEON_RTP_NO_SLOT;
    rtp->free_queue = xQueueCreate(NEON_RTP_SLOTS_MAX, sizeof(uint8_t));
    neon_rtp_stream_config_t stream_config;
    (void)neon_rtp_stream_get_default_config(&stream_config);
    memcpy(stream_config.destination_ip, config->destination_ip, sizeof(stream_config.destination_ip));
    memcpy(stream_config.destination_mac, config->destination_mac, sizeof(stream_config.destination_mac));
    stream_config.destination_port = config->destination_port;
    stream_config.source_port = config->source_port;
    stream_config.payload_type = config->payload_type;
    stream_config.ssrc = config->ssrc;
    stream_config.max_rate_kbps = config->max_rate_kbps;
    LOCK_TCPIP_CORE();
    const neon_status_t opened =
        rtp->free_queue != NULL ? neon_rtp_stream_open(&rtp->stream, &stream_config) : NEON_ERROR;
    UNLOCK_TCPIP_CORE();
    if (opened != NEON_OK) {
        if (rtp->free_queue != NULL) {
            vQueueDelete(rtp->free_queue);
            rtp->free_queue = NULL;
        }
        taskENTER_CRITICAL();
        rtp->acquired = 0U;
        taskEXIT_CRITICAL();
        return opened == NEON_BUSY ? NEON_BUSY : NEON_ERROR;
    }
    for (uint32_t i = 0U; i < config->slot_count; ++i) {
        const uint8_t index = (uint8_t)i;
        rtp->slots[i].state = RTP_SLOT_FREE;
        (void)xQueueSend(rtp->free_queue, &index, 0);
    }
    *handle = rtp;
    return NEON_OK;
}

/** @copydoc neon_rtp_start */
neon_status_t neon_rtp_start(neon_rtp_handle_t *handle) {
    if (!rtp_valid(handle)) {
        return NEON_INVALID_PARAM;
    }
    if (handle->started != 0U || handle->task_running != 0U || neon_net_get_netif(handle->net) == NULL) {
        return NEON_BUSY;
    }
    handle->stop_requested = 0U;
    handle->task_running = 1U;
    if (xTaskCreate(rtp_task, "neon_rtp", (configSTACK_DEPTH_TYPE)handle->config.task_stack_words, handle,
                    handle->config.task_priority, &handle->task) != pdPASS) {
        handle->task_running = 0U;
        return NEON_ERROR;
    }
    handle->started = 1U;
    return NEON_OK;
}

/** @copydoc neon_rtp_acquire */
neon_status_t neon_rtp_acquire(neon_rtp_handle_t *handle, uint32_t timeout_ms, uint32_t *slot, uint8_t **buffer) {
    if (slot != NULL) {
        *slot = NEON_RTP_NO_SLOT;
    }
    if (!rtp_valid(handle) || slot == NULL || buffer == NULL) {
        return NEON_INVALID_PARAM;
    }
    uint8_t index = 0U;
    uint32_t taken = NEON_RTP_NO_SLOT;
    if (xQueueReceive(handle->free_queue, &index, pdMS_TO_TICKS(timeout_ms)) == pdPASS) {
        taken = index;
        taskENTER_CRITICAL();
        handle->slots[taken].state = RTP_SLOT_FILLING;
        taskEXIT_CRITICAL();
    } else {
        /* Every slot busy: take back the frame waiting to be sent, newest frames matter. */
        taskENTER_CRITICAL();
        if (handle->ready != NEON_RTP_NO_SLOT) {
            taken = handle->ready;
            handle->ready = NEON_RTP_NO_SLOT;
            handle->slots[taken].state = RTP_SLOT_FILLING;
            ++handle->stats.frames_taken_back;
        }
        taskEXIT_CRITICAL();
    }
    if (taken == NEON_RTP_NO_SLOT) {
        return NEON_TIMEOUT;
    }
    *slot = taken;
    *buffer = rtp_slot_buffer(handle, taken);
    return NEON_OK;
}

/** @copydoc neon_rtp_publish */
neon_status_t neon_rtp_publish(neon_rtp_handle_t *handle, uint32_t slot, uint32_t rtp_timestamp) {
    if (!rtp_valid(handle) || slot >= handle->config.slot_count) {
        return NEON_INVALID_PARAM;
    }
    /* Pixels written by the CPU (or a DMA master) become visible to the MAC before it is told. */
    fx1_dma_prepare(rtp_slot_buffer(handle, slot), rtp_slot_bytes(handle), FX1_DMA_TO_DEVICE);
    uint32_t replaced = NEON_RTP_NO_SLOT;
    neon_status_t status = NEON_OK;
    taskENTER_CRITICAL();
    if (handle->slots[slot].state != RTP_SLOT_FILLING) {
        status = NEON_INVALID_PARAM;
    } else {
        handle->slots[slot].state = RTP_SLOT_READY;
        handle->slots[slot].timestamp = rtp_timestamp;
        replaced = handle->ready;
        handle->ready = slot;
        if (replaced != NEON_RTP_NO_SLOT) {
            handle->slots[replaced].state = RTP_SLOT_FREE;
            ++handle->stats.frames_replaced;
        }
        ++handle->stats.frames_published;
    }
    taskEXIT_CRITICAL();
    if (status != NEON_OK) {
        return status;
    }
    if (replaced != NEON_RTP_NO_SLOT) {
        const uint8_t index = (uint8_t)replaced;
        (void)xQueueSend(handle->free_queue, &index, 0);
    }
    if (handle->task != NULL) {
        xTaskNotifyGive(handle->task);
    }
    return NEON_OK;
}

/** @copydoc neon_rtp_cancel */
neon_status_t neon_rtp_cancel(neon_rtp_handle_t *handle, uint32_t slot) {
    if (!rtp_valid(handle) || slot >= handle->config.slot_count) {
        return NEON_INVALID_PARAM;
    }
    taskENTER_CRITICAL();
    const int filling = handle->slots[slot].state == RTP_SLOT_FILLING;
    if (filling) {
        handle->slots[slot].state = RTP_SLOT_FREE;
    }
    taskEXIT_CRITICAL();
    if (!filling) {
        return NEON_INVALID_PARAM;
    }
    const uint8_t index = (uint8_t)slot;
    (void)xQueueSend(handle->free_queue, &index, 0);
    return NEON_OK;
}

/** @copydoc neon_rtp_get_clock */
uint32_t neon_rtp_get_clock(void) {
    const uint64_t now = fx1_mtime();
    const uint64_t seconds = now / FX1_MTIME_HZ;
    const uint64_t rest = now % FX1_MTIME_HZ;
    return (uint32_t)(seconds * NEON_RTP_CLOCK_HZ + rest * NEON_RTP_CLOCK_HZ / FX1_MTIME_HZ);
}

/** @copydoc neon_rtp_get_stats */
neon_status_t neon_rtp_get_stats(neon_rtp_handle_t *handle, neon_rtp_stats_t *stats) {
    if (!rtp_valid(handle) || stats == NULL) {
        return NEON_INVALID_PARAM;
    }
    taskENTER_CRITICAL();
    *stats = handle->stats;
    taskEXIT_CRITICAL();
    return NEON_OK;
}

/** @copydoc neon_rtp_stop */
neon_status_t neon_rtp_stop(neon_rtp_handle_t *handle, uint32_t timeout_ms) {
    if (!rtp_valid(handle)) {
        return NEON_INVALID_PARAM;
    }
    if (handle->started == 0U) {
        return NEON_OK;
    }
    handle->stop_requested = 1U;
    xTaskNotifyGive(handle->task);
    const TickType_t start = xTaskGetTickCount();
    while (handle->task_running != 0U) {
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(timeout_ms)) {
            return NEON_TIMEOUT;
        }
        vTaskDelay(1);
    }
    handle->started = 0U;
    handle->task = NULL;
    return NEON_OK;
}

/** @copydoc neon_rtp_deinit */
neon_status_t neon_rtp_deinit(neon_rtp_handle_t *handle) {
    if (!rtp_valid(handle)) {
        return NEON_INVALID_PARAM;
    }
    if (handle->started != 0U || handle->task_running != 0U) {
        return NEON_BUSY;
    }
    LOCK_TCPIP_CORE();
    (void)neon_rtp_stream_close(handle->stream);
    UNLOCK_TCPIP_CORE();
    handle->stream = NULL;
    vQueueDelete(handle->free_queue);
    handle->free_queue = NULL;
    taskENTER_CRITICAL();
    handle->acquired = 0U;
    taskEXIT_CRITICAL();
    return NEON_OK;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static int rtp_valid(const neon_rtp_handle_t *handle) {
    return handle == &rtp_handle && handle->acquired != 0U;
}

static uint8_t *rtp_slot_buffer(const neon_rtp_handle_t *handle, uint32_t slot) {
    return handle->config.slot_base + (uintptr_t)handle->config.slot_stride_bytes * slot;
}

static uint32_t rtp_slot_bytes(const neon_rtp_handle_t *handle) {
    return handle->config.line_stride_bytes * handle->config.height;
}

static uint32_t rtp_now_ms(void) {
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

/* Streaming task: a slot the MAC no longer reads goes back to the producer. */
static void rtp_free_slot(neon_rtp_handle_t *handle, uint32_t slot) {
    taskENTER_CRITICAL();
    if (handle->slots[slot].state == RTP_SLOT_SENDING) {
        --handle->sending;
    }
    handle->slots[slot].state = RTP_SLOT_FREE;
    handle->slots[slot].sealed = 0U;
    taskEXIT_CRITICAL();
    const uint8_t index = (uint8_t)slot;
    (void)xQueueSend(handle->free_queue, &index, 0);
}

/* Free every sealed SENDING slot whose last packet has left the TX ring. */
static void rtp_retire(neon_rtp_handle_t *handle, uint32_t retired) {
    for (uint32_t i = 0U; i < handle->config.slot_count; ++i) {
        const rtp_slot_t *slot = &handle->slots[i];
        if (slot->state == RTP_SLOT_SENDING && slot->sealed != 0U && neon_eth_tx_ticket_done(retired, slot->ticket)) {
            rtp_free_slot(handle, i);
        }
    }
}

/* Packet counters of the stream into the handle's counters (read by other tasks). */
static void rtp_publish_stats(neon_rtp_handle_t *handle, const neon_rtp_stream_stats_t *stream_stats) {
    taskENTER_CRITICAL();
    handle->stats.packets_sent = stream_stats->packets_sent;
    handle->stats.payload_bytes_sent = stream_stats->payload_bytes_sent;
    handle->stats.arp_requests = stream_stats->arp_requests;
    taskEXIT_CRITICAL();
}

/* Hand the slot to the packetizer and pump it a batch per core-lock hold until every packet is queued;
 * wait a tick whenever the TX ring, the header ring or the rate ceiling holds it back. */
static void rtp_send_frame(neon_rtp_handle_t *handle, uint32_t slot) {
    const neon_rtp_config_t *config = &handle->config;
    const neon_rtp_raw_frame_t frame = {rtp_slot_buffer(handle, slot), config->width, config->height,
                                        config->line_stride_bytes, RTP_PGROUP_BYTES, 1U};
    const uint32_t started_ms = rtp_now_ms();
    uint32_t progress_ms = started_ms;
    uint32_t queued_any = 0U;
    uint32_t aborted = 0U;
    neon_rtp_stream_status_t status;
    neon_rtp_stream_stats_t before;
    neon_rtp_stream_stats_t after;
    memset(&status, 0, sizeof(status));
    LOCK_TCPIP_CORE();
    if (neon_rtp_stream_send_raw(handle->stream, &frame, handle->slots[slot].timestamp) != NEON_OK) {
        aborted = 1U;
    }
    UNLOCK_TCPIP_CORE();
    while (aborted == 0U) {
        uint32_t queued = 0U;
        LOCK_TCPIP_CORE();
        neon_eth_handle_t *eth = neon_net_get_eth(handle->net);
        uint32_t retired = 0U;
        (void)neon_rtp_stream_get_stats(handle->stream, &before);
        if (eth == NULL || neon_eth_get_tx_retired(eth, &retired) != NEON_OK) {
            aborted = 1U;
        } else {
            rtp_retire(handle, retired);
            if (neon_rtp_stream_pump(handle->stream, eth, RTP_BATCH_PACKETS, &queued) != NEON_OK) {
                aborted = 1U; /* the packetizer already dropped the job */
            }
        }
        const uint32_t now_ms = rtp_now_ms();
        if (queued != 0U) {
            queued_any = 1U;
            progress_ms = now_ms;
        } else if (aborted == 0U && now_ms - progress_ms >= RTP_STALL_LIMIT_MS) {
            aborted = 1U;
        }
        if (aborted != 0U) {
            (void)neon_rtp_stream_abort(handle->stream);
        }
        (void)neon_rtp_stream_get_status(handle->stream, &status);
        (void)neon_rtp_stream_get_stats(handle->stream, &after);
        UNLOCK_TCPIP_CORE();
        rtp_publish_stats(handle, &after);
        if (status.busy == 0U) {
            break;
        }
        if (queued == 0U) {
            taskENTER_CRITICAL();
            if (after.pacing_holds != before.pacing_holds) {
                ++handle->stats.pacing_waits;
            } else {
                ++handle->stats.tx_ring_waits;
            }
            taskEXIT_CRITICAL();
            vTaskDelay(1);
        }
    }
    taskENTER_CRITICAL();
    if (aborted != 0U || queued_any == 0U) {
        ++handle->stats.frames_aborted;
    } else {
        ++handle->stats.frames_sent;
        handle->stats.last_frame_ms = rtp_now_ms() - started_ms;
    }
    handle->slots[slot].ticket = status.last_ticket;
    handle->slots[slot].sealed = queued_any;
    taskEXIT_CRITICAL();
    if (queued_any == 0U) {
        rtp_free_slot(handle, slot); /* nothing reached the MAC */
    }
}

static void rtp_task(void *argument) {
    neon_rtp_handle_t *handle = (neon_rtp_handle_t *)argument;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, handle->sending != 0U ? 1U : pdMS_TO_TICKS(RTP_IDLE_WAIT_MS));
        const uint32_t now_ms = rtp_now_ms();
        LOCK_TCPIP_CORE();
        neon_eth_handle_t *eth = neon_net_get_eth(handle->net);
        struct netif *netif = neon_net_get_netif(handle->net);
        uint32_t retired = 0U;
        if (eth != NULL && neon_eth_get_tx_retired(eth, &retired) == NEON_OK) {
            rtp_retire(handle, retired);
        }
        neon_rtp_stream_status_t status;
        status.routed = 0U;
        if (netif != NULL) {
            (void)neon_rtp_stream_resolve(handle->stream, netif, now_ms);
        }
        (void)neon_rtp_stream_get_status(handle->stream, &status);
        UNLOCK_TCPIP_CORE();
        if (handle->stop_requested != 0U) {
            if (handle->sending == 0U) {
                break;
            }
            continue;
        }
        uint32_t slot = NEON_RTP_NO_SLOT;
        taskENTER_CRITICAL();
        if (handle->ready != NEON_RTP_NO_SLOT) {
            slot = handle->ready;
            handle->ready = NEON_RTP_NO_SLOT;
            handle->slots[slot].state = RTP_SLOT_SENDING;
            handle->slots[slot].sealed = 0U;
            ++handle->sending;
        }
        taskEXIT_CRITICAL();
        if (slot == NEON_RTP_NO_SLOT) {
            continue;
        }
        if (status.routed == 0U) {
            taskENTER_CRITICAL();
            ++handle->stats.frames_unrouted;
            taskEXIT_CRITICAL();
            rtp_free_slot(handle, slot);
            continue;
        }
        rtp_send_frame(handle, slot);
    }
    handle->task_running = 0U;
    vTaskDelete(NULL);
}
