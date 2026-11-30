#include "RuntimeInputProvider.h"
#include "fx1_fw.h"
#include "fx1/fx1_memory_map.h"

extern "C" {
#include "task.h"
}

namespace {
enum : uint32_t { kFree, kWriting, kReady, kInUse };
constexpr uint32_t kInputWidth = 640u;
constexpr uint32_t kInputHeight = 640u;
constexpr uint32_t kInputChannels = 3u;
constexpr uint32_t kInputRowBytes = kInputWidth * kInputChannels;
constexpr uint32_t kInputSlotBytes = kInputRowBytes * kInputHeight;
constexpr uint32_t kInputDmaRegionBytes = FX1_CDC_RAW_IN0_SIZE / 2u;
constexpr uintptr_t kPreprocessBase = FX1_CDC_RAW_IN0_BASE + kInputDmaRegionBytes;
constexpr uint32_t kPreprocessCapacityBytes = FX1_CDC_RAW_IN0_SIZE - kInputDmaRegionBytes;
constexpr uint32_t kIspRgbSlotCount = 4u;

static_assert((kInputRowBytes & 15u) == 0u, "RGB DMA stride must be 16-byte aligned");
static_assert(kIspRgbSlotCount * kInputSlotBytes <= kInputDmaRegionBytes,
              "four 640x640 ISP RGB slots must fit below the preprocessing window");
static_assert(kPreprocessCapacityBytes != 0u, "preprocessing window must not be empty");

volatile uint32_t g_state = kFree;
runtime_input_metadata_t g_metadata{};
TaskHandle_t g_producer_task = nullptr;
TaskHandle_t g_consumer_task = nullptr;

void notifyTask(TaskHandle_t task)
{
    if (task) xTaskNotifyGive(task);
}

bool inputRangeValid(const runtime_input_metadata_t *metadata)
{
    if (!metadata || !metadata->data || !metadata->buffer_bytes || !metadata->data_bytes ||
        metadata->data_bytes > metadata->buffer_bytes) return false;
    const uintptr_t base = static_cast<uintptr_t>(FX1_CDC_RAW_IN0_BASE);
    const uintptr_t limit = base + static_cast<uintptr_t>(kInputDmaRegionBytes);
    const uintptr_t address = reinterpret_cast<uintptr_t>(metadata->data);
    if (address < base || address >= limit) return false;
    const uintptr_t available = limit - address;
    return metadata->buffer_bytes <= available && metadata->data_bytes <= available;
}
}

extern "C" runtime_input_status_t runtime_input_begin_write(TickType_t wait_ticks,
                                                              void **buffer,
                                                              uint32_t *capacity_bytes)
{
    if (!buffer || !capacity_bytes) return RUNTIME_INPUT_BAD_ARGUMENT;
    g_producer_task = xTaskGetCurrentTaskHandle();
    taskENTER_CRITICAL();
    const bool available = g_state == kFree;
    if (available) g_state = kWriting;
    taskEXIT_CRITICAL();
    if (!available) {
        if (wait_ticks == 0 || ulTaskNotifyTake(pdTRUE, wait_ticks) == 0)
            return RUNTIME_INPUT_TIMEOUT;
        taskENTER_CRITICAL();
        const bool became_available = g_state == kFree;
        if (became_available) g_state = kWriting;
        taskEXIT_CRITICAL();
        if (!became_available) return RUNTIME_INPUT_BUSY;
    }
    *buffer = reinterpret_cast<void *>(static_cast<uintptr_t>(FX1_CDC_RAW_IN0_BASE));
    *capacity_bytes = kInputDmaRegionBytes;
    return RUNTIME_INPUT_OK;
}

extern "C" runtime_input_status_t runtime_input_get_preprocess_buffer(void **buffer,
                                                                       uint32_t *capacity_bytes)
{
    if (!buffer || !capacity_bytes) return RUNTIME_INPUT_BAD_ARGUMENT;
    *buffer = reinterpret_cast<void *>(kPreprocessBase);
    *capacity_bytes = kPreprocessCapacityBytes;
    return RUNTIME_INPUT_OK;
}

extern "C" runtime_input_status_t runtime_input_cancel_write(void)
{
    TaskHandle_t producer = nullptr;
    taskENTER_CRITICAL();
    if (g_state != kWriting) {
        taskEXIT_CRITICAL();
        return RUNTIME_INPUT_BAD_STATE;
    }
    g_state = kFree;
    producer = g_producer_task;
    taskEXIT_CRITICAL();
    notifyTask(producer);
    return RUNTIME_INPUT_OK;
}

extern "C" runtime_input_status_t runtime_input_publish_ready(
    const runtime_input_metadata_t *metadata)
{
    if (!inputRangeValid(metadata)) return RUNTIME_INPUT_BAD_ARGUMENT;
    /* Make ODMA writes visible to the CPU before preprocessing reads the
     * published RGB frame. Producers may call this after their own completion
     * hook; repeating the platform fence/cache operation is safe. */
    fx1_dma_complete(metadata->data, metadata->data_bytes, FX1_DMA_FROM_DEVICE);
    TaskHandle_t consumer = nullptr;
    taskENTER_CRITICAL();
    if (g_state != kWriting) {
        taskEXIT_CRITICAL();
        return RUNTIME_INPUT_BAD_STATE;
    }
    g_metadata = *metadata;
    fx1_release();
    g_state = kReady;
    consumer = g_consumer_task;
    taskEXIT_CRITICAL();
    notifyTask(consumer);
    return RUNTIME_INPUT_OK;
}

extern "C" runtime_input_status_t runtime_input_publish_preloaded_rgb888_frame(void)
{
    taskENTER_CRITICAL();
    if (g_state != kFree) {
        taskEXIT_CRITICAL();
        return RUNTIME_INPUT_BAD_STATE;
    }
    g_state = kWriting;
    taskEXIT_CRITICAL();

    runtime_input_metadata_t metadata{};
    metadata.data = reinterpret_cast<void *>(static_cast<uintptr_t>(FX1_CDC_RAW_IN0_BASE));
    metadata.buffer_bytes = kInputSlotBytes;
    metadata.data_bytes = kInputSlotBytes;
    metadata.shape[0] = 1;
    metadata.shape[1] = kInputHeight;
    metadata.shape[2] = kInputWidth;
    metadata.shape[3] = kInputChannels;
    metadata.row_stride_bytes = kInputRowBytes;
    metadata.dtype = RUNTIME_INPUT_UINT8;
    metadata.layout = RUNTIME_INPUT_NHWC;
    metadata.channel_order = RUNTIME_INPUT_RGB;
    metadata.quant_scale = 1.0f;
    metadata.zero_point = 0;
    return runtime_input_publish_ready(&metadata);
}

extern "C" runtime_input_status_t runtime_input_wait_ready(TickType_t wait_ticks,
                                                            runtime_input_metadata_t *metadata)
{
    if (!metadata) return RUNTIME_INPUT_BAD_ARGUMENT;
    g_consumer_task = xTaskGetCurrentTaskHandle();
    taskENTER_CRITICAL();
    bool ready = g_state == kReady;
    if (ready) {
        *metadata = g_metadata;
        g_state = kInUse;
    }
    taskEXIT_CRITICAL();
    if (ready) {
        fx1_acquire();
        return RUNTIME_INPUT_OK;
    }

    if (ulTaskNotifyTake(pdTRUE, wait_ticks) == 0) return RUNTIME_INPUT_TIMEOUT;
    taskENTER_CRITICAL();
    ready = g_state == kReady;
    if (ready) {
        *metadata = g_metadata;
        g_state = kInUse;
    }
    taskEXIT_CRITICAL();
    if (ready) fx1_acquire();
    return ready ? RUNTIME_INPUT_OK : RUNTIME_INPUT_BUSY;
}

extern "C" runtime_input_status_t runtime_input_release(void)
{
    TaskHandle_t producer = nullptr;
    taskENTER_CRITICAL();
    if (g_state != kInUse) {
        taskEXIT_CRITICAL();
        return RUNTIME_INPUT_BAD_STATE;
    }
    g_state = kFree;
    producer = g_producer_task;
    taskEXIT_CRITICAL();
    notifyTask(producer);
    return RUNTIME_INPUT_OK;
}
