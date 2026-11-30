"""Verify that a real C++ assertion failure stops the normal suite.

Run with the same toolchain environment as scripts/test.sh:
    python3 tests/dwu/032/test_entry.py
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class SQLiteTestEntry(unittest.TestCase):
    def test_assertion_failure_fails_suite(self):
        repo = Path(__file__).resolve().parents[3]
        with tempfile.TemporaryDirectory(prefix="dwu-032-") as directory:
            project = Path(directory)
            for name in (
                "x",
                "scripts",
                "tests/fixtures",
                "tests/obs_sketches",
                "tests/issues/002_sql_row",
            ):
                shutil.copytree(
                    repo / name,
                    project / name,
                    ignore=shutil.ignore_patterns(".keel-cache", "*.o", "*.a"),
                )
            shutil.copy2(repo / "keel.mod", project / "keel.mod")

            source = (repo / "tests/test_rt_sqlite.cpp").read_text()
            main = "int main() {\n"
            self.assertEqual(source.count(main), 1)
            # Mutate only the disposable copy; compile and execute the actual
            # native test against the toolchain runtime, without test doubles.
            (project / "tests/test_rt_sqlite.cpp").write_text(
                source.replace(main, main + "    CHECK(false);\n", 1)
            )
            result = subprocess.run(
                ["bash", str(project / "scripts/test.sh")],
                cwd=repo,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                timeout=180,
            )
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertIn("Running tests/test_rt_sqlite.cpp", result.stdout)
            self.assertIn("false failed", result.stdout)
            self.assertNotIn("PASS tests/test_rt_sqlite.cpp", result.stdout)
            self.assertNotIn("Running obs sketch tests", result.stdout)
            self.assertFalse(list(project.glob(".keel-test.*")), result.stdout)


if __name__ == "__main__":
    unittest.main()
