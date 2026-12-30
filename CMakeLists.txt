cmake_minimum_required(VERSION 3.20)
project(borrow-gpu-for-me VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
include(CTest)
include(FetchContent)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

FetchContent_Declare(httplib
    GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
    GIT_TAG v0.18.7
)
FetchContent_Declare(json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.11.3
)
FetchContent_MakeAvailable(httplib json)

add_library(bgfm_core
    src/types.cpp
    src/util.cpp
    src/client_config.cpp
    src/store.cpp
    src/http.cpp
    src/manager.cpp
    src/node.cpp
    src/runner.cpp
    src/dev_shell.cpp
)
target_include_directories(bgfm_core PUBLIC include)
target_link_libraries(bgfm_core PUBLIC httplib::httplib nlohmann_json::nlohmann_json
    OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
target_compile_definitions(bgfm_core PUBLIC CPPHTTPLIB_OPENSSL_SUPPORT)
target_compile_options(bgfm_core PRIVATE -Wall -Wextra)

add_executable(bgfm-manager src/manager_main.cpp)
target_link_libraries(bgfm-manager PRIVATE bgfm_core)
add_executable(bgfm-node-agent src/node_main.cpp)
target_link_libraries(bgfm-node-agent PRIVATE bgfm_core)
add_executable(bgfm src/cli_main.cpp)
target_link_libraries(bgfm PRIVATE bgfm_core)

install(TARGETS bgfm-manager bgfm-node-agent bgfm)

if(BUILD_TESTING)
    FetchContent_Declare(googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG 52eb8108c5bdec04579160ae17225d66034bd723
    )
    FetchContent_MakeAvailable(googletest)
    add_executable(bgfm-tests
        test/types_test.cpp
        test/client_config_test.cpp
        test/store_test.cpp
        test/runner_test.cpp
        test/integration_test.cpp
    )
    target_link_libraries(bgfm-tests PRIVATE bgfm_core GTest::gtest_main)
    target_compile_options(bgfm-tests PRIVATE -Wall -Wextra)
    add_test(NAME bgfm-tests COMMAND bgfm-tests)
    set_tests_properties(bgfm-tests PROPERTIES TIMEOUT 90)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME bgfm-cli-acceptance
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/acceptance.py
                --build-dir ${CMAKE_BINARY_DIR})
    set_tests_properties(bgfm-cli-acceptance PROPERTIES TIMEOUT 90)
    add_test(NAME bgfm-deployment-tests
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/test/deploy_test.py)
    set_tests_properties(bgfm-deployment-tests PROPERTIES TIMEOUT 30)
endif()
