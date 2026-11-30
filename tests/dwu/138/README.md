# DWU 138: SQLite sanitizer jobs

Run these as **two separate CI jobs**, using the same toolchain environment as
`scripts/test.sh`:

```sh
# ASan + UBSan job
bash tests/dwu/138/run.sh asan-ubsan
```

```sh
# TSan job
bash tests/dwu/138/run.sh tsan
```

Each invocation creates and removes a private build and temporary directory.
It compiles `x/sqlite/native/rt_sqlite_dyn.c` and the existing
`tests/test_rt_sqlite.cpp` with its selected sanitizer, links the actual installed
`libkeel_rt.a`, and runs the C++ executable through CTest. Reports, assertions,
missing SQLite (exit 77), and timeouts fail the job. ASan and TSan never share
objects or a sanitizer runtime.

Requirements: CMake >= 3.25, Ninja, Unix GCC or Clang with the selected sanitizer
runtime, an installed Keel toolchain, and a system SQLite 3 shared library.
`CC` and `CXX` select the native compilers. `KEELC` selects a compiler used to
locate the runtime archive (including through symlinks); `KEEL_RT_LIB` overrides
that archive path, as in `scripts/test.sh`. The Keel runtime and system SQLite
are external dependencies; this project instruments the bridge and C++ test.

The root `CMakePresets.json` defines both configure/build/test workflows. Since
the repository has no root CMake project, its focused source directory forwards
those presets. For a persistent build, run either workflow there:

```sh
cd cmake/sqlite_sanitizers
cmake --workflow --preset sqlite-asan-ubsan
cmake --workflow --preset sqlite-tsan
```

These use separate directories under `.keel-test.sqlite-sanitizers/`. The job
runner overrides those locations with job-private temporary directories.

Run the gate regressions with the same dependencies:

```sh
python3 tests/dwu/138/test_sanitizers.py
```

They build and run both real workflows, verify instrumentation on both source
files, and inject heap overflow, signed overflow, data race, assertion failure,
and unavailable-SQLite failures into disposable source copies. The checkout's
bridge and C++ test are never mutated. These tests also verify runner cleanup.
The host still runs the standalone acceptance check, `./scripts/test.sh`.
