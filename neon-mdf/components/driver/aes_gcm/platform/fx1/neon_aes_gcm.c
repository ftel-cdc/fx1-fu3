/**
 * @file neon_aes_gcm.c
 * @brief Implementation for the AES-GCM accelerator.
 * @details
 * * Backend AES-GCM FX1: VLSIT AES-GCM accelerator (AES-128-256 ht_aes_gcm_acc, CSR
 * doc/ht_aes_gcm_acc/aesgcm_regs.json) as built in the FPGA camera Profile 1 (fx1_v2_fpga
 * m_fpt_fx1_profile1_aes128_gcm.sv: 1 lane, GCM, PARA_GCM_REL_POLICY 0 = policy A, no contexts, no key side
 * port, 32-bit AXI data window). The wrapper refuses (PSLVERR) a CFG write with mode != GCM or a 256-bit/side-loaded
 * key and CTRL.start before the first good CFG write. PDI profile1_crypto_1512 also refused DMA enables; from
 * profile1_crypto_1712 (fx1_v2_fpga d82c4f7) the DMA requests go to a VLSIT DMA controller (see "DMA" below).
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
 *   0x90 ERR_CODE[3:0] (first error, cleared by an accepted start)  0x98 DMACFG: in_en[0] out_en[1] in_burst[4:2]
 *   out_burst[7:5] (beats 1 << code)  0x9C PIO_DIN  0xA0 PIO_DOUT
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
 *
 * DMA (CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA, PDIs from profile1_crypto_1712; fx1_v2_fpga d82c4f7
 * m_fpt_fx1_profile1_aes_dma.sv + ISP_BRINGUP.md, VLSIT DMA of fx1-ip dma_ctl doc/VLSIT_DMA_CSR.json and
 * VLSIT_DMA_HDS.md 6.3.3, AES HDS 6.3.4): VERSION 0x00010001, 2 channels, 32-bit AXI manager that reaches only the
 * DDR4 0xA1xxxxxx and the AES FIFO (write 0x08610000, read 0x08610800), request line 0 = AES o_dma_in_req, 1 =
 * o_dma_out_req, interrupt not connected (polled).
 *   0x00 VERSION 0x04 CAP: ch_num[4:0] per_en[16]  0x08 G_CTRL: glb_en[0]  0x24 IRQ_CH: done<ch>[ch] err<ch>[16 + ch]
 *   channel ch at 0x100 + 0x80 * ch: +0x00 C_CTRL en[0] abort[2] dir[4:3] (1 P2M, 2 M2P); +0x04 C_CFG src_sz[2:0]
 *   dst_sz[5:3] (2 = 4 bytes) src_bst[7:6] dst_bst[9:8] (0 FIXED, 1 INCR) max_len[17:10] (beats - 1) per_id[22:18]
 *   per_dst[31:27]; +0x08 C_AXI rcache[3:0] wcache[7:4]; +0x0C S_LO; +0x14 D_LO; +0x1C LEN (bytes); +0x34 STS busy[3]
 *   err_code[7:5]
 *   - Handshake: the engine raises a request for one burst of DMACFG beats (input: room; output: a burst or all the
 *     remaining words), the DMA moves min(max_len + 1, remaining) beats on the FIFO side and acknowledges. Both sides
 *     use the same burst, and the DMA moves exactly the words of the payload (ceil(size / 4)), so every request is
 *     acknowledged before the message ends.
 *   - Order of one message: DMACFG (static during the message) -> start -> AAD by the CPU through the AXI window ->
 *     arm the output channel, then the input channel -> engine DONE -> output channel idle (its last write answered)
 *     -> DMACFG 0. The AAD goes first, so no DMA beat can land in the AAD segment.
 *   - The CPU's stores reach the DDR4 on another path than the DMA's reads: the driver reads back the last word it
 *     wrote before arming the DMA (as the MAC driver does for its descriptors).
 *   - Errors (DMA fault, timeout): abort both channels, DMACFG 0, abort + zeroize the engine.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "aes_gcm/neon_aes_gcm.h"
#include <stddef.h>
#include <string.h>

#include "fx1_fw.h"
#include "neon_config.h"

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
#define AES_GCM_DMACFG 0x98U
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

#if defined(CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA) && defined(FX1_FPGA_AES_DMA_CSR_BASE) &&                             \
    defined(FX1_FPGA_AES_DMA_WINDOW_BASE) && defined(FX1_FPGA_AES_DATA_BASE)
#define AES_GCM_HAS_DMA 1
#else
#define AES_GCM_HAS_DMA 0
#endif

#define AES_GCM_DMACFG_IN_EN (1UL << 0)
#define AES_GCM_DMACFG_OUT_EN (1UL << 1)
#define AES_GCM_DMACFG_IN_BURST(code) ((uint32_t)(code) << 2U)
#define AES_GCM_DMACFG_OUT_BURST(code) ((uint32_t)(code) << 5U)

#define DMA_VERSION 0x00U
#define DMA_CAP 0x04U
#define DMA_G_CTRL 0x08U
#define DMA_IRQ_CH 0x24U
#define DMA_CH(channel, offset) (0x100U + 0x80U * (channel) + (offset))
#define DMA_C_CTRL 0x00U
#define DMA_C_CFG 0x04U
#define DMA_C_AXI 0x08U
#define DMA_C_S_LO 0x0CU
#define DMA_C_S_HI 0x10U
#define DMA_C_D_LO 0x14U
#define DMA_C_D_HI 0x18U
#define DMA_C_LEN 0x1CU
#define DMA_C_STS 0x34U

#define DMA_VERSION_MAJOR(version) ((uint32_t)(version) >> 16U)
#define DMA_CAP_CHANNELS(cap) ((uint32_t)(cap) & 0x1FU)
#define DMA_CAP_PERIPHERAL (1UL << 16)
#define DMA_G_CTRL_EN 1UL
#define DMA_C_CTRL_EN (1UL << 0)
#define DMA_C_CTRL_ABORT (1UL << 2)
#define DMA_C_CTRL_P2M (1UL << 3)
#define DMA_C_CTRL_M2P (2UL << 3)
#define DMA_C_CFG_WORDS (2UL | (2UL << 3)) /* 4-byte beats on both sides */
#define DMA_C_CFG_SRC_INCR (1UL << 6)       /* FIXED (0) on the FIFO side */
#define DMA_C_CFG_DST_INCR (1UL << 8)
#define DMA_C_CFG_MAX_LEN(beats) (((uint32_t)(beats) - 1U) << 10U)
#define DMA_C_CFG_PER_ID(line) ((uint32_t)(line) << 18U)
#define DMA_C_CFG_PER_DST(line) ((uint32_t)(line) << 27U)
/* rcache = wcache = bufferable + modifiable, as the MAC needs in front of the DDR4 upsizer (FX1_ETH_DMA_AXI_CACHE). */
#define DMA_C_AXI_DDR 0x33UL
#define DMA_C_STS_BUSY (1UL << 3)
#define DMA_C_STS_ERROR(status) (((uint32_t)(status) >> 5U) & 0x7U)
#define DMA_CH_IN 0U  /* M2P: memory -> engine input FIFO, paced by request line 0 */
#define DMA_CH_OUT 1U /* P2M: engine output FIFO -> memory, paced by request line 1 */
#define DMA_LINE_IN 0U
#define DMA_LINE_OUT 1U
#define DMA_IRQ_CH_ALL 0xFFFFFFFFUL
#define DMA_IRQ_CH_ERR(channel) (1UL << (16U + (channel)))
#define DMA_VERSION_MAJOR_EXPECTED 1U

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
    uint32_t dma_ready;           /* 1 once the DMA controller answered as expected (set_config DMA). */
} aes_gcm_context_t;

/** Payload plan of one message on the DMA path. */
typedef struct {
    uint32_t use_dma;      /* 0: the CPU moves the payload (AXI window or PIO). */
    const uint8_t *source; /* What the input channel reads: the input, or the staging buffer. */
    uint8_t *target;       /* What the output channel writes: the output, or the staging buffer. */
    uint32_t staged;       /* 1: through config.dma_buffer. */
    uint32_t words;        /* ceil(size / 4): beats of each channel. */
    uint32_t tail_bytes;   /* Bytes after target[size] up to the word end, saved in tail. */
    uint8_t tail[4];
} aes_gcm_plan_t;

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static aes_gcm_context_t aes_gcm_contexts[NEON_AES_GCM_INSTANCE_COUNT] = {
#if defined(FX1_FPGA_AES_CSR_BASE) && defined(FX1_FPGA_AES_DATA_BASE)
    {NULL, (uintptr_t)FX1_FPGA_AES_CSR_BASE, (uintptr_t)FX1_FPGA_AES_DATA_BASE, {NEON_AES_GCM_DATA_AXI},
     AES_GCM_TAG_CODE_NONE, 0U, 0U},
#else
    {NULL, 0U, 0U, {NEON_AES_GCM_DATA_AXI}, AES_GCM_TAG_CODE_NONE, 0U, 0U},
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
static void aes_gcm_plan(neon_aes_gcm_handle_t *hgcm, aes_gcm_context_t *context, const uint8_t *input,
                         uint8_t *output, uint32_t size_bytes, aes_gcm_plan_t *plan);
static void aes_gcm_dma_prepare(aes_gcm_plan_t *plan, const uint8_t *input, uint32_t size_bytes);
static void aes_gcm_dma_finish(const aes_gcm_plan_t *plan, uint8_t *output, uint32_t size_bytes);
static void aes_gcm_dma_config(const aes_gcm_context_t *context, uint32_t enables);
static uint32_t aes_gcm_dma_beats(const aes_gcm_context_t *context);
static neon_status_t aes_gcm_dma_payload(const aes_gcm_context_t *context, const aes_gcm_plan_t *plan,
                                         uint32_t output);
static neon_status_t aes_gcm_dma_wait(neon_aes_gcm_handle_t *hgcm, const aes_gcm_context_t *context,
                                      uint32_t channel);
static void aes_gcm_dma_stop(const aes_gcm_context_t *context);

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
    context->config = (neon_aes_gcm_config_t){.data_path = NEON_AES_GCM_DATA_AXI};
    context->tag_code = AES_GCM_TAG_CODE_NONE;
    hgcm->dma_in_place = 0U;
    hgcm->dma_staged = 0U;
    hgcm->dma_bypassed = 0U;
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
    if (context->dma_ready != 0U) {
        aes_gcm_dma_stop(context);
    }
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
        (config->data_path != NEON_AES_GCM_DATA_AXI && config->data_path != NEON_AES_GCM_DATA_PIO &&
         config->data_path != NEON_AES_GCM_DATA_DMA) ||
        ((config->irq_arm == NULL) != (config->irq_wait == NULL)) ||
        config->timeout_ms > 0xFFFFFFFFUL / AES_GCM_US_PER_MS) {
        return NEON_INVALID_PARAM;
    }
    if (config->data_path == NEON_AES_GCM_DATA_DMA) {
        const uint32_t beats = config->dma_burst_beats;
        if ((beats != 0U && (beats > 16U || (beats & (beats - 1U)) != 0U)) ||
            (config->dma_buffer != NULL &&
             ((((uintptr_t)config->dma_buffer) & 3U) != 0U ||
              neon_aes_gcm_dma_reachable(config->dma_buffer, config->dma_buffer_bytes) == 0U))) {
            return AES_GCM_HAS_DMA ? NEON_INVALID_PARAM : NEON_NOT_SUPPORTED;
        }
    }
    if (hgcm->state != NEON_AES_GCM_STATE_READY) {
        return NEON_BUSY;
    }
    if (config->data_path == NEON_AES_GCM_DATA_DMA && context->dma_ready == 0U) {
#if AES_GCM_HAS_DMA
        /* The controller of this PDI: 2+ channels with the peripheral handshake, enabled, both channels idle. */
        const uintptr_t dma = (uintptr_t)FX1_FPGA_AES_DMA_CSR_BASE;
        const uint32_t cap = fx1_read32(dma + DMA_CAP);
        if (DMA_VERSION_MAJOR(fx1_read32(dma + DMA_VERSION)) != DMA_VERSION_MAJOR_EXPECTED ||
            DMA_CAP_CHANNELS(cap) < 2U || (cap & DMA_CAP_PERIPHERAL) == 0U) {
            return NEON_NOT_SUPPORTED;
        }
        fx1_write32(dma + DMA_G_CTRL, DMA_G_CTRL_EN);
        context->dma_ready = 1U;
        aes_gcm_dma_stop(context);
#else
        return NEON_NOT_SUPPORTED;
#endif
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
FX1_SEND_PATH neon_status_t neon_aes_gcm_encrypt(neon_aes_gcm_handle_t *hgcm, const uint8_t *iv, const uint8_t *aad,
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
    aes_gcm_plan_t plan;
    aes_gcm_plan(hgcm, context, input, output, size_bytes, &plan);
    const uint32_t tag_code = NEON_AES_GCM_TAG_MAX_BYTES - tag_size_bytes;
    status = aes_gcm_latch_tag(context, tag_code);
    if (status == NEON_OK) {
        aes_gcm_set_message(context, iv, aad_size_bytes, size_bytes);
        if (plan.use_dma != 0U) {
            aes_gcm_dma_prepare(&plan, input, size_bytes);
            aes_gcm_dma_config(context, AES_GCM_DMACFG_IN_EN | AES_GCM_DMACFG_OUT_EN);
        }
        status = aes_gcm_start(hgcm, context, AES_GCM_CFG_TAG(tag_code));
    }
    if (status == NEON_OK) {
        status = aes_gcm_write(context, aad, aad_size_bytes);
    }
    if (status == NEON_OK) {
        status = plan.use_dma != 0U ? aes_gcm_dma_payload(context, &plan, 1U)
                                    : aes_gcm_payload(context, input, output, size_bytes);
    }
    uint32_t raw = 0U;
    if (status == NEON_OK) {
        status = aes_gcm_wait_done(hgcm, context, &raw);
    }
    if (status == NEON_OK && plan.use_dma != 0U) {
        status = aes_gcm_dma_wait(hgcm, context, DMA_CH_IN);
        if (status == NEON_OK) {
            status = aes_gcm_dma_wait(hgcm, context, DMA_CH_OUT);
        }
    }
    if (plan.use_dma != 0U) {
        if (status == NEON_OK) {
            aes_gcm_dma_config(context, 0U);
        } else {
            aes_gcm_dma_stop(context);
        }
        aes_gcm_dma_finish(&plan, status == NEON_OK ? output : NULL, size_bytes);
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
    aes_gcm_plan_t plan;
    aes_gcm_plan(hgcm, context, input, output, size_bytes, &plan);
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
        if (plan.use_dma != 0U) {
            aes_gcm_dma_prepare(&plan, input, size_bytes);
            aes_gcm_dma_config(context, AES_GCM_DMACFG_IN_EN);
        }
        status = aes_gcm_start(hgcm, context,
                               AES_GCM_CFG_DECIPHER | AES_GCM_CFG_PASS_VERIFY | AES_GCM_CFG_TAG(tag_code));
    }
    if (status == NEON_OK) {
        status = aes_gcm_write(context, aad, aad_size_bytes);
    }
    if (status == NEON_OK) {
        status = plan.use_dma != 0U ? aes_gcm_dma_payload(context, &plan, 0U) : aes_gcm_write(context, input, size_bytes);
    }
    uint32_t raw = 0U;
    if (status == NEON_OK) {
        status = aes_gcm_wait_done(hgcm, context, &raw);
    }
    if (status == NEON_OK && plan.use_dma != 0U) {
        status = aes_gcm_dma_wait(hgcm, context, DMA_CH_IN);
        if (status == NEON_OK) {
            aes_gcm_dma_config(context, 0U);
        }
    }
    if (status == NEON_OK && ((raw & AES_GCM_IRQ_TAGF) != 0U ||
                              (fx1_read32(base + AES_GCM_STS) & AES_GCM_STS_VER_OK) == 0U)) {
        hgcm->last_error = NEON_AES_GCM_ERROR_AUTH;
        status = NEON_ERROR; /* normal end of a message: no recovery needed */
        if (plan.use_dma != 0U) {
            aes_gcm_dma_finish(&plan, NULL, size_bytes);
        }
        fx1_write32(base + AES_GCM_IRQ_RAW, AES_GCM_IRQ_ALL);
        hgcm->state = NEON_AES_GCM_STATE_READY;
        return status;
    }
    /* Pass 2: ciphertext again (AADLEN 0, same IV, tag and key), plaintext out, tag checked again. */
    uint32_t releasing = 0U; /* 1 once plaintext may have been written */
    if (status == NEON_OK && size_bytes != 0U) {
        releasing = 1U;
        fx1_write32(base + AES_GCM_IRQ_RAW, AES_GCM_IRQ_ALL);
        fx1_write32(base + AES_GCM_AADLEN, 0U);
        if (plan.use_dma != 0U) {
            aes_gcm_dma_config(context, AES_GCM_DMACFG_IN_EN | AES_GCM_DMACFG_OUT_EN);
        }
        status = aes_gcm_start(hgcm, context,
                               AES_GCM_CFG_DECIPHER | AES_GCM_CFG_PASS_DECRYPT | AES_GCM_CFG_TAG(tag_code));
        if (status == NEON_OK) {
            status = plan.use_dma != 0U ? aes_gcm_dma_payload(context, &plan, 1U)
                                        : aes_gcm_payload(context, input, output, size_bytes);
        }
        if (status == NEON_OK) {
            status = aes_gcm_wait_done(hgcm, context, &raw);
        }
        if (status == NEON_OK && plan.use_dma != 0U) {
            status = aes_gcm_dma_wait(hgcm, context, DMA_CH_IN);
            if (status == NEON_OK) {
                status = aes_gcm_dma_wait(hgcm, context, DMA_CH_OUT);
            }
            if (status == NEON_OK) {
                aes_gcm_dma_config(context, 0U);
            }
        }
        if (status == NEON_OK && ((raw & AES_GCM_IRQ_TAGF) != 0U ||
                                  (fx1_read32(base + AES_GCM_STS) & AES_GCM_STS_TAG_OK) == 0U)) {
            hgcm->last_error = NEON_AES_GCM_ERROR_AUTH; /* ciphertext changed between the passes */
            status = NEON_ERROR;
        }
    }
    if (plan.use_dma != 0U) {
        if (status != NEON_OK && hgcm->last_error != NEON_AES_GCM_ERROR_AUTH) {
            aes_gcm_dma_stop(context);
        }
        aes_gcm_dma_finish(&plan, status == NEON_OK ? output : NULL, size_bytes);
    }
    if (status != NEON_OK && releasing != 0U) {
        for (uint32_t i = 0U; i < size_bytes; ++i) {
            output[i] = 0U;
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

/** @copydoc neon_aes_gcm_dma_reachable */
uint32_t neon_aes_gcm_dma_reachable(const void *buffer, uint32_t size_bytes) {
#if AES_GCM_HAS_DMA
    const uintptr_t start = (uintptr_t)buffer;
    const uintptr_t base = (uintptr_t)FX1_FPGA_AES_DMA_WINDOW_BASE;
    const uint32_t size = (uint32_t)FX1_FPGA_AES_DMA_WINDOW_SIZE;
    if (buffer == NULL || start < base || start - base >= size || size_bytes > size) {
        return 0U;
    }
    const uint32_t span = (size_bytes + 3U) & ~3U; /* the DMA moves whole words */
    return span <= size - (uint32_t)(start - base) ? 1U : 0U;
#else
    (void)buffer;
    (void)size_bytes;
    return 0U;
#endif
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

/* Payload plan: the CPU (not the DMA path, empty or short payload, nowhere to stage), the DMA in place (both
 * buffers word aligned in the window) or the DMA through config.dma_buffer. */
static void aes_gcm_plan(neon_aes_gcm_handle_t *hgcm, aes_gcm_context_t *context, const uint8_t *input,
                         uint8_t *output, uint32_t size_bytes, aes_gcm_plan_t *plan) {
    memset(plan, 0, sizeof(*plan));
    if (context->config.data_path != NEON_AES_GCM_DATA_DMA) {
        return;
    }
#if AES_GCM_HAS_DMA
    const neon_aes_gcm_config_t *config = &context->config;
    if (context->dma_ready == 0U || size_bytes == 0U || size_bytes < config->dma_min_bytes ||
        size_bytes > 0xFFFFFFFCUL) {
        ++hgcm->dma_bypassed;
        return;
    }
    const uint32_t words = (size_bytes + 3U) / 4U;
    if (((((uintptr_t)input) | ((uintptr_t)output)) & 3U) == 0U && neon_aes_gcm_dma_reachable(input, size_bytes) != 0U &&
        neon_aes_gcm_dma_reachable(output, size_bytes) != 0U) {
        plan->source = input;
        plan->target = output;
        plan->tail_bytes = 4U * words - size_bytes;
        ++hgcm->dma_in_place;
    } else if (config->dma_buffer != NULL && 4U * words <= config->dma_buffer_bytes) {
        plan->source = (const uint8_t *)config->dma_buffer;
        plan->target = (uint8_t *)config->dma_buffer;
        plan->staged = 1U;
        ++hgcm->dma_staged;
    } else {
        ++hgcm->dma_bypassed;
        return;
    }
    plan->words = words;
    plan->use_dma = 1U;
#else
    (void)input;
    (void)output;
    (void)size_bytes;
    ++hgcm->dma_bypassed;
#endif
}

/* Before the DMA reads: payload into the staging buffer, bytes after the output saved, the CPU's stores landed. */
static void aes_gcm_dma_prepare(aes_gcm_plan_t *plan, const uint8_t *input, uint32_t size_bytes) {
    if (plan->staged != 0U) {
        memcpy(plan->target, input, size_bytes);
    }
    for (uint32_t i = 0U; i < plan->tail_bytes; ++i) {
        plan->tail[i] = plan->target[size_bytes + i];
    }
    fx1_mb();
    /* Read back the last input word: the CPU's DDR4 stores and the DMA's reads take different paths. */
    (void)*(const volatile uint32_t *)(const volatile void *)&plan->source[4U * (plan->words - 1U)];
    fx1_mb();
}

/* After the message: restore the bytes after an in-place output, copy a staged result to output (NULL: none). */
static void aes_gcm_dma_finish(const aes_gcm_plan_t *plan, uint8_t *output, uint32_t size_bytes) {
    fx1_mb();
    for (uint32_t i = 0U; i < plan->tail_bytes; ++i) {
        plan->target[size_bytes + i] = plan->tail[i];
    }
    if (output != NULL && plan->staged != 0U) {
        memcpy(output, plan->target, size_bytes);
    }
}

/* Words per request: config.dma_burst_beats or NEON_AES_GCM_DMA_DEFAULT_BURST. */
static uint32_t aes_gcm_dma_beats(const aes_gcm_context_t *context) {
    return context->config.dma_burst_beats != 0U ? context->config.dma_burst_beats : NEON_AES_GCM_DMA_DEFAULT_BURST;
}

/* Engine DMACFG: the enabled request lines with the burst size (static during a message), or 0. */
static void aes_gcm_dma_config(const aes_gcm_context_t *context, uint32_t enables) {
    uint32_t code = 0U;
    for (uint32_t beats = aes_gcm_dma_beats(context); beats > 1U; beats >>= 1U) {
        ++code;
    }
    const uint32_t value =
        enables != 0U ? (enables | AES_GCM_DMACFG_IN_BURST(code) | AES_GCM_DMACFG_OUT_BURST(code)) : 0U;
    fx1_write32(context->base + AES_GCM_DMACFG, value);
}

#if AES_GCM_HAS_DMA
/* One channel: idle, then direction, burst shape, addresses, length, then en. */
static void aes_gcm_dma_arm(uint32_t channel, uint32_t direction, uint32_t cfg, uintptr_t source, uintptr_t target,
                            uint32_t size_bytes) {
    const uintptr_t dma = (uintptr_t)FX1_FPGA_AES_DMA_CSR_BASE;
    fx1_write32(dma + DMA_CH(channel, DMA_C_CTRL), direction);
    fx1_write32(dma + DMA_CH(channel, DMA_C_CFG), cfg);
    fx1_write32(dma + DMA_CH(channel, DMA_C_AXI), DMA_C_AXI_DDR);
    fx1_write32(dma + DMA_CH(channel, DMA_C_S_LO), (uint32_t)source);
    fx1_write32(dma + DMA_CH(channel, DMA_C_S_HI), 0U);
    fx1_write32(dma + DMA_CH(channel, DMA_C_D_LO), (uint32_t)target);
    fx1_write32(dma + DMA_CH(channel, DMA_C_D_HI), 0U);
    fx1_write32(dma + DMA_CH(channel, DMA_C_LEN), size_bytes);
    fx1_write32(dma + DMA_CH(channel, DMA_C_CTRL), direction | DMA_C_CTRL_EN);
}
#endif

/* Arm the output channel (P2M, when output) and then the input channel (M2P), after the AAD went in. */
static neon_status_t aes_gcm_dma_payload(const aes_gcm_context_t *context, const aes_gcm_plan_t *plan,
                                         uint32_t output) {
#if AES_GCM_HAS_DMA
    const uintptr_t dma = (uintptr_t)FX1_FPGA_AES_DMA_CSR_BASE;
    if (((fx1_read32(dma + DMA_CH(DMA_CH_IN, DMA_C_CTRL)) | fx1_read32(dma + DMA_CH(DMA_CH_OUT, DMA_C_CTRL))) &
         DMA_C_CTRL_EN) != 0U) {
        return NEON_BUSY; /* a channel of an earlier message still runs: recover */
    }
    const uint32_t beats = aes_gcm_dma_beats(context);
    const uint32_t bytes = 4U * plan->words;
    fx1_write32(dma + DMA_IRQ_CH, DMA_IRQ_CH_ALL);
    if (output != 0U) {
        aes_gcm_dma_arm(DMA_CH_OUT, DMA_C_CTRL_P2M,
                        DMA_C_CFG_WORDS | DMA_C_CFG_DST_INCR | DMA_C_CFG_MAX_LEN(beats) | DMA_C_CFG_PER_ID(DMA_LINE_OUT),
                        context->data + AES_GCM_WINDOW_OUT, (uintptr_t)plan->target, bytes);
    }
    aes_gcm_dma_arm(DMA_CH_IN, DMA_C_CTRL_M2P,
                    DMA_C_CFG_WORDS | DMA_C_CFG_SRC_INCR | DMA_C_CFG_MAX_LEN(beats) | DMA_C_CFG_PER_DST(DMA_LINE_IN),
                    (uintptr_t)plan->source, context->data + AES_GCM_WINDOW_IN, bytes);
    return NEON_OK;
#else
    (void)context;
    (void)plan;
    (void)output;
    return NEON_NOT_SUPPORTED;
#endif
}

/* Channel finished (en cleared by the hardware, every AXI response back) without a fault, until the deadline. */
static neon_status_t aes_gcm_dma_wait(neon_aes_gcm_handle_t *hgcm, const aes_gcm_context_t *context,
                                      uint32_t channel) {
#if AES_GCM_HAS_DMA
    const uintptr_t dma = (uintptr_t)FX1_FPGA_AES_DMA_CSR_BASE;
    uint32_t status;
    for (;;) {
        status = fx1_read32(dma + DMA_CH(channel, DMA_C_STS));
        if ((fx1_read32(dma + DMA_CH(channel, DMA_C_CTRL)) & DMA_C_CTRL_EN) == 0U && (status & DMA_C_STS_BUSY) == 0U) {
            break;
        }
        if (fx1_mtime() >= context->deadline) {
            hgcm->last_error = NEON_AES_GCM_ERROR_TIMEOUT;
            return NEON_TIMEOUT;
        }
    }
    if (DMA_C_STS_ERROR(status) != 0U || (fx1_read32(dma + DMA_IRQ_CH) & DMA_IRQ_CH_ERR(channel)) != 0U) {
        hgcm->last_error = NEON_AES_GCM_ERROR_DMA;
        return NEON_ERROR;
    }
    return NEON_OK;
#else
    (void)context;
    (void)channel;
    hgcm->last_error = NEON_AES_GCM_ERROR_DMA;
    return NEON_ERROR;
#endif
}

/* Abort both channels (protocol-safe drain), close the engine's request lines, clear the channel flags. */
static void aes_gcm_dma_stop(const aes_gcm_context_t *context) {
#if AES_GCM_HAS_DMA
    const uintptr_t dma = (uintptr_t)FX1_FPGA_AES_DMA_CSR_BASE;
    for (uint32_t channel = DMA_CH_IN; channel <= DMA_CH_OUT; ++channel) {
        const uint32_t control = fx1_read32(dma + DMA_CH(channel, DMA_C_CTRL));
        if ((control & DMA_C_CTRL_EN) != 0U) {
            fx1_write32(dma + DMA_CH(channel, DMA_C_CTRL), control | DMA_C_CTRL_ABORT);
            for (uint32_t poll = 0U; poll < AES_GCM_CTRL_POLL_BUDGET; ++poll) {
                if ((fx1_read32(dma + DMA_CH(channel, DMA_C_CTRL)) & DMA_C_CTRL_EN) == 0U) {
                    break;
                }
            }
        }
    }
    fx1_write32(dma + DMA_IRQ_CH, DMA_IRQ_CH_ALL);
    fx1_write32(context->base + AES_GCM_DMACFG, 0U);
#else
    (void)context;
#endif
}
