"""Wave32: vcc_hi (SGPR 107) is an independent 32-bit scalar register that can hold a lane mask.

RDNA2 ISA: in wave32 mode, VCC uses only vcc_lo (SGPR 106); vcc_hi (SGPR 107) is a free 32-bit SGPR.
Compute shaders in wave32 mode write 32-bit lane masks to vcc_hi via v_cmp_*_e64, s_*_saveexec_b32, and
bitwise SALU ops, and read them back in v_cndmask_b32_e64, s_bcnt1_i32_b32, and EXEC restores, while
keeping vcc_lo independent. Translated by tools/rdna2spirv.py and executed on 32 lanes with
tests/semantic/spirv_mini_interp.run_workgroup; no llvm-mc, GPU, or game data.
"""
import gc
import os
import struct
import sys
import tempfile
import unittest
import warnings

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
TOOLS_DIR = os.environ.get("GABRIELA_TOOLS_DIR") or os.path.join(ROOT, "tools")

sys.dont_write_bytecode = True
for p in (HERE, TOOLS_DIR):
    if p not in sys.path:
        sys.path.insert(0, p)

import rdna2spirv  # noqa: E402
import spirv_mini_interp as si  # noqa: E402

STUB_DXBC = b"DXBC" + bytes(24) + struct.pack("<I", 0) + bytes(4)
VSHARP = [0, 0, 0xFFFFFFFF, 0x31016FAC]  # s[0:3]: raw buffer


def translate_cs32(name, lines):
    with tempfile.TemporaryDirectory(prefix="gabriela_wave32_vcchi_") as tmp:
        os.mkdir(os.path.join(tmp, "disasm"))
        os.mkdir(os.path.join(tmp, "fssm"))
        src = os.path.join(tmp, "disasm", name + ".s")
        with open(src, "w", encoding="utf-8", newline="\n") as f:
            f.write(f"; {name} synthetic\n")
            for ins, nbytes in lines:
                enc = ",".join(["0x00"] * nbytes)
                f.write(f"\t{ins} ; encoding: [{enc}]\n")
        with open(os.path.join(tmp, name + ".dxbc"), "wb") as f:
            f.write(STUB_DXBC)
        with open(os.path.join(tmp, "fssm", name + ".fssm"), "wb") as f:
            # COMPUTE_PGM_RSRC2 0x8020: 16 user SGPRs, 32x1x1 threads.
            f.write(bytes(0x138) + struct.pack("<4I", 0x8020, 32, 1, 1))
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", ResourceWarning)
            spv = rdna2spirv.translate(src)
            gc.collect()
        return spv


def run_cs32(spv, s4=0, s5=0, n_out=64):
    pc = VSHARP + [s4 & 0xFFFFFFFF, s5 & 0xFFFFFFFF, 0, 0] + [0] * 24
    mem = si.run_workgroup(
        spv, 32, 32,
        inputs_for=lambda i: {"%wg_id": (0, 0, 0), "%local_id": (i, 0, 0), "%sg_lane": i},
        push_constants=pc, memory={},
    )
    return [mem[4 * i] for i in range(n_out)]


class TestWave32VccHiMask(unittest.TestCase):
    def tearDown(self):
        gc.collect()

    def test_vcmp_vcc_hi_independent_from_vcc_lo(self):
        """v_cmp_*_e64 vcc_hi writes %vcc_hi without clobbering vcc_lo, and v_cndmask reads each independently."""
        lines = [
            ("v_cmp_lt_u32_e64 vcc_lo, v0, 8", 8),      # lanes 0..7
            ("v_cmp_ge_u32_e64 vcc_hi, v0, 20", 8),     # lanes 20..31
            ("v_cndmask_b32_e64 v6, 10, 20, vcc_lo", 8),
            ("v_cndmask_b32_e64 v7, 30, 40, vcc_hi", 8),
            ("v_lshlrev_b32_e32 v5, 2, v0", 4),
            ("buffer_store_dword v6, v5, s[0:3], 0 offen", 8),
            ("buffer_store_dword v7, v5, s[0:3], 0 offen offset:128", 8),
            ("s_endpgm", 4),
        ]
        spvasm = translate_cs32("cs_vcmp_vcchi", lines)
        out = run_cs32(spvasm, n_out=64)
        for lane in range(32):
            self.assertEqual(out[lane], 20 if lane < 8 else 10, f"vcc_lo lane {lane}")
            self.assertEqual(out[32 + lane], 40 if lane >= 20 else 30, f"vcc_hi lane {lane}")

    def test_saveexec_and_bcnt1_on_vcc_hi(self):
        """s_and_saveexec_b32 vcc_hi saves EXEC to vcc_hi, restores EXEC, and s_bcnt1 counts active lanes."""
        lines = [
            ("v_cmp_lt_u32_e64 vcc_lo, v0, 12", 8),       # 12 lanes: 0..11
            ("v_mov_b32_e32 v6, 1", 4),
            ("s_and_saveexec_b32 vcc_hi, vcc_lo", 4),     # vcc_hi = old EXEC (all 32), EXEC = 0..11
            ("v_mov_b32_e32 v6, 2", 4),                   # only lanes 0..11 become 2
            ("s_mov_b32 exec_lo, vcc_hi", 4),             # restore all 32 lanes
            ("s_bcnt1_i32_b32 s20, vcc_hi", 4),           # 32
            ("s_bcnt1_i32_b32 s21, vcc_lo", 4),           # 12
            ("v_lshlrev_b32_e32 v5, 2, v0", 4),
            ("buffer_store_dword v6, v5, s[0:3], 0 offen", 8),
            ("v_mov_b32_e32 v7, s20", 4),
            ("buffer_store_dword v7, v5, s[0:3], 0 offen offset:128", 8),
            ("v_mov_b32_e32 v8, s21", 4),
            ("buffer_store_dword v8, v5, s[0:3], 0 offen offset:256", 8),
            ("s_endpgm", 4),
        ]
        spvasm = translate_cs32("cs_saveexec_vcchi", lines)
        out = run_cs32(spvasm, n_out=96)
        for lane in range(32):
            self.assertEqual(out[lane], 2 if lane < 12 else 1, f"masked valu lane {lane}")
            self.assertEqual(out[32 + lane], 32, f"bcnt1(vcc_hi) lane {lane}")
            self.assertEqual(out[64 + lane], 12, f"bcnt1(vcc_lo) lane {lane}")

    def test_plain_data_vcc_hi_used_as_mask_src(self):
        """Plain-data vcc_hi in wave32 extracts bit (lane & 31) when used as a mask operand."""
        lines = [
            ("s_mov_b32 vcc_hi, s4", 4),                  # plain 32-bit bitmask in vcc_hi
            ("v_cndmask_b32_e64 v6, 7, 9, vcc_hi", 8),
            ("v_lshlrev_b32_e32 v5, 2, v0", 4),
            ("buffer_store_dword v6, v5, s[0:3], 0 offen", 8),
            ("s_endpgm", 4),
        ]
        spvasm = translate_cs32("cs_plain_vcchi", lines)
        mask = 0xA5A500FF
        out = run_cs32(spvasm, s4=mask, n_out=32)
        for lane in range(32):
            self.assertEqual(out[lane], 9 if ((mask >> lane) & 1) else 7, f"lane {lane}")


if __name__ == "__main__":
    unittest.main()
