#pragma once
#include <atomic>
#include <chrono>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>
namespace modelgate
{
std::string RandomId();
std::string Digest(const std::string &);
bool SecureEqual(const std::string &, const std::string &);
std::string Env(const std::string &);
long long UnixMillis();
struct RequestContext
{
    std::string request_id = RandomId(), agent_id, model, upstream_id;
    std::string task_id, client_attempt_id;
    long long deadline_ms = 0;
    int retries = 0;
    bool claim_conflict = false;
    bool client_claimed = false;
    bool client_retryable = false; // Proof of no quota debit and no send, never inferred from HTTP status.
    bool dispatched = false;
    long long estimate = 0, dispatch_order = 0;
    int token_weight = 1;
    bool batch = false, keep_alive = false;
    bool stream = false, response_committed = false;
    int upstream_attempts = 0;
    std::string last_switch_reason;
    long long request_time = UnixMillis();
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now(),
                                          deadline = std::chrono::steady_clock::time_point::max();
    std::atomic<long long> lease_until_ns{0};
    std::atomic<bool> cancelled{false}, terminal{false};
    std::function<bool()> client_alive;
    nlohmann::json usage = nullptr;
    nlohmann::json metered_attempts = nullptr;
    using Clock = std::chrono::steady_clock;
    static Clock::time_point ClientDeadline(const std::string &, long long &epoch_ms);
    static bool TraceEnabled() noexcept;
    void Trace(const char *stage, int attempt, Clock::time_point begin,
               Clock::time_point end = Clock::now()) const noexcept;
    bool LeaseAlive() const
    {
        const auto until = lease_until_ns.load();
        return until == 0 || std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                     .count() < until;
    }
    bool Finish()
    {
        bool expected = false;
        return terminal.compare_exchange_strong(expected, true);
    }
};
} // namespace modelgate
