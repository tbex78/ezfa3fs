#pragma once

#include "ezfa3fs/live_filesystem.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

namespace ezfa3fs::live {

// BlockDevice view of a raw block device (an external USB disk such as
// /dev/rdisk6 on macOS or /dev/sdX on Linux) or of a regular file. Every
// read and write goes straight to the underlying storage, so a mounted
// filesystem needs no persistence observer. eraseBlock() writes 0xFF across
// the block, matching the NOR erase semantics the filesystem expects.
class DiskBlockDevice final : public BlockDevice {
public:
    DiskBlockDevice() = default;
    ~DiskBlockDevice() override;

    DiskBlockDevice(const DiskBlockDevice&) = delete;
    DiskBlockDevice& operator=(const DiskBlockDevice&) = delete;
    DiskBlockDevice(DiskBlockDevice&& other) noexcept;
    DiskBlockDevice& operator=(DiskBlockDevice&& other) noexcept;

    // Opens `path` for reading; `writable` additionally requests write
    // access. Fails when the device cannot be opened or is too small to
    // hold an EZFA3FS filesystem (at least three 64-KiB blocks).
    bool open(const std::string& path,bool writable,std::string& error);
    void close() noexcept;
    bool isOpen() const noexcept { return descriptor_>=0; }
    std::uint64_t sizeBytes() const noexcept { return size_; }

    std::size_t blockCount() const noexcept override;
    std::uint64_t capacityBytes() const noexcept override { return size_; }
    // A USB disk can be overwritten in place: unreferenced blocks do not need
    // to be 0xFF-blank before reuse, so the filesystem rewrites them directly.
    bool requiresErasedBlocks() const noexcept override { return false; }

    bool read(std::size_t offset,std::uint8_t* destination,std::size_t size,std::string& error) const override;
    bool program(std::size_t offset,const std::uint8_t* source,std::size_t size,std::string& error) override;
    bool eraseBlock(std::size_t block,std::string& error) override;

private:
    int descriptor_ = -1;
    std::uint64_t size_ = 0;
    bool writable_ = false;
};

} // namespace ezfa3fs::live
