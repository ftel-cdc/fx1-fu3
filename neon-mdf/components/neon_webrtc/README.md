# Neon WebRTC (`neon_webrtc`)

Publish one H.264 video track to a WHIP server (RFC 9725) such as MediaMTX, or to viewers that answer an offer carried
by the application's own signaling (peer mode, optional data channels), FreeRTOS on FX1.

```text
neon_webrtc/
  neon_webrtc.h                     API: whip_start / peer_create + peer_set_answer, channel_open/_send, wait_connected,
                                    send_video(_at|_nalus), take_keyframe_request, stats, stop
  src/neon_webrtc.c                 WHIP over HTTP/1.1 (lwIP sockets), session task, mutex around libpeer
  third_party/libpeer/              git submodule github.com/sepfy/libpeer @ 5b849de (MIT), never modified
  patches/000N-*.patch              the Neon changes to libpeer, applied in the build tree at configure time
  port/neon_webrtc_libpeer_port.h   forced include for libpeer: lwIP socket names, IPv6 types, endianness
  port/neon_webrtc_libpeer_port.c   C library pieces (heap, vsnprintf, sscanf, strtoul, time, logs), mDNS stub, raw UDP
  port/neon_webrtc_sctp_stubs.c     SCTP entry points without CONFIG_NEON_MDF_WEBRTC_DATACHANNEL
```

## Build

```cmake
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
include(${NEON_MDF_PATH}/cmake/neon_tls.cmake)
include(${NEON_MDF_PATH}/cmake/neon_webrtc.cmake)
neon_mdf_add_net()
neon_mdf_add_tls()
neon_mdf_add_webrtc()                    # CONFIG_NEON_MDF_WEBRTC (selects CONFIG_NEON_MDF_TLS_DTLS_SRTP)
target_link_libraries(app PRIVATE neon_mdf::webrtc)
```

The submodule must be checked out (not recursively: libpeer's own submodules — libsrtp, usrsctp, cJSON, coreHTTP,
coreMQTT, mbedtls — are not used):

```sh
git -C neon_mdf submodule update --init neon-mdf/components/neon_webrtc/third_party/libpeer
```

At configure time CMake copies `third_party/libpeer/src` into `<build>/neon-webrtc/libpeer` and applies
`patches/*.patch` there in name order (`patch -p1`); a patch that no longer applies stops the configure.

## Peer mode (signaling by the application)

```c
neon_webrtc_ice_server_t stun = {"stun:stun.example.com:3478", NULL, NULL};
neon_webrtc_peer_config_t c = {0};
c.video_fps = 15; c.datachannel = 1; c.ice_servers = &stun; c.ice_server_count = 1;
c.net = net; c.on_event = on_event; c.context = viewer;
static char offer[NEON_WEBRTC_OFFER_MAX_BYTES];
neon_webrtc_peer_create(&s, &c, offer, sizeof(offer));   /* gathers host + server-reflexive candidates */
/* ... offer to the viewer over MQTT/WebSocket/..., its answer back (full candidates, no trickle) ... */
neon_webrtc_peer_set_answer(s, answer);                  /* ICE (controlling), DTLS 1.2 server, SRTP */
/* on_event (session task): STATE (CONNECTED/FAILED/CLOSED), CHANNELS_READY -> neon_webrtc_channel_open(s, "control",
 * &sid), CHANNEL_MESSAGE (text, not NUL-terminated) -> neon_webrtc_channel_send(s, sid, reply, n), KEYFRAME */
neon_webrtc_send_video_nalus(s, units, count, ts);        /* per viewer: its own SRTP keys */
neon_webrtc_stop(s);
```

- Up to `CONFIG_NEON_MDF_WEBRTC_MAX_SESSIONS` sessions (WHIP or peer) at once, one task each; the raw UDP path keeps
  one source port per socket.
- Events run in the session task with its (recursive) mutex held: the callback may open a channel or send on the same
  session, must not block, and copies what it keeps (an application usually queues them to its own task).
- `CONFIG_NEON_MDF_WEBRTC_DATACHANNEL` (default n) builds libpeer's internal SCTP (otherwise
  `port/neon_webrtc_sctp_stubs.c` and `peer_create()` with `datachannel` returns `NEON_NOT_SUPPORTED`): about 5 KiB of
  code; each PeerConnection carries the retransmission and reassembly buffers (about 11 KiB).
- STUN/TURN servers: `stun:` gives the server-reflexive candidate. `turn:` without
  `CONFIG_NEON_MDF_WEBRTC_TURN_CLIENT` too (the TURN server answers the binding request): a viewer's relayed candidate
  then works once its TURN server permits our public address. With `CONFIG_NEON_MDF_WEBRTC_TURN_CLIENT` (patch 0020)
  the first `turn:` server that answers gives an allocation: a relayed candidate in the offer, CreatePermission for the
  viewer's public candidate addresses (one request each: a server refuses a whole request with 403 when one address,
  e.g. a private one, is not allowed), Send/Data indications for the checks, DTLS, SRTP and SCTP of the relayed
  pairs, Refresh at half the lifetime, deallocation when the session ends. Needed where the TURN server sees the
  device at a private address (a LAN routed to it without NAT) or behind a symmetric NAT. Long-term credentials need
  MD5: `neon_tls_mbedtls_config.h` enables `MBEDTLS_MD5_C` with this option (without it the key was not computed and
  the server answered 401). `neon_webrtc_turn_probe()` tries one allocation (a self-test at start-up).
- Offer layout for viewer apps written against IP cameras: `CONFIG_NEON_MDF_WEBRTC_SDP_NAMED_MIDS` (mids
  `video`/`audio`/`data`, patch 0017), `CONFIG_NEON_MDF_WEBRTC_H264_PT` (payload type, default 96),
  `CONFIG_NEON_MDF_WEBRTC_PEER_AUDIO_PCMA` (an m=audio PCMA/8000 sendrecv line; received audio is dropped). Offers
  carry `a=setup:actpass` (patch 0016: libwebrtc does not answer an offer with `passive`).
- `CONFIG_NEON_MDF_WEBRTC_ICE_RX_LOG` (default 0): the first N STUN messages the agents receive, with their source
  (patch 0019).

## What runs where

| Piece | From | Notes |
|---|---|---|
| WHIP signaling | `neon_webrtc.c` | `POST <path>` with the SDP offer (`application/sdp`), `201 Created` + answer + `Location`, `DELETE <Location>` at stop; optional `Authorization: Bearer`. HTTP only (no HTTPS yet). |
| SDP offer | libpeer `sdp.c` | one `m=video` H.264 PT 96 (`packetization-mode=1;profile-level-id=42e01f`, patch 0002), with a data channel an `m=application` (`a=group:BUNDLE 0 1`), session-level ICE credentials, `a=fingerprint:sha-256`, `a=setup:passive`, candidates |
| ICE | libpeer `agent.c`, `stun.c` (patch 0011) | host + server-reflexive candidates, controlling agent (`USE-CANDIDATE` on every check, `ICE-CONTROLLING`), every pair checked at once (one request per 20 ms, round robin, 25 requests per pair), pairs from the host base ordered by remote priority, peer-reflexive candidates learnt from the viewer's checks, bounded parsing of STUN and SDP (patches 0011, 0013); STUN HMAC-SHA1 in software |
| Data channels | libpeer `sctp.c` (patch 0012) | SCTP over DTLS without usrsctp: DCEP OPEN/ACK, reliable ordered messages (retransmission until a SACK, in-order delivery, reassembly up to 4 KiB, one SACK per packet), odd stream IDs as the DTLS server |
| DTLS 1.2 | mbedTLS 3.6 (`neon_tls`, `CONFIG_NEON_MDF_TLS_DTLS_SRTP`) | server role (pion answers `active`), HelloVerify cookies, ECDSA P-256 self-signed certificate generated per session, peer certificate checked against the SDP fingerprint |
| DTLS-SRTP | libpeer `dtls_srtp.c` (patch 0001) + `neon_tls_srtp.h` | only `SRTP_AEAD_AES_128_GCM` (0x0007, RFC 7714) is offered/accepted; keys exported with RFC 5764 `EXTRACTOR-dtls_srtp` |
| SRTP/SRTCP | `neon_tls_srtp.c` | AEAD_AES_128_GCM; GCM on the FX1 AES-GCM engine with `CONFIG_NEON_MDF_TLS_HW_AES_GCM` (one engine call per RTP packet), software otherwise |
| H.264 RTP | libpeer `rtp.c` | single NAL / FU-A (RFC 6184), timestamp step `90000 / video_fps` (patch 0003) or the caller's timestamp per access unit (`neon_webrtc_send_video_at()`, patch 0008), SSRC 1 |
| RTCP in | libpeer `peer_connection.c` | SRTCP decrypted; PLI/FIR -> `neon_webrtc_take_keyframe_request()` |

Patches (all marked `Neon:` in the code; the libpeer clone used to write them is not kept, edit with
`git format-patch` from a libpeer checkout at 5b849de): 0001 SRTP from Neon TLS instead of libsrtp, DTLS retransmission timer on
`ports_get_epoch_time()`, negotiated-profile check; 0002 H.264 fmtp; 0003 video frame rate; 0004 bounded `sscanf`
fields in the ICE candidate parser (network input); 0005 `peer_connection_get_dtls_srtp()`; 0006 IPv4-only lwIP
host address; 0007 seed the CTR_DRBG before the DTLS server's cookie key (libpeer used it unseeded with mbedTLS 3.x);
0008 `peer_connection_set_video_timestamp()`: RTP timestamp of the next access unit (a live camera stamps its capture
time instead of the fixed step); 0009 `peer_connection_send_video_nalu()`: one NAL unit whose bounds the caller knows,
packetized without the byte-by-byte start-code scan (`neon_webrtc_send_video_nalus()`); 0010
`peer_connection_set_video_packet_buffer()`: the video RTP encoder builds its packets (and SRTP protects them in place)
in a caller's buffer. With `CONFIG_NEON_MDF_TLS_HW_GCM_DMA` `neon_webrtc` puts that buffer in the AES DMA window
(`.aes_dma`, FX1 camera Profile 1 from PDI `profile1_crypto_1712`), so the AES-GCM engine's DMA encrypts each packet in
place.

Raw UDP path (`neon_webrtc_config_t.net`): `port/neon_webrtc_libpeer_port.c` gives every datagram to an IPv4 peer a
prebuilt Ethernet/IPv4/UDP header (IPv4 checksum computed, UDP checksum 0) and queues it with
`neon_eth_transmit_segments()` under `LOCK_TCPIP_CORE()`; the next hop comes from lwIP's ARP table, and lwIP's
`sendto()` takes what the path cannot (no ARP entry yet, TX ring full). lwIP keeps the socket for receiving. Board
2026-12-17 (`examples/NET_CAM_WEBRTC` benchmark): 0.42 instead of 1.35 ms per RTP packet; stats `udp_raw_sends`,
`udp_raw_fallbacks`, `udp_send_us`.

Trimmed builds: without `LWIP_DNS` (`CONFIG_NEON_MDF_NET_DNS=n`) the WHIP host must be an IPv4 address and the libpeer
port makes name resolution fail (host candidates on the LAN are addresses); the application may also cut mbedTLS down
to the DTLS server (`neon_tls_mbedtls_config_app.h` of `examples/NET_CAM_WEBRTC`: no TLS client, RSA, PSK, ...).

## Host test

`tests/host/run_host_test.sh` builds libpeer + patches, `neon_tls_srtp` and the mbedTLS of neon_tls for Linux and
publishes 60 dummy H.264 access units to a MediaMTX on 127.0.0.1:8889 (2026-12-16, MediaMTX v1.22.1: POST 201, ICE
and DTLS-SRTP AEAD_AES_128_GCM connected, 80 SRTP out, 10 SRTCP in authenticated, DELETE 200; MediaMTX reports the
H264 track, i.e. pion decrypted the SRTP; the last 30 access units carry explicit timestamps, patch 0008). The host build uses glibc and the stock mbedTLS configuration, so it does
not catch differences of the board's formatter (`neon_net_port_vsnprintf`) or of `neon_tls_mbedtls_config.h`; the
board run (`examples/NET_WEBRTC_WHIP`, PASS 2026-12-16) is the reference.

Patches 0011..0013 (2026-12-18): 0011 ICE (above); 0012 reliable internal SCTP (above); 0013 SDP lines and the remote
ICE ufrag/password copied within their buffers (the answer comes from the network); 0014 a failed DTLS handshake fails
the connection; 0015 (`CONFIG_NEON_MDF_WEBRTC_SHARED_IDENTITY`, default n) one DTLS identity (key pair + self-signed
certificate) made once (`neon_webrtc_prepare_identity()`) and loaded by every session instead of an ECC key generation
and a signature per session.

Patches 0016..0021 (2026-12-19, found against a phone app (libwebrtc) through a public broker and TURN servers): 0016
offers `a=setup:actpass`; 0017 named mids and the H264 payload type; 0018 `addr_equal()` compares family, address and
port (upstream returned 1: every server-reflexive candidate was dropped as a host one, no peer-reflexive candidate was
ever learned); 0019 optional log of received STUN messages; 0020 TURN client (above); 0021 random STUN transaction IDs
(upstream wrote three constants: with several pairs a response matched the first pair checked, which was then
selected); 0022 relayed video packets are not copied: `neon_webrtc` keeps 64 bytes free before each video packet
buffer (AES-GCM DMA window) and `peer_connection_set_send_headroom()` lets the agent write the 36-byte Send
indication header there (on the FPGA the copy out of the DDR window cost about as much as the rest of a packet's send
path; a board run with one relayed viewer had the send task at ~63 % of the CPU).

Patches 0023..0025 (2026-12-19, a newer phone app that trickles): 0023 `peer_connection_add_remote_candidates()`
(`neon_webrtc_peer_add_candidates()`): a=candidate lines arriving after the answer are added while checking;
duplicates are the same transport address (upstream compared foundations, shared by two candidates of one interface);
0024 ICE role conflict: with a tie-breaker of 0 the agent yields (487 answer, or a check carrying ICE-CONTROLLING) and
becomes controlled; the STUN receive log prints error codes; 0025 with named mids the candidates go into every
m-section (the BUNDLE tag is video; a recent libwebrtc read none from the last section and never sent a check). 0026
once one TURN server allocated, the others are not asked for a server-reflexive address (it repeats the allocation's
mapped address; one round trip or timeouts before the offer).

Not built: usrsctp, audio sending, mDNS candidates, TURN over TCP/TLS and ChannelData, trickle ICE, libpeer's
MQTT/HTTP signaling client.

Peer mode and data channels were checked on Linux against pion (the App simulator of an application outside this
repository, HTTP signaling): connected in 5 ms on the loopback, SRTP `AEAD_AES_128_GCM`, the channel opened by the
camera on stream 1, every request answered, H.264 from the next IDR, no RTP loss.

## Resources

Session task: one `peer_connection_loop()` pass (a 1 ms `select()` on the UDP socket, ICE, DTLS, SRTCP) every tick
until connected, then every `CONFIG_NEON_MDF_WEBRTC_LOOP_MS` (default 1 ms; about 0.3 ms of CPU per pass from the FX1
FPGA window: 308 permille of the CPU at 1 ms, 55 at 10 ms, so a video sender uses 10 ms). PeerConnection about 64 KiB of FreeRTOS heap (8 KiB SDP, 40 KiB ICE description buffer, candidates), mbedTLS DTLS
handshake about 30 KiB at the peak, session task stack 16 KiB (`NEON_WEBRTC_DEFAULT_STACK_WORDS`). Code: libpeer
17 KiB, `neon_webrtc` 3 KiB, DTLS/X.509-write additions to mbedTLS about 20 KiB. `examples/NET_WEBRTC_WHIP` needs target
`FX1_FPGA_CAM_SYSRAM` (.text 176 KiB in the 200 KiB window, .rodata/.data above it).

## Examples

- `examples/NET_WEBRTC_WHIP`: test pattern -> SISLAB H.264 -> WHIP to MediaMTX (`http://192.168.54.1:8889/fx1/whip`),
  watch at `http://192.168.54.1:8889/fx1`.
- `examples/NET_CAM_WEBRTC`: live camera (IMX274 -> FOX CSI-2 -> FOX ISP -> SISLAB H.264 1920x1072) -> WHIP with
  capture timestamps (`http://192.168.54.1:8889/fx1cam/whip`), watch at `http://192.168.54.1:8889/fx1cam`. Board PASS
  2026-12-16: about 165 SRTP packets/s with the CPU saturated (per packet: AES-GCM engine 1.6 ms, lwIP `sendto` 1.25 ms,
  `neon_webrtc_stats_t.udp_send_us` measures the latter).
