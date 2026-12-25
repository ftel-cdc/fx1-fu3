#include "RuntimeDetectionOutput.h"

extern "C" {
#include "FreeRTOS.h"
#include "queue.h"
#include "semphr.h"
#include "task.h"
}

#include <stddef.h>
#include <stdint.h>
#include <float.h>

namespace {
QueueHandle_t g_ready_queue;
SemaphoreHandle_t g_queue_lock;
uintptr_t g_ring_base;
uint32_t g_device_epoch;
uint32_t g_dropped_oldest;

bool validRingPointer(const runtime_detection_frame_descriptor_t *slot,
                      uint32_t *slot_id)
{
    if (!slot || !g_ring_base) return false;
    const uintptr_t address = reinterpret_cast<uintptr_t>(slot);
    if (address < g_ring_base) return false;
    const uintptr_t offset = address - g_ring_base;
    if (offset >= RUNTIME_DETECTION_RING_BYTES ||
        (offset % RUNTIME_DETECTION_SLOT_BYTES) != 0u)
        return false;
    const uintptr_t index = offset / RUNTIME_DETECTION_SLOT_BYTES;
    if (index >= RUNTIME_DETECTION_RING_SLOT_COUNT) return false;
    if (slot_id) *slot_id = static_cast<uint32_t>(index);
    return true;
}

runtime_detection_frame_descriptor_t *slotAt(uint32_t index)
{
    return reinterpret_cast<runtime_detection_frame_descriptor_t *>(
        g_ring_base + static_cast<uintptr_t>(index) * RUNTIME_DETECTION_SLOT_BYTES);
}

bool lockQueue(TickType_t timeout = portMAX_DELAY)
{
    return g_queue_lock && xSemaphoreTake(g_queue_lock, timeout) == pdPASS;
}

void unlockQueue()
{
    (void)xSemaphoreGive(g_queue_lock);
}

uint32_t nextGeneration(uint32_t generation)
{
    ++generation;
    return generation == 0u ? 1u : generation;
}

void prepareSlot(runtime_detection_frame_descriptor_t *slot,
                 uint32_t slot_id, uint64_t isp_timestamp,
                 uint64_t sequence_id)
{
    const uint32_t generation = nextGeneration(slot->generation);
    slot->state = RUNTIME_DETECTION_SLOT_NPU_WRITING;
    slot->detection_count = 0u;
    slot->isp_timestamp = isp_timestamp;
    slot->magic = RUNTIME_DETECTION_FRAME_MAGIC;
    slot->version = RUNTIME_DETECTION_PROTOCOL_VERSION;
    slot->flags = 0u;
    slot->device_epoch = g_device_epoch;
    slot->slot_id = slot_id;
    slot->generation = generation;
    slot->detection_offset = RUNTIME_DETECTION_PAYLOAD_OFFSET;
    slot->sequence_id = sequence_id;
    slot->payload_size = 0u;
    slot->image_width = RUNTIME_DETECTION_INPUT_WIDTH;
    slot->image_height = RUNTIME_DETECTION_INPUT_HEIGHT;
    slot->coordinate_space = RUNTIME_DETECTION_COORDS_INPUT_FRAME_PIXELS;
    slot->status = RUNTIME_DETECTION_STATUS_OK;
}

bool reclaimOldestReady(runtime_detection_frame_descriptor_t **slot_out)
{
    runtime_detection_frame_descriptor_t *oldest = nullptr;
    while (xQueueReceive(g_ready_queue, &oldest, 0) == pdPASS) {
        uint32_t slot_id = 0u;
        if (!validRingPointer(oldest, &slot_id) ||
            oldest->state != RUNTIME_DETECTION_SLOT_READY ||
            oldest->slot_id != slot_id)
            continue;

        (void)__atomic_add_fetch(&g_dropped_oldest, 1u, __ATOMIC_RELAXED);
        *slot_out = oldest;
        return true;
    }
    return false;
}

void siftUpMinHeap(runtime_detection_result_t *records, uint32_t index)
{
    while (index != 0u) {
        const uint32_t parent = (index - 1u) / 2u;
        if (records[parent].confidence <= records[index].confidence) break;
        const runtime_detection_result_t tmp = records[parent];
        records[parent] = records[index];
        records[index] = tmp;
        index = parent;
    }
}

void siftDownMinHeap(runtime_detection_result_t *records, uint32_t count,
                     uint32_t index)
{
    for (;;) {
        const uint32_t left = index * 2u + 1u;
        if (left >= count) return;
        const uint32_t right = left + 1u;
        uint32_t smallest = left;
        if (right < count && records[right].confidence < records[left].confidence)
            smallest = right;
        if (records[index].confidence <= records[smallest].confidence) return;
        const runtime_detection_result_t tmp = records[index];
        records[index] = records[smallest];
        records[smallest] = tmp;
        index = smallest;
    }
}

void sortMinHeapDescending(runtime_detection_result_t *records, uint32_t count)
{
    for (uint32_t end = count; end > 1u; --end) {
        const runtime_detection_result_t tmp = records[0];
        records[0] = records[end - 1u];
        records[end - 1u] = tmp;
        siftDownMinHeap(records, end - 1u, 0u);
    }
}
} // namespace

extern "C" runtime_detection_queue_status_t
runtime_detection_output_queue_init(uintptr_t ring_base, uint32_t device_epoch)
{
    if (!ring_base || (ring_base % RUNTIME_DETECTION_ALIGNMENT) != 0u ||
        device_epoch == 0u ||
        ring_base > UINTPTR_MAX - RUNTIME_DETECTION_RING_BYTES)
        return RUNTIME_DETECTION_QUEUE_BAD_ARGUMENT;

    if (g_ready_queue || g_queue_lock) {
        return (g_ready_queue && g_queue_lock && g_ring_base == ring_base &&
                g_device_epoch == device_epoch)
                   ? RUNTIME_DETECTION_QUEUE_OK
                   : RUNTIME_DETECTION_QUEUE_ERROR;
    }

    g_ring_base = ring_base;
    g_device_epoch = device_epoch;
    g_dropped_oldest = 0u;
    g_queue_lock = xSemaphoreCreateMutex();
    g_ready_queue = xQueueCreate(
        static_cast<UBaseType_t>(RUNTIME_DETECTION_RING_SLOT_COUNT),
        static_cast<UBaseType_t>(sizeof(runtime_detection_frame_descriptor_t *)));
    if (!g_queue_lock || !g_ready_queue) {
        if (g_ready_queue) {
            vQueueDelete(g_ready_queue);
            g_ready_queue = nullptr;
        }
        if (g_queue_lock) {
            vSemaphoreDelete(g_queue_lock);
            g_queue_lock = nullptr;
        }
        g_ring_base = 0u;
        g_device_epoch = 0u;
        return RUNTIME_DETECTION_QUEUE_ERROR;
    }

    for (uint32_t i = 0; i < RUNTIME_DETECTION_RING_SLOT_COUNT; ++i) {
        runtime_detection_frame_descriptor_t *slot = slotAt(i);
        slot->state = RUNTIME_DETECTION_SLOT_FREE;
        slot->detection_count = 0u;
        slot->isp_timestamp = 0u;
        slot->magic = RUNTIME_DETECTION_FRAME_MAGIC;
        slot->version = RUNTIME_DETECTION_PROTOCOL_VERSION;
        slot->flags = 0u;
        slot->device_epoch = device_epoch;
        slot->slot_id = i;
        slot->generation = 0u;
        slot->detection_offset = RUNTIME_DETECTION_PAYLOAD_OFFSET;
        slot->sequence_id = 0u;
        slot->payload_size = 0u;
        slot->image_width = RUNTIME_DETECTION_INPUT_WIDTH;
        slot->image_height = RUNTIME_DETECTION_INPUT_HEIGHT;
        slot->coordinate_space = RUNTIME_DETECTION_COORDS_INPUT_FRAME_PIXELS;
        slot->status = RUNTIME_DETECTION_STATUS_OK;
    }
    return RUNTIME_DETECTION_QUEUE_OK;
}

extern "C" runtime_detection_queue_status_t
runtime_detection_output_reserve(uint64_t isp_timestamp, uint64_t sequence_id,
                                 runtime_detection_frame_descriptor_t **slot_out)
{
    if (!slot_out) return RUNTIME_DETECTION_QUEUE_BAD_ARGUMENT;
    *slot_out = nullptr;
    if (!g_ready_queue || !g_queue_lock)
        return RUNTIME_DETECTION_QUEUE_NOT_INITIALIZED;
    if (!lockQueue()) return RUNTIME_DETECTION_QUEUE_ERROR;

    runtime_detection_frame_descriptor_t *slot = nullptr;
    uint32_t slot_id = 0u;
    bool reclaimed_oldest = false;
    for (; slot_id < RUNTIME_DETECTION_RING_SLOT_COUNT; ++slot_id) {
        runtime_detection_frame_descriptor_t *candidate = slotAt(slot_id);
        if (candidate->state == RUNTIME_DETECTION_SLOT_FREE) {
            slot = candidate;
            break;
        }
    }

    if (!slot) {
        if (!reclaimOldestReady(&slot)) {
            unlockQueue();
            return RUNTIME_DETECTION_QUEUE_NO_SLOT;
        }
        reclaimed_oldest = true;
    }
    if (!validRingPointer(slot, &slot_id)) {
        unlockQueue();
        return RUNTIME_DETECTION_QUEUE_ERROR;
    }

    if (reclaimed_oldest) {
        slot->state = RUNTIME_DETECTION_SLOT_FREE;
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
    prepareSlot(slot, slot_id, isp_timestamp, sequence_id);
    *slot_out = slot;
    unlockQueue();
    return RUNTIME_DETECTION_QUEUE_OK;
}

extern "C" runtime_detection_queue_status_t
runtime_detection_output_publish(runtime_detection_frame_descriptor_t *slot,
                                 uint32_t detection_count, uint16_t flags,
                                 uint32_t status)
{
    uint32_t slot_id = 0u;
    if (!validRingPointer(slot, &slot_id) ||
        detection_count > RUNTIME_DETECTION_MAX_COUNT ||
        slot->detection_count != detection_count)
        return RUNTIME_DETECTION_QUEUE_BAD_ARGUMENT;
    if (!g_ready_queue || !g_queue_lock)
        return RUNTIME_DETECTION_QUEUE_NOT_INITIALIZED;
    if (!lockQueue()) return RUNTIME_DETECTION_QUEUE_ERROR;
    if (slot->state != RUNTIME_DETECTION_SLOT_NPU_WRITING ||
        slot->slot_id != slot_id || slot->device_epoch != g_device_epoch) {
        unlockQueue();
        return RUNTIME_DETECTION_QUEUE_BAD_ARGUMENT;
    }

    runtime_detection_result_t *records = reinterpret_cast<runtime_detection_result_t *>(
        reinterpret_cast<uint8_t *>(slot) + RUNTIME_DETECTION_PAYLOAD_OFFSET);
    sortMinHeapDescending(records, detection_count);
    slot->detection_count = detection_count;
    slot->payload_size = detection_count * sizeof(runtime_detection_result_t);
    slot->flags |= flags;
    if (slot->isp_timestamp != 0u)
        slot->flags |= RUNTIME_DETECTION_FRAME_ISP_TIMESTAMP_VALID;
    if (detection_count == 0u)
        slot->flags |= RUNTIME_DETECTION_FRAME_EMPTY;
    slot->status = status;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    slot->state = RUNTIME_DETECTION_SLOT_READY;
    __atomic_thread_fence(__ATOMIC_RELEASE);

    if (xQueueSend(g_ready_queue, &slot, 0) != pdPASS) {
        runtime_detection_frame_descriptor_t *oldest = nullptr;
        if (!reclaimOldestReady(&oldest) || oldest == slot) {
            slot->state = RUNTIME_DETECTION_SLOT_NPU_WRITING;
            unlockQueue();
            return RUNTIME_DETECTION_QUEUE_ERROR;
        }
        oldest->state = RUNTIME_DETECTION_SLOT_FREE;
        if (xQueueSend(g_ready_queue, &slot, 0) != pdPASS) {
            slot->state = RUNTIME_DETECTION_SLOT_NPU_WRITING;
            unlockQueue();
            return RUNTIME_DETECTION_QUEUE_ERROR;
        }
    }

    unlockQueue();
    return RUNTIME_DETECTION_QUEUE_OK;
}

extern "C" runtime_detection_queue_status_t
runtime_detection_output_consider(runtime_detection_frame_descriptor_t *slot,
                                  const runtime_detection_result_t *candidate,
                                  uint32_t *count_io, uint32_t *retained_out)
{
    if (retained_out) *retained_out = 0u;
    uint32_t slot_id = 0u;
    if (!candidate || !count_io || !retained_out ||
        !validRingPointer(slot, &slot_id) ||
        slot->state != RUNTIME_DETECTION_SLOT_NPU_WRITING ||
        slot->slot_id != slot_id || *count_io > RUNTIME_DETECTION_MAX_COUNT ||
        slot->detection_count != *count_io ||
        !(candidate->confidence <= FLT_MAX && candidate->confidence >= -FLT_MAX))
        return RUNTIME_DETECTION_QUEUE_BAD_ARGUMENT;

    runtime_detection_result_t *records = reinterpret_cast<runtime_detection_result_t *>(
        reinterpret_cast<uint8_t *>(slot) + RUNTIME_DETECTION_PAYLOAD_OFFSET);

    if (*count_io < RUNTIME_DETECTION_MAX_COUNT) {
        records[*count_io] = *candidate;
        ++(*count_io);
        siftUpMinHeap(records, *count_io - 1u);
        slot->detection_count = *count_io;
        *retained_out = 1u;
        return RUNTIME_DETECTION_QUEUE_OK;
    }

    slot->flags |= RUNTIME_DETECTION_FRAME_TRUNCATED;
    if (candidate->confidence <= records[0].confidence)
        return RUNTIME_DETECTION_QUEUE_OK;

    records[0] = *candidate;
    siftDownMinHeap(records, *count_io, 0u);
    *retained_out = 1u;
    return RUNTIME_DETECTION_QUEUE_OK;
}

extern "C" runtime_detection_queue_status_t
runtime_detection_output_receive(uint32_t timeout_ticks,
                                 runtime_detection_frame_descriptor_t **slot_out)
{
    if (!slot_out) return RUNTIME_DETECTION_QUEUE_BAD_ARGUMENT;
    *slot_out = nullptr;
    if (!g_ready_queue || !g_queue_lock)
        return RUNTIME_DETECTION_QUEUE_NOT_INITIALIZED;

    const TickType_t requested_wait = static_cast<TickType_t>(timeout_ticks);
    const TickType_t start = xTaskGetTickCount();
    bool first_iteration = true;
    for (;;) {
        TickType_t remaining = requested_wait;
        if (!first_iteration && requested_wait != portMAX_DELAY) {
            const TickType_t elapsed = xTaskGetTickCount() - start;
            if (elapsed >= requested_wait)
                return RUNTIME_DETECTION_QUEUE_TIMEOUT;
            remaining = requested_wait - elapsed;
        }
        first_iteration = false;

        runtime_detection_frame_descriptor_t *peeked = nullptr;
        if (xQueuePeek(g_ready_queue, &peeked, remaining) != pdPASS)
            return RUNTIME_DETECTION_QUEUE_TIMEOUT;
        TickType_t lock_wait = portMAX_DELAY;
        if (requested_wait != portMAX_DELAY) {
            const TickType_t elapsed = xTaskGetTickCount() - start;
            if (elapsed >= requested_wait)
                return RUNTIME_DETECTION_QUEUE_TIMEOUT;
            lock_wait = requested_wait - elapsed;
        }
        if (!lockQueue(lock_wait))
            return RUNTIME_DETECTION_QUEUE_TIMEOUT;

        runtime_detection_frame_descriptor_t *slot = nullptr;
        if (xQueueReceive(g_ready_queue, &slot, 0) != pdPASS) {
            unlockQueue();
            continue;
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t slot_id = 0u;
        if (!validRingPointer(slot, &slot_id) ||
            slot->state != RUNTIME_DETECTION_SLOT_READY ||
            slot->slot_id != slot_id) {
            unlockQueue();
            return RUNTIME_DETECTION_QUEUE_ERROR;
        }

        slot->state = RUNTIME_DETECTION_SLOT_HOST_READING;
        *slot_out = slot;
        unlockQueue();
        return RUNTIME_DETECTION_QUEUE_OK;
    }
}

extern "C" runtime_detection_queue_status_t
runtime_detection_output_release(runtime_detection_frame_descriptor_t *slot,
                                 uint32_t generation)
{
    uint32_t slot_id = 0u;
    if (!validRingPointer(slot, &slot_id))
        return RUNTIME_DETECTION_QUEUE_BAD_ARGUMENT;
    if (!g_ready_queue || !g_queue_lock)
        return RUNTIME_DETECTION_QUEUE_NOT_INITIALIZED;
    if (!lockQueue()) return RUNTIME_DETECTION_QUEUE_ERROR;
    if (slot->state != RUNTIME_DETECTION_SLOT_HOST_READING ||
        slot->slot_id != slot_id || slot->generation != generation ||
        slot->device_epoch != g_device_epoch) {
        unlockQueue();
        return RUNTIME_DETECTION_QUEUE_BAD_ARGUMENT;
    }

    __atomic_thread_fence(__ATOMIC_RELEASE);
    slot->state = RUNTIME_DETECTION_SLOT_FREE;
    unlockQueue();
    return RUNTIME_DETECTION_QUEUE_OK;
}

extern "C" runtime_detection_result_t *
runtime_detection_output_records(runtime_detection_frame_descriptor_t *slot)
{
    if (!validRingPointer(slot, nullptr) ||
        slot->state != RUNTIME_DETECTION_SLOT_HOST_READING)
        return nullptr;
    return reinterpret_cast<runtime_detection_result_t *>(
        reinterpret_cast<uint8_t *>(slot) + RUNTIME_DETECTION_PAYLOAD_OFFSET);
}

extern "C" uint32_t runtime_detection_output_dropped_oldest_count(void)
{
    return __atomic_load_n(&g_dropped_oldest, __ATOMIC_RELAXED);
}

extern "C" uint32_t runtime_detection_output_ready_count(void)
{
    if (!g_ready_queue) return 0u;
    return static_cast<uint32_t>(uxQueueMessagesWaiting(g_ready_queue));
}
