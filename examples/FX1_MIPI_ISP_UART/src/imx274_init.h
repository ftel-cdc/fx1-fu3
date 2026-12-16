#ifndef IMX274_INIT_H
#define IMX274_INIT_H
#include "imx274_control.h"
bool imx274_prepare(const sensor_io_t *io);
bool imx274_stream_on(void);
bool imx274_stream_off(void);
#endif
