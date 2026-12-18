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
#include <filesystem>
#include <system_error>

namespace
{
int fail_after = -1;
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
int main(int argc, char **argv)
{
    assert(argc == 2);
    (void)AsyncLogger::instance(); // Keep logger initialization outside injection.
    const auto before = descriptors();
    bool caught = false;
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
