/**
 * @file    neon_net_time.h
 * @brief   Neon network manager: UNIX wall clock, set by SNTP (lwIP apps/sntp) or by the application.
 * @details The clock is an offset added to the CPU time base (fx1_mtime): it never steps backwards between two
 *          synchronisations, and reads cost no lwIP call. Until the first synchronisation it is not set
 *          (neon_net_time_get() returns NEON_ERROR, neon_net_time_unix() returns 0): protocols that check
 *          timestamps or certificate dates must wait for it (neon_net_time_wait()).
 *          SNTP (CONFIG_NEON_MDF_NET_SNTP): lwIP's client in poll mode, up to two servers (names need
 *          CONFIG_NEON_MDF_NET_DNS), response checked against the request (server address and port, originate
 *          timestamp) and corrected for the round trip; the clock is set at every answer
 *          (CONFIG_NEON_MDF_NET_SNTP_UPDATE_S apart).
 * @note    FreeRTOS tasks or the bare-metal main loop; not ISR-safe. neon_net_sntp_start() needs a started
 *          neon_net (the tcpip thread runs the client).
 */
#ifndef __NEON_NET_TIME_H__
#define __NEON_NET_TIME_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stdint.h>
#include "neon_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
/** Largest number of SNTP servers neon_net_sntp_start() takes (lwIP SNTP_MAX_SERVERS). */
#define NEON_NET_SNTP_SERVERS_MAX 2U
/** Longest SNTP server name kept, without the terminator. */
#define NEON_NET_SNTP_NAME_MAX_BYTES 63U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/** Origin of the last setting of the clock. */
typedef enum {
    NEON_NET_TIME_SOURCE_NONE = 0, /**< Never set. */
    NEON_NET_TIME_SOURCE_SNTP = 1,
    NEON_NET_TIME_SOURCE_APP = 2, /**< neon_net_time_set() (console, RTC, another protocol). */
} neon_net_time_source_t;

/** Clock state (neon_net_time_get_info). */
typedef struct neon_net_time_info_s {
    neon_net_time_source_t source;
    uint32_t sets;            /**< Settings since boot (SNTP answers included). */
    uint32_t last_set_unix;   /**< UNIX time written by the last setting. */
    int32_t last_step_ms;     /**< Correction of the last setting against the running clock (0 at the first). */
} neon_net_time_info_t;

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/**
 * @brief Set the wall clock.
 * @param[in] unix_seconds Seconds since 1970-01-01 UTC (must be after 2020-01-01).
 * @param[in] microseconds 0..999999.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_net_time_set(uint32_t unix_seconds, uint32_t microseconds);
/**
 * @brief Read the wall clock.
 * @param[out] unix_seconds Seconds since 1970-01-01 UTC.
 * @param[out] microseconds 0..999999 (may be NULL).
 * @return NEON_OK, NEON_ERROR (never set) or NEON_INVALID_PARAM.
 */
neon_status_t neon_net_time_get(uint32_t *unix_seconds, uint32_t *microseconds);
/**
 * @brief UNIX seconds now, 0 while the clock was never set.
 */
uint32_t neon_net_time_unix(void);
/**
 * @brief Read the clock state.
 * @param[out] info Destination.
 */
void neon_net_time_get_info(neon_net_time_info_t *info);
/**
 * @brief Wait until the clock is set (FreeRTOS only).
 * @param[in] timeout_ms Wait limit.
 * @return NEON_OK, NEON_TIMEOUT, or NEON_NOT_SUPPORTED on bare metal.
 */
neon_status_t neon_net_time_wait(uint32_t timeout_ms);
/**
 * @brief Start the SNTP client (CONFIG_NEON_MDF_NET_SNTP): poll mode, the given servers (names or dotted IPv4).
 * @param[in] servers Server names; NULL: CONFIG_NEON_MDF_NET_SNTP_SERVER0/1. The names are copied.
 * @param[in] count 1..NEON_NET_SNTP_SERVERS_MAX (ignored when servers is NULL).
 * @return NEON_OK, NEON_INVALID_PARAM (count, name too long), NEON_BUSY (already running) or NEON_NOT_SUPPORTED
 *         (built without SNTP).
 * @note FreeRTOS: from a task after neon_net_start(); bare metal: from the main loop.
 */
neon_status_t neon_net_sntp_start(const char *const *servers, uint32_t count);
/**
 * @brief Stop the SNTP client; the clock keeps running from the last setting.
 * @return NEON_OK or NEON_NOT_SUPPORTED.
 */
neon_status_t neon_net_sntp_stop(void);

/* lwIP SNTP clock hooks (lwipopts.h SNTP_SET_SYSTEM_TIME_US / SNTP_GET_SYSTEM_TIME), not for applications. */
void neon_net_time_sntp_set(uint32_t unix_seconds, uint32_t microseconds);
void neon_net_time_sntp_get(uint32_t *unix_seconds, uint32_t *microseconds);

#ifdef __cplusplus
}
#endif
#endif /* __NEON_NET_TIME_H__ */
