#include "ezfa3fs/finder_metadata_mount_backend.hpp"
#include "ezfa3fs/mount_session.hpp"
#include "ezfa3fs/mount_status.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <streambuf>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
void require(bool condition) { if(!condition)std::abort(); }

class FailingBackend final : public ezfa3fs::MountBackend {
public:
    bool lookup(const std::string&,ezfa3fs::MountNode&) const override { return false; }
    bool list(const std::string&,std::vector<std::string>&) const override { return false; }
    bool read(const std::string&,std::size_t,std::size_t,
              std::vector<std::uint8_t>&) const override { return false; }
    bool writable() const noexcept override { return true; }
    bool createDirectory(const std::string&,std::string&) override { return true; }
    bool createFile(const std::string&,std::string&) override { return true; }
    bool write(const std::string&,std::size_t,const std::uint8_t*,std::size_t,
               std::string&) override { return true; }
    bool truncate(const std::string&,std::size_t,std::string&) override { return true; }
    bool removeFile(const std::string&,std::string&) override { return true; }
    bool removeDirectory(const std::string&,std::string&) override { return true; }
    bool rename(const std::string&,const std::string&,std::string&) override { return true; }
    bool commit(std::string& error) override {
        ++commit_count;error="simulated cartridge commit failure";return false;
    }
    std::uint64_t capacityBytes() const noexcept override { return 0; }
    std::uint64_t freeBytes() const override { return 0; }
    std::size_t entryCount() const noexcept override { return 0; }

    std::size_t commit_count = 0;
};

class RecordingBackend final : public ezfa3fs::MountBackend {
public:
    bool lookup(const std::string&,ezfa3fs::MountNode&) const override { return false; }
    bool list(const std::string&,std::vector<std::string>&) const override { return false; }
    bool read(const std::string&,std::size_t,std::size_t,
              std::vector<std::uint8_t>&) const override { return false; }
    bool writable() const noexcept override { return true; }
    bool createDirectory(const std::string&,std::string&) override { return true; }
    bool createFile(const std::string&,std::string&) override { return true; }
    bool write(const std::string&,std::size_t,const std::uint8_t*,std::size_t,
               std::string&) override { return true; }
    bool truncate(const std::string&,std::size_t,std::string&) override { return true; }
    bool removeFile(const std::string&,std::string&) override { return true; }
    bool removeDirectory(const std::string&,std::string&) override { return true; }
    bool rename(const std::string&,const std::string&,std::string&) override { return true; }
    bool commitFiles(const std::vector<std::string>& paths,
                     std::string& error) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            batches_.push_back(paths);
        }
        condition_.notify_all();
        if(fail_) {
            error="simulated deferred commit failure";
            return false;
        }
        error.clear();
        return true;
    }
    bool commit(std::string& error) override { error.clear();return true; }
    std::uint64_t capacityBytes() const noexcept override { return 0; }
    std::uint64_t freeBytes() const override { return 0; }
    std::size_t entryCount() const noexcept override { return 0; }

    void failCommits() noexcept { fail_=true; }

    bool waitForBatches(std::size_t count) {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(lock,std::chrono::seconds(3),[&] {
            return batches_.size()>=count;
        });
    }

    std::vector<std::vector<std::string>> batches() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return batches_;
    }

private:
    bool fail_ = false;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::vector<std::vector<std::string>> batches_;
};

// Collects everything written to std::cerr. The mutex makes it safe for the
// session's idle-maintenance thread to emit statuses while the test reads.
class CollectingStreamBuf final : public std::streambuf {
public:
    explicit CollectingStreamBuf(std::string& sink) : sink_(sink) {}

protected:
    int_type overflow(int_type character) override {
        if(traits_type::eq_int_type(character,traits_type::eof()))
            return traits_type::not_eof(character);

        std::lock_guard<std::mutex> lock(mutex_);
        sink_.push_back(traits_type::to_char_type(character));
        return character;
    }

    std::streamsize xsputn(
        const char* data,
        std::streamsize size) override {

        std::lock_guard<std::mutex> lock(mutex_);
        sink_.append(data,static_cast<std::size_t>(size));
        return size;
    }

private:
    std::string& sink_;
    std::mutex mutex_;
};

// Redirects std::cerr for the lifetime of the object and exposes the text
// for identity assertions. Statuses are matched against the shared
// mount-status table, never against literal prose, so allowed rewording
// cannot break these characterization tests (plan §7.1).
class StatusCapture final {
public:
    StatusCapture()
        : text_(),
          buffer_(text_),
          previous_(std::cerr.rdbuf(&buffer_)) {}

    ~StatusCapture() {
        std::cerr.rdbuf(previous_);
    }

    bool contains(std::string_view prefix) const {
        return text_.find(prefix)!=std::string::npos;
    }

private:
    std::string text_;
    CollectingStreamBuf buffer_;
    std::streambuf* previous_;
};
}

int main() {
    std::string error;
    auto backend=std::make_unique<FailingBackend>();
    auto* mounted_backend=backend.get();
    ezfa3fs::MountSession session(std::move(backend));
    require(session.mountedAt()!=0);
    require(session.mutationAllowed(error));

    require(!session.commitFile("/file",error));
    const auto commit_error=error;
    require(session.commitFailed());
    require(!session.mutationAllowed(error));
    require(error==commit_error);
    require(!session.commit(error));
    require(error==commit_error);
    require(mounted_backend->commit_count==1);
    require(session.shouldReportFailure(error));
    require(!session.shouldReportFailure(error));

    auto traced_backend=std::make_unique<FailingBackend>();
    ezfa3fs::MountSession traced(
        std::move(traced_backend),{},true);
    require(traced.fuseTraceEnabled());
    require(traced.fsyncPolicy()==ezfa3fs::FsyncPolicy::strict);
    require(!traced.writebackEnabled());

    auto relaxed_backend=std::make_unique<FailingBackend>();
    ezfa3fs::MountSession relaxed(
        std::move(relaxed_backend),{},false,
        ezfa3fs::FsyncPolicy::deferred);
    require(relaxed.fsyncPolicy()==ezfa3fs::FsyncPolicy::deferred);
    require(relaxed.writebackEnabled());

    {
        auto recording=std::make_unique<RecordingBackend>();
        auto* observed=recording.get();
        ezfa3fs::FinderMetadataMountBackend finder(std::move(recording));
        require(finder.fileRemovalRequiresCommit("/game.gba"));
        require(finder.renameRequiresImmediateCommit(
            "/game.gba","/renamed.gba"));
        require(!finder.renameRequiresImmediateCommit(
            "/game.gba","/.fuse_hidden0000000100000001"));
        require(!finder.renameRequiresImmediateCommit(
            "/._game.gba","/._renamed.gba"));
        require(finder.createFile("/._game.gba",error));
        require(!finder.fileRemovalRequiresCommit("/._game.gba"));
        require(finder.removeFile("/._game.gba",error));
        require(finder.commitFiles(
            {"/game.gba","/.DS_Store","/._game.gba"},error));
        require(observed->batches()==
                std::vector<std::vector<std::string>>{{"/game.gba"}});
    }

    {
        auto recording=std::make_unique<RecordingBackend>();
        auto* observed=recording.get();
        ezfa3fs::MountSession batching(std::move(recording));

        {
            std::lock_guard<std::mutex> lock(batching.mutex());
            require(batching.deferFileCommit("/first.gba",error));
        }

        // Wait past the former 250-ms deadline, then simulate a read/open
        // operation that needs the main session lock. It must give Finder
        // another complete quiet window even though it does not schedule GC.
        std::this_thread::sleep_for(std::chrono::milliseconds(350));
        {
            std::lock_guard<std::mutex> lock(
                batching.activityMutex(false));
        }

        {
            std::lock_guard<std::mutex> lock(batching.mutex());
            require(batching.deferFileCommit("/second.gba",error));
        }

        require(observed->waitForBatches(1));
        require(observed->batches()==
                std::vector<std::vector<std::string>>{{
                    "/first.gba","/second.gba"}});
    }

    {
        auto recording=std::make_unique<RecordingBackend>();
        auto* observed=recording.get();
        ezfa3fs::MountSession synchronous(std::move(recording));

        {
            std::lock_guard<std::mutex> lock(synchronous.mutex());
            require(synchronous.deferFileCommit("/queued.gba",error));
            require(synchronous.synchronizeFile("/fsynced.gba",error));
        }

        require(observed->batches()==
                std::vector<std::vector<std::string>>{{
                    "/fsynced.gba","/queued.gba"}});
    }

    {
        auto recording=std::make_unique<RecordingBackend>();
        auto* observed=recording.get();
        ezfa3fs::MountSession deferred(
            std::move(recording),{},false,
            ezfa3fs::FsyncPolicy::deferred);

        {
            std::lock_guard<std::mutex> lock(deferred.mutex());
            require(deferred.synchronizeFile("/finder.gba",error));
            require(observed->batches().empty());
            require(deferred.commit(error));
        }
    }

    {
        auto recording=std::make_unique<RecordingBackend>();
        auto* observed=recording.get();
        observed->failCommits();
        ezfa3fs::MountSession failing_deferred(std::move(recording));

        {
            std::lock_guard<std::mutex> lock(failing_deferred.mutex());
            require(failing_deferred.deferFileCommit("/failure.gba",error));
        }

        require(observed->waitForBatches(1));

        {
            std::lock_guard<std::mutex> lock(failing_deferred.mutex());
            require(!failing_deferred.mutationAllowed(error));
            require(error=="simulated deferred commit failure");
        }
    }

    // ------------------------------------------------------------------
    // Idle GC characterization (mount factorization phase 0): the session
    // thread must invoke the maintenance hook exactly as the mount paths
    // depend on it. Statuses are asserted through the shared mount-status
    // table (identity), not through literal prose.
    // ------------------------------------------------------------------

    // A fresh pass starts with first_step=true and a cleared resynchronize
    // flag; the destructor must join the idle thread cleanly.
    {
        std::mutex mutex;
        std::condition_variable condition;
        bool invoked=false;
        bool first_step=false;
        bool resynchronize=false;
        bool release=false;

        ezfa3fs::MountSession session(
            std::make_unique<RecordingBackend>(),
            [&](bool fresh_pass,bool resync,bool& complete,
                std::string& step_error)->bool {

                {
                    std::lock_guard<std::mutex> lock(mutex);
                    invoked=true;
                    first_step=fresh_pass;
                    resynchronize=resync;
                }
                condition.notify_all();

                std::unique_lock<std::mutex> lock(mutex);
                condition.wait(lock,[&] { return release; });

                complete=true;
                step_error.clear();
                return true;
            },
            false,
            ezfa3fs::FsyncPolicy::strict,
            std::chrono::seconds{0});

        {
            std::unique_lock<std::mutex> lock(mutex);
            require(condition.wait_for(
                lock,std::chrono::seconds(5),[&] { return invoked; }));
            require(first_step);
            require(!resynchronize);
            release=true;
            condition.notify_all();
        }
    }

    // A failing pass must not crash or hang the session, and the failure
    // must be announced through the typed status channel.
    {
        StatusCapture capture;
        std::mutex mutex;
        std::condition_variable condition;
        bool invoked=false;

        {
            ezfa3fs::MountSession session(
                std::make_unique<RecordingBackend>(),
                [&](bool,bool,bool& complete,
                    std::string& step_error)->bool {

                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        invoked=true;
                    }
                    condition.notify_all();

                    complete=false;
                    step_error="simulated idle GC failure";
                    return false;
                },
                false,
                ezfa3fs::FsyncPolicy::strict,
                std::chrono::seconds{0});

            std::unique_lock<std::mutex> lock(mutex);
            require(condition.wait_for(
                lock,std::chrono::seconds(5),[&] { return invoked; }));
        }

        require(capture.contains(
            ezfa3fs::mountStatusPrefix(
                ezfa3fs::MountStatusKind::gcFailed)));
        require(capture.contains("simulated idle GC failure"));
    }

    // Read-only FUSE traffic must pause an active pass with the paused
    // status, then resume it automatically after the quiet window with the
    // resuming status and a resynchronized retry.
    {
        StatusCapture capture;
        std::mutex mutex;
        std::condition_variable condition;
        bool started=false;
        bool resume_gate=false;
        int call_count=0;
        bool second_first_step=true;
        bool second_resynchronize=false;

        ezfa3fs::MountSession session(
            std::make_unique<RecordingBackend>(),
            [&](bool fresh_pass,bool resync,bool& complete,
                std::string& step_error)->bool {

            {
                std::lock_guard<std::mutex> lock(mutex);
                ++call_count;
                if(call_count==1)
                    started=true;
                else {
                    second_first_step=fresh_pass;
                    second_resynchronize=resync;
                }
            }

            if(call_count==1) {
                condition.notify_all();

                std::unique_lock<std::mutex> lock(mutex);
                condition.wait(lock,[&] { return resume_gate; });
                return true;
            }

            complete=true;
            step_error.clear();
            return true;
        },
        false,
        ezfa3fs::FsyncPolicy::strict,
        std::chrono::seconds{0});

        {
            std::unique_lock<std::mutex> lock(mutex);
            require(condition.wait_for(
                lock,std::chrono::seconds(5),[&] { return started; }));
        }

        session.noteActivity(true,true);

        {
            std::lock_guard<std::mutex> lock(mutex);
            resume_gate=true;
        }
        condition.notify_all();

        {
            std::unique_lock<std::mutex> lock(mutex);
            require(condition.wait_for(
                lock,std::chrono::seconds(5),
                [&] { return call_count>=2; }));
            require(!second_first_step);
            require(second_resynchronize);
        }

        require(capture.contains(
            ezfa3fs::mountStatusPrefix(
                ezfa3fs::MountStatusKind::gcPaused)));
        require(capture.contains(
            ezfa3fs::mountStatusPrefix(
                ezfa3fs::MountStatusKind::gcResuming)));
    }
}
