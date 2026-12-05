#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "motif/db/postings_segment_set.hpp"

#include <catch2/catch_test_macros.hpp>

#include "motif/db/error.hpp"
#include "motif/db/position_postings.hpp"
#include "motif/db/types.hpp"

namespace
{

using motif::db::game_id;
using motif::db::position_postings;
using motif::db::postings_segment_set;
using motif::db::zobrist_hash;

class temporary_directory
{
  public:
    temporary_directory()
    {
        std::random_device rng;
        for (;;) {
            dir_ = std::filesystem::temp_directory_path() / ("motif-segment-set-test-" + std::to_string(rng()));
            if (std::filesystem::create_directory(dir_)) {
                break;
            }
        }
    }

    ~temporary_directory()
    {
        std::error_code remove_error;
        std::filesystem::remove_all(dir_, remove_error);
    }

    temporary_directory(temporary_directory const&) = delete;
    auto operator=(temporary_directory const&) -> temporary_directory& = delete;
    temporary_directory(temporary_directory&&) = delete;
    auto operator=(temporary_directory&&) -> temporary_directory& = delete;

    [[nodiscard]] auto path(std::string const& name) const -> std::filesystem::path { return dir_ / name; }

  private:
    std::filesystem::path dir_;
};

struct hash_ply
{
    std::uint64_t hash {};
    std::uint16_t ply {};
};

struct game_spec
{
    std::uint32_t id {};
    std::int8_t result {};
    std::optional<std::int16_t> white_elo;
    std::vector<hash_ply> plies;
};

auto rows_of(std::vector<game_spec> const& games) -> std::vector<motif::db::position_row>
{
    auto rows = std::vector<motif::db::position_row> {};
    for (auto const& game : games) {
        for (auto const& entry : game.plies) {
            rows.push_back({.zobrist_hash = zobrist_hash {entry.hash},
                            .game_id = game_id {game.id},
                            .ply = entry.ply,
                            .encoded_move = 0U,
                            .result = game.result,
                            .white_elo = game.white_elo,
                            .black_elo = std::nullopt});
        }
    }
    return rows;
}

auto build_reader(std::filesystem::path const& path, std::vector<game_spec> const& games) -> position_postings
{
    auto postings = position_postings {path};
    auto const rows = rows_of(games);
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());
    auto reader = position_postings {path};
    REQUIRE(reader.open().has_value());
    return reader;
}

constexpr auto shared_hash = std::uint64_t {0xAA};
constexpr auto edge_root = std::uint64_t {0xB1};
constexpr auto edge_child = std::uint64_t {0xB2};
constexpr auto lonely_hash = std::uint64_t {0xCC};

// Three segments with strictly increasing ids; every hash of interest occurs in each, some games repeat the
// shared hash at several plies, and the edge (root -> child) is reached from all three.
auto segment_games() -> std::vector<std::vector<game_spec>>
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- game ids, plies and ratings are the fixture data.
    return {
        {{.id = 1, .result = 1, .white_elo = 2700, .plies = {{shared_hash, 1}, {shared_hash, 5}, {edge_root, 2}}},
         {.id = 2, .result = 0, .white_elo = std::nullopt, .plies = {{shared_hash, 3}, {edge_root, 2}, {edge_child, 3}}},
         {.id = 3, .result = -1, .white_elo = 2100, .plies = {{shared_hash, 2}, {lonely_hash, 4}}}},
        {{.id = 10, .result = 1, .white_elo = 2500, .plies = {{shared_hash, 1}, {edge_root, 1}, {edge_child, 2}}},
         {.id = 11, .result = 0, .white_elo = 2600, .plies = {{shared_hash, 7}, {shared_hash, 9}}},
         {.id = 14, .result = -1, .white_elo = std::nullopt, .plies = {{shared_hash, 4}, {edge_root, 4}, {edge_child, 5}}}},
        {{.id = 20, .result = 1, .white_elo = 2300, .plies = {{shared_hash, 2}, {edge_root, 0}, {edge_child, 1}}},
         {.id = 25, .result = 0, .white_elo = 2200, .plies = {{shared_hash, 6}, {edge_root, 3}}}},
    };
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

auto flatten(std::vector<std::vector<game_spec>> const& segments) -> std::vector<game_spec>
{
    auto all = std::vector<game_spec> {};
    for (auto const& segment : segments) {
        all.insert(all.end(), segment.begin(), segment.end());
    }
    return all;
}

struct fixture
{
    temporary_directory dir;
    std::vector<std::vector<game_spec>> specs {segment_games()};
    std::unique_ptr<postings_segment_set> set;
    std::unique_ptr<position_postings> oracle;  // one reader over the union of the segments

    fixture()
    {
        auto readers = std::vector<position_postings> {};
        for (std::size_t index = 0; index < specs.size(); ++index) {
            readers.push_back(build_reader(dir.path("segment" + std::to_string(index)), specs[index]));
        }
        auto created = postings_segment_set::create(std::move(readers));
        REQUIRE(created.has_value());
        set = std::make_unique<postings_segment_set>(std::move(*created));
        oracle = std::make_unique<position_postings>(build_reader(dir.path("oracle"), flatten(specs)));
    }
};

using match_key = std::tuple<std::uint32_t, std::uint16_t, int, std::optional<std::int16_t>, std::optional<std::int16_t>>;

auto keys(std::vector<motif::db::position_match> const& matches) -> std::vector<match_key>
{
    auto out = std::vector<match_key> {};
    for (auto const& match : matches) {
        out.emplace_back(match.game_id.value, match.ply, static_cast<int>(match.result), match.white_elo, match.black_elo);
    }
    return out;
}

auto same_summary(std::optional<motif::db::position_postings_summary> const& lhs,
                  std::optional<motif::db::position_postings_summary> const& rhs) -> bool
{
    if (lhs.has_value() != rhs.has_value()) {
        return false;
    }
    return !lhs
        || (lhs->occurrence_count == rhs->occurrence_count && lhs->distinct_game_count == rhs->distinct_game_count
            && lhs->min_ply == rhs->min_ply && lhs->max_ply == rhs->max_ply);
}

auto metadata_dump(postings_segment_set const& set) -> std::vector<motif::db::position_metadata_after_image>
{
    auto out = std::vector<motif::db::position_metadata_after_image> {};
    set.for_each_metadata([&out](auto const& image) -> void { out.push_back(image); });
    return out;
}

auto metadata_dump(position_postings const& reader) -> std::vector<motif::db::position_metadata_after_image>
{
    auto out = std::vector<motif::db::position_metadata_after_image> {};
    reader.for_each_metadata([&out](auto const& image) -> void { out.push_back(image); });
    return out;
}

// The set must answer every query exactly as the one reader over the union does.
// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertions inflate the complexity of an exhaustive comparison.
void check_matches_oracle(postings_segment_set const& set, position_postings const& oracle)
{
    CHECK(set.indexed_game_count() == oracle.indexed_game_count());
    CHECK(set.retired_game_count() == oracle.retired_game_count());
    CHECK(metadata_dump(set) == metadata_dump(oracle));
    constexpr auto last_game_id = std::uint32_t {30};
    for (std::uint32_t id = 0; id <= last_game_id; ++id) {
        CHECK(set.metadata_for(game_id {id}) == oracle.metadata_for(game_id {id}));
    }

    for (auto const hash : {shared_hash, edge_root, edge_child, lonely_hash, std::uint64_t {0x1234}}) {
        auto const key = zobrist_hash {hash};
        auto const want_summary = oracle.summary(key);
        auto const got_summary = set.summary(key);
        REQUIRE(want_summary.has_value());
        REQUIRE(got_summary.has_value());
        CHECK(same_summary(*got_summary, *want_summary));

        auto const total = oracle.occurrences(key);
        REQUIRE(total.has_value());
        for (std::size_t limit = 0; limit <= total->size() + 1U; ++limit) {
            for (std::size_t offset = 0; offset <= total->size() + 1U; ++offset) {
                auto const want = oracle.occurrences(key, limit, offset);
                auto const got = set.occurrences(key, limit, offset);
                REQUIRE(want.has_value());
                REQUIRE(got.has_value());
                CHECK(keys(*got) == keys(*want));
            }
        }
        auto const total_games = oracle.distinct_game_ids(key);
        REQUIRE(total_games.has_value());
        for (std::size_t limit = 0; limit <= total_games->size() + 1U; ++limit) {
            for (std::size_t offset = 0; offset <= total_games->size() + 1U; ++offset) {
                auto const want = oracle.distinct_game_ids(key, limit, offset);
                auto const got = set.distinct_game_ids(key, limit, offset);
                REQUIRE(want.has_value());
                REQUIRE(got.has_value());
                CHECK(*got == *want);
            }
        }
        auto const requested = std::vector<game_id> {{25U}, {1U}, {14U}, {2U}, {2U}, {99U}, {10U}};
        auto const want_first = oracle.first_occurrences(key, requested);
        auto const got_first = set.first_occurrences(key, requested);
        REQUIRE(want_first.has_value());
        REQUIRE(got_first.has_value());
        CHECK(keys(*got_first) == keys(*want_first));
    }

    for (auto const excluded : {0U, 2U, 11U, 20U}) {
        auto const scan = motif::db::position_edge_scan {.root = zobrist_hash {edge_root},
                                                         .child = zobrist_hash {edge_child},
                                                         .excluded = game_id {excluded},
                                                         .max_root_ply = 0U,
                                                         .any_root_ply = true,
                                                         .sample_ceiling = std::nullopt,
                                                         .want_min_ply = true,
                                                         .min_ply_floor = 0U,
                                                         .want_sample_min = true,
                                                         .want_sample_max = true};
        auto const want = oracle.edge_extrema(scan);
        auto const got = set.edge_extrema(scan);
        REQUIRE(want.has_value());
        REQUIRE(got.has_value());
        REQUIRE(got->has_value() == want->has_value());
        if (want->has_value()) {
            // NOLINTBEGIN(bugprone-unchecked-optional-access) -- has_value() of both answers was just required.
            CHECK((*got)->min_root_ply == (*want)->min_root_ply);
            CHECK((*got)->sample_min == (*want)->sample_min);
            CHECK((*got)->sample_max == (*want)->sample_max);
            // NOLINTEND(bugprone-unchecked-optional-access)
        }
    }
}

auto retirement(std::uint32_t const number) -> motif::db::position_metadata_after_image
{
    return {
        .id = game_id {number}, .content_revision = 1, .result = 0, .white_elo = std::nullopt, .black_elo = std::nullopt, .retired = true};
}

auto edit(std::uint32_t const number, std::int8_t const result, std::optional<std::int16_t> const white_elo)
    -> motif::db::position_metadata_after_image
{
    return {.id = game_id {number},
            .content_revision = 1,
            .result = result,
            .white_elo = white_elo,
            .black_elo = std::nullopt,
            .retired = false};
}

}  // namespace

TEST_CASE("postings_segment_set answers exactly like one reader over the union of its segments", "[motif-db][postings_segment_set]")
{
    auto const state = fixture {};
    REQUIRE(state.set->segment_count() == 3U);
    check_matches_oracle(*state.set, *state.oracle);
}

TEST_CASE("postings_segment_set overlay across segments matches one reader, including segment edges and a dead segment",
          "[motif-db][postings_segment_set]")
{
    auto state = fixture {};
    // First and last live game of segments, one edit in the middle, and every game of the last segment.
    auto const chain = std::vector<motif::db::position_metadata_after_image> {
        retirement(3U), edit(10U, -1, std::int16_t {2000}), retirement(11U), edit(14U, 1, std::nullopt), retirement(20U), retirement(25U)};
    REQUIRE(state.oracle->apply_metadata_overlay(chain).has_value());
    REQUIRE(state.set->apply_metadata_overlay(chain).has_value());
    CHECK(state.set->retired_game_count() == 4U);
    check_matches_oracle(*state.set, *state.oracle);

    // A retired document is final, and a repeated retirement is allowed by the overlay.
    auto const again = std::vector<motif::db::position_metadata_after_image> {retirement(3U), retirement(20U)};
    CHECK(state.set->apply_metadata_overlay(again).has_value());
    CHECK(state.oracle->apply_metadata_overlay(again).has_value());
    check_matches_oracle(*state.set, *state.oracle);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("postings_segment_set overlay is all-or-nothing across segments", "[motif-db][postings_segment_set]")
{
    auto state = fixture {};
    auto const before = metadata_dump(*state.set);
    REQUIRE(state.set->apply_metadata_overlay(std::vector {retirement(3U)}).has_value());
    auto const after_retire = metadata_dump(*state.set);

    // Each failing chain starts with records valid in the FIRST segment, so a non-atomic apply would show.
    auto const unknown = std::vector {edit(1U, 1, std::nullopt), edit(15U, 0, std::nullopt)};
    auto const resurrect = std::vector {edit(1U, 1, std::nullopt), edit(3U, 0, std::nullopt)};
    auto const unordered = std::vector {edit(2U, 1, std::nullopt), edit(1U, 1, std::nullopt)};
    auto const bad_result = std::vector {edit(1U, 1, std::nullopt), edit(20U, 5, std::nullopt)};
    auto const bad_retired = std::vector {edit(1U, 1, std::nullopt),
                                          motif::db::position_metadata_after_image {.id = game_id {20U},
                                                                                    .content_revision = 1,
                                                                                    .result = 1,
                                                                                    .white_elo = std::nullopt,
                                                                                    .black_elo = std::nullopt,
                                                                                    .retired = true}};
    for (auto const* chain : {&unknown, &resurrect, &unordered, &bad_result, &bad_retired}) {
        auto const applied = state.set->apply_metadata_overlay(*chain);
        REQUIRE_FALSE(applied.has_value());
        CHECK(applied.error() == motif::db::error_code::io_failure);
        CHECK(metadata_dump(*state.set) == after_retire);
        CHECK(state.set->retired_game_count() == 1U);
    }
    CHECK(before != after_retire);
}

TEST_CASE("postings_segment_set prepare and install route by game id and report what one reader reports",
          "[motif-db][postings_segment_set]")
{
    auto state = fixture {};
    auto const edited = edit(14U, 1, std::int16_t {1234});
    auto const slot = state.set->prepare_metadata_update(edited);
    REQUIRE(slot.has_value());
    CHECK(slot->segment == 1U);
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- the ids queried are live games of the fixture.
    CHECK(state.set->metadata_for(game_id {14U})->result == -1);  // prepare changes nothing
    state.set->install_metadata_update(*slot);
    CHECK(state.set->metadata_for(game_id {14U})->result == 1);
    CHECK(state.set->metadata_for(game_id {14U})->white_elo == std::optional<std::int16_t> {1234});
    // NOLINTEND(bugprone-unchecked-optional-access)

    auto const retire = state.set->prepare_metadata_update(retirement(25U));
    REQUIRE(retire.has_value());
    CHECK(retire->segment == 2U);
    state.set->install_metadata_update(*retire);
    CHECK(state.set->retired_game_count() == 1U);
    CHECK_FALSE(state.set->metadata_for(game_id {25U}).has_value());

    // The same errors a single reader gives.
    auto const unknown = state.set->prepare_metadata_update(edit(15U, 1, std::nullopt));
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error() == motif::db::error_code::not_found);
    auto const invalid = state.set->prepare_metadata_update(edit(15U, 9, std::nullopt));
    REQUIRE_FALSE(invalid.has_value());
    CHECK(invalid.error() == motif::db::error_code::io_failure);
    auto const edit_retired = state.set->prepare_metadata_update(edit(25U, 1, std::nullopt));
    REQUIRE_FALSE(edit_retired.has_value());
    CHECK(edit_retired.error() == motif::db::error_code::not_found);
    auto const retire_again = state.set->prepare_metadata_update(retirement(25U));
    REQUIRE_FALSE(retire_again.has_value());
    CHECK(retire_again.error() == motif::db::error_code::io_failure);
}

TEST_CASE("postings_segment_set append validates ids and leaves the set and the reader untouched on failure",
          "[motif-db][postings_segment_set]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- game ids, plies and ratings are the fixture data.
    auto state = fixture {};
    auto const games_before = state.set->indexed_game_count();

    SECTION("a later segment with greater ids is appended and queried")
    {
        auto reader = build_reader(state.dir.path("next"), {{.id = 40, .result = 1, .white_elo = 1800, .plies = {{shared_hash, 8}}}});
        auto const appended_next = state.set->append(std::move(reader));
        REQUIRE(appended_next.has_value());
        CHECK(state.set->segment_count() == 4U);
        CHECK(state.set->indexed_game_count() == games_before + 1U);
        auto const page = state.set->distinct_game_ids(zobrist_hash {shared_hash}, 2U, 7U);
        REQUIRE(page.has_value());
        CHECK(*page == std::vector<game_id> {{25U}, {40U}});
    }
    SECTION("ids inside an existing segment's range are a duplicate and the reader is not consumed")
    {
        auto reader = build_reader(state.dir.path("overlap"), {{.id = 25, .result = 1, .white_elo = 1800, .plies = {{shared_hash, 8}}}});
        auto const appended = state.set->append(std::move(reader));
        REQUIRE_FALSE(appended.has_value());
        CHECK(appended.error() == motif::db::error_code::duplicate);
        // Rejected readers stay intact.
        auto const count = reader.indexed_game_count();  // NOLINT(bugprone-use-after-move,hicpp-invalid-access-moved)
        CHECK(count == 1U);
        CHECK(state.set->segment_count() == 3U);
        check_matches_oracle(*state.set, *state.oracle);
    }
    SECTION("ids below the existing ones are out of order")
    {
        auto reader =
            build_reader(state.dir.path("high"), {{.id = 0x7fff'ffff, .result = 1, .white_elo = {}, .plies = {{shared_hash, 8}}}});
        auto const appended_high = state.set->append(std::move(reader));
        REQUIRE(appended_high.has_value());
        auto lower = build_reader(state.dir.path("lower"), {{.id = 4, .result = 1, .white_elo = {}, .plies = {{shared_hash, 8}}}});
        auto const appended = state.set->append(std::move(lower));
        REQUIRE_FALSE(appended.has_value());
        CHECK(appended.error() == motif::db::error_code::invalid_argument);
        CHECK(state.set->segment_count() == 4U);
    }
    SECTION("an unopened reader is rejected")
    {
        auto unopened = position_postings {state.dir.path("never-built")};
        auto const appended = state.set->append(std::move(unopened));
        REQUIRE_FALSE(appended.has_value());
        CHECK(appended.error() == motif::db::error_code::invalid_argument);
        check_matches_oracle(*state.set, *state.oracle);
    }
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

TEST_CASE("postings_segment_set orders segments by every document id, retired ones included", "[motif-db][postings_segment_set]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- game ids, plies and ratings are the fixture data.
    auto const dir = temporary_directory {};
    auto specs = segment_games();
    auto readers = std::vector<position_postings> {};
    readers.push_back(build_reader(dir.path("a"), specs[0]));
    readers.push_back(build_reader(dir.path("b"), specs[1]));
    auto last = build_reader(dir.path("c"), specs[2]);
    // Retired before it joins the set: 25 is still a document of the segment, so its id range is [20, 25].
    REQUIRE(last.apply_metadata_overlay(std::vector {retirement(25U)}).has_value());
    readers.push_back(std::move(last));
    auto set = postings_segment_set::create(std::move(readers));
    REQUIRE(set.has_value());
    CHECK(set->retired_game_count() == 1U);

    SECTION("a live id equal to a retired document of a segment")
    {
        auto reuse = build_reader(dir.path("reuse"), {{.id = 25, .result = 1, .white_elo = {}, .plies = {{shared_hash, 8}}}});
        auto const appended = set->append(std::move(reuse));
        REQUIRE_FALSE(appended.has_value());
        CHECK(appended.error() == motif::db::error_code::duplicate);
        CHECK(set->segment_count() == 3U);
    }
    SECTION("a fresh id above the range is accepted, and the retired document is still routed to its segment")
    {
        auto next = build_reader(dir.path("next"), {{.id = 26, .result = 1, .white_elo = {}, .plies = {{shared_hash, 8}}}});
        auto const appended_next = set->append(std::move(next));
        REQUIRE(appended_next.has_value());
        auto const again = set->prepare_metadata_update(retirement(25U));
        REQUIRE_FALSE(again.has_value());
        CHECK(again.error() == motif::db::error_code::io_failure);  // routed to the segment that holds it
        CHECK(set->apply_metadata_overlay(std::vector {retirement(25U)}).has_value());
    }
    SECTION("a reader whose retired document lies inside another segment's range")
    {
        auto other = build_reader(dir.path("other"),
                                  {{.id = 2, .result = 1, .white_elo = {}, .plies = {{shared_hash, 8}}},
                                   {.id = 50, .result = 1, .white_elo = {}, .plies = {{shared_hash, 8}}}});
        REQUIRE(other.apply_metadata_overlay(std::vector {retirement(2U)}).has_value());
        auto const appended = set->append(std::move(other));
        REQUIRE_FALSE(appended.has_value());
        CHECK(appended.error() == motif::db::error_code::duplicate);
        CHECK(set->segment_count() == 3U);
    }
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("postings_segment_set for_each_summary merges segments in hash order like one reader", "[motif-db][postings_segment_set]")
{
    using entry = std::pair<std::uint64_t, std::tuple<std::uint64_t, std::uint32_t, std::uint16_t, std::uint16_t>>;
    auto const collect = [](auto const& source) -> std::vector<entry>
    {
        auto out = std::vector<entry> {};
        auto const scanned = source.for_each_summary(
            [&out](zobrist_hash const hash, motif::db::position_postings_summary const& summary) -> motif::db::result<void>
            {
                out.emplace_back(hash.value,
                                 std::tuple {summary.occurrence_count, summary.distinct_game_count, summary.min_ply, summary.max_ply});
                return {};
            });
        REQUIRE(scanned.has_value());
        return out;
    };
    auto state = fixture {};
    CHECK(collect(*state.set) == collect(*state.oracle));
    CHECK(collect(*state.set).size() == 4U);

    auto const chain = std::vector {retirement(3U), retirement(20U), retirement(25U)};
    REQUIRE(state.oracle->apply_metadata_overlay(chain).has_value());
    REQUIRE(state.set->apply_metadata_overlay(chain).has_value());
    CHECK(collect(*state.set) == collect(*state.oracle));

    // A visitor error ends the scan and is the result.
    auto seen = 0;
    auto const stopped = state.set->for_each_summary(
        [&seen](zobrist_hash, motif::db::position_postings_summary const&) -> motif::db::result<void>
        {
            ++seen;
            return tl::unexpected {motif::db::error_code::not_found};
        });
    REQUIRE_FALSE(stopped.has_value());
    CHECK(stopped.error() == motif::db::error_code::not_found);
    CHECK(seen == 1);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("postings_segment_set for_each_summary holds only bounded batches for many hashes", "[motif-db][postings_segment_set]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- hash counts and plies are the generated data.
    auto const dir = temporary_directory {};
    // Enough hashes that every scan fills several hand-over batches and blocks on the bounded queue.
    constexpr auto hash_count = std::uint64_t {20'000};
    auto readers = std::vector<position_postings> {};
    auto all = std::vector<game_spec> {};
    for (auto segment = std::uint32_t {0}; segment < 3U; ++segment) {
        auto game = game_spec {.id = 100U + segment, .result = 0, .white_elo = {}, .plies = {}};
        for (auto hash = std::uint64_t {1}; hash <= hash_count; ++hash) {
            if (hash % 3U != segment && hash % 5U != 0U) {
                continue;
            }
            game.plies.push_back({hash, static_cast<std::uint16_t>(hash % 50U)});
        }
        readers.push_back(build_reader(dir.path("s" + std::to_string(segment)), {game}));
        all.push_back(std::move(game));
    }
    auto oracle = build_reader(dir.path("oracle"), all);
    auto set = postings_segment_set::create(std::move(readers));
    REQUIRE(set.has_value());

    auto expected = std::vector<std::pair<std::uint64_t, std::uint32_t>> {};
    REQUIRE(oracle
                .for_each_summary(
                    [&expected](zobrist_hash const hash, motif::db::position_postings_summary const& summary) -> motif::db::result<void>
                    {
                        expected.emplace_back(hash.value, summary.distinct_game_count);
                        return {};
                    })
                .has_value());
    auto got = std::vector<std::pair<std::uint64_t, std::uint32_t>> {};
    REQUIRE(set->for_each_summary(
                   [&got](zobrist_hash const hash, motif::db::position_postings_summary const& summary) -> motif::db::result<void>
                   {
                       got.emplace_back(hash.value, summary.distinct_game_count);
                       return {};
                   })
                .has_value());
    CHECK(got == expected);

    // Stopping early with producers blocked must not hang.
    auto seen = std::size_t {0};
    auto const stopped = set->for_each_summary(
        [&seen](zobrist_hash, motif::db::position_postings_summary const&) -> motif::db::result<void>
        {
            if (++seen == 10U) {
                return tl::unexpected {motif::db::error_code::invalid_argument};
            }
            return {};
        });
    REQUIRE_FALSE(stopped.has_value());
    CHECK(seen == 10U);
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("postings_segment_set accepts the empty segment of a new database and takes the first populated one",
          "[motif-db][postings_segment_set]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- game ids, plies and ratings are the fixture data.
    auto const dir = temporary_directory {};
    auto const hash = zobrist_hash {shared_hash};
    auto const empty_reader = [&dir](std::string const& name) -> position_postings
    {
        auto postings = position_postings {dir.path(name)};
        REQUIRE(postings.finalize().has_value());
        auto reader = position_postings {dir.path(name)};
        REQUIRE(reader.open().has_value());
        return reader;
    };

    auto set = postings_segment_set::create(empty_reader("empty"));
    REQUIRE(set.has_value());
    CHECK(set->segment_count() == 1U);
    CHECK(set->indexed_game_count() == 0U);
    CHECK(set->retired_game_count() == 0U);
    CHECK(set->occurrences(hash)->empty());
    CHECK(set->distinct_game_ids(hash)->empty());
    CHECK_FALSE(set->summary(hash)->has_value());
    CHECK_FALSE(set->metadata_for(game_id {1U}).has_value());
    CHECK(set->for_each_summary([](zobrist_hash, motif::db::position_postings_summary const&) -> motif::db::result<void> { return {}; })
              .has_value());
    CHECK(set->apply_metadata_overlay(std::span<motif::db::position_metadata_after_image const> {}).has_value());
    auto const unknown = set->prepare_metadata_update(edit(1U, 1, std::nullopt));
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error() == motif::db::error_code::not_found);
    CHECK(set->apply_metadata_overlay(std::vector {retirement(1U)}).error() == motif::db::error_code::io_failure);

    // An unopened reader is still not an empty one.
    auto unopened = position_postings {dir.path("unopened")};
    auto const unopened_appended = set->append(std::move(unopened));
    CHECK(unopened_appended.error() == motif::db::error_code::invalid_argument);

    SECTION("the first populated segment replaces the empty one")
    {
        auto populated = build_reader(dir.path("one"), {{.id = 3, .result = 1, .white_elo = 2000, .plies = {{shared_hash, 2}}}});
        auto const replaced = set->replace(0U, 1U, std::move(populated));
        REQUIRE(replaced.has_value());
        CHECK(set->segment_count() == 1U);
        CHECK(set->indexed_game_count() == 1U);
        CHECK(set->occurrences(hash)->size() == 1U);
    }
    SECTION("the first populated segment may also be appended after it, and ordering then ignores the empty one")
    {
        auto first = build_reader(dir.path("one"), {{.id = 3, .result = 1, .white_elo = 2000, .plies = {{shared_hash, 2}}}});
        auto const first_appended = set->append(std::move(first));
        REQUIRE(first_appended.has_value());
        CHECK(set->segment_count() == 2U);
        auto second = build_reader(dir.path("two"), {{.id = 9, .result = 0, .white_elo = {}, .plies = {{shared_hash, 4}}}});
        auto const second_appended = set->append(std::move(second));
        REQUIRE(second_appended.has_value());
        auto lower = build_reader(dir.path("lower"), {{.id = 2, .result = 0, .white_elo = {}, .plies = {{shared_hash, 4}}}});
        auto const lower_appended = set->append(std::move(lower));
        CHECK(lower_appended.error() == motif::db::error_code::invalid_argument);
        CHECK(*set->distinct_game_ids(hash) == std::vector<game_id> {{3U}, {9U}});
        CHECK(set->metadata_for(game_id {9U}).has_value());
        CHECK(set->for_each_summary([](zobrist_hash, motif::db::position_postings_summary const&) -> motif::db::result<void> { return {}; })
                  .has_value());
        auto const slot = set->prepare_metadata_update(edit(9U, 1, std::nullopt));
        REQUIRE(slot.has_value());
        CHECK(slot->segment == 2U);
    }
    SECTION("an empty segment may be appended to a populated set")
    {
        auto first = build_reader(dir.path("one"), {{.id = 3, .result = 1, .white_elo = 2000, .plies = {{shared_hash, 2}}}});
        auto populated = postings_segment_set::create(std::move(first));
        REQUIRE(populated.has_value());
        REQUIRE(populated->append(empty_reader("empty2")).has_value());
        CHECK(populated->segment_count() == 2U);
        CHECK(populated->occurrences(hash)->size() == 1U);
    }
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

TEST_CASE("postings_segment_set candidates share readers without leaking structure or edits", "[motif-db][postings_segment_set]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- game ids, plies and ratings are the fixture data.
    auto state = fixture {};
    auto const hash = zobrist_hash {shared_hash};
    auto const before = keys(*state.set->occurrences(hash));
    auto const& first_reader = state.set->segment(0);

    auto candidate = state.set->share();
    CHECK(candidate.is_candidate());
    CHECK(candidate.segment_count() == 3U);
    CHECK(&candidate.segment(0) == &first_reader);  // no reader was reloaded or copied

    auto next = build_reader(state.dir.path("next"), {{.id = 40, .result = 1, .white_elo = 1800, .plies = {{shared_hash, 8}}}});
    auto const appended_next = candidate.append(std::move(next));
    REQUIRE(appended_next.has_value());
    CHECK(candidate.segment_count() == 4U);
    CHECK(candidate.occurrences(hash)->size() == before.size() + 1U);
    // The source keeps its own list and answers.
    CHECK(state.set->segment_count() == 3U);
    CHECK(keys(*state.set->occurrences(hash)) == before);

    SECTION("a rejected append leaves the candidate and the source as they were")
    {
        auto overlapping = build_reader(state.dir.path("overlap"), {{.id = 40, .result = 1, .white_elo = {}, .plies = {{shared_hash, 8}}}});
        auto const appended_overlap = candidate.append(std::move(overlapping));
        CHECK(appended_overlap.error() == motif::db::error_code::duplicate);
        CHECK(candidate.segment_count() == 4U);
        CHECK(state.set->segment_count() == 3U);
    }
    SECTION("a candidate refuses metadata edits, so nothing done to it can reach the source")
    {
        CHECK(candidate.apply_metadata_overlay(std::vector {retirement(1U)}).error() == motif::db::error_code::invalid_argument);
        CHECK(candidate.prepare_metadata_update(retirement(1U)).error() == motif::db::error_code::invalid_argument);
        CHECK(state.set->retired_game_count() == 0U);
    }
    SECTION("dropping the candidate leaves the source editable and unchanged")
    {
        candidate = state.set->share();  // the staged list is discarded
        candidate = postings_segment_set::create(
                        build_reader(state.dir.path("other"), {{.id = 90, .result = 0, .white_elo = {}, .plies = {{shared_hash, 1}}}}))
                        .value();
        CHECK(state.set->apply_metadata_overlay(std::vector {retirement(1U)}).has_value());
        CHECK(state.set->retired_game_count() == 1U);
    }
    SECTION("promote makes the candidate the editable successor")
    {
        candidate.promote();
        CHECK_FALSE(candidate.is_candidate());
        REQUIRE(candidate.apply_metadata_overlay(std::vector {retirement(1U), retirement(40U)}).has_value());
        CHECK(candidate.retired_game_count() == 2U);
        CHECK(candidate.occurrences(hash)->size() == before.size() + 1U - 1U - 2U);  // games 40 (1 row) and 1 (2 rows) are gone
    }
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

TEST_CASE("postings_segment_set with_appended and with_replaced build candidates and leave the source alone",
          "[motif-db][postings_segment_set]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- game ids, plies and ratings are the fixture data.
    auto state = fixture {};
    auto const hash = zobrist_hash {shared_hash};
    auto const before = keys(*state.set->occurrences(hash));

    auto next = build_reader(state.dir.path("next"), {{.id = 40, .result = 1, .white_elo = 1800, .plies = {{shared_hash, 8}}}});
    auto appended = state.set->with_appended(std::move(next));
    REQUIRE(appended.has_value());
    CHECK(appended->is_candidate());
    CHECK(appended->segment_count() == 4U);
    CHECK(&appended->segment(2) == &state.set->segment(2));

    auto bad = build_reader(state.dir.path("bad"), {{.id = 25, .result = 1, .white_elo = {}, .plies = {{shared_hash, 8}}}});
    auto const rejected = state.set->with_appended(std::move(bad));
    CHECK(rejected.error() == motif::db::error_code::duplicate);
    CHECK(bad.indexed_game_count() == 1U);  // NOLINT(bugprone-use-after-move,hicpp-invalid-access-moved) -- a rejected reader stays intact

    auto merged = build_reader(state.dir.path("merged"), flatten({state.specs[0], state.specs[1]}));
    auto replaced = state.set->with_replaced(0U, 2U, std::move(merged));
    REQUIRE(replaced.has_value());
    CHECK(replaced->segment_count() == 2U);
    CHECK(keys(*replaced->occurrences(hash)) == before);

    CHECK(state.set->segment_count() == 3U);
    CHECK(keys(*state.set->occurrences(hash)) == before);
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

TEST_CASE("postings_segment_set create rejects nothing-to-hold and bad orders", "[motif-db][postings_segment_set]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- game ids, plies and ratings are the fixture data.
    auto const dir = temporary_directory {};
    CHECK(postings_segment_set::create(std::vector<position_postings> {}).error() == motif::db::error_code::invalid_argument);

    auto readers = std::vector<position_postings> {};
    readers.push_back(build_reader(dir.path("late"), {{.id = 9, .result = 0, .white_elo = {}, .plies = {{shared_hash, 1}}}}));
    readers.push_back(build_reader(dir.path("early"), {{.id = 2, .result = 0, .white_elo = {}, .plies = {{shared_hash, 1}}}}));
    auto const created = postings_segment_set::create(std::move(readers));
    REQUIRE_FALSE(created.has_value());
    CHECK(created.error() == motif::db::error_code::invalid_argument);
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("postings_segment_set replace swaps a run of segments for a merged reader", "[motif-db][postings_segment_set]")
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- game ids, plies and ratings are the fixture data.
    auto state = fixture {};
    REQUIRE(state.set->apply_metadata_overlay(std::vector {retirement(3U), retirement(11U)}).has_value());

    // A merged reader over the live games of segments 0 and 1 (ids 1, 2, 10, 14).
    auto merged_games = std::vector<game_spec> {};
    for (auto const index : {0U, 1U}) {
        for (auto const& game : state.specs[index]) {
            if (game.id != 3U && game.id != 11U) {
                merged_games.push_back(game);
            }
        }
    }
    auto merged = build_reader(state.dir.path("merged"), merged_games);

    SECTION("a range out of bounds or empty is rejected")
    {
        auto const empty_range = state.set->replace(0U, 0U, std::move(merged));
        // NOLINTNEXTLINE(bugprone-use-after-move,hicpp-invalid-access-moved) -- a rejected replace leaves the reader intact
        auto const past_end = state.set->replace(2U, 2U, std::move(merged));
        CHECK(empty_range.error() == motif::db::error_code::invalid_argument);
        CHECK(past_end.error() == motif::db::error_code::invalid_argument);
    }
    SECTION("a merged reader overlapping a retained segment is rejected")
    {
        auto overlapping = build_reader(state.dir.path("overlap"), {{.id = 21, .result = 1, .white_elo = {}, .plies = {{shared_hash, 8}}}});
        auto const replaced = state.set->replace(0U, 2U, std::move(overlapping));
        REQUIRE_FALSE(replaced.has_value());
        CHECK(replaced.error() == motif::db::error_code::duplicate);
        CHECK(state.set->segment_count() == 3U);
    }
    SECTION("a valid replacement keeps the live answers")
    {
        auto const before = state.set->occurrences(zobrist_hash {shared_hash});
        REQUIRE(before.has_value());
        // NOLINTNEXTLINE(bugprone-use-after-move,hicpp-invalid-access-moved) -- each SECTION runs on its own pass with a fresh reader
        auto const replaced_all = state.set->replace(0U, 2U, std::move(merged));
        REQUIRE(replaced_all.has_value());
        CHECK(state.set->segment_count() == 2U);
        auto const after = state.set->occurrences(zobrist_hash {shared_hash});
        REQUIRE(after.has_value());
        CHECK(keys(*after) == keys(*before));
        CHECK(state.set->retired_game_count() == 0U);
    }
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("postings_segment_set reports a corrupt segment block whichever page the query asks for", "[motif-db][postings_segment_set]")
{
    auto const dir = temporary_directory {};
    auto const bad_path = dir.path("bad");
    auto readers = std::vector<position_postings> {};
    readers.push_back(
        build_reader(dir.path("good"), {{.id = 1, .result = 0, .white_elo = {}, .plies = {{shared_hash, 1}, {shared_hash, 2}}}}));
    {
        // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- fixture data
        auto bad = build_reader(bad_path, {{.id = 5, .result = 0, .white_elo = {}, .plies = {{shared_hash, 1}}}});
    }
    {
        // The only posting block starts right after the 88-byte header: [game id delta][ply count][first ply].
        // Zeroing the ply count is a framing error the reader only finds when it decodes the block.
        auto bytes = std::vector<char> {};
        {
            std::ifstream input {bad_path, std::ios::binary};
            bytes.assign(std::istreambuf_iterator<char> {input}, std::istreambuf_iterator<char> {});
        }
        constexpr auto ply_count_offset = std::size_t {89};
        REQUIRE(bytes.size() > ply_count_offset);
        bytes[ply_count_offset] = 0;
        std::ofstream output {bad_path, std::ios::binary | std::ios::trunc};
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    auto bad = position_postings {bad_path};
    REQUIRE(bad.open().has_value());
    readers.push_back(std::move(bad));
    auto set = postings_segment_set::create(std::move(readers));
    REQUIRE(set.has_value());

    auto const key = zobrist_hash {shared_hash};
    // The first segment alone satisfies these pages; the second must still be decoded.
    for (auto const& [limit, offset] : {std::pair {std::size_t {1}, std::size_t {0}},
                                        std::pair {std::size_t {0}, std::size_t {0}},
                                        std::pair {std::size_t {1}, std::size_t {2}},
                                        std::pair {std::size_t {1}, std::size_t {50}}})
    {
        auto const page = set->occurrences(key, limit, offset);
        REQUIRE_FALSE(page.has_value());
        CHECK(page.error() == motif::db::error_code::schema_mismatch);
    }
    CHECK_FALSE(set->distinct_game_ids(key, 1U, 0U).has_value());
    CHECK_FALSE(set->first_occurrences(key, std::vector<game_id> {{1U}}).has_value());
}
