/**
 * @file    main.c
 * @brief   Phase 1C LAN example: ICMP, UDP and TCP over neon_net (lwIP 2.2.1) and neon_eth.
 * @details FreeRTOS (default): neon_net's tcpip thread owns the driver, woken by the Ethernet
 *          interrupt (PLIC source 6); the example's task drives the test and calls the lwIP raw API
 *          under LOCK_TCPIP_CORE(). Bare metal (CONFIG_NEON_MDF_NET_NO_SYS): one main loop owns the
 *          network and calls neon_net_poll(). Services on the interface address:
 *          - ICMP echo (lwIP), UDP echo :7, TCP echo :7, TCP discard :9 (receive rate), TCP chargen
 *            :19 (send rate), UDP control :5000 ("stats", "ping a.b.c.d [n]", "quit").
 *          FX1 (VP, `--eth-peer loopback`): the frames to the own address come back from the line, so
 *          the example tests itself through the MAC, DMA and PHY: ARP, ping, UDP 1..8000 bytes (IPv4
 *          fragments), TCP echo, discard and chargen; every check prints PASS/FAIL, then stop/deinit.
 *          FX1_FPGA (board on a LAN): DHCP with a static fallback, ping the gateway, then serve the
 *          host test (tools/net_lan_host.py) until "quit" or the serve time ends, then stop and return
 *          to the UART monitor.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_net.h"
#include "sdkconfig.h"
#include "fx1_fw.h"
#include "lwip/inet_chksum.h"
#include "lwip/netif.h"
#include "lwip/ip4_addr.h"
#include "lwip/pbuf.h"
#include "lwip/prot/icmp.h"
#include "lwip/raw.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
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
#define LAN_ECHO_PORT 7U
#define LAN_DISCARD_PORT 9U
#define LAN_CHARGEN_PORT 19U
#define LAN_CONTROL_PORT 5000U
#define LAN_MAX_CONNECTIONS 4U
#define LAN_PING_ID 0x4C41U
#define LAN_PING_DATA_BYTES 32U
#define LAN_PING_TIMEOUT_MS 2000U
#define LAN_STEP_TIMEOUT_MS 10000U
#define LAN_CHARGEN_CHUNK_BYTES TCP_MSS
/* VP self test sizes: the VP runs about 1 MIPS of host time. */
#define LAN_SELF_TCP_BYTES 16384U
#define LAN_SELF_UDP_MAX_BYTES 8000U
#define LAN_FAIL_BASE 0xC100U

#if defined(CONFIG_NEON_MDF_NET_NO_SYS)
/* One context: the main loop is the owner of lwIP. */
#define LAN_LOCK() do { } while (0)
#define LAN_UNLOCK() do { } while (0)
#else
/* Raw API calls from the example's task run under the lwIP core lock (callbacks already hold it). */
#define LAN_LOCK() LOCK_TCPIP_CORE()
#define LAN_UNLOCK() UNLOCK_TCPIP_CORE()
#define LAN_TASK_STACK_WORDS 2048U
#define LAN_TASK_PRIORITY 2U
#endif

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef enum { LAN_ECHO = 0, LAN_DISCARD, LAN_CHARGEN } lan_service_t;

/** One accepted TCP connection of a service. */
typedef struct {
    uint32_t used;
    lan_service_t service;
    struct tcp_pcb *pcb;
    struct pbuf *pending; /**< echo: received data not yet queued for sending */
    uint32_t remote_closed;
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t start_ms;
} lan_connection_t;

/** The example's own TCP client (VP self test). */
typedef struct {
    struct tcp_pcb *pcb;
    lan_service_t peer;
    uint32_t tx_total;
    uint32_t tx_queued;
    uint32_t tx_acked;
    uint32_t rx_expected;
    uint32_t rx_bytes;
    uint32_t rx_bad;
    volatile int32_t state; /**< 0 connecting, 1 connected, 2 done, -1 failed */
} lan_client_t;

typedef struct {
    uint32_t udp_echoed;
    uint32_t tcp_accepted;
    uint32_t tcp_refused;
    uint32_t pings_answered;
} lan_counters_t;

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static neon_net_handle_t *net;
static uint32_t checks;
static uint32_t failures;
static volatile uint32_t quit_requested;
static lan_connection_t connections[LAN_MAX_CONNECTIONS];
static lan_counters_t counters;
static struct raw_pcb *ping_pcb;
static ip_addr_t ping_target;
static uint16_t ping_sequence;
static volatile uint32_t ping_answered;
static uint64_t ping_sent_at;
static uint32_t ping_rtt_us;
static struct udp_pcb *control_pcb;
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
/* "ping a.b.c.d [n]" from the control port: the callback runs in the tcpip thread, which must keep
 * running while the ping waits, so the example's task carries it out. */
static volatile uint32_t ping_request_count;
static ip_addr_t ping_request_target;
#endif
static uint8_t chargen_data[LAN_CHARGEN_CHUNK_BYTES];
#if !defined(FX1_PLATFORM_FPGA)
static uint8_t scratch[LAN_SELF_UDP_MAX_BYTES];
static volatile uint32_t udp_reply_bytes;
static volatile uint32_t udp_reply_bad;
#endif
#if defined(CONFIG_NET_LAN_SNIFF_FRAMES) && CONFIG_NET_LAN_SNIFF_FRAMES > 0
static netif_input_fn sniff_next;
static uint32_t sniff_left;
#endif

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static void lan_log(const char *text);
static void lan_log_value(const char *text, uint32_t value, const char *unit);
static void lan_log_ip(const char *text, const uint8_t ip[4]);
static void lan_check(int ok, const char *name);
static uint8_t lan_pattern(uint32_t offset);
static int lan_service(void);
static int lan_wait(volatile uint32_t *flag, uint32_t timeout_ms);
static int lan_run(void);
static int lan_parse_ip(const char *text, uint8_t out[4]);
static neon_status_t lan_bring_up(void);
static void lan_print_stats(void);
static lan_connection_t *lan_connection_alloc(lan_service_t service);
static void lan_connection_close(lan_connection_t *c);
static void lan_echo_flush(lan_connection_t *c);
static void lan_chargen_fill(lan_connection_t *c);
static err_t lan_accept(void *arg, struct tcp_pcb *pcb, err_t err);
static err_t lan_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err);
static err_t lan_sent(void *arg, struct tcp_pcb *pcb, u16_t len);
static err_t lan_poll(void *arg, struct tcp_pcb *pcb);
static void lan_error(void *arg, err_t err);
static int lan_listen(uint16_t port, lan_service_t service);
static void lan_udp_echo(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port);
static void lan_control(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port);
static u8_t lan_ping_recv(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *addr);
static int lan_ping(const ip_addr_t *target, uint32_t count);
static int lan_start_services(void);
#if defined(CONFIG_NET_LAN_SNIFF_FRAMES) && CONFIG_NET_LAN_SNIFF_FRAMES > 0
static err_t lan_sniff_input(struct pbuf *p, struct netif *netif);
#endif
static void lan_stop_services(void);
#if !defined(FX1_PLATFORM_FPGA)
static void lan_udp_client_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port);
static int lan_udp_round_trip(struct udp_pcb *pcb, const ip_addr_t *to, uint32_t size_bytes);
static void lan_client_push(lan_client_t *client);
static err_t lan_client_connected(void *arg, struct tcp_pcb *pcb, err_t err);
static err_t lan_client_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err);
static err_t lan_client_sent(void *arg, struct tcp_pcb *pcb, u16_t len);
static void lan_client_error(void *arg, err_t err);
static int lan_tcp_client(const ip_addr_t *to, lan_service_t peer, uint32_t tx_bytes, uint32_t rx_bytes);
static void lan_self_test(const ip_addr_t *own);
#endif

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
#if defined(CONFIG_NEON_MDF_NET_NO_SYS)
/**
 * @brief Bare metal: the main loop runs the test.
 * @return 0 when every check passed (fx1_exit: PASS), otherwise the first failing check code.
 */
int main(void) {
    return lan_run();
}
#else
/** @brief The example's task: the whole test, then the verdict back to the monitor. */
static void lan_task(void *argument) {
    (void)argument;
    fx1_exit(lan_run());
}

/**
 * @brief FreeRTOS: start the scheduler with the example's task (neon_net starts the tcpip thread).
 * @return Does not return.
 */
int main(void) {
    NEON_FX1_FreeRTOS_Init();
    if (xTaskCreate(lan_task, "net_lan", LAN_TASK_STACK_WORDS, NULL, LAN_TASK_PRIORITY, NULL) != pdPASS) {
        return (int)LAN_FAIL_BASE;
    }
    vTaskStartScheduler();
    return (int)LAN_FAIL_BASE;
}
#endif

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/**
 * @brief Bring the interface up, run the platform's test and stop.
 * @return 0 when every check passed, otherwise LAN_FAIL_BASE + the number of failed checks.
 */
static int lan_run(void) {
    lan_log("NET_LAN start, platform "
#if defined(FX1_PLATFORM_FPGA)
            FX1_PLATFORM_NAME
#if defined(CONFIG_NEON_MDF_NET_NO_SYS)
            ", bare metal (polled)"
#else
            ", FreeRTOS (Ethernet IRQ)"
#endif
#else
            "VP (eth-peer loopback self test)"
#endif
    );
    for (uint32_t i = 0U; i < LAN_CHARGEN_CHUNK_BYTES; ++i) {
        chargen_data[i] = lan_pattern(i);
    }
    lan_check(neon_net_init(&net, NEON_NET0) == NEON_OK, "neon_net_init (lwip_init, ETH0 acquired)");
    const neon_status_t up = lan_bring_up();
    lan_check(up == NEON_OK, "link up and IPv4 address");
    if (up != NEON_OK) {
        lan_print_stats();
        (void)neon_net_stop(net);
        lan_log_value("SUMMARY checks", checks, "");
        lan_log_value("SUMMARY failed", failures, "");
        return (int)(LAN_FAIL_BASE + failures);
    }
    neon_net_info_t info;
    (void)neon_net_get_info(net, &info);
    lan_log_value("link Mbps", info.speed_mbps, "");
    lan_log_ip("IPv4 address", info.ipv4_address);
    lan_log_ip("netmask", info.ipv4_netmask);
    lan_log_ip("gateway", info.ipv4_gateway);
    LAN_LOCK();
    const int services = lan_start_services();
#if defined(CONFIG_NET_LAN_SNIFF_FRAMES) && CONFIG_NET_LAN_SNIFF_FRAMES > 0
    /* Bring-up aid: print who talks on the segment (the interface is neon_net's default netif). */
    sniff_left = CONFIG_NET_LAN_SNIFF_FRAMES;
    sniff_next = netif_default->input;
    netif_default->input = lan_sniff_input;
#endif
    LAN_UNLOCK();
    lan_check(services, "services: UDP/TCP echo 7, discard 9, chargen 19, control 5000");

    ip_addr_t own;
    IP_ADDR4(&own, info.ipv4_address[0], info.ipv4_address[1], info.ipv4_address[2], info.ipv4_address[3]);
#if defined(FX1_PLATFORM_FPGA)
    (void)own;
    if ((info.ipv4_gateway[0] | info.ipv4_gateway[1] | info.ipv4_gateway[2] | info.ipv4_gateway[3]) != 0U) {
        ip_addr_t gateway;
        IP_ADDR4(&gateway, info.ipv4_gateway[0], info.ipv4_gateway[1], info.ipv4_gateway[2],
                 info.ipv4_gateway[3]);
        lan_check(lan_ping(&gateway, CONFIG_NET_LAN_PING_COUNT) > 0, "ping gateway (ARP + ICMP over the LAN)");
    }
    uint8_t peer4[4];
    if (lan_parse_ip(CONFIG_NET_LAN_PEER_IP, peer4)) {
        ip_addr_t peer;
        IP_ADDR4(&peer, peer4[0], peer4[1], peer4[2], peer4[3]);
        lan_check(lan_ping(&peer, CONFIG_NET_LAN_PING_COUNT) > 0, "ping peer host (ARP + ICMP over the LAN)");
    }
    lan_log("READY: run tools/net_lan_host.py on a host of this LAN; UDP 'quit' to :5000 or 'q' here ends");
    const uint32_t serve_start = sys_now();
    uint32_t last_report = serve_start;
    while (quit_requested == 0U && sys_now() - serve_start < CONFIG_NET_LAN_SERVE_SECONDS * 1000U) {
        if (!lan_service()) {
            lan_check(0, "network service (driver faulted)");
            break;
        }
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
        if (ping_request_count != 0U) {
            const uint32_t count = ping_request_count;
            (void)lan_ping(&ping_request_target, count);
            ping_request_count = 0U;
        }
#endif
        if (fx1_getc() == 'q') {
            lan_log("'q' on the console");
            quit_requested = 1U;
            break;
        }
        if (sys_now() - last_report >= 30000U) {
            last_report = sys_now();
            lan_print_stats();
        }
    }
    lan_log(quit_requested != 0U ? "quit requested" : "serve time over");
#else
    lan_self_test(&own);
#endif
    lan_print_stats();
    LAN_LOCK();
    lan_stop_services();
    LAN_UNLOCK();
    lan_check(neon_net_stop(net) == NEON_OK, "neon_net_stop (MAC/DMA quiescent)");
    lan_check(neon_net_deinit(net) == NEON_OK, "neon_net_deinit");
    lan_log_value("SUMMARY checks", checks, "");
    lan_log_value("SUMMARY failed", failures, "");
    return failures == 0U ? 0 : (int)(LAN_FAIL_BASE + failures);
}

static void lan_log(const char *text) {
    fx1_puts("[NET_LAN] ");
    fx1_puts(text);
    fx1_putc('\n');
}

static void lan_log_value(const char *text, uint32_t value, const char *unit) {
    fx1_puts("[NET_LAN] ");
    fx1_puts(text);
    fx1_putc('=');
    fx1_putdec(value);
    fx1_puts(unit);
    fx1_putc('\n');
}

static void lan_log_ip(const char *text, const uint8_t ip[4]) {
    fx1_puts("[NET_LAN] ");
    fx1_puts(text);
    fx1_putc(' ');
    for (uint32_t i = 0U; i < 4U; ++i) {
        fx1_putdec(ip[i]);
        if (i < 3U) {
            fx1_putc('.');
        }
    }
    fx1_putc('\n');
}

/* A failing check is counted and reported; the run goes on to stop the MAC cleanly. */
static void lan_check(int ok, const char *name) {
    ++checks;
    fx1_puts(ok ? "[NET_LAN] PASS " : "[NET_LAN] FAIL ");
    fx1_putdec(checks);
    fx1_putc(' ');
    fx1_puts(name);
    fx1_putc('\n');
    if (!ok) {
        ++failures;
    }
}

static uint8_t lan_pattern(uint32_t offset) {
    return (uint8_t)(offset * 31U + (offset >> 8) + 7U);
}

/* Bare metal: run the network once. FreeRTOS: the tcpip thread runs it; sleep one tick. 0: faulted. */
static int lan_service(void) {
#if defined(CONFIG_NEON_MDF_NET_NO_SYS)
    return neon_net_poll(net) == NEON_OK;
#else
    vTaskDelay(1);
    return neon_net_get_state(net) != NEON_NET_STATE_FAULTED;
#endif
}

/* Run the network until *flag is set or the timeout ends (called without the core lock). */
static int lan_wait(volatile uint32_t *flag, uint32_t timeout_ms) {
    const uint32_t start = sys_now();
    while (*flag == 0U) {
        if (sys_now() - start >= timeout_ms || !lan_service()) {
            return 0;
        }
    }
    return 1;
}

static int lan_parse_ip(const char *text, uint8_t out[4]) {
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

/* DHCP first when enabled (FPGA); on timeout, or on the VP, the static address of Kconfig. */
static neon_status_t lan_bring_up(void) {
    neon_net_config_t config;
    (void)neon_net_get_default_config(&config);
    memcpy(config.hostname, "fx1-net-lan", sizeof("fx1-net-lan"));
    neon_status_t status;
#if defined(FX1_PLATFORM_FPGA) && defined(CONFIG_NET_LAN_DHCP)
    status = neon_net_set_config(net, &config);
    if (status == NEON_OK) {
        status = neon_net_start(net);
    }
    if (status != NEON_OK) {
        lan_log_value("neon_net_start (DHCP) failed, status", (uint32_t)status, "");
    } else {
        lan_log("DHCP ...");
        status = neon_net_wait_ready(net, CONFIG_NET_LAN_DHCP_TIMEOUT_MS);
        if (status == NEON_OK) {
            lan_log("DHCP lease");
            return NEON_OK;
        }
        lan_log("no DHCP lease: static fallback");
        (void)neon_net_stop(net);
    }
#endif
    config.ipv4_mode = NEON_NET_IPV4_STATIC;
    if (!lan_parse_ip(CONFIG_NET_LAN_STATIC_IP, config.ipv4_address) ||
        !lan_parse_ip(CONFIG_NET_LAN_STATIC_NETMASK, config.ipv4_netmask) ||
        !lan_parse_ip(CONFIG_NET_LAN_STATIC_GATEWAY, config.ipv4_gateway)) {
        return NEON_INVALID_PARAM;
    }
    status = neon_net_set_config(net, &config);
    if (status == NEON_OK) {
        status = neon_net_start(net);
    }
    if (status != NEON_OK) {
        lan_log_value("neon_net_start (static) failed, status", (uint32_t)status, "");
    } else {
        status = neon_net_wait_ready(net, LAN_STEP_TIMEOUT_MS);
    }
    return status;
}

static void lan_print_stats(void) {
    neon_net_stats_t stats;
    if (neon_net_get_stats(net, &stats) != NEON_OK) {
        return;
    }
    lan_log_value("stats eth tx_frames", stats.eth.tx_frames, "");
    lan_log_value("stats eth rx_frames", stats.eth.rx_frames, "");
    lan_log_value("stats eth tx_errors", stats.eth.tx_errors, "");
    lan_log_value("stats eth rx_errors", stats.eth.rx_errors, "");
    lan_log_value("stats eth tx_dropped", stats.eth.tx_dropped, "");
    lan_log_value("stats mac tx_frames", stats.eth.mac_tx_frames, "");
    lan_log_value("stats mac rx_frames", stats.eth.mac_rx_frames, "");
    lan_log_value("stats mac rx_crc_errors", stats.eth.mac_rx_crc_errors, "");
    lan_log_value("stats mac rx_filtered", stats.eth.mac_rx_filtered, "");
    lan_log_value("stats mac rx_dropped", stats.eth.mac_rx_dropped, "");
    lan_log_value("stats rx_no_buffer", stats.rx_no_buffer, "");
    lan_log_value("stats rx_queue_full", stats.rx_queue_full, "");
    lan_log_value("stats tx_ring_full", stats.tx_ring_full, "");
    lan_log_value("stats rx_checksum_errors", stats.rx_checksum_errors, "");
    lan_log_value("stats link_changes", stats.link_changes, "");
    lan_log_value("stats udp_echoed", counters.udp_echoed, "");
    lan_log_value("stats tcp_accepted", counters.tcp_accepted, "");
    lan_log_value("stats pings_answered", counters.pings_answered, "");
}

/* ---- TCP services ------------------------------------------------------------------------------- */
static lan_connection_t *lan_connection_alloc(lan_service_t service) {
    for (uint32_t i = 0U; i < LAN_MAX_CONNECTIONS; ++i) {
        if (connections[i].used == 0U) {
            memset(&connections[i], 0, sizeof(connections[i]));
            connections[i].used = 1U;
            connections[i].service = service;
            connections[i].start_ms = sys_now();
            return &connections[i];
        }
    }
    return NULL;
}

static void lan_connection_close(lan_connection_t *c) {
    static const char *const names[] = {"echo", "discard", "chargen"};
    const uint32_t ms = sys_now() - c->start_ms;
    fx1_puts("[NET_LAN] tcp ");
    fx1_puts(names[c->service]);
    fx1_puts(" closed rx=");
    fx1_putdec(c->rx_bytes);
    fx1_puts(" tx=");
    fx1_putdec(c->tx_bytes);
    fx1_puts(" ms=");
    fx1_putdec(ms);
    if (ms != 0U) {
        const uint32_t bytes = c->rx_bytes + c->tx_bytes;
        fx1_puts(" kbit/s=");
        fx1_putdec((bytes / ms) * 8U + ((bytes % ms) * 8U) / ms);
    }
    fx1_putc('\n');
    if (c->pcb != NULL) {
        tcp_arg(c->pcb, NULL);
        tcp_recv(c->pcb, NULL);
        tcp_sent(c->pcb, NULL);
        tcp_poll(c->pcb, NULL, 0U);
        tcp_err(c->pcb, NULL);
        if (tcp_close(c->pcb) != ERR_OK) {
            tcp_abort(c->pcb);
        }
    }
    if (c->pending != NULL) {
        pbuf_free(c->pending);
    }
    memset(c, 0, sizeof(*c));
}

/* Queue the received pbufs for sending as the send buffer allows; acknowledge what was queued. */
static void lan_echo_flush(lan_connection_t *c) {
    while (c->pending != NULL && c->pending->len <= tcp_sndbuf(c->pcb)) {
        struct pbuf *head = c->pending;
        const u16_t length = head->len;
        if (length != 0U && tcp_write(c->pcb, head->payload, length, TCP_WRITE_FLAG_COPY) != ERR_OK) {
            break;
        }
        c->pending = head->next;
        if (c->pending != NULL) {
            pbuf_ref(c->pending);
        }
        (void)pbuf_free(head);
        tcp_recved(c->pcb, length);
        c->tx_bytes += length;
    }
    (void)tcp_output(c->pcb);
    if (c->pending == NULL && c->remote_closed != 0U) {
        lan_connection_close(c);
    }
}

/* chargen sends one static chunk again and again (no copy); the client checks offset % chunk. */
static void lan_chargen_fill(lan_connection_t *c) {
    while (tcp_sndbuf(c->pcb) >= LAN_CHARGEN_CHUNK_BYTES && tcp_sndqueuelen(c->pcb) + 2U < TCP_SND_QUEUELEN) {
        if (tcp_write(c->pcb, chargen_data, LAN_CHARGEN_CHUNK_BYTES, 0U) != ERR_OK) {
            break;
        }
        c->tx_bytes += LAN_CHARGEN_CHUNK_BYTES;
    }
    (void)tcp_output(c->pcb);
}

static err_t lan_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    if (err != ERR_OK || pcb == NULL) {
        return ERR_VAL;
    }
    lan_connection_t *c = lan_connection_alloc((lan_service_t)(uintptr_t)arg);
    if (c == NULL) {
        ++counters.tcp_refused;
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    ++counters.tcp_accepted;
    c->pcb = pcb;
    tcp_arg(pcb, c);
    tcp_recv(pcb, lan_recv);
    tcp_sent(pcb, lan_sent);
    tcp_err(pcb, lan_error);
    tcp_poll(pcb, lan_poll, 2U);
    tcp_nagle_disable(pcb);
    if (c->service == LAN_CHARGEN) {
        lan_chargen_fill(c);
    }
    return ERR_OK;
}

static err_t lan_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    lan_connection_t *c = (lan_connection_t *)arg;
    if (p == NULL) {
        c->remote_closed = 1U;
        if (c->pending == NULL) {
            lan_connection_close(c);
        }
        return ERR_OK;
    }
    if (err != ERR_OK) {
        (void)pbuf_free(p);
        return err;
    }
    c->rx_bytes += p->tot_len;
    if (c->service != LAN_ECHO) {
        tcp_recved(pcb, p->tot_len);
        (void)pbuf_free(p);
        return ERR_OK;
    }
    if (c->pending == NULL) {
        c->pending = p;
    } else {
        pbuf_cat(c->pending, p);
    }
    lan_echo_flush(c);
    return ERR_OK;
}

static err_t lan_sent(void *arg, struct tcp_pcb *pcb, u16_t len) {
    lan_connection_t *c = (lan_connection_t *)arg;
    (void)pcb;
    (void)len;
    if (c->service == LAN_ECHO) {
        lan_echo_flush(c);
    } else if (c->service == LAN_CHARGEN) {
        lan_chargen_fill(c);
    }
    return ERR_OK;
}

static err_t lan_poll(void *arg, struct tcp_pcb *pcb) {
    return lan_sent(arg, pcb, 0U);
}

/* The pcb is already freed by lwIP. */
static void lan_error(void *arg, err_t err) {
    lan_connection_t *c = (lan_connection_t *)arg;
    (void)err;
    if (c != NULL) {
        c->pcb = NULL;
        lan_connection_close(c);
    }
}

static int lan_listen(uint16_t port, lan_service_t service) {
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (pcb == NULL || tcp_bind(pcb, IP4_ADDR_ANY, port) != ERR_OK) {
        return 0;
    }
    struct tcp_pcb *listening = tcp_listen_with_backlog(pcb, 2U);
    if (listening == NULL) {
        return 0;
    }
    tcp_arg(listening, (void *)(uintptr_t)service);
    tcp_accept(listening, lan_accept);
    return 1;
}

/* ---- UDP services ------------------------------------------------------------------------------- */
static void lan_udp_echo(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
    (void)arg;
    if (p == NULL) {
        return;
    }
    if (udp_sendto(pcb, p, addr, port) == ERR_OK) {
        ++counters.udp_echoed;
    }
    (void)pbuf_free(p);
}

/* "stats", "ping a.b.c.d [count]", "quit"; the answer is one text datagram. */
static void lan_control(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
    (void)arg;
    if (p == NULL) {
        return;
    }
    char command[40];
    const u16_t length = pbuf_copy_partial(p, command, sizeof(command) - 1U, 0U);
    (void)pbuf_free(p);
    command[length] = '\0';
    for (u16_t i = 0U; i < length; ++i) {
        if (command[i] == '\r' || command[i] == '\n') {
            command[i] = '\0';
        }
    }
    const char *answer = "?";
    if (strcmp(command, "quit") == 0) {
        quit_requested = 1U;
        answer = "bye";
    } else if (strcmp(command, "stats") == 0) {
        lan_print_stats();
        answer = "stats printed on the console";
    } else if (memcmp(command, "ping ", 5U) == 0) {
        char *count_text = command + 5;
        while (*count_text != '\0' && *count_text != ' ') {
            ++count_text;
        }
        uint32_t count = 1U;
        if (*count_text == ' ') {
            *count_text++ = '\0';
            count = (uint32_t)(*count_text - '0');
            count = count == 0U || count > 9U ? 1U : count;
        }
        ip4_addr_t target4;
        if (ip4addr_aton(command + 5, &target4) != 0) {
            ip_addr_t target;
            ip_addr_copy_from_ip4(target, target4);
            /* Answer first: the ping runs the poll loop, and the sender may wait for us. */
            answer = "ping started, results on the console";
            struct pbuf *reply = pbuf_alloc(PBUF_TRANSPORT, (u16_t)strlen(answer), PBUF_RAM);
            if (reply != NULL) {
                (void)pbuf_take(reply, answer, (u16_t)strlen(answer));
                (void)udp_sendto(pcb, reply, addr, port);
                (void)pbuf_free(reply);
            }
#if defined(CONFIG_NEON_MDF_NET_NO_SYS)
            (void)lan_ping(&target, count);
#else
            if (ping_request_count == 0U) {
                ip_addr_copy(ping_request_target, target);
                ping_request_count = count;
            }
#endif
            return;
        }
    }
    struct pbuf *reply = pbuf_alloc(PBUF_TRANSPORT, (u16_t)strlen(answer), PBUF_RAM);
    if (reply != NULL) {
        (void)pbuf_take(reply, answer, (u16_t)strlen(answer));
        (void)udp_sendto(pcb, reply, addr, port);
        (void)pbuf_free(reply);
    }
}

/* ---- ICMP echo client --------------------------------------------------------------------------- */
/* Raw receive sees every ICMP packet first; only our own echo reply is eaten. */
static u8_t lan_ping_recv(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *addr) {
    (void)arg;
    (void)pcb;
    uint8_t header[60U + sizeof(struct icmp_echo_hdr)];
    const u16_t copied = pbuf_copy_partial(p, header, sizeof(header), 0U);
    const uint32_t ihl = (uint32_t)(header[0] & 0x0FU) * 4U;
    if (copied < 20U || copied < ihl + sizeof(struct icmp_echo_hdr) || !ip_addr_eq(addr, &ping_target)) {
        return 0U;
    }
    const struct icmp_echo_hdr *echo = (const struct icmp_echo_hdr *)(void *)(header + ihl);
    if (ICMPH_TYPE(echo) != ICMP_ER || echo->id != PP_HTONS(LAN_PING_ID) || echo->seqno != lwip_htons(ping_sequence)) {
        return 0U;
    }
    ping_rtt_us = (uint32_t)(fx1_mtime() - ping_sent_at) / (FX1_MTIME_HZ / 1000000U);
    ping_answered = 1U;
    (void)pbuf_free(p);
    return 1U;
}

/* count echo requests, one at a time; returns the number answered. */
static int lan_ping(const ip_addr_t *target, uint32_t count) {
    int answered = 0;
    ip_addr_copy(ping_target, *target);
    for (uint32_t i = 0U; i < count; ++i) {
        LAN_LOCK();
        struct pbuf *p = pbuf_alloc(PBUF_IP, (u16_t)(sizeof(struct icmp_echo_hdr) + LAN_PING_DATA_BYTES), PBUF_RAM);
        LAN_UNLOCK();
        if (p == NULL) {
            break;
        }
        struct icmp_echo_hdr *echo = (struct icmp_echo_hdr *)p->payload;
        ++ping_sequence;
        ICMPH_TYPE_SET(echo, ICMP_ECHO);
        ICMPH_CODE_SET(echo, 0U);
        echo->id = PP_HTONS(LAN_PING_ID);
        echo->seqno = lwip_htons(ping_sequence);
        echo->chksum = 0U;
        uint8_t *data = (uint8_t *)p->payload + sizeof(*echo);
        for (uint32_t k = 0U; k < LAN_PING_DATA_BYTES; ++k) {
            data[k] = lan_pattern(k + i);
        }
        echo->chksum = inet_chksum(p->payload, p->len);
        ping_answered = 0U;
        ping_sent_at = fx1_mtime();
        LAN_LOCK();
        const err_t err = raw_sendto(ping_pcb, p, target);
        (void)pbuf_free(p);
        LAN_UNLOCK();
        fx1_puts("[NET_LAN] ping ");
        fx1_puts(ipaddr_ntoa(target));
        fx1_puts(" seq=");
        fx1_putdec(ping_sequence);
        if (err == ERR_OK && lan_wait(&ping_answered, LAN_PING_TIMEOUT_MS)) {
            ++answered;
            ++counters.pings_answered;
            fx1_puts(" time_us=");
            fx1_putdec(ping_rtt_us);
            fx1_putc('\n');
        } else {
            fx1_puts(" timeout\n");
        }
    }
    return answered;
}

#if defined(CONFIG_NET_LAN_SNIFF_FRAMES) && CONFIG_NET_LAN_SNIFF_FRAMES > 0
/* Log source MAC, EtherType and, for ARP/IPv4, the addresses of the first received frames. */
static err_t lan_sniff_input(struct pbuf *p, struct netif *netif) {
    uint8_t h[ETH_PAD_SIZE + 14U + 20U];
    if (sniff_left > 0U && pbuf_copy_partial(p, h, sizeof(h), 0U) == sizeof(h)) {
        const uint8_t *e = h + ETH_PAD_SIZE;
        const uint32_t type = ((uint32_t)e[12] << 8) | e[13];
        --sniff_left;
        fx1_puts("[NET_LAN] rx from ");
        for (uint32_t i = 6U; i < 12U; ++i) {
            fx1_puthex(e[i]);
            fx1_putc(i < 11U ? ':' : ' ');
        }
        fx1_puts("type ");
        fx1_puthex(type);
        if (type == 0x0806U || type == 0x0800U) {
            /* ARP: sender IP at +14, target at +24; IPv4: source at +12, destination at +16. */
            const uint8_t *a = type == 0x0806U ? e + 14U + 14U : e + 14U + 12U;
            const uint8_t *b = type == 0x0806U ? e + 14U + 24U : e + 14U + 16U;
            uint8_t target[4];
            if (type == 0x0806U) {
                (void)pbuf_copy_partial(p, target, 4U, ETH_PAD_SIZE + 14U + 24U);
                b = target;
            }
            fx1_puts(type == 0x0806U ? " ARP " : " IPv4 ");
            for (uint32_t i = 0U; i < 4U; ++i) {
                fx1_putdec(a[i]);
                fx1_putc(i < 3U ? '.' : ' ');
            }
            fx1_puts("-> ");
            for (uint32_t i = 0U; i < 4U; ++i) {
                fx1_putdec(b[i]);
                fx1_putc(i < 3U ? '.' : '\n');
            }
        } else {
            fx1_putc('\n');
        }
    }
    return sniff_next(p, netif);
}
#endif

static int lan_start_services(void) {
    ping_pcb = raw_new(IP_PROTO_ICMP);
    struct udp_pcb *echo = udp_new_ip_type(IPADDR_TYPE_V4);
    control_pcb = udp_new_ip_type(IPADDR_TYPE_V4);
    if (ping_pcb == NULL || echo == NULL || control_pcb == NULL) {
        return 0;
    }
    raw_recv(ping_pcb, lan_ping_recv, NULL);
    (void)raw_bind(ping_pcb, IP4_ADDR_ANY);
    if (udp_bind(echo, IP4_ADDR_ANY, LAN_ECHO_PORT) != ERR_OK ||
        udp_bind(control_pcb, IP4_ADDR_ANY, LAN_CONTROL_PORT) != ERR_OK) {
        return 0;
    }
    udp_recv(echo, lan_udp_echo, NULL);
    udp_recv(control_pcb, lan_control, NULL);
    return lan_listen(LAN_ECHO_PORT, LAN_ECHO) && lan_listen(LAN_DISCARD_PORT, LAN_DISCARD) &&
           lan_listen(LAN_CHARGEN_PORT, LAN_CHARGEN);
}

/* Abort what is still open before the interface goes away; listeners stay (lwIP has no deinit). */
static void lan_stop_services(void) {
    for (uint32_t i = 0U; i < LAN_MAX_CONNECTIONS; ++i) {
        if (connections[i].used != 0U && connections[i].pcb != NULL) {
            struct tcp_pcb *pcb = connections[i].pcb;
            connections[i].pcb = NULL;
            tcp_arg(pcb, NULL);
            tcp_abort(pcb);
            lan_connection_close(&connections[i]);
        }
    }
}

#if !defined(FX1_PLATFORM_FPGA)
/* ---- VP self test: the example's own clients against its own services ---------------------------- */
static void lan_udp_client_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
    (void)arg;
    (void)pcb;
    (void)addr;
    (void)port;
    if (p == NULL) {
        return;
    }
    const uint32_t size = p->tot_len;
    uint32_t bad = size > sizeof(scratch) ? 1U : 0U;
    if (bad == 0U) {
        (void)pbuf_copy_partial(p, scratch, (u16_t)size, 0U);
        for (uint32_t i = 0U; i < size; ++i) {
            bad += scratch[i] != lan_pattern(i + size) ? 1U : 0U;
        }
    }
    (void)pbuf_free(p);
    udp_reply_bad = bad;
    udp_reply_bytes = size;
}

static int lan_udp_round_trip(struct udp_pcb *pcb, const ip_addr_t *to, uint32_t size_bytes) {
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)size_bytes, PBUF_RAM);
    if (p == NULL) {
        return 0;
    }
    for (uint32_t i = 0U; i < size_bytes; ++i) {
        scratch[i] = lan_pattern(i + size_bytes);
    }
    (void)pbuf_take(p, scratch, (u16_t)size_bytes);
    udp_reply_bytes = 0U;
    const err_t err = udp_sendto(pcb, p, to, LAN_ECHO_PORT);
    (void)pbuf_free(p);
    return err == ERR_OK && lan_wait(&udp_reply_bytes, LAN_STEP_TIMEOUT_MS) && udp_reply_bytes == size_bytes &&
           udp_reply_bad == 0U;
}

static void lan_client_push(lan_client_t *client) {
    uint8_t chunk[256];
    while (client->tx_queued < client->tx_total && tcp_sndbuf(client->pcb) >= sizeof(chunk)) {
        uint32_t n = client->tx_total - client->tx_queued;
        n = n > sizeof(chunk) ? sizeof(chunk) : n;
        for (uint32_t i = 0U; i < n; ++i) {
            chunk[i] = lan_pattern(client->tx_queued + i);
        }
        if (tcp_write(client->pcb, chunk, (u16_t)n, TCP_WRITE_FLAG_COPY) != ERR_OK) {
            break;
        }
        client->tx_queued += n;
    }
    (void)tcp_output(client->pcb);
    if (client->tx_acked >= client->tx_total && client->rx_bytes >= client->rx_expected && client->state == 1) {
        tcp_arg(client->pcb, NULL);
        tcp_recv(client->pcb, NULL);
        tcp_sent(client->pcb, NULL);
        tcp_err(client->pcb, NULL);
        if (tcp_close(client->pcb) != ERR_OK) {
            tcp_abort(client->pcb);
        }
        client->pcb = NULL;
        client->state = 2;
    }
}

static err_t lan_client_connected(void *arg, struct tcp_pcb *pcb, err_t err) {
    lan_client_t *client = (lan_client_t *)arg;
    (void)pcb;
    if (err != ERR_OK) {
        client->state = -1;
        return err;
    }
    client->state = 1;
    lan_client_push(client);
    return ERR_OK;
}

static err_t lan_client_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    lan_client_t *client = (lan_client_t *)arg;
    if (p == NULL || err != ERR_OK) {
        if (p != NULL) {
            (void)pbuf_free(p);
        }
        client->state = client->rx_bytes >= client->rx_expected ? client->state : -1;
        return ERR_OK;
    }
    for (struct pbuf *q = p; q != NULL; q = q->next) {
        const uint8_t *data = (const uint8_t *)q->payload;
        for (u16_t i = 0U; i < q->len; ++i) {
            const uint32_t offset = client->rx_bytes + i;
            const uint8_t expected = client->peer == LAN_CHARGEN ? chargen_data[offset % LAN_CHARGEN_CHUNK_BYTES]
                                                                 : lan_pattern(offset);
            client->rx_bad += data[i] != expected ? 1U : 0U;
        }
        client->rx_bytes += q->len;
    }
    tcp_recved(pcb, p->tot_len);
    (void)pbuf_free(p);
    lan_client_push(client);
    return ERR_OK;
}

static err_t lan_client_sent(void *arg, struct tcp_pcb *pcb, u16_t len) {
    lan_client_t *client = (lan_client_t *)arg;
    (void)pcb;
    client->tx_acked += len;
    lan_client_push(client);
    return ERR_OK;
}

static void lan_client_error(void *arg, err_t err) {
    lan_client_t *client = (lan_client_t *)arg;
    (void)err;
    client->pcb = NULL;
    client->state = -1;
}

/* Connect to the own service `peer`, send tx_bytes of pattern, receive at least rx_bytes, close. */
static int lan_tcp_client(const ip_addr_t *to, lan_service_t peer, uint32_t tx_bytes, uint32_t rx_bytes) {
    static const uint16_t ports[] = {LAN_ECHO_PORT, LAN_DISCARD_PORT, LAN_CHARGEN_PORT};
    lan_client_t client;
    memset(&client, 0, sizeof(client));
    client.peer = peer;
    client.tx_total = tx_bytes;
    client.rx_expected = rx_bytes;
    client.pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (client.pcb == NULL) {
        return 0;
    }
    tcp_arg(client.pcb, &client);
    tcp_recv(client.pcb, lan_client_recv);
    tcp_sent(client.pcb, lan_client_sent);
    tcp_err(client.pcb, lan_client_error);
    if (tcp_connect(client.pcb, to, ports[peer], lan_client_connected) != ERR_OK) {
        tcp_abort(client.pcb);
        return 0;
    }
    const uint32_t start = sys_now();
    while (client.state == 0 || client.state == 1) {
        if (sys_now() - start >= LAN_STEP_TIMEOUT_MS * 3U || neon_net_poll(net) != NEON_OK) {
            if (client.pcb != NULL) {
                tcp_arg(client.pcb, NULL);
                tcp_abort(client.pcb);
            }
            return 0;
        }
    }
    const uint32_t ms = sys_now() - start;
    fx1_puts("[NET_LAN] tcp client port ");
    fx1_putdec(ports[peer]);
    fx1_puts(" tx=");
    fx1_putdec(client.tx_acked);
    fx1_puts(" rx=");
    fx1_putdec(client.rx_bytes);
    fx1_puts(" ms=");
    fx1_putdec(ms);
    fx1_putc('\n');
    return client.state == 2 && client.rx_bad == 0U && client.tx_acked == tx_bytes && client.rx_bytes >= rx_bytes;
}

static void lan_self_test(const ip_addr_t *own) {
    lan_check(lan_ping(own, 3U) == 3, "3 pings to the own address through MAC/DMA/PHY (ARP first)");
    struct udp_pcb *client = udp_new_ip_type(IPADDR_TYPE_V4);
    lan_check(client != NULL && udp_bind(client, IP4_ADDR_ANY, 0U) == ERR_OK, "UDP client bound");
    udp_recv(client, lan_udp_client_recv, NULL);
    static const uint16_t sizes[] = {1U, 64U, 512U, 1472U, 1473U, 4000U, LAN_SELF_UDP_MAX_BYTES};
    for (uint32_t i = 0U; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        fx1_puts("[NET_LAN] UDP echo bytes=");
        fx1_putdec(sizes[i]);
        fx1_putc('\n');
        lan_check(lan_udp_round_trip(client, own, sizes[i]), "UDP echo round trip (>1472: IPv4 fragments)");
    }
    udp_remove(client);
    lan_check(lan_tcp_client(own, LAN_ECHO, LAN_SELF_TCP_BYTES, LAN_SELF_TCP_BYTES), "TCP echo 16 KiB verified");
    lan_check(lan_tcp_client(own, LAN_DISCARD, LAN_SELF_TCP_BYTES, 0U), "TCP discard 16 KiB acknowledged");
    lan_check(lan_tcp_client(own, LAN_CHARGEN, 0U, LAN_SELF_TCP_BYTES), "TCP chargen 16 KiB verified");
    /* Let the services see the last FIN/ACKs before the counters are read. */
    const uint32_t start = sys_now();
    while (sys_now() - start < 500U) {
        (void)neon_net_poll(net);
    }
    lan_check(counters.udp_echoed == sizeof(sizes) / sizeof(sizes[0]) && counters.tcp_accepted == 3U,
              "service counters: 7 UDP echoes, 3 TCP connections");
}
#endif
