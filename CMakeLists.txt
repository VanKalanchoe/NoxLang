cmake_minimum_required(VERSION 3.25)

project(NoxLang
    VERSION 0.1.0
    DESCRIPTION "NoxLang programming and game scripting language for Noxiouse"
    LANGUAGES CXX
)

# Require C++23 everywhere, no compiler-specific extensions
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export compile_commands.json for clangd / IDE tooling
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(NOX_BUILD_CLI "Build the standalone noxlang CLI tool" ON)
option(NOX_BUILD_TESTS "Build the NoxLang Catch2 test suite" ON)

# Shared compiler warning helper
function(nox_enable_warnings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

# ---------------------------------------------------------------------------
# Core embeddable library: libnox (designed to drop directly into Noxiouse)
# ---------------------------------------------------------------------------
add_library(nox STATIC
    src/diagnostics/source.cpp
    src/lexer/lexer.cpp
    src/parser/parser.cpp
    src/parser/ast_dump.cpp
    src/parser/formatter.cpp
    src/parser/module_loader.cpp
    src/sema/monomorph.cpp
    src/sema/type_checker.cpp
    src/eval/evaluator.cpp
    src/vm/gc.cpp
    src/vm/bytecode.cpp
    src/vm/bytecode_io.cpp
    src/vm/compiler.cpp
    src/vm/vm.cpp
    src/vm/vm_exec.cpp
    src/native/cpp_codegen.cpp
    src/lsp/lsp_server.cpp
    src/dap/debug_session.cpp
    src/dap/dap_server.cpp
)
add_library(nox::nox ALIAS nox)

target_include_directories(nox
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_compile_features(nox PRIVATE cxx_std_23)
target_compile_definitions(nox PRIVATE $<$<BOOL:${MSVC}>:_CRT_SECURE_NO_WARNINGS>)
nox_enable_warnings(nox)

# ---------------------------------------------------------------------------
# Standalone CLI tool: noxlang
# ---------------------------------------------------------------------------
if(NOX_BUILD_CLI)
    add_executable(noxlang
        src/cli/main.cpp
    )
    target_link_libraries(noxlang PRIVATE nox::nox)
    nox_enable_warnings(noxlang)
endif()

# ---------------------------------------------------------------------------
# Automated Test Suite (Catch2 v3 + CTest)
# ---------------------------------------------------------------------------
if(NOX_BUILD_TESTS)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendors/Catch2/CMakeLists.txt")
        set(CATCH2_LOCAL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendors/Catch2")
        add_subdirectory("${CATCH2_LOCAL_DIR}" "${CMAKE_BINARY_DIR}/_deps/catch2-build" EXCLUDE_FROM_ALL)
        list(APPEND CMAKE_MODULE_PATH "${CATCH2_LOCAL_DIR}/extras")
    else()
        include(FetchContent)
        FetchContent_Declare(
            Catch2
            GIT_REPOSITORY https://github.com/catchorg/Catch2.git
            GIT_TAG        v3.7.1
            GIT_SHALLOW    TRUE
        )
        FetchContent_MakeAvailable(Catch2)
        list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
    endif()

    enable_testing()
    include(Catch)

    add_executable(nox_tests
        tests/lexer_tests.cpp
        tests/parser_eval_tests.cpp
        tests/sema_tests.cpp
        tests/vm_gc_hotreload_tests.cpp
        tests/concurrency_host_tests.cpp
        tests/core_lang_tests.cpp
        tests/codegen_tests.cpp
        tests/lsp_tests.cpp
        tests/v02_features_tests.cpp
        tests/tier1_batch1_tests.cpp
        tests/tier1_batch2_tests.cpp
        tests/tier1_batch3_tests.cpp
        tests/tier2_tests.cpp
        tests/tier3_tests.cpp
        tests/group_c_tests.cpp
        tests/tooling_debug_tests.cpp
        tests/qol_tests.cpp
    )
    target_link_libraries(nox_tests PRIVATE nox::nox Catch2::Catch2WithMain)
    target_compile_definitions(nox_tests PRIVATE NOX_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    nox_enable_warnings(nox_tests)

    catch_discover_tests(nox_tests)
endif()
