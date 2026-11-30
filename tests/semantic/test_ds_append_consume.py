"""Check the LDS counter and returned value in each invocation of a wave."""
from pathlib import Path
import unittest

from saveexec_run import VSHARP, fssm
from spirv_mini_interp import run_workgroup
from support import rdna2spirv, translate_listing, translate_lines


class DsAppendConsume(unittest.TestCase):
    def test_one_atomic_per_wave(self):
        fixture = Path(__file__).with_name("fixtures") / "ds_append_consume.asm"
        text = fixture.read_text(encoding="utf-8")
        cases = [(32, 0, "ds_append"), (32, 0xf0f0, "ds_append"),
                 (64, 0x8000_0001_0000_0000, "ds_consume"), (64, 0x8000_0000_0000_0003, "ds_append")]
        for wave, mask, op in cases:
            with self.subTest(wave=wave, mask=hex(mask), op=op):
                header = bytearray(fssm(wave))
                mask_setup = f"s_mov_b32 exec_lo, {mask & 0xffffffff:#x}"
                restore = "s_mov_b32 exec_lo, -1"
                if wave == 64:
                    mask_setup += f"\n\ts_mov_b32 exec_hi, {mask >> 32:#x}"
                    restore = "s_mov_b64 exec, -1"
                else:
                    header[0xd4] = 0x20
                listing = text.replace("@mask@", mask_setup).replace("@op@", op).replace("@restore@", restore)
                spv = translate_listing("cs_ds_append_consume", listing.encode(), fssm=bytes(header))
                words = run_workgroup(
                    spv, wave, wave,
                    inputs_for=lambda lane: {"%wg_id": (0, 0, 0), "%local_id": (lane, 0, 0), "%sg_lane": lane},
                    push_constants=VSHARP + [0] * 28, memory={},
                )
                count = mask.bit_count()
                expected = 100 + (count if op == "ds_append" else -count)
                for lane in range(wave):
                    self.assertEqual(words[8 * lane], 100 if mask >> lane & 1 else 0xdead)
                    self.assertEqual(words[8 * lane + 4], expected)

    def test_gds_unsupported(self):
        with self.assertRaisesRegex(rdna2spirv.Unsupported, "ds_append operands or GDS"):
            translate_lines("cs_ds_append_gds", ["ds_append v8 gds", "s_endpgm"], fssm=fssm())
