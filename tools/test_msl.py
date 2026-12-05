#!/usr/bin/env python3
"""The Metal shaders are the ones the Vulkan layer's SPIR-V gives (tools/gen_msl.py --check): a shader changed in its
GLSL and SPIR-V header without running gen_msl.py again fails here, on any system, without spirv-cross."""
import os, subprocess, sys, unittest

HERE = os.path.dirname(os.path.abspath(__file__))


class Msl(unittest.TestCase):
    def test_every_metal_shader_is_made_from_its_spirv(self):
        r = subprocess.run([sys.executable, os.path.join(HERE, "gen_msl.py"), "--check"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_every_module_has_a_metal_twin(self):
        sys.path.insert(0, HERE)
        import gen_msl
        names = [a for a, _h, _s in gen_msl.modules()]
        self.assertGreaterEqual(len(names), 17)
        for a in names:
            self.assertTrue(os.path.isfile(os.path.join(gen_msl.OUT, a + ".metal")), a)


if __name__ == "__main__":
    unittest.main()
