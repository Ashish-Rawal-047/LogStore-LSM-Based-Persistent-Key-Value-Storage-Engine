#include "lsm/memtable.h"

#include "test_framework.h"

using namespace lsm;

TEST_CASE(insert_overwrite_and_tombstone) {
    MemTable mt;
    ASSERT_TRUE(mt.empty());

    mt.put("apple", "10", 1);
    mt.put("banana", "20", 2);
    mt.put("apple", "15", 3);

    ASSERT_EQ(mt.entryCount(), 2ULL);
    auto a = mt.get("apple");
    ASSERT_TRUE(a.has_value());
    ASSERT_FALSE(a->is_tombstone);
    ASSERT_EQ(a->value, "15");
    ASSERT_EQ(a->sequence, 3ULL);

    mt.remove("apple", 4);
    auto a_del = mt.get("apple");
    ASSERT_TRUE(a_del.has_value());
    ASSERT_TRUE(a_del->is_tombstone);
    ASSERT_EQ(a_del->sequence, 4ULL);

    ASSERT_FALSE(mt.get("missing").has_value());
}

TEST_CASE(sorted_iteration_and_range_scan) {
    MemTable mt;
    mt.put("dog", "4", 1);
    mt.put("apple", "1", 2);
    mt.put("cat", "3", 3);
    mt.put("banana", "2", 4);
    mt.put("elephant", "5", 5);
    mt.remove("cat", 6);

    auto scan = mt.rangeScan("banana", "dog");
    ASSERT_EQ(scan.size(), 3ULL);
    ASSERT_EQ(scan[0].first, "banana");
    ASSERT_EQ(scan[0].second.value, "2");
    ASSERT_EQ(scan[1].first, "cat");
    ASSERT_TRUE(scan[1].second.is_tombstone);
    ASSERT_EQ(scan[2].first, "dog");
    ASSERT_EQ(scan[2].second.value, "4");

    ASSERT_TRUE(mt.rangeScan("z", "a").empty());
}

TEST_CASE(memory_size_tracking_and_clear) {
    MemTable mt;
    const std::size_t threshold = 2048;
    int i = 0;
    while (mt.approximateSizeBytes() < threshold) {
        mt.put("key_" + std::to_string(i), std::string(64, 'x'), static_cast<std::uint64_t>(i + 1));
        ++i;
    }
    ASSERT_TRUE(mt.approximateSizeBytes() >= threshold);
    const std::size_t before_overwrite = mt.approximateSizeBytes();

    // Shrinking a value should reduce approximate memory usage.
    mt.put("key_0", "s", 999);
    ASSERT_TRUE(mt.approximateSizeBytes() < before_overwrite);

    mt.clear();
    ASSERT_TRUE(mt.empty());
    ASSERT_EQ(mt.approximateSizeBytes(), 0ULL);
}

int main() {
    return test::runAllTests("memtable_test");
}
