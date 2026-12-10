/* SPDX-License-Identifier: Apache-2.0
 *
 * On-VP self-test for the FX1 RDU / VLU / VPU behavioural models.
 * Built into the firmware only when HWSIM_SELFTEST=1.
 */
#ifndef FX1_HWSIM_SELFTEST_H
#define FX1_HWSIM_SELFTEST_H

#ifdef __cplusplus
extern "C" {
#endif

/* Runs every check and prints "[HWSIM] ..." lines over UART.
 * Returns the number of failures; 0 means PASS. */
int fx1_hwsim_selftest(void);

#ifdef __cplusplus
}
#endif
#endif /* FX1_HWSIM_SELFTEST_H */
