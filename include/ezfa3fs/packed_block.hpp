#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ezfa3fs::live {

class SmallFileAllocationPolicy final {
public:
    static constexpr std::size_t threshold = 65440;

    bool shouldPack(std::size_t size) const noexcept {
        return size>0&&size<=threshold;
    }
};

struct PackedRecord final {
    std::uint32_t id = 0;
    std::uint64_t modified_time = 0;
    std::vector<std::uint8_t> bytes;
};

struct PackedRecordLocation final {
    std::uint32_t id = 0;
    std::uint32_t offset = 0;
};

class PackedBlock final {
public:
    static constexpr std::size_t block_size = 0x10000;
    static constexpr std::size_t header_size = 64;
    static constexpr std::size_t record_header_size = 32;

    static std::size_t encodedRecordSize(std::size_t byte_count) noexcept;
    static bool canEncode(const std::vector<PackedRecord>& records) noexcept;

    static bool encode(
        std::uint64_t generation,
        const std::vector<PackedRecord>& records,
        std::vector<std::uint8_t>& block,
        std::vector<PackedRecordLocation>& locations,
        std::string& error);

    static bool decode(
        const std::vector<std::uint8_t>& block,
        std::uint64_t& generation,
        std::vector<PackedRecord>& records,
        std::vector<PackedRecordLocation>& locations,
        std::string& error);
};

class PackedBlockAllocator final {
public:
    using Bin = std::vector<std::size_t>;

    // Canonical packing order: stable first-fit-decreasing over encoded
    // record sizes. Arrival-order first-fit leaves packing fragmentation
    // that a size-ordered plan avoids; on measured images FFD lands within
    // one block of optimal and stays deterministic regardless of the order
    // files were offered in. Returns stable-sort indices into `records`
    // (largest encoded size first, ties preserve arrival order); the caller
    // applies the permutation to whatever it pairs with each record.
    static std::vector<std::size_t> firstFitDecreasingOrder(
        const std::vector<PackedRecord>& records);

    static bool buildPlan(
        const std::vector<PackedRecord>& records,
        std::vector<Bin>& bins,
        std::string& error);
};

} // namespace ezfa3fs::live
