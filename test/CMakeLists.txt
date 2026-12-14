# Parent project does not export its library targets, so this CMakeLists.txt
# implicitly depends on being added from it, i.e. testing is done only from
# the build tree and is not feasible from an install location

project(motifTests LANGUAGES CXX)

# ---- Dependencies ----

find_package(Catch2 REQUIRED)
include(Catch)

# ---- Tests ----

add_executable(motif_db_test
    source/motif_db/game_store_test.cpp
    source/motif_db/game_writer_test.cpp
    source/motif_db/schema_test.cpp
    source/motif_db/manifest_test.cpp
    source/motif_db/database_manager_test.cpp
    source/motif_db/database_publication_test.cpp
    source/motif_db/incremental_insert_test.cpp
    source/motif_db/mutation_sequence_test.cpp
    source/motif_db/position_postings_test.cpp
    source/motif_db/position_postings_replay_test.cpp
    source/motif_db/postings_segment_set_test.cpp
    source/motif_db/opening_tree_index_test.cpp
    source/motif_db/resource_governor_test.cpp
    source/motif_db/opening_tree_raw_test.cpp
    source/motif_db/opening_tree_patch_test.cpp
    source/motif_db/postings_metadata_patch_test.cpp
    source/motif_db/composite_snapshot_test.cpp
    source/motif_db/edit_publication_test.cpp
    source/motif_db/edit_failure_test.cpp
    source/motif_db/removal_publication_test.cpp
)
target_link_libraries(motif_db_test PRIVATE motif_db Catch2::Catch2WithMain)
target_compile_features(motif_db_test PRIVATE cxx_std_23)
catch_discover_tests(motif_db_test)

add_executable(motif_prefix_postings_test
    source/motif_db/position_prefix_postings_test.cpp
)
target_link_libraries(motif_prefix_postings_test PRIVATE motif_db Catch2::Catch2WithMain)
target_compile_features(motif_prefix_postings_test PRIVATE cxx_std_23)
catch_discover_tests(motif_prefix_postings_test)

add_executable(motif_import_test
    source/motif_import/placeholder_test.cpp
    source/motif_import/logger_test.cpp
    source/motif_import/pgn_reader_test.cpp
    source/motif_import/import_worker_test.cpp
    source/motif_import/checkpoint_test.cpp
    source/motif_import/import_pipeline_test.cpp
    source/motif_import/replay_throughput_test.cpp
    source/motif_import/opening_tree_index_perf_test.cpp
)
target_link_libraries(motif_import_test PRIVATE motif_import motif_search Catch2::Catch2WithMain)
target_compile_features(motif_import_test PRIVATE cxx_std_23)
target_include_directories(motif_import_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/source)
target_compile_definitions(
    motif_import_test PRIVATE MOTIF_PROJECT_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)
catch_discover_tests(motif_import_test)

add_executable(motif_search_test
    source/motif_search/position_search_test.cpp
    source/motif_search/opening_stats_test.cpp
    source/motif_search/opening_tree_test.cpp
    source/motif_search/objectives_repro_test.cpp
)
target_link_libraries(motif_search_test PRIVATE motif_search motif_import Catch2::Catch2WithMain)
target_compile_features(motif_search_test PRIVATE cxx_std_23)
target_include_directories(motif_search_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/source)
target_compile_definitions(
    motif_search_test PRIVATE MOTIF_PROJECT_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)
catch_discover_tests(motif_search_test)

add_executable(motif_engine_test
    source/motif_engine/engine_manager_test.cpp
)
target_link_libraries(motif_engine_test PRIVATE motif_engine Catch2::Catch2WithMain)
target_compile_features(motif_engine_test PRIVATE cxx_std_23)
catch_discover_tests(motif_engine_test)

add_executable(motif_http_test
    source/motif_http/http_server_test.cpp
)
target_link_libraries(motif_http_test PRIVATE motif_http motif_import Catch2::Catch2WithMain)
target_compile_features(motif_http_test PRIVATE cxx_std_23)
target_include_directories(motif_http_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/source)
target_compile_definitions(
    motif_http_test PRIVATE MOTIF_PROJECT_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)
catch_discover_tests(motif_http_test)

add_executable(motif_chess_test
    source/motif_chess/chess_test.cpp
)
target_link_libraries(motif_chess_test PRIVATE motif_chess Catch2::Catch2WithMain)
target_compile_features(motif_chess_test PRIVATE cxx_std_23)
catch_discover_tests(motif_chess_test)

# Benchmark suite (scripts/bench_compare.py). Deliberately not registered with
# catch_discover_tests: these scenarios import a PGN corpus and run for
# minutes, so ctest must never pick them up. Run through the script or
# directly, one test case per process (see BENCHMARKS.md).
add_executable(motif_bench_test
    source/motif_bench/bench_import_test.cpp
    source/motif_bench/bench_open_test.cpp
    source/motif_bench/bench_insert_test.cpp
    source/motif_bench/bench_mutate_test.cpp
    source/motif_bench/bench_multi_open_test.cpp
)
target_link_libraries(motif_bench_test PRIVATE motif_search motif_import Catch2::Catch2WithMain)
target_compile_features(motif_bench_test PRIVATE cxx_std_23)
target_include_directories(motif_bench_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/source)
target_compile_definitions(
    motif_bench_test PRIVATE MOTIF_PROJECT_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)


if(motif_ENABLE_SLINT_SPIKE)
    add_executable(motif_slint_spike_presenter_test
        source/motif_slint_spike/game_browser_presenter_test.cpp
    )
    target_link_libraries(motif_slint_spike_presenter_test PRIVATE
        motif_slint_spike_presenter
        Catch2::Catch2WithMain
    )
    target_compile_features(motif_slint_spike_presenter_test PRIVATE cxx_std_23)
    catch_discover_tests(motif_slint_spike_presenter_test)
endif()

if(motif_ENABLE_SLINT_APP)
    add_executable(motif_engine_presenter_test
        source/motif_slint_app/engine_presenter_test.cpp
    )
    target_link_libraries(motif_engine_presenter_test PRIVATE motif_slint_app_service Catch2::Catch2WithMain)
    target_compile_features(motif_engine_presenter_test PRIVATE cxx_std_23)
    catch_discover_tests(motif_engine_presenter_test)

    add_executable(motif_slint_app_service_test
        source/motif_slint_app/board_presenter_test.cpp
        source/motif_slint_app/dock_layout_test.cpp
        source/motif_slint_app/import_service_test.cpp
        source/motif_slint_app/workspace_service_test.cpp
        source/motif_slint_app/game_browser_presenter_test.cpp
        source/motif_slint_app/search_presenter_test.cpp
        source/motif_slint_app/layout_snapshot_test.cpp
    )
    target_link_libraries(motif_slint_app_service_test PRIVATE
        motif_slint_app_service
        Slint::Slint
        Catch2::Catch2WithMain
    )
    target_compile_features(motif_slint_app_service_test PRIVATE cxx_std_23)
    target_include_directories(motif_slint_app_service_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/source
        "$<TARGET_PROPERTY:motif_slint_app,BINARY_DIR>"
    )
    target_sources(motif_slint_app_service_test PRIVATE
        "${CMAKE_BINARY_DIR}/source/motif/slint_app/slint_generated_workspace_1.cpp"
    )
    set_source_files_properties(
        "${CMAKE_BINARY_DIR}/source/motif/slint_app/slint_generated_workspace_1.cpp"
        PROPERTIES SKIP_LINTING ON
    )
    # The layout test includes Slint-generated workspace.h. Exclude only build-tree
    # headers from clang-tidy; handwritten test sources remain fully linted.
    if(CMAKE_CXX_CLANG_TIDY)
        set_property(TARGET motif_slint_app_service_test PROPERTY CXX_CLANG_TIDY
            "${CMAKE_CXX_CLANG_TIDY};--exclude-header-filter=^.*/build/.*"
        )
    endif()
    if(CMAKE_CXX_CPPCHECK)
        set_property(TARGET motif_slint_app_service_test PROPERTY CXX_CPPCHECK
            "${CMAKE_CXX_CPPCHECK};--suppress=unknownMacro:*workspace.h"
        )
    endif()
    add_dependencies(motif_slint_app_service_test motif_slint_app)
    catch_discover_tests(motif_slint_app_service_test PROPERTIES RUN_SERIAL TRUE)
endif()

# ---- End-of-file commands ----

add_folders(Test)
