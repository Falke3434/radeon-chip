/* Protocol mock: no real SMC, voltage regulator or GPU is accessed. */
#include <assert.h>
#include <stdio.h>
#include "radeon.h"
#include "radeon/radeon_ni_clock.h"
#include "ppsmc.h"
#include "rv770d.h"
int ni_dpm_force_performance_level(struct radeon_device *, enum radeon_dpm_forced_level);
int rv770_set_sw_state(struct radeon_device *);
int rv770_resume_smc(struct radeon_device *);
PPSMC_Result rv770_wait_for_smc_inactive(struct radeon_device *);
static u32 io, msg, param, commands[16], params[16];
static unsigned count, fail_at, fail_from, hold;
u32 radeon_dpm_rreg(struct radeon_device *rdev, u32 reg) {
    (void)rdev;
    switch(reg) { case SMC_IO:return io; case SMC_MSG:return msg; case 0x81c:return param; default:assert(0);return 0; }
}
void radeon_dpm_wreg(struct radeon_device *rdev,u32 reg,u32 v) {
    (void)rdev;
    if(reg==0x81c) {param=v;return;}
    assert(reg==SMC_MSG && count<16);
    commands[count]=v&255;params[count]=param;++count;
    if(count==fail_at || (fail_from && count>=fail_from)) {msg=(v&255)|0xff00;return;}
    msg=(v&255)|0x100;
    if(!hold && (v&255)==PPSMC_MSG_Resume)io&=~SMC_STOP_MODE;
}
void radeon_udelay(unsigned long us) {(void)us;}
void radeon_log(const char *fmt,...) {(void)fmt;}
static void reset(struct radeon_device *r) {
    io=SMC_RST_N|SMC_CLK_EN;msg=param=0;count=fail_at=fail_from=hold=0;
    r->family=CHIP_CAYMAN;r->usec_timeout=4;r->pm.dpm_enabled=true;
    r->pm.dpm.forced_level=RADEON_DPM_FORCED_LEVEL_HIGH;
}
int main(void) {
    static struct radeon_device r;
    uint32_t fb;
    assert(radeon_ni_fbdiv(80000,2700,1,3,&fb));
    assert(fb == 80000ULL*3*16384/2700 && 27000ULL*fb/(3*16384)<=800000);
    assert(radeon_ni_fbdiv(25000,2700,1,9,&fb));
    assert(27000ULL*fb/(9*16384)<=250000);
    assert(!radeon_ni_fbdiv(80000,0,1,3,&fb));
    assert(!radeon_ni_fbdiv(80000,2700,1,0,&fb));
    assert(!radeon_ni_fbdiv(0xffffffffu,1,64,127,&fb));
    assert(radeon_ni_gddr5_dll_saturated(125000));
    assert(radeon_ni_gddr5_dll_saturated(80000));
    assert(!radeon_ni_gddr5_dll_saturated(79999));
    reset(&r);
    assert(!ni_dpm_force_performance_level(&r,RADEON_DPM_FORCED_LEVEL_LOW));
    assert(count==2 && commands[0]==0x83 && params[0]==0 && commands[1]==0x82 && params[1]==1);
    assert(!ni_dpm_force_performance_level(&r,RADEON_DPM_FORCED_LEVEL_AUTO));
    assert(commands[2]==0x83 && params[2]==0 && commands[3]==0x82 && params[3]==0);
    assert(!ni_dpm_force_performance_level(&r,RADEON_DPM_FORCED_LEVEL_HIGH));
    assert(commands[4]==0x82 && params[4]==0 && commands[5]==0x83 && params[5]==1);
    reset(&r);fail_at=2;
    assert(ni_dpm_force_performance_level(&r,RADEON_DPM_FORCED_LEVEL_LOW)<0);
    assert(count==4 && commands[2]==0x82 && params[2]==0 && commands[3]==0x83 && params[3]==1);
    assert(r.pm.dpm_enabled && r.pm.dpm.forced_level==RADEON_DPM_FORCED_LEVEL_HIGH);
    reset(&r);fail_from=2;
    assert(ni_dpm_force_performance_level(&r,RADEON_DPM_FORCED_LEVEL_LOW)<0 && !r.pm.dpm_enabled);
    reset(&r);fail_at=1;assert(rv770_set_sw_state(&r)<0);
    reset(&r);assert(rv770_wait_for_smc_inactive(&r)==PPSMC_Result_Failed);
    io|=SMC_STOP_MODE;assert(rv770_wait_for_smc_inactive(&r)==PPSMC_Result_OK);
    hold=1;assert(rv770_resume_smc(&r)<0);hold=0;assert(!rv770_resume_smc(&r));
    io=0;assert(rv770_wait_for_smc_inactive(&r)==PPSMC_Result_Failed);
    puts("test_ni_smc: all passed");return 0;
}
