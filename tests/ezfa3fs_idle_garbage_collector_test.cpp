#include "ezfa3fs/idle_garbage_collector.hpp"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {
void require(bool condition, int line, const std::string* error) {
    if(!condition) {
        std::cerr<<"FAILED at line "<<line;
        if(error)std::cerr<<": "<<*error;
        std::cerr<<"\n";
        std::abort();
    }
}
#define REQUIRE(...) require(__VA_ARGS__,__LINE__,&error)
}

// The idle garbage collector drives one filesystem through a full garbage
// collection pass using only the mount session's idle-maintenance hook, and
// the filesystem stays valid afterwards (mount factorization phase 3).
int main() {
    ezfa3fs::live::NorFlash flash;
    ezfa3fs::live::Filesystem filesystem(flash);
    std::string error;

    REQUIRE(ezfa3fs::live::Filesystem::format(flash,error));
    REQUIRE(ezfa3fs::live::Filesystem::open(flash,filesystem,error));

    // Create garbage: write files, then remove them so their extents are
    // unreferenced but still occupy blocks.
    const std::vector<std::uint8_t> bytes(64*1024,'x');
    for(int index=0;index<8;++index)
        REQUIRE(filesystem.putFile(
            "junk"+std::to_string(index)+".bin",bytes,0,error));
    for(int index=0;index<8;++index)
        REQUIRE(filesystem.removeFile(
            "junk"+std::to_string(index)+".bin",error));

    ezfa3fs::IdleGarbageCollector collector(filesystem);
    const auto hook=collector.hook();

    bool complete=false;
    int passes=0;
    while(!complete&&passes<100000) {
        REQUIRE(hook(passes==0,false,complete,error));
        ++passes;
    }
    REQUIRE(complete);
    REQUIRE(passes>1);

    // The filesystem must still verify after the collector reclaimed its
    // blocks.
    REQUIRE(filesystem.verify(error));

    std::cout<<"IdleGarbageCollector reclaimed garbage over "<<passes
             <<" pass(es) and the filesystem verified.\n";
    return 0;
}
