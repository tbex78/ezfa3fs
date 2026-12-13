#include "ezfa3fs/fuse_mount.hpp"
#include "ezfa3fs/idle_garbage_collector.hpp"
#include "ezfa3fs/finder_metadata_mount_backend.hpp"
#include "ezfa3fs/live_cartridge_session.hpp"
#include "ezfa3fs/live_mount_backend.hpp"
#include "ezfa3fs/mount_backend.hpp"
#include "ezfa3fs/mount_launcher.hpp"
#include "ezfa3fs/mount_session.hpp"
#include "ezfa3fs/mount_status.hpp"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(EZFA3FS_HAS_FUSE3)
#define FUSE_USE_VERSION 31
#define FUSE_DARWIN_ENABLE_EXTENSIONS 0
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdollar-in-identifier-extension"
#pragma clang diagnostic ignored "-Wgnu-anonymous-struct"
#pragma clang diagnostic ignored "-Wnested-anon-types"
#endif
#include <fuse3/fuse.h>
#if defined(__APPLE__)
#include <fuse3/fuse_lowlevel.h>
#include <sys/sysctl.h>
#endif
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#include <unistd.h>
#endif

namespace ezfa3fs {
#if defined(EZFA3FS_HAS_FUSE3)
namespace {
struct FuseFileHandle final {
    bool writable = false;
    bool dirty = false;
};

FuseFileHandle* fileHandle(struct fuse_file_info* info) {
    return info&&info->fh!=0?
        reinterpret_cast<FuseFileHandle*>(static_cast<std::uintptr_t>(info->fh)):
        nullptr;
}
void installFileHandle(struct fuse_file_info* info,bool writable,bool dirty) {
    if(!info)return;
    auto handle=std::make_unique<FuseFileHandle>();
    handle->writable=writable;handle->dirty=dirty;
    info->fh=static_cast<std::uint64_t>(
        reinterpret_cast<std::uintptr_t>(handle.release()));
}
void markFileHandleDirty(struct fuse_file_info* info) {
    if(auto* handle=fileHandle(info);handle&&handle->writable)handle->dirty=true;
}
std::unique_ptr<FuseFileHandle> takeFileHandle(struct fuse_file_info* info) {
    auto* handle=fileHandle(info);
    if(info)info->fh=0;
    return std::unique_ptr<FuseFileHandle>(handle);
}

MountSession& session(){return *static_cast<MountSession*>(fuse_get_context()->private_data);}

std::mutex& fuseTraceMutex() {
    static std::mutex value;
    return value;
}

void fuseTraceLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(fuseTraceMutex());
    // One streambuf operation per line: the streambuf serializes whole
    // writes, not sequences of them, so splitting the prefix, text and
    // newline into separate operations lets another thread's in-flight
    // line splice into the middle of this one.
    const std::string text=std::string(fuseTracePrefix)+line+"\n";
    std::cerr.write(text.data(),static_cast<std::streamsize>(text.size()));
}

std::string fuseCallerCommandLine(pid_t pid) {
#if defined(__APPLE__)
    if(pid<=0)
        return "<unknown>";

    static std::mutex cache_mutex;
    static std::unordered_map<pid_t,std::string> cache;
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        const auto found=cache.find(pid);
        if(found!=cache.end())
            return found->second;
    }

    int argmax=0;
    std::size_t argmax_size=sizeof(argmax);
    int argmax_mib[2]={CTL_KERN,KERN_ARGMAX};

    if(sysctl(argmax_mib,2,&argmax,&argmax_size,nullptr,0)!=0 ||
       argmax<=0)
        return "<argv unavailable>";

    std::vector<char> bytes(static_cast<std::size_t>(argmax));
    int argv_mib[3]={CTL_KERN,KERN_PROCARGS2,pid};
    std::size_t size=bytes.size();

    if(sysctl(argv_mib,3,bytes.data(),&size,nullptr,0)!=0 ||
       size<sizeof(int))
        return "<argv unavailable>";

    int argc=0;
    std::memcpy(&argc,bytes.data(),sizeof(argc));

    char* current=bytes.data()+sizeof(argc);
    char* const end=bytes.data()+size;

    // Skip executable path.
    while(current<end&&*current!='\0')
        ++current;
    while(current<end&&*current=='\0')
        ++current;

    std::ostringstream out;

    for(int i=0;i<argc&&current<end;++i) {
        const char* begin=current;

        while(current<end&&*current!='\0')
            ++current;

        if(current==end)
            break;

        if(i)
            out<<' ';

        out<<std::string(
            begin,
            static_cast<std::size_t>(current-begin));
        ++current;
    }

    auto result=out.str();
    if(result.empty())
        result="<argv unavailable>";
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        // Bound diagnostic state for long-running mounts. Re-resolution after
        // a clear is harmless and avoids retaining every short-lived PID.
        if(cache.size()>=256)
            cache.clear();
        cache[pid]=result;
    }
    return result;
#else
    (void)pid;
    return "<argv unsupported>";
#endif
}

enum class ActivityLockScope {
    session,
    metadata,
    none
};

class TracedActivityLock final {
public:
    TracedActivityLock(
        const char* operation,
        const char* path,
        bool maintenance_relevant,
        ActivityLockScope scope=ActivityLockScope::session)
        : enabled_(session().fuseTraceEnabled()),
          id_(enabled_?++next_id_:0),
          operation_(enabled_?operation:""),
          path_(enabled_?(path?path:"<null>"):""),
          started_(std::chrono::steady_clock::now()) {
        if(enabled_) {
            const auto* context=fuse_get_context();
            const pid_t pid=context?context->pid:0;
            fuseTraceLine(
                "["+std::to_string(id_)+"] "+
                operation_+" "+path_+
                " pid="+std::to_string(pid)+
                " command="+fuseCallerCommandLine(pid)+
                " waiting");
        }

        if(scope==ActivityLockScope::none) {
            if(maintenance_relevant)
                session().noteActivity(
                    IdleMaintenanceImpact::reschedule,
                    false);
        } else {
            auto& mutex=
                scope==ActivityLockScope::metadata
                    ? session().metadataActivityMutex()
                    : session().activityMutex(
                        maintenance_relevant);

            lock_=std::unique_lock<std::mutex>(mutex);
        }

        acquired_=std::chrono::steady_clock::now();

        if(enabled_)
            fuseTraceLine(
                "["+std::to_string(id_)+"] "+
                operation_+" "+path_+
                " acquired wait="+
                std::to_string(ms(started_,acquired_))+" ms");
    }

    ~TracedActivityLock() {
        const auto finished=std::chrono::steady_clock::now();

        if(enabled_)
            fuseTraceLine(
                "["+std::to_string(id_)+"] "+
                operation_+" "+path_+
                " done held="+
                std::to_string(ms(acquired_,finished))+
                " ms total="+
                std::to_string(ms(started_,finished))+" ms");
    }

    void note(const std::string& text) const {
        if(enabled_)
            fuseTraceLine(
                "["+std::to_string(id_)+"] "+
                operation_+" "+path_+" "+text);
    }

    bool enabled() const noexcept { return enabled_; }

private:
    static long long ms(
        std::chrono::steady_clock::time_point a,
        std::chrono::steady_clock::time_point b) {

        return std::chrono::duration_cast<std::chrono::milliseconds>(
            b-a).count();
    }

    inline static std::atomic<std::uint64_t> next_id_{0};

    bool enabled_;
    std::uint64_t id_;
    std::string operation_;
    std::string path_;
    std::chrono::steady_clock::time_point started_;
    std::chrono::steady_clock::time_point acquired_;
    std::unique_lock<std::mutex> lock_;
};

class MutationLocks final {
public:
    MutationLocks()
        : session_lock_(
              session().activityMutex(),
              std::defer_lock),
          metadata_lock_(
              session().metadataMutex(),
              std::defer_lock) {

        std::lock(
            session_lock_,
            metadata_lock_);
    }

    void releaseMetadata() {
        if(metadata_lock_.owns_lock())
            metadata_lock_.unlock();
    }

    void reacquireMetadata() {
        if(!metadata_lock_.owns_lock())
            metadata_lock_.lock();
    }

private:
    std::unique_lock<std::mutex> session_lock_;
    std::unique_lock<std::mutex> metadata_lock_;
};

int mutationFailure(MountSession& value,const std::string& error) {
    if(value.shouldReportFailure(error))writeDiagnosticLine(std::cerr,"EZFA3FS mutation failed: "+error+"\n");
    if(!value.backend().writable())return -EROFS;
    if(error.find("out of free blocks")!=std::string::npos)return -ENOSPC;
    if(error.find("not empty")!=std::string::npos)return -ENOTEMPTY;
    if(error.find("does not exist")!=std::string::npos)return -ENOENT;
    if(error.find("existing")!=std::string::npos)return -EEXIST;
    if(error.find("USB ")!=std::string::npos||error.find("cartridge")!=std::string::npos||
       error.find("readback")!=std::string::npos||
       error.find("live image")!=std::string::npos)return -EIO;
    return -EINVAL;
}
int beginMutation(MountSession& value) {
    if(!value.backend().writable())return -EROFS;
    std::string error;
    if(value.mutationAllowed(error))return 0;
    return mutationFailure(value,error);
}
int commitSession(MountSession& value) {
    std::string error;
    if(value.commit(error))return 0;
    return mutationFailure(value,error);
}
int commitSessionFile(MountSession& value,const char* path) {
    std::string error;
    if(value.commitFile(path,error))return 0;
    return mutationFailure(value,error);
}
int deferSessionFile(MountSession& value,const char* path) {
    std::string error;
    if(value.deferFileCommit(path,error))return 0;
    return mutationFailure(value,error);
}
int synchronizeSessionFile(MountSession& value,const char* path) {
    std::string error;
    if(value.synchronizeFile(path,error))return 0;
    return mutationFailure(value,error);
}
int finishMutation(bool changed,const std::string& error) {
    if(!changed)return mutationFailure(session(),error);
    return commitSession(session());
}
int finishFileRemoval(
    const char* path,
    bool requires_commit,
    bool changed,
    const std::string& error) {

    if(!changed)
        return mutationFailure(session(),error);

    session().refreshStatfsSnapshot();

    if(!requires_commit)
        return 0;

    // Finder replaces an existing destination by unlinking it immediately
    // before creating the new file. Queue that durable namespace change with
    // finalized file data instead of flushing the preceding copy here.
    return deferSessionFile(session(),path);
}
int metadataMutation(const char* path) {
    MountNode node;
    if(!session().backend().lookup(path,node))return -ENOENT;
    // EZFA3FS persists file data, directory structure, and modification
    // times only. Unix permissions and ownership are deliberately a fixed
    // mount policy, so acknowledge metadata updates Finder requires without
    // turning them into filesystem transactions.
    if(!session().backend().writable())return -EROFS;
    return beginMutation(session());
}

int resizeFile(
    const char* path,
    off_t size,
    struct fuse_file_info* info,
    MutationLocks& locks) {

    if(size<0)return -EINVAL;

    MountNode node;

    if(!session().backend().lookup(path,node))
        return -ENOENT;

    if(node.directory)
        return -EISDIR;

    if(!session().backend().writable())
        return -EROFS;

    if(const int failure=beginMutation(session());
       failure!=0)
        return failure;

    if(static_cast<std::uint64_t>(size)==node.size)
        return 0;

    std::string error;

    if(!session().backend().truncate(
            path,
            static_cast<std::size_t>(size),
            error))
        return mutationFailure(session(),error);

    if(fileHandle(info)) {
        markFileHandleDirty(info);
        return 0;
    }

    locks.releaseMetadata();
    return commitSessionFile(session(),path);
}

void* ezfa3fsInit(struct fuse_conn_info*,struct fuse_config* config) {
    // macFUSE's mount tool silently drops attr_timeout/entry_timeout/
    // negative_timeout when passed as -o options (they are not in its
    // supported list), so the kernel cache timeouts must be set here from
    // the init callback instead.  macOS touches every file on the mount from
    // many separate clients (Finder, Spotlight, mds, fseventsd, editors);
    // with the ~1s defaults every stat/access/readdir becomes a kernel<->
    // daemon round trip.  The mount is the only writer of its backing store,
    // so cached attributes cannot go stale behind our back, and writes or
    // removals through the mount invalidate the kernel cache for that node
    // themselves.  A short negative cache absorbs unlink/recreate churn from
    // copy tools.
    config->entry_timeout=10;
    config->attr_timeout=10;
    config->negative_timeout=1;
    // libfuse3 stores this return value as the session's private_data, which
    // session() later casts back to MountSession*.  Returning the existing
    // pointer keeps every operation wired to its session; returning nullptr
    // here is what segfaults the daemon on the first statfs.
    return fuse_get_context()->private_data;
}

int ezfa3fsGetattr(const char* path,struct stat* status,struct fuse_file_info*) {
    TracedActivityLock lock("getattr",path,false,ActivityLockScope::metadata);MountNode info;if(!session().backend().lookup(path,info))return -ENOENT;
    std::memset(status,0,sizeof(*status));status->st_mode=(info.directory?S_IFDIR|0755:S_IFREG|0644);
    status->st_nlink=info.directory?2:1;status->st_size=static_cast<off_t>(info.size);status->st_uid=getuid();status->st_gid=getgid();
    const auto timestamp=static_cast<time_t>(info.modified_time?info.modified_time:session().mountedAt());
    status->st_atime=timestamp;status->st_mtime=timestamp;status->st_ctime=timestamp;return 0;
}
int ezfa3fsReaddir(const char* path,void* buffer,fuse_fill_dir_t filler,
                   off_t offset,struct fuse_file_info*,
                   enum fuse_readdir_flags) {
    if(offset<0)return -EINVAL;

    TracedActivityLock lock("readdir",path,false,ActivityLockScope::metadata);
    std::vector<std::string> children;
    if(!session().backend().list(path,children))return -ENOENT;

    if(lock.enabled())
        lock.note(
            "offset="+std::to_string(static_cast<long long>(offset))+
            " children="+std::to_string(children.size()));

    const auto start=static_cast<std::size_t>(offset);
    const auto total=children.size()+2;

    for(std::size_t index=start;index<total;++index) {
        const char* name=nullptr;

        if(index==0)
            name=".";
        else if(index==1)
            name="..";
        else
            name=children[index-2].c_str();

        // The cookie describes the next entry. If the FUSE buffer fills,
        // macFUSE can call us again with this value instead of restarting the
        // directory from the beginning.
        const auto next=static_cast<off_t>(index+1);

        if(filler(buffer,name,nullptr,next,FUSE_FILL_DIR_DEFAULTS)!=0)
            break;
    }

    return 0;
}
int ezfa3fsOpen(const char* path,struct fuse_file_info* info) {
    TracedActivityLock lock("open",path,false);MountNode node;if(!session().backend().lookup(path,node)||node.directory)return -ENOENT;
    const bool writable=(info->flags&O_ACCMODE)!=O_RDONLY;
    if(writable) {
        if(!session().backend().writable())return -EROFS;
        if(const int failure=beginMutation(session());failure!=0)return failure;
    }
    installFileHandle(info,writable,false);
    return 0;
}
int ezfa3fsChmod(const char* path,mode_t,struct fuse_file_info*) {
    std::scoped_lock lock(
        session().mutex(),
        session().metadataMutex());
    // EZFA3FS formats do not store Unix permission bits. Accept chmod on a
    // writable mount so standard copy tools can finish, while getattr keeps
    // exposing the filesystem's fixed 0644/0755 policy.
    return metadataMutation(path);
}
int ezfa3fsChown(const char* path,uid_t,gid_t,struct fuse_file_info*) {
    std::scoped_lock lock(
        session().mutex(),
        session().metadataMutex());return metadataMutation(path);
}
int ezfa3fsUtimens(const char* path,const struct timespec[2],struct fuse_file_info*) {
    std::scoped_lock lock(
        session().mutex(),
        session().metadataMutex());return metadataMutation(path);
}
#if defined(__APPLE__)
int ezfa3fsSetattr(const char* path,struct fuse_darwin_attr* attributes,
                 int to_set,struct fuse_file_info* info) {
    TracedActivityLock trace(
        "setattr",path,true,ActivityLockScope::none);
    MutationLocks locks;
    if((to_set&FUSE_SET_ATTR_SIZE)!=0) {
        if(!attributes)return -EINVAL;
        trace.note(
            "size="+
            std::to_string(static_cast<long long>(attributes->size)));
        return resizeFile(
            path,
            attributes->size,
            info,
            locks);
    }
    // macFUSE combines chmod, chown, timestamps, and BSD flags in this
    // Darwin-specific callback. EZFA3FS exposes those as fixed metadata, so
    // acknowledge them without creating another cartridge transaction.
    return metadataMutation(path);
}
int ezfa3fsChflags(const char* path,struct fuse_file_info*,unsigned int) {
    std::scoped_lock lock(
        session().mutex(),
        session().metadataMutex());
    return metadataMutation(path);
}
#endif
int ezfa3fsAccess(const char* path,int) {
    TracedActivityLock lock("access",path,false,ActivityLockScope::metadata);MountNode node;
    return session().backend().lookup(path,node)?0:-ENOENT;
}
int ezfa3fsRead(const char* path,char* buffer,size_t size,off_t offset,struct fuse_file_info*) {
    if(offset<0)return -EINVAL;TracedActivityLock lock("read",path,false);std::vector<std::uint8_t> bytes;
    if(!session().backend().read(path,static_cast<std::size_t>(offset),size,bytes))return -ENOENT;
    std::memcpy(buffer,bytes.data(),bytes.size());return static_cast<int>(bytes.size());
}
int ezfa3fsMkdir(const char* path,mode_t) {
    TracedActivityLock trace(
        "mkdir",path,true,ActivityLockScope::none);
    std::scoped_lock lock(
        session().activityMutex(),
        session().metadataMutex());
    if(const int failure=beginMutation(session());failure!=0)return failure;
    std::string error;
    const bool changed=session().backend().createDirectory(path,error);
    return finishMutation(changed,error);
}
int ezfa3fsCreate(const char* path,mode_t,struct fuse_file_info* info) {std::scoped_lock lock(
        session().activityMutex(),
        session().metadataMutex());if(const int failure=beginMutation(session());failure!=0)return failure;std::string error;
    const bool changed=session().backend().createFile(path,error);if(changed){session().refreshStatfsSnapshot();installFileHandle(info,true,false);}return changed?0:mutationFailure(session(),error);}
int ezfa3fsWrite(const char* path,const char* buffer,size_t size,off_t offset,struct fuse_file_info* info) {
    if(offset<0)return -EINVAL;std::scoped_lock lock(
        session().activityMutex(),
        session().metadataMutex());if(const int failure=beginMutation(session());failure!=0)return failure;std::string error;
    if(!session().backend().write(path,static_cast<std::size_t>(offset),reinterpret_cast<const std::uint8_t*>(buffer),size,error))return mutationFailure(session(),error);
    markFileHandleDirty(info);return static_cast<int>(size);
}
int ezfa3fsTruncate(
    const char* path,
    off_t size,
    struct fuse_file_info* info) {

    TracedActivityLock trace(
        "truncate",path,true,ActivityLockScope::none);
    trace.note(
        "size="+std::to_string(static_cast<long long>(size)));
    MutationLocks locks;
    return resizeFile(
        path,
        size,
        info,
        locks);
}
int ezfa3fsUnlink(const char* path) {
    TracedActivityLock trace(
        "unlink",path,true,ActivityLockScope::none);
    std::scoped_lock lock(
        session().activityMutex(),
        session().metadataMutex());
    if(const int failure=beginMutation(session());failure!=0)return failure;

    const bool requires_commit=
        session().backend().fileRemovalRequiresCommit(path);
    trace.note(
        requires_commit?
            "durability=deferred":"durability=transient");

    std::string error;
    const bool changed=session().backend().removeFile(path,error);
    return finishFileRemoval(
        path,
        requires_commit,
        changed,
        error);
}
int ezfa3fsRmdir(const char* path) {
    TracedActivityLock trace(
        "rmdir",path,true,ActivityLockScope::none);
    std::scoped_lock lock(
        session().activityMutex(),
        session().metadataMutex());
    if(const int failure=beginMutation(session());failure!=0)return failure;
    std::string error;
    const bool changed=session().backend().removeDirectory(path,error);
    return finishMutation(changed,error);
}
int ezfa3fsRename(
    const char* from,
    const char* to,
    unsigned flags) {

    TracedActivityLock trace(
        "rename",from,false,ActivityLockScope::none);
    trace.note(std::string("to=")+(to?to:"<null>"));

#if defined(RENAME_NOREPLACE)
    if((flags&~static_cast<unsigned>(RENAME_NOREPLACE))!=0)
        return -ENOTSUP;
#else
    if(flags!=0)
        return -ENOTSUP;
#endif

    MutationLocks locks;

    if(const int failure=beginMutation(session());
       failure!=0)
        return failure;

    MountNode source;

    if(!session().backend().lookup(from,source))
        return -ENOENT;

    const bool immediate_commit=
        source.directory||
        session().backend().renameRequiresImmediateCommit(from,to);

    // A regular-file rename commonly follows the final Finder/cp write.
    // Persist any staged extent without holding metadata_mutex_, so Finder,
    // ls, statfs, and xattr traffic remain responsive during programming and
    // readback verification.
    if(!source.directory&&immediate_commit) {
        locks.releaseMetadata();

        if(const int failure=
                commitSessionFile(session(),from);
           failure!=0)
            return failure;

        locks.reacquireMetadata();
    }

    std::string error;

    if(!session().backend().rename(
            from,
            to,
            error))
        return mutationFailure(session(),error);

    trace.note(
        immediate_commit?
            "durability=strict":"durability=deferred");

    // The visible namespace has already been updated. Metadata-only readers
    // may observe it while persistence completes or waits for its batch.
    locks.releaseMetadata();
    return immediate_commit?
        commitSession(session()):
        deferSessionFile(session(),to);
}

int ezfa3fsFlush(const char* path,struct fuse_file_info*) {
    TracedActivityLock trace(
        "flush",path,false,ActivityLockScope::none);
    std::lock_guard<std::mutex> lock(session().activityMutex(false));
    // macFUSE may flush an open file repeatedly while a copy is still
    // growing. Committing here rewrites the complete copy-on-write extent and
    // both metadata generations for every partial size. Keep flush as a
    // health check; the final release remains the file durability boundary.
    trace.note("durability=health-check");
    return beginMutation(session());
}
int ezfa3fsFsync(const char* path,int,struct fuse_file_info*) {
    TracedActivityLock trace(
        "fsync",path,false,ActivityLockScope::none);
    MutationLocks locks;

    if(const int failure=beginMutation(session());failure!=0)
        return failure;

    locks.releaseMetadata();

    trace.note(
        session().fsyncPolicy()==FsyncPolicy::deferred?
            "durability=deferred":"durability=strict");
    return synchronizeSessionFile(session(),path);
}
int ezfa3fsRelease(
    const char* path,
    struct fuse_file_info* info) {

    TracedActivityLock trace(
        "release",path,false,ActivityLockScope::none);
    MutationLocks locks;

    const auto handle=takeFileHandle(info);
    trace.note(
        handle?(handle->dirty?"handle=dirty":"handle=clean"):
               "handle=missing");

    if(handle&&!handle->dirty)
        return beginMutation(session());

    const bool deferred=session().writebackEnabled();
    trace.note(
        deferred?
            "durability=deferred":"durability=strict");

    // Strict mode keeps Finder's completion display aligned with cartridge
    // durability. Relaxed mode explicitly opts into the host-memory queue so
    // adjacent releases can share one extent and metadata transaction.
    locks.releaseMetadata();

    return synchronizeSessionFile(
        session(),
        path);
}

int ezfa3fsSetxattr(const char* path,const char*,const char*,size_t,int) {
    std::scoped_lock lock(
        session().mutex(),
        session().metadataMutex());MountNode node;
    if(!session().backend().lookup(path,node))return -ENOENT;
    if(!session().backend().writable())return -EROFS;
    // EZFA3FS does not persist extended attributes. Accept and discard them so
    // macOS copy tools can complete after the file data has been committed.
    return beginMutation(session());
}
int ezfa3fsGetxattr(const char* path,const char*,char*,size_t) {
    TracedActivityLock lock("getxattr",path,false,ActivityLockScope::metadata);MountNode node;
    return session().backend().lookup(path,node)?-ENODATA:-ENOENT;
}
int ezfa3fsListxattr(const char* path,char*,size_t) {
    TracedActivityLock lock("listxattr",path,false,ActivityLockScope::metadata);MountNode node;
    return session().backend().lookup(path,node)?0:-ENOENT;
}
int ezfa3fsRemovexattr(const char* path,const char*) {
    std::scoped_lock lock(
        session().mutex(),
        session().metadataMutex());MountNode node;
    if(!session().backend().lookup(path,node))return -ENOENT;
    if(!session().backend().writable())return -EROFS;
    return beginMutation(session());
}
void ezfa3fsDestroy(void* private_data) {auto* mounted=static_cast<MountSession*>(private_data);std::scoped_lock lock(
        mounted->mutex(),
        mounted->metadataMutex());if(!mounted->backend().writable())return;if(mounted->commitFailed())return;std::string error;if(!mounted->commit(error))writeDiagnosticLine(std::cerr,"EZFA3FS commit failed: "+error+"\n");}
int ezfa3fsStatfs(const char* path,struct statvfs* status) {
    TracedActivityLock lock("statfs",path,false,ActivityLockScope::none);
    const auto snapshot=session().statfsSnapshot();

    std::memset(status,0,sizeof(*status));
    status->f_bsize=4096;
    status->f_frsize=4096;
    status->f_blocks=snapshot.capacity_bytes/4096;
    status->f_bfree=snapshot.free_bytes/4096;
    status->f_bavail=status->f_bfree;
    status->f_files=snapshot.entry_count+1024;
    status->f_ffree=1024;
    status->f_favail=1024;
    status->f_namemax=255;
    return 0;
}

fuse_operations operations() {fuse_operations value{};value.init=ezfa3fsInit;value.getattr=ezfa3fsGetattr;value.readdir=ezfa3fsReaddir;value.open=ezfa3fsOpen;
    value.read=ezfa3fsRead;value.chmod=ezfa3fsChmod;value.chown=ezfa3fsChown;value.utimens=ezfa3fsUtimens;value.access=ezfa3fsAccess;
#if defined(__APPLE__)
    value.setattr=ezfa3fsSetattr;value.chflags=ezfa3fsChflags;
#endif
    value.mkdir=ezfa3fsMkdir;value.create=ezfa3fsCreate;value.write=ezfa3fsWrite;value.truncate=ezfa3fsTruncate;
    value.unlink=ezfa3fsUnlink;value.rmdir=ezfa3fsRmdir;value.rename=ezfa3fsRename;value.flush=ezfa3fsFlush;value.fsync=ezfa3fsFsync;
    value.release=ezfa3fsRelease;value.setxattr=ezfa3fsSetxattr;value.getxattr=ezfa3fsGetxattr;value.listxattr=ezfa3fsListxattr;
    value.removexattr=ezfa3fsRemovexattr;value.destroy=ezfa3fsDestroy;value.statfs=ezfa3fsStatfs;return value;}
int runMount(MountSession& mounted,const std::string& mountpoint,
             bool foreground,const std::string& filesystem_name) {
    if(!foreground) {
        std::cerr
            <<"Mounting requires --foreground.\n"
            <<"ezfa3fs runs background maintenance threads, and daemonizing "
               "through fork() while threads are alive is unsafe on macOS: "
               "the forked daemon may crash or deadlock, leaving a stale "
               "FUSE mount that cannot be unmounted.\n"
            <<"Run with --foreground and stop the mount with Ctrl-C.\n";
        return 1;
    }
    auto callbacks=operations();
    std::vector<std::string> arguments{"ezfa3fs","-o","fsname="+filesystem_name};
    if(!mounted.backend().writable()) {
        arguments.push_back("-o");
        arguments.push_back("ro");
    }
#if defined(__APPLE__)
    // Let every user (including Finder, which runs as the logged-in user)
    // access the mount, even when it was created with sudo (root-owned).
    arguments.push_back("-o");
    arguments.push_back("allow_other");

    // macOS touches every file on the mount from many separate clients
    // (Finder, Spotlight, fseventsd, editors).  With zero cache timeouts
    // every stat/access/readdir becomes a kernel<->daemon round trip,
    // which dominates small-file copy time.  The mount is the only writer
    // of its backing store, so cached attributes cannot go stale behind
    // our back, and writes/removals through the mount invalidate the
    // kernel cache for that node themselves.  A short negative cache
    // absorbs the unlink/recreate churn copy tools generate.
    arguments.push_back("-o");
    arguments.push_back("attr_timeout=10");
    arguments.push_back("-o");
    arguments.push_back("entry_timeout=10");
    arguments.push_back("-o");
    arguments.push_back("negative_timeout=1");

    if(filesystem_name=="ezfa3fs-disk") {
        arguments.push_back("-o");
        arguments.push_back("volname=EZFA3FS Disk");
    }
    if(filesystem_name=="ezfa3fs-card") {
        arguments.push_back("-o");
        arguments.push_back("volname=EZFA3FS Cartridge");

        if(mounted.backend().writable()) {
            arguments.push_back("-o");
            arguments.push_back("daemon_timeout=600");
        }
    }
#endif
    arguments.push_back("-f");arguments.push_back(mountpoint);
    std::vector<char*> argv;for(auto& argument:arguments)argv.push_back(argument.data());
    return fuse_main(static_cast<int>(argv.size()),argv.data(),&callbacks,&mounted);
}
} // namespace

int mountLiveCartridge(const std::string& mountpoint,bool foreground,
                       bool verify_referenced_data,
                       bool preserve_save_snapshot,
                       bool trace_enabled,
                       FsyncPolicy fsync_policy) {
    if(!foreground) {
        std::cerr<<"A writable live cartridge mount requires --foreground so the USB session is not inherited across FUSE daemonization.\n";
        return 1;
    }

    // The cartridge-specific extras -- the save-safety USB reconnects and
    // the pre-writer save-memory restoration -- enter the shared mount
    // sequence only as storage hooks. The launcher never learns what a
    // cartridge is.
    LiveCartridgeSession cartridge;
    std::unique_ptr<IdleGarbageCollector> idle_gc;

    MountLaunchPlan plan;
    plan.filesystem_name="ezfa3fs-card";
    plan.mountpoint=mountpoint;
    plan.foreground=foreground;
    plan.trace_enabled=trace_enabled;
    plan.fsync_policy=fsync_policy;

    plan.open_storage=[&cartridge,
                       verify_referenced_data,
                       preserve_save_snapshot](std::string& error) {
        const auto progress=[displayed=101u](std::size_t completed,
                                             std::size_t total) mutable {
            const auto percent=total==0?100u:
                static_cast<unsigned>(completed*100/total);
            if(percent==displayed)return;
            displayed=percent;
            std::cerr<<'\r'<<"Verifying EZFA3FS cartridge: "
                     <<percent<<'%'<<std::flush;
            if(completed==total)std::cerr<<'\n';
        };
        return cartridge.open(
            error,
            verify_referenced_data,
            progress,
            preserve_save_snapshot);
    };

    plan.assemble_backend=[&cartridge](std::string&)
            ->std::unique_ptr<MountBackend> {
        std::unique_ptr<MountBackend> backend=
            std::make_unique<LiveMountBackend>(
                cartridge.filesystem(),reportAutomaticMaintenance);
#if defined(__APPLE__)
        backend=std::make_unique<FinderMetadataMountBackend>(std::move(backend));
#endif
        return backend;
    };

    // Idle garbage collection reclaims blocks erased by the mount itself;
    // it applies only while the session can erase, which a writable
    // cartridge session always can.
    plan.idle_maintenance=[&cartridge,&idle_gc]() {
        idle_gc=std::make_unique<IdleGarbageCollector>(
            cartridge.filesystem());
        return idle_gc->hook();
    };

    // Destroying the MountSession joins its idle-maintenance thread before
    // cartridge.close() begins the physical USB reconnect/save-restoration
    // sequence; launchMount destroys the session before calling this hook.
    plan.close_storage=[&cartridge](std::string& error) {
        return cartridge.close(error);
    };

    return launchMount(std::move(plan));
}

int launchMount(MountLaunchPlan plan) {
    std::string error;

    if(!plan.foreground) {
        std::cerr
            <<"Mounting requires --foreground.\n"
            <<"ezfa3fs runs background maintenance threads, and daemonizing "
               "through fork() while threads are alive is unsafe on macOS: "
               "the forked daemon may crash or deadlock, leaving a stale "
               "FUSE mount that cannot be unmounted.\n"
            <<"Run with --foreground and stop the mount with Ctrl-C.\n";
        return 1;
    }

    const auto close_storage=[&plan](std::string& close_error) {
        if(!plan.close_storage)
            return true;
        return plan.close_storage(close_error);
    };

    if(plan.open_storage&&!plan.open_storage(error)) {
        std::cerr<<error<<'\n';
        return 1;
    }

    std::unique_ptr<MountBackend> backend=
        plan.assemble_backend?plan.assemble_backend(error):nullptr;

    if(!backend) {
        if(!error.empty())
            std::cerr<<error<<'\n';
        std::string close_error;
        if(!close_storage(close_error))
            std::cerr<<"Could not close mount storage: "<<close_error<<'\n';
        return 1;
    }

    int result=0;
    {
        MountSession mounted(
            std::move(backend),
            plan.idle_maintenance?
                plan.idle_maintenance():
                MountSession::IdleMaintenance{},
            plan.trace_enabled,
            plan.fsync_policy);
        result=runMount(
            mounted,plan.mountpoint,plan.foreground,plan.filesystem_name);
    }

    std::string close_error;
    if(!close_storage(close_error)) {
        std::cerr<<"Could not close mount storage: "<<close_error<<'\n';
        return 1;
    }
    return result;
}
#else
int mountLiveCartridge(
    const std::string&,bool,bool,bool,bool,FsyncPolicy) {
    std::cerr<<"FUSE 3 support was not available when ezfa3fs was built.\n";return 1;
}
int launchMount(MountLaunchPlan) {
    std::cerr<<"FUSE 3 support was not available when ezfa3fs was built.\n";
    return 1;
}
#endif
} // namespace ezfa3fs
