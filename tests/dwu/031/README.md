# DWU 031: Windows clean-runtime loading

`windows_runtime.kova` opens an in-memory SQLite database, checks the value
returned by `SELECT 42`, and round-trips a non-empty Kafka payload through the
Gzip, Lz4, and Zstd dynamic codecs. Each batch is checked for its advertised
compression code, and the test-only `dlopen_shim.dll` records the absolute
module path so the test can assert that every codec came from the staged
runtime directory. It also checks that the loaded `sqlite3.dll` resolves to
the exact staged path rather than a same-named system module.

`run_windows.ps1` copies the vcpkg runtime DLLs, compiles the shim, builds and
stages the executable (including `x/sqlite`'s native bridge), then runs it from
an empty directory with `PATH` restricted to the staged directory, `System32`,
and `System32/Wbem`. It also clears Keel cache/runtime loader overrides and
points `TMP`/`TEMP` at job-private scratch space.

The compatibility shim exists only for this Windows gate. `x/kafka` currently
requests Unix library names through `dlopen`, `dlsym`, and `dlclose`; the shim
maps those names to the vcpkg DLLs and refuses to search `PATH` or the current
directory for an alternative. Staging accepts either `zlib1.dll` or `libz.dll`
from vcpkg and names the staged copy `zlib1.dll`. The shim adapts Kafka's
112-byte stream layout to Windows zlib's 88-byte layout for init, step, and end
calls, using the staged DLL's real entry points and retaining a stable native
stream until end.

## Acceptance prerequisites

The host acceptance command is `./scripts/test.sh`. It requires an installed
Keel toolchain (`>= 0.2.0`), including its standard library and native runtime.
The host must either put `kova` on `PATH` or supply the executable explicitly:

```sh
KOVA_BIN=/absolute/path/to/keelc ./scripts/test.sh
```

`Cannot find executable Keel compiler keelc` means the prerequisite is missing;
the suite has not run. The CI jobs install and verify the compiler before
running their gates. Local host verification needs the same toolchain supplied
by the host; it does not install one or substitute a mock compiler.
