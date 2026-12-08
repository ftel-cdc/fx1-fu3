#include <string.h>
#include "isp/isp_profile.h"
#include "isp/ftel_isp_v1_regs.h"

static uint32_t read_reg(const isp_profile_manager_t *m, uint32_t reg)
{ return m->hal.read32(m->hal.user, m->csr_base + reg); }
static void write_reg(isp_profile_manager_t *m, uint32_t reg, uint32_t value)
{ m->hal.write32(m->hal.user, m->csr_base + reg, value); }
static int valid(const isp_profile_manager_t *m)
{ return m && m->hal.read32 && m->hal.write32; }
static isp_status_t snapshot(isp_profile_manager_t *m)
{
    m->transaction.hardware_status = read_reg(m, ISP_FTEL_V1_REG_TUNE_STATUS);
    m->transaction.hardware_error = read_reg(m, ISP_FTEL_V1_REG_TUNE_ERROR);
    return m->transaction.hardware_error ? ISP_EIO : ISP_OK;
}

isp_status_t isp_profile_manager_init(isp_profile_manager_t *m,
    const isp_hal_ops_t *hal, uintptr_t base)
{
    if (!m || !hal || !hal->read32 || !hal->write32 || (base & 3u) ||
        base > UINTPTR_MAX - (ISP_FTEL_V1_CSR_APERTURE_BYTES - 1u)) return ISP_EINVAL;
    memset(m, 0, sizeof(*m));
    m->hal = *hal; m->csr_base = base;
    if (read_reg(m, ISP_FTEL_V1_REG_COMMON_VER_ID) != ISP_FTEL_V1_CSR_VERSION_ID ||
        read_reg(m, ISP_FTEL_V1_REG_COMMON_VER_DATE) != ISP_FTEL_V1_CSR_VERSION_DATE ||
        read_reg(m, ISP_FTEL_V1_REG_TUNE_ID) != ISP_FTEL_V1_REG_TUNE_ID_RESET ||
        read_reg(m, ISP_FTEL_V1_REG_TUNE_REV) != ISP_FTEL_V1_TUNE_REVISION ||
        !(read_reg(m, ISP_FTEL_V1_REG_TUNE_CAPS) & 1u)) {
        memset(m, 0, sizeof(*m));
        return ISP_EIO;
    }
    return ISP_OK;
}

isp_status_t isp_profile_set_mode(isp_profile_manager_t *m, uint8_t enabled)
{
    if (!valid(m) || enabled > 1u) return ISP_EINVAL;
    if (read_reg(m, ISP_FTEL_V1_REG_COMMON_STATUS) & 1u ||
        read_reg(m, ISP_FTEL_V1_REG_DMA_STAT) & 3u ||
        read_reg(m, ISP_FTEL_V1_REG_DMA_CTRL) & 3u ||
        read_reg(m, ISP_FTEL_V1_REG_COMMON_RECOVERY_STATUS) & 1u ||
        m->transaction.state == ISP_PROFILE_PENDING ||
        m->transaction.state == ISP_PROFILE_PROGRAMMING) return ISP_EBUSY;
    if (snapshot(m) != ISP_OK) return ISP_EIO;
    write_reg(m, ISP_FTEL_V1_REG_TUNE_MODE, enabled);
    if (snapshot(m) != ISP_OK ||
        (read_reg(m, ISP_FTEL_V1_REG_TUNE_MODE) & 1u) != enabled) return ISP_EIO;
    memset(&m->transaction, 0, sizeof(m->transaction));
    return ISP_OK;
}

isp_status_t isp_profile_submit(isp_profile_manager_t *m,
    uint32_t id, uint32_t target, uint8_t exact,
    isp_profile_program_fn program, void *user)
{
    isp_status_t result;
    uint32_t status, bank;
    if (!valid(m) || !program || exact > 1u) return ISP_EINVAL;
    if (!(read_reg(m, ISP_FTEL_V1_REG_TUNE_MODE) & 1u)) return ISP_ESTATE;
    if (m->transaction.state == ISP_PROFILE_PENDING ||
        m->transaction.state == ISP_PROFILE_PROGRAMMING ||
        read_reg(m, ISP_FTEL_V1_REG_COMMON_RECOVERY_STATUS) & 1u) return ISP_EBUSY;
    if (snapshot(m) != ISP_OK) return ISP_EIO;
    status = m->transaction.hardware_status;
    if (status & 4u) return ISP_EBUSY;
    if (!(status & (1u << 3))) bank = 0u;
    else if (!(status & (1u << 4))) bank = 1u;
    else return ISP_EBUSY;
    memset(&m->transaction, 0, sizeof(m->transaction));
    m->transaction.bank = bank; m->transaction.profile_id = id;
    m->transaction.target_frame = target; m->transaction.exact = exact;
    m->transaction.state = ISP_PROFILE_PROGRAMMING;
    write_reg(m, ISP_FTEL_V1_REG_TUNE_BANK, bank);
    write_reg(m, ISP_FTEL_V1_REG_TUNE_CMD, 1u); /* INIT, one command per write. */
    if (snapshot(m) != ISP_OK) goto failed;
    write_reg(m, ISP_FTEL_V1_REG_TUNE_PROFILE_ID, id);
    result = program(user, bank);
    if (result != ISP_OK) {
        snapshot(m);
        m->transaction.state = ISP_PROFILE_FAILED;
        return result;
    }
    if (snapshot(m) != ISP_OK) goto failed;
    if (read_reg(m, ISP_FTEL_V1_REG_TUNE_BANK) != bank ||
        read_reg(m, ISP_FTEL_V1_REG_TUNE_PROFILE_ID) != id) goto failed;
    write_reg(m, ISP_FTEL_V1_REG_TUNE_CMD, 2u); /* SEAL */
    if (snapshot(m) != ISP_OK ||
        !(m->transaction.hardware_status & (1u << (5u + bank)))) goto failed;
    m->transaction.state = ISP_PROFILE_SEALED;
    write_reg(m, ISP_FTEL_V1_REG_TUNE_APPLY_FRAME, target);
    write_reg(m, ISP_FTEL_V1_REG_TUNE_CMD, 4u | (exact ? 256u : 0u));
    if (snapshot(m) != ISP_OK) goto failed;
    /* Ingress can accept the transaction before this read; poll validates
     * either pending or the resulting activation, never assumes a delay. */
    m->transaction.state = ISP_PROFILE_PENDING;
    return ISP_OK;
failed:
    m->transaction.state = ISP_PROFILE_FAILED;
    return ISP_EIO;
}

isp_status_t isp_profile_poll(isp_profile_manager_t *m, isp_profile_transaction_t *out)
{
    uint32_t status, active_id, active_frame;
    isp_status_t result;
    if (!valid(m) || !out) return ISP_EINVAL;
    if (m->transaction.state != ISP_PROFILE_PENDING &&
        m->transaction.state != ISP_PROFILE_APPLIED) return ISP_ESTATE;
    result = snapshot(m);
    status = m->transaction.hardware_status;
    if (result != ISP_OK) goto failed;
    if (status & 4u) {
        *out = m->transaction;
        return ISP_EAGAIN;
    }
    active_id = read_reg(m, ISP_FTEL_V1_REG_TUNE_ACTIVE_ID);
    active_frame = read_reg(m, ISP_FTEL_V1_REG_TUNE_ACTIVE_FRAME);
    if (!(status & 2u) || (status & 1u) != m->transaction.bank ||
        active_id != m->transaction.profile_id ||
        (m->transaction.exact && active_frame != m->transaction.target_frame)) goto failed;
    /* Status is live. Recheck to avoid publishing across a recovery/activation. */
    if (read_reg(m, ISP_FTEL_V1_REG_TUNE_STATUS) != status) {
        *out = m->transaction;
        return ISP_EAGAIN;
    }
    m->transaction.state = ISP_PROFILE_APPLIED;
    m->transaction.active_frame = active_frame;
    *out = m->transaction;
    return ISP_OK;
failed:
    m->transaction.state = ISP_PROFILE_FAILED;
    *out = m->transaction;
    return ISP_EIO;
}

isp_status_t isp_profile_cancel(isp_profile_manager_t *m)
{
    if (!valid(m)) return ISP_EINVAL;
    if (m->transaction.state != ISP_PROFILE_PENDING) return ISP_ESTATE;
    /* First observe whether ingress already activated: CANCEL cannot undo it. */
    if (!(read_reg(m, ISP_FTEL_V1_REG_TUNE_STATUS) & 4u)) return ISP_EBUSY;
    write_reg(m, ISP_FTEL_V1_REG_TUNE_CMD, 8u);
    if (snapshot(m) != ISP_OK || (m->transaction.hardware_status & 4u)) return ISP_EIO;
    /* A simultaneous SOF can win the cancel; the caller must poll activation. */
    if ((m->transaction.hardware_status & 2u) &&
        (m->transaction.hardware_status & 1u) == m->transaction.bank &&
        read_reg(m, ISP_FTEL_V1_REG_TUNE_ACTIVE_ID) == m->transaction.profile_id)
        return ISP_EBUSY;
    m->transaction.state = ISP_PROFILE_CANCELLED;
    return ISP_OK;
}

isp_status_t isp_profile_release(isp_profile_manager_t *m, uint32_t bank)
{
    uint32_t status;
    if (!valid(m) || bank > 1u) return ISP_EINVAL;
    if (!(read_reg(m, ISP_FTEL_V1_REG_TUNE_MODE) & 1u)) return ISP_ESTATE;
    if (snapshot(m) != ISP_OK) return ISP_EIO;
    status = m->transaction.hardware_status;
    if (((status & 2u) && (status & 1u) == bank) ||
        (status & (1u << (7u + bank))) || (status & (1u << (9u + bank))))
        return ISP_EBUSY;
    write_reg(m, ISP_FTEL_V1_REG_TUNE_BANK, bank);
    write_reg(m, ISP_FTEL_V1_REG_TUNE_CMD, 16u); /* UNSEAL */
    if (snapshot(m) != ISP_OK ||
        (m->transaction.hardware_status & (1u << (3u + bank)))) return ISP_EIO;
    return ISP_OK;
}
