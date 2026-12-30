cmake_minimum_required(VERSION 3.24)
project(tcp_file_transfer LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
include(CTest)

find_package(nlohmann_json 3.11 CONFIG QUIET)
if(NOT nlohmann_json_FOUND)
    include(FetchContent)
    FetchContent_Declare(nlohmann_json
        URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
        URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
    )
    FetchContent_MakeAvailable(nlohmann_json)
endif()

# For this project's own code. Configure with -DCMAKE_COMPILE_WARNING_AS_ERROR=ON to enforce them.
add_compile_options(-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)

# Hardening that not every distribution's compiler enables by itself.
include(CheckCXXCompilerFlag)
include(CheckPIESupported)
check_pie_supported()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
add_compile_definitions(_GLIBCXX_ASSERTIONS)
add_compile_options(-fstack-protector-strong)
check_cxx_compiler_flag(-fstack-clash-protection HAS_STACK_CLASH_PROTECTION)
if(HAS_STACK_CLASH_PROTECTION)
    add_compile_options(-fstack-clash-protection)
endif()
# It needs an optimized build. Level 3 needs GCC 12.
set(fortify_level 3)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 12)
    set(fortify_level 2)
endif()
add_compile_options("$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=${fortify_level}>")
add_link_options(-Wl,-z,relro,-z,now)

find_package(OpenSSL 3.0 REQUIRED)
find_package(SQLite3 3.37 REQUIRED)
# CMake 4.3 renamed the target.
if(NOT TARGET SQLite3::SQLite3)
    add_library(SQLite3::SQLite3 ALIAS SQLite::SQLite3)
endif()

add_library(tcli_protocol src/protocol.cpp src/conversation.cpp)
target_compile_features(tcli_protocol PUBLIC cxx_std_20)
target_include_directories(tcli_protocol PUBLIC include)
target_link_libraries(tcli_protocol PRIVATE nlohmann_json::nlohmann_json)

find_package(Threads REQUIRED)

add_library(tcli_sha256 src/sha256.cpp)
target_compile_features(tcli_sha256 PUBLIC cxx_std_20)
target_include_directories(tcli_sha256 PUBLIC include)
target_link_libraries(tcli_sha256 PRIVATE OpenSSL::Crypto)

add_library(tcli_client src/client.cpp)
target_link_libraries(tcli_client PUBLIC tcli_protocol PRIVATE tcli_sha256)

add_library(tcli_store src/store.cpp)
target_link_libraries(tcli_store PUBLIC tcli_protocol tcli_sha256 PRIVATE SQLite3::SQLite3)

add_library(tcli_tls src/tls_transport.cpp)
target_compile_features(tcli_tls PUBLIC cxx_std_20)
target_include_directories(tcli_tls PUBLIC include)
target_link_libraries(tcli_tls PRIVATE OpenSSL::SSL)

add_library(tcli_auth src/auth_store.cpp)
target_compile_features(tcli_auth PUBLIC cxx_std_20)
target_include_directories(tcli_auth PUBLIC include)
target_link_libraries(tcli_auth PRIVATE tcli_sha256 SQLite3::SQLite3)

add_library(tcli_server src/workers.cpp src/window.cpp src/server.cpp src/server_session.cpp src/server_transfer.cpp)
target_link_libraries(tcli_server PUBLIC tcli_store Threads::Threads)

add_executable(tcli apps/tcli.cpp apps/connect.cpp)
target_link_libraries(tcli PRIVATE tcli_client tcli_tls Threads::Threads)
add_executable(tcli-server apps/tcli_server.cpp apps/failure_log.cpp)
target_link_libraries(tcli-server PRIVATE tcli_server tcli_auth tcli_tls)

install(TARGETS tcli tcli-server)

add_executable(tcli-bench EXCLUDE_FROM_ALL tools/tcli_bench.cpp apps/connect.cpp)
target_link_libraries(tcli-bench PRIVATE tcli_client tcli_tls Threads::Threads)

if(BUILD_TESTING)
    foreach(name protocol_tests previous_codec_tests conversation_tests)
        add_executable(${name} tests/${name}.cpp)
        target_link_libraries(${name} PRIVATE tcli_protocol)
        add_test(NAME ${name} COMMAND ${name})
    endforeach()

    add_executable(failure_log_tests tests/failure_log_tests.cpp apps/failure_log.cpp)
    target_compile_features(failure_log_tests PRIVATE cxx_std_20)
    target_link_libraries(failure_log_tests PRIVATE Threads::Threads)
    add_test(NAME failure_log_tests COMMAND failure_log_tests)
    set_tests_properties(failure_log_tests PROPERTIES TIMEOUT 60)

    add_executable(window_tests tests/window_tests.cpp)
    target_link_libraries(window_tests PRIVATE tcli_server)
    add_test(NAME window_tests COMMAND window_tests)

    add_executable(workers_tests tests/workers_tests.cpp)
    target_link_libraries(workers_tests PRIVATE tcli_server)
    add_test(NAME workers_tests COMMAND workers_tests)

    # Plaintext sockets for loopback tests. Never link this into a deployable binary.
    add_library(tcli_test_support tests/support/plain_transport.cpp)
    target_include_directories(tcli_test_support PUBLIC tests/support include)
    target_compile_features(tcli_test_support PUBLIC cxx_std_20)

    add_executable(client_tests tests/client_tests.cpp)
    target_link_libraries(client_tests PRIVATE tcli_client tcli_sha256 tcli_test_support Threads::Threads)
    add_test(NAME client_tests COMMAND client_tests)
    set_tests_properties(client_tests PROPERTIES TIMEOUT 60)

    # The store tests inject faults beneath SQLite, so they link it directly.
    add_executable(store_tests tests/store_tests.cpp)
    target_link_libraries(store_tests PRIVATE tcli_store SQLite3::SQLite3 Threads::Threads ${CMAKE_DL_LIBS})
    add_test(NAME store_tests COMMAND store_tests)
    set_tests_properties(store_tests PROPERTIES TIMEOUT 60)

    add_executable(tls_tests tests/tls_tests.cpp tests/support/certificates.cpp)
    target_include_directories(tls_tests PRIVATE tests/support)
    target_link_libraries(tls_tests PRIVATE tcli_tls tcli_client tcli_sha256 OpenSSL::SSL Threads::Threads)
    # The tests shorten, stall and break the transport's own socket calls, and count its closes.
    target_link_options(tls_tests PRIVATE -Wl,--wrap=send,--wrap=recv,--wrap=close)
    add_test(NAME tls_tests COMMAND tls_tests)
    set_tests_properties(tls_tests PROPERTIES TIMEOUT 60)

    # The client, interrupted at the end of its input.
    add_executable(interrupted_tcli apps/tcli.cpp apps/connect.cpp tests/support/interrupt_at_end.cpp)
    target_link_libraries(interrupted_tcli PRIVATE tcli_client tcli_tls Threads::Threads)
    target_link_options(interrupted_tcli PRIVATE -Wl,--wrap=read)

    # The real client against a scripted server.
    add_executable(program_tests tests/program_tests.cpp tests/support/certificates.cpp)
    target_include_directories(program_tests PRIVATE tests/support)
    target_link_libraries(program_tests PRIVATE tcli_tls tcli_protocol OpenSSL::SSL)
    add_test(NAME program_tests COMMAND program_tests $<TARGET_FILE:tcli>
        $<TARGET_FILE:interrupted_tcli>)
    set_tests_properties(program_tests PROPERTIES TIMEOUT 60)

    add_executable(auth_store_tests tests/auth_store_tests.cpp)
    target_link_libraries(auth_store_tests PRIVATE tcli_auth SQLite3::SQLite3 Threads::Threads)
    add_test(NAME auth_store_tests COMMAND auth_store_tests)
    set_tests_properties(auth_store_tests PROPERTIES TIMEOUT 60)

    # The server on a loopback port, with made-up users. Never link this into a deployable binary.
    add_library(tcli_test_server tests/support/loopback.cpp)
    target_link_libraries(tcli_test_server PUBLIC tcli_server tcli_client tcli_test_support)
    # loopback.cpp can hold these calls of the server.
    target_link_options(tcli_test_server INTERFACE
        -Wl,--wrap=_ZN4tcli5Store4listESt17basic_string_viewIcSt11char_traitsIcEERKNS_4ListE
        -Wl,--wrap=_ZN4tcli5Store12begin_uploadESt17basic_string_viewIcSt11char_traitsIcEERKNS_6UploadE
        -Wl,--wrap=_ZN4tcli5Store4openESt17basic_string_viewIcSt11char_traitsIcEES4_)

    # The server tests inject faults beneath SQLite, so they link it directly.
    add_executable(server_tests tests/server_tests.cpp)
    target_link_libraries(server_tests PRIVATE tcli_test_server SQLite3::SQLite3)
    add_test(NAME server_tests COMMAND server_tests)
    set_tests_properties(server_tests PROPERTIES TIMEOUT 60)

    # The real programs, over TLS. Needs bash and the openssl command.
    add_test(NAME end_to_end COMMAND ${CMAKE_SOURCE_DIR}/tests/end_to_end.sh ${CMAKE_BINARY_DIR})
    set_tests_properties(end_to_end PROPERTIES TIMEOUT 120)

    # These tests hold the store's own reads and writes, and watch, delay and forge what
    # passes between the event loop and its workers. The server itself has no hooks for that.
    add_executable(concurrency_tests tests/concurrency_tests.cpp)
    target_link_libraries(concurrency_tests PRIVATE tcli_test_server)
    target_link_options(concurrency_tests PRIVATE
        -Wl,--wrap=read,--wrap=write
        -Wl,--wrap=_ZN4tcli7Workers6submitENS_5JobIdENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS_4WorkE
        -Wl,--wrap=_ZN4tcli7Workers6cancelENS_5JobIdE
        -Wl,--wrap=_ZN4tcli7Workers16take_completionsB5cxx11Ev)
    add_test(NAME concurrency_tests COMMAND concurrency_tests)
    set_tests_properties(concurrency_tests PROPERTIES TIMEOUT 180)
endif()
