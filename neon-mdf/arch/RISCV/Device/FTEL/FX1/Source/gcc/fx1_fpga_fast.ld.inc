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
 */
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

#if defined(FX1_FPGA_PROFILE_CAMERA)
#define FX1_FPGA_FAST_CAMERA_FILES                                             \
    *libneon_mdf_driver.a:neon_eth.c.obj                                       \
    *libneon_mdf_driver.a:fx1_eth.c.obj                                        \
    *libneon_mdf_driver.a:eth_drv.c.obj                                        \
    *cam_isp.c.obj                                                             \
    *fx1_isp_backend.c.obj                                                     \
    *fx1_isp_stats.c.obj                                                       \
    *fx1_isp_irq.c.obj                                                         \
    *libisp_3a.a:*
#define FX1_FPGA_FAST_CAMERA_TEXT                                              \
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

#define FX1_FPGA_FAST_FILES                                                    \
    *libneon_mdf_device_FX1.a:fx1_libc.c.obj                                   \
    FX1_FPGA_FAST_TLS_PK_FILES                                                 \
    *libneon_mdf_mbedtls.a:bignum_core.c.obj                                   \
    *libneon_mdf_mbedtls.a:sha256.c.obj                                        \
    *libneon_mdf_rtp.a:neon_rtp_stream.c.obj                                   \
    FX1_FPGA_FAST_CAMERA_FILES

#define FX1_FPGA_FAST_SECTION(load_region)                                     \
    .fast : ALIGN(4) {                                                         \
        __fast_start = .;                                                      \
        *(.fast .fast.*)                                                       \
        *libneon_mdf_device_FX1.a:fx1_libc.c.obj(.text .text.*)                \
        FX1_FPGA_FAST_TLS_PK_TEXT                                              \
        *libneon_mdf_mbedtls.a:bignum_core.c.obj(.text .text.*)                \
        *libneon_mdf_mbedtls.a:sha256.c.obj(.text .text.*)                     \
        *libneon_mdf_rtp.a:neon_rtp_stream.c.obj(.text .text.*)                \
        FX1_FPGA_FAST_CAMERA_TEXT                                              \
        . = ALIGN(4);                                                          \
        __fast_end = .;                                                        \
    } > FAST AT> load_region                                                   \
    __fast_lma = LOADADDR(.fast);
