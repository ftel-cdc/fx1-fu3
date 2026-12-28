#ifndef VP1902_MIPI_CSI_H
#define VP1902_MIPI_CSI_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t ip_version;
    uint32_t core_config;
    uint32_t core_status;
    uint32_t protocol_config;
    uint32_t phy_config;
    uint32_t phy_status;
    uint32_t lane_status;
    uint32_t lane_align_status;
    uint32_t stream_config;
    uint32_t tpg_control;
    uint32_t frame_count;
    uint32_t packet_count;
    uint32_t frame_drop_count;
    uint32_t ecc_error_count;
    uint32_t crc_error_count;
    uint32_t lane_abort_count;
    uint32_t irq_status;
    uint32_t xphy_status;
    uint32_t xphy_dly_out01;
    uint32_t xphy_dly_out23;
    bool     ftel_csi_present;
    bool     tpg_active;
    bool     sensor_owned;
} Vp1902MipiCsiStatus;

/* Returns true if FTEL MIPI CSI-2 IP (0x00010200) is present at FX1_VP1902_CSI_BASE. */
bool vp1902_csi_is_present(void);

/* Reads a live snapshot of FTEL MIPI CSI-2 + XPHY registers (safe even if not FTEL CSI). */
void vp1902_csi_get_status(Vp1902MipiCsiStatus *st);

/* Checks if CSI link is healthy AND frame_count advances within max_window_ms (default 1000 ms).
 * Early-exits as soon as >= 2 clean frames arrive (or immediately on lane abort), so it stays fast
 * at high FPS (30/60+ FPS) while supporting low FPS down to ~1 FPS without false recovery. */
bool vp1902_csi_check_alive(uint32_t max_window_ms, uint32_t *out_delta);

/* Phase 1 of board-proven VP1902 2-phase IMX274 + FTEL CSI-2 bring-up (from FX1_MIPI_ISP_UART):
 *   1) GPIO XCLR reset + IMX274 Mode 3 (1920x1080 RAW10 RGGB, 4-lane 1.44 Gbps, 3A43=01).
 *   2) Digital D-PHY reset (PHY_CONFIG=0x02, never CORE_CONFIG.SOFT_RESET), CSI config + XPHY delay taps.
 *   3) Sensor stream-on -> confirm INIT_DONE + CL_RXCLKACTIVEHS + 4 lanes -> MIPI_PHASE1_NONCONT OK.
 *   4) Warm switch to Continuous Clock (3000=12, 100ms, 3A43=00 readback) leaving sensor in standby
 *      so caller can cleanly start/restart ISP CH2 before calling vp1902_csi_recover_phase2()!
 * Returns 0 on success, negative error code on failure. */
int vp1902_csi_recover_phase1_ex(bool apply_board_taps);
int vp1902_csi_recover_phase1(void);

/* Phase 2 (call immediately AFTER vp1902_isp_init() reaches ingress_ready):
 *   Applies valid indoor exposure/gain (SHR=600, PGC=1024, DGAIN=0), starts IMX274 Continuous Clock,
 *   confirms INIT_DONE + HS clock + 4 lanes within 2 s, and verifies frame_count advances.
 * Returns 0 on success, negative error code on failure. */
int vp1902_csi_recover_phase2(void);

/* Enables or disables FTEL CSI-2 internal 1920x1080 RAW10 RGGB Test Pattern Generator (TPG).
 * Useful for testing ISP CH2 -> NPU end-to-end when the physical camera sensor/cable is disconnected.
 * Returns 0 on success, negative error code on failure. */
int vp1902_csi_set_tpg(bool enable);

/* Adjusts IMX274 exposure/gain via I2C REGHOLD (SHR in [8..2216], PGC in [0..1957], DGAIN in [0..2]).
 * Lower SHR = longer exposure (lines = 2220 - SHR). Returns 0 on success. */
int vp1902_csi_set_exposure(uint16_t shr, uint16_t pgc, uint8_t dgain);

/* Cleanly stops IMX274 sensor / CSI TPG if owned by this app (call before returning to resident). */
void vp1902_csi_cleanup_on_exit(void);

#ifdef __cplusplus
}
#endif

#endif /* VP1902_MIPI_CSI_H */
