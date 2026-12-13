#pragma once

#include <array>
#include <cstddef>
#include <ostream>
#include <string>
#include <string_view>

namespace ezfa3fs {

// Typed mount-status channel. The quiet-mode whitelist in the CLI and every
// status emitter derive their prose from this single table, so the filter
// and the emitters cannot drift apart. Shared status prose must stay free
// of mount-kind vocabulary ("cartridge" is card-mount-only): image and disk
// mounts may adopt these statuses later without rewording.
enum class MountStatusKind {
    eraseExtent,     // "Erasing EZFA3FS extent: N%"      (USB cartridge only)
    programFile,     // "Programming EZFA3FS file: /path"
    programExtent,   // "Programming EZFA3FS extent: N%"  (USB cartridge only)
    gcStarting,      // idle GC pass beginning
    gcResuming,      // idle GC pass resumed after a pause
    gcPaused,        // idle GC yield to filesystem activity
    gcFailed,        // idle GC step failed
    gcReclaimed,     // blocks reclaimed by an idle GC pass
    gcComplete       // idle GC pass finished
};

// The fixed prose prefix of every status line. The complete line is the
// prefix, an optional detail, and a newline.
inline constexpr std::array<std::string_view, 9> mountStatusPrefixes = {
    std::string_view{"Erasing EZFA3FS extent: "},
    std::string_view{"Programming EZFA3FS file: "},
    std::string_view{"Programming EZFA3FS extent: "},
    std::string_view{
        "EZFA3FS filesystem idle; starting background garbage collection."},
    std::string_view{
        "EZFA3FS filesystem idle; resuming background garbage collection."},
    std::string_view{"EZFA3FS background garbage collection paused: "},
    std::string_view{"EZFA3FS idle garbage collection failed: "},
    std::string_view{"Idle GC reclaimed "},
    std::string_view{"Idle garbage collection complete: "}
};

inline constexpr std::string_view mountStatusPrefix(
    MountStatusKind kind) noexcept {

    return mountStatusPrefixes[static_cast<std::size_t>(kind)];
}

// Fixed prefix of every FUSE trace line. Mount logging routes lines with
// this prefix to their own trace log, so the router and the emitters share
// one constant and cannot drift apart.
inline constexpr std::string_view fuseTracePrefix = "FUSE TRACE ";

// Builds the complete status line so emitters write it in a single stream
// operation. The status filter holds its mutex per write, so one operation
// keeps concurrent emitters from interleaving fragments of different lines.
inline std::string mountStatusLine(
    MountStatusKind kind,
    std::string_view detail = {}) {

    std::string line{mountStatusPrefix(kind)};
    line.append(detail);
    line.push_back('\n');
    return line;
}

// Writes one complete diagnostic line in a single streambuf operation.
// The streambuf mutex serializes whole operations, not sequences of them,
// so a line assembled from multiple << calls can splice into a concurrent
// thread's in-flight line (FUSE threads and mount maintenance emit on the
// same stream). Every line shared by concurrent emitters must go through
// this helper.
inline void writeDiagnosticLine(std::ostream& out, std::string_view line) {
    out.write(line.data(), static_cast<std::streamsize>(line.size()));
}

} // namespace ezfa3fs
