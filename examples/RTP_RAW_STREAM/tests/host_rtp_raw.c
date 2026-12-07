/*
 * Host test of Src/rtp_raw.c (make host-test): frames of a known pattern go
 * through the board packetizer and a stub fx1_eth_udp_send_ddr() that sends
 * each packet to a UDP socket; tools/rtp_raw_recv.py receives and saves them,
 * tests/check_frames.py compares every pixel with the same pattern.
 *
 *   host_rtp_raw <ip> <port> <frames>
 *
 * Pattern of frame f, pixel (x, y): R = (x + 3f) & 255, G = (y + 5f) & 255,
 * B = (x ^ y) & 255.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "fx1_eth.h"
#include "rtp_raw.h"

#define W      640u
#define H      360u
#define STRIDE (3u * W)
#define BASE   0x91000000u

static uint8_t frame[STRIDE * H];
static int sock;
static struct sockaddr_in dst;
static unsigned long sent;

uint32_t fx1_eth_udp_send_ddr(uint32_t sport, const uint8_t *head, uint32_t hlen, uint32_t ddr, uint32_t dlen)
{
    (void)sport;
    uint8_t pkt[1600];
    if (hlen + dlen > sizeof pkt || ddr < BASE || ddr - BASE + dlen > sizeof frame) return FX1_ETH_E_LEN;
    memcpy(pkt, head, hlen);
    memcpy(pkt + hlen, frame + (ddr - BASE), dlen);
    if (sendto(sock, pkt, hlen + dlen, 0, (const struct sockaddr *)&dst, sizeof dst) != (ssize_t)(hlen + dlen))
        return FX1_ETH_E_TX_ERR;
    if ((++sent & 15u) == 0u) {               /* pace: the receiver is Python */
        const struct timespec ts = {0, 300000};
        nanosleep(&ts, NULL);
    }
    return 0u;
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "usage: %s <ip> <port> <frames>\n", argv[0]);
        return 2;
    }
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)atoi(argv[2]));
    if (sock < 0 || inet_pton(AF_INET, argv[1], &dst.sin_addr) != 1) {
        perror("socket");
        return 2;
    }
    const unsigned n = (unsigned)atoi(argv[3]);
    rtp_raw_t r;
    rtp_raw_init(&r, W, H, STRIDE, 320u, 5005u);
    r.seq = 0xfff0u;                          /* crosses the 16-bit sequence wrap */
    for (unsigned f = 0; f < n; f++) {
        for (unsigned y = 0; y < H; y++)
            for (unsigned x = 0; x < W; x++) {
                uint8_t *p = frame + y * STRIDE + 3u * x;
                p[0] = (uint8_t)(x + 3u * f);
                p[1] = (uint8_t)(y + 5u * f);
                p[2] = (uint8_t)(x ^ y);
            }
        const uint32_t e = rtp_raw_send_frame(&r, BASE, f * 9000u, NULL);
        if (e) {
            fprintf(stderr, "rtp_raw_send_frame: 0x%08x\n", e);
            return 1;
        }
        const struct timespec ts = {0, 30000000};
        nanosleep(&ts, NULL);
    }
    printf("host_rtp_raw: %u frames, %u packets, %u payload bytes, next seq 0x%08x\n", n, r.pkts, r.bytes, r.seq);
    return r.pkts == n * H * 2u ? 0 : 1;
}
