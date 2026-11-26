#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace lsm {

class BloomFilter {
public:
    static constexpr std::uint32_t kMagic = 0x4C424C4D;  // "LBLM"
    static constexpr std::uint32_t kVersion = 1;
    static constexpr std::size_t kHeaderSize = 32;

    BloomFilter() = default;
    BloomFilter(std::size_t expected_elements, double false_positive_rate);

    void add(const std::string& key);
    bool mayContain(const std::string& key) const;

    std::size_t bitCount() const { return num_bits_; }
    std::size_t hashCount() const { return num_hashes_; }
    std::size_t elementCount() const { return num_elements_; }
    std::size_t byteSize() const { return bits_.size(); }

    std::vector<std::uint8_t> serialize() const;
    static BloomFilter deserialize(const std::uint8_t* data, std::size_t length);

    std::uint64_t saveToFile(const std::filesystem::path& path) const;
    static BloomFilter loadFromFile(const std::filesystem::path& path);

private:
    std::size_t num_bits_ = 64;
    std::size_t num_hashes_ = 1;
    std::size_t num_elements_ = 0;
    std::vector<std::uint8_t> bits_;
};

}  // namespace lsm
