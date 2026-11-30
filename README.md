# keel-data

Standalone database, cache, and messaging packages for the [Keel](https://github.com/jihuayu/keel) programming language.

All packages depend strictly on public `std.*` APIs (zero `std.internal` imports and zero Keel source-tree dependency).

## Packages

| Package | Description |
| :--- | :--- |
| `x.sql` | Parameterized SQL rewriting, URI/DSN parsing, retry/backoff policies, and generic connection pooling (`SqlConnPool`) |
| `x.migrate` | Versioned SQL migration planning and execution for PostgreSQL, MySQL, and SQLite with checksums, advisory locks, and offline schema snapshots |
| `x.sqlite` | SQLite client with prepared statements, transactions, online backups, incremental BLOB I/O, and reader/writer pools |
| `x.pg` | PostgreSQL wire-protocol client and pool with TLS, prepared statements, pipelined batches, `COPY`, and `LISTEN`/`NOTIFY` |
| `x.mysql` | MySQL wire-protocol client and pool with TLS, prepared statements, streaming results, RSA authentication, and zlib/zstd compression |
| `x.redis` | Redis RESP2/RESP3 client and pool with TLS, pipelining, Pub/Sub, Cluster and Sentinel discovery, Lua script caching, and cursor-based scans |
| `x.obs` | SQL and Redis observability with redaction, structured slow-query logging, pool metrics, latency histograms, HyperLogLog sketches, and OTLP trace export |
| `x.kafka` | Kafka producer and consumer-group client with broker discovery and record-batch compression |
| `x.s3` | S3-compatible object client with SigV4 request and presigned-URL signing, TLS, listings, and multipart uploads |
| `x.nats` | NATS Core client with authentication, queue subscriptions, and request/reply |
| `x.amqp` | AMQP 0-9-1 client with channels, delivery reassembly, heartbeats, and consumer cancellation |

## Session time zones

MySQL renders `TIMESTAMP` values in the session time zone. On a fresh or reset
connection, call `set_time_zone_offset(offset_seconds)` or
`with_time_zone_offset(offset_seconds)` before scanning `TIMESTAMP` values.
Either helper updates the server session and records the offset on subsequent
result sets. Typed `TIMESTAMP` scans return `ScanErr.UnknownTimeZone` until
the offset is set. The scanner treats `DATETIME` values as UTC wall-clock times.

## Requirements

- An installed `keelc` toolchain (`>= 0.2.0`) providing the standard library and native runtime (`libkeel_rt`).
- On macOS or Linux, a C compiler (`cc`/`clang`/`gcc`) and a system SQLite 3 shared library (`libsqlite3`). `x/sqlite` compiles its self-contained C bridge via `x/sqlite/build.keel` and loads `libsqlite3` dynamically at runtime.
- Optional shared libraries for Kafka record-batch codecs (`zlib`, `lz4`, `zstd`) are probed dynamically when available.

## Building & Running Tests

Run the full standalone verification suite from the repository root:

```sh
KEELC=/path/to/keelc ./scripts/test.sh
```

Omit `KEELC` to use `keelc` from `PATH`. The runner builds the `x/sql` and
`x/sqlite` native archives, runs the observability sketch tests in normal and
`--sanitize=mem` modes, then runs 20 fixtures covering SQL types and scanning,
connection pools, SQLite, PostgreSQL, MySQL protocol and compression, Redis
Cluster/Sentinel/scripting/scans, Kafka, S3, NATS, and AMQP. It also asserts
zero `std.internal` or `keel/runtime/` header references.

To build or run `x/sqlite` individually:

```sh
keelc build x/sqlite -o libsqlite.a
keelc run tests/fixtures/x_sqlite_demo.keel
```
