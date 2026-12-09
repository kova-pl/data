# x.kv preflight contract

Status: **interface frozen; implementation deferred**. The package is
deliberately compile-clean but non-functional in this wave. No consumer may
infer that this preflight persists data, validates pages, or provides
transactional concurrency.

## 1. Scope and non-claims

This contract fixes the public surface for a pure-Keel embedded key-value
store:

- one database file with a copy-on-write B+ tree;
- arbitrary binary keys and values, compared in unsigned lexicographic byte
  order;
- snapshot reads and a single staged writer;
- typed access over named, prefixed tables;
- recoverable publication through two alternating root slots; and
- page validation and epoch-based space reclamation.

Later waves may add implementation files and private state. They MUST NOT
change the public names, argument ownership, return types, ordering rules, or
error meanings frozen here without a contract revision.

In this preflight, `Database.open`, `begin_read`, `begin_write`, every
tree/transaction accessor, typed decode, page checksum/seal/validate, and
root selection return `KvErr.Unimplemented`. Pure constructors such as
`TableDef.create`, `StorageConfig.defaults`, and `CommitRoot.create` carry
caller data only. They neither allocate storage nor promise later success;
`CommitRoot.create` in particular builds an untrusted descriptor, not a
validated root.

## 2. Public surface

### 2.1 Storage (`x/kv/storage.kova`)

| Name | Contract |
| --- | --- |
| `PAGE_SIZE` | Exactly `4096` bytes for every page. |
| `MAX_KEY_BYTES`, `MAX_VALUE_BYTES` | Inclusive `67108864` (64 MiB) each; a byte length is encoded, not a character count. |
| `MAX_RECORD_BYTES` | Inclusive `67108864` upper bound on combined key plus value bytes. A record with `key_len + value_len == 67108864` is valid, including a maximum-length key with an empty value; only a larger sum is `KvErr.Limit`. |
| `ROOT_SLOT_COUNT` | `2`; slots are page IDs `0` and `1`. |
| `FORMAT_VERSION` | `1`; any other version is `KvErr.UnsupportedVersion`. |
| `MAX_PAGE_COUNT` | Exclusive upper bound `2251799813685247`; exceeding it is `KvErr.Limit`. |
| `KvErr` | Stable error taxonomy in section 7. `KvError` aliases it. |
| `PageKind` | `Superblock`, `Branch`, `Leaf`, `Overflow`; each valid page declares exactly one kind. |
| `PageId`, `PageRef` | Zero-based page identity; pages `0` and `1` are the two root slots. Page ID `0` inside a tree ALSO means the empty root; tree pages therefore start at `2`, and a root page of `0` is never read as a tree page. |
| `CommitRoot` | Untrusted `tx_id`, root page, and exclusive page-count descriptor decoded from one root slot. It is not validation evidence. |
| `VerifiedRoot` | Opaque record of a root observed during validation, with `descriptor()` and `slot()` accessors. |
| `StorageConfig` | Page size (must equal `PAGE_SIZE`) and a commit-sync policy fixed to `true`. `create` accepts its boolean argument for source compatibility but always returns `true`; backends MUST perform both barriers. |
| `StorageStats` | Observable counters: allocated pages, retired pages, oldest registered reader epoch, current committed epoch. |
| `PageStore` | Read/write one whole page and sync. Implementations validate before use. |
| `RecoveryPageView` | Reads the page count and whole pages from one backing file with stable contents for the life of the view. |
| `RootStore` | Read, publish, or invalidate one root slot; `read_root` returns an untrusted descriptor. |
| `validate_root` | Page-backed read of one slot, root page, and reachable tree; returns `VerifiedRoot` or `None`. Preflight returns `Unimplemented`. |
| `validate_root_pair` | Validates both slots through one `RecoveryPageView` and selects the newest complete root. Preflight returns `Unimplemented`. |
| `Storage` | Expose config/stats, root slot access and validation, epoch reclaim, and close. |

All storage traits are interface declarations only. No concrete pager or
filesystem backend exists in preflight.

### 2.2 Consumer API (`x/kv/kv.kova`)

| Name | Contract |
| --- | --- |
| `Database` | Sole owner of one open file. `open(path)` returns the owning handle; `destroy()` on that handle releases it, and active transaction handles keep their file alive. |
| `ReadTxn` | Pinned snapshot. `root_tx_id()` identifies the committed root. Bind with `using let` or call `destroy()`. |
| `WriteTxn` | The sole staged writer for a database at a time. Bind with `using let mut` to roll back on scope exit. |
| `RangeScan` | Owns `KvEntry` buffers. Bind with `using let`; `destroy()` releases all entries. |
| `KvEntry` | Public `key` and `value` byte buffers, valid only while the owning scan lives. |
| `TableDef[K, V]` | Key encoder, value encoder, and value decoder over a named prefix. |

Ownership and aliasing:

- `Database` is a copyable handle with exactly one owner. `open` returns the
  owning handle. Ordinary copies are borrowed aliases: they refer to the same
  owner state, do not own or retain it, MUST NOT call `destroy`, and MUST NOT
  outlive the owner. `destroy` on the owning handle releases the owner;
  active `ReadTxn` and `WriteTxn` handles independently retain the underlying
  file until they finish. `ReadTxn`, `WriteTxn`, and `RangeScan` are opaque
  `@unique` resources. All placeholder storage is private so consumers cannot
  fabricate live handles.
- `ByteBuffer` arguments and results follow Keel's normal ownership rules. Read
  results (`get`, `RangeScan`) return owned bytes that the caller/scan destroys.
  Do not retain a `KvEntry` after destroying its scan.
- `WriteTxn` staging is private. A commit consumes the writer; an uncommitted
  scope exit rolls back. `commit`, `abort`, and `destroy` each have one terminal
  effect.
- A typed value may outlive the snapshot only when decoded via a caller-owned
  `ArenaMgr`.

## 3. Keyspace and typed access

- Raw keys are binary byte strings compared unsigned lexicographically.
  Equality is byte equality; there is no locale, Unicode, or case fold.
- Range scans have an inclusive lower bound and exclusive upper bound.
  `None` means an open bound. A start greater than or equal to an end is
  an empty scan, not an error.
- A typed table key is:
  1. a little-endian `u32` byte length of the table name;
  2. the exact table-name bytes; then
  3. the caller key encoder's bytes.
- The prefix prevents table collisions even when names share a prefix
  (for example, `"table"` and `"tables"`). The stored value contains only
  the caller value encoder's bytes.
- `put_typed` and `delete_typed` encode at operation time. `get_into` decodes
  under the supplied arena. A miss is `None`; malformed bytes are
  `KvErr.Codec`; a too-small caller buffer is `KvErr.BufferTooSmall`.
- Configuration carried by `TableDef.create` is pure. It does not imply that
  a later open or transaction succeeds.

## 4. Transaction invariants

1. **Single writer.** At most one `WriteTxn` is active per database. A second
   attempt before the first finishes fails with `KvErr.Busy`; it must not
   block, queue, autocommit, or observe another writer's staged root.
2. **Snapshot isolation.** `ReadTxn` pins the committed root observed at
   `begin_read`. Later commits do not change its `root_tx_id` or visible data.
   Readers may coexist. No read transaction can mutate any root.
3. **Writer private space.** A writer copies affected paths and allocates
   private pages. Publishing replaces roots only after the staged tree is
   complete.
4. **Read-your-staged-writes.** A writer's `get`/`scan_range` observe its own
   staged tree, including deletes, while pinned readers continue to see their
   older roots.
5. **Terminal success.** `commit` returns the published transaction ID.
   `abort`/uncommitted destruction returns no error and publishes nothing.
   Further operations on a finished/failed writer return
   `KvErr.FailedTransaction`.
6. **No partial discard.** A write-stage allocation or tree-edit failure
   marks the transaction failed; only abort is safe thereafter. It MUST NOT
   publish a partial root or make aborted pages reachable.
7. **Owner lifetime.** Exactly one `Database` handle owns an open file;
   ordinary copies are borrowed aliases and must not outlive it or call
   `destroy`. `Database.destroy` on the owner releases its reference, but
   active transaction handles keep the underlying file alive until they
   finish. After the owner and all transactions release, the exclusive file
   lock is released.
8. **Commit uncertainty.** Once superblock publication has begun, an I/O
   error is ambiguous: return `KvErr.CommitUncertain`, mark the database
   uncertain, and require reopen/recovery to determine the durable root. A
   database in `CommitUncertain` refuses new transactions rather than guessing.

These are required future semantics, not behavior supplied by preflight stubs.

## 5. Persistence, page validation, and recovery

### 5.1 Page validation

Every page is exactly `PAGE_SIZE`. Bytes `0..4092` are payload/framing and
bytes `4092..4096` are a little-endian CRC-32C trailer over the first 4092
bytes. The CRC-32C parameters are reflected Castagnoli polynomial
`0x82f63b78`, initial value all ones, final XOR, with check value
`0xe3069283` for ASCII `123456789`. Validation MUST reject a bad checksum,
unknown page kind, wrong node level, cell count outside bounds, record length
overflow, page ID out of the declared limit, duplicate reachability, cycle,
bad child fence, out-of-order keys, or invalid overflow linkage.

`page_checksum`, `seal_page`, and `validate_page` are frozen entry points but
return `Unimplemented` in preflight.

`CommitRoot` values contain no validation evidence. `VerifiedRoot` has private
state and is created by `validate_root` only after checking a slot and its
reachable pages. It records what validation observed in that view.

### 5.2 Root slots and two-root publication

- The file reserves slots `0` and `1`. Each future superblock records the
  format version, slot number, transaction ID, root page ID, and exclusive
  page-count bound.
- Initial publication is transaction `0`, an empty root, in slot `0`. Its
  root page is `0`; that value denotes an empty reachable set and MUST NOT be
  read as a tree page after the slot-0 superblock validates.
- A commit writes the data pages, performs a durability barrier, writes slot
  `tx_id % 2`, performs a second barrier, and only then reports success.
- The slots are not a user-visible multi-database or two-version API. They are
  the crash-consistency pair: the newest complete valid root wins recovery; the
  older complete root is the fallback.
- Reopen validates both slots and walks every reachable page. If neither slot
  contains a complete valid root, opening returns `KvErr.Corrupt`. A newer
  valid root supersedes a damaged older root. A version mismatch returns
  `KvErr.UnsupportedVersion`.
- A `RecoveryPageView` serves one file and holds the page count, root slots,
  and tree pages stable for its entire lifetime. Backends must enforce this
  across all aliases. Recovery holds the file's exclusive lock and prevents
  local writes, root publication, invalidation, and reclamation while
  validating the pair and adopting the selected root into that file's open
  state. If that protection lapses before adoption, recovery must repeat
  validation with a fresh view.
- `validate_root(pages, slot)` reads the superblock slot through that view,
  validates its checksum, version, slot and transaction binding, then
  validates the root page and every reachable page. A decoded root page of
  `0` is the empty tree: after the superblock validates, it has an empty
  reachable set and is not read or validated as a tree page. This is required
  for the initial transaction-0 root in slot `0`, whose root page `0` aliases
  the slot-0 superblock. `Ok(None)` marks a missing, torn, corrupt, or
  incomplete slot. `UnsupportedVersion` and operational errors such as `Io`
  propagate. It returns `Some(VerifiedRoot)` only after full validation.
- `validate_root_pair(pages)` validates slots `0` and `1` within the same
  call and view. It returns `Ok(Some(root))` for the newest complete root.
  A missing or corrupt newer slot leaves a valid older slot eligible. Two
  invalid slots or equal transaction IDs across valid slots yield
  `KvErr.Corrupt`. `KvErr.UnsupportedVersion` from either slot is terminal.

### 5.3 Durability and recovery

- A successful commit is reported only after the data barrier and the
  post-publication barrier have both returned success.
- The commit-sync policy is not configurable in format version 1.
  `StorageConfig.sync_on_commit` is always `true`; a backend must not skip
  either barrier.
- After the first root write, any error is `KvErr.CommitUncertain`; callers
  must reopen to discover which root won. Recovery MUST choose a complete root
  and must not accept pages merely because another valid root references them.
- Recovery reconstructs free and retired page sets from the reachable graphs
  of both valid roots. A rejected/damaged root must be durably invalidated
  before its pages become reusable, so stale bytes cannot become valid again.
- Recovery is required to be deterministic for identical files. File format
  compatibility is only claimed for `FORMAT_VERSION == 1`.

These are normative future requirements; persistence is **not implemented**
by this preflight.

## 6. Reclamation invariant

Each replaced page is tagged with the transaction that retired it. A page may
be recycled only when all of the following hold:

1. its retire transaction is strictly older than the oldest active reader
   epoch (`retired_tx < oldest_reader_tx`);
2. the fallback root no longer references it;
3. the page is not reachable from the current root; and
4. no writer is about to publish a root that references it.

Equality is conservative: a page retired by transaction `T` is not reusable
while a reader pinned at `T` remains. Reclamation MUST be safe across readers
started before, during, and after a writer claim. Aborted transactions restore
their uncommitted allocations; they do not leak pages into the free set.

## 7. Error taxonomy

| Error | Meaning |
| --- | --- |
| `Io` | A host I/O, lock, or barrier operation failed before a commit point. |
| `Busy` | A required exclusive resource (writer or file lock) is already held; no blocking or implicit retry. |
| `Corrupt` | Page, root, tree, record, or overflow structure failed validation; recovery found no usable root. |
| `UnsupportedVersion` | The superblock version is not `FORMAT_VERSION`. |
| `Limit` | A byte count, page count, key/value record bound, or transaction counter exceeded its contract limit. |
| `OutOfMemory` | Allocation or capacity reservation failed. |
| `FailedTransaction` | An operation was attempted on an already finished or failed transaction. |
| `CommitUncertain` | Root publication may or may not have completed; reopen to resolve. |
| `BufferTooSmall` | The supplied output slice cannot hold the value. |
| `Codec` | A typed decoder rejected stored bytes. |
| `Unimplemented` | Preflight stub; no storage, snapshot, transaction, persistence, or validation behavior exists. |

Additional rules:

- `Unimplemented` MUST NOT be mapped to success, an empty result, or a false
  "not found". Consumers must propagate or explicitly handle it.
- Missing keys are reported as `None`/`false`, never as `Corrupt`.
- A wrong version is terminal for that file until a compatible format is
  provided; it is not silently repaired.
- After `CommitUncertain`, only reopen/recovery may resolve durability. A
  cached success or failure is not acceptable.
- Errors must not trigger automatic retry loops inside the store: `Busy` is
  observable to the caller, and ambiguous bytes must be resolved by recovery.

## 8. Compatibility decisions

- **Consumer imports preserved.** `Database`, `ReadTxn`, `WriteTxn`,
  `TableDef`, `RangeScan`, `KvEntry`, `KvErr`, and `PAGE_SIZE` remain
  importable from `x.kv`. `KvError` is an additive alias.
- **Existing tests are evidence, not current acceptance evidence.** The
  legacy `tests/issues/004_kv/*.kova` callers demonstrate the intended API and
  invariants, but they require the deferred implementation. This preflight
  deliberately makes them fail at runtime with `Unimplemented` instead of
  preserving the prior implementation's persistence/durability claims.
- **No new backend is claimed.** `storage.kova` names traits and records only;
  it does not wrap the host POSIX ABI, a pager, or a B+ tree. The earlier
  implementation's files remain outside this owned write set and are not
  part of the preflight surface.
- **No test-hook API.** Tests must use the public surface and normal errors;
  there are no feature flags that make stubs appear implemented.
- **No import of internals.** Only public `std.*` types are referenced. The
  package remains pure Keel at the interface level.
- **Format versioning.** `FORMAT_VERSION` is `1`; changing page layout,
  checksum, root framing, or key prefix encoding requires a new format/version
  decision and a contract revision before consumers rely on it.
- **Read-only compatibility.** `storage.kova` uses names that can coexist with
  future pager/tree implementation files. No legacy private type name is
  exported through public construction.
- **Database ownership.** `Database` remains copyable for borrowing, but only
  the handle returned by `open` owns the file. Copies are borrowed aliases;
  transaction handles retain the file independently.
- **Commit sync fixed.** `StorageConfig.create` retains its two-argument shape
  for source compatibility, but the returned policy is always `true`.
- **Root-selection compatibility.** `validate_root` now takes a
  `RecoveryPageView`. `validate_root_pair` takes one such view in place of
  the earlier two proof arguments, so cached results from different files or
  earlier reads cannot enter selection. `CommitRoot` remains constructible
  for publication. No legacy fixture calls the root validators.

## 9. Validation record

Validation performed for this preflight:

```sh
keelc check x/kv/kv.kova
keelc check x/kv/storage.kova
```

Both owned interface files check cleanly. A temporary consumer fixture importing
`x.kv.{Database, KvErr, TableDef, PAGE_SIZE}` also checked and ran cleanly,
observing `KvErr.Unimplemented` from `Database.open`.

During the cross-review repair, both `keelc check` commands still passed, and a
temporary fixture confirmed that `StorageConfig.create(PAGE_SIZE, false)`
returns `sync_on_commit == true` and that `MAX_RECORD_BYTES` is the inclusive
64 MiB bound.

All five legacy consumers under `tests/issues/004_kv/` (`transactions`, `typed`,
`recovery`, `mvcc`, and `overflow`) still type-check against the frozen
signatures. They are not run in this preflight because their assertions require
the deferred implementation.

For the recovery-view signature, an isolated consumer passed a
`RecoveryPageView` with trapping read methods to both validators and observed
`KvErr.Unimplemented` without a page read. Compiler checks rejected attempts
to pass a cached `VerifiedRoot` option or a `CommitRoot` to the pair selector.

`./scripts/test.sh` is the host acceptance check. It builds `x/sql`, `x/sqlite`,
the SQLite C++ runtime test, sketch tests, fixtures, and SQL-row issue tests.
This preflight intentionally does not add `x/kv` to that runner, because the
owned scope contains no executable implementation and the legacy KV fixtures
would assert unimplemented persistence semantics.

The local acceptance attempt reached and passed the native SQL/SQLite builds,
`tests/test_rt_sqlite.cpp`, all three sketch tests in normal and
`--sanitize=mem` modes, `x_sqlite_demo`, `x_sqlite_prod_demo`, and
`x_sql_pool_demo`. It then stopped in `x_sql_hook_demo` with the pre-existing
PostgreSQL listen runtime trap. Running the fixture from the unchanged
baseline reproduced the trap with exit status `101`.

A directory-wide `keelc check x/kv` also visits legacy implementation files
outside this write set; legacy `table.kova` references `ReadTxn` without a
package import and reports an independent error. That failure is not hidden or
rewritten here. The owned facade and storage files are the checked interface
surface for this wave.

## 10. Deferred implementation checklist

Later waves must implement, test, and only then claim:

- pager open/create, whole-page positional I/O, exclusive file locking,
  barriers, and safe reopen;
- CRC-32C sealing/validation against an independent implementation;
- copy-on-write tree insert/delete/split/merge/overflow handling;
- alternating root-slot publication and `CommitUncertain` recovery;
- reader registration, single-writer arbitration, and strict epoch reclamation;
- binary range ordering and typed prefix codecs; and
- crash/torn-page/reopen tests that prove no aborted page becomes reachable.

Until that work lands, the honest consumer behavior is
`KvErr.Unimplemented`.
