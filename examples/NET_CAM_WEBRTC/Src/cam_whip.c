/**
 * @file    cam_whip.c
 * @brief   NET_CAM_WEBRTC: the "cam_whip" task, H.264 access units of the camera to the WHIP session (see cam_whip.h).
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "cam_whip.h"
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"
#include "fx1_fw.h"

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define CAM_WHIP_STACK_WORDS 2048U
#define CAM_WHIP_IDLE_MS 20U

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static struct {
    neon_webrtc_t *session;
    cam_whip_config_t config;
    QueueHandle_t queue;
    TaskHandle_t task;
    volatile bool accepting;
    volatile bool run;
    volatile bool alive;
    volatile uint32_t inflight; /* submitted, not yet copied or dropped */
    cam_whip_stats_t stats;
} whip;

/* The NAL units of one access unit back to back (SYSRAM), 4 bytes of room for the alignment pad. */
static uint8_t whip_au[CAM_WHIP_AU_MAX_BYTES + 4U] __attribute__((aligned(4)));

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static void cam_whip_task(void *argument);
static void cam_whip_send(const cam_whip_job_t *job);
static void cam_whip_copy(uint32_t addr, uint8_t *destination, uint32_t size_bytes);
static void cam_whip_finished(uint32_t tag);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
neon_status_t cam_whip_open(const cam_whip_config_t *config) {
    if (config == NULL || config->done == NULL || config->whip_url == NULL || whip.session != NULL) {
        return NEON_INVALID_PARAM;
    }
    memset(&whip, 0, sizeof(whip));
    whip.config = *config;
    whip.queue = xQueueCreate(CAM_WHIP_QUEUE_MAX, sizeof(cam_whip_job_t));
    if (whip.queue == NULL) {
        return NEON_ERROR;
    }
    neon_webrtc_config_t webrtc;
    memset(&webrtc, 0, sizeof(webrtc));
    webrtc.whip_url = config->whip_url;
    webrtc.bearer_token = config->bearer_token;
    webrtc.video_fps = config->video_fps;
    webrtc.net = config->net;
    const neon_status_t status = neon_webrtc_whip_start(&whip.session, &webrtc);
    if (status != NEON_OK) {
        neon_webrtc_get_stats(NULL, &whip.stats.webrtc);
        whip.session = NULL;
        vQueueDelete(whip.queue);
        whip.queue = NULL;
        return status;
    }
    whip.run = true;
    whip.alive = true;
    whip.accepting = true;
    if (xTaskCreate(cam_whip_task, "cam_whip", CAM_WHIP_STACK_WORDS, NULL, config->priority, &whip.task) != pdPASS) {
        whip.alive = false;
        whip.accepting = false;
        (void)neon_webrtc_stop(whip.session);
        neon_webrtc_get_stats(NULL, &whip.stats.webrtc);
        whip.session = NULL;
        vQueueDelete(whip.queue);
        whip.queue = NULL;
        return NEON_ERROR;
    }
    return NEON_OK;
}

neon_status_t cam_whip_wait_connected(uint32_t timeout_ms) {
    if (whip.session == NULL) {
        return NEON_ERROR;
    }
    return neon_webrtc_wait_connected(whip.session, timeout_ms);
}

neon_status_t cam_whip_submit(const cam_whip_job_t *job, uint32_t timeout_ms) {
    if (job == NULL || whip.queue == NULL || !whip.accepting) {
        return NEON_BUSY;
    }
    taskENTER_CRITICAL();
    ++whip.inflight;
    taskEXIT_CRITICAL();
    if (xQueueSend(whip.queue, job, pdMS_TO_TICKS(timeout_ms)) != pdPASS) {
        taskENTER_CRITICAL();
        --whip.inflight;
        taskEXIT_CRITICAL();
        return NEON_BUSY;
    }
    return NEON_OK;
}

void cam_whip_close(uint32_t drain_ms) {
    if (whip.session == NULL) {
        return;
    }
    whip.accepting = false;
    const TickType_t start = xTaskGetTickCount();
    while (whip.inflight != 0U && whip.alive && (xTaskGetTickCount() - start) < pdMS_TO_TICKS(drain_ms)) {
        vTaskDelay(1U);
    }
    /* The task finishes the job it holds before it leaves: the session is never used by two tasks. */
    whip.run = false;
    while (whip.alive) {
        vTaskDelay(1U);
    }
    cam_whip_job_t job;
    while (xQueueReceive(whip.queue, &job, 0U) == pdPASS) {
        cam_whip_finished(job.tag);
    }
    neon_webrtc_get_stats(whip.session, &whip.stats.webrtc);
    (void)neon_webrtc_stop(whip.session);
    whip.session = NULL;
    vQueueDelete(whip.queue);
    whip.queue = NULL;
}

void cam_whip_get_stats(cam_whip_stats_t *stats) {
    if (stats == NULL) {
        return;
    }
    *stats = whip.stats;
    if (whip.session != NULL) {
        neon_webrtc_get_stats(whip.session, &stats->webrtc);
    }
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static void cam_whip_task(void *argument) {
    (void)argument;
    while (whip.run) {
        cam_whip_job_t job;
        if (xQueueReceive(whip.queue, &job, pdMS_TO_TICKS(CAM_WHIP_IDLE_MS)) != pdPASS) {
            continue;
        }
        cam_whip_send(&job);
    }
    whip.alive = false;
    vTaskDelete(NULL);
}

/* Copy the job's NAL units back to back into the SYSRAM (no start codes: neon_webrtc_send_video_nalus() takes
 * their bounds), give its NAL area back, send. The largest unit (the slice) is copied word by word: the units
 * start at a pad of 0..3 bytes chosen so that its destination has the alignment of its source in the NAL area. */
static void cam_whip_send(const cam_whip_job_t *job) {
    ++whip.stats.jobs;
    const uint64_t copy_start = fx1_mtime();
    uint32_t total = 0U;
    uint32_t largest = 0U;
    uint32_t largest_offset = 0U;
    for (uint32_t i = 0U; i < job->unit_count; ++i) {
        const cam_whip_unit_t *unit = &job->units[i];
        total += unit->prefix_bytes; /* offset of the unit's data */
        if (i == 0U || unit->size_bytes > job->units[largest].size_bytes) {
            largest = i;
            largest_offset = total;
        }
        total += unit->size_bytes;
    }
    if (job->unit_count == 0U || total > CAM_WHIP_AU_MAX_BYTES) {
        ++whip.stats.too_large;
        cam_whip_finished(job->tag);
        return;
    }
    uint8_t *const au = &whip_au[(job->units[largest].addr - largest_offset) & 3U];
    neon_webrtc_nalu_t nalus[CAM_WHIP_UNITS_MAX];
    uint32_t size = 0U;
    for (uint32_t i = 0U; i < job->unit_count; ++i) {
        const cam_whip_unit_t *unit = &job->units[i];
        nalus[i].data = &au[size];
        nalus[i].size_bytes = unit->prefix_bytes + unit->size_bytes;
        memcpy(&au[size], unit->prefix, unit->prefix_bytes);
        size += unit->prefix_bytes;
        if (i == largest) {
            cam_whip_copy(unit->addr, &au[size], unit->size_bytes);
        } else {
            h264enc_split_read(unit->addr, &au[size], unit->size_bytes);
        }
        size += unit->size_bytes;
    }
    cam_whip_finished(job->tag);
    const uint64_t send_start = fx1_mtime();
    whip.stats.copy_ticks += send_start - copy_start;
    if (size > whip.stats.au_max_bytes) {
        whip.stats.au_max_bytes = size;
    }
    if (neon_webrtc_send_video_nalus(whip.session, nalus, job->unit_count, job->timestamp) != NEON_OK) {
        ++whip.stats.send_errors;
    }
    whip.stats.send_ticks += fx1_mtime() - send_start;
    if (neon_webrtc_take_keyframe_request(whip.session) != 0U) {
        /* I P I P: every other picture is an IDR picture with SPS/PPS, nothing to force. */
        ++whip.stats.keyframe_requests;
    }
}

/* Uncached DDR4 -> SYSRAM: bytes up to the source's word boundary, then aligned words (the destination has the
 * same alignment), then the tail. */
static void cam_whip_copy(uint32_t addr, uint8_t *destination, uint32_t size_bytes) {
    const uint32_t head = (4U - (addr & 3U)) & 3U;
    if ((((uintptr_t)destination ^ addr) & 3U) != 0U || size_bytes < head + 4U) {
        h264enc_split_read(addr, destination, size_bytes);
        return;
    }
    h264enc_split_read(addr, destination, head);
    addr += head;
    destination += head;
    size_bytes -= head;
    const volatile uint32_t *source = (const volatile uint32_t *)(uintptr_t)addr;
    uint32_t *words = (uint32_t *)(void *)destination;
    const uint32_t count = size_bytes / 4U;
    for (uint32_t i = 0U; i < count; ++i) {
        words[i] = source[i];
    }
    h264enc_split_read(addr + count * 4U, destination + count * 4U, size_bytes & 3U);
}

static void cam_whip_finished(uint32_t tag) {
    whip.config.done(tag);
    taskENTER_CRITICAL();
    --whip.inflight;
    taskEXIT_CRITICAL();
}
