/**
 * @file    neon_tls_ecdhe.c
 * @brief   ECDHE key pairs made ahead (CONFIG_NEON_MDF_TLS_ECDHE_POOL): mbedtls_ecdh_gen_public() replacement
 *          (MBEDTLS_ECDH_GEN_PUBLIC_ALT) that takes a pair made by neon_tls_ecdhe_refill().
 * @details A TLS 1.2 / DTLS 1.2 server makes its ephemeral key pair after the ClientHello names the group; on a
 *          slow CPU the scalar multiplication d*G is a large share of the handshake. One pair per group (X25519,
 *          P-256) waits in the pool; each is used once and the application's low-priority task makes the next.
 *          With an empty pool the pair is computed on the spot, as mbedTLS does.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_tls.h"
#include <string.h>

#include "FreeRTOS.h"
#include "semphr.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecp.h"
#include "mbedtls/entropy.h"

#if !defined(MBEDTLS_ECDH_GEN_PUBLIC_ALT)
#error "neon_tls_ecdhe.c needs MBEDTLS_ECDH_GEN_PUBLIC_ALT (CONFIG_NEON_MDF_TLS_ECDHE_POOL)"
#endif
#if defined(MBEDTLS_ECP_RESTARTABLE)
#error "the ECDHE pool replaces only the non-restartable key generation"
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define ECDHE_GROUPS 2U

/*==================================================================================================
*                                       LOCAL TYPES / STRUCTURES
==================================================================================================*/
typedef struct {
    mbedtls_ecp_group_id id;
    volatile int ready;
    mbedtls_mpi d;
    mbedtls_ecp_point Q;
} ecdhe_slot_t;

/*==================================================================================================
*                                          LOCAL VARIABLES
==================================================================================================*/
static ecdhe_slot_t ecdhe_slots[ECDHE_GROUPS] = {{MBEDTLS_ECP_DP_CURVE25519, 0, {0}, {{0}, {0}, {0}}},
                                                  {MBEDTLS_ECP_DP_SECP256R1, 0, {0}, {{0}, {0}, {0}}}};
static SemaphoreHandle_t ecdhe_lock;
static mbedtls_entropy_context ecdhe_entropy;
static mbedtls_ctr_drbg_context ecdhe_drbg;
static int ecdhe_ready;
static volatile uint32_t ecdhe_hits;
static volatile uint32_t ecdhe_misses;

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static int ecdhe_setup(void);
static int ecdhe_make(mbedtls_ecp_group *grp, mbedtls_mpi *d, mbedtls_ecp_point *Q,
                      int (*f_rng)(void *, unsigned char *, size_t), void *p_rng);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/* mbedTLS hook (MBEDTLS_ECDH_GEN_PUBLIC_ALT): a pair from the pool, else one computed now. */
int mbedtls_ecdh_gen_public(mbedtls_ecp_group *grp, mbedtls_mpi *d, mbedtls_ecp_point *Q,
                            int (*f_rng)(void *, unsigned char *, size_t), void *p_rng) {
    if (grp == NULL || d == NULL || Q == NULL) {
        return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    }
    if (ecdhe_lock != NULL && xSemaphoreTake(ecdhe_lock, portMAX_DELAY) == pdTRUE) {
        int ret = -1;
        for (uint32_t i = 0U; i < ECDHE_GROUPS; ++i) {
            ecdhe_slot_t *slot = &ecdhe_slots[i];
            if (slot->id == grp->id && slot->ready) {
                ret = mbedtls_mpi_copy(d, &slot->d);
                if (ret == 0) {
                    ret = mbedtls_ecp_copy(Q, &slot->Q);
                }
                slot->ready = 0; /* used once, whatever happened */
                break;
            }
        }
        (void)xSemaphoreGive(ecdhe_lock);
        if (ret == 0) {
            ++ecdhe_hits;
            return 0;
        }
    }
    ++ecdhe_misses;
    return ecdhe_make(grp, d, Q, f_rng, p_rng);
}

neon_status_t neon_tls_ecdhe_refill(void) {
    if (ecdhe_setup() != 0) {
        return NEON_ERROR;
    }
    for (uint32_t i = 0U; i < ECDHE_GROUPS; ++i) {
        ecdhe_slot_t *slot = &ecdhe_slots[i];
        if (slot->ready) {
            continue;
        }
        /* computed outside the lock: a handshake meanwhile computes its own pair */
        mbedtls_ecp_group grp;
        mbedtls_mpi d;
        mbedtls_ecp_point Q;
        mbedtls_ecp_group_init(&grp);
        mbedtls_mpi_init(&d);
        mbedtls_ecp_point_init(&Q);
        int ret = mbedtls_ecp_group_load(&grp, slot->id);
        if (ret == 0) {
            ret = ecdhe_make(&grp, &d, &Q, mbedtls_ctr_drbg_random, &ecdhe_drbg);
        }
        if (ret == 0 && xSemaphoreTake(ecdhe_lock, portMAX_DELAY) == pdTRUE) {
            if (!slot->ready) {
                ret = mbedtls_mpi_copy(&slot->d, &d);
                if (ret == 0) {
                    ret = mbedtls_ecp_copy(&slot->Q, &Q);
                }
                slot->ready = ret == 0 ? 1 : 0;
            }
            (void)xSemaphoreGive(ecdhe_lock);
        }
        mbedtls_mpi_free(&d);
        mbedtls_ecp_point_free(&Q);
        mbedtls_ecp_group_free(&grp);
        if (ret != 0) {
            return NEON_ERROR;
        }
    }
    return NEON_OK;
}

void neon_tls_ecdhe_get_stats(uint32_t *hits, uint32_t *misses) {
    if (hits != NULL) {
        *hits = ecdhe_hits;
    }
    if (misses != NULL) {
        *misses = ecdhe_misses;
    }
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* Lock, slots and the pool's own DRBG, once (called by the refilling task only). */
static int ecdhe_setup(void) {
    if (ecdhe_ready) {
        return 0;
    }
    for (uint32_t i = 0U; i < ECDHE_GROUPS; ++i) {
        mbedtls_mpi_init(&ecdhe_slots[i].d);
        mbedtls_ecp_point_init(&ecdhe_slots[i].Q);
    }
    mbedtls_entropy_init(&ecdhe_entropy);
    mbedtls_ctr_drbg_init(&ecdhe_drbg);
    const unsigned char personal[] = {'n', 'e', 'o', 'n', '_', 'e', 'c', 'd', 'h', 'e'};
    if (mbedtls_ctr_drbg_seed(&ecdhe_drbg, mbedtls_entropy_func, &ecdhe_entropy, personal, sizeof(personal)) != 0) {
        mbedtls_ctr_drbg_free(&ecdhe_drbg);
        mbedtls_entropy_free(&ecdhe_entropy);
        return -1;
    }
    ecdhe_lock = xSemaphoreCreateMutex();
    if (ecdhe_lock == NULL) {
        mbedtls_ctr_drbg_free(&ecdhe_drbg);
        mbedtls_entropy_free(&ecdhe_entropy);
        return -1;
    }
    ecdhe_ready = 1;
    return 0;
}

/* mbedTLS's own key generation: private key, then Q = d*G */
static int ecdhe_make(mbedtls_ecp_group *grp, mbedtls_mpi *d, mbedtls_ecp_point *Q,
                      int (*f_rng)(void *, unsigned char *, size_t), void *p_rng) {
    int ret = mbedtls_ecp_gen_privkey(grp, d, f_rng, p_rng);
    if (ret == 0) {
        ret = mbedtls_ecp_mul(grp, Q, d, &grp->G, f_rng, p_rng);
    }
    return ret;
}
