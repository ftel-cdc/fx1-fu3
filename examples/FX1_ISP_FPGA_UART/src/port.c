#include "port.h"
#include "app_memory.h"
#include "isp/neon_isp_claim.h"
void (*uart_service)(void);
void uart_put(uint8_t c) {
 static unsigned bytes;
 if((++bytes&127u)==0 && uart_service) uart_service();
 while(!(*(volatile uint32_t *)(uintptr_t)(UART_BASE+0x14u)&0x20u)) {}
 *(volatile uint32_t *)(uintptr_t)UART_BASE=c;
}
void text(const char *s) { while(*s) uart_put((uint8_t)*s++); }
void dec(uint32_t v) { char b[10]; unsigned n=0; do { b[n++]=(char)('0'+(v%10u)); v/=10u; } while(v); while(n) uart_put((uint8_t)b[--n]); }
void hex(uint32_t v) { const char *d="0123456789abcdef"; for(int i=28;i>=0;i-=4) uart_put((uint8_t)d[(v>>i)&15u]); }
void log_hex(const char *s,uint32_t v) { text(s);text("=0x");hex(v);text("\r\n"); }
void *memset(void *p,int v,size_t n) { return app_memset(p,v,n); }
void *memcpy(void *p,const void *s,size_t n) { return app_memcpy(p,s,n); }
/* This standalone app has one owner and runs with MIE disabled throughout.
 * No FreeRTOS/ISR/concurrent claimant; do not use this port in shared runtime. */
static const void *owner;
bool neon_isp_device_claim(const void *p) { if(!p || owner) return false;owner=p;return true; }
bool neon_isp_device_release(const void *p) { if(!p || owner!=p) return false;owner=0;return true; }
bool neon_isp_device_available_to(const void *p) { return !owner || owner==p; }

int strcmp(const char *a,const char *b) { while(*a && *a==*b) {++a;++b;} return (unsigned char)*a-(unsigned char)*b; }

int memcmp(const void *a,const void *b,size_t n) { const unsigned char *x=a,*y=b;while(n--) {if(*x!=*y)return *x-*y;++x;++y;}return 0; }
