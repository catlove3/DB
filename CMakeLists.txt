cmake_minimum_required(VERSION 3.21)
project(IDBS VERSION 0.1.0 LANGUAGES CXX)

option(IDBS_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
if(IDBS_ENABLE_SANITIZERS AND NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "IDBS_ENABLE_SANITIZERS requires GCC or Clang")
endif()

# Set these per target so third-party dependencies can use their own warnings.
function(idbs_configure_target target)
    target_compile_features(${target} PUBLIC cxx_std_17)
    set_target_properties(${target} PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    if(IDBS_ENABLE_SANITIZERS)
        target_compile_options(${target} PRIVATE
            -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    endif()
endfunction()

add_library(db_common STATIC src/common/cli.cpp src/common/error.cpp)
target_include_directories(db_common PUBLIC "${PROJECT_SOURCE_DIR}/include")
idbs_configure_target(db_common)

add_library(db_storage STATIC
    src/storage/file_manager.cpp
    src/storage/buffer_pool.cpp
)
target_include_directories(db_storage PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(db_storage PUBLIC db_common)
idbs_configure_target(db_storage)

add_library(db_record STATIC src/record/record.cpp)
target_include_directories(db_record PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(db_record PUBLIC db_storage)
idbs_configure_target(db_record)

# Disk B+ tree index library. Catalog and execution integration belong to later stages.
add_library(db_index STATIC src/index/index.cpp)
target_include_directories(db_index PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(db_index PUBLIC db_record)
idbs_configure_target(db_index)

# Vendored nlohmann/json 3.12.0; configure and build never download dependencies.
add_library(nlohmann_json INTERFACE)
add_library(nlohmann_json::nlohmann_json ALIAS nlohmann_json)
target_include_directories(nlohmann_json SYSTEM INTERFACE
    "${PROJECT_SOURCE_DIR}/third_party/nlohmann_json/include"
)

add_library(db_catalog STATIC src/catalog/catalog.cpp)
target_include_directories(db_catalog PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(db_catalog PUBLIC db_index PRIVATE nlohmann_json::nlohmann_json)
idbs_configure_target(db_catalog)

# Computation graph, validation, and optimizer passes. Execution is connected in a later stage.
add_library(db_planner STATIC
    src/planner/planner.cpp
    src/planner/optimizer.cpp
)
target_include_directories(db_planner PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(db_planner PUBLIC db_catalog)
idbs_configure_target(db_planner)

include(cmake/Antlr.cmake)

add_library(db_parser STATIC src/parser/parser.cpp)
target_include_directories(db_parser PUBLIC "${PROJECT_SOURCE_DIR}/include")
# parser.h exposes generated ANTLR types, so consumers need their include paths.
target_link_libraries(db_parser PUBLIC db_common db_sql_grammar)
idbs_configure_target(db_parser)

add_library(db_execution STATIC
    src/execution/execution.cpp
    src/execution/query.cpp
)
target_include_directories(db_execution PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(db_execution PUBLIC db_parser db_catalog db_planner)
idbs_configure_target(db_execution)

add_executable(mydb src/main.cpp)
target_link_libraries(mydb PRIVATE db_execution)
idbs_configure_target(mydb)

# db_parser exposes the generated grammar through its public headers.
include(CTest)
if(BUILD_TESTING)
    add_executable(unit_index tests/unit/test_index.cpp)
    target_link_libraries(unit_index PRIVATE db_index)
    idbs_configure_target(unit_index)
    add_test(NAME unit_index COMMAND unit_index)
    set_tests_properties(unit_index PROPERTIES TIMEOUT 30)

    add_executable(unit_planner tests/unit/test_planner.cpp)
    target_link_libraries(unit_planner PRIVATE db_planner)
    idbs_configure_target(unit_planner)
    add_test(NAME unit_planner COMMAND unit_planner)
    set_tests_properties(unit_planner PROPERTIES TIMEOUT 30)

    add_executable(unit_formatter tests/unit/test_formatter.cpp)
    target_link_libraries(unit_formatter PRIVATE db_execution)
    idbs_configure_target(unit_formatter)
    add_test(NAME unit_formatter COMMAND unit_formatter)
    set_tests_properties(unit_formatter PROPERTIES TIMEOUT 30)

    add_executable(unit_engine tests/unit/test_engine.cpp)
    target_link_libraries(unit_engine PRIVATE db_execution)
    idbs_configure_target(unit_engine)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(unit_engine PRIVATE IDBS_ENGINE_FAILURE_TESTS)
        target_link_options(unit_engine PRIVATE -Wl,--wrap=pwrite -Wl,--wrap=unlink -Wl,--wrap=close)
    endif()
    add_test(NAME unit_engine COMMAND unit_engine)
    set_tests_properties(unit_engine PROPERTIES TIMEOUT 30)

    add_executable(unit_execution tests/unit/test_execution.cpp)
    target_link_libraries(unit_execution PRIVATE db_execution)
    idbs_configure_target(unit_execution)
    add_test(NAME unit_execution COMMAND unit_execution)
    set_tests_properties(unit_execution PROPERTIES TIMEOUT 30)

    add_executable(unit_statement_ast tests/unit/test_statement_ast.cpp)
    target_link_libraries(unit_statement_ast PRIVATE db_parser)
    idbs_configure_target(unit_statement_ast)
    add_test(NAME unit_statement_ast COMMAND unit_statement_ast)
    set_tests_properties(unit_statement_ast PROPERTIES TIMEOUT 30)

    add_executable(unit_select_ast tests/unit/test_select_ast.cpp)
    target_link_libraries(unit_select_ast PRIVATE db_parser)
    idbs_configure_target(unit_select_ast)
    add_test(NAME unit_select_ast COMMAND unit_select_ast)
    set_tests_properties(unit_select_ast PROPERTIES TIMEOUT 30)

    add_executable(unit_sql_grammar tests/unit/test_sql_grammar.cpp)
    target_link_libraries(unit_sql_grammar PRIVATE db_sql_grammar)
    idbs_configure_target(unit_sql_grammar)
    add_test(NAME unit_sql_grammar COMMAND unit_sql_grammar)
    set_tests_properties(unit_sql_grammar PROPERTIES TIMEOUT 30)

    add_executable(unit_statement_reader tests/unit/test_statement_reader.cpp)
    target_link_libraries(unit_statement_reader PRIVATE db_parser)
    idbs_configure_target(unit_statement_reader)
    add_test(NAME unit_statement_reader COMMAND unit_statement_reader)
    set_tests_properties(unit_statement_reader PROPERTIES TIMEOUT 30)

    add_executable(unit_file_manager tests/unit/test_file_manager.cpp)
    target_link_libraries(unit_file_manager PRIVATE db_storage)
    idbs_configure_target(unit_file_manager)
    add_test(NAME unit_file_manager COMMAND unit_file_manager)
    set_tests_properties(unit_file_manager PROPERTIES TIMEOUT 30)

    # Linux fault injection wraps calls made by the static storage library.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(unit_storage_failures tests/unit/test_storage_failures.cpp)
        target_link_libraries(unit_storage_failures PRIVATE db_storage)
        idbs_configure_target(unit_storage_failures)
        target_link_options(unit_storage_failures PRIVATE
            -Wl,--wrap=close -Wl,--wrap=pread -Wl,--wrap=pwrite -Wl,--wrap=unlink)
        add_test(NAME unit_storage_failures COMMAND unit_storage_failures)
        set_tests_properties(unit_storage_failures PROPERTIES TIMEOUT 30)
    endif()

    add_executable(unit_buffer_pool tests/unit/test_buffer_pool.cpp)
    target_link_libraries(unit_buffer_pool PRIVATE db_storage)
    idbs_configure_target(unit_buffer_pool)
    add_test(NAME unit_buffer_pool COMMAND unit_buffer_pool)
    set_tests_properties(unit_buffer_pool PROPERTIES TIMEOUT 30)

    add_executable(unit_record_page tests/unit/test_record_page.cpp)
    target_link_libraries(unit_record_page PRIVATE db_record)
    idbs_configure_target(unit_record_page)
    add_test(NAME unit_record_page COMMAND unit_record_page)
    set_tests_properties(unit_record_page PROPERTIES TIMEOUT 30)

    add_executable(unit_record_file tests/unit/test_record_file.cpp)
    target_link_libraries(unit_record_file PRIVATE db_record)
    idbs_configure_target(unit_record_file)
    add_test(NAME unit_record_file COMMAND unit_record_file)
    set_tests_properties(unit_record_file PROPERTIES TIMEOUT 30)

    add_executable(unit_row_codec tests/unit/test_row_codec.cpp)
    target_link_libraries(unit_row_codec PRIVATE db_record)
    idbs_configure_target(unit_row_codec)
    add_test(NAME unit_row_codec COMMAND unit_row_codec)
    set_tests_properties(unit_row_codec PROPERTIES TIMEOUT 30)

    add_executable(unit_catalog tests/unit/test_catalog.cpp)
    target_link_libraries(unit_catalog PRIVATE db_catalog nlohmann_json::nlohmann_json)
    idbs_configure_target(unit_catalog)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(unit_catalog PRIVATE IDBS_CATALOG_FAILURE_TESTS)
        target_link_options(unit_catalog PRIVATE
            -Wl,--wrap=pwrite -Wl,--wrap=close -Wl,--wrap=rename -Wl,--wrap=unlink)
    endif()
    add_test(NAME unit_catalog COMMAND unit_catalog)
    set_tests_properties(unit_catalog PROPERTIES TIMEOUT 30)

    add_executable(catalog_restart_driver tests/integration/test_catalog_restart.cpp)
    target_link_libraries(catalog_restart_driver PRIVATE db_catalog)
    idbs_configure_target(catalog_restart_driver)
    add_test(
        NAME catalog_restart
        COMMAND "${CMAKE_COMMAND}"
                "-DTEST_PROGRAM=$<TARGET_FILE:catalog_restart_driver>"
                "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/catalog-restart"
                -P "${PROJECT_SOURCE_DIR}/tests/integration/test_catalog_restart.cmake"
    )
    set_tests_properties(catalog_restart PROPERTIES TIMEOUT 60)

    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(
            NAME cli_integration
            COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tests/integration/test_cli.py"
                    "$<TARGET_FILE:mydb>"
        )
        set_tests_properties(cli_integration PROPERTIES TIMEOUT 30)
    else()
        message(STATUS "Python3 not found: CLI integration tests are unavailable")
    endif()
endif()
