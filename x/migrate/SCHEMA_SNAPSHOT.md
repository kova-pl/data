# Offline schema snapshots

Pass a confined `std.fs.OsFs` and the ordered up-migration paths to
`build_sql_schema`. The builder reads those local files and applies their
DDL to an in-memory catalog. The order you supply is the migration order.

```keel
let files = ["001_accounts.sql", "002_preferences.sql"]
let schema = try build_sql_schema(fs, files[0..2], 1_048_576, MigrateDialect.Postgres)
defer schema.destroy()
try schema.save(fs, SQL_SCHEMA_FILENAME)
```

`SqlSchema.load(fs, SQL_SCHEMA_FILENAME, max_bytes)` reads the versioned
`keel.sql-schema.json` file. Version 2 records the SQL dialect and preserves
table and column order, names and declared nullability. Version 1 snapshots
remain readable and resolve unqualified names only to entries stored without
a schema.

Unqualified DDL and queries use `public` for PostgreSQL and `main` for
SQLite. Qualify names in other schemas, including attached SQLite databases.
The MySQL builder honors `USE` for subsequent unqualified DDL; without an
active database, MySQL snapshots require database-qualified table names.
MySQL queries always require qualification because the selected database is
not stored in the snapshot.

The builder covers concrete `CREATE TABLE` declarations, column additions,
drops and renames, table renames and drops, and `SET/DROP NOT NULL`. It
recognizes primary keys and accounts for SQLite rowid tables that permit NULL
in some primary keys. Basic index and schema declarations are accepted
because they leave table column metadata intact. Use DDL-only up files and
explicit column definitions. Unsupported statements, such as
`CREATE TABLE AS SELECT`, fail snapshot generation.

Use `schema.verify_query(query)` for a `sql"…"` value, or
`schema.verify_row[Model](query)` to also check the generated row fields
against the result names and nullability. For raw SQL and driver-specific
bindings, use `verify_sql(statement, arity)` or
`verify_row_sql[Model](statement, arity)`. These checks can run in a local
build or test step without a database connection.

The verifier covers SELECT, INSERT … VALUES, UPDATE and DELETE. It handles
schema-qualified names, aliases, star projections, explicit joins and common
expressions. Result labels preserve SQLite, MySQL and legacy generic spelling.
PostgreSQL folds unquoted names to lowercase. Row fields match result labels
exactly, except that legacy generic unquoted aliases also accept their folded
lowercase spelling because their dialect is unspecified.
The verifier counts `?` placeholders or checks contiguous `$1` through
`$N` markers, including repeated and reordered markers. It ignores markers
inside quoted strings and supported comments. MySQL recognizes `#` comments
and requires whitespace or a control character after `--`. Legacy generic
snapshots reject `--` forms that MySQL would treat as operators because their
comment interpretation requires a concrete dialect. An outer join makes
projected columns from the unmatched side nullable. An ungrouped SQLite query
using a built-in aggregate also makes source columns nullable on empty input.
Computed expressions are generally
treated as nullable, and a WHERE filter does not narrow a nullable column's
type. Give computed result fields explicit aliases. CTEs, subqueries, set
operations, application-defined aggregates and dialect-specific statement
forms are outside the supported grammar.
