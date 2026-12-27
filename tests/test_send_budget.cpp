#include "Metrics/Metrics.h"
#include "Net/Connection.h"
#include <cassert>
#include <iostream>
#include <thread>

int main()
{
    // Leave callbacks queued: an accepted write is outstanding even before it
    // reaches the kernel. At the minimum valid high watermark one full chunk
    // requires an empty queue, not merely reaching the low watermark.
    EventLoop loop;
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    auto conn = std::make_shared<Connection>(sockets[0], std::make_unique<Channel>(sockets[0]), &loop, nullptr);
    conn->configureOutput(16384, 10);
    std::thread sender([&]
    {
        assert(conn->sendRaw(std::string(8192, 'a')));
        assert(!conn->trySendRaw(std::string(16384, 'b')));
        const bool accepted = conn->sendRaw(std::string(16384, 'c'));
        std::cout << "cap=16384 peak=" << Metrics::conn_max_send_queue_bytes.load() << " accepted=" << accepted
                  << std::endl;
        assert(!accepted && Metrics::conn_max_send_queue_bytes == 8192);
    });
    sender.join();
    close(sockets[1]);

    auto budget = std::make_shared<Connection::OutputBudget>(49152, 32768);
    auto make = [&](const std::string &tenant)
    {
        int pair[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        auto c = std::make_shared<Connection>(pair[0], std::make_unique<Channel>(pair[0]), &loop, nullptr);
        close(pair[1]);
        c->shareOutput(budget);
        c->bindTenant(tenant);
        return c;
    };
    auto a = make("a"), b = make("a"), c = make("b"), d = make("c");
    std::thread concurrent([&]
    {
        const std::string bytes(16384, 'x');
        assert(a->trySendRaw(bytes) && b->trySendRaw(bytes));
        assert(!a->trySendRaw("x")); // Same tenant at high water, global still has room.
        assert(c->trySendRaw(bytes) && !d->trySendRaw("x"));
        b.reset();
        assert(!d->trySendRaw("x")); // Global still above half even though one byte fits.
        c.reset();
        assert(d->trySendRaw(bytes));
        assert(a->trySendRaw(bytes));
        a.reset();
        d.reset();
    });
    concurrent.join();
    std::cout << budget->metrics();
    assert(!budget->global.bytes && budget->tenants.empty());
    assert(budget->peak == 49152 && budget->tenantPeak == 32768);
}
