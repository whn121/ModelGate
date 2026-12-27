#include "DispatchQueue.h"
#include <algorithm>
#include <limits>
#include <sstream>

namespace modelgate
{
using namespace std::chrono;
DispatchQueue::DispatchQueue(ModelGateConfig::Dispatch config) : config_(config)
{
    try
    {
        threads_.emplace_back([this] { Work(true); });
        for (int i = 0; i < config.slots; ++i)
            threads_.emplace_back([this] { Work(false); });
    }
    catch (...)
    {
        Stop();
        throw;
    }
}
DispatchQueue::~DispatchQueue() { Stop(); }
void DispatchQueue::Stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
    }
    ready_.notify_all();
    for (auto &thread : threads_)
        if (thread.joinable())
            thread.join();
}
const char *DispatchQueue::Submit(Job job)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = Clock::now();
    const auto pending = running_ + static_cast<int>(jobs_.size());
    const auto waves = pending / config_.slots;
    const auto wait = milliseconds(static_cast<long long>(waves) * config_.service_ms);
    if (stopped_ || pending >= config_.slots + config_.queue || now + wait >= job.expires ||
        now + wait + milliseconds(config_.service_ms) > job.ctx->deadline)
    {
        ++rejected_;
        return stopped_ ? "SERVICE_SHUTTING_DOWN" : pending >= config_.slots + config_.queue ?
               "DISPATCH_FULL" : "SLO_OVERLOAD";
    }
    auto &tenant = tenants_[job.ctx->agent_id];
    if (!tenant.jobs && tenants_.size() > 1)
    {
        // New tenants join at the minimum live virtual service; no banked idle credit.
        tenant.served = std::numeric_limits<double>::max();
        for (const auto &entry : tenants_)
            tenant.served = std::min(tenant.served, entry.second.served);
    }
    ++tenant.jobs;
    jobs_.push_back(std::move(job));
    ready_.notify_all();
    return nullptr;
}
void DispatchQueue::Drop(const std::string &id)
{
    auto entry = tenants_.find(id);
    if (!--entry->second.jobs)
        tenants_.erase(entry);
}
void DispatchQueue::Settle(const RequestContext &ctx, long long actual)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto &tenant = tenants_.at(ctx.agent_id);
    tenant.pending -= ctx.estimate / double(ctx.token_weight);
    tenant.served += (actual >= 0 ? actual : ctx.estimate) / double(ctx.token_weight);
    if (actual >= 0)
    {
        if (actual != ctx.estimate)
            ++corrected_;
    }
    Drop(ctx.agent_id);
    --running_;
    ++settled_;
    ready_.notify_all();
}
void DispatchQueue::Work(bool timer)
{
    for (;;)
    {
        Job job;
        bool expire = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (!timer)
                ready_.wait(lock, [this] { return stopped_ || (!jobs_.empty() && running_ < config_.slots); });
            if (stopped_ && jobs_.empty())
                return;
            const auto now = Clock::now();
            auto next = std::find_if(jobs_.begin(), jobs_.end(), [&](const Job &j)
            { return stopped_ || now >= j.expires || !j.ctx->client_alive(); });
            if (next != jobs_.end())
            {
                expire = true;
                Drop(next->ctx->agent_id);
                ++expired_;
            }
            else
            {
                if (timer)
                {
                    ready_.wait_for(lock, milliseconds(10), [this] { return stopped_; });
                    continue;
                }
                next = jobs_.begin();
                if (config_.fair && now - next->queued >= milliseconds(config_.aging_ms))
                    ++aged_; // Oldest first after a bounded wait, even for a very large request.
                else if (config_.fair)
                {
                    auto finish = [&](const Job &j)
                    {
                        const auto &tenant = tenants_.at(j.ctx->agent_id);
                        return tenant.served + tenant.pending + j.ctx->estimate / double(j.ctx->token_weight);
                    };
                    next = std::min_element(jobs_.begin(), jobs_.end(), [&](const Job &a, const Job &b)
                                            { return finish(a) < finish(b); });
                }
                auto &ctx = *next->ctx;
                tenants_.at(ctx.agent_id).pending += ctx.estimate / double(ctx.token_weight);
                ctx.dispatched = true;
                ctx.dispatch_order = ++selected_;
                ++running_;
            }
            job = std::move(*next);
            jobs_.erase(next);
        }
        // No scheduler lock during quota, SQL, output, or settlement.
        try
        {
            if (expire)
                job.expire();
            else
                job.run();
        }
        catch (...)
        {
            if (!job.ctx->terminal)
                job.expire();
        }
    }
}
std::string DispatchQueue::Metrics()
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::ostringstream out;
    out << "modelgate_dispatch_queued " << jobs_.size() << "\nmodelgate_dispatch_running " << running_
        << "\nmodelgate_dispatch_selected_total " << selected_ << "\nmodelgate_dispatch_settled_total " << settled_
        << "\nmodelgate_dispatch_expired_total " << expired_ << "\nmodelgate_dispatch_rejected_total " << rejected_
        << "\nmodelgate_dispatch_aged_total " << aged_ << "\nmodelgate_dispatch_corrected_total " << corrected_ << '\n';
    return out.str();
}
} // namespace modelgate
