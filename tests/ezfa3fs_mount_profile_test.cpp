#include "ezfa3fs/cached_block_device.hpp"
#include "ezfa3fs/disk_block_device.hpp"
#include "ezfa3fs/live_filesystem.hpp"
#include "ezfa3fs/mount_profile.hpp"

#include <cstdlib>

// Phase-2 characterization: idle GC applicability is a capability derived
// from the storage device, never from the mount kind (plan section 3.1).
namespace {
void require(bool condition) { if(!condition)std::abort(); }
}

int main() {
    // NOR flash cartridges must be erased before reuse: idle GC applies.
    ezfa3fs::live::NorFlash flash;
    require(ezfa3fs::MountProfile::fromDevice(flash).idleGcApplicable());

    // Overwrite-capable USB disks have no garbage to collect: idle GC
    // silently declines (plan decision 3).
    ezfa3fs::live::DiskBlockDevice disk;
    require(!ezfa3fs::MountProfile::fromDevice(disk).idleGcApplicable());

    // The RAM cache decorator must forward the device capability.
    ezfa3fs::live::CachedBlockDevice cache(flash);
    require(ezfa3fs::MountProfile::fromDevice(cache).idleGcApplicable());
}
