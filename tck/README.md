# Driver Technology Compatibility Kit

The driver TCK covers PostgreSQL, Redis, MySQL, Kafka, and SQLite through deterministic wire twins, local SQLite files, and Docker fixtures. It checks wire conformance, connection recovery, and resource usage with driver observations and differential Go oracles.

The 107 database and messaging scenarios were imported from `kova-pl/driver-tck@d13fc33`. The 27 `std.http` scenarios, including cross-talk and soak, are reserved for `kova-validation` and are outside this catalog.

From this directory, run `./bin/tck validate` to verify the catalog, `./bin/tck discover` to list scenarios, and `python3 -m unittest discover -s tests` to exercise the harness without service containers. These commands require Python and PyYAML.

The TCK is licensed under [Apache-2.0 or MIT](../LICENSE). See [Third-Party Notices](THIRD_PARTY_NOTICES.md) for build-time dependencies.
