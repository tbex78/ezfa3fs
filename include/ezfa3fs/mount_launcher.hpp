#pragma once

#include "ezfa3fs/mount_backend.hpp"
#include "ezfa3fs/mount_session.hpp"

#include <functional>
#include <memory>
#include <string>

namespace ezfa3fs {

// One mount sequence -- open storage, assemble the backend, run the FUSE
// session, close storage -- shared by every mount command. Card-specific
// behaviour (USB reconnects, save-bank restoration) enters only through the
// storage hooks; the launcher never learns what a cartridge is.
struct MountLaunchPlan final {
    std::string filesystem_name;
    std::string mountpoint;
    bool foreground = false;
    bool trace_enabled = false;
    FsyncPolicy fsync_policy = FsyncPolicy::strict;

    // Built after the backend is assembled, so it can close over objects
    // that only exist once storage is open.
    std::function<MountSession::IdleMaintenance()> idle_maintenance = {};

    // Optional storage lifecycle. open_storage runs first; when it fails,
    // launchMount reports the error and returns without closing. When
    // assemble_backend fails after a successful open, close_storage still
    // runs so no storage handle leaks.
    std::function<bool(std::string&)> open_storage = {};
    std::function<std::unique_ptr<MountBackend>(std::string&)>
        assemble_backend = {};
    std::function<bool(std::string&)> close_storage = {};
};

// Runs the mount described by the plan and returns the FUSE exit status. A
// storage close failure overrides the mount result, matching the historical
// card-mount behaviour.
int launchMount(MountLaunchPlan plan);

} // namespace ezfa3fs
