/*
 * FreeRTOS platform smoke on the FX1 FPGA image (target FX1_FPGA).
 *
 * Tick: FU3 timer on MTIP; external interrupts: FU3 PLIC on MEIP. The only
 * wired PLIC source is the Ethernet MAC (ID 6); its ETH_INT_INJ register
 * ("for driver bring-up and test") raises the MAC interrupt without traffic,
 * so it plays the role of the VP's sim-control test line. Ends by returning
 * the verdict to the UART monitor.
 */
#include "neon_freertos_fx1.h"
#include "neon_freertos_target.h"
#include "task.h"

#define ETH_INT_EN_OFF 0x0014u
#define ETH_INT_INJ_OFF 0x0018u
#define ETH_INT_STATUS_OFF 0x001Cu
#define ETH_INT_TX_DONE 0x1u

static volatile uint32_t data_marker = 0x13579bdf;
static volatile uint32_t bss_marker;
static uint32_t checks;
static TaskHandle_t monitor_handle, irq_task_handle;
static volatile uint32_t irq_count, irq_wakes, irq_status_seen;
static volatile uint32_t worker_passes[2], worker_live[2], overlap_seen[2];
volatile uint32_t fx1_smoke_ticks;

extern uint8_t __bss_start[], __bss_end[], __stack_base[], __stack_end[];
extern void freertos_risc_v_trap_handler(void);
extern uint32_t fx1_smoke_int_probe(uint32_t pattern, volatile uint32_t *ticks, uint32_t wait_ticks);

void vApplicationTickHook(void)
{
    ++fx1_smoke_ticks;
}

static void check(int ok, const char *name)
{
    ++checks;
    fx1_puts(ok ? "[FX1_FPGA] PASS " : "[FX1_FPGA] FAIL ");
    fx1_putdec(checks);
    fx1_puts(" ");
    fx1_puts(name);
    fx1_putc('\n');
    if (!ok) fx1_fail(0xf400u + checks);
}

static uint32_t csr_mstatus(void)
{
    uint32_t value;
    __asm__ volatile("csrr %0, mstatus" : "=r"(value));
    return value;
}

static void eth_inject(uint32_t on)
{
    fx1_write32(FX1_ETH_CSR_BASE + ETH_INT_INJ_OFF, on ? ETH_INT_TX_DONE : 0u);
    (void)fx1_read32(FX1_ETH_CSR_BASE + ETH_INT_INJ_OFF);
}

static BaseType_t test_irq(void *user)
{
    BaseType_t woken = pdFALSE;
    irq_status_seen = fx1_read32(FX1_ETH_CSR_BASE + ETH_INT_STATUS_OFF);
    /* Level line: clear the cause at the MAC before the PLIC completion. */
    eth_inject(0);
    ++irq_count;
    vTaskNotifyGiveFromISR((TaskHandle_t)user, &woken);
    return woken;
}

static void irq_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        ++irq_wakes;
        xTaskNotifyGive(monitor_handle);
    }
}

static void worker_task(void *arg)
{
    uint32_t id = (uint32_t)(uintptr_t)arg;
    uint32_t pattern = id == 0 ? 0x10000000u : 0x20000000u;
    for (uint32_t round = 0; round < 8; ++round) {
        worker_live[id] = 1;
        if (worker_live[id ^ 1u]) overlap_seen[id] = 1;
        /* No yield and no OS call inside: only the tick can preempt. */
        uint32_t error = fx1_smoke_int_probe(pattern + round * 64u, &fx1_smoke_ticks, 4);
        worker_live[id] = 0;
        if (error) {
            fx1_log_hex("worker", id);
            fx1_log_hex("bad register (1..21)", error);
            fx1_fail(0xf500u + error);
        }
        ++worker_passes[id];
    }
    vTaskSuspend(NULL);
    fx1_fail(0xf501);
}

static void monitor_task(void *arg)
{
    (void)arg;
    check(worker_passes[0] == 8 && worker_passes[1] == 8, "s0..s11, a3..a7, t3..t6 preserved in both tasks");
    check(overlap_seen[0] && overlap_seen[1], "equal-priority tasks preempt without yielding");
    check(fx1_smoke_ticks >= 32, "FU3 timer tick hook executed");
    check((csr_mstatus() & FX1_MSTATUS_MIE) != 0, "MIE enabled in task context");

    uint32_t outer = SDK_IRQ_EnterCritical();
    uint32_t inner = SDK_IRQ_EnterCritical();
    int masked = (csr_mstatus() & FX1_MSTATUS_MIE) == 0;
    SDK_IRQ_ExitCritical(inner);
    int still_masked = (csr_mstatus() & FX1_MSTATUS_MIE) == 0;
    SDK_IRQ_ExitCritical(outer);
    check(masked && still_masked && (csr_mstatus() & FX1_MSTATUS_MIE), "nested SDK critical section restores MIE");

    TickType_t before_tick = xTaskGetTickCount();
    uint64_t before_time = fx1_mtime();
    vTaskDelay(pdMS_TO_TICKS(10));
    uint64_t elapsed = fx1_mtime() - before_time;
    TickType_t elapsed_ticks = xTaskGetTickCount() - before_tick;
    fx1_log_hex("mcycle delta for delay(10 ms)", (uint32_t)elapsed);
    check(elapsed_ticks >= 10 && elapsed >= FX1_MTIME_HZ * 9u / 1000u && elapsed < FX1_MTIME_HZ * 12u / 1000u,
          "tick 1 kHz (FU3 timer) and vTaskDelay against mcycle");

    before_tick = xTaskGetTickCount();
    before_time = fx1_mtime();
    vTaskDelay(pdMS_TO_TICKS(1000));
    elapsed = fx1_mtime() - before_time;
    elapsed_ticks = xTaskGetTickCount() - before_tick;
    fx1_log_hex("ticks in delay(1000 ms)", (uint32_t)elapsed_ticks);
    fx1_log_hex("mcycle delta for delay(1000 ms)", (uint32_t)elapsed);
    check(elapsed_ticks >= 1000 && elapsed_ticks <= 1001 && elapsed >= (FX1_MTIME_HZ / 1000u) * 999u &&
              elapsed <= (FX1_MTIME_HZ / 1000u) * 1002u,
          "1000 ticks = 1 s of mcycle (no lost or double tick)");

    const uint32_t source = FX1_IRQ_ETH;
    check(NEON_FX1_IRQ_Register(0, 1, test_irq, irq_task_handle) == pdFAIL &&
              NEON_FX1_IRQ_Register(source, 0, test_irq, irq_task_handle) == pdFAIL,
          "invalid PLIC registration rejected");
    check(NEON_FX1_IRQ_Register(source, 2, test_irq, irq_task_handle) == pdPASS, "PLIC handler registered (ETH, ID 6)");
    check(fx1_plic_get_priority(source) == 2 && fx1_plic_is_enabled(FX1_PLIC_CONTEXT_HART_M(0), source),
          "FU3 PLIC priority and enable readback");
    SDK_IRQ_Disable((int32_t)source);
    fx1_write32(FX1_ETH_CSR_BASE + ETH_INT_EN_OFF, ETH_INT_TX_DONE);
    eth_inject(1);
    vTaskDelay(2);
    check(irq_count == 0 && (fx1_plic_pending() & (1u << source)), "masked PLIC source stays pending");
    SDK_IRQ_Enable((int32_t)source);
    check(ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)) != 0 && irq_count == 1 && irq_wakes == 1,
          "PLIC ISR wakes higher-priority task");
    check((irq_status_seen & ETH_INT_TX_DONE) != 0, "ISR saw ETH_INT_STATUS.TX_DONE (injected)");
    check(fx1_read32(FX1_ETH_CSR_BASE + ETH_INT_STATUS_OFF) == 0 && fx1_plic_claim(FX1_PLIC_CONTEXT_HART_M(0)) == 0,
          "device ACK before PLIC complete");
    eth_inject(1);
    check(ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)) != 0 && irq_count == 2 && irq_wakes == 2,
          "PLIC complete allows second interrupt");
    /* Interrupt storm: 200 injections back to back, each seen once. */
    for (uint32_t i = 0; i < 200u; ++i) {
        eth_inject(1);
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)) == 0) break;
    }
    check(irq_count == 202 && irq_wakes == 202, "200 more injected interrupts, each handled once");
    SDK_IRQ_Disable((int32_t)source);
    fx1_write32(FX1_ETH_CSR_BASE + ETH_INT_EN_OFF, 0u);
    check(uxTaskGetStackHighWaterMark(NULL) > 64, "monitor task stack margin");
    fx1_puts("[FX1_FPGA] SUMMARY checks=");
    fx1_putdec(checks);
    fx1_puts(" failed=0\n");
    fx1_pass();
}

int main(void)
{
    fx1_log("Neon-MDF FX1 FPGA FreeRTOS platform smoke");
    fx1_puts("[FX1_FPGA] kernel=");
    fx1_puts(tskKERNEL_VERSION_NUMBER);
    fx1_puts(" platform=");
    fx1_puts(FX1_PLATFORM_NAME);
    fx1_putc('\n');
    check(fx1_hartid() == 0, "main runs on hart 0");
    check(data_marker == 0x13579bdf && bss_marker == 0, "startup data/bss");
    uint32_t sp;
    __asm__ volatile("mv %0, sp" : "=r"(sp));
    check((sp & 15u) == 0 && sp > (uint32_t)(uintptr_t)__stack_base && sp <= (uint32_t)(uintptr_t)__stack_end,
          "startup stack alignment and range (DSRAM)");
    check((uintptr_t)__bss_start >= FX1_FPGA_APP_BASE + FX1_FPGA_APP_SIZE &&
              (uintptr_t)__bss_end <= FX1_FPGA_SYSRAM_BASE + FX1_FPGA_SYSRAM_SIZE &&
              (uintptr_t)__stack_base == FX1_FPGA_APP_DATA_BASE,
          "linker layout: image in the window, .bss in SYSRAM, stack in DSRAM");
    check((csr_mstatus() & FX1_MSTATUS_MIE) == 0, "interrupts masked before scheduler");
    check(NEON_FREERTOS_TARGET_HAS_FPU == 0, "target capability: no FPU context (ilp32)");
    NEON_FX1_FreeRTOS_Init();
    uint32_t mtvec;
    __asm__ volatile("csrr %0, mtvec" : "=r"(mtvec));
    check(mtvec == (uint32_t)(uintptr_t)&freertos_risc_v_trap_handler, "mtvec points to FreeRTOS trap entry");
    check(xTaskCreate(monitor_task, "monitor", 1024, NULL, 1, &monitor_handle) == pdPASS, "create monitor task");
    check(xTaskCreate(irq_task, "irq_waiter", 512, NULL, 3, &irq_task_handle) == pdPASS, "create IRQ waiter task");
    check(xTaskCreate(worker_task, "work_A", 512, (void *)(uintptr_t)0, 2, NULL) == pdPASS &&
              xTaskCreate(worker_task, "work_B", 512, (void *)(uintptr_t)1, 2, NULL) == pdPASS,
          "create two CPU-bound tasks");
    vTaskStartScheduler();
    fx1_fail(0xf600);
}
