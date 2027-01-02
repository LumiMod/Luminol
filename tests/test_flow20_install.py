import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import install_flow20 as installer


class InstallTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.card, self.build, self.backups = root / "card", root / "out", root / "backup"
        (self.card / "DCIM").mkdir(parents=True)
        (self.card / "MODS").mkdir()
        (self.build / "mods").mkdir(parents=True)
        self.files = {"S5_DK.BIN": b"old", "MODS/lumixlab.s5p": b"network",
                      "MODS/LIST.TXT": b"lumixlab.s5p\r\nRANGE.S5P\r\npbbatch.s5p\r\n# flow20.s5p\r\n",
                      "DCIM/test.JPG": b"photo"}
        for name, data in self.files.items():
            (self.card / name).write_bytes(data)
        (self.build / "mods/flow20.s5p").write_bytes(b"plugin")
        (self.build / "S5_DK.BIN").write_bytes(b"new")

    def install(self):
        installer.install(self.card, self.build, self.backups)

    def test_repeat(self):
        self.install()
        backup, = self.backups.iterdir()
        self.assertEqual((backup / "MODS/LIST.TXT").read_bytes(), self.files["MODS/LIST.TXT"])
        self.install()
        active = [x for x in (self.card / "MODS/LIST.TXT").read_text().splitlines() if not x.startswith("#")]
        self.assertEqual(active, ["lumixlab.s5p", "flow20.s5p"])
        for name in ("MODS/lumixlab.s5p", "DCIM/test.JPG"):
            self.assertEqual((self.card / name).read_bytes(), self.files[name])

    def test_rollback(self):
        original = installer.replace

        def fail_once(path, data):
            if path == self.card / "S5_DK.BIN" and data == b"new":
                raise IOError("simulated write failure")
            original(path, data)

        with patch.object(installer, "replace", fail_once), self.assertRaises(IOError):
            self.install()
        for name, data in self.files.items():
            self.assertEqual((self.card / name).read_bytes(), data)
        self.assertFalse((self.card / "MODS/flow20.s5p").exists())

    def test_missing_list(self):
        (self.card / "MODS/LIST.TXT").unlink()
        with self.assertRaises(ValueError):
            self.install()
        self.assertEqual((self.card / "S5_DK.BIN").read_bytes(), b"old")


if __name__ == "__main__":
    unittest.main()
