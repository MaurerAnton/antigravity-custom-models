# SPDX-License-Identifier: AGPL-3.0-only
cmake_minimum_required(VERSION 3.25)
project(antigravity-custom-models
    VERSION 1.0.0
    DESCRIPTION "Modern C++26 OpenAI/Anthropic-compatible custom model gateway and subagent router for Google Antigravity"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(NGHTTP2 REQUIRED IMPORTED_TARGET libnghttp2)

add_library(agycm_core STATIC
    src/json.cpp
    src/crypto_tls.cpp
    src/http_types.cpp
    src/http_client.cpp
    src/config.cpp
    src/signals.cpp
    src/subagent_bridge.cpp
    src/router.cpp
    src/monitor.cpp
    src/translator_openai.cpp
    src/translator_anthropic.cpp
    src/cloudcode.cpp
    src/server.cpp
    src/integrator.cpp
    src/mcp.cpp
)

target_include_directories(agycm_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(agycm_core PUBLIC
    Threads::Threads
    OpenSSL::SSL
    OpenSSL::Crypto
    ZLIB::ZLIB
    PkgConfig::NGHTTP2
)

# GCC 14 places std::print / std::println helpers in libstdc++exp
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS "15.0")
    target_link_libraries(agycm_core PUBLIC stdc++exp)
endif()

target_compile_options(agycm_core PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wno-missing-field-initializers
    -Wshadow
    -Wnon-virtual-dtor
)

add_executable(agy-custom-models src/main.cpp)
target_link_libraries(agy-custom-models PRIVATE agycm_core)
target_compile_options(agy-custom-models PRIVATE -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)

include(CTest)
if(BUILD_TESTING)
    function(agycm_add_test name source)
        add_executable(${name} ${source})
        target_link_libraries(${name} PRIVATE agycm_core)
        target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    agycm_add_test(test_json tests/test_json.cpp)
    agycm_add_test(test_signals tests/test_signals.cpp)
    agycm_add_test(test_router tests/test_router.cpp)
    agycm_add_test(test_monitor tests/test_monitor.cpp)
    agycm_add_test(test_translator tests/test_translator.cpp)
    agycm_add_test(test_cloudcode tests/test_cloudcode.cpp)
    agycm_add_test(test_integration tests/test_integration.cpp)
endif()

install(TARGETS agy-custom-models RUNTIME DESTINATION bin)
