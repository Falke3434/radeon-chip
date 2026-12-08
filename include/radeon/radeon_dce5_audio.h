/* SPDX-License-Identifier: MIT */
#ifndef RADEON_DCE5_AUDIO_H
#define RADEON_DCE5_AUDIO_H
#include "radeon/radeon_hw.h"
/* Linux radeon_audio.c dce4_funcs and evergreend.h: DCE5 uses
 * direct codec MMIO, NOT the DCE6 indexed endpoint register file.
 * Translate only the logical registers actually shared by our KMS. */
static inline uint32 radeon_dce5_codec_reg(uint32 reg)
{
    if(reg==0x25) return 0x5f78; /* CHANNEL_SPEAKER */
    if(reg>=0x28 && reg<=0x35) return 0x5f84+(reg-0x28)*4;
    if(reg==0x37) return 0x5fe8; /* RESPONSE_LIPSYNC */
    if(reg==0x38) return 0x5fec; /* RESPONSE_HBR */
    if(reg==0x54) return 0x5e78; /* AZ_HOT_PLUG_CONTROL */
    return 0; /* no DCE6 CONFIGURATION_DEFAULT / SINK_INFO access */
}
#define RADEON_DCE5_PIN_ENABLE_MASK 0x8f000000u
static inline uint32 radeon_dce5_pin_control(uint32 old, BOOL on)
{
    return (old&~RADEON_DCE5_PIN_ENABLE_MASK)|(on?RADEON_DCE5_PIN_ENABLE_MASK:0);
}
/* Linux evergreen_hdmi.c dce4_hdmi_audio_set_dto. The ratio field
 * is log2(phase/24000); preserve unrelated bits of DTO0_CNTL. */
static inline uint32 radeon_dce5_dto_phase(uint32 clock, uint32 *ratio)
{
    uint32 r=clock>=192000?3:clock>=96000?2:clock>=48000?1:0;
    *ratio=r;
    return 24000u<<r;
}
static inline uint32 radeon_dce5_dto_control(uint32 old,uint32 ratio)
{ return (old&~15u)|(ratio&7u); }
#endif
