#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <numeric>
#include <optional>
#include <ratio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "motif/search/opening_stats.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <chesslib/board/board.hpp>
#include <chesslib/board/move_codec.hpp>
#include <chesslib/util/san.hpp>
#include <fmt/base.h>

#include "motif/db/database_manager.hpp"
#include "motif/db/types.hpp"
#include "motif/import/import_pipeline.hpp"
#include "motif/import/logger.hpp"
#include "test_helpers.hpp"

namespace
{

using test_helpers::is_sanitized_build;

struct tmp_dir
{
    std::filesystem::path path;

    explicit tmp_dir(std::string const& suffix)
    {
        auto const base = std::filesystem::temp_directory_path();
        auto const tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path = base / ("motif_opening_stats_test_" + suffix + "_" + std::to_string(tick));
    }

    ~tmp_dir() { std::filesystem::remove_all(path); }

    tmp_dir(tmp_dir const&) = delete;
    auto operator=(tmp_dir const&) -> tmp_dir& = delete;
    tmp_dir(tmp_dir&&) = delete;
    auto operator=(tmp_dir&&) -> tmp_dir& = delete;
};

auto hash_after_sans(std::initializer_list<char const*> sans) -> motif::db::zobrist_hash
{
    auto board = chesslib::board {};
    for (char const* const san : sans) {
        auto move = chesslib::san::from_string(board, san);
        REQUIRE(move.has_value());
        chesslib::move_maker maker {board, *move};
        maker.make();
    }
    return motif::db::zobrist_hash {board.hash()};
}

auto encode_moves(std::initializer_list<char const*> sans) -> std::vector<std::uint16_t>
{
    auto board = chesslib::board {};
    auto moves = std::vector<std::uint16_t> {};
    moves.reserve(sans.size());

    for (char const* const san : sans) {
        auto move = chesslib::san::from_string(board, san);
        REQUIRE(move.has_value());
        moves.push_back(chesslib::codec::encode(*move));
        chesslib::move_maker maker {board, *move};
        maker.make();
    }

    return moves;
}

struct game_spec
{
    std::initializer_list<char const*> sans;
    std::string_view result;
    std::optional<std::int32_t> white_elo;
    std::optional<std::int32_t> black_elo;
    std::optional<std::string> eco;
    std::optional<std::string> opening_name;
};

auto make_game(game_spec const& spec) -> motif::db::game
{
    static auto next_player_index = std::uint32_t {1};
    auto const player_index = next_player_index++;

    auto game = motif::db::game {
        .white = {.name = "White Player " + std::to_string(player_index),
                  .elo = spec.white_elo,
                  .title = std::nullopt,
                  .country = std::nullopt},
        .black = {.name = "Black Player " + std::to_string(player_index),
                  .elo = spec.black_elo,
                  .title = std::nullopt,
                  .country = std::nullopt},
        .event_details = std::nullopt,
        .date = std::nullopt,
        .result = std::string {spec.result},
        .eco = spec.eco,
        .moves = encode_moves(spec.sans),
        .extra_tags = {},
        .provenance = {},
    };

    if (spec.opening_name.has_value()) {
        game.extra_tags.emplace_back("Opening", *spec.opening_name);
    }

    return game;
}

void insert_games_and_rebuild(motif::db::database_manager& manager, std::initializer_list<motif::db::game> games)
{
    for (auto const& game : games) {
        auto inserted = manager.insert_game(game);
        REQUIRE(inserted.has_value());
    }

    auto rebuilt = manager.rebuild_position_postings();
    REQUIRE(rebuilt.has_value());
}

constexpr auto us_per_ms = 1000.0;
constexpr auto perf_sample_hashes = std::size_t {100};
constexpr auto perf_sample_seed = std::uint64_t {42};
constexpr auto perf_p99_limit_us = 500000.0;
constexpr auto white_elo_high = std::int32_t {2500};
constexpr auto black_elo_high = std::int32_t {2400};
constexpr auto white_elo_mid = std::int32_t {2300};
constexpr auto black_elo_other = std::int32_t {2200};
constexpr auto white_elo_low = std::int32_t {2100};
constexpr auto min_elo_all = std::int32_t {1000};
constexpr auto score_tolerance = 0.001;
constexpr auto white_elo_sicilian = std::int32_t {2200};
constexpr auto black_elo_sicilian = std::int32_t {2150};
constexpr auto elo_average_high = 2400.0;
constexpr auto elo_average_other = 2200.0;
constexpr auto elo_average_low = 2100.0;

auto perf_pgn_path() -> std::filesystem::path
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe) -- test-only env override read once
    auto const* const perf_pgn = std::getenv("MOTIF_IMPORT_PERF_PGN");
    if (perf_pgn != nullptr) {
        return std::filesystem::path {perf_pgn};
    }

    auto repo_local = std::filesystem::path {MOTIF_PROJECT_SOURCE_DIR} / "bench" / "data" / "twic-bench.pgn";
    if (std::filesystem::exists(repo_local)) {
        return repo_local;
    }

    repo_local = std::filesystem::path {MOTIF_PROJECT_SOURCE_DIR} / "bench" / "data" / "twic-1m.pgn";
    if (std::filesystem::exists(repo_local)) {
        return repo_local;
    }

    return "/data/chess/1m_games.pgn";
}

struct query_latency_result
{
    std::string variant_name;
    std::size_t num_queries {};
    double total_ms {};
    double p50_us {};
    double p99_us {};
    double min_us {};
    double max_us {};
    std::size_t total_rows_returned {};
};

auto measure_query_latencies(motif::db::database_manager const& manager,
                             std::vector<motif::db::zobrist_hash> const& sample_hashes,
                             std::string_view const variant_name) -> query_latency_result
{
    std::vector<double> latencies_us;
    latencies_us.reserve(sample_hashes.size());

    auto total_rows = std::size_t {};
    for (auto const hash : sample_hashes) {
        auto const start = std::chrono::steady_clock::now();
        auto results = motif::search::opening_stats::query(manager, hash);
        auto const stop = std::chrono::steady_clock::now();

        REQUIRE(results.has_value());

        total_rows += results->continuations.size();
        latencies_us.push_back(std::chrono::duration<double, std::micro>(stop - start).count());
    }

    std::ranges::sort(latencies_us);

    auto const count = latencies_us.size();
    auto total_ms = 0.0;
    for (auto const latency : latencies_us) {
        total_ms += latency;
    }
    total_ms /= us_per_ms;

    auto const p50_idx = std::min(count - 1, static_cast<std::size_t>(static_cast<double>(count) * 0.50));
    auto const p99_idx = std::min(count - 1, static_cast<std::size_t>(static_cast<double>(count) * 0.99));

    return query_latency_result {
        .variant_name = std::string {variant_name},
        .num_queries = count,
        .total_ms = total_ms,
        .p50_us = count > 0 ? latencies_us[p50_idx] : 0.0,
        .p99_us = count > 0 ? latencies_us[p99_idx] : 0.0,
        .min_us = count > 0 ? latencies_us.front() : 0.0,
        .max_us = count > 0 ? latencies_us.back() : 0.0,
        .total_rows_returned = total_rows,
    };
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void run_opening_stats_perf_test()
{
    if (is_sanitized_build) {
        SKIP("performance checks are skipped in sanitize builds");
    }

#ifndef NDEBUG
    SKIP("performance checks run only in release builds");
#endif

    // Perf fixture setup is intentionally end-to-end.
    auto const pgn_file = perf_pgn_path();
    if (!std::filesystem::exists(pgn_file)) {
        SKIP("PGN corpus not available");
    }

    tmp_dir const tdir {"perf"};

    auto manager = motif::db::database_manager::create(tdir.path / "db", "opening-stats-perf");
    REQUIRE(manager.has_value());

    auto init_log = motif::import::initialize_logging({.log_dir = tdir.path / "logs"});
    REQUIRE(init_log.has_value());

    motif::import::import_pipeline pipeline {*manager};
    auto summary = pipeline.run(pgn_file, motif::import::import_config {});
    REQUIRE(summary.has_value());
    REQUIRE(summary->committed > 0);

    auto sample_hashes = test_helpers::sample_zobrist_hashes(*manager, perf_sample_hashes, perf_sample_seed);
    REQUIRE(sample_hashes.has_value());
    REQUIRE_FALSE(sample_hashes->empty());

    auto const result = measure_query_latencies(*manager, *sample_hashes, "opening_stats::query on sorted position store");

    fmt::print("\n=== {} ===\n"
               "  queries:      {}\n"
               "  total:        {} ms\n"
               "  p50:          {} us\n"
               "  p99:          {} us\n"
               "  min:          {} us\n"
               "  max:          {} us\n"
               "  total rows:   {}\n",
               result.variant_name, result.num_queries, result.total_ms,
               result.p50_us, result.p99_us, result.min_us, result.max_us,
               result.total_rows_returned);

    CHECK(result.p99_us < perf_p99_limit_us);

    auto const shutdown_result = motif::import::shutdown_logging();
    REQUIRE(shutdown_result.has_value());
}

}  // namespace

TEST_CASE("opening_stats::query aggregates continuation statistics", "[motif-search][opening_stats]")
{
    tmp_dir const tdir {"aggregate"};

    auto manager = motif::db::database_manager::create(tdir.path, "search-db");
    REQUIRE(manager.has_value());

    insert_games_and_rebuild(*manager,
                             {
                                 make_game({.sans = {"e4", "e5", "Nf3", "Nc6"},
                                            .result = "1-0",
                                            .white_elo = white_elo_high,
                                            .black_elo = black_elo_high,
                                            .eco = std::string {"C40"},
                                            .opening_name = std::string {"King's Knight Opening"}}),
                                 make_game({.sans = {"e4", "e5", "Nf3", "d6"},
                                            .result = "1/2-1/2",
                                            .white_elo = white_elo_mid,
                                            .black_elo = std::nullopt,
                                            .eco = std::string {"C40"},
                                            .opening_name = std::string {"King's Knight Opening"}}),
                                 make_game({.sans = {"e4", "e5", "Nc3", "Nc6"},
                                            .result = "0-1",
                                            .white_elo = std::nullopt,
                                            .black_elo = black_elo_other,
                                            .eco = std::string {"C25"},
                                            .opening_name = std::string {"Vienna Game"}}),
                             });

    auto stats = motif::search::opening_stats::query(*manager, hash_after_sans({"e4", "e5"}));
    REQUIRE(stats.has_value());
    REQUIRE(stats->continuations.size() == 2);

    auto const& first = stats->continuations[0];
    auto const& second = stats->continuations[1];

    CHECK(first.san == "Nf3");
    CHECK(first.frequency == 2);
    CHECK(first.white_wins == 1);
    CHECK(first.draws == 1);
    CHECK(first.black_wins == 0);
    REQUIRE(first.average_white_elo.has_value());
    auto const first_average_white_elo = first.average_white_elo.value_or(0.0);
    CHECK_THAT(first_average_white_elo, Catch::Matchers::WithinRel(elo_average_high));
    REQUIRE(first.average_black_elo.has_value());
    auto const first_average_black_elo = first.average_black_elo.value_or(0.0);
    CHECK_THAT(first_average_black_elo, Catch::Matchers::WithinRel(elo_average_high));
    CHECK(first.eco == std::optional<std::string> {"C40"});
    CHECK(first.opening_name == std::optional<std::string> {"King's Knight Opening"});

    CHECK(second.san == "Nc3");
    CHECK(second.frequency == 1);
    CHECK(second.white_wins == 0);
    CHECK(second.draws == 0);
    CHECK(second.black_wins == 1);
    CHECK_FALSE(second.average_white_elo.has_value());
    REQUIRE(second.average_black_elo.has_value());
    auto const second_average_black_elo = second.average_black_elo.value_or(0.0);
    CHECK_THAT(second_average_black_elo, Catch::Matchers::WithinRel(elo_average_other));
    CHECK(second.eco == std::optional<std::string> {"C25"});
    CHECK(second.opening_name == std::optional<std::string> {"Vienna Game"});
}

TEST_CASE("opening_stats::query uses a matching shallow index and falls back for deep roots", "[motif-search][opening_stats]")
{
    tmp_dir const tdir {"shallow-index-dispatch"};
    auto manager = motif::db::database_manager::create(tdir.path / "db", "shallow-index-dispatch");
    REQUIRE(manager.has_value());
    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3", "Nc6"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"d4", "d5", "c4", "e6"},
                                         .result = "0-1",
                                         .white_elo = white_elo_mid,
                                         .black_elo = black_elo_other,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt})});
    auto const deep_hash = hash_after_sans({"e4", "e5", "Nf3"});
    auto fallback_progress = motif::db::work_progress {};
    auto const fallback = manager->query_unfiltered_opening_stats(deep_hash, &fallback_progress);
    REQUIRE(fallback.has_value());
    auto const snapshot = fallback_progress.snapshot();
    CHECK(snapshot.phase == motif::db::work_phase::counting_positions);
    CHECK(snapshot.total == 1);
    CHECK(snapshot.completed == 1);

    REQUIRE(manager->rebuild_opening_tree_index().has_value());

    auto const shallow_hash = hash_after_sans({});
    auto const shallow = motif::search::opening_stats::query(*manager, shallow_hash);
    REQUIRE(shallow.has_value());
    // Two games diverge on the first move (e4 vs. d4): two continuations.
    REQUIRE(shallow->continuations.size() == 2);

    auto progress = motif::db::work_progress {};
    auto const deep = motif::search::opening_stats::query(*manager, deep_hash, motif::db::search_filter {}, &progress);
    REQUIRE(deep.has_value());
    // Only the first game reaches this position, with a single continuation.
    REQUIRE(deep->continuations.size() == 1);
    CHECK(deep->continuations.front().san == "Nc6");
    CHECK(progress.snapshot().phase == motif::db::work_phase::finishing);
}

TEST_CASE("opening_stats::query ignores null Elo values in averages", "[motif-search][opening_stats]")
{
    tmp_dir const tdir {"elo"};

    auto manager = motif::db::database_manager::create(tdir.path, "search-db");
    REQUIRE(manager.has_value());

    insert_games_and_rebuild(*manager,
                             {
                                 make_game({.sans = {"d4", "Nf6", "c4"},
                                            .result = "1-0",
                                            .white_elo = white_elo_low,
                                            .black_elo = std::nullopt,
                                            .eco = std::string {"A46"},
                                            .opening_name = std::string {"Queen's Pawn Game"}}),
                                 make_game({.sans = {"d4", "Nf6", "c4"},
                                            .result = "1/2-1/2",
                                            .white_elo = std::nullopt,
                                            .black_elo = std::nullopt,
                                            .eco = std::string {"A46"},
                                            .opening_name = std::string {"Queen's Pawn Game"}}),
                             });

    auto stats = motif::search::opening_stats::query(*manager, hash_after_sans({"d4", "Nf6"}));
    REQUIRE(stats.has_value());
    REQUIRE(stats->continuations.size() == 1);

    auto const& continuation = stats->continuations.front();
    CHECK(continuation.san == "c4");
    REQUIRE(continuation.average_white_elo.has_value());
    auto const continuation_average_white_elo = continuation.average_white_elo.value_or(0.0);
    CHECK_THAT(continuation_average_white_elo, Catch::Matchers::WithinRel(elo_average_low));
    CHECK_FALSE(continuation.average_black_elo.has_value());
}

TEST_CASE("opening_stats::query returns empty statistics for missing positions", "[motif-search][opening_stats]")
{
    tmp_dir const tdir {"missing"};

    auto manager = motif::db::database_manager::create(tdir.path, "search-db");
    REQUIRE(manager.has_value());

    insert_games_and_rebuild(*manager,
                             {
                                 make_game({.sans = {"e4", "c5", "Nf3"},
                                            .result = "1-0",
                                            .white_elo = white_elo_sicilian,
                                            .black_elo = black_elo_sicilian,
                                            .eco = std::string {"B20"},
                                            .opening_name = std::string {"Sicilian Defense"}}),
                             });

    auto stats = motif::search::opening_stats::query(*manager, hash_after_sans({"c4", "e5", "Nc3"}));
    REQUIRE(stats.has_value());
    CHECK(stats->continuations.empty());
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear sequence.
TEST_CASE("opening_stats::query serves a removal immediately and a rebuild answers identically", "[motif-search][opening_stats]")
{
    tmp_dir const tdir {"orphaned-row"};

    auto manager = motif::db::database_manager::create(tdir.path, "search-db");
    REQUIRE(manager.has_value());

    auto removed_game_id = manager->insert_game(make_game({.sans = {"e4", "e5", "Nf3", "Nc6"},
                                                           .result = "1-0",
                                                           .white_elo = white_elo_high,
                                                           .black_elo = black_elo_high,
                                                           .eco = std::string {"C40"},
                                                           .opening_name = std::string {"King's Knight Opening"}}));
    REQUIRE(removed_game_id.has_value());

    auto surviving_game_id = manager->insert_game(make_game({.sans = {"e4", "e5", "Nc3", "Nc6"},
                                                             .result = "0-1",
                                                             .white_elo = white_elo_low,
                                                             .black_elo = black_elo_other,
                                                             .eco = std::string {"C25"},
                                                             .opening_name = std::string {"Vienna Game"}}));
    REQUIRE(surviving_game_id.has_value());

    auto rebuilt = manager->rebuild_position_postings();
    REQUIRE(rebuilt.has_value());

    // remove_game() on covering postings retracts the game incrementally: the very next query is exact, without a rebuild, and no
    // longer sees the removed game.
    auto removed = manager->remove_game(*removed_game_id);
    REQUIRE(removed.has_value());

    // NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear check.
    auto const check_only_surviving_game = [&]() -> void
    {
        auto stats = motif::search::opening_stats::query(*manager, hash_after_sans({"e4", "e5"}));
        REQUIRE(stats.has_value());
        CHECK(stats->total_games == 1);
        REQUIRE(stats->continuations.size() == 1);

        auto const& continuation = stats->continuations.front();
        CHECK(continuation.san == "Nc3");
        CHECK(continuation.frequency == 1);
        CHECK(continuation.white_wins == 0);
        CHECK(continuation.draws == 0);
        CHECK(continuation.black_wins == 1);
        CHECK(continuation.eco == std::optional<std::string> {"C25"});
        CHECK(continuation.opening_name == std::optional<std::string> {"Vienna Game"});
    };
    check_only_surviving_game();

    REQUIRE(manager->rebuild_position_postings().has_value());
    check_only_surviving_game();
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("opening_stats::query from starting position on real corpus", "[performance][motif-search][opening_stats]")
{
    if (is_sanitized_build) {
        SKIP("performance checks are skipped in sanitize builds");
    }

#ifndef NDEBUG
    SKIP("performance checks run only in release builds");
#endif

    auto const pgn_file = perf_pgn_path();
    if (!std::filesystem::exists(pgn_file)) {
        SKIP("PGN corpus not available");
    }

    tmp_dir const tdir {"startpos"};

    auto manager = motif::db::database_manager::create(tdir.path / "db", "opening-stats-startpos");
    REQUIRE(manager.has_value());

    auto init_log = motif::import::initialize_logging({.log_dir = tdir.path / "logs"});
    REQUIRE(init_log.has_value());

    motif::import::import_pipeline pipeline {*manager};
    auto summary = pipeline.run(pgn_file, motif::import::import_config {});
    REQUIRE(summary.has_value());
    REQUIRE(summary->committed > 0);

    constexpr auto startpos_elapsed_limit_ms = 200.0;

    auto const start_hash = motif::db::zobrist_hash {chesslib::board {}.hash()};
    auto const query_start = std::chrono::steady_clock::now();
    auto stats_res = motif::search::opening_stats::query(*manager, start_hash);
    auto const elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - query_start).count();

    REQUIRE(stats_res.has_value());
    CHECK(stats_res->total_games > 0);
    CHECK(stats_res->continuations.size() >= 4);

    auto const& top = stats_res->continuations.front();
    CHECK((top.san == "e4" || top.san == "d4"));

    fmt::print("\n=== opening_stats::query from starting position ===\n"
               "  corpus:       {}\n"
               "  committed:    {} games\n"
               "  total_games:  {}\n"
               "  continuations:{}\n"
               "  top move:     {} ({} games)\n"
               "  elapsed:      {} ms\n",
               pgn_file.filename().string(), summary->committed, stats_res->total_games,
               stats_res->continuations.size(), top.san, top.frequency, elapsed_ms);

    CHECK(elapsed_ms < startpos_elapsed_limit_ms);

    auto const shutdown_result = motif::import::shutdown_logging();
    REQUIRE(shutdown_result.has_value());
}

TEST_CASE("opening_stats::query performance on sorted position store", "[performance][motif-search][opening_stats]")
{
    run_opening_stats_perf_test();
}

TEST_CASE("opening_stats::query total_games counts unique game ids", "[motif-search][opening_stats]")
{
    tmp_dir const tdir {"total_games_unique"};

    auto manager = motif::db::database_manager::create(tdir.path, "total-games-db");
    REQUIRE(manager.has_value());

    auto const start_hash = motif::db::zobrist_hash {chesslib::board {}.hash()};

    insert_games_and_rebuild(*manager,
                             {
                                 make_game({.sans = {"e4", "e5", "Nf3"},
                                            .result = "1-0",
                                            .white_elo = white_elo_high,
                                            .black_elo = black_elo_high,
                                            .eco = std::string {"C40"},
                                            .opening_name = std::string {"King's Knight Opening"}}),
                                 make_game({.sans = {"e4", "c5", "Nf3"},
                                            .result = "0-1",
                                            .white_elo = white_elo_mid,
                                            .black_elo = std::nullopt,
                                            .eco = std::string {"B20"},
                                            .opening_name = std::string {"Sicilian Defense"}}),
                                 make_game({.sans = {"e4", "e5"},
                                            .result = "1/2-1/2",
                                            .white_elo = std::nullopt,
                                            .black_elo = black_elo_other,
                                            .eco = std::string {"C40"},
                                            .opening_name = std::string {"King's Knight Opening"}}),
                             });

    auto stats = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE(stats.has_value());

    auto const game_count = manager->store().count_games();
    REQUIRE(game_count.has_value());
    CHECK(std::cmp_equal(stats->total_games, *game_count));

    CHECK(stats->continuations.size() == 1);
    auto const& e4_cont = stats->continuations.front();
    CHECK(e4_cont.san == "e4");
    CHECK(e4_cont.frequency == 3);
}

TEST_CASE("opening_stats::query total_games excludes duplicate position rows", "[motif-search][opening_stats]")
{
    tmp_dir const tdir {"total_games_dedup"};

    auto manager = motif::db::database_manager::create(tdir.path, "dedup-db");
    REQUIRE(manager.has_value());

    auto const start_hash = motif::db::zobrist_hash {chesslib::board {}.hash()};

    insert_games_and_rebuild(*manager,
                             {
                                 make_game({.sans = {"e4", "e5"},
                                            .result = "1-0",
                                            .white_elo = white_elo_high,
                                            .black_elo = black_elo_high,
                                            .eco = {},
                                            .opening_name = {}}),
                             });

    auto stats_before = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE(stats_before.has_value());
    CHECK(stats_before->total_games == 1);

    auto summary_before = manager->position_summary(start_hash);
    REQUIRE(summary_before.has_value());
    REQUIRE(summary_before->has_value());
    CHECK(summary_before->value_or(motif::db::position_postings_summary {}).distinct_game_count == 1);

    auto const game_id = manager->insert_game(make_game(
        {.sans = {"e4", "d5"}, .result = "0-1", .white_elo = white_elo_mid, .black_elo = black_elo_other, .eco = {}, .opening_name = {}}));
    REQUIRE(game_id.has_value());

    auto rebuilt = manager->rebuild_position_postings();
    REQUIRE(rebuilt.has_value());

    auto stats_after = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE(stats_after.has_value());
    CHECK(stats_after->total_games == 2);

    auto game_count = manager->store().count_games();
    REQUIRE(game_count.has_value());
    CHECK(std::cmp_equal(stats_after->total_games, *game_count));
}

TEST_CASE("a removal retracts the game's position rows immediately and total_games stays consistent", "[motif-db][position_postings]")
{
    tmp_dir const tdir {"delete_consistency"};

    auto manager = motif::db::database_manager::create(tdir.path, "del-db");
    REQUIRE(manager.has_value());

    auto const start_hash = motif::db::zobrist_hash {chesslib::board {}.hash()};

    auto game1_id = manager->insert_game(make_game({.sans = {"e4", "e5", "Nf3"},
                                                    .result = "1-0",
                                                    .white_elo = white_elo_high,
                                                    .black_elo = black_elo_high,
                                                    .eco = {},
                                                    .opening_name = {}}));
    REQUIRE(game1_id.has_value());

    auto game2_id = manager->insert_game(make_game({.sans = {"e4", "c5", "Nf3"},
                                                    .result = "0-1",
                                                    .white_elo = white_elo_mid,
                                                    .black_elo = std::nullopt,
                                                    .eco = {},
                                                    .opening_name = {}}));
    REQUIRE(game2_id.has_value());

    auto rebuilt = manager->rebuild_position_postings();
    REQUIRE(rebuilt.has_value());

    auto stats_before = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE(stats_before.has_value());
    CHECK(stats_before->total_games == 2);

    auto const delete_res = manager->remove_game(*game1_id);
    REQUIRE(delete_res.has_value());

    // remove_game() retracts the game incrementally: the query answers at once with the remaining game's count, and an explicit rebuild
    // agrees.
    auto stats_immediately_after = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE(stats_immediately_after.has_value());
    CHECK(stats_immediately_after->total_games == 1);
    REQUIRE(stats_immediately_after->continuations.size() == 1);
    CHECK(stats_immediately_after->continuations.front().san == "e4");
    CHECK(stats_immediately_after->continuations.front().frequency == 1);

    REQUIRE(manager->rebuild_position_postings().has_value());
    auto stats_after = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE(stats_after.has_value());
    CHECK(stats_after->total_games == 1);
    CHECK(stats_after->continuations.size() == 1);
    CHECK(stats_after->continuations.front().san == "e4");
    CHECK(stats_after->continuations.front().frequency == 1);
}

TEST_CASE("opening_stats::query counts only the remaining game after a removal, before and after a rebuild",
          "[motif-search][opening_stats]")
{
    tmp_dir const tdir {"orphan_total_games"};

    auto manager = motif::db::database_manager::create(tdir.path, "orphan-total-db");
    REQUIRE(manager.has_value());

    auto const start_hash = motif::db::zobrist_hash {chesslib::board {}.hash()};

    auto game1_id = manager->insert_game(make_game({.sans = {"e4", "e5", "Nf3"},
                                                    .result = "1-0",
                                                    .white_elo = white_elo_high,
                                                    .black_elo = black_elo_high,
                                                    .eco = {},
                                                    .opening_name = {}}));
    REQUIRE(game1_id.has_value());

    auto game2_id = manager->insert_game(make_game(
        {.sans = {"e4", "c5"}, .result = "1/2-1/2", .white_elo = white_elo_mid, .black_elo = std::nullopt, .eco = {}, .opening_name = {}}));
    REQUIRE(game2_id.has_value());

    auto rebuilt = manager->rebuild_position_postings();
    REQUIRE(rebuilt.has_value());

    // Removing game1 retracts it incrementally: the very next query already excludes it, and a rebuild changes nothing.
    auto removed = manager->remove_game(*game1_id);
    REQUIRE(removed.has_value());

    auto immediate = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE(immediate.has_value());
    CHECK(immediate->total_games == 1);
    REQUIRE(immediate->continuations.size() == 1);
    CHECK(immediate->continuations.front().san == "e4");
    CHECK(immediate->continuations.front().frequency == 1);

    REQUIRE(manager->rebuild_position_postings().has_value());

    auto stats = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == 1);
    REQUIRE(stats->continuations.size() == 1);
    auto const& cont = stats->continuations.front();
    CHECK(cont.san == "e4");
    CHECK(cont.frequency == 1);
}

TEST_CASE("opening_stats::query counts terminal positions in total_games", "[motif-search][opening_stats]")
{
    tmp_dir const tdir {"terminal_total_games"};

    auto manager = motif::db::database_manager::create(tdir.path, "terminal-total-db");
    REQUIRE(manager.has_value());

    insert_games_and_rebuild(*manager,
                             {
                                 make_game({.sans = {"e4", "e5"},
                                            .result = "1-0",
                                            .white_elo = white_elo_high,
                                            .black_elo = black_elo_high,
                                            .eco = {},
                                            .opening_name = {}}),
                             });

    auto stats = motif::search::opening_stats::query(*manager, hash_after_sans({"e4", "e5"}));
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == 1);
    CHECK(stats->continuations.empty());
}

TEST_CASE("opening_stats::query counts transpositions in total_games", "[motif-search][opening_stats]")
{
    // 1.Nf3 Nc6 2.Nc3 Nf6 and 1.Nc3 Nf6 2.Nf3 Nc6 are pure knight moves so
    // they produce no en-passant state and reach the identical position at ply 4.
    // The explorer counts all games containing a position regardless of move order,
    // so both games must contribute to total_games.
    tmp_dir const tdir {"transposition_count"};

    auto manager = motif::db::database_manager::create(tdir.path, "transposition-db");
    REQUIRE(manager.has_value());

    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"Nf3", "Nc6", "Nc3", "Nf6", "e4"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = {},
                                         .opening_name = {}}),
                              make_game({.sans = {"Nc3", "Nf6", "Nf3", "Nc6", "e4"},
                                         .result = "0-1",
                                         .white_elo = white_elo_mid,
                                         .black_elo = black_elo_high,
                                         .eco = {},
                                         .opening_name = {}})});

    auto const hash_transposition = hash_after_sans({"Nf3", "Nc6", "Nc3", "Nf6"});
    CHECK(hash_transposition == hash_after_sans({"Nc3", "Nf6", "Nf3", "Nc6"}));

    auto stats = motif::search::opening_stats::query(*manager, hash_transposition);
    REQUIRE(stats.has_value());
    // Both games reach this position — transpositions are intentionally included.
    CHECK(stats->total_games == 2);
    REQUIRE(stats->continuations.size() == 1);
    CHECK(stats->continuations.front().frequency == 2);
}

TEST_CASE("opening_stats::query separates direct frequency from transposition popularity", "[motif-search][opening_stats]")
{
    // Game 1 arrives at the transposition position via 1.Nf3 Nc6 2.Nc3 Nf6 (parent = after Nf3 Nc6 Nc3).
    // Game 2 arrives via 1.Nc3 Nf6 2.Nf3 Nc6 (different parent).
    // Querying from game 1's parent reports the child frequency across both
    // transposed paths while retaining one direct parent-edge occurrence.
    tmp_dir const tdir {"transposition_parent"};

    auto manager = motif::db::database_manager::create(tdir.path, "transposition-parent-db");
    REQUIRE(manager.has_value());

    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"Nf3", "Nc6", "Nc3", "Nf6", "e4"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = {},
                                         .opening_name = {}}),
                              make_game({.sans = {"Nc3", "Nf6", "Nf3", "Nc6", "e4"},
                                         .result = "0-1",
                                         .white_elo = white_elo_mid,
                                         .black_elo = black_elo_high,
                                         .eco = {},
                                         .opening_name = {}})});

    // This is game 1's parent at ply 3 — only game 1 passed through it.
    auto const hash_parent = hash_after_sans({"Nf3", "Nc6", "Nc3"});
    auto const hash_child = hash_after_sans({"Nf3", "Nc6", "Nc3", "Nf6"});

    auto stats = motif::search::opening_stats::query(*manager, hash_parent);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == 1);
    REQUIRE(stats->continuations.size() == 1);

    auto const& cont = stats->continuations.front();
    CHECK(cont.san == "Nf6");
    CHECK(cont.result_hash == hash_child);
    // Child is reached by 2 games (via transposition).
    CHECK(cont.frequency == 2);
    CHECK(cont.direct_frequency == 1);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("rebuild_position_postings makes total_games consistent with game count", "[motif-db][database_manager]")
{
    tmp_dir const tdir {"rebuild_consistency"};

    auto manager = motif::db::database_manager::create(tdir.path, "rebuild-db");
    REQUIRE(manager.has_value());

    auto const start_hash = motif::db::zobrist_hash {chesslib::board {}.hash()};

    constexpr int game_count {5};
    constexpr int base_white_elo {2000};
    constexpr int base_black_elo {1900};
    for (int idx = 0; idx < game_count; ++idx) {
        auto ins = manager->insert_game(make_game({.sans = {"e4", "e5"},
                                                   .result = "1-0",
                                                   .white_elo = base_white_elo + idx,
                                                   .black_elo = base_black_elo + idx,
                                                   .eco = {},
                                                   .opening_name = {}}));
        REQUIRE(ins.has_value());
    }

    auto rebuilt = manager->rebuild_position_postings();
    REQUIRE(rebuilt.has_value());

    auto stats = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == game_count);

    auto count = manager->store().count_games();
    REQUIRE(count.has_value());
    CHECK(std::cmp_equal(stats->total_games, *count));

    auto summary = manager->position_summary(start_hash);
    REQUIRE(summary.has_value());
    REQUIRE(summary->has_value());
    CHECK(std::cmp_equal(stats->total_games, summary->value_or(motif::db::position_postings_summary {}).distinct_game_count));
}

// ─── Filtered opening stats (3b-2) ───────────────────────────────────────────

namespace
{

auto make_game_named(game_spec const& spec, std::string_view white_name, std::string_view black_name) -> motif::db::game
{
    auto game = make_game(spec);
    game.white.name = white_name;
    game.black.name = black_name;
    return game;
}

}  // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("opening_stats::query with empty filter delegates to unfiltered path", "[motif-search][opening_stats][filter]")
{
    tmp_dir const tdir {"filter_empty"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-empty-db");
    REQUIRE(manager.has_value());

    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = std::string {"C40"},
                                         .opening_name = std::string {"King's Knight Opening"}}),
                              make_game({.sans = {"e4", "c5", "Nf3"},
                                         .result = "0-1",
                                         .white_elo = white_elo_mid,
                                         .black_elo = black_elo_other,
                                         .eco = std::string {"B20"},
                                         .opening_name = std::string {"Sicilian Defense"}})});

    auto const start_hash = motif::db::zobrist_hash {chesslib::board {}.hash()};
    auto unfiltered = motif::search::opening_stats::query(*manager, start_hash);
    auto filtered = motif::search::opening_stats::query(*manager, start_hash, motif::db::search_filter {});

    REQUIRE(unfiltered.has_value());
    REQUIRE(filtered.has_value());
    CHECK(unfiltered->total_games == filtered->total_games);
    REQUIRE(unfiltered->continuations.size() == 1);
    REQUIRE(filtered->continuations.size() == unfiltered->continuations.size());

    auto const expected_score = (2450.0 - 2250.0) / (2450.0 + 2250.0);
    CHECK_THAT(unfiltered->continuations.front().elo_weighted_score, Catch::Matchers::WithinAbs(expected_score, score_tolerance));
    CHECK_THAT(filtered->continuations.front().elo_weighted_score, Catch::Matchers::WithinAbs(expected_score, score_tolerance));

    for (std::size_t idx = 0; idx < unfiltered->continuations.size(); ++idx) {
        CHECK(unfiltered->continuations[idx].san == filtered->continuations[idx].san);
        CHECK(unfiltered->continuations[idx].frequency == filtered->continuations[idx].frequency);
        CHECK_THAT(unfiltered->continuations[idx].elo_weighted_score,
                   Catch::Matchers::WithinAbs(filtered->continuations[idx].elo_weighted_score, score_tolerance));
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("opening_stats::query filtered by player_name restricts game set", "[motif-search][opening_stats][filter]")
{
    tmp_dir const tdir {"filter_player"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-player-db");
    REQUIRE(manager.has_value());

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});
    insert_games_and_rebuild(*manager,
                             {make_game_named({.sans = {"e4", "e5", "Nf3"},
                                               .result = "1-0",
                                               .white_elo = white_elo_high,
                                               .black_elo = black_elo_high,
                                               .eco = std::string {"C40"},
                                               .opening_name = std::nullopt},
                                              "Magnus Carlsen",
                                              "Opponent A"),
                              make_game_named({.sans = {"e4", "e5", "Nc3"},
                                               .result = "1/2-1/2",
                                               .white_elo = white_elo_mid,
                                               .black_elo = black_elo_other,
                                               .eco = std::nullopt,
                                               .opening_name = std::nullopt},
                                              "Magnus Carlsen",
                                              "Opponent B"),
                              make_game_named({.sans = {"e4", "e5", "Nf3"},
                                               .result = "0-1",
                                               .white_elo = white_elo_low,
                                               .black_elo = black_elo_other,
                                               .eco = std::nullopt,
                                               .opening_name = std::nullopt},
                                              "Fabiano Caruana",
                                              "Opponent C")});

    motif::db::search_filter filter;
    filter.player_name = "Magnus Carlsen";

    auto stats = motif::search::opening_stats::query(*manager, after_e4e5, filter);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == 2);
    CHECK(stats->continuations.size() == 2);

    auto const it_nf3 = std::ranges::find_if(
        stats->continuations, [](motif::search::opening_stats::continuation const& cont) -> bool { return cont.san == "Nf3"; });
    REQUIRE(it_nf3 != stats->continuations.end());
    CHECK(it_nf3->frequency == 1);
    CHECK(it_nf3->white_wins == 1);
}

TEST_CASE("opening_stats::query filtered by min_elo excludes low-rated games", "[motif-search][opening_stats][filter]")
{
    tmp_dir const tdir {"filter_elo"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-elo-db");
    REQUIRE(manager.has_value());

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});
    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1/2-1/2",
                                         .white_elo = white_elo_low,
                                         .black_elo = white_elo_low,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt})});

    motif::db::search_filter filter;
    filter.min_elo = white_elo_mid;  // 2300 — passes high game, not low

    auto stats = motif::search::opening_stats::query(*manager, after_e4e5, filter);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == 1);
    REQUIRE(stats->continuations.size() == 1);
    CHECK(stats->continuations.front().san == "Nf3");
    CHECK(stats->continuations.front().frequency == 1);
    CHECK(stats->continuations.front().white_wins == 1);
}

TEST_CASE("opening_stats::query filtered by result restricts to matching outcomes", "[motif-search][opening_stats][filter]")
{
    tmp_dir const tdir {"filter_result"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-result-db");
    REQUIRE(manager.has_value());

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});
    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = white_elo_mid,
                                         .black_elo = black_elo_other,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "0-1",
                                         .white_elo = white_elo_low,
                                         .black_elo = black_elo_other,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt})});

    motif::db::search_filter filter;
    filter.result = "1-0";

    auto stats = motif::search::opening_stats::query(*manager, after_e4e5, filter);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == 2);
    REQUIRE(stats->continuations.size() == 1);
    CHECK(stats->continuations.front().frequency == 2);
    CHECK(stats->continuations.front().white_wins == 2);
    CHECK(stats->continuations.front().draws == 0);
    CHECK(stats->continuations.front().black_wins == 0);
}

TEST_CASE("opening_stats::query filtered by eco_prefix restricts to matching openings", "[motif-search][opening_stats][filter]")
{
    tmp_dir const tdir {"filter_eco"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-eco-db");
    REQUIRE(manager.has_value());

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});
    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = std::string {"C40"},
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1/2-1/2",
                                         .white_elo = white_elo_mid,
                                         .black_elo = black_elo_other,
                                         .eco = std::string {"C41"},
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nc3"},
                                         .result = "0-1",
                                         .white_elo = white_elo_low,
                                         .black_elo = black_elo_other,
                                         .eco = std::string {"A46"},
                                         .opening_name = std::nullopt})});

    motif::db::search_filter filter;
    filter.eco_prefix = "C4";

    auto stats = motif::search::opening_stats::query(*manager, after_e4e5, filter);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == 2);
    REQUIRE(stats->continuations.size() == 1);
    CHECK(stats->continuations.front().san == "Nf3");
    CHECK(stats->continuations.front().frequency == 2);
}

TEST_CASE("opening_stats::query combined filters apply AND semantics", "[motif-search][opening_stats][filter]")
{
    tmp_dir const tdir {"filter_combined"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-combined-db");
    REQUIRE(manager.has_value());

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});
    // 4 games: only the first two pass all filters (player=Magnus AND result=1-0)
    insert_games_and_rebuild(*manager,
                             {make_game_named({.sans = {"e4", "e5", "Nf3"},
                                               .result = "1-0",
                                               .white_elo = white_elo_high,
                                               .black_elo = black_elo_high,
                                               .eco = std::nullopt,
                                               .opening_name = std::nullopt},
                                              "Magnus",
                                              "Opp1"),
                              make_game_named({.sans = {"e4", "e5", "Nf3"},
                                               .result = "1-0",
                                               .white_elo = white_elo_mid,
                                               .black_elo = black_elo_other,
                                               .eco = std::nullopt,
                                               .opening_name = std::nullopt},
                                              "Magnus",
                                              "Opp2"),
                              make_game_named({.sans = {"e4", "e5", "Nf3"},
                                               .result = "0-1",  // fails result filter
                                               .white_elo = white_elo_high,
                                               .black_elo = black_elo_high,
                                               .eco = std::nullopt,
                                               .opening_name = std::nullopt},
                                              "Magnus",
                                              "Opp3"),
                              make_game_named({.sans = {"e4", "e5", "Nf3"},
                                               .result = "1-0",  // fails player filter
                                               .white_elo = white_elo_high,
                                               .black_elo = black_elo_high,
                                               .eco = std::nullopt,
                                               .opening_name = std::nullopt},
                                              "Anand",
                                              "Opp4")});

    motif::db::search_filter filter;
    filter.player_name = "Magnus";
    filter.result = "1-0";

    auto stats = motif::search::opening_stats::query(*manager, after_e4e5, filter);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == 2);
    REQUIRE(stats->continuations.size() == 1);
    CHECK(stats->continuations.front().frequency == 2);
    CHECK(stats->continuations.front().white_wins == 2);
}

TEST_CASE("opening_stats::query filter matching zero games returns empty stats without error", "[motif-search][opening_stats][filter]")
{
    tmp_dir const tdir {"filter_zero"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-zero-db");
    REQUIRE(manager.has_value());

    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt})});

    motif::db::search_filter filter;
    filter.result = "0-1";  // no game has this result

    auto stats = motif::search::opening_stats::query(*manager, hash_after_sans({"e4", "e5"}), filter);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == 0);
    CHECK(stats->continuations.empty());
}

TEST_CASE("opening_stats::query elo_weighted_score computed correctly", "[motif-search][opening_stats][filter]")
{
    tmp_dir const tdir {"filter_elo_score"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-elo-score-db");
    REQUIRE(manager.has_value());

    // 3 games from the position after e4 e5, all playing Nf3
    // result: +1 (white wins) at avg_elo=2500, 0 (draw) at avg_elo=2000, -1 (black wins) at avg_elo=1500
    // expected score = (1*2500 + 0*2000 + -1*1500) / (2500+2000+1500) = 1000/6000 ≈ 0.1667
    auto const after_e4e5 = hash_after_sans({"e4", "e5"});
    constexpr auto elo_a = std::int32_t {2500};
    constexpr auto elo_b = std::int32_t {2000};
    constexpr auto elo_c = std::int32_t {1500};
    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3", "Nc6"},
                                         .result = "1-0",
                                         .white_elo = elo_a,
                                         .black_elo = elo_a,
                                         .eco = std::string {"C40"},
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nf3", "d6"},
                                         .result = "1/2-1/2",
                                         .white_elo = elo_b,
                                         .black_elo = elo_b,
                                         .eco = std::string {"C40"},
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nf3", "Nf6"},
                                         .result = "0-1",
                                         .white_elo = elo_c,
                                         .black_elo = elo_c,
                                         .eco = std::string {"C40"},
                                         .opening_name = std::nullopt})});

    motif::db::search_filter filter;
    filter.min_elo = min_elo_all;  // passes all three games

    auto stats = motif::search::opening_stats::query(*manager, after_e4e5, filter);
    REQUIRE(stats.has_value());
    REQUIRE(stats->continuations.size() == 1);

    auto const& cont = stats->continuations.front();
    CHECK(cont.san == "Nf3");
    CHECK(cont.frequency == 3);

    constexpr auto expected_score = 1000.0 / 6000.0;
    CHECK_THAT(cont.elo_weighted_score, Catch::Matchers::WithinAbs(expected_score, score_tolerance));
}

TEST_CASE("opening_stats::query elo_weighted_score excludes games with missing Elo", "[motif-search][opening_stats][filter]")
{
    tmp_dir const tdir {"filter_elo_null"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-elo-null-db");
    REQUIRE(manager.has_value());

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});
    // Game A: 1-0, elo=2500/2500 — contributes to weighted score
    // Game B: 1-0, elo=null/null — counted in frequency but excluded from score
    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = std::string {"C40"},
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = std::nullopt,
                                         .black_elo = std::nullopt,
                                         .eco = std::string {"C40"},
                                         .opening_name = std::nullopt})});

    motif::db::search_filter filter;
    filter.result = "1-0";  // both games match, trigger filtered path

    auto stats = motif::search::opening_stats::query(*manager, after_e4e5, filter);
    REQUIRE(stats.has_value());
    REQUIRE(stats->continuations.size() == 1);

    auto const& cont = stats->continuations.front();
    CHECK(cont.frequency == 2);  // both counted
    // Only game A (elo=2500/2500) contributes: score = 1.0 (white won, avg_elo=2500 / avg_elo=2500)
    CHECK_THAT(cont.elo_weighted_score, Catch::Matchers::WithinAbs(1.0, score_tolerance));
}

TEST_CASE("opening_stats::query continuations sorted by frequency desc then SAN asc", "[motif-search][opening_stats][filter]")
{
    tmp_dir const tdir {"filter_sort"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-sort-db");
    REQUIRE(manager.has_value());

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});
    // 2 games play Nf3, 1 game plays Nc3 — Nf3 should appear first (higher frequency)
    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "0-1",
                                         .white_elo = white_elo_mid,
                                         .black_elo = black_elo_other,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nc3"},
                                         .result = "1/2-1/2",
                                         .white_elo = white_elo_low,
                                         .black_elo = black_elo_other,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt})});

    motif::db::search_filter filter;
    filter.min_elo = min_elo_all;

    auto stats = motif::search::opening_stats::query(*manager, after_e4e5, filter);
    REQUIRE(stats.has_value());
    REQUIRE(stats->continuations.size() == 2);
    CHECK(stats->continuations[0].san == "Nf3");  // freq=2 first
    CHECK(stats->continuations[0].frequency == 2);
    CHECK(stats->continuations[1].san == "Nc3");  // freq=1 second
    CHECK(stats->continuations[1].frequency == 1);
}

TEST_CASE("opening_stats::query filtered with transposition counts only games through parent", "[motif-search][opening_stats][filter]")
{
    // Game 1 reaches child_hash via Nf3 Nc6 Nc3 Nf6; Game 2 reaches child_hash via
    // Nc3 Nf6 Nf3 Nc6 (transposition). Both have "Carlsen" as white.
    // Query from parent_hash (after Nf3 Nc6 Nc3): only game 1 passes through this
    // parent. Filter returns [game1] → total_games=1, frequency=1 (game2 never
    // visits parent_hash so it is excluded from filtered_ids).
    tmp_dir const tdir {"filter_transposition"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-transposition-db");
    REQUIRE(manager.has_value());

    insert_games_and_rebuild(*manager,
                             {make_game_named({.sans = {"Nf3", "Nc6", "Nc3", "Nf6", "e4"},
                                               .result = "1-0",
                                               .white_elo = white_elo_high,
                                               .black_elo = black_elo_high,
                                               .eco = std::nullopt,
                                               .opening_name = std::nullopt},
                                              "Carlsen",
                                              "Opp1"),
                              make_game_named({.sans = {"Nc3", "Nf6", "Nf3", "Nc6", "e4"},
                                               .result = "0-1",
                                               .white_elo = white_elo_mid,
                                               .black_elo = black_elo_high,
                                               .eco = std::nullopt,
                                               .opening_name = std::nullopt},
                                              "Carlsen",
                                              "Opp2")});

    auto const parent_hash = hash_after_sans({"Nf3", "Nc6", "Nc3"});
    auto const child_hash = hash_after_sans({"Nf3", "Nc6", "Nc3", "Nf6"});

    motif::db::search_filter filter;
    filter.player_name = "Carlsen";

    auto stats = motif::search::opening_stats::query(*manager, parent_hash, filter);
    REQUIRE(stats.has_value());
    // Only game 1 passes through this parent position
    CHECK(stats->total_games == 1);
    REQUIRE(stats->continuations.size() == 1);

    auto const& cont = stats->continuations.front();
    CHECK(cont.san == "Nf6");
    CHECK(cont.result_hash == child_hash);
    // Only game1 is in filtered_ids (game2 never passes through parent_hash)
    CHECK(cont.frequency == 1);
    CHECK(cont.direct_frequency == 1);
}

TEST_CASE("opening_stats::query filtered frequency counts allowed games that transpose into the child later",
          "[motif-search][opening_stats][filter]")
{
    // Root P = after Nf3 Nc6. Child X = after Nf3 Nc6 Nc3.
    // alice-direct plays Nc3 from P; alice-detour plays Ng1 from P and only
    // reaches X seven plies in; bob plays Nc3 from P but is filtered out.
    tmp_dir const tdir {"filter_late_transposition"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-late-transposition-db");
    REQUIRE(manager.has_value());

    auto const plain = [](std::initializer_list<char const*> sans) -> game_spec
    {
        return game_spec {.sans = sans,
                          .result = "1-0",
                          .white_elo = white_elo_high,
                          .black_elo = black_elo_high,
                          .eco = std::nullopt,
                          .opening_name = std::nullopt};
    };
    insert_games_and_rebuild(*manager,
                             {make_game_named(plain({"Nf3", "Nc6", "Nc3", "Nf6"}), "Alice", "Opp1"),
                              make_game_named(plain({"Nf3", "Nc6", "Ng1", "Nb8", "Nc3", "Nc6", "Nf3"}), "Alice", "Opp2"),
                              make_game_named(plain({"Nf3", "Nc6", "Nc3"}), "Bob", "Opp3")});

    auto const root = hash_after_sans({"Nf3", "Nc6"});
    auto const via_nc3 = hash_after_sans({"Nf3", "Nc6", "Nc3"});

    motif::db::search_filter filter;
    filter.player_name = "Alice";
    auto stats = motif::search::opening_stats::query(*manager, root, filter);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == 2);
    REQUIRE(stats->continuations.size() == 2);

    auto const nc3 = std::ranges::find(stats->continuations, "Nc3", &motif::search::opening_stats::continuation::san);
    REQUIRE(nc3 != stats->continuations.end());
    CHECK(nc3->result_hash == via_nc3);
    CHECK(nc3->direct_frequency == 1);
    CHECK(nc3->frequency == 2);  // alice-direct and alice-detour, not bob

    auto const ng1 = std::ranges::find(stats->continuations, "Ng1", &motif::search::opening_stats::continuation::san);
    REQUIRE(ng1 != stats->continuations.end());
    CHECK(ng1->direct_frequency == 1);
    CHECK(ng1->frequency == 1);
}

TEST_CASE("opening_stats::query reports counted progress for a filtered query", "[motif-search][opening_stats][filter][progress]")
{
    tmp_dir const tdir {"filter_progress"};
    auto manager = motif::db::database_manager::create(tdir.path, "filter-progress-db");
    REQUIRE(manager.has_value());

    auto const plain = [](std::initializer_list<char const*> sans) -> game_spec
    {
        return game_spec {.sans = sans,
                          .result = "1-0",
                          .white_elo = white_elo_high,
                          .black_elo = black_elo_high,
                          .eco = std::nullopt,
                          .opening_name = std::nullopt};
    };
    insert_games_and_rebuild(*manager,
                             {make_game_named(plain({"Nf3", "Nc6", "Nc3"}), "Alice", "Opp1"),
                              make_game_named(plain({"Nf3", "Nc6", "Ng1"}), "Alice", "Opp2"),
                              make_game_named(plain({"Nf3", "Nc6", "Nc3"}), "Bob", "Opp3")});

    auto const root = hash_after_sans({"Nf3", "Nc6"});
    auto const root_games = manager->position_game_ids(root);
    REQUIRE(root_games.has_value());

    // The final counted phase has processed all three games.
    auto counted = motif::db::work_progress {};
    auto rows = manager->query_filtered_opening_stats(root, *root_games, &counted);
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 2);
    auto const counted_end = counted.snapshot();
    CHECK(counted_end.phase == motif::db::work_phase::counting_positions);
    CHECK(counted_end.total == 3);
    CHECK(counted_end.completed == 3);

    // Through the search entry point the query finishes in the closing phase.
    auto query_progress = motif::db::work_progress {};
    motif::db::search_filter filter;
    filter.player_name = "Alice";
    REQUIRE(motif::search::opening_stats::query(*manager, root, filter, &query_progress).has_value());
    CHECK(query_progress.snapshot().phase == motif::db::work_phase::finishing);

    // An unfiltered query also reports its final phase.
    auto unfiltered = motif::db::work_progress {};
    REQUIRE(motif::search::opening_stats::query(*manager, root, motif::db::search_filter {}, &unfiltered).has_value());
    CHECK(unfiltered.snapshot().phase == motif::db::work_phase::finishing);
}

// ─── Elo distribution (3b-3) ─────────────────────────────────────────────────

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("query_elo_distribution sparse-range produces zero-fill between occupied buckets",
          "[motif-search][opening_stats][elo_distribution]")
{
    tmp_dir const tdir {"elo_dist_sparse"};
    auto manager = motif::db::database_manager::create(tdir.path, "elo-dist-sparse-db");
    REQUIRE(manager.has_value());

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});

    // Two games playing Nf3, Elos far apart — buckets at 1400 and 2400 (width=100).
    // Buckets 1500..2300 must be present with game_count=0.
    constexpr auto elo_low = std::int32_t {1400};
    constexpr auto elo_high = std::int32_t {2400};
    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = elo_low,
                                         .black_elo = elo_low,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "0-1",
                                         .white_elo = elo_high,
                                         .black_elo = elo_high,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt})});

    constexpr auto bucket_width = 100;
    auto dist = motif::search::opening_stats::query_elo_distribution(*manager, after_e4e5, {}, bucket_width);
    REQUIRE(dist.has_value());

    // Buckets span 1400..2400 inclusive at width=100: 11 buckets
    constexpr auto expected_bucket_count = std::size_t {11};
    REQUIRE(dist->size() == expected_bucket_count);

    // All rows belong to the single continuation (Nf3)
    auto const first_move = (*dist)[0].encoded_move;
    for (auto const& row : *dist) {
        CHECK(row.encoded_move == first_move);
    }

    // Endpoints have data, interior is zero-filled
    CHECK((*dist).front().elo_bucket_floor == elo_low);
    CHECK((*dist).front().game_count == 1U);
    CHECK((*dist).back().elo_bucket_floor == elo_high);
    CHECK((*dist).back().game_count == 1U);

    auto const zero_buckets =
        std::ranges::count_if(*dist, [](motif::db::elo_distribution_row const& row) -> bool { return row.game_count == 0; });
    CHECK(zero_buckets == 9);  // 1500..2300 = 9 zero-filled buckets
}

TEST_CASE("query_elo_distribution bucket-sum invariant excludes missing-Elo games", "[motif-search][opening_stats][elo_distribution]")
{
    tmp_dir const tdir {"elo_dist_sum"};
    auto manager = motif::db::database_manager::create(tdir.path, "elo-dist-sum-db");
    REQUIRE(manager.has_value());

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});

    // Game A: has Elo — counted in buckets
    // Game B: missing Elo — excluded from buckets but counted in opening_stats frequency
    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "0-1",
                                         .white_elo = std::nullopt,
                                         .black_elo = std::nullopt,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt})});

    auto dist = motif::search::opening_stats::query_elo_distribution(*manager, after_e4e5, {});
    REQUIRE(dist.has_value());

    auto const total_in_buckets = std::accumulate(dist->begin(),
                                                  dist->end(),
                                                  std::uint32_t {0},
                                                  [](std::uint32_t acc, motif::db::elo_distribution_row const& row) -> std::uint32_t
                                                  { return acc + row.game_count; });

    // Only game A (with Elo) contributes; game B is excluded
    CHECK(total_in_buckets == 1U);

    // Verify frequency from query is 2 (both games), confirming the invariant
    auto stats = motif::search::opening_stats::query(*manager, after_e4e5);
    REQUIRE(stats.has_value());
    REQUIRE(stats->continuations.size() == 1);
    CHECK(stats->continuations.front().frequency == 2U);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("query_elo_distribution multiple-continuation isolation", "[motif-search][opening_stats][elo_distribution]")
{
    tmp_dir const tdir {"elo_dist_multi"};
    auto manager = motif::db::database_manager::create(tdir.path, "elo-dist-multi-db");
    REQUIRE(manager.has_value());

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});

    constexpr auto elo_a = std::int32_t {2000};
    constexpr auto elo_b = std::int32_t {2200};
    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = elo_a,
                                         .black_elo = elo_a,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nc3"},
                                         .result = "0-1",
                                         .white_elo = elo_b,
                                         .black_elo = elo_b,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt})});

    constexpr auto bucket_width = 100;
    auto dist = motif::search::opening_stats::query_elo_distribution(*manager, after_e4e5, {}, bucket_width);
    REQUIRE(dist.has_value());

    // Collect per-move rows
    auto nf3_rows = std::vector<motif::db::elo_distribution_row> {};
    auto nc3_rows = std::vector<motif::db::elo_distribution_row> {};
    for (auto const& row : *dist) {
        if (row.elo_bucket_floor == elo_a) {
            nf3_rows.push_back(row);
        } else if (row.elo_bucket_floor == elo_b) {
            nc3_rows.push_back(row);
        }
    }

    // Each continuation appears in exactly its own bucket, not the other's
    REQUIRE(!nf3_rows.empty());
    REQUIRE(!nc3_rows.empty());
    CHECK(nf3_rows.front().white_wins == 1U);
    CHECK(nf3_rows.front().black_wins == 0U);
    CHECK(nc3_rows.front().black_wins == 1U);
    CHECK(nc3_rows.front().white_wins == 0U);

    // Encoded moves for the two continuations must differ
    CHECK(nf3_rows.front().encoded_move != nc3_rows.front().encoded_move);
}

TEST_CASE("query_elo_distribution filtered cases reflect only matching games", "[motif-search][opening_stats][elo_distribution][filter]")
{
    tmp_dir const tdir {"elo_dist_filter"};
    auto manager = motif::db::database_manager::create(tdir.path, "elo-dist-filter-db");
    REQUIRE(manager.has_value());

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});

    constexpr auto elo_hi = std::int32_t {2500};
    constexpr auto elo_lo = std::int32_t {1500};
    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = elo_hi,
                                         .black_elo = elo_hi,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt}),
                              make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "0-1",
                                         .white_elo = elo_lo,
                                         .black_elo = elo_lo,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt})});

    // Filter out the low-Elo game
    motif::db::search_filter filter;
    filter.min_elo = white_elo_mid;  // 2300 — only elo_hi game passes

    auto dist = motif::search::opening_stats::query_elo_distribution(*manager, after_e4e5, filter);
    REQUIRE(dist.has_value());

    auto const total_in_buckets = std::accumulate(dist->begin(),
                                                  dist->end(),
                                                  std::uint32_t {0},
                                                  [](std::uint32_t acc, motif::db::elo_distribution_row const& row) -> std::uint32_t
                                                  { return acc + row.game_count; });

    CHECK(total_in_buckets == 1U);
    REQUIRE(dist->size() == 1U);
    CHECK((*dist)[0].white_wins == 1U);
    CHECK((*dist)[0].black_wins == 0U);
}

TEST_CASE("query_elo_distribution no-match position returns empty without error", "[motif-search][opening_stats][elo_distribution]")
{
    tmp_dir const tdir {"elo_dist_nomatch"};
    auto manager = motif::db::database_manager::create(tdir.path, "elo-dist-nomatch-db");
    REQUIRE(manager.has_value());

    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "c5"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt})});

    // Query a position not present in the database
    auto dist = motif::search::opening_stats::query_elo_distribution(*manager, hash_after_sans({"d4", "d5", "c4"}), {});
    REQUIRE(dist.has_value());
    CHECK(dist->empty());
}

TEST_CASE("query_elo_distribution alternate bucket width produces expected boundaries", "[motif-search][opening_stats][elo_distribution]")
{
    tmp_dir const tdir {"elo_dist_width50"};
    auto manager = motif::db::database_manager::create(tdir.path, "elo-dist-width50-db");
    REQUIRE(manager.has_value());

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});

    // avg_elo = 2025 → bucket floor with width=50: floor(2025/50)*50 = 40*50 = 2000
    constexpr auto white_e = std::int32_t {2050};
    constexpr auto black_e = std::int32_t {2000};  // avg = 2025
    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = white_e,
                                         .black_elo = black_e,
                                         .eco = std::nullopt,
                                         .opening_name = std::nullopt})});

    constexpr auto bucket_width = 50;
    auto dist = motif::search::opening_stats::query_elo_distribution(*manager, after_e4e5, {}, bucket_width);
    REQUIRE(dist.has_value());
    REQUIRE(dist->size() == 1U);
    CHECK((*dist)[0].elo_bucket_floor == 2000);
    CHECK((*dist)[0].game_count == 1U);
    CHECK((*dist)[0].white_wins == 1U);
}

TEST_CASE("query_elo_distribution rejects zero bucket_width", "[motif-search][opening_stats][elo_distribution]")
{
    tmp_dir const tdir {"elo_dist_zero_width"};
    auto manager = motif::db::database_manager::create(tdir.path, "elo-dist-zero-db");
    REQUIRE(manager.has_value());

    auto dist = motif::search::opening_stats::query_elo_distribution(*manager, hash_after_sans({"e4", "e5"}), {}, 0);
    REQUIRE_FALSE(dist.has_value());
    CHECK(dist.error() == motif::search::error_code::invalid_argument);
}

TEST_CASE("query_elo_distribution rejects negative bucket_width", "[motif-search][opening_stats][elo_distribution]")
{
    constexpr auto negative_bucket_width = -100;
    tmp_dir const tdir {"elo_dist_neg_width"};
    auto manager = motif::db::database_manager::create(tdir.path, "elo-dist-neg-db");
    REQUIRE(manager.has_value());

    auto dist = motif::search::opening_stats::query_elo_distribution(*manager, hash_after_sans({"e4", "e5"}), {}, negative_bucket_width);
    REQUIRE_FALSE(dist.has_value());
    CHECK(dist.error() == motif::search::error_code::invalid_argument);
}

// ─── Unfiltered total_games fast path (postings summary) ────────────────────

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- field-for-field expectation checks require many assertions.
TEST_CASE("opening_stats::query unfiltered total_games and continuations match hand-computed expectations",
          "[motif-search][opening_stats][postings]")
{
    // Three known games: all three reach "e4 e5"; two continue 2.Nf3 (one to
    // Nc6, one to d6) and one continues 2.Nc3 Nc6. Expected totals below are
    // computed by hand from this fixed fixture, independent of any
    // production aggregation path.
    tmp_dir const tdir {"postings_fastpath_equivalence"};
    auto manager = motif::db::database_manager::create(tdir.path, "postings-db");
    REQUIRE(manager.has_value());

    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5", "Nf3", "Nc6"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = std::string {"C40"},
                                         .opening_name = std::string {"King's Knight Opening"}}),
                              make_game({.sans = {"e4", "e5", "Nf3", "d6"},
                                         .result = "1/2-1/2",
                                         .white_elo = white_elo_mid,
                                         .black_elo = std::nullopt,
                                         .eco = std::string {"C40"},
                                         .opening_name = std::string {"King's Knight Opening"}}),
                              make_game({.sans = {"e4", "e5", "Nc3", "Nc6"},
                                         .result = "0-1",
                                         .white_elo = std::nullopt,
                                         .black_elo = black_elo_other,
                                         .eco = std::string {"C25"},
                                         .opening_name = std::string {"Vienna Game"}})});
    REQUIRE(manager->manifest().postings() != nullptr);

    auto const start_hash = motif::db::zobrist_hash {chesslib::board {}.hash()};
    auto const after_e4e5 = hash_after_sans({"e4", "e5"});

    auto const summary = manager->position_summary(after_e4e5);
    REQUIRE(summary.has_value());
    REQUIRE(summary->has_value());
    CHECK(summary->value_or(motif::db::position_postings_summary {}).distinct_game_count == 3U);

    auto const stats = motif::search::opening_stats::query(*manager, after_e4e5);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == 3U);
    REQUIRE(stats->continuations.size() == 2U);

    auto sorted_continuations = stats->continuations;
    std::ranges::sort(sorted_continuations, {}, &motif::search::opening_stats::continuation::san);
    CHECK(sorted_continuations[0].san == "Nc3");
    CHECK(sorted_continuations[0].frequency == 1U);
    CHECK(sorted_continuations[0].direct_frequency == 1U);
    CHECK(sorted_continuations[1].san == "Nf3");
    CHECK(sorted_continuations[1].frequency == 2U);
    CHECK(sorted_continuations[1].direct_frequency == 2U);

    auto const stats_start = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE(stats_start.has_value());
    CHECK(stats_start->total_games == 3U);
    REQUIRE(stats_start->continuations.size() == 1U);
    CHECK(stats_start->continuations.front().san == "e4");
    CHECK(stats_start->continuations.front().frequency == 3U);
}

TEST_CASE("opening_stats::query with valid postings reports zero total_games for an unindexed hash",
          "[motif-search][opening_stats][postings]")
{
    tmp_dir const tdir {"postings_fastpath_absent"};
    auto manager = motif::db::database_manager::create(tdir.path, "postings-absent-db");
    REQUIRE(manager.has_value());

    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "c5", "Nf3"},
                                         .result = "1-0",
                                         .white_elo = white_elo_sicilian,
                                         .black_elo = black_elo_sicilian,
                                         .eco = std::string {"B20"},
                                         .opening_name = std::string {"Sicilian Defense"}})});
    REQUIRE(manager->manifest().postings() != nullptr);

    auto const unindexed_hash = hash_after_sans({"c4", "e5", "Nc3"});
    auto const summary = manager->position_summary(unindexed_hash);
    REQUIRE(summary.has_value());
    CHECK_FALSE(summary->has_value());

    auto stats = motif::search::opening_stats::query(*manager, unindexed_hash);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == 0U);
    CHECK(stats->continuations.empty());
}

namespace
{

// A canonical-only write: one committed writer batch that advances the mutation sequence but publishes nothing, leaving the
// postings stale. insert_game() publishes incrementally and cannot produce that state.
void insert_canonical_only(motif::db::database_manager& manager, motif::db::game const& game)
{
    auto const scope = manager.lock_generation();
    REQUIRE(manager.writer().begin_transaction().has_value());
    REQUIRE(manager.writer().insert(game).has_value());
    REQUIRE(manager.writer().commit_transaction().has_value());
}

}  // namespace

TEST_CASE("opening_stats::query fails closed once postings go stale and recovers after rebuild", "[motif-search][opening_stats][postings]")
{
    // A game lands directly in SQLite without a postings rebuild:
    // position_summary() must report the postings as stale (game-count
    // mismatch), and the unfiltered query must fail closed rather than
    // reporting the now-outdated postings total.
    tmp_dir const tdir {"postings_fastpath_stale"};
    auto manager = motif::db::database_manager::create(tdir.path, "postings-stale-db");
    REQUIRE(manager.has_value());

    auto const start_hash = motif::db::zobrist_hash {chesslib::board {}.hash()};

    insert_games_and_rebuild(*manager,
                             {make_game({.sans = {"e4", "e5"},
                                         .result = "1-0",
                                         .white_elo = white_elo_high,
                                         .black_elo = black_elo_high,
                                         .eco = {},
                                         .opening_name = {}})});
    REQUIRE(manager->manifest().postings() != nullptr);

    auto const stats_before = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE(stats_before.has_value());
    CHECK(stats_before->total_games == 1U);

    insert_canonical_only(*manager,
                          make_game({.sans = {"d4", "d5"},
                                     .result = "0-1",
                                     .white_elo = white_elo_mid,
                                     .black_elo = black_elo_other,
                                     .eco = {},
                                     .opening_name = {}}));

    // SQLite now has 2 games but postings still describe 1 (their old
    // coverage): the summary must be an error, not "hash absent", and the
    // unfiltered query must fail closed rather than reporting the outdated total.
    auto const stale_summary = manager->position_summary(start_hash);
    REQUIRE_FALSE(stale_summary.has_value());
    CHECK(stale_summary.error() == motif::db::error_code::io_failure);

    auto const stats_stale = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE_FALSE(stats_stale.has_value());

    REQUIRE(manager->rebuild_position_postings().has_value());
    auto const stats_after_rebuild = motif::search::opening_stats::query(*manager, start_hash);
    REQUIRE(stats_after_rebuild.has_value());
    CHECK(stats_after_rebuild->total_games == 2U);
}

TEST_CASE("a canonical mutation invalidates same-count postings after replacement", "[motif-search][opening_stats][postings]")
{
    tmp_dir const tdir {"postings_fastpath_same_count"};
    auto manager = motif::db::database_manager::create(tdir.path, "postings-same-count-db");
    REQUIRE(manager.has_value());

    auto const old_hash = hash_after_sans({"e4", "e5"});
    auto const new_hash = hash_after_sans({"d4", "d5"});
    auto const old_game = manager->insert_game(make_game({.sans = {"e4", "e5", "Nf3"},
                                                          .result = "1-0",
                                                          .white_elo = white_elo_high,
                                                          .black_elo = black_elo_high,
                                                          .eco = {},
                                                          .opening_name = {}}));
    REQUIRE(old_game.has_value());
    REQUIRE(manager->rebuild_position_postings().has_value());
    auto const old_summary = manager->position_summary(old_hash);
    REQUIRE(old_summary.has_value());
    REQUIRE(old_summary->has_value());

    // remove_game() on covering postings publishes incrementally, so the postings stay usable and already describe one game fewer. The
    // replacement game below brings the canonical game count back to 1 -- the same count the original postings generation had -- so a
    // count check alone would wrongly consider the now-superseded postings valid. The insert leaves the snapshot's covered sequence
    // behind, so every position query is refused until a rebuild.
    REQUIRE(manager->remove_game(*old_game).has_value());
    CHECK(manager->manifest().postings() != nullptr);
    CHECK(manager->derived_index_status()->postings_usable);
    auto const old_after_removal = motif::search::opening_stats::query(*manager, old_hash);
    REQUIRE(old_after_removal.has_value());
    CHECK(old_after_removal->total_games == 0U);
    insert_canonical_only(*manager,
                          make_game({.sans = {"d4", "d5", "c4"},
                                     .result = "0-1",
                                     .white_elo = white_elo_mid,
                                     .black_elo = black_elo_other,
                                     .eco = {},
                                     .opening_name = {}}));

    auto const old_stats_before_rebuild = motif::search::opening_stats::query(*manager, old_hash);
    REQUIRE_FALSE(old_stats_before_rebuild.has_value());

    REQUIRE(manager->rebuild_position_postings().has_value());

    auto const old_stats = motif::search::opening_stats::query(*manager, old_hash);
    auto const new_stats = motif::search::opening_stats::query(*manager, new_hash);
    REQUIRE(old_stats.has_value());
    REQUIRE(new_stats.has_value());
    CHECK(old_stats->total_games == 0U);
    CHECK(new_stats->total_games == 1U);
    REQUIRE(new_stats->continuations.size() == 1U);
    CHECK(new_stats->continuations.front().san == "c4");
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- scaled fixture setup uses repeated checked inserts.
TEST_CASE("opening_stats::query unfiltered total_games scales with occurrence count via summary, not decode",
          "[motif-search][opening_stats][postings]")
{
    // Many distinct games share one root position and one continuation. This
    // verifies the summary count at a useful scale; the 1M benchmark guards
    // the no-payload-decode performance property.
    tmp_dir const tdir {"postings_fastpath_scale"};
    auto manager = motif::db::database_manager::create(tdir.path, "postings-scale-db");
    REQUIRE(manager.has_value());

    constexpr int game_count {500};
    std::vector<motif::db::game> games;
    games.reserve(game_count);
    for (int index = 0; index < game_count; ++index) {
        auto game = make_game({.sans = {"e4", "e5", "Nf3"},
                               .result = "1-0",
                               .white_elo = white_elo_high,
                               .black_elo = black_elo_high,
                               .eco = {},
                               .opening_name = {}});
        game.extra_tags.emplace_back("Round", std::to_string(index + 1));
        games.push_back(std::move(game));
    }
    for (auto const& game : games) {
        REQUIRE(manager->insert_game(game).has_value());
    }
    REQUIRE(manager->rebuild_position_postings().has_value());
    REQUIRE(manager->manifest().postings() != nullptr);

    auto const after_e4e5 = hash_after_sans({"e4", "e5"});
    auto const summary = manager->position_summary(after_e4e5);
    REQUIRE(summary.has_value());
    REQUIRE(summary->has_value());
    CHECK(summary->value_or(motif::db::position_postings_summary {}).distinct_game_count == static_cast<std::uint32_t>(game_count));

    auto stats = motif::search::opening_stats::query(*manager, after_e4e5);
    REQUIRE(stats.has_value());
    CHECK(stats->total_games == static_cast<std::uint32_t>(game_count));
    REQUIRE(stats->continuations.size() == 1);
    CHECK(stats->continuations.front().frequency == game_count);
}
