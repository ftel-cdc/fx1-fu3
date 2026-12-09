#include "test_common.h"
#include "host/csi_mmio.h"
#include "csi/neon_csi.h"
#include "phy/platform/fx1/neon_phy_fx1.h"
static void direct_stream_without_dma(void)
{
    neon_phy_t phy={0}; neon_csi_handle_t csi={0}; neon_csi_config_t c;
    csi_mmio_reset();
    CHECK_EQ(neon_phy_get(NEON_PHY_FX1_CSI_DPHY0,&phy),NEON_OK);
    CHECK_EQ(neon_csi_init(&csi,&phy),NEON_OK);
    neon_csi_get_default_config(&c);
    c.output=NEON_CSI_OUTPUT_STREAM;
    c.width=64; c.height=48; c.test_pattern.enable=true;
    c.test_pattern.width=64; c.test_pattern.height=48;
    neon_csi_layout_t layout;
    CHECK_EQ(neon_csi_calculate_layout(&c,&layout),NEON_OK);
    CHECK_EQ(layout.buffer_bytes,0); CHECK_EQ(layout.frame_bytes,0);
    CHECK_EQ(layout.bytes_per_line,128); CHECK_EQ(layout.sample_align,NEON_CSI_ALIGN_RIGHT);
    c.dma.base_addr[0]=0x80000000;
    CHECK_EQ(neon_csi_configure(&csi,&c),NEON_INVALID_PARAM);
    CHECK_EQ(CSI_GET_REG(STREAM_CONFIG),0);
    c.dma.base_addr[0]=0;
    c.pixel_packing=NEON_CSI_PACKING_NATIVE;
    CHECK_EQ(neon_csi_configure(&csi,&c),NEON_INVALID_PARAM);
    c.pixel_packing=NEON_CSI_PACKING_UNPACKED16;
    c.metadata.enable=true;
    CHECK_EQ(neon_csi_configure(&csi,&c),NEON_INVALID_PARAM);
    c.metadata.enable=false;
    CHECK_EQ(neon_csi_configure(&csi,&c),NEON_OK);
    CHECK_EQ(CSI_GET_REG(STREAM_CONFIG),2); /* Format only; not enabled yet. */
    CHECK_EQ(CSI_GET_REG(DMA_BUFFER_SIZE),0); CHECK_EQ(CSI_GET_REG(DMA_BUFFER0_ADDR),0);
    CHECK_EQ(neon_csi_start(&csi),NEON_OK);
    CHECK_EQ(CSI_GET_REG(STREAM_CONFIG),3); /* RAW16 + enable, follow_dma_drop=0. */
    CHECK_EQ(CSI_GET_REG(DMA_CONTROL)&3u,0); /* No dma_enable or dma_start. */
    neon_csi_status_t status;
    CHECK_EQ(neon_csi_get_status(&csi,&status),NEON_OK);
    CHECK_EQ(status.output,NEON_CSI_OUTPUT_STREAM);
    neon_csi_frame_t frame;
    CHECK_EQ(neon_csi_acquire_frame(&csi,&frame),NEON_NOT_SUPPORTED);
    CHECK_EQ(neon_csi_release_frame(&csi,0),NEON_NOT_SUPPORTED);
    CHECK_EQ(neon_csi_recover(&csi),NEON_NOT_SUPPORTED); /* Requires coordinated ISP recovery. */
    CHECK_EQ(neon_csi_stop(&csi),NEON_OK);
    CHECK_EQ(CSI_GET_REG(STREAM_CONFIG),2);
    CHECK_EQ(neon_csi_start(&csi),NEON_OK);
    CHECK_EQ(CSI_GET_REG(STREAM_CONFIG),3);
    CHECK_EQ(CSI_GET_REG(DMA_CONTROL)&3u,0);
    CHECK_EQ(neon_csi_stop(&csi),NEON_OK);
    CHECK_EQ(neon_csi_deinit(&csi),NEON_OK);
}
static void live_link_confirmation_after_stream_on(void)
{
    neon_phy_t phy={0}; neon_csi_handle_t csi={0}; neon_csi_config_t c;
    csi_mmio_reset();
    CSI_SET_REG(PROTOCOL_CONFIG,NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_MAX_LANES_MASK);
    CSI_SET_REG(PHY_STATUS,NEON_FX1_MIPI_CSI2_PHY_STATUS_CL_STOPSTATE_MASK);
    CSI_SET_REG(LANE_STATUS,UINT32_MAX);
    CHECK_EQ(neon_phy_get(NEON_PHY_FX1_CSI_DPHY0,&phy),NEON_OK);
    CHECK_EQ(neon_csi_init(&csi,&phy),NEON_OK);
    neon_csi_get_default_config(&c);
    c.output=NEON_CSI_OUTPUT_STREAM; c.width=64; c.height=48;
    c.link.lane_count=2; c.link.lane_rate_bps=1500000000;
    /* Lane applied is 0 (one lane); clock not HS. Configure must still finish. */
    CHECK_EQ(neon_csi_configure(&csi,&c),NEON_OK);
    CHECK_EQ(neon_csi_confirm_link(&csi),NEON_ERROR);
    CHECK_EQ(neon_csi_start(&csi),NEON_OK);
    CHECK_EQ(neon_csi_confirm_link(&csi),NEON_BUSY);
    CSI_SET_REG(PHY_STATUS,NEON_FX1_MIPI_CSI2_PHY_STATUS_CL_RXCLKACTIVEHS_MASK);
    CHECK_EQ(neon_csi_confirm_link(&csi),NEON_BUSY);
    CSI_SET_REG(PROTOCOL_CONFIG,CSI_GET_REG(PROTOCOL_CONFIG) |
        (1u<<NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT));
    CHECK_EQ(neon_csi_confirm_link(&csi),NEON_OK);
    CHECK_EQ(CSI_GET_REG(DMA_CONTROL)&3u,0);
    CHECK_EQ(neon_csi_stop(&csi),NEON_OK);
    CHECK_EQ(neon_csi_deinit(&csi),NEON_OK);
}
int main(void) { RUN(direct_stream_without_dma); RUN(live_link_confirmation_after_stream_on); return TEST_REPORT(); }
