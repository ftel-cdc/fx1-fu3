/**
 * @file    neon_net_time.c
 * @brief   UNIX wall clock of the network manager and the lwIP SNTP client glue.
 * @details The clock is kept as the difference between UNIX microseconds and the CPU time base
 *          (fx1_mtime() in microseconds), read and written in a critical section (64-bit value; the SNTP hook runs in
 *          the tcpip thread, readers in any task). SNTP: lwIP apps/sntp in poll mode, started under the lwIP core
 *          lock; its clock hooks (lwipopts.h) are neon_net_time_sntp_set/get.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_net_time.h"
#include "lwip/opt.h"
#include "lwip/ip_addr.h"
#if !NO_SYS
#include "FreeRTOS.h"
#include "task.h"
#include "lwip/tcpip.h"
#endif
#if defined(CONFIG_NEON_MDF_NET_SNTP)
#include "lwip/apps/sntp.h"
#endif
#include "fx1_fw.h"
#include "sdkconfig.h"
#include <stddef.h>
#include <string.h>

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define TIME_US_PER_S 1000000ULL
#define TIME_MTIME_PER_US (FX1_MTIME_HZ / 1000000U)
/** 2020-01-01 00:00:00 UTC: anything earlier is not a real time of day. */
#define TIME_UNIX_MIN 1577836800UL
#define TIME_WAIT_POLL_MS 50U

#if NO_SYS
#define TIME_LOCK()
#define TIME_UNLOCK()
#else
#define TIME_LOCK() taskENTER_CRITICAL()
#define TIME_UNLOCK() taskEXIT_CRITICAL()
#endif

_Static_assert((FX1_MTIME_HZ % 1000000U) == 0U, "the time base counts whole microseconds");

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static int64_t time_offset_us; /* UNIX microseconds - uptime microseconds */
static neon_net_time_info_t time_info;
#if defined(CONFIG_NEON_MDF_NET_SNTP)
static char time_sntp_names[NEON_NET_SNTP_SERVERS_MAX][NEON_NET_SNTP_NAME_MAX_BYTES + 1U];
static uint32_t time_sntp_running;
#endif

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static uint64_t time_uptime_us(void);
static void time_write(uint32_t unix_seconds, uint32_t microseconds, neon_net_time_source_t source);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/** @copydoc neon_net_time_set */
neon_status_t neon_net_time_set(uint32_t unix_seconds, uint32_t microseconds) {
    if (unix_seconds < TIME_UNIX_MIN || microseconds >= TIME_US_PER_S) {
        return NEON_INVALID_PARAM;
    }
    time_write(unix_seconds, microseconds, NEON_NET_TIME_SOURCE_APP);
    return NEON_OK;
}

/** @copydoc neon_net_time_get */
neon_status_t neon_net_time_get(uint32_t *unix_seconds, uint32_t *microseconds) {
    if (unix_seconds == NULL) {
        return NEON_INVALID_PARAM;
    }
    TIME_LOCK();
    const neon_net_time_source_t source = time_info.source;
    const int64_t offset = time_offset_us;
    TIME_UNLOCK();
    if (source == NEON_NET_TIME_SOURCE_NONE) {
        return NEON_ERROR;
    }
    const uint64_t now_us = (uint64_t)((int64_t)time_uptime_us() + offset);
    *unix_seconds = (uint32_t)(now_us / TIME_US_PER_S);
    if (microseconds != NULL) {
        *microseconds = (uint32_t)(now_us % TIME_US_PER_S);
    }
    return NEON_OK;
}

/** @copydoc neon_net_time_unix */
uint32_t neon_net_time_unix(void) {
    uint32_t seconds = 0U;
    return neon_net_time_get(&seconds, NULL) == NEON_OK ? seconds : 0U;
}

/** @copydoc neon_net_time_get_info */
void neon_net_time_get_info(neon_net_time_info_t *info) {
    if (info == NULL) {
        return;
    }
    TIME_LOCK();
    *info = time_info;
    TIME_UNLOCK();
}

/** @copydoc neon_net_time_wait */
neon_status_t neon_net_time_wait(uint32_t timeout_ms) {
#if NO_SYS
    (void)timeout_ms;
    return NEON_NOT_SUPPORTED;
#else
    const TickType_t start = xTaskGetTickCount();
    while (neon_net_time_unix() == 0U) {
        if ((xTaskGetTickCount() - start) >= pdMS_TO_TICKS(timeout_ms)) {
            return NEON_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(TIME_WAIT_POLL_MS));
    }
    return NEON_OK;
#endif
}

/** @copydoc neon_net_sntp_start */
neon_status_t neon_net_sntp_start(const char *const *servers, uint32_t count) {
#if defined(CONFIG_NEON_MDF_NET_SNTP)
    const char *const defaults[NEON_NET_SNTP_SERVERS_MAX] = {CONFIG_NEON_MDF_NET_SNTP_SERVER0,
                                                             CONFIG_NEON_MDF_NET_SNTP_SERVER1};
    if (servers == NULL) {
        servers = defaults;
        count = NEON_NET_SNTP_SERVERS_MAX;
    }
    if (count == 0U || count > NEON_NET_SNTP_SERVERS_MAX) {
        return NEON_INVALID_PARAM;
    }
    for (uint32_t i = 0U; i < count; ++i) {
        if (servers[i] == NULL || strlen(servers[i]) > NEON_NET_SNTP_NAME_MAX_BYTES) {
            return NEON_INVALID_PARAM;
        }
    }
    if (time_sntp_running) {
        return NEON_BUSY;
    }
#if !NO_SYS
    LOCK_TCPIP_CORE();
#endif
    sntp_setoperatingmode(SNTP_OPMODE_POLL);
    for (uint32_t i = 0U; i < NEON_NET_SNTP_SERVERS_MAX; ++i) {
        const char *name = i < count ? servers[i] : "";
        memcpy(time_sntp_names[i], name, strlen(name) + 1U);
#if SNTP_SERVER_DNS
        sntp_setservername((u8_t)i, time_sntp_names[i][0] != '\0' ? time_sntp_names[i] : NULL);
#else
        ip_addr_t address;
        if (time_sntp_names[i][0] != '\0' && ipaddr_aton(time_sntp_names[i], &address)) {
            sntp_setserver((u8_t)i, &address);
        } else {
            sntp_setserver((u8_t)i, NULL);
        }
#endif
    }
    sntp_init();
    time_sntp_running = 1U;
#if !NO_SYS
    UNLOCK_TCPIP_CORE();
#endif
    return NEON_OK;
#else
    (void)servers;
    (void)count;
    return NEON_NOT_SUPPORTED;
#endif
}

/** @copydoc neon_net_sntp_stop */
neon_status_t neon_net_sntp_stop(void) {
#if defined(CONFIG_NEON_MDF_NET_SNTP)
#if !NO_SYS
    LOCK_TCPIP_CORE();
#endif
    if (time_sntp_running) {
        sntp_stop();
        time_sntp_running = 0U;
    }
#if !NO_SYS
    UNLOCK_TCPIP_CORE();
#endif
    return NEON_OK;
#else
    return NEON_NOT_SUPPORTED;
#endif
}

/** SNTP_SET_SYSTEM_TIME_US: an answer passed the client's checks (tcpip thread). */
void neon_net_time_sntp_set(uint32_t unix_seconds, uint32_t microseconds) {
    if (unix_seconds >= TIME_UNIX_MIN && microseconds < TIME_US_PER_S) {
        time_write(unix_seconds, microseconds, NEON_NET_TIME_SOURCE_SNTP);
    }
}

/** SNTP_GET_SYSTEM_TIME: originate and receive timestamps of the client; uptime while the clock is not set. */
void neon_net_time_sntp_get(uint32_t *unix_seconds, uint32_t *microseconds) {
    uint32_t seconds = 0U;
    uint32_t micro = 0U;
    if (neon_net_time_get(&seconds, &micro) != NEON_OK) {
        const uint64_t up = time_uptime_us();
        seconds = (uint32_t)(up / TIME_US_PER_S);
        micro = (uint32_t)(up % TIME_US_PER_S);
    }
    *unix_seconds = seconds;
    *microseconds = micro;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static uint64_t time_uptime_us(void) {
    return fx1_mtime() / TIME_MTIME_PER_US;
}

static void time_write(uint32_t unix_seconds, uint32_t microseconds, neon_net_time_source_t source) {
    const uint64_t up = time_uptime_us();
    const int64_t offset = (int64_t)((uint64_t)unix_seconds * TIME_US_PER_S + microseconds) - (int64_t)up;
    TIME_LOCK();
    const int64_t step_us = time_info.source != NEON_NET_TIME_SOURCE_NONE ? offset - time_offset_us : 0;
    time_offset_us = offset;
    time_info.source = source;
    ++time_info.sets;
    time_info.last_set_unix = unix_seconds;
    time_info.last_step_ms = (int32_t)(step_us / 1000);
    TIME_UNLOCK();
}
