#include "AuditWal.h"
#include "RequestContext.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
using namespace modelgate;
static bool fail_write = false, fail_stat = false, fail_chmod = false;
enum class SyncFault { None, Error, ExitBefore, ExitAfter };
static SyncFault sync_fault = SyncFault::None;
extern "C" int __real_fdatasync(int);
extern "C" int __wrap_fdatasync(int fd)
{
    const auto fault = sync_fault;
    sync_fault = SyncFault::None;
    if (fault == SyncFault::ExitBefore)
        ::_exit(71);
    if (fault == SyncFault::Error)
    {
        errno = EIO;
        return -1;
    }
    const auto result = __real_fdatasync(fd);
    if (fault == SyncFault::ExitAfter)
        ::_exit(result == 0 ? 72 : 73);
    return result;
}
extern "C" int __real_fstat(int, struct stat *);
extern "C" int __wrap_fstat(int fd, struct stat *status)
{
    if (fail_stat)
    {
        errno = EIO;
        return -1;
    }
    return __real_fstat(fd, status);
}
extern "C" int __real_fchmod(int, mode_t);
extern "C" int __wrap_fchmod(int fd, mode_t mode)
{
    if (fail_chmod)
    {
        errno = EPERM;
        return -1;
    }
    return __real_fchmod(fd, mode);
}
extern "C" ssize_t __real_write(int, const void *, size_t);
extern "C" ssize_t __wrap_write(int fd, const void *data, size_t count)
{
    if (fail_write)
    {
        errno = ENOSPC;
        return -1;
    }
    return __real_write(fd, data, count);
}
nlohmann::json record()
{
    return {{"request_id", RandomId()}, {"payload", std::string(150, 'x')}};
}
void CheckDirectoryPermissions()
{
    const auto root = std::filesystem::path("/tmp/mg-wal-permissions-" + RandomId());
    std::filesystem::create_directory(root);
    assert(::chmod(root.c_str(), 0700) == 0);
    ModelGateConfig::Wal config;
    auto reject = [&](const std::filesystem::path &path, const std::string &error)
    {
        config.directory = path.string();
        bool rejected = false;
        try
        {
            AuditWal wal(config);
        }
        catch (const std::runtime_error &e)
        {
            rejected = true;
            assert(e.what() == error);
        }
        assert(rejected);
    };
    auto status = [](const std::filesystem::path &path)
    {
        struct stat value{};
        assert(::lstat(path.c_str(), &value) == 0);
        return value;
    };
    config.directory = (root / "new" / "wal").string();
    const auto old_mask = ::umask(0027);
    {
        AuditWal wal(config);
        const auto directory = status(config.directory);
        assert(S_ISDIR(directory.st_mode) && directory.st_uid == ::geteuid());
        assert((directory.st_mode & 07777) == 0700);
        const auto item = record();
        assert(wal.Append({item}));
        assert(wal.Read(1).front().data == item);
        assert((status(std::filesystem::path(config.directory) / "lock").st_mode & 077) == 0);
        wal.Commit(wal.Read(1).front().sequence);
    }
    ::umask(old_mask);
    {
        AuditWal wal(config);
        assert(wal.Read(1).empty());
        assert(wal.Stats()["wal_checkpoint_sequence"] == 1);
    }
    for (mode_t mode : {0755, 0770, 02700, 0500})
    {
        const auto path = root / "unsafe";
        std::filesystem::create_directory(path);
        assert(::chmod(path.c_str(), mode) == 0);
        reject(path, "WAL_DIRECTORY_PERMISSIONS_FAILED");
        assert((status(path).st_mode & 07777) == mode);
        assert(std::filesystem::is_empty(path));
        assert(::chmod(path.c_str(), 0700) == 0);
        std::filesystem::remove(path);
    }
    fail_stat = true;
    reject(root / "new" / "wal", "WAL_DIRECTORY_STAT_FAILED");
    fail_stat = false;
    assert((status(root / "new" / "wal").st_mode & 07777) == 0700);
    assert(std::filesystem::file_size(root / "new" / "wal" / "checkpoint") == 16);
    fail_chmod = true;
    reject(root / "chmod-fails", "WAL_DIRECTORY_PERMISSIONS_FAILED");
    fail_chmod = false;
    assert(std::filesystem::is_directory(root / "chmod-fails"));
    assert(std::filesystem::is_empty(root / "chmod-fails"));
    {
        std::ofstream file(root / "file");
        file << "unchanged";
    }
    reject(root / "file", "WAL_DIRECTORY_FAILED");
    assert(std::filesystem::file_size(root / "file") == 9);
    std::filesystem::create_directory(root / "target");
    assert(::chmod((root / "target").c_str(), 0755) == 0);
    std::filesystem::create_directory_symlink(root / "target", root / "link");
    reject(root / "link", "WAL_DIRECTORY_FAILED");
    reject(root / "link" / "child", "WAL_DIRECTORY_FAILED");
    reject(root / "link" / "", "WAL_DIRECTORY_FAILED");
    assert(std::filesystem::is_symlink(root / "link"));
    assert((status(root / "target").st_mode & 07777) == 0755);
    assert(std::filesystem::is_empty(root / "target"));
    std::filesystem::remove_all(root);
}
void CheckSyncBoundary()
{
    for (const auto fault : {SyncFault::Error, SyncFault::ExitBefore, SyncFault::ExitAfter})
    {
        ModelGateConfig::Wal config;
        config.directory = "/tmp/mg-wal-sync-" + RandomId();
        const auto first = record();
        const auto tail = record();
        {
            AuditWal wal(config);
            assert(wal.Append({first}));
        }
        const auto child = ::fork();
        assert(child >= 0);
        if (child == 0)
        {
            AuditWal wal(config);
            sync_fault = fault;
            const auto accepted = wal.Append({tail});
            ::_exit(!accepted && fault == SyncFault::Error ? 70 : 74);
        }
        int status = 0;
        assert(::waitpid(child, &status, 0) == child && WIFEXITED(status));
        assert(WEXITSTATUS(status) == (fault == SyncFault::Error ? 70 : fault == SyncFault::ExitBefore ? 71 : 72));
        {
            AuditWal wal(config);
            const auto rows = wal.Read(2);
            assert(!rows.empty() && rows[0].sequence == 1 && rows[0].data == first);
            if (fault == SyncFault::Error)
                assert(rows.size() == 1);
            else if (fault == SyncFault::ExitAfter)
                assert(rows.size() == 2);
            // Process exit before fdatasync may leave a readable frame in page cache.
            if (rows.size() == 2)
                assert(rows[1].sequence == 2 && rows[1].data == tail);
            wal.Commit(rows.back().sequence);
        }
        {
            AuditWal wal(config);
            assert(wal.Read(2).empty());
        }
        std::filesystem::remove_all(config.directory);
    }
}

int main()
{
    CheckSyncBoundary();
    CheckDirectoryPermissions();
    auto directory = "/tmp/mg-wal-" + RandomId();
    std::filesystem::create_directory(directory);
    assert(::chmod(directory.c_str(), 0700) == 0);
    ModelGateConfig::Wal c;
    c.enabled = true;
    c.directory = directory;
    c.segment_bytes = 1024;
    c.max_bytes = 4096;
    std::string first;
    {
        AuditWal w(c);
        auto r = record();
        first = r["request_id"];
        assert(w.Append({r}));
        assert(w.Stats()["wal_durable_sequence"] == 1);
        fail_write = true;
        assert(!w.Append({record()}));
        fail_write = false;
        assert(w.Stats()["wal_errors_total"] == 1);
        assert(w.Read(10).size() == 1);
        assert(w.Append({record()}));
        bool locked = false;
        try
        {
            AuditWal another(c);
        }
        catch (...)
        {
            locked = true;
        }
        assert(locked);
    }
    std::filesystem::path last;
    for (const auto &e : std::filesystem::directory_iterator(directory))
        if (e.path().extension() == ".wal")
            last = e.path();
    {
        std::ofstream tail(last, std::ios::app | std::ios::binary);
        tail << "MGW";
    }
    {
        AuditWal w(c);
        auto rows = w.Read(10);
        assert(rows.size() == 2 && rows[0].data["request_id"] == first);
        assert(w.Stats()["wal_tail_truncated_total"] == 1);
        w.Commit(rows.back().sequence);
        assert(w.Read(1).empty());
        assert(w.Stats()["wal_bytes"] == 0);
        while (w.Append({record()}))
        {
        }
        assert(w.Stats()["wal_full_total"] == 1);
        assert(w.Stats()["wal_bytes"].get<size_t>() <= c.max_bytes);
        auto rows2 = w.Read(100);
        w.Commit(rows2.back().sequence);
        assert(w.Append({record()}));
    }
    {
        AuditWal w(c);
        assert(w.Read(100).size() == 1);
        assert(w.Stats()["wal_checkpoint_sequence"].get<int>() > 0);
    }
    for (const auto &e : std::filesystem::directory_iterator(directory))
        if (e.path().extension() == ".wal")
            last = e.path();
    auto size = std::filesystem::file_size(last);
    {
        std::fstream f(last, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(30);
        f.put('!');
    }
    bool rejected = false;
    try
    {
        AuditWal w(c);
    }
    catch (...)
    {
        rejected = true;
    }
    assert(rejected);
    assert(std::filesystem::file_size(last) == size);
    std::filesystem::remove_all(directory);
    c.directory = directory + "-payload";
    {
        AuditWal w(c);
        assert(w.Append({record(), record()}));
    }
    for (const auto &e : std::filesystem::directory_iterator(c.directory))
        if (e.path().extension() == ".wal")
            last = e.path();
    std::filesystem::resize_file(last, std::filesystem::file_size(last) - 7);
    {
        AuditWal w(c);
        assert(w.Read(10).size() == 1);
        assert(w.Stats()["wal_tail_truncated_total"] == 1);
        w.Commit(w.Read(1).front().sequence);
    }
    {
        std::fstream checkpoint(c.directory + "/checkpoint", std::ios::in | std::ios::out | std::ios::binary);
        checkpoint.seekp(12);
        checkpoint.put('!');
    }
    rejected = false;
    try
    {
        AuditWal w(c);
    }
    catch (...)
    {
        rejected = true;
    }
    assert(rejected);
    std::filesystem::remove_all(c.directory);
    c.directory = directory + "-interior";
    {
        AuditWal w(c);
        for (int i = 0; i < 12; ++i)
            assert(w.Append({record()}));
    }
    std::vector<std::filesystem::path> paths;
    for (const auto &e : std::filesystem::directory_iterator(c.directory))
        if (e.path().extension() == ".wal")
            paths.push_back(e.path());
    std::sort(paths.begin(), paths.end());
    assert(paths.size() > 1);
    std::filesystem::resize_file(paths.front(), std::filesystem::file_size(paths.front()) - 1);
    rejected = false;
    try
    {
        AuditWal w(c);
    }
    catch (...)
    {
        rejected = true;
    }
    assert(rejected);
    std::filesystem::remove_all(c.directory);
    std::printf("Evidence: rotated WAL into %zu segments; truncating an older segment was rejected\n", paths.size());
}
