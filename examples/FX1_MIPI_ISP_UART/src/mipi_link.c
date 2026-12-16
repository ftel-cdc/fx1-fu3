#include "mipi_link.h"
#include "port.h"
#include "fx1_fw.h"
#include "csi/platform/fx1/neon_csi_fx1.h"
#include "phy/platform/fx1/neon_phy_fx1.h"
#define C(n) (MIPI_CSI2_BASE+NEON_FX1_MIPI_CSI2_##n##_OFFSET)
static neon_phy_t phy;
static neon_csi_handle_t csi;
static bool bound,live_configured,live_running;
static uint32_t read_csi(uint32_t address) {return *(volatile uint32_t *)(uintptr_t)address;}
static void delay_cycles(uint32_t ticks)
{
 uint32_t start=cycles();while(cycles()-start<ticks) {if(uart_service)uart_service();}
}
uint32_t mipi_version(void) {return read_csi(C(IP_VERSION));}
neon_status_t mipi_configure(bool use_tpg)
{
 neon_status_t r;
 if(!use_tpg) {
  if(bound || live_running) {r=NEON_BUSY;goto done;}
  live_configured=false;
  if(mipi_version()!=0x00010200u) {r=NEON_NOT_SUPPORTED;goto done;}
  /* Phase 1: byte_clk may be off. Never assert CORE_CONFIG.SOFT_RESET.
   * Only reset D-PHY digital; preserve XPHY PLL and calibration. */
  fx1_write32(C(GLOBAL_IRQ_ENABLE),0);fx1_write32(C(IRQ_ENABLE),0);
  fx1_write32(C(CORE_CONFIG),0);fx1_write32(C(STREAM_CONFIG),0);
  fx1_write32(C(TPG_CONTROL),0);
  fx1_write32(C(PHY_CONFIG),0x02u);
  delay_cycles(CPU_HZ/100u); /* 10 ms digital reset, released by PHY=7D below. */
  uint32_t start=cycles();
  while(read_csi(C(CORE_STATUS))&NEON_FX1_MIPI_CSI2_CORE_STATUS_RESET_IN_PROGRESS_MASK) {
   if(cycles()-start>=CPU_HZ) {r=NEON_TIMEOUT;goto done;}
   if(uart_service)uart_service();
  }
  fx1_write32(C(TPG_CONTROL),0);fx1_write32(C(DMA_CONTROL),0x10u);
  fx1_write32(C(PROTOCOL_CONFIG),3u);fx1_write32(C(METADATA_DT_CONFIG),0x12u);
  fx1_write32(C(EXPECTED_RESOLUTION),(1080u<<16)|1920u);fx1_write32(C(METADATA_RECORD_ID),0);
  fx1_write32(C(STREAM_CONFIG),3u);fx1_write32(C(CORE_CONFIG),1u);
  fx1_write32(C(PHY_CONFIG),0x7Du);fx1_write32(C(IRQ_STATUS),0x00FFFFFFu);
  fx1_write32(XPHY_MON_BASE+0x18u,0x80BC812Cu);fx1_write32(XPHY_MON_BASE+0x1Cu,0x80E08104u);
  start=cycles();while(cycles()-start<CPU_HZ/100000u) {} /* 10 us for VAR_LOAD. */
  log_hex("XPHY_STATUS",read_csi(XPHY_MON_BASE+0x0Cu));
  log_hex("XPHY_DLY_CFG01",read_csi(XPHY_MON_BASE+0x18u));log_hex("XPHY_DLY_CFG23",read_csi(XPHY_MON_BASE+0x1Cu));
  log_hex("XPHY_DLY_OUT01",read_csi(XPHY_MON_BASE+0x24u));log_hex("XPHY_DLY_OUT23",read_csi(XPHY_MON_BASE+0x28u));
  delay_cycles(CPU_HZ/500u);
  /* Standby need not drive LP-11: leave lanes enabled for sensor stream-on.
   * INIT_DONE is mandatory only in the post-stream-on link confirmation. */
  if(!(read_csi(C(PHY_STATUS))&NEON_FX1_MIPI_CSI2_PHY_STATUS_INIT_DONE_MASK))
   text("MIPI_PHY_INIT deferred until sensor stream-on\r\n");
  live_configured=live_running=true;r=NEON_OK;goto done;
 }
 if(live_configured) {r=NEON_BUSY;goto done;}
 if(!bound) {
  r=neon_phy_get(NEON_PHY_FX1_CSI_DPHY0,&phy);
  if(r!=NEON_OK)goto done;
  r=neon_csi_init(&csi,&phy);
  if(r!=NEON_OK)goto done;
  bound=true;
 }
 neon_csi_config_t config;
 neon_csi_get_default_config(&config);
 config.output=NEON_CSI_OUTPUT_STREAM;
 config.raw_format=NEON_CSI_RAW10;config.pixel_packing=NEON_CSI_PACKING_UNPACKED16;
 config.width=1920;config.height=1080;
 config.link.lane_count=4;config.link.lane_rate_bps=1440000000u;config.link.continuous_clock=true;
 config.metadata.enable=false;
 config.test_pattern=(neon_csi_tpg_config_t){.enable=use_tpg,.width=1920,.height=1080,.pattern=NEON_CSI_FX1_TPG_VERTICAL_BARS};
 for(unsigned i=0;i<NEON_CSI_EVENT_COUNT;++i)config.sub_event_mask[i]=0; /* polling; MIE stays off */
 r=neon_csi_configure(&csi,&config);
 if(r==NEON_OK && use_tpg) {
  neon_csi_fx1_tpg_config_t tpg={.base=config.test_pattern,.cfa_order=NEON_CSI_FX1_CFA_RGGB,
   .hblank_cycles=200,.vblank_lines=45};
  r=neon_csi_fx1_set_tpg_config(&csi,&tpg);
 }
done:
 log_hex("MIPI_CONFIGURE",r);log_hex("MIPI_PHY_STATUS",read_csi(C(PHY_STATUS)));
 log_hex("MIPI_LANE_STATUS",read_csi(C(LANE_STATUS)));log_hex("MIPI_PROTOCOL_CONFIG",read_csi(C(PROTOCOL_CONFIG)));
 return r;
}
bool mipi_resident_ready(void)
{
 /* Read only: do not reset or rebind the producer left running by resident. */
 bool ready=(read_csi(C(CORE_CONFIG))&NEON_FX1_MIPI_CSI2_CORE_CONFIG_CORE_ENABLE_MASK) &&
  (read_csi(C(STREAM_CONFIG))&NEON_FX1_MIPI_CSI2_STREAM_CONFIG_AXIS_ENABLE_MASK) &&
  !(read_csi(C(CORE_STATUS))&(NEON_FX1_MIPI_CSI2_CORE_STATUS_ACTIVE_SRC_MASK|
   NEON_FX1_MIPI_CSI2_CORE_STATUS_RESET_IN_PROGRESS_MASK)) &&
  !(read_csi(C(TPG_CONTROL))&NEON_FX1_MIPI_CSI2_TPG_CONTROL_TPG_ENABLE_MASK) &&
  (read_csi(C(PHY_STATUS))&NEON_FX1_MIPI_CSI2_PHY_STATUS_CL_RXCLKACTIVEHS_MASK) &&
  (read_csi(C(PROTOCOL_CONFIG))&NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_MASK)==
   (3u<<NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT);
 text(ready?"MIPI_RESIDENT_READY OK\r\n":"MIPI_RESIDENT_READY FAIL\r\n");
 mipi_log_status();return ready;
}
neon_status_t mipi_start(void)
{
 neon_status_t r;
 if(live_configured) {
  if(!live_running) {
   fx1_write32(C(STREAM_CONFIG),3u);fx1_write32(C(CORE_CONFIG),1u);
   fx1_write32(C(IRQ_STATUS),0x00FFFFFFu);live_running=true;
  }
  r=NEON_OK;
 } else r=bound?neon_csi_start(&csi):NEON_ERROR;
 log_hex("MIPI_START",r);log_hex("MIPI_CORE_STATUS",read_csi(C(CORE_STATUS)));
 log_hex("MIPI_STREAM_CONFIG",read_csi(C(STREAM_CONFIG)));
 mipi_log_phy_status();log_hex("MIPI_LANE_ALIGN_STATUS",read_csi(C(LANE_ALIGN_STATUS)));return r;
}
bool mipi_confirm_link(uint32_t timeout_ms)
{
 /* Two seconds is well below one wrap of mcycle at 100 MHz. */
 if(timeout_ms>10000u)timeout_ms=10000u;
 uint32_t start=cycles();neon_status_t r;
 do {
  if(live_configured) {
   uint32_t status=read_csi(C(PHY_STATUS));
   bool initialized=status&NEON_FX1_MIPI_CSI2_PHY_STATUS_INIT_DONE_MASK;
   bool hs=status&NEON_FX1_MIPI_CSI2_PHY_STATUS_CL_RXCLKACTIVEHS_MASK;
   uint32_t lanes=(read_csi(C(PROTOCOL_CONFIG))&NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_MASK)>>
    NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT;
   r=!live_running?NEON_ERROR:initialized && hs && lanes==3u?NEON_OK:NEON_BUSY;
  } else r=bound?neon_csi_confirm_link(&csi):NEON_ERROR;
  if(r!=NEON_BUSY)break;
  if(uart_service)uart_service();
 }while(cycles()-start<timeout_ms*(CPU_HZ/1000u));
 uint32_t phy_status=read_csi(C(PHY_STATUS)),protocol=read_csi(C(PROTOCOL_CONFIG));
 text(r==NEON_OK?"MIPI_LINK_CONFIRM OK\r\n":r==NEON_BUSY?"MIPI_LINK_CONFIRM TIMEOUT\r\n":"MIPI_LINK_CONFIRM FAIL\r\n");
 log_hex("MIPI_LINK_STATUS",r);
 log_hex("MIPI_PHY_STATUS",phy_status);log_hex("MIPI_LANE_STATUS",read_csi(C(LANE_STATUS)));
 log_hex("MIPI_PROTOCOL_CONFIG",protocol);
 log_hex("MIPI_CL_RXCLKACTIVEHS",(phy_status&NEON_FX1_MIPI_CSI2_PHY_STATUS_CL_RXCLKACTIVEHS_MASK)>>NEON_FX1_MIPI_CSI2_PHY_STATUS_CL_RXCLKACTIVEHS_SHIFT);
 log_hex("MIPI_ACTIVE_LANES_APPLIED",(protocol&NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_MASK)>>NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT);
 return r==NEON_OK;
}
void mipi_clear_irqs(void) {fx1_write32(C(IRQ_STATUS),0x00FFFFFFu);}
neon_status_t mipi_stop(void)
{
 if(live_configured) {
  fx1_write32(C(CORE_CONFIG),0);fx1_write32(C(STREAM_CONFIG),2u);
  live_configured=live_running=false;log_hex("MIPI_STOP",NEON_OK);return NEON_OK;
 }
 if(!bound)return NEON_OK;
 neon_status_t r=NEON_OK;
 if(csi.state==NEON_CSI_STATE_RUNNING)r=neon_csi_stop(&csi);
 if(r==NEON_OK) {r=neon_csi_deinit(&csi);if(r==NEON_OK)bound=false;}
 log_hex("MIPI_STOP",r);return r;
}
uint32_t mipi_error_flags(void)
{
 const uint32_t normal=NEON_FX1_MIPI_CSI2_IRQ_STATUS_STOP_STATE_MASK|
  NEON_FX1_MIPI_CSI2_IRQ_STATUS_FRAME_RECEIVED_MASK|NEON_FX1_MIPI_CSI2_IRQ_STATUS_BUF_DONE_OK_MASK;
 return read_csi(C(IRQ_STATUS))&NEON_FX1_MIPI_CSI2_IRQ_STATUS_W1C_MASK&~normal;
}
void mipi_log_phy_status(void)
{
 log_hex("MIPI_PHY_STATUS",read_csi(C(PHY_STATUS)));
 log_hex("MIPI_LANE_STATUS",read_csi(C(LANE_STATUS)));
}
bool mipi_set_hs_settle(uint32_t cyc)
{
 if(!cyc || cyc>255u)return false;
 /* Disabling lanes under continuous HS clock can strand init_done low.
  * Caller must first put the sensor in true standby; inherited links stay intact. */
 if(read_csi(C(PHY_STATUS))&NEON_FX1_MIPI_CSI2_PHY_STATUS_CL_RXCLKACTIVEHS_MASK) {
  text("HS_SETTLE refused: sensor must be in standby\r\n");return false;
 }
 fx1_write32(C(PHY_CONFIG),0x00u);
 uint32_t start=cycles();while(cycles()-start<CPU_HZ/1000u) {}
 if(read_csi(C(PHY_CONFIG))&0x7Du) {text("HS_SETTLE lane disable failed\r\n");return false;}
 fx1_write32(XPHY_TIMING0,(read_csi(XPHY_TIMING0)&0xFF00FFFFu)|(cyc<<16));
 start=cycles();while(cycles()-start<CPU_HZ/1000u) {}
 fx1_write32(C(PHY_CONFIG),0x7Du);fx1_write32(C(IRQ_STATUS),0x00FFFFFFu);
 log_hex("XPHY_TIMING0",read_csi(XPHY_TIMING0));log_hex("MIPI_PHY_STATUS",read_csi(C(PHY_STATUS)));
 log_hex("MIPI_LANE_ALIGN_STATUS",read_csi(C(LANE_ALIGN_STATUS)));
 /* Standby may leave INIT_DONE low. Caller resumes the sensor and confirms
  * INIT_DONE + HS clock + applied lanes together after stream-on. */
 return true;
}
void mipi_set_xphy_dly(unsigned lane,bool override,uint32_t tap)
{
 if(lane>3u || tap>0x1FFu)return;
 uint32_t address=XPHY_MON_BASE+(lane<2u?0x18u:0x1Cu),shift=(lane&1u)*16u;
 uint32_t value=(override?0x8000u:0u)|tap;
 fx1_write32(address,(read_csi(address)&~(0xFFFFu<<shift))|(value<<shift));
 uint32_t start=cycles();while(cycles()-start<CPU_HZ/100000u) {}
 log_hex("XPHY_DLY_CFG01",read_csi(XPHY_MON_BASE+0x18u));log_hex("XPHY_DLY_CFG23",read_csi(XPHY_MON_BASE+0x1Cu));
 log_hex("XPHY_DLY_OUT01",read_csi(XPHY_MON_BASE+0x24u));log_hex("XPHY_DLY_OUT23",read_csi(XPHY_MON_BASE+0x28u));
}
void mipi_log_status(void)
{
 static const struct {const char *name;uint32_t address;} regs[]={
#define DIAG(n) {"MIPI_" #n,C(n)}
  DIAG(IP_VERSION),DIAG(CORE_CONFIG),DIAG(CORE_STATUS),DIAG(PROTOCOL_CONFIG),
  DIAG(PHY_CONFIG),DIAG(PHY_STATUS),DIAG(LANE_STATUS),DIAG(LANE_ALIGN_STATUS),
  DIAG(STREAM_CONFIG),DIAG(FRAME_COUNT),DIAG(PACKET_COUNT),DIAG(FRAME_DROP_COUNT),
  DIAG(ECC_ERROR_COUNT),DIAG(CRC_ERROR_COUNT),DIAG(LANE_ABORT_COUNT),DIAG(IRQ_STATUS),
  DIAG(BUFFER_STATUS),DIAG(VC0_IMAGE_INFO1),DIAG(VC0_IMAGE_INFO2),DIAG(ERROR_CAPTURE),
  {"XPHY_STATUS",XPHY_MON_BASE+0x0Cu},{"XPHY_DLY_OUT01",XPHY_MON_BASE+0x24u},
  {"XPHY_DLY_OUT23",XPHY_MON_BASE+0x28u},
  {"XPHY_TIMING0",XPHY_TIMING0},{"XPHY_TIMING1",XPHY_TIMING1}
#undef DIAG
 };
 uint32_t values[sizeof(regs)/sizeof(regs[0])];
 for(unsigned i=0;i<sizeof(values)/sizeof(values[0]);++i)values[i]=read_csi(regs[i].address);
 for(unsigned i=0;i<sizeof(values)/sizeof(values[0]);++i)log_hex(regs[i].name,values[i]);
}
