#ifndef VP1902_OUTPUT_RING_H
#define VP1902_OUTPUT_RING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 4-slot FIFO Output Ring occupying CDC_ISP_OUT0 / CDC_NPU_OUT0 (0xD2000000..0xD3FFFFFF, 32 MiB):
 *   Slot 0 : 0xD2000000 .. 0xD27FFFFF (8 MiB)
 *   Slot 1 : 0xD2800000 .. 0xD2FFFFFF (8 MiB)
 *   Slot 2 : 0xD3000000 .. 0xD37FFFFF (8 MiB)
 *   Slot 3 : 0xD3800000 .. 0xD3FFFFFF (8 MiB)
 *
 * Inside each 8 MiB slot (64-byte aligned):
 *   +0x000000 (   64 B) : Vp1902OutSlotHeader (state/count/isp_timestamp/seq/flags/metadata)
 *   +0x000040 (537600 B): YOLOv8n reg tensor [1, 64, 8400] INT8 (written directly by NPU)
 *   +0x083440 ( 16800 B): YOLOv8n cls tensor [1,  2, 8400] INT8 (written directly by NPU)
 */
#define VP1902_OUT_RING_BASE_DEFAULT   0xD2000000u
#define VP1902_OUT_RING_TOTAL_BYTES    0x02000000u /* 32 MiB: 0xD2000000..0xD3FFFFFF */
#define VP1902_OUT_RING_SLOT_COUNT     4u
#define VP1902_OUT_RING_SLOT_STRIDE    0x00800000u /* 8 MiB per slot (32 MiB / 4) */
#define VP1902_OUT_SLOT_HEADER_BYTES   64u
#define VP1902_OUT_SLOT_REG_OFFSET     0x00000040u /* 64-byte aligned */
#define VP1902_OUT_SLOT_REG_BYTES      537600u     /* [1, 64, 8400] INT8 */
#define VP1902_OUT_SLOT_CLS_OFFSET     0x00083440u /* align_up(0x40 + 537600, 64) */
#define VP1902_OUT_SLOT_CLS_BYTES      16800u      /* [1,  2, 8400] INT8 */
#define VP1902_OUT_SLOT_MAGIC          0x5452444Eu /* "NDRT" */

#define VP1902_OUT_FLAG_TRUNCATED      (1u << 0)
#define VP1902_OUT_FLAG_RAW_TENSORS    (1u << 1)
#define VP1902_OUT_FLAG_ISP_TS_VALID   (1u << 2)

typedef enum {
    VP1902_SLOT_FREE         = 0u,
    VP1902_SLOT_NPU_WRITING  = 1u,
    VP1902_SLOT_READY        = 2u,
    VP1902_SLOT_HOST_READING = 3u
} Vp1902SlotState;

/* 64-byte DRAM header at the start of every 8 MiB slot.
 * Offsets 0..27 match bbox_payload.h (state, count, isp_timestamp, seq, flags, producer_private).
 * Producer (firmware) is the SOLE writer of `state`; Host NEVER writes DRAM header directly. */
typedef struct {
    uint32_t state;             /* +0x00: Vp1902SlotState (firmware-owned) */
    uint32_t count;             /* +0x04: valid tensor count (2) or bbox count */
    uint64_t isp_timestamp;     /* +0x08: ISP frame timestamp (SOF/EOF packed or counter) */
    uint32_t seq;               /* +0x10: monotonic publish sequence (1, 2, 3, ...) */
    uint32_t flags;             /* +0x14: VP1902_OUT_FLAG_* */
    uint32_t producer_private;  /* +0x18: (generation << 8) | slot_id */
    uint32_t magic;             /* +0x1C: VP1902_OUT_SLOT_MAGIC */
    uint32_t isp_frame_id;      /* +0x20: hardware CSR TUNE_CH2_BUF*_FRAME ID */
    uint32_t reg_offset;        /* +0x24: byte offset to [1, 64, 8400] INT8 tensor */
    uint32_t reg_bytes;         /* +0x28: 537600 */
    uint32_t cls_offset;        /* +0x2C: byte offset to [1,  2, 8400] INT8 tensor */
    uint32_t cls_bytes;         /* +0x30: 16800 */
    uint32_t reg_fnv1a;         /* +0x34: FNV-1a checksum of reg tensor */
    uint32_t cls_fnv1a;         /* +0x38: FNV-1a checksum of cls tensor */
    uint32_t status;            /* +0x3C: 0 = OK */
} Vp1902OutSlotHeader;

#ifdef __cplusplus
static_assert(sizeof(Vp1902OutSlotHeader) == VP1902_OUT_SLOT_HEADER_BYTES,
              "Vp1902OutSlotHeader must be exactly 64 bytes");
static_assert(offsetof(Vp1902OutSlotHeader, state) == 0u &&
              offsetof(Vp1902OutSlotHeader, count) == 4u &&
              offsetof(Vp1902OutSlotHeader, isp_timestamp) == 8u &&
              offsetof(Vp1902OutSlotHeader, seq) == 16u &&
              offsetof(Vp1902OutSlotHeader, flags) == 20u &&
              offsetof(Vp1902OutSlotHeader, producer_private) == 24u,
              "Vp1902OutSlotHeader prefix offsets must match bbox_payload.h");
#else
_Static_assert(sizeof(Vp1902OutSlotHeader) == VP1902_OUT_SLOT_HEADER_BYTES,
               "Vp1902OutSlotHeader must be exactly 64 bytes");
_Static_assert(offsetof(Vp1902OutSlotHeader, state) == 0u &&
               offsetof(Vp1902OutSlotHeader, count) == 4u &&
               offsetof(Vp1902OutSlotHeader, isp_timestamp) == 8u &&
               offsetof(Vp1902OutSlotHeader, seq) == 16u &&
               offsetof(Vp1902OutSlotHeader, flags) == 20u &&
               offsetof(Vp1902OutSlotHeader, producer_private) == 24u,
               "Vp1902OutSlotHeader prefix offsets must match bbox_payload.h");
#endif

typedef struct {
    uint32_t slot_id;
    uint32_t generation;
    uint32_t seq;
    uint32_t slot_bus_addr;
    uint32_t reg_bus_addr;
    uint32_t cls_bus_addr;
    bool     reclaimed_oldest_ready;
} Vp1902OutSlotHandle;

typedef void (*vp1902_out_notify_fn)(void *user, const Vp1902OutSlotHandle *published);

typedef struct {
    uint8_t *host_base;      /* NULL on RV32 bare-metal (bus_addr used directly); non-NULL on host tests */
    uint32_t ring_bus_base;  /* 0xD2000000 */
    uint32_t slot_stride;    /* 0x00800000 (8 MiB) */
    uint32_t next_seq;       /* monotonic publish sequence */
    uint32_t generation[VP1902_OUT_RING_SLOT_COUNT];
    /* FIFO queue of READY slot indices (head = oldest READY, tail = newest READY). */
    uint8_t  ready_fifo[VP1902_OUT_RING_SLOT_COUNT];
    uint8_t  ready_count;
    int8_t   host_reading_slot; /* -1 when no slot is claimed by Host; 0..3 when claimed (max 1) */
    int8_t   last_published_slot;
    uint32_t total_published;
    uint32_t dropped_oldest_count;
    uint32_t aborted_count;
    vp1902_out_notify_fn notify_cb;
    void *notify_user;
    bool initialized;
} Vp1902OutputRing;

/* Initializes 4 slots evenly across [ring_bus_base, ring_bus_base + 4*slot_stride) to FREE.
 * Pass host_base = NULL on bare-metal FX1_VP1902; pass host RAM pointer for host unit tests. */
int vp1902_out_ring_init(Vp1902OutputRing *ring,
                         uint32_t ring_bus_base,
                         uint32_t slot_stride,
                         uint8_t *host_base,
                         vp1902_out_notify_fn notify_cb,
                         void *notify_user);

/* Producer reserve:
 *   1) Prefers FREE slot (FREE -> NPU_WRITING).
 *   2) If no FREE slot exists, reclaims the OLDEST READY slot in FIFO order (READY -> NPU_WRITING).
 *   3) NEVER overwrites HOST_READING or NPU_WRITING.
 * Returns 0 on success, -1 if no slot available or invalid args. */
int vp1902_out_ring_reserve(Vp1902OutputRing *ring,
                            uint32_t isp_frame_id,
                            uint64_t isp_timestamp,
                            Vp1902OutSlotHandle *handle_out);

/* Producer publish (NPU_WRITING -> READY):
 * Writes metadata + checksums, executes `fence iorw, iorw`, sets state = READY,
 * executes `fence iorw, iorw`, pushes slot to READY FIFO tail, and invokes notify_cb. */
int vp1902_out_ring_publish(Vp1902OutputRing *ring,
                            const Vp1902OutSlotHandle *handle,
                            uint32_t reg_fnv1a,
                            uint32_t cls_fnv1a,
                            uint32_t flags,
                            uint32_t status);

/* Producer abort (NPU_WRITING -> FREE) on error/cancel without publishing. */
int vp1902_out_ring_abort(Vp1902OutputRing *ring, const Vp1902OutSlotHandle *handle);

/* Firmware claim for Host (READY -> HOST_READING):
 * Enforces max 1 HOST_READING slot at a time. Selects the NEWEST READY slot (Section 4.1)
 * and removes it from the READY queue so it will never be delivered again or overwritten. */
int vp1902_out_ring_claim_latest(Vp1902OutputRing *ring, Vp1902OutSlotHandle *handle_out);

/* Firmware release from Host (HOST_READING -> FREE):
 * Validates slot_id & generation; transitions HOST_READING -> FREE (never back to READY). */
int vp1902_out_ring_release(Vp1902OutputRing *ring, uint32_t slot_id, uint32_t generation);

/* Reads a snapshot of slot `slot_id` header from DRAM (safe diagnostic helper). */
int vp1902_out_ring_read_header(const Vp1902OutputRing *ring,
                                uint32_t slot_id,
                                Vp1902OutSlotHeader *hdr_out);

const char *vp1902_slot_state_name(uint32_t state);

#ifdef __cplusplus
}
#endif

#endif /* VP1902_OUTPUT_RING_H */
