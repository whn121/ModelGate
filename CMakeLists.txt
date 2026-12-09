cmake_minimum_required(VERSION 3.10)
project(ModelGate LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)
find_package(CURL REQUIRED)
find_path(NLOHMANN_JSON_INCLUDE_DIR nlohmann/json.hpp)
if(NOT NLOHMANN_JSON_INCLUDE_DIR)
    message(FATAL_ERROR "nlohmann/json headers are required")
endif()

set(MODELGATE_CORE
    src/Net/Buffer.cpp
    src/Net/Socket.cpp
    src/Net/Connection.cpp
    src/ThreadPool/TaskQueue.cpp
    src/ThreadPool/WorkThreadPool.cpp
    src/ThreadPool/IoThreadPool.cpp
    src/Reactor/Channel.cpp
    src/Reactor/EventLoop.cpp
    src/Reactor/Acceptor.cpp
    src/Server/Server.cpp
    src/Common/Config.cpp
    src/Logger/AsyncLogger.cpp
    src/Metrics/Metrics.cpp

    src/ModelGate/HttpProtocol.cpp
    src/ModelGate/ModelGateConfig.cpp
    src/ModelGate/UpstreamRegistry.cpp
    src/ModelGate/UpstreamClient.cpp
    src/ModelGate/ModelGateService.cpp
)

add_library(modelgate_core STATIC ${MODELGATE_CORE})
target_include_directories(modelgate_core PUBLIC
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/include/ModelGate
    ${NLOHMANN_JSON_INCLUDE_DIR}
)
target_link_libraries(modelgate_core PUBLIC Threads::Threads CURL::libcurl)
target_compile_options(modelgate_core PRIVATE -Wall -Wextra -Wpedantic)

add_executable(modelgate src/main.cpp)
target_link_libraries(modelgate PRIVATE modelgate_core)
target_compile_options(modelgate PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_executable(test_http_parser tests/test_http_parser.cpp)
target_link_libraries(test_http_parser PRIVATE modelgate_core)
target_compile_options(test_http_parser PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME http_parser COMMAND test_http_parser)

add_executable(test_router tests/test_router.cpp)
target_link_libraries(test_router PRIVATE modelgate_core)
target_compile_options(test_router PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME router COMMAND test_router)

add_executable(test_config tests/test_config.cpp)
target_link_libraries(test_config PRIVATE modelgate_core)
target_compile_options(test_config PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME config COMMAND test_config)

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME integration_stream
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/integration_stream.py)
    add_test(NAME integration_quota
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/integration_quota.py)
    add_test(NAME integration_failover
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/integration_failover.py)
endif()
