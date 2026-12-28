#ifndef VP1902_YOLO_POSTPROC_H
#define VP1902_YOLO_POSTPROC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* YOLOv8n (2 classes: 0=HEAD, 1=PERSON; 640x640 input; 8400 anchors) post-processing SDK
 * for Huins VP1902 (CVA6 RV32IMC, 100 MHz, 0 FPU, 0 RVA).
 *
 * Hybrid NPU + CPU architecture (integrated from Q3 Mode S, optimized with VP1902 ReDMA + BRAM):
 *   - N1 (NPU hardware):
 *       1. Burst cls [1,2,8400] (16,800 B) PL DDR4 -> DATA BRAM (1 single 128-bit DMA_1D).
 *       2. ReDMA TDMA_OP=2 PAD2D (2x105x80 -> 2x108x96, fill=-128) -> on-chip SRAM_A (zero DDR!).
 *       3. On-chip DMA_1D SRAM_A -> GVU VBANK0 (20,736 B).
 *       4. GVU MAXPOOL 4x4 stride-4 (opcode 7) -> VBANK2 tile summary [2, 27, 20] (5,184 B).
 *       5. Errata-1-safe 64-B TDMA_OP=0 readback VBANK2 -> DATA BRAM (or SRAM_A->DDR fallback).
 *   - C1 (CPU on zero-wait-state DATA BRAM):
 *       Word-packed 20-bit window hit-mask scan + ascending-anchor candidate extraction.
 *   - C2 (NPU ReDMA coalesced 2D-stride gather + CPU integer DFL):
 *       Coalesces consecutive candidate spans into <= 932-anchor bursts copied from reg [1,64,8400]
 *       via TDMA_OP=0 COPY (n0=64, ROW_BYTES=span, RS0=8400, WS0=span) into DATA BRAM, then runs
 *       exact Q3 16-bit integer DFL + anchor box decode in Q4 pixels.
 *   - C3 (CPU on DATA BRAM):
 *       Per-class counting sort + fast-reject division-free greedy NMS (bit-exact to Q3 golden).
 *   - C4 (CPU + NPU DMA_1D burst writeback):
 *       Merge, cap max_det (<= 512), Q16 affine restore to ISP frame pixels, 0-ULP IEEE-754 FP32
 *       Sigmoid LUT + integer Q4->FP32 conversion (zero soft-float!), and burst write to BBoxSlot.
 */

#define VP1902_YOLO_ANCHORS           8400u
#define VP1902_YOLO_CLS_CHANNELS      2u
#define VP1902_YOLO_REG_CHANNELS      64u
#define VP1902_YOLO_CLS_BYTES         (VP1902_YOLO_CLS_CHANNELS * VP1902_YOLO_ANCHORS) /* 16,800 B */
#define VP1902_YOLO_REG_BYTES         (VP1902_YOLO_REG_CHANNELS * VP1902_YOLO_ANCHORS) /* 537,600 B */
#define VP1902_YOLO_K_CAP_MAX         1024u
#define VP1902_YOLO_MAX_BBOX_PER_SLOT 512u
#define VP1902_YOLO_DEFAULT_MAX_DET   300u
#define VP1902_YOLO_BBOX_RECORD_SIZE  24u
#define VP1902_YOLO_BBOX_HEADER_SIZE  64u
#define VP1902_YOLO_BBOX_PAYLOAD_MAX  (VP1902_YOLO_MAX_BBOX_PER_SLOT * VP1902_YOLO_BBOX_RECORD_SIZE) /* 12,288 B */
#define VP1902_YOLO_BBOX_SLOT_MAX     (VP1902_YOLO_BBOX_HEADER_SIZE + VP1902_YOLO_BBOX_PAYLOAD_MAX)  /* 12,352 B */
#define VP1902_YOLO_BBOX_FLAG_TRUNCATED (1u << 0)

#define VP1902_YOLO_N1_VIEW_BYTES     20736u /* 2 * 108 * 96 */
#define VP1902_YOLO_N1_SUM_BYTES      5184u  /* 2 * 27 * 3 * 32 */
#define VP1902_YOLO_N1_SUM_OFF        VP1902_YOLO_N1_VIEW_BYTES
#define VP1902_YOLO_DDR_SCRATCH_MIN   (VP1902_YOLO_N1_VIEW_BYTES + VP1902_YOLO_N1_SUM_BYTES + 64u)
#define VP1902_YOLO_BRAM_WORK_MIN     34368u /* 5248 sum + 16832 cls + 12288 bbox/reg */

typedef enum {
    VP1902_YOLO_LABEL_HEAD   = 0u,
    VP1902_YOLO_LABEL_PERSON = 1u
} Vp1902YoloLabel;

/* Exact BBoxRecord layout per README_Consumer_BBox.md §2.2 (24 bytes, IEEE-754 binary32 LE). */
typedef struct {
    uint32_t class_id;   /* +0x00: 0 = HEAD, 1 = PERSON */
    float    confidence; /* +0x04: FP32 in [0.0f, 1.0f] */
    float    x1;         /* +0x08: FP32 ISP frame pixels */
    float    y1;         /* +0x0C: FP32 ISP frame pixels */
    float    x2;         /* +0x10: FP32 ISP frame pixels (x2 > x1) */
    float    y2;         /* +0x14: FP32 ISP frame pixels (y2 > y1) */
} Vp1902BBoxRecord;

#ifdef __cplusplus
static_assert(sizeof(float) == 4u, "float must be 4 bytes");
static_assert(sizeof(Vp1902BBoxRecord) == VP1902_YOLO_BBOX_RECORD_SIZE, "Vp1902BBoxRecord must be 24 bytes");
static_assert(offsetof(Vp1902BBoxRecord, confidence) == 4u, "confidence offset");
static_assert(offsetof(Vp1902BBoxRecord, x1) == 8u, "x1 offset");
static_assert(offsetof(Vp1902BBoxRecord, y1) == 12u, "y1 offset");
static_assert(offsetof(Vp1902BBoxRecord, x2) == 16u, "x2 offset");
static_assert(offsetof(Vp1902BBoxRecord, y2) == 20u, "y2 offset");
#else
_Static_assert(sizeof(float) == 4u, "float must be 4 bytes");
_Static_assert(sizeof(Vp1902BBoxRecord) == VP1902_YOLO_BBOX_RECORD_SIZE, "Vp1902BBoxRecord must be 24 bytes");
_Static_assert(offsetof(Vp1902BBoxRecord, confidence) == 4u, "confidence offset");
_Static_assert(offsetof(Vp1902BBoxRecord, x1) == 8u, "x1 offset");
_Static_assert(offsetof(Vp1902BBoxRecord, y1) == 12u, "y1 offset");
_Static_assert(offsetof(Vp1902BBoxRecord, x2) == 16u, "x2 offset");
_Static_assert(offsetof(Vp1902BBoxRecord, y2) == 20u, "y2 offset");
#endif

typedef enum {
    VP1902_POSTPROC_NPU_HYBRID = 0, /* NPU N1 MAXPOOL + DMA cls/reg gather into DATA BRAM + CPU DFL/NMS + DMA writeback */
    VP1902_POSTPROC_NPU_N1_DDR = 1, /* NPU N1 MAXPOOL -> PL DDR4 scratch + CPU quad-grouped PL DDR4 (zero BRAM DMA) */
    VP1902_POSTPROC_CPU_BRAM   = 2, /* DMA cls/reg gather into DATA BRAM + CPU full scan/DFL/NMS (no GVU MAXPOOL) */
    VP1902_POSTPROC_CPU_ONLY   = 3  /* Pure CPU fallback directly on PL DDR4 (golden reference) */
} Vp1902YoloPostprocMode;

typedef enum {
    VP1902_COORD_ISP_CROP_1920X1080 = 0, /* ISP 1920x1080 with CH2 center crop (420,0,1080x1080)->640x640 */
    VP1902_COORD_DIRECT_1920X1080   = 1, /* Direct stretch 1920x1080 -> 640x640 (README_Consumer_BBox.md §3) */
    VP1902_COORD_MODEL_640X640      = 2  /* Model input pixel coordinates 640x640 (Q3 yolov8_pp.py default) */
} Vp1902YoloCoordMode;

typedef void (*vp1902_pp_service_fn)(void *user);
typedef bool (*vp1902_pp_yield_fn)(void *user);

typedef struct {
    uint32_t (*npu_read32)(void *user, uint32_t npu_offset);
    void (*npu_write32)(void *user, uint32_t npu_offset, uint32_t value);
    void (*npu_fence)(void *user);
    uint32_t (*cycles)(void *user);
    /* Optional bus->host pointer translator for host tests; leave NULL on bare-metal FX1_VP1902. */
    uint8_t *(*bus_to_ptr)(void *user, uint32_t bus_addr);
    void *user;
    uint32_t poll_limit;
    uint32_t gvu_read_cap; /* 0 or 64 -> Errata-1 64-B TDMA; >= 5184 (32768 on Q7) -> 1-shot DMA_1D in N1 */
} Vp1902YoloPostprocPort;

typedef struct {
    Vp1902YoloPostprocMode mode;
    int32_t  q_min;      /* Default 116 (conf >= 0.25 for cls_scale=0.3511441648, cls_zp=119); 128 disables */
    uint32_t k_cap;      /* Candidate cap (1..1024, default 1024) */
    uint32_t max_det;    /* Max detections written to BBoxSlot (1..512, default 300) */
    uint32_t nms_n;      /* NMS IoU threshold numerator (default 7) */
    uint32_t nms_d;      /* NMS IoU threshold denominator (default 10 -> 0.7) */
    /* Affine restore from 640x640 Q4 -> ISP frame Q4:
     *   X_q4 = clamp((((v_q4 - p_x_q4) * m_x_q16 + 32768) >> 16) + crop_x_q4, 0, w_lim_q4) */
    int32_t  m_x_q16;
    int32_t  m_y_q16;
    int32_t  p_x_q4;
    int32_t  p_y_q4;
    int32_t  crop_x_q4;
    int32_t  crop_y_q4;
    int32_t  w_lim_q4;
    int32_t  h_lim_q4;
    uint32_t vpr;        /* N1 summary vectors per window row (3 for VP1902 tile layout) */
    uint32_t lpt;        /* N1 summary lanes per vector (8 for VP1902 tile layout) */
} Vp1902YoloPostprocConfig;

typedef struct {
    uint32_t cls_bus_addr;         /* [1,  2, 8400] INT8 in PL DDR4 (16,800 B, 4-B aligned) */
    uint32_t reg_bus_addr;         /* [1, 64, 8400] INT8 in PL DDR4 (537,600 B, 4-B aligned) */
    uint32_t boxes_dst_bus_addr;   /* BBoxSlot.boxes[0] in PL DDR4 (slot_base + 0x40, 64-B aligned) */
    uint32_t ddr_scratch_bus_addr; /* >= 26 KiB scratch in PL DDR4 (for NPU_N1_DDR fallback) */
    uint32_t bram_work_bus_addr;   /* Optional >= 34 KiB (80 KiB recommended) DATA BRAM buffer; 0 if unavailable */
    uint32_t bram_work_bytes;      /* Capacity of bram_work_bus_addr in bytes (0 if unavailable) */
} Vp1902YoloPostprocBuffers;

typedef struct {
    Vp1902YoloPostprocMode mode_used;
    bool     used_npu_n1;
    bool     used_bram_stage;
    bool     k_overflow;
    bool     truncated;
    uint32_t bbox_count;      /* Valid BBoxRecord entries written to boxes_dst_bus_addr (0..max_det) */
    uint32_t candidates;      /* K candidates surviving q_min */
    uint32_t kept_nms;        /* Boxes surviving per-class NMS before max_det/empty-box filter */
    uint32_t n1_hits;         /* Active 4x4 windows reported by N1 (0 in CPU-only modes) */
    uint32_t iou_evals;       /* Pairwise IoU evaluations inside NMS */
    uint32_t reg_dma_descs;   /* Coalesced TDMA_OP=0 descriptors issued for reg gather */
    uint32_t reg_dma_bytes;   /* Total bytes gathered by TDMA for reg */
    uint32_t total_cycles;
    uint32_t cls_dma_cycles;
    uint32_t n1_npu_cycles;
    uint32_t c1_scan_cycles;
    uint32_t c2_dma_cycles;
    uint32_t c2_dfl_cycles;
    uint32_t c3_nms_cycles;
    uint32_t c4_emit_cycles;
} Vp1902YoloPostprocStats;

/* Populates default bare-metal FX1_VP1902 NPU MMIO/cycle port. */
void vp1902_yolo_postproc_default_port(Vp1902YoloPostprocPort *port);

/* Populates default YOLOv8n post-processing config (conf=0.25 -> q_min=116, iou=0.7, max_det=300). */
void vp1902_yolo_postproc_default_config(Vp1902YoloPostprocConfig *cfg,
                                         Vp1902YoloCoordMode coord_mode);

/* Configures affine restore directly from active ISP frame & CH2 crop CSR geometry. */
void vp1902_yolo_postproc_set_coord_from_isp(Vp1902YoloPostprocConfig *cfg,
                                             uint32_t isp_w,
                                             uint32_t isp_h,
                                             bool crop_en,
                                             uint32_t crop_x,
                                             uint32_t crop_y,
                                             uint32_t crop_w,
                                             uint32_t crop_h);

/* Computes smallest int8 q with sigmoid(cls_scale*(q-cls_zp)) >= conf_pct/100 (1..99), or 128 if none. */
int32_t vp1902_yolo_postproc_qmin_from_conf_pct(uint32_t conf_pct);

/* Returns exact IEEE-754 binary32 bits of sigmoid(0.3511441648 * (q - 119)). */
uint32_t vp1902_yolo_postproc_sig_f32_bits(int8_t q);

/* Converts non-negative Q4 fixed-point pixel value (val = q4 / 16.0) to exact 0-ULP IEEE-754 binary32 bits. */
uint32_t vp1902_yolo_postproc_q4_to_f32_bits(uint32_t q4);

/* Executes YOLOv8n post-processing on [1,2,8400] cls + [1,64,8400] reg and writes
 * stats_out->bbox_count Vp1902BBoxRecord entries to bufs->boxes_dst_bus_addr.
 * IMPORTANT: When NPU N1 runs, caller must reset runner LUT/HW shadow cache before next NPU graph run.
 * Returns 0 on success, negative on invalid config or NPU timeout. */
/* Split-phase job state enabling CPU||NPU stream pipelining:
 *   1. vp1902_yolo_postproc_begin(..., pack_for_async=true, &job) executes all NPU work
 *      (N1 MAXPOOL + cls DMA + C1 scan + coalesced TDMA reg gather into upper 64 KiB BRAM).
 *   2. Caller can immediately launch async NPU DFC preprocess for frame k+1 (zero BRAM touch).
 *   3. vp1902_yolo_postproc_finish(&job, allow_dma_writeback=false, &st) runs 100% on CVA6
 *      + DATA BRAM (C2 DFL + C3 NMS + C4 FP32 direct word write), touching ZERO NPU MMIO. */
typedef struct {
    const Vp1902YoloPostprocPort *port;
    const Vp1902YoloPostprocConfig *cfg;
    vp1902_pp_service_fn service_cb;
    void *service_user;
    uint32_t boxes_dst_bus_addr;
    uint32_t bram_work_bus;
    uint32_t bram_work_avail;
    uint32_t pack_bram_bus;
    uint32_t poll_limit;
    uint32_t K;
    uint32_t dfl_done;
    uint32_t n0;
    uint32_t nms_t;
    uint32_t nms_kept;
    uint32_t nms_evals;
    uint32_t q_lo;
    uint32_t begin_cycles;
    uint32_t finish_cycles;
    uint8_t  phase;      /* 0=DFL, 1=SORT_INIT, 2=NMS_CLS0, 3=NMS_CLS1, 4=C4_EMIT */
    bool     fast_u32;
    bool     direct_hw;
    bool     use_bram;
    bool     reg_packed_in_bram;
    bool     active;
    Vp1902YoloPostprocStats st;
} Vp1902YoloPostprocJob;

int vp1902_yolo_postproc_begin(const Vp1902YoloPostprocPort *port,
                               const Vp1902YoloPostprocConfig *cfg,
                               const Vp1902YoloPostprocBuffers *bufs,
                               bool pack_for_async,
                               vp1902_pp_service_fn service_cb,
                               void *service_user,
                               Vp1902YoloPostprocJob *job);

/* Resumable CPU finish phase (zero NPU MMIO when allow_dma_writeback=false):
 * returns 1 if should_yield() triggered early (call again later to resume from job->dfl_done),
 * 0 when completely finished (stats_out populated), or negative on error. */
int vp1902_yolo_postproc_step(Vp1902YoloPostprocJob *job,
                              bool allow_dma_writeback,
                              vp1902_pp_yield_fn should_yield,
                              void *yield_user,
                              Vp1902YoloPostprocStats *stats_out);

int vp1902_yolo_postproc_finish(Vp1902YoloPostprocJob *job,
                                bool allow_dma_writeback,
                                Vp1902YoloPostprocStats *stats_out);

int vp1902_yolo_postproc_run(const Vp1902YoloPostprocPort *port,
                             const Vp1902YoloPostprocConfig *cfg,
                             const Vp1902YoloPostprocBuffers *bufs,
                             vp1902_pp_service_fn service_cb,
                             void *service_user,
                             Vp1902YoloPostprocStats *stats_out);

const char *vp1902_yolo_postproc_mode_name(Vp1902YoloPostprocMode mode);

#ifdef __cplusplus
}
#endif

#endif /* VP1902_YOLO_POSTPROC_H */
