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
    enum class State
    {
        RECEIVED,
        PARSED,
        AUTHENTICATED,
        VALIDATED,
        ADMITTED,
        ROUTING,
        UPSTREAM_ACTIVE,
        COMPLETED,
        FAILED,
        CANCELLED,
        TIMEOUT
    };
    std::string request_id = RandomId(), agent_id, model, upstream_id, error, cancel_reason;
    bool stream = false, admitted = false, audit_recorded = false;
    int http_status = 0;
    long long request_time = UnixMillis();
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now(),
                                          deadline = std::chrono::steady_clock::time_point::max();
    std::atomic<long long> lease_until_ns{0};
    std::atomic<State> state{State::RECEIVED};
    std::atomic<bool> cancelled{false}, terminal{false};
    std::function<bool()> client_alive;
    nlohmann::json usage = nullptr;
    bool LeaseAlive() const
    {
        const auto until = lease_until_ns.load();
        return until == 0 || std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                     .count() < until;
    }
    bool Finish(State s)
    {
        bool expected = false;
        if (!terminal.compare_exchange_strong(expected, true))
            return false;
        state = s;
        return true;
    }
};
} // namespace modelgate
