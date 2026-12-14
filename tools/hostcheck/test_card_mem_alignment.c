/* Exercise the actual AllocCardMem/FreeCardMem functions through BoardInfo. */
#include "rchip/rchip.h"
#include <assert.h>
#include <stdio.h>
static UBYTE arena[32768] __attribute__((aligned(512)));
static int alloc_mutex, accel_mutex, depth_mem, depth_accel, idle=1;
static APTR alloc_obj(ULONG type, ...) { assert(type==ASOT_MUTEX); return &alloc_mutex; }
static void free_obj(ULONG type, APTR p) { assert(type==ASOT_MUTEX && p==&alloc_mutex && !depth_mem); }
static void lock(APTR p) {
    if(p==&alloc_mutex) { assert(!depth_mem); ++depth_mem; }
    else { assert(p==&accel_mutex && !depth_accel && !depth_mem); ++depth_accel; }
}
static void unlock(APTR p) {
    if(p==&alloc_mutex) { assert(depth_mem==1); --depth_mem; }
    else { assert(p==&accel_mutex && depth_accel==1 && !depth_mem); --depth_accel; }
}
BOOL rchip_accel_idle_checked_locked(struct RChip *r) { assert(r==g_rchip && depth_accel==1); return idle; }
static struct ExecIFace exec={alloc_obj,free_obj,lock,unlock};
static struct RChip rc;
struct RChip *g_rchip=&rc;
static struct BoardInfo bi;
static void start(int chip) {
    rc=(struct RChip){.rs={chip},.IExec=&exec,.vram_cpu=arena,.mem_size=sizeof(arena)-256,.fb_gpu=UINT64_C(0xf800000000),.accel_mutex=&accel_mutex};
    assert(rchip_mem_init(&rc));rchip_mem_fill_vtable(&bi);
}
static APTR alloc(ULONG n) { return bi.AllocCardMem(&bi,n,TRUE,TRUE); }
static void release(APTR p) { assert(bi.FreeCardMem(&bi,p)); }
static void aligned(APTR p, unsigned a) { assert(p); assert(!((rc.fb_gpu+(uint64)((UBYTE*)p-arena))&(a-1u))); }
int main(void) {
    start(CHIP_CAYMAN);
    assert(rc.mem_size==sizeof(arena)-512);
    /* Old allocator produced +0x100 after the first 256-byte allocation. */
    APTR a=alloc(256), b=alloc(513), c=alloc(1), d=alloc(0);
    aligned(a,512);aligned(b,512);aligned(c,512);aligned(d,512);
    assert((UBYTE*)b-arena==512 && (UBYTE*)c-arena==1536 && (UBYTE*)d-arena==2048);
    assert(rchip_mem_contains(&rc,512,1024));assert(!rchip_mem_contains(&rc,512,1025));
    idle=0;assert(!bi.FreeCardMem(&bi,b));assert(rchip_mem_contains(&rc,512,1024));idle=1;
    release(c);release(b);APTR e=alloc(1300);assert(e==b);aligned(e,512);
    release(e);release(a);release(d);
    APTR all=alloc(rc.mem_size);assert(all==arena);assert(!alloc(1));release(all);
    /* Fragmentation: varying odd sizes and reuse must preserve alignment. */
    APTR p[42];for(unsigned i=0;i<42;i++){p[i]=alloc((i%3)*256+1);aligned(p[i],512);}
    for(unsigned i=0;i<42;i+=2)release(p[i]);
    for(unsigned i=0;i<42;i+=2){p[i]=alloc(1);aligned(p[i],512);}
    for(unsigned i=0;i<42;i++)release(p[i]);
    all=alloc(rc.mem_size);assert(all==arena);release(all);rchip_mem_exit(&rc);
    start(CHIP_PITCAIRN);a=alloc(256);b=alloc(256);assert((UBYTE*)b-arena==256);aligned(a,256);aligned(b,256);release(a);release(b);rchip_mem_exit(&rc);
    start(CHIP_PITCAIRN);
    a=alloc(256); uint32 off=0, off2=0;
    assert(rchip_mem_rm_alloc(&rc,4096,4096,&off));
    assert(off>=256 && off+4096<=rc.mem_size && !((rc.fb_gpu+off)&4095));
    assert(!rchip_mem_contains(&rc,off,4096));
    assert(!bi.FreeCardMem(&bi,arena+off));
    assert(!rchip_mem_rm_free(&rc,off,256));
    /* budget: a quarter of the aperture (32512 / 4 = 8128 bytes) */
    assert(rchip_mem_rm_alloc(&rc,3840,4096,&off2));
    assert(off2+3840<=off || off+4096<=off2);
    assert(!rchip_mem_rm_alloc(&rc,256,4096,&off2) || !"over the heap 3 budget");
    assert(rchip_mem_rm_free(&rc,off,4096));
    assert(!rchip_mem_rm_free(&rc,off,4096));
    assert(rchip_mem_rm_free(&rc,off2,3840));
    release(a);
    for(unsigned i=0;i<1000;i++) {
        a=alloc((i%8)*256+1); assert(a);
        assert(rchip_mem_rm_alloc(&rc,4096,4096,&off));
        assert((UBYTE*)a-arena+((i%8)+1)*256<=off);
        assert(rchip_mem_rm_free(&rc,off,4096)); release(a);
    }
    all=alloc(rc.mem_size);assert(all==arena);release(all);rchip_mem_exit(&rc);
    puts("PASS: SI shared P96/RM VRAM, alignment, capacity, ownership, 1000 reuse cycles and full coalescing");
    rc.rs.chip=CHIP_CAYMAN;rc.fb_gpu+=256;assert(!rchip_mem_init(&rc));
    puts("PASS: actual card allocator Cayman 512-byte GPU bases, split/coalesce, fence failure, exhaustion; SI 256 unchanged");return 0;
}
