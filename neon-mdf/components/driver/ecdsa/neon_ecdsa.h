/**
 * @file neon_ecdsa.h
 * @brief Public declarations for the ECDSA accelerator.
 * @details
 * * NEON_ECDSA - ECDSA P-256 sign and verify on the VLSIT digital signature IP (028_Digital_Signature,
 *   m_vlsit_dsig_top, VERSION 0x00010000) as built in the FX1 FPGA camera Profile 1
 *   (fx1_v2_fpga camera_bringup/rtl/m_fpt_fx1_profile1_ecdsa_p256.sv): P-256 sign and verify only, "prehash"
 *   form with SHA-256, deterministic nonce (RFC 6979 section 3.2, HMAC-SHA-256 DRBG inside the engine, no
 *   entropy input), private key in the write-only key registers, operands in the 1 KiB buffer behind the
 *   APB window. Engine clock 50 MHz; board (PDIs profile1_crypto_1712 and profile1_1812, CPU cycles): 16.7 ms per
 *   signature, 31.8 ms per verification.
 *
 * Input block: every operation takes one 32-byte input block. What the engine signs depends on the IP
 * revision and is reported by neon_ecdsa_get_input_kind():
 *   NEON_ECDSA_INPUT_MESSAGE  the engine hashes the block again: e = SHA-256(input). The signature is a
 *                             standard ECDSA P-256/SHA-256 signature of the 32-byte message "input"
 *                             (PDIs profile1_crypto_1512 and _1712: the prehash form is not wired to the EC
 *                             engine, whose ECDSA programs always hash the message area).
 *   NEON_ECDSA_INPUT_DIGEST   the engine uses the block as the digest: e = input = SHA-256(message), the
 *                             usual "sign a hash" interface (TLS, X.509, mbedTLS): digital_signature
 *                             14674c6 "bypass internal hash in ECDSA mode", PDI profile1_1812 on.
 * The kind is detected by neon_ecdsa_init() (CONFIG_NEON_MDF_DRIVER_ECDSA_INPUT_AUTO, default: one
 * known-answer signature) or fixed by CONFIG_NEON_MDF_DRIVER_ECDSA_INPUT_DIGEST / _MESSAGE.
 * Do not pass a SHA-256 digest of a longer message while the kind is NEON_ECDSA_INPUT_MESSAGE: the
 * signature would be over SHA-256(SHA-256(message)) and no standard verifier accepts it.
 *
 * Byte order: private key d, public key X || Y and signature r || s are big-endian byte strings of 32
 * bytes per integer (mbedtls_mpi_write_binary() order). The engine has no key generation in this build:
 * compute the public key in software (d * G).
 *
 * Key handling: the engine wipes its key registers after every operation and the driver loads the key
 * right before each signature; the caller owns and wipes its own copy. The buffer is not cleared by the
 * engine; it holds no secret (input, signature, public key).
 * @note Calls are blocking, for task context, not ISR-safe; one handle owns the instance (init refuses a
 * second handle), serialize users of that handle. Polled by default; with irq_arm/irq_wait in the config
 * the task sleeps until the completion interrupt (PLIC source FX1_FPGA_IRQ_ECDSA), whose handler calls
 * neon_ecdsa_irq_handler().
 */

#ifndef __NEON_ECDSA_H__
#define __NEON_ECDSA_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stdint.h>
#include "neon_types.h"
#include "ecdsa/neon_ecdsa_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define NEON_ECDSA_P256_BYTES 32U                          /* One P-256 integer (d, X, Y, r, s). */
#define NEON_ECDSA_P256_INPUT_BYTES 32U                    /* Input block (SHA-256 size). */
#define NEON_ECDSA_P256_PUBLIC_KEY_BYTES 64U               /* X || Y */
#define NEON_ECDSA_P256_SIGNATURE_BYTES 64U                /* r || s */
#define NEON_ECDSA_DEFAULT_TIMEOUT_MS 200U                 /* Per operation when timeout_ms is 0. */

/* neon_ecdsa_handle_t.last_error: the engine ERR register of the last failed operation. */
#define NEON_ECDSA_ERROR_ALG_DISABLED (1UL << 0)  /* Algorithm not enabled or not built. */
#define NEON_ECDSA_ERROR_OP_UNSUPPORTED (1UL << 1) /* Operation/form/hash not built. */
#define NEON_ECDSA_ERROR_BAD_LENGTH (1UL << 2)     /* Input length is not the digest size. */
#define NEON_ECDSA_ERROR_BAD_KEY (1UL << 3)        /* Private key 0 or >= n. */
#define NEON_ECDSA_ERROR_BAD_POINT (1UL << 4)      /* Signing produced r = 0 or s = 0. */
#define NEON_ECDSA_ERROR_BUFFER_OVERFLOW (1UL << 5)
#define NEON_ECDSA_ERROR_BUSY_COMMAND (1UL << 11)  /* Command or buffer access while busy. */
#define NEON_ECDSA_ERROR_TIMEOUT (1UL << 31)       /* Driver: no completion within timeout_ms (aborted). */

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef enum {
    NEON_ECDSA_CURVE_P256 = 0, /* NIST P-256 (secp256r1) with SHA-256. */
} neon_ecdsa_curve_t;

/** What the engine does with the 32-byte input block (see the file description). */
typedef enum {
    NEON_ECDSA_INPUT_MESSAGE = 0, /* e = SHA-256(input): input is a 32-byte message. */
    NEON_ECDSA_INPUT_DIGEST = 1,  /* e = input: input is the SHA-256 digest of the message. */
} neon_ecdsa_input_t;

typedef enum {
    NEON_ECDSA_STATE_RESET = 0, /* Not initialized. */
    NEON_ECDSA_STATE_READY = 1,
    NEON_ECDSA_STATE_BUSY = 2,  /* An operation is running. */
} neon_ecdsa_state_t;

/**
 * @brief Poll pacing: called between status polls when no interrupt is used.
 * @details delay_us is 0 (yield briefly). NULL: busy-wait.
 */
typedef void (*neon_ecdsa_yield_callback_t)(void *context, uint32_t delay_us);

/**
 * @brief Interrupt arm: prepare the wake-up of the calling task (e.g. drop a stale task notification).
 *        Called before each start.
 * @return 0, or a negative value (the operation then runs polled).
 */
typedef int (*neon_ecdsa_irq_arm_callback_t)(void *context);

/**
 * @brief Interrupt wait: sleep until the interrupt fired or timeout_us passed.
 * @return 1 when the interrupt fired, 0 on timeout, a negative value on error. The driver checks the engine
 *         status after every return.
 */
typedef int (*neon_ecdsa_irq_wait_callback_t)(void *context, uint32_t timeout_us);

typedef struct neon_ecdsa_config_s {
    uint32_t timeout_ms;                      /* Per operation; 0 = NEON_ECDSA_DEFAULT_TIMEOUT_MS. */
    neon_ecdsa_yield_callback_t yield_callback; /* Polled mode pacing; NULL: busy-wait. */
    void *yield_context;
    /* Both set: wait for the completion interrupt (PLIC FX1_FPGA_IRQ_ECDSA, handler calls
     * neon_ecdsa_irq_handler()); both NULL: poll. */
    neon_ecdsa_irq_arm_callback_t irq_arm;
    neon_ecdsa_irq_wait_callback_t irq_wait;
    void *irq_context;
} neon_ecdsa_config_t;

typedef struct neon_ecdsa_handle_s {
    /* Driver-owned runtime fields; use the public APIs to inspect or update. */
    neon_ecdsa_t instance;
    volatile neon_ecdsa_state_t state;
    uint32_t last_error;            /* NEON_ECDSA_ERROR_* of the last failed operation, 0 after a success. */
    volatile uint32_t interrupts;   /* Completion interrupts taken by neon_ecdsa_irq_handler(). */
    uint32_t private_context;       /* Backend use; the application does not change this field. */
} neon_ecdsa_handle_t;

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/**
 * @brief Initialize ECDSA: claim the instance, check the engine capabilities, enable P-256, polled mode. With
 *        CONFIG_NEON_MDF_DRIVER_ECDSA_INPUT_AUTO it also signs a known-answer vector once (one signature time,
 *        polled) to find the input kind.
 * @param[out] hecdsa Handle to initialize (caller-owned storage).
 * @param[in] instance NEON_ECDSA_0.
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_BUSY when another handle owns the instance, NEON_NOT_SUPPORTED
 *         when the platform has no engine or the engine lacks P-256 sign/verify, NEON_TIMEOUT when the engine
 *         stays busy, NEON_ERROR when the known-answer signature matches neither input kind (the instance is
 *         released again).
 */
neon_status_t neon_ecdsa_init(neon_ecdsa_handle_t *hecdsa, neon_ecdsa_t instance);

/**
 * @brief Deinitialize ECDSA: disable the engine and its interrupt, release the instance.
 * @param[in,out] hecdsa Initialized handle.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_ecdsa_deinit(neon_ecdsa_handle_t *hecdsa);

/**
 * @brief Set the wait strategy and timeout.
 * @param[in,out] hecdsa Initialized handle, not busy.
 * @param[in] config Configuration; irq_arm and irq_wait must be both set or both NULL.
 * @return NEON_OK, NEON_INVALID_PARAM or NEON_BUSY.
 */
neon_status_t neon_ecdsa_set_config(neon_ecdsa_handle_t *hecdsa, const neon_ecdsa_config_t *config);

/**
 * @brief Report what the engine signs and verifies for the input block (see the file description).
 * @param[in] hecdsa Initialized handle, or NULL: then the kind the last neon_ecdsa_init() of NEON_ECDSA_0 found
 *            (before any init: the build choice, NEON_ECDSA_INPUT_MESSAGE with auto detection).
 * @return NEON_ECDSA_INPUT_MESSAGE or NEON_ECDSA_INPUT_DIGEST for this IP revision.
 */
neon_ecdsa_input_t neon_ecdsa_get_input_kind(const neon_ecdsa_handle_t *hecdsa);

/**
 * @brief Sign: deterministic ECDSA (RFC 6979) of the input block with the private key.
 * @param[in,out] hecdsa Initialized handle.
 * @param[in] curve NEON_ECDSA_CURVE_P256.
 * @param[in] private_key d, NEON_ECDSA_P256_BYTES big-endian bytes, 1 <= d < n.
 * @param[in] input NEON_ECDSA_P256_INPUT_BYTES input block (meaning: neon_ecdsa_get_input_kind()).
 * @param[out] signature r || s, NEON_ECDSA_P256_SIGNATURE_BYTES big-endian bytes.
 * @return NEON_OK, NEON_INVALID_PARAM (arguments, or BAD_KEY reported by the engine), NEON_BUSY,
 *         NEON_TIMEOUT (operation aborted) or NEON_ERROR (other engine error: last_error).
 */
neon_status_t neon_ecdsa_sign(neon_ecdsa_handle_t *hecdsa, neon_ecdsa_curve_t curve, const uint8_t *private_key,
                              const uint8_t *input, uint8_t *signature);

/**
 * @brief Verify an ECDSA signature of the input block.
 * @param[in,out] hecdsa Initialized handle.
 * @param[in] curve NEON_ECDSA_CURVE_P256.
 * @param[in] public_key X || Y, NEON_ECDSA_P256_PUBLIC_KEY_BYTES big-endian bytes.
 * @param[in] input NEON_ECDSA_P256_INPUT_BYTES input block (meaning: neon_ecdsa_get_input_kind()).
 * @param[in] signature r || s, NEON_ECDSA_P256_SIGNATURE_BYTES big-endian bytes.
 * @param[out] valid 1 when the signature is valid; 0 when it is not, including a public key off the curve
 *             and r or s outside [1, n - 1] (the engine reports these as an invalid signature).
 * @return NEON_OK when *valid holds the verdict, otherwise as neon_ecdsa_sign().
 */
neon_status_t neon_ecdsa_verify(neon_ecdsa_handle_t *hecdsa, neon_ecdsa_curve_t curve, const uint8_t *public_key,
                                const uint8_t *input, const uint8_t *signature, uint32_t *valid);

/**
 * @brief Interrupt service for the PLIC handler of FX1_FPGA_IRQ_ECDSA: masks the engine interrupt (its level
 *        line falls before the PLIC completion) and counts it. The status stays for the waiting task.
 * @param[in,out] hecdsa Handle of the engine (may be NULL or not initialized: then nothing is done).
 * @return 1 when the engine requested the interrupt, 0 otherwise. ISR-safe.
 */
uint32_t neon_ecdsa_irq_handler(neon_ecdsa_handle_t *hecdsa);

/**
 * @brief Read the handle state.
 * @param[in] hecdsa Handle.
 * @return Current state, NEON_ECDSA_STATE_RESET for NULL.
 */
neon_ecdsa_state_t neon_ecdsa_get_state(const neon_ecdsa_handle_t *hecdsa);

#ifdef __cplusplus
}
#endif

#endif /* __NEON_ECDSA_H__ */
