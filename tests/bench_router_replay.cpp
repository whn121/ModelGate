// Offline, deterministic single-slot FIFO model. Existing policies call the
// real registry; the candidate sees completions, NOT future service times.
#include "UpstreamRegistry.h"
#include <array>
#include <cassert>
#include <deque>
#include <iostream>
#include <random>
using namespace modelgate;
namespace
{
struct Work
{
    int end, duration;
};
struct Node
{
    std::deque<Work> pending;
    double ewma = 40;
    void advance(int now)
    {
        while (!pending.empty() && pending.front().end <= now)
        {
            ewma = .8 * ewma + .2 * pending.front().duration;
            pending.pop_front();
        }
    }
    double estimate() const { return (pending.size() + 1) * ewma; }
};
void replay(unsigned seed, bool heterogeneous, const std::string &policy)
{
    std::array<Node, 2> nodes;
    std::vector<UpstreamConfig> config(2);
    for (int i = 0; i < 2; ++i)
    {
        config[i].name = std::to_string(i);
        config[i].model = "m";
    }
    UpstreamRegistry router(config, 3, 5000, 1, policy == "least" ? 10000 : 0);
    std::mt19937 rng(seed);
    const auto epoch = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    int now = 0, sample = 0;
    for (int id = 0; id < 1000; ++id)
    {
        now += 10 + static_cast<int>(rng() % 31);
        const bool batch = rng() % 4 == 0;
        const bool large = rng() % 100 < (batch ? 70 : 12);
        const int jitter = static_cast<int>(rng() % 11);
        const bool stall = rng() % 20 == 0;
        if (policy == "least" && sample <= now)
        {
            for (int i = 0; i < 2; ++i)
            {
                nodes[i].advance(sample);
                const unsigned size = nodes[i].pending.size();
                // Compress the simulation clock for the registry's strictly
                // increasing sample timestamps; this experiment has no stale samples.
                router.UpdateLoad(config[i].name, {size ? size - 1 : 0, size ? 1u : 0u, 1, 0,
                                  epoch + std::chrono::microseconds(sample)}, 0);
            }
            sample += 500;
        }
        for (auto &node : nodes)
            node.advance(now);
        int target = 0;
        if (policy == "ewma")
        {
            const double a = nodes[0].estimate(), b = nodes[1].estimate();
            target = a == b ? id % 2 : (b < a);
        }
        else
        {
            const auto pick = router.Pick("m");
            assert(pick);
            target = std::stoi(pick->name);
        }
        // Every policy sees identical offers and the same potential delay on either node.
        int service = (large ? 80 : 10) + jitter;
        if (heterogeneous && target == 1)
            service = service * 3 / 2 + (stall ? 100 : 0);
        auto &q = nodes[target].pending;
        const int begin = q.empty() ? now : q.back().end;
        q.push_back({begin + service, service});
        std::cout << seed << ',' << heterogeneous << ',' << policy << ',' << id << ',' << now << ','
                  << batch << ',' << large << ',' << target << ',' << begin - now << ',' << service << '\n';
    }
}
} // namespace
int main()
{
    std::cout << "seed,heterogeneous,policy,id,arrival_ms,batch,long,node,wait_ms,service_ms\n";
    for (unsigned seed = 411; seed <= 415; ++seed)
        for (bool heterogeneous : {false, true})
            for (const auto *policy : {"weighted", "least", "ewma"})
                replay(seed, heterogeneous, policy);
}
