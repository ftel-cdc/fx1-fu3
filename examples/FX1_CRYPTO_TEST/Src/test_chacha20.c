/**
 * @file    test_chacha20.c
 * @brief   ChaCha20 engine through chacha20/neon_chacha20.h: RFC 8439 known answers, mbedTLS cross-check,
 *          argument checks and speed.
 */
#include <string.h>

#include "crypto_test.h"
#include "chacha20/neon_chacha20.h"
#include "mbedtls/chacha20.h"

#define CHACHA_MAX_BYTES 4096U

static uint8_t chacha_in[CHACHA_MAX_BYTES + 4U] __attribute__((aligned(4)));
static uint8_t chacha_hw[CHACHA_MAX_BYTES + 4U] __attribute__((aligned(4)));
static uint8_t chacha_sw[CHACHA_MAX_BYTES + 4U] __attribute__((aligned(4)));

/* RFC 8439 section 2.3.2: key 00..1f, nonce 000000090000004a00000000, counter 1. */
static const char rfc_block_hex[] = "10f1e7e4d13b5915500fdd1fa32071c4c7d1f4c733c068030422aa9ac3d46c4e"
                                    "d2826446079faa0914c2d705d98b02a2b5129cd1de164eb9cbd083e8a2503c4e";
/* RFC 8439 section 2.4.2: key 00..1f, nonce 000000000000004a00000000, counter 1. */
static const char rfc_plain[] = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for "
                                "the future, sunscreen would be it.";
static const char rfc_cipher_hex[] = "6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0b"
                                     "f91b65c5524733ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d8"
                                     "07ca0dbf500d6a6156a38e088a22b65e52bc514d16ccf806818ce91ab7793736"
                                     "5af90bbf74a35be6b40b8eedf2785e42874d";

static uint32_t chacha_cross(neon_chacha20_handle_t *hchacha, const uint8_t key[32], uint32_t size_bytes,
                             uint32_t offset) {
    uint8_t nonce[NEON_CHACHA20_NONCE_BYTES];
    ct_fill(nonce, sizeof(nonce));
    const uint32_t counter = ct_rand() & 0xFFFFU;
    ct_fill(&chacha_in[offset], size_bytes);
    neon_status_t status = neon_chacha20_crypt(hchacha, nonce, counter, &chacha_in[offset], &chacha_hw[offset],
                                               size_bytes);
    int ret = mbedtls_chacha20_crypt(key, nonce, counter, size_bytes, &chacha_in[offset], chacha_sw);
    return status == NEON_OK && ret == 0 && ct_equal(&chacha_hw[offset], chacha_sw, size_bytes);
}

uint32_t test_chacha20(void) {
    const uint32_t failures = ct_failures();
    uint8_t key[NEON_CHACHA20_KEY_BYTES];
    uint8_t nonce[NEON_CHACHA20_NONCE_BYTES];
    uint8_t block[NEON_CHACHA20_BLOCK_BYTES];
    uint8_t expected[sizeof(rfc_plain)];
    neon_chacha20_handle_t hchacha;

    ct_log("--- ChaCha20 (chacha20/neon_chacha20.h) ---");
    neon_status_t status = neon_chacha20_init(&hchacha, NEON_CHACHA20_0);
    if (!ct_check(status == NEON_OK, "chacha20 init", status)) {
        return ct_failures() - failures;
    }
    neon_chacha20_handle_t second;
    ct_check(neon_chacha20_init(&second, NEON_CHACHA20_0) == NEON_BUSY, "chacha20 second owner refused", 0U);
    for (uint32_t i = 0U; i < sizeof(key); ++i) {
        key[i] = (uint8_t)i;
    }
    (void)ct_unhex("000000090000004a00000000", nonce, sizeof(nonce));
    status = neon_chacha20_block(&hchacha, nonce, 1U, block);
    ct_check(status == NEON_ERROR, "chacha20 refuses to run without a key", status);

    status = neon_chacha20_set_key(&hchacha, key);
    ct_check(status == NEON_OK, "chacha20 set_key", status);
    status = neon_chacha20_block(&hchacha, nonce, 1U, block);
    (void)ct_unhex(rfc_block_hex, expected, sizeof(expected));
    if (!ct_check(status == NEON_OK && ct_equal(block, expected, sizeof(block)), "chacha20 RFC 8439 2.3.2 block",
                  status)) {
        ct_log_hex("got", block, sizeof(block));
    }

    /* RFC 8439 2.4.2: aligned, unaligned (offset 1 and 3) and in place. */
    const uint32_t size = (uint32_t)strlen(rfc_plain);
    (void)ct_unhex("000000000000004a00000000", nonce, sizeof(nonce));
    (void)ct_unhex(rfc_cipher_hex, expected, sizeof(expected));
    status = neon_chacha20_crypt(&hchacha, nonce, 1U, (const uint8_t *)rfc_plain, chacha_hw, size);
    ct_check(status == NEON_OK && ct_equal(chacha_hw, expected, size), "chacha20 RFC 8439 2.4.2 encrypt", status);
    memcpy(&chacha_in[1], rfc_plain, size);
    status = neon_chacha20_crypt(&hchacha, nonce, 1U, &chacha_in[1], &chacha_hw[3], size);
    ct_check(status == NEON_OK && ct_equal(&chacha_hw[3], expected, size), "chacha20 2.4.2 unaligned", status);
    memcpy(chacha_in, expected, size);
    status = neon_chacha20_crypt(&hchacha, nonce, 1U, chacha_in, chacha_in, size);
    ct_check(status == NEON_OK && ct_equal(chacha_in, (const uint8_t *)rfc_plain, size),
             "chacha20 2.4.2 decrypt in place", status);

    /* Counter limits: the last block may use 0xFFFFFFFF, one byte more must be refused. */
    status = neon_chacha20_crypt(&hchacha, nonce, 0xFFFFFFFFUL, chacha_in, chacha_hw, 64U);
    ct_check(status == NEON_OK, "chacha20 counter 0xFFFFFFFF, 64 bytes", status);
    status = neon_chacha20_crypt(&hchacha, nonce, 0xFFFFFFFFUL, chacha_in, chacha_hw, 65U);
    ct_check(status == NEON_INVALID_PARAM, "chacha20 counter wrap refused", status);

    /* Random key, lengths 0..4096 at aligned and odd offsets against mbedTLS. */
    ct_seed(0xC4AC4A20UL);
    ct_fill(key, sizeof(key));
    (void)neon_chacha20_set_key(&hchacha, key);
    static const uint32_t sizes[] = {0U, 1U, 3U, 4U, 63U, 64U, 65U, 127U, 128U, 129U, 1000U, 1500U, 4096U};
    uint32_t mismatches = 0U;
    for (uint32_t i = 0U; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        mismatches += chacha_cross(&hchacha, key, sizes[i], 0U) ? 0U : (1UL << i);
        mismatches += chacha_cross(&hchacha, key, sizes[i], 1U + (i % 3U)) ? 0U : (1UL << (i + 16U));
    }
    ct_check(mismatches == 0U, "chacha20 random lengths = mbedTLS", mismatches);

    /* Speed: one call each. */
    static const uint32_t speed_sizes[] = {64U, 256U, 1024U, 4096U};
    for (uint32_t i = 0U; i < sizeof(speed_sizes) / sizeof(speed_sizes[0]); ++i) {
        const uint32_t n = speed_sizes[i];
        uint32_t start = ct_cycles();
        (void)neon_chacha20_crypt(&hchacha, nonce, 1U, chacha_in, chacha_hw, n);
        const uint32_t hw = ct_cycles() - start;
        start = ct_cycles();
        (void)mbedtls_chacha20_crypt(key, nonce, 1U, n, chacha_in, chacha_sw);
        const uint32_t sw = ct_cycles() - start;
        ct_speed("chacha20", n, hw, sw);
    }

    status = neon_chacha20_deinit(&hchacha);
    ct_check(status == NEON_OK && neon_chacha20_get_state(&hchacha) == NEON_CHACHA20_STATE_RESET,
             "chacha20 deinit", status);
    return ct_failures() - failures;
}
