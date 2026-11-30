"""Exercise real sanitizer builds and fault detection in disposable source copies."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[3]
BRIDGE = Path("x/sqlite/native/rt_sqlite_dyn.c")
CPP_TEST = Path("tests/test_rt_sqlite.cpp")
BACKEND = "int32_t keel_sqlite_backend_status(void) {\n"
MAIN = "int main() {\n"


class SQLiteSanitizers(unittest.TestCase):
    def run_command(self, project, *args, success=True, env=None):
        result = subprocess.run(
            args, cwd=project, env=env, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=180,
        )
        if success:
            self.assertEqual(result.returncode, 0, result.stdout)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout)
        return result.stdout

    def copy_project(self, project):
        # No runtime doubles or prebuilt bridge objects: keep the real source,
        # its local headers, the real C++ test, and the owned CMake entry points.
        for name in ("cmake/sqlite_sanitizers", "tests/dwu/138", "x/sqlite/native"):
            shutil.copytree(REPO / name, project / name,
                            ignore=shutil.ignore_patterns("__pycache__", "*.o", "*.a"))
        for name in ("CMakePresets.json", CPP_TEST, "x/columnar/native/arrow.h"):
            dest = project / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(REPO / name, dest)

    def check_mode(self, mode, probes):
        with tempfile.TemporaryDirectory(prefix=f"dwu138-check-{mode}-") as directory:
            project = Path(directory)
            self.copy_project(project)
            self.run_command(project / "cmake/sqlite_sanitizers",
                             "cmake", "--workflow", "--preset", f"sqlite-{mode}")
            build = project / ".keel-test.sqlite-sanitizers" / f"sqlite-{mode}"
            commands = json.loads((build / "compile_commands.json").read_text())
            self.assertEqual({Path(c["file"]).resolve() for c in commands},
                             {(project / BRIDGE).resolve(), (project / CPP_TEST).resolve()})
            expected = "-fsanitize=thread" if mode == "tsan" else "-fsanitize=address,undefined"
            other = "-fsanitize=address" if mode == "tsan" else "-fsanitize=thread"
            for command in commands:
                self.assertIn(expected, command["command"])
                self.assertNotIn(other, command["command"])

            # The runner configures from the caller's directory but links in a
            # private build directory. Relative runtime overrides must survive.
            runtime = next(line.split("=", 1)[1]
                           for line in (build / "CMakeCache.txt").read_text().splitlines()
                           if line.startswith("KEEL_RT_LIB:FILEPATH="))
            override = Path("toolchain with spaces/lib/libkeel_rt.a")
            (project / override).parent.mkdir(parents=True)
            (project / override).symlink_to(runtime)
            scratch = project / "runner-tmp"
            scratch.mkdir()
            output = self.run_command(
                project, "bash", "tests/dwu/138/run.sh", mode,
                env={**os.environ, "KEEL_RT_LIB": str(override), "TMPDIR": str(scratch)},
            )
            self.assertIn(f"PASS SQLite bridge and real C++ test ({mode})", output)
            self.assertEqual(list(scratch.iterdir()), [])

            source = (project / BRIDGE).read_text()
            self.assertEqual(source.count(BACKEND), 1)
            for declarations, body, diagnostic in probes:
                with self.subTest(mode=mode, diagnostic=diagnostic):
                    (project / BRIDGE).write_text(source.replace(
                        BACKEND, declarations + BACKEND + body, 1))
                    self.run_command(project, "cmake", "--build", str(build), "--parallel", "2")
                    output = self.run_command(project, "ctest", "--test-dir", str(build),
                                              "--output-on-failure", "--no-tests=error", success=False)
                    self.assertIn(diagnostic, output)

            # CTest must execute the actual test, including its CHECK macro.
            (project / BRIDGE).write_text(source)
            cpp = (project / CPP_TEST).read_text()
            self.assertEqual(cpp.count(MAIN), 1)
            (project / CPP_TEST).write_text(cpp.replace(MAIN, MAIN + "    CHECK(false);\n", 1))
            self.run_command(project, "cmake", "--build", str(build), "--parallel", "2")
            output = self.run_command(project, "ctest", "--test-dir", str(build),
                                      "--output-on-failure", "--no-tests=error", success=False)
            self.assertIn("false failed", output)

    def test_asan_ubsan(self):
        self.check_mode("asan-ubsan", [
            ("static __attribute__((noinline)) void probe_overflow(volatile char* pointer) {\n"
             "    pointer[1] = 42;\n}\n",
             "    char* probe = (char*)malloc(1);\n"
             "    probe_overflow(probe);\n    free(probe);\n",
             "AddressSanitizer: heap-buffer-overflow"),
            ("", "    volatile int32_t maximum = INT32_MAX;\n"
                 "    volatile int32_t overflow = maximum + 1;\n    (void)overflow;\n",
             "runtime error: signed integer overflow"),
        ])

    def test_tsan(self):
        self.check_mode("tsan", [
            ("static volatile int probe_value;\n"
             "static void* probe_race(void* unused) {\n"
             "    (void)unused;\n"
             "    for (int i = 0; i < 10000; ++i) ++probe_value;\n"
             "    return NULL;\n}\n",
             "    pthread_t first, second;\n"
             "    pthread_create(&first, NULL, probe_race, NULL);\n"
             "    pthread_create(&second, NULL, probe_race, NULL);\n"
             "    pthread_join(first, NULL);\n    pthread_join(second, NULL);\n",
             "ThreadSanitizer: data race"),
        ])

    def test_runner_rejects_unavailable_sqlite_and_cleans_up(self):
        with tempfile.TemporaryDirectory(prefix="dwu138-runner-") as directory:
            project = Path(directory) / "project"
            project.mkdir()
            self.copy_project(project)
            cpp = (project / CPP_TEST).read_text()
            self.assertEqual(cpp.count(MAIN), 1)
            (project / CPP_TEST).write_text(cpp.replace(MAIN, MAIN + "    return 77;\n", 1))
            scratch = Path(directory) / "scratch"
            scratch.mkdir()
            output = self.run_command(
                project, "bash", "tests/dwu/138/run.sh", "asan-ubsan", success=False,
                env={**os.environ, "TMPDIR": str(scratch)},
            )
            self.assertIn("sqlite.asan-ubsan", output)
            self.assertIn("0% tests passed", output)
            self.assertNotIn("PASS SQLite bridge", output)
            self.assertEqual(list(scratch.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
