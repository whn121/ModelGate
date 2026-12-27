#include "RequestContext.h"
#include "Logger/AsyncLogger.h"
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdexcept>
namespace modelgate
{
namespace
{
std::string Hex(const unsigned char *b, std::size_t n)
{
    static const char h[] = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i)
    {
        s += h[b[i] >> 4];
        s += h[b[i] & 15];
    }
    return s;
}
} // namespace
RequestContext::Clock::time_point RequestContext::ClientDeadline(const std::string &value, long long &epoch_ms)
{
    epoch_ms = 0;
    if (value.empty() || value.size() > 13 || value[0] == '0' ||
        value.find_first_not_of("0123456789") != std::string::npos)
        return Clock::time_point::max();
    std::from_chars(value.data(), value.data() + value.size(), epoch_ms);
    // Clamp to the maximum server timeout before converting to nanoseconds.
    const auto now = Clock::now();
    return now + std::chrono::milliseconds(std::clamp(epoch_ms - UnixMillis(), 0LL, 3600000LL));
}
bool RequestContext::TraceEnabled() noexcept
{
    static const bool enabled = []
    {
        const char *flag = std::getenv("MODELGATE_STAGE_TRACE");
        return flag && flag[0] == '1' && flag[1] == '\0' && AsyncLogger::enabled(AsyncLogger::INFO);
    }();
    return enabled;
}
void RequestContext::Trace(const char *stage, int attempt, Clock::time_point begin,
                           Clock::time_point end) const noexcept
{
    if (!TraceEnabled())
        return;
    try
    {
        using namespace std::chrono;
        // Fixed fields only. Never serialize payloads, agent names or upstream URLs.
        LOG_INFO((nlohmann::json{{"event", "request_stage"}, {"request_id", request_id},
                                 {"attempt", attempt}, {"stage", stage},
                                 {"offset_us", duration_cast<microseconds>(begin - start).count()},
                                 {"duration_us", duration_cast<microseconds>(end - begin).count()}}
                      .dump()));
    }
    catch (...)
    {
        // Best effort: trace failure must not change request handling.
    }
}
std::string RandomId()
{
    unsigned char b[24];
    if (RAND_bytes(b, sizeof b) != 1)
        throw std::runtime_error("RANDOM_FAILED");
    return Hex(b, sizeof b);
}
std::string Digest(const std::string &s)
{
    unsigned char b[EVP_MAX_MD_SIZE];
    unsigned n = 0;
    if (EVP_Digest(s.data(), s.size(), b, &n, EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("DIGEST_FAILED");
    return Hex(b, n);
}
bool SecureEqual(const std::string &a, const std::string &b)
{
    return a.size() == b.size() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}
std::string Env(const std::string &n)
{
    const char *p = n.empty() ? nullptr : std::getenv(n.c_str());
    return p ? p : "";
}
long long UnixMillis()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
} // namespace modelgate
