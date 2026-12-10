#include "AuditWal.h"
#include "RequestContext.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <unistd.h>
using namespace modelgate;
static bool fail_write = false;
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
int main()
{
    auto directory = "/tmp/mg-wal-" + RandomId();
    std::filesystem::create_directory(directory);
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
}
