#include "Vp1902OutputRing.h"

#include <string.h>

static inline void ring_mem_fence(void)
{
#if defined(__riscv)
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif
}

static inline Vp1902BBoxSlot *slot_ptr(const Vp1902OutputRing *ring, uint32_t slot_id)
{
    const uint32_t off = slot_id * ring->slot_stride;
    if (ring->host_base) {
        return (Vp1902BBoxSlot *)(void *)(ring->host_base + off);
    }
    return (Vp1902BBoxSlot *)(uintptr_t)(ring->ring_bus_base + off);
}

static inline Vp1902OutSlotHeader *slot_hdr_ptr(const Vp1902OutputRing *ring, uint32_t slot_id)
{
    return &slot_ptr(ring, slot_id)->header;
}

static inline bool frame_id_is_newer(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) > 0;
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
                        uint32_t frame_id,
                        uint32_t bbox_count,
                        uint32_t flags,
                        bool reclaimed,
                        Vp1902OutSlotHandle *out)
{
    const uint32_t base = ring->ring_bus_base + slot_id * ring->slot_stride;
    out->epoch = ring->epoch;
    out->slot_id = slot_id;
    out->generation = generation;
    out->seq = seq;
    out->frame_id = frame_id;
    out->bbox_count = bbox_count;
    out->flags = flags;
    out->slot_bus_addr = base;
    out->boxes_bus_addr = base + VP1902_OUT_SLOT_HEADER_BYTES;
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
                         uint32_t epoch,
                         vp1902_out_notify_fn notify_cb,
                         void *notify_user)
{
    if (!ring || (ring_bus_base & 63u) != 0u || (slot_stride & 63u) != 0u) {
        return -1;
    }
    if (slot_stride < VP1902_BBOX_SLOT_USED_MAX) {
        return -2;
    }
    memset(ring, 0, sizeof(*ring));
    ring->host_base = host_base;
    ring->ring_bus_base = ring_bus_base;
    ring->slot_stride = slot_stride;
    ring->epoch = (epoch != 0u) ? epoch : 1u;
    ring->host_reading_slot = -1;
    ring->last_published_slot = -1;
    ring->notify_cb = notify_cb;
    ring->notify_user = notify_user;

    for (uint32_t i = 0u; i < VP1902_OUT_RING_SLOT_COUNT; ++i) {
        Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, i);
        memset(h, 0, sizeof(*h));
        h->state = VP1902_SLOT_FREE;
        h->producer_private = i;
    }
    ring_mem_fence();
    ring->initialized = true;
    return 0;
}

int vp1902_out_ring_reserve(Vp1902OutputRing *ring,
                            uint32_t isp_frame_id,
                            Vp1902OutSlotHandle *handle_out)
{
    if (!ring || !ring->initialized || !handle_out) return -1;
    memset(handle_out, 0, sizeof(*handle_out));

    int chosen = -1;
    bool reclaimed = false;

    /* 1. Prefer FREE slot first. */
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
    const uint32_t expected = reclaimed ? VP1902_SLOT_READY : VP1902_SLOT_FREE;
    if (h->state != expected) {
        return -3;
    }

    const uint32_t gen = next_gen(ring->generation[sid]);
    const uint32_t seq = next_seq(ring);
    ring->generation[sid] = gen;

    /* Transition -> NPU_WRITING first so Producer holds exclusive ownership. */
    h->state = VP1902_SLOT_NPU_WRITING;
    ring_mem_fence();

    h->bbox_count = 0u;
    h->frame_id = isp_frame_id;
    h->reserved0 = 0u;
    h->seq = seq;
    h->flags = 0u;
    h->producer_private = (gen << 8) | (sid & 0xFFu);
    memset(h->reserved, 0, sizeof(h->reserved));
    ring_mem_fence();

    fill_handle(ring, sid, gen, seq, isp_frame_id, 0u, 0u, reclaimed, handle_out);
    return 0;
}

int vp1902_out_ring_publish(Vp1902OutputRing *ring,
                            const Vp1902OutSlotHandle *handle,
                            uint32_t bbox_count,
                            bool truncated)
{
    if (!ring || !ring->initialized || !handle ||
        handle->slot_id >= VP1902_OUT_RING_SLOT_COUNT ||
        bbox_count > VP1902_BBOX_MAX_PER_SLOT) {
        return -1;
    }
    const uint32_t sid = handle->slot_id;
    Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, sid);
    if (h->state != VP1902_SLOT_NPU_WRITING || ring->generation[sid] != handle->generation ||
        h->seq != handle->seq) {
        return -2;
    }

    const uint32_t flags = truncated ? VP1902_BBOX_FLAG_TRUNCATED : 0u;
    h->bbox_count = bbox_count;
    h->reserved0 = 0u;
    h->flags = flags;
    memset(h->reserved, 0, sizeof(h->reserved));

    /* Rule 4.2 #4-5: all BBox payload + header fields MUST be visible in DRAM BEFORE state = READY! */
    ring_mem_fence();
    h->state = VP1902_SLOT_READY;
    ring_mem_fence();

    fifo_push_tail(ring, (uint8_t)sid);
    ring->last_published_slot = (int8_t)sid;
    ++ring->total_published;

    if (ring->notify_cb) {
        Vp1902OutSlotHandle pub = *handle;
        pub.bbox_count = bbox_count;
        pub.flags = flags;
        ring->notify_cb(ring->notify_user, &pub);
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
    h->bbox_count = 0u;
    h->flags = 0u;
    ring_mem_fence();
    h->state = VP1902_SLOT_FREE;
    ring_mem_fence();
    ++ring->aborted_count;
    return 0;
}

int vp1902_out_ring_claim_latest(Vp1902OutputRing *ring,
                                 uint32_t last_isp_frame,
                                 Vp1902OutSlotHandle *handle_out)
{
    if (!ring || !ring->initialized || !handle_out) return VP1902_CLAIM_ERROR;
    memset(handle_out, 0, sizeof(*handle_out));

    /* Rule 4.2 #8 & §5 idempotency: Host holds at most 1 slot; return BUSY_HELD with held slot info. */
    if (ring->host_reading_slot >= 0) {
        const uint32_t sid = (uint32_t)ring->host_reading_slot;
        const Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, sid);
        fill_handle(ring, sid, ring->generation[sid], h->seq, h->frame_id,
                    h->bbox_count, h->flags, false, handle_out);
        return VP1902_CLAIM_BUSY_HELD;
    }

    /* Select READY slot with newest 32-bit wrap-safe frame_id (breaking ties by FIFO recency). */
    int best_pos = -1;
    uint32_t best_fid = 0u;
    for (uint8_t pos = 0u; pos < ring->ready_count; ++pos) {
        const uint8_t sid = ring->ready_fifo[pos];
        if (sid >= VP1902_OUT_RING_SLOT_COUNT) continue;
        const Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, sid);
        if (h->state != VP1902_SLOT_READY) continue;
        if (last_isp_frame != 0u && !frame_id_is_newer(h->frame_id, last_isp_frame)) {
            continue;
        }
        if (best_pos < 0 || !frame_id_is_newer(best_fid, h->frame_id)) {
            best_pos = (int)pos;
            best_fid = h->frame_id;
        }
    }

    if (best_pos < 0) {
        return VP1902_CLAIM_NO_NEW_DATA;
    }

    const uint32_t sid = ring->ready_fifo[best_pos];
    fifo_remove_at(ring, (uint8_t)best_pos);
    Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, sid);
    if (h->state != VP1902_SLOT_READY) {
        return VP1902_CLAIM_ERROR;
    }

    ring_mem_fence();
    h->state = VP1902_SLOT_HOST_READING;
    ring_mem_fence();
    ring->host_reading_slot = (int8_t)sid;
    fill_handle(ring, sid, ring->generation[sid], h->seq, h->frame_id,
                h->bbox_count, h->flags, false, handle_out);
    return VP1902_CLAIM_OK;
}

int vp1902_out_ring_release(Vp1902OutputRing *ring,
                            uint32_t epoch,
                            uint32_t slot_id,
                            uint32_t seq)
{
    if (!ring || !ring->initialized || slot_id >= VP1902_OUT_RING_SLOT_COUNT) {
        return VP1902_RELEASE_STALE;
    }
    Vp1902OutSlotHeader *h = slot_hdr_ptr(ring, slot_id);
    if (epoch != ring->epoch ||
        ring->host_reading_slot != (int8_t)slot_id ||
        h->state != VP1902_SLOT_HOST_READING ||
        h->seq != seq) {
        return VP1902_RELEASE_STALE;
    }

    /* Rule 4.1: HOST_READING -> FREE (never returns to READY; never re-delivered). */
    ring_mem_fence();
    h->state = VP1902_SLOT_FREE;
    ring_mem_fence();
    ring->host_reading_slot = -1;
    return VP1902_RELEASE_OK;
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

int vp1902_out_ring_read_boxes(const Vp1902OutputRing *ring,
                               uint32_t slot_id,
                               Vp1902BBoxRecord *boxes_out,
                               uint32_t max_boxes,
                               uint32_t *count_out)
{
    if (!ring || !ring->initialized || slot_id >= VP1902_OUT_RING_SLOT_COUNT || !count_out) {
        return -1;
    }
    ring_mem_fence();
    const Vp1902BBoxSlot *slot = slot_ptr(ring, slot_id);
    const uint32_t n = slot->header.bbox_count;
    if (n > VP1902_BBOX_MAX_PER_SLOT) {
        *count_out = 0u;
        return -2;
    }
    const uint32_t copy_n = (boxes_out && max_boxes < n) ? max_boxes : n;
    if (boxes_out && copy_n > 0u) {
        memcpy(boxes_out, slot->boxes, copy_n * sizeof(Vp1902BBoxRecord));
    }
    *count_out = n;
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
