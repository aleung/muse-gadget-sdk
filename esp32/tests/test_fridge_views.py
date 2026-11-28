# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

from __future__ import annotations

import os
import shutil
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def _cc_command() -> list[str]:
    cmd = shlex.split(os.environ.get("CC", "cc"))
    if not cmd or shutil.which(cmd[0]) is None:
        raise unittest.SkipTest("C compiler not available")
    return cmd


def _sanitizer_flags(cc: list[str], tmp: Path) -> list[str]:
    flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    probe = tmp / "asan_probe"
    proc = subprocess.run(
        [*cc, "-x", "c", "-std=c11", *flags, "-o", str(probe), "-"],
        input=b"int main(void) { return 0; }\n",
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if proc.returncode != 0:
        return []
    run = subprocess.run(
        [str(probe)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1"},
    )
    return flags if run.returncode == 0 else []


class FridgeViewsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        out = Path(cls.temp.name)
        cc = _cc_command()
        cmd = [
            *cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            *_sanitizer_flags(cc, out),
            "-I",
            str(ROOT / "main"),
            str(ROOT / "tests/fridge_views_harness.c"),
            str(ROOT / "main/fridge_views.c"),
            "-o",
            str(out / "fridge_views"),
        ]
        compiled = subprocess.run(cmd, capture_output=True, text=True)
        if compiled.returncode:
            raise AssertionError(compiled.stdout + compiled.stderr)
        cls.bin = out / "fridge_views"

    def test_harness(self):
        result = subprocess.run(
            [str(self.bin)], capture_output=True, text=True
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("checks passed", result.stdout)

    def test_wiring(self):
        cmake = (ROOT / "main/CMakeLists.txt").read_text()
        self.assertIn('"fridge_views.c"', cmake)
        self.assertIn('"fridge_pull.c"', cmake)
        kconfig = (ROOT / "main/Kconfig.projbuild").read_text()
        self.assertIn("config HOMEHUB_FRIDGE_VIEWS_PATH", kconfig)
        self.assertIn(
            'default "workspace/fridge-display/agent/renderer/schemes/views.json"',
            kconfig,
        )
        pull = (ROOT / "main/fridge_pull.c").read_text()
        self.assertIn("fridge_manifest_parse", pull)
        self.assertIn("fridge_manifest_parse_meta", pull)
        self.assertIn("fridge_strip_note_manifest", pull)
        self.assertIn("fridge_pull_step_view", pull)
        header = (ROOT / "main/fridge_pull.h").read_text()
        self.assertIn("void fridge_pull_step_view(int step);", header)


if __name__ == "__main__":
    unittest.main()
