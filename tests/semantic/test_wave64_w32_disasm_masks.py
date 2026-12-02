"""Regression tests for Wave64 VALU mask/carry widening from Wave32-mode disassembly.

Disassemblers run without -mattr=+wavefrontsize64 print Wave64 VOPC, VOP2, VOP3, and VOP3B
mask/carry operands as single SGPRs (sN) or vcc_lo/exec_lo even though the hardware encoding
is identical and Wave64 execution reads/writes 64-lane pairs (s[N:N+1], vcc, exec).
Standard library only; no LLVM, no GPU, no game files.

    python -I tests/semantic/test_wave64_w32_disasm_masks.py -v
"""
import os
import struct
import sys
import unittest
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import spirv_wave_interp as wi  # noqa: E402
from support import STUB_DXBC, rdna2spirv, translate_lines, translate_listing  # noqa: E402


def fssm_wave_header(wave32: bool) -> bytes:
    hdr = bytearray(0x148)
    hdr[:4] = b"FSSM"
    struct.pack_into("<I", hdr, 0xD4, 0x20 if wave32 else 0)
    return bytes(hdr)


class Wave64W32DisasmMasksTest(unittest.TestCase):
    def test_fixture_all_64_lanes_and_upper_half_bcnt(self) -> None:
        fixture = Path(HERE) / "fixtures" / "wave64_w32_disasm_masks.asm"
        lines = [line for line in fixture.read_text(encoding="utf-8").splitlines()
                 if line and not line.startswith(";")]
        text = "; ps_wave64_w32_disasm_masks\n" + "".join(f"\t{ln}\n" for ln in lines)
        spv = translate_listing("ps_wave64_w32_disasm_masks", text.encode("utf-8"), dxbc=STUB_DXBC,
                                fssm=fssm_wave_header(wave32=False))
        self.assertTrue(rdna2spirv.translate.last_gen.wave64)
        res = wi.run_wave(spv, wave=64)
        outputs = res["outputs"]
        self.assertEqual(len(outputs), 64)
        for lane in range(64):
            want = (
                int(10 < lane < 50),
                int(lane >= 32),
                21 if lane >= 48 else 10,
                71,
            )
            self.assertEqual(outputs[lane]["%out_mrt0"], want, f"lane {lane}")

    def test_vcc_lo_and_sgpr_w32_disasm_in_same_shader_matches_w64_syntax(self) -> None:
        w32_lines = [
            "v_mbcnt_lo_u32_b32 v10, -1, 0",
            "v_mbcnt_hi_u32_b32 v10, -1, v10",
            "v_cmp_gt_u32_e64 s8, v10, 35",
            "v_cndmask_b32_e64 v0, 5, 9, s8",
            "v_add_co_u32 v1, s20, v10, 0xffffffc8",
            "v_cmp_lt_u32_e64 vcc_lo, v10, 60",
            "v_cndmask_b32_e64 v2, 0, 1, vcc_lo",
            "s_bcnt1_i32_b64 s24, s[20:21]",
            "v_mov_b32_e32 v3, s24",
            "exp mrt0 v0, v1, v2, v3 done vm",
            "s_endpgm",
        ]
        w64_lines = [
            "v_mbcnt_lo_u32_b32 v10, -1, 0",
            "v_mbcnt_hi_u32_b32 v10, -1, v10",
            "v_cmp_gt_u32_e64 s[8:9], v10, 35",
            "v_cndmask_b32_e64 v0, 5, 9, s[8:9]",
            "v_add_co_u32 v1, s[20:21], v10, 0xffffffc8",
            "v_cmp_lt_u32_e64 vcc, v10, 60",
            "v_cndmask_b32_e64 v2, 0, 1, vcc",
            "s_bcnt1_i32_b64 s24, s[20:21]",
            "v_mov_b32_e32 v3, s24",
            "exp mrt0 v0, v1, v2, v3 done vm",
            "s_endpgm",
        ]
        hdr = fssm_wave_header(wave32=False)
        spv_from_w32 = translate_lines("ps_w32_syntax", w32_lines, fssm=hdr)
        spv_from_w64 = translate_lines("ps_w32_syntax", w64_lines, fssm=hdr)
        self.assertEqual(spv_from_w32, spv_from_w64)

    def test_normalize_wave64_masks_edge_cases(self) -> None:
        insns = [
            # Odd SGPR encoded in VOP3 SDST aligns to even pair like hardware/LLVM.
            {"op": "v_cmp_lt_i32_e64", "args": [{"k": "sgpr", "r": 27, "n": 1}, {"k": "imm", "v": 0}, {"k": "vgpr", "r": 1, "n": 1}], "mods": []},
            # exec_lo in VOP3 compare / v_cmpx 3-arg form widens to exec; 2-arg v_cmpx leaves vgpr untouched.
            {"op": "v_cmpx_gt_u32_e32", "args": [{"k": "sgpr", "r": 4, "n": 1}, {"k": "vgpr", "r": 2, "n": 1}], "mods": []},
            {"op": "v_cmpx_gt_u32_e64", "args": [{"k": "special", "t": "exec_lo"}, {"k": "sgpr", "r": 4, "n": 1}, {"k": "vgpr", "r": 2, "n": 1}], "mods": []},
            # v_cndmask widens ONLY src2 (index 3); scalar src0 keeps n=1, immediate src2 stays imm.
            {"op": "v_cndmask_b32_e64", "args": [{"k": "vgpr", "r": 0, "n": 1}, {"k": "sgpr", "r": 27, "n": 1}, {"k": "imm", "v": 0}, {"k": "sgpr", "r": 10, "n": 1}], "mods": []},
            {"op": "v_cndmask_b32_e64", "args": [{"k": "vgpr", "r": 1, "n": 1}, {"k": "vgpr", "r": 2, "n": 1}, {"k": "vgpr", "r": 3, "n": 1}, {"k": "imm", "v": 0}], "mods": []},
            # Short 3-arg v_add_co_ci_u32 keeps src0 SGPR at n=1; 5-arg widens carry out and carry in.
            {"op": "v_add_co_ci_u32", "args": [{"k": "vgpr", "r": 0, "n": 1}, {"k": "sgpr", "r": 4, "n": 1}, {"k": "vgpr", "r": 1, "n": 1}], "mods": []},
            {"op": "v_add_co_ci_u32_e64", "args": [{"k": "vgpr", "r": 0, "n": 1}, {"k": "sgpr", "r": 20, "n": 1}, {"k": "vgpr", "r": 1, "n": 1}, {"k": "vgpr", "r": 2, "n": 1}, {"k": "special", "t": "vcc_lo"}], "mods": []},
            # v_mad_u64_u32 and v_div_scale_f32 widen sdst (index 1).
            {"op": "v_mad_u64_u32", "args": [{"k": "vgpr", "r": 0, "n": 2}, {"k": "sgpr", "r": 12, "n": 1}, {"k": "vgpr", "r": 2, "n": 1}, {"k": "vgpr", "r": 3, "n": 1}, {"k": "vgpr", "r": 4, "n": 2}], "mods": []},
            {"op": "v_div_scale_f32", "args": [{"k": "vgpr", "r": 0, "n": 1}, {"k": "sgpr", "r": 14, "n": 1}, {"k": "vgpr", "r": 1, "n": 1}, {"k": "vgpr", "r": 2, "n": 1}, {"k": "vgpr", "r": 3, "n": 1}], "mods": []},
        ]
        got = rdna2spirv.normalize_wave64_masks(insns)
        self.assertEqual(got[0]["args"][0], {"k": "sgpr", "r": 26, "n": 2})
        self.assertEqual(got[1]["args"][0], {"k": "sgpr", "r": 4, "n": 1})
        self.assertEqual(got[2]["args"][0], {"k": "special", "t": "exec"})
        self.assertEqual(got[3]["args"][1], {"k": "sgpr", "r": 27, "n": 1})
        self.assertEqual(got[3]["args"][3], {"k": "sgpr", "r": 10, "n": 2})
        self.assertEqual(got[4]["args"][3], {"k": "imm", "v": 0})
        self.assertEqual(got[5]["args"][1], {"k": "sgpr", "r": 4, "n": 1})
        self.assertEqual(got[6]["args"][1], {"k": "sgpr", "r": 20, "n": 2})
        self.assertEqual(got[6]["args"][4], {"k": "special", "t": "vcc"})
        self.assertEqual(got[7]["args"][1], {"k": "sgpr", "r": 12, "n": 2})
        self.assertEqual(got[8]["args"][1], {"k": "sgpr", "r": 14, "n": 2})


if __name__ == "__main__":
    unittest.main()
