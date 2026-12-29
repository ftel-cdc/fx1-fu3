/* Host stand-ins for neon_npu_yolo_port.c's waiting functions; the counts show that every DFC job took the interrupt
 * path. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned arms, waits, asked;

extern "C" {
void neon_npu_wait_start(void) {
    asked = 0u;
}
int neon_npu_wait_more(void) {
    return ++asked < 1000000u;
}
uint32_t neon_npu_dfc_arm(void) {
    ++arms;
    return 1u;
}
void neon_npu_dfc_wait(void) {
    ++waits;
}
}

static void report(void) {
    printf("%s DFC interrupt path: %u jobs armed, %u waits\n", arms == waits && arms != 0u ? "PASS" : "FAIL", arms, waits);
}

static const int registered = atexit(report);
