#include "lsm/bloom_filter.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <stdexcept>

#include "lsm/utilities.h"

namespace lsm {

namespace {

constexpr std::uint64_t kHashSeed1 = 0x9E3779B97F4A7C15ULL;
constexpr std::uint64_t kHashSeed2 = 0xBF58476D1CE4E5B9ULL;

}  // namespace

BloomFilter::BloomFilter(std::size_t expected_elements, double false_positive_rate) {
    const std::size_t n = std::max<std::size_t>(expected_elements, 1);
    const double p = std::clamp(false_positive_rate, 1e-9, 0.99);

    const double ln2 = std::log(2.0);
    const double raw_bits = -(static_cast<double>(n) * std::log(p)) / (ln2 * ln2);
    std::size_t bits = static_cast<std::size_t>(std::ceil(raw_bits));
    bits = std::max<std::size_t>(bits, 64);
    // Round up to a byte boundary.
    num_bits_ = ((bits + 7) / 8) * 8;

    const double raw_hashes = (static_cast<double>(num_bits_) / static_cast<double>(n)) * ln2;
    num_hashes_ = std::clamp<std::size_t>(
        static_cast<std::size_t>(std::llround(raw_hashes)), 1, 30);

    bits_.assign(num_bits_ / 8, 0);
}

void BloomFilter::add(const std::string& key) {
    if (bits_.empty()) {
        return;
    }
    const std::uint64_t h1 = hash64(key.data(), key.size(), kHashSeed1);
    std::uint64_t h2 = hash64(key.data(), key.size(), kHashSeed2);
    if ((h2 & 1ULL) == 0) {
        h2 |= 1ULL;  // Ensure non-zero odd stride for full-period coverage.
    }

    for (std::size_t i = 0; i < num_hashes_; ++i) {
        const std::size_t bit_idx = static_cast<std::size_t>((h1 + i * h2) % num_bits_);
        bits_[bit_idx >> 3] |= static_cast<std::uint8_t>(1U << (bit_idx & 7U));
    }
    ++num_elements_;
}

bool BloomFilter::mayContain(const std::string& key) const {
    if (bits_.empty()) {
        return true;
    }
    const std::uint64_t h1 = hash64(key.data(), key.size(), kHashSeed1);
    std::uint64_t h2 = hash64(key.data(), key.size(), kHashSeed2);
    if ((h2 & 1ULL) == 0) {
        h2 |= 1ULL;
    }

    for (std::size_t i = 0; i < num_hashes_; ++i) {
        const std::size_t bit_idx = static_cast<std::size_t>((h1 + i * h2) % num_bits_);
        if ((bits_[bit_idx >> 3] & static_cast<std::uint8_t>(1U << (bit_idx & 7U))) == 0) {
            return false;
        }
    }
    return true;
}

std::vector<std::uint8_t> BloomFilter::serialize() const {
    // Header (32 bytes):
    // Magic(4) | Version(4) | NumBits(8) | NumHashes(4) | PayloadCRC32(4) | NumElements(8)
    std::vector<std::uint8_t> out;
    out.reserve(kHeaderSize + bits_.size());
    appendU32(out, kMagic);
    appendU32(out, kVersion);
    appendU64(out, static_cast<std::uint64_t>(num_bits_));
    appendU32(out, static_cast<std::uint32_t>(num_hashes_));
    const std::uint32_t payload_crc = crc32(bits_.data(), bits_.size());
    appendU32(out, payload_crc);
    appendU64(out, static_cast<std::uint64_t>(num_elements_));
    out.insert(out.end(), bits_.begin(), bits_.end());
    return out;
}

BloomFilter BloomFilter::deserialize(const std::uint8_t* data, std::size_t length) {
    if (length < kHeaderSize) {
        throw std::runtime_error("Corrupted Bloom filter: buffer too small");
    }
    const std::uint32_t magic = decodeU32(data);
    const std::uint32_t version = decodeU32(data + 4);
    if (magic != kMagic || version != kVersion) {
        throw std::runtime_error("Corrupted Bloom filter: invalid magic or version");
    }

    const std::uint64_t num_bits = decodeU64(data + 8);
    const std::uint32_t num_hashes = decodeU32(data + 16);
    const std::uint32_t expected_crc = decodeU32(data + 20);
    const std::uint64_t num_elements = decodeU64(data + 24);

    if (num_bits == 0 || (num_bits % 8) != 0 || num_hashes == 0) {
        throw std::runtime_error("Corrupted Bloom filter: invalid geometry");
    }
    const std::size_t expected_bytes = static_cast<std::size_t>(num_bits / 8);
    if (length != kHeaderSize + expected_bytes) {
        throw std::runtime_error("Corrupted Bloom filter: size mismatch");
    }

    const std::uint32_t actual_crc = crc32(data + kHeaderSize, expected_bytes);
    if (actual_crc != expected_crc) {
        throw std::runtime_error("Corrupted Bloom filter: CRC32 mismatch");
    }

    BloomFilter bf;
    bf.num_bits_ = static_cast<std::size_t>(num_bits);
    bf.num_hashes_ = static_cast<std::size_t>(num_hashes);
    bf.num_elements_ = static_cast<std::size_t>(num_elements);
    bf.bits_.assign(data + kHeaderSize, data + length);
    return bf;
}

std::uint64_t BloomFilter::saveToFile(const std::filesystem::path& path) const {
    const std::vector<std::uint8_t> encoded = serialize();
    return writeFileAtomically(path, encoded.data(), encoded.size());
}

BloomFilter BloomFilter::loadFromFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        throw std::runtime_error("Failed to open Bloom filter file: " + path.string());
    }
    const std::streamoff size = in.tellg();
    if (size < static_cast<std::streamoff>(kHeaderSize)) {
        throw std::runtime_error("Corrupted Bloom filter file (truncated): " + path.string());
    }
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(size));
    in.seekg(0, std::ios::beg);
    if (!in.read(reinterpret_cast<char*>(buf.data()), size)) {
        throw std::runtime_error("Failed to read Bloom filter file: " + path.string());
    }
    return deserialize(buf.data(), buf.size());
}

}  // namespace lsm
