#include "neon_npu.h"
#include "core/NPU_ISA.h"
#include "runtime/capi/NeonPlatform.h"
#include "RuntimePreprocess.h"
#ifdef __cplusplus
extern "C" {
#endif
#include "neon_freertos_fx1.h"
#ifdef __cplusplus
}
#endif
#include <neon/c_runtime_api.h>
#include <dlpack/dlpack.h>
#include "fx1_fw.h"
#include "fx1/fx1_memory_map.h"

extern "C" {
#include "FreeRTOS.h"
#include "task.h"
#include "uart.h"
}

#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern "C" {
extern const uint8_t runtime_model_blob_start[];
extern const uint8_t runtime_model_blob_end[];
extern const uint8_t runtime_input_rgb_start[];
extern const uint8_t runtime_input_rgb_end[];
}

namespace {
constexpr uintptr_t kModelBlobBase = FX1_BLOB_BASE;
constexpr size_t kModelBlobBytes = FX1_BLOB_SIZE;
constexpr uintptr_t kOutputBase = FX1_CDC_ISP_OUT0_BASE;
constexpr size_t kOutputRegionBytes = FX1_CDC_ISP_OUT0_SIZE;
constexpr uintptr_t kScratchBase = FX1_CDC_NPU_WORK0_BASE;
constexpr size_t kScratchBytes = FX1_CDC_NPU_WORK0_SIZE - FX1_HAS_WIN_SIZE;
constexpr uintptr_t kArenaBase = FX1_ARENA_BASE;
constexpr size_t kArenaBytes = FX1_ARENA_SIZE;
constexpr size_t kRgbFrameBytes = 640u * 640u * 3u;
constexpr uint32_t kRgbStrideBytes = 640u * 3u;
constexpr uint32_t kMaxGraphIo = NEON_GRAPH_MAX_FRAG_INPUTS;

constexpr uintptr_t kRuntimeHeapBase = 0x9F000000u;
constexpr size_t kRuntimeHeapBytes = 16u * 1024u * 1024u;
static_assert(kRgbFrameBytes <= FX1_CDC_RAW_IN0_SIZE / 2u,
              "embedded RGB frame exceeds the CDC_RAW_IN0 source window");
static_assert(kRuntimeHeapBase + kRuntimeHeapBytes <= FX1_DDR_END,
              "runtime heap exceeds FX1 V3 DDR");
size_t g_runtime_heap_used;

void *runtimeAlloc(size_t bytes)
{
    bytes = (bytes + 15u) & ~size_t(15u);
    if (bytes == 0 || bytes > kRuntimeHeapBytes - g_runtime_heap_used) {
        uart_put_u32("[NEON_RT_NPU_E2E] ERROR heap allocation bytes=", (uint32_t)bytes, "\r\n");
        return nullptr;
    }
    void *p = reinterpret_cast<void *>(kRuntimeHeapBase + g_runtime_heap_used);
    g_runtime_heap_used += bytes;
    return p;
}

uintptr_t heapMark() { return g_runtime_heap_used; }
void heapRelease(uintptr_t mark)
{
    if (mark <= g_runtime_heap_used) g_runtime_heap_used = (size_t)mark;
}

void stopFirmware()
{
    uart_puts("[NEON_RT_NPU_E2E] TEST COMPLETE\r\n");
    fx1_pass();
}

[[noreturn]] void fail(const char *where)
{
    uart_puts("[NEON_RT_NPU_E2E] FAIL ");
    uart_puts(where);
    uart_puts("\r\n");
    uart_puts(NeonRuntimeGetLastError());
    uart_puts("\r\n");
    fx1_fail(0x4E50u);
}

uint32_t fnv1a(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

bool rangeOk(uint64_t offset, uint64_t length, size_t total)
{
    return offset <= total && length <= static_cast<uint64_t>(total) - offset;
}

bool readModelInputEncoding(const uint8_t *model, size_t model_bytes,
                            runtime_model_input_encoding_t *encoding)
{
    if (!model || !encoding || model_bytes < sizeof(NeonGraphHeader)) return false;
    NeonGraphHeader graph{};
    memcpy(&graph, model, sizeof(graph));
    if (memcmp(graph.magic, NEON_GRAPH_MAGIC, sizeof(graph.magic)) != 0 ||
        graph.num_inputs != 1 || graph.num_fragments == 0 || graph.file_size > model_bytes ||
        !rangeOk(graph.io_offset, sizeof(uint32_t), model_bytes) ||
        !rangeOk(graph.fragments_offset,
                 static_cast<uint64_t>(graph.num_fragments) * sizeof(NeonGraphFragment),
                 model_bytes))
        return false;

    uint32_t graph_input_tensor = NEON_GRAPH_NO_TENSOR;
    memcpy(&graph_input_tensor, model + graph.io_offset, sizeof(graph_input_tensor));
    for (uint32_t fi = 0; fi < graph.num_fragments; ++fi) {
        NeonGraphFragment fragment{};
        memcpy(&fragment, model + graph.fragments_offset +
               static_cast<uint64_t>(fi) * sizeof(fragment), sizeof(fragment));
        if (fragment.num_inputs > NEON_GRAPH_MAX_FRAG_INPUTS ||
            !rangeOk(fragment.nsm_offset, fragment.nsm_size, model_bytes) ||
            fragment.nsm_size < sizeof(NeonFileHeader))
            return false;

        for (uint32_t operand = 0; operand < fragment.num_inputs; ++operand) {
            if (fragment.input_tensors[operand] != graph_input_tensor) continue;

            NeonFileHeader file{};
            memcpy(&file, model + fragment.nsm_offset, sizeof(file));
            if (memcmp(file.magic, NEON_MAGIC, sizeof(file.magic)) != 0 ||
                file.num_quant_params <= operand || file.quant_offset == 0 ||
                !rangeOk(file.quant_offset,
                         static_cast<uint64_t>(file.num_quant_params) * sizeof(NeonQuantParams),
                         fragment.nsm_size))
                return false;

            NeonQuantParams quant{};
            memcpy(&quant, model + fragment.nsm_offset + file.quant_offset +
                   static_cast<uint64_t>(operand) * sizeof(quant), sizeof(quant));
            if (quant.bits != 8 || quant.scale != 1.0f) return false;
            if (file.default_dtype == NeonDtype::UINT8 && quant.zero_point == 0) {
                *encoding = RUNTIME_MODEL_INPUT_UINT8_RGB;
                return true;
            }
            if (file.default_dtype == NeonDtype::INT8 && quant.zero_point == -128) {
                *encoding = RUNTIME_MODEL_INPUT_INT8_RGB_OFFSET_128;
                return true;
            }
            return false;
        }
    }
    return false;
}

DLTensor makeTensor(void *data, int32_t ndim, int64_t *shape, uint8_t dtype_code)
{
    DLTensor t{};
    t.data = data;
    t.device.device_type = kDLCPU;
    t.device.device_id = 0;
    t.ndim = ndim;
    t.dtype.code = dtype_code;
    t.dtype.bits = 8;
    t.dtype.lanes = 1;
    t.shape = shape;
    t.strides = nullptr;
    t.byte_offset = 0;
    return t;
}

void fragmentProgress(void *, uint32_t frag_idx, int32_t phase, int32_t status,
                      const uint8_t *, size_t out_bytes)
{
    if (phase == 0) {
        uart_put_u32("[NEON_RT_NPU_E2E] FRAGMENT_BEGIN index=", frag_idx, "\r\n");
        return;
    }
    uart_put_u32("[NEON_RT_NPU_E2E] FRAGMENT_END index=", frag_idx, "");
    uart_put_u32(" status=", static_cast<uint32_t>(status), "");
    uart_put_u32(" bytes=", static_cast<uint32_t>(out_bytes), "\r\n");
}

void inferenceTask(void *)
{
    uart_puts("[NEON_RT_NPU_E2E] VP_FX1_V3.0 graph inference start\r\n");
    static const uint8_t kGraphMagic[8] = {'N','E','O','N','G','R','F',0};
    const uintptr_t model_start = reinterpret_cast<uintptr_t>(runtime_model_blob_start);
    const uintptr_t model_end = reinterpret_cast<uintptr_t>(runtime_model_blob_end);
    if (model_start != kModelBlobBase || model_end <= model_start ||
        model_end - model_start > kModelBlobBytes) {
        fail("linked .nsm ELF segment is outside the BLOB memory region");
        return;
    }
    const uint8_t *model = runtime_model_blob_start;
    const size_t model_bytes = static_cast<size_t>(model_end - model_start);
    if (model_bytes < sizeof(NeonGraphHeader) ||
        memcmp(model, kGraphMagic, sizeof(kGraphMagic)) != 0) {
        fail("embedded BLOB model does not have a valid NEONGRF header");
        return;
    }
    uint64_t model_size_u64 = 0;
    memcpy(&model_size_u64,
           model + offsetof(NeonGraphHeader, file_size), sizeof(model_size_u64));
    if (model_size_u64 != model_bytes) {
        fail("embedded .nsm header size does not match its ELF BLOB segment");
        return;
    }
    uart_put_u32("[NEON_RT_NPU_E2E] model source=ELF PT_LOAD at BLOB 0x8C000000 bytes=",
                 static_cast<uint32_t>(model_bytes), "\r\n");

    static neon_npu_t npu;
    if (npu.open() != NPUDriverStatus::OK) {
        fail("NPUV4Runtime::open");
        return;
    }
    static NeonPlatform platform{&npu, &npu, &npu};
    NeonGraphHandle graph = nullptr;
    if (NeonGraphLoad(model, model_bytes, &platform, 1, &graph) != 0) {
        fail("NeonGraphLoad");
        return;
    }

    NeonGraphInfo info{};
    info.struct_size = sizeof(info);
    if (NeonGraphGetInfo(graph, &info) != 0) {
        fail("NeonGraphGetInfo");
        return;
    }
    uart_put_u32("[NEON_RT_NPU_E2E] GRAPH_INFO fragments=", (uint32_t)info.num_fragments, "");
    uart_put_u32(" inputs=", (uint32_t)info.num_inputs, "");
    uart_put_u32(" outputs=", (uint32_t)info.num_outputs, "");
    uart_put_u32(" tensors=", (uint32_t)info.num_tensors, "\r\n");
    if (info.num_inputs != 1 || info.num_outputs <= 0 ||
        info.num_outputs > (int32_t)kMaxGraphIo || info.num_fragments <= 0 ||
        info.arena_bytes > kArenaBytes || info.scratch_bytes > kScratchBytes) {
        fail("graph I/O/fragment/arena contract mismatch");
        return;
    }

    size_t graph_input_bytes = 0;
    if (NeonGraphGetIOBytes(graph, 0, 0, &graph_input_bytes) != 0 ||
        graph_input_bytes != RUNTIME_MODEL_INPUT_BYTES) {
        fail("compiler model input must be fixed [1,3,640,640] with 1-byte elements");
        return;
    }
    runtime_model_input_encoding_t input_encoding{};
    if (!readModelInputEncoding(model, model_bytes, &input_encoding)) {
        fail("model input dtype/quantization is unsupported; expected uint8 scale=1 zp=0 or int8 scale=1 zp=-128");
        return;
    }

    DLTensor output_tensors[NEON_GRAPH_MAX_FRAG_INPUTS]{};
    DLTensor *outputs[NEON_GRAPH_MAX_FRAG_INPUTS]{};
    int64_t output_shapes[NEON_GRAPH_MAX_FRAG_INPUTS]{};
    uint8_t *output_data[NEON_GRAPH_MAX_FRAG_INPUTS]{};
    size_t output_sizes[NEON_GRAPH_MAX_FRAG_INPUTS]{};
    size_t output_offset = 0;
    for (int32_t i = 0; i < info.num_outputs; ++i) {
        if (NeonGraphGetIOBytes(graph, 1, i, &output_sizes[i]) != 0 ||
            output_sizes[i] == 0 || output_offset > kOutputRegionBytes ||
            output_sizes[i] > kOutputRegionBytes - output_offset) {
            fail("graph output exceeds ISP_OUT0 DDR region");
            return;
        }
        output_data[i] = reinterpret_cast<uint8_t *>(kOutputBase + output_offset);
        output_shapes[i] = static_cast<int64_t>(output_sizes[i]);
        output_tensors[i] = makeTensor(output_data[i], 1, &output_shapes[i], kDLInt);
        outputs[i] = &output_tensors[i];
        const size_t aligned_size = (output_sizes[i] + 63u) & ~size_t(63u);
        if (aligned_size > kOutputRegionBytes - output_offset) {
            fail("aligned graph outputs exceed ISP_OUT0 DDR region");
            return;
        }
        output_offset += aligned_size;
    }

    NeonGraphMemory mem{};
    mem.struct_size = sizeof(mem);
    mem.arena = reinterpret_cast<void *>(kArenaBase);
    mem.arena_bytes = kArenaBytes;
    mem.scratch = reinterpret_cast<void *>(kScratchBase);
    mem.scratch_bytes = kScratchBytes;
    mem.heap_mark = heapMark;
    mem.heap_release = heapRelease;

    if (NeonGraphSetFragmentCallback(graph, fragmentProgress, nullptr) != 0) {
        fail("NeonGraphSetFragmentCallback");
        return;
    }
    if (NeonGraphPrepare(graph, &mem) != 0) {
        fail("NeonGraphPrepare");
        return;
    }
    const uintptr_t rgb_start = reinterpret_cast<uintptr_t>(runtime_input_rgb_start);
    const uintptr_t rgb_end = reinterpret_cast<uintptr_t>(runtime_input_rgb_end);
    if (rgb_start != FX1_CDC_RAW_IN0_BASE || rgb_end <= rgb_start ||
        rgb_end - rgb_start != kRgbFrameBytes) {
        fail("ELF RGB input segment is not 640x640x3 at CDC_RAW_IN0");
        return;
    }
    runtime_input_metadata_t input_metadata{};
    input_metadata.data = const_cast<uint8_t *>(runtime_input_rgb_start);
    input_metadata.buffer_bytes = FX1_CDC_RAW_IN0_SIZE / 2u;
    input_metadata.data_bytes = static_cast<uint32_t>(kRgbFrameBytes);
    input_metadata.shape[0] = 1u;
    input_metadata.shape[1] = 640u;
    input_metadata.shape[2] = 640u;
    input_metadata.shape[3] = 3u;
    input_metadata.row_stride_bytes = kRgbStrideBytes;
    input_metadata.dtype = RUNTIME_INPUT_UINT8;
    input_metadata.layout = RUNTIME_INPUT_NHWC;
    input_metadata.channel_order = RUNTIME_INPUT_RGB;
    input_metadata.quant_scale = 1.0f;
    input_metadata.zero_point = 0;
    void *model_input_data = nullptr;
    size_t model_input_bytes = 0;
    size_t source_span = 0;
    const int preprocess_status = runtime_preprocess_isp_rgb888_to_nchw(
        &input_metadata, input_encoding, &model_input_data, &model_input_bytes, &source_span);
    if (preprocess_status != 0) {
        fail("embedded RGB input does not match the 640x640 contract or preprocessing failed");
        return;
    }
    uart_put_u32("[NEON_RT_NPU_E2E] INPUT_READY source=ELF PT_LOAD RGB addr=",
                 static_cast<uint32_t>(reinterpret_cast<uintptr_t>(input_metadata.data)), "");
    uart_put_u32(" bytes=", static_cast<uint32_t>(source_span), "");
    uart_put_u32(" model_tensor_addr=", static_cast<uint32_t>(reinterpret_cast<uintptr_t>(model_input_data)), "");
    uart_put_u32(" tensor_bytes=", static_cast<uint32_t>(model_input_bytes), "\r\n");

    int64_t input_shape[] = {
        RUNTIME_MODEL_INPUT_BATCH,
        RUNTIME_MODEL_INPUT_CHANNELS,
        RUNTIME_MODEL_INPUT_HEIGHT,
        RUNTIME_MODEL_INPUT_WIDTH,
    };
    const uint8_t input_dtype = input_encoding == RUNTIME_MODEL_INPUT_UINT8_RGB ? kDLUInt : kDLInt;
    DLTensor in = makeTensor(model_input_data, 4, input_shape, input_dtype);
    const DLTensor *inputs[] = {&in};

    uart_puts("[NEON_RT_NPU_E2E] prepared; running graph fragments\r\n");
    if (NeonGraphRun(graph, inputs, info.num_inputs, outputs, info.num_outputs) != 0) {
        fail("NeonGraphRun");
        return;
    }

    size_t result_offset = 0;
    for (int32_t i = 0; i < info.num_outputs; ++i) {
        uart_put_u32("[NEON_RT_NPU_E2E] OUTPUT_OK index=", (uint32_t)i, "");
        uart_put_u32(" addr=", (uint32_t)(kOutputBase + result_offset), "");
        uart_put_u32(" bytes=", (uint32_t)output_sizes[i], "");
        uart_put_u32(" hash=", fnv1a(output_data[i], output_sizes[i]), "\r\n");
        result_offset += (output_sizes[i] + 63u) & ~size_t(63u);
    }

    NeonGraphFree(graph);
    npu.close();
    uart_puts("[NEON_RT_NPU_E2E] PASS (all graph fragments completed with embedded ISP RGB input)\r\n");
    stopFirmware();
}
} // namespace

void *operator new(size_t n) { return runtimeAlloc(n); }
void *operator new[](size_t n) { return runtimeAlloc(n); }
void operator delete(void *) noexcept {}
void operator delete[](void *) noexcept {}
void operator delete(void *, size_t) noexcept {}
void operator delete[](void *, size_t) noexcept {}

extern "C" void *malloc(size_t n) { return runtimeAlloc(n); }
extern "C" void free(void *) {}
extern "C" void *realloc(void *p, size_t n)
{
    if (!p) return runtimeAlloc(n);
    void *next = runtimeAlloc(n);
    if (next) memcpy(next, p, n);
    return next;
}
extern "C" int atexit(void (*)(void)) { return 0; }
extern "C" void *_sbrk(ptrdiff_t) { return reinterpret_cast<void *>(-1); }
extern "C" int _close(int) { return -1; }
extern "C" int _fstat(int, void *) { return 0; }
extern "C" int _isatty(int) { return 1; }
extern "C" int _lseek(int, int, int) { return 0; }
extern "C" int _read(int, char *, int) { return 0; }
extern "C" int _write(int, const char *p, int n)
{
    if (p) for (int i = 0; i < n; ++i) uart_putc(p[i]);
    return n;
}
extern "C" {
void *__dso_handle = nullptr;
void _exit(int status) { fx1_exit(status); }
int _kill(int, int) { return -1; }
int _getpid(void) { return 1; }
}

extern "C" int main(void)
{
    NEON_FX1_FreeRTOS_Init();
    uart_puts("[NEON_RT_NPU_E2E] MDF runtime firmware booted\r\n");
    uart_puts("[NEON_RT_NPU_E2E] input source: embedded ISP RGB frame at CDC_RAW_IN0\r\n");
    if (xTaskCreate(inferenceTask, "neon_graph", 8192, nullptr, 2, nullptr) != pdPASS) {
        fx1_fail(0x4E51u);
    }
    vTaskStartScheduler();
    fx1_fail(0x4E52u);
}

extern "C" __attribute__((weak)) void vApplicationIdleHook(void) { __asm__ volatile("wfi"); }
extern "C" __attribute__((weak)) void vApplicationStackOverflowHook(TaskHandle_t, char *name)
{
    portDISABLE_INTERRUPTS();
    uart_puts2("[NEON_RT_NPU_E2E] FAIL stack overflow: ", name);
    for (;;) {}
}
extern "C" __attribute__((weak)) void vApplicationMallocFailedHook(void)
{
    portDISABLE_INTERRUPTS();
    uart_puts("[NEON_RT_NPU_E2E] FAIL FreeRTOS allocation\r\n");
    for (;;) {}
}
