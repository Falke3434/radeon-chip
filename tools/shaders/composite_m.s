// Composite with a source alpha mask, a solid source colour and/or colour
// modulation (0.49), nearest only.  User SGPRs: s[0:1] = GPU address of a
// 36-dword parameter block (written by the CPU into the staging area):
//   0..15  as the user SGPRs of composite_n.s (source V#, pitch, steps,
//          offsets, clamps, ka/kb, destination)
//   16..19 V# of the mask (num_records 0 = no mask: loads return 0)
//   20 mask pitch, 21 mask bytes per pixel, 22/23 mask x/y minus source x/y
//   24/25 last mask column / row
//   26..29 multiplier R,G,B,A for the source texel (colour 1 modulation,
//          0 for a solid colour), 30..33 addend R,G,B,A (the solid colour)
//   34 km: 1.0 = the mask replaces the source alpha, 0.0 = no mask
s_load_dwordx16 s[40:55], s[0:1], 0x0
s_load_dwordx16 s[56:71], s[0:1], 0x10
s_load_dwordx4 s[72:75], s[0:1], 0x20
s_waitcnt lgkmcnt(0)
s_mov_b64 s[0:1], s[40:41]
s_mov_b64 s[2:3], s[42:43]
s_mov_b64 s[4:5], s[44:45]
s_mov_b64 s[6:7], s[46:47]
s_mov_b64 s[8:9], s[48:49]
s_mov_b64 s[10:11], s[50:51]
s_mov_b64 s[12:13], s[52:53]
s_mov_b64 s[14:15], s[54:55]
.include "prologue.inc"
// source texel coordinates (as composite_n)
v_mov_b32 v4, s7
v_mac_f32 v4, s5, v2
v_mov_b32 v5, s8
v_mac_f32 v5, s6, v3
v_floor_f32 v4, v4
v_floor_f32 v5, v5
v_cvt_i32_f32 v4, v4
v_cvt_i32_f32 v5, v5
v_max_i32 v4, s20, v4
v_min_i32 v4, s21, v4
v_max_i32 v5, s22, v5
v_min_i32 v5, s23, v5
// mask texel = source texel + (mask origin - source origin), clamped
v_add_i32 v6, vcc, s62, v4
v_add_i32 v7, vcc, s63, v5
v_max_i32 v6, 0, v6
v_min_i32 v6, s64, v6
v_max_i32 v7, 0, v7
v_min_i32 v7, s65, v7
v_mul_u32_u24 v6, s61, v6
v_mad_u32_u24 v6, v7, s60, v6
buffer_load_format_xyzw v[20:23], v6, s[56:59], 0 offen
v_lshlrev_b32 v4, 2, v4
v_mad_u32_u24 v6, v5, s4, v4
buffer_load_format_xyzw v[8:11], v6, s[0:3], 0 offen
s_waitcnt vmcnt(0)
// T = texel * mul + add
v_mov_b32 v12, s70
v_mac_f32 v12, s66, v8
v_mov_b32 v13, s71
v_mac_f32 v13, s67, v9
v_mov_b32 v14, s72
v_mac_f32 v14, s68, v10
v_mov_b32 v15, s73
v_mac_f32 v15, s69, v11
// mask: a = a + km * (m - a)
v_sub_f32 v16, v23, v15
v_mac_f32 v15, s74, v16
// SrcAlpha: a = a * ka + kb
v_mov_b32 v16, s12
v_mac_f32 v16, s11, v15
// premultiplied source
v_mul_f32 v8, v12, v16
v_mul_f32 v9, v13, v16
v_mul_f32 v10, v14, v16
v_mov_b32 v11, v16
.include "dest_and_blend.inc"
