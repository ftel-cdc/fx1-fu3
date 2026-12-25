#include "imx274_init.h"
#include <stddef.h>
/* Sony Mode 3, 1920x1080 RAW10 RGGB, 4 x 1.44 Gbps. Extracted from
 * sensors/imx274/imx274_sensor.xml.
 * Source XML SHA256 15d1a530da4f262207c5d9307ece42a895fe7b8ffc15307ebfecf43f18025b3d */
#define IMX274_GPIO_BASE 0x08102000u
#ifdef IMX274_INIT_TEST
void imx274_gpio_write(uint32_t address,uint32_t value);
#else
static void imx274_gpio_write(uint32_t address,uint32_t value)
{ *(volatile uint32_t *)(uintptr_t)address=value; }
#endif
typedef struct {uint16_t reg;uint8_t value;uint16_t delay_us;} setting_t;
static sensor_state_t sensor;
static bool prepared;
static const setting_t init_settings[]={
 {0x3000,0x12,0},
 {0x3120,0xF0,0},
 {0x3121,0x00,0},
 {0x3122,0x02,0},
 {0x3129,0x9C,0},
 {0x312A,0x02,0},
 {0x312D,0x02,0},
 {0x310B,0x00,10000},
 {0x304C,0x00,0},
 {0x304D,0x03,0},
 {0x331C,0x1A,0},
 {0x331D,0x00,0},
 {0x3502,0x02,0},
 {0x3529,0x0E,0},
 {0x352A,0x0E,0},
 {0x352B,0x0E,0},
 {0x3538,0x0E,0},
 {0x3539,0x0E,0},
 {0x3553,0x00,0},
 {0x357D,0x05,0},
 {0x357F,0x05,0},
 {0x3581,0x04,0},
 {0x3583,0x76,0},
 {0x3587,0x01,0},
 {0x35BB,0x0E,0},
 {0x35BC,0x0E,0},
 {0x35BD,0x0E,0},
 {0x35BE,0x0E,0},
 {0x35BF,0x0E,0},
 {0x366E,0x00,0},
 {0x366F,0x00,0},
 {0x3670,0x00,0},
 {0x3671,0x00,0},
 {0x3304,0x32,0},
 {0x3305,0x00,0},
 {0x3306,0x32,0},
 {0x3307,0x00,0},
 {0x3590,0x32,0},
 {0x3591,0x00,0},
 {0x3686,0x32,0},
 {0x3687,0x00,0},
};
static const setting_t res_settings[]={
 {0x3004,0x02,0},
 {0x3005,0x21,0},
 {0x3006,0x00,0},
 {0x3007,0xB1,0},
 {0x3008,0x00,0},
 {0x300E,0x00,0},
 {0x300F,0x00,0},
 {0x301A,0x00,0},
 {0x3037,0x01,0},
 {0x30DD,0x01,0},
 {0x306B,0x05,0},
 {0x30E2,0x02,0},
 {0x30F6,0x38,0},
 {0x30F7,0x04,0},
 {0x30F8,0xAC,0},
 {0x30F9,0x08,0},
 {0x30FA,0x00,0},
 {0x30EE,0x01,0},
 {0x3130,0x40,0},
 {0x3131,0x04,0},
 {0x3132,0x38,0},
 {0x3133,0x04,0},
 {0x3342,0x0A,0},
 {0x3343,0x00,0},
 {0x3344,0x1A,0},
 {0x3345,0x00,0},
 {0x33A6,0x01,0},
 {0x3528,0x0E,0},
 {0x3554,0x00,0},
 {0x3555,0x01,0},
 {0x3556,0x01,0},
 {0x3557,0x01,0},
 {0x3558,0x01,0},
 {0x3559,0x00,0},
 {0x355A,0x00,0},
 {0x35BA,0x0E,0},
 {0x366A,0x1B,0},
 {0x366B,0x1A,0},
 {0x366C,0x19,0},
 {0x366D,0x17,0},
 {0x3A41,0x08,0},
 {0x3038,0x00,0},
 {0x3039,0x00,0},
 {0x303A,0x00,0},
 {0x303B,0x0F,0},
 {0x30DE,0x07,0},
 {0x30DF,0x00,0},
 {0x30E0,0x05,0},
 {0x30E1,0x00,0},
 {0x300A,0x00,0},
 {0x300B,0x00,0},
 {0x300C,0x3E,0},
 {0x300D,0x19,0},
 {0x3012,0x00,0},
 {0x3045,0x32,0},
};
static const setting_t stream_on[]={
 {0x3000,0x00,0},
 {0x303E,0x02,7000},
 {0x30F4,0x00,0},
};
static const setting_t stream_off[]={
 {0x30F4,0x01,0},
 {0x3000,0x12,2000}, /* Standby may leave lanes LP-00/Hi-Z on VP1902. */
};
static void delay_us(uint32_t us)
{
 uint32_t start=sensor.io.cycles(sensor.io.user),ticks=us*(sensor.io.cpu_hz/1000000u);
 while(sensor.io.cycles(sensor.io.user)-start<ticks) {}
}
static bool write_settings(const setting_t *settings,size_t count)
{
 for(size_t i=0;i<count;++i) {
  sensor_result_t r=sensor_write_register(&sensor,settings[i].reg,settings[i].value);
  if(r!=SENSOR_OK)return false;
  if(settings[i].delay_us)delay_us(settings[i].delay_us);
 }
 return true;
}
#define SETTINGS(a) write_settings(a,sizeof(a)/sizeof((a)[0]))
bool imx274_prepare(const sensor_io_t *io)
{
 prepared=false;
 if(!sensor_configure(&sensor,io,8640,576000000u))return false;
 imx274_gpio_write(IMX274_GPIO_BASE,7u);delay_us(10000);
 imx274_gpio_write(IMX274_GPIO_BASE,6u);delay_us(10000);
 imx274_gpio_write(IMX274_GPIO_BASE,7u);delay_us(100000);
 if(!SETTINGS(stream_off) || !SETTINGS(init_settings) || !SETTINGS(res_settings))return false;
 const setting_t timing[]={
  {0x30F6,(uint8_t)IMX274_HMAX,0},{0x30F7,(uint8_t)(IMX274_HMAX>>8),0},
  {0x30F8,(uint8_t)IMX274_VMAX,0},{0x30F9,(uint8_t)(IMX274_VMAX>>8),0},{0x30FA,(uint8_t)(IMX274_VMAX>>16),0},
  {0x300E,(uint8_t)IMX274_SVR,0},{0x300F,(uint8_t)(IMX274_SVR>>8),0},
  {0x3A43,0x01,0} /* Phase 1: frame gaps provide LP-11 to complete T_INIT. */
 };
 if(!SETTINGS(timing) || !SETTINGS(stream_off))return false;
 prepared=true;return true;
}
bool imx274_stream_on(void) {return prepared && SETTINGS(stream_on);}
bool imx274_warm_continuous(uint8_t *readback)
{
 if(!prepared || !readback)return false;
 prepared=false; /* A failed warm switch must not be resumed accidentally. */
 const setting_t warm[]={ {0x3000,0x12,0}, {0x3A43,0x00,0} };
 if(!write_settings(warm,1))return false;
 delay_us(100000u); /* Resident warm-clear: 100 ms in standby, no RX reset. */
 if(!write_settings(warm+1,1) || sensor_read_register(&sensor,0x3A43,readback)!=SENSOR_OK || *readback!=0)
  return false;
 prepared=true;return true;
}
bool imx274_stream_off(void)
{
 /* A failed prepare may have written part of the table: quiesce it too. */
 return !sensor.configured || SETTINGS(stream_off);
}
