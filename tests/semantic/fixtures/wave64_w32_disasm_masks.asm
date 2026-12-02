; Wave64 fragment shader whose VOPC/VOP2/VOP3/VOP3B mask and carry operands
; appear with Wave32 disassembly syntax (single SGPR names and vcc_lo).
; v0 = (10 < lane < 50), v1 = (lane >= 32), v2 = (lane >= 48 ? 21 : 10),
; v3 = bcnt1(10 < lane < 50) + bcnt1(lane >= 32) = 39 + 32 = 71.
v_mbcnt_lo_u32_b32 v10, -1, 0
v_mbcnt_hi_u32_b32 v10, -1, v10
v_cmp_gt_u32_e64 s8, v10, 10
v_cmp_lt_u32_e64 s26, v10, 50
s_and_b64 s[8:9], s[8:9], s[26:27]
v_cndmask_b32_e64 v0, 0, 1, s8
v_add_co_u32 v11, s20, v10, 0xffffffe0
v_add_co_ci_u32_e64 v1, s22, 0, 0, s20
v_cmp_ge_u32_e64 vcc_lo, v10, 48
v_cndmask_b32_e64 v12, 10, 20, vcc_lo
v_add_co_ci_u32_e32 v13, vcc_lo, 0, 0, vcc_lo
v_add_nc_u32_e32 v2, v12, v13
s_bcnt1_i32_b64 s30, s[8:9]
s_bcnt1_i32_b64 s31, s[20:21]
s_add_u32 s30, s30, s31
v_mov_b32_e32 v3, s30
exp mrt0 v0, v1, v2, v3 done vm
s_endpgm
