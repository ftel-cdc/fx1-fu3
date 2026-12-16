/**
 * @file    cam_mipi.h
 * @brief   Camera examples (NET_CAM_STREAM, NET_CAM_H264): FOX (FTEL) CSI-2 receiver of the FX1 FPGA camera image
 *          Profile 1, live IMX274 stream into the ISP.
 * @details The live path of examples/FX1_MIPI_ISP_UART/src/mipi_link.c (feature/isp_fx1, hieudt101), without its
 *          test-pattern path (neon_csi/neon_phy drivers): direct register set-up as the resident firmware does it
 *          (interrupts and core off, AXI-Stream output, RAW10 unpacked to 16 bits, 4 lanes, 1920x1080, XPHY delay
 *          taps at the eye centres measured on this board), never a D-PHY reset; start; HS clock and four applied
 *          lanes as link confirmation once the sensor streams. The sensor itself is started by
 *          examples/FX1_MIPI_ISP_UART/src/imx274_init.c (Sony Mode 3 tables from the sensor XML).
 *          Called by cam_isp.c only (its start-up and stop sequences).
 */
#ifndef __CAM_MIPI_H__
#define __CAM_MIPI_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** IP_VERSION of the receiver these settings are for. */
#define CAM_MIPI_IP_VERSION 0x00010200UL

/** Receiver counters (cumulative, from the hardware). */
typedef struct {
    uint32_t frames;
    uint32_t packets;
    uint32_t drops;
    uint32_t ecc_errors;
    uint32_t crc_errors;
    uint32_t lane_aborts;
    uint32_t phy_status;
    uint32_t lane_status;
} cam_mipi_stats_t;

/** @brief IP_VERSION register. */
uint32_t cam_mipi_version(void);
/**
 * @brief Set the receiver up for the live sensor stream (stopped).
 * @param[in] service Called while waiting for a reset in progress (may be NULL).
 * @return true, or false when a reset stayed in progress for 1 s.
 */
bool cam_mipi_configure(void (*service)(void));
/** @brief Enable the stream output and the core, clear the interrupt flags. */
void cam_mipi_start(void);
/**
 * @brief Wait until the HS clock runs and four lanes are applied (the sensor streams).
 * @param[in] timeout_ms Longest wait.
 * @param[in] service Called between polls (may be NULL).
 * @return true when the link is up.
 */
bool cam_mipi_confirm(uint32_t timeout_ms, void (*service)(void));
/** @brief Disable the core and the stream output (the PHY configuration stays). */
void cam_mipi_stop(void);
/** @brief Read the counters. */
void cam_mipi_get_stats(cam_mipi_stats_t *stats);

#ifdef __cplusplus
}
#endif
#endif /* __CAM_MIPI_H__ */
