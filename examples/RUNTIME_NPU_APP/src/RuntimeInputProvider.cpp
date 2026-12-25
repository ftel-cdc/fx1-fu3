#include "RuntimeInputProvider.h"
#include "fx1_fw.h"
#include "fx1/fx1_memory_map.h"

extern "C" {
#include "task.h"
}

namespace {
constexpr uint32_t kFrameBytes = RUNTIME_INPUT_RGB_FRAME_BYTES;
constexpr uintptr_t kInputBase = RUNTIME_INPUT_ISP_BASE;
constexpr uintptr_t kInputPoolEnd = RUNTIME_INPUT_ISP_END_EXCLUSIVE;
constexpr uintptr_t kInputLimit = kInputBase + RUNTIME_INPUT_ISP_BYTES;
constexpr uintptr_t kPreprocessBase = RUNTIME_INPUT_PREPROCESS_BASE;
constexpr uintptr_t kPreprocessLimit = kPreprocessBase + RUNTIME_INPUT_PREPROCESS_BYTES;

static_assert(kFrameBytes == 1228800u, "unexpected RGB frame size");
static_assert((kInputBase & 15u) == 0u, "CH2 RGB pool base must be DMA aligned");
static_assert(RUNTIME_INPUT_ISP_SLOT_COUNT == 4u, "expected 4 CH2 RGB slots");
static_assert(RUNTIME_INPUT_ISP_SLOT_BYTES == 0x0012C000u, "expected 640x640 RGB payload size");
static_assert(RUNTIME_INPUT_ISP_SLOT_STRIDE >= RUNTIME_INPUT_ISP_SLOT_BYTES,
              "slot address stride must contain the RGB payload");
static_assert(kInputPoolEnd == kInputBase +
              RUNTIME_INPUT_ISP_SLOT_COUNT * RUNTIME_INPUT_ISP_SLOT_STRIDE,
              "CH2 RGB pool end disagrees with slot layout");
static_assert(kInputPoolEnd <= kInputLimit, "4 CH2 RGB slots exceed configured ISP input region");
static_assert(kInputLimit == kPreprocessBase,
              "ISP and preprocessing regions must be adjacent");
static_assert(kPreprocessLimit == kInputLimit + RUNTIME_INPUT_PREPROCESS_BYTES,
              "preprocessing region end disagrees with configured input windows");

TaskHandle_t g_owner_task;
TaskHandle_t g_waiter_task;
runtime_input_owner_cmd_t g_pending_cmd = RUNTIME_INPUT_CMD_NONE;
bool g_cmd_done;
runtime_input_status_t g_cmd_status = RUNTIME_INPUT_OK;
runtime_input_metadata_t g_cmd_metadata{};
bool g_slot_locked;
bool g_stopped;

TickType_t remainingTicks(TickType_t wait_ticks, TickType_t start)
{
    if (wait_ticks == portMAX_DELAY) return portMAX_DELAY;
    const TickType_t elapsed = xTaskGetTickCount() - start;
    return elapsed >= wait_ticks ? 0 : wait_ticks - elapsed;
}

bool metadataSlotValid(const runtime_input_metadata_t *m)
{
    if (!m || !m->data || m->slot >= RUNTIME_INPUT_ISP_SLOT_COUNT ||
        m->data_bytes != kFrameBytes || m->buffer_bytes < kFrameBytes ||
        (m->identity_valid & (NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE |
                              NEON_ISP_ID_OUTPUT_TIME)) !=
            (NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE | NEON_ISP_ID_OUTPUT_TIME))
        return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(m->data);
    const uintptr_t expected = kInputBase + static_cast<uintptr_t>(m->slot) * RUNTIME_INPUT_ISP_SLOT_STRIDE;
    return addr == expected && addr + m->data_bytes <= kInputPoolEnd;
}

runtime_input_status_t sendOwnerCommand(runtime_input_owner_cmd_t cmd,
                                        TickType_t wait_ticks,
                                        runtime_input_metadata_t *out_metadata)
{
    const TaskHandle_t current = xTaskGetCurrentTaskHandle();
    const TickType_t start = xTaskGetTickCount();

    /* Wait until the ISP owner task has registered itself. */
    for (;;) {
        taskENTER_CRITICAL();
        const bool ready = g_owner_task != nullptr;
        taskEXIT_CRITICAL();
        if (ready) break;
        if (remainingTicks(wait_ticks, start) == 0) return RUNTIME_INPUT_TIMEOUT;
        vTaskDelay(1);
    }

    TaskHandle_t owner = nullptr;
    taskENTER_CRITICAL();
    if (g_pending_cmd != RUNTIME_INPUT_CMD_NONE || g_waiter_task != nullptr) {
        taskEXIT_CRITICAL();
        return RUNTIME_INPUT_BUSY;
    }
    if (g_stopped && cmd != RUNTIME_INPUT_CMD_STOP) {
        taskEXIT_CRITICAL();
        return RUNTIME_INPUT_STOPPED;
    }
    if (cmd == RUNTIME_INPUT_CMD_ACQUIRE_LATEST && g_slot_locked) {
        taskEXIT_CRITICAL();
        return RUNTIME_INPUT_BAD_STATE;
    }
    if (cmd == RUNTIME_INPUT_CMD_RELEASE && !g_slot_locked) {
        taskEXIT_CRITICAL();
        return RUNTIME_INPUT_BAD_STATE;
    }
    g_pending_cmd = cmd;
    g_cmd_done = false;
    g_cmd_status = RUNTIME_INPUT_TIMEOUT;
    g_cmd_metadata = runtime_input_metadata_t{};
    g_waiter_task = current;
    owner = g_owner_task;
    taskEXIT_CRITICAL();

    if (owner) xTaskNotifyGive(owner);

    for (;;) {
        taskENTER_CRITICAL();
        const bool done = g_cmd_done;
        const runtime_input_status_t status = g_cmd_status;
        const runtime_input_metadata_t meta = g_cmd_metadata;
        if (done) {
            g_pending_cmd = RUNTIME_INPUT_CMD_NONE;
            g_waiter_task = nullptr;
            if (cmd == RUNTIME_INPUT_CMD_ACQUIRE_LATEST && status == RUNTIME_INPUT_OK) {
                g_slot_locked = true;
            } else if (cmd == RUNTIME_INPUT_CMD_RELEASE && status == RUNTIME_INPUT_OK) {
                g_slot_locked = false;
            } else if (cmd == RUNTIME_INPUT_CMD_STOP && status == RUNTIME_INPUT_OK) {
                g_stopped = true;
                g_slot_locked = false;
            }
        }
        taskEXIT_CRITICAL();

        if (done) {
            if (out_metadata && status == RUNTIME_INPUT_OK) {
                fx1_acquire();
                *out_metadata = meta;
            }
            return status;
        }

        const TickType_t remaining = remainingTicks(wait_ticks, start);
        if (remaining == 0 || ulTaskNotifyTake(pdTRUE, remaining) == 0) {
            taskENTER_CRITICAL();
            if (!g_cmd_done) {
                g_pending_cmd = RUNTIME_INPUT_CMD_NONE;
                g_waiter_task = nullptr;
            }
            taskEXIT_CRITICAL();
            return RUNTIME_INPUT_TIMEOUT;
        }
    }
}
} // namespace

extern "C" void runtime_input_owner_register(void)
{
    taskENTER_CRITICAL();
    g_owner_task = xTaskGetCurrentTaskHandle();
    taskEXIT_CRITICAL();
}

extern "C" void runtime_input_service_poll(void)
{
    uint32_t mstatus = 0u;
    __asm__ volatile("csrr %0, mstatus" : "=r"(mstatus));
    if ((mstatus & FX1_MSTATUS_MIE) == 0u) return;

    const TaskHandle_t current = xTaskGetCurrentTaskHandle();
    TaskHandle_t owner = nullptr;
    taskENTER_CRITICAL();
    owner = g_owner_task;
    taskEXIT_CRITICAL();

    if (owner != nullptr && owner != current) xTaskNotifyGive(owner);
}

extern "C" runtime_input_owner_cmd_t runtime_input_owner_poll_cmd(void)
{
    taskENTER_CRITICAL();
    const runtime_input_owner_cmd_t cmd = g_cmd_done ? RUNTIME_INPUT_CMD_NONE : g_pending_cmd;
    taskEXIT_CRITICAL();
    return cmd;
}

extern "C" void runtime_input_owner_complete_acquire(runtime_input_status_t status,
                                                     const runtime_input_metadata_t *metadata)
{
    if (status == RUNTIME_INPUT_OK && !metadataSlotValid(metadata)) {
        status = RUNTIME_INPUT_BAD_ARGUMENT;
    }
    TaskHandle_t waiter = nullptr;
    taskENTER_CRITICAL();
    g_cmd_status = status;
    if (status == RUNTIME_INPUT_OK && metadata) {
        g_cmd_metadata = *metadata;
        fx1_release();
    }
    g_cmd_done = true;
    waiter = g_waiter_task;
    taskEXIT_CRITICAL();
    if (waiter) xTaskNotifyGive(waiter);
}

extern "C" void runtime_input_owner_complete_simple(runtime_input_status_t status)
{
    TaskHandle_t waiter = nullptr;
    taskENTER_CRITICAL();
    g_cmd_status = status;
    g_cmd_done = true;
    waiter = g_waiter_task;
    taskEXIT_CRITICAL();
    if (waiter) xTaskNotifyGive(waiter);
}

extern "C" runtime_input_status_t runtime_input_acquire_latest(TickType_t wait_ticks,
                                                               runtime_input_metadata_t *metadata)
{
    if (!metadata) return RUNTIME_INPUT_BAD_ARGUMENT;
    return sendOwnerCommand(RUNTIME_INPUT_CMD_ACQUIRE_LATEST, wait_ticks, metadata);
}

extern "C" runtime_input_status_t runtime_input_release(void)
{
    return sendOwnerCommand(RUNTIME_INPUT_CMD_RELEASE, portMAX_DELAY, nullptr);
}

extern "C" runtime_input_status_t runtime_input_request_producer_stop(void)
{
    return sendOwnerCommand(RUNTIME_INPUT_CMD_STOP, portMAX_DELAY, nullptr);
}
