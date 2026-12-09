#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>

namespace trace
{
    // trace_id = 毫秒时间戳(44bit) + 进程内序号(20bit)
    // 目的：既能排序，又能在同一毫秒内区分不同请求。
    inline uint64_t MakeTraceId()
    {
        static std::atomic<uint64_t> seq{1};
        const uint64_t ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
        return ((ms & 0xFFFFFFFFFFFULL) << 20) | (seq.fetch_add(1, std::memory_order_relaxed) & 0xFFFFF);
    }

    // 业务 payload 前缀格式："T<trace_id>|原始payload"
    inline std::string Prefix(uint64_t trace_id)
    {
        return "T" + std::to_string(trace_id) + "|";
    }

    // 拆前缀：命中则把 payload 改成原始内容并返回 true
    inline bool Strip(std::string& payload, uint64_t& trace_id)
    {
        if (payload.size() < 3 || payload[0] != 'T') return false;
        const auto bar = payload.find('|');
        if (bar == std::string::npos || bar < 2) return false;
        for (std::size_t i = 1; i < bar; ++i)
        {
            if (payload[i] < '0' || payload[i] > '9') return false;
        }
        trace_id = std::strtoull(payload.c_str() + 1, nullptr, 10);
        payload.erase(0, bar + 1);
        return true;
    }
}  // namespace trace
