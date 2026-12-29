/**
 * @file    cam_isp.c
 * @brief   NET_CAM_STREAM / NET_CAM_H264: FOX ISP owner with tuning and 3A on FreeRTOS (see cam_isp.h).
 * @details Adapted from examples/FX1_ISP_FPGA_UART/src/main.c (feature/isp_fx1, hieudt101): takeover(),
 *          finish_return()/stop(), pump() and the start-up sequence are that file's, with CH0 instead of
 *          CH1 + CH2 and the frame hand-off of cam_wait_frame()/cam_release() instead of snapshot/dump. The 3A
 *          owner (native_owner.inc), the 3A mapping (native.c), the IMX274 writer (imx274_control.c), the IQ
 *          profile (profile.c + generated iq_tables.h) and the tuning binaries (native_bins.S) are used
 *          unchanged from that example. Their UART helpers (text, dec, hex, log_hex) come from isp_port.c.
 *          FreeRTOS: pump() and native_worker() keep the single serialized owner of that example by running
 *          under cam_lock (recursive: the sensor writer and the console helpers call pump() back), except for the
 *          computation itself (cam_native_process()); the
 *          "cam_isp" task polls, the "cam_3a" task runs the worker. Only the frame hand-off state (ready_slot,
 *          spare) is shared with the consumer, in critical sections.
 */
#include <string.h>
#include "port.h"
#include "isp/platform/fx1/fx1_isp_backend.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
#include "isp/platform/fx1/fx1_isp_irq.h"
#include "isp/neon_isp_stats.h"
#include "fx1_isp/fx1_isp_csr.h"
#include "fx1/fx1_memory_map.h"
#include "fx1_fw.h"
#include "iq_tables.h"
#include "image_layout.h"
#include "cam_isp.h"
#include "cam_mipi.h"
#include "imx274_init.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "neon_freertos_fx1.h"

#define R(n) FX1_ISP_##n##_OFFSET
#define M(n) FX1_ISP_##n##_MASK

/* Chroma placement in a slot: U, then V, right after the Y rows the ISP writes. With
 * CONFIG_CAM_STREAM_ISP_CROP_1072 these are the encoder's planes (1920 x 1072, 960 x 536). */
#define CAM_UV_OFFSET (CAM_WIDTH * CAM_OUT_HEIGHT)
#if defined(CONFIG_CAM_STREAM_ISP_720P)
#define CAM_Y_DMA_BYTES CAM_UV_OFFSET
#else
#define CAM_Y_DMA_BYTES Y_DMA_BYTES
_Static_assert(DMA_STRIDE == CAM_WIDTH && Y_DMA_BYTES == CAM_WIDTH * CAM_HEIGHT && UV_DMA_BYTES == Y_DMA_BYTES / 2U,
               "ISP slot geometry");
#endif
#define CAM_UV_DMA_BYTES (CAM_Y_DMA_BYTES / 2U)
_Static_assert(WIDTH == CAM_SENSOR_WIDTH && HEIGHT == CAM_HEIGHT && CAM_WIDTH % 16U == 0U, "ISP picture");
_Static_assert(CAM_UV_OFFSET % 16U == 0U && CAM_UV_OFFSET + CAM_UV_DMA_BYTES <= CAM_SLOT_BYTES, "ISP UV placement");
_Static_assert(CAM_BUFFERS *CAM_SLOT_BYTES <= FX1_FPGA_FRAME_BUF_SIZE, "frame buffers fit FX1_FPGA_FRAME_BUF");
_Static_assert(CAM_BUFFERS <= 32U, "spare mask");
#if defined(CONFIG_CAM_STREAM_ISP_720P) && FX1_FPGA_SYS_MHZ < 100 && IMX274_TIMING_MODE == 0
/* Measured on PDI profile3_ddr4_2812 (80 MHz): every second frame is lost and the others end after 12 % of the lines. */
#error "clk_sys at 80 MHz: the ISP's CH0 scaler does not keep up with 30 frames/s; build with IMX274_TIMING_MODE=2 (15 frames/s)"
#endif

#define CAM_ISP_STACK_WORDS 2048U
#define CAM_3A_STACK_WORDS 4096U /* libisp_3a/libisp_iq: frames up to 1.6 KiB, several deep */
#define CAM_3A_BACKSTOP_MS 100U
#define CAM_STOP_WAIT_MS 2000U
#define CAM_IRQ_PRIORITY 2U
#define CAM_LINK_TIMEOUT_MS 2000U
/* Link check after start-up: a start-up in which the receiver drops (nearly) every frame happened in one of
 * ten board runs (2026-12-16: EARLY_SOF on every ISP input frame, CSI FRAME_DROP_COUNT +30/s, no AEC); the
 * sensor and the receiver are then started again. */
#define CAM_LINK_CHECK_MS 200U
#define CAM_LINK_CHECK_DROPS 3U
#define CAM_LINK_ATTEMPTS 3U
#define CAM_TASK_ISP 1U
#define CAM_TASK_3A 2U

/* The hot path (poll, hand-off, 3A) shares 48 KiB of ISRAM with other code: where the image has a tier for rarely
 * executed code (DDR4, FX1_FPGA_CAM_DDR), start-up, shut-down and diagnostics go there. */
#if defined(FX1_FPGA_IMAGE_DDR)
#define CAM_COLD __attribute__((cold, noinline))
#else
#define CAM_COLD
#endif

extern void fpga_profile(fx1_isp_profile_t *);

static struct {
    fx1_isp_backend_t backend;
    fx1_isp_profile_t profile;
    neon_isp_session_config_t config;
    neon_isp_stats_sample_t stats;
    neon_isp_session_observation_t observation;
} work __attribute__((section(".workspace")));

static const neon_isp_session_backend_t *ops;
static uint32_t fault, last_errors, last_drops, return_sequence;
static volatile uint32_t ready_slot = CAM_NO_SLOT; /* newest frame not handed out (critical sections) */
static uint32_t frames, taken, dropped, version;
static bool started, returning;
static SemaphoreHandle_t cam_lock;  /* recursive: the owner (pump, worker, stop, dump) */
static SemaphoreHandle_t frame_sem; /* given when a new frame becomes ready */
static TaskHandle_t isp_task, aaa_task;
static volatile bool tasks_run;
static volatile uint32_t tasks_alive; /* CAM_TASK_* bits */
static uint32_t polls, irqs, worker_runs;
static bool sensor_streaming; /* IMX274 stream-on written: stop it before the receiver */
static uint32_t link_restarts;
static uint32_t seen_lsc_sel;            /* LSC_PROFILE_SEL found at takeover (diagnostics) */
static uint32_t index_buffer[CAM_SLOTS]; /* frame buffer behind each CH0 output index */
static volatile uint32_t spare;          /* frame buffers neither behind an index nor with the application (bit mask) */

/* Preserve the first failure, including a poll fault during the start-up wait. */
static void record_fault(uint32_t code) {
    if (!fault) {
        fault = code;
    }
}

static uint32_t rd(void *u, uint32_t o) {
    (void)u;
    return reg_read(o);
}

static void wr(void *u, uint32_t o, uint32_t v) {
    (void)u;
    reg_write(o, v);
}

static void fence(void *u) {
    (void)u;
    barrier();
}

/* The camera image's CVA6 has no cache: ownership hooks are barriers. */
static void prepare(void *u, uint32_t a, uint32_t n, bool out) {
    (void)u;
    (void)a;
    (void)n;
    (void)out;
    barrier();
}

static void complete(void *u, uint32_t a, uint32_t n) {
    (void)u;
    (void)a;
    (void)n;
    barrier();
}

static bool attach(void *u) {
    (void)u;
    return true; /* the "cam_isp" task registers the PLIC handler and rearms after each poll */
}

static void detach(void *u) {
    (void)u;
}

#include "native.h"

static void cam_lock_take(void);
static void cam_lock_give(void);

/* The computation of native_worker(), 20 ms and more: on the worker's own state only (native.processing keeps the poll
 * out of it), so the polls go on meanwhile. */
static bool cam_native_process(native_state_t *state, const neon_isp_aec_snapshot_t *aec, const neon_isp_awb_snapshot_t *awb,
                               fx1_isp_profile_t *profile) {
    cam_lock_give();
    const bool result = native_process(state, aec, awb, profile);
    cam_lock_take();
    return result;
}
#define native_process cam_native_process
#include "native_owner.inc"
#undef native_process

static void pump(void);

#if defined(CONFIG_CAM_STREAM_RGB)
_Static_assert(CAM_RGB_SLOTS == FX1_ISP_CH2_RGB_SLOT_COUNT && CAM_RGB_STRIDE == FX1_ISP_CH2_RGB_STRIDE, "CH2 slots");
/* CH2 slots (critical sections: the poll and the consumer both serve them). A completed slot is with the application
 * (rgb_held), the newest one (rgb_ready), or goes straight back to the ISP. The ISP may fill the slots in any order
 * and skips frames without a free one: slots are ordered by their frame IDs only. */
static cam_rgb_config_t rgb_config;
static bool rgb_enabled;
static uint32_t rgb_ready = CAM_NO_SLOT, rgb_ready_frame, rgb_held;
static uint32_t rgb_frames, rgb_taken;

static void rgb_service(void) {
    uint32_t done = fx1_isp_ch2_done(&work.backend) & ~rgb_held;
    uint32_t back = 0u;
    if (rgb_ready != CAM_NO_SLOT) {
        done &= ~(1u << rgb_ready);
    }
    for (; done != 0u; done &= done - 1u) {
        const uint32_t slot = (uint32_t)__builtin_ctz(done);
        const uint32_t frame = fx1_isp_ch2_frame(&work.backend, slot);
        ++rgb_frames;
        if (rgb_ready == CAM_NO_SLOT || (int32_t)(frame - rgb_ready_frame) > 0) {
            back |= rgb_ready != CAM_NO_SLOT ? 1u << rgb_ready : 0u;
            rgb_ready = slot;
            rgb_ready_frame = frame;
        } else {
            back |= 1u << slot;
        }
    }
    fx1_isp_ch2_free(&work.backend, back);
}

int cam_rgb_take(uint32_t *slot, uint32_t *frame) {
    int taken_one = 0;
    taskENTER_CRITICAL();
    if (rgb_enabled && started && !returning && !fault) {
        rgb_service();
        if (rgb_ready != CAM_NO_SLOT) {
            *slot = rgb_ready;
            *frame = rgb_ready_frame;
            rgb_held |= 1u << rgb_ready;
            rgb_ready = CAM_NO_SLOT;
            ++rgb_taken;
            taken_one = 1;
        }
    }
    taskEXIT_CRITICAL();
    return taken_one;
}

void cam_rgb_give(uint32_t slot) {
    if (slot >= CAM_RGB_SLOTS) {
        return;
    }
    taskENTER_CRITICAL();
    if ((rgb_held & (1u << slot)) != 0u) {
        rgb_held &= ~(1u << slot);
        if (started && !returning) {
            fx1_isp_ch2_free(&work.backend, 1u << slot);
        }
    }
    taskEXIT_CRITICAL();
}
#endif

static uint32_t sensor_mmio_read(void *u, uint32_t o) {
    (void)u;
    return *(volatile uint32_t *)(uintptr_t)(IMX274_IIC_BASE + o);
}

static void sensor_mmio_write(void *u, uint32_t o, uint32_t v) {
    (void)u;
    *(volatile uint32_t *)(uintptr_t)(IMX274_IIC_BASE + o) = v;
    barrier();
}

static uint32_t sensor_cycles(void *u) {
    (void)u;
    return cycles();
}

static uint32_t sensor_frame(void *u) {
    (void)u;
    return reg_read(R(TUNE_NEXT_FRAME));
}

static void sensor_service(void *u) {
    (void)u;
    pump();
}

/* CONFIG_CAM_STREAM_3A_TOLERATE_SHORT_LINES: short input lines (padded by the ISP, NEON_ISP_INPUT_PAD) do not
 * quarantine the AEC/AWB statistics. The live sensor stream cannot wait: when the output DMA finds no free
 * buffer at the head of its rotation (ISP MAS "Output DMA Overflow") the input loses pixels and reports
 * SHORT_LINE, and FX1_ISP_FPGA_UART's guard would hold the 3A loop. The buffer pool below makes this rare.
 * Other framing errors keep their effect. The frames hit are never handed out (cam_damaged()). */
#if defined(CONFIG_CAM_STREAM_3A_TOLERATE_SHORT_LINES)
#define CAM_TOLERATED_FRAMING M(INPUT_STREAM_ERR_SHORT_LINE)
#else
#define CAM_TOLERATED_FRAMING 0u
#endif
static uint32_t short_lines, damaged, pump_gap_max;
static uint64_t pump_last, service_ticks, worker_ticks;
static bool damage_valid;
static uint32_t damage_fence; /* frames admitted before this ISP frame number may carry repaired lines */
static uint32_t ready_frame;  /* ISP frame number of ready_slot */

static void cam_filter_framing(neon_isp_session_observation_t *o) {
    if (((o->hardware.stream_error | reg_read(R(INPUT_STREAM_ERR))) & M(INPUT_STREAM_ERR_SHORT_LINE)) != 0u) {
        ++short_lines;
        damage_fence = reg_read(R(TUNE_NEXT_FRAME));
        damage_valid = true;
    }
    o->hardware.stream_error &= ~CAM_TOLERATED_FRAMING;
    o->hardware.stream_error_seen &= ~CAM_TOLERATED_FRAMING;
    for (unsigned i = 0; i < o->output_count; ++i) {
        o->outputs[i].identity.stream_errors &= ~CAM_TOLERATED_FRAMING;
    }
}

/* An output admitted before the last SHORT_LINE observation (TUNE_NEXT_FRAME numbering, as the 3A guard). */
static bool cam_damaged(uint32_t ingress_frame) {
    return damage_valid && (int32_t)(damage_fence - ingress_frame) > 0;
}

static uint32_t cam_buffer_base(uint32_t buffer) {
    return FX1_FPGA_FRAME_BUF_BASE + buffer * CAM_SLOT_BYTES;
}

/* Point a CH0 output index at a frame buffer: registers and the backend's copy (cache maintenance at
 * release and retirement). Allowed while the index is retired and not free: the output DMA captures the
 * bases when it claims the index, and these registers are not of the IDLE write class. */
static void cam_map(uint32_t index, uint32_t buffer) {
    const uint32_t base = cam_buffer_base(buffer);
    work.backend.config.outputs[index].y.address = base;
    work.backend.config.outputs[index].uv.address = base + CAM_UV_OFFSET;
    work.config.outputs[index] = work.backend.config.outputs[index];
    reg_write(R(ODMA_Y_ADDR_L0) + 16u * index, base);
    reg_write(R(ODMA_UV_ADDR_L0) + 16u * index, base + CAM_UV_OFFSET);
    index_buffer[index] = buffer;
}

/* Backend poll, statistics, 3A worker. Every retired index goes straight back to the ISP. The newest valid
 * output becomes ready_slot (an older one not taken yet returns to the spares): its buffer leaves the index,
 * which gets a spare buffer before it is freed. */
static void pump(void) {
    if (!started || returning) {
        return;
    }
    const uint64_t now = fx1_mtime();
    if (pump_last != 0u) {
        const uint32_t gap_ms = (uint32_t)((now - pump_last) / (FX1_MTIME_HZ / 1000u));
        if (gap_ms > pump_gap_max) {
            pump_gap_max = gap_ms;
        }
    }
    pump_last = now;
    if (work.config.stats_capture_mask & 4u) {
        neon_camera_result_t r =
            fx1_isp_backend_read_stats_selected(&work.backend, 2, &work.stats, native_accept_stats, 0);
        if (r == NEON_CAMERA_CANCELLED) {
            ++native.fast_discard[2];
            r = NEON_CAMERA_NO_DATA;
        }
        if (r != NEON_CAMERA_OK && r != NEON_CAMERA_NO_DATA && r != NEON_CAMERA_BUSY) {
            record_fault(0xF100u + (uint32_t)r);
        }
    }
    neon_camera_result_t r = ops->poll(&work.backend, &work.observation);
    if (r != NEON_CAMERA_OK && r != NEON_CAMERA_NO_DATA && r != NEON_CAMERA_PENDING) {
        record_fault(0xF200u + (uint32_t)r);
    }
    cam_filter_framing(&work.observation);
    const neon_isp_session_observation_t *o = &work.observation;
    uint32_t framing = (o->hardware.stream_error | reg_read(R(INPUT_STREAM_ERR))) & ~CAM_TOLERATED_FRAMING;
    if (framing & 0x1fu) {
        native_framing_event(framing, reg_read(R(TUNE_NEXT_FRAME)));
    }
    native_observe(o);
    last_errors = o->hardware.stream_error_seen;
    last_drops = o->hardware.stream_drops;
    if (o->flags & NEON_ISP_OBS_FAULT) {
        record_fault(0xF300u);
    }
    uint32_t release = 0;
    bool published = false;
    taskENTER_CRITICAL(); /* the hand-off state is shared with cam_wait_frame()/cam_release() */
    if (ready_slot != CAM_NO_SLOT && cam_damaged(ready_frame)) {
        spare |= 1u << ready_slot; /* retired before the SHORT_LINE that hit it was seen */
        ready_slot = CAM_NO_SLOT;
        ++damaged;
    }
    for (unsigned i = 0; i < o->output_count; ++i) {
        const uint32_t index = o->outputs[i].slot;
        const neon_isp_frame_identity_t *id = &o->outputs[i].identity;
        ++frames;
        release |= 1u << index;
        bool valid =
            (id->valid & (NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE)) == (NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE) &&
            !fault;
        if (valid && cam_damaged(id->ingress_frame)) {
            valid = false;
            ++damaged;
        }
        if (!valid) {
            continue;
        }
        if (ready_slot != CAM_NO_SLOT) {
            spare |= 1u << ready_slot;
            ++dropped;
        }
        if (spare == 0u) {
            record_fault(0xF500u); /* more buffers held than CAM_BUFFERS allows */
            ready_slot = CAM_NO_SLOT;
            continue;
        }
        const uint32_t next = (uint32_t)__builtin_ctz(spare);
        spare &= ~(1u << next);
        ready_slot = index_buffer[index];
        ready_frame = id->ingress_frame;
        cam_map(index, next);
        published = true;
    }
#if defined(CONFIG_CAM_STREAM_RGB)
    if (rgb_enabled) {
        rgb_service();
    }
#endif
    taskEXIT_CRITICAL();
    if (published) {
        (void)xSemaphoreGive(frame_sem);
    }
    release |= work.backend.published;
    if (release && !work.backend.stopping) {
        r = ops->release_outputs(&work.backend, release);
        if (r != NEON_CAMERA_OK && r != NEON_CAMERA_BUSY) {
            record_fault(0xF400u + (uint32_t)r);
        }
    }
    native_drain();
    if (native.have_ae && native.have_awb && aaa_task != NULL) {
        xTaskNotifyGive(aaa_task); /* a statistics pair for the 3A worker */
    }
}

static void cam_lock_take(void) {
    (void)xSemaphoreTakeRecursive(cam_lock, portMAX_DELAY);
}

static void cam_lock_give(void) {
    (void)xSemaphoreGiveRecursive(cam_lock);
}

/* ISP wake-up sources: CH0 output done, CH0 output error, common error, AXI error. Fewer than the session
 * masks (fx1_isp_irq_session_masks: also configuration and input done): one poll per frame is enough. */
static fx1_isp_irq_bits_t cam_irq_wanted(void) {
    return (fx1_isp_irq_bits_t){M(COMMON_IRQ_EN_ERROR_EN), FX1_IRQ_AXI,
                                (M(OUTPUT_IRQ_EN_DONE) & 1u) | (M(OUTPUT_IRQ_EN_ERROR) & 16u)};
}

/* PLIC FX1_FPGA_IRQ_ISP: mask the ISP sources (the level line falls before the PLIC completion), wake the task;
 * the poll acknowledges the status and the task rearms. */
static BaseType_t cam_isp_irq(void *user) {
    (void)user;
    BaseType_t woken = pdFALSE;
    fx1_isp_irq_gate(&work.backend.port.io);
    ++irqs;
    vTaskNotifyGiveFromISR(isp_task, &woken);
    return woken;
}

static void cam_task_exit(uint32_t bit) {
    taskENTER_CRITICAL();
    tasks_alive &= ~bit;
    taskEXIT_CRITICAL();
    vTaskDelete(NULL);
}

/* "cam_isp": one poll per wake-up (interrupt, backstop or period), at most every CAM_POLL_MIN_MS. */
static void cam_isp_task(void *argument) {
    (void)argument;
    bool use_irq = false;
#if defined(CONFIG_CAM_STREAM_ISP_IRQ)
    use_irq = NEON_FX1_IRQ_Register(FX1_FPGA_IRQ_ISP, CAM_IRQ_PRIORITY, cam_isp_irq, NULL) == pdPASS;
#endif
    TickType_t last = xTaskGetTickCount();
    bool immediate = true;
    while (tasks_run) {
        if (use_irq) {
            if (!immediate) {
                (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(CAM_POLL_BACKSTOP_MS));
            }
            const TickType_t since = xTaskGetTickCount() - last;
            if (since < pdMS_TO_TICKS(CAM_POLL_MIN_MS)) {
                vTaskDelay(pdMS_TO_TICKS(CAM_POLL_MIN_MS) - since);
            }
            last = xTaskGetTickCount();
        } else {
            vTaskDelayUntil(&last, pdMS_TO_TICKS(CAM_POLL_MS));
        }
        if (!tasks_run) {
            break;
        }
        cam_lock_take();
        const uint64_t start = fx1_mtime();
        pump();
        ++polls;
        service_ticks += fx1_mtime() - start;
        immediate = false;
        if (use_irq && started && !returning) {
            taskENTER_CRITICAL();
            immediate = fx1_isp_irq_rearm(&work.backend.port.io, cam_irq_wanted());
            taskEXIT_CRITICAL();
        }
        cam_lock_give();
    }
    if (use_irq) {
        taskENTER_CRITICAL();
        fx1_isp_irq_gate(&work.backend.port.io);
        taskEXIT_CRITICAL();
        (void)NEON_FX1_IRQ_Unregister(FX1_FPGA_IRQ_ISP, cam_isp_irq, NULL);
    }
    cam_task_exit(CAM_TASK_ISP);
}

/* "cam_3a": the worker after each statistics pair (notification from pump), with a backstop. */
static void cam_3a_task(void *argument) {
    (void)argument;
    while (tasks_run) {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(CAM_3A_BACKSTOP_MS));
        if (!tasks_run) {
            break;
        }
        cam_lock_take();
        if (started && !returning && native.have_ae && native.have_awb) {
            const uint64_t start = fx1_mtime();
            native_worker();
            ++worker_runs;
            worker_ticks += fx1_mtime() - start;
        }
        cam_lock_give();
    }
    cam_task_exit(CAM_TASK_3A);
}

static CAM_COLD void wait_ingress_ready(void) {
    uint32_t t = cycles();
    while (!work.observation.hardware.ingress_ready && !fault && cycles() - t < 2u * FX1_MTIME_HZ) {
        pump();
    }
    if (!work.observation.hardware.ingress_ready && !fault) {
        record_fault(0xF900u);
    }
}

static CAM_COLD bool wait_recovery(uint32_t previous, bool new_request) {
    uint32_t t = cycles();
    do {
        uint32_t s = reg_read(R(COMMON_RECOVERY_STATUS));
        if (!(s & M(COMMON_RECOVERY_STATUS_BUSY)) &&
            (!new_request ||
             ((s & M(COMMON_RECOVERY_STATUS_DONE)) && reg_read(R(COMMON_RECOVERY_SEQUENCE)) == previous + 1u))) {
            return true;
        }
    } while (cycles() - t < 2u * FX1_MTIME_HZ);
    return false;
}

/* Handoff from the resident firmware: common soft reset with recovery (MAS 9.9.8), engines stopped, LSC load
 * aborted, sticky errors cleared and read back. */
static CAM_COLD bool takeover(void) {
    if (!wait_recovery(0, false)) {
        return false;
    }
    uint32_t seq = reg_read(R(COMMON_RECOVERY_SEQUENCE));
    reg_write(R(COMMON_CTRL), M(COMMON_CTRL_SOFT_RST));
    if (!wait_recovery(seq, true)) {
        return false;
    }
    reg_write(R(COMMON_RECOVERY_STATUS), M(COMMON_RECOVERY_STATUS_DONE));
    reg_write(R(DMA_CTRL), 0);
    reg_write(R(COMMON_CTRL), 0);
    reg_write(R(TUNE_MODE), 0);
    reg_write(R(LSC_CTRL), 0);
    barrier();
    if (reg_read(R(LSC_LOAD_STATUS)) & M(LSC_LOAD_STATUS_LOAD_BUSY)) {
        reg_write(R(LSC_LOAD_CTRL), M(LSC_LOAD_CTRL_LOAD_ABORT));
    }
    uint32_t t = cycles();
    while ((reg_read(R(LSC_LOAD_STATUS)) & M(LSC_LOAD_STATUS_LOAD_BUSY)) ||
           (reg_read(R(LSC_PROFILE_STATUS)) & M(LSC_PROFILE_STATUS_PREP_BUSY))) {
        if (cycles() - t >= 2u * FX1_MTIME_HZ) {
            return false;
        }
    }
    if (reg_read(R(TUNE_MODE)) || reg_read(R(DMA_CTRL)) || (reg_read(R(COMMON_CTRL)) & M(COMMON_CTRL_ISP_EN)) ||
        reg_read(R(LSC_CTRL))) {
        return false;
    }
    seen_lsc_sel = reg_read(R(LSC_PROFILE_SEL)); /* diagnostics: see cam_dump() */
    const uint32_t regs[] = {R(TUNE_ERROR), R(DMA_ERR), R(LSC_ERROR), R(EE_STATUS)};
    const uint32_t masks[] = {FX1_ISP_TUNE_ERROR_W1C_MASK, FX1_ISP_DMA_ERR_W1C_MASK, FX1_ISP_LSC_ERROR_W1C_MASK,
                              FX1_ISP_EE_STATUS_W1C_MASK};
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t flags = reg_read(regs[i]) & masks[i];
        if (flags) {
            reg_write(regs[i], flags);
        }
    }
    barrier();
    for (unsigned i = 0; i < 4; ++i) {
        if (reg_read(regs[i]) & masks[i]) {
            return false;
        }
    }
    return true;
}

static CAM_COLD bool finish_return(void) {
    if (!wait_recovery(return_sequence, true)) {
        return false;
    }
    reg_write(R(COMMON_RECOVERY_STATUS), M(COMMON_RECOVERY_STATUS_DONE));
    reg_write(R(TUNE_MODE), 0);
    reg_write(R(DMA_CTRL), 0);
    reg_write(R(COMMON_CTRL), 0);
    if (started) {
        ops->release(&work.backend, &work);
    }
    started = false;
    uart_service = 0;
    taskENTER_CRITICAL();
    ready_slot = CAM_NO_SLOT;
    taskEXIT_CRITICAL();
    returning = false;
#if defined(CONFIG_CAM_STREAM_RGB)
    taskENTER_CRITICAL();
    rgb_ready = CAM_NO_SLOT;
    rgb_held = 0u;
    taskEXIT_CRITICAL();
#endif
    return true;
}

/* Stop the producer before cutting the receiver (FX1_MIPI_ISP_UART stop()), drain every slot, then soft-reset
 * so that the resident firmware reprograms the ISP from scratch. */
static CAM_COLD bool stop(void) {
    if (sensor_streaming) {
        if (!imx274_stream_off()) {
            return false;
        }
        sensor_streaming = false;
    }
    cam_mipi_stop();
    if (returning) {
        return finish_return();
    }
    if (!started) {
        if (!wait_recovery(0, false)) {
            return false;
        }
        return_sequence = reg_read(R(COMMON_RECOVERY_SEQUENCE));
        returning = true;
        reg_write(R(COMMON_CTRL), M(COMMON_CTRL_SOFT_RST));
        return finish_return();
    }
    taskENTER_CRITICAL();
    ready_slot = CAM_NO_SLOT;
    taskEXIT_CRITICAL();
    (void)ops->stop(&work.backend);
    uint32_t t = cycles();
    do {
        (void)ops->poll(&work.backend, &work.observation);
        uint32_t p = work.backend.published;
        if (p) {
            (void)ops->release_outputs(&work.backend, p);
        }
        if ((work.observation.flags & NEON_ISP_OBS_DRAINED) && !work.backend.published) {
            for (uint32_t i = 0; i < CAM_SLOTS; ++i) {
                cam_map(i, i); /* the resident firmware's layout */
            }
            return_sequence = reg_read(R(COMMON_RECOVERY_SEQUENCE));
            returning = true;
            reg_write(R(COMMON_CTRL), M(COMMON_CTRL_SOFT_RST));
            return finish_return();
        }
    } while (cycles() - t < 2u * FX1_MTIME_HZ);
    return false;
}

static cam_status_t cam_start(void);

/* Sensor stream on, then D-PHY initialized, HS clock and four lanes. */
static CAM_COLD cam_status_t cam_stream_on(void) {
    sensor_streaming = true; /* a partial sequence must be stopped too */
    if (!imx274_stream_on()) {
        record_fault(0xFD05u);
        return CAM_E_SENSOR;
    }
    if (!cam_mipi_confirm(CAM_LINK_TIMEOUT_MS, pump)) {
        record_fault(0xFD06u);
        return CAM_E_MIPI;
    }
    return CAM_OK;
}

/* Phase 1 of the link start (FX1_MIPI_ISP_UART start_pipeline, cam_mipi.h): sensor reset and Mode 3 tables, D-PHY
 * reset, receiver on, a short stream with the non-continuous clock that completes the D-PHY initialization; then the
 * sensor waits in standby with the continuous clock selected. Phase 2 is cam_stream_on() once the ISP is ready. */
static CAM_COLD cam_status_t cam_link_prime(const sensor_io_t *io) {
    if (!imx274_prepare(io)) {
        record_fault(0xFD02u);
        return CAM_E_SENSOR;
    }
    if (!cam_mipi_start(pump)) {
        record_fault(0xFD03u);
        return CAM_E_MIPI;
    }
    const cam_status_t primed = cam_stream_on();
    if (primed != CAM_OK) {
        return primed;
    }
    uint8_t clock_mode = 0xFFu;
    if (!imx274_warm_continuous(&clock_mode)) {
        record_fault(0xFD08u);
        return CAM_E_SENSOR;
    }
    sensor_streaming = false;
    cam_mipi_clear();
    return CAM_OK;
}

/* Frames reach the ISP: in CAM_LINK_CHECK_MS the receiver delivered at least one frame (FRAME_COUNT includes the
 * dropped ones) and dropped fewer than CAM_LINK_CHECK_DROPS. A bad link may also count no frame at all, or a few per
 * second and drop each of them (board 2026-12-23). */
static CAM_COLD bool cam_link_healthy(void) {
    cam_mipi_stats_t before;
    cam_mipi_stats_t after;
    cam_mipi_get_stats(&before);
    const uint64_t start = fx1_mtime();
    while (fx1_mtime() - start < (uint64_t)CAM_LINK_CHECK_MS * (FX1_MTIME_HZ / 1000u)) {
        pump();
    }
    cam_mipi_get_stats(&after);
    const uint32_t drops = after.drops - before.drops;
    const uint32_t counted = after.frames - before.frames;
    return counted > drops && drops < CAM_LINK_CHECK_DROPS;
}

CAM_COLD cam_status_t cam_open(const cam_config_t *config) {
    if (config == NULL) {
        return CAM_E_RTOS;
    }
    if (cam_lock == NULL) {
        cam_lock = xSemaphoreCreateRecursiveMutex();
        frame_sem = xSemaphoreCreateBinary();
    }
    if (cam_lock == NULL || frame_sem == NULL) {
        return CAM_E_RTOS;
    }
#if defined(CONFIG_CAM_STREAM_RGB)
    rgb_enabled = config->rgb != NULL;
    if (rgb_enabled) {
        rgb_config = *config->rgb;
    }
#endif
    cam_lock_take();
    const cam_status_t status = cam_start();
    cam_lock_give();
    if (status != CAM_OK) {
        return status;
    }
    tasks_run = true;
    tasks_alive = CAM_TASK_ISP | CAM_TASK_3A;
    if (xTaskCreate(cam_3a_task, "cam_3a", CAM_3A_STACK_WORDS, NULL, config->aaa_priority, &aaa_task) != pdPASS) {
        tasks_alive = 0U;
        tasks_run = false;
        return CAM_E_RTOS;
    }
    if (xTaskCreate(cam_isp_task, "cam_isp", CAM_ISP_STACK_WORDS, NULL, config->isp_priority, &isp_task) != pdPASS) {
        tasks_alive = CAM_TASK_3A;
        tasks_run = false;
        xTaskNotifyGive(aaa_task);
        return CAM_E_RTOS;
    }
    return CAM_OK;
}

/* The live start-up sequence of FX1_MIPI_ISP_UART (start_pipeline, MIPI_KEEP_RESIDENT=0) with the ISP owner of
 * FX1_ISP_FPGA_UART on CH0, under cam_lock: link phase 1 (cam_link_prime), ISP takeover and session, sensor stream on
 * with the continuous clock, link confirmation, first exposure. */
static CAM_COLD cam_status_t cam_start(void) {
    version = reg_read(R(COMMON_VER_ID));
    if (cam_mipi_version() != CAM_MIPI_IP_VERSION) {
        record_fault(0xFD01u);
        return CAM_E_MIPI;
    }
    sensor_io_t io = {.read = sensor_mmio_read,
                      .write = sensor_mmio_write,
                      .cycles = sensor_cycles,
                      .frame = sensor_frame,
                      .cpu_hz = FX1_MTIME_HZ};
    const cam_status_t primed = cam_link_prime(&io);
    if (primed != CAM_OK) {
        return primed;
    }
    fpga_profile(&work.profile);
#if defined(CONFIG_CAM_STREAM_ISP_720P)
    /* Strides in the profile only constrain the session's; 0: none. native.c checks every new profile against its own
     * 1920-byte stride, the loader against this session's (tests/test_720p_profile.c). */
    work.profile.iq.output.y_stride_bytes = 0U;
    work.profile.iq.output.uv_stride_bytes = 0U;
#endif
    if (!native_init(&native.algorithm, &work.profile)) {
        return CAM_E_PROFILE;
    }
    native.next_id = 1;
    logging = false;
    work.config = (neon_isp_session_config_t){.width = WIDTH,
                                              .height = HEIGHT,
                                              .y_stride = CAM_WIDTH,
                                              .uv_stride = CAM_WIDTH,
                                              .dma_alignment = 16,
                                              .raw_depth = 10,
                                              .bayer_pattern = 0,
                                              .source = NEON_ISP_SOURCE_STREAM,
                                              .input_policy = NEON_ISP_INPUT_PAD,
                                              .stream_drop = true,
                                              .stats_capture_mask = work.profile.statistics.engines};
    for (unsigned i = 0; i < CAM_SLOTS; ++i) {
        const uint32_t base = cam_buffer_base(i);
        work.config.outputs[i].y = (neon_isp_session_span_t){base, CAM_Y_DMA_BYTES};
        work.config.outputs[i].uv = (neon_isp_session_span_t){base + CAM_UV_OFFSET, CAM_UV_DMA_BYTES};
        index_buffer[i] = i;
    }
    spare = ((1u << CAM_BUFFERS) - 1u) & ~((1u << CAM_SLOTS) - 1u);
    if (!fx1_isp_iq_valid(&work.profile) || !fx1_isp_iq_geometry(&work.profile, &work.config)) {
        return CAM_E_PROFILE;
    }
    if (version != FX1_ISP_COMMON_VER_ID_RESET || reg_read(R(TUNE_ID)) != FX1_ISP_TUNE_ID_RESET) {
        return CAM_E_REVISION;
    }
    if (!takeover()) {
        return CAM_E_TAKEOVER;
    }
    ops = fx1_isp_backend_ops();
    fx1_isp_backend_port_t port = {
        .io = {0, rd, wr, fence}, .prepare = prepare, .complete = complete, .attach = attach, .detach = detach};
    if (fx1_isp_backend_init(&work.backend, &port) != NEON_CAMERA_OK) {
        return CAM_E_BACKEND;
    }
    work.backend.ch1_only = false; /* CH0: planar I420 on this image */
    work.backend.ch2_rgb = false;
#if defined(CONFIG_CAM_STREAM_ISP_720P)
    work.backend.ch0_scale = CAM_RESIZER_SCALE;
    work.backend.ch0_out_width = CAM_WIDTH;
    work.backend.ch0_out_height = CAM_OUT_HEIGHT;
#else
    work.backend.ch0_crop_top = (uint16_t)(CAM_OUT_HEIGHT != CAM_HEIGHT ? CAM_CROP_TOP : 0U);
    work.backend.ch0_crop_height = (uint16_t)(CAM_OUT_HEIGHT != CAM_HEIGHT ? CAM_OUT_HEIGHT : 0U);
#endif
#if defined(CONFIG_CAM_STREAM_RGB)
    if (rgb_enabled) {
        fx1_isp_ch2_stream_t *const ch2 = &work.backend.ch2_stream;
        ch2->crop_x = rgb_config.crop_x;
        ch2->crop_y = rgb_config.crop_y;
        ch2->crop_width = rgb_config.crop_width;
        ch2->crop_height = rgb_config.crop_height;
        ch2->scale = rgb_config.scale;
        ch2->out_width = rgb_config.out_width;
        ch2->out_height = rgb_config.out_height;
        memcpy(ch2->address, rgb_config.address, sizeof(ch2->address));
        ch2->enabled = true;
    }
#endif
    neon_camera_result_t r = ops->claim(&work.backend, &work);
    if (r != NEON_CAMERA_OK) {
        record_fault(0xF800u + (uint32_t)r);
        return CAM_E_BACKEND;
    }
    neon_isp_session_profile_t profile = {&work.profile, sizeof(work.profile), 1};
    r = ops->begin(&work.backend, &work.config, &profile);
    if (r != NEON_CAMERA_PENDING && r != NEON_CAMERA_OK) {
        record_fault(0xF700u + (uint32_t)r);
        ops->release(&work.backend, &work);
        return CAM_E_BACKEND;
    }
    started = true;
    uart_service = pump; /* long console dumps keep the ISP served (isp_port.c) */
    wait_ingress_ready();
    if (fault) {
        return CAM_E_INGRESS;
    }
    for (uint32_t attempt = 1U;; ++attempt) {
        const cam_status_t link = cam_stream_on();
        if (link != CAM_OK) {
            return link;
        }
        if (cam_link_healthy() || attempt >= CAM_LINK_ATTEMPTS) {
            break;
        }
        ++link_restarts; /* the receiver delivers no frame or drops several: sensor and receiver again */
        if (!imx274_stream_off()) {
            record_fault(0xFD07u);
            return CAM_E_SENSOR;
        }
        sensor_streaming = false;
        cam_mipi_stop();
        const cam_status_t again = cam_link_prime(&io);
        if (again != CAM_OK) {
            return again;
        }
    }
    io.service = sensor_service;
    if (!native_sensor_boot(&io)) {
        record_fault(0xFC10u);
        return CAM_E_SENSOR;
    }
    return CAM_OK;
}

CAM_COLD void cam_dump(void) {
    if (cam_lock != NULL) {
        cam_lock_take();
    }

    static const struct {
        const char *name;
        uint32_t offset;
    } regs[] = {
        {"ISP COMMON_STATUS", R(COMMON_STATUS)},
        {"ISP DMA_STAT", R(DMA_STAT)},
        {"ISP DMA_ERR", R(DMA_ERR)},
        {"ISP TUNE_ERROR", R(TUNE_ERROR)},
        {"ISP LSC_ERROR", R(LSC_ERROR)},
        {"ISP INPUT_STREAM_ERR", R(INPUT_STREAM_ERR)},
        {"ISP OUTPUT_ENABLE", R(OUTPUT_ENABLE)},
        {"ISP DMA_CTRL", R(DMA_CTRL)},
        {"ISP CH0_GEOMETRY", R(CH0_GEOMETRY_STATUS)},
        {"ISP ODMA_BUF_FREE", R(ODMA_BUF_FREE)},
        {"ISP ODMA_BUF_DONE", R(ODMA_BUF_DONE)},
        {"ISP ODMA_FRAME_COUNT", R(ODMA_FRAME_COUNT)},
        {"ISP INPUT_FRAMES", R(INPUT_STREAM_FRAME_COUNT)},
        {"ISP TUNE_STATUS", R(TUNE_STATUS)},
        {"ISP TUNE_NEXT_FRAME", R(TUNE_NEXT_FRAME)},
        {"ISP RECOVERY", R(COMMON_RECOVERY_STATUS)},
        {"ISP LSC_LOAD_STATUS", R(LSC_LOAD_STATUS)},
        {"ISP LSC_PROFILE_SEL", R(LSC_PROFILE_SEL)},
        {"ISP LSC_PROFILE_STATUS", R(LSC_PROFILE_STATUS)},
    };

    for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); ++i) {
        log_hex(regs[i].name, reg_read(regs[i].offset));
    }
    log_hex("ISP LSC_SEL_AT_TAKEOVER", seen_lsc_sel);
    log_hex("ISP READY_FRAME", ready_frame);
    log_hex("ISP DAMAGE_FENCE", damage_fence);
    log_hex("ISP FAULT", fault);
    log_hex("ISP OBS_FLAGS", work.observation.flags);
    log_hex("ISP PROFILE_LOAD_STAGE", work.observation.hardware.profile_load_stage);
    log_hex("ISP STATS_MASK", work.config.stats_capture_mask);
    log_hex("NATIVE HAVE_AE", native.have_ae);
    log_hex("NATIVE HAVE_AWB", native.have_awb);
    log_hex("NATIVE SENSOR_CONFIGURED", native.sensor.configured);
    log_hex("NATIVE FRAMING_GUARD", native.framing_guard_valid);
    log_hex("NATIVE FRAMING_FENCE", native.framing_fence);
    native_status();
    if (cam_lock != NULL) {
        cam_lock_give();
    }
}

CAM_COLD void cam_close(void) {
    if (cam_lock == NULL) {
        return;
    }
    tasks_run = false;
    if (aaa_task != NULL) {
        xTaskNotifyGive(aaa_task);
    }
    if (isp_task != NULL) {
        xTaskNotifyGive(isp_task);
    }
    const TickType_t start = xTaskGetTickCount();
    while (tasks_alive != 0U && xTaskGetTickCount() - start < pdMS_TO_TICKS(CAM_STOP_WAIT_MS)) {
        vTaskDelay(1);
    }
    isp_task = NULL;
    aaa_task = NULL;
    cam_lock_take();
    for (unsigned attempt = 0; attempt < 3U; ++attempt) {
        if (stop()) {
            break;
        }
    }
    cam_lock_give();
}

/* Newest ready frame to the caller, if any. */
static int cam_take(uint32_t *slot, uint32_t *base) {
    taskENTER_CRITICAL();
    const uint32_t ready = ready_slot;
    if (ready != CAM_NO_SLOT) {
        ready_slot = CAM_NO_SLOT; /* with the application until cam_release() */
        if (taken == 0u) {
            pump_gap_max = 0u; /* steady state from the first hand-off */
        }
        ++taken;
    }
    taskEXIT_CRITICAL();
    if (ready == CAM_NO_SLOT) {
        return 0;
    }
    *slot = ready;
    *base = cam_buffer_base(ready);
    return 1;
}

int cam_wait_frame(uint32_t timeout_ms, uint32_t *slot, uint32_t *base) {
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    for (;;) {
        if (cam_take(slot, base)) {
            return 1;
        }
        const TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= limit || frame_sem == NULL) {
            return 0;
        }
        (void)xSemaphoreTake(frame_sem, limit - elapsed);
    }
}

void cam_release(uint32_t slot) {
    if (slot < CAM_BUFFERS) {
        taskENTER_CRITICAL();
        spare |= 1u << slot;
        taskEXIT_CRITICAL();
    }
}

void cam_get_stats(cam_stats_t *stats) {
    memset(stats, 0, sizeof(*stats));
    stats->version = version;
    stats->frames = frames;
    stats->taken = taken;
    stats->dropped = dropped;
    stats->fault = fault;
    stats->stream_errors = last_errors;
    stats->stream_drops = last_drops;
    stats->aec_results = native.algorithm.ae_results;
    stats->awb_results = native.algorithm.awb_results;
    stats->profiles_applied = native.applied;
    stats->luma = native.algorithm.current_luma;
    stats->cct = native.latest.cct;
    stats->lines = native.sensor_request_lines;
    stats->gain_q8 = native.sensor_request_gain;
    stats->framing = native.framing_observations;
    stats->short_lines = short_lines;
    stats->damaged = damaged;
    stats->pump_gap_max_ms = pump_gap_max;
    stats->polls = polls;
    stats->irqs = irqs;
    stats->service_ms = (uint32_t)(service_ticks / (FX1_MTIME_HZ / 1000u));
    stats->worker_ms = (uint32_t)(worker_ticks / (FX1_MTIME_HZ / 1000u));
    stats->worker_runs = worker_runs;
    cam_mipi_stats_t mipi;
    cam_mipi_get_stats(&mipi);
    stats->csi_frames = mipi.frames;
    stats->csi_drops = mipi.drops;
    stats->csi_crc_errors = mipi.crc_errors;
    stats->csi_ecc_errors = mipi.ecc_errors;
    stats->csi_lane_aborts = mipi.lane_aborts;
    stats->link_restarts = link_restarts;
    stats->lsc_sel_at_takeover = seen_lsc_sel;
    stats->selected = native.selected;
#if defined(CONFIG_CAM_STREAM_RGB)
    stats->rgb_frames = rgb_frames;
    stats->rgb_taken = rgb_taken;
    stats->rgb_skips = work.observation.hardware.ch2_drops;
#endif
}

CAM_COLD const char *cam_status_name(cam_status_t status) {
    switch (status) {
        case CAM_OK:
            return "ok";
        case CAM_E_PROFILE:
            return "IQ profile or 3A package rejected";
        case CAM_E_REVISION:
            return "not the FOX ISP / TUNE revision of the register map (v1.08)";
        case CAM_E_TAKEOVER:
            return "ISP takeover (recovery, sticky errors)";
        case CAM_E_BACKEND:
            return "ISP session backend init/claim/begin";
        case CAM_E_INGRESS:
            return "no ISP input frame in 2 s (sensor/CSI not streaming)";
        case CAM_E_SENSOR:
            return "IMX274 reset/tables, stream on, timing contract or first exposure write";
        case CAM_E_MIPI:
            return "FOX CSI-2 receiver: IP version, reset, or no HS clock / 4 lanes in 2 s";
        default:
            return "FreeRTOS mutex/semaphore/task/interrupt";
    }
}
