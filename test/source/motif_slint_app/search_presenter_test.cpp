#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "motif/slint_app/search_presenter.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "motif/chess/chess.hpp"
#include "motif/db/database_manager.hpp"
#include "motif/db/types.hpp"
#include "test_helpers.hpp"

namespace
{

constexpr std::size_t heavy_position_game_count {100'000};
constexpr std::size_t performance_sample_count {20};
constexpr auto position_search_limit = std::chrono::milliseconds {100};
constexpr auto opening_stats_limit = std::chrono::milliseconds {500};

void skip_perf_unless_release_build()
{
    if (test_helpers::is_sanitized_build) {
        SKIP("performance checks are skipped in sanitize builds");
    }
#ifndef NDEBUG
    SKIP("performance checks require a Release build");
#endif
}

auto starting_position_hash() -> motif::db::zobrist_hash
{
    return motif::db::zobrist_hash {motif::chess::board {}.hash()};
}

auto make_game(std::vector<std::string> const& sans, std::string result = "1-0") -> motif::db::game
{
    auto board = motif::chess::board {};
    auto moves = std::vector<std::uint16_t> {};
    moves.reserve(sans.size());
    for (auto const& san : sans) {
        auto move = motif::chess::apply_san(board, san);
        REQUIRE(move);
        moves.push_back(*move);
    }

    auto game = motif::db::game {};
    game.white.name = "White Player";
    game.black.name = "Black Player";
    game.result = std::move(result);
    game.event_details = motif::db::event {.name = "Search Open", .site = "Local", .date = "2026.08.26"};
    game.date = "2026.08.26";
    game.eco = "C20";
    game.moves = std::move(moves);
    return game;
}

auto hash_after(std::vector<std::string> const& sans) -> motif::db::zobrist_hash
{
    auto board = motif::chess::board {};
    for (auto const& san : sans) {
        auto move = motif::chess::apply_san(board, san);
        REQUIRE(move);
    }
    return motif::db::zobrist_hash {board.hash()};
}

auto empty_filter() -> motif::db::search_filter
{
    return motif::db::search_filter {};
}

auto result_filter(std::string result) -> motif::db::search_filter
{
    return motif::db::search_filter {
        .player_name = std::nullopt,
        .player_color = motif::db::player_color::either,
        .min_elo = std::nullopt,
        .max_elo = std::nullopt,
        .result = std::move(result),
        .eco_prefix = std::nullopt,
        .position = std::nullopt,
        .offset = 0,
        .limit = motif::db::default_search_limit,
        .sort_column = motif::db::game_sort_column::id,
        .sort_ascending = true,
    };
}

auto load(motif::slint_app::search_presenter& presenter, motif::slint_app::search_query const& query)
    -> motif::slint_app::search_result<bool>
{
    auto page = presenter.execute_query(query);
    if (!page) {
        return presenter.apply_query_error(query.generation, page.error());
    }
    return presenter.apply_query(std::move(*page));
}

// Asserts search() dispatched a real query (not a starting-position cache
// hit) and returns it, matching the pre-cache call sites' expectations.
auto dispatch(motif::slint_app::search_presenter& presenter, motif::db::zobrist_hash const hash, motif::db::search_filter const& filter)
    -> motif::slint_app::search_query
{
    auto query = presenter.search(hash, filter);
    REQUIRE(query.has_value());
    auto& dispatchable = *query;
    REQUIRE(dispatchable.has_value());
    return dispatchable.value();  // NOLINT(bugprone-unchecked-optional-access) -- REQUIRE above establishes the optional value for Catch2.
}

}  // namespace

TEST_CASE("search_presenter: empty database has no matches or continuations", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    CHECK(presenter.state().matches.empty());
    CHECK(presenter.state().continuations.empty());

    auto const query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, query).value_or(false));

    CHECK(presenter.state().matches.empty());
    CHECK(presenter.state().total_matches == 0);
    CHECK(presenter.state().continuations.empty());
    CHECK(presenter.state().total_games == 0);
    CHECK(presenter.state().error_text.empty());
}

TEST_CASE("search_presenter: a position reached by a single game", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4", "e5", "Nf3"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const hash = hash_after({"e4", "e5"});
    auto const query = dispatch(presenter, hash, empty_filter());
    REQUIRE(load(presenter, query).value_or(false));

    REQUIRE(presenter.state().matches.size() == 1);
    CHECK(presenter.state().matches.front().ply == 2);
    CHECK(presenter.state().total_matches == 1);
    REQUIRE(presenter.state().continuations.size() == 1);
    CHECK(presenter.state().continuations.front().san == "Nf3");
    CHECK(presenter.state().total_games == 1);
}

TEST_CASE("search_presenter: transpositions from different move orders count as one position", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    // Pure knight moves so no pawn move or en-passant state can make the
    // transposed orders diverge; both reach the identical position at ply 4.
    REQUIRE(database->insert_game(make_game({"Nf3", "Nc6", "Nc3", "Nf6"})).has_value());
    REQUIRE(database->insert_game(make_game({"Nc3", "Nf6", "Nf3", "Nc6"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const hash = hash_after({"Nf3", "Nc6", "Nc3", "Nf6"});
    REQUIRE(hash == hash_after({"Nc3", "Nf6", "Nf3", "Nc6"}));

    auto const query = dispatch(presenter, hash, empty_filter());
    REQUIRE(load(presenter, query).value_or(false));

    CHECK(presenter.state().matches.size() == 2);
    CHECK(presenter.state().total_matches == 2);
}

TEST_CASE("search_presenter: repeated position within one game keeps the first ply, not the last", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    // Nf3/Ng1 and Nf6/Ng8 shuffle knights out and back, reaching the
    // starting position again at ply 4.
    REQUIRE(database->insert_game(make_game({"Nf3", "Nf6", "Ng1", "Ng8"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, query).value_or(false));

    REQUIRE(presenter.state().matches.size() == 1);
    CHECK(presenter.state().matches.front().ply == 0);
}

TEST_CASE("search_presenter: starting-position search is served from cache while the database is unchanged", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const first_query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, first_query).value_or(false));
    REQUIRE(presenter.state().total_matches == 1);

    auto const cached = presenter.search(starting_position_hash(), empty_filter());
    REQUIRE(cached.has_value());
    CHECK_FALSE(cached->has_value());  // nullopt: served synchronously from cache, nothing to dispatch
    CHECK(presenter.state().total_matches == 1);
}

TEST_CASE("search_presenter: a canonical change makes the cached starting-position page unusable even after a rebuild", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const first_query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, first_query).value_or(false));
    REQUIRE(presenter.state().total_matches == 1);

    // Insert another game and rebuild postings directly on the database,
    // bypassing the presenter. The cached one-game page is stale: search() must
    // dispatch a real query (dispatch() asserts it did) and see both games.
    REQUIRE(database->insert_game(make_game({"d4"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());

    auto const refreshed_query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, refreshed_query).value_or(false));
    CHECK(presenter.state().total_matches == 2);
}

TEST_CASE("search_presenter: a cache hit does not bypass the database coverage gate", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const first_query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, first_query).value_or(false));
    REQUIRE(presenter.state().total_matches == 1);

    // A canonical-only writer batch leaves the postings stale. The presenter
    // must not bypass the coverage gate with its cached page.
    {
        auto const scope = database->lock_generation();
        REQUIRE(database->writer().begin_transaction().has_value());
        REQUIRE(database->writer().insert(make_game({"d4"})).has_value());
        REQUIRE(database->writer().commit_transaction().has_value());
    }
    auto const status = database->derived_index_status();
    REQUIRE(status.has_value());
    REQUIRE_FALSE(status->postings_usable);

    auto const query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, query).value_or(false));  // the error was applied, not a cached page
    CHECK_FALSE(presenter.state().error_text.empty());
    CHECK(presenter.state().matches.empty());
}

TEST_CASE("search_presenter: a non-indexed metadata patch invalidates the cached starting-position page", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    auto const inserted = database->insert_game(make_game({"e4"}));
    REQUIRE(inserted.has_value());
    REQUIRE(database->set_manual_game_provenance(*inserted, std::nullopt, "new").has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const first_query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, first_query).value_or(false));
    REQUIRE(presenter.state().matches.size() == 1);
    REQUIRE(presenter.state().matches.front().game.white == "White Player");

    // A name patch does not advance the mutation sequence, so the postings
    // stay usable -- exactly the case the sequence alone cannot detect.
    auto patch = motif::db::game_patch {};
    patch.white_name = "Renamed Player";
    REQUIRE(database->patch_game_metadata(*inserted, patch).has_value());
    auto const status = database->derived_index_status();
    REQUIRE(status.has_value());
    REQUIRE(status->postings_usable);

    auto const refreshed_query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, refreshed_query).value_or(false));
    REQUIRE(presenter.state().matches.size() == 1);
    CHECK(presenter.state().matches.front().game.white == "Renamed Player");
}

TEST_CASE("search_presenter: a provenance change invalidates the cached starting-position page", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    auto const inserted = database->insert_game(make_game({"e4"}));
    REQUIRE(inserted.has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const first_query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, first_query).value_or(false));

    auto const revision_before = database->data_revision();
    REQUIRE(database->set_manual_game_provenance(*inserted, std::nullopt, "reviewed").has_value());
    CHECK(database->data_revision() > revision_before);

    auto const refreshed_query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, refreshed_query).value_or(false));
    CHECK(presenter.state().matches.size() == 1);
}

TEST_CASE("search_presenter: invalidate_starting_position_cache forces a fresh fetch", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const first_query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, first_query).value_or(false));
    REQUIRE(presenter.state().total_matches == 1);

    REQUIRE(database->insert_game(make_game({"d4"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    presenter.invalidate_starting_position_cache();

    auto const refreshed_query = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, refreshed_query).value_or(false));
    CHECK(presenter.state().total_matches == 2);
}

TEST_CASE("search_presenter: a metadata filter at the starting position bypasses the cache", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4"}, "1-0")).has_value());
    REQUIRE(database->insert_game(make_game({"d4"}, "0-1")).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const unfiltered = dispatch(presenter, starting_position_hash(), empty_filter());
    REQUIRE(load(presenter, unfiltered).value_or(false));
    REQUIRE(presenter.state().total_matches == 2);

    // Must dispatch a real query, not reuse the unfiltered cache entry;
    // dispatch() itself asserts a real (non-cache) query was returned.
    auto const filtered = dispatch(presenter, starting_position_hash(), result_filter("1-0"));
    REQUIRE(load(presenter, filtered).value_or(false));
    REQUIRE(presenter.state().matches.size() == 1);
    CHECK(presenter.state().matches.front().game.result == "1-0");
}

TEST_CASE("search_presenter: a different page at the starting position bypasses the cache", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4"})).has_value());
    REQUIRE(database->insert_game(make_game({"d4"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto first_page_filter = empty_filter();
    first_page_filter.limit = 1;
    auto const first_page = dispatch(presenter, starting_position_hash(), first_page_filter);
    REQUIRE(load(presenter, first_page).value_or(false));
    REQUIRE(presenter.state().matches.size() == 1);
    REQUIRE(presenter.state().total_matches == 2);

    auto second_page_filter = first_page_filter;
    second_page_filter.offset = 1;
    // Must dispatch a real query for the different offset, not the page-0
    // cache entry; dispatch() itself asserts a real (non-cache) query.
    auto const second_page = dispatch(presenter, starting_position_hash(), second_page_filter);
    REQUIRE(load(presenter, second_page).value_or(false));
    REQUIRE(presenter.state().matches.size() == 1);
}

TEST_CASE("search_presenter: filters narrow matches and continuations identically", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4", "e5", "Nf3"}, "1-0")).has_value());
    REQUIRE(database->insert_game(make_game({"e4", "e5", "Bc4"}, "0-1")).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const hash = hash_after({"e4", "e5"});
    auto const query = dispatch(presenter, hash, result_filter("1-0"));
    REQUIRE(load(presenter, query).value_or(false));

    REQUIRE(presenter.state().matches.size() == 1);
    CHECK(presenter.state().matches.front().game.result == "1-0");
    REQUIRE(presenter.state().continuations.size() == 1);
    CHECK(presenter.state().continuations.front().san == "Nf3");
    CHECK(presenter.state().active_filter.result == std::optional<std::string> {"1-0"});
}

TEST_CASE("search_presenter: no matches at an unreached position", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4", "e5"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const unreached = hash_after({"d4", "d5", "c4"});
    auto const query = dispatch(presenter, unreached, empty_filter());
    REQUIRE(load(presenter, query).value_or(false));

    CHECK(presenter.state().matches.empty());
    CHECK(presenter.state().total_matches == 0);
    CHECK(presenter.state().continuations.empty());
}

TEST_CASE("search_presenter: a newer query supersedes an older in-flight one", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4", "e5"})).has_value());
    REQUIRE(database->insert_game(make_game({"d4", "d5"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const stale_query = dispatch(presenter, hash_after({"e4"}), empty_filter());
    auto stale_page = presenter.execute_query(stale_query);
    REQUIRE(stale_page.has_value());

    auto const current_query = dispatch(presenter, hash_after({"d4"}), empty_filter());
    REQUIRE(load(presenter, current_query).value_or(false));
    CHECK(presenter.state().matches.size() == 1);
    CHECK(presenter.state().current_hash == hash_after({"d4"}));

    auto const applied = presenter.apply_query(std::move(*stale_page));
    REQUIRE(applied.has_value());
    CHECK_FALSE(*applied);
    CHECK(presenter.state().current_hash == hash_after({"d4"}));
    CHECK(presenter.state().matches.size() == 1);
}

TEST_CASE("search_presenter: a stale query error cannot replace current state", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const stale_generation = dispatch(presenter, hash_after({"e4"}), empty_filter()).generation;
    auto const current_query = dispatch(presenter, hash_after({"d4"}), empty_filter());
    REQUIRE(load(presenter, current_query).value_or(false));
    CHECK(presenter.state().error_text.empty());

    auto stale_error = presenter.apply_query_error(
        stale_generation,
        motif::slint_app::search_error {.code = motif::slint_app::error_code::database_failure, .message = "stale failure"});
    REQUIRE(stale_error.has_value());
    CHECK_FALSE(*stale_error);
    CHECK(presenter.state().error_text.empty());
}

TEST_CASE("search_presenter: a running query keeps the previous page visible until it completes", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4", "e5"})).has_value());
    REQUIRE(database->insert_game(make_game({"d4", "d5"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    REQUIRE(load(presenter, dispatch(presenter, hash_after({"e4"}), empty_filter())).value_or(false));
    REQUIRE(presenter.state().matches.size() == 1);
    REQUIRE_FALSE(presenter.state().continuations.empty());

    auto const next = dispatch(presenter, hash_after({"d4"}), empty_filter());
    CHECK(presenter.state().searching);
    CHECK(presenter.state().matches.size() == 1);
    CHECK(presenter.state().total_matches == 1);
    CHECK_FALSE(presenter.state().continuations.empty());
    CHECK(presenter.state().current_hash == hash_after({"d4"}));

    REQUIRE(load(presenter, next).value_or(false));
    CHECK_FALSE(presenter.state().searching);
    CHECK(presenter.state().matches.size() == 1);
}

TEST_CASE("search_presenter: the active filter keeps describing the displayed page until the query completes", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4", "e5"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    REQUIRE(load(presenter, dispatch(presenter, hash_after({"e4"}), empty_filter())).value_or(false));
    REQUIRE_FALSE(presenter.state().active_filter.result.has_value());

    auto filtered = empty_filter();
    filtered.result = "1-0";
    auto const next = dispatch(presenter, hash_after({"e4"}), filtered);
    CHECK_FALSE(presenter.state().active_filter.result.has_value());
    CHECK(presenter.state().pending_filter.result == std::optional<std::string> {"1-0"});

    REQUIRE(load(presenter, next).value_or(false));
    CHECK(presenter.state().active_filter.result == std::optional<std::string> {"1-0"});
}

TEST_CASE("search_presenter: an accepted query error clears prior result payload", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4", "e5"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto const successful = dispatch(presenter, hash_after({"e4"}), empty_filter());
    REQUIRE(load(presenter, successful).value_or(false));
    REQUIRE_FALSE(presenter.state().matches.empty());

    auto const failed = dispatch(presenter, hash_after({"d4"}), empty_filter());
    auto applied = presenter.apply_query_error(
        failed.generation,
        motif::slint_app::search_error {.code = motif::slint_app::error_code::database_failure, .message = "query failed"});

    REQUIRE(applied.has_value());
    CHECK(*applied);
    CHECK(presenter.state().matches.empty());
    CHECK(presenter.state().continuations.empty());
    CHECK(presenter.state().total_matches == 0);
    CHECK(presenter.state().total_games == 0);
    CHECK(presenter.state().current_hash == hash_after({"d4"}));
    CHECK(presenter.state().error_text == "query failed");
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertions are the branches.
TEST_CASE("search_presenter: match rows preserve game identity and ply for row-based activation", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    auto const first_id = database->insert_game(make_game({"e4", "e5", "Nf3"}));
    // Both games reach the identical e4/e5 position (pawns e4/e5, all other
    // pieces home, en passant target active from the just-played e5): the
    // second game detours through a reversible knight shuffle first.
    auto const second_id = database->insert_game(make_game({"Nf3", "Nf6", "Ng1", "Ng8", "e4", "e5"}));
    REQUIRE(first_id.has_value());
    REQUIRE(second_id.has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    // Both games reach the e4/e5 position, at different plies.
    auto const query = dispatch(presenter, hash_after({"e4", "e5"}), empty_filter());
    REQUIRE(load(presenter, query).value_or(false));

    REQUIRE(presenter.state().matches.size() == 2);
    for (auto const& match : presenter.state().matches) {
        if (match.game.id == *first_id) {
            CHECK(match.ply == 2);
        } else {
            CHECK(match.game.id == *second_id);
            CHECK(match.ply == 6);
        }
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertions are the branches.
// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- builds a real representative corpus and measures P99.
TEST_CASE("search_presenter: position search and opening stats meet interaction targets", "[motif-slint-app][performance]")
{
    skip_perf_unless_release_build();
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());

    REQUIRE(database->writer().begin_transaction().has_value());
    for (std::size_t index = 0; index < heavy_position_game_count; ++index) {
        auto game = make_game({"e4", "e5"}, index % 2 == 0 ? "1-0" : "0-1");
        game.white.name = fmt::format("White {}", index);
        game.black.name = fmt::format("Black {}", index);
        REQUIRE(database->writer().insert(game).has_value());
    }
    REQUIRE(database->writer().commit_transaction().has_value());
    REQUIRE(database->rebuild_position_postings().has_value());

    auto const hash = hash_after({"e4", "e5"});
    auto const filter = empty_filter();
    auto position_samples = std::vector<std::chrono::steady_clock::duration> {};
    auto stats_samples = std::vector<std::chrono::steady_clock::duration> {};
    position_samples.reserve(performance_sample_count);
    stats_samples.reserve(performance_sample_count);

    auto presenter = motif::slint_app::search_presenter {*database};
    // Populate SQLite and immutable-postings pages before sampling the
    // steady-state interaction budget; a cold filesystem read is not an
    // event-loop search latency measurement.
    auto const warmup_query = dispatch(presenter, hash, filter);
    REQUIRE(presenter.execute_query(warmup_query).has_value());

    for (std::size_t sample = 0; sample < performance_sample_count; ++sample) {
        auto const query = dispatch(presenter, hash, filter);
        auto const position_started = std::chrono::steady_clock::now();
        auto games = database->find_games(query.filter);
        REQUIRE(games.has_value());
        auto game_ids = std::vector<motif::db::game_id> {};
        game_ids.reserve(games->games.size());
        for (auto const& game : games->games) {
            game_ids.push_back(game.id);
        }
        auto matches = database->query_position_first_matches(hash, game_ids);
        REQUIRE(matches.has_value());
        CHECK(matches->size() == games->games.size());
        position_samples.push_back(std::chrono::steady_clock::now() - position_started);

        auto const stats_started = std::chrono::steady_clock::now();
        auto page = presenter.execute_query(query);
        REQUIRE(page.has_value());
        stats_samples.push_back(std::chrono::steady_clock::now() - stats_started);
        CHECK(std::cmp_equal(page->continuations.total_games, heavy_position_game_count));
    }

    std::ranges::sort(position_samples);
    std::ranges::sort(stats_samples);
    auto const p99_index = ((performance_sample_count * 99U + 99U) / 100U) - 1U;
    CHECK(position_samples[p99_index] < position_search_limit);
    CHECK(stats_samples[p99_index] < opening_stats_limit);
}

TEST_CASE("search_presenter: progress describes a running query and clears when it completes", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    REQUIRE(database->insert_game(make_game({"e4", "e5"})).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    CHECK(presenter.progress().label.empty());
    CHECK_FALSE(presenter.progress().fraction.has_value());

    auto const query = dispatch(presenter, hash_after({"e4"}), empty_filter());
    REQUIRE(query.progress != nullptr);
    CHECK(presenter.progress().label == "Finding games");
    CHECK_FALSE(presenter.progress().fraction.has_value());

    REQUIRE(load(presenter, query).value_or(false));
    CHECK(presenter.progress().label.empty());
}

TEST_CASE("search_presenter: a filtered query finishes with every counted step complete", "[motif-slint-app]")
{
    auto database = motif::db::database_manager::create_scratch();
    REQUIRE(database.has_value());
    auto alice = make_game({"e4", "e5", "Nf3"});
    alice.white.name = "Alice";
    REQUIRE(database->insert_game(alice).has_value());
    REQUIRE(database->rebuild_position_postings().has_value());
    auto presenter = motif::slint_app::search_presenter {*database};

    auto filter = empty_filter();
    filter.player_name = "Alice";
    auto const query = dispatch(presenter, hash_after({"e4"}), filter);
    REQUIRE(presenter.execute_query(query).has_value());

    // The backend's last step is the uncounted closing one, so the view
    // names it without claiming a percentage.
    auto const done = query.progress->snapshot();
    CHECK(done.phase == motif::db::work_phase::finishing);
    auto const view = motif::slint_app::describe_search_progress(done);
    CHECK(view.label == "Preparing results");
    CHECK_FALSE(view.fraction.has_value());
}

TEST_CASE("describe_search_progress: a counted step reports its own completed ratio and label", "[motif-slint-app]")
{
    using motif::db::work_phase;
    using motif::slint_app::describe_search_progress;

    auto const reading = describe_search_progress({.phase = work_phase::reading_games, .completed = 250, .total = 1000});
    CHECK(reading.label == "Reading games");
    REQUIRE(reading.fraction.has_value());
    CHECK(*reading.fraction == 0.25);

    // The ratio restarts with the next step rather than continuing a shared bar.
    auto const replaying = describe_search_progress({.phase = work_phase::replaying_moves, .completed = 0, .total = 4000});
    CHECK(replaying.label == "Replaying moves");
    REQUIRE(replaying.fraction.has_value());
    CHECK(*replaying.fraction == 0.0);

    auto const counting = describe_search_progress({.phase = work_phase::counting_positions, .completed = 20, .total = 20});
    CHECK(counting.label == "Counting continuations");
    REQUIRE(counting.fraction.has_value());
    CHECK(*counting.fraction == 1.0);
}

TEST_CASE("describe_search_progress: a step with no count reports no fraction", "[motif-slint-app]")
{
    using motif::db::work_phase;
    using motif::slint_app::describe_search_progress;

    CHECK(describe_search_progress({.phase = work_phase::idle}).label.empty());
    CHECK_FALSE(describe_search_progress({.phase = work_phase::idle}).fraction.has_value());

    auto const finding = describe_search_progress({.phase = work_phase::finding_games});
    CHECK(finding.label == "Finding games");
    CHECK_FALSE(finding.fraction.has_value());

    auto const filtering = describe_search_progress({.phase = work_phase::applying_filters});
    CHECK(filtering.label == "Applying filters");
    CHECK_FALSE(filtering.fraction.has_value());

    // Finishing is not counted work, so it must not claim completion.
    auto const finishing = describe_search_progress({.phase = work_phase::finishing});
    CHECK(finishing.label == "Preparing results");
    CHECK_FALSE(finishing.fraction.has_value());

    // A counted step with nothing to count has no ratio either.
    auto const empty = describe_search_progress({.phase = work_phase::replaying_moves, .completed = 0, .total = 0});
    CHECK(empty.label == "Replaying moves");
    CHECK_FALSE(empty.fraction.has_value());
}

TEST_CASE("describe_search_progress: a counter that overshoots its total stays at one", "[motif-slint-app]")
{
    auto const view =
        motif::slint_app::describe_search_progress({.phase = motif::db::work_phase::reading_games, .completed = 50, .total = 10});
    REQUIRE(view.fraction.has_value());
    CHECK(*view.fraction == 1.0);
}

TEST_CASE("work_progress: a sample never reports more done than the total", "[motif-slint-app]")
{
    auto progress = motif::db::work_progress {};
    progress.begin(motif::db::work_phase::reading_games, 10);
    progress.advance(4);
    CHECK(progress.snapshot().completed == 4);
    progress.advance(100);
    CHECK(progress.snapshot().completed == 10);

    // Beginning a phase restarts the count.
    progress.begin(motif::db::work_phase::replaying_moves, 8);
    CHECK(progress.snapshot().completed == 0);
    CHECK(progress.snapshot().total == 8);
}
