#include "Vp1902OutputRing.h"

#include <string.h>

static inline void ring_mem_fence(void)
{
#if defined(__riscv)
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif
}

static inline Vp1902OutSlotHeader *slot_hdr_ptr(const Vp1902OutputRing *ring, uint32_t slot_id)
{
    const uint32_t off = slot_id * ring->slot_stride;
    if (ring->host_base) {
        return (Vp1902OutSlotHeader *)(void *)(ring->host_base + off);
    }
    return (Vp1902OutSlotHeader *)(uintptr_t)(ring->ring_bus_base + off);
}

static uint32_t next_gen(uint32_t g)
{
    ++g;
    return (g == 0u) ? 1u : g;
}

static uint32_t next_seq(Vp1902OutputRing *ring)
{
    ++ring->next_seq;
    if (ring->next_seq == 0u) ring->next_seq = 1u;
    return ring->next_seq;
}

static void fill_handle(const Vp1902OutputRing *ring,
                        uint32_t slot_id,
                        uint32_t generation,
                        uint32_t seq,
                        bool reclaimed,
                        Vp1902OutSlotHandle *out)
{
    const uint32_t base = ring->ring_bus_base + slot_id * ring->slot_stride;
    out->slot_id = slot_id;
    out->generation = generation;
    out->seq = seq;
    out->slot_bus_addr = base;
    out->reg_bus_addr = base + VP1902_OUT_SLOT_REG_OFFSET;
    out->cls_bus_addr = base + VP1902_OUT_SLOT_CLS_OFFSET;
    out->reclaimed_oldest_ready = reclaimed;
}

/* Removes queue position `pos` from ready_fifo while preserving FIFO order. */
static void fifo_remove_at(Vp1902OutputRing *ring, uint8_t pos)
{
    for (uint8_t i = pos; i + 1u < ring->ready_count; ++i) {
        ring->ready_fifo[i] = ring->ready_fifo[i + 1u];
    }
    if (ring->ready_count > 0u) {
        --ring->ready_count;
    }
}

static void fifo_push_tail(Vp1902OutputRing *ring, uint8_t slot_id)
{
    if (ring->ready_count < VP1902_OUT_RING_SLOT_COUNT) {
        ring->ready_fifo[ring->ready_count++] = slot_id;
    }
}

int vp1902_out_ring_init(Vp1902OutputRing *ring,
                         uint32_t ring_bus_base,
                         uint32_t slot_stride,
                         uint8_t *host_base,
                         vp1902_out_notify_fn notify_cb,
                         void *notify_user)
{
    if (!ring || (ring_bus_base & 63u) != 0u || (slot_stride & 63u) != 0u) {
        return -1;
    }
    if (slot_stride < (VP1902_OUT_SLOT_CLS_OFFSET + VP1902_OUT_SLOT_CLS_BYTES)) {
        return -2;
    }
    memset(ring, 0, sizeof(*ring));
    ring->host_base = host_base;
    ring->ring_bus_base = ring_bus_base;
    ring->slot_stride = slot_stride;
    ring->host_reading_slot = -1;
    ring->last_published_slot = -1;
    ring->notify_cb = notify_cb;
    ring->notify_user = notify_user;

    for (uint32_t i = 0u; i < VP1902_OUT_RING_SLOT_COUNT; ++i) {
        Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, i);
        memset(h, 0, sizeof(*h));
        h->state = VP1902_SLOT_FREE;
        h->magic = VP1902_OUT_SLOT_MAGIC;
        h->producer_private = i;
        h->reg_offset = VP1902_OUT_SLOT_REG_OFFSET;
        h->reg_bytes = VP1902_OUT_SLOT_REG_BYTES;
        h->cls_offset = VP1902_OUT_SLOT_CLS_OFFSET;
        h->cls_bytes = VP1902_OUT_SLOT_CLS_BYTES;
    }
    ring_mem_fence();
    ring->initialized = true;
    return 0;
}

int vp1902_out_ring_reserve(Vp1902OutputRing *ring,
                            uint32_t isp_frame_id,
                            uint64_t isp_timestamp,
                            Vp1902OutSlotHandle *handle_out)
{
    if (!ring || !ring->initialized || !handle_out) return -1;
    memset(handle_out, 0, sizeof(*handle_out));

    int chosen = -1;
    bool reclaimed = false;

    /* 1. Prefer FREE slot first (FIFO slot scan). */
    for (uint32_t i = 0u; i < VP1902_OUT_RING_SLOT_COUNT; ++i) {
        Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, i);
        if (h->state == VP1902_SLOT_FREE) {
            chosen = (int)i;
            break;
        }
    }

    /* 2. If no FREE slot exists, reclaim OLDEST READY slot from FIFO head.
     *    NEVER select HOST_READING or NPU_WRITING! */
    if (chosen < 0) {
        while (ring->ready_count > 0u) {
            const uint8_t cand = ring->ready_fifo[0];
            fifo_remove_at(ring, 0u);
            if (cand >= VP1902_OUT_RING_SLOT_COUNT) continue;
            Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, cand);
            if (h->state == VP1902_SLOT_READY) {
                chosen = (int)cand;
                reclaimed = true;
                ++ring->dropped_oldest_count;
                break;
            }
        }
    }

    if (chosen < 0) {
        return -2;
    }

    const uint32_t sid = (uint32_t)chosen;
    Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, sid);
    /* Verify expected state immediately before transitioning to NPU_WRITING. */
    const uint32_t expected = reclaimed ? VP1902_SLOT_READY : VP1902_SLOT_FREE;
    if (h->state != expected) {
        return -3;
    }

    const uint32_t gen = next_gen(ring->generation[sid]);
    const uint32_t seq = next_seq(ring);
    ring->generation[sid] = gen;

    /* Transition -> NPU_WRITING first so any observer sees exclusive Producer ownership. */
    h->state = VP1902_SLOT_NPU_WRITING;
    ring_mem_fence();

    h->count = 0u;
    h->isp_timestamp = isp_timestamp;
    h->seq = seq;
    h->flags = VP1902_OUT_FLAG_RAW_TENSORS |
               ((isp_timestamp != 0u) ? VP1902_OUT_FLAG_ISP_TS_VALID : 0u);
    h->producer_private = (gen << 8) | (sid & 0xFFu);
    h->magic = VP1902_OUT_SLOT_MAGIC;
    h->isp_frame_id = isp_frame_id;
    h->reg_offset = VP1902_OUT_SLOT_REG_OFFSET;
    h->reg_bytes = VP1902_OUT_SLOT_REG_BYTES;
    h->cls_offset = VP1902_OUT_SLOT_CLS_OFFSET;
    h->cls_bytes = VP1902_OUT_SLOT_CLS_BYTES;
    h->reg_fnv1a = 0u;
    h->cls_fnv1a = 0u;
    h->status = 0u;
    ring_mem_fence();

    fill_handle(ring, sid, gen, seq, reclaimed, handle_out);
    return 0;
}

int vp1902_out_ring_publish(Vp1902OutputRing *ring,
                            const Vp1902OutSlotHandle *handle,
                            uint32_t reg_fnv1a,
                            uint32_t cls_fnv1a,
                            uint32_t flags,
                            uint32_t status)
{
    if (!ring || !ring->initialized || !handle ||
        handle->slot_id >= VP1902_OUT_RING_SLOT_COUNT) {
        return -1;
    }
    const uint32_t sid = handle->slot_id;
    Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, sid);
    if (h->state != VP1902_SLOT_NPU_WRITING || ring->generation[sid] != handle->generation) {
        return -2;
    }

    h->count = 2u; /* 2 raw INT8 tensors: reg [1,64,8400] + cls [1,2,8400] */
    h->flags |= flags | VP1902_OUT_FLAG_RAW_TENSORS;
    h->reg_fnv1a = reg_fnv1a;
    h->cls_fnv1a = cls_fnv1a;
    h->status = status;

    /* Ordering rule 4.2 #4-5: all NPU payload + metadata writes MUST be visible in DRAM
     * BEFORE state transitions to READY! */
    ring_mem_fence();
    h->state = VP1902_SLOT_READY;
    ring_mem_fence();

    fifo_push_tail(ring, (uint8_t)sid);
    ring->last_published_slot = (int8_t)sid;
    ++ring->total_published;

    if (ring->notify_cb) {
        ring->notify_cb(ring->notify_user, handle);
    }
    return 0;
}

int vp1902_out_ring_abort(Vp1902OutputRing *ring, const Vp1902OutSlotHandle *handle)
{
    if (!ring || !ring->initialized || !handle ||
        handle->slot_id >= VP1902_OUT_RING_SLOT_COUNT) {
        return -1;
    }
    const uint32_t sid = handle->slot_id;
    Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, sid);
    if (h->state != VP1902_SLOT_NPU_WRITING || ring->generation[sid] != handle->generation) {
        return -2;
    }
    h->count = 0u;
    h->status = 1u;
    ring_mem_fence();
    h->state = VP1902_SLOT_FREE;
    ring_mem_fence();
    ++ring->aborted_count;
    return 0;
}

int vp1902_out_ring_claim_latest(Vp1902OutputRing *ring, Vp1902OutSlotHandle *handle_out)
{
    if (!ring || !ring->initialized || !handle_out) return -1;
    memset(handle_out, 0, sizeof(*handle_out));

    /* Rule 4.2 #8: Host may hold at most 1 HOST_READING slot simultaneously. */
    if (ring->host_reading_slot >= 0) {
        return -2;
    }

    /* Scan FIFO from newest (tail) to oldest (head) for latest READY slot. */
    while (ring->ready_count > 0u) {
        const uint8_t pos = (uint8_t)(ring->ready_count - 1u);
        const uint8_t sid = ring->ready_fifo[pos];
        fifo_remove_at(ring, pos);
        if (sid >= VP1902_OUT_RING_SLOT_COUNT) continue;
        Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, sid);
        if (h->state != VP1902_SLOT_READY) continue;

        ring_mem_fence();
        h->state = VP1902_SLOT_HOST_READING;
        ring_mem_fence();
        ring->host_reading_slot = (int8_t)sid;
        fill_handle(ring, sid, ring->generation[sid], h->seq, false, handle_out);
        return 0;
    }
    return -3; /* No READY slot available */
}

int vp1902_out_ring_release(Vp1902OutputRing *ring, uint32_t slot_id, uint32_t generation)
{
    if (!ring || !ring->initialized || slot_id >= VP1902_OUT_RING_SLOT_COUNT) {
        return -1;
    }
    Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, slot_id);
    if (ring->host_reading_slot != (int8_t)slot_id ||
        h->state != VP1902_SLOT_HOST_READING ||
        ring->generation[slot_id] != generation) {
        return -2;
    }

    /* Rule 4.1: HOST_READING -> FREE (never returns to READY; never re-delivered). */
    ring_mem_fence();
    h->state = VP1902_SLOT_FREE;
    ring_mem_fence();
    ring->host_reading_slot = -1;
    return 0;
}

int vp1902_out_ring_read_header(const Vp1902OutputRing *ring,
                                uint32_t slot_id,
                                Vp1902OutSlotHeader *hdr_out)
{
    if (!ring || !ring->initialized || !hdr_out || slot_id >= VP1902_OUT_RING_SLOT_COUNT) {
        return -1;
    }
    ring_mem_fence();
    *hdr_out = *slot_hdr_ptr(ring, slot_id);
    return 0;
}

const char *vp1902_slot_state_name(uint32_t state)
{
    switch (state) {
    case VP1902_SLOT_FREE:         return "FREE";
    case VP1902_SLOT_NPU_WRITING:  return "NPU_WRITING";
    case VP1902_SLOT_READY:        return "READY";
    case VP1902_SLOT_HOST_READING: return "HOST_READING";
    default:                       return "UNKNOWN";
    }
}
