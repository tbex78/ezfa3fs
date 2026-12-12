#pragma once

#include "ezfa3fs/live_filesystem.hpp"

namespace ezfa3fs {

// Per-mount-type specifics that the shared session machinery cannot know.
// Mount-type specificity is expressed as a capability query, never as a
// branch on the mount kind, so introducing a new mount type only requires
// answering questions instead of editing shared code.
//
// The storage lifecycle hooks (open/persistence/close) belong to the
// MountLauncher, which the factorization plan introduces after this
// capability boundary; they are deliberately not present yet.
class MountProfile final {
public:
    // Derives capabilities from the storage device. Idle GC only reclaims
    // blocks on devices that must be erased before reuse; overwrite-capable
    // devices such as USB disks have no garbage to collect.
    static MountProfile fromDevice(
        const live::BlockDevice& device) noexcept {

        MountProfile profile;
        profile.idle_gc_applicable_ = device.requiresErasedBlocks();
        return profile;
    }

    bool idleGcApplicable() const noexcept {
        return idle_gc_applicable_;
    }

private:
    bool idle_gc_applicable_ = false;
};

} // namespace ezfa3fs
