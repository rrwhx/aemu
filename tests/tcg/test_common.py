"""Exercise the differential runner without a cross compiler or a reference build."""
from contextlib import redirect_stderr
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import common


class DifferentialTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name).resolve() / "tcg runs"
        env = patch.dict(os.environ, AEMU_TCG_WORK=str(self.root))
        env.start()
        self.addCleanup(env.stop)

    def test_default_workspace(self):
        del os.environ["AEMU_TCG_WORK"]
        with common.workspace() as work:
            self.assertEqual(work.parent, Path(tempfile.gettempdir()).resolve())
        self.assertFalse(work.exists())

    def test_mask_and_cleanup(self):
        with common.workspace() as work:
            self.assertEqual(work.parent, self.root)
            ref, guest = work / "ref.py", work / "guest.py"
            ref.write_text("print('ab')")
            guest.write_text("print('ax')")
            count = common.compare(guest, sys.executable, sys.executable, 1, 3, str,
                                   reference_guest=ref, normalize=lambda _, data: data[:1])
            self.assertEqual(count, 1)
        self.assertFalse(list(self.root.iterdir()))

    def test_failure_and_replay(self):
        with redirect_stderr(io.StringIO()), self.assertRaisesRegex(SystemExit, "record 1"):
            with common.workspace() as work:
                ref, guest = work / "ref file.py", work / "test file.py"
                ref.write_text("print('ab')")
                guest.write_text("print('ax')")
                common.compare(guest, sys.executable, sys.executable, 3, 1, str, reference_guest=ref)
        self.assertIn("record 1", (work / "failure.txt").read_text())
        (work / "actual.bin").unlink()
        subprocess.run(["sh", guest.with_suffix(".replay.sh")], check=True)
        self.assertEqual((work / "reference.bin").read_bytes(), b"ab\n")
        self.assertEqual((work / "actual.bin").read_bytes(), b"ax\n")

    def test_partial_records(self):
        with redirect_stderr(io.StringIO()), self.assertRaisesRegex(SystemExit, "received 3/4 bytes"):
            with common.workspace() as work:
                guest = work / "guest.py"
                guest.write_text("print('ab')")
                common.records(guest, sys.executable, sys.executable, 2, 2)


if __name__ == "__main__":
    unittest.main()
