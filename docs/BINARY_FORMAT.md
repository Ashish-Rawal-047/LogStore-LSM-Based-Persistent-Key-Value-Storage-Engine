# LSM-Lite Binary File Formats

All multi-byte integers are encoded in **little-endian** byte order. All checksums use standard IEEE 802.3 **CRC32** (`0xEDB88320` reflected polynomial).

## 1. Write-Ahead Log (`wal_XXXXXX.log`)

### File Header (16 bytes at offset 0)

| Field      | Size    | Description                    |
| ---------- | ------- | ------------------------------ |
| Magic      | 4 bytes | `0x4C57414C` (`"LWAL"`)        |
| Version    | 4 bytes | Format version (`1`)           |
| Segment ID | 8 bytes | Monotonic WAL segment ID       |

### WAL Record (21 bytes header + payload)

| Field    | Size           | Description                                        |
| -------- | -------------- | -------------------------------------------------- |
| CRC32    | 4 bytes        | CRC32 over `[SeqNum .. Value]`                     |
| SeqNum   | 8 bytes        | Monotonic sequence number                          |
| OpType   | 1 byte         | `1 = PUT`, `2 = DELETE` (tombstone)                |
| KeyLen   | 4 bytes        | Key byte length                                    |
| ValLen   | 4 bytes        | Value byte length (`0` for `DELETE`)               |
| Key      | `KeyLen` bytes | Raw key bytes                                      |
| Value    | `ValLen` bytes | Raw value bytes                                    |

## 2. Sorted String Table (`sst_XXXXXX.sst`)

### File Header (16 bytes at offset 0)

| Field      | Size    | Description                    |
| ---------- | ------- | ------------------------------ |
| Magic      | 4 bytes | `0x4C535354` (`"LSST"`)        |
| Version    | 4 bytes | Format version (`1`)           |
| SSTable ID | 8 bytes | Unique monotonic SSTable ID    |

### Data Section (starts at offset 16)

Records are stored in strictly ascending lexicographical key order using the same 21-byte record header + payload format as the WAL (`CRC32 | SeqNum | RecType | KeyLen | ValLen | Key | Value`).

### Sparse Index Section (starts at `IndexOffset`)

- `IndexCount` (`uint64_t`, 8 bytes)
- `IndexCount` entries (recorded every `Config::sstable_index_interval` keys):
  - `KeyLen` (`uint32_t`, 4 bytes)
  - `Key` (`KeyLen` bytes)
  - `FileOffset` (`uint64_t`, 8 bytes)
- `HasMaxKey` (`uint8_t`, 1 byte): `1` if non-empty SSTable, followed by `MaxKeyLen` (`uint32_t`, 4 bytes) + `MaxKey`.

### Footer (48 bytes at EOF)

| Field       | Size    | Description                                            |
| ----------- | ------- | ------------------------------------------------------ |
| IndexOffset | 8 bytes | Byte offset where Sparse Index Section starts          |
| IndexSize   | 8 bytes | Byte length of Sparse Index Section                    |
| RecordCount | 8 bytes | Total records stored in Data Section                   |
| MaxSeqNum   | 8 bytes | Highest sequence number in this SSTable                |
| MetaCRC32   | 4 bytes | CRC32 over `[SparseIndexSection + Footer[0..31]]`      |
| Version     | 4 bytes | Format version (`1`)                                   |
| Magic       | 4 bytes | `0x4C535354` (`"LSST"`)                                |
| Reserved    | 4 bytes | `0`                                                    |

## 3. Companion Bloom Filter (`sst_XXXXXX.bloom`)

### Header (32 bytes) + Bit Array

| Field       | Size               | Description                          |
| ----------- | ------------------ | ------------------------------------ |
| Magic       | 4 bytes            | `0x4C424C4D` (`"LBLM"`)              |
| Version     | 4 bytes            | Format version (`1`)                 |
| NumBits     | 8 bytes            | Bit array size `m` (multiple of 8)   |
| NumHashes   | 4 bytes            | Hash function count `k`              |
| PayloadCRC  | 4 bytes            | CRC32 over `[BitArray]`              |
| NumElements | 8 bytes            | Number of keys inserted              |
| BitArray    | `NumBits/8` bytes  | Raw Bloom filter bitset              |

## 4. Manifest (`MANIFEST`)

Line-oriented text metadata file guarded by a trailing `crc32=<8-hex-digits>` checksum over all preceding lines:

```text
LSM-MANIFEST-V1
next_sstable_id=5
next_sequence=1042
min_wal_id=3
sstable=3 128 4096 512 sst_000003.sst
sstable=4 64 2048 1024 sst_000004.sst
crc32=1a2b3c4d
```
