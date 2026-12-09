#include <assert.h>
#include <stdio.h>
#include "app_memory.h"
int main(void)
{
 _Alignas(4) unsigned char src[544],dst[544];
 for(unsigned i=0;i<544;++i)src[i]=(unsigned char)(i*13u+7u);
 for(unsigned off=0;off<8;++off)for(unsigned n=0;n<=513;++n) {
  for(unsigned v=0;v<3;++v) {
   int value=v==0?0:v==1?0x1ab:-1;
   for(unsigned i=0;i<544;++i)dst[i]=0x55;
   assert(app_memset(dst+8+off,value,n)==dst+8+off);
   for(unsigned i=0;i<544;++i)assert(dst[i]==(i>=8+off && i<8+off+n?(unsigned char)value:0x55));
  }
  for(unsigned soff=0;soff<8;++soff) {
   for(unsigned i=0;i<544;++i)dst[i]=0x55;
   assert(app_memcpy(dst+8+off,src+soff,n)==dst+8+off);
   for(unsigned i=0;i<544;++i)assert(dst[i]==(i>=8+off && i<8+off+n?src[soff+i-8-off]:0x55));
  }
 }
 puts("PASS word RAM copy/fill: aligned, unaligned, zero length, tails and canaries");
 return 0;
}
