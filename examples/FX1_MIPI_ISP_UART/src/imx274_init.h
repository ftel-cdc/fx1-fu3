#ifndef IMX274_INIT_H
#define IMX274_INIT_H
#include "imx274_control.h"
/* Phase 1: reset/configure in standby with non-continuous clock (3A43=01). */
bool imx274_prepare(const sensor_io_t *io);
bool imx274_stream_on(void);
/* Phase 2: 3000=12, 100 ms, 3A43=00 plus real I2C readback. No RX reset. */
bool imx274_warm_continuous(uint8_t *readback);
/* 30F4=01, 3000=12, 2 ms guard, including after a partial prepare. */
bool imx274_stream_off(void);
#endif
