/* Linux amdgpu golden registers for Southern Islands (radeon_golden.c) */
#ifndef RADEON_GOLDEN_H
#define RADEON_GOLDEN_H
#include "radeon/radeon_hw.h"

struct radeon_golden {
    uint32      reg;        /* byte offset in the register BAR */
    uint32      mask;       /* 0xFFFFFFFF: write val; else (read & ~mask) | val */
    uint32      val;
    uint8       apply;      /* 1: graphics block, written again in si_gpu_init */
    const char *name;
};

const struct radeon_golden *radeon_golden_table(enum radeon_family chip, unsigned *n);
unsigned radeon_golden_apply_all(struct RadeonState *rs);
unsigned radeon_golden_apply_gfx(struct RadeonState *rs);
BOOL     radeon_golden_apply_reg(struct RadeonState *rs, uint32 reg);
void     radeon_golden_report(struct RadeonState *rs);
#endif
