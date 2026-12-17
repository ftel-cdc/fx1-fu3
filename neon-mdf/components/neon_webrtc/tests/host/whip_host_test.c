/* Host interop test of the neon_webrtc media path: the patched libpeer (ICE, DTLS 1.2 server, DTLS-SRTP), neon_tls_srtp
 * (SRTP AEAD_AES_128_GCM, mbedTLS software GCM) and the mbedTLS 3.6 of neon_tls with the Neon AEAD profile patch,
 * built for Linux, publish 60 dummy H.264 access units over WHIP to a MediaMTX on 127.0.0.1:8889, then DELETE the
 * session. Pass: POST 201, peer connection connected, SRTP packets sent, SRTCP from pion authenticated; MediaMTX logs
 * "1 track (H264)" once pion has decrypted our SRTP. Built and run by run_host_test.sh. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "dtls_srtp.h"
#include "peer_connection.h"

static int state_now = 0;
static void on_state(PeerConnectionState s, void *u) { (void)u; state_now = s; printf("[host] state %s\n", peer_connection_state_to_string(s)); }
static int keyframes = 0;
static void on_kf(void *u) { (void)u; ++keyframes; }

static int http(const char *method, const char *path, const char *body, char *resp, size_t cap) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {0}; a.sin_family = AF_INET; a.sin_port = htons(8889); a.sin_addr.s_addr = htonl(0x7f000001);
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) { perror("connect"); return -1; }
    char head[512];
    int n = snprintf(head, sizeof(head), "%s %s HTTP/1.1\r\nHost: 127.0.0.1:8889\r\nConnection: close\r\n", method, path);
    if (body) n += snprintf(head + n, sizeof(head) - n, "Content-Type: application/sdp\r\nContent-Length: %zu\r\n", strlen(body));
    n += snprintf(head + n, sizeof(head) - n, "\r\n");
    send(s, head, n, 0); if (body) send(s, body, strlen(body), 0);
    size_t got = 0; ssize_t r;
    while ((r = recv(s, resp + got, cap - 1 - got, 0)) > 0) got += r;
    resp[got] = 0; close(s);
    return atoi(resp + 9);
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/hosttest/whip";
    PeerConfiguration cfg; memset(&cfg, 0, sizeof(cfg));
    cfg.video_codec = CODEC_H264; cfg.audio_codec = CODEC_NONE; cfg.datachannel = DATA_CHANNEL_NONE;
    cfg.on_request_keyframe = on_kf;
    PeerConnection *pc = peer_connection_create(&cfg);
    peer_connection_oniceconnectionstatechange(pc, on_state);
    peer_connection_set_video_frame_rate(pc, 15);
    /* Patch 0010: packets built and SRTP-protected in an external buffer (the FX1 AES DMA window on the board). */
    static uint8_t packet_buffer[CONFIG_MTU + 128];
    if (peer_connection_set_video_packet_buffer(pc, packet_buffer, sizeof(packet_buffer) - 1U) != -1 ||
        peer_connection_set_video_packet_buffer(pc, packet_buffer, sizeof(packet_buffer)) != 0) {
        printf("FAIL external video packet buffer\n");
        return 1;
    }
    const char *offer = peer_connection_create_offer(pc);
    printf("[host] offer:\n%s\n", offer);
    static char resp[16384];
    int status = http("POST", path, offer, resp, sizeof(resp));
    printf("[host] POST status %d\n", status);
    char *body = strstr(resp, "\r\n\r\n");
    char location[256] = "";
    char *loc = strcasestr(resp, "\r\nlocation:");
    if (loc) { loc += 11; while (*loc == ' ') ++loc; size_t i = 0; while (loc[i] != '\r' && i < sizeof(location) - 1) { location[i] = loc[i]; ++i; } location[i] = 0; }
    if (status != 201 || !body) { printf("%s\n", resp); return 1; }
    printf("[host] answer:\n%s\n[host] location %s\n", body + 4, location);
    peer_connection_set_remote_description(pc, body + 4, SDP_TYPE_ANSWER);
    for (int i = 0; i < 20000 && state_now != PEER_CONNECTION_CONNECTED; ++i) { peer_connection_loop(pc); usleep(1000); }
    if (state_now != PEER_CONNECTION_CONNECTED) { printf("[host] NOT CONNECTED\n"); return 2; }
    /* Fake H.264 access units: SPS, PPS, IDR slice then P slices (not decodable, enough for transport). */
    static uint8_t au[6000];
    for (int f = 0; f < 60; ++f) {
        size_t n = 0;
        if (f % 15 == 0) {
            const uint8_t sps[] = {0,0,0,1,0x67,0x42,0xe0,0x1f,0x96,0x54,0x05,0x01,0xed,0x00,0xf3,0x9e,0xa0};
            const uint8_t pps[] = {0,0,0,1,0x68,0xce,0x38,0x80};
            memcpy(au + n, sps, sizeof(sps)); n += sizeof(sps); memcpy(au + n, pps, sizeof(pps)); n += sizeof(pps);
            au[n++]=0; au[n++]=0; au[n++]=0; au[n++]=1; au[n++]=0x65;
        } else { au[n++]=0; au[n++]=0; au[n++]=0; au[n++]=1; au[n++]=0x41; }
        size_t payload = f % 15 == 0 ? 4000 : 700;
        for (size_t i = 0; i < payload; ++i) au[n++] = (uint8_t)(0x11 + i * 7 + f);
        if (f < 30) {
            peer_connection_send_video(pc, au, n);
        } else {
            /* Patch 0008: capture timestamps (90 kHz) as a live source gives them, a 66 ms step from 0x10000000.
             * Patch 0009: the NAL units one by one (their bounds are known here), no start-code scan. */
            peer_connection_set_video_timestamp(pc, 0x10000000u + (uint32_t)(f - 30) * 6000u);
            size_t start = 4;
            for (size_t i = 4; i + 4 <= n; ++i) {
                if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 0 && au[i + 3] == 1) {
                    peer_connection_send_video_nalu(pc, au + start, i - start);
                    start = i + 4;
                    i += 3;
                }
            }
            peer_connection_send_video_nalu(pc, au + start, n - start);
        }
        for (int k = 0; k < 60; ++k) { peer_connection_loop(pc); usleep(1000); }
    }
    DtlsSrtp *d = (DtlsSrtp *)peer_connection_get_dtls_srtp(pc);
    printf("[host] srtp_out packets %u, srtcp_in %u, srtcp auth failures %u, keyframe requests %d\n",
           d->srtp_out.rtp_packets, d->srtp_in.rtcp_packets, d->srtp_in.auth_failures, keyframes);
    if (location[0]) { status = http("DELETE", location, NULL, resp, sizeof(resp)); printf("[host] DELETE status %d\n", status); }
    peer_connection_destroy(pc);
    return 0;
}
