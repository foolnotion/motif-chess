#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#ifndef _WIN32
#    include <sys/wait.h>
#    include <unistd.h>
#endif

#include "composite_test_support.hpp"
#include "edit_test_support.hpp"
#include "equivalence_support.hpp"
#include "motif/db/database_manager.hpp"
#include "motif/db/fault_injection.hpp"

namespace
{
using namespace motif::db;  // NOLINT(google-build-using-namespace) -- the file exercises most of motif::db; qualifying every name buries
                            // the checks.
using namespace motif_test;  // NOLINT(google-build-using-namespace) -- the shared harness helpers are used throughout.
namespace fault = motif::db::fault;

struct append_bundle
{
    temp_dir dir {"incremental_insert"};
    std::filesystem::path path {dir.path / "db"};
    std::vector<model_game> games;
    std::vector<game_id> ids;
    std::unique_ptr<database_manager> manager;
    bool tree;

    explicit append_bundle(bool const with_tree)
        : games {fixture_games()}
        , ids {contiguous_ids(games.size())}
        , manager {std::make_unique<database_manager>(build_bundle(path, games, with_tree))}
        , tree {with_tree}
    {
        for (auto const document : ids) {
            REQUIRE(manager->set_manual_game_provenance(document, std::nullopt, "new").has_value());
        }
    }

    auto status() const -> derived_index_report
    {
        auto const report = manager->derived_index_status();
        REQUIRE(report.has_value());
        return *report;
    }

    static auto input(model_game const& model, std::size_t const serial) -> game
    {
        auto value = to_db_game(model, serial);
        value.provenance.source_type = "manual";
        return value;
    }

    auto append(model_game const& model, std::size_t const serial) -> game_id
    {
        auto inserted = manager->insert_game(input(model, serial));
        INFO((inserted ? std::string {} : inserted.error().message));
        REQUIRE(inserted.has_value());
        games.push_back(model);
        ids.push_back(*inserted);
        return *inserted;
    }

    void reopen()
    {
        manager.reset();
        auto opened = database_manager::open(path);
        REQUIRE(opened.has_value());
        manager = std::make_unique<database_manager>(std::move(*opened));
    }

    void equivalent(std::uint64_t const seed) const { require_equivalent_to_fresh_ids(*manager, path, games, ids, tree, seed); }
};

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables) -- read by the plain-function hook, which cannot capture.
fault::point selected_point {};
fault::fault_action selected_action {fault::fault_action::proceed};
bool fail_reconcile {false};
bool crash_on_point {false};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

#ifndef _WIN32
constexpr auto crash_exit_code = 77;
constexpr auto open_failed_exit_code = 78;
constexpr auto completed_exit_code = 79;
#endif

auto append_hook(fault::point const point, fault::artifact_kind /*kind*/, std::uint64_t /*generation*/) noexcept -> fault::fault_action
{
    if (fail_reconcile && point == fault::point::before_commit_reconcile) {
        return fault::fault_action::fail_io;
    }
    if (point == selected_point) {
#ifndef _WIN32
        if (crash_on_point) {
            _exit(crash_exit_code);
        }
#endif
        return selected_action;
    }
    return fault::fault_action::proceed;
}

struct fault_scope
{
    fault::hook_function previous;

    explicit fault_scope(fault::point const point, fault::fault_action const action, bool const unknown = false, bool const crash = false)
        : previous {fault::set_hook(append_hook)}
    {
        selected_point = point;
        selected_action = action;
        fail_reconcile = unknown;
        crash_on_point = crash;
    }

    ~fault_scope()
    {
        fault::set_hook(previous);
        fail_reconcile = false;
        crash_on_point = false;
    }

    fault_scope(fault_scope const&) = delete;
    auto operator=(fault_scope const&) -> fault_scope& = delete;
    fault_scope(fault_scope&&) = delete;
    auto operator=(fault_scope&&) -> fault_scope& = delete;
};

}  // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("incremental batch duplicates, removal, and reopen preserve exact queries", "[motif-db][incremental-insert]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- serial numbers and seeds are labels.
    for (auto const tree : {false, true}) {
        append_bundle env {tree};
        auto const old_status = env.status();
        auto original = env.manager->store().get(env.ids.front());
        REQUIRE(original.has_value());
        auto const fresh_model =
            model_game {.moves = uci_moves({"e2e4", "c7c5", "g1f3"}), .result = "1-0", .white_elo = 2100, .black_elo = 1900};
        auto const second_model = model_game {.moves = {}, .result = "*"};
        auto fresh = append_bundle::input(fresh_model, 1000);
        auto second = append_bundle::input(second_model, 1001);
        auto batch = std::vector<game> {*original, fresh, fresh, second};
        auto inserted = env.manager->append_games(batch);
        REQUIRE(inserted.has_value());
        REQUIRE(inserted->size() == batch.size());
        CHECK_FALSE((*inserted)[0].has_value());
        REQUIRE((*inserted)[1].has_value());
        CHECK_FALSE((*inserted)[2].has_value());
        REQUIRE((*inserted)[3].has_value());
        env.games.push_back(fresh_model);
        env.games.push_back(second_model);
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access) -- element 1 was just required to hold a value.
        env.ids.push_back(*(*inserted)[1]);
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access) -- element 3 was just required to hold a value.
        env.ids.push_back(*(*inserted)[3]);
        CHECK(env.status().mutation_seq == old_status.mutation_seq + 1U);
        CHECK(env.status().postings_usable);
        CHECK(env.status().tree_usable == tree);
        REQUIRE(env.manager->manifest().payload.segments.size() > 1U);
        CHECK(env.manager->manifest().payload_version == snapshot_payload_version_3);

        auto const before_noop = env.status();
        auto const old_payload = env.manager->manifest().payload_json;
        auto const old_files = artifact_names(env.path);
        auto duplicates = std::vector<game> {fresh, fresh};
        auto no_op = env.manager->append_games(duplicates);
        REQUIRE(no_op.has_value());
        CHECK_FALSE((*no_op)[0].has_value());
        CHECK_FALSE((*no_op)[1].has_value());
        CHECK(env.status().mutation_seq == before_noop.mutation_seq);
        CHECK(env.status().publication_generation == before_noop.publication_generation);
        CHECK(env.manager->manifest().payload_json == old_payload);
        CHECK(artifact_names(env.path) == old_files);

        auto const removed = env.ids.back();
        REQUIRE(env.manager->remove_game(removed).has_value());
        env.ids.pop_back();
        env.games.pop_back();
        auto const replacement = env.append(second_model, 1002);
        CHECK(replacement.value > removed.value);
        env.reopen();
        auto patch = game_patch {};
        patch.white_elo = rating_patch::set(2222);
        REQUIRE(env.manager->patch_game_metadata(env.ids[1], patch).has_value());
        env.games[1].white_elo = 2222;
        REQUIRE(env.manager->remove_game(env.ids[2]).has_value());
        env.ids.erase(env.ids.begin() + 2);
        env.games.erase(env.games.begin() + 2);
        env.reopen();
        env.equivalent(1729);

        auto const key = zobrist_hash {start_hash()};
        auto all = env.manager->query_position_matches(key);
        REQUIRE(all.has_value());
        for (std::size_t offset = 0; offset < all->size(); ++offset) {
            auto page = env.manager->query_position_matches(key, 1, offset);
            REQUIRE(page.has_value());
            REQUIRE(page->size() == 1U);
            CHECK(page->front().game_id == all->at(offset).game_id);
            CHECK(page->front().ply == all->at(offset).ply);
        }
    }
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("hard segment cap merges adjacent subsets without losing metadata or tree state", "[motif-db][incremental-insert][compaction]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- serial numbers, seeds and ratings are labels.
    append_bundle env {/*with_tree=*/true};
    auto const original_base = env.manager->manifest().payload.segments.front().artifact.filename;
    auto patch = game_patch {};
    patch.white_elo = rating_patch::set(2042);
    REQUIRE(env.manager->patch_game_metadata(env.ids[1], patch).has_value());
    env.games[1].white_elo = 2042;
    REQUIRE(env.manager->remove_game(env.ids[0]).has_value());
    env.ids.erase(env.ids.begin());
    env.games.erase(env.games.begin());

    auto model = model_game {.moves = uci_moves({"e2e4", "e7e5"}), .result = "1-0", .white_elo = 1900, .black_elo = 2000};
    auto saw_compaction = false;
    auto previous_count = env.manager->manifest().payload.segments.size();
    for (std::size_t index = 0; index < 21; ++index) {
        env.append(model, 2000 + index);
        auto const current_count = env.manager->manifest().payload.segments.size();
        saw_compaction = saw_compaction || current_count < previous_count;
        previous_count = current_count;
        CHECK(env.manager->manifest().payload.segments.size() <= 16U);
        CHECK(env.status().postings_usable);
        CHECK(env.status().tree_usable);
    }
    auto const& segments = env.manager->manifest().payload.segments;
    CHECK(std::ranges::any_of(segments, [&](auto const& segment) -> bool { return segment.artifact.filename == original_base; }));
    CHECK(saw_compaction);
    env.reopen();
    env.equivalent(1730);
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("append faults roll back canonical rows and published artifacts", "[motif-db][incremental-insert][fault]")
{
    constexpr auto points = std::array {fault::point::before_snapshot_begin,
                                        fault::point::after_canonical_update,
                                        fault::point::before_build,
                                        fault::point::after_build,
                                        fault::point::before_artifact_validation,
                                        fault::point::after_artifact_validation,
                                        fault::point::before_artifact_fsync,
                                        fault::point::after_artifact_fsync,
                                        fault::point::before_artifact_rename,
                                        fault::point::after_artifact_rename,
                                        fault::point::before_artifact_directory_fsync,
                                        fault::point::after_artifact_directory_fsync,
                                        fault::point::after_sequence_bump,
                                        fault::point::after_snapshot_row_write,
                                        fault::point::before_sqlite_commit};
    for (auto const point : points) {
        INFO("fault point " << static_cast<int>(point));
        append_bundle env {/*with_tree=*/true};
        auto const before = env.status();
        auto const payload = env.manager->manifest().payload_json;
        auto const files = artifact_names(env.path);
        auto const model = model_game {.moves = uci_moves({"d2d4", "d7d5"}), .result = "0-1", .white_elo = 1800, .black_elo = 2000};
        {
            auto const fault = fault_scope {point, fault::fault_action::fail_io};
            CHECK_FALSE(env.manager->insert_game(append_bundle::input(model, 3000)).has_value());
        }
        CHECK(env.status().mutation_seq == before.mutation_seq);
        CHECK(env.status().publication_generation == before.publication_generation);
        CHECK(env.manager->manifest().payload_json == payload);
        CHECK(artifact_names(env.path) == files);
        env.reopen();
        CHECK(env.status().mutation_seq == before.mutation_seq);
        auto const ids = env.manager->position_game_ids(zobrist_hash {start_hash()});
        REQUIRE(ids.has_value());
        CHECK(*ids == env.ids);
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("append reconciles ambiguous commits and recovers unknown outcomes", "[motif-db][incremental-insert][fault]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- serial numbers, seeds and ratings are labels.
    for (auto const landed : {false, true}) {
        for (auto const unknown : {false, true}) {
            append_bundle env {/*with_tree=*/true};
            auto const before = env.status();
            auto const model = model_game {.moves = uci_moves({"d2d4", "d7d5"}), .result = "1-0", .white_elo = 1950, .black_elo = 1850};
            auto const action = landed ? fault::fault_action::commit_error_after_commit : fault::fault_action::commit_error_after_rollback;
            {
                auto const fault = fault_scope {fault::point::before_sqlite_commit, action, unknown};
                auto inserted = env.manager->insert_game(append_bundle::input(model, 4000));
                CHECK(inserted.has_value() == (landed && !unknown));
                if (landed && !unknown) {
                    env.ids.push_back(*inserted);
                    env.games.push_back(model);
                }
            }
            env.reopen();
            CHECK(env.status().mutation_seq == before.mutation_seq + (landed ? 1U : 0U));
            if (landed && unknown) {
                auto ids = env.manager->position_game_ids(zobrist_hash {start_hash()});
                REQUIRE(ids.has_value());
                REQUIRE(ids->size() == env.ids.size() + 1U);
                env.ids.push_back(ids->back());
                env.games.push_back(model);
            }
            env.equivalent(1732);
        }
    }
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

#ifndef _WIN32
// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("append crash before and after commit recovers the corresponding snapshot", "[motif-db][incremental-insert][crash]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- serial numbers, seeds and ratings are labels.
    for (auto const after : {false, true}) {
        append_bundle env {/*with_tree=*/true};
        auto const before = env.status();
        auto const model = model_game {.moves = uci_moves({"d2d4", "d7d5"}), .result = "0-1", .white_elo = 2000, .black_elo = 2100};
        auto const input = append_bundle::input(model, 5000);
        env.manager.reset();
        auto const child = fork();
        REQUIRE(child >= 0);
        if (child == 0) {
            auto opened = database_manager::open(env.path);
            if (!opened) {
                _exit(open_failed_exit_code);
            }
            auto const point = after ? fault::point::after_sqlite_commit : fault::point::before_sqlite_commit;
            // NOLINTNEXTLINE(clang-analyzer-deadcode.DeadStores) -- the guard installs the crash hook; the child leaves through _exit.
            auto const fault = fault_scope {point, fault::fault_action::proceed, /*unknown=*/false, /*crash=*/true};
            static_cast<void>(opened->insert_game(input));
            _exit(completed_exit_code);
        }
        auto child_status = 0;
        REQUIRE(waitpid(child, &child_status, 0) == child);
        REQUIRE(WIFEXITED(child_status));
        REQUIRE(WEXITSTATUS(child_status) == crash_exit_code);
        env.reopen();
        CHECK(env.status().mutation_seq == before.mutation_seq + (after ? 1U : 0U));
        if (after) {
            auto ids = env.manager->position_game_ids(zobrist_hash {start_hash()});
            REQUIRE(ids.has_value());
            REQUIRE(ids->size() == env.ids.size() + 1U);
            env.ids.push_back(ids->back());
            env.games.push_back(model);
        }
        env.equivalent(1733);
    }
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}
#endif

TEST_CASE("single inserts join writer batches and stale batches remain canonical-only", "[motif-db][incremental-insert][stale]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- serial numbers and seeds are labels.
    append_bundle env {/*with_tree=*/false};
    auto const first = model_game {.moves = uci_moves({"e2e4", "c7c5"}), .result = "1-0"};
    auto const second = model_game {.moves = uci_moves({"d2d4", "d7d5"}), .result = "0-1"};
    auto const first_input = append_bundle::input(first, 6000);
    auto const second_input = append_bundle::input(second, 6001);
    auto const before = env.status();
    {
        auto lock = env.manager->lock_generation();
        REQUIRE(env.manager->writer().begin_transaction().has_value());
        auto inserted = env.manager->insert_game(first_input);
        REQUIRE(inserted.has_value());
        env.ids.push_back(*inserted);
        env.games.push_back(first);
        CHECK(env.status().pending_canonical_change);
        REQUIRE(env.manager->writer().commit_transaction().has_value());
    }
    CHECK_FALSE(env.status().postings_usable);
    CHECK(env.status().mutation_seq == before.mutation_seq + 1U);
    auto const stale_generation = env.status().publication_generation;
    auto const batch = std::vector<game> {first_input, second_input, second_input};
    auto added = env.manager->append_games(batch);
    REQUIRE(added.has_value());
    CHECK_FALSE((*added)[0].has_value());
    REQUIRE((*added)[1].has_value());
    CHECK_FALSE((*added)[2].has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access) -- element 1 was just required to hold a value.
    env.ids.push_back(*(*added)[1]);
    env.games.push_back(second);
    CHECK_FALSE(env.status().postings_usable);
    CHECK(env.status().publication_generation == stale_generation);
    REQUIRE(env.manager->rebuild_position_postings().has_value());
    env.equivalent(1734);
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("the maximum representable ply is accepted and the next is rejected", "[motif-db][incremental-insert][ply-limit]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- the serial number is a label.
    temp_dir const dir {"incremental_ply_limit"};
    auto manager = database_manager::create(dir.path / "db", "ply limit");
    REQUIRE(manager.has_value());
    auto game = to_db_game(model_game {.moves = {}, .result = "*"}, 7000);
    auto const cycle = uci_moves({"g1f3", "g8f6", "f3g1", "f6g8"});
    constexpr auto max_ply = std::size_t {65535};
    game.moves.reserve(max_ply + 1U);
    for (auto index = std::size_t {0}; index < max_ply; ++index) {
        game.moves.push_back(cycle[index % cycle.size()]);
    }
    auto inserted = manager->insert_game(game);
    REQUIRE(inserted.has_value());
    auto const summary = manager->position_summary(zobrist_hash {start_hash()});
    REQUIRE(summary.has_value());
    REQUIRE(summary->has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access) -- has_value() was just required.
    CHECK(summary->value().occurrence_count == 16384U);
    game.white.name = "another player";
    game.moves.push_back(cycle.back());
    auto const rejected = manager->insert_game(game);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == error_code::invalid_argument);
    auto const status = manager->derived_index_status();
    REQUIRE(status.has_value());
    CHECK(status->postings_usable);
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}
