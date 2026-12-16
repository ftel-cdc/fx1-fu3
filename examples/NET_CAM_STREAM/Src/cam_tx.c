/**
 * @file    cam_tx.c
 * @brief   Camera examples: the "cam_tx" task, one RTP session pumped to the MAC under the lwIP core lock (see
 *          cam_tx.h).
 */
#include "cam_tx.h"
#include "fx1_fw.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "lwip/sys.h"
#include "lwip/tcpip.h"
#include <string.h>

#define CAM_TX_STACK_WORDS 1024U
#define CAM_TX_IDLE_MS 20U
/** Jobs whose packets are all queued, waiting for their last ticket to retire. */
#define CAM_TX_PENDING (CAM_TX_QUEUE_MAX + 2U)

typedef struct {
    uint32_t tag;
    uint32_t ticket;
} cam_tx_pending_t;

static struct {
    neon_net_handle_t *net;
    neon_rtp_stream_t *stream;
    cam_tx_config_t config;
    QueueHandle_t queue;
    SemaphoreHandle_t idle;
    volatile bool accepting;
    volatile bool run;
    volatile bool alive;
    volatile uint32_t inflight; /* submitted, not yet fully queued to the MAC */
    volatile uint32_t pending_count;
    cam_tx_pending_t pending[CAM_TX_PENDING];
    uint32_t last_resolve_ms;
    cam_tx_stats_t stats;
} tx;

/* Owner context (core lock held): retire finished jobs in ticket order, keep the route fresh. */
static void cam_tx_service(neon_eth_handle_t *eth) {
    uint32_t retired = 0U;
    if (eth != NULL && neon_eth_get_tx_retired(eth, &retired) == NEON_OK) {
        while (tx.pending_count != 0U && neon_eth_tx_ticket_done(retired, tx.pending[0].ticket)) {
            tx.config.done(tx.pending[0].tag);
            for (uint32_t i = 1U; i < tx.pending_count; ++i) {
                tx.pending[i - 1U] = tx.pending[i];
            }
            --tx.pending_count;
        }
    }
    const uint32_t now = sys_now();
    if (now - tx.last_resolve_ms >= CAM_TX_RESOLVE_MS) {
        tx.last_resolve_ms = now;
        struct netif *netif = neon_net_get_netif(tx.net);
        if (netif != NULL) {
            tx.stats.routed = neon_rtp_stream_resolve(tx.stream, netif, now) == NEON_OK ? 1U : 0U;
        }
    }
}

/* Every packet of the job is queued (or none will be): its memory is free once `ticket` retires. Tickets grow
 * monotonically, so the list stays in retirement order. */
static void cam_tx_finish(uint32_t tag, uint32_t ticket) {
    tx.pending[tx.pending_count].tag = tag;
    tx.pending[tx.pending_count].ticket = ticket;
    ++tx.pending_count;
    taskENTER_CRITICAL();
    const uint32_t left = --tx.inflight;
    taskEXIT_CRITICAL();
    if (left == 0U) {
        (void)xSemaphoreGive(tx.idle);
    }
}

/* A job leaves without waiting for the MAC (closing): memory back at once. */
static void cam_tx_drop(uint32_t tag) {
    tx.config.done(tag);
    taskENTER_CRITICAL();
    --tx.inflight;
    taskEXIT_CRITICAL();
}

static neon_status_t cam_tx_start(const cam_tx_job_t *job) {
    ++tx.stats.jobs;
    const neon_status_t status =
        job->kind == CAM_TX_RAW ? neon_rtp_stream_send_raw(tx.stream, &job->raw, job->timestamp)
                                : neon_rtp_stream_send_h264(tx.stream, job->units, job->unit_count, job->timestamp);
    if (status != NEON_OK) {
        ++tx.stats.start_errors;
    }
    return status;
}

static void cam_tx_task(void *argument) {
    (void)argument;
    cam_tx_job_t job;
    bool have = false;
    bool started = false;
    uint32_t progress_ms = 0U;
    while (tx.run) {
        if (!have && tx.pending_count < CAM_TX_PENDING) {
            const TickType_t wait = tx.pending_count != 0U ? 1U : pdMS_TO_TICKS(CAM_TX_IDLE_MS);
            if (xQueueReceive(tx.queue, &job, wait) == pdPASS) {
                have = true;
                started = false;
                progress_ms = sys_now();
            }
        } else if (!have) {
            vTaskDelay(1); /* every slot waits for the MAC */
        }
        uint32_t queued = 0U;
        bool held_back = false;
        const uint64_t lock_start = fx1_mtime();
        LOCK_TCPIP_CORE();
        const uint64_t locked = fx1_mtime();
        tx.stats.lock_ticks += locked - lock_start;
        neon_eth_handle_t *eth = neon_net_get_eth(tx.net);
        cam_tx_service(eth);
        if (have && !started) {
            if (cam_tx_start(&job) == NEON_OK) {
                started = true;
            } else {
                neon_rtp_stream_status_t status;
                (void)neon_rtp_stream_get_status(tx.stream, &status);
                cam_tx_finish(job.tag, status.last_ticket);
                have = false;
            }
        }
        if (have) {
            const uint64_t pump_start = fx1_mtime();
            (void)neon_rtp_stream_pump(tx.stream, eth, CAM_TX_BATCH, &queued);
            tx.stats.pump_ticks += fx1_mtime() - pump_start;
            neon_rtp_stream_status_t status;
            (void)neon_rtp_stream_get_status(tx.stream, &status);
            const uint32_t now = sys_now();
            if (queued != 0U) {
                progress_ms = now;
            } else if (status.busy != 0U && now - progress_ms >= CAM_TX_STALL_MS) {
                (void)neon_rtp_stream_abort(tx.stream); /* link down or MAC stalled */
                ++tx.stats.stalls;
                (void)neon_rtp_stream_get_status(tx.stream, &status);
            }
            if (status.busy == 0U) {
                cam_tx_finish(job.tag, status.last_ticket);
                have = false;
            } else if (queued == 0U) {
                held_back = true;
            }
        }
        UNLOCK_TCPIP_CORE();
        if (held_back) {
            ++tx.stats.waits;
            vTaskDelay(1); /* TX ring, header ring or rate ceiling: the MAC drains meanwhile */
        }
    }
    /* Closing: drop what is left; the done callbacks give the memory back. */
    LOCK_TCPIP_CORE();
    if (have) {
        (void)neon_rtp_stream_abort(tx.stream);
        cam_tx_drop(job.tag);
    }
    while (xQueueReceive(tx.queue, &job, 0) == pdPASS) {
        cam_tx_drop(job.tag);
    }
    for (uint32_t i = 0U; i < tx.pending_count; ++i) {
        tx.config.done(tx.pending[i].tag);
    }
    tx.pending_count = 0U;
    UNLOCK_TCPIP_CORE();
    tx.alive = false;
    vTaskDelete(NULL);
}

neon_status_t cam_tx_open(neon_net_handle_t *net, const cam_tx_config_t *config, uint32_t arp_wait_ms) {
    if (net == NULL || config == NULL || config->done == NULL || config->queue_jobs == 0U ||
        config->queue_jobs > CAM_TX_QUEUE_MAX || tx.alive) {
        return NEON_INVALID_PARAM;
    }
    memset(&tx, 0, sizeof(tx));
    tx.net = net;
    tx.config = *config;
    tx.queue = xQueueCreate(config->queue_jobs, sizeof(cam_tx_job_t));
    tx.idle = xSemaphoreCreateBinary();
    if (tx.queue == NULL || tx.idle == NULL) {
        return NEON_ERROR;
    }
    LOCK_TCPIP_CORE();
    neon_status_t status = neon_rtp_stream_open(&tx.stream, &config->rtp);
    UNLOCK_TCPIP_CORE();
    if (status != NEON_OK) {
        return status;
    }
    const uint32_t start = sys_now();
    for (;;) {
        LOCK_TCPIP_CORE();
        struct netif *netif = neon_net_get_netif(net);
        status = netif != NULL ? neon_rtp_stream_resolve(tx.stream, netif, sys_now()) : NEON_ERROR;
        UNLOCK_TCPIP_CORE();
        if (status == NEON_OK || sys_now() - start >= arp_wait_ms) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10U));
    }
    tx.stats.routed = status == NEON_OK ? 1U : 0U;
    tx.last_resolve_ms = sys_now();
    tx.run = true;
    tx.accepting = true;
    tx.alive = true;
    if (xTaskCreate(cam_tx_task, "cam_tx", CAM_TX_STACK_WORDS, NULL, config->priority, NULL) != pdPASS) {
        tx.alive = false;
        tx.run = false;
        LOCK_TCPIP_CORE();
        (void)neon_rtp_stream_close(tx.stream);
        UNLOCK_TCPIP_CORE();
        return NEON_ERROR;
    }
    return NEON_OK;
}

neon_status_t cam_tx_submit(const cam_tx_job_t *job, uint32_t timeout_ms) {
    if (job == NULL || !tx.accepting) {
        return NEON_BUSY;
    }
    taskENTER_CRITICAL();
    ++tx.inflight;
    taskEXIT_CRITICAL();
    if (xQueueSend(tx.queue, job, pdMS_TO_TICKS(timeout_ms)) == pdPASS) {
        return NEON_OK;
    }
    taskENTER_CRITICAL();
    --tx.inflight;
    taskEXIT_CRITICAL();
    return NEON_BUSY;
}

int cam_tx_wait_idle(uint32_t timeout_ms) {
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    for (;;) {
        if (tx.inflight == 0U) {
            return 1;
        }
        const TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= limit) {
            return 0;
        }
        (void)xSemaphoreTake(tx.idle, limit - elapsed);
    }
}

void cam_tx_close(uint32_t drain_ms) {
    if (!tx.alive) {
        return;
    }
    tx.accepting = false;
    const TickType_t start = xTaskGetTickCount();
    while ((tx.inflight != 0U || tx.pending_count != 0U) && xTaskGetTickCount() - start < pdMS_TO_TICKS(drain_ms)) {
        vTaskDelay(1);
    }
    tx.run = false;
    while (tx.alive) {
        vTaskDelay(1);
    }
    LOCK_TCPIP_CORE();
    (void)neon_rtp_stream_get_stats(tx.stream, &tx.stats.rtp); /* last counters stay readable */
    (void)neon_rtp_stream_close(tx.stream);
    tx.stream = NULL;
    UNLOCK_TCPIP_CORE();
}

void cam_tx_get_stats(cam_tx_stats_t *stats) {
    LOCK_TCPIP_CORE();
    *stats = tx.stats;
    if (tx.stream != NULL) {
        (void)neon_rtp_stream_get_stats(tx.stream, &stats->rtp);
    }
    UNLOCK_TCPIP_CORE();
}
