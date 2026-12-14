/* SPDX-License-Identifier: MIT */
#include "rchip/rm_ib_reuse.h"
#include "radeon/radeon_cache_attrs.h"
#include <assert.h>
#include <stdio.h>
#include <limits.h>
struct Slot { int submitted,busy,done; uint64_t ordinal; };
struct Attrs { unsigned count; int bad; };
static uint32_t attrs(void *opaque,uintptr_t addr){struct Attrs *a=opaque; ++a->count; return ((addr>>12)==(unsigned)a->bad)?0x80:0x82;}
int main(void){
    struct Slot slots[4]={{0}}; unsigned last[4]={0};uint64_t serial=UINT64_MAX-8;
    for(unsigned i=0;i<10000;i++){
        int found=-1;
        for(int k=0;k<4;k++)if(rchip_rm_ib_reusable(slots[k].busy,slots[k].submitted,slots[k].done,serial,slots[k].ordinal,4)){found=k;break;}
        assert(found>=0);
        for(unsigned j=0;j<3&&j<i;j++)assert(last[j]!=(unsigned)found);
        slots[found]=(struct Slot){1,0,1,++serial};
        last[3]=last[2];last[2]=last[1];last[1]=last[0];last[0]=found;
    }
    assert(!rchip_rm_ib_reusable(0,1,0,200,100,4));
    assert(!rchip_rm_ib_reusable(1,0,1,200,100,4));
    assert(rchip_rm_ib_reusable(0,0,0,200,0,4));
    assert(rchip_rm_ib_reusable(0,1,1,2,2,1));
    struct Attrs a={0,-1};assert(radeon_ci_range(0x1fff,8194,4096,attrs,&a)&&a.count==4);
    a=(struct Attrs){0,3};assert(!radeon_ci_range(0x1fff,8194,4096,attrs,&a)&&a.count==3);
    assert(!radeon_ci_range(UINTPTR_MAX-1,4,4096,attrs,&a));
    assert(!radeon_ci_range(0x1000,4096,4095,attrs,&a));
    puts("PASS: 10000 completed-before-poll submissions, four distinct live IB addresses, wrap, busy/fence refusal, full MMU page proof");return 0;
}
