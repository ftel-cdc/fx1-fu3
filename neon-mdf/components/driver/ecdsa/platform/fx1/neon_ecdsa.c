/**
 * @file neon_ecdsa.c
 * @brief Implementation for the ECDSA accelerator.
 * @details
 * * Backend ECDSA FX1: VLSIT digital signature IP m_vlsit_dsig_top (028_Digital_Signature, CSR
 * spec/csr/dsig_regs.json, VERSION 0x00010000) built for P-256 in the FPGA camera Profile 1 (fx1_v2_fpga
 * camera_bringup/rtl/m_fpt_fx1_profile1_ecdsa_p256.sv: OP_SIGN = OP_VRFY = P-256, no key generation, no
 * key agreement, PREHASH form only, deterministic nonce, APB buffer window, key registers, async CSR bridge
 * to the 50 MHz engine clock).
 *
 * Registers used (whole-word accesses only; a byte/half write or PPROT[1] = 1 gets PSLVERR):
 *   0x00 VERSION  0x04 CAP_ALG  0x0C CAP_SIGN  0x10 CAP_VRFY  (bit 5 = P-256)
 *   0x40 CTRL.en  0x44 ALG_EN (bit 5)  0x50 OP: alg[3:0] = 5 (ECDSA), op[9:8] = 1 sign / 2 verify,
 *   form[13:12] = 1 prehash, hash[26:24] = 0 SHA-256
 *   0x58 LEN_MSG (32)  0x60 OFF_MSG  0x64 OFF_SIG  0x68 OFF_PK  0x6C OFF_RES (byte offsets in the buffer)
 *   0x70 CMD: start[0], abort[1], clr[2] (self-clearing)
 *   0x74 STS: busy[0], resvld[8], sigok[9]   0x78 ERR (W1C)   0x7C IRQ_RAW: done[0] err[1] sec[2] (W1C)
 *   0x80 IRQ_EN   0x90 WIN_ADDR (+4 after every WIN_WR/WIN_RD)   0x94 WIN_WR   0x98 WIN_RD
 *   0x100 KEY_0..KEY_7 (write-only; wiped by the engine after every operation)
 * Packing: buffer byte A is bits [8 * (A % 4) + 7 : 8 * (A % 4)] of window word A / 4; integers are
 * big-endian byte strings, so window/key word i = bytes 4i..4i+3 loaded little-endian.
 *
 * Every operation ends in the engine's CLEAR state (busy until done), which wipes the key registers; the
 * driver clears the previous result (CMD.clr), waits for idle, then writes the buffer and the key and starts.
 * Completion: IRQ_RAW.done (or .err), then STS.busy = 0 (the window reads 0 while busy). An abort raises no
 * event: the driver polls busy after it. Verify reports an invalid key/signature as sigok = 0 without error.
 *
 * Input kind (what e is for the 32-byte block at OFF_MSG; the wrapper builds the prehash form only, PARA_EN_PURE 0,
 * PARA_EN_PREHASH 1, and the controller requires LEN_MSG = 32):
 *   - fx1-ip digital_signature 589d6be (= 028_Digital_Signature 675a965), PDIs profile1_crypto_1512 and _1712: the EC
 *     engine has no form input and the ECDSA ROM programs run HGO over the message area, e = SHA-256(block)
 *     (NEON_ECDSA_INPUT_MESSAGE; board KAT 2026-12-16 and 2026-12-17).
 *   - digital_signature dev 14674c6 "bypass internal hash in ECDSA mode" (PDI profile1_1812): the form reaches the EC
 *     engine; for ECDSA (curves 2..5) in the prehash form an HGO over the message without a head reads the LEN_MSG
 *     bytes at OFF_MSG straight from the buffer as the digest, for e and for the RFC 6979 h1, so e = block
 *     (NEON_ECDSA_INPUT_DIGEST); the controller now rejects ECDSA sign/verify in any other form (ERR.OPUNS).
 * VERSION is 0x00010000 for both. CONFIG_NEON_MDF_DRIVER_ECDSA_INPUT_AUTO (default) signs the RFC 6979 A.2.5 vector
 * once in neon_ecdsa_init() and keeps the kind whose known answer matches; _DIGEST/_MESSAGE fix it at build time.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "ecdsa/neon_ecdsa.h"
#include <stddef.h>

#include "fx1_fw.h"
#include "neon_config.h"

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define ECDSA_HANDLE_MAGIC 0x45434453UL /* "ECDS": set by init, cleared by deinit. */
/* Input kind of the build; with auto detection the conservative one until an init measured it. */
#if defined(CONFIG_NEON_MDF_DRIVER_ECDSA_INPUT_DIGEST)
#define ECDSA_INPUT_KIND NEON_ECDSA_INPUT_DIGEST
#else
#define ECDSA_INPUT_KIND NEON_ECDSA_INPUT_MESSAGE
#endif

#define ECDSA_VERSION 0x00U
#define ECDSA_CAP_ALG 0x04U
#define ECDSA_CAP_SIGN 0x0CU
#define ECDSA_CAP_VRFY 0x10U
#define ECDSA_CTRL 0x40U
#define ECDSA_ALG_EN 0x44U
#define ECDSA_OP 0x50U
#define ECDSA_LEN_MSG 0x58U
#define ECDSA_OFF_MSG 0x60U
#define ECDSA_OFF_SIG 0x64U
#define ECDSA_OFF_PK 0x68U
#define ECDSA_OFF_RES 0x6CU
#define ECDSA_CMD 0x70U
#define ECDSA_STS 0x74U
#define ECDSA_ERR 0x78U
#define ECDSA_IRQ_RAW 0x7CU
#define ECDSA_IRQ_EN 0x80U
#define ECDSA_IRQ_STS 0x88U
#define ECDSA_WIN_ADDR 0x90U
#define ECDSA_WIN_WR 0x94U
#define ECDSA_WIN_RD 0x98U
#define ECDSA_KEY 0x100U

#define ECDSA_VERSION_MAJOR(version) ((uint32_t)(version) >> 16U)
#define ECDSA_ALG_P256 (1UL << 5)
#define ECDSA_CTRL_EN 1UL
#define ECDSA_OP_P256_SIGN 0x00001105UL   /* alg 5, op 1, form 1 (prehash), hash 0 (SHA-256) */
#define ECDSA_OP_P256_VERIFY 0x00001205UL /* alg 5, op 2, form 1 (prehash), hash 0 (SHA-256) */
#define ECDSA_CMD_START (1UL << 0)
#define ECDSA_CMD_ABORT (1UL << 1)
#define ECDSA_CMD_CLR (1UL << 2)
#define ECDSA_STS_BUSY (1UL << 0)
#define ECDSA_STS_RESVLD (1UL << 8)
#define ECDSA_STS_SIGOK (1UL << 9)
#define ECDSA_ERR_ALL 0x00000FFFUL
#define ECDSA_IRQ_DONE (1UL << 0)
#define ECDSA_IRQ_ERR (1UL << 1)
#define ECDSA_IRQ_ALL 0x7UL

/* Buffer layout (byte offsets in the 1 KiB buffer): input, signature, public key, result. Verify writes
 * input || r || s || X || Y as one sequential window burst. */
#define ECDSA_BUF_MSG 0x00U
#define ECDSA_BUF_SIG 0x20U
#define ECDSA_BUF_PK 0x60U
#define ECDSA_BUF_RES 0xA0U

/* Status polls while waiting for idle after clr/abort (the CLEAR state takes a few engine cycles). */
#define ECDSA_IDLE_POLL_BUDGET 100000U
#define ECDSA_US_PER_MS 1000U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/** Backend state of one engine. */
typedef struct {
    neon_ecdsa_handle_t *owner;     /* Handle that owns the instance, NULL when free. */
    uintptr_t base;                 /* CSR base, 0 when the platform has no engine. */
    neon_ecdsa_config_t config;     /* Wait strategy of the owner. */
    neon_ecdsa_input_t input_kind;  /* What the engine signs; kept after deinit. */
} ecdsa_context_t;

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static ecdsa_context_t ecdsa_contexts[NEON_ECDSA_INSTANCE_COUNT] = {
#if defined(FX1_FPGA_ECDSA_CSR_BASE)
    {NULL, (uintptr_t)FX1_FPGA_ECDSA_CSR_BASE, {0U, NULL, NULL, NULL, NULL, NULL}, ECDSA_INPUT_KIND},
#else
    {NULL, 0U, {0U, NULL, NULL, NULL, NULL, NULL}, ECDSA_INPUT_KIND},
#endif
};

#if defined(CONFIG_NEON_MDF_DRIVER_ECDSA_INPUT_AUTO)
/* Input-kind probe: RFC 6979 A.2.5 private key and input block SHA-256("sample"). */
static const uint8_t ecdsa_probe_key[NEON_ECDSA_P256_BYTES] = {
    0xC9U, 0xAFU, 0xA9U, 0xD8U, 0x45U, 0xBAU, 0x75U, 0x16U, 0x6BU, 0x5CU, 0x21U, 0x57U, 0x67U, 0xB1U, 0xD6U, 0x93U,
    0x4EU, 0x50U, 0xC3U, 0xDBU, 0x36U, 0xE8U, 0x9BU, 0x12U, 0x7BU, 0x8AU, 0x62U, 0x2BU, 0x12U, 0x0FU, 0x67U, 0x21U,
};
static const uint8_t ecdsa_probe_input[NEON_ECDSA_P256_INPUT_BYTES] = {
    0xAFU, 0x2BU, 0xDBU, 0xE1U, 0xAAU, 0x9BU, 0x6EU, 0xC1U, 0xE2U, 0xADU, 0xE1U, 0xD6U, 0x94U, 0xF4U, 0x1FU, 0xC7U,
    0x1AU, 0x83U, 0x1DU, 0x02U, 0x68U, 0xE9U, 0x89U, 0x15U, 0x62U, 0x11U, 0x3DU, 0x8AU, 0x62U, 0xADU, 0xD1U, 0xBFU,
};
/* r || s with e = input: the RFC 6979 A.2.5 answer for "sample" with SHA-256. */
static const uint8_t ecdsa_probe_digest_rs[NEON_ECDSA_P256_SIGNATURE_BYTES] = {
    0xEFU, 0xD4U, 0x8BU, 0x2AU, 0xACU, 0xB6U, 0xA8U, 0xFDU, 0x11U, 0x40U, 0xDDU, 0x9CU, 0xD4U, 0x5EU, 0x81U, 0xD6U,
    0x9DU, 0x2CU, 0x87U, 0x7BU, 0x56U, 0xAAU, 0xF9U, 0x91U, 0xC3U, 0x4DU, 0x0EU, 0xA8U, 0x4EU, 0xAFU, 0x37U, 0x16U,
    0xF7U, 0xCBU, 0x1CU, 0x94U, 0x2DU, 0x65U, 0x7CU, 0x41U, 0xD4U, 0x36U, 0xC7U, 0xA1U, 0xB6U, 0xE2U, 0x9FU, 0x65U,
    0xF3U, 0xE9U, 0x00U, 0xDBU, 0xB9U, 0xAFU, 0xF4U, 0x06U, 0x4DU, 0xC4U, 0xABU, 0x2FU, 0x84U, 0x3AU, 0xCDU, 0xA8U,
};
/* r || s with e = SHA-256(input) (host deterministic ECDSA; board answer of PDI 1512 and 1712). */
static const uint8_t ecdsa_probe_message_rs[NEON_ECDSA_P256_SIGNATURE_BYTES] = {
    0x44U, 0xBEU, 0xFEU, 0x56U, 0xCAU, 0x0DU, 0x17U, 0xDEU, 0xD1U, 0x9BU, 0xA8U, 0xDCU, 0x1FU, 0x0AU, 0xF3U, 0x2AU,
    0xB3U, 0x43U, 0xB7U, 0x5DU, 0xF0U, 0x2EU, 0xB3U, 0x8FU, 0x79U, 0xEEU, 0xD2U, 0x18U, 0x2BU, 0xD9U, 0x68U, 0xD6U,
    0xD6U, 0xB9U, 0xD0U, 0x3DU, 0x93U, 0xF6U, 0xC3U, 0x14U, 0xFAU, 0x40U, 0x1FU, 0x5CU, 0xA9U, 0x5BU, 0xF1U, 0xBBU,
    0xA2U, 0x97U, 0x34U, 0xEEU, 0x4DU, 0x1EU, 0x5AU, 0xA0U, 0x18U, 0xE5U, 0x68U, 0xEDU, 0x48U, 0x83U, 0x2BU, 0xDDU,
};
#endif

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static ecdsa_context_t *ecdsa_context(const neon_ecdsa_handle_t *hecdsa);
static uint32_t ecdsa_load_le32(const uint8_t *bytes);
static void ecdsa_store_le32(uint8_t *bytes, uint32_t word);
static neon_status_t ecdsa_wait_idle(uintptr_t base);
static neon_status_t ecdsa_prepare(ecdsa_context_t *context);
static void ecdsa_write_window(uintptr_t base, uint32_t address, const uint8_t *data, uint32_t size_bytes);
static neon_status_t ecdsa_run(neon_ecdsa_handle_t *hecdsa, ecdsa_context_t *context);
static void ecdsa_finish(uintptr_t base);
#if defined(CONFIG_NEON_MDF_DRIVER_ECDSA_INPUT_AUTO)
static uint32_t ecdsa_equal(const uint8_t *a, const uint8_t *b, uint32_t size_bytes);
static neon_status_t ecdsa_probe_input_kind(neon_ecdsa_handle_t *hecdsa, ecdsa_context_t *context);
#endif

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/

/** @copydoc neon_ecdsa_init */
neon_status_t neon_ecdsa_init(neon_ecdsa_handle_t *hecdsa, neon_ecdsa_t instance) {
    if (hecdsa == NULL || (uint32_t)instance >= NEON_ECDSA_INSTANCE_COUNT) {
        return NEON_INVALID_PARAM;
    }
    ecdsa_context_t *context = &ecdsa_contexts[instance];
    if (context->base == 0U) {
        return NEON_NOT_SUPPORTED;
    }
    if (context->owner != NULL) {
        return NEON_BUSY;
    }
    const uintptr_t base = context->base;
    if (ECDSA_VERSION_MAJOR(fx1_read32(base + ECDSA_VERSION)) != 1U ||
        (fx1_read32(base + ECDSA_CAP_ALG) & ECDSA_ALG_P256) == 0U ||
        (fx1_read32(base + ECDSA_CAP_SIGN) & ECDSA_ALG_P256) == 0U ||
        (fx1_read32(base + ECDSA_CAP_VRFY) & ECDSA_ALG_P256) == 0U) {
        return NEON_NOT_SUPPORTED;
    }
    /* A previous user may have left an operation running: abort it before taking the engine. */
    if ((fx1_read32(base + ECDSA_STS) & ECDSA_STS_BUSY) != 0U) {
        fx1_write32(base + ECDSA_CMD, ECDSA_CMD_ABORT);
        if (ecdsa_wait_idle(base) != NEON_OK) {
            return NEON_TIMEOUT;
        }
    }
    fx1_write32(base + ECDSA_IRQ_EN, 0U);
    fx1_write32(base + ECDSA_ALG_EN, ECDSA_ALG_P256);
    fx1_write32(base + ECDSA_CTRL, ECDSA_CTRL_EN);
    fx1_write32(base + ECDSA_CMD, ECDSA_CMD_CLR);
    if (ecdsa_wait_idle(base) != NEON_OK) {
        return NEON_TIMEOUT;
    }
    fx1_write32(base + ECDSA_ERR, ECDSA_ERR_ALL);
    fx1_write32(base + ECDSA_IRQ_RAW, ECDSA_IRQ_ALL);
    context->owner = hecdsa;
    context->config = (neon_ecdsa_config_t){0U, NULL, NULL, NULL, NULL, NULL};
    hecdsa->instance = instance;
    hecdsa->last_error = 0U;
    hecdsa->interrupts = 0U;
    hecdsa->private_context = ECDSA_HANDLE_MAGIC;
    hecdsa->state = NEON_ECDSA_STATE_READY;
#if defined(CONFIG_NEON_MDF_DRIVER_ECDSA_INPUT_AUTO)
    const neon_status_t probe = ecdsa_probe_input_kind(hecdsa, context);
    if (probe != NEON_OK) {
        (void)neon_ecdsa_deinit(hecdsa);
        return probe;
    }
#endif
    return NEON_OK;
}

/** @copydoc neon_ecdsa_deinit */
neon_status_t neon_ecdsa_deinit(neon_ecdsa_handle_t *hecdsa) {
    ecdsa_context_t *context = ecdsa_context(hecdsa);
    if (context == NULL) {
        return NEON_INVALID_PARAM;
    }
    const uintptr_t base = context->base;
    fx1_write32(base + ECDSA_IRQ_EN, 0U);
    if ((fx1_read32(base + ECDSA_STS) & ECDSA_STS_BUSY) != 0U) {
        fx1_write32(base + ECDSA_CMD, ECDSA_CMD_ABORT);
        (void)ecdsa_wait_idle(base);
    }
    fx1_write32(base + ECDSA_CMD, ECDSA_CMD_CLR);
    (void)ecdsa_wait_idle(base);
    fx1_write32(base + ECDSA_CTRL, 0U);
    fx1_write32(base + ECDSA_ALG_EN, 0U);
    fx1_write32(base + ECDSA_IRQ_RAW, ECDSA_IRQ_ALL);
    hecdsa->state = NEON_ECDSA_STATE_RESET;
    hecdsa->private_context = 0U;
    context->owner = NULL;
    return NEON_OK;
}

/** @copydoc neon_ecdsa_set_config */
neon_status_t neon_ecdsa_set_config(neon_ecdsa_handle_t *hecdsa, const neon_ecdsa_config_t *config) {
    ecdsa_context_t *context = ecdsa_context(hecdsa);
    if (context == NULL || config == NULL || ((config->irq_arm == NULL) != (config->irq_wait == NULL)) ||
        config->timeout_ms > 0xFFFFFFFFUL / ECDSA_US_PER_MS) {
        return NEON_INVALID_PARAM;
    }
    if (hecdsa->state != NEON_ECDSA_STATE_READY) {
        return NEON_BUSY;
    }
    context->config = *config;
    return NEON_OK;
}

/** @copydoc neon_ecdsa_get_input_kind */
neon_ecdsa_input_t neon_ecdsa_get_input_kind(const neon_ecdsa_handle_t *hecdsa) {
    const ecdsa_context_t *context = ecdsa_context(hecdsa);
    /* NULL or closed handle: what the last init of instance 0 found (the build kind before any init). */
    return context != NULL ? context->input_kind : ecdsa_contexts[0].input_kind;
}

/** @copydoc neon_ecdsa_sign */
neon_status_t neon_ecdsa_sign(neon_ecdsa_handle_t *hecdsa, neon_ecdsa_curve_t curve, const uint8_t *private_key,
                              const uint8_t *input, uint8_t *signature) {
    ecdsa_context_t *context = ecdsa_context(hecdsa);
    if (context == NULL || curve != NEON_ECDSA_CURVE_P256 || private_key == NULL || input == NULL ||
        signature == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (hecdsa->state != NEON_ECDSA_STATE_READY) {
        return NEON_BUSY;
    }
    hecdsa->state = NEON_ECDSA_STATE_BUSY;
    const uintptr_t base = context->base;
    neon_status_t status = ecdsa_prepare(context);
    if (status == NEON_OK) {
        ecdsa_write_window(base, ECDSA_BUF_MSG, input, NEON_ECDSA_P256_INPUT_BYTES);
        fx1_write32(base + ECDSA_OP, ECDSA_OP_P256_SIGN);
        fx1_write32(base + ECDSA_LEN_MSG, NEON_ECDSA_P256_INPUT_BYTES);
        fx1_write32(base + ECDSA_OFF_MSG, ECDSA_BUF_MSG);
        fx1_write32(base + ECDSA_OFF_RES, ECDSA_BUF_RES);
        /* Key last, right before the start: the engine wipes it in its CLEAR state. */
        for (uint32_t i = 0U; i < NEON_ECDSA_P256_BYTES / 4U; ++i) {
            fx1_write32(base + ECDSA_KEY + 4U * i, ecdsa_load_le32(&private_key[4U * i]));
        }
        status = ecdsa_run(hecdsa, context);
    }
    if (status == NEON_OK) {
        if ((fx1_read32(base + ECDSA_STS) & ECDSA_STS_RESVLD) == 0U) {
            hecdsa->last_error = fx1_read32(base + ECDSA_ERR);
            status = NEON_ERROR;
        } else {
            fx1_write32(base + ECDSA_WIN_ADDR, ECDSA_BUF_RES);
            for (uint32_t i = 0U; i < NEON_ECDSA_P256_SIGNATURE_BYTES / 4U; ++i) {
                ecdsa_store_le32(&signature[4U * i], fx1_read32(base + ECDSA_WIN_RD));
            }
        }
    }
    ecdsa_finish(base);
    hecdsa->state = NEON_ECDSA_STATE_READY;
    return status;
}

/** @copydoc neon_ecdsa_verify */
neon_status_t neon_ecdsa_verify(neon_ecdsa_handle_t *hecdsa, neon_ecdsa_curve_t curve, const uint8_t *public_key,
                                const uint8_t *input, const uint8_t *signature, uint32_t *valid) {
    ecdsa_context_t *context = ecdsa_context(hecdsa);
    if (context == NULL || curve != NEON_ECDSA_CURVE_P256 || public_key == NULL || input == NULL ||
        signature == NULL || valid == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (hecdsa->state != NEON_ECDSA_STATE_READY) {
        return NEON_BUSY;
    }
    *valid = 0U;
    hecdsa->state = NEON_ECDSA_STATE_BUSY;
    const uintptr_t base = context->base;
    neon_status_t status = ecdsa_prepare(context);
    if (status == NEON_OK) {
        /* One burst: input (0x00) || r || s (0x20) || X || Y (0x60). */
        ecdsa_write_window(base, ECDSA_BUF_MSG, input, NEON_ECDSA_P256_INPUT_BYTES);
        ecdsa_write_window(base, ECDSA_BUF_SIG, signature, NEON_ECDSA_P256_SIGNATURE_BYTES);
        ecdsa_write_window(base, ECDSA_BUF_PK, public_key, NEON_ECDSA_P256_PUBLIC_KEY_BYTES);
        fx1_write32(base + ECDSA_OP, ECDSA_OP_P256_VERIFY);
        fx1_write32(base + ECDSA_LEN_MSG, NEON_ECDSA_P256_INPUT_BYTES);
        fx1_write32(base + ECDSA_OFF_MSG, ECDSA_BUF_MSG);
        fx1_write32(base + ECDSA_OFF_SIG, ECDSA_BUF_SIG);
        fx1_write32(base + ECDSA_OFF_PK, ECDSA_BUF_PK);
        status = ecdsa_run(hecdsa, context);
    }
    if (status == NEON_OK) {
        const uint32_t sts = fx1_read32(base + ECDSA_STS);
        if ((sts & ECDSA_STS_RESVLD) == 0U) {
            hecdsa->last_error = fx1_read32(base + ECDSA_ERR);
            status = NEON_ERROR;
        } else {
            *valid = (sts & ECDSA_STS_SIGOK) != 0U ? 1U : 0U;
        }
    }
    ecdsa_finish(base);
    hecdsa->state = NEON_ECDSA_STATE_READY;
    return status;
}

/** @copydoc neon_ecdsa_irq_handler */
uint32_t neon_ecdsa_irq_handler(neon_ecdsa_handle_t *hecdsa) {
    ecdsa_context_t *context = ecdsa_context(hecdsa);
    if (context == NULL) {
        return 0U;
    }
    const uint32_t pending = fx1_read32(context->base + ECDSA_IRQ_STS);
    /* Mask, do not acknowledge: IRQ_RAW stays for the waiting task, which re-enables the mask per start. */
    fx1_write32(context->base + ECDSA_IRQ_EN, 0U);
    if (pending == 0U) {
        return 0U;
    }
    hecdsa->interrupts = hecdsa->interrupts + 1U;
    return 1U;
}

/** @copydoc neon_ecdsa_get_state */
neon_ecdsa_state_t neon_ecdsa_get_state(const neon_ecdsa_handle_t *hecdsa) {
    return ecdsa_context(hecdsa) != NULL ? hecdsa->state : NEON_ECDSA_STATE_RESET;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* Context of an initialized handle, NULL otherwise. */
static ecdsa_context_t *ecdsa_context(const neon_ecdsa_handle_t *hecdsa) {
    if (hecdsa == NULL || hecdsa->private_context != ECDSA_HANDLE_MAGIC ||
        (uint32_t)hecdsa->instance >= NEON_ECDSA_INSTANCE_COUNT) {
        return NULL;
    }
    ecdsa_context_t *context = &ecdsa_contexts[hecdsa->instance];
    return context->owner == hecdsa ? context : NULL;
}

static uint32_t ecdsa_load_le32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8U) | ((uint32_t)bytes[2] << 16U) |
           ((uint32_t)bytes[3] << 24U);
}

static void ecdsa_store_le32(uint8_t *bytes, uint32_t word) {
    bytes[0] = (uint8_t)word;
    bytes[1] = (uint8_t)(word >> 8U);
    bytes[2] = (uint8_t)(word >> 16U);
    bytes[3] = (uint8_t)(word >> 24U);
}

/* Bounded poll of STS.busy (after clr or abort: the engine passes its CLEAR state). */
static neon_status_t ecdsa_wait_idle(uintptr_t base) {
    for (uint32_t poll = 0U; poll < ECDSA_IDLE_POLL_BUDGET; ++poll) {
        if ((fx1_read32(base + ECDSA_STS) & ECDSA_STS_BUSY) == 0U) {
            return NEON_OK;
        }
    }
    return NEON_TIMEOUT;
}

/* Clear the previous result and events, wait until the engine accepts buffer and key writes. */
static neon_status_t ecdsa_prepare(ecdsa_context_t *context) {
    const uintptr_t base = context->base;
    if (ecdsa_wait_idle(base) != NEON_OK) {
        return NEON_TIMEOUT;
    }
    fx1_write32(base + ECDSA_CMD, ECDSA_CMD_CLR);
    if (ecdsa_wait_idle(base) != NEON_OK) {
        return NEON_TIMEOUT;
    }
    fx1_write32(base + ECDSA_ERR, ECDSA_ERR_ALL);
    fx1_write32(base + ECDSA_IRQ_RAW, ECDSA_IRQ_ALL);
    return NEON_OK;
}

static void ecdsa_write_window(uintptr_t base, uint32_t address, const uint8_t *data, uint32_t size_bytes) {
    fx1_write32(base + ECDSA_WIN_ADDR, address);
    for (uint32_t i = 0U; i < size_bytes; i += 4U) {
        fx1_write32(base + ECDSA_WIN_WR, ecdsa_load_le32(&data[i]));
    }
}

/* Start and wait for IRQ_RAW.done/err (interrupt or polling), then for idle. Timeout: abort. */
static neon_status_t ecdsa_run(neon_ecdsa_handle_t *hecdsa, ecdsa_context_t *context) {
    const uintptr_t base = context->base;
    const neon_ecdsa_config_t *config = &context->config;
    const uint32_t timeout_ms = config->timeout_ms != 0U ? config->timeout_ms : NEON_ECDSA_DEFAULT_TIMEOUT_MS;
    const uint64_t ticks = (uint64_t)timeout_ms * (FX1_MTIME_HZ / 1000U);
    uint32_t use_irq = config->irq_arm != NULL && config->irq_wait != NULL;
    if (use_irq && config->irq_arm(config->irq_context) < 0) {
        use_irq = 0U;
    }
    fx1_write32(base + ECDSA_IRQ_EN, use_irq ? (ECDSA_IRQ_DONE | ECDSA_IRQ_ERR) : 0U);
    hecdsa->last_error = 0U;
    const uint64_t start = fx1_mtime();
    fx1_write32(base + ECDSA_CMD, ECDSA_CMD_START);
    neon_status_t status = NEON_TIMEOUT;
    for (;;) {
        if ((fx1_read32(base + ECDSA_IRQ_RAW) & (ECDSA_IRQ_DONE | ECDSA_IRQ_ERR)) != 0U) {
            status = NEON_OK;
            break;
        }
        const uint64_t elapsed = fx1_mtime() - start;
        if (elapsed >= ticks) {
            break;
        }
        if (use_irq) {
            const uint32_t left_us = (uint32_t)((ticks - elapsed) / (FX1_MTIME_HZ / 1000000U)) + 1U;
            if (config->irq_wait(config->irq_context, left_us) < 0) {
                use_irq = 0U; /* fall back to polling */
            } else {
                fx1_write32(base + ECDSA_IRQ_EN, ECDSA_IRQ_DONE | ECDSA_IRQ_ERR); /* re-arm after a stale wake-up */
            }
        } else if (config->yield_callback != NULL) {
            config->yield_callback(config->yield_context, 0U);
        }
    }
    fx1_write32(base + ECDSA_IRQ_EN, 0U);
    if (status != NEON_OK) {
        fx1_write32(base + ECDSA_CMD, ECDSA_CMD_ABORT);
        (void)ecdsa_wait_idle(base);
        hecdsa->last_error = NEON_ECDSA_ERROR_TIMEOUT;
        return NEON_TIMEOUT;
    }
    if (ecdsa_wait_idle(base) != NEON_OK) {
        hecdsa->last_error = NEON_ECDSA_ERROR_TIMEOUT;
        return NEON_TIMEOUT;
    }
    const uint32_t error = fx1_read32(base + ECDSA_ERR) & ECDSA_ERR_ALL;
    if (error != 0U) {
        hecdsa->last_error = error;
        return (error & NEON_ECDSA_ERROR_BAD_KEY) != 0U ? NEON_INVALID_PARAM : NEON_ERROR;
    }
    return NEON_OK;
}

/* Clear result, events and any key left in the engine (CMD.clr while idle), then the event bits. */
static void ecdsa_finish(uintptr_t base) {
    if (ecdsa_wait_idle(base) == NEON_OK) {
        fx1_write32(base + ECDSA_CMD, ECDSA_CMD_CLR);
        (void)ecdsa_wait_idle(base);
    }
    fx1_write32(base + ECDSA_IRQ_RAW, ECDSA_IRQ_ALL);
}

#if defined(CONFIG_NEON_MDF_DRIVER_ECDSA_INPUT_AUTO)
static uint32_t ecdsa_equal(const uint8_t *a, const uint8_t *b, uint32_t size_bytes) {
    uint32_t diff = 0U;
    for (uint32_t i = 0U; i < size_bytes; ++i) {
        diff |= (uint32_t)a[i] ^ (uint32_t)b[i];
    }
    return diff == 0U ? 1U : 0U;
}

/* Sign the known-answer vector once (deterministic nonce): the signature shows which e the engine takes. NEON_ERROR
 * when it matches neither answer (faulty engine). */
static neon_status_t ecdsa_probe_input_kind(neon_ecdsa_handle_t *hecdsa, ecdsa_context_t *context) {
    uint8_t signature[NEON_ECDSA_P256_SIGNATURE_BYTES];
    const neon_status_t status =
        neon_ecdsa_sign(hecdsa, NEON_ECDSA_CURVE_P256, ecdsa_probe_key, ecdsa_probe_input, signature);
    if (status != NEON_OK) {
        return status;
    }
    if (ecdsa_equal(signature, ecdsa_probe_digest_rs, sizeof(signature)) != 0U) {
        context->input_kind = NEON_ECDSA_INPUT_DIGEST;
    } else if (ecdsa_equal(signature, ecdsa_probe_message_rs, sizeof(signature)) != 0U) {
        context->input_kind = NEON_ECDSA_INPUT_MESSAGE;
    } else {
        return NEON_ERROR;
    }
    return NEON_OK;
}
#endif
