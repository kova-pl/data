# PostgreSQL query builder

Import `x.pg.query` and create a `PgQueryBuilder` with a request
`ArenaMgr`. Fragments are immutable handles into a growable arena vector.
Reuse them within their builder to assemble dynamic queries. Rendering assigns
one placeholder per occurrence of a parameter, in SQL order.

```keel
import x.pg.{PgParam}
import x.pg.query.{PgBuildError, PgBuiltQuery, PgLockWait, PgOp, PgQueryBuilder, PgSelect}
import std.mem.{ArenaMgr}

fn claim_query(arena: ArenaMgr, tenant: i64) -> Result[PgBuiltQuery, PgBuildError] {
    let q = try PgQueryBuilder.create(arena)
    let statement = q.select(PgSelect {
        projection: q.name("id"),
        source: Some(q.qualified(["app", "jobs"])),
        predicate: Some(q.binary(q.name("tenant_id"), PgOp.Eq, q.param(PgParam.Int(tenant)))),
        limit: Some(q.param(PgParam.Int(1))),
        lock: Some(q.for_update([], PgLockWait.SkipLocked)),
    })
    return q.build(statement)
}
```

`PgBuiltQuery.params` is the driver's `Vec[PgParam]`. Pass it to
`PgClient.query_typed`, `PgStmt.query_typed`, or `PgBatch.queue_typed`.
Keep the arena and any input text or byte buffers alive through the last use
of the fragments and results. Destroy the request arena to reclaim the
builder and its rendered queries together.

- Use `name` for one identifier and `qualified` for multiple components.
  Each component is quoted verbatim, with embedded double quotes escaped.
  Empty components, NUL bytes, and components over 63 UTF-8 bytes fail
  during rendering.
- Use `param` for DML values. The driver accepts PostgreSQL array input as
  `PgParam.Text`. Use `array_type` and `cast` when the SQL needs an explicit
  array type, such as at an `UNNEST` call.
- Use `build_ddl` for schema statements. It returns SQL ready for
  `PgClient.exec` or `x.migrate.Migration` and rejects bound parameters.
  Use the typed `literal_*` methods for defaults and index predicates.
  Run `CREATE INDEX CONCURRENTLY` with `transactional: false` in
  `x.migrate`.

Run the issue fixtures from the repo root with
`tests/issues/001_pg_query/verify.sh`. The script checks each fixture
individually, runs with `--sanitize=mem`, and starts a disposable loopback
PostgreSQL server for integration tests. Set `KEELC` and `PG_BINDIR` when
the binaries are outside your default paths. Use `--golden-only` to run
the fixtures that require only Keel.
