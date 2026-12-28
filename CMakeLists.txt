cmake_minimum_required(VERSION 3.18)
project(ModelGate LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)
find_package(CURL 7.85 REQUIRED)
find_package(OpenSSL REQUIRED)
find_library(HIREDIS_LIBRARY hiredis REQUIRED)
find_library(MYSQL_LIBRARY mysqlclient REQUIRED)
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
    src/ModelGate/ModelGateAuthentication.cpp
    src/ModelGate/DispatchQueue.cpp
    src/ModelGate/ModelGateAdmission.cpp
    src/ModelGate/ModelGateExecution.cpp
    src/ModelGate/ModelGateFinalization.cpp
    src/ModelGate/RequestContext.cpp
    src/ModelGate/RedisPool.cpp
    src/ModelGate/TrafficController.cpp
    src/ModelGate/AuditWal.cpp
    src/ModelGate/Persistence.cpp
)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    console/index.html console/style.css console/app.js)
file(READ console/index.html CONSOLE_HTML)
file(READ console/style.css CONSOLE_CSS)
file(READ console/app.js CONSOLE_JS)
configure_file(console/assets.h.in generated/ConsoleAssets.h @ONLY)

add_library(modelgate_core STATIC ${MODELGATE_CORE})
target_include_directories(modelgate_core PRIVATE ${PROJECT_BINARY_DIR}/generated)
target_include_directories(modelgate_core PUBLIC
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/include/ModelGate
    ${NLOHMANN_JSON_INCLUDE_DIR}
)
target_link_libraries(modelgate_core PUBLIC Threads::Threads CURL::libcurl OpenSSL::Crypto ${HIREDIS_LIBRARY} ${MYSQL_LIBRARY})
target_compile_options(modelgate_core PRIVATE -Wall -Wextra -Wpedantic)

add_executable(modelgate src/main.cpp)
target_link_libraries(modelgate PRIVATE modelgate_core)
install(TARGETS modelgate RUNTIME DESTINATION bin)
install(DIRECTORY migrations DESTINATION share/modelgate)
target_compile_options(modelgate PRIVATE -Wall -Wextra -Wpedantic)

option(MODELGATE_TSAN "Enable ThreadSanitizer (separate build)" OFF)
if(MODELGATE_TSAN AND MODELGATE_SANITIZE)
    message(FATAL_ERROR "TSan and ASan require separate builds")
endif()
if(MODELGATE_TSAN)
    target_compile_options(modelgate_core PUBLIC -fsanitize=thread -fno-omit-frame-pointer -g)
    target_link_libraries(modelgate_core PUBLIC -fsanitize=thread)
endif()

option(MODELGATE_SANITIZE "Enable address and undefined behavior sanitizers" OFF)
if(MODELGATE_SANITIZE)
    target_compile_options(modelgate_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_libraries(modelgate_core PUBLIC -fsanitize=address,undefined)
endif()

enable_testing()
add_executable(test_http_parser tests/test_http_parser.cpp)
target_link_libraries(test_http_parser PRIVATE modelgate_core)
target_compile_options(test_http_parser PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME http_parser COMMAND test_http_parser)

add_executable(test_dispatch tests/test_dispatch.cpp)
target_link_libraries(test_dispatch PRIVATE modelgate_core)
target_compile_options(test_dispatch PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME dispatch COMMAND test_dispatch)
set_tests_properties(dispatch PROPERTIES TIMEOUT 15)

add_executable(test_send_budget tests/test_send_budget.cpp)
target_link_libraries(test_send_budget PRIVATE modelgate_core)
target_compile_options(test_send_budget PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME send_budget COMMAND test_send_budget)

add_executable(test_router tests/test_router.cpp)
target_link_libraries(test_router PRIVATE modelgate_core)
target_compile_options(test_router PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME router COMMAND test_router)

add_executable(test_config tests/test_config.cpp)
target_link_libraries(test_config PRIVATE modelgate_core)
target_compile_options(test_config PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME config COMMAND test_config)

add_executable(test_traffic tests/test_traffic.cpp)
target_link_libraries(test_traffic PRIVATE modelgate_core)
target_compile_options(test_traffic PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME traffic COMMAND test_traffic)

add_executable(test_quota_regression tests/test_quota_regression.cpp)
target_link_libraries(test_quota_regression PRIVATE modelgate_core)
target_link_options(test_quota_regression PRIVATE -Wl,--wrap=_ZN9modelgate10UnixMillisEv)
target_compile_options(test_quota_regression PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME quota_regression COMMAND test_quota_regression)
add_executable(test_quota_redis tests/test_quota_redis.cpp)
target_link_libraries(test_quota_redis PRIVATE modelgate_core)
target_link_options(test_quota_redis PRIVATE -Wl,--wrap=redisGetReplyFromReader)
target_compile_options(test_quota_redis PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)

add_executable(test_persistence tests/test_persistence.cpp)
target_link_libraries(test_persistence PRIVATE modelgate_core)
target_compile_options(test_persistence PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME persistence_queue COMMAND test_persistence)

add_executable(test_wal tests/test_wal.cpp)
target_link_libraries(test_wal PRIVATE modelgate_core)
target_link_options(test_wal PRIVATE -Wl,--wrap=write -Wl,--wrap=fstat -Wl,--wrap=fchmod -Wl,--wrap=fdatasync)
target_compile_options(test_wal PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME wal_format COMMAND test_wal)
add_executable(test_deadlines tests/test_deadlines.cpp)
target_link_libraries(test_deadlines PRIVATE modelgate_core)
target_compile_options(test_deadlines PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME deadlines COMMAND test_deadlines)

add_executable(test_redis_pool tests/test_redis_pool.cpp)
target_link_libraries(test_redis_pool PRIVATE modelgate_core)
target_compile_options(test_redis_pool PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)

add_executable(test_wal_commit_crash tests/test_wal_commit_crash.cpp)
target_link_libraries(test_wal_commit_crash PRIVATE modelgate_core)
target_link_options(test_wal_commit_crash PRIVATE -Wl,--wrap=rename -Wl,--wrap=mysql_query
    -Wl,--wrap=_ZN9modelgate8AuditWal4ReadEm)
target_compile_options(test_wal_commit_crash PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)

add_executable(test_intent_receipt src/main.cpp tests/test_intent_receipt.cpp)
target_link_libraries(test_intent_receipt PRIVATE modelgate_core)
target_link_options(test_intent_receipt PRIVATE -Wl,--wrap=mysql_stmt_prepare -Wl,--wrap=mysql_stmt_execute)

add_executable(test_claim_commit src/main.cpp tests/test_claim_commit.cpp)
target_link_libraries(test_claim_commit PRIVATE modelgate_core)
target_link_options(test_claim_commit PRIVATE -Wl,--wrap=mysql_query -Wl,--wrap=main)

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    function(add_modelgate_integration name script)
        add_test(NAME ${name}
            COMMAND ${CMAKE_COMMAND} -E env
                MODELGATE_BIN=$<TARGET_FILE:modelgate>
                ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/${script})
    endfunction()
    add_modelgate_integration(integration_async_intents integration_async_intents.py)
    add_modelgate_integration(integration_shared_intents integration_shared_intents.py)
    set_tests_properties(integration_shared_intents PROPERTIES TIMEOUT 120 LABELS "mysql;async;ledger")
    set_tests_properties(integration_async_intents PROPERTIES TIMEOUT 120 LABELS "mysql;async;ledger")
    add_modelgate_integration(integration_round2 integration_round2.py)
    add_modelgate_integration(integration_final integration_final.py)
    add_modelgate_integration(integration_schema integration_schema.py)
    set_tests_properties(integration_schema PROPERTIES TIMEOUT 90 LABELS "mysql;schema")
    set_tests_properties(integration_final PROPERTIES TIMEOUT 180 LABELS "redis;mysql;final")
    set_tests_properties(integration_round2 PROPERTIES TIMEOUT 180 LABELS "redis;mysql;wal;round2")
    add_modelgate_integration(integration_stream integration_stream.py)
    add_modelgate_integration(integration_stream_async_protocol integration_stream.py)
    set_tests_properties(integration_stream_async_protocol PROPERTIES ENVIRONMENT "MODELGATE_TEST_ASYNC=1"
                         TIMEOUT 45 LABELS "stream;async")
    add_modelgate_integration(integration_stream_async_capacity integration_stream_async.py)
    set_tests_properties(integration_stream_async_capacity PROPERTIES TIMEOUT 45 LABELS "stream;async;load")
    add_modelgate_integration(integration_stream_async_shared integration_stream_async_shared.py)
    set_tests_properties(integration_stream_async_shared PROPERTIES TIMEOUT 45 LABELS "stream;async;redis;multi_process")
    add_modelgate_integration(integration_stream_recovery integration_stream_recovery.py)
    set_tests_properties(integration_stream_recovery PROPERTIES TIMEOUT 60
                         LABELS "stream;async;redis;mysql;ledger;multi_process")
    add_modelgate_integration(integration_stream_admission integration_stream_admission.py)
    set_tests_properties(integration_stream_admission PROPERTIES TIMEOUT 30 LABELS "stream;overload")
    add_modelgate_integration(integration_tenant_platform integration_tenant_platform.py)
    set_tests_properties(integration_tenant_platform PROPERTIES TIMEOUT 180 LABELS "redis;mysql;multi_process;ledger")
    add_modelgate_integration(integration_lease_transition integration_lease_transition.py)
    set_tests_properties(integration_lease_transition PROPERTIES TIMEOUT 90 LABELS "redis;mysql;multi_process")
    add_modelgate_integration(integration_five integration_five.py)
    set_tests_properties(integration_five PROPERTIES TIMEOUT 90 LABELS "redis;mysql;ledger;async")
    add_modelgate_integration(integration_reclaim integration_reclaim.py)
    set_tests_properties(integration_reclaim PROPERTIES TIMEOUT 90 LABELS "redis;mysql;multi_process;ledger")
    add_modelgate_integration(integration_idempotency integration_idempotency.py)
    set_tests_properties(integration_idempotency PROPERTIES TIMEOUT 90 LABELS "redis;mysql;multi_process;ledger")
    add_modelgate_integration(integration_stage_trace integration_stage_trace.py)
    set_tests_properties(integration_stage_trace PROPERTIES TIMEOUT 90 LABELS "redis;mysql;ledger")
    add_modelgate_integration(integration_quota integration_quota.py)
    add_modelgate_integration(integration_failover integration_failover.py)
    add_modelgate_integration(integration_bind integration_bind.py)
    add_modelgate_integration(integration_keep_alive integration_keep_alive.py)
    add_modelgate_integration(integration_llama_routing integration_llama_routing.py)
    add_modelgate_integration(integration_cli integration_cli.py)
    add_modelgate_integration(integration_faults integration_faults.py)
    set_tests_properties(integration_faults PROPERTIES TIMEOUT 60 LABELS "faults;load")
    add_modelgate_integration(integration_console integration_console.py)
    add_modelgate_integration(integration_batch_tpm integration_batch_tpm.py)
    set_tests_properties(integration_batch_tpm PROPERTIES TIMEOUT 45 LABELS "redis;quota;multi_process")
    add_modelgate_integration(integration_governance integration_governance.py)
    set_tests_properties(integration_governance PROPERTIES TIMEOUT 180 LABELS "redis;mysql;multi_process")
endif()

option(MODELGATE_REAL_MODEL_TEST "Enable real llama.cpp acceptance (requires local GGUF)" OFF)
if(MODELGATE_REAL_MODEL_TEST AND Python3_Interpreter_FOUND)
    add_modelgate_integration(real_model real_model.py)
    add_modelgate_integration(real_model_tenant real_model_tenant.py)
    set_tests_properties(real_model_tenant PROPERTIES TIMEOUT 300 LABELS "real_model;mysql;redis")
    set_tests_properties(real_model PROPERTIES TIMEOUT 240 LABELS "real_model")
endif()

# Linux/GNU libstdc++ fault injection, consistent with the existing syscall wrappers.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    add_executable(test_startup_failure tests/test_startup_failure.cpp)
    target_link_libraries(test_startup_failure PRIVATE modelgate_core)
    target_link_options(test_startup_failure PRIVATE
        -Wl,--wrap=_ZNSt6thread15_M_start_threadESt10unique_ptrINS_6_StateESt14default_deleteIS1_EEPFvvE
        -Wl,--wrap=_ZN9EventLoop4loopEv -Wl,--wrap=_ZN9EventLoop4stopEv
        -Wl,--wrap=_ZN9EventLoop23drainClosingConnectionsEv
        -Wl,--wrap=timerfd_create -Wl,--wrap=timerfd_settime -Wl,--wrap=epoll_ctl)
    target_compile_options(test_startup_failure PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    foreach(component io persistence work timer_create timer_arm timer_register)
        add_test(NAME startup_failure_${component} COMMAND test_startup_failure ${component})
        set_tests_properties(startup_failure_${component} PROPERTIES TIMEOUT 10)
    endforeach()
endif()

add_executable(test_logger tests/test_logger.cpp)
target_link_libraries(test_logger PRIVATE modelgate_core)
target_compile_options(test_logger PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
add_test(NAME logger COMMAND test_logger)
if(Python3_Interpreter_FOUND)
    add_modelgate_integration(integration_audit_pressure integration_audit_pressure.py)
    set_tests_properties(integration_audit_pressure PROPERTIES TIMEOUT 180 LABELS "redis;mysql;wal;load")
endif()
