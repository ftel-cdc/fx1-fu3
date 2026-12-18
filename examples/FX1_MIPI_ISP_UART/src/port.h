#ifndef MIPI_PORT_H
#define MIPI_PORT_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "fx1_registers.h"
#define ISP_BASE 0x08210000u
#define UART_BASE 0x040e0000u
#define CPU_HZ 100000000u
static inline void barrier(void) { __asm__ volatile("fence iorw, iorw" ::: "memory"); }
static inline uint32_t cycles(void) { uint32_t n; __asm__ volatile("csrr %0, mcycle":"=r"(n)); return n; }
static inline uint32_t reg_read(uint32_t o) { return *(volatile uint32_t *)(uintptr_t)(ISP_BASE+o); }
static inline void reg_write(uint32_t o,uint32_t v) { *(volatile uint32_t *)(uintptr_t)(ISP_BASE+o)=v; barrier(); }
static inline int uart_get(void) {
 if(!(*(volatile uint32_t *)(uintptr_t)(UART_BASE+0x14u)&1u)) return -1;
 return (int)(*(volatile uint32_t *)(uintptr_t)UART_BASE&255u);
}
extern void (*uart_service)(void);
void uart_put(uint8_t);
void text(const char *);
void dec(uint32_t);
void hex(uint32_t);
void log_hex(const char *,uint32_t);
#endif
