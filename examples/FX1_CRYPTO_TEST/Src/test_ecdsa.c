/**
 * @file    test_ecdsa.c
 * @brief   ECDSA P-256 engine through ecdsa/neon_ecdsa.h: deterministic-signature known answers (RFC 6979 key of
 *          A.2.5), which input kind the engine implements, verify verdicts, mbedTLS cross-checks in both
 *          directions, error paths, interrupt-driven operation (PLIC FX1_FPGA_IRQ_ECDSA) and speed.
 * @details The engine signs one 32-byte input block. The driver reports whether it signs SHA-256(block)
 *          (NEON_ECDSA_INPUT_MESSAGE, PDI profile1_crypto_1512/1712) or the block itself (NEON_ECDSA_INPUT_DIGEST,
 *          PDI profile1_1812 on: dsig "bypass internal hash in ECDSA mode"); by default its init finds out with one
 *          known-answer signature. The known answers below exist for both, so the test shows what the PDI really
 *          does and checks the driver claims the same. mbedTLS cross-checks hash the block first when the kind is
 *          MESSAGE.
 */
#include <string.h>

#include "crypto_test.h"
#include "ecdsa/neon_ecdsa.h"
#include "fx1_fw.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/sha256.h"
#include "neon_freertos_fx1.h"

#define ECDSA_IRQ_PRIORITY 2U
#define ECDSA_N 32U

static neon_ecdsa_handle_t hecdsa;
static ct_irq_t ecdsa_irq = {FX1_FPGA_IRQ_ECDSA, 0U, NULL};
static mbedtls_ecp_group ecdsa_group;

/* RFC 6979 A.2.5 private key and public key. */
static const char rfc_d_hex[] = "c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721";
static const char rfc_qx_hex[] = "60fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb6";
static const char rfc_qy_hex[] = "7903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299";

typedef struct {
    const char *name;
    const char *input_hex;   /* 32-byte input block */
    const char *message_rs;  /* r || s when the engine signs SHA-256(input) */
    const char *digest_rs;   /* r || s when the engine signs input as the digest */
} ecdsa_kat_t;

/* Expected values: RFC 6979 A.2.5 ("sample" digest kind) and host OpenSSL deterministic ECDSA (others). */
static const ecdsa_kat_t ecdsa_kats[] = {
    {"ecdsa KAT input = SHA-256(\"sample\")", "af2bdbe1aa9b6ec1e2ade1d694f41fc71a831d0268e9891562113d8a62add1bf",
     "44befe56ca0d17ded19ba8dc1f0af32ab343b75df02eb38f79eed2182bd968d6"
     "d6b9d03d93f6c314fa401f5ca95bf1bba29734ee4d1e5aa018e568ed48832bdd",
     "efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716"
     "f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8"},
    {"ecdsa KAT input = 00..1f", "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f",
     "ea20f14d733b6ec80581abd0f69518844d6b9bb61d2c7159c6a42336b07d2d81"
     "eeba16752915ce08aa5cdbe935b119d1d1efbadbcb056e6bc568db849f72caa4",
     "cc18119d75df00f03a3a13ca383a2321cafdd796cad2517a4e027459181e1101"
     "7131e6a9f9c043ad418f0d62f681104aecd098cecb2c8b690d0ee804f819e26c"},
};

static BaseType_t ecdsa_isr(void *user) {
    (void)user;
    BaseType_t woken = pdFALSE;
    if (neon_ecdsa_irq_handler(&hecdsa) != 0U) {
        ++ecdsa_irq.count;
        if (ecdsa_irq.waiter != NULL) {
            vTaskNotifyGiveFromISR(ecdsa_irq.waiter, &woken);
        }
    }
    return woken;
}

/* e input of mbedTLS for an engine input block: SHA-256(block) or the block itself. */
static void ecdsa_hash_of(const uint8_t input[ECDSA_N], uint8_t hash[ECDSA_N]) {
    if (neon_ecdsa_get_input_kind(&hecdsa) == NEON_ECDSA_INPUT_MESSAGE) {
        (void)mbedtls_sha256(input, ECDSA_N, hash, 0);
    } else {
        memcpy(hash, input, ECDSA_N);
    }
}

/* Public key X || Y of d (software: the engine has no key generation). */
static int ecdsa_public_key(const uint8_t d[ECDSA_N], uint8_t q[2U * ECDSA_N]) {
    mbedtls_mpi m;
    mbedtls_ecp_point p;
    uint8_t buffer[1U + 2U * ECDSA_N];
    size_t length = 0U;
    mbedtls_mpi_init(&m);
    mbedtls_ecp_point_init(&p);
    int ret = mbedtls_mpi_read_binary(&m, d, ECDSA_N);
    if (ret == 0) {
        ret = mbedtls_ecp_mul(&ecdsa_group, &p, &m, &ecdsa_group.G, ct_mbedtls_rng, NULL);
    }
    if (ret == 0) {
        ret = mbedtls_ecp_point_write_binary(&ecdsa_group, &p, MBEDTLS_ECP_PF_UNCOMPRESSED, &length, buffer,
                                             sizeof(buffer));
    }
    if (ret == 0) {
        memcpy(q, &buffer[1], 2U * ECDSA_N);
    }
    mbedtls_mpi_free(&m);
    mbedtls_ecp_point_free(&p);
    return ret;
}

/* mbedTLS verify of r || s over hash with public key X || Y: 0 = valid. */
static int ecdsa_sw_verify(const uint8_t q[2U * ECDSA_N], const uint8_t hash[ECDSA_N], const uint8_t rs[2U * ECDSA_N]) {
    mbedtls_ecp_point p;
    mbedtls_mpi r;
    mbedtls_mpi s;
    uint8_t buffer[1U + 2U * ECDSA_N];
    buffer[0] = 0x04U;
    memcpy(&buffer[1], q, 2U * ECDSA_N);
    mbedtls_ecp_point_init(&p);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    int ret = mbedtls_ecp_point_read_binary(&ecdsa_group, &p, buffer, sizeof(buffer));
    if (ret == 0) {
        ret = mbedtls_mpi_read_binary(&r, rs, ECDSA_N);
    }
    if (ret == 0) {
        ret = mbedtls_mpi_read_binary(&s, &rs[ECDSA_N], ECDSA_N);
    }
    if (ret == 0) {
        ret = mbedtls_ecdsa_verify(&ecdsa_group, hash, ECDSA_N, &p, &r, &s);
    }
    mbedtls_ecp_point_free(&p);
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    return ret;
}

/* mbedTLS sign of hash with d: deterministic (det != 0, RFC 6979) or random k. */
static int ecdsa_sw_sign(const uint8_t d[ECDSA_N], const uint8_t hash[ECDSA_N], uint8_t rs[2U * ECDSA_N], int det) {
    mbedtls_mpi m;
    mbedtls_mpi r;
    mbedtls_mpi s;
    mbedtls_mpi_init(&m);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    int ret = mbedtls_mpi_read_binary(&m, d, ECDSA_N);
    if (ret == 0) {
        ret = det ? mbedtls_ecdsa_sign_det_ext(&ecdsa_group, &r, &s, &m, hash, ECDSA_N, MBEDTLS_MD_SHA256,
                                               ct_mbedtls_rng, NULL)
                  : mbedtls_ecdsa_sign(&ecdsa_group, &r, &s, &m, hash, ECDSA_N, ct_mbedtls_rng, NULL);
    }
    if (ret == 0) {
        ret = mbedtls_mpi_write_binary(&r, rs, ECDSA_N);
    }
    if (ret == 0) {
        ret = mbedtls_mpi_write_binary(&s, &rs[ECDSA_N], ECDSA_N);
    }
    mbedtls_mpi_free(&m);
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    return ret;
}

static void ecdsa_kat_tests(const uint8_t d[ECDSA_N], const uint8_t q[2U * ECDSA_N]) {
    uint8_t input[ECDSA_N];
    uint8_t rs[2U * ECDSA_N];
    uint8_t expected_message[2U * ECDSA_N];
    uint8_t expected_digest[2U * ECDSA_N];
    const neon_ecdsa_input_t claimed = neon_ecdsa_get_input_kind(&hecdsa);
    for (uint32_t i = 0U; i < sizeof(ecdsa_kats) / sizeof(ecdsa_kats[0]); ++i) {
        (void)ct_unhex(ecdsa_kats[i].input_hex, input, sizeof(input));
        (void)ct_unhex(ecdsa_kats[i].message_rs, expected_message, sizeof(expected_message));
        (void)ct_unhex(ecdsa_kats[i].digest_rs, expected_digest, sizeof(expected_digest));
        const neon_status_t status = neon_ecdsa_sign(&hecdsa, NEON_ECDSA_CURVE_P256, d, input, rs);
        const int is_message = status == NEON_OK && ct_equal(rs, expected_message, sizeof(rs));
        const int is_digest = status == NEON_OK && ct_equal(rs, expected_digest, sizeof(rs));
        if (i == 0U) {
            ct_log(is_message  ? "ecdsa engine signs SHA-256(input block) (input kind MESSAGE)"
                   : is_digest ? "ecdsa engine signs the input block as the digest (input kind DIGEST)"
                               : "ecdsa engine signature matches neither input kind");
        }
        const int ok = claimed == NEON_ECDSA_INPUT_MESSAGE ? is_message : is_digest;
        if (!ct_check(ok, ecdsa_kats[i].name, status != NEON_OK ? (uint32_t)status : hecdsa.last_error)) {
            ct_log_hex("got r||s", rs, sizeof(rs));
        }
        uint32_t valid = 0U;
        neon_status_t verify = neon_ecdsa_verify(&hecdsa, NEON_ECDSA_CURVE_P256, q, input,
                                                 claimed == NEON_ECDSA_INPUT_MESSAGE ? expected_message
                                                                                     : expected_digest,
                                                 &valid);
        ct_check(verify == NEON_OK && valid == 1U, "ecdsa verify of the KAT signature: valid", verify);
    }
}

static void ecdsa_verdict_tests(const uint8_t d[ECDSA_N], const uint8_t q[2U * ECDSA_N]) {
    uint8_t input[ECDSA_N];
    uint8_t rs[2U * ECDSA_N];
    uint8_t bad[2U * ECDSA_N];
    uint32_t valid = 1U;
    ct_fill(input, sizeof(input));
    (void)neon_ecdsa_sign(&hecdsa, NEON_ECDSA_CURVE_P256, d, input, rs);

    input[5] ^= 0x01U;
    neon_status_t status = neon_ecdsa_verify(&hecdsa, NEON_ECDSA_CURVE_P256, q, input, rs, &valid);
    ct_check(status == NEON_OK && valid == 0U, "ecdsa verify, input bit flipped: invalid", status);
    input[5] ^= 0x01U;
    memcpy(bad, rs, sizeof(bad));
    bad[ECDSA_N - 1U] ^= 0x80U;
    status = neon_ecdsa_verify(&hecdsa, NEON_ECDSA_CURVE_P256, q, input, bad, &valid);
    ct_check(status == NEON_OK && valid == 0U, "ecdsa verify, r changed: invalid", status);
    memset(&bad[ECDSA_N], 0, ECDSA_N); /* s = 0 */
    memcpy(bad, rs, ECDSA_N);
    status = neon_ecdsa_verify(&hecdsa, NEON_ECDSA_CURVE_P256, q, input, bad, &valid);
    ct_check(status == NEON_OK && valid == 0U, "ecdsa verify, s = 0: invalid without error", status);
    uint8_t off_curve[2U * ECDSA_N];
    memcpy(off_curve, q, sizeof(off_curve));
    off_curve[2U * ECDSA_N - 1U] ^= 0x01U;
    status = neon_ecdsa_verify(&hecdsa, NEON_ECDSA_CURVE_P256, off_curve, input, rs, &valid);
    ct_check(status == NEON_OK && valid == 0U, "ecdsa verify, public key off the curve: invalid", status);
    status = neon_ecdsa_verify(&hecdsa, NEON_ECDSA_CURVE_P256, q, input, rs, &valid);
    ct_check(status == NEON_OK && valid == 1U, "ecdsa verify after the invalid ones: valid", status);

    uint8_t zero[ECDSA_N];
    memset(zero, 0, sizeof(zero));
    status = neon_ecdsa_sign(&hecdsa, NEON_ECDSA_CURVE_P256, zero, input, rs);
    ct_check(status == NEON_INVALID_PARAM && (hecdsa.last_error & NEON_ECDSA_ERROR_BAD_KEY) != 0U,
             "ecdsa sign with d = 0 refused (BAD_KEY)", hecdsa.last_error);
    static const char n_hex[] = "ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551";
    uint8_t n[ECDSA_N];
    (void)ct_unhex(n_hex, n, sizeof(n));
    status = neon_ecdsa_sign(&hecdsa, NEON_ECDSA_CURVE_P256, n, input, rs);
    ct_check(status == NEON_INVALID_PARAM, "ecdsa sign with d = n refused", hecdsa.last_error);
    status = neon_ecdsa_sign(&hecdsa, NEON_ECDSA_CURVE_P256, d, input, rs);
    ct_check(status == NEON_OK, "ecdsa sign after the refused keys", status);
}

/* Random keys and inputs: hardware sign -> mbedTLS verify, mbedTLS sign -> hardware verify, and the
 * deterministic signatures of both must be identical. */
static void ecdsa_cross_tests(void) {
    uint32_t failures = 0U;
    for (uint32_t i = 0U; i < 4U; ++i) {
        uint8_t d[ECDSA_N];
        uint8_t q[2U * ECDSA_N];
        uint8_t input[ECDSA_N];
        uint8_t hash[ECDSA_N];
        uint8_t hw[2U * ECDSA_N];
        uint8_t sw[2U * ECDSA_N];
        uint32_t valid = 0U;
        ct_fill(d, sizeof(d));
        d[0] &= 0x7FU; /* < n */
        ct_fill(input, sizeof(input));
        ecdsa_hash_of(input, hash);
        if (ecdsa_public_key(d, q) != 0) {
            failures |= 1UL << (8U * i);
            continue;
        }
        if (neon_ecdsa_sign(&hecdsa, NEON_ECDSA_CURVE_P256, d, input, hw) != NEON_OK ||
            ecdsa_sw_verify(q, hash, hw) != 0) {
            failures |= 2UL << (8U * i);
        }
        if (ecdsa_sw_sign(d, hash, sw, 1) != 0 || !ct_equal(hw, sw, sizeof(hw))) {
            failures |= 4UL << (8U * i);
        }
        if (ecdsa_sw_sign(d, hash, sw, 0) != 0 ||
            neon_ecdsa_verify(&hecdsa, NEON_ECDSA_CURVE_P256, q, input, sw, &valid) != NEON_OK || valid != 1U) {
            failures |= 8UL << (8U * i);
        }
        memset(d, 0, sizeof(d));
    }
    ct_check(failures == 0U, "ecdsa random keys: hw sign = mbedTLS det sign, cross verify both ways", failures);
}

static void ecdsa_irq_tests(const uint8_t d[ECDSA_N], const uint8_t q[2U * ECDSA_N]) {
    if (NEON_FX1_IRQ_Register(ecdsa_irq.source, ECDSA_IRQ_PRIORITY, ecdsa_isr, NULL) != pdPASS) {
        ct_check(0, "ecdsa PLIC registration", ecdsa_irq.source);
        return;
    }
    const neon_ecdsa_config_t config = {0U, NULL, NULL, ct_irq_arm, ct_irq_wait, &ecdsa_irq};
    neon_status_t status = neon_ecdsa_set_config(&hecdsa, &config);
    const uint32_t before = ecdsa_irq.count;
    uint8_t input[ECDSA_N];
    uint8_t rs[2U * ECDSA_N];
    uint8_t hash[ECDSA_N];
    uint32_t valid = 0U;
    ct_fill(input, sizeof(input));
    ecdsa_hash_of(input, hash);
    if (status == NEON_OK) {
        status = neon_ecdsa_sign(&hecdsa, NEON_ECDSA_CURVE_P256, d, input, rs);
    }
    if (status == NEON_OK) {
        status = neon_ecdsa_verify(&hecdsa, NEON_ECDSA_CURVE_P256, q, input, rs, &valid);
    }
    const uint32_t taken = ecdsa_irq.count - before;
    ct_check(status == NEON_OK && valid == 1U && ecdsa_sw_verify(q, hash, rs) == 0,
             "ecdsa interrupt mode sign + verify", status);
    ct_check(taken >= 2U, "ecdsa completion interrupts taken (PLIC 8)", taken);
    ct_log_value("ecdsa interrupts", taken);
    const neon_ecdsa_config_t polled = {0U, NULL, NULL, NULL, NULL, NULL};
    (void)neon_ecdsa_set_config(&hecdsa, &polled);
    (void)NEON_FX1_IRQ_Unregister(ecdsa_irq.source, ecdsa_isr, NULL);
}

static void ecdsa_speed_tests(const uint8_t d[ECDSA_N], const uint8_t q[2U * ECDSA_N]) {
    uint8_t input[ECDSA_N];
    uint8_t hash[ECDSA_N];
    uint8_t rs[2U * ECDSA_N];
    uint32_t valid = 0U;
    ct_fill(input, sizeof(input));
    ecdsa_hash_of(input, hash);
    uint32_t start = ct_cycles();
    (void)neon_ecdsa_sign(&hecdsa, NEON_ECDSA_CURVE_P256, d, input, rs);
    const uint32_t hw_sign = ct_cycles() - start;
    start = ct_cycles();
    (void)ecdsa_sw_sign(d, hash, rs, 1);
    const uint32_t sw_sign = ct_cycles() - start;
    ct_speed("ecdsa_p256_sign", 0U, hw_sign, sw_sign);
    start = ct_cycles();
    (void)neon_ecdsa_verify(&hecdsa, NEON_ECDSA_CURVE_P256, q, input, rs, &valid);
    const uint32_t hw_verify = ct_cycles() - start;
    start = ct_cycles();
    (void)ecdsa_sw_verify(q, hash, rs);
    const uint32_t sw_verify = ct_cycles() - start;
    ct_speed("ecdsa_p256_verify", 0U, hw_verify, sw_verify);
}

uint32_t test_ecdsa(void) {
    const uint32_t failures = ct_failures();
    uint8_t d[ECDSA_N];
    uint8_t q[2U * ECDSA_N];
    uint8_t expected_q[2U * ECDSA_N];

    ct_log("--- ECDSA P-256 (ecdsa/neon_ecdsa.h) ---");
    fx1_log_hex("[CRYPTO] ecdsa VERSION", fx1_read32(FX1_FPGA_ECDSA_CSR_BASE));
    const uint32_t init_start = ct_cycles();
    neon_status_t status = neon_ecdsa_init(&hecdsa, NEON_ECDSA_0);
    const uint32_t init_cycles = ct_cycles() - init_start;
    if (!ct_check(status == NEON_OK, "ecdsa init", status)) {
        return ct_failures() - failures;
    }
    ct_log(neon_ecdsa_get_input_kind(&hecdsa) == NEON_ECDSA_INPUT_DIGEST ? "ecdsa driver input kind: DIGEST (e = input)"
                                                                         : "ecdsa driver input kind: MESSAGE");
    ct_log_value("ecdsa init cycles (incl. input-kind probe)", init_cycles);
    neon_ecdsa_handle_t second;
    ct_check(neon_ecdsa_init(&second, NEON_ECDSA_0) == NEON_BUSY, "ecdsa second owner refused", 0U);
    mbedtls_ecp_group_init(&ecdsa_group);
    (void)mbedtls_ecp_group_load(&ecdsa_group, MBEDTLS_ECP_DP_SECP256R1);
    ct_seed(0xEC256001UL);

    (void)ct_unhex(rfc_d_hex, d, sizeof(d));
    (void)ct_unhex(rfc_qx_hex, expected_q, ECDSA_N);
    (void)ct_unhex(rfc_qy_hex, &expected_q[ECDSA_N], ECDSA_N);
    ct_check(ecdsa_public_key(d, q) == 0 && ct_equal(q, expected_q, sizeof(q)), "ecdsa RFC 6979 public key (mbedTLS)",
             0U);
    ecdsa_kat_tests(d, q);
    ecdsa_verdict_tests(d, q);
    ecdsa_cross_tests();
    ecdsa_irq_tests(d, q);
    ecdsa_speed_tests(d, q);

    memset(d, 0, sizeof(d));
    mbedtls_ecp_group_free(&ecdsa_group);
    status = neon_ecdsa_deinit(&hecdsa);
    ct_check(status == NEON_OK, "ecdsa deinit", status);
    return ct_failures() - failures;
}
