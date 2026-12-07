#ifndef ISP_FTEL_ISP_HAL_H
#define ISP_FTEL_ISP_HAL_H

/* FTEL HAL: all image-processing blocks under pipeline; 3A under stats.
 * Adapted from neon_mdf to the SDK tuning.bin schemas and isp_hal_ops_t.
 * Block views require schema validation by isp_package_decode and borrow its
 * tuning storage. Pure trigger selection stays in algorithms/iq.c.
 * Legacy setup runs on a stopped, drained device. Automatic IQ programs an
 * editable profile bank while streaming and confirms activation separately;
 * the caller serializes all setup and worker operations. */
#include "isp/hal/ftel_isp_v1/common/ftel_isp_common.h"
#include "isp/hal/ftel_isp_v1/io/dma/ftel_isp_dma.h"
#include "isp/hal/ftel_isp_v1/io/output/ftel_isp_output.h"
#include "isp/hal/ftel_isp_v1/pipeline/blc/ftel_isp_blc.h"
#include "isp/hal/ftel_isp_v1/pipeline/bpc/ftel_isp_bpc.h"
#include "isp/hal/ftel_isp_v1/pipeline/ccm/ftel_isp_ccm.h"
#include "isp/hal/ftel_isp_v1/pipeline/cnf/ftel_isp_cnf.h"
#include "isp/hal/ftel_isp_v1/pipeline/csc/ftel_isp_csc.h"
#include "isp/hal/ftel_isp_v1/pipeline/demosaic/ftel_isp_demosaic.h"
#include "isp/hal/ftel_isp_v1/pipeline/dg/ftel_isp_dg.h"
#include "isp/hal/ftel_isp_v1/pipeline/ee/ftel_isp_ee.h"
#include "isp/hal/ftel_isp_v1/pipeline/ftel_isp_init.h"
#include "isp/hal/ftel_isp_v1/pipeline/ftel_isp_stream.h"
#include "isp/hal/ftel_isp_v1/pipeline/gamma/ftel_isp_gamma.h"
#include "isp/hal/ftel_isp_v1/pipeline/gtm/ftel_isp_gtm.h"
#include "isp/hal/ftel_isp_v1/pipeline/ifmt/ftel_isp_ifmt.h"
#include "isp/hal/ftel_isp_v1/pipeline/lsc/ftel_isp_lsc.h"
#include "isp/hal/ftel_isp_v1/pipeline/nr/ftel_isp_nr.h"
#include "isp/hal/ftel_isp_v1/pipeline/wb/ftel_isp_wb.h"
#include "isp/hal/ftel_isp_v1/stats/aec/ftel_isp_aec.h"
#include "isp/hal/ftel_isp_v1/stats/af/ftel_isp_af.h"
#include "isp/hal/ftel_isp_v1/stats/awb/ftel_isp_awb.h"
#include "isp/hal/ftel_isp_v1/stats/ftel_isp_3a.h"

#endif
