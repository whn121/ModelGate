// GNU libstdc++ exposes its thread state for implementation/ABI tests. Wrapping the
// thread-start boundary injects a real constructor failure without runtime hooks.
#define _GLIBCXX_THREAD_IMPL
#include <thread>
#undef _GLIBCXX_THREAD_IMPL
#include "Logger/AsyncLogger.h"
#include "Persistence.h"
#include "ThreadPool/IoThreadPool.h"
#include "ThreadPool/WorkThreadPool.h"
#include <cassert>
#include <cstdio>
#include <cerrno>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <sys/timerfd.h>

namespace
{
int fail_after = -1;
enum class TimerFault { None, Create, Arm, Register };
TimerFault timer_fault = TimerFault::None;
int adds_before_timer = 1;
bool hold_io_start = false;
std::mutex io_start_mutex;
std::condition_variable io_start_cv;
bool io_start_released = false;
void release_io_start()
{
    {
        std::lock_guard<std::mutex> g(io_start_mutex);
        io_start_released = true;
    }
    io_start_cv.notify_one();
}
std::size_t descriptors()
{
    return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                         std::filesystem::directory_iterator());
}
} // namespace
extern "C" void __real__ZNSt6thread15_M_start_threadESt10unique_ptrINS_6_StateESt14default_deleteIS1_EEPFvvE(
    std::thread *, std::unique_ptr<std::thread::_State>, void (*)());
extern "C" void __wrap__ZNSt6thread15_M_start_threadESt10unique_ptrINS_6_StateESt14default_deleteIS1_EEPFvvE(
    std::thread *thread, std::unique_ptr<std::thread::_State> state, void (*dependency)())
{
    if (fail_after == 0)
    {
        fail_after = -1;
        throw std::system_error(EAGAIN, std::generic_category(), "injected thread creation failure");
    }
    if (fail_after > 0)
        --fail_after;
    __real__ZNSt6thread15_M_start_threadESt10unique_ptrINS_6_StateESt14default_deleteIS1_EEPFvvE(
        thread, std::move(state), dependency);
}
extern "C" void __real__ZN9EventLoop4loopEv(EventLoop *);
extern "C" void __wrap__ZN9EventLoop4loopEv(EventLoop *loop)
{
    if (hold_io_start)
    {
        std::unique_lock<std::mutex> g(io_start_mutex);
        assert(io_start_cv.wait_for(g, std::chrono::seconds(3), [] { return io_start_released; }));
    }
    __real__ZN9EventLoop4loopEv(loop);
}
extern "C" void __real__ZN9EventLoop4stopEv(EventLoop *);
extern "C" void __wrap__ZN9EventLoop4stopEv(EventLoop *loop)
{
    __real__ZN9EventLoop4stopEv(loop);
    if (hold_io_start)
        release_io_start();
}
extern "C" void __real__ZN9EventLoop23drainClosingConnectionsEv(EventLoop *);
extern "C" void __wrap__ZN9EventLoop23drainClosingConnectionsEv(EventLoop *loop)
{
    if (hold_io_start)
    {
        // Old startup cleanup reaches this inline on the creator. Start the worker
        // now so ownership changes just before the real thread-affine operation.
        release_io_start();
        loop->waitUntilStarted();
    }
    __real__ZN9EventLoop23drainClosingConnectionsEv(loop);
}
extern "C" int __real_timerfd_create(int, int);
extern "C" int __wrap_timerfd_create(int clock, int flags)
{
    if (timer_fault == TimerFault::Create)
    {
        errno = EMFILE;
        return -1;
    }
    return __real_timerfd_create(clock, flags);
}
extern "C" int __real_timerfd_settime(int, int, const itimerspec *, itimerspec *);
extern "C" int __wrap_timerfd_settime(int fd, int flags, const itimerspec *next, itimerspec *old)
{
    if (timer_fault == TimerFault::Arm)
    {
        errno = EINVAL;
        return -1;
    }
    return __real_timerfd_settime(fd, flags, next, old);
}
extern "C" int __real_epoll_ctl(int, int, int, epoll_event *);
extern "C" int __wrap_epoll_ctl(int epoll, int op, int fd, epoll_event *event)
{
    if (timer_fault == TimerFault::Register && op == EPOLL_CTL_ADD && adds_before_timer-- == 0)
    {
        errno = ENOSPC;
        return -1;
    }
    return __real_epoll_ctl(epoll, op, fd, event);
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    (void)AsyncLogger::instance(); // Keep logger initialization outside injection.
    const auto before = descriptors();
    const std::string mode = argv[1];
    if (mode == "timer_create") timer_fault = TimerFault::Create;
    if (mode == "timer_arm") timer_fault = TimerFault::Arm;
    if (mode == "timer_register") timer_fault = TimerFault::Register;
    if (timer_fault != TimerFault::None)
    {
        bool rejected = false;
        try
        {
            EventLoop loop;
        }
        catch (const std::system_error &e)
        {
            rejected = (timer_fault == TimerFault::Create && e.code().value() == EMFILE) ||
                       (timer_fault == TimerFault::Arm && e.code().value() == EINVAL);
        }
        catch (const std::runtime_error &e)
        {
            rejected = timer_fault == TimerFault::Register &&
                       std::string(e.what()) == "EventLoop timer registration failed";
        }
        assert(rejected);
        assert(descriptors() == before);
        std::printf("Evidence: %s rejected startup without leaking descriptors\n", argv[1]);
        return 0;
    }
    bool caught = false;
    hold_io_start = std::string(argv[1]) == "io";
    fail_after = 1; // Fail after exactly one background thread has started.
    try
    {
        if (std::string(argv[1]) == "io")
        {
            IoThreadPool pool(3);
        }
        else if (std::string(argv[1]) == "persistence")
        {
            // Directory ownership and destruction are kept outside the throwing constructor.
            char directory[] = "/tmp/modelgate-startup-XXXXXX";
            assert(::mkdtemp(directory));
            struct Cleanup
            {
                const char *path;
                ~Cleanup()
                {
                    std::filesystem::remove_all(path);
                }
            } cleanup{directory};
            modelgate::ModelGateConfig config;
            config.mysql.enabled = true;
            config.mysql.port = 1;
            config.wal.enabled = true;
            config.wal.directory = directory;
            modelgate::Persistence persistence(config);
        }
        else
        {
            WorkThreadPool pool(3);
        }
    }
    catch (const std::system_error &error)
    {
        caught = error.code().value() == EAGAIN;
    }
    assert(caught);
    assert(fail_after == -1);
    const auto after = descriptors();
    assert(after == before);
    std::printf("Evidence: component=%s, injected thread-start error=EAGAIN, open descriptors=%zu -> %zu\n",
                argv[1], before, after);
}
