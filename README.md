# lsmkv

Two crash-safe key-value storage engines in C++17 behind one interface, built to compare them
fairly:

- **LSM tree** (`DB`): write-ahead log, lock-free-read skip list, SSTables with Bloom filters,
  CLOCK block cache, leveled compaction, snapshots, group commit
- **B+ tree** (`BTreeDB`): slotted pages, CLOCK buffer pool, transactions, ARIES recovery with
  fuzzy checkpoints

No dependencies beyond the standard library and POSIX.

## Results

500,000 keys, 16-byte keys, 100-byte values (55 MiB), 16 MiB of memory per engine. Median of
three runs in a 4-core Linux VM on a laptop (Core i5-1245U).

| Workload (ops/s) | LSM | B+ tree |
|---|---|---|
| Load, random keys | **277,000** | 19,700 |
| Update, random keys | **279,000** | 11,800 |
| Read, existing key | 87,000 | **115,000** |
| Read, missing key | **1,790,000** | 118,000 |
| Scan, 100 keys | 18,100 | **22,400** |
| Durable write, 1 thread | 555 | 606 |
| Durable write, 16 threads | **4,420** | 596 |

| Amplification | LSM | B+ tree |
|---|---|---|
| Bytes written per byte updated | **6.7** | 54.8 |
| Disk space per byte of data | **1.28** | 2.04 |

**Why.** A random update dirties a whole 4 KiB page in the B+ tree, which reaches the disk
twice: as a full image in the log (protection against torn pages) and in place. The LSM tree
writes the record to the log and then rewrites it a few times in sequential compactions. The
B+ tree wins reads because a key is in exactly one place; the LSM tree may check several files.
Bloom filters reverse that for missing keys. With 16 threads, group commit shares each fsync.

**Limits of this benchmark.** The OS page cache holds the whole data set, so reads measure CPU
cost, not disk latency. Write throughput varied by up to 1.6x between runs; amplification is
much more stable. The B+ tree serializes all calls with one mutex and has no group commit,
which is a property of this implementation, not of B+ trees. B+ tree space includes its log.

Reproduce: `lsmkv_bench /tmp/bench 500000 100 16` (use a Release build).

## Build and test (Linux or WSL)

```bash
cmake -S . -B ~/build-lsmkv -DCMAKE_BUILD_TYPE=Release
cmake --build ~/build-lsmkv -j
ctest --test-dir ~/build-lsmkv --output-on-failure
~/build-lsmkv/lsmkv_cli ~/demo.db            # LSM
~/build-lsmkv/lsmkv_cli --btree ~/demo-bt.db # B+ tree, with begin / commit / abort
```

Add `-DLSMKV_SANITIZE=address` or `thread` for sanitizer builds. Keep builds and databases out
of `/mnt/c`: fsync through the Windows mount distorts everything, and OneDrive would sync them.

## The guarantee

After a crash, the state equals the result of applying **some prefix of the committed write
history**, and that prefix contains every write acknowledged with `sync = true`. Batches and
transactions are atomic.

### LSM: redo only

| Rule | What breaks without it |
|---|---|
| Append to the log before the memtable | Readers see a write that is not in the log |
| Sync the old log before writing to a new one | Newer writes survive while older ones are lost |
| Sync tables and the directory before the manifest names them | The manifest points to missing files |
| Replace the manifest atomically; delete old files only afterwards | A crash leaves neither the old nor the new state |
| Keep tombstones until no deeper level has the key | Deleted data comes back |
| Keep versions that a snapshot can see | Snapshots change under the reader |

### B+ tree: ARIES

The buffer pool may write uncommitted pages (*steal*) and commit does not write pages
(*no-force*), so recovery needs both undo and redo:

1. **Analysis** reads the log from the last checkpoint and finds open transactions and the
   pages that may be out of date.
2. **Redo** repeats history from the oldest such change, for losers too, using page LSNs to
   skip what is already on disk.
3. **Undo** rolls back the losers, newest record first, logging compensation records (CLRs) so
   that a crash during undo resumes instead of starting over.

Design choices: one log record carries the changes to all pages an operation touched, which
makes splits atomic. Undo is logical (through the tree), because a later split may have moved
the key. The first change to a clean page logs the full page, so torn pages can be rebuilt.

## How it is tested

`FaultEnv` is an in-memory disk that simulates power loss: every unsynced write may be kept,
dropped, torn at sector boundaries or garbled, and every unsynced create, rename or delete may
be undone. `kill -9` cannot test this, because the OS page cache survives it.

- `test_crash`: random batches on both engines, power failing at random disk operations,
  including during recovery; the result must be an exact prefix of the history
- `test_aries`: interleaved transactions with aborts and checkpoints
- `test_engines`: random operations compared with `std::map`, plus snapshots and space reuse
- `test_concurrency`: atomicity and snapshot isolation under load; run it with ThreadSanitizer
- `test_wal`, `test_memtable`, `test_sstable`: formats and structures, with byte or bit flips

A campaign of 81,000 simulated crashes found no violation. The suite was also checked against
22 deliberately planted bugs (skipped fsyncs, a broken WAL rule, missing undo, ...): each one
makes at least one test fail. Longer runs: `test_crash 5000`, `test_aries 5000`.

## Where to start reading

1. `src/wal.cpp`, `src/lsm/memtable.cpp`: log format, skip list
2. `src/lsm/db.cpp`: `recover`, `submit` (group commit), `compact`
3. `src/lsm/sstable.cpp`: file format
4. `src/btree/btree_db.cpp`: `insert_into` (splits), `do_checkpoint`, `recover`, `roll_back`
5. `src/fault_env.cpp`: how power loss is simulated

## Known limits

- LSM recovery treats corruption in the middle of a log like a torn tail: later records are
  dropped and counted in `RecoveryInfo::bytes_dropped`.
- LSM compaction uses one thread; there is no compression.
- B+ tree: one global mutex, key + value up to 1000 bytes, nodes are never merged, lock
  conflicts return `busy` instead of waiting.
