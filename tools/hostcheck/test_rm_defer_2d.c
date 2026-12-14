/* SPDX-License-Identifier: MIT */
#include "rchip/rm_defer_2d.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void){
    const uint32_t tail[]={0xc0016900,0x292,0,0xc0016900,0x8d,0,0xc0026900,0x191,0x100,0x101,0xc0016900,0x207,0,0xc0001000,0x4d533265};
    uint32_t a[128];unsigned cases=0;
    for(unsigned n=1;n<100;n++)for(unsigned t=0;t<2;t++){
        memset(a,0,sizeof(a));memcpy(a+n,tail,sizeof(tail));unsigned used=n+15;
        while(used&7)a[used++]=t?0x80000000u:0xffff1000u;
        assert(rchip_rm_defer_2d(a,used));
        for(unsigned i=0;i<15;i++){a[n+i]^=1;assert(!rchip_rm_defer_2d(a,used));a[n+i]^=1;}
        assert(!rchip_rm_defer_2d(a,used-1));
        used=n+13;while(used&7)a[used++]=t?0x80000000u:0xffff1000u;
        assert(!rchip_rm_defer_2d(a,used));++cases;
    }
    assert(!rchip_rm_defer_2d(NULL,16));
    printf("PASS: %u marked/legacy IBs and malformed tails\n",cases);
    return 0;
}
