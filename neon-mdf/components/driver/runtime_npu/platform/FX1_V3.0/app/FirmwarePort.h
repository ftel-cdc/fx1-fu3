#pragma once
// FirmwarePort — what FirmwareEval needs from the platform it runs on. Implemented by
// device/VP_FX1_V2.0/main.cpp (FreeRTOS + SDK UART), device/VP_FX1_C910/port/main_rtl.cpp
// (bare metal) and port/main_qemu.cpp (Linux stdout). No other platform call is allowed in FirmwareEval.
#include <cstddef>
#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

void     fw_puts(const char* s);                                   // UART / stdout, no newline added
void     fw_put_u32(const char* pre, uint32_t v, const char* post);
void     fw_put_i32(const char* pre, int32_t v, const char* post);
void     fw_put_u64(const char* pre, uint64_t v, const char* post);
uint64_t fw_cycles();                                              // mcycle (0 if not available)
uint64_t fw_instret();                                             // minstret / instret
uint8_t* fw_tensor_arena();  size_t fw_tensor_arena_bytes();       // NPU-visible
uint8_t* fw_scratch_arena(); size_t fw_scratch_arena_bytes();      // NPU-visible
uintptr_t fw_heap_mark(); void fw_heap_release(uintptr_t mark);
[[noreturn]] void fw_finish(int status);                           // ends the simulation

#ifdef __cplusplus
}
#endif
