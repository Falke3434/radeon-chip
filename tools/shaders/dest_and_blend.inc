// ---- destination texel: v2/v3 = x + 0.5, y + 0.5 ----
v_cvt_u32_f32 v12, v2
v_cvt_u32_f32 v13, v3
v_mad_u32_u24 v12, v13, s24, v12      // y * pitch_px + x
v_lshlrev_b32 v12, 2, v12
buffer_load_format_xyzw v[12:15], v12, s[16:19], 0 offen
s_waitcnt vmcnt(0)
// v8..v11 = premultiplied source (rgb * Sa, Sa); destination premultiplied
v_mul_f32 v12, v12, v15
v_mul_f32 v13, v13, v15
v_mul_f32 v14, v14, v15
// Fs = k0 + kA * Sa + kD * Da (v16), Fd likewise (v17)
v_mov_b32 v16, s27
v_mac_f32 v16, s28, v11
v_mac_f32 v16, s29, v15
v_mov_b32 v17, s30
v_mac_f32 v17, s31, v11
v_mac_f32 v17, s32, v15
// S * Fs, D * Fd
v_mul_f32 v8, v8, v16
v_mul_f32 v9, v9, v16
v_mul_f32 v10, v10, v16
v_mul_f32 v11, v11, v16
v_mul_f32 v12, v12, v17
v_mul_f32 v13, v13, v17
v_mul_f32 v14, v14, v17
v_mul_f32 v15, v15, v17
s_cmp_eq_u32 s25, 2
s_cbranch_scc1 BL_MIN
s_cmp_eq_u32 s25, 3
s_cbranch_scc1 BL_MAX
v_add_f32 v8, v8, v12 clamp
v_add_f32 v9, v9, v13 clamp
v_add_f32 v10, v10, v14 clamp
v_add_f32 v11, v11, v15 clamp
s_branch BL_OUT
BL_MIN:
v_min_f32 v8, v8, v12
v_min_f32 v9, v9, v13
v_min_f32 v10, v10, v14
v_min_f32 v11, v11, v15
s_branch BL_OUT
BL_MAX:
v_max_f32 v8, v8, v12
v_max_f32 v9, v9, v13
v_max_f32 v10, v10, v14
v_max_f32 v11, v11, v15
BL_OUT:
exp mrt0 v8, v9, v10, v11 done vm
s_endpgm
