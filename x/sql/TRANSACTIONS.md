# Transactions and wire completion

Use a scoped guard to roll back on normal scope exit and when `try` returns
an error. Commit and explicit rollback consume the guard.

```keel
using let tx = try TxGuard.begin(pool)
let changed = try tx.exec(sql"UPDATE accounts SET label = {label} WHERE id = {id}")
try tx.commit()
```

You can also register `errdefer tx.close()` for an error path when your code
transfers the guard on success. Scope cleanup rolls back on a synchronized
session. Cleanup in an already-canceled task gets up to two seconds for
rollback. A connection with unread wire frames is discarded before a
rollback or reset can run.

Code with explicit wire boundaries can use `with_wire(lease, exchange)` on
`SqlConnPool`, `PgPool` or `MysqlPool`. Return
`SqlWireResult.Synchronized(value)` after consuming the terminal protocol
frame, even if the value is a server error. Use
`SqlWireResult.Incomplete(value)` when the exchange ends with unread
frames or a partial write. The caller still releases or discards the lease.
A manager's close callback must retire an incomplete connection.

The existing `with_conn` path conservatively treats an exchange as
incomplete when its callback returns under cancellation. `DbDriver`
implementations signal an interrupted exchange with `DbErr.Canceled` or
`DbErr.ConnectionLost`.
