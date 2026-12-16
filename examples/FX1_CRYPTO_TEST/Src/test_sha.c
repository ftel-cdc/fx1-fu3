/**
 * @file    test_sha.c
 * @brief   SHA-256 engine through sha/neon_sha.h: FIPS 180-4 known answers, streaming splits and random lengths
 *          against mbedTLS, error paths, interrupt-driven digest wait (PLIC FX1_FPGA_IRQ_SHA) and speed.
 */
#include <string.h>

#include "crypto_test.h"
#include "fx1_fw.h"
#include "mbedtls/sha256.h"
#include "neon_freertos_fx1.h"
#include "sha/neon_sha.h"

#define SHA_MAX_BYTES 16384U
#define SHA_IRQ_PRIORITY 2U

static uint8_t sha_data[SHA_MAX_BYTES + 4U] __attribute__((aligned(4)));
static neon_sha_handle_t hsha;
static ct_irq_t sha_irq = {FX1_FPGA_IRQ_SHA, 0U, NULL};

typedef struct {
    const char *message;
    const char *digest_hex;
} sha_kat_t;

/* FIPS 180-4 / NIST CSRC examples. */
static const sha_kat_t sha_kats[] = {
    {"", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
    {"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
    {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
     "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
};

static BaseType_t sha_isr(void *user) {
    (void)user;
    BaseType_t woken = pdFALSE;
    if (neon_sha_irq_handler(&hsha) != 0U) {
        ++sha_irq.count;
        if (sha_irq.waiter != NULL) {
            vTaskNotifyGiveFromISR(sha_irq.waiter, &woken);
        }
    }
    return woken;
}

/* Hardware (one shot, at data + offset) against mbedTLS. */
static int sha_cross(uint32_t size_bytes, uint32_t offset) {
    uint8_t hw[NEON_SHA256_DIGEST_BYTES];
    uint8_t sw[NEON_SHA256_DIGEST_BYTES];
    ct_fill(&sha_data[offset], size_bytes);
    const neon_status_t status = neon_sha_compute(&hsha, NEON_SHA_ALGORITHM_SHA256, &sha_data[offset], size_bytes, hw,
                                                  sizeof(hw));
    (void)mbedtls_sha256(&sha_data[offset], size_bytes, sw, 0);
    return status == NEON_OK && ct_equal(hw, sw, sizeof(hw));
}

static void sha_kat_tests(void) {
    uint8_t digest[NEON_SHA256_DIGEST_BYTES];
    uint8_t expected[NEON_SHA256_DIGEST_BYTES];
    static const char *const names[] = {"sha256 FIPS empty", "sha256 FIPS abc", "sha256 FIPS 448-bit"};
    for (uint32_t i = 0U; i < sizeof(sha_kats) / sizeof(sha_kats[0]); ++i) {
        const neon_status_t status =
            neon_sha_compute(&hsha, NEON_SHA_ALGORITHM_SHA256, (const uint8_t *)sha_kats[i].message,
                             (uint32_t)strlen(sha_kats[i].message), digest, sizeof(digest));
        (void)ct_unhex(sha_kats[i].digest_hex, expected, sizeof(expected));
        if (!ct_check(status == NEON_OK && ct_equal(digest, expected, sizeof(digest)), names[i], status)) {
            ct_log_hex("got", digest, sizeof(digest));
        }
    }
    /* One million 'a', streamed in 1000 updates of 1000 bytes. */
    memset(sha_data, 'a', 1000U);
    neon_status_t status = neon_sha_start(&hsha, NEON_SHA_ALGORITHM_SHA256);
    for (uint32_t i = 0U; i < 1000U && status == NEON_OK; ++i) {
        status = neon_sha_update(&hsha, sha_data, 1000U);
    }
    if (status == NEON_OK) {
        status = neon_sha_finish(&hsha, digest, sizeof(digest));
    }
    (void)ct_unhex("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", expected, sizeof(expected));
    ct_check(status == NEON_OK && ct_equal(digest, expected, sizeof(digest)), "sha256 FIPS million a (streamed)",
             status);
}

static void sha_stream_tests(void) {
    uint8_t hw[NEON_SHA256_DIGEST_BYTES];
    uint8_t sw[NEON_SHA256_DIGEST_BYTES];
    static const uint32_t sizes[] = {1U, 2U, 3U, 4U, 5U, 55U, 56U, 57U, 63U, 64U, 65U, 119U, 120U, 128U, 1000U, 4096U};
    uint32_t mismatches = 0U;
    for (uint32_t i = 0U; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        mismatches |= sha_cross(sizes[i], 0U) ? 0U : (1UL << i);
        mismatches |= sha_cross(sizes[i], 1U + (i % 3U)) ? 0U : (1UL << (i + 16U));
    }
    ct_check(mismatches == 0U, "sha256 random lengths and alignments = mbedTLS", mismatches);

    /* The same 3000 bytes split into random chunks of 0..37 bytes. */
    ct_fill(sha_data, 3000U);
    (void)mbedtls_sha256(sha_data, 3000U, sw, 0);
    uint32_t failed_rounds = 0U;
    for (uint32_t round = 0U; round < 8U; ++round) {
        neon_status_t status = neon_sha_start(&hsha, NEON_SHA_ALGORITHM_SHA256);
        uint32_t offset = 0U;
        while (status == NEON_OK && offset < 3000U) {
            uint32_t chunk = ct_rand() % 38U;
            if (chunk > 3000U - offset) {
                chunk = 3000U - offset;
            }
            status = neon_sha_update(&hsha, &sha_data[offset], chunk);
            offset += chunk;
        }
        if (status == NEON_OK) {
            status = neon_sha_finish(&hsha, hw, sizeof(hw));
        }
        failed_rounds |= (status == NEON_OK && ct_equal(hw, sw, sizeof(hw))) ? 0U : (1UL << round);
    }
    ct_check(failed_rounds == 0U, "sha256 streaming, random chunk splits = mbedTLS", failed_rounds);
}

static void sha_error_tests(void) {
    uint8_t digest[NEON_SHA256_DIGEST_BYTES];
    neon_status_t status = neon_sha_update(&hsha, sha_data, 4U);
    ct_check(status == NEON_ERROR, "sha256 update without start refused", status);
    status = neon_sha_finish(&hsha, digest, sizeof(digest));
    ct_check(status == NEON_ERROR, "sha256 finish without start refused", status);
    status = neon_sha_start(&hsha, NEON_SHA_ALGORITHM_SHA512);
    ct_check(status == NEON_NOT_SUPPORTED, "sha512 not built: refused", status);
    status = neon_sha_start(&hsha, NEON_SHA_ALGORITHM_SHA256);
    const neon_status_t second = neon_sha_start(&hsha, NEON_SHA_ALGORITHM_SHA256);
    ct_check(status == NEON_OK && second == NEON_BUSY, "sha256 second start while open refused", second);
    (void)neon_sha_update(&hsha, sha_data, 100U);
    status = neon_sha_abort(&hsha);
    ct_check(status == NEON_OK, "sha256 abort", status);
    ct_check(sha_cross(77U, 0U), "sha256 after abort = mbedTLS", 0U);
}

static void sha_irq_tests(void) {
    if (NEON_FX1_IRQ_Register(sha_irq.source, SHA_IRQ_PRIORITY, sha_isr, NULL) != pdPASS) {
        ct_check(0, "sha256 PLIC registration", sha_irq.source);
        return;
    }
    const neon_sha_config_t config = {0U, NULL, NULL, ct_irq_arm, ct_irq_wait, &sha_irq};
    neon_status_t status = neon_sha_set_config(&hsha, &config);
    const uint32_t before = sha_irq.count;
    uint32_t mismatches = 0U;
    for (uint32_t i = 0U; i < 4U; ++i) {
        mismatches |= sha_cross(64U * (i + 1U) + i, 0U) ? 0U : (1UL << i);
    }
    mismatches |= sha_cross(SHA_MAX_BYTES, 0U) ? 0U : (1UL << 8);
    const uint32_t taken = sha_irq.count - before;
    ct_check(status == NEON_OK && mismatches == 0U, "sha256 interrupt mode = mbedTLS", mismatches);
    ct_check(taken >= 5U, "sha256 digest interrupts taken (PLIC 9)", taken);
    ct_log_value("sha256 interrupts", taken);
    const neon_sha_config_t polled = {0U, NULL, NULL, NULL, NULL, NULL};
    (void)neon_sha_set_config(&hsha, &polled);
    (void)NEON_FX1_IRQ_Unregister(sha_irq.source, sha_isr, NULL);
}

static void sha_speed_tests(void) {
    uint8_t digest[NEON_SHA256_DIGEST_BYTES];
    static const uint32_t sizes[] = {64U, 1024U, 4096U, SHA_MAX_BYTES};
    ct_fill(sha_data, SHA_MAX_BYTES);
    for (uint32_t i = 0U; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        uint32_t start = ct_cycles();
        (void)neon_sha_compute(&hsha, NEON_SHA_ALGORITHM_SHA256, sha_data, sizes[i], digest, sizeof(digest));
        const uint32_t hw = ct_cycles() - start;
        start = ct_cycles();
        (void)mbedtls_sha256(sha_data, sizes[i], digest, 0);
        const uint32_t sw = ct_cycles() - start;
        ct_speed("sha256", sizes[i], hw, sw);
    }
}

uint32_t test_sha(void) {
    const uint32_t failures = ct_failures();
    ct_log("--- SHA-256 (sha/neon_sha.h) ---");
    neon_status_t status = neon_sha_init(&hsha, NEON_SHA_0);
    if (!ct_check(status == NEON_OK, "sha init", status)) {
        return ct_failures() - failures;
    }
    neon_sha_handle_t second;
    ct_check(neon_sha_init(&second, NEON_SHA_0) == NEON_BUSY, "sha second owner refused", 0U);
    fx1_log_hex("[CRYPTO] sha CAP0", fx1_read32(FX1_FPGA_SHA_CSR_BASE));
    ct_seed(0x5A256001UL);
    sha_kat_tests();
    sha_stream_tests();
    sha_error_tests();
    sha_irq_tests();
    sha_speed_tests();
    status = neon_sha_deinit(&hsha);
    ct_check(status == NEON_OK, "sha deinit", status);
    return ct_failures() - failures;
}
