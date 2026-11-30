"""Decode a synthetic DPP compare and check the result in every lane."""
from pathlib import Path
import struct
import sys
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import support
import rdna2_decode
import spirv_wave_interp


class DppCompare(unittest.TestCase):
    def setUp(self):
        self.lines = (HERE / "fixtures" / "vopc_dpp_compare.asm").read_text(encoding="utf-8").splitlines()

    def test_decode_and_compare(self):
        # VOPC gt_f32 with DPP16 and vsrc1=v1, followed by swapped quad lanes of v1.
        words = struct.pack("<3I", 0x7C0802FA, 0xFF08B101, 0xBF810000)
        asm, bad = rdna2_decode.disasm_bytes(words, mcpu="gfx1013", wave32=True)
        decoded = [" ".join(line.split(";", 1)[0].split()) for line in asm.splitlines() if "encoding" in line]
        self.assertEqual((decoded, bad), ([self.lines[2], self.lines[-1]], 0))

        spirv = support.translate_lines("vs_vopc_dpp_compare", self.lines)
        result = spirv_wave_interp.run_wave(
            spirv, wave=32,
            builtins={"VertexIndex": lambda lane: lane, "InstanceIndex": lambda lane: 0},
        )
        words = [lane["%out_param0"][0] for lane in result["outputs"]]
        self.assertEqual(words, [1, 0] * 16)

    def test_refuses_partial_mask(self):
        self.lines[2] = self.lines[2].replace("bank_mask:0xf", "bank_mask:0x7")
        with self.assertRaisesRegex(support.rdna2spirv.Unsupported, "DPP leaves unwritten"):
            support.translate_lines("vs_vopc_dpp_compare", self.lines)


if __name__ == "__main__":
    unittest.main()
