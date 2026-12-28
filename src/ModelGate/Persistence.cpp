#include "Persistence.h"
#include "Logger/AsyncLogger.h"
#include "RequestContext.h"
#include <algorithm>
#include <iterator>
#include <optional>
#include <stdexcept>
namespace modelgate
{
using json = nlohmann::json;
namespace
{
void InitializeMysql()
{
    static std::once_flag once;
    std::call_once(once,
                   []
                   {
                       if (mysql_library_init(0, nullptr, nullptr) != 0)
                           throw std::runtime_error("MYSQL_LIBRARY_INIT_FAILED");
                   });
}
struct MysqlThread
{
    const bool ready = mysql_thread_init() == 0;
    ~MysqlThread()
    {
        if (ready)
            mysql_thread_end();
    }
};
} // namespace

Persistence::Persistence(const ModelGateConfig &c) : config_(c)
{
    if (c.mysql.enabled)
        InitializeMysql(); // Must finish before concurrent control/replay mysql_init calls.
    if (c.wal.enabled)
        wal_ = std::make_unique<AuditWal>(c.wal);
    try
    {
        if (c.wal.enabled)
            spooler_ = std::thread([this] { Spool(); });
        if (c.mysql.enabled)
            writer_ = std::thread([this] { Writer(); });
        if (c.mysql.enabled && c.idempotency_cleanup_batch)
            cleaner_ = std::thread([this] { CleanupClaims(); });
    }
    catch (...)
    {
        // A constructor failure skips ~Persistence. Join any started thread before
        // unwinding std::thread members; no record has been admitted at this point.
        Stop();
        throw;
    }
}
Persistence::~Persistence()
{
    Stop();
    if (control_)
        mysql_close(control_);
    DisconnectAudit();
    if (poll_)
        mysql_close(poll_);
    if (claims_)
        mysql_close(claims_);
    for (auto &slot : ledger_slots_)
        if (slot.connection)
            mysql_close(slot.connection);
}
bool Persistence::Connect(MYSQL *&db)
{
    // A worker reusing a serialized connection may never call mysql_init itself.
    static thread_local MysqlThread thread;
    if (!thread.ready)
    {
        ++errors_;
        return false;
    }
    if (db)
        return true;
    db = mysql_init(nullptr);
    if (!db)
        return false;
    unsigned t = config_.mysql.timeout_seconds;
    mysql_options(db, MYSQL_OPT_CONNECT_TIMEOUT, &t);
    mysql_options(db, MYSQL_OPT_READ_TIMEOUT, &t);
    mysql_options(db, MYSQL_OPT_WRITE_TIMEOUT, &t);
    const auto password = Env(config_.mysql.password_env);
    if (!mysql_real_connect(db, config_.mysql.host.c_str(), config_.mysql.user.c_str(), password.c_str(),
                            config_.mysql.database.c_str(), config_.mysql.port,
                            config_.mysql.socket.empty() ? nullptr : config_.mysql.socket.c_str(), 0))
    {
        mysql_close(db);
        db = nullptr;
        ++errors_;
        return false;
    }
    mysql_set_character_set(db, "utf8mb4");
    return true;
}
Persistence::Rows Persistence::Execute(MYSQL *&db, const std::string &sql,
                                       const std::vector<std::string> &params, bool *duplicate)
{
    if (!Connect(db))
        throw std::runtime_error("MYSQL_UNAVAILABLE");
    if (params.empty() && (sql == "START TRANSACTION" || sql == "COMMIT" || sql == "ROLLBACK"))
    {
        if (mysql_query(db, sql.c_str()))
        {
            ++errors_;
            throw std::runtime_error("MYSQL_TRANSACTION_FAILED");
        }
        return {};
    }
    const bool cached = &db == &audit_ && sql.rfind("INSERT INTO ", 0) == 0;
    MYSQL_STMT *stmt = nullptr;
    bool prepared = false;
    if (cached)
    {
        auto found = audit_statements_.find(sql);
        if (found != audit_statements_.end())
        {
            stmt = found->second.first;
            found->second.second = ++statement_clock_;
            prepared = true;
        }
    }
    if (!stmt)
    {
        stmt = mysql_stmt_init(db);
        if (!stmt)
            throw std::runtime_error("MYSQL_STATEMENT_FAILED");
    }
    struct Guard
    {
        MYSQL_STMT *p;
        bool owned;
        ~Guard()
        {
            if (owned)
                mysql_stmt_close(p);
        }
    } guard{stmt, !prepared};
    auto fail = [&]()
    {
        ++errors_;
        throw std::runtime_error("MYSQL_QUERY_FAILED_" + std::to_string(mysql_stmt_errno(stmt)));
    };
    if (!prepared && mysql_stmt_prepare(stmt, sql.data(), sql.size()))
        fail();
    if (cached && !prepared)
    {
        // Only audit INSERTs reach this cache; varying row counts cannot grow it unbounded.
        if (audit_statements_.size() >= 8)
        {
            const auto victim = std::min_element(audit_statements_.begin(), audit_statements_.end(),
                                                 [](const auto &a, const auto &b)
                                                 { return a.second.second < b.second.second; });
            mysql_stmt_close(victim->second.first);
            audit_statements_.erase(victim);
        }
        audit_statements_.emplace(sql, std::make_pair(stmt, ++statement_clock_));
        guard.owned = false;
    }
    std::vector<MYSQL_BIND> binds(params.size());
    std::vector<unsigned long> sizes(params.size());
    for (size_t i = 0; i < params.size(); ++i)
    {
        sizes[i] = params[i].size();
        binds[i].buffer_type = MYSQL_TYPE_STRING;
        binds[i].buffer = const_cast<char *>(params[i].data());
        binds[i].buffer_length = sizes[i];
        binds[i].length = &sizes[i];
    }
    if (!binds.empty() && mysql_stmt_bind_param(stmt, binds.data()))
        fail();
    if (mysql_stmt_execute(stmt))
    {
        if (duplicate && mysql_stmt_errno(stmt) == 1062)
        {
            *duplicate = true;
            return {};
        }
        fail();
    }
    MYSQL_RES *meta = mysql_stmt_result_metadata(stmt);
    if (!meta)
        return {};
    struct Meta
    {
        MYSQL_RES *p;
        ~Meta()
        {
            mysql_free_result(p);
        }
    } mg{meta};
    if (mysql_stmt_store_result(stmt))
        fail();
    const unsigned count = mysql_num_fields(meta);
    std::vector<std::vector<char>> buffers(count, std::vector<char>(1024));
    std::vector<MYSQL_BIND> results(count);
    std::vector<unsigned long> lengths(count);
    std::unique_ptr<bool[]> nulls(new bool[count]);
    for (unsigned i = 0; i < count; ++i)
    {
        results[i].buffer_type = MYSQL_TYPE_STRING;
        results[i].buffer = buffers[i].data();
        results[i].buffer_length = buffers[i].size();
        results[i].length = &lengths[i];
        results[i].is_null = &nulls[i];
    }
    if (mysql_stmt_bind_result(stmt, results.data()))
        fail();
    Rows rows;
    for (;;)
    {
        const int rc = mysql_stmt_fetch(stmt);
        if (rc == MYSQL_NO_DATA)
            break;
        if (rc != 0 && rc != MYSQL_DATA_TRUNCATED)
            fail();
        std::vector<std::string> row;
        for (unsigned i = 0; i < count; ++i)
        {
            if (nulls[i])
            {
                row.emplace_back();
                continue;
            }
            if (lengths[i] > 4 * 1024 * 1024)
                throw std::runtime_error("MYSQL_RESULT_TOO_LARGE");
            std::string v(lengths[i], '\0');
            MYSQL_BIND col{};
            col.buffer_type = MYSQL_TYPE_STRING;
            col.buffer = v.data();
            col.buffer_length = v.size();
            if (mysql_stmt_fetch_column(stmt, &col, i, 0))
                fail();
            row.push_back(std::move(v));
        }
        rows.push_back(std::move(row));
    }
    return rows;
}
json Persistence::Load()
{
    if (!config_.mysql.enabled)
        return nullptr;
    std::lock_guard<std::mutex> g(control_mutex_);
    try
    {
        auto r = Execute(control_, "SELECT version,configuration FROM control_state WHERE id=1");
        if (r.empty())
            return nullptr;
        return {{"version", std::stoll(r[0][0])}, {"configuration", json::parse(r[0][1])}};
    }
    catch (...)
    {
        if (control_)
        {
            mysql_close(control_);
            control_ = nullptr;
        }
        throw;
    }
}
nlohmann::json Persistence::Poll()
{
    if (!config_.mysql.enabled)
        return nullptr;
    std::lock_guard<std::mutex> g(poll_mutex_);
    try
    {
        auto rows = Execute(poll_, "SELECT version,configuration,CAST(UNIX_TIMESTAMP(updated_at)*1000 AS "
                                   "SIGNED),CAST(UNIX_TIMESTAMP(CURRENT_TIMESTAMP(3))*1000 AS SIGNED) FROM "
                                   "control_state WHERE id=1");
        if (rows.empty())
            return nullptr;
        return {{"version", std::stoll(rows[0][0])},
                {"configuration", json::parse(rows[0][1])},
                {"updated_at_ms", std::stoll(rows[0][2])},
                {"database_time_ms", std::stoll(rows[0][3])}};
    }
    catch (...)
    {
        if (poll_)
        {
            mysql_close(poll_);
            poll_ = nullptr;
        }
        throw;
    }
}
bool Persistence::Save(const json &root, long long expected, long long &version)
{
    const auto snapshot = root.dump();
    if (snapshot.size() > MaxDynamicConfigBytes)
        throw std::invalid_argument("CONFIG_TOO_LARGE");
    if (!config_.mysql.enabled)
    {
        version = expected + 1;
        return true;
    }
    // Validate the complete snapshot (including global key IDs and digests) even for direct callers.
    // The legacy SQL projections are neither constraints on nor sources of the live configuration.
    if (!root.contains("agents") || !root.contains("models") || !root.contains("upstreams"))
        throw std::invalid_argument("INCOMPLETE_CONFIGURATION");
    MergeDynamicConfig(config_, root);
    std::lock_guard<std::mutex> g(control_mutex_);
    try
    {
        Execute(control_, "START TRANSACTION");
        // Only bootstrap can create version zero. For updates, take the exclusive lock directly:
        // two duplicate INSERT IGNOREs can otherwise deadlock while upgrading shared locks.
        if (expected == 0)
            Execute(control_, "INSERT IGNORE INTO control_state(id,version,configuration) VALUES(1,0,?)",
                    {snapshot});
        auto r = Execute(control_, "SELECT version FROM control_state WHERE id=1 FOR UPDATE");
        if (r.empty() || std::stoll(r[0][0]) != expected)
        {
            Execute(control_, "ROLLBACK");
            return false;
        }
        const auto next = expected + 1;
        Execute(control_, "UPDATE control_state SET version=?,configuration=? WHERE id=1",
                {std::to_string(next), snapshot});
        Execute(control_, "INSERT INTO config_history(version,configuration) VALUES(?,?)",
                {std::to_string(next), snapshot});
        Execute(control_, "DELETE FROM config_history WHERE version < ?", {std::to_string(next - 63)});
        Execute(control_, "COMMIT");
        version = next;
        return true;
    }
    catch (...)
    {
        if (control_)
        {
            mysql_close(control_);
            control_ = nullptr;
        }
        throw;
    }
}
json Persistence::History(long long v)
{
    if (!config_.mysql.enabled)
        throw std::runtime_error("PERSISTENCE_DISABLED");
    std::lock_guard<std::mutex> g(control_mutex_);
    try
    {
        auto r = Execute(control_, "SELECT configuration FROM config_history WHERE version=?",
                         {std::to_string(v)});
        return r.empty() ? json(nullptr) : json::parse(r[0][0]);
    }
    catch (...)
    {
        if (control_)
        {
            mysql_close(control_);
            control_ = nullptr;
        }
        throw;
    }
}
json Persistence::Query(bool usage, long long from, long long to, int limit, int offset)
{
    if (!config_.mysql.enabled)
        throw std::runtime_error("PERSISTENCE_DISABLED");
    std::lock_guard<std::mutex> g(control_mutex_);
    try
    {
        const std::string sql = usage ? "SELECT "
                                        "request_id,agent_id,model,input_tokens,output_tokens,total_tokens,"
                                        "usage_source,created_at FROM usage_records WHERE created_at>=? AND "
                                        "created_at<=? ORDER BY created_at,request_id LIMIT ? OFFSET ?"
                                      : "SELECT record FROM request_audits WHERE request_time>=? AND "
                                        "request_time<=? ORDER BY request_time,request_id LIMIT ? OFFSET ?";
        auto rows = Execute(
            control_, sql,
            {std::to_string(from), std::to_string(to), std::to_string(limit), std::to_string(offset)});
        json out = json::array();
        for (const auto &row : rows)
        {
            if (!usage)
                out.push_back(json::parse(row[0]));
            else
            {
                auto num = [](const std::string &x) -> json
                { return x.empty() ? json(nullptr) : json(std::stoll(x)); };
                out.push_back({{"request_id", row[0]},
                               {"agent_id", row[1]},
                               {"model", row[2]},
                               {"input_tokens", num(row[3])},
                               {"output_tokens", num(row[4])},
                               {"total_tokens", num(row[5])},
                               {"usage_source", row[6]},
                               {"created_at", std::stoll(row[7])}});
            }
        }
        return out;
    }
    catch (...)
    {
        if (control_)
        {
            mysql_close(control_);
            control_ = nullptr;
        }
        throw;
    }
}
Persistence::ClaimState Persistence::ClaimClientRequest(const RequestContext &ctx, const std::string &endpoint,
                                                        const std::string &key_hash, const std::string &fingerprint,
                                                        std::string &original_id)
{
    using Clock = RequestContext::Clock;
    const auto limit = std::min(ctx.deadline, ctx.start + std::chrono::milliseconds(config_.queue_timeout_ms));
    std::unique_lock<std::timed_mutex> lock(claims_mutex_, std::defer_lock);
    if (!config_.mysql.enabled || !lock.try_lock_until(limit) || Clock::now() >= limit)
        return ClaimState::Unavailable;
    try
    {
        // Old 006 markers do not prove that request_id can be joined. Check
        // the four actual columns before either acquiring or rotating a key.
        // Keep this local to keyed requests; do not cache across schema changes.
        const auto compatible = Execute(claims_,
            "SELECT COUNT(*)=4 AND COUNT(DISTINCT character_set_name,collation_name)=1 "
            "FROM information_schema.columns WHERE table_schema=DATABASE() "
            "AND table_name IN ('client_request_claims','request_audits','usage_records','usage_attempts') "
            "AND column_name='request_id' AND column_type='char(48)' AND is_nullable='NO' "
            "AND character_set_name IS NOT NULL AND collation_name IS NOT NULL");
        if (compatible != Rows{{"1"}})
        {
            LOG_WARN("client_claim_request_id_schema_incompatible");
            return ClaimState::Unavailable;
        }
        if (Clock::now() >= limit)
            return ClaimState::Unavailable;
        // Only a positively acknowledged INSERT or owner rotation + COMMIT grants permission. Neither
        // a timed-out claim nor a stale/missing audit ever authorizes a takeover.
        bool duplicate = false;
        Execute(claims_, "START TRANSACTION");
        Execute(claims_, "INSERT INTO client_request_claims(agent_id,endpoint,key_hash,fingerprint,"
                         "request_id,processing_until,claim_state,retention_hours) VALUES(?,?,?,?,?,"
                         "TIMESTAMPADD(MICROSECOND,?,UTC_TIMESTAMP(3)),'owned',?)",
                {ctx.agent_id, endpoint, key_hash, fingerprint, ctx.request_id,
                 std::to_string(1000LL * config_.request_timeout_ms),
                 std::to_string(config_.idempotency_retention_hours)}, &duplicate);
        if (!duplicate)
        {
            Execute(claims_, "COMMIT");
            return ClaimState::Owner;
        }
        // The audit and any metering updates already commit together (including WAL replay).
        // Read only bounded metadata, not the prompt, response or audit JSON.
        // No status means a verified retryable binding, not permission to execute.
        auto lookup = [&]() -> std::optional<ClaimState>
        {
            auto rows = Execute(claims_, "SELECT c.fingerprint,c.request_id,a.state,"
                                         "c.processing_until > UTC_TIMESTAMP(3),c.claim_state "
                                         "FROM client_request_claims c LEFT JOIN request_audits a "
                                         "ON a.request_id=c.request_id "
                                         "WHERE c.agent_id=? AND c.endpoint=? AND c.key_hash=?",
                                {ctx.agent_id, endpoint, key_hash});
            Execute(claims_, "ROLLBACK"); // Drop shared locks before competing for the row.
            if (rows.size() != 1)
                return ClaimState::Unavailable;
            const auto &row = rows.front();
            if (row[0] != fingerprint)
                return ClaimState::Conflict;
            if (row[1].size() != 48 || row[1].find_first_not_of("0123456789abcdef") != std::string::npos)
                return ClaimState::Unavailable;
            original_id = row[1];
            if (row[4] == "retryable" && row[2] != "COMPLETED")
                return std::nullopt;
            if (row[2] == "COMPLETED")
                return ClaimState::Completed;
            return row[2].empty() && row[3] == "1" ? ClaimState::Processing : ClaimState::Unknown;
        };
        if (const auto state = lookup())
            return *state;
        // Rotate in place. Never delete the binding or take a later generation on a CAS miss.
        const auto previous = std::move(original_id);
        original_id.clear();
        Execute(claims_, "START TRANSACTION");
        Execute(claims_, "UPDATE client_request_claims SET request_id=?,claim_state='owned',"
                         "processing_until=TIMESTAMPADD(MICROSECOND,?,UTC_TIMESTAMP(3)),retention_hours=? "
                         "WHERE agent_id=? AND endpoint=? AND key_hash=? AND fingerprint=? AND request_id=? "
                         "AND claim_state='retryable' AND retain_until IS NULL",
                {ctx.request_id, std::to_string(1000LL * config_.request_timeout_ms),
                 std::to_string(config_.idempotency_retention_hours), ctx.agent_id, endpoint, key_hash,
                 fingerprint, previous});
        if (Execute(claims_, "SELECT ROW_COUNT()") == Rows{{"1"}})
        {
            Execute(claims_, "COMMIT");
            return ClaimState::Owner;
        }
        if (const auto winner = lookup()) // Read the winner without attempting another rotation.
            return *winner;
        original_id.clear();
        return ClaimState::Unavailable;
    }
    catch (...)
    {
        original_id.clear();
        if (claims_)
            mysql_close(claims_);
        claims_ = nullptr;
        return ClaimState::Unavailable;
    }
}

bool Persistence::MarkClientRefused(const std::string &request_id)
{
    std::unique_lock<std::timed_mutex> lock(claims_mutex_, std::defer_lock);
    if (!lock.try_lock_for(std::chrono::milliseconds(config_.queue_timeout_ms)))
        return false;
    try
    {
        Execute(claims_, "START TRANSACTION");
        Execute(claims_, "UPDATE client_request_claims SET claim_state='retryable' "
                         "WHERE request_id=? AND claim_state='owned'", {request_id});
        const bool changed = Execute(claims_, "SELECT ROW_COUNT()") == Rows{{"1"}};
        Execute(claims_, "COMMIT");
        return changed;
    }
    catch (...)
    {
        // No retry or inferred success: only a later authoritative read can allow rotation.
        if (claims_)
            mysql_close(claims_);
        claims_ = nullptr;
        return false;
    }
}

void Persistence::CleanupClaims()
{
    MYSQL *db = nullptr;
    std::unique_lock<std::mutex> lock(queue_mutex_);
    while (!cleanup_ready_.wait_for(lock, std::chrono::seconds(1), [this] { return stopped_; }))
    {
        lock.unlock();
        try
        {
            if (!db)
                Execute(db, "SET SESSION innodb_lock_wait_timeout=1");
            Execute(db, "START TRANSACTION");
            // One locking statement: no stale list of keys to delete after reuse.
            Execute(db, "DELETE FROM client_request_claims WHERE claim_state='completed' "
                        "AND retention_hours BETWEEN 24 AND 8760 AND retain_until <= UTC_TIMESTAMP(3) "
                        "ORDER BY retain_until LIMIT " +
                        std::to_string(config_.idempotency_cleanup_batch));
            Execute(db, "COMMIT");
        }
        catch (...)
        {
            if (db)
                mysql_close(db);
            db = nullptr;
            LOG_WARN("client_claim_cleanup_failed");
        }
        lock.lock();
    }
    lock.unlock();
    if (db)
        mysql_close(db);
}

// First, unkeyed online attempts only. A successful return from the single
// autocommit INSERT is the dispatch barrier for every included row.
void Persistence::BeginIntents(Intent **rows, std::size_t count)
{
    using Clock = RequestContext::Clock;
    const auto begin = Clock::now();
    auto limit = begin + std::chrono::milliseconds(config_.queue_timeout_ms);
    std::string sql = "INSERT INTO usage_attempts(request_id,attempt_no,agent_id,model,upstream_id,"
                      "traffic_class,reserved_tokens,started_at) VALUES";
    std::vector<std::string> args;
    std::size_t valid = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        auto &row = *rows[i];
        auto &ctx = *row.ctx;
        const auto end = std::min(ctx.deadline, ctx.start + std::chrono::milliseconds(config_.queue_timeout_ms));
        if (ctx.cancelled || !ctx.client_alive() || !ctx.LeaseAlive() || Clock::now() >= end)
            continue;
        limit = std::min(limit, end);
        if (valid)
            sql += ',';
        sql += "(?,1,?,?,?,'online',?,?)";
        args.insert(args.end(), {ctx.request_id, ctx.agent_id, ctx.model, row.upstream,
                                 std::to_string(row.reserved), std::to_string(UnixMillis())});
        rows[valid++] = &row;
    }
    if (!valid)
        return;
    LedgerSlot *slot = nullptr;
    {
        std::unique_lock<std::mutex> guard(ledger_mutex_);
        if (!ledger_ready_.wait_until(guard, limit, [&]
            {
                for (auto &entry : ledger_slots_)
                    if (!entry.busy)
                    {
                        slot = &entry;
                        return true;
                    }
                return false;
            }))
        {
            ++ledger_timeouts_;
            return;
        }
        slot->busy = true;
        ++ledger_in_use_;
    }
    const auto acquired = Clock::now();
    ledger_wait_.Observe(std::chrono::duration<double>(acquired - begin).count());
    bool split = false;
    if (acquired < limit)
    {
        try
        {
            bool duplicate = false;
            Execute(slot->connection, sql, args, &duplicate);
            // Only a definite duplicate-key rejection of the complete InnoDB
            // statement permits isolation. Never replay a lost acknowledgement.
            split = duplicate && valid > 1;
            if (!duplicate)
                for (std::size_t i = 0; i < valid; ++i)
                    rows[i]->confirmed = true;
        }
        catch (...)
        {
            if (slot->connection)
                mysql_close(slot->connection);
            slot->connection = nullptr;
        }
        ledger_db_.Observe(std::chrono::duration<double>(Clock::now() - acquired).count());
    }
    {
        std::lock_guard<std::mutex> guard(ledger_mutex_);
        slot->busy = false;
        --ledger_in_use_;
    }
    ledger_ready_.notify_one();
    if (split)
    {
        BeginIntents(rows, valid / 2);
        BeginIntents(rows + valid / 2, valid - valid / 2);
    }
}

bool Persistence::BeginUsageAttempt(RequestContext &ctx, const std::string &upstream, int attempt,
                                    long long reserved)
{
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto limit = std::min(start + std::chrono::milliseconds(config_.queue_timeout_ms), ctx.deadline);
    Clock::time_point locked;
    LedgerSlot *slot = nullptr;
    {
        std::unique_lock<std::mutex> lock(ledger_mutex_);
        if (ctx.TraceEnabled())
            locked = Clock::now();
        if (ledger_ready_.wait_until(lock, limit, [&]
            {
                const auto free = std::find_if(ledger_slots_.begin(), ledger_slots_.end(),
                                               [](const auto &entry) { return !entry.busy; });
                slot = free == ledger_slots_.end() ? nullptr : &*free;
                return slot != nullptr;
            }))
        {
            slot->busy = true;
            ++ledger_in_use_;
        }
    }
    const auto acquired = Clock::now();
    ledger_wait_.Observe(std::chrono::duration<double>(acquired - start).count());
    const bool expired = !slot || acquired >= limit;
    if (expired)
        ++ledger_timeouts_;
    auto db_start = Clock::time_point::max();
    Clock::time_point db_end;
    bool persisted = false;
    if (slot)
    {
        try
        {
            if (!expired && ctx.LeaseAlive() && ctx.client_alive())
            {
                db_start = Clock::now();
                const bool claim = attempt == 1 && !ctx.task_id.empty();
                if (claim)
                {
                    Execute(slot->connection, "START TRANSACTION");
                    try
                    {
                        Execute(slot->connection,
                                "INSERT INTO task_claims(agent_id,task_id,client_attempt_id,request_id,"
                                "deadline_ms,retries,token_budget) VALUES(?,?,?,?,?,?,?)",
                                {ctx.agent_id, ctx.task_id, ctx.client_attempt_id, ctx.request_id,
                                 std::to_string(ctx.deadline_ms), std::to_string(ctx.retries),
                                 std::to_string(reserved)});
                    }
                    catch (const std::runtime_error &error)
                    {
                        ctx.claim_conflict = std::string(error.what()) == "MYSQL_QUERY_FAILED_1062";
                        throw; // Closing this connection rolls back any open transaction.
                    }
                }
                Execute(slot->connection, "INSERT INTO usage_attempts(request_id,attempt_no,agent_id,model,upstream_id,"
                                          "traffic_class,reserved_tokens,started_at) VALUES(?,?,?,?,?,?,?,?)",
                        {ctx.request_id, std::to_string(attempt), ctx.agent_id, ctx.model, upstream,
                         ctx.batch ? "batch" : "online", std::to_string(reserved), std::to_string(UnixMillis())});
                if (claim)
                    Execute(slot->connection, "COMMIT");
                persisted = true;
            }
        }
        catch (...)
        {
            // No retry or dispatch on an ambiguous INSERT. A committed row remains pending.
            if (slot->connection)
            {
                mysql_close(slot->connection);
                slot->connection = nullptr;
            }
        }
        if (db_start != Clock::time_point::max())
        {
            db_end = Clock::now();
            ledger_db_.Observe(std::chrono::duration<double>(db_end - db_start).count());
        }
        {
            std::lock_guard<std::mutex> lock(ledger_mutex_);
            slot->busy = false;
            --ledger_in_use_;
        }
        ledger_ready_.notify_one();
    }
    if (!persisted)
        ++ledger_failed_;
    ledger_latency_.Observe(std::chrono::duration<double>(Clock::now() - start).count());
    if (ctx.TraceEnabled())
    {
        ctx.Trace("intent_mutex", attempt, start, locked);
        ctx.Trace("intent_pool", attempt, locked, acquired);
        if (db_start != Clock::time_point::max())
            ctx.Trace("intent_sql", attempt, db_start, db_end);
    }
    return persisted;
}
json Persistence::UsageSummary(const std::string &upstream, long long from, long long to)
{
    std::lock_guard<std::mutex> lock(control_mutex_);
    try
    {
        const auto rows = Execute(control_,
            "SELECT meter_state,COUNT(*),SUM(reserved_tokens),SUM(total_tokens) FROM usage_attempts "
            "WHERE upstream_id=? AND started_at>=? AND started_at<? GROUP BY meter_state",
            {upstream, std::to_string(from), std::to_string(to)});
        json states = json::object();
        for (auto state : {"pending", "not_sent", "confirmed", "unknown"})
            states[state] = {{"attempts", 0}, {"reserved_tokens", "0"}};
        std::string confirmed = "0";
        for (const auto &row : rows)
        {
            states[row[0]] = {{"attempts", std::stoll(row[1])}, {"reserved_tokens", row[2]}};
            if (row[0] == "confirmed")
                confirmed = row[3];
        }
        return {{"upstream", upstream}, {"from", from}, {"to", to}, {"by_state", states},
                {"confirmed_total_tokens", confirmed}};
    }
    catch (...)
    {
        if (control_)
        {
            mysql_close(control_);
            control_ = nullptr;
        }
        throw;
    }
}
void Persistence::Enqueue(json record)
{
    if (!config_.mysql.enabled)
        return;
    ++generated_;
    std::lock_guard<std::mutex> g(queue_mutex_);
    if (stopped_ || queue_.size() >= static_cast<size_t>(config_.audit_queue))
    {
        if (stopped_)
            ++after_stop_;
        else
            ++queue_full_;
        ++dropped_;
        return;
    }
    queue_.push_back(std::move(record));
    ++enqueued_;
    queue_peak_ = std::max(queue_peak_, queue_.size());
    audit_ready_.notify_one();
}
void Persistence::WriteBatch(const std::vector<json> &batch)
{
    struct Timer
    {
        DurationMetric &metric;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~Timer()
        {
            metric.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        }
    } timer{batch_latency_};
    Execute(audit_, "START TRANSACTION");
    // Bound both placeholder count and accumulated parameter bytes. A single large
    // record keeps the previous per-record behavior; all chunks share one transaction.
    constexpr std::size_t MaxRows = 64, TargetBytes = 256 * 1024;
    std::vector<std::string> audits, usages;
    std::size_t rows = 0, bytes = 0;
    auto flush = [&]
    {
        if (!rows)
            return;
        std::string audit_sql =
            "INSERT INTO request_audits(request_id,request_time,agent_id,model,http_status,state,record) "
            "VALUES";
        std::string usage_sql = "INSERT INTO "
                                "usage_records(request_id,agent_id,model,input_tokens,output_tokens,total_"
                                "tokens,usage_source,created_at) VALUES";
        for (std::size_t i = 0; i < rows; ++i)
        {
            audit_sql += (i ? "," : "");
            audit_sql += "(?,?,?,?,?,?,?)";
            usage_sql += (i ? "," : "");
            usage_sql += "(?,?,?,NULLIF(?,''),NULLIF(?,''),NULLIF(?,''),?,?)";
        }
        const std::string duplicate = " ON DUPLICATE KEY UPDATE request_id=VALUES(request_id)";
        Execute(audit_, audit_sql + duplicate, audits);
        Execute(audit_, usage_sql + duplicate, usages);
        audits.clear();
        usages.clear();
        rows = bytes = 0;
    };
    for (const auto &r : batch)
    {
        const auto &u = r.at("usage");
        auto token = [&](const char *key)
        { return u.is_object() && u.contains(key) ? std::to_string(u.at(key).get<long long>()) : ""; };
        std::vector<std::string> a = {r.at("request_id"),
                                      std::to_string(r.at("request_time").get<long long>()),
                                      r.at("agent_id"),
                                      r.at("model"),
                                      std::to_string(r.at("http_status").get<int>()),
                                      r.at("state"),
                                      r.dump()};
        std::vector<std::string> v = {r.at("request_id"),
                                      r.at("agent_id"),
                                      r.at("model"),
                                      token("prompt_tokens"),
                                      token("completion_tokens"),
                                      token("total_tokens"),
                                      u.is_object() ? "upstream" : "unavailable",
                                      std::to_string(r.at("request_time").get<long long>())};
        std::size_t size = 0;
        for (const auto &value : a)
            size += value.size();
        for (const auto &value : v)
            size += value.size();
        if (rows && (rows >= MaxRows || size > TargetBytes || bytes > TargetBytes - size))
            flush();
        audits.insert(audits.end(), std::make_move_iterator(a.begin()), std::make_move_iterator(a.end()));
        usages.insert(usages.end(), std::make_move_iterator(v.begin()), std::make_move_iterator(v.end()));
        ++rows;
        bytes += size;
    }
    flush();
    for (const auto &record : batch)
    {
        // Old WAL entries and unmetered requests have no attempt updates.
        if (!record.contains("metered_attempts"))
            continue;
        for (const auto &attempt : record.at("metered_attempts"))
        {
            const auto &usage = attempt.at("usage");
            auto token = [&](const char *key)
            { return usage.is_object() ? std::to_string(usage.at(key).get<long long>()) : ""; };
            // First terminal observation wins. A retry after an unknown commit cannot charge twice.
            Execute(audit_, "UPDATE usage_attempts SET meter_state=?,finished_at=?,http_status=?,"
                            "prompt_tokens=NULLIF(?,''),completion_tokens=NULLIF(?,''),total_tokens=NULLIF(?,'') "
                            "WHERE request_id=? AND attempt_no=? AND meter_state='pending'",
                    {attempt.at("state"), std::to_string(record.at("finish_time").get<long long>()),
                     std::to_string(attempt.at("status").get<int>()), token("prompt_tokens"),
                     token("completion_tokens"), token("total_tokens"), record.at("request_id"),
                     std::to_string(attempt.at("number").get<int>())});
        }
    }
    Execute(audit_, "COMMIT");
    // Only after the durable audit/usage commit. A failed marker must not poison
    // the WAL or unrelated requests. Replays cannot extend retention or touch a new owner.
    for (const auto &record : batch)
    {
        if (!record.value("client_settled", false))
            continue;
        try
        {
            Execute(audit_, "START TRANSACTION");
            Execute(audit_, "UPDATE client_request_claims c JOIN request_audits a USING(request_id) "
                            "JOIN usage_records u USING(request_id) LEFT JOIN usage_attempts t "
                            "ON t.request_id=c.request_id AND t.attempt_no=1 "
                            "SET c.claim_state='completed',c.retain_until="
                            "TIMESTAMPADD(HOUR,NULLIF(c.retention_hours,0),UTC_TIMESTAMP(3)) "
                            "WHERE c.request_id=? AND c.claim_state='owned' AND a.state='COMPLETED' "
                            "AND u.total_tokens IS NOT NULL AND ((?='0' AND t.request_id IS NULL) "
                            "OR (t.meter_state='confirmed' AND t.total_tokens=u.total_tokens))",
                    {record.at("request_id"), record.contains("metered_attempts") ? "1" : "0"});
            Execute(audit_, "COMMIT");
        }
        catch (...)
        {
            DisconnectAudit();
            LOG_WARN("client_claim_completion_unconfirmed");
            break;
        }
    }
}
void Persistence::Spool()
{
    for (;;)
    {
        std::vector<json> batch;
        {
            std::unique_lock<std::mutex> g(queue_mutex_);
            audit_ready_.wait(g, [this] { return stopped_ || !queue_.empty(); });
            if (!stopped_)
                audit_ready_.wait_for(
                    g, std::chrono::milliseconds(config_.wal.sync_ms),
                    [this] { return stopped_ || queue_.size() >= static_cast<size_t>(config_.audit_batch); });
            if (stopped_ && (queue_.empty() || std::chrono::steady_clock::now() >= stop_deadline_))
            {
                dropped_ += queue_.size();
                shutdown_dropped_ += queue_.size();
                queue_.clear();
                spool_done_ = true;
                wal_ready_.notify_one();
                break;
            }
            while (!queue_.empty() && batch.size() < static_cast<size_t>(config_.audit_batch))
            {
                batch.push_back(std::move(queue_.front()));
                queue_.pop_front();
            }
        }
        if (!batch.empty())
        {
            if (wal_->Append(batch))
            {
                {
                    std::lock_guard<std::mutex> g(queue_mutex_);
                    ++wal_generation_;
                }
                wal_ready_.notify_one();
            }
            else
            {
                dropped_ += batch.size();
                wal_dropped_ += batch.size();
            }
        }
    }
}
void Persistence::Writer()
{
    if (wal_)
    {
        for (;;)
        {
            std::uint64_t generation;
            bool finished;
            {
                std::lock_guard<std::mutex> g(queue_mutex_);
                if (stopped_ && std::chrono::steady_clock::now() >= stop_deadline_)
                    break;
                generation = wal_generation_;
                finished = spool_done_;
            }
            try
            {
                auto records = wal_->Read(config_.audit_batch);
                if (records.empty())
                {
                    // Exit only if this empty read began after the final append.
                    if (finished)
                        break;
                    std::unique_lock<std::mutex> g(queue_mutex_);
                    const auto ready = [&] { return spool_done_ || wal_generation_ != generation; };
                    if (stopped_)
                        wal_ready_.wait_until(g, stop_deadline_, ready);
                    else
                        wal_ready_.wait(g, [&] { return stopped_ || ready(); });
                    continue;
                }
                std::vector<json> batch;
                for (const auto &r : records)
                    batch.push_back(r.data);
                WriteBatch(batch);
                wal_->Commit(records.back().sequence);
                written_ += batch.size();
            }
            catch (...)
            {
                ++failed_;
                DisconnectAudit();
                std::unique_lock<std::mutex> g(queue_mutex_);
                const auto retry_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
                const bool stopping = stopped_;
                wal_ready_.wait_until(g, stopping ? std::min(stop_deadline_, retry_at) : retry_at,
                                      [&] { return !stopping && stopped_; });
            }
        }
        return;
    }
    for (;;)
    {
        std::vector<json> batch;
        {
            std::unique_lock<std::mutex> g(queue_mutex_);
            audit_ready_.wait(g, [this] { return stopped_ || !queue_.empty(); });
            if (!stopped_)
                audit_ready_.wait_for(
                    g, std::chrono::milliseconds(5), [this]
                    { return stopped_ || queue_.size() >= static_cast<std::size_t>(config_.audit_batch); });
            if (stopped_ && (queue_.empty() || std::chrono::steady_clock::now() >= stop_deadline_))
            {
                dropped_ += queue_.size();
                shutdown_dropped_ += queue_.size();
                queue_.clear();
                break;
            }
            while (!queue_.empty() && batch.size() < static_cast<size_t>(config_.audit_batch))
            {
                batch.push_back(std::move(queue_.front()));
                queue_.pop_front();
            }
        }
        if (batch.empty())
            continue;
        inflight_ += batch.size();
        bool success = false;
        for (int attempt = 0; attempt <= config_.audit_retries; ++attempt)
        {
            try
            {
                WriteBatch(batch);
                written_ += batch.size();
                success = true;
                break;
            }
            catch (...)
            {
                ++failed_;
                DisconnectAudit();
            }
            std::unique_lock<std::mutex> g(queue_mutex_);
            if (stopped_ && std::chrono::steady_clock::now() >= stop_deadline_)
                break;
            audit_ready_.wait_for(g, std::chrono::milliseconds(100 * (attempt + 1)));
        }
        if (!success)
        {
            dropped_ += batch.size();
            retry_dropped_ += batch.size();
        }
        inflight_ -= batch.size();
    }
}
void Persistence::Stop()
{
    {
        std::lock_guard<std::mutex> g(queue_mutex_);
        if (stopped_)
            return;
        stopped_ = true;
        stop_deadline_ =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(config_.audit_shutdown_ms);
        cleanup_ready_.notify_one();
        audit_ready_.notify_all();
        wal_ready_.notify_one();
    }
    if (cleaner_.joinable())
        cleaner_.join();
    if (spooler_.joinable())
        spooler_.join();
    if (writer_.joinable())
        writer_.join();
    if (config_.mysql.enabled && dropped_.load())
        LOG_WARN("audit_shutdown " + Stats().dump());
}
void Persistence::DisconnectAudit()
{
    for (auto &entry : audit_statements_)
        mysql_stmt_close(entry.second.first);
    audit_statements_.clear();
    if (audit_)
        mysql_close(audit_);
    audit_ = nullptr;
}
json Persistence::Stats() const
{
    auto j = wal_ ? wal_->Stats() : json::object();
    std::lock_guard<std::mutex> g(queue_mutex_);
    j["audit_generated_total"] = generated_.load();
    j["audit_enqueued_total"] = enqueued_.load();
    j["audit_queue_full_total"] = queue_full_.load();
    j["audit_after_stop_total"] = after_stop_.load();
    j["audit_shutdown_dropped_total"] = shutdown_dropped_.load();
    j["audit_wal_append_dropped_total"] = wal_dropped_.load();
    j["audit_retry_dropped_total"] = retry_dropped_.load();
    j["audit_inflight"] = inflight_.load();
    j["audit_queue_size"] = queue_.size();
    j["audit_queue_peak"] = queue_peak_;
    j["audit_queue_capacity"] = config_.audit_queue;
    j["audit_write_success_total"] = written_.load();
    j["audit_write_failed_total"] = failed_.load();
    j["audit_dropped_total"] = dropped_.load();
    j["mysql_connection_errors_total"] = errors_.load();
    j["wal_enabled"] = config_.wal.enabled;
    j["audit_spool_done"] = spool_done_;
    return j;
}
} // namespace modelgate
