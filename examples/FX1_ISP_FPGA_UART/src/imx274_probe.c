/* Read-only sensor probe. No ISP includes, init, claims, or register accesses. */
#include "port.h"
#include "imx274_probe_iic.h"
#define IIC_BASE 0x08101000u
static uint32_t iic_read(void *u,uint32_t off)
{(void)u;return *(volatile uint32_t *)(uintptr_t)(IIC_BASE+off);}
static void iic_write(void *u,uint32_t off,uint32_t value)
{(void)u;*(volatile uint32_t *)(uintptr_t)(IIC_BASE+off)=value;barrier();}
static uint32_t iic_cycles(void *u) {(void)u;return cycles();}
static void decimal(uint64_t value)
{
 char digits[20];unsigned n=0;
 do {digits[n++]=(char)('0'+value%10u);value/=10u;}while(value);
 while(n)uart_put((uint8_t)digits[--n]);
}
static void number(const char *name,uint64_t value)
{text(name);text("=");decimal(value);text("\r\n");}
int main(void)
{
 static const uint16_t addresses[]={0x30f6,0x30f7,0x30f8,0x30f9,0x30fa,
  0x300e,0x300f,0x300c,0x300d,0x300a,0x300b,0x3012,
  0x3000,0x3004,0x3005,0x3006,0x3007,0x302d};
 probe_io_t io={.read=iic_read,.write=iic_write,.cycles=iic_cycles,.cpu_hz=CPU_HZ};
 probe_iic_t bus;uint8_t raw[sizeof(addresses)/sizeof(addresses[0])];bool complete=true;
 text("IMX274 READ-ONLY PROBE: IIC=0x08101000 SLAVE=0x1a, no ISP access\r\n");
 text("Sequential live reads; exposure may change between bytes (no REGHOLD write).\r\n");
 if(!probe_iic_init(&bus,&io)){text("ERR_CONFIG\r\n");return 0;}
 for(unsigned i=0;i<sizeof(raw);++i) {
  probe_result_t result=sensor_read_register(&bus,addresses[i],&raw[i]);
  text("REG 0x");hex(addresses[i]);
  if(result!=PROBE_OK) {
   text(" ERROR=");text(probe_result_name(result));number(" CODE",result);
   log_hex("SR",bus.last_sr);log_hex("ISR",bus.last_isr);
   log_hex("CLEANUP_SR",bus.cleanup_sr);log_hex("CLEANUP_ISR",bus.cleanup_isr);
   number("RECOVERY_FAILED",bus.recovery_failed);complete=false;break;
  }
  text(" = 0x");hex(raw[i]);text(" (");decimal(raw[i]);text(")\r\n");
 }
 if(!probe_iic_close(&bus))text("IIC BUS STILL BUSY: external bus recovery required\r\n");
 if(complete) {
  probe_timing_t t;probe_decode_timing(raw,&t);
  number("HMAX",t.hmax);number("VMAX",t.vmax);number("SVR",t.svr);
  number("SHR",t.shr);number("PGC",t.pgc);number("DGAIN",t.dgain);
  if(t.vmax>t.shr)number("EXP_LINES",t.vmax-t.shr);
  else text("EXP_LINES=unavailable (VMAX <= SHR)\r\n");
  uint64_t ticks=(uint64_t)t.hmax*t.vmax;
  number("FRAME_TICKS_72MHZ",ticks);
  if(ticks) {
   number("FRAME_PERIOD_US",ticks*1000000u/72000000u);
   uint64_t fps_milli=72000000000ull/ticks;
   text("FPS_APPROX=");decimal(fps_milli/1000u);uart_put('.');
   uart_put((uint8_t)('0'+fps_milli/100u%10u));
   uart_put((uint8_t)('0'+fps_milli/10u%10u));uart_put((uint8_t)('0'+fps_milli%10u));
   text(" (HMAX * VMAX, before SVR multiplier)\r\n");
  } else text("FPS_APPROX=unavailable (zero timing)\r\n");
  number("STANDBY",raw[12]);number("MODE_3004",raw[13]);number("MODE_3005",raw[14]);
  number("MODE_3006",raw[15]);number("MODE_3007",raw[16]);number("REGHOLD",raw[17]);
 }
 text("IMX274 PROBE DONE; returning to resident\r\n");return 0;
}
