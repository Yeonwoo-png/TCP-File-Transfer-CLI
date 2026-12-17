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

add_library(tcli_protocol src/protocol.cpp)
target_compile_features(tcli_protocol PUBLIC cxx_std_20)
target_include_directories(tcli_protocol PUBLIC include)
target_link_libraries(tcli_protocol PUBLIC nlohmann_json::nlohmann_json)

if(BUILD_TESTING)
    add_executable(protocol_tests tests/protocol_tests.cpp)
    target_link_libraries(protocol_tests PRIVATE tcli_protocol)
    add_test(NAME protocol_tests COMMAND protocol_tests)
endif()
