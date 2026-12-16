/**
 * @file neon_aes_gcm.c
 * @brief Implementation for the AES-GCM accelerator.
 * @details
 * * Backend AES-GCM FX1: VLSIT AES-GCM accelerator (AES-128-256 ht_aes_gcm_acc, CSR
 * doc/ht_aes_gcm_acc/aesgcm_regs.json) as built in the FPGA camera Profile 1 (fx1_v2_fpga
 * m_fpt_fx1_profile1_aes128_gcm.sv: 1 lane, GCM, PARA_GCM_REL_POLICY 0 = policy A, no contexts, no key side
 * port, 32-bit AXI data window, DMA requests unconnected). The wrapper refuses (PSLVERR) a CFG write with
 * mode != GCM or a 256-bit/side-loaded key, CTRL.start before the first good CFG write, and DMA enables.
 *
 * CSR (APB, whole-word accesses only):
 *   0x00 VERSION  0x04 CAP: gcm_en[0], axi_en[1]
 *   0x08 CTRL: start[0] abort[1] zeroize[2] suspend[3] resume[4] key_new[5] free[6] (self-clearing; written only
 *        while [6:0] read 0), en[8] (every write sets it)
 *   0x0C CFG: mode[2:0] (5 GCM), decipher[3], key_size[4], key_src[5], dat_src[6] (0 AXI window, 1 PIO),
 *        gcm_pass[8:7] (0 single, 1 policy-A verify, 2 policy-A decrypt), tag_len[15:13] (16 - tag bytes)
 *   0x10 AADLEN  0x14 DATALEN  0x20..0x2C KEY0..3 (write-only)  0x40..0x48 IV0..2
 *   0x50..0x5C TAGIN0..3  0x60..0x6C TAGOUT0..3  0x70 STS: busy[0] tag_ok[1] ver_ok[2] zeroized[3]
 *   0x74 FIFOSTS: in_full[9], out_empty[26]
 *   0x80 IRQ_RAW (W1C) / 0x84 IRQ_EN / 0x8C IRQ_STS: DONE0 TAGF1 CERR2 LERR3 CEXH4 DINR5 DOUR6 CSWD7 KERR8 PERR9
 *   0x90 ERR_CODE[3:0] (first error, cleared by an accepted start)  0x9C PIO_DIN  0xA0 PIO_DOUT
 * Byte order: key, IV, tags and data words carry stream byte 4i + j in bits [8j + 7 : 8j] (little-endian loads).
 * Data stream: AAD padded to a whole word, then the payload from a new word; output = ceil(payload / 4) words.
 *
 * Rules the driver keeps (engine analysis of the RTL; see aes_gcm/README.md):
 *   - CFG (tag length) before key_new: key_new latches tag_len/key_size, a start with another tag length is a
 *     configuration error; never key_new and start in one CTRL write; never suspend (no contexts: it stalls).
 *   - Start acceptance is checked (CTRL.start self-clears also when the start is refused).
 *   - DONE (not busy = 0) ends a message; an error path raises no DONE (wait busy = 0 after it).
 *   - The AXI window stalls a load until output exists, with no timeout: payload goes in chunks of
 *     NEON_AES_GCM_AXI_CHUNK_BYTES (output FIFO + input FIFO hold more than that), every output word of a chunk is
 *     read before the next chunk, FIFOSTS.out_empty is checked before the first load of a chunk, and no output is
 *     read in decrypt pass 1 (it has none). The PIO path checks FIFOSTS before every word.
 *   - Policy A decrypt: pass 1 (AAD + ciphertext, TAGIN) verifies, pass 2 (AADLEN 0, same IV/TAGIN/key)
 *     decrypts; no other start or key_new in between.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "aes_gcm/neon_aes_gcm.h"
#include <stddef.h>

#include "fx1_fw.h"

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define AES_GCM_HANDLE_MAGIC 0x4147434DUL /* "AGCM": set by init, cleared by deinit. */

#define AES_GCM_VERSION 0x00U
#define AES_GCM_CAP 0x04U
#define AES_GCM_CTRL 0x08U
#define AES_GCM_CFG 0x0CU
#define AES_GCM_AADLEN 0x10U
#define AES_GCM_DATALEN 0x14U
#define AES_GCM_KEY 0x20U
#define AES_GCM_IV 0x40U
#define AES_GCM_TAGIN 0x50U
#define AES_GCM_TAGOUT 0x60U
#define AES_GCM_STS 0x70U
#define AES_GCM_FIFOSTS 0x74U
#define AES_GCM_IRQ_RAW 0x80U
#define AES_GCM_IRQ_EN 0x84U
#define AES_GCM_IRQ_STS 0x8CU
#define AES_GCM_ERR_CODE 0x90U
#define AES_GCM_PIO_DIN 0x9CU
#define AES_GCM_PIO_DOUT 0xA0U
#define AES_GCM_WINDOW_IN 0x000U
#define AES_GCM_WINDOW_OUT 0x800U

#define AES_GCM_CAP_GCM_AXI 0x3UL
#define AES_GCM_CTRL_START (1UL << 0)
#define AES_GCM_CTRL_ABORT (1UL << 1)
#define AES_GCM_CTRL_ZEROIZE (1UL << 2)
#define AES_GCM_CTRL_KEY_NEW (1UL << 5)
#define AES_GCM_CTRL_COMMANDS 0x7FUL
#define AES_GCM_CTRL_EN (1UL << 8)
#define AES_GCM_CFG_GCM 0x5UL
#define AES_GCM_CFG_DECIPHER (1UL << 3)
#define AES_GCM_CFG_PIO (1UL << 6)
#define AES_GCM_CFG_PASS_VERIFY (1UL << 7)
#define AES_GCM_CFG_PASS_DECRYPT (2UL << 7)
#define AES_GCM_CFG_TAG(code) ((uint32_t)(code) << 13U)
#define AES_GCM_STS_BUSY (1UL << 0)
#define AES_GCM_STS_TAG_OK (1UL << 1)
#define AES_GCM_STS_VER_OK (1UL << 2)
#define AES_GCM_STS_ZEROIZED (1UL << 3)
#define AES_GCM_FIFO_IN_FULL (1UL << 9)
#define AES_GCM_FIFO_OUT_EMPTY (1UL << 26)
#define AES_GCM_IRQ_DONE (1UL << 0)
#define AES_GCM_IRQ_TAGF (1UL << 1)
#define AES_GCM_IRQ_CERR (1UL << 2)
#define AES_GCM_IRQ_LERR (1UL << 3)
#define AES_GCM_IRQ_CEXH (1UL << 4)
#define AES_GCM_IRQ_KERR (1UL << 8)
#define AES_GCM_IRQ_PERR (1UL << 9)
#define AES_GCM_IRQ_ERRORS                                                                                             \
    (AES_GCM_IRQ_CERR | AES_GCM_IRQ_LERR | AES_GCM_IRQ_CEXH | AES_GCM_IRQ_KERR | AES_GCM_IRQ_PERR)
#define AES_GCM_IRQ_ALL 0x3FFUL
#define AES_GCM_TAG_CODE_NONE 0xFFU

#define AES_GCM_CTRL_POLL_BUDGET 10000U
#define AES_GCM_US_PER_MS 1000U

_Static_assert(NEON_AES_GCM_AXI_CHUNK_BYTES % 16U == 0U, "AXI chunk must be whole AES blocks");

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/** Backend state of one engine. */
typedef struct {
    neon_aes_gcm_handle_t *owner; /* Handle that owns the instance, NULL when free. */
    uintptr_t base;               /* CSR base, 0 when the platform has no engine. */
    uintptr_t data;               /* AXI data window base. */
    neon_aes_gcm_config_t config;
    uint32_t tag_code;            /* Tag length latched by the last key_new, AES_GCM_TAG_CODE_NONE if none. */
    uint64_t deadline;            /* fx1_mtime() limit of the running pass. */
} aes_gcm_context_t;

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static aes_gcm_context_t aes_gcm_contexts[NEON_AES_GCM_INSTANCE_COUNT] = {
#if defined(FX1_FPGA_AES_CSR_BASE) && defined(FX1_FPGA_AES_DATA_BASE)
    {NULL, (uintptr_t)FX1_FPGA_AES_CSR_BASE, (uintptr_t)FX1_FPGA_AES_DATA_BASE,
     {NEON_AES_GCM_DATA_AXI, 0U, NULL, NULL, NULL, NULL, NULL}, AES_GCM_TAG_CODE_NONE, 0U},
#else
    {NULL, 0U, 0U, {NEON_AES_GCM_DATA_AXI, 0U, NULL, NULL, NULL, NULL, NULL}, AES_GCM_TAG_CODE_NONE, 0U},
#endif
};

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static aes_gcm_context_t *aes_gcm_context(const neon_aes_gcm_handle_t *hgcm);
static uint32_t aes_gcm_load(const uint8_t *bytes, uint32_t count);
static void aes_gcm_store(uint8_t *bytes, uint32_t word, uint32_t count);
static neon_status_t aes_gcm_command(uintptr_t base, uint32_t command);
static void aes_gcm_recover(neon_aes_gcm_handle_t *hgcm, aes_gcm_context_t *context);
static neon_status_t aes_gcm_latch_tag(aes_gcm_context_t *context, uint32_t tag_code);
static neon_status_t aes_gcm_start(neon_aes_gcm_handle_t *hgcm, aes_gcm_context_t *context, uint32_t cfg);
static neon_status_t aes_gcm_wait_fifo(aes_gcm_context_t *context, uint32_t busy_bit);
static neon_status_t aes_gcm_write(aes_gcm_context_t *context, const uint8_t *data, uint32_t size_bytes);
static neon_status_t aes_gcm_read(aes_gcm_context_t *context, uint8_t *data, uint32_t size_bytes);
static neon_status_t aes_gcm_payload(aes_gcm_context_t *context, const uint8_t *input, uint8_t *output,
                                     uint32_t size_bytes);
static neon_status_t aes_gcm_wait_done(neon_aes_gcm_handle_t *hgcm, aes_gcm_context_t *context, uint32_t *raw);
static neon_status_t aes_gcm_check_args(neon_aes_gcm_handle_t *hgcm, const uint8_t *iv, const uint8_t *aad,
                                        uint32_t aad_size_bytes, const void *input, const void *output,
                                        uint32_t size_bytes, const void *tag, uint32_t tag_size_bytes);
static void aes_gcm_set_message(aes_gcm_context_t *context, const uint8_t *iv, uint32_t aad_size_bytes,
                                uint32_t size_bytes);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/

/** @copydoc neon_aes_gcm_init */
neon_status_t neon_aes_gcm_init(neon_aes_gcm_handle_t *hgcm, neon_aes_gcm_t instance) {
    if (hgcm == NULL || (uint32_t)instance >= NEON_AES_GCM_INSTANCE_COUNT) {
        return NEON_INVALID_PARAM;
    }
    aes_gcm_context_t *context = &aes_gcm_contexts[instance];
    if (context->base == 0U) {
        return NEON_NOT_SUPPORTED;
    }
    if (context->owner != NULL) {
        return NEON_BUSY;
    }
    const uintptr_t base = context->base;
    if ((fx1_read32(base + AES_GCM_CAP) & AES_GCM_CAP_GCM_AXI) != AES_GCM_CAP_GCM_AXI) {
        return NEON_NOT_SUPPORTED;
    }
    fx1_write32(base + AES_GCM_IRQ_EN, 0U);
    /* First CFG write: GCM, 128-bit tag, AXI path (it also unlocks CTRL.start in the FPGA wrapper). */
    fx1_write32(base + AES_GCM_CFG, AES_GCM_CFG_GCM | AES_GCM_CFG_TAG(0U));
    if ((fx1_read32(base + AES_GCM_STS) & AES_GCM_STS_BUSY) != 0U &&
        aes_gcm_command(base, AES_GCM_CTRL_ABORT) != NEON_OK) {
        return NEON_TIMEOUT;
    }
    /* Zeroize: no key or verified context of an earlier user survives. */
    if (aes_gcm_command(base, AES_GCM_CTRL_ZEROIZE) != NEON_OK) {
        return NEON_TIMEOUT;
    }
    fx1_write32(base + AES_GCM_IRQ_RAW, AES_GCM_IRQ_ALL);
    context->owner = hgcm;
    context->config = (neon_aes_gcm_config_t){NEON_AES_GCM_DATA_AXI, 0U, NULL, NULL, NULL, NULL, NULL};
    context->tag_code = AES_GCM_TAG_CODE_NONE;
    hgcm->instance = instance;
    hgcm->key_loaded = 0U;
    hgcm->last_error = NEON_AES_GCM_ERROR_NONE;
    hgcm->interrupts = 0U;
    hgcm->private_context = AES_GCM_HANDLE_MAGIC;
    hgcm->state = NEON_AES_GCM_STATE_READY;
    return NEON_OK;
}

/** @copydoc neon_aes_gcm_deinit */
neon_status_t neon_aes_gcm_deinit(neon_aes_gcm_handle_t *hgcm) {
    aes_gcm_context_t *context = aes_gcm_context(hgcm);
    if (context == NULL) {
        return NEON_INVALID_PARAM;
    }
    const uintptr_t base = context->base;
    fx1_write32(base + AES_GCM_IRQ_EN, 0U);
    if ((fx1_read32(base + AES_GCM_STS) & AES_GCM_STS_BUSY) != 0U) {
        (void)aes_gcm_command(base, AES_GCM_CTRL_ABORT);
    }
    (void)aes_gcm_command(base, AES_GCM_CTRL_ZEROIZE);
    fx1_write32(base + AES_GCM_CTRL, 0U); /* en = 0 */
    fx1_write32(base + AES_GCM_IRQ_RAW, AES_GCM_IRQ_ALL);
    hgcm->key_loaded = 0U;
    hgcm->state = NEON_AES_GCM_STATE_RESET;
    hgcm->private_context = 0U;
    context->owner = NULL;
    return NEON_OK;
}

/** @copydoc neon_aes_gcm_set_config */
neon_status_t neon_aes_gcm_set_config(neon_aes_gcm_handle_t *hgcm, const neon_aes_gcm_config_t *config) {
    aes_gcm_context_t *context = aes_gcm_context(hgcm);
    if (context == NULL || config == NULL ||
        (config->data_path != NEON_AES_GCM_DATA_AXI && config->data_path != NEON_AES_GCM_DATA_PIO) ||
        ((config->irq_arm == NULL) != (config->irq_wait == NULL)) ||
        config->timeout_ms > 0xFFFFFFFFUL / AES_GCM_US_PER_MS) {
        return NEON_INVALID_PARAM;
    }
    if (hgcm->state != NEON_AES_GCM_STATE_READY) {
        return NEON_BUSY;
    }
    context->config = *config;
    return NEON_OK;
}

/** @copydoc neon_aes_gcm_set_key */
neon_status_t neon_aes_gcm_set_key(neon_aes_gcm_handle_t *hgcm, const uint8_t *key, uint32_t key_size_bytes) {
    aes_gcm_context_t *context = aes_gcm_context(hgcm);
    if (context == NULL || key == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (key_size_bytes != NEON_AES_GCM_KEY128_BYTES) {
        return key_size_bytes == 24U || key_size_bytes == 32U ? NEON_NOT_SUPPORTED : NEON_INVALID_PARAM;
    }
    if (hgcm->state != NEON_AES_GCM_STATE_READY) {
        return NEON_BUSY;
    }
    const uintptr_t base = context->base;
    for (uint32_t i = 0U; i < NEON_AES_GCM_KEY128_BYTES / 4U; ++i) {
        fx1_write32(base + AES_GCM_KEY + 4U * i, aes_gcm_load(&key[4U * i], 4U));
    }
    context->tag_code = AES_GCM_TAG_CODE_NONE;
    const neon_status_t status = aes_gcm_latch_tag(context, 0U);
    hgcm->key_loaded = status == NEON_OK ? 1U : 0U;
    return status;
}

/** @copydoc neon_aes_gcm_encrypt */
neon_status_t neon_aes_gcm_encrypt(neon_aes_gcm_handle_t *hgcm, const uint8_t *iv, const uint8_t *aad,
                                   uint32_t aad_size_bytes, const uint8_t *input, uint8_t *output,
                                   uint32_t size_bytes, uint8_t *tag, uint32_t tag_size_bytes) {
    neon_status_t status =
        aes_gcm_check_args(hgcm, iv, aad, aad_size_bytes, input, output, size_bytes, tag, tag_size_bytes);
    if (status != NEON_OK) {
        return status;
    }
    aes_gcm_context_t *context = aes_gcm_context(hgcm);
    const uintptr_t base = context->base;
    hgcm->state = NEON_AES_GCM_STATE_BUSY;
    hgcm->last_error = NEON_AES_GCM_ERROR_NONE;
    const uint32_t tag_code = NEON_AES_GCM_TAG_MAX_BYTES - tag_size_bytes;
    status = aes_gcm_latch_tag(context, tag_code);
    if (status == NEON_OK) {
        aes_gcm_set_message(context, iv, aad_size_bytes, size_bytes);
        status = aes_gcm_start(hgcm, context, AES_GCM_CFG_TAG(tag_code));
    }
    if (status == NEON_OK) {
        status = aes_gcm_write(context, aad, aad_size_bytes);
    }
    if (status == NEON_OK) {
        status = aes_gcm_payload(context, input, output, size_bytes);
    }
    uint32_t raw = 0U;
    if (status == NEON_OK) {
        status = aes_gcm_wait_done(hgcm, context, &raw);
    }
    if (status == NEON_OK) {
        uint8_t full[NEON_AES_GCM_TAG_MAX_BYTES];
        for (uint32_t i = 0U; i < NEON_AES_GCM_TAG_MAX_BYTES / 4U; ++i) {
            aes_gcm_store(&full[4U * i], fx1_read32(base + AES_GCM_TAGOUT + 4U * i), 4U);
        }
        for (uint32_t i = 0U; i < tag_size_bytes; ++i) {
            tag[i] = full[i];
        }
    } else if (status != NEON_INVALID_PARAM) {
        aes_gcm_recover(hgcm, context);
    }
    fx1_write32(base + AES_GCM_IRQ_RAW, AES_GCM_IRQ_ALL);
    hgcm->state = NEON_AES_GCM_STATE_READY;
    return status;
}

/** @copydoc neon_aes_gcm_decrypt */
neon_status_t neon_aes_gcm_decrypt(neon_aes_gcm_handle_t *hgcm, const uint8_t *iv, const uint8_t *aad,
                                   uint32_t aad_size_bytes, const uint8_t *input, uint8_t *output,
                                   uint32_t size_bytes, const uint8_t *tag, uint32_t tag_size_bytes) {
    neon_status_t status =
        aes_gcm_check_args(hgcm, iv, aad, aad_size_bytes, input, output, size_bytes, tag, tag_size_bytes);
    if (status != NEON_OK) {
        return status;
    }
    aes_gcm_context_t *context = aes_gcm_context(hgcm);
    const uintptr_t base = context->base;
    hgcm->state = NEON_AES_GCM_STATE_BUSY;
    hgcm->last_error = NEON_AES_GCM_ERROR_NONE;
    const uint32_t tag_code = NEON_AES_GCM_TAG_MAX_BYTES - tag_size_bytes;
    uint8_t full[NEON_AES_GCM_TAG_MAX_BYTES] = {0U};
    for (uint32_t i = 0U; i < tag_size_bytes; ++i) {
        full[i] = tag[i]; /* only the leading tag_len bits are compared */
    }
    status = aes_gcm_latch_tag(context, tag_code);
    /* Pass 1: AAD + ciphertext, verify only (no output). */
    if (status == NEON_OK) {
        aes_gcm_set_message(context, iv, aad_size_bytes, size_bytes);
        for (uint32_t i = 0U; i < NEON_AES_GCM_TAG_MAX_BYTES / 4U; ++i) {
            fx1_write32(base + AES_GCM_TAGIN + 4U * i, aes_gcm_load(&full[4U * i], 4U));
        }
        status = aes_gcm_start(hgcm, context,
                               AES_GCM_CFG_DECIPHER | AES_GCM_CFG_PASS_VERIFY | AES_GCM_CFG_TAG(tag_code));
    }
    if (status == NEON_OK) {
        status = aes_gcm_write(context, aad, aad_size_bytes);
    }
    if (status == NEON_OK) {
        status = aes_gcm_write(context, input, size_bytes);
    }
    uint32_t raw = 0U;
    if (status == NEON_OK) {
        status = aes_gcm_wait_done(hgcm, context, &raw);
    }
    if (status == NEON_OK && ((raw & AES_GCM_IRQ_TAGF) != 0U ||
                              (fx1_read32(base + AES_GCM_STS) & AES_GCM_STS_VER_OK) == 0U)) {
        hgcm->last_error = NEON_AES_GCM_ERROR_AUTH;
        status = NEON_ERROR; /* normal end of a message: no recovery needed */
        fx1_write32(base + AES_GCM_IRQ_RAW, AES_GCM_IRQ_ALL);
        hgcm->state = NEON_AES_GCM_STATE_READY;
        return status;
    }
    /* Pass 2: ciphertext again (AADLEN 0, same IV, tag and key), plaintext out, tag checked again. */
    if (status == NEON_OK && size_bytes != 0U) {
        fx1_write32(base + AES_GCM_IRQ_RAW, AES_GCM_IRQ_ALL);
        fx1_write32(base + AES_GCM_AADLEN, 0U);
        status = aes_gcm_start(hgcm, context,
                               AES_GCM_CFG_DECIPHER | AES_GCM_CFG_PASS_DECRYPT | AES_GCM_CFG_TAG(tag_code));
        if (status == NEON_OK) {
            status = aes_gcm_payload(context, input, output, size_bytes);
        }
        if (status == NEON_OK) {
            status = aes_gcm_wait_done(hgcm, context, &raw);
        }
        if (status == NEON_OK && ((raw & AES_GCM_IRQ_TAGF) != 0U ||
                                  (fx1_read32(base + AES_GCM_STS) & AES_GCM_STS_TAG_OK) == 0U)) {
            hgcm->last_error = NEON_AES_GCM_ERROR_AUTH; /* ciphertext changed between the passes */
            status = NEON_ERROR;
        }
        if (status != NEON_OK) {
            for (uint32_t i = 0U; i < size_bytes; ++i) {
                output[i] = 0U;
            }
        }
    }
    if (status != NEON_OK && status != NEON_INVALID_PARAM && hgcm->last_error != NEON_AES_GCM_ERROR_AUTH) {
        aes_gcm_recover(hgcm, context);
    }
    fx1_write32(base + AES_GCM_IRQ_RAW, AES_GCM_IRQ_ALL);
    hgcm->state = NEON_AES_GCM_STATE_READY;
    return status;
}

/** @copydoc neon_aes_gcm_irq_handler */
uint32_t neon_aes_gcm_irq_handler(neon_aes_gcm_handle_t *hgcm) {
    aes_gcm_context_t *context = aes_gcm_context(hgcm);
    if (context == NULL) {
        return 0U;
    }
    const uint32_t pending = fx1_read32(context->base + AES_GCM_IRQ_STS);
    /* Mask, do not acknowledge: IRQ_RAW stays for the waiting task. */
    fx1_write32(context->base + AES_GCM_IRQ_EN, 0U);
    if (pending == 0U) {
        return 0U;
    }
    hgcm->interrupts = hgcm->interrupts + 1U;
    return 1U;
}

/** @copydoc neon_aes_gcm_get_state */
neon_aes_gcm_state_t neon_aes_gcm_get_state(const neon_aes_gcm_handle_t *hgcm) {
    return aes_gcm_context(hgcm) != NULL ? hgcm->state : NEON_AES_GCM_STATE_RESET;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* Context of an initialized handle, NULL otherwise. */
static aes_gcm_context_t *aes_gcm_context(const neon_aes_gcm_handle_t *hgcm) {
    if (hgcm == NULL || hgcm->private_context != AES_GCM_HANDLE_MAGIC ||
        (uint32_t)hgcm->instance >= NEON_AES_GCM_INSTANCE_COUNT) {
        return NULL;
    }
    aes_gcm_context_t *context = &aes_gcm_contexts[hgcm->instance];
    return context->owner == hgcm ? context : NULL;
}

/* Up to 4 bytes -> one stream word (byte 0 in bits [7:0]), missing bytes 0. */
static uint32_t aes_gcm_load(const uint8_t *bytes, uint32_t count) {
    uint32_t word = 0U;
    for (uint32_t i = 0U; i < count; ++i) {
        word |= (uint32_t)bytes[i] << (8U * i);
    }
    return word;
}

static void aes_gcm_store(uint8_t *bytes, uint32_t word, uint32_t count) {
    for (uint32_t i = 0U; i < count; ++i) {
        bytes[i] = (uint8_t)(word >> (8U * i));
    }
}

/* One CTRL command (en kept set): wait until no command is pending, write it, wait until it self-clears. */
static neon_status_t aes_gcm_command(uintptr_t base, uint32_t command) {
    uint32_t poll = 0U;
    while ((fx1_read32(base + AES_GCM_CTRL) & AES_GCM_CTRL_COMMANDS) != 0U) {
        if (++poll >= AES_GCM_CTRL_POLL_BUDGET) {
            return NEON_TIMEOUT;
        }
    }
    fx1_write32(base + AES_GCM_CTRL, AES_GCM_CTRL_EN | command);
    for (poll = 0U; poll < AES_GCM_CTRL_POLL_BUDGET; ++poll) {
        if ((fx1_read32(base + AES_GCM_CTRL) & AES_GCM_CTRL_COMMANDS) == 0U) {
            if (command != AES_GCM_CTRL_ZEROIZE) {
                return NEON_OK;
            }
            if ((fx1_read32(base + AES_GCM_STS) & AES_GCM_STS_ZEROIZED) != 0U) {
                return NEON_OK;
            }
        }
    }
    return NEON_TIMEOUT;
}

/* After a timeout or an engine error inside a message: abort, zeroize (input, key and latch cleared). */
static void aes_gcm_recover(neon_aes_gcm_handle_t *hgcm, aes_gcm_context_t *context) {
    const uintptr_t base = context->base;
    fx1_write32(base + AES_GCM_IRQ_EN, 0U);
    (void)aes_gcm_command(base, AES_GCM_CTRL_ABORT);
    (void)aes_gcm_command(base, AES_GCM_CTRL_ZEROIZE);
    fx1_write32(base + AES_GCM_IRQ_RAW, AES_GCM_IRQ_ALL);
    context->tag_code = AES_GCM_TAG_CODE_NONE;
    hgcm->key_loaded = 0U;
}

/* key_new latches CFG.tag_len (and key size): write CFG first, then key_new; only when the length changes. */
static neon_status_t aes_gcm_latch_tag(aes_gcm_context_t *context, uint32_t tag_code) {
    if (context->tag_code == tag_code) {
        return NEON_OK;
    }
    fx1_write32(context->base + AES_GCM_CFG, AES_GCM_CFG_GCM | AES_GCM_CFG_TAG(tag_code));
    const neon_status_t status = aes_gcm_command(context->base, AES_GCM_CTRL_KEY_NEW);
    context->tag_code = status == NEON_OK ? tag_code : AES_GCM_TAG_CODE_NONE;
    return status;
}

static void aes_gcm_set_message(aes_gcm_context_t *context, const uint8_t *iv, uint32_t aad_size_bytes,
                                uint32_t size_bytes) {
    const uintptr_t base = context->base;
    for (uint32_t i = 0U; i < NEON_AES_GCM_IV_BYTES / 4U; ++i) {
        fx1_write32(base + AES_GCM_IV + 4U * i, aes_gcm_load(&iv[4U * i], 4U));
    }
    fx1_write32(base + AES_GCM_AADLEN, aad_size_bytes);
    fx1_write32(base + AES_GCM_DATALEN, size_bytes);
}

/* CFG + start, then check that the engine accepted it (CTRL.start self-clears also on a refusal). */
static neon_status_t aes_gcm_start(neon_aes_gcm_handle_t *hgcm, aes_gcm_context_t *context, uint32_t cfg) {
    const uintptr_t base = context->base;
    const uint32_t path = context->config.data_path == NEON_AES_GCM_DATA_PIO ? AES_GCM_CFG_PIO : 0U;
    fx1_write32(base + AES_GCM_CFG, AES_GCM_CFG_GCM | path | cfg);
    fx1_write32(base + AES_GCM_IRQ_RAW, AES_GCM_IRQ_ALL);
    const uint32_t timeout_ms =
        context->config.timeout_ms != 0U ? context->config.timeout_ms : NEON_AES_GCM_DEFAULT_TIMEOUT_MS;
    context->deadline = fx1_mtime() + (uint64_t)timeout_ms * (FX1_MTIME_HZ / 1000U);
    neon_status_t status = aes_gcm_command(base, AES_GCM_CTRL_START);
    if (status != NEON_OK) {
        hgcm->last_error = NEON_AES_GCM_ERROR_TIMEOUT;
        return status;
    }
    const uint32_t code = fx1_read32(base + AES_GCM_ERR_CODE) & 0xFU;
    const uint32_t raw = fx1_read32(base + AES_GCM_IRQ_RAW);
    if (code != 0U || (raw & (AES_GCM_IRQ_CERR | AES_GCM_IRQ_LERR | AES_GCM_IRQ_PERR)) != 0U) {
        hgcm->last_error = code != 0U ? code : NEON_AES_GCM_ERROR_CONFIG;
        return NEON_ERROR;
    }
    return NEON_OK;
}

/* Wait until FIFOSTS.busy_bit (in_full or out_empty) is 0, until the pass deadline. */
static neon_status_t aes_gcm_wait_fifo(aes_gcm_context_t *context, uint32_t busy_bit) {
    const uintptr_t base = context->base;
    while ((fx1_read32(base + AES_GCM_FIFOSTS) & busy_bit) != 0U) {
        if (fx1_mtime() >= context->deadline) {
            return NEON_TIMEOUT;
        }
    }
    return NEON_OK;
}

/* Push ceil(size / 4) stream words (last one zero-padded). AXI: a full FIFO stalls the store; PIO: FIFOSTS. */
static neon_status_t aes_gcm_write(aes_gcm_context_t *context, const uint8_t *data, uint32_t size_bytes) {
    const uint32_t pio = context->config.data_path == NEON_AES_GCM_DATA_PIO;
    const uintptr_t target = pio ? context->base + AES_GCM_PIO_DIN : context->data + AES_GCM_WINDOW_IN;
    const uint32_t aligned = (((uintptr_t)data) & 3U) == 0U;
    for (uint32_t offset = 0U; offset < size_bytes; offset += 4U) {
        const uint32_t count = size_bytes - offset < 4U ? size_bytes - offset : 4U;
        const uint32_t word = (aligned && count == 4U) ? *(const uint32_t *)(const void *)&data[offset]
                                                       : aes_gcm_load(&data[offset], count);
        if (pio && aes_gcm_wait_fifo(context, AES_GCM_FIFO_IN_FULL) != NEON_OK) {
            return NEON_TIMEOUT;
        }
        fx1_write32(target, word);
    }
    return NEON_OK;
}

/* Read ceil(size / 4) output words. AXI: only after output has started (a load would wait without timeout). */
static neon_status_t aes_gcm_read(aes_gcm_context_t *context, uint8_t *data, uint32_t size_bytes) {
    const uint32_t pio = context->config.data_path == NEON_AES_GCM_DATA_PIO;
    const uintptr_t source = pio ? context->base + AES_GCM_PIO_DOUT : context->data + AES_GCM_WINDOW_OUT;
    const uint32_t aligned = (((uintptr_t)data) & 3U) == 0U;
    fx1_mb(); /* the chunk's input stores before the output loads */
    if (!pio && aes_gcm_wait_fifo(context, AES_GCM_FIFO_OUT_EMPTY) != NEON_OK) {
        return NEON_TIMEOUT;
    }
    for (uint32_t offset = 0U; offset < size_bytes; offset += 4U) {
        if (pio && aes_gcm_wait_fifo(context, AES_GCM_FIFO_OUT_EMPTY) != NEON_OK) {
            return NEON_TIMEOUT;
        }
        const uint32_t word = fx1_read32(source);
        const uint32_t count = size_bytes - offset < 4U ? size_bytes - offset : 4U;
        if (aligned && count == 4U) {
            *(uint32_t *)(void *)&data[offset] = word;
        } else {
            aes_gcm_store(&data[offset], word, count);
        }
    }
    return NEON_OK;
}

/* Payload with output: chunks of NEON_AES_GCM_AXI_CHUNK_BYTES, each written then read back completely. */
static neon_status_t aes_gcm_payload(aes_gcm_context_t *context, const uint8_t *input, uint8_t *output,
                                     uint32_t size_bytes) {
    for (uint32_t offset = 0U; offset < size_bytes; offset += NEON_AES_GCM_AXI_CHUNK_BYTES) {
        const uint32_t remaining = size_bytes - offset;
        const uint32_t chunk = remaining < NEON_AES_GCM_AXI_CHUNK_BYTES ? remaining : NEON_AES_GCM_AXI_CHUNK_BYTES;
        neon_status_t status = aes_gcm_write(context, &input[offset], chunk);
        if (status == NEON_OK) {
            status = aes_gcm_read(context, &output[offset], chunk);
        }
        if (status != NEON_OK) {
            return status;
        }
    }
    return NEON_OK;
}

/* End of a pass: IRQ_RAW.DONE or an error event (interrupt or polling); after an error, busy = 0. */
static neon_status_t aes_gcm_wait_done(neon_aes_gcm_handle_t *hgcm, aes_gcm_context_t *context, uint32_t *raw) {
    const uintptr_t base = context->base;
    const neon_aes_gcm_config_t *config = &context->config;
    const uint32_t mask = AES_GCM_IRQ_DONE | AES_GCM_IRQ_ERRORS;
    uint32_t use_irq = config->irq_arm != NULL && config->irq_wait != NULL;
    if (use_irq && config->irq_arm(config->irq_context) < 0) {
        use_irq = 0U;
    }
    if (use_irq) {
        fx1_write32(base + AES_GCM_IRQ_EN, mask);
    }
    neon_status_t status = NEON_TIMEOUT;
    for (;;) {
        *raw = fx1_read32(base + AES_GCM_IRQ_RAW);
        if ((*raw & mask) != 0U) {
            status = NEON_OK;
            break;
        }
        const uint64_t now = fx1_mtime();
        if (now >= context->deadline) {
            break;
        }
        if (use_irq) {
            const uint32_t left_us = (uint32_t)((context->deadline - now) / (FX1_MTIME_HZ / 1000000U)) + 1U;
            if (config->irq_wait(config->irq_context, left_us) < 0) {
                use_irq = 0U;
            } else {
                fx1_write32(base + AES_GCM_IRQ_EN, mask); /* re-arm after a stale wake-up */
            }
        } else if (config->yield_callback != NULL) {
            config->yield_callback(config->yield_context, 0U);
        }
    }
    fx1_write32(base + AES_GCM_IRQ_EN, 0U);
    if (status != NEON_OK) {
        hgcm->last_error = NEON_AES_GCM_ERROR_TIMEOUT;
        return status;
    }
    if ((*raw & AES_GCM_IRQ_ERRORS) != 0U) {
        for (uint32_t poll = 0U; poll < AES_GCM_CTRL_POLL_BUDGET; ++poll) {
            if ((fx1_read32(base + AES_GCM_STS) & AES_GCM_STS_BUSY) == 0U) {
                break;
            }
        }
        const uint32_t code = fx1_read32(base + AES_GCM_ERR_CODE) & 0xFU;
        hgcm->last_error = code != 0U ? code : NEON_AES_GCM_ERROR_PROTOCOL;
        return NEON_ERROR;
    }
    return NEON_OK;
}

static neon_status_t aes_gcm_check_args(neon_aes_gcm_handle_t *hgcm, const uint8_t *iv, const uint8_t *aad,
                                        uint32_t aad_size_bytes, const void *input, const void *output,
                                        uint32_t size_bytes, const void *tag, uint32_t tag_size_bytes) {
    if (aes_gcm_context(hgcm) == NULL || iv == NULL || tag == NULL || (aad == NULL && aad_size_bytes != 0U) ||
        ((input == NULL || output == NULL) && size_bytes != 0U) || tag_size_bytes < NEON_AES_GCM_TAG_MIN_BYTES ||
        tag_size_bytes > NEON_AES_GCM_TAG_MAX_BYTES) {
        return NEON_INVALID_PARAM;
    }
    if (hgcm->state != NEON_AES_GCM_STATE_READY) {
        return NEON_BUSY;
    }
    if (hgcm->key_loaded == 0U) {
        hgcm->last_error = NEON_AES_GCM_ERROR_NO_KEY;
        return NEON_ERROR;
    }
    return NEON_OK;
}
