/**
 * @file    main.c
 * @brief   TCP throughput of neon_net (lwIP 2.2.1 bare metal) and neon_eth against the own address.
 * @details One TCP sink (server) and one TCP source (client) in the same image talk to the own IPv4
 *          address; every segment and every ACK leaves through the driver, the DMA and the MAC and comes
 *          back from a loopback, so one CPU carries the send and the receive path of the stack:
 *          - FX1_FPGA: PHY loopback (BMCR loopback of the board's VSC8531, the line is not used, no LAN);
 *          - FX1 (VP): `--eth-peer loopback`.
 *          A checked transfer (the sink compares every byte with the pattern sent) proves the data path,
 *          then a timed one (the sink does not read the data) gives the throughput of the stack, the
 *          driver and the MAC alone. Every check prints PASS/FAIL; the driver counters follow.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_net.h"
#include "sdkconfig.h"
#include "fx1_fw.h"
#include "lwip/ip4_addr.h"
#include "lwip/pbuf.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include <stddef.h>
#include <string.h>

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define PERF_PORT 5001U
#define PERF_PATTERN_PERIOD 251U
#define PERF_STEP_TIMEOUT_MS 10000U
#define PERF_CLOSE_MS 200U
#define PERF_FAIL_BASE 0xC200U
#define PERF_STATE_CONNECTING 0U
#define PERF_STATE_RUNNING 1U
#define PERF_STATE_FAILED 2U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/** The source side of a transfer. */
typedef struct {
    struct tcp_pcb *pcb;
    uint32_t total;
    uint32_t queued;
    volatile uint32_t state;
} perf_client_t;

/** The sink side of a transfer. */
typedef struct {
    struct tcp_pcb *pcb;
    uint32_t expected;
    uint32_t received;
    uint32_t bad;
    uint32_t verify;
    uint32_t done_ms;
    volatile uint32_t done;
} perf_sink_t;

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static neon_net_handle_t *net;
static uint32_t checks;
static uint32_t failures;
static struct tcp_pcb *listener;
static perf_client_t client;
static perf_sink_t sink;
/** The stream: byte n is source[n % PERF_PATTERN_PERIOD]; long enough for one tcp_write of the window. */
static uint8_t source[PERF_PATTERN_PERIOD + TCP_SND_BUF];

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static void perf_log(const char *text);
static void perf_log_value(const char *text, uint32_t value, const char *unit);
static void perf_check(int ok, const char *name);
static neon_status_t perf_bring_up(void);
static void perf_print_stats(void);
static err_t perf_sink_accept(void *arg, struct tcp_pcb *pcb, err_t err);
static err_t perf_sink_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err);
static void perf_sink_error(void *arg, err_t err);
static void perf_client_push(void);
static err_t perf_client_connected(void *arg, struct tcp_pcb *pcb, err_t err);
static err_t perf_client_sent(void *arg, struct tcp_pcb *pcb, u16_t len);
static err_t perf_client_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err);
static void perf_client_error(void *arg, err_t err);
static void perf_poll_for(uint32_t ms);
static int perf_transfer(const ip_addr_t *own, uint32_t bytes, uint32_t verify);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/**
 * @brief Bring the interface up on the loopback, run the two transfers and stop.
 * @return 0 when every check passed (fx1_exit: PASS), otherwise PERF_FAIL_BASE + failed checks.
 */
int main(void) {
    perf_log("NET_PERF start, platform "
#if defined(FX1_PLATFORM_FPGA)
             FX1_PLATFORM_NAME ", PHY loopback"
#else
             "VP, eth-peer loopback"
#endif
    );
#if defined(CONFIG_NEON_MDF_NET_CHECKSUM_OFFLOAD)
    perf_log("IPv4/TCP checksums: MAC offload");
#else
    perf_log("IPv4/TCP checksums: software");
#endif
    for (uint32_t i = 0U; i < sizeof(source); ++i) {
        source[i] = (uint8_t)((i % PERF_PATTERN_PERIOD) * 31U + 7U);
    }
    perf_check(neon_net_init(&net, NEON_NET0) == NEON_OK, "neon_net_init");
    const neon_status_t up = perf_bring_up();
    perf_check(up == NEON_OK, "loopback link up and IPv4 address");
    if (up == NEON_OK) {
        neon_net_info_t info;
        (void)neon_net_get_info(net, &info);
        ip_addr_t own;
        IP_ADDR4(&own, info.ipv4_address[0], info.ipv4_address[1], info.ipv4_address[2], info.ipv4_address[3]);
        listener = tcp_new();
        if (listener != NULL && tcp_bind(listener, IP_ADDR_ANY, PERF_PORT) == ERR_OK) {
            listener = tcp_listen(listener);
        }
        perf_check(listener != NULL, "TCP sink listening");
        if (listener != NULL) {
            tcp_accept(listener, perf_sink_accept);
            perf_check(perf_transfer(&own, CONFIG_NET_PERF_VERIFY_BYTES, 1U), "TCP transfer, every byte checked");
            perf_check(perf_transfer(&own, CONFIG_NET_PERF_BYTES, 0U), "TCP transfer, timed");
            (void)tcp_close(listener);
        }
    }
    perf_print_stats();
    perf_check(neon_net_stop(net) == NEON_OK, "neon_net_stop (MAC/DMA quiescent)");
    perf_check(neon_net_deinit(net) == NEON_OK, "neon_net_deinit");
    perf_log_value("SUMMARY checks", checks, "");
    perf_log_value("SUMMARY failed", failures, "");
    return failures == 0U ? 0 : (int)(PERF_FAIL_BASE + failures);
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static void perf_log(const char *text) {
    fx1_puts("[NET_PERF] ");
    fx1_puts(text);
    fx1_putc('\n');
}

static void perf_log_value(const char *text, uint32_t value, const char *unit) {
    fx1_puts("[NET_PERF] ");
    fx1_puts(text);
    fx1_putc('=');
    fx1_putdec(value);
    fx1_puts(unit);
    fx1_putc('\n');
}

static void perf_check(int ok, const char *name) {
    ++checks;
    fx1_puts(ok ? "[NET_PERF] PASS " : "[NET_PERF] FAIL ");
    fx1_putdec(checks);
    fx1_putc(' ');
    fx1_puts(name);
    fx1_putc('\n');
    if (!ok) {
        ++failures;
    }
}

/* Static address on a private subnet; FPGA: PHY loopback at a forced 100 Mbps. */
static neon_status_t perf_bring_up(void) {
    neon_net_config_t config;
    (void)neon_net_get_default_config(&config);
    memcpy(config.hostname, "fx1-net-perf", sizeof("fx1-net-perf"));
    config.ipv4_mode = NEON_NET_IPV4_STATIC;
    static const uint8_t address[4] = {192U, 168U, 77U, 2U};
    static const uint8_t netmask[4] = {255U, 255U, 255U, 0U};
    memcpy(config.ipv4_address, address, sizeof(address));
    memcpy(config.ipv4_netmask, netmask, sizeof(netmask));
    memset(config.ipv4_gateway, 0, sizeof(config.ipv4_gateway));
#if defined(FX1_PLATFORM_FPGA)
    config.eth.phy_loopback = 1U;
    config.eth.autonegotiation = 0U;
    config.eth.speed_mbps = 100U;
#endif
    neon_status_t status = neon_net_set_config(net, &config);
    if (status == NEON_OK) {
        status = neon_net_start(net);
    }
    if (status == NEON_OK) {
        status = neon_net_wait_ready(net, PERF_STEP_TIMEOUT_MS);
    }
    if (status != NEON_OK) {
        perf_log_value("bring-up failed, status", (uint32_t)status, "");
    }
    return status;
}

static void perf_print_stats(void) {
    neon_net_stats_t stats;
    if (neon_net_get_stats(net, &stats) != NEON_OK) {
        return;
    }
    perf_log_value("stats eth tx_frames", stats.eth.tx_frames, "");
    perf_log_value("stats eth rx_frames", stats.eth.rx_frames, "");
    perf_log_value("stats eth tx_errors", stats.eth.tx_errors, "");
    perf_log_value("stats eth rx_errors", stats.eth.rx_errors, "");
    perf_log_value("stats mac rx_crc_errors", stats.eth.mac_rx_crc_errors, "");
    perf_log_value("stats mac rx_dropped", stats.eth.mac_rx_dropped, "");
    perf_log_value("stats rx_no_buffer", stats.rx_no_buffer, "");
    perf_log_value("stats rx_queue_full", stats.rx_queue_full, "");
    perf_log_value("stats tx_ring_full", stats.tx_ring_full, "");
    perf_log_value("stats rx_checksum_errors", stats.rx_checksum_errors, "");
}

static err_t perf_sink_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    if (err != ERR_OK || pcb == NULL || sink.pcb != NULL) {
        return ERR_VAL;
    }
    sink.pcb = pcb;
    tcp_arg(pcb, &sink);
    tcp_recv(pcb, perf_sink_recv);
    tcp_err(pcb, perf_sink_error);
    return ERR_OK;
}

static err_t perf_sink_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)arg;
    if (p == NULL) {
        sink.pcb = NULL;
        tcp_arg(pcb, NULL);
        tcp_recv(pcb, NULL);
        tcp_err(pcb, NULL);
        (void)tcp_close(pcb);
        return ERR_OK;
    }
    if (err != ERR_OK) {
        pbuf_free(p);
        return ERR_OK;
    }
    if (sink.verify != 0U) {
        uint32_t offset = sink.received;
        for (const struct pbuf *q = p; q != NULL; q = q->next) {
            const uint8_t *data = (const uint8_t *)q->payload;
            for (uint32_t i = 0U; i < q->len; ++i) {
                if (data[i] != source[(offset + i) % PERF_PATTERN_PERIOD]) {
                    ++sink.bad;
                }
            }
            offset += q->len;
        }
    }
    sink.received += p->tot_len;
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    if (sink.received >= sink.expected && sink.done == 0U) {
        sink.done_ms = sys_now();
        sink.done = 1U;
    }
    return ERR_OK;
}

static void perf_sink_error(void *arg, err_t err) {
    (void)arg;
    (void)err;
    sink.pcb = NULL; /* lwIP freed it */
}

/* Queue as much of the stream as the send buffer takes (lwIP copies it). */
static void perf_client_push(void) {
    struct tcp_pcb *pcb = client.pcb;
    if (pcb == NULL) {
        return;
    }
    while (client.queued < client.total) {
        uint32_t room = tcp_sndbuf(pcb);
        uint32_t n = client.total - client.queued;
        if (n > room) {
            n = room;
        }
        if (n > TCP_SND_BUF) {
            n = TCP_SND_BUF;
        }
        if (n == 0U || tcp_write(pcb, &source[client.queued % PERF_PATTERN_PERIOD], (u16_t)n,
                                 TCP_WRITE_FLAG_COPY) != ERR_OK) {
            break;
        }
        client.queued += n;
    }
    (void)tcp_output(pcb);
}

static err_t perf_client_connected(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    (void)pcb;
    if (err != ERR_OK) {
        client.state = PERF_STATE_FAILED;
        return ERR_OK;
    }
    client.state = PERF_STATE_RUNNING;
    perf_client_push();
    return ERR_OK;
}

static err_t perf_client_sent(void *arg, struct tcp_pcb *pcb, u16_t len) {
    (void)arg;
    (void)pcb;
    (void)len;
    perf_client_push();
    return ERR_OK;
}

static err_t perf_client_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)arg;
    (void)err;
    if (p != NULL) {
        tcp_recved(pcb, p->tot_len);
        pbuf_free(p);
    }
    return ERR_OK;
}

static void perf_client_error(void *arg, err_t err) {
    (void)arg;
    (void)err;
    client.pcb = NULL; /* lwIP freed it */
    client.state = PERF_STATE_FAILED;
}

static void perf_poll_for(uint32_t ms) {
    const uint32_t start = sys_now();
    while (sys_now() - start < ms) {
        (void)neon_net_poll(net);
    }
}

/* One connection, `bytes` from the client to the sink; the time runs from connect to the last byte. */
static int perf_transfer(const ip_addr_t *own, uint32_t bytes, uint32_t verify) {
    memset(&client, 0, sizeof(client));
    memset(&sink, 0, sizeof(sink));
    client.total = bytes;
    client.state = PERF_STATE_CONNECTING;
    sink.expected = bytes;
    sink.verify = verify;
    client.pcb = tcp_new();
    if (client.pcb == NULL) {
        return 0;
    }
    tcp_arg(client.pcb, &client);
    tcp_err(client.pcb, perf_client_error);
    tcp_sent(client.pcb, perf_client_sent);
    tcp_recv(client.pcb, perf_client_recv);
    const uint32_t start_ms = sys_now();
    if (tcp_connect(client.pcb, own, PERF_PORT, perf_client_connected) != ERR_OK) {
        (void)tcp_close(client.pcb);
        client.pcb = NULL;
        return 0;
    }
    while (sink.done == 0U && client.state != PERF_STATE_FAILED &&
           sys_now() - start_ms < (uint32_t)CONFIG_NET_PERF_TIMEOUT_MS) {
        if (neon_net_poll(net) != NEON_OK) {
            perf_log("network service failed (driver faulted)");
            break;
        }
    }
    const uint32_t done = sink.done;
    const uint32_t elapsed_ms = done != 0U ? sink.done_ms - start_ms : sys_now() - start_ms;
    if (client.pcb != NULL) {
        tcp_arg(client.pcb, NULL);
        tcp_sent(client.pcb, NULL);
        tcp_recv(client.pcb, NULL);
        tcp_err(client.pcb, NULL);
        if (tcp_close(client.pcb) != ERR_OK) {
            tcp_abort(client.pcb);
        }
        client.pcb = NULL;
    }
    perf_poll_for(PERF_CLOSE_MS); /* FIN exchange; the sink closes its side */
    fx1_puts("[NET_PERF] tcp ");
    fx1_putdec(sink.received);
    fx1_puts(" bytes in ");
    fx1_putdec(elapsed_ms);
    fx1_puts(" ms");
    if (done != 0U && elapsed_ms != 0U) {
        fx1_puts(" = ");
        fx1_putdec((bytes * 8U) / elapsed_ms); /* bytes <= 16 MiB: no overflow */
        fx1_puts(" kbit/s");
    }
    if (verify != 0U) {
        fx1_puts(", bad bytes ");
        fx1_putdec(sink.bad);
    }
    fx1_putc('\n');
    return done != 0U && sink.received == bytes && sink.bad == 0U;
}
