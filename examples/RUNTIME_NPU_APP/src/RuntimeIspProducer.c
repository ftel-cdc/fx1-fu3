#include "RuntimeIspProducer.h"
#include "RuntimeInputProvider.h"

#include "neon_camera_runtime.h"
#include "isp/platform/fx1/fx1_isp_backend.h"
#include "isp/platform/fx1/fx1_isp_irq.h"
#include "fx1_isp/fx1_isp_csr.h"
#include "fx1_isp/fx1_isp_ingress_regs.h"
#include "fx1_csi2/fx1_csi2_regs.h"
#include "isp_profile_data.h"
#include "neon_freertos_fx1.h"
#include "fx1_fw.h"
#include "fx1/fx1_memory_map.h"
#include "FreeRTOS.h"
#include "task.h"
#include "uart.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifndef FX1_ISP_INGRESS_BASE
#define FX1_ISP_INGRESS_BASE 0x11050000u
#endif
#ifndef RUNTIME_ISP_CSR_BASE
#error "RUNTIME_ISP_CSR_BASE must be supplied by the CMake target configuration"
#endif

#define ISP_SENSOR_WIDTH        RUNTIME_ISP_SENSOR_WIDTH
#define ISP_SENSOR_HEIGHT       RUNTIME_ISP_SENSOR_HEIGHT
#define ISP_RGB_WIDTH           RUNTIME_INPUT_FRAME_WIDTH
#define ISP_RGB_HEIGHT          RUNTIME_INPUT_FRAME_HEIGHT
#define ISP_RGB_STRIDE          FX1_ISP_CH2_RGB_STRIDE
#define ISP_RGB_SLOT_BYTES      FX1_ISP_CH2_RGB_SLOT_BYTES
#define ISP_INITIAL_FRAMES      3u
#define ISP_SETUP_TIMEOUT_US    5000000u
#define ISP_FRAME_TIMEOUT_US    20000000u
#define ISP_STOP_TIMEOUT_US     5000000u

_Static_assert(FX1_ISP_CH2_RGB_SLOT_BYTES == 0x0012C000u, "CH2 RGB slot must be 0x0012C000 bytes");
_Static_assert(FX1_ISP_CH2_RGB_SLOT_STRIDE >= FX1_ISP_CH2_RGB_SLOT_BYTES,
               "CH2 RGB slot stride must contain the frame payload");
_Static_assert(FX1_ISP_CH2_RGB_SLOT_COUNT == 4u, "CH2 RGB pool must have 4 slots");
_Static_assert(FX1_ISP_CH2_RGB_END_EXCLUSIVE <= RUNTIME_INPUT_PREPROCESS_BASE,
               "CH2 RGB pool must not overlap the preprocessing workspace");

static fx1_isp_profile_t g_profile;
static fx1_isp_backend_t g_backend;
static neon_camera_session_t g_session = NEON_CAMERA_SESSION_INITIALIZER;
static TaskHandle_t g_producer_task;
static fx1_isp_io_t g_isp_io;
static fx1_isp_irq_bits_t g_irq_masks;
static neon_camera_frame_t g_held_frame;
static bool g_holding_frame;
static bool g_lock_proof_done;

static uint64_t ticks_from_us(uint32_t us)
{
    return (uint64_t)us * (FX1_MTIME_HZ / 1000000u);
}

static uint32_t fnv1a_bytes(const uint8_t *p, uint32_t n)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; ++i) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

static void fail_isp(const char *where, int32_t status)
{
    uart_puts("[NEON_RT_NPU_E2E] ISP_FAIL ");
    uart_puts(where);
    uart_put_i32(" status=", status, "");
    uart_put_u32(" phase=", g_backend.phase, "");
    uart_put_u32(" step=", g_backend.setup_step, "");
    uart_put_u32(" tstage=", g_backend.table_stage, "");
    uart_put_u32(" tidx=", g_backend.table_index, "\r\n");
    uart_put_hex("[NEON_RT_NPU_E2E] ISP_DIAG dma_err=", fx1_read32(RUNTIME_ISP_CSR_BASE + FX1_ISP_DMA_ERR_OFFSET), "");
    uart_put_hex(" tune_st=", fx1_read32(RUNTIME_ISP_CSR_BASE + FX1_ISP_TUNE_STATUS_OFFSET), "");
    uart_put_hex(" tune_err=", fx1_read32(RUNTIME_ISP_CSR_BASE + FX1_ISP_TUNE_ERROR_OFFSET), "");
    uart_put_hex(" lsc_ps=", fx1_read32(RUNTIME_ISP_CSR_BASE + FX1_ISP_LSC_PROFILE_STATUS_OFFSET), "");
    uart_put_hex(" lsc_ls=", fx1_read32(RUNTIME_ISP_CSR_BASE + FX1_ISP_LSC_LOAD_STATUS_OFFSET), "");
    uart_put_hex(" lsc_err=", fx1_read32(RUNTIME_ISP_CSR_BASE + FX1_ISP_LSC_ERROR_OFFSET), "\r\n");
    uart_put_hex("[NEON_RT_NPU_E2E] ISP_DIAG ee_st=", fx1_read32(RUNTIME_ISP_CSR_BASE + FX1_ISP_EE_STATUS_OFFSET), "");
    uart_put_hex(" ch2_geom=", fx1_read32(RUNTIME_ISP_CSR_BASE + FX1_ISP_CH2_GEOMETRY_STATUS_OFFSET), "");
    uart_put_u32(" ch2_w=", fx1_read32(RUNTIME_ISP_CSR_BASE + FX1_ISP_CH2_RESIZER_OUT_W_OFFSET), "");
    uart_put_u32(" ch2_h=", fx1_read32(RUNTIME_ISP_CSR_BASE + FX1_ISP_CH2_RESIZER_OUT_H_OFFSET), "");
    uart_put_hex(" rec_st=", fx1_read32(RUNTIME_ISP_CSR_BASE + FX1_ISP_COMMON_RECOVERY_STATUS_OFFSET), "");
    uart_put_hex(" ing_st=", fx1_read32(FX1_ISP_INGRESS_BASE + FX1_ISP_INGRESS_STATUS_OFFSET), "\r\n");
    fx1_fail(0x4953u);
}

/* ---- ISP MMIO & backend port callbacks ---------------------------------- */

static uint32_t isp_mmio_read(void *user, uint32_t offset)
{
    (void)user;
    return fx1_read32(RUNTIME_ISP_CSR_BASE + offset);
}

static void isp_mmio_write(void *user, uint32_t offset, uint32_t value)
{
    (void)user;
    fx1_write32(RUNTIME_ISP_CSR_BASE + offset, value);
}

static void isp_mmio_barrier(void *user)
{
    (void)user;
    fx1_mb();
}

static void isp_dma_prepare_cb(void *user, uint32_t address, uint32_t bytes, bool output)
{
    (void)user;
    fx1_dma_prepare((const volatile void *)(uintptr_t)address, bytes,
                    output ? FX1_DMA_FROM_DEVICE : FX1_DMA_TO_DEVICE);
}

static void isp_dma_complete_cb(void *user, uint32_t address, uint32_t bytes)
{
    (void)user;
    fx1_dma_complete((const volatile void *)(uintptr_t)address, bytes, FX1_DMA_FROM_DEVICE);
}

static BaseType_t isp_irq_handler(void *user)
{
    (void)user;
    fx1_isp_irq_gate(&g_isp_io);
    BaseType_t woken = pdFALSE;
    if (g_producer_task != NULL) {
        vTaskNotifyGiveFromISR(g_producer_task, &woken);
    }
    return woken;
}

static bool isp_irq_attach_cb(void *user)
{
    return NEON_FX1_IRQ_Register(FX1_IRQ_ISP, 3u, isp_irq_handler, user) == pdPASS;
}

static void isp_irq_detach_cb(void *user)
{
    (void)NEON_FX1_IRQ_Unregister(FX1_IRQ_ISP, isp_irq_handler, user);
}

static void wait_isp_or_cmd(TickType_t ticks)
{
    bool pending = false;
    taskENTER_CRITICAL();
    if (runtime_input_owner_poll_cmd() != RUNTIME_INPUT_CMD_NONE) {
        pending = true;
    } else if (g_backend.attached) {
        pending = fx1_isp_irq_rearm(&g_isp_io, g_irq_masks);
    }
    taskEXIT_CRITICAL();
    if (pending) return;

    (void)ulTaskNotifyTake(pdTRUE, ticks);

    if (g_backend.attached) {
        taskENTER_CRITICAL();
        fx1_isp_irq_gate(&g_isp_io);
        taskEXIT_CRITICAL();
    }
}

/* ---- VP-only ISP_INGRESS and MIPI CSI-2 TPG path ------------------------ */

static uint32_t ing_rd(uint32_t offset)
{
    return fx1_read32(FX1_ISP_INGRESS_BASE + offset);
}

static void ing_wr(uint32_t offset, uint32_t value)
{
    fx1_write32(FX1_ISP_INGRESS_BASE + offset, value);
    fx1_mb();
}

static uint32_t ing_drain_contexts(uint32_t *last_outcome,
                                   uint32_t *last_isp_frame,
                                   uint32_t *last_lines,
                                   uint32_t *last_samples)
{
    uint32_t popped = 0u;
    while ((ing_rd(FX1_ISP_INGRESS_CTX_COUNT_OFFSET) & FX1_ISP_INGRESS_CTX_COUNT_READY_MASK) != 0u) {
        uint32_t outcome = ing_rd(FX1_ISP_INGRESS_CTX_OUTCOME_OFFSET);
        uint32_t isp_frame = ing_rd(FX1_ISP_INGRESS_CTX_ISP_FRAME_OFFSET);
        uint32_t lines = ing_rd(FX1_ISP_INGRESS_CTX_LINES_OFFSET);
        uint32_t samples = ing_rd(FX1_ISP_INGRESS_CTX_SAMPLES_OFFSET);
        ing_wr(FX1_ISP_INGRESS_CTX_POP_OFFSET, 1u);
        if (last_outcome) *last_outcome = outcome;
        if (last_isp_frame) *last_isp_frame = isp_frame;
        if (last_lines) *last_lines = lines;
        if (last_samples) *last_samples = samples;
        ++popped;
    }
    return popped;
}

static bool ing_set_source(bool direct)
{
    /* Clear sticky status bits before requesting a source switch. */
    uint32_t sticky = ing_rd(FX1_ISP_INGRESS_STATUS_OFFSET) & FX1_ISP_INGRESS_STATUS_STICKY_MASK;
    if (sticky != 0u) {
        ing_wr(FX1_ISP_INGRESS_STATUS_OFFSET, sticky);
    }
    ing_wr(FX1_ISP_INGRESS_CTRL_OFFSET, direct ? FX1_ISP_INGRESS_CTRL_SOURCE_MASK : 0u);
    uint32_t st = ing_rd(FX1_ISP_INGRESS_STATUS_OFFSET);
    bool is_direct = (st & FX1_ISP_INGRESS_STATUS_DIRECT_MASK) != 0u;
    return is_direct == direct && (st & FX1_ISP_INGRESS_STATUS_SWITCH_REFUSED_MASK) == 0u;
}

static uint32_t csi_rd(uint32_t offset)
{
    return fx1_read32(FX1_MIPI_CSR_BASE + offset);
}

static void csi_wr(uint32_t offset, uint32_t value)
{
    fx1_write32(FX1_MIPI_CSR_BASE + offset, value);
    fx1_mb();
}

static void csi_configure_direct_stream(uint32_t width, uint32_t height)
{
    uint32_t version = csi_rd(FX1_CSI2_IP_VERSION);
    if (version != FX1_CSI2_IP_VERSION_RESET) {
        fail_isp("MIPI CSI-2 RX IP_VERSION mismatch (run fx1_soc with --camera)", (int32_t)version);
    }

    /* Keep RAW DMA disabled; pixels flow on AXI4-Stream directly into ISP_INGRESS. */
    csi_wr(FX1_CSI2_GLOBAL_IRQ_ENABLE, 0u);
    csi_wr(FX1_CSI2_DMA_CONTROL, 0u);
    csi_wr(FX1_CSI2_TPG_CONTROL, 0u);

    /* Core must be enabled. */
    uint32_t core = csi_rd(FX1_CSI2_CORE_CONFIG);
    if ((core & FX1_CSI2_CORE_CONFIG_CORE_ENABLE_MASK) == 0u) {
        csi_wr(FX1_CSI2_CORE_CONFIG, core | FX1_CSI2_CORE_CONFIG_CORE_ENABLE_MASK);
    }

    /* STREAM_FORMAT may only change while AXIS_ENABLE=0 (reset default is 0x3: on+packed).
     * Switch to RAW16 unpacked (STREAM_FORMAT=0), then enable AXIS_ENABLE=1. */
    uint32_t cur = csi_rd(FX1_CSI2_STREAM_CONFIG);
    if ((cur & FX1_CSI2_STREAM_CONFIG_AXIS_ENABLE_MASK) != 0u) {
        csi_wr(FX1_CSI2_STREAM_CONFIG, cur & ~FX1_CSI2_STREAM_CONFIG_AXIS_ENABLE_MASK);
    }
    csi_wr(FX1_CSI2_STREAM_CONFIG, 0u); /* disabled + RAW16 */
    csi_wr(FX1_CSI2_STREAM_CONFIG, FX1_CSI2_STREAM_CONFIG_AXIS_ENABLE_MASK); /* enabled + RAW16 */

    if (csi_rd(FX1_CSI2_STREAM_CONFIG) != FX1_CSI2_STREAM_CONFIG_AXIS_ENABLE_MASK) {
        fail_isp("CSI-2 STREAM_CONFIG RAW16 enable", (int32_t)csi_rd(FX1_CSI2_STREAM_CONFIG));
    }

    csi_wr(FX1_CSI2_EXPECTED_RESOLUTION, (height << 16) | (width & 0xFFFFu));
    csi_wr(FX1_CSI2_IRQ_STATUS, FX1_CSI2_IRQ_ENABLE_IRQ_ENABLE_MASK_MASK);
}

static void csi_disable_stream(void)
{
    csi_wr(FX1_CSI2_TPG_CONTROL, 0u);
    uint32_t cur = csi_rd(FX1_CSI2_STREAM_CONFIG);
    csi_wr(FX1_CSI2_STREAM_CONFIG, cur & ~FX1_CSI2_STREAM_CONFIG_AXIS_ENABLE_MASK);
}

static void csi_trigger_tpg_frame_raw10(uint32_t width, uint32_t height)
{
    csi_wr(FX1_CSI2_TPG_RESOLUTION, (height << 16) | (width & 0xFFFFu));
    const uint32_t fmt = FX1_CSI2_TPG_CONTROL_TPG_PIXEL_FORMAT_MASK; /* 1 = RAW10 */
    csi_wr(FX1_CSI2_TPG_CONTROL, FX1_CSI2_TPG_CONTROL_TPG_ENABLE_MASK | fmt);
    csi_wr(FX1_CSI2_TPG_CONTROL, fmt); /* frame in progress completes cleanly */
}

static neon_camera_result_t recycle_stale_ready_slots(void)
{
    const neon_camera_result_t r = neon_camera_session_recycle_stale_rgb(&g_session);
    if (r == NEON_CAMERA_OK || r == NEON_CAMERA_NO_DATA || r == NEON_CAMERA_BUSY)
        return NEON_CAMERA_OK;
    return r;
}

static neon_camera_result_t poll_session_burst(void)
{
    for (unsigned i = 0; i < 64u; ++i) {
        neon_camera_result_t r = neon_camera_session_poll(&g_session);
        if (g_session.status.state == NEON_CAMERA_FAULTED)
            return g_session.status.last_error != NEON_CAMERA_OK ?
                g_session.status.last_error : NEON_CAMERA_HW_ERROR;
        if (r == NEON_CAMERA_NO_DATA) break;
        if (r != NEON_CAMERA_OK && r != NEON_CAMERA_PENDING) return r;
        r = recycle_stale_ready_slots();
        if (r != NEON_CAMERA_OK) return r;
    }
    /* Retry a transient backend BUSY result even when this poll found no new
     * output; otherwise stale DONE slots could remain unrecycled indefinitely. */
    return recycle_stale_ready_slots();
}

static void stream_one_mipi_frame(uint32_t *out_isp_frame)
{
    const uint64_t retired_before = g_session.status.retired;
    const uint64_t deadline = fx1_mtime() + ticks_from_us(ISP_FRAME_TIMEOUT_US);
    bool ctx_ok = false;
    uint32_t ctx_isp_frame = 0u;

    csi_trigger_tpg_frame_raw10(ISP_SENSOR_WIDTH, ISP_SENSOR_HEIGHT);

    while (fx1_mtime() < deadline) {
        const neon_camera_result_t poll_result = poll_session_burst();
        if (poll_result != NEON_CAMERA_OK)
            fail_isp("ISP poll/recycle failed while waiting for MIPI frame", (int32_t)poll_result);

        uint32_t outcome = 0u, isp_frame = 0u, lines = 0u, samples = 0u;
        if (ing_drain_contexts(&outcome, &isp_frame, &lines, &samples) != 0u) {
            uint32_t code = outcome & FX1_ISP_INGRESS_CTX_OUTCOME_CODE_MASK;
            uint32_t cause = (outcome & FX1_ISP_INGRESS_CTX_OUTCOME_CAUSE_MASK) >>
                             FX1_ISP_INGRESS_CTX_OUTCOME_CAUSE_SHIFT;
            if (code != FX1_ISP_INGRESS_OUTCOME_OK || lines != ISP_SENSOR_HEIGHT) {
                uart_put_u32("[NEON_RT_NPU_E2E] INGRESS_CTX_ERR code=", code, "");
                uart_put_u32(" cause=", cause, "");
                uart_put_u32(" lines=", lines, "");
                uart_put_u32(" samples=", samples, "\r\n");
                fail_isp("ISP_INGRESS frame outcome not OK", (int32_t)code);
            }
            ctx_ok = true;
            ctx_isp_frame = isp_frame;
        }

        if (ctx_ok && g_session.status.retired > retired_before) {
            if (out_isp_frame) *out_isp_frame = ctx_isp_frame;
            return;
        }
        wait_isp_or_cmd(1u);
    }

    fail_isp("timeout waiting for MIPI -> ISP CH2 RGB888 frame", NEON_CAMERA_TIMEOUT);
}

static void initialize_mipi_isp_pipeline(void)
{
    /* 1. Verify VP ISP_INGRESS is present and bound to CSI-2 RX (--camera). */
    uint32_t ing_id = ing_rd(FX1_ISP_INGRESS_ID_OFFSET);
    uint32_t ing_cap = ing_rd(FX1_ISP_INGRESS_CAPABILITY_OFFSET);
    if (ing_id != FX1_ISP_INGRESS_ID_VALUE || (ing_cap & FX1_ISP_INGRESS_CAPABILITY_BOUND_MASK) == 0u) {
        uart_put_hex("[NEON_RT_NPU_E2E] ISP_INGRESS id=", ing_id, "");
        uart_put_hex(" cap=", ing_cap, " (start fx1_soc with --camera)\r\n");
        fail_isp("ISP_INGRESS not bound to MIPI CSI-2", (int32_t)ing_cap);
    }
    (void)ing_drain_contexts(NULL, NULL, NULL, NULL);
    if (!ing_set_source(false)) {
        fail_isp("ISP_INGRESS switch to memory before setup", (int32_t)ing_rd(FX1_ISP_INGRESS_STATUS_OFFSET));
    }

    /* 2. Configure MIPI CSI-2 RX direct AXI4-Stream path (1920x1080 RAW16 container). */
    csi_configure_direct_stream(ISP_SENSOR_WIDTH, ISP_SENSOR_HEIGHT);

    /* 3. Build baseline 1920x1080 RAW10 RGGB tuning profile from profile.csrw. */
    runtime_isp_build_baseline_profile(&g_profile);

    /* 4. Initialize the selected FX1 ISP backend in CH2-only RGB888 mode. */
    g_isp_io = (fx1_isp_io_t){
        .user = NULL,
        .read = isp_mmio_read,
        .write = isp_mmio_write,
        .barrier = isp_mmio_barrier,
    };
    const fx1_isp_backend_port_t port = {
        .io = g_isp_io,
        .prepare = isp_dma_prepare_cb,
        .complete = isp_dma_complete_cb,
        .attach = isp_irq_attach_cb,
        .detach = isp_irq_detach_cb,
    };
    neon_camera_result_t r = fx1_isp_backend_init(&g_backend, &port);
    if (r != NEON_CAMERA_OK) fail_isp("fx1_isp_backend_init", (int32_t)r);
    g_backend.vp_direct_ingress = true;
    g_backend.ch2_rgb_base = RUNTIME_INPUT_ISP_BASE;

    neon_camera_session_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.device = &g_backend;
    cfg.backend = fx1_isp_backend_ops();
    cfg.stream.width = ISP_SENSOR_WIDTH;
    cfg.stream.height = ISP_SENSOR_HEIGHT;
    cfg.stream.raw_depth = 10u;
    cfg.stream.bayer_pattern = 0u; /* RGGB */
    cfg.stream.source = NEON_ISP_SOURCE_STREAM;
    cfg.stream.input_policy = NEON_ISP_INPUT_PAD;
    cfg.stream.stream_drop = true;
    cfg.stream.output_rgb888_640x640 = true;
    cfg.stream.dma_alignment = 16u;
    cfg.stream.y_stride = 0u;
    cfg.stream.uv_stride = 0u;
    cfg.stream.stats_capture_mask = 0u;
    cfg.baseline.data = &g_profile;
    cfg.baseline.bytes = sizeof(g_profile);
    cfg.baseline.id = 1u;

    r = neon_camera_session_init(&g_session, &cfg);
    if (r != NEON_CAMERA_OK) fail_isp("neon_camera_session_init", (int32_t)r);

    r = neon_camera_session_start(&g_session);
    if (r != NEON_CAMERA_OK && r != NEON_CAMERA_PENDING) {
        fail_isp("neon_camera_session_start", (int32_t)r);
    }
    g_irq_masks = fx1_isp_irq_session_masks(g_backend.capabilities);

    /* 5. Poll setup & baseline profile programming until CH2 ODMA slots are armed. */
    const uint64_t deadline = fx1_mtime() + ticks_from_us(ISP_SETUP_TIMEOUT_US);
    while (!g_session.status.hardware.ingress_ready) {
        if (fx1_mtime() >= deadline) {
            fail_isp("timeout waiting for ISP CH2 ingress_ready", NEON_CAMERA_TIMEOUT);
        }
        neon_camera_result_t pr = neon_camera_session_poll(&g_session);
        if (g_session.status.state == NEON_CAMERA_FAULTED) {
            fail_isp("ISP setup faulted", (int32_t)g_session.status.last_error);
        }
        if (pr == NEON_CAMERA_NO_DATA) {
            vTaskDelay(1);
        } else if (pr != NEON_CAMERA_OK && pr != NEON_CAMERA_PENDING) {
            fail_isp("ISP setup poll error", (int32_t)pr);
        }
    }

    /* Verify CH2 slot layout and the selected target's input/DMA route. */
    uint32_t out_en = isp_mmio_read(NULL, FX1_ISP_OUTPUT_ENABLE_OFFSET);
    uint32_t dma_ctrl = isp_mmio_read(NULL, FX1_ISP_DMA_CTRL_OFFSET);
    uint32_t ch2_stride = isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_Y_STRIDE_OFFSET);
    uint32_t ch2_free = isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_FREE_OFFSET) & 0xFu;
    uint32_t slots[4];
    for (unsigned i = 0; i < 4u; ++i) {
        slots[i] = isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_Y_ADDR_L0_OFFSET + 16u * i);
        uint32_t expected = RUNTIME_INPUT_ISP_BASE + FX1_ISP_CH2_RGB_SLOT_STRIDE * i;
        if (slots[i] != expected) {
            fail_isp("CH2_ODMA_Y_ADDR mismatch", (int32_t)i);
        }
    }
    if (out_en != 4u || ch2_stride != FX1_ISP_CH2_RGB_STRIDE || ch2_free != 0xFu) {
        fail_isp("CH2 ISP hardware configuration check failed", (int32_t)out_en);
    }

    if ((dma_ctrl & FX1_ISP_DMA_CTRL_ODMA_EN_MASK) == 0u ||
        (dma_ctrl & FX1_ISP_DMA_CTRL_IDMA_EN_MASK) != 0u) {
        fail_isp("VP ISP DMA must use ODMA-only direct ingress", (int32_t)dma_ctrl);
    }
    /* Switch VP ingress from memory to direct MIPI CSI-2 AXI4-Stream. */
    if (!ing_set_source(true)) {
        fail_isp("ISP_INGRESS switch to direct failed", (int32_t)ing_rd(FX1_ISP_INGRESS_STATUS_OFFSET));
    }

    uart_put_u32("[NEON_RT_NPU_E2E] ISP_CH2_READY output_en=", out_en, "");
    uart_put_hex(" slot0=", slots[0], "");
    uart_put_hex(" slot1=", slots[1], "");
    uart_put_hex(" slot2=", slots[2], "");
    uart_put_hex(" slot3=", slots[3], "");
    uart_put_hex(" end=", FX1_ISP_CH2_RGB_END_EXCLUSIVE, "");
    uart_put_u32(" ch2_free=", ch2_free, "\r\n");
}

static void handle_acquire_latest(void)
{
    neon_camera_result_t poll_result = poll_session_burst();
    if (poll_result != NEON_CAMERA_OK)
        fail_isp("ISP poll/recycle failed before acquire", (int32_t)poll_result);
    if (g_session.status.ready == 0u) {
        uint32_t isp_frame = 0u;
        stream_one_mipi_frame(&isp_frame);
        uart_put_u32("[NEON_RT_NPU_E2E] MIPI_ISP_FRAME seq=", (uint32_t)g_session.status.retired, "");
        uart_put_u32(" isp_frame=", isp_frame, "");
        uart_put_u32(" ch2_done=", isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_DONE_OFFSET) & 0xFu, "");
        uart_put_u32(" ch2_free=", isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_FREE_OFFSET) & 0xFu, "\r\n");
    }

    neon_camera_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    neon_camera_result_t r = neon_camera_session_acquire_latest_rgb(&g_session, &frame);
    if (r != NEON_CAMERA_OK) {
        runtime_input_owner_complete_acquire(RUNTIME_INPUT_BAD_STATE, NULL);
        fail_isp("neon_camera_session_acquire_latest_rgb", (int32_t)r);
        return;
    }
    if (!frame.rgb.valid || frame.slot >= FX1_ISP_CH2_RGB_SLOT_COUNT) {
        (void)neon_camera_session_return(&g_session, &frame);
        runtime_input_owner_complete_acquire(RUNTIME_INPUT_BAD_STATE, NULL);
        fail_isp("latest session frame has no valid CH2 RGB buffer", (int32_t)frame.slot);
        return;
    }

    const uint32_t required_identity = NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE |
                                       NEON_ISP_ID_OUTPUT_TIME;
    if ((frame.identity.valid & required_identity) != required_identity) {
        (void)neon_camera_session_return(&g_session, &frame);
        runtime_input_owner_complete_acquire(RUNTIME_INPUT_BAD_STATE, NULL);
        fail_isp("selected CH2 frame is missing CSR identity fields",
                 (int32_t)frame.identity.valid);
        return;
    }

    uint32_t expected_addr = RUNTIME_INPUT_ISP_BASE + RUNTIME_INPUT_ISP_SLOT_STRIDE * frame.slot;
    uint32_t ch2_done = isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_DONE_OFFSET) & 0xFu;
    uint32_t ch2_free = isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_FREE_OFFSET) & 0xFu;
    uint32_t slot_bit = 1u << frame.slot;
    const uint32_t csr_frame_id = isp_mmio_read(
        NULL, FX1_ISP_TUNE_CH2_BUF0_FRAME_OFFSET + 4u * frame.slot);
    const uint32_t csr_profile_id = isp_mmio_read(
        NULL, FX1_ISP_TUNE_CH2_BUF0_PROFILE_OFFSET + 4u * frame.slot);
    const uint32_t csr_tag = isp_mmio_read(
        NULL, FX1_ISP_CH2_ODMA_BUF_TAG0_OFFSET + 4u * frame.slot);
    const uint32_t csr_sof = isp_mmio_read(
        NULL, FX1_ISP_CH2_ODMA_BUF_SOF_TS0_OFFSET + 4u * frame.slot);
    const uint32_t csr_eof = isp_mmio_read(
        NULL, FX1_ISP_CH2_ODMA_BUF_EOF_TS0_OFFSET + 4u * frame.slot);
    if (frame.rgb.address != expected_addr ||
        frame.identity.ingress_frame != csr_frame_id ||
        frame.identity.profile_id != csr_profile_id ||
        frame.identity.tag != csr_tag ||
        frame.identity.output_sof != csr_sof ||
        frame.identity.output_eof != csr_eof ||
        (ch2_done & slot_bit) == 0u ||
        (ch2_free & slot_bit) != 0u) {
        (void)neon_camera_session_return(&g_session, &frame);
        runtime_input_owner_complete_acquire(RUNTIME_INPUT_BAD_STATE, NULL);
        fail_isp("CH2 CSR identity or BUF_FREE lock verification failed", (int32_t)ch2_free);
        return;
    }

    g_held_frame = frame;
    g_holding_frame = true;

    uart_put_u32("[NEON_RT_NPU_E2E] CH2_LOCKED slot=", frame.slot, "");
    uart_put_u32(" frame_id=", frame.identity.ingress_frame, "");
    uart_put_u32(" profile_id=", frame.identity.profile_id, "");
    uart_put_u32(" tag=", frame.identity.tag, "");
    uart_put_u32(" sof=", frame.identity.output_sof, "");
    uart_put_u32(" eof=", frame.identity.output_eof, "");
    uart_put_hex(" addr=", frame.rgb.address, "");
    uart_put_u32(" ch2_done=", ch2_done, "");
    uart_put_u32(" ch2_free=", ch2_free, "");
    uart_puts(" selected_by=CSR ingress_frame\r\n");

    /* Prove live CH2_ODMA_BUF_FREE lock protection on the first acquire:
     * while the selected slot is locked (FREE bit = 0), stream one more MIPI
     * frame and verify ISP writes into the next free slot (slot 3 = 0x81384000)
     * without disturbing a single byte of the locked slot. */
    if (!g_lock_proof_done) {
        const uint8_t *locked_ptr = (const uint8_t *)(uintptr_t)frame.rgb.address;
        const uint32_t hash_before = fnv1a_bytes(locked_ptr, ISP_RGB_SLOT_BYTES);
        uint32_t next_frame_id = 0u;
        stream_one_mipi_frame(&next_frame_id);

        const uint32_t ch2_done_after = isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_DONE_OFFSET) & 0xFu;
        const uint32_t ch2_free_after = isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_FREE_OFFSET) & 0xFu;
        const uint32_t next_slot = (frame.slot + 1u) % FX1_ISP_CH2_RGB_SLOT_COUNT;
        const uint32_t next_slot_frame = isp_mmio_read(NULL, FX1_ISP_TUNE_CH2_BUF0_FRAME_OFFSET + 4u * next_slot);
        const uint32_t hash_after = fnv1a_bytes(locked_ptr, ISP_RGB_SLOT_BYTES);

        if ((ch2_free_after & slot_bit) != 0u ||
            (ch2_done_after & slot_bit) == 0u ||
            (ch2_done_after & (1u << next_slot)) == 0u ||
            next_slot_frame != next_frame_id ||
            hash_after != hash_before) {
            runtime_input_owner_complete_acquire(RUNTIME_INPUT_BAD_STATE, NULL);
            fail_isp("locked CH2 slot corrupted or next slot did not advance", (int32_t)ch2_free_after);
        }

        uart_put_u32("[NEON_RT_NPU_E2E] CH2_LOCK_VERIFIED locked_slot=", frame.slot, "");
        uart_put_u32(" next_slot=", next_slot, "");
        uart_put_u32(" next_frame_id=", next_slot_frame, "");
        uart_put_hex(" next_addr=", RUNTIME_INPUT_ISP_BASE + FX1_ISP_CH2_RGB_SLOT_STRIDE * next_slot, "");
        uart_put_u32(" ch2_done=", ch2_done_after, "");
        uart_put_u32(" ch2_free=", ch2_free_after, "");
        uart_put_hex(" checksum=", hash_after, "\r\n");

        ch2_done = ch2_done_after;
        ch2_free = ch2_free_after;
        g_lock_proof_done = true;
    }

    runtime_input_metadata_t meta;
    memset(&meta, 0, sizeof(meta));
    meta.data = (void *)(uintptr_t)frame.rgb.address;
    meta.slot = frame.slot;
    meta.frame_id = frame.identity.ingress_frame;
    meta.profile_id = frame.identity.profile_id;
    meta.frame_tag = frame.identity.tag;
    meta.output_sof = frame.identity.output_sof;
    meta.output_eof = frame.identity.output_eof;
    meta.identity_valid = frame.identity.valid;
    meta.ch2_done_mask = ch2_done;
    meta.ch2_free_mask = ch2_free;
    meta.buffer_bytes = ISP_RGB_SLOT_BYTES;
    meta.data_bytes = frame.rgb.bytes;
    meta.shape[0] = 1u;
    meta.shape[1] = ISP_RGB_HEIGHT;
    meta.shape[2] = ISP_RGB_WIDTH;
    meta.shape[3] = RUNTIME_INPUT_FRAME_CHANNELS;
    meta.row_stride_bytes = frame.rgb.stride;
    meta.dtype = RUNTIME_INPUT_UINT8;
    meta.layout = RUNTIME_INPUT_NHWC;
    meta.channel_order = RUNTIME_INPUT_RGB;
    meta.quant_scale = 1.0f;
    meta.zero_point = 0;

    runtime_input_owner_complete_acquire(RUNTIME_INPUT_OK, &meta);
}

static void handle_release(void)
{
    if (!g_holding_frame) {
        runtime_input_owner_complete_simple(RUNTIME_INPUT_BAD_STATE);
        return;
    }

    const uint32_t slot = g_held_frame.slot;
    const uint32_t frame_id = g_held_frame.identity.ingress_frame;
    const uint32_t slot_bit = 1u << slot;

    neon_camera_result_t r = neon_camera_session_return(&g_session, &g_held_frame);
    if (r != NEON_CAMERA_OK) {
        runtime_input_owner_complete_simple(RUNTIME_INPUT_BAD_STATE);
        fail_isp("neon_camera_session_return", (int32_t)r);
    }
    g_holding_frame = false;

    uint32_t ch2_done = isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_DONE_OFFSET) & 0xFu;
    uint32_t ch2_free = isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_FREE_OFFSET) & 0xFu;
    if ((ch2_done & slot_bit) != 0u || (ch2_free & slot_bit) == 0u) {
        runtime_input_owner_complete_simple(RUNTIME_INPUT_BAD_STATE);
        fail_isp("CH2_ODMA_BUF_FREE unlock verification failed", (int32_t)ch2_free);
    }

    uart_put_u32("[NEON_RT_NPU_E2E] CH2_UNLOCKED slot=", slot, "");
    uart_put_u32(" frame_id=", frame_id, "");
    uart_put_u32(" ch2_done=", ch2_done, "");
    uart_put_u32(" ch2_free=", ch2_free, "\r\n");

    runtime_input_owner_complete_simple(RUNTIME_INPUT_OK);
}

static void handle_stop(void)
{
    if (g_holding_frame) {
        (void)neon_camera_session_return(&g_session, &g_held_frame);
        g_holding_frame = false;
    }

    csi_wr(FX1_CSI2_TPG_CONTROL, 0u);
    (void)ing_drain_contexts(NULL, NULL, NULL, NULL);
    (void)ing_set_source(false);

    neon_camera_result_t r = neon_camera_session_stop(&g_session);
    if (r != NEON_CAMERA_OK && r != NEON_CAMERA_PENDING) {
        runtime_input_owner_complete_simple(RUNTIME_INPUT_BAD_STATE);
        fail_isp("neon_camera_session_stop", (int32_t)r);
    }

    const uint64_t deadline = fx1_mtime() + ticks_from_us(ISP_STOP_TIMEOUT_US);
    while (g_session.status.state != NEON_CAMERA_CONFIGURED) {
        if (fx1_mtime() >= deadline) {
            runtime_input_owner_complete_simple(RUNTIME_INPUT_TIMEOUT);
            fail_isp("timeout waiting for ISP session stop", NEON_CAMERA_TIMEOUT);
        }
        (void)neon_camera_session_poll(&g_session);
        (void)ing_drain_contexts(NULL, NULL, NULL, NULL);

        /* Drain any remaining READY frames while stopping (return clears DONE without FREE). */
        neon_camera_frame_t extra;
        while (neon_camera_session_acquire(&g_session, &extra) == NEON_CAMERA_OK) {
            (void)neon_camera_session_return(&g_session, &extra);
        }
        if (g_session.status.state != NEON_CAMERA_CONFIGURED) {
            vTaskDelay(1);
        }
    }

    (void)ing_drain_contexts(NULL, NULL, NULL, NULL);
    (void)ing_set_source(false);
    csi_disable_stream();

    uint32_t ch2_done = isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_DONE_OFFSET) & 0xFu;
    uint32_t ch2_free = isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_FREE_OFFSET) & 0xFu;
    uart_put_u32("[NEON_RT_NPU_E2E] ISP_STOPPED ch2_done=", ch2_done, "");
    uart_put_u32(" ch2_free=", ch2_free, "\r\n");

    runtime_input_owner_complete_simple(RUNTIME_INPUT_OK);
}

void runtime_isp_producer_task(void *arg)
{
    (void)arg;
    g_producer_task = xTaskGetCurrentTaskHandle();
    runtime_input_owner_register();

    initialize_mipi_isp_pipeline();

    /* Stream 3 initial 1920x1080 RAW10 frames from MIPI CSI-2 -> ISP_INGRESS -> ISP CH2
     * so slots 0, 1, 2 (0x81000000, 0x8112C000, 0x81258000) are READY with frame IDs 1, 2, 3.
     * acquire_latest_rgb will then pick newest frame 3 (slot 2) and immediately free stale slots 0 & 1. */
    for (uint32_t seq = 1u; seq <= ISP_INITIAL_FRAMES; ++seq) {
        uint32_t isp_frame = 0u;
        stream_one_mipi_frame(&isp_frame);
        uart_put_u32("[NEON_RT_NPU_E2E] MIPI_ISP_FRAME seq=", seq, "");
        uart_put_u32(" isp_frame=", isp_frame, "");
        uart_put_u32(" ch2_done=", isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_DONE_OFFSET) & 0xFu, "");
        uart_put_u32(" ch2_free=", isp_mmio_read(NULL, FX1_ISP_CH2_ODMA_BUF_FREE_OFFSET) & 0xFu, "\r\n");
    }

    for (;;) {
        const neon_camera_result_t poll_result = poll_session_burst();
        if (poll_result != NEON_CAMERA_OK)
            fail_isp("ISP poll/recycle failed in producer loop", (int32_t)poll_result);
        (void)ing_drain_contexts(NULL, NULL, NULL, NULL);

        runtime_input_owner_cmd_t cmd = runtime_input_owner_poll_cmd();
        if (cmd == RUNTIME_INPUT_CMD_ACQUIRE_LATEST) {
            handle_acquire_latest();
        } else if (cmd == RUNTIME_INPUT_CMD_RELEASE) {
            handle_release();
        } else if (cmd == RUNTIME_INPUT_CMD_STOP) {
            handle_stop();
            vTaskDelete(NULL);
            return;
        } else {
            wait_isp_or_cmd(pdMS_TO_TICKS(5));
        }
    }
}
