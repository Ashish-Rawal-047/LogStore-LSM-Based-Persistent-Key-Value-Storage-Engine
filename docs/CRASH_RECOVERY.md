# Crash Recovery & Durability Guarantees

## Durability Modes (`SyncMode`)

| Mode             | Behavior per WAL Write                                | Crash Protection                                                   |
| ---------------- | ----------------------------------------------------- | ------------------------------------------------------------------ |
| `SyncMode::kSync` (default) | Direct OS write + `fsync` / `_commit` (`FlushFileBuffers`) | Survives sudden process termination **and** OS/power loss (within storage hardware cache guarantees) |
| `SyncMode::kFlush`          | Direct OS write to kernel page cache (no per-op `fsync`)   | Survives sudden process termination (`SIGKILL`, `TerminateProcess`, `std::_Exit`) |
| `SyncMode::kNone`           | Buffered in 64 KiB user-space buffer; flushed on threshold, rotation, or `close()` | Maximum throughput for benchmarks; unbuffered writes still in user space may be lost on sudden kill |

## Crash Consistency Across Lifecycle Events

### 1. Crash During Normal Writes
- Writes append to the WAL *before* updating the MemTable.
- On restart, `WAL::replay` validates the header and every record's CRC32 checksum.
- A **truncated tail record** (incomplete header or payload at EOF from a mid-write crash) is detected cleanly and truncated back to the last valid offset (`valid_bytes`) so normal writes can resume safely.
- Any **checksum mismatch** (`CRC32` failure) halts replay and throws `std::runtime_error` so silent corruption cannot produce invalid database state.

### 2. Crash During MemTable Flush
1. MemTable flush rotates the active WAL to `wal_<N+1>.log` before persisting `immutable_memtable_` to `sst_<id>.sst.tmp` and `sst_<id>.bloom.tmp`.
2. Both files are synced and atomically promoted via `atomicReplaceFile` (`MoveFileExW` with `MOVEFILE_WRITE_THROUGH` on Windows; `rename` + `fsync(dir)` on POSIX).
3. `MANIFEST` is atomically updated with the new SSTable and `min_wal_id = N+1`.
4. Only **after** `MANIFEST` is committed are WAL segments `< N+1` deleted.
- **Crash before `MANIFEST` commit**: `MANIFEST` still has `min_wal_id <= N`. On recovery, all WAL segments `>= min_wal_id` are replayed in order, restoring 100% of flushed and post-rotation writes. Orphan `.tmp` or unregistered `.sst`/`.bloom` files are deleted.
- **Crash after `MANIFEST` commit, before old WAL deletion**: `MANIFEST` already lists the new SSTable and `min_wal_id = N+1`. Startup deletes obsolete WAL segments `< N+1` without replaying stale entries.

### 3. Crash During Compaction
1. Compaction writes the merged output to `sst_<out>.sst.tmp` and `sst_<out>.bloom.tmp`, leaving all input SSTables untouched.
2. Output files are synced and promoted, and `MANIFEST` is atomically replaced.
3. Input SSTables are marked for deletion only after `MANIFEST` commits.
- **Crash before `MANIFEST` commit**: Input SSTables remain intact in `MANIFEST`; temp/orphan output files are cleaned up on startup.
- **Crash after `MANIFEST` commit**: `MANIFEST` points to the new compacted SSTable; any leftover old SSTables on disk are unreferenced and cleaned up on startup.

## Startup Recovery Sequence

1. Clean up stale `*.tmp` files in `db_dir`.
2. Load and CRC-verify `MANIFEST` (deleting any leftover `MANIFEST.tmp`).
3. Open all registered SSTables (oldest to newest), validating headers, footers, sparse index `MetaCRC32`, and `.bloom` checksums.
4. Remove unreferenced `sst_*.sst` / `sst_*.bloom` orphan files and WAL segments `< min_wal_id`.
5. Replay all WAL segments `>= min_wal_id` in ascending numeric ID order to reconstruct `active_memtable_`.
6. Reopen the latest valid WAL segment (or create a fresh one) and resume operations.
