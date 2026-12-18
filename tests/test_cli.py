from __future__ import annotations

import io
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

from qdcg.cli import install_skill, main, skill_source_path

ROOT = Path(__file__).resolve().parents[1]


class InstallSkillTest(unittest.TestCase):
    def test_install_skill_copies_bundled_skill(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            repo = Path(temp_dir)
            result = install_skill(repo)
            destination = repo / ".agents" / "skills" / "qdcg" / "SKILL.md"

            self.assertEqual(result, 0)
            self.assertTrue(destination.is_file())
            self.assertEqual(
                destination.read_text(encoding="utf-8"),
                skill_source_path().read_text(encoding="utf-8"),
            )

    def test_install_skill_cli_flag(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            repo = Path(temp_dir)
            output = io.StringIO()
            with redirect_stdout(output):
                result = main(["--install-skill", "--repo", str(repo)])

            destination = repo / ".agents" / "skills" / "qdcg" / "SKILL.md"
            self.assertEqual(result, 0)
            self.assertTrue(destination.is_file())
            self.assertIn(str(destination), output.getvalue())

    def test_install_skill_overwrites_existing_file(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            repo = Path(temp_dir)
            destination = repo / ".agents" / "skills" / "qdcg" / "SKILL.md"
            destination.parent.mkdir(parents=True)
            destination.write_text("old skill", encoding="utf-8")

            result = install_skill(repo)

            self.assertEqual(result, 0)
            self.assertNotEqual(
                destination.read_text(encoding="utf-8"), "old skill"
            )
            self.assertTrue(destination.read_text(encoding="utf-8").startswith("---\n"))


if __name__ == "__main__":
    unittest.main()
