#ifndef MIPI_LINK_H
#define MIPI_LINK_H
#include <stdbool.h>
#include <stdint.h>
#include "neon_types.h"
#include "fx1_registers.h"
#ifndef FX1_MIPI_CSI2_BASE_OVERRIDE
#define FX1_MIPI_CSI2_BASE_OVERRIDE NEON_FX1_MIPI_CSI2_BASE
#endif
#ifndef XPHY_MON_BASE
#define XPHY_MON_BASE 0x08201000u
#endif
#define XPHY_TIMING0 (XPHY_MON_BASE+0x30u)
#define XPHY_TIMING1 (XPHY_MON_BASE+0x34u)
#define MIPI_CSI2_BASE FX1_MIPI_CSI2_BASE_OVERRIDE
/* Phase 1: sensor in standby with 3A43=01. Reset D-PHY digital only,
 * configure/enable CSI and PHY; confirm INIT_DONE/HS/lanes after sensor ON. */
neon_status_t mipi_configure(bool use_tpg);
neon_status_t mipi_start(void);
bool mipi_resident_ready(void);
bool mipi_confirm_link(uint32_t timeout_ms);
/* Warm switch: only clear sticky IRQs, preserving all RX/PHY configuration. */
void mipi_clear_irqs(void);
neon_status_t mipi_stop(void);
void mipi_log_status(void);
void mipi_log_phy_status(void);
/* Requires sensor standby; refuses an active HS clock. Never resets XPHY. */
bool mipi_set_hs_settle(uint32_t cyc);
void mipi_set_xphy_dly(unsigned lane,bool override,uint32_t tap);
uint32_t mipi_version(void);
uint32_t mipi_error_flags(void);
#endif
