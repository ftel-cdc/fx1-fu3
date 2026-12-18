#ifndef VP1902_OUTPUT_RING_H
#define VP1902_OUTPUT_RING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "Vp1902YoloPostproc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 4-slot latest-output-wins BBox Output Ring occupying CDC_NPU_OUT0 (0xD2000000..0xD3FFFFFF, 32 MiB;
 * VP_MIRROR of VP 0x82000000..0x83FFFFFF), strictly matching README_Consumer_BBox.md:
 *   Slot 0 : 0xD2000000 .. 0xD27FFFFF (8 MiB stride)
 *   Slot 1 : 0xD2800000 .. 0xD2FFFFFF (8 MiB stride)
 *   Slot 2 : 0xD3000000 .. 0xD37FFFFF (8 MiB stride)
 *   Slot 3 : 0xD3800000 .. 0xD3FFFFFF (8 MiB stride)
 *
 * Inside each 8 MiB slot (12,352 bytes used max; remainder left empty):
 *   +0x0000 (   64 B) : Vp1902OutSlotHeader (state, bbox_count, frame_id, reserved0=0, seq, flags,
 *                       producer_private, reserved[36]=0)
 *   +0x0040 (12288 B) : Vp1902BBoxRecord boxes[512] (only boxes[0 .. bbox_count-1] valid, 24 B each)
 */
#define VP1902_OUT_RING_BASE_DEFAULT   0xD2000000u
#define VP1902_OUT_RING_TOTAL_BYTES    0x02000000u /* 32 MiB: 0xD2000000..0xD3FFFFFF */
#define VP1902_OUT_RING_SLOT_COUNT     4u
#define VP1902_OUT_RING_SLOT_STRIDE    0x00800000u /* 8 MiB per slot */

#define VP1902_OUT_SLOT_HEADER_BYTES   VP1902_YOLO_BBOX_HEADER_SIZE   /* 64 B */
#define VP1902_BBOX_MAX_PER_SLOT       VP1902_YOLO_MAX_BBOX_PER_SLOT  /* 512 */
#define VP1902_BBOX_RECORD_SIZE        VP1902_YOLO_BBOX_RECORD_SIZE   /* 24 B */
#define VP1902_BBOX_PAYLOAD_MAX_SIZE   VP1902_YOLO_BBOX_PAYLOAD_MAX   /* 12,288 B */
#define VP1902_BBOX_SLOT_USED_MAX      VP1902_YOLO_BBOX_SLOT_MAX      /* 12,352 B (0x3040) */
#define VP1902_BBOX_FLAG_TRUNCATED     VP1902_YOLO_BBOX_FLAG_TRUNCATED /* (1u << 0) */

typedef enum {
    VP1902_SLOT_FREE         = 0u,
    VP1902_SLOT_NPU_WRITING  = 1u,
    VP1902_SLOT_READY        = 2u,
    VP1902_SLOT_HOST_READING = 3u
} Vp1902SlotState;

typedef enum {
    VP1902_CLAIM_OK          = 0,
    VP1902_CLAIM_NO_NEW_DATA = 1,
    VP1902_CLAIM_BUSY_HELD   = 2,
    VP1902_CLAIM_ERROR       = -1
} Vp1902ClaimStatus;

typedef enum {
    VP1902_RELEASE_OK    = 0,
    VP1902_RELEASE_STALE = 1
} Vp1902ReleaseStatus;

/* Exact 64-byte BBoxSlot header per README_Consumer_BBox.md §2.3 & §3.
 * Producer (firmware) is the SOLE writer of `state`; Host NEVER writes DRAM directly. */
typedef struct {
    uint32_t state;             /* +0x00: Vp1902SlotState (firmware-owned) */
    uint32_t bbox_count;        /* +0x04: Number of valid bounding boxes, 0..512 */
    uint32_t frame_id;          /* +0x08: Frame ID assigned by the ISP (32-bit) */
    uint32_t reserved0;         /* +0x0C: Reserved, MUST be 0 (also zero-extends frame_id to u64 LE) */
    uint32_t seq;               /* +0x10: Monotonic publish sequence (1, 2, 3, ...) */
    uint32_t flags;             /* +0x14: VP1902_BBOX_FLAG_TRUNCATED (bit 0); bits 1..31 = 0 */
    uint32_t producer_private;  /* +0x18: Producer-private field; ignored by Host */
    uint8_t  reserved[36];      /* +0x1C..+0x3F: Reserved, MUST be 0 */
} Vp1902OutSlotHeader;

typedef struct {
    Vp1902OutSlotHeader header;
    Vp1902BBoxRecord    boxes[VP1902_BBOX_MAX_PER_SLOT];
} Vp1902BBoxSlot;

#ifdef __cplusplus
static_assert(sizeof(Vp1902OutSlotHeader) == VP1902_OUT_SLOT_HEADER_BYTES,
              "BBoxSlot header must be 64 bytes");
static_assert(offsetof(Vp1902OutSlotHeader, state) == 0u, "state offset");
static_assert(offsetof(Vp1902OutSlotHeader, bbox_count) == 4u, "bbox_count offset");
static_assert(offsetof(Vp1902OutSlotHeader, frame_id) == 8u, "frame_id offset");
static_assert(offsetof(Vp1902OutSlotHeader, reserved0) == 12u, "reserved0 offset");
static_assert(offsetof(Vp1902OutSlotHeader, seq) == 16u, "seq offset");
static_assert(offsetof(Vp1902OutSlotHeader, flags) == 20u, "flags offset");
static_assert(offsetof(Vp1902OutSlotHeader, producer_private) == 24u, "producer_private offset");
static_assert(offsetof(Vp1902OutSlotHeader, reserved) == 28u, "reserved offset");
static_assert(offsetof(Vp1902BBoxSlot, boxes) == VP1902_OUT_SLOT_HEADER_BYTES,
              "boxes must start at offset 64");
static_assert(sizeof(Vp1902BBoxSlot) == VP1902_BBOX_SLOT_USED_MAX,
              "BBoxSlot must be 12,352 bytes");
static_assert(VP1902_OUT_RING_SLOT_COUNT * VP1902_OUT_RING_SLOT_STRIDE == VP1902_OUT_RING_TOTAL_BYTES,
              "4 slots must cover 32 MiB CDC_NPU_OUT0");
static_assert(VP1902_BBOX_SLOT_USED_MAX <= VP1902_OUT_RING_SLOT_STRIDE,
              "slot content must fit in 8 MiB stride");
#else
_Static_assert(sizeof(Vp1902OutSlotHeader) == VP1902_OUT_SLOT_HEADER_BYTES,
               "BBoxSlot header must be 64 bytes");
_Static_assert(offsetof(Vp1902OutSlotHeader, state) == 0u, "state offset");
_Static_assert(offsetof(Vp1902OutSlotHeader, bbox_count) == 4u, "bbox_count offset");
_Static_assert(offsetof(Vp1902OutSlotHeader, frame_id) == 8u, "frame_id offset");
_Static_assert(offsetof(Vp1902OutSlotHeader, reserved0) == 12u, "reserved0 offset");
_Static_assert(offsetof(Vp1902OutSlotHeader, seq) == 16u, "seq offset");
_Static_assert(offsetof(Vp1902OutSlotHeader, flags) == 20u, "flags offset");
_Static_assert(offsetof(Vp1902OutSlotHeader, producer_private) == 24u, "producer_private offset");
_Static_assert(offsetof(Vp1902OutSlotHeader, reserved) == 28u, "reserved offset");
_Static_assert(offsetof(Vp1902BBoxSlot, boxes) == VP1902_OUT_SLOT_HEADER_BYTES,
               "boxes must start at offset 64");
_Static_assert(sizeof(Vp1902BBoxSlot) == VP1902_BBOX_SLOT_USED_MAX,
               "BBoxSlot must be 12,352 bytes");
_Static_assert(VP1902_OUT_RING_SLOT_COUNT * VP1902_OUT_RING_SLOT_STRIDE == VP1902_OUT_RING_TOTAL_BYTES,
               "4 slots must cover 32 MiB CDC_NPU_OUT0");
_Static_assert(VP1902_BBOX_SLOT_USED_MAX <= VP1902_OUT_RING_SLOT_STRIDE,
               "slot content must fit in 8 MiB stride");
#endif

typedef struct {
    uint32_t epoch;
    uint32_t slot_id;
    uint32_t generation;
    uint32_t seq;
    uint32_t frame_id;
    uint32_t bbox_count;
    uint32_t flags;
    uint32_t slot_bus_addr;
    uint32_t boxes_bus_addr;
    bool     reclaimed_oldest_ready;
} Vp1902OutSlotHandle;

typedef void (*vp1902_out_notify_fn)(void *user, const Vp1902OutSlotHandle *published);

typedef struct {
    uint8_t *host_base;      /* NULL on RV32 bare-metal (bus_addr used directly); non-NULL on host tests */
    uint32_t ring_bus_base;  /* 0xD2000000 */
    uint32_t slot_stride;    /* 0x00800000 (8 MiB) */
    uint32_t epoch;          /* Increments on firmware restart; validated on RELEASE */
    uint32_t next_seq;       /* Monotonic publish sequence (wraps at 2^32, skips 0) */
    uint32_t generation[VP1902_OUT_RING_SLOT_COUNT];
    /* FIFO queue of READY slot indices (head = oldest READY, tail = newest READY). */
    uint8_t  ready_fifo[VP1902_OUT_RING_SLOT_COUNT];
    uint8_t  ready_count;
    int8_t   host_reading_slot; /* -1 when unclaimed; 0..3 when claimed by Host (max 1) */
    int8_t   last_published_slot;
    uint32_t total_published;
    uint32_t dropped_oldest_count;
    uint32_t aborted_count;
    vp1902_out_notify_fn notify_cb;
    void *notify_user;
    bool initialized;
} Vp1902OutputRing;

/* Initializes 4 BBoxSlots evenly across [ring_bus_base, ring_bus_base + 4*slot_stride) to FREE. */
int vp1902_out_ring_init(Vp1902OutputRing *ring,
                         uint32_t ring_bus_base,
                         uint32_t slot_stride,
                         uint8_t *host_base,
                         uint32_t epoch,
                         vp1902_out_notify_fn notify_cb,
                         void *notify_user);

/* Producer reserve:
 *   1) Prefers FREE slot (FREE -> NPU_WRITING).
 *   2) If no FREE slot exists, reclaims OLDEST READY slot in FIFO order (READY -> NPU_WRITING).
 *   3) NEVER overwrites HOST_READING or NPU_WRITING. */
int vp1902_out_ring_reserve(Vp1902OutputRing *ring,
                            uint32_t isp_frame_id,
                            Vp1902OutSlotHandle *handle_out);

/* Producer publish (NPU_WRITING -> READY):
 * Writes bbox_count (0..512) & BBOX_FLAG_TRUNCATED, zeroes reserved bytes, executes
 * `fence iorw, iorw`, transitions state -> READY, executes `fence iorw, iorw`, and invokes notify_cb. */
int vp1902_out_ring_publish(Vp1902OutputRing *ring,
                            const Vp1902OutSlotHandle *handle,
                            uint32_t bbox_count,
                            bool truncated);

/* Producer abort (NPU_WRITING -> FREE) on error/cancel without publishing. */
int vp1902_out_ring_abort(Vp1902OutputRing *ring, const Vp1902OutSlotHandle *handle);

/* Firmware claim for Host (READY -> HOST_READING) per README_Consumer_BBox.md §5 & §7:
 *   - If Host already holds a slot, populates handle_out with the held slot and returns BUSY_HELD (2).
 *   - Selects the READY slot with newest 32-bit wrap-safe frame_id strictly newer than last_isp_frame
 *     (pass last_isp_frame = 0 to accept any READY slot).
 *   - Returns VP1902_CLAIM_OK (0), VP1902_CLAIM_NO_NEW_DATA (1), VP1902_CLAIM_BUSY_HELD (2), or ERROR (-1). */
int vp1902_out_ring_claim_latest(Vp1902OutputRing *ring,
                                 uint32_t last_isp_frame,
                                 Vp1902OutSlotHandle *handle_out);

/* Firmware release from Host (HOST_READING -> FREE) per README_Consumer_BBox.md §5 & §6:
 * Validates (epoch, slot_id, seq) and state == HOST_READING.
 * Returns VP1902_RELEASE_OK (0) on release, or VP1902_RELEASE_STALE (1) without mutating state. */
int vp1902_out_ring_release(Vp1902OutputRing *ring,
                            uint32_t epoch,
                            uint32_t slot_id,
                            uint32_t seq);

/* Reads a snapshot of slot `slot_id` 64-byte header from DRAM. */
int vp1902_out_ring_read_header(const Vp1902OutputRing *ring,
                                uint32_t slot_id,
                                Vp1902OutSlotHeader *hdr_out);

/* Reads up to max_boxes valid BBoxRecord entries from slot `slot_id` (diagnostic helper). */
int vp1902_out_ring_read_boxes(const Vp1902OutputRing *ring,
                               uint32_t slot_id,
                               Vp1902BBoxRecord *boxes_out,
                               uint32_t max_boxes,
                               uint32_t *count_out);

const char *vp1902_slot_state_name(uint32_t state);

#ifdef __cplusplus
}
#endif

#endif /* VP1902_OUTPUT_RING_H */
