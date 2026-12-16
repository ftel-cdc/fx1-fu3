/* Real CSI/PHY drivers with a register fixture; not a physical link simulation. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include "fx1_registers.h"
#define MIPI_PORT_H
#define CPU_HZ 100000000u
static uint32_t ticks;
void (*uart_service)(void);
static unsigned logged,dma_addresses,writes,phy_writes,reset_requests,services;
static unsigned xphy_writes;
static uint32_t xphy_written_at;
static bool forbid_reset;
static bool hs_test,hs_disable_stuck;
static unsigned hs_stage;
static uint32_t hs_written_at,hs_expected;
static uint32_t cycles(void) {ticks+=1000u;return ticks;}
void text(const char *s) {(void)s;}
void log_hex(const char *s,uint32_t v)
{
 (void)v;++logged;
 if(xphy_writes && !strcmp(s,"XPHY_STATUS"))assert(ticks-xphy_written_at>=1000u);
}
#include "mipi_link.c"
#define REG(n) (*(volatile uint32_t *)(uintptr_t)C(n))
#define XREG(o) (*(volatile uint32_t *)(uintptr_t)(XPHY_MON_BASE+(o)))
#define BIT(n,f) NEON_FX1_MIPI_CSI2_##n##_##f##_MASK
uint32_t fx1_read32(uintptr_t address)
{
 assert(address>=MIPI_CSI2_BASE && address<MIPI_CSI2_BASE+4096u);
 return *(volatile uint32_t *)address;
}
void fx1_write32(uintptr_t address,uint32_t value)
{
 if(hs_test && address==XPHY_TIMING0) {
  assert(hs_stage==1 && !REG(PHY_CONFIG));
  assert(ticks-hs_written_at>=CPU_HZ/1000u && value==hs_expected);
  hs_stage=2;hs_written_at=ticks;++writes;
  *(volatile uint32_t *)address=value;return;
 }
 if(address>=XPHY_MON_BASE && address<XPHY_MON_BASE+4096u) {
  assert(forbid_reset && REG(PHY_CONFIG)==0x7Du); /* Live only, after PHY enable. */
  assert(address==XPHY_MON_BASE+0x18u || address==XPHY_MON_BASE+0x1Cu); /* No CLK writes. */
  assert(value==(address==XPHY_MON_BASE+0x18u?0x80BC812Cu:0x80E08104u));
  ++writes;++xphy_writes;xphy_written_at=ticks;
  *(volatile uint32_t *)address=value;
  return;
 }
 assert(address>=MIPI_CSI2_BASE && address<MIPI_CSI2_BASE+4096u);
 ++writes;
 if(address==C(PHY_CONFIG)) {
  ++phy_writes;
  if(value&BIT(PHY_CONFIG,DPHY_RST_REQ))++reset_requests;
  if(forbid_reset)assert((value==0x7Du || (hs_test && value==0u)) && !(value&BIT(PHY_CONFIG,DPHY_RST_REQ)));
  if(hs_test) {
   if(hs_stage==0) {
    assert(value==0u);hs_stage=1;hs_written_at=ticks;
    if(hs_disable_stuck)return;
   } else {
    assert(hs_stage==2 && value==0x7Du && ticks-hs_written_at>=CPU_HZ/1000u);
    hs_stage=3;
   }
  }
 }
 if(forbid_reset && address==C(CORE_CONFIG))assert(!(value&~BIT(CORE_CONFIG,CORE_ENABLE)));
 if(address==C(IRQ_STATUS)) {
  if(hs_test) {assert(hs_stage==3 && value==0x00FFFFFFu);hs_stage=4;}
  REG(IRQ_STATUS)&=~value;return;
 }
 if(address==C(PROTOCOL_CONFIG))value|=REG(PROTOCOL_CONFIG)&NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_RO_MASK;
 if(address==C(TPG_CONTROL)) {
  REG(CORE_STATUS)&=~BIT(CORE_STATUS,ACTIVE_SRC);
  if(value&BIT(TPG_CONTROL,TPG_ENABLE))REG(CORE_STATUS)|=BIT(CORE_STATUS,ACTIVE_SRC);
 }
 if(address==C(DMA_BUFFER0_ADDR) || address==C(DMA_BUFFER1_ADDR))++dma_addresses;
 *(volatile uint32_t *)address=value;
}
static void ready(void)
{
 REG(IP_VERSION)=0x00010200u;
 REG(PROTOCOL_CONFIG)=3u<<NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_MAX_LANES_SHIFT;
 REG(PHY_STATUS)=BIT(PHY_STATUS,CL_STOPSTATE);
 REG(LANE_STATUS)=BIT(LANE_STATUS,LANE0_STOPSTATE)|BIT(LANE_STATUS,LANE1_STOPSTATE)|
  BIT(LANE_STATUS,LANE2_STOPSTATE)|BIT(LANE_STATUS,LANE3_STOPSTATE);
}
static void service_link(void)
{
 ++services;REG(PHY_STATUS)|=BIT(PHY_STATUS,CL_RXCLKACTIVEHS);
 REG(PROTOCOL_CONFIG)|=3u<<NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT;
}
static void service_reset(void) {++services;REG(CORE_STATUS)=0;}
int main(void)
{
 void *memory=mmap((void *)(uintptr_t)MIPI_CSI2_BASE,4096,PROT_READ|PROT_WRITE,
  MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
 assert(memory==(void *)(uintptr_t)MIPI_CSI2_BASE);
 void *xmemory=mmap((void *)(uintptr_t)XPHY_MON_BASE,4096,PROT_READ|PROT_WRITE,
  MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
 assert(xmemory==(void *)(uintptr_t)XPHY_MON_BASE);
 XREG(0x20u)=0x8155u; /* Clock delay is owned by the board, never the app. */
 assert(!mipi_resident_ready());
 REG(CORE_CONFIG)=BIT(CORE_CONFIG,CORE_ENABLE);REG(STREAM_CONFIG)=BIT(STREAM_CONFIG,AXIS_ENABLE);
 REG(PHY_STATUS)=BIT(PHY_STATUS,CL_RXCLKACTIVEHS);
 REG(PROTOCOL_CONFIG)=3u<<NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT;
 uint32_t snapshot[1024];memcpy(snapshot,memory,sizeof(snapshot));
 assert(mipi_resident_ready() && !bound && !memcmp(snapshot,memory,sizeof(snapshot)));
 REG(TPG_CONTROL)=BIT(TPG_CONTROL,TPG_ENABLE);assert(!mipi_resident_ready());REG(TPG_CONTROL)=0;
 REG(PHY_STATUS)=0;assert(!mipi_resident_ready());
 memset(memory,0,4096);
 assert(mipi_start()==NEON_ERROR);
 assert(mipi_configure(false)==NEON_NOT_SUPPORTED); /* Wrong version, no binding. */
 ready();assert(mipi_version()==0x00010200u);
 forbid_reset=true;REG(PHY_STATUS)=BIT(PHY_STATUS,INIT_DONE);REG(LANE_STATUS)=0;
 assert(mipi_configure(false)==NEON_OK && live_configured && !bound);
 assert(REG(PHY_CONFIG)==0x7Du && phy_writes==1 && !reset_requests);
 assert(xphy_writes==2 && XREG(0x18u)==0x80BC812Cu && XREG(0x1Cu)==0x80E08104u);
 assert(XREG(0x20u)==0x8155u && ticks-xphy_written_at>=1000u);
 assert(REG(PHY_STATUS)==BIT(PHY_STATUS,INIT_DONE));
 assert((REG(PROTOCOL_CONFIG)&NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_RW_MASK)==3u);
 assert(!REG(GLOBAL_IRQ_ENABLE) && !REG(IRQ_ENABLE) && !REG(CORE_CONFIG) && !REG(TPG_CONTROL));
 assert(REG(DMA_CONTROL)==0x10u && !dma_addresses);
 assert(REG(METADATA_DT_CONFIG)==0x12u && REG(EXPECTED_RESOLUTION)==((1080u<<16)|1920u));
 assert(!REG(METADATA_RECORD_ID) && REG(STREAM_CONFIG)==2u);
 assert(!mipi_confirm_link(2)); /* Configure alone is not a running link. */
 REG(IRQ_STATUS)=0x00FFFFFFu;
 assert(mipi_start()==NEON_OK && live_running);
 assert(REG(STREAM_CONFIG)==3u && REG(CORE_CONFIG)==1u && !REG(IRQ_STATUS));
 ticks=0xffff0000u;assert(!mipi_confirm_link(2)); /* No HS clock, wraps safely. */
 REG(PHY_STATUS)|=BIT(PHY_STATUS,CL_RXCLKACTIVEHS);
 assert(!mipi_confirm_link(2)); /* HS alone cannot certify lane adoption. */
 REG(PROTOCOL_CONFIG)|=3u<<NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT;
 assert(mipi_confirm_link(2));
 REG(PHY_STATUS)=BIT(PHY_STATUS,INIT_DONE);REG(PROTOCOL_CONFIG)&=~BIT(PROTOCOL_CONFIG,ACTIVE_LANES_APPLIED);
 uart_service=service_link;assert(mipi_confirm_link(2) && services);uart_service=0;
 unsigned before=logged;mipi_log_status();assert(logged-before==25);
 before=logged;mipi_log_phy_status();assert(logged-before==2);
 REG(IRQ_STATUS)=BIT(IRQ_STATUS,FRAME_RECEIVED)|BIT(IRQ_STATUS,STOP_STATE);
 assert(!mipi_error_flags());REG(IRQ_STATUS)|=BIT(IRQ_STATUS,CRC_ERROR);
 assert(mipi_error_flags()==BIT(IRQ_STATUS,CRC_ERROR));
 assert(mipi_stop()==NEON_OK && !bound && !live_configured && !live_running);
 assert(REG(PHY_CONFIG)==0x7Du && phy_writes==1 && !reset_requests);
 assert((REG(PHY_STATUS)&BIT(PHY_STATUS,INIT_DONE)) && !REG(CORE_CONFIG) && REG(STREAM_CONFIG)==2u);
 assert(mipi_start()==NEON_ERROR && mipi_stop()==NEON_OK);
 /* A busy reset times out without any writes, including at mcycle wrap. */
 ready();REG(CORE_STATUS)=BIT(CORE_STATUS,RESET_IN_PROGRESS);ticks=0xffff0000u;
 before=writes;assert(mipi_configure(false)==NEON_TIMEOUT && writes==before && !live_configured);
 uart_service=service_reset;assert(mipi_configure(false)==NEON_OK);uart_service=0;
 assert(mipi_stop()==NEON_OK && !reset_requests);
 /* Resident HS settle: exact writes, preserved timing bytes, 1 ms guards and wrap. */
 hs_test=true;
 const uint32_t settle_values[]={1u,19u,255u};
 for(unsigned i=0;i<sizeof(settle_values)/sizeof(settle_values[0]);++i) {
  XREG(0x30u)=0xA513BEEFu;REG(IRQ_STATUS)=0xFFFFFFFFu;
  hs_expected=0xA500BEEFu|(settle_values[i]<<16);hs_stage=0;ticks=0xffff0000u;
  before=writes;mipi_set_hs_settle(settle_values[i]);
  assert(hs_stage==4 && writes-before==4 && XREG(0x30u)==hs_expected);
  assert(REG(PHY_CONFIG)==0x7Du && REG(IRQ_STATUS)==0xFF000000u && !reset_requests);
 }
 before=writes;mipi_set_hs_settle(0);mipi_set_hs_settle(256);
 assert(writes==before);
 hs_disable_stuck=true;hs_stage=0;before=writes;
 mipi_set_hs_settle(42);
 assert(hs_stage==1 && writes==before+1 && ticks-hs_written_at>=CPU_HZ/1000u);
 assert(XREG(0x30u)==hs_expected && REG(PHY_CONFIG)==0x7Du && !reset_requests);
 hs_test=hs_disable_stuck=false;
 forbid_reset=false;
 unsigned xbefore=xphy_writes;uint32_t xsnapshot[1024];memcpy(xsnapshot,xmemory,sizeof(xsnapshot));
 ready();REG(PHY_STATUS)=REG(LANE_STATUS)=0; /* TPG needs neither LP-11 nor HS. */
 assert(mipi_configure(true)==NEON_OK && bound && !live_configured);
 assert(csi.config.output==NEON_CSI_OUTPUT_STREAM && csi.config.raw_format==NEON_CSI_RAW10);
 assert(csi.config.pixel_packing==NEON_CSI_PACKING_UNPACKED16 && !csi.config.metadata.enable);
 assert(csi.config.width==1920 && csi.config.height==1080);
 assert(csi.config.link.lane_count==4 && csi.config.link.lane_rate_bps==1440000000u && csi.config.link.continuous_clock);
 assert(mipi_start()==NEON_OK && mipi_confirm_link(2));
 assert(csi.config.test_pattern.enable && REG(TPG_CONTROL)&BIT(TPG_CONTROL,TPG_ENABLE));
 assert(!(REG(TPG_CONTROL)&(BIT(TPG_CONTROL,TPG_CFA_ORDER)|BIT(TPG_CONTROL,PATTERN))));
 assert(mipi_stop()==NEON_OK && !bound);
 assert(xphy_writes==xbefore && !memcmp(xsnapshot,xmemory,sizeof(xsnapshot)));
 /* Switch back from the real driver to direct live without another PHY reset. */
 forbid_reset=true;before=reset_requests;
 ready();REG(PHY_STATUS)=BIT(PHY_STATUS,INIT_DONE);
 assert(mipi_configure(false)==NEON_OK && mipi_start()==NEON_OK);
 uart_service=service_link;assert(mipi_confirm_link(2));uart_service=0;
 assert(mipi_stop()==NEON_OK && mipi_stop()==NEON_OK && !dma_addresses);
 assert(reset_requests==before && REG(PHY_CONFIG)==0x7Du);
 assert(xphy_writes==xbefore+2 && XREG(0x20u)==0x8155u);
 assert(munmap(xmemory,4096)==0 && munmap(memory,4096)==0);
 puts("PASS CSI Live/TPG/live: direct live never resets D-PHY, init_done retained, exact Stream/XPHY data taps, 10 us commit guard, CLK untouched, TPG leaves XPHY untouched, real TPG driver, HS/lane confirmation, UART service, reset timeout/wrap, read-only resident diagnostics and stop; Resident HS settle writes, 1 ms guards/wrap, RMW, range and disable failure");
 return 0;
}
