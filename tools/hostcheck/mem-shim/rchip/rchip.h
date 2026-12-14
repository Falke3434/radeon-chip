/* Minimal test-only declarations for compiling the actual card allocator.
 * Not the AmigaOS SDK. */
#ifndef TEST_RCHIP_MEM_H
#define TEST_RCHIP_MEM_H
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
typedef uint32_t uint32, ULONG;
typedef uint64_t uint64;
typedef unsigned char UBYTE;
typedef void *APTR;
typedef int BOOL;
#define TRUE 1
#define FALSE 0
#define ASOT_MUTEX 1
#define ASOMUTEX_Recursive 2
#define TAG_END 0
#define CHIP_CAYMAN 1
#define CHIP_PITCAIRN 2
#define RCHIP_MEM_ALIGN 256
#define RCHIP_MEM_ALIGN_CAYMAN 512
#define DCHIP(...) do { if (0) fprintf(stderr, __VA_ARGS__); } while (0)
struct ExecIFace {
    APTR (*AllocSysObjectTags)(ULONG, ...);
    void (*FreeSysObject)(ULONG, APTR);
    void (*MutexObtain)(APTR);
    void (*MutexRelease)(APTR);
};
struct BoardInfo {
    APTR (*AllocCardMem)(struct BoardInfo *,ULONG,BOOL,BOOL);
    BOOL (*FreeCardMem)(struct BoardInfo *,APTR);
};
struct RChip {
    struct { int chip; } rs;
    struct ExecIFace *IExec;
    UBYTE *vram_cpu;
    uint32 mem_size;
    uint64 fb_gpu;
    APTR accel_mutex;
};
extern struct RChip *g_rchip;
BOOL rchip_accel_idle_checked_locked(struct RChip *);
BOOL rchip_mem_init(struct RChip *);
void rchip_mem_exit(struct RChip *);
BOOL rchip_mem_rm_alloc(struct RChip *,uint32,uint32,uint32 *);
BOOL rchip_mem_rm_free(struct RChip *,uint32,uint32);
BOOL rchip_mem_contains(struct RChip *,uint64,uint64);
void rchip_mem_fill_vtable(struct BoardInfo *);
#endif
