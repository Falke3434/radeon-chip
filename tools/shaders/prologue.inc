// ---- scalar prologue: unpack the user SGPRs ----
s_mov_b32 s16, s13                    // dst V#: base low
s_and_b32 s17, s14, 0xff              // base bits 39:32, stride 0
s_mov_b32 s18, -1                     // num_records
s_bfe_u32 s19, s14, 0xc0008           // DST_SEL fields (s14 bits 19:8)
s_or_b32 s19, s19, 0x50000            // NUM_FORMAT UNORM, DATA_FORMAT 8_8_8_8
s_and_b32 s20, s9, 0xffff             // first source column
s_lshr_b32 s21, s9, 16                // last source column
s_and_b32 s22, s10, 0xffff            // first source row
s_lshr_b32 s23, s10, 16               // last source row
s_and_b32 s24, s15, 0xffff            // destination pitch in pixels
s_bfe_u32 s25, s15, 0x20010           // comb: 0 add, 2 min, 3 max
s_bfe_u32 s26, s14, 0x20014
s_cmp_eq_u32 s26, 1
s_cselect_b32 s27, 1.0, 0
s_cmp_eq_u32 s26, 2
s_cselect_b32 s27, -1.0, s27          // Fs k0
s_bfe_u32 s26, s14, 0x20016
s_cmp_eq_u32 s26, 1
s_cselect_b32 s28, 1.0, 0
s_cmp_eq_u32 s26, 2
s_cselect_b32 s28, -1.0, s28          // Fs kA
s_bfe_u32 s26, s14, 0x20018
s_cmp_eq_u32 s26, 1
s_cselect_b32 s29, 1.0, 0
s_cmp_eq_u32 s26, 2
s_cselect_b32 s29, -1.0, s29          // Fs kD
s_bfe_u32 s26, s14, 0x2001a
s_cmp_eq_u32 s26, 1
s_cselect_b32 s30, 1.0, 0
s_cmp_eq_u32 s26, 2
s_cselect_b32 s30, -1.0, s30          // Fd k0
s_bfe_u32 s26, s14, 0x2001c
s_cmp_eq_u32 s26, 1
s_cselect_b32 s31, 1.0, 0
s_cmp_eq_u32 s26, 2
s_cselect_b32 s31, -1.0, s31          // Fd kA
s_bfe_u32 s26, s14, 0x2001e
s_cmp_eq_u32 s26, 1
s_cselect_b32 s32, 1.0, 0
s_cmp_eq_u32 s26, 2
s_cselect_b32 s32, -1.0, s32          // Fd kD
