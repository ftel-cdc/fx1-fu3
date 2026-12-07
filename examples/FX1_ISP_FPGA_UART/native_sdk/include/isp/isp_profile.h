#ifndef ISP_PROFILE_H
#define ISP_PROFILE_H

#include "isp_hal.h"

typedef enum {
    ISP_PROFILE_IDLE, ISP_PROFILE_PROGRAMMING, ISP_PROFILE_SEALED,
    ISP_PROFILE_PENDING, ISP_PROFILE_APPLIED, ISP_PROFILE_FAILED,
    ISP_PROFILE_CANCELLED
} isp_profile_state_t;

typedef struct {
    isp_profile_state_t state;
    uint32_t bank, profile_id, target_frame, active_frame;
    uint32_t hardware_status, hardware_error;
    uint8_t exact;
} isp_profile_transaction_t;

typedef struct {
    isp_hal_ops_t hal;
    uintptr_t csr_base;
    isp_profile_transaction_t transaction;
} isp_profile_manager_t;

/* All calls and the program callback belong to the same serialized ISP worker.
 * The callback writes the selected bank's complete parameters and required
 * tables, verifies readback, then confirms tables through the hardware ports.
 * INIT does not copy resident EE or live loaders. The callback must not change
 * TUNE_BANK/MODE or issue SEAL/APPLY. SEAL remains the hardware validator. */
typedef isp_status_t (*isp_profile_program_fn)(void *user, uint32_t bank);

isp_status_t isp_profile_manager_init(isp_profile_manager_t *manager,
    const isp_hal_ops_t *hal, uintptr_t csr_base);
/* Caller must stop and drain capture and release statistics leases first.
 * Hardware rejects a mode change which violates any remaining ownership. */
isp_status_t isp_profile_set_mode(isp_profile_manager_t *manager, uint8_t enabled);
/* Select a hardware-free bank, INIT, program, SEAL, APPLY. ISP_OK means queued,
 * never applied. EXACT targets ISP ingress sequence, not sensor frame number.
 * Sticky TUNE_ERROR must be inspected/acknowledged by the worker before retry. */
isp_status_t isp_profile_submit(isp_profile_manager_t *manager,
    uint32_t profile_id, uint32_t target_ingress_frame, uint8_t exact,
    isp_profile_program_fn program, void *user);
/* EAGAIN while pending. ISP_OK only after ACTIVE_VALID/BANK/ID/FRAME confirm
 * this activation. Per-frame output metadata is still required for attribution.
 * Sensor exposure/gain confirmation is a separate scheduling obligation. */
isp_status_t isp_profile_poll(isp_profile_manager_t *manager,
    isp_profile_transaction_t *transaction);
isp_status_t isp_profile_cancel(isp_profile_manager_t *manager);
/* UNSEAL only an inactive, nonpending, unreferenced bank. */
isp_status_t isp_profile_release(isp_profile_manager_t *manager, uint32_t bank);

#endif
