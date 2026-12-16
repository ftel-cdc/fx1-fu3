/**
 * @file neon_sha.c
 * @brief Implementation for the hash accelerator.
 * @details
 * * Backend SHA FX1: VLSIT SHA2/SHA3 hash IP m_vlsit_sha_top (019_SHA2_SHA3_Hash, CSR spec/csr/sha_regs.json)
 * as built in the FPGA camera Profile 1 (fx1_v2_fpga m_fpt_fx1_profile1_sha256.sv: SHA-256, 1 context,
 * 32-bit AXI window, no DMA, input FIFO 64 words, output FIFO 32 words, 66 cycles per 64-byte block).
 *
 * CSR (APB, whole-word accesses only):
 *   0x000 CAP0: alg[11:0] (bit per algorithm), ctxn[20:16], axiw[25:24] (0 = 32-bit), rev[31:28]
 *   0x008 CTRL: en[0], algo[11:8], ctxsel[20:16]
 *   0x00C CMD:  init[0], final[1], abort[2], srst[3] (the bit self-clears when the command is taken, also when
 *               it is rejected: check STS.cstate and IRQ_RAW.cfg)
 *   0x010 LEN:  tail[7:0] = valid bytes of the last word, 0 = 4 (read by final)
 *   0x060 STS:  busy[0], idle[1], ready[2], cstate[11:8] (0 free, 1 absorbing, 2 finalizing, 3 digest ready)
 *   0x064 LVL:  inlvl[15:0], outlvl[31:16] (words)       0x06C BYTE: bytes absorbed (low 32 bits)
 *   0x074 ERR:  ctx, kind[11:8], counters             0x0C0 IRQ_RAW / 0x0C4 IRQ_EN / 0x0CC IRQ_STS:
 *               cdone[0] (context 0), ovf 16, udf 17, axi 18, cfg 19, flt 20, ent 21, tmo 22, len 23 (W1C)
 * Data window (AXI, FX1_FPGA_SHA_DATA_BASE): offset bit 11 = 0 message input FIFO (write-only), bit 11 = 1
 * digest output FIFO (read-only); the offset inside each half is ignored. Message byte i is in byte lane
 * i % 4 (a little-endian load of 4 message bytes); digest byte 4k + j is lane j of output word k. A write while
 * the context is not absorbing, a read of the input half, or a byte/half access gets SLVERR. Reading the
 * output before the digest is there returns 0 (udf): the driver waits for LVL.outlvl. The data window and the
 * CSR are different bus targets: before final the driver waits until BYTE counts every written word.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "sha/neon_sha.h"
#include <stddef.h>

#include "fx1_fw.h"

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define SHA_HANDLE_MAGIC 0x53484132UL /* "SHA2": set by init, cleared by deinit. */

#define SHA_CAP0 0x000U
#define SHA_CTRL 0x008U
#define SHA_CMD 0x00CU
#define SHA_LEN 0x010U
#define SHA_STS 0x060U
#define SHA_LVL 0x064U
#define SHA_BYTE 0x06CU
#define SHA_ERR 0x074U
#define SHA_IRQ_RAW 0x0C0U
#define SHA_IRQ_EN 0x0C4U
#define SHA_IRQ_STS 0x0CCU
#define SHA_DATA_IN 0x000U
#define SHA_DATA_OUT 0x800U

#define SHA_CAP0_ALG_MASK 0x00000FFFUL
#define SHA_CAP0_AXIW(cap) (((uint32_t)(cap) >> 24U) & 0x3U)
#define SHA_CTRL_EN 1UL
#define SHA_CTRL_ALGO(code) ((uint32_t)(code) << 8U)
#define SHA_CMD_INIT (1UL << 0)
#define SHA_CMD_FINAL (1UL << 1)
#define SHA_CMD_ABORT (1UL << 2)
#define SHA_CMD_SRST (1UL << 3)
#define SHA_STS_CSTATE(sts) (((uint32_t)(sts) >> 8U) & 0xFU)
#define SHA_CSTATE_FREE 0U
#define SHA_CSTATE_ABSORBING 1U
#define SHA_LVL_OUT(lvl) ((uint32_t)(lvl) >> 16U)
#define SHA_IRQ_CDONE0 (1UL << 0)
#define SHA_IRQ_CFG (1UL << 19)
#define SHA_IRQ_ERRORS 0x000F0000UL /* ovf, udf, axi, cfg */
#define SHA_IRQ_ALL 0x00FFFFFFUL

/* CSR polls for a command bit to self-clear (a few engine cycles). */
#define SHA_CMD_POLL_BUDGET 10000U
/* BYTE polls until the last written words are counted (bus ordering between data window and CSR). */
#define SHA_BYTE_POLL_BUDGET 10000U
#define SHA_US_PER_MS 1000U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/** Backend state of one engine and its open message. */
typedef struct {
    neon_sha_handle_t *owner; /* Handle that owns the instance, NULL when free. */
    uintptr_t base;           /* CSR base, 0 when the platform has no engine. */
    uintptr_t data;           /* Data window base. */
    neon_sha_config_t config;
    uint32_t digest_words;    /* Output words of the open message. */
    uint32_t words;           /* Words written since start (mod 2^32, compared with BYTE / 4). */
    uint32_t pending;         /* Bytes of an unfinished word, low lanes first. */
    uint32_t pending_bytes;   /* 0..3 */
} sha_context_t;

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static sha_context_t sha_contexts[NEON_SHA_INSTANCE_COUNT] = {
#if defined(FX1_FPGA_SHA_CSR_BASE) && defined(FX1_FPGA_SHA_DATA_BASE)
    {NULL, (uintptr_t)FX1_FPGA_SHA_CSR_BASE, (uintptr_t)FX1_FPGA_SHA_DATA_BASE, {0U, NULL, NULL, NULL, NULL, NULL},
     0U, 0U, 0U, 0U},
#else
    {NULL, 0U, 0U, {0U, NULL, NULL, NULL, NULL, NULL}, 0U, 0U, 0U, 0U},
#endif
};

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static sha_context_t *sha_context(const neon_sha_handle_t *hsha);
static uint32_t sha_capability_bit(neon_sha_algorithm_t algorithm);
static neon_status_t sha_command(uintptr_t base, uint32_t command);
static neon_status_t sha_drop(sha_context_t *context);
static neon_status_t sha_wait_digest(neon_sha_handle_t *hsha, sha_context_t *context);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/

/** @copydoc neon_sha_init */
neon_status_t neon_sha_init(neon_sha_handle_t *hsha, neon_sha_t instance) {
    if (hsha == NULL || (uint32_t)instance >= NEON_SHA_INSTANCE_COUNT) {
        return NEON_INVALID_PARAM;
    }
    sha_context_t *context = &sha_contexts[instance];
    if (context->base == 0U) {
        return NEON_NOT_SUPPORTED;
    }
    if (context->owner != NULL) {
        return NEON_BUSY;
    }
    const uintptr_t base = context->base;
    const uint32_t cap0 = fx1_read32(base + SHA_CAP0);
    if ((cap0 & SHA_CAP0_ALG_MASK) == 0U || SHA_CAP0_AXIW(cap0) != 0U) {
        return NEON_NOT_SUPPORTED; /* nothing built, or not the 32-bit data window the driver writes */
    }
    fx1_write32(base + SHA_IRQ_EN, 0U);
    fx1_write32(base + SHA_CTRL, SHA_CTRL_ALGO(NEON_SHA_ALGORITHM_SHA256) | SHA_CTRL_EN);
    if (sha_command(base, SHA_CMD_SRST) != NEON_OK) {
        return NEON_TIMEOUT;
    }
    fx1_write32(base + SHA_IRQ_RAW, SHA_IRQ_ALL);
    context->owner = hsha;
    context->config = (neon_sha_config_t){0U, NULL, NULL, NULL, NULL, NULL};
    context->words = 0U;
    context->pending = 0U;
    context->pending_bytes = 0U;
    hsha->instance = instance;
    hsha->last_error = 0U;
    hsha->interrupts = 0U;
    hsha->private_context = SHA_HANDLE_MAGIC;
    hsha->state = NEON_SHA_STATE_READY;
    return NEON_OK;
}

/** @copydoc neon_sha_deinit */
neon_status_t neon_sha_deinit(neon_sha_handle_t *hsha) {
    sha_context_t *context = sha_context(hsha);
    if (context == NULL) {
        return NEON_INVALID_PARAM;
    }
    const uintptr_t base = context->base;
    fx1_write32(base + SHA_IRQ_EN, 0U);
    (void)sha_command(base, SHA_CMD_SRST);
    fx1_write32(base + SHA_CTRL, SHA_CTRL_ALGO(NEON_SHA_ALGORITHM_SHA256));
    fx1_write32(base + SHA_IRQ_RAW, SHA_IRQ_ALL);
    context->pending = 0U;
    hsha->state = NEON_SHA_STATE_RESET;
    hsha->private_context = 0U;
    context->owner = NULL;
    return NEON_OK;
}

/** @copydoc neon_sha_set_config */
neon_status_t neon_sha_set_config(neon_sha_handle_t *hsha, const neon_sha_config_t *config) {
    sha_context_t *context = sha_context(hsha);
    if (context == NULL || config == NULL || ((config->irq_arm == NULL) != (config->irq_wait == NULL)) ||
        config->timeout_ms > 0xFFFFFFFFUL / SHA_US_PER_MS) {
        return NEON_INVALID_PARAM;
    }
    if (hsha->state != NEON_SHA_STATE_READY) {
        return NEON_BUSY;
    }
    context->config = *config;
    return NEON_OK;
}

/** @copydoc neon_sha_get_digest_size */
uint32_t neon_sha_get_digest_size(neon_sha_algorithm_t algorithm) {
    switch (algorithm) {
        case NEON_SHA_ALGORITHM_SHA224:
        case NEON_SHA_ALGORITHM_SHA512_224:
        case NEON_SHA_ALGORITHM_SHA3_224:
            return 28U;
        case NEON_SHA_ALGORITHM_SHA256:
        case NEON_SHA_ALGORITHM_SHA512_256:
        case NEON_SHA_ALGORITHM_SHA3_256:
            return 32U;
        case NEON_SHA_ALGORITHM_SHA384:
        case NEON_SHA_ALGORITHM_SHA3_384:
            return 48U;
        case NEON_SHA_ALGORITHM_SHA512:
        case NEON_SHA_ALGORITHM_SHA3_512:
            return 64U;
        default:
            return 0U;
    }
}

/** @copydoc neon_sha_start */
neon_status_t neon_sha_start(neon_sha_handle_t *hsha, neon_sha_algorithm_t algorithm) {
    sha_context_t *context = sha_context(hsha);
    const uint32_t capability = sha_capability_bit(algorithm);
    if (context == NULL || capability == 0U) {
        return NEON_INVALID_PARAM;
    }
    if (hsha->state != NEON_SHA_STATE_READY) {
        return NEON_BUSY;
    }
    const uintptr_t base = context->base;
    if ((fx1_read32(base + SHA_CAP0) & capability) == 0U) {
        return NEON_NOT_SUPPORTED;
    }
    hsha->state = NEON_SHA_STATE_BUSY;
    neon_status_t status = NEON_OK;
    if (SHA_STS_CSTATE(fx1_read32(base + SHA_STS)) != SHA_CSTATE_FREE) {
        status = sha_drop(context); /* left over by an earlier failure */
    }
    if (status == NEON_OK) {
        fx1_write32(base + SHA_IRQ_RAW, SHA_IRQ_ERRORS | SHA_IRQ_CDONE0);
        fx1_write32(base + SHA_CTRL, SHA_CTRL_ALGO(algorithm) | SHA_CTRL_EN);
        status = sha_command(base, SHA_CMD_INIT);
    }
    if (status == NEON_OK && (SHA_STS_CSTATE(fx1_read32(base + SHA_STS)) != SHA_CSTATE_ABSORBING ||
                              (fx1_read32(base + SHA_IRQ_RAW) & SHA_IRQ_CFG) != 0U)) {
        hsha->last_error = fx1_read32(base + SHA_IRQ_RAW) & SHA_IRQ_ERRORS;
        status = NEON_ERROR;
    }
    if (status != NEON_OK) {
        hsha->state = NEON_SHA_STATE_READY;
        return status;
    }
    context->digest_words = neon_sha_get_digest_size(algorithm) / 4U;
    context->words = 0U;
    context->pending = 0U;
    context->pending_bytes = 0U;
    hsha->last_error = 0U;
    hsha->state = NEON_SHA_STATE_ACTIVE;
    return NEON_OK;
}

/** @copydoc neon_sha_update */
neon_status_t neon_sha_update(neon_sha_handle_t *hsha, const uint8_t *data, uint32_t size_bytes) {
    sha_context_t *context = sha_context(hsha);
    if (context == NULL || (data == NULL && size_bytes != 0U)) {
        return NEON_INVALID_PARAM;
    }
    if (hsha->state != NEON_SHA_STATE_ACTIVE) {
        return NEON_ERROR;
    }
    if (size_bytes == 0U) {
        return NEON_OK;
    }
    const uintptr_t window = context->data + SHA_DATA_IN;
    uint32_t index = 0U;
    /* Complete an unfinished word first. */
    while (context->pending_bytes != 0U && index < size_bytes) {
        context->pending |= (uint32_t)data[index++] << (8U * context->pending_bytes);
        if (++context->pending_bytes == 4U) {
            fx1_write32(window, context->pending);
            ++context->words;
            context->pending = 0U;
            context->pending_bytes = 0U;
        }
    }
    const uint32_t words = (size_bytes - index) / 4U;
    if ((((uintptr_t)&data[index]) & 3U) == 0U) {
        const uint32_t *source = (const uint32_t *)(const void *)&data[index];
        for (uint32_t i = 0U; i < words; ++i) {
            fx1_write32(window, source[i]);
        }
    } else {
        for (uint32_t i = 0U; i < words; ++i) {
            const uint8_t *bytes = &data[index + 4U * i];
            fx1_write32(window, (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8U) | ((uint32_t)bytes[2] << 16U) |
                                    ((uint32_t)bytes[3] << 24U));
        }
    }
    context->words += words;
    index += 4U * words;
    while (index < size_bytes) {
        context->pending |= (uint32_t)data[index++] << (8U * context->pending_bytes);
        ++context->pending_bytes;
    }
    return NEON_OK;
}

/** @copydoc neon_sha_finish */
neon_status_t neon_sha_finish(neon_sha_handle_t *hsha, uint8_t *digest, uint32_t digest_size_bytes) {
    sha_context_t *context = sha_context(hsha);
    if (context == NULL || digest == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (hsha->state != NEON_SHA_STATE_ACTIVE) {
        return NEON_ERROR;
    }
    if (digest_size_bytes < 4U * context->digest_words) {
        return NEON_INVALID_PARAM; /* the message stays open */
    }
    hsha->state = NEON_SHA_STATE_BUSY;
    const uintptr_t base = context->base;
    const uint32_t tail = context->pending_bytes;
    if (tail != 0U) {
        fx1_write32(context->data + SHA_DATA_IN, context->pending); /* upper lanes zero, ignored by the engine */
        ++context->words;
        context->pending = 0U;
        context->pending_bytes = 0U;
    }
    neon_status_t status = NEON_TIMEOUT;
    for (uint32_t poll = 0U; poll < SHA_BYTE_POLL_BUDGET; ++poll) {
        if (fx1_read32(base + SHA_BYTE) == 4U * context->words) {
            status = NEON_OK;
            break;
        }
    }
    if (status == NEON_OK) {
        fx1_write32(base + SHA_LEN, tail);
        status = sha_command(base, SHA_CMD_FINAL);
    }
    if (status == NEON_OK && (fx1_read32(base + SHA_IRQ_RAW) & SHA_IRQ_CFG) != 0U) {
        hsha->last_error = SHA_IRQ_CFG;
        status = NEON_ERROR;
    }
    if (status == NEON_OK) {
        status = sha_wait_digest(hsha, context);
    }
    if (status == NEON_OK) {
        for (uint32_t i = 0U; i < context->digest_words; ++i) {
            const uint32_t word = fx1_read32(context->data + SHA_DATA_OUT);
            digest[4U * i] = (uint8_t)word;
            digest[4U * i + 1U] = (uint8_t)(word >> 8U);
            digest[4U * i + 2U] = (uint8_t)(word >> 16U);
            digest[4U * i + 3U] = (uint8_t)(word >> 24U);
        }
        const uint32_t errors = fx1_read32(base + SHA_IRQ_RAW) & SHA_IRQ_ERRORS;
        if (errors != 0U) {
            hsha->last_error = errors;
            status = NEON_ERROR;
        }
        fx1_write32(base + SHA_IRQ_RAW, SHA_IRQ_ERRORS | SHA_IRQ_CDONE0);
    }
    if (status != NEON_OK) {
        if (hsha->last_error == 0U) {
            hsha->last_error = fx1_read32(base + SHA_ERR);
        }
        (void)sha_drop(context);
    }
    hsha->state = NEON_SHA_STATE_READY;
    return status;
}

/** @copydoc neon_sha_abort */
neon_status_t neon_sha_abort(neon_sha_handle_t *hsha) {
    sha_context_t *context = sha_context(hsha);
    if (context == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (hsha->state == NEON_SHA_STATE_BUSY) {
        return NEON_BUSY;
    }
    const neon_status_t status = sha_drop(context);
    hsha->state = NEON_SHA_STATE_READY;
    return status;
}

/** @copydoc neon_sha_compute */
neon_status_t neon_sha_compute(neon_sha_handle_t *hsha, neon_sha_algorithm_t algorithm, const uint8_t *data,
                               uint32_t size_bytes, uint8_t *digest, uint32_t digest_size_bytes) {
    if (digest == NULL || digest_size_bytes < neon_sha_get_digest_size(algorithm) ||
        (data == NULL && size_bytes != 0U)) {
        return NEON_INVALID_PARAM;
    }
    neon_status_t status = neon_sha_start(hsha, algorithm);
    if (status == NEON_OK) {
        status = neon_sha_update(hsha, data, size_bytes);
    }
    if (status == NEON_OK) {
        status = neon_sha_finish(hsha, digest, digest_size_bytes);
    } else if (neon_sha_get_state(hsha) == NEON_SHA_STATE_ACTIVE) {
        (void)neon_sha_abort(hsha);
    }
    return status;
}

/** @copydoc neon_sha_irq_handler */
uint32_t neon_sha_irq_handler(neon_sha_handle_t *hsha) {
    sha_context_t *context = sha_context(hsha);
    if (context == NULL) {
        return 0U;
    }
    const uint32_t pending = fx1_read32(context->base + SHA_IRQ_STS);
    /* Mask, do not acknowledge: IRQ_RAW stays for the waiting task. */
    fx1_write32(context->base + SHA_IRQ_EN, 0U);
    if (pending == 0U) {
        return 0U;
    }
    hsha->interrupts = hsha->interrupts + 1U;
    return 1U;
}

/** @copydoc neon_sha_get_state */
neon_sha_state_t neon_sha_get_state(const neon_sha_handle_t *hsha) {
    return sha_context(hsha) != NULL ? hsha->state : NEON_SHA_STATE_RESET;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* Context of an initialized handle, NULL otherwise. */
static sha_context_t *sha_context(const neon_sha_handle_t *hsha) {
    if (hsha == NULL || hsha->private_context != SHA_HANDLE_MAGIC ||
        (uint32_t)hsha->instance >= NEON_SHA_INSTANCE_COUNT) {
        return NULL;
    }
    sha_context_t *context = &sha_contexts[hsha->instance];
    return context->owner == hsha ? context : NULL;
}

/* CAP0.alg bit of an algorithm: codes 0..5 are bits 0..5, codes 8..11 bits 6..9; 0 for an unknown value. */
static uint32_t sha_capability_bit(neon_sha_algorithm_t algorithm) {
    const uint32_t code = (uint32_t)algorithm;
    if (neon_sha_get_digest_size(algorithm) == 0U) {
        return 0U;
    }
    return code <= 5U ? (1UL << code) : (1UL << (code - 2U));
}

/* Write one CMD bit and wait until the engine has taken it (the bit self-clears). */
static neon_status_t sha_command(uintptr_t base, uint32_t command) {
    fx1_write32(base + SHA_CMD, command);
    for (uint32_t poll = 0U; poll < SHA_CMD_POLL_BUDGET; ++poll) {
        if (fx1_read32(base + SHA_CMD) == 0U) {
            return NEON_OK;
        }
    }
    return NEON_TIMEOUT;
}

/* Drop the message of the context (abort), soft reset if the abort is not taken. */
static neon_status_t sha_drop(sha_context_t *context) {
    const uintptr_t base = context->base;
    fx1_write32(base + SHA_IRQ_EN, 0U);
    context->pending = 0U;
    context->pending_bytes = 0U;
    neon_status_t status = sha_command(base, SHA_CMD_ABORT);
    if (status != NEON_OK || SHA_STS_CSTATE(fx1_read32(base + SHA_STS)) != SHA_CSTATE_FREE) {
        status = sha_command(base, SHA_CMD_SRST);
    }
    fx1_write32(base + SHA_IRQ_RAW, SHA_IRQ_ALL);
    return status;
}

/* After final: IRQ_RAW.cdone (interrupt or polling), then the whole digest in the output FIFO. */
static neon_status_t sha_wait_digest(neon_sha_handle_t *hsha, sha_context_t *context) {
    const uintptr_t base = context->base;
    const neon_sha_config_t *config = &context->config;
    const uint32_t timeout_ms = config->timeout_ms != 0U ? config->timeout_ms : NEON_SHA_DEFAULT_TIMEOUT_MS;
    const uint64_t ticks = (uint64_t)timeout_ms * (FX1_MTIME_HZ / 1000U);
    uint32_t use_irq = config->irq_arm != NULL && config->irq_wait != NULL;
    if (use_irq && config->irq_arm(config->irq_context) < 0) {
        use_irq = 0U;
    }
    const uint32_t irq_mask = SHA_IRQ_CDONE0 | SHA_IRQ_ERRORS;
    if (use_irq) {
        fx1_write32(base + SHA_IRQ_EN, irq_mask);
    }
    const uint64_t start = fx1_mtime();
    neon_status_t status = NEON_TIMEOUT;
    for (;;) {
        const uint32_t raw = fx1_read32(base + SHA_IRQ_RAW);
        if ((raw & SHA_IRQ_CDONE0) != 0U &&
            SHA_LVL_OUT(fx1_read32(base + SHA_LVL)) >= context->digest_words) {
            status = NEON_OK;
            break;
        }
        if ((raw & SHA_IRQ_ERRORS) != 0U) {
            hsha->last_error = raw & SHA_IRQ_ERRORS;
            status = NEON_ERROR;
            break;
        }
        const uint64_t elapsed = fx1_mtime() - start;
        if (elapsed >= ticks) {
            break;
        }
        if (use_irq && (raw & SHA_IRQ_CDONE0) == 0U) {
            const uint32_t left_us = (uint32_t)((ticks - elapsed) / (FX1_MTIME_HZ / 1000000U)) + 1U;
            if (config->irq_wait(config->irq_context, left_us) < 0) {
                use_irq = 0U;
            } else {
                fx1_write32(base + SHA_IRQ_EN, irq_mask); /* re-arm after a stale wake-up */
            }
        } else if (!use_irq && config->yield_callback != NULL) {
            config->yield_callback(config->yield_context, 0U);
        }
    }
    fx1_write32(base + SHA_IRQ_EN, 0U);
    return status;
}
