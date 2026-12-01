#!/usr/bin/env python3
"""Builds third_party/radeon/dpm/shim/radeon.h from Linux radeon.h and
radeon_mode.h (tree 4dce97c6c265): the power-management types are copied
line for line (ranges below), only struct radeon_device is reduced to the
members the DPM code uses.  Usage: gen_shim_radeon_h.py <linux radeon dir>"""
import sys, os, re
L = sys.argv[1]
rh = open(os.path.join(L, 'radeon.h')).read().split('\n')
rm = open(os.path.join(L, 'radeon_mode.h')).read().split('\n')

def block(lines, start_pat, name):
    """the definition that starts with start_pat, up to its closing '};'"""
    for i, l in enumerate(lines):
        if l.startswith(start_pat):
            j = i
            while not lines[j].startswith('};'):
                j += 1
            return '/* Linux %s, line %d */\n' % (name, i + 1) + '\n'.join(lines[i:j + 1]) + '\n'
    raise SystemExit('not found: ' + start_pat)

def span(lines, first_pat, last_pat, name):
    """from the line starting with first_pat to the line starting with last_pat (incl.)"""
    i = next(k for k, l in enumerate(lines) if l.startswith(first_pat))
    j = next(k for k in range(i, len(lines)) if lines[k].startswith(last_pat))
    return '/* Linux %s, lines %d-%d */\n' % (name, i + 1, j + 1) + '\n'.join(lines[i:j + 1]) + '\n'

out = []
out.append(open(os.path.join(os.path.dirname(__file__), 'shim_radeon_h_head.inc')).read())
# radeon_mode.h
out.append(span(rm, '#define RADEON_MAX_CRTCS', '#define RADEON_MAX_CRTCS', 'radeon_mode.h'))
out.append(block(rm, 'enum radeon_rmx_type', 'radeon_mode.h'))
out.append(block(rm, 'enum radeon_hpd_id', 'radeon_mode.h'))
out.append(block(rm, 'struct radeon_i2c_bus_rec', 'radeon_mode.h'))
out.append(block(rm, 'struct radeon_pll {', 'radeon_mode.h'))
out.append(block(rm, 'struct radeon_atom_ss {', 'radeon_mode.h'))
out.append(block(rm, 'struct radeon_gpio_rec {', 'radeon_mode.h'))
out.append(span(rm, 'struct atom_clock_dividers {', '#define MAX_VOLTAGE_ENTRIES', 'radeon_mode.h'))
out.append(block(rm, 'struct atom_voltage_table_entry', 'radeon_mode.h'))
out.append(block(rm, 'struct atom_voltage_table {', 'radeon_mode.h'))
out.append(span(rm, 'extern void radeon_atombios_get_default_voltages', '\t\t\t\t\t\t u16 *vddc, u16 *vddci, u16 *mvdd);', 'radeon_mode.h'))
out.append(span(rm, 'extern bool radeon_atombios_get_asic_ss_info', '\t\t\t\t\t     int id, u32 clock);', 'radeon_mode.h'))
# radeon.h
out.append(span(rh, '#define RADEON_CG_BLOCK_GFX', '#define RADEON_PG_SUPPORT_SAMU', 'radeon.h'))
out.append(block(rh, 'struct radeon_clock {', 'radeon.h'))
out.append(span(rh, 'int radeon_pm_init(struct radeon_device *rdev);', '\t\t\t\t    unsigned *tile_split);', 'radeon.h'))
out.append(span(rh, 'enum radeon_pm_method {', 'void radeon_dpm_enable_vce', 'radeon.h'))
out.append(block(rh, 'struct radeon_pm {', 'radeon.h'))
# 0.60e: RLC (si_rlc_resume, clear-state buffer) and the UVD context registers si_init_cg uses
out.append(block(rh, 'struct radeon_rlc {', 'radeon.h'))
out.append(block(rh, 'struct si_asic {', 'radeon.h'))
out.append(span(rh, '#define RREG32_PCIE(reg)', '#define WREG32_PCIE(reg, v)', 'radeon.h'))
out.append(span(rh, '#define RREG32_UVD_CTX(reg)', '#define WREG32_UVD_CTX(reg, v)', 'radeon.h'))
out.append(span(rh, 'uint32_t rv370_pcie_rreg(struct radeon_device *rdev, uint32_t reg);',
                'void rv370_pcie_wreg(struct radeon_device *rdev, uint32_t reg, uint32_t v);', 'radeon.h'))
out.append(span(rh, 'u32 r600_uvd_ctx_rreg(struct radeon_device *rdev, u32 reg);',
                'void r600_uvd_ctx_wreg(struct radeon_device *rdev, u32 reg, u32 v);', 'radeon.h'))
out.append(span(rh, '#define RADEON_PCIE_SPEED_25', '#define RADEON_PCIE_SPEED_80', 'radeon.h'))
out.append(span(rh, '#define WREG32_P(reg, val, mask)', '#define WREG32_OR(reg, or)', 'radeon.h'))
out.append(span(rh, '#define WREG32_SMC_P(reg, val, mask)', '\t} while (0)', 'radeon.h').replace(
    'WREG32_SMC_P', 'WREG32_SMC_P', 1))
out.append(span(rh, 'int radeon_uvd_calc_upll_dividers(', '                                unsigned cg_upll_func_cntl);', 'radeon.h'))
out.append(span(rh, 'extern void radeon_update_display_priority', 'extern void radeon_update_display_priority', 'radeon.h'))
out.append(span(rh, '#define ASIC_IS_R300(rdev)', '#define ASIC_IS_DCE82(rdev)', 'radeon.h'))
out.append(open(os.path.join(os.path.dirname(__file__), 'shim_radeon_h_tail.inc')).read())
open(sys.argv[2], 'w').write('\n'.join(out))
