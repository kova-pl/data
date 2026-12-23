# SQL row mapping in Kova 0.5

Use a driver’s `sql_row` view with a hand-written `FromRow` implementation.
This path needs only Kova. The optional Python generator is for legacy
`.kova.in` fixtures.

```kova
import x.sql.{FromRow, Null, RowDecoder, ScanErr, SqlRow}

struct Account { id: i64, note: Option[String], rank: Null[i64] }

impl FromRow for Account {
    @io
    pub fn from_row[R: SqlRow](row: RowDecoder[R]) -> Result[Account, ScanErr] {
        let id = row.col[i64]("account_id")?
        let note = row.col_opt[String]("note")?
        let rank = row.col[Null[i64]]("rank")?
        return Ok(Account { id: id, note: note, rank: rank })
    }
}
```

Call `Account.from_row[R](RowDecoder[R].new(view))`. Named lookups require
one exact match. Use `col_at[T]` or `col_at_opt[T]` for zero-based positions.
Only SQL NULL yields an empty nullable field. Missing columns and failed
conversions propagate errors. For JSON, pass a decoder returning
`Result[T, ScanErr]` to `col_json[T]`.

Keep the driver result alive for borrowed strings. `scan_str_view` reads a
text value directly. `col_bytes_slice` transfers the driver's Bytes owner.
Keep it alive and unmodified while reading `scan_bytes_view(bytes)`.
Neither helper copies the payload. Drivers may allocate when reading a cell.

## Bind once for repeated rows

Kova's built-in `@derive(SqlRow)` generates `SqlRowModel` for concrete models.
On stage1 0.5.0 use the concrete model's metadata directly, since generic
dispatch of `sql_fields(mut fields)` can leave the vector empty.

```kova
import std.collections.{Vec}
import x.sql.{ScanErr, SqlRow, SqlRowField, SqlRowMapping, SqlRowModel,
              SqlRowView, SqlScanner, SqlValue, TypedRowStream}

@derive(SqlRow)
struct Key { id: i64 }

@io
fn keys[R: SqlRow](header: SqlRowView[R]) -> Result[TypedRowStream[Key], ScanErr] {
    let mut fields = Vec[SqlRowField].new()
    Key.sql_fields(mut fields)
    let mapping = SqlRowMapping[Key].bind_fields(header.column_count(),
        |i| header.column_name(i), fields.as_slice())?
    return Ok(TypedRowStream[Key].new(move mapping))
}
```

Pass the same slice of views to each `stream.next[R](rows)` call.
A successful read advances the cursor. End of input yields `Ok(None)`.
All views must share the bound header.
