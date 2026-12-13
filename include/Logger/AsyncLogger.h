#pragma once

#include <string>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <fstream>
#include <iomanip>
#include <chrono>
#include <sstream>
#include <cstddef>


class AsyncLogger
{
public:
    enum Level {INFO, WARN, ERROR};

    static AsyncLogger& instance();

    static bool enabled(Level level);
    void log (Level level,const std::string& msg); //业务线程调用，只入队
    void stop(); //停止日志线程并 flush

private:
    AsyncLogger();                    // 私有构造
    ~AsyncLogger();
    AsyncLogger(const AsyncLogger&) = delete;
    AsyncLogger& operator=(const AsyncLogger&) = delete;

    void writeLoop();                 // 日志线程主循环
    std::string currentTime();        // 生成时间戳字符串

    std::queue<std::string> queue_;   // 日志队列
    std::mutex mutex_;                // 保护队列
    std::condition_variable cv_;      // 队列空时等待
    std::atomic<bool> stop_{false};   // 停止标志
    std::thread write_thread_;        // 日志线程
    std::ofstream file_;              // 输出文件

    // 队列上限：超过时丢弃 INFO/WARN，ERROR 保留（丢最老的）
    static constexpr size_t MAX_QUEUE_SIZE = 100000;
    std::atomic<size_t> dropped_count_{0};   // 被丢弃的日志条数

};


// 宏
#define MODELGATE_LOG(level, msg)                                    \
    do                                                             \
    {                                                              \
        if (AsyncLogger::enabled(level))                           \
            AsyncLogger::instance().log(level, (msg));              \
    } while (false)
#define LOG_INFO(msg) MODELGATE_LOG(AsyncLogger::INFO, msg)
#define LOG_WARN(msg) MODELGATE_LOG(AsyncLogger::WARN, msg)
#define LOG_ERROR(msg) MODELGATE_LOG(AsyncLogger::ERROR, msg)
