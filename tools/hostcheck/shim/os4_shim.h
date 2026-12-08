/*
 * os4_shim.h -- stand-in declarations of the few AmigaOS 4 SDK names the
 * radeon_* files use, so that `make -f Makefile.radeon hostcheck` can run
 * a C syntax/type check with the host gcc.  This is NOT the SDK: it only
 * proves the new files are consistent C against the API names used
 * elsewhere in this code base (chip_init.c).  Names that do not occur in
 * the existing chip sources are marked "UNVERIFIED".
 */
#ifndef OS4_SHIM_H
#define OS4_SHIM_H

#include <stdint.h>
#include <stddef.h>

/* Like the SDK's exec/types.h: on a 32-bit target uint32/int32 are
 * (unsigned) long, NOT the newlib uint32_t/int32_t (unsigned int), and the
 * classic names ULONG etc. are built on them.  This is what makes a second
 * typedef of ULONG as uint32_t (Linux atom-types.h) fail on AmigaOS -- the
 * PPC32 host check (powerpc-linux-gnu-gcc) reproduces it.  On a 64-bit
 * host long is 64 bit, so there uint32 stays uint32_t. */
typedef uint8_t  uint8;   typedef uint16_t uint16;  typedef uint64_t uint64;
#if __SIZEOF_LONG__ == 4
typedef unsigned long uint32;
typedef long          int32;
#else
typedef uint32_t uint32;
typedef int32_t  int32;
#endif
typedef void    *APTR;
typedef int      BOOL;
typedef uint32   ULONG;   typedef int32  LONG;
typedef uint16   UWORD;   typedef int16_t WORD;
typedef uint8    UBYTE;   typedef int8_t BYTE;
typedef uint16   USHORT;  typedef int16_t SHORT;
typedef uint8    UCHAR;
#ifndef TRUE
#define TRUE  1
#define FALSE 0
#endif

struct Library { int dummy; };
struct Interface { int dummy; };
struct ExecBase { struct Library lib; };

/* tags */
#define TAG_DONE            0
#define AVT_Type            1
#define AVT_ClearWithValue  2
#define MEMF_SHARED         3
#define FDT_VendorID        4
#define FDT_DeviceID        5
#define FDT_Index           6

/* PCI */
#define PCI_COMMAND             0x04
#define PCI_COMMAND_MEMORY      0x0002
#define PCI_BASE_ADDRESS_0      0x10
#define PCI_LOCK_EXCLUSIVE      1
#define PCI_RANGE_IO            0x1
#define PCI_RANGE_MEMORY        0x2
#define PCI_RANGE_PREFETCH      0x4

struct PCIResourceRange {
    uint32 BaseAddress, Physical, Size, Flags;
};
struct PCIDevice {
    uint32 (*ReadConfigLong)(uint32 off);
    uint16 (*ReadConfigWord)(uint32 off);
    uint8  (*ReadConfigByte)(uint32 off);
    void   (*WriteConfigLong)(uint32 off, uint32 v);
    void   (*WriteConfigWord)(uint32 off, uint16 v);
    BOOL   (*Lock)(uint32 mode);
    void   (*Unlock)(void);
    struct PCIResourceRange *(*GetResourceRange)(uint32 index);
    void   (*FreeResourceRange)(struct PCIResourceRange *r);
    void   (*GetAddress)(uint8 *bus, uint8 *dev, uint8 *fun);   /* Host shim: used by radeon_pci.c */
};
struct PCIIFace {
    struct PCIDevice *(*FindDeviceTags)(uint32 tag1, ...);
    void   (*FreeDevice)(struct PCIDevice *d);                      /* Host shim: used by radeon_pci.c */
};

/* MMU */
/* values as in the SDK <exec/memory.h> */
#define MEMATTRF_WRITETHROUGH 0x1
#define MEMATTRF_CACHEINHIBIT 0x2
#define MEMATTRF_COHERENT     0x4
#define MEMATTRF_GUARDED      0x8
struct MMUIFace {
    uint32 (*GetMemoryAttrs)(APTR addr, uint32 flags);
    void   (*SetMemoryAttrs)(APTR addr, uint32 size, uint32 attrs);
};

struct ExecIFace {
    void   (*DebugPrintF)(const char *fmt, ...);
    APTR   (*AllocVecTags)(uint32 size, ...);
    void   (*FreeVec)(APTR p);
    struct Library *(*OpenLibrary)(const char *name, uint32 ver);
    void   (*CloseLibrary)(struct Library *lib);
    struct Interface *(*GetInterface)(struct Library *lib, const char *name,
                                      uint32 ver, void *tags);
    void   (*DropInterface)(struct Interface *i);
    void   (*Forbid)(void);
    void   (*Permit)(void);
    APTR   (*FindNamedMemory)(const char *space, const char *name); /* Host shim: radeon_report.c, radeon_hwprobe.c */
};
extern struct ExecIFace *IExec;     /* provided by -lauto on the target */

#endif /* OS4_SHIM_H */
