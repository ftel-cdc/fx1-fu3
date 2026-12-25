#ifndef FPGA_APP_MEMORY_H
#define FPGA_APP_MEMORY_H
#include <stdint.h>
#include <stddef.h>
/* may_alias permits word accesses to ordinary byte-addressable object storage.
 * These routines are for RAM, never volatile MMIO or overlapping memcpy spans. */
typedef uint32_t app_memory_word_t __attribute__((__may_alias__));
static inline void *app_memset(void *p,int value,size_t n)
{
 unsigned char *d=p;unsigned char v=(unsigned char)value;
 while(n && ((uintptr_t)d&3u)) {*d++=v;--n;}
 if(!n)return p;
 app_memory_word_t *w=(app_memory_word_t *)d;uint32_t fill=(uint32_t)v*0x01010101u;
 while(n>=16) {w[0]=fill;w[1]=fill;w[2]=fill;w[3]=fill;w+=4;n-=16;}
 while(n>=4) {*w++=fill;n-=4;}
 d=(unsigned char *)w;while(n--) *d++=v;
 return p;
}
static inline void *app_memcpy(void *p,const void *src,size_t n)
{
 unsigned char *d=p;const unsigned char *s=src;
 if((((uintptr_t)d^(uintptr_t)s)&3u)==0) {
  while(n && ((uintptr_t)d&3u)) {*d++=*s++;--n;}
  if(!n)return p;
  app_memory_word_t *dw=(app_memory_word_t *)d;
  const app_memory_word_t *sw=(const app_memory_word_t *)s;
  while(n>=16) {dw[0]=sw[0];dw[1]=sw[1];dw[2]=sw[2];dw[3]=sw[3];dw+=4;sw+=4;n-=16;}
  while(n>=4) {*dw++=*sw++;n-=4;}
  d=(unsigned char *)dw;s=(const unsigned char *)sw;
 }
 while(n--) *d++=*s++;
 return p;
}
#endif
