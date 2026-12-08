#ifndef ISP_RUNTIME_MMIO_H
#define ISP_RUNTIME_MMIO_H
#include "isp/platform/fx1/fx1_isp_backend.h"
#include "fx1_isp/fx1_isp_csr.h"
#define R(n) FX1_ISP_##n##_OFFSET
#define M(n) FX1_ISP_##n##_MASK
/* Behavioral fixture: sticky W1C/set-wins, profile command acceptance and
 * deferred recovery. This does not model pixel datapaths or prove MAS hardware. */
typedef struct {
    uint32_t reg[0x9000 / 4];
    uint32_t valid_writes, done_writes, free_writes;
    uint32_t writes, ack_common, ack_dma, ack_output, reset_requests;
    uint32_t set_offset, set_bits, arm_offset, arm_bits;
    unsigned prepared, completed, attaches, detaches;
    unsigned ready[3], leased[3], releases[3];
    bool attach_fail, unstable_sequence, stuck_irq;
    uint16_t gamma[2][256],nr[2][17],gtm[2][65],ee[3][4][64];
    uint32_t bpc[2][1024],lsc_count;
    bool corrupt_table_read, reject_unseal, ignore_unseal;
    unsigned unseals[2], inits[2];
    const void *owner;
} isp_mmio_t;
static uint32_t mmio_read(void *user, uint32_t offset)
{
    isp_mmio_t *m = user;
    unsigned bank=m->reg[R(TUNE_BANK)/4]&1u;
    uint32_t value=0;bool table=true;
    if(offset==R(TUNE_GAMMA_DATA)) value=m->gamma[bank][m->reg[R(TUNE_GAMMA_PORT)/4]&255u];
    else if(offset==R(TUNE_NR_LUT_DATA)) value=m->nr[bank][m->reg[R(TUNE_NR_LUT_ADDR)/4]%17u];
    else if(offset==R(TUNE_BPC_DATA)) value=m->bpc[bank][m->reg[R(TUNE_BPC_ADDR)/4]&1023u];
    else if(offset==R(GTM_LUT_RDATA)) value=m->gtm[bank][m->reg[R(GTM_LUT_ADDR)/4]%65u];
    else if(offset==R(EE_LUT_RDATA)) value=m->ee[(m->reg[R(EE_CTRL)/4]>>4)%3u][(m->reg[R(EE_LUT_CTRL)/4]>>1)&3u][m->reg[R(EE_LUT_ADDR)/4]&63u];
    else table=false;
    if(table) return value^(m->corrupt_table_read?1u:0u);
    if (m->unstable_sequence && offset == R(COMMON_RECOVERY_SEQUENCE)) return ++m->reg[offset / 4];
    return m->reg[offset / 4];
}
static void mmio_write(void *user, uint32_t offset, uint32_t value)
{
    isp_mmio_t *m = user;
    ++m->writes;
    unsigned bank=m->reg[R(TUNE_BANK)/4]&1u;
    if(offset==R(TUNE_GAMMA_DATA)) m->gamma[bank][m->reg[R(TUNE_GAMMA_PORT)/4]&255u]=(uint16_t)value;
    if(offset==R(TUNE_NR_LUT_DATA)) m->nr[bank][m->reg[R(TUNE_NR_LUT_ADDR)/4]%17u]=(uint16_t)value;
    if(offset==R(TUNE_BPC_DATA)) m->bpc[bank][m->reg[R(TUNE_BPC_ADDR)/4]&1023u]=value;
    if(offset==R(GTM_LUT_DATA)) m->gtm[bank][m->reg[R(GTM_LUT_ADDR)/4]++%65u]=(uint16_t)value;
    if(offset==R(EE_LUT_WDATA)) m->ee[(m->reg[R(EE_CTRL)/4]>>4)%3u][(m->reg[R(EE_LUT_CTRL)/4]>>1)&3u][m->reg[R(EE_LUT_ADDR)/4]++&63u]=(uint16_t)value;
    if(offset==R(TUNE_TABLE_CMD)) m->reg[R(TUNE_TABLE_STATUS)/4]|=value;
    if(offset==R(EE_LUT_CTRL) && (value&M(EE_LUT_CTRL_PROFILE_LOAD_CONFIRM)))
        m->reg[R(EE_STATUS)/4]|=1u<<(4u+((m->reg[R(EE_CTRL)/4]>>4)%3u));
    if(offset==R(LSC_LOAD_CTRL) && (value&M(LSC_LOAD_CTRL_LOAD_BEGIN))) {
        m->reg[R(LSC_PROFILE_STATUS)/4]&=~(1u<<(value&3u));
        m->lsc_count=0;m->reg[R(LSC_LOAD_STATUS)/4]=M(LSC_LOAD_STATUS_LOAD_BUSY)|((value&3u)<<18);
    }
    /* LSC selection changes require a validated resident, independently of EN.
     * Selecting reset resident 0 again does not constitute a change. */
    if(offset==R(LSC_PROFILE_SEL) && (value&3u)!=(m->reg[offset/4]&3u) &&
       !(m->reg[R(LSC_PROFILE_STATUS)/4]&(1u<<(value&3u))))
        m->reg[R(LSC_ERROR)/4]|=M(LSC_ERROR_PROFILE_SEL_REJECT);
    if(offset==R(LSC_COEF_DATA)) {
        ++m->lsc_count;
        unsigned nodes=m->reg[R(LSC_MESH_NODES)/4];unsigned count=(nodes&255u)*((nodes>>8)&255u)*4u;
        m->reg[R(LSC_LOAD_STATUS)/4]=(m->reg[R(LSC_LOAD_STATUS)/4]&0xe0000u)|m->lsc_count|
            (m->lsc_count==count?M(LSC_LOAD_STATUS_LOAD_FULL):0u);
    }
    if(offset==R(LSC_LOAD_CTRL) && (value&M(LSC_LOAD_CTRL_LOAD_VALIDATE))) {
        m->reg[R(LSC_LOAD_STATUS)/4]&=~M(LSC_LOAD_STATUS_LOAD_BUSY);
        m->reg[R(LSC_PROFILE_STATUS)/4]|=1u<<(value&3u);
    }
    if (offset == R(IDMA_BUF_VALID)) ++m->valid_writes;
    if (offset == R(ODMA_BUF_DONE)) ++m->done_writes;
    if (offset == R(ODMA_BUF_FREE)) ++m->free_writes;
    bool w1c = offset == R(INPUT_STREAM_ERR) || offset == R(DMA_ERR) || offset == R(COMMON_IRQ_STATUS) || offset == R(DMA_IRQ_STAT) || offset == R(OUTPUT_IRQ_STATUS) ||
        offset == R(ODMA_BUF_DONE) || offset == R(TUNE_ERROR) || offset == R(COMMON_RECOVERY_STATUS) ||
        offset == R(AEC_STATUS) || offset == R(AWB_STATUS) || offset == R(AF_STATUS);
    if (offset == R(COMMON_IRQ_STATUS)) m->ack_common = value;
    if (offset == R(DMA_IRQ_STAT)) m->ack_dma = value;
    if (offset == R(OUTPUT_IRQ_STATUS)) m->ack_output = value;
    if (w1c) m->reg[offset / 4] &= ~value;
    else if (offset == R(IDMA_BUF_VALID) || offset == R(ODMA_BUF_FREE)) m->reg[offset / 4] |= value;
    else m->reg[offset / 4] = value;
    if (offset == m->set_offset || (m->stuck_irq && offset == R(OUTPUT_IRQ_STATUS)))
        m->reg[offset / 4] |= m->set_bits;
    if (offset == R(OUTPUT_IRQ_EN) && value && m->arm_bits) {
        m->reg[m->arm_offset / 4] |= m->arm_bits; m->arm_bits = 0;
    }
    if (offset == R(COMMON_FRAME_WIDTH)) m->reg[R(RESIZER_OUT_W) / 4] = value;
    if (offset == R(COMMON_FRAME_HEIGHT)) m->reg[R(RESIZER_OUT_H) / 4] = value;
    if (offset == R(TUNE_MODE) && !value) m->reg[R(TUNE_STATUS) / 4] = 0;
    if (offset == R(TUNE_CMD)) {
        uint32_t valid=bank?M(TUNE_STATUS_BANK1_VALID):M(TUNE_STATUS_BANK0_VALID);
        uint32_t busy=bank?M(TUNE_STATUS_BANK1_BUSY):M(TUNE_STATUS_BANK0_BUSY);
        uint32_t pending=bank?M(TUNE_STATUS_BANK1_PENDING):M(TUNE_STATUS_BANK0_PENDING);
        uint32_t refs=bank?M(TUNE_STATUS_BANK1_REFERENCED):M(TUNE_STATUS_BANK0_REFERENCED);
        uint32_t status=m->reg[R(TUNE_STATUS)/4];
        if (value & M(TUNE_CMD_INIT)) ++m->inits[bank];
        if (value & M(TUNE_CMD_UNSEAL)) {
            ++m->unseals[bank];
            if (m->reject_unseal || (status&(pending|refs)) ||
                ((status&M(TUNE_STATUS_ACTIVE_VALID)) && (status&1u)==bank))
                m->reg[R(TUNE_ERROR)/4]|=M(TUNE_ERROR_LOCKED);
            else if (!m->ignore_unseal) m->reg[R(TUNE_STATUS)/4]&=~(valid|busy);
        }
        if (value & M(TUNE_CMD_SEAL)) m->reg[R(TUNE_STATUS)/4]|=valid|busy;
        if (value & M(TUNE_CMD_APPLY)) m->reg[R(TUNE_STATUS)/4]|=M(TUNE_STATUS_PENDING)|pending|busy;
        if (value & M(TUNE_CMD_CANCEL)) m->reg[R(TUNE_STATUS)/4]&=~(M(TUNE_STATUS_PENDING)|M(TUNE_STATUS_BANK0_PENDING)|M(TUNE_STATUS_BANK1_PENDING));
    }
    if (offset == R(DMA_CTRL) && (value & M(DMA_CTRL_SOFT_RESET))) {
        ++m->reset_requests;
        ++m->reg[R(COMMON_RECOVERY_SEQUENCE) / 4];
        m->reg[R(COMMON_RECOVERY_STATUS) / 4] = M(COMMON_RECOVERY_STATUS_BUSY) | 16u;
    }
    const uint32_t cmd[] = {R(TUNE_AEC_CMD), R(AWB_RESULT_CTRL), R(TUNE_AF_CMD)};
    const uint32_t status[] = {R(TUNE_AEC_STATUS), R(AWB_RESULT_STATUS), R(TUNE_AF_STATUS)};
    for (unsigned i = 0; i < 3; ++i) if (offset == cmd[i]) {
        if (value == 1 && m->ready[i] && !m->leased[i]) { --m->ready[i]; m->leased[i] = 1; }
        if (value == 2 && m->leased[i]) { ++m->releases[i]; m->leased[i] = 0; }
        m->reg[status[i] / 4] = i == 1 ? m->ready[i] | (m->leased[i] << 2) : (m->ready[i] << 1) | m->leased[i];
    }
}
static void mmio_barrier(void *user) { (void)user; }
static void mmio_prepare(void *user, uint32_t a, uint32_t n, bool output)
{ (void)a; (void)n; (void)output; ++((isp_mmio_t *)user)->prepared; }
static void mmio_complete(void *user, uint32_t a, uint32_t n)
{ (void)a; (void)n; ++((isp_mmio_t *)user)->completed; }
static bool mmio_attach(void *user)
{ isp_mmio_t *m = user; ++m->attaches; return !m->attach_fail; }
static void mmio_detach(void *user)
{
    isp_mmio_t *m = user; ++m->detaches;
    /* The shared claim must still belong to this owner during IRQ detach. */
    if (m->owner) CHECK(neon_isp_device_available_to(m->owner));
}
static fx1_isp_backend_port_t mmio_port(isp_mmio_t *m)
{
    return (fx1_isp_backend_port_t){{m, mmio_read, mmio_write, mmio_barrier},
        mmio_prepare, mmio_complete, mmio_attach, mmio_detach};
}
static void mmio_init(isp_mmio_t *m)
{
    *m = (isp_mmio_t){0};
    m->reg[R(COMMON_VER_ID) / 4] = FX1_ISP_COMMON_VER_ID_RESET;
    m->reg[R(TUNE_ID) / 4] = FX1_ISP_TUNE_ID_RESET;
    m->reg[R(TUNE_CAPS) / 4] = FX1_ISP_TUNE_CAPS_RO_MASK;
    m->reg[R(TUNE_NEXT_FRAME) / 4] = 1;
    m->reg[R(CH0_GEOMETRY_STATUS) / 4] = M(CH0_GEOMETRY_STATUS_VALID);
}
static void mmio_admit(isp_mmio_t *m)
{
    uint32_t frame = m->reg[R(TUNE_NEXT_FRAME) / 4]++;
    if (m->reg[R(TUNE_STATUS) / 4] & M(TUNE_STATUS_PENDING)) {
        m->reg[R(TUNE_STATUS) / 4] &= ~(M(TUNE_STATUS_PENDING) | M(TUNE_STATUS_BANK0_PENDING) | M(TUNE_STATUS_BANK1_PENDING) | M(TUNE_STATUS_ACTIVE_BANK));
        m->reg[R(TUNE_STATUS) / 4] |= M(TUNE_STATUS_ACTIVE_VALID) | m->reg[R(TUNE_BANK) / 4];
        m->reg[R(TUNE_ACTIVE_ID) / 4] = m->reg[R(TUNE_PROFILE_ID) / 4];
        m->reg[R(TUNE_ACTIVE_FRAME) / 4] = frame;
    }
    m->reg[R(COMMON_STATUS) / 4] = M(COMMON_STATUS_BUSY);
    m->reg[R(DMA_STAT) / 4] = 3;
}
static void mmio_retire(isp_mmio_t *m, uint8_t slot, uint32_t frame, uint32_t profile)
{
    m->reg[R(IDMA_BUF_VALID) / 4] &= ~(1u << slot);
    m->reg[R(ODMA_BUF_FREE) / 4] &= ~(1u << slot);
    m->reg[R(ODMA_BUF_DONE) / 4] |= 1u << slot;
    m->reg[R(TUNE_CH0_BUF0_FRAME) / 4 + slot] = frame;
    m->reg[R(TUNE_CH0_BUF0_PROFILE) / 4 + slot] = profile;
    m->reg[R(ODMA_BUF_TAG0) / 4 + slot] = m->reg[R(IDMA_BUF_TAG0) / 4 + slot];
    m->reg[R(ODMA_BUF_TS0) / 4 + slot] = m->reg[R(IDMA_BUF_TS0) / 4 + slot];
    m->reg[R(ODMA_BUF_SOF_TS0) / 4 + slot] = UINT32_MAX - 1u;
    m->reg[R(ODMA_BUF_EOF_TS0) / 4 + slot] = 2;
    m->reg[R(COMMON_STATUS) / 4] = 0; m->reg[R(DMA_STAT) / 4] = 0;
    m->reg[R(COMMON_IRQ_STATUS) / 4] |= 1;
    m->reg[R(DMA_IRQ_STAT) / 4] |= FX1_IRQ_OUTPUT_DONE;
    m->reg[R(OUTPUT_IRQ_STATUS) / 4] |= 1;
}
static void mmio_recovery_done(isp_mmio_t *m, uint32_t count)
{
    m->reg[R(COMMON_RECOVERY_STATUS) / 4] = M(COMMON_RECOVERY_STATUS_DONE) | 16u | count << 16;
    m->reg[R(IDMA_BUF_VALID) / 4] = m->reg[R(ODMA_BUF_FREE) / 4] = 0;
    m->reg[R(COMMON_STATUS) / 4] = m->reg[R(DMA_STAT) / 4] = 0;
    m->reg[R(DMA_CTRL) / 4] = 0;
}
#endif
