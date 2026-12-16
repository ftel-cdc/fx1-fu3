#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
/* Host MMIO/UART replacement; include production command/protocol code. */
#define FPGA_PORT_H
#define ISP_BASE 0x08210000u
#define CPU_HZ 100000000u
static uint32_t clock_tick;
static void barrier(void){}
static uint32_t cycles(void){clock_tick+=10000;return clock_tick;}
static uint32_t reg_read(uint32_t o){(void)o;return 0;}
static void reg_write(uint32_t o,uint32_t v){(void)o;(void)v;}
static int uart_get(void);
static void uart_put(uint8_t);
static void text(const char *);
static void dec(uint32_t);
static void hex(uint32_t);
#define main firmware_main
#include "../src/main.c"
#undef main
static uint8_t *wire;
static size_t wire_len,wire_pos;
static char response[400000];
static size_t response_len;
static int uart_get(void){return wire_pos<wire_len?wire[wire_pos++]:-1;}
static void uart_put(uint8_t b){assert(response_len+1<sizeof(response));response[response_len++]=(char)b;response[response_len]=0;}
static void text(const char *p){while(*p)uart_put((uint8_t)*p++);}
static void dec(uint32_t n){char b[12];snprintf(b,sizeof(b),"%u",n);text(b);}
static void hex(uint32_t n){char b[12];snprintf(b,sizeof(b),"%08x",n);text(b);}
static void putword(uint32_t n){for(unsigned i=0;i<4;i++)wire[wire_len++]=(uint8_t)(n>>(8*i));}
static void addpacket(unsigned off,unsigned n,bool corrupt){
 uint8_t data[1024];for(unsigned i=0;i<n;i++)data[i]=(uint8_t)((off+i)*7);
 uint32_t crc=~crc_update(0xffffffffu,data,n);
 putword(off);putword(n);putword(corrupt?crc^1:crc);
 memcpy(wire+wire_len,data,n);wire_len+=n;
}
int main(void){
 void *mem=mmap((void *)(uintptr_t)INPUT_BASE,5*INPUT_SLOT_BYTES,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
 assert(mem==(void *)(uintptr_t)INPUT_BASE);
 wire=malloc(RAW_BYTES+200000);assert(wire);
 uint8_t *expected=malloc(RAW_BYTES);assert(expected);
 for(unsigned i=0;i<RAW_BYTES;i++)expected[i]=(uint8_t)(i*7);
 uint32_t crc=~crc_update(0xffffffffu,expected,RAW_BYTES);
 /* Corrupted packet must not advance, duplicate must ACK without re-copying. */
 addpacket(0,1024,true);addpacket(0,1024,false);addpacket(0,1024,false);
 for(unsigned off=1024;off<RAW_BYTES;off+=1024){unsigned n=RAW_BYTES-off;if(n>1024)n=1024;addpacket(off,n,false);}
 upload(2,RAW_BYTES,crc);
 assert(loaded[2]&&crc_slot[2]==crc);
 assert(!memcmp((void *)(uintptr_t)INPUT_ADDR(2),expected,RAW_BYTES));
 assert(strstr(response,"NAK 0\r\n")&&strstr(response,"ACK 1024\r\nACK 1024\r\n")&&strstr(response,"DONE 2 CRC32"));
 /* Full transfer with a false expected image CRC must leave slot invalid. */
 wire_pos=0;response_len=0;upload(2,RAW_BYTES,crc^1);assert(!loaded[2]);assert(strstr(response,"ERR whole CRC32"));
 wire_pos=wire_len;response_len=0;upload(0,RAW_BYTES,crc);assert(!loaded[0]);assert(strstr(response,"ERR upload timeout"));
 const char *s="4294967296";uint32_t value;assert(!number(&s,&value));s="0xdeadbeef";assert(number(&s,&value)&&!*s&&value==0xdeadbeefu);
 puts("PASS production C upload: real 8MB DDR copy/readback CRC, corrupt packet NAK, duplicate ACK, wrong whole CRC, timeout, parser overflow");
 free(wire);free(expected);munmap(mem,5*INPUT_SLOT_BYTES);return 0;
}
