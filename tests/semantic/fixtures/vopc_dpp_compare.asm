v_mbcnt_lo_u32_b32 v0, -1, 0
v_cvt_f32_u32 v1, v0
v_cmp_gt_f32_dpp vcc_lo, v1, v1 quad_perm:[1,0,3,2] row_mask:0xf bank_mask:0xf bound_ctrl:1
v_cndmask_b32 v6, 0, 1, vcc_lo
v_mov_b32 v5, 0
exp pos0 v5, v5, v5, v5 done
exp param0 v6, v5, v5, v5
s_endpgm
