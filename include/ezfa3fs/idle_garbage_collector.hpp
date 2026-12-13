#pragma once

#include "ezfa3fs/live_filesystem.hpp"
#include "ezfa3fs/mount_session.hpp"
#include "ezfa3fs/mount_status.hpp"

#include <functional>
#include <iostream>
#include <sstream>
#include <string>

namespace ezfa3fs {

// Shared prose for the automatic-maintenance observer handed to
// LiveMountBackend, so cartridge, image, and disk mounts cannot drift apart
// (mount factorization plan, duplication inventory).
inline void reportAutomaticMaintenance(
    live::MaintenanceAction action) {

    std::ostringstream text;
    text<<"EZFA3FS automatic "
        <<(action==live::MaintenanceAction::garbage_collection?
           "garbage collection":"compaction")
        <<" started; the current write will resume when it completes.\n";
    writeDiagnosticLine(std::cerr,text.str());
}

// Drives a filesystem's garbage collection from the mount session's idle
// maintenance hook. One pass scans one block at a time and erases stale
// blocks in batches; the collector owns the pass state across hook calls.
//
// The collector must outlive the returned hook and every mount session
// that uses it.
class IdleGarbageCollector final {
public:
    explicit IdleGarbageCollector(live::Filesystem& filesystem)
        : filesystem_(filesystem) {}

    MountSession::IdleMaintenance hook() {
        return [this](
            bool fresh_pass,
            bool resynchronize,
            bool& complete,
            std::string& maintenance_error) {

            if(fresh_pass) {
                state_={};

                std::cerr
                    <<mountStatusLine(
                        MountStatusKind::gcStarting);
            }

            if(!filesystem_.collectGarbageStep(
                    state_,
                    resynchronize,
                    complete,
                    maintenance_error)) {
                return false;
            }

            if(!state_.last_reclaimed_blocks.empty()) {
                std::cerr
                    <<mountStatusLine(
                        MountStatusKind::gcReclaimed,
                        std::to_string(state_.last_reclaimed_blocks.size())+
                            " block(s); "+
                        std::to_string(state_.reclaimed_blocks)+
                            " total in this pass.");
            }

            if(complete) {
                std::cerr
                    <<mountStatusLine(
                        MountStatusKind::gcComplete,
                        std::to_string(state_.reclaimed_blocks)+
                            " block(s) reclaimed.");
            }

            return true;
        };
    }

private:
    live::Filesystem& filesystem_;
    live::GarbageCollectionState state_;
};

} // namespace ezfa3fs
