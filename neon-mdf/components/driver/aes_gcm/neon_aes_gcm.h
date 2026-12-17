/**
 * @file neon_aes_gcm.h
 * @brief Public declarations for the AES-GCM accelerator.
 * @details
 * * NEON_AES_GCM - AES-GCM authenticated encryption on the VLSIT AES-GCM accelerator (AES-128-256
 *   ht_aes_gcm_acc, VERSION 0x00010000) as built in the FX1 FPGA camera Profile 1 (fx1_v2_fpga
 *   camera_bringup/rtl/m_fpt_fx1_profile1_aes128_gcm.sv): GCM mode with a 128-bit key only (the wrapper
 *   refuses other modes and key sizes), key written by software, decryption policy A, 32-bit data window, and
 *   on PDIs from profile1_crypto_1712 a two-channel DMA controller that moves the payload (fx1_v2_fpga d82c4f7
 *   m_fpt_fx1_profile1_aes_dma.sv, CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA).
 *
 * One-shot operations: the AAD and payload lengths are programmed before the start, so every call handles
 * one whole message (as mbedtls_gcm_crypt_and_tag()/mbedtls_gcm_auth_decrypt() and TLS records use it).
 *   - IV: 96 bits (12 bytes) only.
 *   - Tag: 12..16 bytes (96..128 bits). The engine latches the tag length with the key; the driver re-latches
 *     it when a call uses another length (the key stays loaded).
 *   - Lengths: AAD and payload 0..2^32 - 1 bytes each, any alignment; zero payload = GMAC.
 *   - Decryption (policy A) takes two passes over the ciphertext: pass 1 checks the tag without releasing
 *     data, pass 2 decrypts and checks the tag again. Plaintext is written only after pass 1 succeeded; the
 *     ciphertext must stay unchanged until the call returns. In-place operation (output == input) is allowed.
 *
 * Data path (neon_aes_gcm_config_t.data_path):
 *   NEON_AES_GCM_DATA_AXI  the AXI data window (default, faster). The engine stalls a store while its input
 *                          FIFO is full and a load until output is ready, without timeout: the driver writes at
 *                          most NEON_AES_GCM_AXI_CHUNK_BYTES before reading their output and checks that output
 *                          has started before the first load of a chunk.
 *   NEON_AES_GCM_DATA_PIO  the APB data registers with FIFO status checks: never stalls the bus, slower.
 *   NEON_AES_GCM_DATA_DMA  the DMA controller moves the payload between memory and the engine FIFOs (four-phase
 *                          request/acknowledge, bursts of dma_burst_beats words), the CPU writes only the AAD and
 *                          the registers. The DMA reaches only the staging window FX1_FPGA_AES_DMA_WINDOW_BASE
 *                          (16 MiB DDR4, section ".aes_dma", NEON_AES_GCM_DMA_BUFFER): payload buffers inside it
 *                          are used in place (zero copy, also in place output == input); other buffers are copied
 *                          through dma_buffer (dma_buffer_bytes, in the window) when they fit; messages shorter than
 *                          dma_min_bytes or larger than the staging buffer take the AXI window path. The DMA moves
 *                          whole words: up to 3 bytes after an in-window output whose length is not a multiple of 4
 *                          are saved before and restored after the message (do not use them meanwhile).
 *                          Completion: the engine's DONE (polled or interrupt), then the DMA channel (polled: its
 *                          interrupt line is not connected in this image).
 *
 * Key handling: the key registers are write-only and keep the key until neon_aes_gcm_deinit() or an error
 * recovery (zeroize, which wipes them; neon_aes_gcm_set_key() is then needed again).
 * @note Calls are blocking, for task context, not ISR-safe; one handle owns the instance (init refuses a
 * second handle), serialize users of that handle. Polled by default; with irq_arm/irq_wait the task sleeps
 * until the end-of-message interrupt (PLIC source FX1_FPGA_IRQ_AES), whose handler calls
 * neon_aes_gcm_irq_handler().
 */

#ifndef __NEON_AES_GCM_H__
#define __NEON_AES_GCM_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stdint.h>
#include "neon_types.h"
#include "aes_gcm/neon_aes_gcm_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define NEON_AES_GCM_KEY128_BYTES 16U
#define NEON_AES_GCM_IV_BYTES 12U
#define NEON_AES_GCM_TAG_MAX_BYTES 16U
#define NEON_AES_GCM_TAG_MIN_BYTES 12U
#define NEON_AES_GCM_AXI_CHUNK_BYTES 128U   /* Payload written ahead of its output on the AXI path. */
#define NEON_AES_GCM_DEFAULT_TIMEOUT_MS 100U /* Per message pass when timeout_ms is 0. */
#define NEON_AES_GCM_DMA_DEFAULT_BURST 16U   /* Words per DMA request when dma_burst_beats is 0 (1, 2, 4, 8, 16). */

/* Places a buffer where the AES DMA reaches it (zero-copy payloads, dma_buffer): FX1 camera Profile 1 only. */
#if defined(FX1_FPGA_AES_DMA_WINDOW_BASE)
#define NEON_AES_GCM_DMA_BUFFER __attribute__((section(".aes_dma"), aligned(64)))
#else
#define NEON_AES_GCM_DMA_BUFFER
#endif

/* neon_aes_gcm_handle_t.last_error: engine ERR_CODE[3:0] of the last failure, or a driver code. */
#define NEON_AES_GCM_ERROR_NONE 0x0U
#define NEON_AES_GCM_ERROR_CONFIG 0x1U       /* Configuration refused (mode, tag length, key not latched). */
#define NEON_AES_GCM_ERROR_LENGTH 0x2U
#define NEON_AES_GCM_ERROR_COUNTER 0x3U      /* Counter exhausted. */
#define NEON_AES_GCM_ERROR_KEY 0x4U
#define NEON_AES_GCM_ERROR_PROTOCOL 0x5U     /* Start while busy, data outside a message, pass order. */
#define NEON_AES_GCM_ERROR_AUTH 0x6U         /* Tag mismatch: authentication failed. */
#define NEON_AES_GCM_ERROR_CORE 0x7U
#define NEON_AES_GCM_ERROR_TIMEOUT 0x100U    /* Driver: no progress within timeout_ms (engine zeroized). */
#define NEON_AES_GCM_ERROR_NO_KEY 0x101U     /* Driver: no key loaded. */
#define NEON_AES_GCM_ERROR_DMA 0x102U        /* Driver: DMA channel fault (AXI error or configuration), engine reset. */

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef enum {
    NEON_AES_GCM_DATA_AXI = 0, /* AXI data window (default). */
    NEON_AES_GCM_DATA_PIO = 1, /* APB data registers with FIFO status checks. */
    NEON_AES_GCM_DATA_DMA = 2, /* DMA controller for the payload (see the file description). */
} neon_aes_gcm_data_path_t;

typedef enum {
    NEON_AES_GCM_STATE_RESET = 0, /* Not initialized. */
    NEON_AES_GCM_STATE_READY = 1,
    NEON_AES_GCM_STATE_BUSY = 2,  /* A message is running. */
} neon_aes_gcm_state_t;

/** @brief Poll pacing between status polls when no interrupt is used (delay_us is 0). NULL: busy-wait. */
typedef void (*neon_aes_gcm_yield_callback_t)(void *context, uint32_t delay_us);

/**
 * @brief Interrupt arm: prepare the wake-up of the calling task (e.g. drop a stale task notification).
 * @return 0, or a negative value (the wait is then polled).
 */
typedef int (*neon_aes_gcm_irq_arm_callback_t)(void *context);

/**
 * @brief Interrupt wait: sleep until the interrupt fired or timeout_us passed.
 * @return 1 when the interrupt fired, 0 on timeout, a negative value on error.
 */
typedef int (*neon_aes_gcm_irq_wait_callback_t)(void *context, uint32_t timeout_us);

typedef struct neon_aes_gcm_config_s {
    neon_aes_gcm_data_path_t data_path;          /* NEON_AES_GCM_DATA_AXI (default) or _PIO. */
    uint32_t timeout_ms;                         /* Per message pass; 0 = NEON_AES_GCM_DEFAULT_TIMEOUT_MS. */
    neon_aes_gcm_yield_callback_t yield_callback; /* Polled mode pacing; NULL: busy-wait. */
    void *yield_context;
    /* Both set: wait for the end of a message with the interrupt (PLIC FX1_FPGA_IRQ_AES, handler calls
     * neon_aes_gcm_irq_handler()); both NULL: poll. Data transfer itself is always CPU-driven. */
    neon_aes_gcm_irq_arm_callback_t irq_arm;
    neon_aes_gcm_irq_wait_callback_t irq_wait;
    void *irq_context;
    /* NEON_AES_GCM_DATA_DMA only (ignored otherwise): */
    void *dma_buffer;          /* Staging for payloads outside the DMA window, NULL: none (in the window, 4-byte
                                * aligned, NEON_AES_GCM_DMA_BUFFER). */
    uint32_t dma_buffer_bytes; /* Its size; a message needs payload rounded up to 4 bytes. */
    uint32_t dma_min_bytes;    /* Shorter payloads take the AXI window path (0: every payload). */
    uint32_t dma_burst_beats;  /* Words per request: 1, 2, 4, 8 or 16; 0 = NEON_AES_GCM_DMA_DEFAULT_BURST. */
} neon_aes_gcm_config_t;

typedef struct neon_aes_gcm_handle_s {
    /* Driver-owned runtime fields; use the public APIs to inspect or update. */
    neon_aes_gcm_t instance;
    volatile neon_aes_gcm_state_t state;
    uint32_t key_loaded;          /* 1 after neon_aes_gcm_set_key() until the engine is zeroized. */
    uint32_t last_error;          /* NEON_AES_GCM_ERROR_* of the last failed call, 0 after a success. */
    volatile uint32_t interrupts; /* Interrupts taken by neon_aes_gcm_irq_handler(). */
    uint32_t private_context;     /* Backend use; the application does not change this field. */
    uint32_t dma_in_place;        /* Messages whose payload the DMA moved in place (buffers in the window). */
    uint32_t dma_staged;          /* Messages whose payload went through dma_buffer. */
    uint32_t dma_bypassed;        /* NEON_AES_GCM_DATA_DMA messages that took the AXI window path. */
} neon_aes_gcm_handle_t;

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/**
 * @brief Initialize AES-GCM: claim the instance, check the engine, enable it in GCM mode, polled AXI path.
 * @param[out] hgcm Handle to initialize (caller-owned storage).
 * @param[in] instance NEON_AES_GCM_0.
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_BUSY (another handle owns the instance), NEON_NOT_SUPPORTED (no
 *         engine, or no GCM/AXI support) or NEON_TIMEOUT.
 */
neon_status_t neon_aes_gcm_init(neon_aes_gcm_handle_t *hgcm, neon_aes_gcm_t instance);

/**
 * @brief Deinitialize AES-GCM: zeroize the engine (key wiped), disable it and release the instance.
 * @param[in,out] hgcm Initialized handle.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_aes_gcm_deinit(neon_aes_gcm_handle_t *hgcm);

/**
 * @brief Set the data path, wait strategy and timeout.
 * @param[in,out] hgcm Initialized handle, not busy.
 * @param[in] config Configuration; irq_arm and irq_wait must be both set or both NULL; with NEON_AES_GCM_DATA_DMA
 *            dma_buffer (when set) lies in the DMA window and dma_burst_beats is 0, 1, 2, 4, 8 or 16.
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_BUSY or NEON_NOT_SUPPORTED (NEON_AES_GCM_DATA_DMA without the DMA
 *         controller: CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA off, or the controller does not answer as expected).
 */
neon_status_t neon_aes_gcm_set_config(neon_aes_gcm_handle_t *hgcm, const neon_aes_gcm_config_t *config);

/**
 * @brief Load the key; it stays loaded for every later message.
 * @param[in,out] hgcm Initialized handle, not busy.
 * @param[in] key Key bytes.
 * @param[in] key_size_bytes NEON_AES_GCM_KEY128_BYTES (the only size of this build).
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_NOT_SUPPORTED (other key size), NEON_BUSY or NEON_TIMEOUT.
 */
neon_status_t neon_aes_gcm_set_key(neon_aes_gcm_handle_t *hgcm, const uint8_t *key, uint32_t key_size_bytes);

/**
 * @brief Encrypt one message and compute its tag.
 * @param[in,out] hgcm Handle with a key loaded.
 * @param[in] iv NEON_AES_GCM_IV_BYTES bytes.
 * @param[in] aad Additional data; may be NULL when aad_size_bytes is 0.
 * @param[in] aad_size_bytes AAD length.
 * @param[in] input Plaintext; may be NULL when size_bytes is 0.
 * @param[out] output Ciphertext (may equal input); may be NULL when size_bytes is 0.
 * @param[in] size_bytes Payload length.
 * @param[out] tag Tag bytes.
 * @param[in] tag_size_bytes NEON_AES_GCM_TAG_MIN_BYTES..NEON_AES_GCM_TAG_MAX_BYTES.
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_BUSY, NEON_ERROR (engine error or no key: last_error) or
 *         NEON_TIMEOUT (the engine was zeroized: load the key again).
 */
neon_status_t neon_aes_gcm_encrypt(neon_aes_gcm_handle_t *hgcm, const uint8_t *iv, const uint8_t *aad,
                                   uint32_t aad_size_bytes, const uint8_t *input, uint8_t *output,
                                   uint32_t size_bytes, uint8_t *tag, uint32_t tag_size_bytes);

/**
 * @brief Check the tag and decrypt one message (two passes, see the file description).
 * @param[in,out] hgcm Handle with a key loaded.
 * @param[in] iv NEON_AES_GCM_IV_BYTES bytes.
 * @param[in] aad Additional data; may be NULL when aad_size_bytes is 0.
 * @param[in] aad_size_bytes AAD length.
 * @param[in] input Ciphertext; may be NULL when size_bytes is 0. Unchanged until the call returns.
 * @param[out] output Plaintext (may equal input); written only once the tag has been verified; zeroed when the
 *             second pass fails.
 * @param[in] size_bytes Payload length.
 * @param[in] tag Received tag.
 * @param[in] tag_size_bytes NEON_AES_GCM_TAG_MIN_BYTES..NEON_AES_GCM_TAG_MAX_BYTES.
 * @return NEON_OK when authentic, NEON_ERROR with last_error NEON_AES_GCM_ERROR_AUTH when the tag does not
 *         match (no plaintext released), otherwise as neon_aes_gcm_encrypt().
 */
neon_status_t neon_aes_gcm_decrypt(neon_aes_gcm_handle_t *hgcm, const uint8_t *iv, const uint8_t *aad,
                                   uint32_t aad_size_bytes, const uint8_t *input, uint8_t *output,
                                   uint32_t size_bytes, const uint8_t *tag, uint32_t tag_size_bytes);

/**
 * @brief Interrupt service for the PLIC handler of FX1_FPGA_IRQ_AES: masks the engine interrupt (its level line
 *        falls before the PLIC completion) and counts it; the status stays for the waiting task.
 * @param[in,out] hgcm Handle of the engine (may be NULL or not initialized: then nothing is done).
 * @return 1 when the engine requested the interrupt, 0 otherwise. ISR-safe.
 */
uint32_t neon_aes_gcm_irq_handler(neon_aes_gcm_handle_t *hgcm);

/**
 * @brief Tell whether the AES DMA reaches a buffer (it lies in the staging window).
 * @param[in] buffer Start address.
 * @param[in] size_bytes Length; the word rounding of the DMA is included.
 * @return 1 when the whole range (rounded up to whole words) is inside the window, 0 otherwise or without DMA.
 */
uint32_t neon_aes_gcm_dma_reachable(const void *buffer, uint32_t size_bytes);

/**
 * @brief Read the handle state.
 * @param[in] hgcm Handle.
 * @return Current state, NEON_AES_GCM_STATE_RESET for NULL.
 */
neon_aes_gcm_state_t neon_aes_gcm_get_state(const neon_aes_gcm_handle_t *hgcm);

#ifdef __cplusplus
}
#endif

#endif /* __NEON_AES_GCM_H__ */
