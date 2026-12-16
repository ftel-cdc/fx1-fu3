/**
 * @file neon_chacha20.c
 * @brief Implementation for the ChaCha20 stream cipher accelerator.
 * @details
 * * Backend ChaCha20 FX1: the raw block engine of FPGA camera Profile 1
 * (fx1_v2_fpga camera_bringup/rtl/m_fpt_fx1_profile1_chacha20.sv, docs/address_map.md):
 *   CTRL    0x00  W   bit 0 START, bit 1 CLEAR, bit 2 IRQ_ENABLE (every CTRL write sets IRQ_ENABLE)
 *   STATUS  0x04  R   bit 0 BUSY, bit 1 DONE, bit 2 IRQ_ENABLE
 *   KEY     0x20  W   8 words, written only while not BUSY
 *   NONCE   0x40  W   3 words, written only while not BUSY
 *   COUNTER 0x4C  W   written only while not BUSY
 *   DATA    0x80  R   16 keystream words, readable only while DONE
 * Any other access (reading a write-only register, writing while BUSY, START while BUSY or together with
 * CLEAR, reading DATA before DONE) returns PSLVERR, which the CPU takes as an access fault: the driver
 * keeps to the rules above. START clears DONE and the keystream; CLEAR erases key, nonce, counter,
 * keystream, BUSY, DONE and IRQ_ENABLE and is accepted at any time (timeout recovery).
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "chacha20/neon_chacha20.h"
#include <stddef.h>

#include "fx1_fw.h"

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define CHACHA20_HANDLE_MAGIC 0x43433230UL /* "CC20": set by init, cleared by deinit. */

#define CHACHA20_CTRL 0x00U
#define CHACHA20_STATUS 0x04U
#define CHACHA20_KEY 0x20U
#define CHACHA20_NONCE 0x40U
#define CHACHA20_COUNTER 0x4CU
#define CHACHA20_DATA 0x80U

#define CHACHA20_CTRL_START (1UL << 0)
#define CHACHA20_CTRL_CLEAR (1UL << 1)
#define CHACHA20_STATUS_BUSY (1UL << 0)
#define CHACHA20_STATUS_DONE (1UL << 1)

#define CHACHA20_KEY_WORDS 8U
#define CHACHA20_NONCE_WORDS 3U
#define CHACHA20_BLOCK_WORDS 16U
/* STATUS polls per block. A block takes ~100 engine cycles (one quarter-round unit, 80 quarter rounds),
 * a poll ~20 bus cycles: 10000 polls is a hang, not a slow block. */
#define CHACHA20_POLL_BUDGET 10000U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/** Backend state of one engine. */
typedef struct {
    neon_chacha20_handle_t *owner; /* Handle that owns the instance, NULL when free. */
    uintptr_t base;                /* CSR base, 0 when the platform has no engine. */
} chacha20_context_t;

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static chacha20_context_t chacha20_contexts[NEON_CHACHA20_INSTANCE_COUNT] = {
#if defined(FX1_FPGA_CHACHA_CSR_BASE)
    {NULL, (uintptr_t)FX1_FPGA_CHACHA_CSR_BASE},
#else
    {NULL, 0U},
#endif
};

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static chacha20_context_t *chacha20_context(const neon_chacha20_handle_t *hchacha);
static void chacha20_clear(neon_chacha20_handle_t *hchacha, uintptr_t base);
static uint32_t chacha20_load_le32(const uint8_t *bytes);
static neon_status_t chacha20_wait_done(neon_chacha20_handle_t *hchacha, uintptr_t base);
static void chacha20_xor_block(const uint32_t keystream[CHACHA20_BLOCK_WORDS], const uint8_t *input, uint8_t *output,
                               uint32_t size_bytes);
static neon_status_t chacha20_run(neon_chacha20_handle_t *hchacha, const uint8_t *nonce, uint32_t counter,
                                  const uint8_t *input, uint8_t *output, uint32_t size_bytes);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/

/** @copydoc neon_chacha20_init */
neon_status_t neon_chacha20_init(neon_chacha20_handle_t *hchacha, neon_chacha20_t instance) {
    if (hchacha == NULL || (uint32_t)instance >= NEON_CHACHA20_INSTANCE_COUNT) {
        return NEON_INVALID_PARAM;
    }
    chacha20_context_t *context = &chacha20_contexts[instance];
    if (context->base == 0U) {
        return NEON_NOT_SUPPORTED;
    }
    if (context->owner != NULL) {
        /* The handle may be uninitialized storage, or the owner itself: leave it unchanged. */
        return NEON_BUSY;
    }
    context->owner = hchacha;
    hchacha->instance = instance;
    hchacha->private_context = CHACHA20_HANDLE_MAGIC;
    chacha20_clear(hchacha, context->base);
    hchacha->state = NEON_CHACHA20_STATE_READY;
    return NEON_OK;
}

/** @copydoc neon_chacha20_deinit */
neon_status_t neon_chacha20_deinit(neon_chacha20_handle_t *hchacha) {
    chacha20_context_t *context = chacha20_context(hchacha);
    if (context == NULL) {
        return NEON_INVALID_PARAM;
    }
    chacha20_clear(hchacha, context->base);
    hchacha->state = NEON_CHACHA20_STATE_RESET;
    hchacha->private_context = 0U;
    context->owner = NULL;
    return NEON_OK;
}

/** @copydoc neon_chacha20_set_key */
neon_status_t neon_chacha20_set_key(neon_chacha20_handle_t *hchacha, const uint8_t key[NEON_CHACHA20_KEY_BYTES]) {
    chacha20_context_t *context = chacha20_context(hchacha);
    if (context == NULL || key == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (hchacha->state != NEON_CHACHA20_STATE_READY) {
        return NEON_BUSY;
    }
    if ((fx1_read32(context->base + CHACHA20_STATUS) & CHACHA20_STATUS_BUSY) != 0U) {
        /* Only after a timeout left a block running: KEY writes would fault, start clean. */
        chacha20_clear(hchacha, context->base);
    }
    for (uint32_t i = 0U; i < CHACHA20_KEY_WORDS; ++i) {
        fx1_write32(context->base + CHACHA20_KEY + 4U * i, chacha20_load_le32(&key[4U * i]));
    }
    hchacha->key_loaded = 1U;
    return NEON_OK;
}

/** @copydoc neon_chacha20_crypt */
neon_status_t neon_chacha20_crypt(neon_chacha20_handle_t *hchacha, const uint8_t nonce[NEON_CHACHA20_NONCE_BYTES],
                                  uint32_t counter, const uint8_t *input, uint8_t *output, uint32_t size_bytes) {
    if (chacha20_context(hchacha) == NULL || nonce == NULL ||
        (size_bytes != 0U && (input == NULL || output == NULL))) {
        return NEON_INVALID_PARAM;
    }
    if (size_bytes == 0U) {
        return NEON_OK;
    }
    const uint32_t last_block = (size_bytes - 1U) / NEON_CHACHA20_BLOCK_BYTES;
    if (last_block > 0xFFFFFFFFUL - counter) {
        return NEON_INVALID_PARAM; /* RFC 8439: the 32-bit block counter must not wrap. */
    }
    return chacha20_run(hchacha, nonce, counter, input, output, size_bytes);
}

/** @copydoc neon_chacha20_block */
neon_status_t neon_chacha20_block(neon_chacha20_handle_t *hchacha, const uint8_t nonce[NEON_CHACHA20_NONCE_BYTES],
                                  uint32_t counter, uint8_t block[NEON_CHACHA20_BLOCK_BYTES]) {
    if (chacha20_context(hchacha) == NULL || nonce == NULL || block == NULL) {
        return NEON_INVALID_PARAM;
    }
    return chacha20_run(hchacha, nonce, counter, NULL, block, NEON_CHACHA20_BLOCK_BYTES);
}

/** @copydoc neon_chacha20_get_state */
neon_chacha20_state_t neon_chacha20_get_state(const neon_chacha20_handle_t *hchacha) {
    return chacha20_context(hchacha) != NULL ? hchacha->state : NEON_CHACHA20_STATE_RESET;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* Context of an initialized handle, NULL otherwise. */
static chacha20_context_t *chacha20_context(const neon_chacha20_handle_t *hchacha) {
    if (hchacha == NULL || hchacha->private_context != CHACHA20_HANDLE_MAGIC ||
        (uint32_t)hchacha->instance >= NEON_CHACHA20_INSTANCE_COUNT) {
        return NULL;
    }
    chacha20_context_t *context = &chacha20_contexts[hchacha->instance];
    return context->owner == hchacha ? context : NULL;
}

/* CLEAR: erases key, nonce, counter, keystream and the status bits. */
static void chacha20_clear(neon_chacha20_handle_t *hchacha, uintptr_t base) {
    fx1_write32(base + CHACHA20_CTRL, CHACHA20_CTRL_CLEAR);
    hchacha->key_loaded = 0U;
}

static uint32_t chacha20_load_le32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8U) | ((uint32_t)bytes[2] << 16U) |
           ((uint32_t)bytes[3] << 24U);
}

/* Poll DONE; on a hang CLEAR the engine (the key is lost) and report NEON_TIMEOUT. */
static neon_status_t chacha20_wait_done(neon_chacha20_handle_t *hchacha, uintptr_t base) {
    for (uint32_t poll = 0U; poll < CHACHA20_POLL_BUDGET; ++poll) {
        if ((fx1_read32(base + CHACHA20_STATUS) & CHACHA20_STATUS_DONE) != 0U) {
            return NEON_OK;
        }
    }
    chacha20_clear(hchacha, base);
    return NEON_TIMEOUT;
}

/* output = input XOR keystream for one block (size_bytes <= 64); input NULL = raw keystream. */
static void chacha20_xor_block(const uint32_t keystream[CHACHA20_BLOCK_WORDS], const uint8_t *input, uint8_t *output,
                               uint32_t size_bytes) {
    const uint32_t aligned = (((uintptr_t)input | (uintptr_t)output) & 3U) == 0U;
    uint32_t done_bytes = 0U;
    if (aligned) {
        const uint32_t words = size_bytes / 4U;
        const uint32_t *in_words = (const uint32_t *)(const void *)input;
        uint32_t *out_words = (uint32_t *)(void *)output;
        for (uint32_t i = 0U; i < words; ++i) {
            out_words[i] = (input != NULL ? in_words[i] : 0U) ^ keystream[i];
        }
        done_bytes = words * 4U;
    }
    for (uint32_t i = done_bytes; i < size_bytes; ++i) {
        const uint8_t key_byte = (uint8_t)(keystream[i / 4U] >> (8U * (i % 4U)));
        output[i] = (uint8_t)((input != NULL ? input[i] : 0U) ^ key_byte);
    }
}

/* Keystream blocks counter, counter + 1, ...: block n + 1 runs in the engine while block n is XORed. */
static neon_status_t chacha20_run(neon_chacha20_handle_t *hchacha, const uint8_t *nonce, uint32_t counter,
                                  const uint8_t *input, uint8_t *output, uint32_t size_bytes) {
    if (hchacha->state != NEON_CHACHA20_STATE_READY) {
        return NEON_BUSY;
    }
    if (hchacha->key_loaded == 0U) {
        return NEON_ERROR;
    }
    const uintptr_t base = chacha20_contexts[hchacha->instance].base;
    hchacha->state = NEON_CHACHA20_STATE_BUSY;
    neon_status_t status = NEON_OK;
    /* A block left running by an earlier timeout already had the engine cleared (no key): not reached. */
    for (uint32_t i = 0U; i < CHACHA20_NONCE_WORDS; ++i) {
        fx1_write32(base + CHACHA20_NONCE + 4U * i, chacha20_load_le32(&nonce[4U * i]));
    }
    fx1_write32(base + CHACHA20_COUNTER, counter);
    fx1_write32(base + CHACHA20_CTRL, CHACHA20_CTRL_START);
    uint32_t keystream[CHACHA20_BLOCK_WORDS];
    uint32_t offset = 0U;
    while (offset < size_bytes) {
        status = chacha20_wait_done(hchacha, base);
        if (status != NEON_OK) {
            break;
        }
        for (uint32_t i = 0U; i < CHACHA20_BLOCK_WORDS; ++i) {
            keystream[i] = fx1_read32(base + CHACHA20_DATA + 4U * i);
        }
        const uint32_t remaining = size_bytes - offset;
        const uint32_t chunk = remaining < NEON_CHACHA20_BLOCK_BYTES ? remaining : NEON_CHACHA20_BLOCK_BYTES;
        if (remaining > NEON_CHACHA20_BLOCK_BYTES) {
            /* DONE implies not BUSY: COUNTER and START are accepted. */
            ++counter;
            fx1_write32(base + CHACHA20_COUNTER, counter);
            fx1_write32(base + CHACHA20_CTRL, CHACHA20_CTRL_START);
        }
        chacha20_xor_block(keystream, input != NULL ? &input[offset] : NULL, &output[offset], chunk);
        offset += chunk;
    }
    volatile uint32_t *wipe = keystream; /* volatile: the wipe is not a dead store */
    for (uint32_t i = 0U; i < CHACHA20_BLOCK_WORDS; ++i) {
        wipe[i] = 0U;
    }
    hchacha->state = NEON_CHACHA20_STATE_READY;
    return status;
}
