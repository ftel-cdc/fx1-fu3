#ifndef IMX274_PROBE_IIC_H
#define IMX274_PROBE_IIC_H
#include <stdbool.h>
#include <stdint.h>
/* Offsets are relative to AXI IIC 0x08101000, PG090. No sensor write API. */
enum { PROBE_ISR=0x020, PROBE_CR=0x100, PROBE_SR=0x104,
       PROBE_TX=0x108, PROBE_RX=0x10c, PROBE_RX_PIRQ=0x120 };
typedef enum { PROBE_OK, PROBE_NACK, PROBE_TIMEOUT, PROBE_BUS_BUSY,
               PROBE_ARBITRATION, PROBE_CONFIG } probe_result_t;
typedef struct {
 void *user;
 uint32_t (*read)(void *,uint32_t);
 void (*write)(void *,uint32_t,uint32_t);
 uint32_t (*cycles)(void *);
 uint32_t cpu_hz;
} probe_io_t;
typedef struct {
 probe_io_t io;
 uint32_t last_sr,last_isr,cleanup_sr,cleanup_isr,saved_cr,saved_pirq;
 bool configured,touched,recovery_failed;
} probe_iic_t;
bool probe_iic_init(probe_iic_t *,const probe_io_t *);
probe_result_t sensor_read_register(probe_iic_t *,uint16_t,uint8_t *);
bool probe_iic_close(probe_iic_t *);
const char *probe_result_name(probe_result_t);
typedef struct {uint32_t hmax,vmax,svr,shr,pgc,dgain;} probe_timing_t;
/* In order: HMAX[2], VMAX[3], SVR[2], SHR[2], PGC[2], DGAIN[1]. */
void probe_decode_timing(const uint8_t raw[12],probe_timing_t *);
#endif
