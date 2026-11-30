; The LDS counter starts at 100. An inactive invocation keeps its 0xdead sentinel.
	v_mov_b32 v1, 0
	v_mov_b32 v2, 100
	v_mov_b32 v8, 0xdead
	v_cmpx_eq_u32_e32 0, v0
	ds_write_b32 v1, v2 offset:8
	@mask@
	s_mov_b32 m0, 0x100
	@op@ v8 offset:8
	@restore@
	ds_read_b32 v9, v1 offset:8
	v_lshlrev_b32 v21, 3, v0
	buffer_store_dwordx2 v[8:9], v21, s[0:3], 0 offen
	s_endpgm
