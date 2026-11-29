# SQL row mapping

Put model declarations in a file such as `models.keel.in`. Import
`x.sql.{sql}` for field annotations. This repository's `scripts/test.sh`
uses Python 3 to generate the issue 002 models from their annotated sources
in a scratch workspace, then compiles and tests those models in both modes.
Edit the `.keel.in` source when changing a fixture model.

For a consuming project, add this command to the build before invoking
`keelc` on sources that import the generated module.

```sh
python3 x/sql/derive_sql_row.py src/models.keel.in src/models.keel --keelc keelc
```

Keel 0.2 has a fixed set of built-in derive recipes. The generator reads
typed field metadata from `keelc check --emit-analysis` and emits ordinary
`SqlRowModel` implementations. Keep calls to the generated implementations
outside the declaration input so the compiler can analyze it before generation.

```keel
@derive(Json)
pub struct Payload { pub n: i64 }

pub struct Account {
    @sql(name: "account_id") pub id: i64,
    pub note: Option[String],
}

@derive(SqlRow)
pub struct Model {
    @sql(flatten: true) pub account: Account,
    @sql(json: true) pub detail: Null[Payload],
}
```

Bind `SqlRowMapping[Model]` to the first `sql_row` view or use `bind_header`
with the result's column count and name accessor. Call `decode` on each view
from that same result and `destroy` when finished. PostgreSQL, MySQL, and
SQLite expose this view through their existing `sql_row` methods. A missing
or ambiguous column fails binding. A SQL NULL fails decoding for required
fields and produces an empty `Option` or `Null` for nullable fields.
Text and bytes follow the ownership rules of the driver's row view.

Flattening expands a concrete nested struct into the same header. A JSON
field decodes text, UTF-8 bytes, or PostgreSQL binary jsonb (version 1)
through its type's `from_json(String)` method. `Option` and `Null` can wrap
JSON field types.
