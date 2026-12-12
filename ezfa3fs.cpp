#include "ezfa3fs/byte_storage.hpp"
#include "ezfa3fs/cached_block_device.hpp"
#include "ezfa3fs/disk_block_device.hpp"
#include "ezfa3fs/cartridge_storage.hpp"
#include "ezfa3fs/cartridge_live_device.hpp"
#include "ezfa3fs/cartridge_programmer.hpp"
#include "ezfa3fs/cartridge_flash_geometry.hpp"
#include "ezfa3fs/fuse_mount.hpp"
#include "ezfa3fs/idle_garbage_collector.hpp"
#include "ezfa3fs/mount_launcher.hpp"
#include "ezfa3fs/mount_profile.hpp"
#include "ezfa3fs/live_filesystem.hpp"
#include "ezfa3fs/live_mount_backend.hpp"
#include "ezfa3fs/live_cartridge_session.hpp"
#include "ezfa3fs/mount_status.hpp"
#include "ezfa3fs/version.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <charconv>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string_view>
namespace fs=std::filesystem;
namespace {

class TimestampedStreamBuffer final : public std::streambuf {
public:
    explicit TimestampedStreamBuffer(std::streambuf* destination)
        : destination_(destination) {}

protected:
    int_type overflow(int_type character) override {
        if(traits_type::eq_int_type(character,traits_type::eof()))
            return traits_type::not_eof(character);

        std::lock_guard<std::mutex> lock(mutex_);
        writeCharacter(traits_type::to_char_type(character));
        return character;
    }

    std::streamsize xsputn(const char* data,std::streamsize size) override {
        std::lock_guard<std::mutex> lock(mutex_);

        for(std::streamsize index=0;index<size;++index)
            writeCharacter(data[index]);

        return size;
    }

    int sync() override {
        std::lock_guard<std::mutex> lock(mutex_);
        return destination_->pubsync();
    }

private:
    static std::string timestamp() {
        const auto now=std::chrono::system_clock::now();
        const auto milliseconds=
            std::chrono::duration_cast<std::chrono::milliseconds>(
                now.time_since_epoch())%1000;

        const std::time_t time=
            std::chrono::system_clock::to_time_t(now);

        std::tm local{};
#if defined(_WIN32)
        localtime_s(&local,&time);
#else
        localtime_r(&time,&local);
#endif

        char date[32]{};
        std::strftime(
            date,
            sizeof(date),
            "%Y-%m-%d %H:%M:%S",
            &local);

        std::ostringstream out;
        out
            <<'['
            <<date
            <<'.'
            <<std::setfill('0')
            <<std::setw(3)
            <<milliseconds.count()
            <<"] ";

        return out.str();
    }

    void writeCharacter(char character) {
        if(at_line_start_&&character!='\r') {
            const auto prefix=timestamp();
            destination_->sputn(
                prefix.data(),
                static_cast<std::streamsize>(prefix.size()));
            at_line_start_=false;
        }

        destination_->sputc(character);

        // A carriage return starts a terminal progress-line replacement just
        // as a newline starts a new logical line. Prefix every replacement
        // consistently so a shorter unprefixed update cannot leave remnants
        // of the preceding timestamped text visible.
        if(character=='\n'||character=='\r')
            at_line_start_=true;
    }

    std::streambuf* destination_;
    std::mutex mutex_;
    bool at_line_start_=true;
};

class MountStatusStreamBuffer final : public std::streambuf {
public:
    explicit MountStatusStreamBuffer(std::streambuf* destination)
        : destination_(destination) {}

protected:
    int_type overflow(int_type character) override {
        if(traits_type::eq_int_type(character,traits_type::eof()))
            return traits_type::not_eof(character);

        std::lock_guard<std::mutex> lock(mutex_);
        writeCharacter(traits_type::to_char_type(character));
        return character;
    }

    std::streamsize xsputn(
        const char* data,
        std::streamsize size) override {

        std::lock_guard<std::mutex> lock(mutex_);

        for(std::streamsize index=0;index<size;++index)
            writeCharacter(data[index]);

        return size;
    }

    int sync() override {
        std::lock_guard<std::mutex> lock(mutex_);
        return destination_->pubsync();
    }

private:
    // The quiet-mode whitelist is the typed status table itself, so the
    // filter and the emitters cannot drift apart (mount factorization
    // phase 1).
    static constexpr std::array<std::string_view,9> prefixes_=
        ezfa3fs::mountStatusPrefixes;

    static bool isPossibleStatusPrefix(std::string_view text) {
        for(const auto prefix:prefixes_) {
            if(prefix.substr(0,std::min(prefix.size(),text.size()))==text)
                return true;
        }

        return false;
    }

    static bool isCompleteStatusPrefix(std::string_view text) {
        for(const auto prefix:prefixes_) {
            if(text.size()>=prefix.size()&&
               text.substr(0,prefix.size())==prefix)
                return true;
        }

        return false;
    }

    void beginForwarding() {
        if(pending_separator_!='\0') {
            destination_->sputc(pending_separator_);
            pending_separator_='\0';
        }

        destination_->sputn(
            candidate_.data(),
            static_cast<std::streamsize>(candidate_.size()));
        candidate_.clear();
        forwarding_=true;
    }

    void writeCharacter(char character) {
        if(character=='\n'||character=='\r') {
            const bool separator_was_written=forwarding_;

            if(separator_was_written)
                destination_->sputc(character);

            candidate_.clear();
            forwarding_=false;
            discarding_=false;
            pending_separator_=separator_was_written?'\0':character;
            return;
        }

        if(forwarding_) {
            destination_->sputc(character);
            return;
        }

        if(discarding_)
            return;

        candidate_.push_back(character);

        if(isCompleteStatusPrefix(candidate_)) {
            beginForwarding();
        } else if(!isPossibleStatusPrefix(candidate_)) {
            candidate_.clear();
            pending_separator_='\0';
            discarding_=true;
        }
    }

    std::streambuf* destination_;
    std::mutex mutex_;
    std::string candidate_;
    char pending_separator_='\0';
    bool forwarding_=false;
    bool discarding_=false;
};

std::string mountLogTimestamp() {
    const auto now=std::chrono::system_clock::now();

    const auto milliseconds=
        std::chrono::duration_cast<std::chrono::milliseconds>(
            now.time_since_epoch())%1000;

    const std::time_t time=
        std::chrono::system_clock::to_time_t(now);

    std::tm local{};

#if defined(_WIN32)
    localtime_s(&local,&time);
#else
    localtime_r(&time,&local);
#endif

    char date[32]{};

    std::strftime(
        date,
        sizeof(date),
        "%Y%m%d-%H%M%S",
        &local);

    std::ostringstream out;

    out
        <<date
        <<'-'
        <<std::setfill('0')
        <<std::setw(3)
        <<milliseconds.count();

    return out.str();
}

fs::path expandMountLogDirectory(
    const std::string& directory_text) {

    if(directory_text.empty())
        throw std::runtime_error(
            "--logfile requires a directory path");

    // Expand "~" and "~/..." for convenience because shell expansion is
    // not guaranteed inside an argument such as --logfile=~/Logs.
    if(directory_text=="~" ||
       directory_text.rfind("~/",0)==0) {

        const char* home=std::getenv("HOME");

#if defined(_WIN32)
        if(!home||!*home)
            home=std::getenv("USERPROFILE");
#endif

        if(!home||!*home)
            throw std::runtime_error(
                "could not determine the current user's home directory");

        if(directory_text=="~")
            return fs::path(home);

        return
            fs::path(home)/
            directory_text.substr(2);
    }

    return fs::path(directory_text);
}

fs::path mountLogPath(
    const std::string& directory_text,
    std::string_view command_name,
    std::string_view suffix,
    const std::string& stamp) {

    const auto directory=
        expandMountLogDirectory(
            directory_text);

    std::error_code error;

    fs::create_directories(
        directory,
        error);

    if(error) {
        throw std::runtime_error(
            "could not create log directory "+
            directory.string()+
            ": "+
            error.message());
    }

    return
        directory/
        (std::string(command_name)+"-"+
         stamp+"-"+
         std::string(suffix)+".log");
}

// Routes every line to the terminal leg and to exactly one log file: lines
// carrying the fixed FUSE trace prefix go to the trace log, everything else
// to the main log. Only as many characters as the prefix needs are held
// back, so live terminal progress is not delayed, and a line that merely
// looks like a trace line stays visible wherever it was sent.
class MountTraceRoutingStreamBuffer final : public std::streambuf {
public:
    MountTraceRoutingStreamBuffer(
        std::streambuf* terminal,
        std::streambuf* main_file,
        std::streambuf* trace_file,
        bool terminal_shows_trace)
        : terminal_(terminal),
          main_file_(main_file),
          trace_file_(trace_file),
          terminal_shows_trace_(terminal_shows_trace) {}

protected:
    int_type overflow(int_type character) override {
        if(traits_type::eq_int_type(character,traits_type::eof()))
            return traits_type::not_eof(character);

        std::lock_guard<std::mutex> lock(mutex_);
        writeCharacter(traits_type::to_char_type(character));
        return character;
    }

    std::streamsize xsputn(const char* data,std::streamsize size) override {
        std::lock_guard<std::mutex> lock(mutex_);

        for(std::streamsize index=0;index<size;++index)
            writeCharacter(data[index]);

        return size;
    }

    int sync() override {
        std::lock_guard<std::mutex> lock(mutex_);
        flushPending();

        return terminal_->pubsync()==0&&
               main_file_->pubsync()==0&&
               trace_file_->pubsync()==0
            ? 0
            : -1;
    }

private:
    enum class Routing : char { undecided, main, trace };

    static bool startsWithTracePrefix(const std::string& text) {
        return text.size()>=ezfa3fs::fuseTracePrefix.size()&&
            text.compare(
                0,
                ezfa3fs::fuseTracePrefix.size(),
                ezfa3fs::fuseTracePrefix)==0;
    }

    static bool couldBeTracePrefix(const std::string& text) {
        return text.size()<ezfa3fs::fuseTracePrefix.size()&&
            ezfa3fs::fuseTracePrefix.compare(
                0,text.size(),text)==0;
    }

    std::streambuf* fileDestination(Routing routing) const {
        return routing==Routing::trace?trace_file_:main_file_;
    }

    void writeLine(const std::string& line,Routing routing) {
        fileDestination(routing)->sputn(
            line.data(),
            static_cast<std::streamsize>(line.size()));

        if(routing!=Routing::trace||terminal_shows_trace_)
            terminal_->sputn(
                line.data(),
                static_cast<std::streamsize>(line.size()));
    }

    void writeCharacter(char character) {
        if(routing_!=Routing::undecided) {
            if(routing_==Routing::trace&&terminal_shows_trace_)
                terminal_->sputc(character);

            fileDestination(routing_)->sputc(character);

            if(character=='\n'||character=='\r')
                routing_=Routing::undecided;
            return;
        }

        pending_.push_back(character);

        const bool line_ended=
            character=='\n'||character=='\r';

        if(!line_ended&&
           pending_.size()<ezfa3fs::fuseTracePrefix.size()&&
           couldBeTracePrefix(pending_))
            return; // still could become a trace line; keep buffering

        routing_=
            startsWithTracePrefix(pending_)?
            Routing::trace:
            Routing::main;

        writeLine(pending_,routing_);
        pending_.clear();

        if(line_ended)
            routing_=Routing::undecided;
    }

    void flushPending() {
        if(pending_.empty())
            return;

        const auto routing=
            startsWithTracePrefix(pending_)?
            Routing::trace:
            Routing::main;

        writeLine(pending_,routing);
        pending_.clear();
        routing_=Routing::undecided;
    }

    std::streambuf* terminal_;
    std::streambuf* main_file_;
    std::streambuf* trace_file_;
    bool terminal_shows_trace_;
    std::string pending_;
    Routing routing_=Routing::undecided;
    std::mutex mutex_;
};

// One logging component for every mount command (mount factorization plan
// section 10). The terminal shows everything under --verbose without
// timestamps and whitelisted status lines otherwise. --logfile=DIR writes
// everything timestamped into accumulating main/trace files whose names
// carry millisecond precision.
class MountLogging final {
public:
    MountLogging(
        std::string_view command_name,
        bool verbose,
        const std::string& log_directory)
        : original_(std::cerr.rdbuf()) {

        // The banners go to the original stream before any filter is
        // installed, so they stay visible even in quiet mode.
        std::ostream banner(original_);

        if(verbose)
            banner
                <<"Verbose "<<command_name
                <<" logging enabled.\n";

        if(!log_directory.empty()) {
            const auto stamp=mountLogTimestamp();

            // One shared timestamp keeps both files in the same series.
            main_path_=
                mountLogPath(
                    log_directory,command_name,"main",stamp);
            trace_path_=
                mountLogPath(
                    log_directory,command_name,"trace",stamp);

            // Logs accumulate across mounts: never truncate a previous
            // mount's files.
            main_file_.open(
                main_path_,
                std::ios::out|std::ios::app);
            trace_file_.open(
                trace_path_,
                std::ios::out|std::ios::app);

            if(!main_file_||!trace_file_)
                throw std::runtime_error(
                    "could not create log files for "+
                    std::string(command_name));

            banner
                <<command_name<<" main log file: "
                <<main_path_
                <<'\n'
                <<command_name<<" trace log file: "
                <<trace_path_
                <<'\n';

            timestamped_main_=
                std::make_unique<TimestampedStreamBuffer>(
                    main_file_.rdbuf());
            timestamped_trace_=
                std::make_unique<TimestampedStreamBuffer>(
                    trace_file_.rdbuf());

            if(!verbose)
                status_filter_=
                    std::make_unique<MountStatusStreamBuffer>(
                        original_);

            routing_=
                std::make_unique<MountTraceRoutingStreamBuffer>(
                    verbose?
                        static_cast<std::streambuf*>(original_):
                        status_filter_.get(),
                    timestamped_main_.get(),
                    timestamped_trace_.get(),
                    verbose);

            std::cerr.rdbuf(routing_.get());
        } else if(!verbose) {
            // Neither option: keep diagnostics quiet but always expose
            // operational status.
            status_filter_=
                std::make_unique<MountStatusStreamBuffer>(
                    original_);

            std::cerr.rdbuf(status_filter_.get());
        }

        // --verbose without --logfile: keep the original buffer; the
        // terminal already shows everything, unadorned.
    }

    ~MountLogging() {
        std::cerr.flush();
        std::cerr.rdbuf(original_);

        if(main_file_.is_open())
            main_file_.flush();

        if(trace_file_.is_open())
            trace_file_.flush();
    }

private:
    std::streambuf* original_;
    fs::path main_path_;
    fs::path trace_path_;
    std::ofstream main_file_;
    std::ofstream trace_file_;
    std::unique_ptr<MountStatusStreamBuffer> status_filter_;
    std::unique_ptr<TimestampedStreamBuffer> timestamped_main_;
    std::unique_ptr<TimestampedStreamBuffer> timestamped_trace_;
    std::unique_ptr<MountTraceRoutingStreamBuffer> routing_;
};

enum class MountCommandKind {
    card,
    image,
    disk
};

std::string_view mountCommandName(MountCommandKind kind) {
    switch(kind) {
        case MountCommandKind::card:return "card-mount";
        case MountCommandKind::image:return "mount";
        case MountCommandKind::disk:return "disk-mount";
    }

    return "mount";
}

struct MountCliOptions final {
    bool writable = false;
    bool foreground = false;
    bool verify = false;                  // card-mount only
    bool verbose = false;
    bool skip_snapshot_restore = false;   // card-mount only
    bool relaxed_sync = false;            // card-mount only
    std::string log_directory;
};

// Parses the mount commands' options through one table (mount factorization
// plan section 9.2). --verbose=PATH and --verbose PATH are retired:
// --verbose takes no value and --logfile=DIR selects the log files. The
// card-only options are rejected for the other mount commands. On failure
// the reason is reported on stderr and false is returned.
bool parseMountCliOptions(
    int argc,
    char** argv,
    int first_option,
    MountCommandKind kind,
    MountCliOptions& options) {

    const std::string command{mountCommandName(kind)};
    const bool card=kind==MountCommandKind::card;

    for(int index=first_option;index<argc;++index) {
        const std::string option(argv[index]);

        if(option=="--writable")
            options.writable=true;
        else if(option=="--foreground")
            options.foreground=true;
        else if(option=="--verbose") {
            if(index+1<argc&&
               std::string(argv[index+1]).rfind("-",0)!=0) {
                std::cerr
                    <<"--verbose does not take a file path; "
                    <<"use --logfile=DIR to write logs.\n";
                return false;
            }

            options.verbose=true;
        }
        else if(option.rfind("--verbose=",0)==0) {
            std::cerr
                <<"--verbose= is retired; "
                <<"use --logfile=DIR to write logs.\n";
            return false;
        }
        else if(card&&option=="--verify")
            options.verify=true;
        else if(card&&option=="--skip-snapshot-restore")
            options.skip_snapshot_restore=true;
        else if(card&&option=="--relaxed-sync")
            options.relaxed_sync=true;
        else if(option.rfind("--logfile=",0)==0) {
            constexpr const char* prefix="--logfile=";

            options.log_directory=
                option.substr(
                    std::char_traits<char>::length(prefix));

            if(options.log_directory.empty()) {
                std::cerr
                    <<"--logfile requires a directory path.\n";
                return false;
            }
        }
        else {
            std::cerr
                <<"Unknown "<<command
                <<" option: "<<option
                <<'\n';
            return false;
        }
    }

    return true;
}

class ReadOnlyBlockDevice final
    : public ezfa3fs::live::BlockDevice {
public:
    explicit ReadOnlyBlockDevice(ezfa3fs::live::BlockDevice& device)
        : device_(device) {}

    bool read(std::size_t offset,std::uint8_t* destination,
              std::size_t size,std::string& error) const override {
        return device_.read(offset,destination,size,error);
    }

    bool program(std::size_t,const std::uint8_t*,std::size_t,
                 std::string& error) override {
        error="cartridge device is read-only";
        return false;
    }

    bool eraseBlock(std::size_t,std::string& error) override {
        error="cartridge device is read-only";
        return false;
    }

private:
    ezfa3fs::live::BlockDevice& device_;
};

class ReadOnlyCartridgeDevice final
    : public ezfa3fs::live::BlockDevice {
public:
    explicit ReadOnlyCartridgeDevice(ezfa3fs::CartridgeStorage& storage)
        : storage_(storage) {}

    bool read(std::size_t offset,std::uint8_t* destination,
              std::size_t size,std::string& error) const override {
        return storage_.read(offset,destination,size,error);
    }

    bool program(std::size_t,const std::uint8_t*,std::size_t,
                 std::string& error) override {
        error="cartridge device is read-only";
        return false;
    }

    bool eraseBlock(std::size_t,std::string& error) override {
        error="cartridge device is read-only";
        return false;
    }

private:
    ezfa3fs::CartridgeStorage& storage_;
};

bool readFile(const fs::path& p,std::vector<std::uint8_t>& b) {
    std::ifstream in(p,std::ios::binary); if(!in)return false;
    b.assign(std::istreambuf_iterator<char>(in),{}); return in.good()||in.eof();
}
bool writeFile(const fs::path& p,const std::uint8_t* d,std::size_t n) {
    std::ofstream out(p,std::ios::binary|std::ios::trunc); if(!out)return false;
    out.write(reinterpret_cast<const char*>(d),static_cast<std::streamsize>(n)); return out.good();
}
std::uint64_t fileModifiedTime(const fs::path& path) {
    std::error_code error;const auto file_time=fs::last_write_time(path,error);
    if(error)return 0;
    const auto system_time=std::chrono::time_point_cast<std::chrono::seconds>(
        file_time-fs::file_time_type::clock::now()+std::chrono::system_clock::now());
    const auto seconds=system_time.time_since_epoch().count();
    return seconds>0?static_cast<std::uint64_t>(seconds):0;
}
void usage() {
    std::cout<<R"(Usage:
  ezfa3fs format [--size SIZE] IMAGE.ezfa3fs
  ezfa3fs format --direct-boot [--size SIZE] IMAGE.ezfa3fs [ROM.gba]
  ezfa3fs info IMAGE.ezfa3fs
  ezfa3fs list IMAGE.ezfa3fs
  ezfa3fs verify IMAGE.ezfa3fs
  ezfa3fs mkdir IMAGE.ezfa3fs DIRECTORY
  ezfa3fs put IMAGE.ezfa3fs SOURCE_FILE [DESTINATION]
  ezfa3fs put-many IMAGE.ezfa3fs SOURCE_FILE...
  ezfa3fs get IMAGE.ezfa3fs FILE OUTPUT_FILE
  ezfa3fs rm IMAGE.ezfa3fs FILE
  ezfa3fs rmdir IMAGE.ezfa3fs DIRECTORY
  ezfa3fs gc IMAGE.ezfa3fs
  ezfa3fs compact IMAGE.ezfa3fs [--rebuild]
  ezfa3fs space IMAGE.ezfa3fs
  ezfa3fs mount IMAGE.ezfa3fs MOUNTPOINT [--writable] --foreground [--verbose] [--logfile=DIR]
  ezfa3fs disk-format [--quick] DEVICE
  ezfa3fs disk-mount DEVICE MOUNTPOINT [--writable] --foreground [--verbose] [--logfile=DIR]
  ezfa3fs disk-info DEVICE
  ezfa3fs disk-list DEVICE
  ezfa3fs disk-verify DEVICE
  ezfa3fs disk-gc DEVICE
  ezfa3fs disk-compact DEVICE [--rebuild]
  ezfa3fs disk-space DEVICE
  ezfa3fs card-mount MOUNTPOINT [--writable] --foreground [--verify] [--verbose] [--logfile=DIR] [--skip-snapshot-restore] [--relaxed-sync]
  ezfa3fs card-pull IMAGE.ezfa3fs
  ezfa3fs card-format [--direct-boot]
  ezfa3fs card-write IMAGE.ezfa3fs [--skip-verification]
  ezfa3fs card-put-many SOURCE_FILE... [--skip-snapshot-restore]
  ezfa3fs card-info
  ezfa3fs card-gc
  ezfa3fs card-compact [--rebuild]
  ezfa3fs card-space
  ezfa3fs card-read-block BLOCK OUTPUT.bin
  ezfa3fs card-erase-plan BLOCK
  ezfa3fs card-erase-block BLOCK
  ezfa3fs card-program-block BLOCK INPUT.bin
  ezfa3fs --version

--rebuild (compact, disk-compact, card-compact) rewrites every file once:
peak RAM is roughly the total file size. It re-imports files in descending
size order, so packed blocks reach a near-optimal count even on nearly full
images. Plain compact only re-packs in place when a blank extent is large
enough; when it cannot, it prints a hint instead of staying silent. A
rebuild that cannot improve the block count leaves the device untouched and
reports the image as already optimal.)";

}
bool confirm(const std::string& prompt) { std::cout<<prompt<<" [y/N]: "<<std::flush;std::string answer;std::getline(std::cin,answer);return answer=="y"||answer=="Y"||answer=="yes"||answer=="YES"; }
ezfa3fs::live::Filesystem::ScanProgress progressReporter(std::string label) {
    return [label=std::move(label),displayed=101u](std::size_t completed,
                                                   std::size_t total) mutable {
        const auto percent=total==0?100u:static_cast<unsigned>(completed*100/total);
        if(percent==displayed)return;
        displayed=percent;
        std::cerr<<'\r'<<label<<": "<<percent<<'%'<<std::flush;
        if(completed==total)std::cerr<<'\n';
    };
}
bool loadLive(const fs::path& path,ezfa3fs::live::NorFlash& flash,ezfa3fs::live::Filesystem& filesystem) {
    std::string error;
    if(!flash.load(path.string(),error)||!ezfa3fs::live::Filesystem::open(flash,filesystem,error)){std::cerr<<error<<'\n';return false;}
    return true;
}
#ifdef __APPLE__
// macOS exposes every disk twice: /dev/diskN (buffered) and /dev/rdiskN
// (raw). Raw access avoids host buffer-cache coherency problems when
// formatting or directly writing a disk.
bool appleRawDiskVariant(const fs::path& path,fs::path& raw) {
    const auto name=path.filename().string();
    if(name.size()<5||name.compare(0,4,"disk")!=0)return false;
    for(std::size_t index=4;index<name.size();++index)
        if(!std::isdigit(static_cast<unsigned char>(name[index])))return false;
    const fs::path candidate=path.parent_path()/('r'+name);
    std::error_code probe;
    if(!fs::exists(candidate,probe))return false;
    raw=candidate;return true;
}
#endif
fs::path resolveDiskPath(const fs::path& path) {
#ifdef __APPLE__
    fs::path raw;
    if(appleRawDiskVariant(path,raw)){
        std::cerr<<"Using raw disk device "<<raw<<" instead of buffered "<<path<<".\n";
        return raw;
    }
#endif
    return path;
}
bool parseImageSize(std::string_view text,std::size_t& blocks,std::string& error) {
    if(text.empty()){error="image size is empty";return false;}
    std::size_t multiplier=1;
    const char suffix=text.back();
    if(suffix=='K'||suffix=='k'){multiplier=1024;text.remove_suffix(1);}
    else if(suffix=='M'||suffix=='m'){multiplier=1024*1024;text.remove_suffix(1);}
    else if(suffix=='G'||suffix=='g'){multiplier=1024ull*1024ull*1024ull;text.remove_suffix(1);}
    std::uint64_t value=0;
    const auto parsed=std::from_chars(text.data(),text.data()+text.size(),value);
    if(parsed.ec!=std::errc{}||parsed.ptr!=text.data()+text.size()||value==0||
       value>std::numeric_limits<std::uint64_t>::max()/multiplier) {
        error="invalid image size; use bytes or a K, M, or G suffix";
        return false;
    }
    const auto bytes=value*multiplier;
    constexpr auto maximum_bytes=static_cast<std::uint64_t>(
        ezfa3fs::live::NorFlash::maximum_image_blocks)*
        ezfa3fs::live::NorFlash::block_size;
    if(bytes>maximum_bytes) {
        error="image exceeds the format's 32-bit block-address limit";return false;
    }
    blocks=static_cast<std::size_t>((bytes+ezfa3fs::live::NorFlash::block_size-1)/
                                    ezfa3fs::live::NorFlash::block_size);
    if(blocks<3){error="image size must be at least 192K (three 64-KiB blocks)";return false;}
    if(blocks>ezfa3fs::live::NorFlash::maximum_image_blocks) {
        error="image exceeds the format's 32-bit block-address limit";return false;
    }
    error.clear();return true;
}
int liveFormat(const fs::path& path,std::size_t blocks) { ezfa3fs::live::NorFlash flash(blocks);std::string error;
    if(!ezfa3fs::live::Filesystem::format(flash,error)||!flash.save(path.string(),error)){std::cerr<<error<<'\n';return 1;}
    std::cout<<"Formatted EZFA3FS "<<ezfa3fs::live::format_version
             <<" image "<<path<<" ("<<(flash.capacityBytes()/1024/1024)
             <<" MiB, "<<blocks<<" blocks).\n";return 0;
}
int liveFormatDirectBoot(const fs::path& path,const fs::path& rom_path,std::size_t blocks) {
    if(!fs::is_regular_file(rom_path)){std::cerr<<"Input is not a regular file: "<<rom_path<<'\n';return 1;}
    std::vector<std::uint8_t> rom;if(!readFile(rom_path,rom)){std::cerr<<"Could not read input ROM: "<<rom_path<<'\n';return 1;}
    ezfa3fs::live::NorFlash flash(blocks);std::string error;
    if(!ezfa3fs::live::Filesystem::formatDirectBoot(flash,rom_path.filename().string(),rom,fileModifiedTime(rom_path),error)||
       !flash.save(path.string(),error)){std::cerr<<error<<'\n';return 1;}
    std::cout<<"Formatted direct-boot EZFA3FS "
             <<ezfa3fs::live::direct_boot_format_version<<" image "<<path
             <<" with "<<rom_path.filename()<<" at cartridge offset 0.\n";return 0;
}
int liveFormatDirectBootEmpty(const fs::path& path,std::size_t blocks) {
    ezfa3fs::live::NorFlash flash(blocks);std::string error;
    if(!ezfa3fs::live::Filesystem::formatDirectBootEmpty(flash,error)||!flash.save(path.string(),error)){
        std::cerr<<error<<'\n';return 1;
    }
    std::cout<<"Formatted empty direct-boot EZFA3FS "
             <<ezfa3fs::live::direct_boot_format_version<<" image "<<path
             <<". Add exactly one root-level .gba ROM with put or a writable cartridge mount.\n";return 0;
}
void printLiveEntries(const ezfa3fs::live::Filesystem& filesystem) { std::cout<<"EZFA3FS generation "<<filesystem.generation()<<"\n";
    for(const auto& entry:filesystem.entries())std::cout<<(entry.directory?"directory ":"file      ")<<std::setw(10)<<entry.size<<"  "<<entry.name<<'\n';
    std::cout<<"Free blocks: "<<filesystem.freeBlocks()<<'\n'; }
void printLiveInfo(const ezfa3fs::live::Filesystem& filesystem) {
    const auto identity=filesystem.formatIdentity();
    std::cout
        <<"Layout:                "
        <<(identity.layout==ezfa3fs::live::Layout::direct_boot?
           "direct-boot":"standard")<<'\n'
        <<"Format version:        "<<identity.version<<'\n'
        <<"Generation:            "<<filesystem.generation()<<'\n'
        <<"Packed storage:        "
        <<(identity.packed_storage?"enabled":"disabled")<<'\n'
        <<"Entries:               "<<filesystem.entries().size()<<'\n'
        <<"Active metadata block: "<<filesystem.activeSuperblock()<<'\n';
}
void printLiveCompaction(const ezfa3fs::live::CompactionReport& report) {
    std::cout<<"Garbage blocks reclaimed: "<<report.garbage_blocks_reclaimed<<'\n'
             <<"Files relocated:          "<<report.files_relocated<<'\n'
             <<"Data blocks relocated:    "<<report.blocks_relocated<<'\n'
             <<"Packed blocks reclaimed:  "<<report.packed_blocks_reclaimed<<'\n';
    if(report.packed_repack_skipped_blocks)
        std::cout<<"Packed repack skipped: no blank extent for "
                 <<report.packed_repack_skipped_blocks
                 <<" block(s); retry with --rebuild\n";
    if(report.rebuild_already_optimal)
        std::cout<<"Rebuild skipped: image is already optimal; device not touched.\n";
}
void printLiveSpace(const ezfa3fs::live::Filesystem& filesystem,
                    const ezfa3fs::live::SpaceReport& report,
                    bool erased_required=true) {
    constexpr std::size_t kib_per_block=ezfa3fs::live::NorFlash::block_size/1024;
    const auto available=report.erased_blocks+report.reclaimable_blocks;
    // On overwrite-capable devices (USB disks) free blocks are reusable as-is:
    // they were never erased and never need to be, so use neutral labels.
    const char* reusable_label=erased_required?"Erased reusable blocks:         "
                                              :"Reusable free blocks:           ";
    const char* extent_label=erased_required?"Largest erased extent:          "
                                            :"Largest free extent:            ";
    std::cout<<"EZFA3FS generation "<<filesystem.generation()<<" space report\n"
             <<"Active data blocks:             "<<report.active_blocks<<'\n'
             <<reusable_label<<report.erased_blocks<<'\n'
             <<"Unreferenced programmed blocks: "<<report.reclaimable_blocks<<'\n'
             <<"Total potentially available:    "<<available<<'\n'
             <<extent_label<<report.largest_erased_extent
             <<" blocks ("<<report.largest_erased_extent*kib_per_block<<" KiB)\n"
             <<"Largest extent after GC:         "<<report.largest_post_gc_extent
             <<" blocks ("<<report.largest_post_gc_extent*kib_per_block<<" KiB)\n"
             <<"Garbage collection recommended: "<<(report.reclaimable_blocks?"yes":"no")<<'\n'
             <<"Active-data fragmentation:      "
             <<(report.largest_post_gc_extent<available?"yes":"no")<<'\n';
}
int liveInfo(const fs::path& path) {
    ezfa3fs::live::NorFlash flash;
    ezfa3fs::live::Filesystem filesystem(flash);
    if(!loadLive(path,flash,filesystem))return 1;
    printLiveInfo(filesystem);
    return 0;
}
int liveList(const fs::path& path) { ezfa3fs::live::NorFlash flash;ezfa3fs::live::Filesystem filesystem(flash);if(!loadLive(path,flash,filesystem))return 1;printLiveEntries(filesystem);return 0; }
int liveVerify(const fs::path& path) { ezfa3fs::live::NorFlash flash;ezfa3fs::live::Filesystem filesystem(flash);if(!loadLive(path,flash,filesystem))return 1;std::string error;
    if(!filesystem.verify(error)){std::cerr<<error<<'\n';return 1;}std::cout<<"Verified EZFA3FS generation "<<filesystem.generation()<<" with "<<filesystem.entries().size()<<" entries.\n";return 0; }
int liveMount(const fs::path& image,const fs::path& mountpoint,
              const MountCliOptions& options) {
    std::error_code path_error;
    const fs::path persistent_image=
        fs::absolute(image,path_error).lexically_normal();
    if(path_error) {
        std::cerr<<"Could not resolve image path "<<image<<": "
                 <<path_error.message()<<'\n';
        return 1;
    }

    ezfa3fs::live::NorFlash flash;ezfa3fs::live::Filesystem filesystem(flash);
    if(!loadLive(persistent_image,flash,filesystem))return 1;std::string error;
    if(!filesystem.verify(error)){std::cerr<<error<<'\n';return 1;}

    if(options.writable) {
        std::fstream probe(
            persistent_image,
            std::ios::binary|std::ios::in|std::ios::out);
        if(!probe) {
            std::cerr<<"EZFA3FS image is not writable: "
                     <<persistent_image<<'\n';
            return 1;
        }
    }

    ezfa3fs::LiveMountBackend::PersistenceObserver persist;
    if(options.writable) {
        persist=[&flash,persistent_image](std::string& save_error) {
            return flash.save(persistent_image.string(),save_error);
        };
    }

    // Idle garbage collection applies only where the device can erase
    // blocks; MountProfile answers that question for every device kind. A
    // read-only mount cannot erase and never collects garbage.
    std::unique_ptr<ezfa3fs::IdleGarbageCollector> idle_gc;
    if(options.writable&&
       ezfa3fs::MountProfile::fromDevice(flash).idleGcApplicable())
        idle_gc=std::make_unique<ezfa3fs::IdleGarbageCollector>(filesystem);

    ezfa3fs::MountLaunchPlan plan;
    plan.filesystem_name="ezfa3fs-image";
    plan.mountpoint=mountpoint.string();
    plan.foreground=options.foreground;
    plan.trace_enabled=options.verbose||!options.log_directory.empty();
    plan.assemble_backend=[&filesystem,&options,&persist](std::string&)
            ->std::unique_ptr<ezfa3fs::MountBackend> {
        return std::make_unique<ezfa3fs::LiveMountBackend>(
            filesystem,
            options.writable?
                ezfa3fs::live::Filesystem::MaintenanceObserver{
                    ezfa3fs::reportAutomaticMaintenance}:
                ezfa3fs::live::Filesystem::MaintenanceObserver{},
            persist,
            options.writable);
    };
    if(idle_gc)
        plan.idle_maintenance=[&idle_gc]() {
            return idle_gc->hook();
        };

    return ezfa3fs::launchMount(std::move(plan));
}
int diskFormat(const fs::path& path,bool quick) {
    const fs::path resolved=resolveDiskPath(path);
    ezfa3fs::live::DiskBlockDevice device;std::string error;
    if(!device.open(resolved.string(),true,error)){std::cerr<<error<<'\n';return 1;}
    std::cout<<"Disk device:   "<<resolved<<'\n'
             <<"Capacity:      "<<device.sizeBytes()<<" bytes ("
             <<device.blockCount()<<" blocks of "
             <<ezfa3fs::live::NorFlash::block_size<<" bytes)\n";
    if(quick)std::cout<<"\nNOTE: quick format only rewrites the filesystem "
"superblocks. Every other block is free: on this disk device existing data "
"is overwritten directly as new files are written -- no erasure needed.\n";
    else std::cout<<"\nWARNING: formatting erases every block of this device and "
"destroys all existing data, including partition tables and volumes. "
"Unmount any volumes on the device first (for example: "
"diskutil unmountDisk <disk identifier>).\n";
    if(!confirm(std::string(quick?"Quick format ":"Erase and format ")+resolved.string()+" as EZFA3FS?")){
        std::cout<<"Cancelled; device was not modified.\n";return 1;
    }
    if(quick)std::cout<<"Quick formatting "<<resolved<<"...\n";
    else std::cout<<"Erasing and formatting "<<resolved<<"... this can take a "
"while on large disks.\n";
    const bool formatted=quick?ezfa3fs::live::Filesystem::formatQuick(device,error)
                              :ezfa3fs::live::Filesystem::format(device,error,
                                   progressReporter("Erasing disk blocks"));
    if(!formatted){std::cerr<<error<<'\n';return 1;}
    std::cout<<(quick?"Quick formatted ":"Formatted ")<<resolved<<" as EZFA3FS "
             <<ezfa3fs::live::format_version<<" ("
             <<device.blockCount()<<" blocks).\n"
             <<"Mount it with: ezfa3fs disk-mount "<<resolved
             <<" MOUNTPOINT --writable\n";
    return 0;
}
bool openDiskFilesystem(const fs::path& resolved,
                        ezfa3fs::live::DiskBlockDevice& device,
                        ezfa3fs::live::Filesystem& filesystem,bool writable) {
    std::string error;
    if(!device.open(resolved.string(),writable,error)){std::cerr<<error<<'\n';return false;}
    if(!ezfa3fs::live::Filesystem::open(device,filesystem,error)){
        std::cerr<<resolved<<" does not contain an EZFA3FS filesystem: "<<error
                 <<"\nFormat it first with: ezfa3fs disk-format "<<resolved<<'\n';
        return false;
    }
    return true;
}
int diskInfo(const fs::path& path) {
    const fs::path resolved=resolveDiskPath(path);
    ezfa3fs::live::DiskBlockDevice device;
    ezfa3fs::live::Filesystem filesystem(device);
    if(!openDiskFilesystem(resolved,device,filesystem,false))return 1;
    printLiveInfo(filesystem);
    std::cout<<"Capacity:            "<<device.sizeBytes()<<" bytes\n"
             <<"Blocks:              "<<device.blockCount()<<'\n'
             <<"Free blocks:         "<<filesystem.freeBlocks()<<'\n';
    return 0;
}
int diskList(const fs::path& path) {
    const fs::path resolved=resolveDiskPath(path);
    ezfa3fs::live::DiskBlockDevice device;
    ezfa3fs::live::Filesystem filesystem(device);
    if(!openDiskFilesystem(resolved,device,filesystem,false))return 1;
    printLiveEntries(filesystem);
    return 0;
}
int diskVerify(const fs::path& path) {
    const fs::path resolved=resolveDiskPath(path);
    ezfa3fs::live::DiskBlockDevice device;
    ezfa3fs::live::Filesystem filesystem(device);
    if(!openDiskFilesystem(resolved,device,filesystem,false))return 1;
    std::string error;
    if(!filesystem.verify(error,progressReporter("Verifying EZFA3FS disk"))){
        std::cerr<<error<<'\n';return 1;
    }
    std::cout<<"Verified EZFA3FS generation "<<filesystem.generation()<<" with "
             <<filesystem.entries().size()<<" entries on "<<resolved<<".\n";
    return 0;
}
int diskGarbageCollect(const fs::path& path) {
    const fs::path resolved=resolveDiskPath(path);
    std::cout<<"WARNING: this will erase unreferenced EZFA3FS data blocks on "
             <<resolved<<".\n"
             <<"Unmount the disk before continuing.\n";
    if(!confirm("Proceed")){std::cout<<"Cancelled; device was not modified.\n";return 1;}
    ezfa3fs::live::DiskBlockDevice device;
    ezfa3fs::live::Filesystem filesystem(device);
    if(!openDiskFilesystem(resolved,device,filesystem,true))return 1;
    std::string error;
    if(!filesystem.verify(error,progressReporter("Verifying EZFA3FS disk"))){
        std::cerr<<error<<'\n';return 1;
    }
    std::size_t reclaimed=0;
    if(!filesystem.collectGarbage(reclaimed,error,
                                  progressReporter("Collecting EZFA3FS garbage"))){
        std::cerr<<error<<'\n';return 1;
    }
    std::cout<<"Reclaimed "<<reclaimed<<" EZFA3FS block(s) on "<<resolved<<".\n";
    return 0;
}
int diskCompact(const fs::path& path,bool rebuild=false) {
    const fs::path resolved=resolveDiskPath(path);
    std::cout<<"WARNING: this will relocate EZFA3FS files and erase their old "
             <<resolved<<" blocks.\n"
             <<"Unmount the disk before continuing.\n";
    if(!confirm("Proceed")){std::cout<<"Cancelled; device was not modified.\n";return 1;}
    ezfa3fs::live::DiskBlockDevice device;
    ezfa3fs::live::Filesystem filesystem(device);
    if(!openDiskFilesystem(resolved,device,filesystem,true))return 1;
    std::string error;ezfa3fs::live::CompactionReport report;
    if(!filesystem.verify(error,progressReporter("Verifying EZFA3FS disk"))||
       !filesystem.compact(report,error,
                           progressReporter("Preparing EZFA3FS compaction"),
                           rebuild)){
        std::cerr<<error<<'\n';return 1;
    }
    std::cout<<"Compacted and verified "<<resolved<<".\n";
    printLiveCompaction(report);
    return 0;
}
int diskSpace(const fs::path& path) {
    const fs::path resolved=resolveDiskPath(path);
    ezfa3fs::live::DiskBlockDevice device;
    ezfa3fs::live::Filesystem filesystem(device);
    if(!openDiskFilesystem(resolved,device,filesystem,false))return 1;
    std::string error;ezfa3fs::live::SpaceReport report;
    if(!filesystem.inspectSpace(report,error,
                                progressReporter("Inspecting EZFA3FS space"))){
        std::cerr<<error<<'\n';return 1;
    }
    printLiveSpace(filesystem,report,device.requiresErasedBlocks());
    return 0;
}
int diskMount(const fs::path& device_path,const fs::path& mountpoint,
              const MountCliOptions& options) {
    std::error_code path_error;
    if(!fs::is_directory(mountpoint,path_error)||path_error){
        std::cerr<<"Mountpoint does not exist or is not a directory: "
                 <<mountpoint
                 <<'\n'<<"Create it first, for example: mkdir -p "
                 <<mountpoint<<'\n';
        return 1;
    }
    const fs::path resolved=resolveDiskPath(device_path);
    ezfa3fs::live::DiskBlockDevice device;std::string error;
    if(!device.open(resolved.string(),options.writable,error)){std::cerr<<error<<'\n';return 1;}
    // Read-only mounts never write through the device, so a RAM cache in
    // front of it removes repeated USB reads without consistency risk.
    ezfa3fs::live::CachedBlockDevice cache(device);
    auto& storage=options.writable?
        static_cast<ezfa3fs::live::BlockDevice&>(device):
        static_cast<ezfa3fs::live::BlockDevice&>(cache);
    ezfa3fs::live::Filesystem filesystem(storage);
    if(!ezfa3fs::live::Filesystem::open(storage,filesystem,error)){
        std::cerr<<resolved<<" does not contain an EZFA3FS filesystem: "
                 <<error
                 <<'\n'<<"Format it first with: ezfa3fs disk-format "
                 <<resolved<<'\n';
        return 1;
    }
    if(options.writable){
        std::cout<<"WARNING: changes made through this mount are written "
"directly to "<<resolved<<".\n";
    }

    // Disk devices reuse blocks in place and never require erases, so
    // idle garbage collection silently declines here (mount
    // factorization plan, decision 3). The same code path serves every
    // mount kind; MountProfile provides the answer.
    std::unique_ptr<ezfa3fs::IdleGarbageCollector> idle_gc;
    if(options.writable&&
       ezfa3fs::MountProfile::fromDevice(storage).idleGcApplicable())
        idle_gc=std::make_unique<ezfa3fs::IdleGarbageCollector>(filesystem);

    ezfa3fs::MountLaunchPlan plan;
    plan.filesystem_name="ezfa3fs-disk";
    plan.mountpoint=mountpoint.string();
    plan.foreground=options.foreground;
    plan.trace_enabled=options.verbose||!options.log_directory.empty();
    plan.assemble_backend=[&filesystem,&options](std::string&)
            ->std::unique_ptr<ezfa3fs::MountBackend> {
        return std::make_unique<ezfa3fs::LiveMountBackend>(
            filesystem,
            options.writable?
                ezfa3fs::live::Filesystem::MaintenanceObserver{
                    ezfa3fs::reportAutomaticMaintenance}:
                ezfa3fs::live::Filesystem::MaintenanceObserver{},
            ezfa3fs::LiveMountBackend::PersistenceObserver{},
            options.writable);
    };
    if(idle_gc)
        plan.idle_maintenance=[&idle_gc]() {
            return idle_gc->hook();
        };

    return ezfa3fs::launchMount(std::move(plan));
}
int liveCardMount(const fs::path& mountpoint,const MountCliOptions& options) {
    if(!options.foreground){
        std::cerr<<"Cartridge mounting requires --foreground.\n";
        return 1;
    }

    const bool trace_enabled=
        options.verbose||!options.log_directory.empty();

    if(options.writable){
        std::cout
            <<"WARNING: changes made through this mount are written directly "
              "to the EZFA3FS cartridge.\n";

        if(options.skip_snapshot_restore) {
            std::cout
                <<"Save snapshot restoration is disabled for this mount. "
                  "EZFA3FS will not request the save-safety USB reconnects "
                  "and will not restore the pre-writer save memory after "
                  "unmount.\n";
        } else {
            std::cout
                <<"EZFA3FS will wait for and detect the required physical USB "
                  "reconnect before the writer starts and again after unmount "
                  "before restoring save memory.\n";
        }

        if(options.relaxed_sync) {
            std::cout
                <<"WARNING: relaxed sync write-back is enabled. File release "
                  "and fsync requests return after data enters host memory, "
                  "before it is durable on the cartridge. Finder may report "
                  "the copy complete while terminal programming continues. "
                  "Do not disconnect or force-unmount the cartridge; wait "
                  "for programming to finish. Clean unmount drains and "
                  "verifies the batch.\n";
        }

        if(!confirm("Proceed")){
            std::cout<<"Cancelled; cartridge was not modified.\n";
            return 1;
        }

        return ezfa3fs::mountLiveCartridge(
            mountpoint.string(),
            options.foreground,
            options.verify,
            !options.skip_snapshot_restore,
            trace_enabled,
            options.relaxed_sync?ezfa3fs::FsyncPolicy::deferred:
                                 ezfa3fs::FsyncPolicy::strict);
    }

    /*
     * Read-only + --verify:
     *
     * Preserve the original behavior: read the complete 32-MiB cartridge
     * into memory and then verify all referenced file checksums.
     *
     * NorFlash::load(storage, ...) is what prints:
     *
     *   Reading EZFA3FS cartridge: 0% ... 100%
     */
    if(options.verify){
        ezfa3fs::CartridgeStorage storage;
        std::string error;

        if(!storage.open(error)){
            std::cerr<<error<<'\n';
            return 1;
        }

        ezfa3fs::live::NorFlash flash;
        const bool loaded=flash.load(storage,error);

        std::string close_error;
        const bool closed=storage.close(close_error);

        if(!loaded||!closed){
            if(error.empty())error=close_error;
            std::cerr<<error<<'\n';
            return 1;
        }

        ReadOnlyBlockDevice readonly_flash(flash);
        ezfa3fs::live::Filesystem filesystem(readonly_flash);

        if(!ezfa3fs::live::Filesystem::open(
                readonly_flash,filesystem,error) ||
           !filesystem.verify(error)){
            std::cerr<<error<<'\n';
            return 1;
        }

        // A read-only mount cannot erase blocks, so it never collects
        // garbage; the save-bank and USB-reconnect behaviour is likewise
        // cartridge-writer-only and does not apply here.
        ezfa3fs::MountLaunchPlan plan;
        plan.filesystem_name="ezfa3fs-card";
        plan.mountpoint=mountpoint.string();
        plan.foreground=options.foreground;
        plan.trace_enabled=trace_enabled;
        plan.assemble_backend=[&filesystem](std::string&)
                ->std::unique_ptr<ezfa3fs::MountBackend> {
            return std::make_unique<ezfa3fs::LiveMountBackend>(
                filesystem,
                ezfa3fs::live::Filesystem::MaintenanceObserver{},
                ezfa3fs::LiveMountBackend::PersistenceObserver{},
                false);
        };

        return ezfa3fs::launchMount(std::move(plan));
    }

    /*
     * Read-only without --verify:
     *
     * Do NOT load the complete cartridge. Keep CartridgeStorage open and
     * fetch individual 64-KiB blocks only when the filesystem needs them.
     */
    ezfa3fs::CartridgeStorage storage;
    ReadOnlyCartridgeDevice device(storage);
    ezfa3fs::live::CachedBlockDevice cached(device);
    ezfa3fs::live::Filesystem filesystem(cached);

    ezfa3fs::MountLaunchPlan plan;
    plan.filesystem_name="ezfa3fs-card";
    plan.mountpoint=mountpoint.string();
    plan.foreground=options.foreground;
    plan.trace_enabled=trace_enabled;
    plan.open_storage=[&storage](std::string& error) {
        return storage.open(error);
    };
    plan.assemble_backend=[&cached,&filesystem](std::string& error)
            ->std::unique_ptr<ezfa3fs::MountBackend> {
        if(!ezfa3fs::live::Filesystem::open(cached,filesystem,error))
            return nullptr;

        return std::make_unique<ezfa3fs::LiveMountBackend>(
            filesystem,
            ezfa3fs::live::Filesystem::MaintenanceObserver{},
            ezfa3fs::LiveMountBackend::PersistenceObserver{},
            false);
    };
    plan.close_storage=[&storage](std::string& error) {
        return storage.close(error);
    };

    return ezfa3fs::launchMount(std::move(plan));
}

int liveMkdir(const fs::path& image,const std::string& path) { ezfa3fs::live::NorFlash flash;ezfa3fs::live::Filesystem filesystem(flash);if(!loadLive(image,flash,filesystem))return 1;std::string error;
    if(!filesystem.createDirectory(path,error)||!flash.save(image.string(),error)){std::cerr<<error<<'\n';return 1;}return 0; }
int livePut(const fs::path& image,const fs::path& source,const std::string& destination) { if(!fs::is_regular_file(source)){std::cerr<<"Input is not a regular file: "<<source<<'\n';return 1;}
    std::vector<std::uint8_t> bytes;if(!readFile(source,bytes)){std::cerr<<"Could not read input: "<<source<<'\n';return 1;}ezfa3fs::live::NorFlash flash;ezfa3fs::live::Filesystem filesystem(flash);if(!loadLive(image,flash,filesystem))return 1;std::string error;
    if(!filesystem.putFile(destination,bytes,fileModifiedTime(source),error,
                           ezfa3fs::reportAutomaticMaintenance)||
       !flash.save(image.string(),error)){std::cerr<<error<<'\n';return 1;}return 0; }

bool collectFileWrites(const std::vector<fs::path>& sources,
                       std::vector<ezfa3fs::live::FileWrite>& files,
                       std::string& error) {
    std::set<std::string> destinations;
    files.clear();
    files.reserve(sources.size());
    for(const auto& source:sources) {
        if(!fs::is_regular_file(source)) {
            error="input is not a regular file: "+source.string();
            return false;
        }
        const auto destination=source.filename().string();
        if(destination.empty()||!destinations.insert(destination).second) {
            error="duplicate or empty destination filename: "+destination;
            return false;
        }
        std::vector<std::uint8_t> bytes;
        if(!readFile(source,bytes)) {
            error="could not read input: "+source.string();
            return false;
        }
        files.push_back({destination,std::move(bytes),fileModifiedTime(source)});
    }
    error.clear();
    return true;
}

int livePutMany(const fs::path& image,
                const std::vector<fs::path>& sources) {
    std::vector<ezfa3fs::live::FileWrite> files;
    std::string error;
    if(!collectFileWrites(sources,files,error)) {
        std::cerr<<error<<'\n';
        return 1;
    }
    ezfa3fs::live::NorFlash flash;
    ezfa3fs::live::Filesystem filesystem(flash);
    if(!loadLive(image,flash,filesystem))return 1;
    if(!filesystem.putFiles(files,error,ezfa3fs::reportAutomaticMaintenance)||
       !flash.save(image.string(),error)) {
        std::cerr<<error<<'\n';
        return 1;
    }
    std::cout<<"Imported "<<files.size()<<" files in one EZFA3FS transaction.\n";
    return 0;
}

int liveCardPutMany(const std::vector<fs::path>& sources,
                    bool skip_snapshot_restore) {
    std::vector<ezfa3fs::live::FileWrite> files;
    std::string error;
    if(!collectFileWrites(sources,files,error)) {
        std::cerr<<error<<'\n';
        return 1;
    }

    std::cout
        <<"WARNING: this will program "<<files.size()
        <<" file(s) directly to the EZFA3FS cartridge in one transaction.\n";
    if(skip_snapshot_restore)
        std::cout<<"Save snapshot restoration is disabled for this import.\n";
    else
        std::cout<<"The pre-writer save snapshot will be restored after the import.\n";
    if(!confirm("Proceed")) {
        std::cout<<"Cancelled; cartridge was not modified.\n";
        return 1;
    }

    ezfa3fs::LiveCartridgeSession session;
    if(!session.open(error,false,{},!skip_snapshot_restore)) {
        std::cerr<<error<<'\n';
        return 1;
    }
    const bool imported=session.filesystem().putFiles(
        files,error,ezfa3fs::reportAutomaticMaintenance);
    std::string close_error;
    const bool closed=session.close(close_error);
    if(!imported||!closed) {
        if(!imported&&!closed&&!close_error.empty())
            error+="; session close failed: "+close_error;
        else if(error.empty())
            error=close_error;
        std::cerr<<error<<'\n';
        return 1;
    }
    std::cout<<"Imported and verified "<<files.size()
             <<" files in one cartridge transaction.\n";
    return 0;
}
int liveGet(const fs::path& image,const std::string& source,const fs::path& output) { ezfa3fs::live::NorFlash flash;ezfa3fs::live::Filesystem filesystem(flash);if(!loadLive(image,flash,filesystem))return 1;std::string error;std::vector<std::uint8_t> bytes;
    if(!filesystem.readFile(source,bytes,error)||!writeFile(output,bytes.data(),bytes.size())){if(error.empty())error="could not write output file";std::cerr<<error<<'\n';return 1;}return 0; }
int liveRemove(const fs::path& image,const std::string& path,bool directory) { ezfa3fs::live::NorFlash flash;ezfa3fs::live::Filesystem filesystem(flash);if(!loadLive(image,flash,filesystem))return 1;std::string error;
    if(!(directory?filesystem.removeDirectory(path,error):filesystem.removeFile(path,error))||!flash.save(image.string(),error)){std::cerr<<error<<'\n';return 1;}return 0; }
int liveGarbageCollect(const fs::path& image) {
    ezfa3fs::live::NorFlash flash;ezfa3fs::live::Filesystem filesystem(flash);
    if(!loadLive(image,flash,filesystem))return 1;std::string error;
    if(!filesystem.verify(error)){std::cerr<<error<<'\n';return 1;}
    std::size_t reclaimed=0;
    if(!filesystem.collectGarbage(reclaimed,error)||!flash.save(image.string(),error)){
        std::cerr<<error<<'\n';return 1;
    }
    std::cout<<"Reclaimed "<<reclaimed<<" EZFA3FS block(s) in "<<image<<".\n";return 0;
}
int liveCompact(const fs::path& image,bool rebuild=false) {
    ezfa3fs::live::NorFlash flash;ezfa3fs::live::Filesystem filesystem(flash);
    if(!loadLive(image,flash,filesystem))return 1;
    std::string error;ezfa3fs::live::CompactionReport report;
    if(!filesystem.verify(error)||!filesystem.compact(report,error,{},rebuild)||
       !flash.save(image.string(),error)) {
        std::cerr<<error<<'\n';return 1;
    }
    std::cout<<"Compacted and verified "<<image<<".\n";
    printLiveCompaction(report);return 0;
}
int liveSpace(const fs::path& image) {
    ezfa3fs::live::NorFlash flash;ezfa3fs::live::Filesystem filesystem(flash);
    if(!loadLive(image,flash,filesystem))return 1;std::string error;ezfa3fs::live::SpaceReport report;
    if(!filesystem.inspectSpace(report,error)){std::cerr<<error<<'\n';return 1;}
    printLiveSpace(filesystem,report);return 0;
}
int liveCardSpace() {
    ezfa3fs::CartridgeStorage storage;std::string error;
    if(!storage.open(error)){std::cerr<<error<<'\n';return 1;}
    ezfa3fs::CartridgeLiveDevice device(storage);ezfa3fs::live::Filesystem filesystem(device);
    if(!ezfa3fs::live::Filesystem::open(device,filesystem,error)){
        std::string ignored;storage.close(ignored);std::cerr<<error<<'\n';return 1;
    }
    const auto progress=progressReporter("Inspecting EZFA3FS space");
    ezfa3fs::live::SpaceReport report;const bool inspected=filesystem.inspectSpace(report,error,progress);
    std::string close_error;const bool closed=storage.close(close_error);
    if(!inspected||!closed){if(error.empty())error=close_error;std::cerr<<error<<'\n';return 1;}
    printLiveSpace(filesystem,report);return 0;
}
int liveCardInfo() {
    ezfa3fs::CartridgeStorage storage;
    std::string error;
    if(!storage.open(error)) {
        std::cerr<<error<<'\n';
        return 1;
    }

    ezfa3fs::CartridgeLiveDevice device(storage);
    ezfa3fs::live::Filesystem filesystem(device);
    const bool opened=ezfa3fs::live::Filesystem::open(
        device,filesystem,error);
    std::string close_error;
    const bool closed=storage.close(close_error);
    if(!opened||!closed) {
        if(error.empty())error=close_error;
        else if(!closed&&!close_error.empty())
            error+="; cartridge close failed: "+close_error;
        std::cerr<<error<<'\n';
        return 1;
    }

    printLiveInfo(filesystem);
    return 0;
}
int liveCardGarbageCollect() {
    std::cout<<"WARNING: this will erase unreferenced EZFA3FS data blocks on the cartridge.\n"
             <<"Unmount the cartridge before continuing.\n";
    if(!confirm("Proceed")){std::cout<<"Cancelled; cartridge was not modified.\n";return 1;}
    ezfa3fs::LiveCartridgeSession cartridge;std::string error;
    if(!cartridge.open(error)){std::cerr<<error<<'\n';return 1;}
    const auto progress=progressReporter("Collecting EZFA3FS garbage");
    std::size_t reclaimed=0;const bool collected=cartridge.filesystem().collectGarbage(reclaimed,error,progress);
    std::string close_error;const bool closed=cartridge.close(close_error);
    if(!collected||!closed){if(error.empty())error=close_error;std::cerr<<error<<'\n';return 1;}
    std::cout<<"Reclaimed and verified "<<reclaimed<<" cartridge block(s).\n";return 0;
}
int liveCardCompact(bool rebuild=false) {
    std::cout<<"WARNING: this will relocate EZFA3FS files and erase their old cartridge blocks.\n"
             <<"Unmount the cartridge before continuing.\n";
    if(!confirm("Proceed")){std::cout<<"Cancelled; cartridge was not modified.\n";return 1;}
    ezfa3fs::LiveCartridgeSession cartridge;std::string error;
    if(!cartridge.open(error)){std::cerr<<error<<'\n';return 1;}
    ezfa3fs::live::CompactionReport report;
    const auto compacted=cartridge.filesystem().compact(
        report,error,progressReporter("Preparing EZFA3FS compaction"),rebuild);
    std::string close_error;const bool closed=cartridge.close(close_error);
    if(!compacted||!closed){if(error.empty())error=close_error;std::cerr<<error<<'\n';return 1;}
    std::cout<<"Compacted and verified the EZFA3FS cartridge.\n";
    printLiveCompaction(report);return 0;
}
int liveCardPull(const fs::path& image) { ezfa3fs::CartridgeStorage storage;std::string error;
    if(!storage.open(error)){std::cerr<<error<<'\n';return 1;} ezfa3fs::live::NorFlash flash;
    const bool loaded=flash.load(storage,error);std::string close_error;const bool closed=storage.close(close_error);
    if(!loaded||!closed){if(error.empty())error=close_error;std::cerr<<error<<'\n';return 1;} ezfa3fs::live::Filesystem filesystem(flash);
    if(!ezfa3fs::live::Filesystem::open(flash,filesystem,error)||!filesystem.verify(error)||!flash.save(image.string(),error)){std::cerr<<error<<'\n';return 1;}
    std::cout<<"Pulled and verified EZFA3FS generation "<<filesystem.generation()<<" to "<<image<<".\n";return 0; }

int liveCardReadBlock(const std::string& block_text,const fs::path& output) {
    std::size_t block=0;try { std::size_t parsed=0;block=std::stoull(block_text,&parsed,0);if(parsed!=block_text.size())throw std::invalid_argument("block"); }
    catch(const std::exception&) { std::cerr<<"Invalid cartridge block: "<<block_text<<'\n';return 1; }
    if(block>=ezfa3fs::live::NorFlash::block_count){std::cerr<<"Cartridge block must be between 0 and 511.\n";return 1;}
    ezfa3fs::CartridgeStorage storage;std::string error;if(!storage.open(error)){std::cerr<<error<<'\n';return 1;}
    std::vector<std::uint8_t> bytes(ezfa3fs::live::NorFlash::block_size);const bool read=storage.read(block*bytes.size(),bytes.data(),bytes.size(),error);std::string close_error;const bool closed=storage.close(close_error);
    if(!read||!closed){if(error.empty())error=close_error;std::cerr<<error<<'\n';return 1;}
    if(!writeFile(output,bytes.data(),bytes.size())){std::cerr<<"Could not write block output: "<<output<<'\n';return 1;}
    std::cout<<"Read cartridge block "<<block<<" ("<<bytes.size()<<" bytes) to "<<output<<".\n";return 0;
}
int liveCardErasePlan(const std::string& block_text) {
    std::size_t block=0;try { std::size_t parsed=0;block=std::stoull(block_text,&parsed,0);if(parsed!=block_text.size())throw std::invalid_argument("block"); }
    catch(const std::exception&) { std::cerr<<"Invalid cartridge block: "<<block_text<<'\n';return 1; }
    if(block>=ezfa3fs::live::NorFlash::block_count){std::cerr<<"Cartridge block must be between 0 and 511.\n";return 1;}
    const std::uint64_t begin=block*ezfa3fs::live::NorFlash::block_size,end=begin+ezfa3fs::live::NorFlash::block_size;
    std::cout<<"Dry-run erase plan for logical block "<<block<<" (bytes 0x"<<std::hex<<begin<<"..0x"<<end-1<<std::dec<<")\n";
    const auto sectors=ezfa3fs::CartridgeFlashGeometry::sectorsForLogicalBlock(block);
    for(unsigned window=0;window<4;++window) {
        std::cout<<"window "<<window<<":\n";
        for(const auto& sector:sectors)if(sector.window==window) {
            const auto byte_offset=static_cast<std::uint64_t>(window)*0x800000u+
                                   static_cast<std::uint64_t>(sector.word_address)*2u;
            std::cout<<"  0x96 word 0x"<<std::hex<<sector.word_address
                     <<" (byte 0x"<<byte_offset<<")\n"<<std::dec;
        }
    }
    std::cout<<"No erase command was sent.\n";return 0;
}
int liveCardEraseBlock(const std::string& block_text) {
    std::size_t block=0;try { std::size_t parsed=0;block=std::stoull(block_text,&parsed,0);if(parsed!=block_text.size())throw std::invalid_argument("block"); }
    catch(const std::exception&) { std::cerr<<"Invalid cartridge block: "<<block_text<<'\n';return 1; }
    if(block<2||block>=ezfa3fs::live::NorFlash::block_count){std::cerr<<"Only blocks 2 through 511 may be erased.\n";return 1;}
    std::cout<<"WARNING: this will erase live cartridge block "<<block<<" (64 KiB).\n";
    if(!confirm("Proceed")){std::cout<<"Cancelled; cartridge was not modified.\n";return 1;}
    ezfa3fs::CartridgeProgrammer programmer;std::string error;if(!programmer.eraseLiveBlock(block,std::cout,error)){std::cerr<<error<<'\n';return 1;}return 0;
}
int liveCardProgramBlock(const std::string& block_text,const fs::path& input) {
    std::size_t block=0;try { std::size_t parsed=0;block=std::stoull(block_text,&parsed,0);if(parsed!=block_text.size())throw std::invalid_argument("block"); }
    catch(const std::exception&) { std::cerr<<"Invalid cartridge block: "<<block_text<<'\n';return 1; }
    if(block<2||block>=ezfa3fs::live::NorFlash::block_count){std::cerr<<"Only blocks 2 through 511 may be programmed.\n";return 1;}
    std::vector<std::uint8_t> bytes;if(!readFile(input,bytes)||bytes.size()!=ezfa3fs::live::NorFlash::block_size){std::cerr<<"Input must be exactly 64 KiB.\n";return 1;}
    std::cout<<"WARNING: this will program live cartridge block "<<block<<" (64 KiB).\n";
    if(!confirm("Proceed")){std::cout<<"Cancelled; cartridge was not modified.\n";return 1;}
    ezfa3fs::CartridgeProgrammer programmer;std::string error;if(!programmer.programLiveBlock(block,bytes,std::cout,error)){std::cerr<<error<<'\n';return 1;}return 0;
}
int liveCardWrite(const fs::path& image,bool verify_after_write) {
    std::vector<std::uint8_t> bytes;
    if(!readFile(image,bytes)){std::cerr<<"Could not read image: "<<image<<'\n';return 1;}
    ezfa3fs::live::NorFlash flash;std::string error;
    if(bytes.size()!=ezfa3fs::live::NorFlash::capacity||!flash.load(image.string(),error)){if(error.empty())error="live image must be exactly 32 MiB";std::cerr<<error<<'\n';return 1;}
    ezfa3fs::live::Filesystem filesystem(flash);
    if(!ezfa3fs::live::Filesystem::open(flash,filesystem,error)||!filesystem.verify(error)){std::cerr<<error<<'\n';return 1;}
    std::cout<<"WARNING: this will erase the complete 32-MiB cartridge and program\n"
             <<"the verified EZFA3FS image from "<<image<<".\n"
             <<"Confirm cartridge replacement"<<'\n';
    if(!confirm("Proceed")){std::cout<<"Cancelled; cartridge was not modified.\n";return 1;}
    ezfa3fs::CartridgeProgrammer programmer;
    const ezfa3fs::CartridgeProgrammer::ProgramOptions options{verify_after_write};
    if(!programmer.program(bytes,options,std::cout,error)){std::cerr<<"Cartridge programming failed: "<<error<<'\n';return 1;}
    std::cout<<(verify_after_write?
        "Programmed and verified the EZFA3FS image successfully.\n":
        "Programmed the EZFA3FS image without read-back verification.\n");
    return 0;
}
int liveCardFormat(bool direct_boot) {
    std::cout<<"WARNING: this will erase the complete 32-MiB cartridge, zero all four save banks, and create an empty "
             <<(direct_boot?"direct-boot ":"")<<"EZFA3FS filesystem.\n"
             <<"Confirm cartridge format\n";
    if(!confirm("Proceed")){std::cout<<"Cancelled; cartridge was not modified.\n";return 1;}
    ezfa3fs::CartridgeProgrammer programmer;std::string error;
    const auto layout=direct_boot?ezfa3fs::CartridgeFormatLayout::direct_boot:
                                  ezfa3fs::CartridgeFormatLayout::standard;
    if(!programmer.format(layout,std::cout,error)) {
        std::cerr<<"Cartridge formatting failed: "<<error<<'\n';return 1;
    }
    std::cout<<"Formatted and verified the "<<(direct_boot?"direct-boot ":"")
             <<"EZFA3FS cartridge.\n";return 0;
}

}
int main(int argc,char** argv) {
    if(argc>=3&&std::string(argv[1])=="card-mount") {
        MountCliOptions options;

        if(!parseMountCliOptions(
                argc,argv,3,MountCommandKind::card,options))
            return 1;

        // Argument errors must remain visible even in quiet mode.
        if(!options.foreground) {
            std::cerr
                <<"Cartridge mounting requires --foreground.\n";
            return 1;
        }

        if(options.relaxed_sync&&!options.writable) {
            std::cerr
                <<"--relaxed-sync requires --writable.\n";
            return 1;
        }

        std::unique_ptr<MountLogging> logging;

        try {
            logging=
                std::make_unique<MountLogging>(
                    "card-mount",
                    options.verbose,
                    options.log_directory);
        } catch(const std::exception& exception) {
            std::cerr
                <<"Could not enable card-mount logging: "
                <<exception.what()
                <<'\n';
            return 1;
        }

        return liveCardMount(argv[2],options);
    }

    if(argc==2&&std::string(argv[1])=="--version"){
        std::cout<<"ezfa3fs ";

        std::cout<<ezfa3fs::project_version<<'\n';return 0;
    }
    if(argc>=3&&std::string(argv[1])=="format") {
        bool direct_boot=false;
        std::size_t blocks=ezfa3fs::live::NorFlash::block_count;
        std::vector<fs::path> positional;
        for(int index=2;index<argc;++index) {
            const std::string argument(argv[index]);
            if(argument=="--direct-boot")direct_boot=true;
            else if(argument=="--size") {
                if(++index>=argc){std::cerr<<"--size requires a value.\n";return 1;}
                std::string error;
                if(!parseImageSize(argv[index],blocks,error)){
                    std::cerr<<error<<'\n';return 1;
                }
            } else if(argument.rfind("--",0)==0) {
                std::cerr<<"Unknown format option: "<<argument<<'\n';return 1;
            } else positional.emplace_back(argument);
        }
        if(positional.empty()||positional.size()>(direct_boot?2u:1u)) {
            usage();return 1;
        }
        if(!direct_boot&&positional.size()!=1){usage();return 1;}
        if(!direct_boot)return liveFormat(positional[0],blocks);
        if(positional.size()==1)return liveFormatDirectBootEmpty(positional[0],blocks);
        return liveFormatDirectBoot(positional[0],positional[1],blocks);
    }
    if(argc==3&&std::string(argv[1])=="info")return liveInfo(argv[2]);
    if(argc==3&&std::string(argv[1])=="list")return liveList(argv[2]);
    if(argc==3&&std::string(argv[1])=="verify")return liveVerify(argv[2]);
    if(argc>=4&&std::string(argv[1])=="mount"){
        MountCliOptions options;
        if(!parseMountCliOptions(argc,argv,4,MountCommandKind::image,options))return 1;
        std::unique_ptr<MountLogging> logging;
        try{
            logging=std::make_unique<MountLogging>("mount",options.verbose,options.log_directory);
        }catch(const std::exception& exception){
            std::cerr<<"Could not enable mount logging: "<<exception.what()<<'\n';
            return 1;
        }
        return liveMount(argv[2],argv[3],options);
    }
    if(argc>=2&&std::string(argv[1])=="disk-format") {
        bool quick=false;
        if(argc==4){if(std::string(argv[2])=="--quick")quick=true;
                    else{std::cerr<<"Unknown disk-format option: "<<argv[2]<<'\n';return 1;}}
        else if(argc!=3){std::cerr<<"Usage: ezfa3fs disk-format [--quick] DEVICE\n";return 1;}
        return diskFormat(quick?fs::path(argv[3]):fs::path(argv[2]),quick);
    }
    if(argc==3&&std::string(argv[1])=="disk-info")return diskInfo(argv[2]);
    if(argc==3&&std::string(argv[1])=="disk-list")return diskList(argv[2]);
    if(argc==3&&std::string(argv[1])=="disk-verify")return diskVerify(argv[2]);
    if(argc==3&&std::string(argv[1])=="disk-gc")return diskGarbageCollect(argv[2]);
    if(argc==3&&std::string(argv[1])=="disk-compact")return diskCompact(argv[2]);
    if(argc==4&&std::string(argv[1])=="disk-compact"&&std::string(argv[3])=="--rebuild")return diskCompact(argv[2],true);
    if(argc==4&&std::string(argv[1])=="disk-compact"){
        std::cerr<<"Unknown disk-compact option: "<<argv[3]<<'\n';return 1;
    }
    if(argc==3&&std::string(argv[1])=="disk-space")return diskSpace(argv[2]);
    if(argc>=4&&std::string(argv[1])=="disk-mount") {
        MountCliOptions options;
        if(!parseMountCliOptions(argc,argv,4,MountCommandKind::disk,options))return 1;
        std::unique_ptr<MountLogging> logging;
        try{
            logging=std::make_unique<MountLogging>("disk-mount",options.verbose,options.log_directory);
        }catch(const std::exception& exception){
            std::cerr<<"Could not enable disk-mount logging: "<<exception.what()<<'\n';
            return 1;
        }
        return diskMount(argv[2],argv[3],options);
    }
    if(argc==4&&std::string(argv[1])=="mkdir")return liveMkdir(argv[2],argv[3]);
    if((argc==4||argc==5)&&std::string(argv[1])=="put")return livePut(argv[2],argv[3],argc==5?argv[4]:argv[3]);
    if(argc>=4&&std::string(argv[1])=="put-many") {
        std::vector<fs::path> sources;
        for(int i=3;i<argc;++i)sources.emplace_back(argv[i]);
        return livePutMany(argv[2],sources);
    }
    if(argc==5&&std::string(argv[1])=="get")return liveGet(argv[2],argv[3],argv[4]);
    if(argc==4&&std::string(argv[1])=="rm")return liveRemove(argv[2],argv[3],false);
    if(argc==4&&std::string(argv[1])=="rmdir")return liveRemove(argv[2],argv[3],true);
    if(argc==3&&std::string(argv[1])=="gc")return liveGarbageCollect(argv[2]);
    if(argc==3&&std::string(argv[1])=="compact")return liveCompact(argv[2]);
    if(argc==4&&std::string(argv[1])=="compact"&&std::string(argv[3])=="--rebuild")return liveCompact(argv[2],true);
    if(argc==4&&std::string(argv[1])=="compact"){
        std::cerr<<"Unknown compact option: "<<argv[3]<<'\n';return 1;
    }
    if(argc==3&&std::string(argv[1])=="space")return liveSpace(argv[2]);
    if(argc==3&&std::string(argv[1])=="card-pull")return liveCardPull(argv[2]);
    if(argc==4&&std::string(argv[1])=="card-read-block")return liveCardReadBlock(argv[2],argv[3]);
    if(argc==3&&std::string(argv[1])=="card-erase-plan")return liveCardErasePlan(argv[2]);
    if(argc==3&&std::string(argv[1])=="card-erase-block")return liveCardEraseBlock(argv[2]);
    if(argc==4&&std::string(argv[1])=="card-program-block")return liveCardProgramBlock(argv[2],argv[3]);
    if(argc==2&&std::string(argv[1])=="card-format")return liveCardFormat(false);
    if(argc==3&&std::string(argv[1])=="card-format"&&std::string(argv[2])=="--direct-boot")return liveCardFormat(true);
    if((argc==3||argc==4)&&std::string(argv[1])=="card-write") {
        if(argc==4&&std::string(argv[3])!="--skip-verification") {
            std::cerr<<"Unknown card-write option: "<<argv[3]<<'\n';return 1;
        }
        return liveCardWrite(argv[2],argc==3);
    }
    if(argc>=3&&std::string(argv[1])=="card-put-many") {
        bool skip_snapshot_restore=false;
        std::vector<fs::path> sources;
        for(int i=2;i<argc;++i) {
            const std::string argument(argv[i]);
            if(argument=="--skip-snapshot-restore")
                skip_snapshot_restore=true;
            else if(argument.rfind("--",0)==0) {
                std::cerr<<"Unknown card-put-many option: "<<argument<<'\n';
                return 1;
            } else {
                sources.emplace_back(argument);
            }
        }
        if(sources.empty()) {
            std::cerr<<"card-put-many requires at least one source file.\n";
            return 1;
        }
        return liveCardPutMany(sources,skip_snapshot_restore);
    }
    if(argc==2&&std::string(argv[1])=="card-gc")return liveCardGarbageCollect();
    if(argc==2&&std::string(argv[1])=="card-compact")return liveCardCompact();
    if(argc==3&&std::string(argv[1])=="card-compact"&&std::string(argv[2])=="--rebuild")return liveCardCompact(true);
    if(argc==3&&std::string(argv[1])=="card-compact"){
        std::cerr<<"Unknown card-compact option: "<<argv[2]<<'\n';return 1;
    }
    if(argc==2&&std::string(argv[1])=="card-space")return liveCardSpace();
    if(argc==2&&std::string(argv[1])=="card-info")return liveCardInfo();

    usage();return 1;
}
