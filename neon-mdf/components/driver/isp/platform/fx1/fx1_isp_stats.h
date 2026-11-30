#ifndef FX1_ISP_STATS_H
#define FX1_ISP_STATS_H
#include "isp/neon_isp_stats.h"
#include "fx1_isp_irq.h"
/* Serialized device-owner calls, never ISR. Caller supplies storage; payload is
 * RAM-only on return. Existing leases are not stolen. READY only, bounded one
 * bank per call; no event ACK and no configuration writes. Even invalid payload
 * releases our lease. Failed release returns HW_ERROR and must retain claim. */
neon_camera_result_t fx1_isp_stats_aec(const fx1_isp_io_t *, neon_isp_aec_snapshot_t *);
neon_camera_result_t fx1_isp_stats_awb(const fx1_isp_io_t *, neon_isp_awb_snapshot_t *);
neon_camera_result_t fx1_isp_stats_af(const fx1_isp_io_t *, neon_isp_af_snapshot_t *);
#endif
