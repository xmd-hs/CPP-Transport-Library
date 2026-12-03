# 仅依赖网络库的示例
set(CORE_EXAMPLE_TARGETS
    testserver
    bench_alloc
    bench_allocator
    bench_buffer
    bench_eventloop
    test_buffer
    test_pool
    test_receive
    test_sendfile
    bench_download
)

foreach(target ${CORE_EXAMPLE_TARGETS})
    add_executable(${target} ${target}.cc)
    target_link_libraries(${target} muduo_core ${LIBS})
    target_compile_options(${target} PRIVATE -Wall)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
endforeach()

# 云盘传输库 + P2P 示例
set(TRANSPORT_EXAMPLE_TARGETS
    cloud_disk_server
    cloud_disk_client
    cldt_middleware
    test_codec
    test_cpp_compat
    test_coroutine_work
    test_async_socket
    test_tls_budget
    test_disk_io
    test_idle
    test_redis_faults
    p2p_seed
    p2p_leech
)

foreach(target ${TRANSPORT_EXAMPLE_TARGETS})
    add_executable(${target} ${target}.cc)
    target_link_libraries(${target} transport muduo_core ${LIBS})
    target_include_directories(${target} PRIVATE
        ${CMAKE_SOURCE_DIR}/transport/include
        ${CMAKE_SOURCE_DIR}/transport/p2p/include
    )
    target_compile_options(${target} PRIVATE -Wall)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
endforeach()

if(BUILD_TESTING)
    add_test(NAME codec COMMAND test_codec)
    add_test(NAME cpp_compat COMMAND test_cpp_compat)
    add_test(NAME coroutine_work COMMAND test_coroutine_work)
    add_test(NAME async_socket COMMAND test_async_socket)
    add_test(NAME tls_budget COMMAND test_tls_budget)
    add_test(NAME disk_io COMMAND test_disk_io)
    add_test(NAME idle_timeout COMMAND test_idle)
    add_test(NAME sendfile COMMAND test_sendfile)
    add_test(NAME receive COMMAND test_receive)
    add_test(NAME buffer COMMAND test_buffer)
    add_test(NAME pool COMMAND test_pool)
    set_tests_properties(codec disk_io idle_timeout sendfile receive buffer pool PROPERTIES TIMEOUT 10)
    if(TARGET cldt_sdk_sample)
        find_package(Python3 COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME middleware COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/scripts/test_middleware.py
                --server $<TARGET_FILE:cldt_middleware>
                --sdk-sample $<TARGET_FILE:cldt_sdk_sample>)
            set_tests_properties(middleware PROPERTIES TIMEOUT 45)
            add_test(NAME tasks COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/scripts/test_tasks.py
                --server $<TARGET_FILE:cldt_middleware>)
            set_tests_properties(tasks PROPERTIES TIMEOUT 45)
            add_test(NAME control_faults COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/scripts/test_control_faults.py
                --server $<TARGET_FILE:cldt_middleware> --probe $<TARGET_FILE:test_redis_faults>)
            set_tests_properties(control_faults PROPERTIES TIMEOUT 60)
            if(CLDT_SERVER_HAS_OPENSSL)
                add_executable(test_tls_relay test_tls_relay.cc)
                target_link_libraries(test_tls_relay PRIVATE transport muduo_core ${LIBS})
                target_include_directories(test_tls_relay PRIVATE
                    ${CMAKE_SOURCE_DIR}/transport/middleware/include)
                add_test(NAME tls_full_duplex_slow_peer COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/scripts/test_tls_full_duplex.py
                    --probe $<TARGET_FILE:test_tls_relay> --mib 8 --delay-ms 0)
                set_tests_properties(tls_full_duplex_slow_peer PROPERTIES TIMEOUT 90)
                add_test(NAME tls_budget_config COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/scripts/test_tls_budget.py --server $<TARGET_FILE:cldt_middleware>)
                set_tests_properties(tls_budget_config PROPERTIES TIMEOUT 30)
                add_test(NAME tls_reactor COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/scripts/test_tls_reactor.py --server $<TARGET_FILE:cldt_middleware>
                    --sdk-sample $<TARGET_FILE:cldt_sdk_sample>)
                set_tests_properties(tls_reactor PROPERTIES TIMEOUT 90)
            endif()
            add_test(NAME replication COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/scripts/test_replication.py --server $<TARGET_FILE:cldt_middleware>)
            set_tests_properties(replication PROPERTIES TIMEOUT 120)
            if(CLDT_SERVER_HAS_OPENSSL)
                add_test(NAME replication_tls COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/scripts/test_replication.py --server $<TARGET_FILE:cldt_middleware> --tls)
                set_tests_properties(replication_tls PROPERTIES TIMEOUT 150)
            endif()
            add_test(NAME recovery COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/scripts/test_recovery.py
                --server $<TARGET_FILE:cldt_middleware>
                --sdk-sample $<TARGET_FILE:cldt_sdk_sample>
                --output ${CMAKE_CURRENT_BINARY_DIR}/fault-recovery.json)
            set_tests_properties(recovery PROPERTIES TIMEOUT 60)
        endif()
    endif()
endif()
