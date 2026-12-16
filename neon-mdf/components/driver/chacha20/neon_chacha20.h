/**
 * @file neon_chacha20.h
 * @brief Public declarations for the ChaCha20 stream cipher accelerator.
 * @details
 * * NEON_CHACHA20 - ChaCha20 (RFC 8439 section 2.4) on the FX1 ChaCha20 block engine.
 *
 * The engine of FX1 FPGA camera Profile 1 (fx1_v2_fpga camera_bringup/rtl/m_fpt_fx1_profile1_chacha20.sv) is a
 * raw ChaCha20 block function: one START turns the loaded 256-bit key, 96-bit nonce and 32-bit block counter
 * into one 64-byte keystream block (RFC 8439 section 2.3). The driver supplies the counter of every block,
 * reads the keystream and XORs it with the message; it computes block n + 1 in hardware while it XORs
 * block n. There is no Poly1305 and no AEAD in this engine: ChaCha20-Poly1305 needs a software Poly1305
 * whose one-time key is neon_chacha20_block() with counter 0 (RFC 8439 section 2.6).
 *
 * Words are little-endian as in RFC 8439: key word i = bytes 4i..4i+3, nonce word i = bytes 4i..4i+3,
 * keystream word i = keystream bytes 4i..4i+3.
 *
 * Key handling: the key registers are write-only and keep the key until neon_chacha20_deinit() or a
 * timeout recovery (both CLEAR the engine, which erases key, nonce, counter and keystream). The last
 * keystream block stays readable in the engine until the next operation or CLEAR.
 * @note Polled: one block takes about a hundred engine cycles, far less than an interrupt round trip, so
 * the engine interrupt is left disabled. Calls are blocking, for task context, not ISR-safe. One handle
 * owns the instance (init refuses a second handle); serialize users of that handle.
 */

#ifndef __NEON_CHACHA20_H__
#define __NEON_CHACHA20_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stdint.h>
#include "neon_types.h"
#include "chacha20/neon_chacha20_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define NEON_CHACHA20_KEY_BYTES 32U
#define NEON_CHACHA20_NONCE_BYTES 12U
#define NEON_CHACHA20_BLOCK_BYTES 64U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef enum {
    NEON_CHACHA20_STATE_RESET = 0, /* Not initialized. */
    NEON_CHACHA20_STATE_READY = 1, /* Initialized; see key_loaded. */
    NEON_CHACHA20_STATE_BUSY = 2,  /* An operation is running. */
} neon_chacha20_state_t;

typedef struct neon_chacha20_handle_s {
    /* Driver-owned runtime fields; use the public APIs to inspect or update. */
    neon_chacha20_t instance;
    volatile neon_chacha20_state_t state;
    uint32_t key_loaded;       /* 1 after neon_chacha20_set_key() until the engine is cleared. */
    uint32_t private_context;  /* Backend use; the application does not change this field. */
} neon_chacha20_handle_t;

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/**
 * @brief Initialize ChaCha20: claim the instance and clear the engine.
 * @param[out] hchacha Handle to initialize (caller-owned storage).
 * @param[in] instance NEON_CHACHA20_0.
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_BUSY when another handle owns the instance, or
 *         NEON_NOT_SUPPORTED when the platform has no ChaCha20 engine.
 */
neon_status_t neon_chacha20_init(neon_chacha20_handle_t *hchacha, neon_chacha20_t instance);

/**
 * @brief Deinitialize ChaCha20: CLEAR the engine (erases key and keystream) and release the instance.
 * @param[in,out] hchacha Initialized handle.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_chacha20_deinit(neon_chacha20_handle_t *hchacha);

/**
 * @brief Load the 256-bit key into the engine; it stays loaded for every later operation.
 * @param[in,out] hchacha Initialized handle.
 * @param[in] key NEON_CHACHA20_KEY_BYTES key bytes (RFC 8439 byte order).
 * @return NEON_OK, NEON_INVALID_PARAM or NEON_BUSY.
 */
neon_status_t neon_chacha20_set_key(neon_chacha20_handle_t *hchacha, const uint8_t key[NEON_CHACHA20_KEY_BYTES]);

/**
 * @brief Encrypt or decrypt: output = input XOR ChaCha20 keystream (key, nonce, counter, counter + 1, ...).
 * @param[in,out] hchacha Handle with a key loaded.
 * @param[in] nonce NEON_CHACHA20_NONCE_BYTES nonce bytes.
 * @param[in] counter Block counter of the first 64 bytes (RFC 8439 encryption starts at 1).
 * @param[in] input Message; may be NULL when size_bytes is 0. Any alignment.
 * @param[out] output Result; may equal input (in place), must not overlap it otherwise. Any alignment.
 * @param[in] size_bytes Message length; the block counter must not wrap past 0xFFFFFFFF.
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_BUSY, NEON_ERROR (no key loaded) or NEON_TIMEOUT (the engine
 *         did not finish a block; it was cleared, so the key must be loaded again).
 */
neon_status_t neon_chacha20_crypt(neon_chacha20_handle_t *hchacha, const uint8_t nonce[NEON_CHACHA20_NONCE_BYTES],
                                  uint32_t counter, const uint8_t *input, uint8_t *output, uint32_t size_bytes);

/**
 * @brief Compute one raw keystream block (RFC 8439 section 2.3), e.g. the Poly1305 key with counter 0.
 * @param[in,out] hchacha Handle with a key loaded.
 * @param[in] nonce NEON_CHACHA20_NONCE_BYTES nonce bytes.
 * @param[in] counter Block counter.
 * @param[out] block NEON_CHACHA20_BLOCK_BYTES keystream bytes.
 * @return As neon_chacha20_crypt().
 */
neon_status_t neon_chacha20_block(neon_chacha20_handle_t *hchacha, const uint8_t nonce[NEON_CHACHA20_NONCE_BYTES],
                                  uint32_t counter, uint8_t block[NEON_CHACHA20_BLOCK_BYTES]);

/**
 * @brief Read the handle state.
 * @param[in] hchacha Handle.
 * @return Current state, NEON_CHACHA20_STATE_RESET for NULL.
 */
neon_chacha20_state_t neon_chacha20_get_state(const neon_chacha20_handle_t *hchacha);

#ifdef __cplusplus
}
#endif

#endif /* __NEON_CHACHA20_H__ */
