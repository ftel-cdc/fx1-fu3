/*===- neon/c_runtime_api.h - Neon runtime Open ABI ----------------------===*
 * Stable C ABI over GraphLoader/ArenaPlanner/GraphRunner. Depends only on
 * <stdint.h>, <stddef.h> and <dlpack/dlpack.h>. No C++, no exceptions, no TLS:
 * the last error is a static buffer (single-threaded use on FreeRTOS).
 * int-returning functions: 0 = success, -1 = error (NeonRuntimeGetLastError).
 *===----------------------------------------------------------------------===*/
#ifndef NEON_C_RUNTIME_API_H_
#define NEON_C_RUNTIME_API_H_

#include <stddef.h>
#include <stdint.h>
#include <dlpack/dlpack.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NEON_RUNTIME_ABI_VERSION 2   /* 2: + NeonGraphSetPayloadRelease, NeonGraphGetPayloadInfo */

typedef struct NeonPlatform NeonPlatform;  /* opaque; built by device glue */
typedef struct NeonGraph *NeonGraphHandle;

typedef struct {
  uint32_t struct_size;
  void *arena;   size_t arena_bytes;    /* >= NeonGraphInfo.arena_bytes   */
  void *scratch; size_t scratch_bytes;  /* >= NeonGraphInfo.scratch_bytes */
  uintptr_t (*heap_mark)(void);         /* optional (bump allocators)     */
  void (*heap_release)(uintptr_t);      /* optional                       */
} NeonGraphMemory;

typedef struct {
  uint32_t struct_size;
  int32_t num_inputs, num_outputs, num_fragments, num_tensors;
  int32_t single_program;               /* 1 = wrapped single NEONNSM program */
  size_t arena_bytes, scratch_bytes;
} NeonGraphInfo;

#define NEON_GRAPH_OUTPUT_MAX_DIMS 8u

typedef enum {
  NEON_GRAPH_OUTPUT_LAYOUT_UNKNOWN = 0,
  NEON_GRAPH_OUTPUT_LAYOUT_NHWC = 1,
  NEON_GRAPH_OUTPUT_LAYOUT_NCHW = 2,
  NEON_GRAPH_OUTPUT_LAYOUT_FLAT = 3
} NeonGraphOutputLayout;

typedef enum {
  NEON_GRAPH_OUTPUT_META_BUFFER = 1u << 0,
  NEON_GRAPH_OUTPUT_META_TENSOR = 1u << 1,
  NEON_GRAPH_OUTPUT_META_QUANTIZATION = 1u << 2
} NeonGraphOutputMetadataFlags;

typedef struct {
  uint32_t struct_size;
  uint32_t output_index;
  void *data;                           /* output buffer pointer */
  uintptr_t address;                    /* target-visible address of data */
  size_t capacity_bytes;
  size_t data_bytes;
  uint32_t valid_fields;                /* NeonGraphOutputMetadataFlags bitmask */
  int32_t ndim;
  int64_t shape[NEON_GRAPH_OUTPUT_MAX_DIMS]; /* valid when META_TENSOR is set */
  DLDataType dtype;
  NeonGraphOutputLayout layout;
  float quant_scale;                    /* valid when META_QUANTIZATION is set */
  int32_t zero_point;
} NeonGraphOutputMetadata;

/* Payload release (ABI 2). The model buffer is split into blocks; each block is handed back to
 * the platform once, right after the last fragment that reads it. kind: */
#define NEON_PAYLOAD_META    0u           /* header + tables, copied at load: released before fragment 0 */
#define NEON_PAYLOAD_PROGRAM 1u           /* one fragment program: instructions, weights, bias, tables   */
#define NEON_PAYLOAD_CONST   2u           /* constant tensor data                                        */
#define NEON_PAYLOAD_BEFORE_FIRST_FRAGMENT 0xFFFFFFFFu   /* after_frag of blocks released before fragment 0 */
typedef void (*NeonPayloadReleaseCallback)(void *user, uint32_t after_frag, uint32_t kind,
                                           const uint8_t *ptr, size_t bytes);
typedef struct {
  uint32_t struct_size;
  uint32_t num_blocks;
  uint64_t payload_bytes;               /* bytes covered by the blocks (= model file size)   */
  uint64_t resident_bytes;              /* not yet handed back                               */
  uint64_t released_bytes;
} NeonPayloadInfo;

/* phase: 0 = fragment begin, 1 = fragment end (status/out valid on end). */
typedef void (*NeonFragmentCallback)(void *user, uint32_t frag_idx, int32_t phase,
                                     int32_t status, const uint8_t *out, size_t out_bytes);

int32_t NeonRuntimeAbiVersion(void);
int NeonGraphLoad(const uint8_t *buf, size_t size, const NeonPlatform *platform,
                  uint32_t single_program_inputs, NeonGraphHandle *out);
int NeonGraphGetInfo(NeonGraphHandle h, NeonGraphInfo *info);
int NeonGraphGetIOBytes(NeonGraphHandle h, int32_t is_output, int32_t index, size_t *bytes);
int NeonGraphSetFragmentCallback(NeonGraphHandle h, NeonFragmentCallback cb, void *user);
int NeonGraphPrepare(NeonGraphHandle h, const NeonGraphMemory *mem);
/* Opt-in (ABI 2): call before NeonGraphPrepare; cb = NULL disables. The callback must not
 * allocate from the runtime heap. After a run that released payloads NeonGraphRun fails
 * until the graph is freed and loaded again from a restored buffer. */
int NeonGraphSetPayloadRelease(NeonGraphHandle h, NeonPayloadReleaseCallback cb, void *user);
int NeonGraphGetPayloadInfo(NeonGraphHandle h, NeonPayloadInfo *info);
/* DLTensor rules: device kDLCPU, lanes 1, bits % 8 == 0, strides NULL or compact,
 * prod(shape) * bits/8 == the graph I/O size; data + byte_offset is used zero-copy. */
int NeonGraphRun(NeonGraphHandle h, const DLTensor *const *inputs, int32_t num_inputs,
                 DLTensor *const *outputs, int32_t num_outputs);
void NeonGraphFree(NeonGraphHandle h);
const char *NeonRuntimeGetLastError(void);
int32_t NeonRuntimeGetLastDriverStatus(void);  /* last NPUDriverStatus as int */

#ifdef __cplusplus
}
#endif
#endif /* NEON_C_RUNTIME_API_H_ */
