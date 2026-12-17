#ifndef RUNTIME_DETECTION_OUTPUT_H
#define RUNTIME_DETECTION_OUTPUT_H

#include <stddef.h>
#include <stdint.h>

#define RUNTIME_DETECTION_FRAME_MAGIC       0x5452444Eu
#define RUNTIME_DETECTION_PROTOCOL_VERSION  1u
#define RUNTIME_DETECTION_MAX_TENSORS        2u
#define RUNTIME_DETECTION_LOCATION_COUNT     8400u
#define RUNTIME_DETECTION_MAX_CLASSES_PER_LOCATION 2u /* output1 class-score channels */
#define RUNTIME_DETECTION_MAX_COUNT           512u
#define RUNTIME_DETECTION_RING_SLOT_COUNT    4u
#define RUNTIME_DETECTION_ALIGNMENT          64u
#define RUNTIME_DETECTION_SLOT_HEADER_BYTES  64u
#define RUNTIME_DETECTION_INPUT_WIDTH         640u
#define RUNTIME_DETECTION_INPUT_HEIGHT        640u

#define RUNTIME_YOLO_OUTPUT0_CHANNELS 64u
#define RUNTIME_YOLO_OUTPUT1_CHANNELS 2u
#define RUNTIME_YOLO_OUTPUT_ELEMENT_BYTES 1u
#define RUNTIME_YOLO_OUTPUT0_BYTES \
    (RUNTIME_YOLO_OUTPUT0_CHANNELS * RUNTIME_DETECTION_LOCATION_COUNT * \
     RUNTIME_YOLO_OUTPUT_ELEMENT_BYTES)
#define RUNTIME_YOLO_OUTPUT1_BYTES \
    (RUNTIME_YOLO_OUTPUT1_CHANNELS * RUNTIME_DETECTION_LOCATION_COUNT * \
     RUNTIME_YOLO_OUTPUT_ELEMENT_BYTES)
#define RUNTIME_OUTPUT_ALIGN_UP(value, alignment) \
    (((value) + ((alignment) - 1u)) & ~((alignment) - 1u))
#define RUNTIME_YOLO_OUTPUT1_OFFSET \
    RUNTIME_OUTPUT_ALIGN_UP(RUNTIME_YOLO_OUTPUT0_BYTES, RUNTIME_DETECTION_ALIGNMENT)
#define RUNTIME_YOLO_RAW_STAGE_BYTES \
    RUNTIME_OUTPUT_ALIGN_UP(RUNTIME_YOLO_OUTPUT1_OFFSET + RUNTIME_YOLO_OUTPUT1_BYTES, \
                            RUNTIME_DETECTION_ALIGNMENT)
/* CDC_ISP_OUT0 layout: output0, aligned output1, then the four detection slots. */
#define RUNTIME_DETECTION_RING_OFFSET RUNTIME_YOLO_RAW_STAGE_BYTES

typedef enum {
    RUNTIME_DETECTION_COORDS_INPUT_FRAME_PIXELS = 1u,
} runtime_detection_coordinate_space_t;

typedef enum {
    RUNTIME_DETECTION_FRAME_TRUNCATED = 1u << 0,
    RUNTIME_DETECTION_FRAME_EMPTY = 1u << 1,
    RUNTIME_DETECTION_FRAME_ISP_TIMESTAMP_VALID = 1u << 2,
} runtime_detection_frame_flags_t;

typedef enum {
    /* Reuse FREE first; otherwise reclaim the oldest READY queue entry. */
    RUNTIME_DETECTION_SLOT_FREE = 0u,
    RUNTIME_DETECTION_SLOT_NPU_WRITING = 1u, /* runtime owns slot through result publication */
    RUNTIME_DETECTION_SLOT_READY = 2u,
    RUNTIME_DETECTION_SLOT_HOST_READING = 3u, /* claimed by Host until RELEASE is accepted */
} runtime_detection_slot_state_t;

/* The FreeRTOS ready queue is FIFO. On overflow, only its oldest READY slot
 * may be reclaimed; NPU_WRITING and HOST_READING slots are never overwritten. */

typedef enum {
    RUNTIME_DETECTION_STATUS_OK = 0u,
    RUNTIME_DETECTION_STATUS_POSTPROCESS_ERROR = 1u,
    RUNTIME_DETECTION_STATUS_OUTPUT_OVERFLOW = 2u,
} runtime_detection_status_t;

typedef struct {
    uint32_t class_id;  /* index in the model's class map */
    float confidence;  /* IEEE-754 binary32, normally [0, 1] */
    float x1;           /* coordinate_space pixels; top-left origin; x1 <= x2 */
    float y1;           /* coordinate_space pixels; top-left origin; y1 <= y2 */
    float x2;
    float y2;
} runtime_detection_result_t;

/*
 * One descriptor starts each fixed-size slot. The descriptor is 64 bytes;
 * runtime_detection_result_t records immediately follow at byte offset 64.
 * The firmware is the sole writer of slot state; Host uses CLAIM/RELEASE
 * commands, so it never writes this cache line directly.
 */
typedef struct {
    uint32_t state;               /* runtime_detection_slot_state_t; firmware-owned */
    uint32_t detection_count;     /* valid records; 0 is a valid empty result */
    uint64_t isp_timestamp;       /* ISP timestamp; units follow the ISP timestamp contract */
    uint32_t magic;               /* RUNTIME_DETECTION_FRAME_MAGIC */
    uint16_t version;             /* RUNTIME_DETECTION_PROTOCOL_VERSION */
    uint16_t flags;               /* runtime_detection_frame_flags_t bitmask */
    uint32_t device_epoch;        /* changes after firmware/runtime restart */
    uint32_t slot_id;             /* slot in CDC_ISP_OUT0 detection ring */
    uint32_t generation;          /* increments whenever this slot is reused */
    uint32_t detection_offset;    /* byte offset from slot base to first record: 64 */
    uint64_t sequence_id;         /* monotonic inference sequence within device_epoch */
    uint32_t payload_size;        /* detection_count * sizeof(runtime_detection_result_t) */
    uint16_t image_width;         /* coordinate frame dimensions; currently 640 x 640 */
    uint16_t image_height;
    uint32_t coordinate_space;    /* runtime_detection_coordinate_space_t */
    uint32_t status;              /* runtime_detection_status_t */
} runtime_detection_frame_descriptor_t;

typedef enum {
    RUNTIME_DETECTION_HOST_CMD_CLAIM = 1u,
    RUNTIME_DETECTION_HOST_CMD_RELEASE = 2u,
    RUNTIME_DETECTION_HOST_CMD_CLAIM_LATEST = 3u,
} runtime_detection_host_command_type_t;

typedef struct {
    uint32_t command;             /* runtime_detection_host_command_type_t */
    uint32_t device_epoch;
    uint32_t slot_id;
    uint32_t generation;
    uint64_t sequence_id;
} runtime_detection_host_command_t;

typedef enum {
    RUNTIME_DETECTION_HOST_STATUS_OK = 0u,
    RUNTIME_DETECTION_HOST_STATUS_INVALID_COMMAND = 1u,
    RUNTIME_DETECTION_HOST_STATUS_STALE_EPOCH = 2u,
    RUNTIME_DETECTION_HOST_STATUS_STALE_SEQUENCE = 3u,
    RUNTIME_DETECTION_HOST_STATUS_INVALID_GENERATION = 4u,
    RUNTIME_DETECTION_HOST_STATUS_SLOT_BUSY = 5u,
    RUNTIME_DETECTION_HOST_STATUS_NO_RESOURCE = 6u,
} runtime_detection_host_status_t;

typedef struct {
    uint32_t command;             /* echoed CLAIM/RELEASE command */
    uint32_t status;              /* runtime_detection_host_status_t */
    uint32_t device_epoch;
    uint32_t slot_id;
    uint32_t generation;
    uint32_t reserved;            /* zero; keeps sequence_id at wire offset 24 */
    uint64_t sequence_id;
} runtime_detection_host_response_t;

typedef enum {
    RUNTIME_DETECTION_QUEUE_OK = 0u,
    RUNTIME_DETECTION_QUEUE_NO_SLOT = 1u,
    RUNTIME_DETECTION_QUEUE_TIMEOUT = 2u,
    RUNTIME_DETECTION_QUEUE_BAD_ARGUMENT = 3u,
    RUNTIME_DETECTION_QUEUE_NOT_INITIALIZED = 4u,
    RUNTIME_DETECTION_QUEUE_ERROR = 5u,
} runtime_detection_queue_status_t;

#ifdef __cplusplus
extern "C" {
#endif

/* The FreeRTOS queue stores descriptor pointers only. Slot descriptors and
 * their payloads remain in the fixed DDR ring beginning at ring_base. */
runtime_detection_queue_status_t runtime_detection_output_queue_init(
    uintptr_t ring_base, uint32_t device_epoch);

/* Reserve a FREE slot, or reclaim the oldest READY pointer when the ring has
 * no FREE slot. A claimed HOST_READING slot is never selected. */
runtime_detection_queue_status_t runtime_detection_output_reserve(
    uint64_t isp_timestamp, uint64_t sequence_id,
    runtime_detection_frame_descriptor_t **slot_out);

/* Publish a completed post-process result at the tail of the FIFO pointer
 * queue. The caller writes records at slot + RUNTIME_DETECTION_PAYLOAD_OFFSET. */
runtime_detection_queue_status_t runtime_detection_output_publish(
    runtime_detection_frame_descriptor_t *slot, uint32_t detection_count,
    uint16_t flags, uint32_t status);

/* Stream finite-confidence candidates into a bounded min-heap. At capacity, the
 * lowest-confidence record is replaced only by a higher-confidence candidate.
 * retained_out is 1 when candidate remains in the top set, otherwise 0. */
runtime_detection_queue_status_t runtime_detection_output_consider(
    runtime_detection_frame_descriptor_t *slot,
    const runtime_detection_result_t *candidate, uint32_t *count_io,
    uint32_t *retained_out);

/* Receive the oldest queued slot and transition it to HOST_READING. timeout is
 * expressed in FreeRTOS ticks; UINT32_MAX means wait indefinitely. */
runtime_detection_queue_status_t runtime_detection_output_receive(
    uint32_t timeout_ticks, runtime_detection_frame_descriptor_t **slot_out);

/* Release only the exact generation previously received by the consumer. */
runtime_detection_queue_status_t runtime_detection_output_release(
    runtime_detection_frame_descriptor_t *slot, uint32_t generation);

/* Consumer accessor; producer-side writes must use output_consider(). */
runtime_detection_result_t *runtime_detection_output_records(
    runtime_detection_frame_descriptor_t *slot);

uint32_t runtime_detection_output_dropped_oldest_count(void);
uint32_t runtime_detection_output_ready_count(void);

#ifdef __cplusplus
}
#endif

#define RUNTIME_DETECTION_PAYLOAD_CAPACITY \
    (RUNTIME_DETECTION_MAX_COUNT * sizeof(runtime_detection_result_t))
#define RUNTIME_DETECTION_PAYLOAD_OFFSET RUNTIME_DETECTION_SLOT_HEADER_BYTES
#define RUNTIME_DETECTION_SLOT_BYTES \
    RUNTIME_OUTPUT_ALIGN_UP(sizeof(runtime_detection_frame_descriptor_t) + \
                            RUNTIME_DETECTION_PAYLOAD_CAPACITY, \
                            RUNTIME_DETECTION_ALIGNMENT)
#define RUNTIME_DETECTION_RING_BYTES \
    (RUNTIME_DETECTION_RING_SLOT_COUNT * RUNTIME_DETECTION_SLOT_BYTES)
#define RUNTIME_CDC_ISP_OUT0_USED_BYTES \
    (RUNTIME_YOLO_RAW_STAGE_BYTES + RUNTIME_DETECTION_RING_BYTES)

#if defined(__cplusplus)
static_assert(sizeof(runtime_detection_result_t) == 24u,
              "detection wire record must stay 24 bytes");
static_assert(sizeof(runtime_detection_slot_state_t) == sizeof(uint32_t),
              "slot state must remain a 32-bit shared-memory value");
static_assert(sizeof(runtime_detection_frame_descriptor_t) == 64u,
              "frame descriptor must stay 64 bytes");
static_assert(sizeof(runtime_detection_frame_descriptor_t) ==
                  RUNTIME_DETECTION_SLOT_HEADER_BYTES,
              "slot header size and descriptor size must match");
static_assert(offsetof(runtime_detection_frame_descriptor_t, state) == 0u &&
                  offsetof(runtime_detection_frame_descriptor_t, detection_count) == 4u &&
                  offsetof(runtime_detection_frame_descriptor_t, isp_timestamp) == 8u &&
                  offsetof(runtime_detection_frame_descriptor_t, sequence_id) == 40u &&
                  offsetof(runtime_detection_frame_descriptor_t, image_width) == 52u &&
                  offsetof(runtime_detection_frame_descriptor_t, status) == 60u,
              "frame descriptor wire offsets changed");
static_assert(sizeof(runtime_detection_host_command_t) == 24u,
              "host command wire record must stay 24 bytes");
static_assert(sizeof(runtime_detection_host_response_t) == 32u,
              "host response wire record must stay 32 bytes");
static_assert(offsetof(runtime_detection_host_response_t, sequence_id) == 24u,
              "host response sequence offset changed");
static_assert(sizeof(float) == 4u, "detection wire format requires binary32 float");
static_assert(RUNTIME_YOLO_OUTPUT0_BYTES == 537600u,
              "YOLO output0 [1,64,8400] INT8 size changed");
static_assert(RUNTIME_YOLO_OUTPUT1_BYTES == 16800u,
              "YOLO output1 [1,2,8400] INT8 size changed");
static_assert(RUNTIME_YOLO_RAW_STAGE_BYTES == 554432u &&
                  RUNTIME_DETECTION_PAYLOAD_CAPACITY == 12288u &&
                  RUNTIME_DETECTION_SLOT_BYTES == 12352u &&
                  RUNTIME_DETECTION_RING_BYTES == 49408u &&
                  RUNTIME_CDC_ISP_OUT0_USED_BYTES == 603840u,
              "YOLO detection output memory layout changed");
#else
_Static_assert(sizeof(runtime_detection_result_t) == 24u,
               "detection wire record must stay 24 bytes");
_Static_assert(sizeof(runtime_detection_slot_state_t) == sizeof(uint32_t),
               "slot state must remain a 32-bit shared-memory value");
_Static_assert(sizeof(runtime_detection_frame_descriptor_t) == 64u,
               "frame descriptor must stay 64 bytes");
_Static_assert(sizeof(runtime_detection_frame_descriptor_t) ==
                   RUNTIME_DETECTION_SLOT_HEADER_BYTES,
               "slot header size and descriptor size must match");
_Static_assert(offsetof(runtime_detection_frame_descriptor_t, state) == 0u &&
                   offsetof(runtime_detection_frame_descriptor_t, detection_count) == 4u &&
                   offsetof(runtime_detection_frame_descriptor_t, isp_timestamp) == 8u &&
                   offsetof(runtime_detection_frame_descriptor_t, sequence_id) == 40u &&
                   offsetof(runtime_detection_frame_descriptor_t, image_width) == 52u &&
                   offsetof(runtime_detection_frame_descriptor_t, status) == 60u,
               "frame descriptor wire offsets changed");
_Static_assert(sizeof(runtime_detection_host_command_t) == 24u,
               "host command wire record must stay 24 bytes");
_Static_assert(sizeof(runtime_detection_host_response_t) == 32u,
               "host response wire record must stay 32 bytes");
_Static_assert(offsetof(runtime_detection_host_response_t, sequence_id) == 24u,
               "host response sequence offset changed");
_Static_assert(RUNTIME_YOLO_OUTPUT0_BYTES == 537600u,
               "YOLO output0 [1,64,8400] INT8 size changed");
_Static_assert(RUNTIME_YOLO_OUTPUT1_BYTES == 16800u,
               "YOLO output1 [1,2,8400] INT8 size changed");
_Static_assert(RUNTIME_YOLO_RAW_STAGE_BYTES == 554432u &&
                   RUNTIME_DETECTION_PAYLOAD_CAPACITY == 12288u &&
                   RUNTIME_DETECTION_SLOT_BYTES == 12352u &&
                   RUNTIME_DETECTION_RING_BYTES == 49408u &&
                   RUNTIME_CDC_ISP_OUT0_USED_BYTES == 603840u,
               "YOLO detection output memory layout changed");
_Static_assert(sizeof(float) == 4u, "detection wire format requires binary32 float");
#endif

#endif
