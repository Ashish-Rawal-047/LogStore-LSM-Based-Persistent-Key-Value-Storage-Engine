#include "lsm/sstable.h"

#include <cstdio>
#include <fstream>

#include "test_framework.h"

using namespace lsm;

TEST_CASE(create_read_point_lookup_and_range_scan) {
    test::TempDir tmp("sst_basic");
    const std::filesystem::path sst_path = tmp.path / "sst_000001.sst";
    const std::filesystem::path bloom_path = tmp.path / "sst_000001.bloom";

    {
        SSTableBuilder builder(sst_path, bloom_path, 1, 100, 0.01, 4);
        for (int i = 0; i < 100; ++i) {
            char key[32];
            std::snprintf(key, sizeof(key), "key_%04d", i);
            ValueEntry entry;
            entry.sequence = static_cast<std::uint64_t>(i + 1);
            if (i % 10 == 0) {
                entry.is_tombstone = true;
            } else {
                entry.value = "val_" + std::to_string(i);
            }
            builder.add(key, entry);
        }
        auto result = builder.finish();
        ASSERT_EQ(result.metadata.record_count, 100ULL);
    }

    auto reader = SSTableReader::open(sst_path, bloom_path, 1);
    ASSERT_EQ(reader->recordCount(), 100ULL);
    ASSERT_EQ(reader->minKey(), "key_0000");
    ASSERT_EQ(reader->maxKey(), "key_0099");

    auto v42 = reader->get("key_0042", true, true);
    ASSERT_TRUE(v42.has_value());
    ASSERT_FALSE(v42->is_tombstone);
    ASSERT_EQ(v42->value, "val_42");

    auto v10 = reader->get("key_0010", true, true);
    ASSERT_TRUE(v10.has_value());
    ASSERT_TRUE(v10->is_tombstone);

    ASSERT_FALSE(reader->get("key_9999", true, true).has_value());
    ASSERT_FALSE(reader->get("key_0042_missing", false, true).has_value());

    auto scan = reader->rangeScan("key_0018", "key_0022");
    ASSERT_EQ(scan.size(), 5ULL);
    ASSERT_EQ(scan.front().first, "key_0018");
    ASSERT_EQ(scan.back().first, "key_0022");
}

TEST_CASE(empty_sstable_and_unsorted_rejection) {
    test::TempDir tmp("sst_empty");
    const std::filesystem::path sst_path = tmp.path / "sst_000001.sst";
    const std::filesystem::path bloom_path = tmp.path / "sst_000001.bloom";

    {
        SSTableBuilder builder(sst_path, bloom_path, 1, 1, 0.01, 16);
        auto res = builder.finish();
        ASSERT_EQ(res.metadata.record_count, 0ULL);
    }

    auto reader = SSTableReader::open(sst_path, bloom_path, 1);
    ASSERT_EQ(reader->recordCount(), 0ULL);
    ASSERT_FALSE(reader->get("anything", true, true).has_value());
    ASSERT_TRUE(reader->rangeScan("a", "z").empty());

    const std::filesystem::path bad_sst = tmp.path / "sst_000002.sst";
    const std::filesystem::path bad_bloom = tmp.path / "sst_000002.bloom";
    SSTableBuilder bad_builder(bad_sst, bad_bloom, 2, 10, 0.01, 4);
    bad_builder.add("b", ValueEntry{"2", false, 1});
    ASSERT_THROWS(bad_builder.add("a", ValueEntry{"1", false, 2}));
    bad_builder.abort();
}

TEST_CASE(sstable_corruption_detection) {
    test::TempDir tmp("sst_corrupt");
    const std::filesystem::path sst_path = tmp.path / "sst_000001.sst";
    const std::filesystem::path bloom_path = tmp.path / "sst_000001.bloom";

    {
        SSTableBuilder builder(sst_path, bloom_path, 1, 10, 0.01, 4);
        builder.add("alpha", ValueEntry{"111", false, 1});
        builder.add("beta", ValueEntry{"222", false, 2});
        builder.finish();
    }

    // Corrupt a byte inside the first data record.
    {
        std::fstream fs(sst_path, std::ios::binary | std::ios::in | std::ios::out);
        fs.seekp(static_cast<std::streamoff>(SSTableBuilder::kHeaderSize +
                                             SSTableBuilder::kRecordHeaderSize));
        char x = 'Z';
        fs.write(&x, 1);
    }

    auto reader = SSTableReader::open(sst_path, bloom_path, 1, true);
    ASSERT_THROWS(reader->get("alpha", false, true));

    // Corrupt the footer magic byte -> open() must fail.
    {
        const auto sz = std::filesystem::file_size(sst_path);
        std::fstream fs(sst_path, std::ios::binary | std::ios::in | std::ios::out);
        fs.seekp(static_cast<std::streamoff>(sz - 6));
        char bad = 0;
        fs.write(&bad, 1);
    }
    ASSERT_THROWS(SSTableReader::open(sst_path, bloom_path, 1, true));
}

int main() {
    return test::runAllTests("sstable_test");
}
