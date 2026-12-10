# Driver Technology Compatibility Kit

The driver TCK covers PostgreSQL, Redis, MySQL, Kafka, and SQLite through deterministic wire twins, local SQLite files, and Docker fixtures. It checks wire conformance, connection recovery, and resource usage with driver observations and differential Go oracles.

The 107 database and messaging scenarios were imported from `kova-pl/driver-tck@d13fc33`. The `kova-validation` HTTP wire suite (VLD-S14) owns the 27 `std.http` scenarios across L1, L2, Crosstalk, and Soak. Its `suites/http_wire/driver_tck_catalog.v1.json` pins the upstream Driver TCK checkout. Use `run-driver-tck` in `kova-validation` to capture the upstream HTTP run, then pass its report and producer record to `vld run --suite http_wire`. [kova-validation CLI reference](https://github.com/kova-pl/kova-validation#cli-quick-reference)

From this directory, run `./bin/tck validate` to verify the catalog, `./bin/tck discover` to list scenarios, and `python3 -m unittest discover -s tests` to exercise the harness without service containers. The supported environment uses Python 3.14 or later and PyYAML.

Run a local scenario against both Kova and Go with `./bin/tck run --scenario sqlite.memory_crud_and_sentinel.01 --runner both`. Set `KOVA_BIN` to use a specific compiler. The harness builds each protocol's Kova entry point against the repository's native packages.

The TCK is licensed under [Apache-2.0 or MIT](../LICENSE). See [Third-Party Notices](THIRD_PARTY_NOTICES.md) for build-time dependencies.
