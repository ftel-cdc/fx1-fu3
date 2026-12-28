#include "Vp1902MipiCsi.h"

#include <stddef.h>
#include <string.h>

#ifdef FX1_VP1902
#include "fx1_vp1902_memory_map.h"
#include "fx1_registers.h"
#include "uart.h"

#define CSI_BASE        FX1_VP1902_CSI_BASE
#define IIC_BASE        FX1_VP1902_IIC_BASE
#define GPIO_BASE       FX1_VP1902_GPIO_BASE
#define XPHY_BASE       FX1_VP1902_XPHY_MON_BASE
#define CPU_HZ          FX1_VP1902_CLOCK_HZ

#define CSI_REG(n)      (CSI_BASE + NEON_FX1_MIPI_CSI2_##n##_OFFSET)
#define CSI_EXPECTED_VER 0x00010200u

/* AXI IIC register offsets (PG090, matching FX1_MIPI_ISP_UART/src/imx274_control.c) */
#define IIC_ISR         0x020u
#define IIC_SOFTR       0x040u
#define IIC_CR          0x100u
#define IIC_SR          0x104u
#define IIC_TX          0x108u
#define IIC_RX          0x10Cu
#define IIC_BUS_BUSY    0x04u
#define IIC_TX_FULL     0x10u
#define IIC_RX_EMPTY    0x40u
#define IIC_TX_EMPTY    0x80u
#define IIC_ERRORS      0x03u
#define IIC_BUS_NOT_BUSY 0x10u

/* IMX274 Mode 3 timing (1920x1080 RAW10 RGGB, 4 x 1.44 Gbps, ~30.03 fps) */
#define IMX274_HMAX     1080u
#define IMX274_VMAX     2220u
#define IMX274_SVR      0u

typedef struct {
    uint16_t reg;
    uint8_t  val;
    uint16_t delay_us;
} ImxSetting;

static bool g_iic_enabled = false;
static bool g_iic_need_reset = false;
static bool g_sensor_prepared = false;
static bool g_sensor_owned = false;
static bool g_tpg_active = false;

static inline void mmio_fence(void)
{
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}

static inline uint32_t mmio_rd(uint32_t addr)
{
    return *(volatile const uint32_t *)(uintptr_t)addr;
}

static inline void mmio_wr(uint32_t addr, uint32_t val)
{
    *(volatile uint32_t *)(uintptr_t)addr = val;
    mmio_fence();
}

static void delay_us(uint32_t us)
{
    const uint32_t ticks = us * (CPU_HZ / 1000000u);
    const uint32_t start = fx1_cycles();
    while ((uint32_t)(fx1_cycles() - start) < ticks) {
        if (fx1_vp1902_uart_service) fx1_vp1902_uart_service();
    }
}

static void delay_ms(uint32_t ms)
{
    for (uint32_t i = 0u; i < ms; ++i) {
        delay_us(1000u);
    }
}

/* ---- AXI IIC master helpers (exact PG090 sequence from FX1_MIPI_ISP_UART) ---- */
static bool iic_expired(uint32_t start)
{
    return (uint32_t)(fx1_cycles() - start) >= (CPU_HZ / 200u); /* 5 ms */
}

static int iic_wait_idle(void)
{
    const uint32_t start = fx1_cycles();
    do {
        if (!(mmio_rd(IIC_BASE + IIC_SR) & IIC_BUS_BUSY)) return 0;
    } while (!iic_expired(start));
    return -1;
}

static int iic_enable(void)
{
    if (iic_wait_idle() != 0) return -1;
    if (g_iic_need_reset) {
        mmio_wr(IIC_BASE + IIC_SOFTR, 0x0Au);
        g_iic_enabled = false;
        g_iic_need_reset = false;
    }
    if (!g_iic_enabled) {
        mmio_wr(IIC_BASE + IIC_CR, 1u);
        g_iic_enabled = true;
    }
    return 0;
}

static void iic_recover_bus(uint32_t last_isr)
{
    if ((last_isr & 1u) || (mmio_rd(IIC_BASE + IIC_CR) & 4u)) {
        mmio_wr(IIC_BASE + IIC_CR, mmio_rd(IIC_BASE + IIC_CR) & ~4u);
    }
    g_iic_need_reset = true;
    if (!(mmio_rd(IIC_BASE + IIC_SR) & IIC_BUS_BUSY)) {
        (void)iic_enable();
    }
}

static int iic_write_reg(uint16_t reg, uint8_t val)
{
    if (iic_enable() != 0) return -1;
    mmio_wr(IIC_BASE + IIC_ISR, mmio_rd(IIC_BASE + IIC_ISR) & (IIC_ERRORS | IIC_BUS_NOT_BUSY));
    const uint32_t words[4] = {0x134u, (uint32_t)(reg >> 8), (uint32_t)(reg & 0xFFu), 0x200u | (uint32_t)val};
    const uint32_t start = fx1_cycles();
    uint32_t isr = 0u;
    for (unsigned i = 0u; i < 4u; ++i) {
        for (;;) {
            isr = mmio_rd(IIC_BASE + IIC_ISR);
            const uint32_t sr = mmio_rd(IIC_BASE + IIC_SR);
            if (isr & IIC_ERRORS) { iic_recover_bus(isr); return -2; }
            if (!(sr & IIC_TX_FULL)) break;
            if (iic_expired(start)) { iic_recover_bus(isr); return -3; }
        }
        mmio_wr(IIC_BASE + IIC_TX, words[i]);
    }
    do {
        isr = mmio_rd(IIC_BASE + IIC_ISR);
        const uint32_t sr = mmio_rd(IIC_BASE + IIC_SR);
        if (isr & IIC_ERRORS) { iic_recover_bus(isr); return -2; }
        if ((isr & IIC_BUS_NOT_BUSY) && ((sr & (IIC_BUS_BUSY | IIC_TX_EMPTY)) == IIC_TX_EMPTY)) {
            return 0;
        }
    } while (!iic_expired(start));
    iic_recover_bus(isr);
    return -3;
}

static int iic_read_reg(uint16_t reg, uint8_t *out_val)
{
    if (!out_val) return -1;
    if (iic_enable() != 0) return -1;
    for (unsigned i = 0u; i < 16u && !(mmio_rd(IIC_BASE + IIC_SR) & IIC_RX_EMPTY); ++i) {
        (void)mmio_rd(IIC_BASE + IIC_RX);
    }
    if (!(mmio_rd(IIC_BASE + IIC_SR) & IIC_RX_EMPTY)) return -3;
    const uint32_t addr_words[3] = {0x134u, (uint32_t)(reg >> 8), 0x200u | (uint32_t)(reg & 0xFFu)};
    const uint32_t read_words[2] = {0x135u, 0x201u};
    uint8_t received = 0u;
    uint32_t isr = 0u;
    for (unsigned phase = 0u; phase < 2u; ++phase) {
        mmio_wr(IIC_BASE + IIC_ISR, mmio_rd(IIC_BASE + IIC_ISR) & (IIC_ERRORS | IIC_BUS_NOT_BUSY));
        const uint32_t start = fx1_cycles();
        const unsigned count = phase ? 2u : 3u;
        const uint32_t *words = phase ? read_words : addr_words;
        for (unsigned i = 0u; i < count; ++i) {
            for (;;) {
                isr = mmio_rd(IIC_BASE + IIC_ISR);
                const uint32_t sr = mmio_rd(IIC_BASE + IIC_SR);
                if (isr & IIC_ERRORS) { iic_recover_bus(isr); return -2; }
                if (!(sr & IIC_TX_FULL)) break;
                if (iic_expired(start)) { iic_recover_bus(isr); return -3; }
            }
            mmio_wr(IIC_BASE + IIC_TX, words[i]);
        }
        bool have_byte = false;
        for (;;) {
            isr = mmio_rd(IIC_BASE + IIC_ISR);
            const uint32_t sr = mmio_rd(IIC_BASE + IIC_SR);
            if (phase && !have_byte && !(sr & IIC_RX_EMPTY)) {
                received = (uint8_t)mmio_rd(IIC_BASE + IIC_RX);
                have_byte = true;
            }
            if ((isr & 1u) || ((isr & 2u) && !have_byte)) { iic_recover_bus(isr); return -2; }
            if ((!phase || have_byte) && (isr & IIC_BUS_NOT_BUSY) &&
                ((sr & (IIC_BUS_BUSY | IIC_TX_EMPTY)) == IIC_TX_EMPTY)) {
                break;
            }
            if (iic_expired(start)) { iic_recover_bus(isr); return -3; }
        }
    }
    *out_val = received;
    return 0;
}

static bool write_imx_table(const ImxSetting *tbl, size_t n)
{
    for (size_t i = 0u; i < n; ++i) {
        if (iic_write_reg(tbl[i].reg, tbl[i].val) != 0) return false;
        if (tbl[i].delay_us) delay_us(tbl[i].delay_us);
    }
    return true;
}

/* Exact Sony IMX274 Mode 3 table (1920x1080 RAW10 RGGB, 4 x 1.44 Gbps, from FX1_MIPI_ISP_UART) */
static const ImxSetting kInitSettings[] = {
    {0x3000,0x12,0}, {0x3120,0xF0,0}, {0x3121,0x00,0}, {0x3122,0x02,0},
    {0x3129,0x9C,0}, {0x312A,0x02,0}, {0x312D,0x02,0}, {0x310B,0x00,10000},
    {0x304C,0x00,0}, {0x304D,0x03,0}, {0x331C,0x1A,0}, {0x331D,0x00,0},
    {0x3502,0x02,0}, {0x3529,0x0E,0}, {0x352A,0x0E,0}, {0x352B,0x0E,0},
    {0x3538,0x0E,0}, {0x3539,0x0E,0}, {0x3553,0x00,0}, {0x357D,0x05,0},
    {0x357F,0x05,0}, {0x3581,0x04,0}, {0x3583,0x76,0}, {0x3587,0x01,0},
    {0x35BB,0x0E,0}, {0x35BC,0x0E,0}, {0x35BD,0x0E,0}, {0x35BE,0x0E,0},
    {0x35BF,0x0E,0}, {0x366E,0x00,0}, {0x366F,0x00,0}, {0x3670,0x00,0},
    {0x3671,0x00,0}, {0x3304,0x32,0}, {0x3305,0x00,0}, {0x3306,0x32,0},
    {0x3307,0x00,0}, {0x3590,0x32,0}, {0x3591,0x00,0}, {0x3686,0x32,0},
    {0x3687,0x00,0},
};

static const ImxSetting kResSettings[] = {
    {0x3004,0x02,0}, {0x3005,0x21,0}, {0x3006,0x00,0}, {0x3007,0xB1,0},
    {0x3008,0x00,0}, {0x300E,0x00,0}, {0x300F,0x00,0}, {0x301A,0x00,0},
    {0x3037,0x01,0}, {0x30DD,0x01,0}, {0x306B,0x05,0}, {0x30E2,0x02,0},
    {0x30F6,0x38,0}, {0x30F7,0x04,0}, {0x30F8,0xAC,0}, {0x30F9,0x08,0},
    {0x30FA,0x00,0}, {0x30EE,0x01,0}, {0x3130,0x40,0}, {0x3131,0x04,0},
    {0x3132,0x38,0}, {0x3133,0x04,0}, {0x3342,0x0A,0}, {0x3343,0x00,0},
    {0x3344,0x1A,0}, {0x3345,0x00,0}, {0x33A6,0x01,0}, {0x3528,0x0E,0},
    {0x3554,0x00,0}, {0x3555,0x01,0}, {0x3556,0x01,0}, {0x3557,0x01,0},
    {0x3558,0x01,0}, {0x3559,0x00,0}, {0x355A,0x00,0}, {0x35BA,0x0E,0},
    {0x366A,0x1B,0}, {0x366B,0x1A,0}, {0x366C,0x19,0}, {0x366D,0x17,0},
    {0x3A41,0x08,0}, {0x3038,0x00,0}, {0x3039,0x00,0}, {0x303A,0x00,0},
    {0x303B,0x0F,0}, {0x30DE,0x07,0}, {0x30DF,0x00,0}, {0x30E0,0x05,0},
    {0x30E1,0x00,0}, {0x300A,0x00,0}, {0x300B,0x00,0}, {0x300C,0x3E,0},
    {0x300D,0x19,0}, {0x3012,0x00,0}, {0x3045,0x32,0},
};

static const ImxSetting kStreamOn[] = {
    {0x3000,0x00,0},
    {0x303E,0x02,7000},
    {0x30F4,0x00,0},
};

static const ImxSetting kStreamOff[] = {
    {0x30F4,0x01,0},
    {0x3000,0x12,2000},
};

static bool imx274_prepare_noncont(void)
{
    g_sensor_prepared = false;
    g_sensor_owned = true;
    mmio_wr(GPIO_BASE, 7u); delay_ms(10u);
    mmio_wr(GPIO_BASE, 6u); delay_ms(10u);
    mmio_wr(GPIO_BASE, 7u); delay_ms(100u);
    if (!write_imx_table(kStreamOff, sizeof(kStreamOff) / sizeof(kStreamOff[0]))) return false;
    if (!write_imx_table(kInitSettings, sizeof(kInitSettings) / sizeof(kInitSettings[0]))) return false;
    if (!write_imx_table(kResSettings, sizeof(kResSettings) / sizeof(kResSettings[0]))) return false;
    const ImxSetting timing[] = {
        {0x30F6, (uint8_t)(IMX274_HMAX & 0xFFu), 0},
        {0x30F7, (uint8_t)(IMX274_HMAX >> 8), 0},
        {0x30F8, (uint8_t)(IMX274_VMAX & 0xFFu), 0},
        {0x30F9, (uint8_t)((IMX274_VMAX >> 8) & 0xFFu), 0},
        {0x30FA, (uint8_t)((IMX274_VMAX >> 16) & 0xFFu), 0},
        {0x300E, (uint8_t)(IMX274_SVR & 0xFFu), 0},
        {0x300F, (uint8_t)(IMX274_SVR >> 8), 0},
        {0x3A43, 0x01u, 0}, /* Phase 1: Non-continuous clock so frame gaps supply LP-11 for T_INIT */
    };
    if (!write_imx_table(timing, sizeof(timing) / sizeof(timing[0]))) return false;
    if (!write_imx_table(kStreamOff, sizeof(kStreamOff) / sizeof(kStreamOff[0]))) return false;
    g_sensor_prepared = true;
    return true;
}

static bool csi_confirm_link(uint32_t timeout_ms)
{
    const uint32_t ticks = timeout_ms * (CPU_HZ / 1000u);
    const uint32_t start = fx1_cycles();
    do {
        const uint32_t phy = mmio_rd(CSI_REG(PHY_STATUS));
        const uint32_t proto = mmio_rd(CSI_REG(PROTOCOL_CONFIG));
        const bool init_done = (phy & NEON_FX1_MIPI_CSI2_PHY_STATUS_INIT_DONE_MASK) != 0u;
        const bool hs_clk = (phy & NEON_FX1_MIPI_CSI2_PHY_STATUS_CL_RXCLKACTIVEHS_MASK) != 0u;
        const uint32_t lanes = (proto & NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_MASK) >>
                               NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT;
        if (init_done && hs_clk && lanes == 3u) return true;
        if (fx1_vp1902_uart_service) fx1_vp1902_uart_service();
    } while ((uint32_t)(fx1_cycles() - start) < ticks);
    return false;
}

bool vp1902_csi_is_present(void)
{
    return mmio_rd(CSI_REG(IP_VERSION)) == CSI_EXPECTED_VER;
}

void vp1902_csi_get_status(Vp1902MipiCsiStatus *st)
{
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->ip_version = mmio_rd(CSI_REG(IP_VERSION));
    st->ftel_csi_present = (st->ip_version == CSI_EXPECTED_VER);
    st->tpg_active = g_tpg_active;
    st->sensor_owned = g_sensor_owned;
    if (!st->ftel_csi_present) return;
    st->core_config = mmio_rd(CSI_REG(CORE_CONFIG));
    st->core_status = mmio_rd(CSI_REG(CORE_STATUS));
    st->protocol_config = mmio_rd(CSI_REG(PROTOCOL_CONFIG));
    st->phy_config = mmio_rd(CSI_REG(PHY_CONFIG));
    st->phy_status = mmio_rd(CSI_REG(PHY_STATUS));
    st->lane_status = mmio_rd(CSI_REG(LANE_STATUS));
    st->lane_align_status = mmio_rd(CSI_REG(LANE_ALIGN_STATUS));
    st->stream_config = mmio_rd(CSI_REG(STREAM_CONFIG));
    st->tpg_control = mmio_rd(CSI_REG(TPG_CONTROL));
    st->frame_count = mmio_rd(CSI_REG(FRAME_COUNT));
    st->packet_count = mmio_rd(CSI_REG(PACKET_COUNT));
    st->frame_drop_count = mmio_rd(CSI_REG(FRAME_DROP_COUNT));
    st->ecc_error_count = mmio_rd(CSI_REG(ECC_ERROR_COUNT));
    st->crc_error_count = mmio_rd(CSI_REG(CRC_ERROR_COUNT));
    st->lane_abort_count = mmio_rd(CSI_REG(LANE_ABORT_COUNT));
    st->irq_status = mmio_rd(CSI_REG(IRQ_STATUS));
    st->xphy_status = mmio_rd(XPHY_BASE + 0x0Cu);
    st->xphy_dly_out01 = mmio_rd(XPHY_BASE + 0x24u);
    st->xphy_dly_out23 = mmio_rd(XPHY_BASE + 0x28u);
}

bool vp1902_csi_check_alive(uint32_t max_window_ms, uint32_t *out_delta)
{
    if (out_delta) *out_delta = 0u;
    if (!vp1902_csi_is_present()) return false;
    const uint32_t core = mmio_rd(CSI_REG(CORE_CONFIG));
    const uint32_t stream = mmio_rd(CSI_REG(STREAM_CONFIG));
    if (!(core & NEON_FX1_MIPI_CSI2_CORE_CONFIG_CORE_ENABLE_MASK) ||
        !(stream & NEON_FX1_MIPI_CSI2_STREAM_CONFIG_AXIS_ENABLE_MASK)) {
        return false;
    }
    const uint32_t win_ms = max_window_ms ? max_window_ms : 1000u;
    const uint32_t ticks = win_ms * (CPU_HZ / 1000u);
    const uint32_t f0 = mmio_rd(CSI_REG(FRAME_COUNT));
    const uint32_t d0 = mmio_rd(CSI_REG(FRAME_DROP_COUNT));
    const uint32_t a0 = mmio_rd(CSI_REG(LANE_ABORT_COUNT));
    const uint32_t start = fx1_cycles();
    uint32_t delta = 0u, drops = 0u, aborts = 0u;
    do {
        if (fx1_vp1902_uart_service) fx1_vp1902_uart_service();
        delta = mmio_rd(CSI_REG(FRAME_COUNT)) - f0;
        drops = mmio_rd(CSI_REG(FRAME_DROP_COUNT)) - d0;
        aborts = mmio_rd(CSI_REG(LANE_ABORT_COUNT)) - a0;
        if (aborts != 0u) break;
        if (delta >= 2u && drops < delta) break;
    } while ((uint32_t)(fx1_cycles() - start) < ticks);
    if (out_delta) *out_delta = delta;
    return (delta > 0u) && (drops < delta) && (aborts == 0u);
}

int vp1902_csi_recover_phase1_ex(bool apply_board_taps)
{
    if (!vp1902_csi_is_present()) return -1;
    g_tpg_active = false;

    if (!imx274_prepare_noncont()) return -2;

    /* Phase 1 RX reset: digital D-PHY reset ONLY (PHY_CONFIG=0x02), never CORE_CONFIG.SOFT_RESET
     * and never touch XPHY PLL/calibration. Matches FX1_MIPI_ISP_UART/src/mipi_link.c. */
    mmio_wr(CSI_REG(GLOBAL_IRQ_ENABLE), 0u);
    mmio_wr(CSI_REG(IRQ_ENABLE), 0u);
    mmio_wr(CSI_REG(CORE_CONFIG), 0u);
    mmio_wr(CSI_REG(STREAM_CONFIG), 0u);
    mmio_wr(CSI_REG(TPG_CONTROL), 0u);
    mmio_wr(CSI_REG(PHY_CONFIG), 0x02u);
    delay_ms(10u);

    const uint32_t rstart = fx1_cycles();
    while (mmio_rd(CSI_REG(CORE_STATUS)) & NEON_FX1_MIPI_CSI2_CORE_STATUS_RESET_IN_PROGRESS_MASK) {
        if ((uint32_t)(fx1_cycles() - rstart) >= CPU_HZ) return -3;
    }

    mmio_wr(CSI_REG(TPG_CONTROL), 0u);
    mmio_wr(CSI_REG(DMA_CONTROL), 0x10u);
    mmio_wr(CSI_REG(PROTOCOL_CONFIG), 3u); /* 4 lanes */
    mmio_wr(CSI_REG(METADATA_DT_CONFIG), 0x12u);
    mmio_wr(CSI_REG(EXPECTED_RESOLUTION), (1080u << 16) | 1920u);
    mmio_wr(CSI_REG(METADATA_RECORD_ID), 0u);
    mmio_wr(CSI_REG(STREAM_CONFIG), 3u);   /* AXIS enable + RAW10 unpacked16 */
    mmio_wr(CSI_REG(CORE_CONFIG), 1u);     /* core enable */
    mmio_wr(CSI_REG(PHY_CONFIG), 0x7Du);   /* enable clk + 4 data lanes */
    mmio_wr(CSI_REG(IRQ_STATUS), 0x00FFFFFFu);

    /* Optionally reload board-calibrated XPHY data delay taps (with 10 us commit guard).
     * On a re-routed PDI, passing apply_board_taps=false preserves the PDI's own default taps. */
    if (apply_board_taps) {
        mmio_wr(XPHY_BASE + 0x18u, 0x80BC812Cu);
        mmio_wr(XPHY_BASE + 0x1Cu, 0x80E08104u);
        delay_us(10u);
    }
    delay_ms(2u);

    /* Start IMX274 in Non-Continuous Clock mode so LP-11 gaps complete D-PHY T_INIT. */
    if (!write_imx_table(kStreamOn, sizeof(kStreamOn) / sizeof(kStreamOn[0]))) {
        (void)write_imx_table(kStreamOff, sizeof(kStreamOff) / sizeof(kStreamOff[0]));
        return -4;
    }
    if (!csi_confirm_link(2000u)) {
        (void)write_imx_table(kStreamOff, sizeof(kStreamOff) / sizeof(kStreamOff[0]));
        return -5;
    }

    /* Warm switch to Continuous Clock without resetting CSI/PHY (leaves sensor in standby). */
    g_sensor_prepared = false;
    if (iic_write_reg(0x3000u, 0x12u) != 0) return -6;
    delay_ms(100u);
    uint8_t rb = 0xFFu;
    if (iic_write_reg(0x3A43u, 0x00u) != 0 || iic_read_reg(0x3A43u, &rb) != 0 || rb != 0u) {
        return -7;
    }
    g_sensor_prepared = true;
    mmio_wr(CSI_REG(IRQ_STATUS), 0x00FFFFFFu);
    return 0;
}

int vp1902_csi_recover_phase1(void)
{
    return vp1902_csi_recover_phase1_ex(true);
}

int vp1902_csi_set_exposure(uint16_t shr, uint16_t pgc, uint8_t dgain)
{
    if (shr < 8u || shr > (IMX274_VMAX - 4u) || pgc > 1957u || dgain > 2u) return -1;
    const ImxSetting exp_seq[7] = {
        {0x302Du, 1u, 0},
        {0x300Cu, (uint8_t)(shr & 0xFFu), 0},
        {0x300Du, (uint8_t)(shr >> 8), 0},
        {0x300Au, (uint8_t)(pgc & 0xFFu), 0},
        {0x300Bu, (uint8_t)((pgc >> 8) & 7u), 0},
        {0x3012u, dgain, 0},
        {0x302Du, 0u, 0},
    };
    return write_imx_table(exp_seq, 7u) ? 0 : -2;
}

int vp1902_csi_recover_phase2(void)
{
    if (!vp1902_csi_is_present() || !g_sensor_prepared) return -1;

    /* Replace XML default SHR=6462 (> VMAX=2220) with well-exposed indoor defaults:
     * SHR=600 -> 1620 lines (~24 ms), PGC=1024 (~2.0x analog gain), DGAIN=0. */
    (void)vp1902_csi_set_exposure(600u, 1024u, 0u);

    if (!write_imx_table(kStreamOn, sizeof(kStreamOn) / sizeof(kStreamOn[0]))) return -2;
    if (!csi_confirm_link(2000u)) {
        (void)write_imx_table(kStreamOff, sizeof(kStreamOff) / sizeof(kStreamOff[0]));
        return -3;
    }
    mmio_wr(CSI_REG(IRQ_STATUS), 0x00FFFFFFu);
    uint32_t delta = 0u;
    if (!vp1902_csi_check_alive(1000u, &delta)) {
        return -4;
    }
    return 0;
}

int vp1902_csi_set_tpg(bool enable)
{
    if (!vp1902_csi_is_present()) return -1;
    if (enable) {
        /* Stop physical sensor first if owned so source switch sees no in-flight sensor frame. */
        if (g_sensor_owned) {
            (void)write_imx_table(kStreamOff, sizeof(kStreamOff) / sizeof(kStreamOff[0]));
        }
        mmio_wr(CSI_REG(GLOBAL_IRQ_ENABLE), 0u);
        mmio_wr(CSI_REG(IRQ_ENABLE), 0u);
        mmio_wr(CSI_REG(CORE_CONFIG), 0u);
        mmio_wr(CSI_REG(TPG_CONTROL), 0u);
        mmio_wr(CSI_REG(DMA_CONTROL), 0x10u);
        mmio_wr(CSI_REG(PROTOCOL_CONFIG), 3u); /* 4 lanes, vc_exposure_map = 0 */
        mmio_wr(CSI_REG(METADATA_DT_CONFIG), 0x12u);
        mmio_wr(CSI_REG(EXPECTED_RESOLUTION), (1080u << 16) | 1920u);
        mmio_wr(CSI_REG(METADATA_RECORD_ID), 0u);
        mmio_wr(CSI_REG(STREAM_CONFIG), 3u);   /* AXIS enable + RAW10 unpacked16 */
        mmio_wr(CSI_REG(TPG_RESOLUTION), (1080u << 16) | 1920u);
        mmio_wr(CSI_REG(TPG_BLANKING), (45u << 16) | 200u); /* vblank=45, hblank=200 */
        /* RAW10 (pixel_format=1), RGGB (cfa_order=0), vertical bars (pattern=0) */
        const uint32_t tpg_base =
            (1u << NEON_FX1_MIPI_CSI2_TPG_CONTROL_TPG_PIXEL_FORMAT_SHIFT);
        mmio_wr(CSI_REG(TPG_CONTROL), tpg_base);
        mmio_wr(CSI_REG(CORE_CONFIG), 1u);
        mmio_wr(CSI_REG(IRQ_STATUS), 0x00FFFFFFu);
        mmio_wr(CSI_REG(TPG_CONTROL), tpg_base | NEON_FX1_MIPI_CSI2_TPG_CONTROL_TPG_ENABLE_MASK);

        const uint32_t start = fx1_cycles();
        bool switched = false;
        while ((uint32_t)(fx1_cycles() - start) < CPU_HZ) {
            const uint32_t cs = mmio_rd(CSI_REG(CORE_STATUS));
            if ((cs & NEON_FX1_MIPI_CSI2_CORE_STATUS_ACTIVE_SRC_MASK) &&
                !(cs & NEON_FX1_MIPI_CSI2_CORE_STATUS_SRC_SWITCH_PENDING_MASK)) {
                switched = true;
                break;
            }
            if (fx1_vp1902_uart_service) fx1_vp1902_uart_service();
        }
        if (!switched) return -2;
        g_tpg_active = true;
        return 0;
    } else {
        mmio_wr(CSI_REG(TPG_CONTROL), 0u);
        mmio_wr(CSI_REG(CORE_CONFIG), 0u);
        g_tpg_active = false;
        return 0;
    }
}

void vp1902_csi_cleanup_on_exit(void)
{
    if (!vp1902_csi_is_present()) return;
    if (g_tpg_active) {
        (void)vp1902_csi_set_tpg(false);
    }
    if (g_sensor_owned) {
        (void)write_imx_table(kStreamOff, sizeof(kStreamOff) / sizeof(kStreamOff[0]));
        mmio_wr(CSI_REG(CORE_CONFIG), 0u);
        mmio_wr(CSI_REG(STREAM_CONFIG), 2u);
        g_sensor_owned = false;
        g_sensor_prepared = false;
    }
}

#else
bool vp1902_csi_is_present(void) { return false; }
void vp1902_csi_get_status(Vp1902MipiCsiStatus *st) { if (st) memset(st, 0, sizeof(*st)); }
bool vp1902_csi_check_alive(uint32_t window_ms, uint32_t *out_delta) { (void)window_ms; if (out_delta) *out_delta = 0u; return false; }
int vp1902_csi_recover_phase1_ex(bool apply_board_taps) { (void)apply_board_taps; return -1; }
int vp1902_csi_recover_phase1(void) { return -1; }
int vp1902_csi_recover_phase2(void) { return -1; }
int vp1902_csi_set_tpg(bool enable) { (void)enable; return -1; }
int vp1902_csi_set_exposure(uint16_t shr, uint16_t pgc, uint8_t dgain) { (void)shr; (void)pgc; (void)dgain; return -1; }
void vp1902_csi_cleanup_on_exit(void) {}
#endif
