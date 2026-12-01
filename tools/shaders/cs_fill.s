// compute fill: one dword per thread, 64 threads per group, group (x, y) =
// (64-dword column block, row).  User SGPRs: s[0:3] V# of the surface
// (raw dwords), s4 pitch in bytes, s5 byte offset of the first dword of
// row 0, s6 dwords per row, s7 the dword to store; s8 = group x, s9 = group y
s_lshl_b32 s10, s8, 6
v_add_i32 v1, vcc, s10, v0            // column (dword)
v_cmp_gt_u32 vcc, s6, v1
s_and_saveexec_b64 s[12:13], vcc
s_cbranch_execz DONE
s_mul_i32 s11, s9, s4
s_add_u32 s11, s11, s5                // row start
v_lshlrev_b32 v2, 2, v1
v_add_i32 v2, vcc, s11, v2
v_mov_b32 v3, s7
buffer_store_dword v3, v2, s[0:3], 0 offen
DONE:
s_endpgm
