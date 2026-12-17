/**
 * @file    test_aes_gcm.c
 * @brief   AES-128-GCM engine through aes_gcm/neon_aes_gcm.h: GCM specification test cases 1-4 on every data path
 *          (PIO first: it cannot stall the bus), authentication failures, truncated tags, random lengths and
 *          alignments against mbedTLS, interrupt-driven message end (PLIC FX1_FPGA_IRQ_AES) and speed.
 * @details DMA path (CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA, PDI profile1_crypto_1712 on): staged (buffers outside the
 *          DMA window) and in place (buffers in the window, section .aes_dma), bursts of 1 and 16 words, the bytes
 *          after an output whose length is not a multiple of 4 kept, the path counters of the handle.
 */
#include <string.h>

#include "aes_gcm/neon_aes_gcm.h"
#include "crypto_test.h"
#include "fx1_fw.h"
#include "mbedtls/gcm.h"
#include "neon_freertos_fx1.h"
#include "sdkconfig.h"

#define GCM_MAX_BYTES 4096U
#define GCM_IRQ_PRIORITY 2U

static uint8_t gcm_in[GCM_MAX_BYTES + 8U] __attribute__((aligned(4)));
static uint8_t gcm_hw[GCM_MAX_BYTES + 8U] __attribute__((aligned(4)));
static uint8_t gcm_sw[GCM_MAX_BYTES + 8U] __attribute__((aligned(4)));
static uint8_t gcm_aad[64] __attribute__((aligned(4)));
#if defined(CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA)
/* In the AES DMA window (DDR4 0xA1000000, NOLOAD): staging buffer and zero-copy message buffers. */
static uint8_t gcm_stage[GCM_MAX_BYTES + 8U] NEON_AES_GCM_DMA_BUFFER;
static uint8_t gcm_win_in[GCM_MAX_BYTES + 8U] NEON_AES_GCM_DMA_BUFFER;
static uint8_t gcm_win_out[GCM_MAX_BYTES + 8U] NEON_AES_GCM_DMA_BUFFER;
#endif
static neon_aes_gcm_handle_t hgcm;
static ct_irq_t gcm_irq = {FX1_FPGA_IRQ_AES, 0U, NULL};
static mbedtls_gcm_context gcm_sw_context;

typedef struct {
    const char *name;
    const char *key;
    const char *iv;
    const char *plain;
    const char *aad;
    const char *cipher;
    const char *tag;
} gcm_kat_t;

/* McGrew & Viega, "The Galois/Counter Mode of Operation", test cases 1-4 (AES-128). */
static const gcm_kat_t gcm_kats[] = {
    {"TC1", "00000000000000000000000000000000", "000000000000000000000000", "", "", "",
     "58e2fccefa7e3061367f1d57a4e7455a"},
    {"TC2", "00000000000000000000000000000000", "000000000000000000000000", "00000000000000000000000000000000", "",
     "0388dace60b6a392f328c2b971b2fe78", "ab6e47d42cec13bdf53a67b21257bddf"},
    {"TC3", "feffe9928665731c6d6a8f9467308308", "cafebabefacedbaddecaf888",
     "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de6"
     "57ba637b391aafd255",
     "",
     "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac9"
     "73d58e091473f5985",
     "4d5c2af327cd64a62cf35abd2ba6fab4"},
    {"TC4", "feffe9928665731c6d6a8f9467308308", "cafebabefacedbaddecaf888",
     "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de6"
     "57ba637b39",
     "feedfacedeadbeeffeedfacedeadbeefabaddad2",
     "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac9"
     "73d58e091",
     "5bc94fbc3221a5db94fae95ae7121a47"},
};

static BaseType_t gcm_isr(void *user) {
    (void)user;
    BaseType_t woken = pdFALSE;
    if (neon_aes_gcm_irq_handler(&hgcm) != 0U) {
        ++gcm_irq.count;
        if (gcm_irq.waiter != NULL) {
            vTaskNotifyGiveFromISR(gcm_irq.waiter, &woken);
        }
    }
    return woken;
}

static void gcm_set_path(neon_aes_gcm_data_path_t path) {
    const neon_aes_gcm_config_t config = {.data_path = path};
    (void)neon_aes_gcm_set_config(&hgcm, &config);
}

/* GCM test cases 1-4: encrypt (ciphertext + tag) and authenticated decrypt. */
static void gcm_kat_tests(const char *check_name) {
    uint8_t key[16];
    uint8_t iv[NEON_AES_GCM_IV_BYTES];
    uint8_t plain[64];
    uint8_t aad[20];
    uint8_t cipher[64];
    uint8_t tag[16];
    uint8_t out_tag[16];
    uint32_t failures = 0U;
    for (uint32_t i = 0U; i < sizeof(gcm_kats) / sizeof(gcm_kats[0]); ++i) {
        const gcm_kat_t *kat = &gcm_kats[i];
        (void)ct_unhex(kat->key, key, sizeof(key));
        (void)ct_unhex(kat->iv, iv, sizeof(iv));
        const uint32_t p = ct_unhex(kat->plain, plain, sizeof(plain));
        const uint32_t a = ct_unhex(kat->aad, aad, sizeof(aad));
        (void)ct_unhex(kat->cipher, cipher, sizeof(cipher));
        (void)ct_unhex(kat->tag, tag, sizeof(tag));
        neon_status_t status = neon_aes_gcm_set_key(&hgcm, key, sizeof(key));
        if (status == NEON_OK) {
            status = neon_aes_gcm_encrypt(&hgcm, iv, aad, a, plain, gcm_hw, p, out_tag, sizeof(out_tag));
        }
        const int enc_ok = status == NEON_OK && ct_equal(gcm_hw, cipher, p) && ct_equal(out_tag, tag, sizeof(tag));
        if (!enc_ok) {
            failures |= 1UL << (2U * i);
            ct_log_value(kat->name, status);
            ct_log_value("  last_error", hgcm.last_error);
            ct_log_hex("  tag", out_tag, sizeof(out_tag));
            ct_log_hex("  cipher", gcm_hw, p);
        }
        memset(gcm_hw, 0xA5, sizeof(plain));
        status = neon_aes_gcm_decrypt(&hgcm, iv, aad, a, cipher, gcm_hw, p, tag, sizeof(tag));
        if (!(status == NEON_OK && ct_equal(gcm_hw, plain, p))) {
            failures |= 2UL << (2U * i);
            ct_log_value(kat->name, status);
            ct_log_value("  decrypt last_error", hgcm.last_error);
        }
    }
    ct_check(failures == 0U, check_name, failures);
}

/* TC4 key/IV: tampered tag, ciphertext and AAD must fail without releasing plaintext; 12-byte tags. */
static void gcm_auth_tests(void) {
    const gcm_kat_t *kat = &gcm_kats[3];
    uint8_t key[16];
    uint8_t iv[NEON_AES_GCM_IV_BYTES];
    uint8_t aad[20];
    uint8_t cipher[64];
    uint8_t plain[64];
    uint8_t tag[16];
    (void)ct_unhex(kat->key, key, sizeof(key));
    (void)ct_unhex(kat->iv, iv, sizeof(iv));
    const uint32_t p = ct_unhex(kat->plain, plain, sizeof(plain));
    const uint32_t a = ct_unhex(kat->aad, aad, sizeof(aad));
    (void)ct_unhex(kat->cipher, cipher, sizeof(cipher));
    (void)ct_unhex(kat->tag, tag, sizeof(tag));
    (void)neon_aes_gcm_set_key(&hgcm, key, sizeof(key));

    tag[15] ^= 0x01U;
    memset(gcm_hw, 0x5A, p);
    neon_status_t status = neon_aes_gcm_decrypt(&hgcm, iv, aad, a, cipher, gcm_hw, p, tag, sizeof(tag));
    int untouched = 1;
    for (uint32_t i = 0U; i < p; ++i) {
        untouched &= gcm_hw[i] == 0x5AU;
    }
    ct_check(status == NEON_ERROR && hgcm.last_error == NEON_AES_GCM_ERROR_AUTH && untouched,
             "aes-gcm wrong tag: AUTH, no plaintext released", hgcm.last_error);
    tag[15] ^= 0x01U;
    cipher[7] ^= 0x10U;
    status = neon_aes_gcm_decrypt(&hgcm, iv, aad, a, cipher, gcm_hw, p, tag, sizeof(tag));
    ct_check(status == NEON_ERROR && hgcm.last_error == NEON_AES_GCM_ERROR_AUTH, "aes-gcm changed ciphertext: AUTH",
             hgcm.last_error);
    cipher[7] ^= 0x10U;
    aad[0] ^= 0x80U;
    status = neon_aes_gcm_decrypt(&hgcm, iv, aad, a, cipher, gcm_hw, p, tag, sizeof(tag));
    ct_check(status == NEON_ERROR && hgcm.last_error == NEON_AES_GCM_ERROR_AUTH, "aes-gcm changed AAD: AUTH",
             hgcm.last_error);
    aad[0] ^= 0x80U;
    status = neon_aes_gcm_decrypt(&hgcm, iv, aad, a, cipher, gcm_hw, p, tag, sizeof(tag));
    ct_check(status == NEON_OK && ct_equal(gcm_hw, plain, p), "aes-gcm decrypt after failures", status);

    /* 12-byte tag: prefix of the 16-byte tag, decrypt accepts it, a wrong 12-byte tag fails. */
    uint8_t short_tag[12];
    status = neon_aes_gcm_encrypt(&hgcm, iv, aad, a, plain, gcm_hw, p, short_tag, sizeof(short_tag));
    ct_check(status == NEON_OK && ct_equal(short_tag, tag, sizeof(short_tag)), "aes-gcm 12-byte tag = prefix", status);
    status = neon_aes_gcm_decrypt(&hgcm, iv, aad, a, cipher, gcm_hw, p, short_tag, sizeof(short_tag));
    ct_check(status == NEON_OK && ct_equal(gcm_hw, plain, p), "aes-gcm decrypt with 12-byte tag", status);
    short_tag[11] ^= 0x04U;
    status = neon_aes_gcm_decrypt(&hgcm, iv, aad, a, cipher, gcm_hw, p, short_tag, sizeof(short_tag));
    ct_check(status == NEON_ERROR && hgcm.last_error == NEON_AES_GCM_ERROR_AUTH, "aes-gcm wrong 12-byte tag: AUTH",
             hgcm.last_error);
    uint8_t full_tag[16];
    status = neon_aes_gcm_encrypt(&hgcm, iv, aad, a, plain, gcm_hw, p, full_tag, sizeof(full_tag));
    ct_check(status == NEON_OK && ct_equal(full_tag, tag, sizeof(full_tag)), "aes-gcm back to 16-byte tag", status);
}

/* Random key, IV, AAD and payload against mbedTLS; payload at aligned and odd offsets, in-place decrypt. */
static int gcm_cross(uint32_t aad_size, uint32_t size, uint32_t offset) {
    uint8_t iv[NEON_AES_GCM_IV_BYTES];
    uint8_t hw_tag[16];
    uint8_t sw_tag[16];
    ct_fill(iv, sizeof(iv));
    ct_fill(gcm_aad, aad_size);
    ct_fill(&gcm_in[offset], size);
    neon_status_t status = neon_aes_gcm_encrypt(&hgcm, iv, gcm_aad, aad_size, &gcm_in[offset], &gcm_hw[offset], size,
                                                hw_tag, sizeof(hw_tag));
    int ret = mbedtls_gcm_crypt_and_tag(&gcm_sw_context, MBEDTLS_GCM_ENCRYPT, size, iv, sizeof(iv), gcm_aad, aad_size,
                                        &gcm_in[offset], gcm_sw, sizeof(sw_tag), sw_tag);
    int ok = status == NEON_OK && ret == 0 && ct_equal(&gcm_hw[offset], gcm_sw, size) &&
             ct_equal(hw_tag, sw_tag, sizeof(hw_tag));
    /* In place: ciphertext -> plaintext in gcm_hw. */
    status = neon_aes_gcm_decrypt(&hgcm, iv, gcm_aad, aad_size, &gcm_hw[offset], &gcm_hw[offset], size, sw_tag,
                                  sizeof(sw_tag));
    ok = ok && status == NEON_OK && ct_equal(&gcm_hw[offset], &gcm_in[offset], size);
    return ok;
}

static void gcm_cross_tests(const char *name) {
    uint8_t key[16];
    ct_fill(key, sizeof(key));
    (void)neon_aes_gcm_set_key(&hgcm, key, sizeof(key));
    (void)mbedtls_gcm_setkey(&gcm_sw_context, MBEDTLS_CIPHER_ID_AES, key, 128U);
    static const uint32_t cases[][2] = {{0U, 1U},   {1U, 0U},    {13U, 16U},   {13U, 100U}, {0U, 128U},
                                        {0U, 129U}, {5U, 1000U}, {13U, 1500U}, {64U, 3U},   {0U, GCM_MAX_BYTES}};
    uint32_t failures = 0U;
    for (uint32_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        failures |= gcm_cross(cases[i][0], cases[i][1], 0U) ? 0U : (1UL << i);
        failures |= gcm_cross(cases[i][0], cases[i][1], 1U + (i % 3U)) ? 0U : (1UL << (i + 16U));
    }
    ct_check(failures == 0U, name, failures);
}

static void gcm_irq_tests(void) {
    if (NEON_FX1_IRQ_Register(gcm_irq.source, GCM_IRQ_PRIORITY, gcm_isr, NULL) != pdPASS) {
        ct_check(0, "aes-gcm PLIC registration", gcm_irq.source);
        return;
    }
    const neon_aes_gcm_config_t config = {
        .data_path = NEON_AES_GCM_DATA_AXI, .irq_arm = ct_irq_arm, .irq_wait = ct_irq_wait, .irq_context = &gcm_irq};
    neon_status_t status = neon_aes_gcm_set_config(&hgcm, &config);
    const uint32_t before = gcm_irq.count;
    uint32_t failures = 0U;
    failures |= gcm_cross(13U, 1500U, 0U) ? 0U : 1U;
    failures |= gcm_cross(0U, GCM_MAX_BYTES, 0U) ? 0U : 2U;
    const uint32_t taken = gcm_irq.count - before;
    ct_check(status == NEON_OK && failures == 0U, "aes-gcm interrupt mode = mbedTLS", failures);
    ct_check(taken >= 4U, "aes-gcm end-of-message interrupts taken (PLIC 3)", taken);
    ct_log_value("aes-gcm interrupts", taken);
    gcm_set_path(NEON_AES_GCM_DATA_AXI);
    (void)NEON_FX1_IRQ_Unregister(gcm_irq.source, gcm_isr, NULL);
}

#if defined(CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA)
/* DMA path with bursts of beats words, staging buffer gcm_stage; irq: wait for the engine's DONE by interrupt. */
static neon_status_t gcm_set_dma(uint32_t beats, uint32_t irq) {
    neon_aes_gcm_config_t config = {.data_path = NEON_AES_GCM_DATA_DMA,
                                    .dma_buffer = gcm_stage,
                                    .dma_buffer_bytes = sizeof(gcm_stage),
                                    .dma_burst_beats = beats};
    if (irq != 0U) {
        config.irq_arm = ct_irq_arm;
        config.irq_wait = ct_irq_wait;
        config.irq_context = &gcm_irq;
    }
    return neon_aes_gcm_set_config(&hgcm, &config);
}

/* Zero copy: plaintext in the window, ciphertext into the window (also in place), decrypt in place, against
 * mbedTLS; guard bytes after the output must survive the word-granular DMA writes. */
static int gcm_cross_window(uint32_t aad_size, uint32_t size, uint32_t in_place) {
    uint8_t iv[NEON_AES_GCM_IV_BYTES];
    uint8_t hw_tag[16];
    uint8_t sw_tag[16];
    ct_fill(iv, sizeof(iv));
    ct_fill(gcm_aad, aad_size);
    ct_fill(gcm_in, size);
    memcpy(gcm_win_in, gcm_in, size);
    uint8_t *out = in_place != 0U ? gcm_win_in : gcm_win_out;
    for (uint32_t i = 0U; i < 8U; ++i) {
        out[size + i] = (uint8_t)(0xC3U + i);
    }
    neon_status_t status =
        neon_aes_gcm_encrypt(&hgcm, iv, gcm_aad, aad_size, gcm_win_in, out, size, hw_tag, sizeof(hw_tag));
    int ret = mbedtls_gcm_crypt_and_tag(&gcm_sw_context, MBEDTLS_GCM_ENCRYPT, size, iv, sizeof(iv), gcm_aad, aad_size,
                                        gcm_in, gcm_sw, sizeof(sw_tag), sw_tag);
    int ok = status == NEON_OK && ret == 0 && ct_equal(out, gcm_sw, size) && ct_equal(hw_tag, sw_tag, sizeof(hw_tag));
    status = neon_aes_gcm_decrypt(&hgcm, iv, gcm_aad, aad_size, out, out, size, sw_tag, sizeof(sw_tag));
    ok = ok && status == NEON_OK && ct_equal(out, gcm_in, size);
    for (uint32_t i = 0U; i < 8U; ++i) {
        ok = ok && out[size + i] == (uint8_t)(0xC3U + i);
    }
    return ok;
}

static void gcm_dma_tests(void) {
    const uintptr_t dma = (uintptr_t)FX1_FPGA_AES_DMA_CSR_BASE;
    fx1_log_hex("[CRYPTO] aes-dma VERSION", fx1_read32(dma + 0x00U));
    fx1_log_hex("[CRYPTO] aes-dma CAP", fx1_read32(dma + 0x04U));
    ct_check(neon_aes_gcm_dma_reachable(gcm_win_in, sizeof(gcm_win_in)) == 1U &&
                 neon_aes_gcm_dma_reachable(gcm_in, 16U) == 0U,
             "aes-gcm DMA window: .aes_dma reachable, SYSRAM not", (uint32_t)(uintptr_t)gcm_win_in);
    neon_status_t status = gcm_set_dma(1U, 0U);
    if (!ct_check(status == NEON_OK, "aes-gcm DMA path configured (controller answers)", status)) {
        gcm_set_path(NEON_AES_GCM_DATA_AXI);
        return;
    }
    /* One-word requests first (the FPGA team's first-transfer recommendation), then 16-word bursts. */
    uint32_t staged = hgcm.dma_staged;
    gcm_kat_tests("aes-gcm TC1-4 encrypt+decrypt, DMA staged, 1-word bursts");
    gcm_cross_tests("aes-gcm random lengths = mbedTLS, DMA staged, 1-word bursts");
    ct_check(hgcm.dma_staged > staged, "aes-gcm DMA staged path used", hgcm.dma_staged - staged);
    (void)gcm_set_dma(16U, 0U);
    gcm_kat_tests("aes-gcm TC1-4 encrypt+decrypt, DMA staged, 16-word bursts");
    gcm_auth_tests();
    gcm_cross_tests("aes-gcm random lengths = mbedTLS, DMA staged, 16-word bursts");

    uint8_t key[16];
    ct_fill(key, sizeof(key));
    (void)neon_aes_gcm_set_key(&hgcm, key, sizeof(key));
    (void)mbedtls_gcm_setkey(&gcm_sw_context, MBEDTLS_CIPHER_ID_AES, key, 128U);
    static const uint32_t cases[][2] = {{0U, 1U},     {12U, 13U},   {13U, 16U}, {12U, 1188U}, {12U, 1189U},
                                        {20U, 1190U}, {12U, 1191U}, {0U, 129U}, {0U, GCM_MAX_BYTES}};
    for (uint32_t beats = 1U; beats <= 16U; beats *= 16U) {
        (void)gcm_set_dma(beats, 0U);
        const uint32_t in_place = hgcm.dma_in_place;
        uint32_t failures = 0U;
        for (uint32_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            failures |= gcm_cross_window(cases[i][0], cases[i][1], 0U) ? 0U : (1UL << i);
            failures |= gcm_cross_window(cases[i][0], cases[i][1], 1U) ? 0U : (1UL << (i + 16U));
        }
        ct_check(failures == 0U,
                 beats == 1U ? "aes-gcm DMA in place (window), 1-word bursts, tail bytes kept"
                             : "aes-gcm DMA in place (window), 16-word bursts, tail bytes kept",
                 failures);
        ct_check(hgcm.dma_in_place - in_place >= 4U * (sizeof(cases) / sizeof(cases[0])),
                 "aes-gcm DMA zero-copy path used", hgcm.dma_in_place - in_place);
    }

    if (NEON_FX1_IRQ_Register(gcm_irq.source, GCM_IRQ_PRIORITY, gcm_isr, NULL) == pdPASS) {
        (void)gcm_set_dma(16U, 1U);
        const uint32_t before = gcm_irq.count;
        const int ok = gcm_cross_window(12U, 1189U, 1U) && gcm_cross(13U, 1500U, 0U);
        ct_check(ok && gcm_irq.count - before >= 3U, "aes-gcm DMA + end-of-message interrupt = mbedTLS",
                 gcm_irq.count - before);
        (void)NEON_FX1_IRQ_Unregister(gcm_irq.source, gcm_isr, NULL);
    }
    ct_log_value("aes-gcm dma_in_place", hgcm.dma_in_place);
    ct_log_value("aes-gcm dma_staged", hgcm.dma_staged);
    ct_log_value("aes-gcm dma_bypassed", hgcm.dma_bypassed);
    gcm_set_path(NEON_AES_GCM_DATA_AXI);
}

/* Encrypt + decrypt time of n bytes on the current path, buffers in and out. */
static void gcm_speed_one(const char *name, const uint8_t *in, uint8_t *out, uint32_t n) {
    uint8_t iv[NEON_AES_GCM_IV_BYTES];
    uint8_t tag[16];
    uint8_t aad[12];
    ct_fill(iv, sizeof(iv));
    ct_fill(aad, sizeof(aad));
    uint32_t start = ct_cycles();
    (void)neon_aes_gcm_encrypt(&hgcm, iv, aad, sizeof(aad), in, out, n, tag, sizeof(tag));
    const uint32_t hw = ct_cycles() - start;
    start = ct_cycles();
    (void)mbedtls_gcm_crypt_and_tag(&gcm_sw_context, MBEDTLS_GCM_ENCRYPT, n, iv, sizeof(iv), aad, sizeof(aad), gcm_in,
                                    gcm_sw, sizeof(tag), tag);
    ct_speed(name, n, hw, ct_cycles() - start);
}

static void gcm_dma_speed_tests(void) {
    static const uint32_t sizes[] = {64U, 256U, 1200U, GCM_MAX_BYTES};
    ct_fill(gcm_in, GCM_MAX_BYTES);
    memcpy(gcm_win_in, gcm_in, GCM_MAX_BYTES);
    if (gcm_set_dma(16U, 0U) != NEON_OK) {
        return;
    }
    for (uint32_t i = 0U; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        gcm_speed_one("aes128gcm_encrypt_dma_inplace", gcm_win_in, gcm_win_out, sizes[i]);
        gcm_speed_one("aes128gcm_encrypt_dma_staged", gcm_in, gcm_hw, sizes[i]);
    }
    (void)gcm_set_dma(1U, 0U);
    gcm_speed_one("aes128gcm_encrypt_dma_inplace_1beat", gcm_win_in, gcm_win_out, 1200U);
    gcm_set_path(NEON_AES_GCM_DATA_AXI);
    gcm_speed_one("aes128gcm_encrypt_axi_window_buf", gcm_win_in, gcm_win_out, 1200U);
    gcm_speed_one("aes128gcm_encrypt_axi", gcm_in, gcm_hw, 1200U);
}
#endif

static void gcm_speed_tests(void) {
    uint8_t iv[NEON_AES_GCM_IV_BYTES];
    uint8_t tag[16];
    uint8_t aad[13];
    ct_fill(iv, sizeof(iv));
    ct_fill(aad, sizeof(aad));
    ct_fill(gcm_in, GCM_MAX_BYTES);
    static const uint32_t sizes[] = {64U, 256U, 1024U, GCM_MAX_BYTES};
    for (uint32_t i = 0U; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        const uint32_t n = sizes[i];
        uint32_t start = ct_cycles();
        (void)neon_aes_gcm_encrypt(&hgcm, iv, aad, sizeof(aad), gcm_in, gcm_hw, n, tag, sizeof(tag));
        const uint32_t hw = ct_cycles() - start;
        start = ct_cycles();
        (void)mbedtls_gcm_crypt_and_tag(&gcm_sw_context, MBEDTLS_GCM_ENCRYPT, n, iv, sizeof(iv), aad, sizeof(aad),
                                        gcm_in, gcm_sw, sizeof(tag), tag);
        const uint32_t sw = ct_cycles() - start;
        ct_speed("aes128gcm_encrypt_axi", n, hw, sw);
        start = ct_cycles();
        (void)neon_aes_gcm_decrypt(&hgcm, iv, aad, sizeof(aad), gcm_sw, gcm_hw, n, tag, sizeof(tag));
        const uint32_t hw_dec = ct_cycles() - start;
        start = ct_cycles();
        (void)mbedtls_gcm_auth_decrypt(&gcm_sw_context, n, iv, sizeof(iv), aad, sizeof(aad), tag, sizeof(tag), gcm_sw,
                                       gcm_hw);
        const uint32_t sw_dec = ct_cycles() - start;
        ct_speed("aes128gcm_decrypt_axi", n, hw_dec, sw_dec);
    }
    gcm_set_path(NEON_AES_GCM_DATA_PIO);
    uint32_t start = ct_cycles();
    (void)neon_aes_gcm_encrypt(&hgcm, iv, aad, sizeof(aad), gcm_in, gcm_hw, GCM_MAX_BYTES, tag, sizeof(tag));
    const uint32_t hw = ct_cycles() - start;
    start = ct_cycles();
    (void)mbedtls_gcm_crypt_and_tag(&gcm_sw_context, MBEDTLS_GCM_ENCRYPT, GCM_MAX_BYTES, iv, sizeof(iv), aad,
                                    sizeof(aad), gcm_in, gcm_sw, sizeof(tag), tag);
    ct_speed("aes128gcm_encrypt_pio", GCM_MAX_BYTES, hw, ct_cycles() - start);
    gcm_set_path(NEON_AES_GCM_DATA_AXI);
}

uint32_t test_aes_gcm(void) {
    const uint32_t failures = ct_failures();
    ct_log("--- AES-128-GCM (aes_gcm/neon_aes_gcm.h) ---");
    fx1_log_hex("[CRYPTO] aes-gcm VERSION", fx1_read32(FX1_FPGA_AES_CSR_BASE + 0x00U));
    fx1_log_hex("[CRYPTO] aes-gcm CAP", fx1_read32(FX1_FPGA_AES_CSR_BASE + 0x04U));
    neon_status_t status = neon_aes_gcm_init(&hgcm, NEON_AES_GCM_0);
    if (!ct_check(status == NEON_OK, "aes-gcm init", status)) {
        return ct_failures() - failures;
    }
    neon_aes_gcm_handle_t second;
    ct_check(neon_aes_gcm_init(&second, NEON_AES_GCM_0) == NEON_BUSY, "aes-gcm second owner refused", 0U);
    mbedtls_gcm_init(&gcm_sw_context);
    ct_seed(0xAE5C0001UL);

    uint8_t iv[NEON_AES_GCM_IV_BYTES] = {0U};
    uint8_t tag[16];
    status = neon_aes_gcm_encrypt(&hgcm, iv, NULL, 0U, NULL, NULL, 0U, tag, sizeof(tag));
    ct_check(status == NEON_ERROR && hgcm.last_error == NEON_AES_GCM_ERROR_NO_KEY, "aes-gcm refuses without a key",
             status);
    uint8_t key256[32] = {0U};
    status = neon_aes_gcm_set_key(&hgcm, key256, sizeof(key256));
    ct_check(status == NEON_NOT_SUPPORTED, "aes-gcm 256-bit key not supported by this build", status);

    /* PIO first: a wrong assumption about the engine then ends in a timeout, not a stalled bus. */
    gcm_set_path(NEON_AES_GCM_DATA_PIO);
    gcm_kat_tests("aes-gcm TC1-4 encrypt+decrypt, PIO");
    gcm_cross_tests("aes-gcm random lengths = mbedTLS, PIO");
    gcm_set_path(NEON_AES_GCM_DATA_AXI);
    gcm_kat_tests("aes-gcm TC1-4 encrypt+decrypt, AXI window");
    gcm_auth_tests();
    gcm_cross_tests("aes-gcm random lengths = mbedTLS, AXI window");
    gcm_irq_tests();
#if defined(CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA)
    gcm_dma_tests();
#endif
    gcm_speed_tests();
#if defined(CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA)
    gcm_dma_speed_tests();
#endif

    mbedtls_gcm_free(&gcm_sw_context);
    status = neon_aes_gcm_deinit(&hgcm);
    ct_check(status == NEON_OK, "aes-gcm deinit", status);
    return ct_failures() - failures;
}
