#include "lsm/wal.h"

#include <filesystem>
#include <fstream>
#include <vector>

#include "test_framework.h"

using namespace lsm;

TEST_CASE(serialize_and_deserialize_put_delete) {
    test::TempDir tmp("wal_ser");
    const std::filesystem::path wal_path = tmp.path / "wal_000001.log";

    WAL wal;
    wal.open(wal_path, 1, SyncMode::kFlush);
    wal.append(WALRecord{1, RecordType::kPut, "alice", "100"});
    wal.append(WALRecord{2, RecordType::kPut, "bob", "200"});
    wal.append(WALRecord{3, RecordType::kDelete, "alice", ""});
    wal.close();

    WALReplayResult res = WAL::replay(wal_path);
    ASSERT_FALSE(res.corruption_detected);
    ASSERT_FALSE(res.truncated_tail);
    ASSERT_EQ(res.segment_id, 1ULL);
    ASSERT_EQ(res.records.size(), 3ULL);

    ASSERT_EQ(res.records[0].sequence, 1ULL);
    ASSERT_EQ(res.records[0].type, RecordType::kPut);
    ASSERT_EQ(res.records[0].key, "alice");
    ASSERT_EQ(res.records[0].value, "100");

    ASSERT_EQ(res.records[1].sequence, 2ULL);
    ASSERT_EQ(res.records[1].type, RecordType::kPut);
    ASSERT_EQ(res.records[1].key, "bob");
    ASSERT_EQ(res.records[1].value, "200");

    ASSERT_EQ(res.records[2].sequence, 3ULL);
    ASSERT_EQ(res.records[2].type, RecordType::kDelete);
    ASSERT_EQ(res.records[2].key, "alice");
    ASSERT_EQ(res.records[2].value, "");
}

TEST_CASE(truncated_tail_record_handled_safely) {
    test::TempDir tmp("wal_trunc");
    const std::filesystem::path wal_path = tmp.path / "wal_000001.log";

    {
        WAL wal;
        wal.open(wal_path, 1, SyncMode::kSync);
        wal.append(WALRecord{1, RecordType::kPut, "k1", "v1"});
        wal.append(WALRecord{2, RecordType::kPut, "k2", "v2"});
        wal.close();
    }

    const std::uint64_t original_size = std::filesystem::file_size(wal_path);

    // Append a partial third record (simulating crash mid-write).
    {
        std::ofstream out(wal_path, std::ios::binary | std::ios::app);
        std::vector<std::uint8_t> encoded = WAL::serializeRecord(
            WALRecord{3, RecordType::kPut, "k3", "long_value_payload"});
        out.write(reinterpret_cast<const char*>(encoded.data()),
                  static_cast<std::streamsize>(encoded.size() / 2));
    }

    WALReplayResult res = WAL::replay(wal_path, 64 * 1024 * 1024, true);
    ASSERT_TRUE(res.truncated_tail);
    ASSERT_FALSE(res.corruption_detected);
    ASSERT_EQ(res.records.size(), 2ULL);
    ASSERT_EQ(res.valid_bytes, original_size);
    ASSERT_EQ(std::filesystem::file_size(wal_path), original_size);
}

TEST_CASE(corrupted_crc_detected_and_not_silently_ignored) {
    test::TempDir tmp("wal_crc");
    const std::filesystem::path wal_path = tmp.path / "wal_000001.log";

    {
        WAL wal;
        wal.open(wal_path, 1, SyncMode::kFlush);
        wal.append(WALRecord{1, RecordType::kPut, "key_one", "val_one"});
        wal.append(WALRecord{2, RecordType::kPut, "key_two", "val_two"});
        wal.close();
    }

    // Flip a byte inside the first record's payload.
    {
        std::fstream fs(wal_path, std::ios::binary | std::ios::in | std::ios::out);
        fs.seekp(static_cast<std::streamoff>(WAL::kFileHeaderSize + WAL::kRecordHeaderSize + 1));
        char bad = 'X';
        fs.write(&bad, 1);
    }

    WALReplayResult res = WAL::replay(wal_path);
    ASSERT_TRUE(res.corruption_detected);
    ASSERT_EQ(res.records.size(), 0ULL);
}

TEST_CASE(buffered_sync_mode_flushes_on_close) {
    test::TempDir tmp("wal_none");
    const std::filesystem::path wal_path = tmp.path / "wal_000007.log";

    {
        WAL wal;
        wal.open(wal_path, 7, SyncMode::kNone);
        for (int i = 0; i < 100; ++i) {
            wal.append(WALRecord{static_cast<std::uint64_t>(i + 1),
                                 RecordType::kPut,
                                 "k" + std::to_string(i),
                                 "v" + std::to_string(i)});
        }
        wal.close();
    }

    WALReplayResult res = WAL::replay(wal_path);
    ASSERT_FALSE(res.corruption_detected);
    ASSERT_FALSE(res.truncated_tail);
    ASSERT_EQ(res.records.size(), 100ULL);
    ASSERT_EQ(res.segment_id, 7ULL);
}

int main() {
    return test::runAllTests("wal_test");
}
