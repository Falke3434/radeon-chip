.include "prologue.inc"
// ---- source, bilinear: u = pos * step + offset - 0.5 ----
v_mov_b32 v4, s7
v_mac_f32 v4, s5, v2
v_mov_b32 v5, s8
v_mac_f32 v5, s6, v3
v_subrev_f32 v4, 0.5, v4
v_subrev_f32 v5, 0.5, v5
v_floor_f32 v6, v4
v_floor_f32 v7, v5
v_sub_f32 v4, v4, v6                  // fraction x
v_sub_f32 v5, v5, v7                  // fraction y
v_cvt_i32_f32 v6, v6                  // x0
v_cvt_i32_f32 v7, v7                  // y0
v_add_i32 v18, vcc, 1, v6             // x1
v_add_i32 v19, vcc, 1, v7             // y1
v_max_i32 v6, s20, v6
v_min_i32 v6, s21, v6
v_max_i32 v18, s20, v18
v_min_i32 v18, s21, v18
v_max_i32 v7, s22, v7
v_min_i32 v7, s23, v7
v_max_i32 v19, s22, v19
v_min_i32 v19, s23, v19
v_lshlrev_b32 v6, 2, v6
v_lshlrev_b32 v18, 2, v18
v_mad_u32_u24 v20, v7, s4, v6         // (x0, y0)
v_mad_u32_u24 v21, v7, s4, v18        // (x1, y0)
v_mad_u32_u24 v22, v19, s4, v6        // (x0, y1)
v_mad_u32_u24 v23, v19, s4, v18       // (x1, y1)
buffer_load_format_xyzw v[24:27], v20, s[0:3], 0 offen
buffer_load_format_xyzw v[28:31], v21, s[0:3], 0 offen
buffer_load_format_xyzw v[32:35], v22, s[0:3], 0 offen
buffer_load_format_xyzw v[36:39], v23, s[0:3], 0 offen
s_waitcnt vmcnt(0)
// premultiply each texel
v_mul_f32 v24, v24, v27
v_mul_f32 v25, v25, v27
v_mul_f32 v26, v26, v27
v_mul_f32 v28, v28, v31
v_mul_f32 v29, v29, v31
v_mul_f32 v30, v30, v31
v_mul_f32 v32, v32, v35
v_mul_f32 v33, v33, v35
v_mul_f32 v34, v34, v35
v_mul_f32 v36, v36, v39
v_mul_f32 v37, v37, v39
v_mul_f32 v38, v38, v39
// top = t00 + fx * (t10 - t00), bottom likewise, then vertical
v_sub_f32 v28, v28, v24
v_sub_f32 v29, v29, v25
v_sub_f32 v30, v30, v26
v_sub_f32 v31, v31, v27
v_mac_f32 v24, v28, v4
v_mac_f32 v25, v29, v4
v_mac_f32 v26, v30, v4
v_mac_f32 v27, v31, v4
v_sub_f32 v36, v36, v32
v_sub_f32 v37, v37, v33
v_sub_f32 v38, v38, v34
v_sub_f32 v39, v39, v35
v_mac_f32 v32, v36, v4
v_mac_f32 v33, v37, v4
v_mac_f32 v34, v38, v4
v_mac_f32 v35, v39, v4
v_sub_f32 v32, v32, v24
v_sub_f32 v33, v33, v25
v_sub_f32 v34, v34, v26
v_sub_f32 v35, v35, v27
v_mac_f32 v24, v32, v5
v_mac_f32 v25, v33, v5
v_mac_f32 v26, v34, v5
v_mac_f32 v27, v35, v5
// SrcAlpha modulation (premultiplied: all four channels times ka)
v_mul_f32 v8, s11, v24
v_mul_f32 v9, s11, v25
v_mul_f32 v10, s11, v26
v_mul_f32 v11, s11, v27
.include "dest_and_blend.inc"
