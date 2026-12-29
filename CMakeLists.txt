cmake_minimum_required(VERSION 3.22)
project(PrivDex LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# An unset build type compiles at -O0. Default to Release (-O3 -DNDEBUG), so a
# measurement is never taken on unoptimized code by accident.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ---------------------------------------------------------------------------
# External code
# ---------------------------------------------------------------------------
find_package(MPI REQUIRED COMPONENTS CXX)
find_package(OpenSSL REQUIRED)
find_package(Boost REQUIRED COMPONENTS program_options)
find_package(Threads REQUIRED)
find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
find_library(READLINE_LIBRARY NAMES readline)
if(NOT READLINE_LIBRARY)
    message(FATAL_ERROR "readline library not found (Ubuntu package: libreadline-dev)")
endif()

# parsec: MPC primitives, compiled from source.
add_subdirectory(external/parsec)

# DuckDB: static libraries and headers installed by scripts/setup.sh. PrivDex
# uses its SQL parser only.
set(DUCKDB_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/external/duckdb")
if(NOT EXISTS "${DUCKDB_ROOT}/lib/libduckdb_static.a")
    message(FATAL_ERROR
        "${DUCKDB_ROOT}/lib/libduckdb_static.a not found. "
        "Run scripts/setup.sh, which fetches and builds DuckDB.")
endif()
file(GLOB DUCKDB_LIBRARIES "${DUCKDB_ROOT}/lib/*.a")

# nlohmann/json: single header, included as <nlohmann/json.hpp>.
set(JSON_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external")

# ---------------------------------------------------------------------------
# Libraries
# ---------------------------------------------------------------------------
# These warnings apply to PrivDex only: parsec is added above, and all external
# headers are SYSTEM includes. Partial aggregate initialization with defaulted
# tails is idiomatic in the planner, hence -Wno-missing-field-initializers.
add_compile_options(-Wall -Wextra -Wpedantic -Wno-missing-field-initializers)

# privdex_add_library(<name> SOURCES <src/...>... [LIBS <target>...])
function(privdex_add_library name)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS" ${ARGN})
    add_library(${name} STATIC ${ARG_SOURCES})
    target_include_directories(${name} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_include_directories(${name} SYSTEM PUBLIC "${JSON_INCLUDE_DIR}")
    target_link_libraries(${name} PUBLIC ${ARG_LIBS})
endfunction()

privdex_add_library(privdex_catalog
    SOURCES src/catalog/catalog.cpp)

# Laplace sampler and random sources; every DP noise draw goes through here.
privdex_add_library(privdex_dp
    SOURCES
        src/dp/laplace.cpp
        src/dp/rng.cpp
    LIBS OpenSSL::Crypto)

# Snapshot files, schema and index configs, and the private-index builders.
privdex_add_library(privdex_snapshot
    SOURCES
        src/snapshot/manifest.cpp
        src/snapshot/tree_sidecar.cpp
        src/snapshot/snapshot_io.cpp
        src/snapshot/schema_config.cpp
        src/snapshot/index_advisor_config.cpp
        src/snapshot/dp_range_tree_builder.cpp
        src/snapshot/hilbert_builder.cpp
        src/snapshot/special_index_builder.cpp
    LIBS privdex_catalog privdex_dp)

# SQL text to bound query, through DuckDB's parser.
privdex_add_library(privdex_frontend
    SOURCES src/frontend/sql_frontend.cpp
    LIBS -Wl,--start-group ${DUCKDB_LIBRARIES} -Wl,--end-group Threads::Threads dl)
target_include_directories(privdex_frontend SYSTEM PRIVATE "${DUCKDB_ROOT}/include")

privdex_add_library(privdex_planner
    SOURCES
        src/planner/secure_ir.cpp
        src/planner/lowering.cpp
        src/planner/plan_price.cpp
        src/planner/index_probe_dp_range_tree.cpp
        src/planner/index_probe_hilbert.cpp
        src/planner/index_probe_special_index.cpp
    LIBS privdex_catalog privdex_frontend)

privdex_add_library(privdex_query
    SOURCES src/query/sql_pipeline.cpp
    LIBS privdex_catalog privdex_snapshot privdex_frontend privdex_planner)

# Owner-side index advisor: runs on plaintext, prices candidates with the
# planner and spends the selection budget.
privdex_add_library(privdex_advisor_lib
    SOURCES
        src/advisor/advisor_params.cpp
        src/advisor/cost_model.cpp
        src/advisor/candidate_gen.cpp
        src/advisor/parallel_for.cpp
        src/advisor/private_select.cpp
        src/advisor/whatif.cpp
        src/advisor/hypothetical.cpp
        src/advisor/emit_config.cpp
        src/advisor/round_audit.cpp
    LIBS privdex_catalog privdex_dp privdex_snapshot privdex_frontend privdex_planner)

privdex_add_library(privdex_mpc
    SOURCES src/mpc/backend.cpp
    LIBS parsec Threads::Threads)

privdex_add_library(privdex_execution
    SOURCES
        src/execution/operators.cpp
        src/execution/query_executor.cpp
        src/execution/sec_opac.cpp
    LIBS privdex_catalog privdex_mpc)

privdex_add_library(privdex_service
    SOURCES
        src/service/gateway.cpp
        src/service/server.cpp
        src/service/local_server.cpp
        src/service/query_protocol.cpp
    LIBS privdex_catalog privdex_snapshot privdex_query privdex_execution)

# ---------------------------------------------------------------------------
# Programs
# ---------------------------------------------------------------------------
# privdex_add_program(<name> <source> [<library target>...])
function(privdex_add_program name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE ${ARGN})
endfunction()

# Online: the three-rank MPC service and its command-line client.
privdex_add_program(privdex src/apps/privdex_main.cpp privdex_service)
privdex_add_program(privdex_cli src/apps/cli_main.cpp ${READLINE_LIBRARY})
target_include_directories(privdex_cli SYSTEM PRIVATE "${JSON_INCLUDE_DIR}")

# Offline, data owner: secret-shared snapshot, index selection, index build.
privdex_add_program(privdex_mksnapshot tools/snapshot/mksnapshot_main.cpp privdex_snapshot)
privdex_add_program(privdex_advisor tools/advisor/advisor_main.cpp privdex_advisor_lib)
privdex_add_program(privdex_mkindex tools/snapshot/mkindex_main.cpp
    privdex_snapshot privdex_dp)
privdex_add_program(privdex_mkfixture tools/snapshot/mkfixture_main.cpp privdex_snapshot)

# Inspection: lowered plans and scan-planner windows from snapshot metadata,
# without MPC.
privdex_add_program(privdex_plan_dump tools/planner/plan_dump_main.cpp privdex_query)
privdex_add_program(privdex_probe_dump tools/planner/probe_dump_main.cpp privdex_query)

# Calibration: operator times behind the cost model's constants.
privdex_add_program(privdex_cost_model_calibrate
    tools/calibration/cost_model_calibrate_main.cpp privdex_execution)
privdex_add_program(privdex_sort_bench
    tools/calibration/sort_bench_main.cpp privdex_execution)

# ---------------------------------------------------------------------------
# Tests: ctest --test-dir build, or scripts/run_tests.sh
# ---------------------------------------------------------------------------
enable_testing()

# Two tests read data/fixtures/minimal below their base directory. A setup step
# writes it into the build tree, so the tests need nothing else.
set(FIXTURE_DIR "${CMAKE_CURRENT_BINARY_DIR}/data/fixtures/minimal")
add_test(NAME make_fixture COMMAND privdex_mkfixture "--output=${FIXTURE_DIR}")
set_tests_properties(make_fixture PROPERTIES FIXTURES_SETUP minimal_snapshot)

# --bind-to none: concurrent mpirun jobs would otherwise pin their ranks to the
# same cores. The single-copy setting keeps large shared-memory messages working
# where ptrace is restricted, as in most containers.
set(MPI_LAUNCHER "${MPIEXEC_EXECUTABLE}" ${MPIEXEC_NUMPROC_FLAG} 3
    --oversubscribe --bind-to none)
set(TEST_ENVIRONMENT
    "PRIVDEX_BASEDIR=${CMAKE_CURRENT_BINARY_DIR}"
    "OMPI_MCA_btl_vader_single_copy_mechanism=none")

# privdex_run_test(<test> <program> [MPI] [ARGS <arg>...])
# registers one run of a test program; MPI runs use two servers and one client.
function(privdex_run_test test program)
    cmake_parse_arguments(ARG "MPI" "" "ARGS" ${ARGN})
    if(ARG_MPI)
        add_test(NAME ${test}
            COMMAND ${MPI_LAUNCHER} $<TARGET_FILE:${program}> ${ARG_ARGS})
        set_tests_properties(${test} PROPERTIES
            LABELS mpi PROCESSORS 3 FIXTURES_REQUIRED minimal_snapshot)
    else()
        add_test(NAME ${test} COMMAND ${program} ${ARG_ARGS})
        set_tests_properties(${test} PROPERTIES LABELS local)
    endif()
    set_tests_properties(${test} PROPERTIES
        TIMEOUT 600
        ENVIRONMENT "${TEST_ENVIRONMENT}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endfunction()

privdex_add_program(privdex_manifest_test
    tests/snapshot/manifest_test_main.cpp privdex_snapshot)
privdex_add_program(privdex_manifest_index_test
    tests/snapshot/manifest_index_test_main.cpp privdex_snapshot)
privdex_add_program(privdex_index_advisor_config_test
    tests/snapshot/index_advisor_config_test_main.cpp privdex_snapshot)
privdex_add_program(privdex_dp_range_tree_builder_test
    tests/snapshot/dp_range_tree_builder_test_main.cpp privdex_snapshot)
privdex_add_program(privdex_hilbert_builder_test
    tests/snapshot/hilbert_builder_test_main.cpp privdex_snapshot)
privdex_add_program(privdex_special_index_builder_test
    tests/snapshot/special_index_builder_test_main.cpp privdex_snapshot privdex_planner)
privdex_add_program(privdex_dp_laplace_test
    tests/dp/laplace_test_main.cpp privdex_dp Threads::Threads)
privdex_add_program(privdex_dp_rng_mode_test
    tests/dp/rng_mode_test_main.cpp privdex_dp Threads::Threads)
privdex_add_program(privdex_bind_test
    tests/frontend/bind_test_main.cpp privdex_frontend)
privdex_add_program(privdex_ir_test
    tests/planner/ir_test_main.cpp privdex_planner)
privdex_add_program(privdex_lowering_test
    tests/planner/lowering_test_main.cpp privdex_planner)
privdex_add_program(privdex_index_probe_test
    tests/planner/index_probe_test.cpp privdex_planner)
privdex_add_program(privdex_index_probe_hilbert_test
    tests/planner/index_probe_hilbert_test_main.cpp privdex_planner privdex_snapshot)
privdex_add_program(privdex_advisor_test
    tests/advisor/advisor_test_main.cpp privdex_advisor_lib)
privdex_add_program(privdex_bucket_gate_test
    tests/advisor/bucket_gate_test_main.cpp privdex_advisor_lib)
foreach(test IN ITEMS
        manifest_test manifest_index_test index_advisor_config_test
        dp_range_tree_builder_test hilbert_builder_test special_index_builder_test
        dp_laplace_test dp_rng_mode_test
        bind_test ir_test lowering_test index_probe_test index_probe_hilbert_test
        advisor_test bucket_gate_test)
    privdex_run_test(${test} privdex_${test})
endforeach()

privdex_add_program(privdex_smoketest
    tests/mpc/smoketest_main.cpp parsec)
privdex_add_program(privdex_mux_test
    tests/mpc/mux_test_main.cpp privdex_mpc)
privdex_add_program(privdex_operator_test
    tests/execution/operator_test_main.cpp privdex_execution privdex_snapshot)
privdex_add_program(privdex_sec_index_gather_test
    tests/execution/sec_index_gather_test_main.cpp privdex_execution privdex_snapshot)
privdex_add_program(privdex_sec_concat_bool_test
    tests/execution/sec_concat_bool_test_main.cpp privdex_execution)
privdex_add_program(privdex_sec_opac_test
    tests/execution/sec_opac_test_main.cpp privdex_execution)
privdex_add_program(privdex_sec_orq_ops_test
    tests/execution/sec_orq_ops_test_main.cpp privdex_execution)
privdex_add_program(privdex_sec_orq_quicksort_test
    tests/execution/sec_orq_quicksort_test_main.cpp privdex_execution)
privdex_add_program(privdex_sql_path_test
    tests/service/sql_path_test_main.cpp privdex_service)
foreach(test IN ITEMS
        smoketest mux_test operator_test sec_index_gather_test sec_concat_bool_test
        sec_opac_test sec_orq_ops_test sql_path_test)
    privdex_run_test(${test} privdex_${test} MPI)
endforeach()
# The quicksort test refuses to run on the default sort; it covers both ways of
# obtaining the shuffle correlations.
privdex_run_test(sec_orq_quicksort_test privdex_sec_orq_quicksort_test MPI
    ARGS --orq_sort=quicksort)
privdex_run_test(sec_orq_quicksort_dummy_corr_test privdex_sec_orq_quicksort_test MPI
    ARGS --orq_sort=quicksort --shuffle_corr=dummy)

# Python tests: the planner tools' output, and MPC answers against SQLite's for
# every index kind.
foreach(test IN ITEMS plan_dump probe_dump)
    add_test(NAME ${test}_tool_test
        COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/tools/planner/test_${test}.py")
    set_tests_properties(${test}_tool_test PROPERTIES
        LABELS local
        TIMEOUT 600
        ENVIRONMENT "PRIVDEX_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}")
endforeach()
add_test(NAME end_to_end
    COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/end_to_end/run_end_to_end.py"
        --build-dir "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(end_to_end PROPERTIES LABELS mpi PROCESSORS 3 TIMEOUT 900)
