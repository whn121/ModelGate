#include <mysql/mysql.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string_view>
#include <thread>

// The service really writes the row. Intervene only after the real autocommit
// returns; never mock MySQL or inject a failure into the audit writer.
namespace
{
thread_local MYSQL_STMT *intent = nullptr;
std::atomic<bool> intercepted{false};
}
extern "C" int __real_mysql_stmt_prepare(MYSQL_STMT *, const char *, unsigned long);
extern "C" int __wrap_mysql_stmt_prepare(MYSQL_STMT *stmt, const char *sql, unsigned long length)
{
    intent = std::string_view(sql, length).rfind("INSERT INTO usage_attempts", 0) == 0 ? stmt : nullptr;
    return __real_mysql_stmt_prepare(stmt, sql, length);
}
extern "C" int __real_mysql_stmt_execute(MYSQL_STMT *);
extern "C" int __wrap_mysql_stmt_execute(MYSQL_STMT *stmt)
{
    const auto result = __real_mysql_stmt_execute(stmt);
    const char *mode = std::getenv("TEST_INTENT_RECEIPT");
    if (intent != stmt || !mode)
        return result;
    std::cerr << "intent rows " << mysql_stmt_param_count(stmt) / 6 << " error " << mysql_stmt_errno(stmt)
              << std::endl;
    if (!result && !intercepted.exchange(true))
    {
        if (std::string_view(mode) == "lost")
            return 1;
        if (std::string_view(mode) == "hold")
            std::this_thread::sleep_for(std::chrono::milliseconds(750));
    }
    return result;
}
