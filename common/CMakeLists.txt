cmake_minimum_required(VERSION 3.24)
project(ag_common)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)

set(SOURCE_FILES
        base64.cpp
        cesu8.cpp
        clock.cpp
        coro_exception_handler.cpp
        error.cpp
        file.cpp
        format.cpp
        logger.cpp
        net_utils.cpp
        network_monitor.cpp
        regex.cpp
        rotating_log_to_file.cpp
        route_resolver.cpp
        socket_address.cpp
        system_error.cpp
        time_utils.cpp
        url.cpp
        utils.cpp
)

if (WIN32)
    list(APPEND SOURCE_FILES
            guid_utils.cpp
            wfp_firewall.cpp)
endif ()

# Disable exceptions for all files
if (NOT MSVC)
    add_compile_options(-fno-exceptions)
else()
    add_compile_options(/EHs-c-)
    add_compile_definitions(_HAS_EXCEPTIONS=0)
endif()

add_library(${PROJECT_NAME} STATIC ${SOURCE_FILES})

# Compile coro_exception_handler.cpp with exceptions enabled
if (NOT MSVC)
    set_source_files_properties(coro_exception_handler.cpp PROPERTIES
        COMPILE_OPTIONS "-fexceptions")
else()
    set_source_files_properties(coro_exception_handler.cpp PROPERTIES
        COMPILE_OPTIONS "/EHsc")
endif()

find_package(fmt REQUIRED)
find_package(libevent REQUIRED)
find_package(pcre2 REQUIRED)

target_include_directories(${PROJECT_NAME} PUBLIC include)
target_compile_definitions(${PROJECT_NAME} PUBLIC PCRE2_STATIC=1 PCRE2_CODE_UNIT_WIDTH=8)
target_link_libraries(${PROJECT_NAME} fmt::fmt libevent::libevent pcre2::pcre2)
if(APPLE)
    target_link_libraries(${PROJECT_NAME} "-framework Network")
endif()
if (NOT MSVC)
    target_compile_options(${PROJECT_NAME}  PUBLIC -Wno-format-nonliteral) # for fmt's chrono build
    if (NOT ANDROID)
        target_link_libraries(${PROJECT_NAME} resolv)
    endif()
else ()
    target_compile_definitions(${PROJECT_NAME} PRIVATE
            WIN32_LEAN_AND_MEAN
            NOMINMAX)
    target_link_libraries(${PROJECT_NAME} Iphlpapi.lib Ntdll.lib Ws2_32 Fwpuclnt)
endif()
target_compile_definitions(${PROJECT_NAME}  PUBLIC FMT_EXCEPTIONS=0)

enable_testing()
include(../cmake/add_unit_test.cmake)
include(../cmake/add_compile_fail_test.cmake)
link_libraries(${PROJECT_NAME})
set(TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/test)

add_unit_test(utils_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(logger_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(time_utils_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(cache_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(error_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(cidr_range_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(coro_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(net_utils_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(network_monitor_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(base64_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(rotating_log_to_file_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(regex_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(move_only_function_test ${TEST_DIR} "" TRUE TRUE)
add_unit_test(format_test ${TEST_DIR} "" TRUE TRUE)
if (WIN32)
    add_unit_test(wfp_firewall_test ${TEST_DIR} "" TRUE TRUE)
endif ()

# Invalid format strings are rejected at compile time, so they are tested as builds that must fail.
set(COMPILE_FAIL_DIR ${TEST_DIR}/compile_fail)
add_compile_fail_test(format_extra_arg ${COMPILE_FAIL_DIR}/extra_arg.cpp
        "Number of arguments does not match")
add_compile_fail_test(format_missing_arg ${COMPILE_FAIL_DIR}/missing_arg.cpp
        "argument not found")
add_compile_fail_test(format_invalid_spec ${COMPILE_FAIL_DIR}/invalid_spec.cpp
        "invalid format specifier")
add_compile_fail_test(format_invalid_format_string ${COMPILE_FAIL_DIR}/invalid_format_string.cpp
        "invalid format string")
add_compile_fail_test(format_named_arg ${COMPILE_FAIL_DIR}/named_arg.cpp
        "named arguments are not supported")
