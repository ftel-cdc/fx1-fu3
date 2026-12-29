/**
 * @file    neon_npu_yolo.cpp
 * @brief   Person/head detection on the NEO NPU (see neon_npu_yolo.h). Start-up self-tests, their test patterns and the
 *          order of one inference follow examples/RUNTIME_NPU_APP/vp1902/main.cpp (feature/runtime_npu, Baleviet1122)
 *          without its console, ISP owner, output ring and BRAM buffers.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_npu_yolo.h"
#include "neon_npu_yolo_port.h"
#include "Vp1902GraphRunner.h"
#include "Vp1902Preprocess.h"
#include "Vp1902YoloPostproc.h"
#include "fx1_vp1902_memory_map.h"
#include "uart.h"
#include <cstring>

namespace {

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
/* Work memory behind work_base: stage and row stack of the graph first (256 KiB + 1.6 MiB, Vp1902WorkspacePlan), then
 * the offsets of the runtime example's map (fx1_vp1902_memory_map.h, main.cpp). */
constexpr uint32_t kRawReg = 0x00400000u;      /* reg [1, 64, 8400] INT8 */
constexpr uint32_t kRawCls = 0x00490000u;      /* cls [1, 2, 8400] INT8 */
constexpr uint32_t kPostScratch = 0x004A0000u; /* 64 KiB: N1 summary, box records of the self-test */
constexpr uint32_t kLutScratch = 0x004C0000u;  /* 8 KiB: LUT, weights, scales */
constexpr uint32_t kTestScratch = 0x004C2000u;
constexpr uint32_t kDfcScratch = 0x004D0000u; /* 64 KiB */
constexpr uint32_t kUpsample = 0x004E0000u;   /* 20 KiB */
constexpr uint32_t kBoxes = 0x004F0000u;      /* BBoxRecord[] of the last inference */
constexpr uint32_t kLongRead = 0x00500000u;   /* 48 KiB: pattern, copy, second copy */
constexpr uint32_t kWorkEnd = 0x0050C000u;
static_assert(kWorkEnd <= NEON_NPU_YOLO_WORK_BYTES, "work memory");

/* Input tensor [1, 3, 640, 640] at tensor_base, self-test pictures above it. */
constexpr uint32_t kTensorBytes = NEON_NPU_YOLO_INPUT_STRIDE * NEON_NPU_YOLO_INPUT_HEIGHT;
constexpr uint32_t kTestSource = 0x00200000u;
constexpr uint32_t kTestTarget = 0x00220000u;
constexpr uint32_t kTestGold = 0x00240000u;
/* 320 x 40 pixels: four full tiles of the production geometry. */
constexpr uint32_t kTestWidth = 320u;
constexpr uint32_t kTestHeight = 40u;
constexpr uint32_t kTestBytes = kTestWidth * kTestHeight * 3u;
static_assert(kTestSource >= kTensorBytes && kTestGold + kTestBytes <= NEON_NPU_YOLO_TENSOR_BYTES, "tensor memory");

constexpr uint32_t kProgramWords = 16384u; /* the YOLOv8n program has 13 578 */
constexpr uint32_t kProbePollLimit = 2000000u;
constexpr uint32_t kCyclesPerUs = FX1_VP1902_CLOCK_HZ / 1000000u;

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/* One way from the RGB picture to the INT8 tensor, fastest first (order of the runtime example's measurements). */
struct Preprocess {
    const char *name;
    Vp1902PreprocMode mode;
    uint32_t flags;
};

/*==================================================================================================
*                                        LOCAL CONSTANTS
==================================================================================================*/
constexpr uint32_t kSauriaFast =
    VP1902_SAURIA_FLAG_NO_PRELOAD | VP1902_SAURIA_FLAG_AGU_SCATTER | VP1902_SAURIA_FLAG_PINGPONG;
constexpr Preprocess kPreprocess[] = {
    {"npu_dfc_sauria mini4", VP1902_PREPROC_NPU_DFC_SAURIA, VP1902_SAURIA_VBANK2_FULL | VP1902_DFC_FLAG_MINI_C4},
    {"npu_dfc_sauria", VP1902_PREPROC_NPU_DFC_SAURIA, VP1902_SAURIA_VBANK2_FULL},
    {"npu_dfc_sauria 64B", VP1902_PREPROC_NPU_DFC_SAURIA, VP1902_SAURIA_VBANK2_64B},
    {"npu_sauria_gvu direct", VP1902_PREPROC_NPU_SAURIA_GVU,
     kSauriaFast | VP1902_SAURIA_FLAG_VBANK2_DIRECT | VP1902_SAURIA_VBANK2_FULL},
    {"npu_sauria_gvu", VP1902_PREPROC_NPU_SAURIA_GVU, kSauriaFast | VP1902_SAURIA_VBANK2_64B},
    {"npu_sram_gvu", VP1902_PREPROC_NPU_SRAM_GVU, 0u},
    {"npu_dma + cpu", VP1902_PREPROC_NPU_DMA, 0u},
};
constexpr struct {
    const char *name;
    CpuDirectExecutor::UpsampleMode mode;
} kUpsampleModes[] = {{"stream", CpuDirectExecutor::UPSAMPLE_STREAM},
                      {"sram", CpuDirectExecutor::UPSAMPLE_SRAM},
                      {"split", CpuDirectExecutor::UPSAMPLE_SPLIT}};

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
/* The image runs no C++ constructors: everything here is initialized at compile time. */
__constinit Vp1902GraphRunner runner;
neon_npu_yolo_config_t cfg;
Vp1902NpuDmaPort dma_port;
Vp1902YoloPostprocPort post_port;
Vp1902YoloPostprocConfig post_config;
const Preprocess *preprocess;
bool ready;
/* The program stream in CPU memory: the interpreter reads every word of it for each inference. */
uint32_t program[kProgramWords];
/* Records are read back from uncached DDR. */
Vp1902BBoxRecord records[VP1902_YOLO_MAX_BBOX_PER_SLOT];
static_assert(sizeof(Vp1902BBoxRecord) == 24u, "BBoxRecord");

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
inline void fence() {
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}

inline uint8_t *bytes_at(uint32_t address) {
    return reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(address));
}

inline uint32_t work(uint32_t offset) {
    return cfg.work_base + offset;
}

void poll_wait(void *user) {
    (void)user;
    neon_npu_poll_wait();
}

void log_value(const char *name, uint32_t value) {
    uart_put_u32(name, value, "\n");
}

bool config_valid(const neon_npu_yolo_config_t &c) {
    const bool memory = c.model_size >= sizeof(Vp1902PkgHeader) && c.arena_size != 0u &&
                        c.work_size >= NEON_NPU_YOLO_WORK_BYTES && c.tensor_size >= NEON_NPU_YOLO_TENSOR_BYTES &&
                        ((c.model_base | c.arena_base | c.tensor_base) & 63u) == 0u && (c.work_base & 0xFFFFu) == 0u;
    const bool window = c.window_width != 0u && c.window_height != 0u && c.frame_width != 0u &&
                        c.window_x + c.window_width <= c.frame_width && c.frame_width <= 4096u &&
                        c.window_y + c.window_height <= c.frame_height && c.frame_height <= 4096u;
    const bool picture = c.picture_width != 0u && c.picture_height != 0u &&
                         c.picture_x + c.picture_width <= NEON_NPU_YOLO_INPUT_WIDTH &&
                         c.picture_y + c.picture_height <= NEON_NPU_YOLO_INPUT_HEIGHT;
    return memory && window && picture && c.confidence_pct >= 1u && c.confidence_pct <= 99u;
}

/* ---- self-tests ------------------------------------------------------------------------------------------- */

/* The tensor DMA keeps its descriptor registers over a job: the executor then writes only the changed ones. */
bool test_tdma_shadow() {
    const uint32_t source = work(kTestScratch);
    const uint32_t target = source + 64u;
    for (uint32_t i = 0u; i < 16u; ++i) {
        bytes_at(source)[i] = static_cast<uint8_t>(i * 11u + 3u);
        bytes_at(target)[i] = 0x55u;
    }
    fence();
    const uint32_t regs[16] = {0u, source, target, 1u | (1u << 16), 1u, 0u, 16u, 16u, 16u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    for (uint32_t k = 0u; k < 16u; ++k) {
        dma_port.npu_write32(dma_port.user, 0x30084u + 4u * k, regs[k]);
    }
    dma_port.npu_write32(dma_port.user, 0x30080u, 0x1u);
    bool done = false;
    for (uint32_t poll = 0u; poll < 500000u && !done; ++poll) {
        done = (dma_port.npu_read32(dma_port.user, 0x30080u) & 0x4u) != 0u;
    }
    if (!done) {
        return false;
    }
    dma_port.npu_write32(dma_port.user, 0x30080u, 0x2u);
    dma_port.npu_write32(dma_port.user, 0x3000Cu, 0x3u);
    fence();
    if (memcmp(bytes_at(source), bytes_at(target), 16u) != 0) {
        return false;
    }
    for (uint32_t k = 0u; k < 16u; ++k) {
        if (dma_port.npu_read32(dma_port.user, 0x30084u + 4u * k) != regs[k]) {
            return false;
        }
    }
    return true;
}

/* uint8 -> int8 (^0x80) of 64 bytes with the vector unit's look-up table. */
bool test_gvu_lut() {
    uint8_t *const data = bytes_at(work(kTestScratch));
    for (uint32_t i = 0u; i < 64u; ++i) {
        data[i] = static_cast<uint8_t>(i * 5u + 17u);
    }
    fence();
    const int rc = vp1902_npu_gvu_xor_msb(&dma_port, work(kTestScratch), 64u, work(kLutScratch), nullptr, poll_wait,
                                          nullptr, nullptr);
    runner.resetLutCache();
    runner.resetHwShadow();
    for (uint32_t i = 0u; rc == 0 && i < 64u; ++i) {
        if (data[i] != static_cast<uint8_t>((i * 5u + 17u) ^ 0x80u)) {
            return false;
        }
    }
    return rc == 0;
}

int run_preprocess(const Preprocess &way, const Vp1902NpuDmaPort &port, uint32_t rgb, uint32_t tensor, uint32_t width,
                   uint32_t height, Vp1902PreprocStats *stats) {
    int rc = -1;
    switch (way.mode) {
        case VP1902_PREPROC_NPU_DFC_SAURIA:
            rc = runner.dfcWords() < 113u
                     ? -1
                     : vp1902_npu_dfc_sauria_hwc_to_nchw_int8(&port, rgb, tensor, width, height, width * 3u,
                                                              work(kDfcScratch), nullptr, way.flags, poll_wait, nullptr,
                                                              stats);
            break;
        case VP1902_PREPROC_NPU_SAURIA_GVU:
            rc = vp1902_npu_sauria_gvu_hwc_to_nchw_int8_ex(&port, rgb, tensor, width, height, width * 3u,
                                                           work(kLutScratch), nullptr, way.flags, nullptr, nullptr,
                                                           stats);
            break;
        case VP1902_PREPROC_NPU_SRAM_GVU:
            rc = vp1902_npu_sram_gvu_hwc_to_nchw_int8(&port, rgb, tensor, width, height, width * 3u, work(kLutScratch),
                                                      nullptr, nullptr, nullptr, stats);
            break;
        default:
            rc = vp1902_npu_dma_hwc_to_nchw(&port, rgb, tensor, width, height, width * 3u, nullptr, nullptr, stats);
            if (rc == 0) {
                rc = vp1902_nchw_xor_msb_inplace(bytes_at(tensor), width * height * 3u, nullptr, nullptr);
            }
            break;
    }
    runner.resetLutCache();
    runner.resetHwShadow();
    return rc;
}

/* First way whose result equals the CPU's three times in a row (warm runs write only the changed DFC words). */
const Preprocess *choose_preprocess() {
    const uint32_t source = cfg.tensor_base + kTestSource;
    const uint32_t target = cfg.tensor_base + kTestTarget;
    const uint32_t gold = cfg.tensor_base + kTestGold;
    uint32_t lcg = 0x13579BDFu; /* no repetition inside the picture: a duplicated burst shows */
    for (uint32_t i = 0u; i < kTestBytes; ++i) {
        lcg = lcg * 1664525u + 1013904223u;
        bytes_at(source)[i] = static_cast<uint8_t>((lcg >> 24) ^ i);
    }
    (void)vp1902_rgb888_to_nchw(bytes_at(source), bytes_at(gold), kTestWidth, kTestHeight, VP1902_INPUT_ENC_INT8_M128,
                                nullptr, nullptr);
    Vp1902NpuDmaPort port = dma_port;
    port.poll_limit = kProbePollLimit;
    for (const Preprocess &way : kPreprocess) {
        bool same = true;
        vp1902_npu_dfc_invalidate_cache();
        for (uint32_t pass = 0u; pass < 3u && same; ++pass) {
            Vp1902PreprocStats stats{};
            memset(bytes_at(target), 0x5A, kTestBytes);
            fence();
            same = run_preprocess(way, port, source, target, kTestWidth, kTestHeight, &stats) == 0;
            fence();
            same = same && memcmp(bytes_at(target), bytes_at(gold), kTestBytes) == 0;
            neon_npu_poll_wait();
        }
        if (same) {
            vp1902_npu_dfc_invalidate_cache();
            return &way;
        }
        uart_puts("preprocess not exact: ");
        uart_puts(way.name);
        uart_puts("\n");
    }
    return nullptr;
}

const char *choose_upsample() {
    constexpr uint32_t channels = 4u, height = 20u, width = 40u;
    constexpr uint32_t in_bytes = channels * height * width;
    const uint32_t source = work(kUpsample);
    const uint32_t target = source + 0x1000u;
    for (uint32_t i = 0u; i < in_bytes; ++i) {
        bytes_at(source)[i] = static_cast<uint8_t>(i * 41u + 17u);
    }
    for (const auto &way : kUpsampleModes) {
        memset(bytes_at(target), 0x5A, in_bytes * 4u);
        fence();
        uint32_t cycles = 0u;
        bool same = runner.runUpsampleTest(source, target, channels, height, width, 2u, way.mode, &cycles) == 0;
        for (uint32_t i = 0u; i < in_bytes * 4u && same; ++i) {
            const uint32_t row = i / (width * 2u);
            const uint32_t plane = row / (height * 2u);
            const uint32_t from = (plane * height + (row % (height * 2u)) / 2u) * width + (i % (width * 2u)) / 2u;
            same = bytes_at(target)[i] == static_cast<uint8_t>(from * 41u + 17u);
        }
        if (same) {
            runner.setUpsampleMode(way.mode);
            return way.name;
        }
    }
    return nullptr;
}

/* 36 anchors in clusters over the three detection scales and both classes, four neighbours each (fillSyntheticYoloScene
 * of the runtime example). */
void fill_test_scene() {
    static constexpr uint16_t seeds[16] = {412u,  1137u, 2260u, 3385u, 4512u, 5638u, 6412u, 6785u,
                                           7124u, 7560u, 7892u, 8012u, 8115u, 8218u, 8305u, 8374u};
    uint8_t *const cls = bytes_at(work(kRawCls));
    uint8_t *const reg = bytes_at(work(kRawReg));
    memset(cls, 0x80, VP1902_YOLO_CLS_BYTES);
    for (uint32_t placed = 0u; placed < 36u; ++placed) {
        const uint32_t cluster = placed % 16u;
        const uint32_t pass = placed / 16u;
        const uint32_t anchor = (seeds[cluster] + pass * 17u) % VP1902_YOLO_ANCHORS;
        const uint32_t hit = (cluster + pass) & 1u;
        const int32_t high = 116 + static_cast<int32_t>((cluster * 3u + pass * 5u) % 12u);
        cls[hit * VP1902_YOLO_ANCHORS + anchor] = static_cast<uint8_t>(high);
        cls[(1u - hit) * VP1902_YOLO_ANCHORS + anchor] = static_cast<uint8_t>(high - 3);
        for (uint32_t side = 0u; side < 4u; ++side) {
            const int32_t peak = static_cast<int32_t>(2u + (cluster + side + pass) % 6u);
            for (int32_t bin = 0; bin < 16; ++bin) {
                const int32_t distance = bin > peak ? bin - peak : peak - bin;
                const int32_t value = 64 - distance * 14;
                reg[(side * 16u + static_cast<uint32_t>(bin)) * VP1902_YOLO_ANCHORS + anchor] =
                    static_cast<uint8_t>(value < -120 ? -120 : value);
            }
        }
    }
    fence();
}

int run_postprocess(const Vp1902YoloPostprocConfig &config, uint32_t boxes, Vp1902YoloPostprocStats *stats) {
    Vp1902YoloPostprocBuffers buffers{};
    buffers.cls_bus_addr = work(kRawCls);
    buffers.reg_bus_addr = work(kRawReg);
    buffers.boxes_dst_bus_addr = boxes;
    buffers.ddr_scratch_bus_addr = work(kPostScratch);
    const int rc = vp1902_yolo_postproc_run(&post_port, &config, &buffers, nullptr, nullptr, stats);
    if (stats->used_npu_n1) {
        runner.resetLutCache();
        runner.resetHwShadow();
    }
    fence();
    return rc;
}

/* NPU candidate search if it finds exactly the CPU's boxes, in one of the two layouts the GVU generations write. */
const char *choose_postprocess() {
    static constexpr uint32_t layouts[2][2] = {{1u, 32u}, {3u, 8u}};
    const uint32_t gold = work(kPostScratch) + 0x8000u;
    const uint32_t test = work(kPostScratch) + 0xC000u;
    fill_test_scene();
    Vp1902YoloPostprocConfig config = post_config;
    config.mode = VP1902_POSTPROC_CPU_ONLY;
    Vp1902YoloPostprocStats gold_stats{};
    post_config.mode = VP1902_POSTPROC_CPU_ONLY;
    if (run_postprocess(config, gold, &gold_stats) != 0 || gold_stats.bbox_count == 0u) {
        return nullptr;
    }
    const uint32_t size = gold_stats.bbox_count * VP1902_YOLO_BBOX_RECORD_SIZE;
    for (const auto &layout : layouts) {
        config.mode = VP1902_POSTPROC_NPU_N1_DDR;
        config.vpr = layout[0];
        config.lpt = layout[1];
        memset(bytes_at(test), 0x5A, size);
        Vp1902YoloPostprocStats stats{};
        if (run_postprocess(config, test, &stats) == 0 && stats.mode_used == VP1902_POSTPROC_NPU_N1_DDR &&
            stats.bbox_count == gold_stats.bbox_count && memcmp(bytes_at(test), bytes_at(gold), size) == 0) {
            post_config = config;
            break;
        }
    }
    return vp1902_yolo_postproc_mode_name(post_config.mode);
}

/* ---- geometry and results --------------------------------------------------------------------------------- */

/* Model input (Q4) -> frame (Q4): minus the letterbox offset, times window / picture, plus the window's origin. */
void set_geometry() {
    vp1902_yolo_postproc_default_config(&post_config, VP1902_COORD_MODEL_640X640);
    post_config.q_min = vp1902_yolo_postproc_qmin_from_conf_pct(cfg.confidence_pct);
    post_config.m_x_q16 = static_cast<int32_t>((cfg.window_width * 65536u + cfg.picture_width / 2u) / cfg.picture_width);
    post_config.m_y_q16 =
        static_cast<int32_t>((cfg.window_height * 65536u + cfg.picture_height / 2u) / cfg.picture_height);
    post_config.p_x_q4 = static_cast<int32_t>(cfg.picture_x * 16u);
    post_config.p_y_q4 = static_cast<int32_t>(cfg.picture_y * 16u);
    post_config.crop_x_q4 = static_cast<int32_t>(cfg.window_x * 16u);
    post_config.crop_y_q4 = static_cast<int32_t>(cfg.window_y * 16u);
    post_config.w_lim_q4 = static_cast<int32_t>(cfg.frame_width * 16u);
    post_config.h_lim_q4 = static_cast<int32_t>(cfg.frame_height * 16u);
}

/* Non-negative IEEE-754 binary32 times `scale`, rounded (the CPU has no FPU). */
uint32_t float_scaled(const float &value, uint32_t scale) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    const int32_t exponent = static_cast<int32_t>((bits >> 23) & 0xFFu) - 150;
    if ((bits >> 31) != 0u || exponent < -40 || exponent > 0) {
        return 0u;
    }
    const uint64_t product = static_cast<uint64_t>((bits & 0x007FFFFFu) | 0x00800000u) * scale;
    return exponent == 0 ? static_cast<uint32_t>(product)
                         : static_cast<uint32_t>((product + (1ULL << (-exponent - 1))) >> -exponent);
}

} // namespace

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
extern "C" neon_npu_yolo_status_t neon_npu_yolo_init(const neon_npu_yolo_config_t *config, neon_npu_yolo_info_t *info) {
    neon_npu_yolo_info_t found{};
    ready = false;
    if (info != nullptr) {
        *info = found;
    }
    if (config == nullptr || !config_valid(*config)) {
        return NEON_NPU_YOLO_E_CONFIG;
    }
    cfg = *config;
    neon_npu_port_set_log(cfg.log);
    neon_npu_port_irq_close();

    runner.reset();
    const bool npu_ok = runner.initNpu();
    found.bitstream = runner.bitstreamId();
    found.dfc_words = runner.dfcWords();
    if (info != nullptr) {
        *info = found;
    }
    if (!npu_ok) {
        log_value("NPU not usable, DFC words ", found.dfc_words);
        return NEON_NPU_YOLO_E_NPU;
    }
    vp1902_npu_dma_default_port(&dma_port);
    vp1902_yolo_postproc_default_port(&post_port);
    set_geometry();
    /* The DMA reaches the DDR only: both targets of the long-read test lie there, no BRAM buffers for the executor. */
    found.gvu_read_bytes = runner.runGvuLongReadSelfTest(work(kLongRead), work(kLongRead) + 0x8000u);
    runner.setTdmaShadowEnabled(test_tdma_shadow());
    if (!test_gvu_lut()) {
        uart_puts("GVU table look-up self-test failed\n");
        return NEON_NPU_YOLO_E_SELF_TEST;
    }
    preprocess = choose_preprocess();
    found.upsample = choose_upsample();
    found.postprocess = choose_postprocess();
    if (preprocess == nullptr || found.upsample == nullptr || found.postprocess == nullptr) {
        uart_puts("no exact preprocess, upsample or postprocess path\n");
        return NEON_NPU_YOLO_E_SELF_TEST;
    }
    found.preprocess = preprocess->name;

    const Vp1902MemoryRegions regions = {cfg.model_base, cfg.model_size, cfg.arena_base,
                                         cfg.arena_size, cfg.work_base,  kRawReg,
                                         cfg.work_base,  cfg.work_size};
    const uint32_t check_start = fx1_cycles();
    const int plan_rc = runner.validateAndPlan(regions, program, kProgramWords);
    found.model_check_ms = (fx1_cycles() - check_start) / (FX1_VP1902_CLOCK_HZ / 1000u);
    const Vp1902WorkspacePlan &plan = runner.plan();
    found.model_bytes = plan.pkg_bytes;
    found.model_crc32 = plan.payload_crc32;
    if (info != nullptr) {
        *info = found;
    }
    if (plan_rc != 0 || plan.num_outputs != 2u || plan.input_encoding != VP1902_INPUT_ENC_INT8_M128 ||
        plan.output_bytes[plan.reg_output_idx] != VP1902_YOLO_REG_BYTES ||
        plan.output_bytes[plan.cls_output_idx] != VP1902_YOLO_CLS_BYTES) {
        log_value("model package refused, code -", static_cast<uint32_t>(-plan_rc));
        return NEON_NPU_YOLO_E_MODEL;
    }
    if ((plan.flags & VP1902_PKG_FLAG_GVU_LONG_READ) != 0u && !runner.gvuLongReadVerified()) {
        uart_puts("the model needs GVU long reads, the self-test failed\n");
        return NEON_NPU_YOLO_E_SELF_TEST;
    }
    (void)neon_npu_port_irq_open(cfg.irq_source, cfg.irq_priority);
    ready = true;
    return NEON_NPU_YOLO_OK;
}

extern "C" neon_npu_yolo_status_t neon_npu_yolo_run(uint32_t rgb, neon_npu_yolo_input_done_fn input_done, void *user,
                                                    neon_npu_yolo_box_t *boxes, uint32_t max_boxes, uint32_t *count,
                                                    neon_npu_yolo_stats_t *stats) {
    neon_npu_yolo_stats_t times{};
    *count = 0u;
    if (stats != nullptr) {
        *stats = times;
    }
    if (!ready || (rgb & 15u) != 0u) {
        if (input_done != nullptr) {
            input_done(user);
        }
        return NEON_NPU_YOLO_E_CONFIG;
    }
    Vp1902PreprocStats pre{};
    neon_npu_port_waits_t waits{};
    neon_npu_port_take_waits(&waits);
    const uint32_t start = fx1_cycles();
    const int pre_rc = run_preprocess(*preprocess, dma_port, rgb, cfg.tensor_base, NEON_NPU_YOLO_INPUT_WIDTH,
                                      NEON_NPU_YOLO_INPUT_HEIGHT, &pre);
    if (input_done != nullptr) {
        input_done(user);
    }
    if (pre_rc != 0) {
        vp1902_npu_dfc_invalidate_cache();
        return NEON_NPU_YOLO_E_PREPROCESS;
    }
    const uint32_t graph_start = fx1_cycles();
    const Vp1902WorkspacePlan &plan = runner.plan();
    uint32_t outputs[VP1902_PKG_MAX_OUTPUTS] = {};
    outputs[plan.reg_output_idx] = work(kRawReg);
    outputs[plan.cls_output_idx] = work(kRawCls);
    Vp1902RunStats graph{};
    const int graph_rc = runner.runToOutputs(cfg.tensor_base, outputs, nullptr, nullptr, &graph);
    vp1902_npu_dfc_invalidate_cache(); /* the graph's DFC jobs overwrote the preprocessing's registers */
    if (graph_rc != 0) {
        uart_put_u32("graph stopped in step ", graph.steps_run, ", code -");
        log_value("", static_cast<uint32_t>(-graph_rc));
        return NEON_NPU_YOLO_E_GRAPH;
    }
    const uint32_t post_start = fx1_cycles();
    Vp1902YoloPostprocStats post{};
    if (run_postprocess(post_config, work(kBoxes), &post) != 0) {
        return NEON_NPU_YOLO_E_POSTPROCESS;
    }
    const uint32_t copied = post.bbox_count < max_boxes ? post.bbox_count : max_boxes;
    memcpy(records, bytes_at(work(kBoxes)), copied * sizeof(records[0]));
    for (uint32_t i = 0u; i < copied; ++i) {
        neon_npu_yolo_box_t &box = boxes[i];
        box.class_id = static_cast<uint8_t>(records[i].class_id);
        box.confidence_pct = static_cast<uint8_t>(float_scaled(records[i].confidence, 100u));
        box.x1 = static_cast<uint16_t>(float_scaled(records[i].x1, 1u));
        box.y1 = static_cast<uint16_t>(float_scaled(records[i].y1, 1u));
        box.x2 = static_cast<uint16_t>(float_scaled(records[i].x2, 1u));
        box.y2 = static_cast<uint16_t>(float_scaled(records[i].y2, 1u));
    }
    *count = copied;
    times.preprocess_us = (graph_start - start) / kCyclesPerUs;
    times.graph_us = (post_start - graph_start) / kCyclesPerUs;
    times.postprocess_us = (fx1_cycles() - post_start) / kCyclesPerUs;
    times.candidates = post.candidates;
    times.boxes = post.bbox_count;
    neon_npu_port_take_waits(&waits);
    times.waits = waits.waits;
    times.sleeps = waits.sleeps;
    times.dfc_waits = waits.dfc;
    if (stats != nullptr) {
        *stats = times;
    }
    return NEON_NPU_YOLO_OK;
}

extern "C" void neon_npu_yolo_set_spin(uint32_t spin_us) {
    neon_npu_port_set_spin(spin_us);
}

extern "C" void neon_npu_yolo_deinit(void) {
    neon_npu_port_irq_close();
    ready = false;
}

extern "C" const char *neon_npu_yolo_status_name(neon_npu_yolo_status_t status) {
    switch (status) {
        case NEON_NPU_YOLO_OK:
            return "ok";
        case NEON_NPU_YOLO_E_CONFIG:
            return "configuration";
        case NEON_NPU_YOLO_E_NPU:
            return "NPU not found or not idle";
        case NEON_NPU_YOLO_E_SELF_TEST:
            return "NPU self-test";
        case NEON_NPU_YOLO_E_MODEL:
            return "no valid model package in the DDR";
        case NEON_NPU_YOLO_E_PREPROCESS:
            return "preprocessing";
        case NEON_NPU_YOLO_E_GRAPH:
            return "network run";
        case NEON_NPU_YOLO_E_POSTPROCESS:
            return "box decoding";
        default:
            return "unknown";
    }
}
