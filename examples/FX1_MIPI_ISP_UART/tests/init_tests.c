/* Initialization sequence, delays across mcycle wrap, and IIC failure propagation. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "imx274_init.h"
static uint32_t ticks,total,fail_at;
static uint16_t address[256];
static uint8_t value[256];
static uint32_t when[256];
static uint32_t gpio_count,gpio_value[3],gpio_when[3];
static uint32_t clock_read(void *u) {(void)u;ticks+=100;return ticks;}
void imx274_gpio_write(uint32_t reg,uint32_t v)
{
 assert(reg==0x08102000u && gpio_count<3);
 gpio_value[gpio_count]=v;gpio_when[gpio_count++]=ticks;
}
bool sensor_configure(sensor_state_t *s,const sensor_io_t *io,uint32_t lines,uint64_t pclk)
{
 memset(s,0,sizeof(*s));
 assert(lines==8640 && pclk==576000000u);
 if(!io)return false;
 gpio_count=0;
 s->io=*io;s->configured=true;return true;
}
sensor_result_t sensor_write_register(sensor_state_t *s,uint16_t reg,uint8_t v)
{
 assert(s->configured && total<256 && gpio_count==3);
 assert(gpio_value[0]==7 && gpio_value[1]==6 && gpio_value[2]==7);
 assert(gpio_when[1]-gpio_when[0]>=1000000u && gpio_when[2]-gpio_when[1]>=1000000u);
 assert(ticks-gpio_when[2]>=10000000u);
 address[total]=reg;value[total]=v;when[total++]=ticks;
 return fail_at && total==fail_at?SENSOR_ERR_NACK:SENSOR_OK;
}
int main(void)
{
 sensor_io_t io={.cycles=clock_read,.cpu_hz=100000000u};
 assert(!imx274_stream_on());assert(imx274_stream_off());
 fail_at=2;assert(!imx274_prepare(&io));assert(total==2);assert(!imx274_stream_on());
 fail_at=0;total=0;ticks=0xffff0000u;
 assert(imx274_prepare(&io));unsigned prepared=total;uint32_t prepared_at=ticks;
 assert(imx274_stream_on());unsigned streaming=total;
 assert(imx274_stream_off());
 for(unsigned i=0;i<gpio_count;++i)printf("GPIO %08x %u %u\n",0x08102000u,gpio_value[i],gpio_when[i]);
 for(unsigned i=0;i<total;++i)printf("%04x %02x %u\n",address[i],value[i],when[i]);
 printf("PHASES %u %u %u %u %u\n",prepared,streaming,total,ticks,prepared_at);
 for(unsigned i=prepared-1;i<=prepared;++i) {
  total=0;fail_at=i;assert(!imx274_prepare(&io));assert(total==i);assert(!imx274_stream_on());
 }
 for(unsigned i=1;i<=3;++i) {
  total=0;fail_at=prepared+i;assert(imx274_prepare(&io));assert(!imx274_stream_on());
  assert(total==prepared+i && address[total-1]==(i==1?0x3000:i==2?0x303E:0x30F4));
 }
 return 0;
}
