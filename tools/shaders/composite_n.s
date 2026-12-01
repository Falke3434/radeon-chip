.include "prologue.inc"
// ---- source texel, nearest: column/row = floor(pos * step + offset), clamped ----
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
v_lshlrev_b32 v4, 2, v4
v_mad_u32_u24 v6, v5, s4, v4          // y * pitch + x * 4
buffer_load_format_xyzw v[8:11], v6, s[0:3], 0 offen
s_waitcnt vmcnt(0)
// alpha = a * ka + kb, colour premultiplied
v_mov_b32 v7, s12
v_mac_f32 v7, s11, v11
v_mov_b32 v11, v7
v_mul_f32 v8, v8, v11
v_mul_f32 v9, v9, v11
v_mul_f32 v10, v10, v11
.include "dest_and_blend.inc"
