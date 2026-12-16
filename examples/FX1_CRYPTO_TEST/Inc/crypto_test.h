/**
 * @file    crypto_test.h
 * @brief   FX1_CRYPTO_TEST: shared test helpers (console, checks, timing, test data) and the test entry points.
 */
#ifndef CRYPTO_TEST_H
#define CRYPTO_TEST_H

#include <stdint.h>

#include "FreeRTOS.h"
#include "task.h"

/* Console: "[CRYPTO] text". */
void ct_log(const char *text);
/* "[CRYPTO] text value" (decimal). */
void ct_log_value(const char *text, uint32_t value);
/* "[CRYPTO] label: hex bytes". */
void ct_log_hex(const char *label, const uint8_t *data, uint32_t size_bytes);
/* Count one check; prints "[CRYPTO] PASS name" or "[CRYPTO] FAIL name (detail)". Returns ok. */
int ct_check(int ok, const char *name, uint32_t detail);
/* Checks and failures so far. */
uint32_t ct_checks(void);
uint32_t ct_failures(void);

/* CPU cycles (mcycle, 100 MHz). */
uint32_t ct_cycles(void);
/* Speed line: "[CRYPTO] SPEED name bytes hw_cycles sw_cycles hw_kbps sw_kbps x(sw/hw)". bytes 0 = operation. */
void ct_speed(const char *name, uint32_t size_bytes, uint32_t hw_cycles, uint32_t sw_cycles);

/* Deterministic test data (xorshift32), reseeded by ct_seed(). */
void ct_seed(uint32_t seed);
uint32_t ct_rand(void);
void ct_fill(uint8_t *data, uint32_t size_bytes);
/* mbedTLS f_rng from ct_rand (test only, not a secure random source). */
int ct_mbedtls_rng(void *context, unsigned char *output, size_t size_bytes);
/* Hex string (no separators) -> bytes; returns the byte count. */
uint32_t ct_unhex(const char *hex, uint8_t *out, uint32_t max_bytes);
/* 1 when equal. */
int ct_equal(const uint8_t *a, const uint8_t *b, uint32_t size_bytes);

/* Interrupt glue of main.c: the driver wait callbacks (task notification) and per-source counters. */
typedef struct {
    uint32_t source;          /* PLIC source ID. */
    volatile uint32_t count;  /* Interrupts taken. */
    TaskHandle_t waiter;      /* Task to notify, set by the arm callback. */
} ct_irq_t;
int ct_irq_arm(void *context);
int ct_irq_wait(void *context, uint32_t timeout_us);
void ct_yield(void *context, uint32_t delay_us);

/* Test groups; each returns the number of failed checks. */
uint32_t test_chacha20(void);
uint32_t test_sha(void);
uint32_t test_aes_gcm(void);
uint32_t test_ecdsa(void);

#endif /* CRYPTO_TEST_H */
