/**
 * @file    main.c
 * @brief   FX1_CRYPTO_TEST: tests of the crypto accelerators of the FX1 FPGA camera Profile 1.
 * @details One FreeRTOS task runs the test groups in turn, each through its Neon driver:
 *            ChaCha20      chacha20/neon_chacha20.h  (polled block engine)
 *            SHA-256       sha/neon_sha.h            (polled, then interrupt driven: PLIC source 9)
 *            ECDSA P-256   ecdsa/neon_ecdsa.h        (polled, then interrupt driven: PLIC source 8)
 *            AES-128-GCM   aes_gcm/neon_aes_gcm.h    (PIO, AXI window, interrupt driven: PLIC source 3)
 *          Each group checks published known answers (RFC 8439, FIPS 180-4, the GCM specification test cases,
 *          RFC 6979 A.2.5), compares random inputs with mbedTLS 3.6 software, checks the error paths, and
 *          prints SPEED lines (hardware against mbedTLS, CPU cycles at 100 MHz). The verdict goes back to the
 *          resident firmware ("FX1 APP EXIT", 0x5555 = pass): run with `cmake --build build/FX1_FPGA_CAM
 *          --target run-fpga`.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "crypto_test.h"
#include "fx1_fw.h"
#include "neon_freertos_fx1.h"

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define CRYPTO_MAIN_STACK_WORDS 4096U
#define CRYPTO_MAIN_PRIORITY 2U
#define CRYPTO_FAIL_BASE 0x100

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static void crypto_main_task(void *argument);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/**
 * @brief FreeRTOS: start the scheduler with the test task.
 * @return Only when the scheduler could not start (the monitor prints FX1 APP EXIT).
 */
int main(void) {
    NEON_FX1_FreeRTOS_Init();
    if (xTaskCreate(crypto_main_task, "crypto", CRYPTO_MAIN_STACK_WORDS, NULL, CRYPTO_MAIN_PRIORITY, NULL) !=
        pdPASS) {
        return CRYPTO_FAIL_BASE;
    }
    vTaskStartScheduler();
    return CRYPTO_FAIL_BASE;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static void crypto_main_task(void *argument) {
    (void)argument;
    ct_log("FX1_CRYPTO_TEST start, " FX1_PLATFORM_NAME);
    const uint64_t start = fx1_mtime();
    (void)test_chacha20();
    (void)test_sha();
    (void)test_ecdsa();
    (void)test_aes_gcm(); /* last: the only group whose data window can stall the bus if the engine misbehaves */
    ct_log_value("SUMMARY run_ms", (uint32_t)((fx1_mtime() - start) / (FX1_MTIME_HZ / 1000U)));
    ct_log_value("SUMMARY checks", ct_checks());
    ct_log_value("SUMMARY failed", ct_failures());
    ct_log_value("SUMMARY heap_min_free", (uint32_t)xPortGetMinimumEverFreeHeapSize());
    ct_log_value("SUMMARY stack_min_free_words", (uint32_t)uxTaskGetStackHighWaterMark(NULL));
    ct_log(ct_failures() == 0U ? "CRYPTO TEST PASS" : "CRYPTO TEST FAIL");
    fx1_exit(ct_failures() == 0U ? 0 : (int)ct_failures());
}
