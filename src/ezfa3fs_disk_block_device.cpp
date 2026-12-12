#include "ezfa3fs/disk_block_device.hpp"

#include <cerrno>
#include <cstring>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/disk.h>
#elif defined(__linux__)
#include <linux/fs.h>
#endif
#endif

namespace ezfa3fs::live {

DiskBlockDevice::~DiskBlockDevice() { close(); }

DiskBlockDevice::DiskBlockDevice(DiskBlockDevice&& other) noexcept
    : descriptor_(other.descriptor_),
      size_(other.size_),
      writable_(other.writable_) {
    other.descriptor_=-1;
    other.size_=0;
    other.writable_=false;
}

DiskBlockDevice& DiskBlockDevice::operator=(DiskBlockDevice&& other) noexcept {
    if(this==&other)return *this;
    close();
    descriptor_=other.descriptor_;
    size_=other.size_;
    writable_=other.writable_;
    other.descriptor_=-1;
    other.size_=0;
    other.writable_=false;
    return *this;
}

void DiskBlockDevice::close() noexcept {
#if !defined(_WIN32)
    if(descriptor_>=0) {
        ::close(descriptor_);
        descriptor_=-1;
    }
#endif
    size_=0;
    writable_=false;
}

#if defined(_WIN32)

bool DiskBlockDevice::open(const std::string&,bool,std::string& error) {
    error="USB disk devices are not supported on this build.";
    return false;
}

std::size_t DiskBlockDevice::blockCount() const noexcept { return 0; }

bool DiskBlockDevice::read(std::size_t,std::uint8_t*,std::size_t,std::string& error) const {
    error="USB disk devices are not supported on this build.";
    return false;
}

bool DiskBlockDevice::program(std::size_t,const std::uint8_t*,std::size_t,std::string& error) {
    error="USB disk devices are not supported on this build.";
    return false;
}

bool DiskBlockDevice::eraseBlock(std::size_t,std::string& error) {
    error="USB disk devices are not supported on this build.";
    return false;
}

#else // POSIX

bool DiskBlockDevice::open(const std::string& path,bool writable,std::string& error) {
    close();
    const int flags=(writable?O_RDWR:O_RDONLY)|O_CLOEXEC;
    const int descriptor=::open(path.c_str(),flags);
    if(descriptor<0) {
        error="Could not open disk device '"+path+"': "+std::strerror(errno);
        if(errno==EACCES||errno==EPERM)
            error+="; raw disk devices usually require elevated permissions (try sudo).";
        return false;
    }

    // lseek() reports the size of regular files and of Linux block devices;
    // macOS disk devices need the DKIOC geometry ioctls instead.
    std::uint64_t size=0;
    const auto end=::lseek(descriptor,0,SEEK_END);
    if(end>=0)size=static_cast<std::uint64_t>(end);
    if(size==0) {
#if defined(__APPLE__)
        std::uint64_t block_count=0;
        std::uint32_t block_size=0;
        if(::ioctl(descriptor,DKIOCGETBLOCKCOUNT,&block_count)==0&&
           ::ioctl(descriptor,DKIOCGETBLOCKSIZE,&block_size)==0&&
           block_size>0)
            size=block_count*block_size;
#elif defined(__linux__)
        std::uint64_t bytes=0;
        if(::ioctl(descriptor,BLKGETSIZE64,&bytes)==0)size=bytes;
#endif
    }
    if(size==0) {
        ::close(descriptor);
        error="Could not determine the size of disk device '"+path+"'.";
        return false;
    }

    const std::size_t blocks=static_cast<std::size_t>(size/NorFlash::block_size);
    if(blocks<3||blocks>NorFlash::maximum_image_blocks) {
        ::close(descriptor);
        error="'"+path+"' cannot hold an EZFA3FS filesystem; it must provide at "
              "least three 64-KiB blocks and stay within the format's 32-bit "
              "block-address limit.";
        return false;
    }

    descriptor_=descriptor;
    size_=size;
    writable_=writable;
    error.clear();
    return true;
}

std::size_t DiskBlockDevice::blockCount() const noexcept {
    return static_cast<std::size_t>(size_/NorFlash::block_size);
}

namespace {

bool withinBounds(std::uint64_t size,std::size_t offset,std::size_t length) noexcept {
    return offset<=size&&length<=size-offset;
}

bool transfer(int descriptor,off_t position,std::uint8_t* bytes,std::size_t length,
             bool writing,std::string& error) {
    std::size_t done=0;
    while(done<length) {
        const auto count=writing
            ?::pwrite(descriptor,bytes+done,length-done,position+static_cast<off_t>(done))
            : ::pread(descriptor,bytes+done,length-done,position+static_cast<off_t>(done));
        if(count<0) {
            if(errno==EINTR)continue;
            error=std::string(writing?"disk write failed: ":"disk read failed: ")+
                  std::strerror(errno);
            return false;
        }
        if(count==0) {
            error=writing?"disk write reported no progress":"unexpected end of disk device";
            return false;
        }
        done+=static_cast<std::size_t>(count);
    }
    error.clear();
    return true;
}

} // namespace

bool DiskBlockDevice::read(std::size_t offset,std::uint8_t* destination,
                           std::size_t size,std::string& error) const {
    if(!isOpen()) { error="disk device is not open";return false; }
    if(!withinBounds(size_,offset,size)) {
        error="disk read out of bounds";
        return false;
    }
    return transfer(descriptor_,static_cast<off_t>(offset),destination,size,false,error);
}

bool DiskBlockDevice::program(std::size_t offset,const std::uint8_t* source,
                              std::size_t size,std::string& error) {
    if(!isOpen()) { error="disk device is not open";return false; }
    if(!writable_) { error="disk device is open read-only";return false; }
    if(!withinBounds(size_,offset,size)) {
        error="disk write out of bounds";
        return false;
    }
    return transfer(descriptor_,static_cast<off_t>(offset),
                    const_cast<std::uint8_t*>(source),size,true,error);
}

bool DiskBlockDevice::eraseBlock(std::size_t block,std::string& error) {
    if(!writable_) { error="disk device is open read-only";return false; }
    if(block>=blockCount()) {
        error="disk erase block out of bounds";
        return false;
    }
    // NOR-style erase: the filesystem treats an all-0xFF block as blank.
    static thread_local const std::vector<std::uint8_t> erased(
        NorFlash::block_size,0xFF);
    return program(block*NorFlash::block_size,erased.data(),erased.size(),error);
}

#endif // POSIX

} // namespace ezfa3fs::live
