/**
 * @file    main.c
 * @brief   Phase 1C TLS example: HTTPS GET and MQTTS (one-way TLS, EMQX-style) on lwIP.
 * @details FreeRTOS (default): neon_net's tcpip thread owns the driver (Ethernet interrupt) and runs
 *          the TLS handshakes; the example's task calls the lwIP raw API under LOCK_TCPIP_CORE() and
 *          sleeps while it waits. Bare metal (CONFIG_NEON_MDF_NET_NO_SYS): one main loop owns the
 *          network and calls neon_net_poll(). TLS is lwIP's altcp TLS layer on mbedTLS 3.6
 *          (components/neon_tls); the clients are the lwIP HTTP client and MQTT 3.1.1 client. The
 *          server chain is verified against the configured CA
 *          (MBEDTLS_SSL_VERIFY_REQUIRED) and the host name is checked (mbedtls_ssl_set_hostname).
 *          Self test (default, VP `--eth-peer loopback`): the example also runs a minimal HTTPS server
 *          and a minimal MQTT broker over TLS on its own address, with the TEST ONLY PKI
 *          (Src/test_pki.c, server fx1-tls.test); the frames go through the MAC, DMA and PHY.
 *          Remote (CONFIG_NET_TLS_REMOTE): an HTTPS server and an MQTT broker (EMQX) of the LAN,
 *          CA from CONFIG_NET_TLS_CA_FILE embedded at build time.
 *          Without CONFIG_NEON_MDF_TLS (examples/NET_MQTT reuses this file): MQTT over plain TCP
 *          only, no HTTPS.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_net.h"
#include "sdkconfig.h"
#include "fx1_fw.h"
#include "lwip/opt.h"
#include "lwip/altcp.h"
#include "lwip/apps/mqtt.h"
#include "lwip/apps/mqtt_priv.h"
#include "lwip/dns.h"
#include "lwip/ip4_addr.h"
#include "lwip/sys.h"
#if LWIP_ALTCP_TLS
#include "test_pki.h"
#include "lwip/altcp_tls.h"
#include "lwip/apps/http_client.h"
#include "mbedtls/ssl.h"
#include "neon_tls_hw.h"
#if defined(CONFIG_NET_TLS_REMOTE)
#include "net_tls_ca.h"
#endif
#endif
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
#include "FreeRTOS.h"
#include "task.h"
#include "neon_freertos_fx1.h"
#include "lwip/tcpip.h"
#endif
#include <stddef.h>
#include <string.h>

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define TLS_STEP_TIMEOUT_MS 60000U
#define TLS_MQTT_MESSAGES 3U
#define TLS_FAIL_BASE 0xC200U
#if defined(CONFIG_NET_TLS_REMOTE)
#define TLS_HTTPS_HOST CONFIG_NET_TLS_HTTPS_HOST
#define TLS_HTTPS_PORT CONFIG_NET_TLS_HTTPS_PORT
#define TLS_HTTPS_PATH CONFIG_NET_TLS_HTTPS_PATH
#define TLS_MQTT_HOST CONFIG_NET_TLS_MQTT_HOST
#define TLS_MQTT_PORT CONFIG_NET_TLS_MQTT_PORT
#else
/* The test server certificate names fx1-tls.test; the clients connect to the own address. */
#define TLS_SELF_NAME "fx1-tls.test"
#define TLS_HTTPS_HOST TLS_SELF_NAME
#define TLS_HTTPS_PORT 443U
#define TLS_HTTPS_PATH "/hello"
#define TLS_MQTT_HOST TLS_SELF_NAME
#if LWIP_ALTCP_TLS
#define TLS_MQTT_PORT 8883U
#else
#define TLS_MQTT_PORT 1883U
#endif
#define TLS_SELF_BODY "Hello from the FX1 NET_TLS test server\n"
#define TLS_BROKER_BUFFER_BYTES 512U
#endif
#define TLS_MQTT_TOPIC_BASE CONFIG_NET_TLS_MQTT_TOPIC

/* Ciphersuites offered per session: -1 = mbedTLS default, otherwise a neon_tls_hw_suites_t set. */
#define TLS_SUITES_DEFAULT (-1)
#if defined(CONFIG_NET_TLS_HTTPS_SUITES_HW)
#define TLS_HTTPS_SUITES ((int)NEON_TLS_HW_SUITES_ALL)
#elif defined(CONFIG_NET_TLS_HTTPS_SUITES_AES_GCM)
#define TLS_HTTPS_SUITES ((int)NEON_TLS_HW_SUITES_AES_GCM)
#elif defined(CONFIG_NET_TLS_HTTPS_SUITES_CHACHA20)
#define TLS_HTTPS_SUITES ((int)NEON_TLS_HW_SUITES_CHACHA20)
#else
#define TLS_HTTPS_SUITES TLS_SUITES_DEFAULT
#endif
#if defined(CONFIG_NET_TLS_MQTT_SUITES_HW)
#define TLS_MQTT_SUITES ((int)NEON_TLS_HW_SUITES_ALL)
#elif defined(CONFIG_NET_TLS_MQTT_SUITES_AES_GCM)
#define TLS_MQTT_SUITES ((int)NEON_TLS_HW_SUITES_AES_GCM)
#elif defined(CONFIG_NET_TLS_MQTT_SUITES_CHACHA20)
#define TLS_MQTT_SUITES ((int)NEON_TLS_HW_SUITES_CHACHA20)
#else
#define TLS_MQTT_SUITES TLS_SUITES_DEFAULT
#endif

#if defined(CONFIG_NEON_MDF_NET_NO_SYS)
/* One context: the main loop is the owner of lwIP. */
#define TLS_LOCK() do { } while (0)
#define TLS_UNLOCK() do { } while (0)
#else
/* Raw API calls from the example's task run under the lwIP core lock (callbacks already hold it). */
#define TLS_LOCK() LOCK_TCPIP_CORE()
#define TLS_UNLOCK() UNLOCK_TCPIP_CORE()
#define TLS_TASK_STACK_WORDS 2048U
#define TLS_TASK_PRIORITY 2U
#endif

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
#if LWIP_ALTCP_TLS
typedef struct {
    volatile uint32_t done;
    httpc_result_t result;
    uint32_t status;
    uint32_t content_length;
    uint32_t received;
    uint32_t body_ok;
} tls_https_t;
#endif

typedef struct {
    volatile uint32_t connected;
    volatile uint32_t refused;
    volatile uint32_t subscribed;
    volatile uint32_t published;
    volatile uint32_t received;
    uint32_t expected_length;
    uint32_t payload_ok;
    char expected[48];
} tls_mqtt_t;

#if !defined(CONFIG_NET_TLS_REMOTE)
/** One connection of the built-in MQTT broker (one client, one subscription). */
typedef struct {
    struct altcp_pcb *pcb;
    uint8_t buffer[TLS_BROKER_BUFFER_BYTES];
    uint32_t length;
    char topic[64];
    uint32_t subscribed;
} tls_broker_t;
#endif

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static neon_net_handle_t *net;
static uint32_t checks;
static uint32_t failures;
#if LWIP_ALTCP_TLS
static struct altcp_tls_config *client_config;
static const char *tls_hostname;
static tls_https_t https;
#endif
static tls_mqtt_t mqtt;
/* Self test: the configured topic; remote (shared public broker): topic + "/" + client id. */
static char mqtt_topic[96];
#if !defined(CONFIG_NET_TLS_REMOTE)
#if LWIP_ALTCP_TLS
static struct altcp_tls_config *server_config;
static uint32_t https_served;
#endif
static tls_broker_t broker;
#endif

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static void tls_log(const char *text);
static void tls_log_value(const char *text, uint32_t value);
static void tls_check(int ok, const char *name);
static int tls_service(void);
static int tls_wait(volatile uint32_t *flag, uint32_t timeout_ms);
static int tls_run(void);
static int tls_parse_ip(const char *text, uint8_t out[4]);
#if LWIP_ALTCP_TLS
static void tls_hw_begin(const char *session, int suites);
static void tls_hw_report(const char *session, int suites);
#endif
static neon_status_t tls_bring_up(void);
#if defined(CONFIG_NET_TLS_REMOTE)
static int tls_resolve(const char *name, ip_addr_t *address);
#endif
#if LWIP_ALTCP_TLS
static struct altcp_pcb *tls_client_alloc(void *arg, u8_t ip_type);
static err_t tls_https_headers(httpc_state_t *connection, void *arg, struct pbuf *hdr, u16_t hdr_len, u32_t content_len);
static err_t tls_https_recv(void *arg, struct altcp_pcb *pcb, struct pbuf *p, err_t err);
static void tls_https_result(void *arg, httpc_result_t result, u32_t rx_content_len, u32_t srv_res, err_t err);
static void tls_https_get(const ip_addr_t *server);
#endif
static void tls_mqtt_connection(mqtt_client_t *client, void *arg, mqtt_connection_status_t status);
static void tls_mqtt_request(void *arg, err_t err);
static void tls_mqtt_incoming_publish(void *arg, const char *topic, u32_t tot_len);
static void tls_mqtt_incoming_data(void *arg, const u8_t *data, u16_t len, u8_t flags);
static void tls_mqtt_session(const ip_addr_t *broker_address);
#if !defined(CONFIG_NET_TLS_REMOTE)
static int tls_start_servers(void);
static err_t tls_server_accept(void *arg, struct altcp_pcb *pcb, err_t err);
#if LWIP_ALTCP_TLS
static err_t tls_https_server_recv(void *arg, struct altcp_pcb *pcb, struct pbuf *p, err_t err);
#endif
static err_t tls_broker_recv(void *arg, struct altcp_pcb *pcb, struct pbuf *p, err_t err);
static void tls_broker_error(void *arg, err_t err);
static void tls_broker_handle(tls_broker_t *b, const uint8_t *packet, uint32_t header_bytes, uint32_t body_bytes);
static void tls_broker_send(tls_broker_t *b, const uint8_t *data, uint32_t length);
#endif

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
#if defined(CONFIG_NEON_MDF_NET_NO_SYS)
/**
 * @brief Bare metal: the main loop runs the sessions.
 * @return 0 when every check passed (fx1_exit: PASS), otherwise TLS_FAIL_BASE + failures.
 */
int main(void) {
    return tls_run();
}
#else
/** @brief The example's task: the whole run, then the verdict back to the monitor. */
static void tls_task(void *argument) {
    (void)argument;
    fx1_exit(tls_run());
}

/**
 * @brief FreeRTOS: start the scheduler with the example's task (neon_net starts the tcpip thread).
 * @return Does not return.
 */
int main(void) {
    NEON_FX1_FreeRTOS_Init();
    if (xTaskCreate(tls_task, "net_tls", TLS_TASK_STACK_WORDS, NULL, TLS_TASK_PRIORITY, NULL) != pdPASS) {
        return (int)TLS_FAIL_BASE;
    }
    vTaskStartScheduler();
    return (int)TLS_FAIL_BASE;
}
#endif

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/**
 * @brief Bring the interface up, run the HTTPS and MQTTS sessions, stop.
 * @return 0 when every check passed, otherwise TLS_FAIL_BASE + failures.
 */
static int tls_run(void) {
    tls_log("NET_TLS start: "
#if LWIP_ALTCP_TLS
            "lwIP altcp TLS on mbedTLS 3.6, "
#else
            "MQTT over plain TCP (no TLS), "
#endif
#if defined(CONFIG_NEON_MDF_NET_NO_SYS)
            "bare metal, "
#else
            "FreeRTOS + Ethernet IRQ, "
#endif
#if defined(CONFIG_NET_TLS_REMOTE)
            "remote servers"
#else
            "self test (built-in HTTPS server and MQTT broker on the own address)"
#endif
    );
    tls_check(neon_net_init(&net, NEON_NET0) == NEON_OK, "neon_net_init");
    tls_check(tls_bring_up() == NEON_OK, "link up and IPv4 address");
    neon_net_info_t info;
    (void)neon_net_get_info(net, &info);
    ip_addr_t own;
    IP_ADDR4(&own, info.ipv4_address[0], info.ipv4_address[1], info.ipv4_address[2], info.ipv4_address[3]);
    tls_log(ipaddr_ntoa(&own));

#if LWIP_ALTCP_TLS
    TLS_LOCK();
#if defined(CONFIG_NET_TLS_REMOTE)
    client_config = altcp_tls_create_config_client((const u8_t *)net_tls_ca_pem, net_tls_ca_pem_size);
#else
    client_config = altcp_tls_create_config_client((const u8_t *)test_ca_pem, test_ca_pem_size);
#endif
    TLS_UNLOCK();
    tls_check(client_config != NULL, "TLS client configuration (CA parsed, entropy seeded)");
#endif
#if !defined(CONFIG_NET_TLS_REMOTE)
    TLS_LOCK();
    const int servers = tls_start_servers();
    TLS_UNLOCK();
    tls_check(servers, "built-in servers on the own address (HTTPS :443 with TLS, MQTT broker)");
#endif

#if LWIP_ALTCP_TLS
    ip_addr_t https_server;
#endif
    ip_addr_t mqtt_broker;
#if defined(CONFIG_NET_TLS_REMOTE)
#if LWIP_ALTCP_TLS
    tls_check(tls_resolve(TLS_HTTPS_HOST, &https_server), "DNS: HTTPS host");
#endif
    tls_check(tls_resolve(TLS_MQTT_HOST, &mqtt_broker), "DNS: MQTT broker");
#else
#if LWIP_ALTCP_TLS
    ip_addr_copy(https_server, own);
#endif
    ip_addr_copy(mqtt_broker, own);
#endif
#if LWIP_ALTCP_TLS
    if (client_config != NULL) {
        tls_hw_begin("HTTPS", TLS_HTTPS_SUITES);
        tls_https_get(&https_server);
        tls_hw_report("HTTPS", TLS_HTTPS_SUITES);
        tls_hw_begin("MQTTS", TLS_MQTT_SUITES);
        tls_mqtt_session(&mqtt_broker);
        tls_hw_report("MQTTS", TLS_MQTT_SUITES);
        TLS_LOCK();
        altcp_tls_free_config(client_config);
        TLS_UNLOCK();
    }
#else
    tls_mqtt_session(&mqtt_broker);
#endif
    tls_check(neon_net_stop(net) == NEON_OK, "neon_net_stop");
    tls_check(neon_net_deinit(net) == NEON_OK, "neon_net_deinit");
    tls_log_value("SUMMARY checks", checks);
    tls_log_value("SUMMARY failed", failures);
    return failures == 0U ? 0 : (int)(TLS_FAIL_BASE + failures);
}

#if LWIP_ALTCP_TLS
/** @brief Offer the session's ciphersuites and clear the hardware crypto counters. */
static void tls_hw_begin(const char *session, int suites) {
    TLS_LOCK();
    neon_tls_altcp_set_ciphersuites(client_config,
                                    suites < 0 ? NULL : neon_tls_hw_ciphersuites((neon_tls_hw_suites_t)suites));
    TLS_UNLOCK();
    neon_tls_hw_reset_stats();
    fx1_puts("[NET_TLS] ");
    fx1_puts(session);
    fx1_puts(suites < 0 ? ": mbedTLS default ciphersuites\n" : ": ciphersuites the FX1 crypto engines can run\n");
}

/** @brief Report where the session's crypto ran; with hardware crypto, check that the engines did the work. */
static void tls_hw_report(const char *session, int suites) {
    neon_tls_hw_stats_t stats;
    neon_tls_hw_get_stats(&stats);
    const int suite = stats.last_ciphersuite;
    fx1_puts("[NET_TLS] ");
    fx1_puts(session);
    fx1_puts(" ciphersuite ");
    fx1_puts(suite != 0 ? neon_tls_hw_ciphersuite_name(suite) : "(no handshake)");
    fx1_putc('\n');
#if defined(CONFIG_NEON_MDF_TLS_HW_CRYPTO)
    fx1_puts("[NET_TLS] ");
    fx1_puts(session);
    fx1_puts(" HW crypto: gcm_enc_hw=");
    fx1_putdec(stats.gcm_encrypt_hw);
    fx1_puts(" gcm_dec_hw=");
    fx1_putdec(stats.gcm_decrypt_hw);
    fx1_puts(" gcm_sw=");
    fx1_putdec(stats.gcm_sw);
    fx1_puts(" gcm_bytes_hw=");
    fx1_putdec(stats.gcm_bytes_hw);
    fx1_puts(" chacha_blocks_hw=");
    fx1_putdec(stats.chacha20_blocks_hw);
    fx1_puts(" chacha_blocks_sw=");
    fx1_putdec(stats.chacha20_blocks_sw);
    fx1_puts(" sha256_hw=");
    fx1_putdec(stats.sha256_hw);
    fx1_puts(" sha256_sw=");
    fx1_putdec(stats.sha256_sw);
    fx1_puts(" ecdsa_verify_hw=");
    fx1_putdec(stats.ecdsa_verify_hw);
    fx1_puts(" ecdsa_verify_sw=");
    fx1_putdec(stats.ecdsa_verify_sw);
    fx1_puts(" hw_errors=");
    fx1_putdec(stats.hw_errors);
    fx1_puts(" hw_ms=");
    fx1_putdec(stats.hw_cycles / 100000U);
    fx1_putc('\n');
    if (suites < 0 || suite == 0) {
        return; /* default list or no session: nothing to require */
    }
    const int *offered = neon_tls_hw_ciphersuites((neon_tls_hw_suites_t)suites);
    int known = 0;
    for (uint32_t i = 0U; offered[i] != 0; ++i) {
        known |= offered[i] == suite;
    }
    tls_check(known, "negotiated ciphersuite is one the engines run");
    const int *gcm = neon_tls_hw_ciphersuites(NEON_TLS_HW_SUITES_AES_GCM);
    const int is_gcm = suite == gcm[0] || suite == gcm[1];
#if defined(CONFIG_NEON_MDF_TLS_HW_AES_GCM)
    if (is_gcm) {
        tls_check(stats.gcm_encrypt_hw != 0U && stats.gcm_decrypt_hw != 0U && stats.gcm_sw == 0U,
                  "AES-128-GCM records encrypted and decrypted on the AES-GCM engine");
    }
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_CHACHA20)
    if (!is_gcm) {
        tls_check(stats.chacha20_blocks_hw != 0U && stats.chacha20_blocks_sw == 0U,
                  "ChaCha20 keystream from the ChaCha20 engine");
    }
#endif
    tls_check(stats.hw_errors == 0U, "no hardware crypto error");
#else
    (void)suites;
#endif
}
#endif

static void tls_log(const char *text) {
    fx1_puts("[NET_TLS] ");
    fx1_puts(text);
    fx1_putc('\n');
}

static void tls_log_value(const char *text, uint32_t value) {
    fx1_puts("[NET_TLS] ");
    fx1_puts(text);
    fx1_putc('=');
    fx1_putdec(value);
    fx1_putc('\n');
}

static void tls_check(int ok, const char *name) {
    ++checks;
    fx1_puts(ok ? "[NET_TLS] PASS " : "[NET_TLS] FAIL ");
    fx1_putdec(checks);
    fx1_putc(' ');
    fx1_puts(name);
    fx1_putc('\n');
    if (!ok) {
        ++failures;
    }
}

/* Bare metal: run the network once. FreeRTOS: the tcpip thread runs it; sleep one tick. 0: faulted. */
static int tls_service(void) {
#if defined(CONFIG_NEON_MDF_NET_NO_SYS)
    return neon_net_poll(net) == NEON_OK;
#else
    vTaskDelay(1);
    return neon_net_get_state(net) != NEON_NET_STATE_FAULTED;
#endif
}

/* Run the network until *flag is set or the timeout ends (called without the core lock). */
static int tls_wait(volatile uint32_t *flag, uint32_t timeout_ms) {
    const uint32_t start = sys_now();
    while (*flag == 0U) {
        if (sys_now() - start >= timeout_ms || !tls_service()) {
            return 0;
        }
    }
    return 1;
}

static int tls_parse_ip(const char *text, uint8_t out[4]) {
    ip4_addr_t address;
    if (ip4addr_aton(text, &address) == 0) {
        return 0;
    }
    out[0] = ip4_addr1(&address);
    out[1] = ip4_addr2(&address);
    out[2] = ip4_addr3(&address);
    out[3] = ip4_addr4(&address);
    return 1;
}

static neon_status_t tls_bring_up(void) {
    neon_net_config_t config;
    (void)neon_net_get_default_config(&config);
    memcpy(config.hostname, "fx1-net-tls", sizeof("fx1-net-tls"));
#if !defined(CONFIG_NET_TLS_DHCP)
    config.ipv4_mode = NEON_NET_IPV4_STATIC;
    if (!tls_parse_ip(CONFIG_NET_TLS_STATIC_IP, config.ipv4_address) ||
        !tls_parse_ip(CONFIG_NET_TLS_STATIC_NETMASK, config.ipv4_netmask) ||
        !tls_parse_ip(CONFIG_NET_TLS_STATIC_GATEWAY, config.ipv4_gateway) ||
        !tls_parse_ip(CONFIG_NET_TLS_DNS_SERVER, config.dns_server)) {
        return NEON_INVALID_PARAM;
    }
#endif
    neon_status_t status = neon_net_set_config(net, &config);
    if (status == NEON_OK) {
        status = neon_net_start(net);
    }
    if (status == NEON_OK) {
        status = neon_net_wait_ready(net, TLS_STEP_TIMEOUT_MS);
    }
    return status;
}

#if defined(CONFIG_NET_TLS_REMOTE)
static volatile uint32_t dns_done;
static ip_addr_t dns_result;

static void tls_dns_found(const char *name, const ip_addr_t *address, void *arg) {
    (void)name;
    (void)arg;
    if (address != NULL) {
        ip_addr_copy(dns_result, *address);
        dns_done = 1U;
    } else {
        dns_done = 2U;
    }
}

/* Literal address or DNS name. */
static int tls_resolve(const char *name, ip_addr_t *address) {
    if (ipaddr_aton(name, address) != 0) {
        return 1;
    }
    dns_done = 0U;
    TLS_LOCK();
    const err_t err = dns_gethostbyname(name, &dns_result, tls_dns_found, NULL);
    TLS_UNLOCK();
    if (err == ERR_OK) {
        ip_addr_copy(*address, dns_result);
        return 1;
    }
    if (err == ERR_INPROGRESS && tls_wait(&dns_done, TLS_STEP_TIMEOUT_MS) && dns_done == 1U) {
        ip_addr_copy(*address, dns_result);
        return 1;
    }
    return 0;
}
#endif

#if LWIP_ALTCP_TLS
/* TLS connections of the clients: verify the chain and the host name (mbedTLS 3.6 refuses a
 * CA-verified handshake without a host name). */
static struct altcp_pcb *tls_client_alloc(void *arg, u8_t ip_type) {
    (void)arg;
    struct altcp_pcb *pcb = altcp_tls_new(client_config, ip_type);
    if (pcb != NULL && mbedtls_ssl_set_hostname((mbedtls_ssl_context *)altcp_tls_context(pcb), tls_hostname) != 0) {
        altcp_abort(pcb);
        return NULL;
    }
    return pcb;
}

/* ---- HTTPS client --------------------------------------------------------------------------------- */
static err_t tls_https_headers(httpc_state_t *connection, void *arg, struct pbuf *hdr, u16_t hdr_len, u32_t content_len) {
    (void)connection;
    (void)arg;
    (void)hdr;
    (void)hdr_len;
    https.content_length = content_len;
    return ERR_OK;
}

static err_t tls_https_recv(void *arg, struct altcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)arg;
    (void)err;
    if (p == NULL) {
        return ERR_OK;
    }
#if !defined(CONFIG_NET_TLS_REMOTE)
    static const char body[] = TLS_SELF_BODY;
    if (https.received + p->tot_len <= sizeof(body) - 1U &&
        pbuf_memcmp(p, 0U, body + https.received, p->tot_len) == 0) {
        https.body_ok = https.received + p->tot_len == sizeof(body) - 1U;
    } else {
        https.body_ok = 0U;
    }
#else
    https.body_ok = 1U;
#endif
    https.received += p->tot_len;
    altcp_recved(pcb, p->tot_len);
    (void)pbuf_free(p);
    return ERR_OK;
}

static void tls_https_result(void *arg, httpc_result_t result, u32_t rx_content_len, u32_t srv_res, err_t err) {
    (void)arg;
    (void)rx_content_len;
    (void)err;
    https.result = result;
    https.status = srv_res;
    https.done = 1U;
}

static void tls_https_get(const ip_addr_t *server) {
    static altcp_allocator_t allocator = {tls_client_alloc, NULL};
    httpc_connection_t settings;
    memset(&settings, 0, sizeof(settings));
    settings.result_fn = tls_https_result;
    settings.headers_done_fn = tls_https_headers;
    settings.altcp_allocator = &allocator;
    memset(&https, 0, sizeof(https));
    tls_hostname = TLS_HTTPS_HOST;
    fx1_puts("[NET_TLS] HTTPS GET https://" TLS_HTTPS_HOST TLS_HTTPS_PATH " at ");
    fx1_puts(ipaddr_ntoa(server));
    fx1_putc('\n');
    const uint32_t start = sys_now();
    httpc_state_t *connection = NULL;
    TLS_LOCK();
#if defined(CONFIG_NET_TLS_REMOTE)
    /* By name: the request's Host header carries it (a CDN answers 403 to a Host that is an address). */
    (void)server;
    const err_t err = httpc_get_file_dns(TLS_HTTPS_HOST, TLS_HTTPS_PORT, TLS_HTTPS_PATH, &settings, tls_https_recv,
                                         NULL, &connection);
#else
    const err_t err = httpc_get_file(server, TLS_HTTPS_PORT, TLS_HTTPS_PATH, &settings, tls_https_recv, NULL,
                                     &connection);
#endif
    TLS_UNLOCK();
    const int finished = err == ERR_OK && tls_wait(&https.done, TLS_STEP_TIMEOUT_MS);
    tls_log_value("HTTPS time ms", sys_now() - start);
    tls_log_value("HTTPS result", (uint32_t)https.result);
    tls_log_value("HTTPS status", https.status);
    tls_log_value("HTTPS body bytes", https.received);
    tls_check(finished && https.result == HTTPC_RESULT_OK && https.status == 200U,
              "HTTPS GET: chain + host name verified, status 200");
    tls_check(https.received > 0U && https.body_ok != 0U, "HTTPS body received"
#if !defined(CONFIG_NET_TLS_REMOTE)
              " and equal to the server's"
#endif
    );
}
#endif /* LWIP_ALTCP_TLS */

/* ---- MQTTS client --------------------------------------------------------------------------------- */
static void tls_mqtt_connection(mqtt_client_t *client, void *arg, mqtt_connection_status_t status) {
    (void)client;
    (void)arg;
    if (status == MQTT_CONNECT_ACCEPTED) {
        mqtt.connected = 1U;
    } else {
        tls_log_value("MQTT connection status", (uint32_t)status);
        mqtt.refused = 1U;
    }
}

static void tls_mqtt_request(void *arg, err_t err) {
    volatile uint32_t *flag = (volatile uint32_t *)arg;
    *flag = err == ERR_OK ? 1U : 2U;
}

static void tls_mqtt_incoming_publish(void *arg, const char *topic, u32_t tot_len) {
    (void)arg;
    mqtt.payload_ok = strcmp(topic, mqtt_topic) == 0 && tot_len == mqtt.expected_length;
}

static void tls_mqtt_incoming_data(void *arg, const u8_t *data, u16_t len, u8_t flags) {
    (void)arg;
    if (len != mqtt.expected_length || memcmp(data, mqtt.expected, len) != 0) {
        mqtt.payload_ok = 0U;
    }
    if ((flags & MQTT_DATA_FLAG_LAST) != 0U) {
        mqtt.received = 1U;
    }
}

static void tls_mqtt_session(const ip_addr_t *broker_address) {
    static char client_id[24];
    neon_net_info_t info;
    (void)neon_net_get_info(net, &info);
    static const char hex[] = "0123456789abcdef";
    memcpy(client_id, "fx1-", 4U);
    for (uint32_t i = 0U; i < 6U; ++i) {
        client_id[4U + 2U * i] = hex[info.mac_address[i] >> 4];
        client_id[5U + 2U * i] = hex[info.mac_address[i] & 0x0FU];
    }
    client_id[16] = '\0';
    const uint32_t base_len = (uint32_t)strlen(TLS_MQTT_TOPIC_BASE);
    memcpy(mqtt_topic, TLS_MQTT_TOPIC_BASE, base_len + 1U);
#if defined(CONFIG_NET_TLS_REMOTE)
    if (base_len + 1U + 16U < sizeof(mqtt_topic)) {
        mqtt_topic[base_len] = '/';
        memcpy(mqtt_topic + base_len + 1U, client_id, 17U);
    }
#endif
    struct mqtt_connect_client_info_t client_info;
    memset(&client_info, 0, sizeof(client_info));
    client_info.client_id = client_id;
    client_info.keep_alive = 60U;
#if LWIP_ALTCP_TLS
    client_info.tls_config = client_config;
#endif
    memset(&mqtt, 0, sizeof(mqtt));
    TLS_LOCK();
    mqtt_client_t *client = mqtt_client_new();
    TLS_UNLOCK();
    tls_check(client != NULL, "MQTT client allocated");
    if (client == NULL) {
        return;
    }
    fx1_puts(LWIP_ALTCP_TLS ? "[NET_TLS] MQTTS connect " TLS_MQTT_HOST " at " : "[NET_TLS] MQTT connect " TLS_MQTT_HOST " at ");
    fx1_puts(ipaddr_ntoa(broker_address));
    fx1_puts(", client id ");
    fx1_puts(client_id);
    fx1_putc('\n');
    uint32_t start = sys_now();
    TLS_LOCK();
    mqtt_set_inpub_callback(client, tls_mqtt_incoming_publish, tls_mqtt_incoming_data, NULL);
    err_t err = mqtt_client_connect(client, broker_address, TLS_MQTT_PORT, tls_mqtt_connection, NULL, &client_info);
#if LWIP_ALTCP_TLS
    /* The TCP connect is pending; the handshake starts once it completes (same lock: before it). */
    if (err == ERR_OK && client->conn != NULL &&
        mbedtls_ssl_set_hostname((mbedtls_ssl_context *)altcp_tls_context(client->conn), TLS_MQTT_HOST) != 0) {
        err = ERR_VAL;
    }
#endif
    TLS_UNLOCK();
    const uint32_t deadline = sys_now() + TLS_STEP_TIMEOUT_MS;
    while (err == ERR_OK && mqtt.connected == 0U && mqtt.refused == 0U && (int32_t)(deadline - sys_now()) > 0) {
        (void)tls_service();
    }
    tls_log_value("MQTT connect ms", sys_now() - start);
    tls_check(mqtt.connected != 0U, LWIP_ALTCP_TLS ? "MQTTS CONNECT accepted (TLS chain + host name verified)"
                                                   : "MQTT CONNECT accepted (plain TCP)");
    if (mqtt.connected == 0U) {
        TLS_LOCK();
        mqtt_disconnect(client);
        mqtt_client_free(client);
        TLS_UNLOCK();
        return;
    }
    fx1_puts("[NET_TLS] MQTT topic ");
    fx1_puts(mqtt_topic);
    fx1_putc('\n');
    TLS_LOCK();
    err = mqtt_subscribe(client, mqtt_topic, 1U, tls_mqtt_request, (void *)&mqtt.subscribed);
    TLS_UNLOCK();
    tls_check(err == ERR_OK && tls_wait(&mqtt.subscribed, TLS_STEP_TIMEOUT_MS) && mqtt.subscribed == 1U,
              "MQTT SUBSCRIBE (QoS 1) acknowledged");
    uint32_t round_trips = 0U;
    for (uint32_t n = 1U; n <= TLS_MQTT_MESSAGES; ++n) {
        memcpy(mqtt.expected, "hello from FX1 #", 16U);
        mqtt.expected[16] = (char)('0' + n);
        mqtt.expected_length = 17U;
        mqtt.published = 0U;
        mqtt.received = 0U;
        mqtt.payload_ok = 0U;
        start = sys_now();
        TLS_LOCK();
        err = mqtt_publish(client, mqtt_topic, mqtt.expected, (u16_t)mqtt.expected_length, 1U, 0U,
                           tls_mqtt_request, (void *)&mqtt.published);
        TLS_UNLOCK();
        const int acked = err == ERR_OK && tls_wait(&mqtt.published, TLS_STEP_TIMEOUT_MS) && mqtt.published == 1U;
        const int echoed = acked && tls_wait(&mqtt.received, TLS_STEP_TIMEOUT_MS) && mqtt.payload_ok != 0U;
        fx1_puts("[NET_TLS] MQTT publish #");
        fx1_putdec(n);
        fx1_puts(acked ? " PUBACK" : " no PUBACK");
        fx1_puts(echoed ? ", own message received back, ms=" : ", not received back, ms=");
        fx1_putdec(sys_now() - start);
        fx1_putc('\n');
        round_trips += echoed ? 1U : 0U;
    }
    tls_check(round_trips == TLS_MQTT_MESSAGES, "MQTT PUBLISH QoS 1 x3: acknowledged and delivered back");
    TLS_LOCK();
    mqtt_disconnect(client);
    TLS_UNLOCK();
    /* Let the DISCONNECT and the TLS close_notify leave before the client is freed. */
    start = sys_now();
    while (sys_now() - start < 500U) {
        (void)tls_service();
    }
    TLS_LOCK();
    const u8_t still_connected = mqtt_client_is_connected(client);
    mqtt_client_free(client);
    TLS_UNLOCK();
    tls_check(still_connected == 0U, "MQTT DISCONNECT");
}

#if !defined(CONFIG_NET_TLS_REMOTE)
/* ---- Built-in TLS servers of the self test (TEST ONLY PKI) ------------------------------------------ */
static int tls_start_servers(void) {
#if LWIP_ALTCP_TLS
    server_config = altcp_tls_create_config_server_privkey_cert(
        (const u8_t *)test_server_key_pem, test_server_key_pem_size, NULL, 0U,
        (const u8_t *)test_server_cert_pem, test_server_cert_pem_size);
    if (server_config == NULL) {
        return 0;
    }
    const uint32_t first = 0U;
#else
    const uint32_t first = 1U; /* no HTTPS server without TLS */
#endif
    static const u16_t ports[] = {443U, TLS_MQTT_PORT};
    for (uint32_t i = first; i < 2U; ++i) {
#if LWIP_ALTCP_TLS
        struct altcp_pcb *pcb = altcp_tls_new(server_config, IPADDR_TYPE_V4);
#else
        struct altcp_pcb *pcb = altcp_tcp_new_ip_type(IPADDR_TYPE_V4);
#endif
        if (pcb == NULL || altcp_bind(pcb, IP4_ADDR_ANY, ports[i]) != ERR_OK) {
            return 0;
        }
        struct altcp_pcb *listening = altcp_listen_with_backlog(pcb, 1U);
        if (listening == NULL) {
            return 0;
        }
        altcp_arg(listening, (void *)(uintptr_t)i);
        altcp_accept(listening, tls_server_accept);
    }
    return 1;
}

static err_t tls_server_accept(void *arg, struct altcp_pcb *pcb, err_t err) {
    if (err != ERR_OK || pcb == NULL) {
        return ERR_VAL;
    }
#if LWIP_ALTCP_TLS
    if ((uintptr_t)arg == 0U) {
        altcp_recv(pcb, tls_https_server_recv);
        altcp_arg(pcb, NULL);
        return ERR_OK;
    }
#else
    (void)arg;
#endif
    if (broker.pcb != NULL) {
        altcp_abort(pcb);
        return ERR_ABRT;
    }
    memset(&broker, 0, sizeof(broker));
    broker.pcb = pcb;
    altcp_arg(pcb, &broker);
    altcp_recv(pcb, tls_broker_recv);
    altcp_err(pcb, tls_broker_error);
    return ERR_OK;
}

#if LWIP_ALTCP_TLS
/* Answer the first request line with a fixed body, then close. */
static err_t tls_https_server_recv(void *arg, struct altcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)arg;
    (void)err;
    if (p == NULL) {
        (void)altcp_close(pcb);
        return ERR_OK;
    }
    static const char request[] = "GET " TLS_HTTPS_PATH " ";
    const int is_get = pbuf_memcmp(p, 0U, request, sizeof(request) - 1U) == 0;
    altcp_recved(pcb, p->tot_len);
    (void)pbuf_free(p);
    if (https_served == 0U) {
        static const char ok[] = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 39\r\n"
                                 "Connection: close\r\n\r\n" TLS_SELF_BODY;
        static const char missing[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        https_served = 1U;
        (void)altcp_write(pcb, is_get ? ok : missing, (u16_t)(is_get ? sizeof(ok) : sizeof(missing)) - 1U,
                          TCP_WRITE_FLAG_COPY);
        (void)altcp_output(pcb);
        /* "Connection: close": the lwIP HTTP client completes when the server closes. The queued
         * response leaves first, then the TLS close_notify and the FIN. */
        altcp_recv(pcb, NULL);
        if (altcp_close(pcb) != ERR_OK) {
            altcp_abort(pcb);
            return ERR_ABRT;
        }
    }
    return ERR_OK;
}
#endif

static void tls_broker_send(tls_broker_t *b, const uint8_t *data, uint32_t length) {
    if (b->pcb != NULL && altcp_write(b->pcb, data, (u16_t)length, TCP_WRITE_FLAG_COPY) == ERR_OK) {
        (void)altcp_output(b->pcb);
    }
}

/* MQTT 3.1.1 subset: CONNECT, SUBSCRIBE, PUBLISH (QoS 0/1, delivered back at QoS 0), PINGREQ,
 * DISCONNECT. One client, one subscription, exact topic match. */
static void tls_broker_handle(tls_broker_t *b, const uint8_t *packet, uint32_t header_bytes, uint32_t body_bytes) {
    const uint8_t type = packet[0] >> 4;
    const uint8_t *body = packet + header_bytes;
    switch (type) {
        case 1U: { /* CONNECT */
            static const uint8_t connack[] = {0x20U, 0x02U, 0x00U, 0x00U};
            tls_broker_send(b, connack, sizeof(connack));
            break;
        }
        case 8U: { /* SUBSCRIBE: packet id, (topic, qos)... */
            const uint32_t topic_len = ((uint32_t)body[2] << 8) | body[3];
            if (topic_len < sizeof(b->topic) && 4U + topic_len + 1U <= body_bytes) {
                memcpy(b->topic, body + 4, topic_len);
                b->topic[topic_len] = '\0';
                b->subscribed = 1U;
            }
            const uint8_t suback[] = {0x90U, 0x03U, body[0], body[1], 0x00U};
            tls_broker_send(b, suback, sizeof(suback));
            break;
        }
        case 3U: { /* PUBLISH */
            const uint32_t qos = (packet[0] >> 1) & 3U;
            const uint32_t topic_len = ((uint32_t)body[0] << 8) | body[1];
            const uint32_t id_bytes = qos != 0U ? 2U : 0U;
            if (2U + topic_len + id_bytes > body_bytes) {
                break;
            }
            if (qos == 1U) {
                const uint8_t puback[] = {0x40U, 0x02U, body[2U + topic_len], body[3U + topic_len]};
                tls_broker_send(b, puback, sizeof(puback));
            }
            const uint32_t payload_len = body_bytes - 2U - topic_len - id_bytes;
            if (b->subscribed != 0U && strlen(b->topic) == topic_len && memcmp(b->topic, body + 2, topic_len) == 0 &&
                2U + topic_len + payload_len < 128U) {
                uint8_t out[2U + 128U];
                out[0] = 0x30U;
                out[1] = (uint8_t)(2U + topic_len + payload_len);
                memcpy(out + 2, body, 2U + topic_len);
                memcpy(out + 4U + topic_len, body + 2U + topic_len + id_bytes, payload_len);
                tls_broker_send(b, out, 4U + topic_len + payload_len);
            }
            break;
        }
        case 12U: { /* PINGREQ */
            static const uint8_t pingresp[] = {0xD0U, 0x00U};
            tls_broker_send(b, pingresp, sizeof(pingresp));
            break;
        }
        case 14U: /* DISCONNECT */
            altcp_arg(b->pcb, NULL);
            altcp_recv(b->pcb, NULL);
            altcp_err(b->pcb, NULL);
            (void)altcp_close(b->pcb);
            b->pcb = NULL;
            break;
        default:
            break;
    }
}

static err_t tls_broker_recv(void *arg, struct altcp_pcb *pcb, struct pbuf *p, err_t err) {
    tls_broker_t *b = (tls_broker_t *)arg;
    (void)err;
    if (p == NULL) {
        altcp_arg(pcb, NULL);
        altcp_err(pcb, NULL);
        (void)altcp_close(pcb);
        b->pcb = NULL;
        return ERR_OK;
    }
    const uint32_t take = LWIP_MIN((uint32_t)p->tot_len, (uint32_t)sizeof(b->buffer) - b->length);
    (void)pbuf_copy_partial(p, b->buffer + b->length, (u16_t)take, 0U);
    b->length += take;
    altcp_recved(pcb, p->tot_len);
    (void)pbuf_free(p);
    /* Complete packets: fixed header, remaining length (variable byte integer), body. */
    for (;;) {
        uint32_t remaining = 0U;
        uint32_t shift = 0U;
        uint32_t i = 1U;
        int complete_length = 0;
        while (i < b->length && i <= 4U) {
            remaining |= (uint32_t)(b->buffer[i] & 0x7FU) << shift;
            shift += 7U;
            if ((b->buffer[i++] & 0x80U) == 0U) {
                complete_length = 1;
                break;
            }
        }
        if (!complete_length || i + remaining > b->length) {
            break;
        }
        tls_broker_handle(b, b->buffer, i, remaining);
        if (b->pcb == NULL) {
            b->length = 0U;
            break;
        }
        memmove(b->buffer, b->buffer + i + remaining, b->length - i - remaining);
        b->length -= i + remaining;
    }
    return ERR_OK;
}

static void tls_broker_error(void *arg, err_t err) {
    tls_broker_t *b = (tls_broker_t *)arg;
    (void)err;
    if (b != NULL) {
        b->pcb = NULL;
    }
}
#endif
