/*
 * FX1 FPGA: code that runs from the CVA6 ISRAM instead of the SYSRAM window.
 * Included by fx1_fpga.ld.S and fx1_fpga_sysram.ld.S (C preprocessor).
 *
 * Measured on PDI eth_irq_timer_0912 (tools/fx1_fpga/probe): a loop of
 * compressed instructions takes 3.2 cycles per instruction from the ISRAM and
 * 7.4 from the SYSRAM (no instruction cache). The ISRAM above the monitor
 * (FX1_FPGA_FAST_BASE, FX1_FPGA_FAST_SIZE) gets the hottest code: the BSP's
 * memcpy/memset, the mbedTLS public-key arithmetic (bignum, ECP, RSA) and
 * SHA-256 that make a TLS 1.2 ECDHE-RSA handshake, and the RTP packetizer
 * (neon_rtp_stream, thousands of packets per second). Calls between the window
 * and the ISRAM cannot be relaxed (auipc + jalr, 8 bytes): libgcc's
 * -msave-restore helpers, called by every non-leaf function, stay in the
 * window (moving them grew NET_TLS by 7.5 KiB). .fast is linked at its ISRAM address,
 * carried in the image after .data and copied by the start-up code
 * (startup_FX1.S) before main(). Patterns that match nothing (an application
 * without mbedTLS) cost nothing. Functions may also be tagged
 * __attribute__((section(".fast"))).
 * Camera image (FX1_FPGA_PROFILE_CAMERA, camera streams): also the Ethernet
 * TX path (neon_eth, fx1_eth, eth_drv: per packet) and the FOX ISP owner
 * (cam_isp, session backend, statistics, IRQ status), about 31 KiB. A raw I420
 * stream spends nearly its whole CPU in these two paths (2026-12-10 bare
 * metal, 2026-12-16 FreeRTOS).
 * FX1_FPGA_FAST_TLS_PK_IN_WINDOW (an application's NEON_MDF_FX1_LINKER_DEFINES,
 * cmake/fx1.cmake): the mbedTLS public-key code that only a handshake runs
 * (bignum, ECP, ECP curves, RSA) stays in the window; bignum_core (the
 * multiply-accumulate loops) and SHA-256 stay in the ISRAM. For an application
 * whose steady state needs the ISRAM more than its few handshakes do
 * (examples/NET_CAM_WEBRTC: camera owner + WebRTC, about 10 KiB freed).
 * FX1_FPGA_FAST_SEND_PATH (same way, with -DNEON_FAST_SEND_PATH for the compiler): software SHA-256 leaves the ISRAM
 * (cold where the image has code in the DDR4, else in the window) for the per-packet code tagged FX1_SEND_PATH
 * (fx1_fw.h). For a video sender with SHA-256 on the engine: thousands of packets per second against a handshake.
 */
#if defined(FX1_FPGA_FAST_SEND_PATH)
#define FX1_FPGA_FAST_SHA_FILE
#define FX1_FPGA_FAST_SHA_TEXT
#define FX1_FPGA_COLD_SHA_FILE *libneon_mdf_mbedtls.a:sha256.c.obj
#define FX1_FPGA_COLD_SHA_TEXT *libneon_mdf_mbedtls.a:sha256.c.obj(.text .text.*)
#else
#define FX1_FPGA_FAST_SHA_FILE *libneon_mdf_mbedtls.a:sha256.c.obj
#define FX1_FPGA_FAST_SHA_TEXT *libneon_mdf_mbedtls.a:sha256.c.obj(.text .text.*)
#define FX1_FPGA_COLD_SHA_FILE
#define FX1_FPGA_COLD_SHA_TEXT
#endif

#if defined(FX1_FPGA_FAST_TLS_PK_IN_WINDOW)
#define FX1_FPGA_FAST_TLS_PK_FILES
#define FX1_FPGA_FAST_TLS_PK_TEXT
#else
#define FX1_FPGA_FAST_TLS_PK_FILES                                             \
    *libneon_mdf_mbedtls.a:bignum.c.obj                                        \
    *libneon_mdf_mbedtls.a:ecp.c.obj                                           \
    *libneon_mdf_mbedtls.a:ecp_curves.c.obj                                    \
    *libneon_mdf_mbedtls.a:rsa.c.obj
#define FX1_FPGA_FAST_TLS_PK_TEXT                                              \
    *libneon_mdf_mbedtls.a:bignum.c.obj(.text .text.*)                         \
    *libneon_mdf_mbedtls.a:ecp.c.obj(.text .text.*)                            \
    *libneon_mdf_mbedtls.a:ecp_curves.c.obj(.text .text.*)                     \
    *libneon_mdf_mbedtls.a:rsa.c.obj(.text .text.*)
#endif

/* The CSI-2 receiver set-up runs once: it fills the rest of the ISRAM only where all code must fit the 200 KiB window
 * (examples/NET_CAM_WEBRTC on FX1_FPGA_CAM_SYSRAM uses it to the last 100 bytes); with code in the DDR4 it is cold. */
#if defined(FX1_FPGA_IMAGE_DDR)
#define FX1_FPGA_CAM_MIPI_FILE
#define FX1_FPGA_CAM_MIPI_TEXT
#else
#define FX1_FPGA_CAM_MIPI_FILE *cam_mipi.c.obj
#define FX1_FPGA_CAM_MIPI_TEXT *cam_mipi.c.obj(.text .text.*)
#endif

#if defined(FX1_FPGA_PROFILE_CAMERA)
#define FX1_FPGA_FAST_CAMERA_FILES                                             \
    FX1_FPGA_CAM_MIPI_FILE                                                     \
    *libneon_mdf_driver.a:neon_eth.c.obj                                       \
    *libneon_mdf_driver.a:fx1_eth.c.obj                                        \
    *libneon_mdf_driver.a:eth_drv.c.obj                                        \
    *cam_isp.c.obj                                                             \
    *fx1_isp_backend.c.obj                                                     \
    *fx1_isp_stats.c.obj                                                       \
    *fx1_isp_irq.c.obj                                                         \
    *libisp_3a.a:*
#define FX1_FPGA_FAST_CAMERA_TEXT                                              \
    FX1_FPGA_CAM_MIPI_TEXT                                                     \
    *libneon_mdf_driver.a:neon_eth.c.obj(.text .text.*)                        \
    *libneon_mdf_driver.a:fx1_eth.c.obj(.text .text.*)                         \
    *libneon_mdf_driver.a:eth_drv.c.obj(.text .text.*)                         \
    *cam_isp.c.obj(.text .text.*)                                              \
    *fx1_isp_backend.c.obj(.text .text.*)                                      \
    *fx1_isp_stats.c.obj(.text .text.*)                                        \
    *fx1_isp_irq.c.obj(.text .text.*)                                          \
    *libisp_3a.a:*(.text .text.*)
#else
#define FX1_FPGA_FAST_CAMERA_FILES
#define FX1_FPGA_FAST_CAMERA_TEXT
#endif

/*
 * Target FX1_FPGA_CAM_DDR (fx1_fpga_ddr.ld.S): cold code that executes in place from the DDR4 (18.9 cycles per
 * instruction against 8.0 in the SYSRAM window): what a TLS/DTLS session runs only in its handshake (mbedTLS minus
 * the record path: GCM, the cipher wrapper, SSL record layer stay warm; bignum_core and SHA-256 are in .fast; the
 * ECDHE arithmetic bignum/ECP stays in .fast or, with FX1_FPGA_FAST_TLS_PK_IN_WINDOW, in the window), the
 * TCP of lwIP (WHIP signaling, MQTT/HTTPS handshakes; UDP media and the tcpip thread stay warm), ICE/STUN/SDP/HTTP and
 * the data channels' SCTP of libpeer (its agent stays warm: agent_send() carries every RTP packet), the MQTT client and
 * JSON (a few messages per second), SNTP, an application's cloud protocol core (fcam_core.c), the camera ISP SDK's one-time
 * profile loading, and of the NPU detector (neon_npu_yolo) the self-tests and the few calls per picture around the graph
 * interpreter, which stays warm. Patterns that match nothing cost nothing.
 */
#define FX1_FPGA_DDR_COLD_FILES                                                \
    FX1_FPGA_COLD_SHA_FILE                                                     \
    *fcam_cloud.c.obj                                                          \
    *fcam_bench*.c.obj                                                         \
    *imx274_control.c.obj                                                      \
    *libneon_mdf_npu_yolo.a:neon_npu_yolo.cpp.obj                              \
    *libneon_mdf_npu_yolo.a:Vp1902Preprocess.c.obj                             \
    *libneon_mdf_npu_yolo.a:PostProcYolov8.cpp.obj                             \
    *libneon_mdf_npu_yolo.a:Vp1902GraphRunner.cpp.obj                          \
    *libneon_mdf_mbedtls.a:asn1*.c.obj                                         \
    *libneon_mdf_mbedtls.a:base64.c.obj                                        \
    *libneon_mdf_mbedtls.a:ecdh.c.obj                                          \
    *libneon_mdf_mbedtls.a:ecdsa.c.obj                                         \
    *libneon_mdf_mbedtls.a:hmac_drbg.c.obj                                     \
    *libneon_mdf_mbedtls.a:ctr_drbg.c.obj                                      \
    *libneon_mdf_mbedtls.a:entropy*.c.obj                                      \
    *libneon_mdf_mbedtls.a:md.c.obj                                            \
    *libneon_mdf_mbedtls.a:oid.c.obj                                           \
    *libneon_mdf_mbedtls.a:pem.c.obj                                           \
    *libneon_mdf_mbedtls.a:pk*.c.obj                                           \
    *libneon_mdf_mbedtls.a:rsa*.c.obj                                          \
    *libneon_mdf_mbedtls.a:sha1.c.obj                                          \
    *libneon_mdf_mbedtls.a:sha512.c.obj                                        \
    *libneon_mdf_mbedtls.a:ssl_ciphersuites.c.obj                              \
    *libneon_mdf_mbedtls.a:ssl_cookie.c.obj                                    \
    *libneon_mdf_mbedtls.a:ssl_tls12_*.c.obj                                   \
    *libneon_mdf_mbedtls.a:ssl_tls13_*.c.obj                                   \
    *libneon_mdf_mbedtls.a:x509*.c.obj                                         \
    *libneon_mdf_lwip.a:tcp.c.obj                                              \
    *libneon_mdf_lwip.a:tcp_in.c.obj                                           \
    *libneon_mdf_lwip.a:tcp_out.c.obj                                          \
    *libneon_mdf_lwip.a:dns.c.obj                                              \
    *libneon_mdf_lwip.a:dhcp.c.obj                                             \
    *libneon_mdf_libpeer.a:base64.c.obj                                        \
    *libneon_mdf_libpeer.a:ice.c.obj                                           \
    *libneon_mdf_libpeer.a:sdp.c.obj                                           \
    *libneon_mdf_libpeer.a:stun.c.obj                                          \
    *libneon_mdf_libpeer.a:utils.c.obj                                         \
    *libneon_mdf_libpeer.a:*whip*.c.obj                                        \
    *libneon_mdf_libpeer.a:http*.c.obj                                         \
    *libneon_mdf_libpeer.a:sctp.c.obj                                          \
    *libneon_mdf_coremqtt.a:*.c.obj                                            \
    *libneon_mdf_mqtt.a:*.c.obj                                                \
    *libneon_mdf_json.a:*.c.obj                                                \
    *libneon_mdf_lwip.a:sntp.c.obj                                             \
    *fcam_core.c.obj                                                           \
    *libisp_sdk.a:isp_bin.c.obj                                                \
    *fx1_isp_iq_loader.c.obj                                                   \
    *cam_mipi.c.obj                                                            \
    *imx274_init.c.obj
#define FX1_FPGA_DDR_COLD_TEXT                                                 \
    FX1_FPGA_COLD_SHA_TEXT                                                     \
    *fcam_cloud.c.obj(.text .text.*)                                           \
    *fcam_bench*.c.obj(.text .text.*)                                          \
    *imx274_control.c.obj(.text .text.*)                                       \
    *libneon_mdf_npu_yolo.a:neon_npu_yolo.cpp.obj(.text .text.*)               \
    *libneon_mdf_npu_yolo.a:Vp1902Preprocess.c.obj(.text .text.*)              \
    *libneon_mdf_npu_yolo.a:PostProcYolov8.cpp.obj(.text .text.*)              \
    *libneon_mdf_npu_yolo.a:Vp1902GraphRunner.cpp.obj(.text .text.*)           \
    *libneon_mdf_mbedtls.a:asn1*.c.obj(.text .text.*)                          \
    *libneon_mdf_mbedtls.a:base64.c.obj(.text .text.*)                         \
    *libneon_mdf_mbedtls.a:ecdh.c.obj(.text .text.*)                           \
    *libneon_mdf_mbedtls.a:ecdsa.c.obj(.text .text.*)                          \
    *libneon_mdf_mbedtls.a:hmac_drbg.c.obj(.text .text.*)                      \
    *libneon_mdf_mbedtls.a:ctr_drbg.c.obj(.text .text.*)                       \
    *libneon_mdf_mbedtls.a:entropy*.c.obj(.text .text.*)                       \
    *libneon_mdf_mbedtls.a:md.c.obj(.text .text.*)                             \
    *libneon_mdf_mbedtls.a:oid.c.obj(.text .text.*)                            \
    *libneon_mdf_mbedtls.a:pem.c.obj(.text .text.*)                            \
    *libneon_mdf_mbedtls.a:pk*.c.obj(.text .text.*)                            \
    *libneon_mdf_mbedtls.a:rsa*.c.obj(.text .text.*)                           \
    *libneon_mdf_mbedtls.a:sha1.c.obj(.text .text.*)                           \
    *libneon_mdf_mbedtls.a:sha512.c.obj(.text .text.*)                         \
    *libneon_mdf_mbedtls.a:ssl_ciphersuites.c.obj(.text .text.*)               \
    *libneon_mdf_mbedtls.a:ssl_cookie.c.obj(.text .text.*)                     \
    *libneon_mdf_mbedtls.a:ssl_tls12_*.c.obj(.text .text.*)                    \
    *libneon_mdf_mbedtls.a:ssl_tls13_*.c.obj(.text .text.*)                    \
    *libneon_mdf_mbedtls.a:x509*.c.obj(.text .text.*)                          \
    *libneon_mdf_lwip.a:tcp.c.obj(.text .text.*)                               \
    *libneon_mdf_lwip.a:tcp_in.c.obj(.text .text.*)                            \
    *libneon_mdf_lwip.a:tcp_out.c.obj(.text .text.*)                           \
    *libneon_mdf_lwip.a:dns.c.obj(.text .text.*)                               \
    *libneon_mdf_lwip.a:dhcp.c.obj(.text .text.*)                              \
    *libneon_mdf_libpeer.a:base64.c.obj(.text .text.*)                         \
    *libneon_mdf_libpeer.a:ice.c.obj(.text .text.*)                            \
    *libneon_mdf_libpeer.a:sdp.c.obj(.text .text.*)                            \
    *libneon_mdf_libpeer.a:stun.c.obj(.text .text.*)                           \
    *libneon_mdf_libpeer.a:utils.c.obj(.text .text.*)                          \
    *libneon_mdf_libpeer.a:*whip*.c.obj(.text .text.*)                         \
    *libneon_mdf_libpeer.a:http*.c.obj(.text .text.*)                          \
    *libneon_mdf_libpeer.a:sctp.c.obj(.text .text.*)                           \
    *libneon_mdf_coremqtt.a:*.c.obj(.text .text.*)                             \
    *libneon_mdf_mqtt.a:*.c.obj(.text .text.*)                                 \
    *libneon_mdf_json.a:*.c.obj(.text .text.*)                                 \
    *libneon_mdf_lwip.a:sntp.c.obj(.text .text.*)                              \
    *fcam_core.c.obj(.text .text.*)                                            \
    *libisp_sdk.a:isp_bin.c.obj(.text .text.*)                                 \
    *fx1_isp_iq_loader.c.obj(.text .text.*)                                    \
    *cam_mipi.c.obj(.text .text.*)                                             \
    *imx274_init.c.obj(.text .text.*)

#define FX1_FPGA_FAST_FILES                                                    \
    *libneon_mdf_device_FX1.a:fx1_libc.c.obj                                   \
    FX1_FPGA_FAST_TLS_PK_FILES                                                 \
    *libneon_mdf_mbedtls.a:bignum_core.c.obj                                   \
    FX1_FPGA_FAST_SHA_FILE                                                     \
    *libneon_mdf_rtp.a:neon_rtp_stream.c.obj                                   \
    FX1_FPGA_FAST_CAMERA_FILES

#define FX1_FPGA_FAST_SECTION(load_region)                                     \
    .fast : ALIGN(4) {                                                         \
        __fast_start = .;                                                      \
        *(.fast .fast.*)                                                       \
        *libneon_mdf_device_FX1.a:fx1_libc.c.obj(.text .text.*)                \
        FX1_FPGA_FAST_TLS_PK_TEXT                                              \
        *libneon_mdf_mbedtls.a:bignum_core.c.obj(.text .text.*)                \
        FX1_FPGA_FAST_SHA_TEXT                                                 \
        *libneon_mdf_rtp.a:neon_rtp_stream.c.obj(.text .text.*)                \
        FX1_FPGA_FAST_CAMERA_TEXT                                              \
        . = ALIGN(4);                                                          \
        __fast_end = .;                                                        \
    } > FAST AT> load_region                                                   \
    __fast_lma = LOADADDR(.fast);
