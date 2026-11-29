# x.kv

`x.kv` is an embedded transactional key-value store with a copy-on-write B+ tree.
It uses one file and supports arbitrary binary keys and values up to 64 MiB
combined per record. Key order is unsigned lexicographic byte order.

The implementation is written in Keel. The pager calls the host POSIX ABI for
positional I/O, file locks, and durability barriers that the current `std.fs`
API lacks. It uses the system library already linked by native Keel and requires
no separate C library or build step. The pager targets macOS and 64-bit Linux on
x86-64 and AArch64.

## Transactions

Open a file with `Database.open(path)` and release the owner with
`db.destroy()`. Copies of the database handle can be borrowed by tasks that
join before owner release. A transaction keeps the underlying file alive for
its own lifetime. An exclusive file lock prevents a second open of the same
file, including from another process.

```keel
import std.bytes.{ByteBuffer}
import x.kv.{Database, KvErr}

fn store(path: String, key: ByteBuffer, value: ByteBuffer) -> Result[i64, KvErr] {
    let db = try Database.open(path)
    defer db.destroy()
    using let mut writer = try db.begin_write()
    try writer.put(key, value)
    return writer.commit()
}
```

- Use `using let mut writer` for rollback on scope exit. The writer provides
  `get`, `put`, `delete`, and `scan_range` against its staged tree.
  `abort()` rolls back explicitly. `commit()` returns the published
  transaction ID. A second writer receives `KvErr.Busy`.
- Use `using let reader = try db.begin_read()` for a snapshot.
  `root_tx_id()` identifies its committed root. Readers take a short metadata
  lock when registering and releasing their snapshots. Their data reads use
  the pinned root and positional I/O.
- `get` returns owned bytes. Destroy them when finished. `scan_range(start,
  end)` uses an inclusive lower bound and an exclusive upper bound. Pass
  `None` for an open bound. The `RangeScan` owns the buffers returned by
  `get(index)`. A `using` binding releases them with the scan.
- `TableDef[K, V]` takes key and value encoders and a value decoder.
  `put_typed` and `delete_typed` use the table name as a prefix in the same
  ordered keyspace. The prefix is the little-endian 32-bit byte length of the
  name followed by the name bytes. `reader.get_into(table, key, arena)` runs
  the decoder in the supplied arena so the result can outlive the snapshot.
- `reader.with_bytes(key, scratch, visit)` fills a caller-provided slice and
  invokes an `@no_suspend @no_alloc` visitor once on a hit. It returns
  `false` for a miss and `KvErr.BufferTooSmall` if the slice is too short.
  Positional reads are synchronous OS calls.

## File format and recovery

All page IDs are zero-based. Each page is exactly 4096 bytes and ends in a
little-endian CRC-32C covering bytes 0 through 4091. The implementation uses
the reflected Castagnoli polynomial `0x82f63b78` with all-one initialization
and final XOR. The check value for ASCII `123456789` is `0xe3069283`.
The tests also check persisted page bytes against a separate bit-at-a-time
implementation.

| Page | Layout before checksum |
| --- | --- |
| Superblock, page 0 or 1 | 8-byte magic `KEELKV1\0`, 32-bit version, 32-bit slot, 64-bit transaction ID, 64-bit root ID, 64-bit exclusive page bound |
| Leaf | 16-byte node header, then 80-byte cells with 32-bit key and value lengths, an overflow ID, and the first 64 bytes of the concatenated key and value |
| Branch | 16-byte node header, then 16-byte cells with a child ID and the ID of that child's rightmost leaf |
| Overflow | Kind `0xffffffff`, 32-bit byte count, 64-bit next-page ID, and up to 4076 payload bytes |

Node headers contain a 32-bit level, a 32-bit cell count, and eight reserved
bytes. All integers are little-endian. Root ID zero encodes an empty tree.
The initial file starts at transaction zero with slot 0 published.

A writer copies affected paths and allocates overflow pages in private space.
Commit syncs the data pages, writes slot `tx_id % 2`, then syncs the file again.
An error during superblock publication returns `KvErr.CommitUncertain` and
requires reopening to determine which root is durable. Reopen validates both
slots, walks their reachable pages, and selects the newest complete root.
Validation includes page CRCs, node and record bounds, key order, and the
integrity of child and overflow links.

Each replaced page is tagged with the transaction that removed it. A writer
can reuse it when its tag is strictly below the oldest active reader's root
transaction ID and the fallback root has also stopped referencing it. Reopen
reconstructs free and retired pages from the two valid root graphs. Reclaimed
space is recycled in place.

## Verification

Run each fixture individually from the repository root.

```sh
for fixture in transactions typed recovery mvcc overflow; do
  entry="tests/issues/004_kv/$fixture.keel"
  keelc check "$entry"
  keelc run "$entry"
  keelc run "$entry" --sanitize=mem
  keelc test "$entry"
  keelc test "$entry" --sanitize=mem
done
```
