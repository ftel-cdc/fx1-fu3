/**
 * @file    neon_npu_yolo.h
 * @brief   Neon NPU YOLO: person/head detection with YOLOv8n INT8 on the NEO NPU of the FX1 FPGA images (VP1902), as
 *          one blocking call from a FreeRTOS task: packed RGB888 640x640 in, boxes in frame pixels out.
 * @details The NPU driver and runtime are the NPU team's, unchanged in function:
 *          components/driver/runtime_npu/platform/FX1_VP1902 (CpuDirectExecutor, Vp1902YoloPostproc) and
 *          examples/RUNTIME_NPU_APP/vp1902 (Vp1902GraphRunner, Vp1902Preprocess). This component replaces that
 *          example's bare-metal main program:
 *          - memory comes from the caller, any address map (the example's 0xD0000000 map is Profile 2 only); every
 *            buffer lies in DDR the NPU's DMA reaches and the CPU does not cache. Nothing uses the SYSRAM/BRAM as a
 *            DMA target: on Profile 3 the NPU's DMA is connected to the DDR alone;
 *          - start-up self-tests, as in the example, choose the fastest preprocessing, upsampling and post-processing
 *            path that is bit-exact on the running FPGA image;
 *          - waiting gives the CPU away: DFC jobs end with the NEO control interrupt (PLIC) when a source is given,
 *            other waits poll briefly and then sleep a tick.
 *          Model: an MDP2 package (examples/RUNTIME_NPU_APP/tools/pack_vp1902_model.py) already in memory at
 *          model_base; neon_mdf_npu_yolo_model() (cmake/neon_npu_yolo.cmake) packs it for a given map.
 * @note    One instance, one task (the NPU is not shared).
 */
#ifndef __NEON_NPU_YOLO_H__
#define __NEON_NPU_YOLO_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Model input: 640x640 packed RGB888, rows of 1920 bytes. */
#define NEON_NPU_YOLO_INPUT_WIDTH 640U
#define NEON_NPU_YOLO_INPUT_HEIGHT 640U
#define NEON_NPU_YOLO_INPUT_STRIDE 1920U
/** Smallest memories of neon_npu_yolo_config_t (model package: its own size). */
#define NEON_NPU_YOLO_TENSOR_BYTES 0x00280000U
#define NEON_NPU_YOLO_WORK_BYTES 0x00520000U

/** Classes of the model. */
typedef enum {
    NEON_NPU_YOLO_HEAD = 0,
    NEON_NPU_YOLO_PERSON = 1
} neon_npu_yolo_class_t;

/** Results of neon_npu_yolo_init() and neon_npu_yolo_run(). */
typedef enum {
    NEON_NPU_YOLO_OK = 0,
    NEON_NPU_YOLO_E_CONFIG,     /**< memory too small or misaligned, geometry */
    NEON_NPU_YOLO_E_NPU,        /**< block IDs, idle state or DFC size of the NPU not as expected */
    NEON_NPU_YOLO_E_SELF_TEST,  /**< a DMA or GVU self-test the model depends on failed */
    NEON_NPU_YOLO_E_MODEL,      /**< no valid package at model_base (magic, CRC32, program): load it first */
    NEON_NPU_YOLO_E_PREPROCESS, /**< RGB to tensor conversion failed or timed out */
    NEON_NPU_YOLO_E_GRAPH,      /**< the network did not finish */
    NEON_NPU_YOLO_E_POSTPROCESS /**< box decoding failed or timed out */
} neon_npu_yolo_status_t;

/** Detected box in pixels of the caller's frame, x2 > x1 and y2 > y1. */
typedef struct {
    uint8_t class_id;       /**< neon_npu_yolo_class_t */
    uint8_t confidence_pct; /**< 0..100 */
    uint16_t x1, y1, x2, y2;
} neon_npu_yolo_box_t;

/** Memories, geometry and thresholds. */
typedef struct {
    uint32_t model_base; /**< MDP2 package, 64-byte aligned */
    uint32_t model_size; /**< room there */
    uint32_t arena_base; /**< intermediate tensors (3.2 MiB for YOLOv8n), 64-byte aligned */
    uint32_t arena_size;
    uint32_t work_base; /**< stage, row stack, raw outputs, scratch: NEON_NPU_YOLO_WORK_BYTES, 64 KiB aligned */
    uint32_t work_size;
    uint32_t tensor_base; /**< input tensor and self-tests: NEON_NPU_YOLO_TENSOR_BYTES, 64-byte aligned */
    uint32_t tensor_size;

    uint32_t frame_width; /**< frame the boxes refer to */
    uint32_t frame_height;
    /** The window of that frame shown in the model input ... */
    uint32_t window_x, window_y, window_width, window_height;
    /** ... and where its scaled picture lies in the 640x640 input (letterbox borders around it). */
    uint32_t picture_x, picture_y, picture_width, picture_height;

    uint32_t confidence_pct; /**< boxes below are dropped, 1..99 */
    uint32_t irq_source;     /**< PLIC source of the NEO control interrupt, 0: poll */
    uint32_t irq_priority;
    void (*log)(const char *text); /**< pieces of diagnostic text ("\n" ends a line), may be NULL */
} neon_npu_yolo_config_t;

/** What the self-tests chose. */
typedef struct {
    uint32_t bitstream;      /**< NPU generation (3: 509ede1, 113 DFC words) */
    uint32_t dfc_words;
    uint32_t gvu_read_bytes; /**< longest verified GVU bank read */
    uint32_t model_bytes;
    uint32_t model_crc32;
    uint32_t model_check_ms; /**< time of the CRC32 over the package */
    const char *preprocess;
    const char *upsample;
    const char *postprocess;
} neon_npu_yolo_info_t;

/** Times and counts of one neon_npu_yolo_run(). */
typedef struct {
    uint32_t preprocess_us;
    uint32_t graph_us;
    uint32_t postprocess_us;
    uint32_t candidates; /**< anchors above the threshold, before the non-maximum suppression */
    uint32_t boxes;      /**< boxes found; more than returned when max_boxes was smaller */
    uint32_t waits;      /**< waits on the NPU that outlasted a first burst of register reads */
    uint32_t sleeps;     /**< ticks the task slept in them */
    uint32_t dfc_waits;  /**< waits that ended with the NEO interrupt */
} neon_npu_yolo_stats_t;

/** @brief Called by neon_npu_yolo_run() when the NPU has read the picture: its buffer may be given back. */
typedef void (*neon_npu_yolo_input_done_fn)(void *user);

/**
 * @brief Check the NPU, run the self-tests, check the model package.
 * @param[in] config Copied.
 * @param[out] info May be NULL.
 * @return NEON_NPU_YOLO_OK or the failing step.
 * @warning On an FPGA image without the NPU the first register read traps: call it on NPU images only.
 */
neon_npu_yolo_status_t neon_npu_yolo_init(const neon_npu_yolo_config_t *config, neon_npu_yolo_info_t *info);
/**
 * @brief Detect in one picture. Blocks for the whole inference; other tasks run meanwhile.
 * @param[in] rgb Address of the 640x640 packed RGB888 picture, 16-byte aligned.
 * @param[in] input_done Called once in any case, also on an error. May be NULL.
 * @param[out] boxes Highest confidence first per class, at most max_boxes.
 * @param[out] count Boxes written.
 * @param[out] stats May be NULL.
 */
neon_npu_yolo_status_t neon_npu_yolo_run(uint32_t rgb, neon_npu_yolo_input_done_fn input_done, void *user,
                                         neon_npu_yolo_box_t *boxes, uint32_t max_boxes, uint32_t *count,
                                         neon_npu_yolo_stats_t *stats);
/**
 * @brief How a wait on the NPU spends its time (any task; default 0).
 * @param[in] spin_us The detecting task asks the NPU for so long before it sleeps a tick between two questions. A graph
 *            has hundreds of jobs shorter than a tick, so 0 costs much of the inference time; with a value, give the
 *            task a priority below the tasks that must not wait: it uses the CPU time they leave.
 */
void neon_npu_yolo_set_spin(uint32_t spin_us);
/** @brief Release the interrupt. Call it from the task that runs the detection, between two runs. */
void neon_npu_yolo_deinit(void);
/** @brief Text for a result. */
const char *neon_npu_yolo_status_name(neon_npu_yolo_status_t status);

#ifdef __cplusplus
}
#endif
#endif /* __NEON_NPU_YOLO_H__ */
