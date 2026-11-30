; Wave64. Each lane stores its VCC bit and five identical scalar results.
	v_mbcnt_lo_u32_b32 v1, -1, 0
	v_mbcnt_hi_u32_b32 v1, -1, v1
	s_cmp_eq_u32 0, 0
	s_bitreplicate_b64_b32 vcc, 0x80010001
	s_flbit_i32_b64 s10, vcc
	s_bitreplicate_b64_b32 s[12:13], vcc_hi
	s_bitreplicate_b64_b32 exec, 0x00010001
	s_flbit_i32_b64 s11, exec
	s_cselect_b32 s14, 1, 0
	s_mov_b64 exec, -1
	v_cndmask_b32_e64 v2, 0, 1, vcc
	v_mov_b32_e32 v3, s10
	v_mov_b32_e32 v4, s11
	v_mov_b32_e32 v5, s12
	v_mov_b32_e32 v6, s13
	v_mov_b32_e32 v7, s14
	v_lshlrev_b32_e32 v21, 5, v1
	buffer_store_dword v2, v21, s[0:3], 0 offen
	buffer_store_dword v3, v21, s[0:3], 0 offen offset:4
	buffer_store_dword v4, v21, s[0:3], 0 offen offset:8
	buffer_store_dword v5, v21, s[0:3], 0 offen offset:12
	buffer_store_dword v6, v21, s[0:3], 0 offen offset:16
	buffer_store_dword v7, v21, s[0:3], 0 offen offset:20
	s_endpgm
