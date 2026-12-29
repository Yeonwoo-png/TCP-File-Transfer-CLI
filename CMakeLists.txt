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

find_package(OpenSSL 3.0 REQUIRED)

add_library(tcli_protocol src/protocol.cpp src/conversation.cpp)
target_compile_features(tcli_protocol PUBLIC cxx_std_20)
target_include_directories(tcli_protocol PUBLIC include)
target_link_libraries(tcli_protocol PRIVATE nlohmann_json::nlohmann_json)

find_package(Threads REQUIRED)
add_library(tcli_server src/workers.cpp)
target_compile_features(tcli_server PUBLIC cxx_std_20)
target_include_directories(tcli_server PUBLIC include)
target_link_libraries(tcli_server PUBLIC Threads::Threads)

add_library(tcli_sha256 src/sha256.cpp)
target_compile_features(tcli_sha256 PUBLIC cxx_std_20)
target_include_directories(tcli_sha256 PUBLIC include)
target_link_libraries(tcli_sha256 PRIVATE OpenSSL::Crypto)

add_library(tcli_client src/client.cpp)
target_link_libraries(tcli_client PUBLIC tcli_protocol PRIVATE tcli_sha256)

find_package(SQLite3 3.37 REQUIRED)
# CMake 4.3 renamed the imported target.
if(TARGET SQLite3::SQLite3)
    set(tcli_sqlite SQLite3::SQLite3)
else()
    set(tcli_sqlite SQLite::SQLite3)
endif()
add_library(tcli_store src/store.cpp)
target_link_libraries(tcli_store PUBLIC tcli_protocol tcli_sha256 PRIVATE ${tcli_sqlite})

if(BUILD_TESTING)
    foreach(name protocol_tests conversation_tests)
        add_executable(${name} tests/${name}.cpp)
        target_link_libraries(${name} PRIVATE tcli_protocol)
        add_test(NAME ${name} COMMAND ${name})
    endforeach()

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
    target_link_libraries(store_tests PRIVATE tcli_store ${tcli_sqlite} Threads::Threads ${CMAKE_DL_LIBS})
    add_test(NAME store_tests COMMAND store_tests)
    set_tests_properties(store_tests PROPERTIES TIMEOUT 60)
endif()
