#include "ezfa3fs/disk_block_device.hpp"
#include "ezfa3fs/live_mount_backend.hpp"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>
namespace fs=std::filesystem;
namespace {
void requireAt(bool value,int line){if(!value){std::cerr<<"requirement failed at line "<<line<<'\n';std::abort();}}
#define require(...) requireAt((__VA_ARGS__),__LINE__)
fs::path scratchImage() { return fs::temp_directory_path()/"ezfa3fs_disk_block_device_test.img"; }
void writeScratch(std::size_t bytes) {
    std::ofstream out(scratchImage(),std::ios::binary|std::ios::trunc);
    std::vector<std::uint8_t> pattern(64*1024,0xA5);
    for(std::size_t written=0;written<bytes;written+=pattern.size())
        out.write(reinterpret_cast<const char*>(pattern.data()),
                  static_cast<std::streamsize>(std::min(pattern.size(),bytes-written)));
}
}
int main() {
#if defined(_WIN32)
    std::cout<<"Disk block device tests are not supported on this build.\n";
    return 0;
#else
    std::string error;
    const auto image=scratchImage();
    writeScratch(1024*1024);
    {
        ezfa3fs::live::DiskBlockDevice device;
        require(device.open(image.string(),true,error));
        require(device.isOpen());
        require(device.sizeBytes()==1024*1024);
        require(device.capacityBytes()==1024*1024);
        require(device.blockCount()==16);
        require(ezfa3fs::live::Filesystem::format(device,error));
        std::vector<std::uint8_t> block(0x10000);
        require(device.read(5*0x10000,block.data(),block.size(),error));
        require(std::all_of(block.begin(),block.end(),[](std::uint8_t byte){return byte==0xFF;}));
        require(!device.read(16*0x10000,block.data(),64,error));
        {
            ezfa3fs::live::Filesystem filesystem(device);
            require(ezfa3fs::live::Filesystem::open(device,filesystem,error));
            require(filesystem.entries().empty());
            require(filesystem.putFile("hello.txt",{'h','e','l','l','o'},1234567890,error));
            std::vector<std::uint8_t> bytes;
            require(filesystem.readFile("hello.txt",bytes,error));
            require(bytes==std::vector<std::uint8_t>{'h','e','l','l','o'});
        }
        device.close();
        require(!device.isOpen());
        require(device.open(image.string(),true,error));
        {
            ezfa3fs::live::Filesystem filesystem(device);
            require(ezfa3fs::live::Filesystem::open(device,filesystem,error));
            require(filesystem.entries().size()==1);
            std::vector<std::uint8_t> bytes;
            require(filesystem.readFile("hello.txt",bytes,error));
            require(bytes.size()==5);
            ezfa3fs::LiveMountBackend backend(filesystem);
            require(backend.capacityBytes()==1024*1024);
            require(backend.freeBytes()<1024*1024);
        }
        device.close();
        require(device.open(image.string(),false,error));
        const std::uint8_t filler=0x42;
        require(!device.program(0,&filler,1,error));
        require(!device.eraseBlock(0,error));
        // Block 0 holds the committed superblock; the untouched tail block
        // must still be in erased (0xFF) state.
        std::vector<std::uint8_t> probe(0x10000);
        require(device.read(15*0x10000,probe.data(),probe.size(),error));
        require(std::all_of(probe.begin(),probe.end(),[](std::uint8_t byte){return byte==0xFF;}));
        device.close();
        require(!ezfa3fs::live::DiskBlockDevice().open("/definitely/not/a/disk/device",true,error));
        require(!error.empty());
        writeScratch(64*1024);
        ezfa3fs::live::DiskBlockDevice tiny;
        require(!tiny.open(image.string(),true,error));
        require(!error.empty());
    }
    std::error_code ignored;
    fs::remove(scratchImage(),ignored);
    std::cout<<"disk block device test passed.\n";
    return 0;
#endif
}
