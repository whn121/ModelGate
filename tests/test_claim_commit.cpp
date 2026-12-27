#include "Persistence.h"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>

// Test-only gateway. The fixture has already bootstrapped control_state, so the
// first two commits for a quota denial are the claim and the refusal, respectively.
extern "C" int __real_mysql_query(MYSQL *, const char *);
extern "C" int __wrap_mysql_query(MYSQL *db, const char *sql)
{
    static std::atomic<int> commits{0};
    const int result = __real_mysql_query(db, sql);
    const auto *lose = std::getenv("TEST_LOSE_COMMIT");
    if (lose && !result && !std::strcmp(sql, "COMMIT") && ++commits == std::atoi(lose))
    {
        std::cerr << "dropped commit acknowledgement" << std::endl;
        return 1;
    }
    return result;
}

extern "C" int __real_main(int, char **);
extern "C" int __wrap_main(int argc, char **argv)
{
    if (argc != 4 || std::strcmp(argv[1], "replay"))
        return __real_main(argc, argv);
    modelgate::ModelGateConfig c;
    c.mysql.enabled = true;
    c.mysql.host = "localhost";
    c.mysql.user = "root";
    c.mysql.socket = argv[2];
    modelgate::Persistence persistence(c);
    persistence.MarkClientRefused(argv[3]);
    nlohmann::json record;
    if (std::cin >> record && record.is_object())
    {
        persistence.Enqueue(std::move(record));
        persistence.Stop();
        if (persistence.Stats().at("audit_write_success_total") != 1)
            return 1;
    }
    return 0;
}
