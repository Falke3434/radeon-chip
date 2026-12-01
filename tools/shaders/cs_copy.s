// compute copy: one dword per thread.  User SGPRs: s[0:3] V# destination,
// s[4:7] V# source, s8 destination pitch, s9 source pitch, s10 destination
// byte offset of row 0, s11 source byte offset of row 0, s12 dwords per row;
// s13 = group x, s14 = group y
s_lshl_b32 s15, s13, 6
v_add_i32 v1, vcc, s15, v0
v_cmp_gt_u32 vcc, s12, v1
s_and_saveexec_b64 s[18:19], vcc
s_cbranch_execz DONE
v_lshlrev_b32 v1, 2, v1
s_mul_i32 s16, s14, s9
s_add_u32 s16, s16, s11
v_add_i32 v2, vcc, s16, v1            // source byte offset
s_mul_i32 s17, s14, s8
s_add_u32 s17, s17, s10
v_add_i32 v3, vcc, s17, v1            // destination byte offset
buffer_load_dword v4, v2, s[4:7], 0 offen
s_waitcnt vmcnt(0)
buffer_store_dword v4, v3, s[0:3], 0 offen
DONE:
s_endpgm
