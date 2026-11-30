"""Scalar operations that reconstruct a mask word or write a bit per lane."""

from pathlib import Path
import unittest

from saveexec_run import VSHARP, fssm
from spirv_mini_interp import run_workgroup
from support import translate_listing


class ScalarLaneMasks(unittest.TestCase):
    def test_wave64(self):
        fixture = Path(__file__).with_name("fixtures") / "scalar_lane_masks.asm"
        spv = translate_listing("cs_scalar_lane_masks", fixture.read_bytes(), fssm=fssm())
        words = run_workgroup(
            spv, 64, 64,
            inputs_for=lambda lane: {"%wg_id": (0, 0, 0), "%local_id": (lane, 0, 0), "%sg_lane": lane},
            push_constants=VSHARP + [0] * 28, memory={},
        )
        for lane in range(64):
            with self.subTest(lane=lane):
                self.assertEqual(
                    [words[lane * 32 + offset] for offset in range(0, 24, 4)],
                    [(0x80010001 >> (lane // 2)) & 1, 0, 30, 0xF, 0xF0000000, 1],
                )


if __name__ == "__main__":
    unittest.main()
