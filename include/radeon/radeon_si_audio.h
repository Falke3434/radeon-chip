/* SPDX-License-Identifier: MIT */
#ifndef RADEON_SI_AUDIO_H
#define RADEON_SI_AUDIO_H
#include "radeon/radeon_hw.h"
/* AMD DCE6 byte offsets (Linux dce_6_0_d.h uses dword indices). */
#define SI_AZALIA_SCLK_CONTROL 0x5ef0u
#define SI_AZALIA_GLOBAL_CAPABILITIES 0x5f2cu
#define SI_AZALIA_CODEC_VENDOR_DEVICE 0x5f48u
#define SI_AZALIA_CODEC_REVISION 0x5f4cu
#define SI_AZALIA_CLOCK_MASK 0x30u
#define SI_AZALIA_CLOCK_VALUE 0x11u
static inline uint32 si_azalia_clock_value(uint32 v)
{
    return (v & ~SI_AZALIA_CLOCK_MASK) | SI_AZALIA_CLOCK_VALUE;
}
static inline BOOL si_azalia_clock_valid(uint32 v)
{
    return v != 0xffffffffu && (v & (SI_AZALIA_CLOCK_MASK | SI_AZALIA_CLOCK_VALUE)) == SI_AZALIA_CLOCK_VALUE;
}
static inline BOOL si_azalia_connected(uint32 cfg)
{
    /* Linux dce_v6_0_audio_get_connected_pins: PORT_CONNECTIVITY == 0. */
    return cfg != 0xffffffffu && (cfg >> 30) == 0;
}
static inline uint32 si_azalia_dto_source(uint32 old, unsigned crtc, BOOL dp)
{
    return (old & ~0x17u) | (crtc & 7u) | (dp ? 0x10u : 0u);
}
static inline uint16 radeon_hda_expected_id(enum radeon_family chip)
{
    switch (chip) {
    case CHIP_CEDAR: return 0xaa68;
    case CHIP_REDWOOD: return 0xaa60;
    case CHIP_JUNIPER: return 0xaa58;
    case CHIP_CYPRESS: return 0xaa50;
    case CHIP_CAYMAN: return 0xaa80;
    case CHIP_BARTS: return 0xaa88;
    case CHIP_TURKS: return 0xaa90;
    case CHIP_CAICOS: return 0xaa98;
    case CHIP_TAHITI: return 0xaaa0;
    case CHIP_PITCAIRN: case CHIP_VERDE: case CHIP_OLAND: return 0xaab0;
    case CHIP_BONAIRE: return 0xaac0;
    case CHIP_HAWAII: return 0xaac8;
    default: return 0;
    }
}
/* No BAR sizing writes, no speculative high address truncation. */
static inline BOOL radeon_hda_bar_matches(uint32 lo, uint32 phys, uint32 base, uint32 size)
{
    return (lo & 7u) == 4u && phys != 0 && (lo & ~15u) == phys &&
           base != 0 && size >= 0x400u && (uint64)base + size <= 0x100000000ULL &&
           (uint64)phys + size <= 0x100000000ULL;
}
static inline BOOL radeon_hda_caps_valid(uint32 capver)
{
    return (capver >> 24) == 1u && (capver & 0xffffu) != 0xffffu && (capver & 0xf000u) != 0;
}
#endif
