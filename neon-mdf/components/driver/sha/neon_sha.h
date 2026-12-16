/**
 * @file neon_sha.h
 * @brief Public declarations for the hash accelerator.
 * @details
 * * NEON_SHA - message digests on the VLSIT SHA2/SHA3 hash IP (019_SHA2_SHA3_Hash, m_vlsit_sha_top, CAP0.rev 1)
 *   as built in the FX1 FPGA camera Profile 1 (fx1_v2_fpga camera_bringup/rtl/m_fpt_fx1_profile1_sha256.sv):
 *   SHA-256 only, one context, 32-bit AXI data window written by the CPU (no DMA), hardware padding.
 *
 * The engine pads and counts the length itself, so a message can be streamed: neon_sha_start(), any number
 * of neon_sha_update() calls of any size and alignment, neon_sha_finish(). The bus takes whole 32-bit words:
 * the driver keeps the 0..3 bytes of an unfinished word between updates. neon_sha_compute() does the three
 * steps for one buffer. The engine holds a single context from start to finish and has no state import or
 * export: one message at a time, no clone (an HMAC or a TLS transcript hash that needs a copy of a running
 * state stays in software).
 *
 * Algorithms: the enum lists the IP's fixed-length digests; neon_sha_start() refuses the ones the engine
 * was not built with (Profile 1: SHA-256 only, the only one tested on the board).
 * @note Calls are blocking, for task context, not ISR-safe; one handle owns the instance (init refuses a
 * second handle), serialize users of that handle. Data words are pushed by the CPU; a full engine FIFO stalls
 * the store until a block is absorbed (never longer than a block). Polled by default; with irq_arm/irq_wait
 * the task sleeps in neon_sha_finish() until the digest interrupt (PLIC source FX1_FPGA_IRQ_SHA), whose
 * handler calls neon_sha_irq_handler().
 */

#ifndef __NEON_SHA_H__
#define __NEON_SHA_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stdint.h>
#include "neon_types.h"
#include "sha/neon_sha_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define NEON_SHA256_DIGEST_BYTES 32U
#define NEON_SHA_MAX_DIGEST_BYTES 64U
#define NEON_SHA_DEFAULT_TIMEOUT_MS 100U /* neon_sha_finish() when timeout_ms is 0. */

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/** Algorithm, value = the IP's CTRL.algo code. */
typedef enum {
    NEON_SHA_ALGORITHM_SHA224 = 0x0,
    NEON_SHA_ALGORITHM_SHA256 = 0x1,
    NEON_SHA_ALGORITHM_SHA384 = 0x2,
    NEON_SHA_ALGORITHM_SHA512 = 0x3,
    NEON_SHA_ALGORITHM_SHA512_224 = 0x4,
    NEON_SHA_ALGORITHM_SHA512_256 = 0x5,
    NEON_SHA_ALGORITHM_SHA3_224 = 0x8,
    NEON_SHA_ALGORITHM_SHA3_256 = 0x9,
    NEON_SHA_ALGORITHM_SHA3_384 = 0xA,
    NEON_SHA_ALGORITHM_SHA3_512 = 0xB,
} neon_sha_algorithm_t;

typedef enum {
    NEON_SHA_STATE_RESET = 0,  /* Not initialized. */
    NEON_SHA_STATE_READY = 1,  /* No message open. */
    NEON_SHA_STATE_ACTIVE = 2, /* Message open: between neon_sha_start() and neon_sha_finish(). */
    NEON_SHA_STATE_BUSY = 3,   /* Inside a call. */
} neon_sha_state_t;

/** @brief Poll pacing between status polls when no interrupt is used (delay_us is 0). NULL: busy-wait. */
typedef void (*neon_sha_yield_callback_t)(void *context, uint32_t delay_us);

/**
 * @brief Interrupt arm: prepare the wake-up of the calling task (e.g. drop a stale task notification).
 * @return 0, or a negative value (the wait is then polled).
 */
typedef int (*neon_sha_irq_arm_callback_t)(void *context);

/**
 * @brief Interrupt wait: sleep until the interrupt fired or timeout_us passed.
 * @return 1 when the interrupt fired, 0 on timeout, a negative value on error.
 */
typedef int (*neon_sha_irq_wait_callback_t)(void *context, uint32_t timeout_us);

typedef struct neon_sha_config_s {
    uint32_t timeout_ms;                     /* Digest wait of neon_sha_finish(); 0 = NEON_SHA_DEFAULT_TIMEOUT_MS. */
    neon_sha_yield_callback_t yield_callback; /* Polled mode pacing; NULL: busy-wait. */
    void *yield_context;
    /* Both set: wait for the digest interrupt (PLIC FX1_FPGA_IRQ_SHA, handler calls neon_sha_irq_handler());
     * both NULL: poll. */
    neon_sha_irq_arm_callback_t irq_arm;
    neon_sha_irq_wait_callback_t irq_wait;
    void *irq_context;
} neon_sha_config_t;

typedef struct neon_sha_handle_s {
    /* Driver-owned runtime fields; use the public APIs to inspect or update. */
    neon_sha_t instance;
    volatile neon_sha_state_t state;
    uint32_t last_error;          /* IRQ_RAW error bits [23:16] or ERR register of the last failure, 0 if none. */
    volatile uint32_t interrupts; /* Digest interrupts taken by neon_sha_irq_handler(). */
    uint32_t private_context;     /* Backend use; the application does not change this field. */
} neon_sha_handle_t;

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/**
 * @brief Initialize SHA: claim the instance, check the engine, soft-reset it, polled mode.
 * @param[out] hsha Handle to initialize (caller-owned storage).
 * @param[in] instance NEON_SHA_0.
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_BUSY (another handle owns the instance), NEON_NOT_SUPPORTED (no
 *         engine) or NEON_TIMEOUT (the soft reset did not complete).
 */
neon_status_t neon_sha_init(neon_sha_handle_t *hsha, neon_sha_t instance);

/**
 * @brief Deinitialize SHA: drop an open message, disable the engine, release the instance.
 * @param[in,out] hsha Initialized handle.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_sha_deinit(neon_sha_handle_t *hsha);

/**
 * @brief Set the wait strategy and timeout.
 * @param[in,out] hsha Initialized handle with no message open.
 * @param[in] config Configuration; irq_arm and irq_wait must be both set or both NULL.
 * @return NEON_OK, NEON_INVALID_PARAM or NEON_BUSY.
 */
neon_status_t neon_sha_set_config(neon_sha_handle_t *hsha, const neon_sha_config_t *config);

/**
 * @brief Digest size of an algorithm.
 * @param[in] algorithm Algorithm.
 * @return Bytes, 0 for an unknown value.
 */
uint32_t neon_sha_get_digest_size(neon_sha_algorithm_t algorithm);

/**
 * @brief Open a message.
 * @param[in,out] hsha Initialized handle with no message open.
 * @param[in] algorithm Algorithm built in the engine.
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_NOT_SUPPORTED (algorithm not built), NEON_BUSY (a message is
 *         open) or NEON_ERROR/NEON_TIMEOUT (the engine refused or did not take the command).
 */
neon_status_t neon_sha_start(neon_sha_handle_t *hsha, neon_sha_algorithm_t algorithm);

/**
 * @brief Add message bytes.
 * @param[in,out] hsha Handle with a message open.
 * @param[in] data Bytes, any alignment; may be NULL when size_bytes is 0.
 * @param[in] size_bytes Number of bytes.
 * @return NEON_OK, NEON_INVALID_PARAM or NEON_ERROR (no message open).
 */
neon_status_t neon_sha_update(neon_sha_handle_t *hsha, const uint8_t *data, uint32_t size_bytes);

/**
 * @brief Close the message and read its digest.
 * @param[in,out] hsha Handle with a message open; on return no message is open (also on failure).
 * @param[out] digest Digest bytes (standard byte order).
 * @param[in] digest_size_bytes Size of digest: at least the algorithm's digest size.
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_ERROR (no message open or engine error: last_error) or
 *         NEON_TIMEOUT.
 */
neon_status_t neon_sha_finish(neon_sha_handle_t *hsha, uint8_t *digest, uint32_t digest_size_bytes);

/**
 * @brief Drop the open message (no digest).
 * @param[in,out] hsha Initialized handle.
 * @return NEON_OK, NEON_INVALID_PARAM or NEON_TIMEOUT.
 */
neon_status_t neon_sha_abort(neon_sha_handle_t *hsha);

/**
 * @brief One-shot digest: start, update, finish.
 * @param[in,out] hsha Initialized handle with no message open.
 * @param[in] algorithm Algorithm built in the engine.
 * @param[in] data Message, any alignment; may be NULL when size_bytes is 0.
 * @param[in] size_bytes Message length.
 * @param[out] digest Digest bytes.
 * @param[in] digest_size_bytes Size of digest.
 * @return As neon_sha_start() and neon_sha_finish().
 */
neon_status_t neon_sha_compute(neon_sha_handle_t *hsha, neon_sha_algorithm_t algorithm, const uint8_t *data,
                               uint32_t size_bytes, uint8_t *digest, uint32_t digest_size_bytes);

/**
 * @brief Interrupt service for the PLIC handler of FX1_FPGA_IRQ_SHA: masks the engine interrupt (its level line
 *        falls before the PLIC completion) and counts it; the status stays for the waiting task.
 * @param[in,out] hsha Handle of the engine (may be NULL or not initialized: then nothing is done).
 * @return 1 when the engine requested the interrupt, 0 otherwise. ISR-safe.
 */
uint32_t neon_sha_irq_handler(neon_sha_handle_t *hsha);

/**
 * @brief Read the handle state.
 * @param[in] hsha Handle.
 * @return Current state, NEON_SHA_STATE_RESET for NULL.
 */
neon_sha_state_t neon_sha_get_state(const neon_sha_handle_t *hsha);

#ifdef __cplusplus
}
#endif

#endif /* __NEON_SHA_H__ */
