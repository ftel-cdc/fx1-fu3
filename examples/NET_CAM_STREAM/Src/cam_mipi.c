/**
 * @file    cam_mipi.c
 * @brief   Camera examples: FOX CSI-2 receiver, live stream set-up (see cam_mipi.h).
 * @details Register values from examples/FX1_MIPI_ISP_UART/src/mipi_link.c (mipi_configure(false), mipi_start,
 *          mipi_confirm_link, mipi_stop). Offsets: fx1_registers.h NEON_FX1_MIPI_CSI2_* (the CSI-2 MAS v1.4 block
 *          of FX1.yaml), at the FPGA's base FX1_FPGA_CSI_BASE.
 */
#include "cam_mipi.h"
#include "fx1_fw.h"
#include "fx1_registers.h"

#define C(n) (FX1_FPGA_CSI_BASE + NEON_FX1_MIPI_CSI2_##n##_OFFSET)
#define CAM_MIPI_RESET_WAIT_MS 1000U
/* CSI settings of the live stream (mipi_link.c): AXI-Stream output (DMA_CONTROL 0x10), RAW10 unpacked to 16 bits
 * with 4 lanes (PROTOCOL_CONFIG 3), metadata data type 0x12, Stream = output enabled (bit 0) + mode (bit 1),
 * PHY_CONFIG 0x7D: clock lane and the four data lanes enabled. */
#define CAM_MIPI_DMA_CONTROL 0x10U
#define CAM_MIPI_PROTOCOL 3U
#define CAM_MIPI_METADATA_DT 0x12U
#define CAM_MIPI_RESOLUTION ((1080U << 16) | 1920U)
#define CAM_MIPI_STREAM_STOPPED 2U
#define CAM_MIPI_STREAM_RUNNING 3U
#define CAM_MIPI_PHY_LANES 0x7DU
#define CAM_MIPI_IRQ_CLEAR 0x00FFFFFFU
/* XPHY delay overrides {override, tap[8:0]} per lane at the eye centres of this board (fx1_v2_fpga
 * camera_bringup/docs/FU3_debug_CRC_drop_2026-12-11.md: D0 0x12C, D1 0xBC, D2 0x104, D3 0xE0), as mipi_link.c. */
#define CAM_MIPI_XPHY_DLY_D01 0x80BC812CU
#define CAM_MIPI_XPHY_DLY_D23 0x80E08104U
#define CAM_MIPI_XPHY_DLY_CFG01 (FX1_FPGA_CAM_MON_BASE + 0x18U)
#define CAM_MIPI_XPHY_DLY_CFG23 (FX1_FPGA_CAM_MON_BASE + 0x1CU)
#define CAM_MIPI_XPHY_LOAD_US 10U
#define CAM_MIPI_LANES_4 3U

static uint32_t cam_mipi_ms(uint64_t ticks) {
    return (uint32_t)(ticks / (FX1_MTIME_HZ / 1000U));
}

uint32_t cam_mipi_version(void) {
    return fx1_read32(C(IP_VERSION));
}

bool cam_mipi_configure(void (*service)(void)) {
    const uint64_t start = fx1_mtime();
    while ((fx1_read32(C(CORE_STATUS)) & NEON_FX1_MIPI_CSI2_CORE_STATUS_RESET_IN_PROGRESS_MASK) != 0U) {
        if (cam_mipi_ms(fx1_mtime() - start) >= CAM_MIPI_RESET_WAIT_MS) {
            return false;
        }
        if (service != NULL) {
            service();
        }
    }
    /* Keep the XPHY initialization of the resident firmware: no D-PHY reset request. */
    fx1_write32(C(GLOBAL_IRQ_ENABLE), 0U);
    fx1_write32(C(IRQ_ENABLE), 0U);
    fx1_write32(C(CORE_CONFIG), 0U);
    fx1_write32(C(TPG_CONTROL), 0U);
    fx1_write32(C(DMA_CONTROL), CAM_MIPI_DMA_CONTROL);
    fx1_write32(C(PROTOCOL_CONFIG), CAM_MIPI_PROTOCOL);
    fx1_write32(C(METADATA_DT_CONFIG), CAM_MIPI_METADATA_DT);
    fx1_write32(C(EXPECTED_RESOLUTION), CAM_MIPI_RESOLUTION);
    fx1_write32(C(METADATA_RECORD_ID), 0U);
    fx1_write32(C(STREAM_CONFIG), CAM_MIPI_STREAM_STOPPED);
    fx1_write32(C(PHY_CONFIG), CAM_MIPI_PHY_LANES);
    fx1_write32(CAM_MIPI_XPHY_DLY_CFG01, CAM_MIPI_XPHY_DLY_D01);
    fx1_write32(CAM_MIPI_XPHY_DLY_CFG23, CAM_MIPI_XPHY_DLY_D23);
    const uint64_t load = fx1_mtime();
    while (fx1_mtime() - load < (uint64_t)CAM_MIPI_XPHY_LOAD_US * (FX1_MTIME_HZ / 1000000U)) {
    }
    return true;
}

void cam_mipi_start(void) {
    fx1_write32(C(STREAM_CONFIG), CAM_MIPI_STREAM_RUNNING);
    fx1_write32(C(CORE_CONFIG), NEON_FX1_MIPI_CSI2_CORE_CONFIG_CORE_ENABLE_MASK);
    fx1_write32(C(IRQ_STATUS), CAM_MIPI_IRQ_CLEAR);
}

bool cam_mipi_confirm(uint32_t timeout_ms, void (*service)(void)) {
    const uint64_t start = fx1_mtime();
    for (;;) {
        const bool hs = (fx1_read32(C(PHY_STATUS)) & NEON_FX1_MIPI_CSI2_PHY_STATUS_CL_RXCLKACTIVEHS_MASK) != 0U;
        const uint32_t lanes =
            (fx1_read32(C(PROTOCOL_CONFIG)) & NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_MASK) >>
            NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT;
        if (hs && lanes == CAM_MIPI_LANES_4) {
            return true;
        }
        if (cam_mipi_ms(fx1_mtime() - start) >= timeout_ms) {
            return false;
        }
        if (service != NULL) {
            service();
        }
    }
}

void cam_mipi_stop(void) {
    fx1_write32(C(CORE_CONFIG), 0U);
    fx1_write32(C(STREAM_CONFIG), CAM_MIPI_STREAM_STOPPED);
}

void cam_mipi_get_stats(cam_mipi_stats_t *stats) {
    stats->frames = fx1_read32(C(FRAME_COUNT));
    stats->packets = fx1_read32(C(PACKET_COUNT));
    stats->drops = fx1_read32(C(FRAME_DROP_COUNT));
    stats->ecc_errors = fx1_read32(C(ECC_ERROR_COUNT));
    stats->crc_errors = fx1_read32(C(CRC_ERROR_COUNT));
    stats->lane_aborts = fx1_read32(C(LANE_ABORT_COUNT));
    stats->phy_status = fx1_read32(C(PHY_STATUS));
    stats->lane_status = fx1_read32(C(LANE_STATUS));
}
