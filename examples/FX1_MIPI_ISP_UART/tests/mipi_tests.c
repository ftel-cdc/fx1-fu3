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
static bool forbid_reset,init_stuck,check_live,live_test=true;
static unsigned live_step;
static uint32_t reset_at,lanes_at;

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
/* The complete ordered live register transaction, including the allowed XPHY taps. */
#define WRITE(n,v) {C(n),v}
static const struct {uint32_t address,value;} live_sequence[]={
 WRITE(GLOBAL_IRQ_ENABLE,0),WRITE(IRQ_ENABLE,0),WRITE(CORE_CONFIG,0),
 WRITE(STREAM_CONFIG,0),WRITE(TPG_CONTROL,0),WRITE(PHY_CONFIG,2),
 WRITE(TPG_CONTROL,0),WRITE(DMA_CONTROL,0x10u),WRITE(PROTOCOL_CONFIG,3),
 WRITE(METADATA_DT_CONFIG,0x12u),WRITE(EXPECTED_RESOLUTION,(1080u<<16)|1920u),
 WRITE(METADATA_RECORD_ID,0),WRITE(STREAM_CONFIG,3),WRITE(CORE_CONFIG,1),
 WRITE(PHY_CONFIG,0x7Du),WRITE(IRQ_STATUS,0x00FFFFFFu),
 {XPHY_MON_BASE+0x18u,0x80BC812Cu},{XPHY_MON_BASE+0x1Cu,0x80E08104u}
};
#undef WRITE
uint32_t fx1_read32(uintptr_t address)
{
 assert(address>=MIPI_CSI2_BASE && address<MIPI_CSI2_BASE+4096u);
 return *(volatile uint32_t *)address;
}
void fx1_write32(uintptr_t address,uint32_t value)
{
 if(check_live) {
  assert(live_step<sizeof(live_sequence)/sizeof(live_sequence[0]));
  assert(address==live_sequence[live_step].address && value==live_sequence[live_step].value);
  ++live_step;
 }
 if(live_test && address==C(CORE_CONFIG))assert(!(value&BIT(CORE_CONFIG,SOFT_RESET)));
 if(hs_test && address==XPHY_TIMING0) {
  assert(hs_stage==1 && !REG(PHY_CONFIG));
  assert(ticks-hs_written_at>=CPU_HZ/1000u && value==hs_expected);
  hs_stage=2;hs_written_at=ticks;++writes;
  *(volatile uint32_t *)address=value;return;
 }
 if(address>=XPHY_MON_BASE && address<XPHY_MON_BASE+4096u) {
  assert(REG(PHY_CONFIG)==0x7Du && REG(CORE_CONFIG)==1u); /* Resident order. */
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
  if(value&BIT(PHY_CONFIG,DPHY_RST_REQ)) {
   ++reset_requests;reset_at=ticks;REG(PHY_STATUS)&=~BIT(PHY_STATUS,INIT_DONE);
  }
  if(value==0x7Du) {
   if(!hs_test)assert(ticks-reset_at>=CPU_HZ/100u);
   lanes_at=ticks;
   if(init_stuck)REG(PHY_STATUS)&=~BIT(PHY_STATUS,INIT_DONE);
   else REG(PHY_STATUS)|=BIT(PHY_STATUS,INIT_DONE);
  }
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
 /* Model sensor ON only after CSI has been enabled. */
 assert(REG(CORE_CONFIG)==1u && REG(STREAM_CONFIG)==3u && REG(PHY_CONFIG)==0x7Du);
 ++services;REG(PHY_STATUS)|=BIT(PHY_STATUS,INIT_DONE)|BIT(PHY_STATUS,CL_RXCLKACTIVEHS);
 REG(PROTOCOL_CONFIG)|=3u<<NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT;
}
static void service_reset(void)
{
 /* Model a pre-existing CSI reset completing during D-PHY reset/poll. */
 if(REG(PHY_CONFIG)==2u) {
  ++services;REG(CORE_STATUS)=0;
 }
}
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
 check_live=true;live_step=0;init_stuck=true;REG(PHY_STATUS)=REG(LANE_STATUS)=0;
 assert(mipi_configure(false)==NEON_OK && live_configured && !bound);
 assert(live_step==sizeof(live_sequence)/sizeof(live_sequence[0]));check_live=false;
 assert(REG(PHY_CONFIG)==0x7Du && phy_writes==2 && reset_requests==1);
 assert(ticks-lanes_at>=CPU_HZ/500u);
 assert(xphy_writes==2 && XREG(0x18u)==0x80BC812Cu && XREG(0x1Cu)==0x80E08104u);
 assert(XREG(0x20u)==0x8155u && ticks-xphy_written_at>=1000u);
 assert(!REG(PHY_STATUS) && !REG(LANE_STATUS)); /* Standby LP-00/Hi-Z. */
 assert((REG(PROTOCOL_CONFIG)&NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_RW_MASK)==3u);
 assert(!REG(GLOBAL_IRQ_ENABLE) && !REG(IRQ_ENABLE) && REG(CORE_CONFIG)==1u && !REG(TPG_CONTROL));
 assert(REG(DMA_CONTROL)==0x10u && !dma_addresses);
 assert(REG(METADATA_DT_CONFIG)==0x12u && REG(EXPECTED_RESOLUTION)==((1080u<<16)|1920u));
 assert(!REG(METADATA_RECORD_ID) && REG(STREAM_CONFIG)==3u);
 assert(!mipi_confirm_link(2)); /* No sensor HS clock yet. */
 assert(mipi_start()==NEON_OK && live_running);
 assert(REG(STREAM_CONFIG)==3u && REG(CORE_CONFIG)==1u && !REG(IRQ_STATUS));
 /* Every incomplete combination must time out after sensor ON; all three
  * readiness conditions are mandatory, including HS+lanes without INIT_DONE. */
 for(unsigned flags=0;flags<8u;++flags) {
  REG(PHY_STATUS)=((flags&1u)?BIT(PHY_STATUS,INIT_DONE):0u)|
   ((flags&2u)?BIT(PHY_STATUS,CL_RXCLKACTIVEHS):0u);
  REG(PROTOCOL_CONFIG)&=~BIT(PROTOCOL_CONFIG,ACTIVE_LANES_APPLIED);
  if(flags&4u)REG(PROTOCOL_CONFIG)|=3u<<NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT;
  ticks=0xffff0000u;assert(mipi_confirm_link(2)==(flags==7u));
 }
 init_stuck=false;
 REG(PHY_STATUS)=BIT(PHY_STATUS,INIT_DONE);REG(PROTOCOL_CONFIG)&=~BIT(PROTOCOL_CONFIG,ACTIVE_LANES_APPLIED);
 uart_service=service_link;assert(mipi_confirm_link(2) && services);uart_service=0;
 unsigned before=logged;mipi_log_status();assert(logged-before==25);
 before=logged;mipi_log_phy_status();assert(logged-before==2);
 REG(IRQ_STATUS)=BIT(IRQ_STATUS,FRAME_RECEIVED)|BIT(IRQ_STATUS,STOP_STATE);
 assert(!mipi_error_flags());REG(IRQ_STATUS)|=BIT(IRQ_STATUS,CRC_ERROR);
 assert(mipi_error_flags()==BIT(IRQ_STATUS,CRC_ERROR));
 assert(mipi_stop()==NEON_OK && !bound && !live_configured && !live_running);
 assert(REG(PHY_CONFIG)==0x7Du && phy_writes==2 && reset_requests==1);
 assert((REG(PHY_STATUS)&BIT(PHY_STATUS,INIT_DONE)) && !REG(CORE_CONFIG) && REG(STREAM_CONFIG)==2u);
 assert(mipi_start()==NEON_ERROR && mipi_stop()==NEON_OK);
 /* CSI reset timeout stays fatal; standby PHY init is deferred, with wrap. */
 ready();REG(CORE_STATUS)=BIT(CORE_STATUS,RESET_IN_PROGRESS);ticks=0xffff0000u;
 before=reset_requests;
 assert(mipi_configure(false)==NEON_TIMEOUT && !live_configured && !live_running);
 assert(reset_requests==before+1 && REG(PHY_CONFIG)==2u && !REG(CORE_CONFIG));
 unsigned serviced=services;
 uart_service=service_reset;assert(mipi_configure(false)==NEON_OK && services>serviced);
 uart_service=0;
 assert(mipi_stop()==NEON_OK);
 ready();init_stuck=true;REG(PHY_STATUS)=REG(LANE_STATUS)=0;ticks=0xffff0000u;
 uint32_t configured_at=ticks;
 assert(mipi_configure(false)==NEON_OK && live_configured && REG(PHY_CONFIG)==0x7Du);
 assert(ticks-configured_at<CPU_HZ/20u && !REG(PHY_STATUS)); /* No 1 s standby wait. */
 assert(REG(CORE_CONFIG)==1u && mipi_start()==NEON_OK);
 assert(!mipi_confirm_link(2)); /* Sensor still in standby. */
 serviced=services;uart_service=service_link;
 assert(mipi_confirm_link(2) && services>serviced); /* Sensor ON releases init_done. */
 uart_service=0;init_stuck=false;
 /* Phase 2 leaves the initialized RX and XPHY intact: IRQ clear only. */
 memcpy(snapshot,memory,sizeof(snapshot));
 uint32_t warm_xphy[1024];memcpy(warm_xphy,xmemory,sizeof(warm_xphy));
 REG(IRQ_STATUS)=0x00FFFFFFu;snapshot[NEON_FX1_MIPI_CSI2_IRQ_STATUS_OFFSET/4u]=0;
 before=writes;unsigned warm_resets=reset_requests;
 mipi_clear_irqs();assert(mipi_start()==NEON_OK);
 assert(writes==before+1 && reset_requests==warm_resets);
 assert(!memcmp(snapshot,memory,sizeof(snapshot)) && !memcmp(warm_xphy,xmemory,sizeof(warm_xphy)));
 REG(PHY_STATUS)&=~BIT(PHY_STATUS,CL_RXCLKACTIVEHS);assert(!mipi_confirm_link(2));
 uart_service=service_link;assert(mipi_confirm_link(2));uart_service=0;
 assert(mipi_stop()==NEON_OK);
 unsigned resets_before=reset_requests;
 /* Standby HS settle: exact writes, preserved timing bytes, 1 ms guards and wrap. */
 hs_test=true;forbid_reset=true;REG(PHY_STATUS)=BIT(PHY_STATUS,INIT_DONE);
 const uint32_t settle_values[]={1u,19u,255u};
 for(unsigned i=0;i<sizeof(settle_values)/sizeof(settle_values[0]);++i) {
  XREG(0x30u)=0xA513BEEFu;REG(IRQ_STATUS)=0xFFFFFFFFu;
  hs_expected=0xA500BEEFu|(settle_values[i]<<16);hs_stage=0;ticks=0xffff0000u;
  before=writes;assert(mipi_set_hs_settle(settle_values[i]));
  assert(hs_stage==4 && writes-before==4 && XREG(0x30u)==hs_expected);
  assert(REG(PHY_CONFIG)==0x7Du && REG(IRQ_STATUS)==0xFF000000u && reset_requests==resets_before);
 }
 before=writes;assert(!mipi_set_hs_settle(0) && !mipi_set_hs_settle(256));
 REG(PHY_STATUS)|=BIT(PHY_STATUS,CL_RXCLKACTIVEHS);
 assert(!mipi_set_hs_settle(42) && writes==before);
 REG(PHY_STATUS)&=~BIT(PHY_STATUS,CL_RXCLKACTIVEHS);
 assert(writes==before);
 hs_disable_stuck=true;hs_stage=0;before=writes;
 assert(!mipi_set_hs_settle(42));
 assert(hs_stage==1 && writes==before+1 && ticks-hs_written_at>=CPU_HZ/1000u);
 assert(XREG(0x30u)==hs_expected && REG(PHY_CONFIG)==0x7Du && reset_requests==resets_before);
 hs_disable_stuck=false;init_stuck=true;hs_stage=0;ticks=0xffff0000u;
 hs_expected=0xA52ABEEFu;before=writes;
 assert(mipi_set_hs_settle(42)); /* Allow resume while standby holds init_done low. */
 assert(hs_stage==4 && writes==before+4 && REG(PHY_CONFIG)==0x7Du && !(REG(PHY_STATUS)&BIT(PHY_STATUS,INIT_DONE)));
 init_stuck=false;
 hs_test=hs_disable_stuck=false;
 forbid_reset=false;live_test=false;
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
 /* Switching back to live resets only CSI/D-PHY digital again. */
 live_test=true;before=reset_requests;
 ready();REG(PHY_STATUS)=BIT(PHY_STATUS,INIT_DONE);
 assert(mipi_configure(false)==NEON_OK && mipi_start()==NEON_OK);
 uart_service=service_link;assert(mipi_confirm_link(2));uart_service=0;
 assert(mipi_stop()==NEON_OK && mipi_stop()==NEON_OK && !dma_addresses);
 assert(reset_requests==before+1 && REG(PHY_CONFIG)==0x7Du);
 assert(xphy_writes==xbefore+2 && XREG(0x20u)==0x8155u);
 assert(munmap(xmemory,4096)==0 && munmap(memory,4096)==0);
 puts("PASS CSI Live/TPG/live: D-PHY-only reset, no CSI soft reset, 10 ms pulse, warm phase IRQ-only, standby init deferred until sensor ON, all three link conditions required, exact Stream/XPHY data taps, 10 us commit guard, CLK untouched, TPG leaves XPHY untouched, real TPG driver, HS/lane confirmation, UART service, reset timeout/wrap, read-only resident diagnostics and stop; standby HS settle writes and active-HS refusal, 1 ms guards/wrap, RMW, range and disable failure");
 return 0;
}
