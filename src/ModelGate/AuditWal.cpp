#include "AuditWal.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
namespace modelgate
{
namespace
{
constexpr std::size_t HeaderSize = 24, MaxRecord = 1024 * 1024;
std::uint32_t Crc(const char *data, std::size_t size)
{
    std::uint32_t crc = ~0U;
    for (std::size_t i = 0; i < size; ++i)
    {
        crc ^= static_cast<unsigned char>(data[i]);
        for (int b = 0; b < 8; ++b)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
    }
    return ~crc;
}
void Put(char *out, std::uint64_t n, std::size_t size)
{
    for (std::size_t i = 0; i < size; ++i)
    {
        out[i] = static_cast<char>(n & 255);
        n >>= 8;
    }
}
std::uint64_t Get(const char *in, std::size_t size)
{
    std::uint64_t n = 0;
    for (std::size_t i = 0; i < size; ++i)
        n |= static_cast<std::uint64_t>(static_cast<unsigned char>(in[i])) << (i * 8);
    return n;
}
std::string Name(const std::string &directory, std::uint64_t id)
{
    auto n = std::to_string(id);
    return directory + "/segment-" + std::string(20 - n.size(), '0') + n + ".wal";
}
void Write(int fd, const char *p, std::size_t n)
{
    while (n)
    {
        auto rc = ::write(fd, p, n);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc <= 0)
            throw std::runtime_error("WAL_WRITE_FAILED");
        p += rc;
        n -= rc;
    }
}
std::string Pread(int fd, std::uint64_t offset, std::size_t length)
{
    std::string out(length, '\0');
    std::size_t done = 0;
    while (done < length)
    {
        auto n = ::pread(fd, out.data() + done, length - done, offset + done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            throw std::runtime_error("WAL_READ_FAILED");
        done += n;
    }
    return out;
}
} // namespace
AuditWal::AuditWal(ModelGateConfig::Wal c) : config_(std::move(c))
{
    try
    {
        const std::filesystem::path path(config_.directory);
        dir_fd_ = ::open(path.is_absolute() ? "/" : ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        if (dir_fd_ < 0)
            throw std::runtime_error("WAL_DIRECTORY_FAILED");
        // Walk from an open parent so neither existing nor newly created components follow symlinks.
        for (const auto &part : path.relative_path())
        {
            if (part.empty() || part == ".")
                continue;
            if (part == "..")
                throw std::runtime_error("WAL_DIRECTORY_PARENT_REFERENCE");
            bool created = false;
            int next = ::openat(dir_fd_, part.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (next < 0 && errno == ENOENT)
            {
                if (::mkdirat(dir_fd_, part.c_str(), 0700) == 0)
                    created = true;
                else if (errno != EEXIST)
                    throw std::runtime_error("WAL_DIRECTORY_CREATE_FAILED");
                next = ::openat(dir_fd_, part.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            }
            if (next < 0)
                throw std::runtime_error("WAL_DIRECTORY_FAILED");
            ::close(dir_fd_);
            dir_fd_ = next;
            if (created && ::fchmod(dir_fd_, 0700) != 0)
                throw std::runtime_error("WAL_DIRECTORY_PERMISSIONS_FAILED");
        }
        struct stat directory{};
        if (::fstat(dir_fd_, &directory) != 0)
            throw std::runtime_error("WAL_DIRECTORY_STAT_FAILED");
        // Existing directories belong to the operator: reject unsafe settings without changing them.
        if (!S_ISDIR(directory.st_mode) || directory.st_uid != ::geteuid() ||
            (directory.st_mode & 07777) != 0700)
            throw std::runtime_error("WAL_DIRECTORY_PERMISSIONS_FAILED");
        lock_fd_ =
            ::open((config_.directory + "/lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (lock_fd_ < 0 || ::flock(lock_fd_, LOCK_EX | LOCK_NB))
            throw std::runtime_error("WAL_ALREADY_IN_USE");
        Scan();
    }
    catch (...)
    {
        if (fd_ >= 0)
            ::close(fd_);
        if (lock_fd_ >= 0)
            ::close(lock_fd_);
        if (dir_fd_ >= 0)
            ::close(dir_fd_);
        throw;
    }
}
AuditWal::~AuditWal()
{
    if (fd_ >= 0)
        ::close(fd_);
    if (lock_fd_ >= 0)
        ::close(lock_fd_);
    if (dir_fd_ >= 0)
        ::close(dir_fd_);
}
void AuditWal::SyncDirectory()
{
    if (::fsync(dir_fd_))
        throw std::runtime_error("WAL_DIRECTORY_SYNC_FAILED");
}
void AuditWal::Scan()
{
    const auto checkpoint_path = config_.directory + "/checkpoint";
    if (std::filesystem::exists(checkpoint_path))
    {
        int c = ::open(checkpoint_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (c < 0)
            throw std::runtime_error("WAL_CHECKPOINT_OPEN_FAILED");
        std::string raw;
        try
        {
            if (std::filesystem::file_size(checkpoint_path) != 16)
                throw std::runtime_error("WAL_CHECKPOINT_CORRUPT");
            raw = Pread(c, 0, 16);
        }
        catch (...)
        {
            ::close(c);
            throw;
        }
        ::close(c);
        if (raw.substr(0, 4) != "MGC1" || Get(raw.data() + 12, 4) != Crc(raw.data(), 12))
            throw std::runtime_error("WAL_CHECKPOINT_CORRUPT");
        checkpoint_ = Get(raw.data() + 4, 8);
    }
    std::vector<std::uint64_t> ids;
    for (const auto &entry : std::filesystem::directory_iterator(config_.directory))
    {
        auto name = entry.path().filename().string();
        if (name.size() == 32 && name.rfind("segment-", 0) == 0 && name.substr(28) == ".wal")
        {
            auto digits = name.substr(8, 20);
            if (digits.find_first_not_of("0123456789") != std::string::npos || !entry.is_regular_file() ||
                entry.is_symlink())
                throw std::runtime_error("WAL_INVALID_SEGMENT");
            ids.push_back(std::stoull(digits));
        }
    }
    std::sort(ids.begin(), ids.end());
    std::uint64_t last = 0;
    for (auto id : ids)
    {
        const auto path = Name(config_.directory, id);
        auto size = std::filesystem::file_size(path);
        int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0)
            throw std::runtime_error("WAL_SEGMENT_OPEN_FAILED");
        std::uint64_t offset = 0, segment_last = 0;
        try
        {
            while (offset < size)
            {
                if (size - offset < HeaderSize)
                {
                    if (id != ids.back())
                        throw std::runtime_error("WAL_INTERIOR_TRUNCATED");
                    if (::ftruncate(fd, offset) || ::fdatasync(fd))
                        throw std::runtime_error("WAL_TRUNCATE_FAILED");
                    size = offset;
                    ++truncated_;
                    break;
                }
                auto h = Pread(fd, offset, HeaderSize);
                auto length = Get(h.data() + 8, 4), sequence = Get(h.data() + 16, 8);
                if (h.substr(0, 4) != "MGW1" || Get(h.data() + 4, 4) != 1 || length == 0 ||
                    length > MaxRecord || sequence == 0 || (last && sequence != last + 1) ||
                    (!offset && sequence != id))
                    throw std::runtime_error("WAL_HEADER_CORRUPT");
                if (length > size - offset - HeaderSize)
                {
                    if (id != ids.back())
                        throw std::runtime_error("WAL_INTERIOR_TRUNCATED");
                    if (::ftruncate(fd, offset) || ::fdatasync(fd))
                        throw std::runtime_error("WAL_TRUNCATE_FAILED");
                    size = offset;
                    ++truncated_;
                    break;
                }
                auto payload = Pread(fd, offset + HeaderSize, length);
                auto check = h.substr(0, 12) + h.substr(16, 8) + payload;
                if (Get(h.data() + 12, 4) != Crc(check.data(), check.size()))
                    throw std::runtime_error("WAL_CHECKSUM_CORRUPT");
                auto record = nlohmann::json::parse(payload);
                if (!record.is_object() || !record.contains("request_id") ||
                    !record["request_id"].is_string())
                    throw std::runtime_error("WAL_RECORD_CORRUPT");
                if (sequence > checkpoint_)
                {
                    records_.push_back({sequence, id, offset, static_cast<std::uint32_t>(length)});
                    ++recovered_;
                }
                last = sequence;
                segment_last = sequence;
                offset += HeaderSize + length;
            }
            if (::fdatasync(fd))
                throw std::runtime_error("WAL_RECOVERY_SYNC_FAILED");
        }
        catch (...)
        {
            ::close(fd);
            throw;
        }
        ::close(fd);
        segments_.push_back({id, size, segment_last});
        bytes_ += size;
    }
    if (!records_.empty() && records_.front().sequence != checkpoint_ + 1)
        throw std::runtime_error("WAL_SEQUENCE_GAP");
    next_ = std::max(last, checkpoint_) + 1;
    durable_ = std::max(last, checkpoint_);
    Cleanup();
    if (!segments_.empty())
    {
        fd_ = ::open(Name(config_.directory, segments_.back().id).c_str(),
                     O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW);
        if (fd_ < 0)
            throw std::runtime_error("WAL_OPEN_FAILED");
    }
}
void AuditWal::Rotate()
{
    if (fd_ >= 0)
    {
        ::close(fd_);
        fd_ = -1;
    }
    fd_ = ::open(Name(config_.directory, next_).c_str(),
                 O_CREAT | O_EXCL | O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd_ < 0)
        throw std::runtime_error("WAL_ROTATE_FAILED");
    segments_.push_back({next_, 0, 0});
    SyncDirectory();
}
bool AuditWal::Append(const std::vector<nlohmann::json> &records)
{
    if (records.empty())
        return true;
    std::lock_guard<std::mutex> g(mutex_);
    if (faulted_)
    {
        ++errors_;
        return false;
    }
    auto original_next = next_;
    std::size_t original_count = records_.size();
    auto original_segments = segments_;
    auto original_bytes = bytes_;
    try
    {
        std::vector<std::string> payloads;
        std::uint64_t required = 0;
        for (const auto &record : records)
        {
            auto p = record.dump();
            if (p.empty() || p.size() > MaxRecord || !record.contains("request_id"))
                throw std::runtime_error("WAL_RECORD_TOO_LARGE");
            required += HeaderSize + p.size();
            payloads.push_back(std::move(p));
        }
        if (required > config_.max_bytes || bytes_ > config_.max_bytes - required)
        {
            ++full_;
            return false;
        }
        for (const auto &p : payloads)
        {
            if (fd_ < 0 || (!segments_.empty() && segments_.back().size &&
                            segments_.back().size + HeaderSize + p.size() > config_.segment_bytes))
            {
                if (fd_ >= 0 && ::fdatasync(fd_))
                    throw std::runtime_error("WAL_SYNC_FAILED");
                Rotate();
            }
            std::array<char, HeaderSize> h{};
            std::memcpy(h.data(), "MGW1", 4);
            Put(h.data() + 4, 1, 4);
            Put(h.data() + 8, p.size(), 4);
            Put(h.data() + 16, next_, 8);
            auto check = std::string(h.data(), 12) + std::string(h.data() + 16, 8) + p;
            Put(h.data() + 12, Crc(check.data(), check.size()), 4);
            const auto offset = segments_.back().size;
            Write(fd_, h.data(), h.size());
            Write(fd_, p.data(), p.size());
            records_.push_back({next_, segments_.back().id, offset, static_cast<std::uint32_t>(p.size())});
            segments_.back().size += HeaderSize + p.size();
            segments_.back().last = next_;
            bytes_ += HeaderSize + p.size();
            ++next_;
        }
        if (::fdatasync(fd_))
            throw std::runtime_error("WAL_SYNC_FAILED");
        durable_ = next_ - 1;
        appended_ += records.size();
        ++synced_;
        return true;
    }
    catch (...)
    {
        ++errors_;
        // Roll back a partial append in this process. Startup only salvages an incomplete final frame.
        if (fd_ >= 0)
        {
            ::close(fd_);
            fd_ = -1;
        }
        bool rollback_ok = true;
        for (const auto &segment : segments_)
        {
            auto old = std::find_if(original_segments.begin(), original_segments.end(),
                                    [&](const Segment &s) { return s.id == segment.id; });
            auto path = Name(config_.directory, segment.id);
            if (old == original_segments.end())
            {
                if (::unlink(path.c_str()) && errno != ENOENT)
                    rollback_ok = false;
            }
            else
            {
                int f = ::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
                if (f >= 0)
                {
                    if (::ftruncate(f, old->size) || ::fdatasync(f))
                        rollback_ok = false;
                    ::close(f);
                }
                else
                    rollback_ok = false;
            }
        }
        try
        {
            SyncDirectory();
        }
        catch (...)
        {
            rollback_ok = false;
        }
        faulted_ = !rollback_ok;
        while (records_.size() > original_count)
            records_.pop_back();
        segments_ = std::move(original_segments);
        bytes_ = original_bytes;
        next_ = original_next;
        if (!segments_.empty())
            fd_ = ::open(Name(config_.directory, segments_.back().id).c_str(),
                         O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW);
        return false;
    }
}
std::vector<AuditWal::Record> AuditWal::Read(std::size_t maximum)
{
    std::lock_guard<std::mutex> g(mutex_);
    std::vector<Record> out;
    for (const auto &r : records_)
    {
        if (out.size() >= maximum || r.sequence > durable_)
            break;
        int fd = ::open(Name(config_.directory, r.segment).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0)
            throw std::runtime_error("WAL_REPLAY_OPEN_FAILED");
        try
        {
            auto h = Pread(fd, r.offset, HeaderSize);
            auto p = Pread(fd, r.offset + HeaderSize, r.length);
            auto check = h.substr(0, 12) + h.substr(16, 8) + p;
            if (Get(h.data() + 12, 4) != Crc(check.data(), check.size()))
                throw std::runtime_error("WAL_CHECKSUM_CORRUPT");
            out.push_back({r.sequence, nlohmann::json::parse(p)});
        }
        catch (...)
        {
            ::close(fd);
            throw;
        }
        ::close(fd);
    }
    return out;
}
void AuditWal::Cleanup()
{
    // Also allow deleting the current fully checkpointed segment to reclaim space while idle.
    while (!segments_.empty() && segments_.front().last <= checkpoint_)
    {
        if (segments_.size() == 1 && fd_ >= 0)
        {
            ::close(fd_);
            fd_ = -1;
        }
        const auto s = segments_.front();
        if (::unlink(Name(config_.directory, s.id).c_str()) && errno != ENOENT)
            throw std::runtime_error("WAL_CLEANUP_FAILED");
        bytes_ -= s.size;
        segments_.pop_front();
        SyncDirectory();
    }
}
void AuditWal::Commit(std::uint64_t sequence)
{
    std::lock_guard<std::mutex> g(mutex_);
    if (sequence <= checkpoint_)
        return;
    if (sequence > durable_)
        throw std::runtime_error("WAL_INVALID_CHECKPOINT");
    std::array<char, 16> c{};
    std::memcpy(c.data(), "MGC1", 4);
    Put(c.data() + 4, sequence, 8);
    Put(c.data() + 12, Crc(c.data(), 12), 4);
    const auto temp = config_.directory + "/checkpoint.tmp", path = config_.directory + "/checkpoint";
    int fd = ::open(temp.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        throw std::runtime_error("WAL_CHECKPOINT_FAILED");
    try
    {
        Write(fd, c.data(), c.size());
        if (::fdatasync(fd))
            throw std::runtime_error("WAL_CHECKPOINT_SYNC_FAILED");
    }
    catch (...)
    {
        ::close(fd);
        throw;
    }
    ::close(fd);
    if (::rename(temp.c_str(), path.c_str()))
        throw std::runtime_error("WAL_CHECKPOINT_RENAME_FAILED");
    SyncDirectory();
    checkpoint_ = sequence;
    while (!records_.empty() && records_.front().sequence <= checkpoint_)
        records_.pop_front();
    Cleanup();
}
nlohmann::json AuditWal::Stats() const
{
    std::lock_guard<std::mutex> g(mutex_);
    return {{"wal_faulted", faulted_},
            {"wal_bytes", bytes_},
            {"wal_pending_records", records_.size()},
            {"wal_durable_sequence", durable_},
            {"wal_checkpoint_sequence", checkpoint_},
            {"wal_appended_total", appended_.load()},
            {"wal_recovered_total", recovered_.load()},
            {"wal_tail_truncated_total", truncated_.load()},
            {"wal_errors_total", errors_.load()},
            {"wal_full_total", full_.load()},
            {"wal_sync_total", synced_.load()}};
}
} // namespace modelgate
