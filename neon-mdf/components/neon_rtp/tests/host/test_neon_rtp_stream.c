/**
 * @file    test_neon_rtp_stream.c
 * @brief   Host test of neon_rtp_stream.c: the packets it queues go out as real UDP datagrams to 127.0.0.1,
 *          where reference depacketizers (GStreamer rtpvrawdepay / rtph264depay, tools/rtp scripts) rebuild
 *          the frames; run_host_test.sh compares them byte for byte with the files written here.
 * @details The neon_eth stand-in models a 64-descriptor TX ring that retires a few descriptors per
 *          neon_eth_get_tx_retired() call (NEON_BUSY when full), and checks every frame: next-hop and
 *          source MAC, EtherType, IPv4 length and header checksum, UDP length and ports, size <= 1514.
 *          Usage: test_neon_rtp_stream <raw-rgb|raw-i420|h264|pace> <port> <expected-file>
 */
#include "neon_rtp_stream.h"
#include "fx1_fw.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define RING 64U
#define RETIRE_PER_CALL 6U

static const uint8_t own_mac[6] = {0x02, 0x46, 0x58, 0x31, 0x00, 0x12};
static const uint8_t hop_mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x56};
static const uint8_t own_ip[4] = {127, 0, 0, 1};

static int udp_socket = -1;
static uint32_t issued, in_flight, frames_sent, frame_errors, busy_returns;
static uint64_t bytes_sent;

/* Byte-exact tests pause every 16 frames for their receivers; the pace test has none, and a pause longer
 * than the pacer's burst (heavily loaded host) would lower the measured rate. */
static int receiver_pause = 1;

uint64_t fx1_mtime(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * FX1_MTIME_HZ + (uint64_t)now.tv_nsec / (1000000000U / FX1_MTIME_HZ);
}

static uint32_t be16(const uint8_t *p) {
    return ((uint32_t)p[0] << 8) | p[1];
}

static void frame_error(const char *what) {
    if (frame_errors++ < 10) {
        fprintf(stderr, "[host] frame error: %s\n", what);
    }
}

neon_status_t neon_eth_transmit_ref(neon_eth_handle_t *handle, const neon_eth_segment_t *segments, uint32_t count,
                                    uint32_t *ticket) {
    (void)handle;
    if (count == 0U || count > NEON_ETH_TX_REF_SEGMENTS_MAX) {
        return NEON_INVALID_PARAM;
    }
    if (in_flight + count > RING) {
        ++busy_returns;
        return NEON_BUSY;
    }
    uint8_t frame[2048];
    uint32_t size = 0U;
    for (uint32_t i = 0U; i < count; ++i) {
        if (segments[i].size_bytes == 0U || size + segments[i].size_bytes > 1514U) {
            return NEON_INVALID_PARAM;
        }
        memcpy(frame + size, segments[i].data, segments[i].size_bytes);
        size += segments[i].size_bytes;
    }
    /* Ethernet, IPv4, UDP as the MAC would put them on the wire */
    if (memcmp(frame, hop_mac, 6) != 0 || memcmp(frame + 6, own_mac, 6) != 0 || be16(frame + 12) != 0x0800U) {
        frame_error("Ethernet header");
    }
    const uint8_t *ip = frame + 14;
    uint32_t sum = 0U;
    for (uint32_t i = 0U; i < 20U; i += 2U) {
        sum += be16(ip + i);
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    if (ip[0] != 0x45U || ip[9] != 17U || sum != 0xFFFFU || be16(ip + 2) != size - 14U) {
        frame_error("IPv4 header (version, protocol, checksum or length)");
    }
    const uint8_t *udp = ip + 20;
    if (be16(udp + 4) != size - 34U) {
        frame_error("UDP length");
    }
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)be16(udp + 2));
    memcpy(&to.sin_addr, ip + 16, 4);
    if (sendto(udp_socket, udp + 8, size - 42U, 0, (const struct sockaddr *)&to, sizeof(to)) < 0) {
        frame_error("sendto");
    }
    ++frames_sent;
    bytes_sent += size;
    in_flight += count;
    issued += count;
    *ticket = issued;
    if (receiver_pause != 0 && (frames_sent % 16U) == 0U) {
        usleep(200); /* the receivers on this host keep up */
    }
    return NEON_OK;
}

neon_status_t neon_eth_get_tx_retired(neon_eth_handle_t *handle, uint32_t *retired) {
    (void)handle;
    in_flight = in_flight > RETIRE_PER_CALL ? in_flight - RETIRE_PER_CALL : 0U;
    *retired = issued - in_flight;
    return NEON_OK;
}

static neon_rtp_stream_t *open_stream(uint16_t port, uint32_t rate_kbps) {
    neon_rtp_stream_config_t config;
    neon_rtp_stream_t *stream = NULL;
    (void)neon_rtp_stream_get_default_config(&config);
    memcpy(config.destination_ip, own_ip, 4);
    config.destination_port = port;
    config.source_port = port;
    config.max_rate_kbps = rate_kbps;
    if (neon_rtp_stream_open(&stream, &config) != NEON_OK ||
        neon_rtp_stream_set_route(stream, own_mac, own_ip, hop_mac) != NEON_OK) {
        fprintf(stderr, "[host] open failed\n");
        exit(2);
    }
    return stream;
}

/* Pump until the job is done; the dummy handle is never dereferenced by the stand-in. */
static void drain(neon_rtp_stream_t *stream) {
    neon_rtp_stream_status_t status;
    do {
        uint32_t queued = 0U;
        if (neon_rtp_stream_pump(stream, (neon_eth_handle_t *)&udp_socket, 8U, &queued) != NEON_OK) {
            fprintf(stderr, "[host] pump failed\n");
            exit(2);
        }
        (void)neon_rtp_stream_get_status(stream, &status);
    } while (status.busy != 0U);
}

static void report(neon_rtp_stream_t *stream, const char *name) {
    neon_rtp_stream_stats_t stats;
    (void)neon_rtp_stream_get_stats(stream, &stats);
    fprintf(stderr,
            "[host] %s: jobs %u done %u aborted %u, packets %u, payload %llu bytes, TX ring full %u, header ring "
            "full %u, pacing holds %u, frame errors %u\n",
            name, stats.jobs_started, stats.jobs_done, stats.jobs_aborted, stats.packets_sent,
            (unsigned long long)stats.payload_bytes_sent, stats.tx_ring_full, stats.header_ring_full,
            stats.pacing_holds, frame_errors);
}

static uint8_t pattern(uint32_t frame, uint32_t offset) {
    return (uint8_t)(offset * 7U + (offset >> 9) * 13U + frame * 41U + 1U);
}

/* RGB 640x360, pgroup 3: what rtpvrawdepay (sampling=RGB) and rtp_raw_rx.py rebuild. */
static int test_raw(FILE *expected, uint16_t port, int i420) {
    const uint32_t width = i420 ? 1920U : 640U;
    const uint32_t lines = i420 ? 1088U * 3U / 2U : 360U;
    const uint32_t pgroup = i420 ? 1U : 3U;
    const uint32_t frames = i420 ? 3U : 5U;
    const uint32_t stride = width * pgroup + (i420 ? 0U : 64U); /* RGB: padded lines, I420: contiguous */
    uint8_t *buffer = malloc((size_t)stride * lines);
    neon_rtp_stream_t *stream = open_stream(port, 0U);
    for (uint32_t f = 0U; f < frames; ++f) {
        for (uint32_t line = 0U; line < lines; ++line) {
            for (uint32_t x = 0U; x < width * pgroup; ++x) {
                buffer[(size_t)line * stride + x] = pattern(f, line * width * pgroup + x);
            }
            fwrite(buffer + (size_t)line * stride, 1, width * pgroup, expected);
        }
        const neon_rtp_raw_frame_t frame = {buffer, width, lines, stride, pgroup, 1U};
        if (neon_rtp_stream_send_raw(stream, &frame, 9000U * (f + 1U)) != NEON_OK) {
            fprintf(stderr, "[host] send_raw refused\n");
            return 2;
        }
        drain(stream);
        usleep(100000);
    }
    report(stream, i420 ? "raw-i420" : "raw-rgb");
    free(buffer);
    return frame_errors != 0U;
}

/* Synthetic access units: NAL units of every size class, with and without restored prefix bytes. */
static int test_h264(FILE *expected, uint16_t port) {
    static uint8_t memory[4U * 1024U * 1024U];
    uint32_t used = 0U;
    neon_rtp_stream_t *stream = open_stream(port, 0U);

    /* sizes of the data part; prefix lengths; NAL header bytes */
    static const struct {
        uint8_t header;
        uint32_t prefix;
        uint32_t size;
    } au[][4] = {
        {{0x67, 0, 19}, {0x68, 0, 5}, {0x65, 0, 150001}, {0, 0, 0}}, /* SPS, PPS, IDR (FU-A) */
        {{0x41, 3, 40000}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}},         /* P, header restored (prefix 3) */
        {{0x41, 0, 1460}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}},          /* fits one packet exactly */
        {{0x41, 0, 1461}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}},          /* one byte too large: 2 FU-A */
        {{0x67, 0, 19}, {0x68, 0, 5}, {0x65, 3, 0}, {0, 0, 0}},      /* prefix only */
        {{0x65, 3, 2919}, {0x01, 0, 7}, {0, 0, 0}, {0, 0, 0}},       /* FU-A ending with a short tail */
    };

    for (uint32_t a = 0U; a < sizeof(au) / sizeof(au[0]); ++a) {
        neon_rtp_nal_t units[4];
        uint32_t count = 0U;
        for (uint32_t u = 0U; u < 4U && au[a][u].header != 0U; ++u) {
            neon_rtp_nal_t *unit = &units[count++];
            memset(unit, 0, sizeof(*unit));
            uint8_t *data = memory + used;
            if (au[a][u].prefix != 0U) {
                unit->prefix[0] = au[a][u].header;
                unit->prefix[1] = 0x9AU;
                unit->prefix[2] = (uint8_t)a;
                unit->prefix_bytes = au[a][u].prefix;
            } else {
                data[0] = au[a][u].header; /* NAL header is the first data byte */
            }
            for (uint32_t i = au[a][u].prefix != 0U ? 0U : 1U; i < au[a][u].size; ++i) {
                data[i] = (uint8_t)(pattern(a, i) | 0x01U); /* no zero bytes: no start code inside */
            }
            unit->data = au[a][u].size != 0U ? data : NULL;
            unit->size_bytes = au[a][u].size;
            used += (au[a][u].size + 7U) & ~3U; /* odd alignment of the next unit */
            used += 1U;
            fwrite("\x00\x00\x00\x01", 1, 4, expected);
            fwrite(unit->prefix, 1, unit->prefix_bytes, expected);
            fwrite(data, 1, unit->size_bytes, expected);
        }
        if (neon_rtp_stream_send_h264(stream, units, count, 3000U * (a + 1U)) != NEON_OK) {
            fprintf(stderr, "[host] send_h264 refused\n");
            return 2;
        }
        drain(stream);
        usleep(100000);
    }
    report(stream, "h264");
    return frame_errors != 0U;
}

/* Rate ceiling: 2 MB at 40 Mbit/s should take about 0.4 s. */
static int test_pace(uint16_t port) {
    static uint8_t buffer[1920U * 1088U];
    neon_rtp_stream_t *stream = open_stream(port, 40000U);
    const neon_rtp_raw_frame_t frame = {buffer, 1920U, 1088U, 1920U, 1U, 1U};
    receiver_pause = 0;
    const uint64_t start = fx1_mtime();
    (void)neon_rtp_stream_send_raw(stream, &frame, 1U);
    drain(stream);
    const double seconds = (double)(fx1_mtime() - start) / FX1_MTIME_HZ;
    const double mbit = sizeof(buffer) * 8.0 / seconds / 1e6;
    report(stream, "pace");
    fprintf(stderr, "[host] pace: %.0f bytes in %.3f s = %.1f Mbit/s (ceiling 40)\n", (double)sizeof(buffer), seconds,
            mbit);
    return (mbit < 36.0 || mbit > 44.0) ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <raw-rgb|raw-i420|h264|pace> <port> [expected-file]\n", argv[0]);
        return 2;
    }
    udp_socket = socket(AF_INET, SOCK_DGRAM, 0);
    const uint16_t port = (uint16_t)atoi(argv[2]);
    FILE *expected = argc > 3 ? fopen(argv[3], "wb") : NULL;
    int result = 2;
    if (strcmp(argv[1], "raw-rgb") == 0 && expected != NULL) {
        result = test_raw(expected, port, 0);
    } else if (strcmp(argv[1], "raw-i420") == 0 && expected != NULL) {
        result = test_raw(expected, port, 1);
    } else if (strcmp(argv[1], "h264") == 0 && expected != NULL) {
        result = test_h264(expected, port);
    } else if (strcmp(argv[1], "pace") == 0) {
        result = test_pace(port);
    }
    if (expected != NULL) {
        fclose(expected);
    }
    fprintf(stderr, "[host] %s: frames %u, %llu bytes, TX ring busy %u -> %s\n", argv[1], frames_sent,
            (unsigned long long)bytes_sent, busy_returns, result == 0 ? "OK" : "FAIL");
    return result;
}
