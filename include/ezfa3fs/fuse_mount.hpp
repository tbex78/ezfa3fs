#pragma once
#include "ezfa3fs/mount_session.hpp"
#include <string>
namespace ezfa3fs {
int mountLiveCartridge(const std::string& mountpoint,bool foreground,
                       bool verify_referenced_data = false,
                       bool preserve_save_snapshot = true,
                       bool trace_enabled = false,
                       FsyncPolicy fsync_policy = FsyncPolicy::strict);
}
