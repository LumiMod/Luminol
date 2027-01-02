"""Host checks for the optional video LUT generator. Only uses synthetic inputs."""
from pathlib import Path
import sys
import tempfile
import unittest

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from vidlut.generate import GRID, INDEX, _normal, _read, _sample


class CubeInputTests(unittest.TestCase):
    def test_grid_and_channel_order(self):
        self.assertEqual(len(set(map(tuple, GRID))), 729)
        np.testing.assert_array_equal(INDEX[tuple((GRID // 32).T)], np.arange(729))
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "01.cube"
            # .cube's red index moves fastest. Test an identity and a non-symmetric color.
            for size in (17, 33):
                rgb = np.indices((size,) * 3)[::-1].reshape(3, -1).T / (size - 1)
                np.savetxt(path, rgb, comments="", header='TITLE "test"\nLUT_3D_SIZE ' + str(size))
                result = _read(path.parent, 1)
                colors = np.array([[24, 179, 237], [0, 255, 0], [255, 255, 255]])
                np.testing.assert_allclose(_sample(result, colors), colors, atol=1e-6)
                np.testing.assert_array_equal(_normal(result), GRID.clip(0, 255))

    def test_reject_malformed_input(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            header = "LUT_3D_SIZE 17\n"
            body = "0 0 0\n" * 17**3
            for bad in (header, body, header + header + body, header + body + "0 0 0\n",
                        header + "DOMAIN_MAX 2 2 2\n" + body, header + body.replace("0", "nan", 1)):
                (root / "01.cube").write_text(bad, encoding="utf8")
                with self.assertRaises(ValueError):
                    _read(root, 1)
            (root / "21.cube").write_text(header + body, encoding="utf8")
            with self.assertRaises(ValueError):
                _read(root, 21)  # Direct V-Log inputs require a 33-cube.
            with self.assertRaises(ValueError):
                _read(root, 24)


if __name__ == "__main__":
    unittest.main()
