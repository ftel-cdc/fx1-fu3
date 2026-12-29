/*
 * FreeRTOS trên FX1: nối MEIP -> PLIC -> ISR của IP, và tick.
 *
 * VP: tick là CLINT mtime/mtimecmp, do port FreeRTOS quản lý
 * (RISCV_MTIME_CLINT_no_extensions).
 * FPGA (FX1_HAS_TICK_TIMER, fx1/fx1_platform_fpga.h): không có CLINT; port
 * chạy RISCV_no_extensions nên mọi ngắt vào
 * freertos_risc_v_application_interrupt_handler(): mcause 7 là timer FU3
 * (reload theo configTICK_RATE_HZ, ack STATUS rồi xTaskIncrementTick), mcause
 * 11 là PLIC FU3. vPortSetupTimerInterrupt() khởi động timer và bật MTIE/MEIE.
 *
 * CPU hai nhân trên FPGA (NEON_FX1_POLLED_IRQ, cmake NEON_MDF_FX1_POLLED_IRQ):
 * CPU này treo hẳn khi nhận ngắt giữa lúc truy cập bus
 * (docs/md/fpga/cpu_irq_hang.md của superproject), nên mie luôn bằng 0
 * và không có trap nào: các handler vẫn như cũ nhưng được gọi từ
 * NEON_FX1_IRQ_Poll(), tại chỗ port bật lại ngắt (ra khỏi critical section,
 * portmacro.h) và lúc rảnh; chuyển task là lời gọi hàm
 * (neon_freertos_fx1_polled.S). Task tính lâu mà không gọi FreeRTOS thì đặt
 * NEON_FX1_IRQ_POLL_POINT(), hoặc biên dịch với -pg.
 */
#include "neon_freertos_fx1.h"
#include "task.h"

#if configENABLE_FPU != 0
#error "FX1 VP luu FPU bang chip extension; dat configENABLE_FPU=0 de khong luu hai lan"
#endif

#if FX1_HAS_TICK_TIMER && ((configMTIME_BASE_ADDRESS != 0) || (configMTIMECMP_BASE_ADDRESS != 0))
#error "FX1 FPGA khong co CLINT: dat configMTIME_BASE_ADDRESS va configMTIMECMP_BASE_ADDRESS = 0"
#endif

extern void freertos_risc_v_trap_handler(void);

static struct {
    NEON_FX1_IRQ_Handler handler;
    void *user;
} irq_handlers[FX1_PLIC_NUM_SOURCES];

void NEON_FX1_FreeRTOS_Init(void)
{
    configASSERT(fx1_hartid() == 0);
    uint32_t mstatus;
    __asm__ volatile("csrr %0, mstatus" : "=r"(mstatus));
    configASSERT((mstatus & FX1_MSTATUS_MIE) == 0);
    for (uint32_t id = 1; id < FX1_PLIC_NUM_SOURCES; ++id)
        fx1_plic_enable(FX1_PLIC_CONTEXT_HART_M(0), id, 0);
    fx1_plic_set_threshold(FX1_PLIC_CONTEXT_HART_M(0), 0);
    fx1_set_msip(0, 0);
    __asm__ volatile("csrw mtvec, %0" :: "r"(&freertos_risc_v_trap_handler) : "memory");
    fx1_mb();
#if !defined(NEON_FX1_POLLED_IRQ)
    fx1_irq_enable(FX1_MIE_MEIE);
#endif
}

BaseType_t NEON_FX1_IRQ_Register(uint32_t source, uint32_t priority,
                                NEON_FX1_IRQ_Handler handler, void *user)
{
    if (fx1_hartid() != 0 || source == 0 || source >= FX1_PLIC_NUM_SOURCES ||
        priority == 0 || priority > FX1_PLIC_PRIORITY_MAX || handler == NULL)
        return pdFAIL;
    uint32_t saved = SDK_IRQ_EnterCritical();
    if (irq_handlers[source].handler != NULL) {
        SDK_IRQ_ExitCritical(saved);
        return pdFAIL;
    }
    SDK_IRQ_Disable((int32_t)source);
    irq_handlers[source].handler = handler;
    irq_handlers[source].user = user;
    SDK_IRQ_SetPriority((int32_t)source, priority);
    SDK_IRQ_Enable((int32_t)source);
    SDK_IRQ_ExitCritical(saved);
    return pdPASS;
}

BaseType_t NEON_FX1_IRQ_Unregister(uint32_t source,
                                  NEON_FX1_IRQ_Handler handler, void *user)
{
    if (fx1_hartid() != 0 || source == 0 || source >= FX1_PLIC_NUM_SOURCES || !handler)
        return pdFAIL;
    uint32_t saved = SDK_IRQ_EnterCritical();
    if (irq_handlers[source].handler != handler || irq_handlers[source].user != user) {
        SDK_IRQ_ExitCritical(saved);
        return pdFAIL;
    }
    SDK_IRQ_Disable((int32_t)source);
    fx1_mb();
    irq_handlers[source].handler = NULL;
    irq_handlers[source].user = NULL;
    fx1_mb();
    SDK_IRQ_ExitCritical(saved);
    return pdPASS;
}

#if defined(NEON_FX1_POLLED_IRQ)
#if !FX1_HAS_TICK_TIMER
#error "NEON_FX1_POLLED_IRQ needs the FU3 tick timer"
#endif
#define TICK_CYCLES ((uint32_t)(FX1_TICK_TIMER_HZ / configTICK_RATE_HZ))
/* mcycle mà từ đó tick kế tiếp được tính; lệch nửa tick so với lúc timer reload nên hỏi đúng lúc đếm đúng một. */
static uint32_t tick_due;
#endif

#if FX1_HAS_TICK_TIMER
/* Port RISCV_no_extensions gọi hàm này trong xPortStartScheduler(), MIE còn
 * tắt; xPortStartFirstTask() bật MIE khi vào task đầu tiên. */
void vPortSetupTimerInterrupt(void)
{
    if (!fx1_tick_timer_start((uint32_t)configTICK_RATE_HZ)) fx1_fail(0xF103);
#if defined(NEON_FX1_POLLED_IRQ)
    tick_due = (uint32_t)fx1_mtime() + TICK_CYCLES / 2u;
#else
    fx1_irq_enable(FX1_MIE_MTIE | FX1_MIE_MEIE);
#endif
}
#endif

#if defined(NEON_FX1_DIAG_TICK)
/* Chẩn đoán treo (-DNEON_FX1_DIAG_TICK=<số tick>): cứ mỗi chừng ấy tick, ISR in
 * thẳng ra UART task đang chạy, mepc, số ngắt và ISR dài nhất. Hết in = CPU
 * đứng hẳn (bus không trả lời); còn in với cùng mepc = kẹt trong phần mềm. */
static uint32_t diag_ticks, diag_ext, diag_last_source, diag_isr_max;
static void diag_report(void)
{
    uint32_t mepc;
    __asm__ volatile("csrr %0, mepc" : "=r"(mepc));
    fx1_puts("\nDIAG tick="); fx1_putdec(diag_ticks);
    fx1_puts(" task="); fx1_puts(pcTaskGetName(NULL));
    fx1_puts(" mepc="); fx1_puthex(mepc);
    fx1_puts(" ext="); fx1_putdec(diag_ext);
    fx1_puts(" src="); fx1_putdec(diag_last_source);
    fx1_puts(" isr_max="); fx1_putdec(diag_isr_max);
    fx1_puts("\n");
    diag_isr_max = 0;
}
#endif

#if FX1_HAS_TICK_TIMER
/* Bão ngắt: một nguồn PLIC giữ mức cao (hoặc MEIP cao mà claim đọc 0) làm mọi task đứng, trông giống CPU chết. Giữa hai
 * tick 1 ms (chế độ hỏi: trong một lượt phục vụ) không thể có chừng này ngắt ngoài: dừng với tên nguồn thay cho im lặng. */
#define IRQ_STORM_LIMIT 20000u
static uint32_t irq_count;
static void irq_storm(uint32_t source)
{
    fx1_log_hex("IRQ storm, PLIC source", source);
    fx1_fail(0xF104);
}
#endif

static BaseType_t plic_dispatch(void)
{
    uint32_t source = fx1_plic_claim(FX1_PLIC_CONTEXT_HART_M(0));
    BaseType_t woken = pdFALSE;
#if FX1_HAS_TICK_TIMER
    if (++irq_count > IRQ_STORM_LIMIT) irq_storm(source);
#endif
#if defined(NEON_FX1_DIAG_TICK)
    ++diag_ext;
    diag_last_source = source;
#endif
    if (source != 0) {
        if (source >= FX1_PLIC_NUM_SOURCES || irq_handlers[source].handler == NULL)
            fx1_fail(0xF102);
        woken = irq_handlers[source].handler(irq_handlers[source].user);
        fx1_mb();
        fx1_plic_complete(FX1_PLIC_CONTEXT_HART_M(0), source);
        fx1_mb();
    }
    return woken;
}

void freertos_risc_v_application_interrupt_handler(uint32_t mcause)
{
    BaseType_t woken = pdFALSE;
#if defined(NEON_FX1_DIAG_TICK)
    const uint64_t diag_start = fx1_mtime();
#endif
    if (mcause == (FX1_MCAUSE_INTERRUPT | FX1_IRQ_M_EXT)) {
        woken = plic_dispatch();
#if FX1_HAS_TICK_TIMER
    } else if (mcause == (FX1_MCAUSE_INTERRUPT | FX1_IRQ_M_TIMER)) {
        /* Một reload = một tick; đọc STATUS bằng 0 là ngắt giả (đường mức chưa
         * kịp hạ sau lần ack trước), không đếm. */
        irq_count = 0;
        FX1_TRACE('t');
        if (fx1_tick_timer_ack()) woken = xTaskIncrementTick();
#endif
    } else {
        fx1_fail(0xF101);
    }
#if defined(NEON_FX1_DIAG_TICK)
    const uint32_t diag_cycles = (uint32_t)(fx1_mtime() - diag_start);
    if (diag_cycles > diag_isr_max) diag_isr_max = diag_cycles;
    if (mcause == (FX1_MCAUSE_INTERRUPT | FX1_IRQ_M_TIMER) && ++diag_ticks % (NEON_FX1_DIAG_TICK) == 0) diag_report();
#endif
    portYIELD_FROM_ISR(woken);
}

#if defined(NEON_FX1_POLLED_IRQ)
extern size_t xCriticalNesting;
extern BaseType_t vPortCallOnISRStack(BaseType_t (*function)(void));

static uint32_t poll_active;
static NEON_FX1_IRQ_PollStats_t poll_stats;
static uint32_t poll_caller;

/* Timer reload là một cờ duy nhất: hỏi trễ vài ms thì số tick phải bù lấy từ mcycle. */
static BaseType_t poll_tick(void)
{
    BaseType_t woken = pdFALSE;
    FX1_TRACE('t');
    (void)fx1_tick_timer_ack();
    const uint32_t now = (uint32_t)fx1_mtime();
    const uint32_t late = now - (tick_due + TICK_CYCLES / 2u);
    if ((int32_t)late > 0 && late > poll_stats.max_late_cycles) {
        poll_stats.max_late_cycles = late;
        poll_stats.max_late_caller = poll_caller;
        const char *name = pcTaskGetName(NULL); /* chép: task có thể bị xoá trước lần đọc */
        for (uint32_t i = 0; i < sizeof(poll_stats.max_late_task); ++i) poll_stats.max_late_task[i] = name[i];
    }
    while ((int32_t)(now - tick_due) >= 0) {
        tick_due += TICK_CYCLES;
        if (xTaskIncrementTick() != pdFALSE) woken = pdTRUE;
    }
    return woken;
}

static BaseType_t poll_service(void)
{
    BaseType_t woken = pdFALSE;
    uint32_t pending;
    irq_count = 0;
    while ((pending = fx1_read_mip() & (FX1_MIE_MTIE | FX1_MIE_MEIE)) != 0u) {
        if ((pending & FX1_MIE_MTIE) != 0u && poll_tick() != pdFALSE) woken = pdTRUE;
        if ((pending & FX1_MIE_MEIE) != 0u && plic_dispatch() != pdFALSE) woken = pdTRUE;
    }
    return woken;
}

/* Như một ngắt đến đúng chỗ này. Không làm gì trong critical section (đếm lồng của port, hoặc MIE do
 * SDK_IRQ_EnterCritical() tắt), trong handler, và trước khi scheduler chạy (xCriticalNesting khởi đầu khác 0). */
void NEON_FX1_IRQ_Poll(void)
{
    uint32_t mstatus;
    if (poll_active != 0u || xCriticalNesting != 0u) return;
    __asm__ volatile("csrr %0, mstatus" : "=r"(mstatus));
    if ((mstatus & FX1_MSTATUS_MIE) == 0u) return;
    poll_active = 1u;
    poll_caller = (uint32_t)(uintptr_t)__builtin_return_address(0);
    const BaseType_t woken = vPortCallOnISRStack(poll_service);
    poll_active = 0u;
    if (woken != pdFALSE) vPortYieldPolled(); /* không phải portYIELD(): macro đó lại hỏi ngắt, đệ quy khi ngắt dồn dập */
}

void NEON_FX1_IRQ_GetPollStats(NEON_FX1_IRQ_PollStats_t *stats)
{
    taskENTER_CRITICAL();
    *stats = poll_stats;
    poll_stats.max_late_cycles = 0u;
    taskEXIT_CRITICAL();
}
#endif /* NEON_FX1_POLLED_IRQ */

void freertos_risc_v_application_exception_handler(uint32_t mcause)
{
    uint32_t mepc, mtval;
    __asm__ volatile("csrr %0, mepc" : "=r"(mepc));
    __asm__ volatile("csrr %0, mtval" : "=r"(mtval));
    fx1_log_hex("FX1 exception mcause", mcause);
    fx1_log_hex("mepc", mepc);
    fx1_log_hex("mtval", mtval);
    fx1_fail(0xF200u | (mcause & 0xffu));
}

void NEON_FX1_RTOS_Assert(const char *file, int line)
{
    fx1_log(file);
    fx1_log_hex("FreeRTOS assert line", (uint32_t)line);
    fx1_fail(0xF300);
}

void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{
    (void)task;
    fx1_log(name);
    fx1_fail(0xF301);
}

void vApplicationMallocFailedHook(void)
{
    fx1_fail(0xF302);
}

#if defined(NEON_FX1_IDLE_SPIN)
/* Chẩn đoán treo (-DNEON_FX1_IDLE_SPIN): lúc rảnh không WFI mà đếm chu kỳ trong
 * ISRAM, không truy cập bus. */
static __attribute__((section(".fast"), noinline)) void idle_spin(void)
{
    uint32_t start, now;
    __asm__ volatile("csrr %0, mcycle" : "=r"(start));
    do {
        __asm__ volatile("csrr %0, mcycle" : "=r"(now));
    } while (now - start < 2000u);
}
#endif

void vApplicationIdleHook(void)
{
#if defined(NEON_FX1_IDLE_SPIN)
    idle_spin();
#elif defined(NEON_FX1_POLLED_IRQ)
    FX1_TRACE('z');
    while ((fx1_read_mip() & (FX1_MIE_MTIE | FX1_MIE_MEIE)) == 0u) {
    }
    NEON_FX1_IRQ_Poll();
#else
    FX1_TRACE('z');
    fx1_wfi();
#endif
}
