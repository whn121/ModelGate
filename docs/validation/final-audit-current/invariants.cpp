#include "TrafficController.h"
#include "UpstreamRegistry.h"
#include <cassert>
#include <iostream>
#include <thread>
using namespace modelgate;
int main() {
    ModelGateConfig config;
    config.redis.lease_ms = 1000;
    TrafficController controller(config);
    auto context = std::make_shared<RequestContext>();
    context->agent_id = "a";
    context->model = "m";
    std::shared_ptr<Lease> first, second;
    std::string error;
    assert(controller.Acquire(context, {}, {}, 0, first, error, {}));
    const bool duplicate = controller.Acquire(context, {}, {}, 0, second, error, {});
    std::cout << "local_duplicate_acquire_accepted=" << duplicate << std::endl;
    controller.Release(first);
    std::cout << "tracked_after_first_release=" << controller.Stats()["active_leases"]
              << " second_released=" << second->released << std::endl;
    controller.Release(second);
    UpstreamConfig u{"one", "m", "http://127.0.0.1:1/v1", "", 1000, true};
    UpstreamRegistry registry({u}, 1, 200, 1);
    registry.Report("one", true);
    std::this_thread::sleep_for(std::chrono::milliseconds(210));
    auto probe = registry.Pick("m");
    assert(probe);
    // Execute passes failure=false for cancelled calls (ModelGateService.cpp:768-770).
    registry.Report("one", false, probe->circuit_epoch);
    std::cout << "cancel_report_as_current_execute=" << registry.Status().dump() << std::endl;
}
