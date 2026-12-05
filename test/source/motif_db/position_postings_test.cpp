#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "motif/db/position_postings.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chesslib/board/board.hpp>
#include <chesslib/board/move_codec.hpp>
#include <chesslib/util/san.hpp>

#include "motif/db/database_manager.hpp"
#include "motif/db/error.hpp"
#include "motif/db/fault_injection.hpp"

namespace
{

class temporary_file
{
  public:
    temporary_file()
    {
        // Reserve a directory atomically instead of merely hoping a random
        // filename is unique: ctest runs many TEST_CASEs from this file as
        // separate concurrent processes under -j, and every one of them
        // constructs a temporary_file. std::filesystem::create_directory
        // is atomic (POSIX mkdir / Win32 CreateDirectory), so a collision
        // is detected and retried instead of silently overwriting another
        // process's file. The device is constructed once and reused across
        // retries: a fresh std::random_device per iteration is permitted by
        // the standard to be deterministic, which could otherwise spin on
        // the same losing directory forever.
        std::random_device rng;
        std::filesystem::path dir;
        for (;;) {
            dir = std::filesystem::temp_directory_path() / ("motif-position-postings-test-" + std::to_string(rng()));
            if (std::filesystem::create_directory(dir)) {
                break;
            }
        }
        try {
            dir_ = dir;
            path_ = dir / "postings.idx";
        } catch (...) {
            std::error_code remove_error;
            std::filesystem::remove_all(dir, remove_error);
            throw;
        }
    }

    ~temporary_file()
    {
        std::error_code remove_error;
        std::filesystem::remove_all(dir_, remove_error);
    }

    temporary_file(temporary_file const&) = delete;
    auto operator=(temporary_file const&) -> temporary_file& = delete;
    temporary_file(temporary_file&&) = delete;
    auto operator=(temporary_file&&) -> temporary_file& = delete;

    [[nodiscard]] auto path() const -> std::filesystem::path const& { return path_; }

  private:
    std::filesystem::path dir_;
    std::filesystem::path path_;
};

auto row(std::uint64_t hash, std::uint32_t game_key, std::uint16_t ply) -> motif::db::position_row
{
    return {.zobrist_hash = motif::db::zobrist_hash {hash},
            .game_id = motif::db::game_id {game_key},
            .ply = ply,
            .encoded_move = 0U,
            .result = 0,
            .white_elo = {},
            .black_elo = {}};
}

auto hash_after_sans(std::initializer_list<char const*> sans) -> motif::db::zobrist_hash
{
    auto board = chesslib::board {};
    for (auto const* san : sans) {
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
    for (auto const* san : sans) {
        auto move = chesslib::san::from_string(board, san);
        REQUIRE(move.has_value());
        moves.push_back(chesslib::codec::encode(*move));
        chesslib::move_maker maker {board, *move};
        maker.make();
    }
    return moves;
}

auto make_game(std::initializer_list<char const*> sans,
               std::string white_name,
               std::string black_name,
               std::optional<std::int32_t> white_elo = std::nullopt,
               std::optional<std::int32_t> black_elo = std::nullopt) -> motif::db::game
{
    return {.white = {.name = std::move(white_name), .elo = white_elo, .title = std::nullopt, .country = std::nullopt},
            .black = {.name = std::move(black_name), .elo = black_elo, .title = std::nullopt, .country = std::nullopt},
            .event_details = std::nullopt,
            .date = std::nullopt,
            .result = "1-0",
            .eco = std::nullopt,
            .moves = encode_moves(sans),
            .extra_tags = {},
            .provenance = {}};
}

auto read_whole_file(std::filesystem::path const& path) -> std::vector<char>
{
    std::ifstream input {path, std::ios::binary};
    return {std::istreambuf_iterator<char> {input}, std::istreambuf_iterator<char> {}};
}

void write_whole_file(std::filesystem::path const& path, std::span<char const> bytes)
{
    std::ofstream output {path, std::ios::binary | std::ios::trunc};
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// Version-6 fixed-header byte offsets, mirroring the stable header layout in
// plans/compact-position-postings.md ("Header"). Used only to hand-corrupt a
// known-valid artifact for negative (corruption-rejection) tests.
constexpr auto header_offset_magic = std::size_t {0};
constexpr auto header_offset_version = std::size_t {8};
constexpr auto header_offset_header_size = std::size_t {12};
constexpr auto header_offset_metadata_offset = std::size_t {40};
constexpr auto header_offset_directory_offset = std::size_t {56};
constexpr auto header_size = std::size_t {88};

constexpr auto byte_bits = std::size_t {8};
constexpr auto byte_mask = std::uint64_t {0xff};

template<typename Integer>
void patch_little_endian(std::vector<char>& bytes, std::size_t const offset, Integer const value)
{
    auto raw_value = static_cast<std::uint64_t>(value);
    for (std::size_t index = 0; index < sizeof(Integer); ++index) {
        bytes.at(offset + index) = static_cast<char>(raw_value & byte_mask);
        raw_value >>= byte_bits;
    }
}

template<typename Integer>
auto read_little_endian(std::span<char const> const bytes, std::size_t const offset) -> Integer
{
    auto value = std::uint64_t {0};
    for (std::size_t index = 0; index < sizeof(Integer); ++index) {
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[offset + index])) << (index * byte_bits);
    }
    return static_cast<Integer>(value);
}

// Builds a small, valid version-6 artifact (two games, a shared and a unique
// position) via the direct append()/finalize() path, used as the base for
// hand-corrupted negative tests.
auto build_small_valid_artifact(std::filesystem::path const& path) -> void
{
    auto postings = motif::db::position_postings {path};
    auto const rows = std::vector<motif::db::position_row> {
        row(0x1111, 1U, 0U),
        row(0x2222, 1U, 1U),
        row(0x1111, 2U, 0U),
    };
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());
}

auto fail_every_build(motif::db::fault::point const where, motif::db::fault::artifact_kind /*kind*/, std::uint64_t /*generation*/) noexcept
    -> motif::db::fault::fault_action
{
    return where == motif::db::fault::point::before_build ? motif::db::fault::fault_action::fail_io
                                                          : motif::db::fault::fault_action::proceed;
}

auto fail_artifact_rename(motif::db::fault::point const where,
                          motif::db::fault::artifact_kind /*kind*/,
                          std::uint64_t /*generation*/) noexcept -> motif::db::fault::fault_action
{
    return where == motif::db::fault::point::before_artifact_rename ? motif::db::fault::fault_action::fail_io
                                                                    : motif::db::fault::fault_action::proceed;
}

}  // namespace

TEST_CASE("position_postings preserves exact repeated occurrences across external merge", "[motif-db][position_postings]")
{
    temporary_file const file;
    constexpr auto target_hash = std::uint64_t {0x1234};
    auto postings = motif::db::position_postings {file.path(), 2U};
    auto const rows = std::vector<motif::db::position_row> {
        row(target_hash, 2U, 0U),
        row(0x5678, 4U, 1U),
        row(target_hash, 1U, 4U),
        row(target_hash, 1U, 0U),
        row(target_hash, 1U, 4U),
    };
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());

    auto reopened = motif::db::position_postings {file.path()};
    REQUIRE(reopened.open().has_value());
    auto matches = reopened.occurrences(motif::db::zobrist_hash {target_hash});
    REQUIRE(matches.has_value());
    REQUIRE(matches->size() == 3U);
    CHECK((*matches)[0].game_id == motif::db::game_id {1U});
    CHECK((*matches)[0].ply == 0U);
    CHECK((*matches)[1].game_id == motif::db::game_id {1U});
    CHECK((*matches)[1].ply == 4U);
    CHECK((*matches)[2].game_id == motif::db::game_id {2U});
    CHECK((*matches)[2].ply == 0U);
    auto const game_ids = reopened.distinct_game_ids(motif::db::zobrist_hash {target_hash});
    REQUIRE(game_ids.has_value());
    CHECK(*game_ids == std::vector<motif::db::game_id> {{1U}, {2U}});
    auto const summary = reopened.summary(motif::db::zobrist_hash {target_hash});
    REQUIRE(summary.has_value());
    REQUIRE(summary->has_value());
    auto const summary_value =
        summary.value_or(std::optional<motif::db::position_postings_summary> {}).value_or(motif::db::position_postings_summary {});
    CHECK(summary_value.distinct_game_count == 2U);
    CHECK(summary_value.min_ply == 0U);
    CHECK(summary_value.max_ply == 4U);
    auto const missing_summary = reopened.summary(motif::db::zobrist_hash {0x9999});
    REQUIRE(missing_summary.has_value());
    CHECK_FALSE(missing_summary->has_value());
    REQUIRE(reopened.occurrences(motif::db::zobrist_hash {0x9999}).has_value());
    CHECK(reopened.occurrences(motif::db::zobrist_hash {0x9999})->empty());
}

TEST_CASE("position_postings finalize fails when a spill run is truncated between append and finalize", "[motif-db][position_postings]")
{
    // A run is an 8-byte record count followed by 14-byte records; cut it on a record boundary (the silent case),
    // mid-record, and down to the bare count.
    constexpr auto header_bytes = std::uintmax_t {8};
    constexpr auto record_bytes = std::uintmax_t {14};
    auto const kept_bytes = GENERATE(std::uintmax_t {22}, std::uintmax_t {27}, std::uintmax_t {8});
    temporary_file const file;
    auto postings = motif::db::position_postings {file.path(), 2U};
    auto const rows = std::vector<motif::db::position_row> {
        row(0x1234, 1U, 0U),
        row(0x1234, 2U, 0U),
        row(0x5678, 3U, 1U),
    };
    REQUIRE(postings.append(rows).has_value());

    // Threshold 2 spilled the first two rows during append; the third is still buffered.
    auto const spill_path = std::filesystem::path {file.path().string() + ".spill0"};
    REQUIRE(std::filesystem::file_size(spill_path) == header_bytes + (2U * record_bytes));
    std::filesystem::resize_file(spill_path, kept_bytes);

    auto const finalized = postings.finalize();
    REQUIRE_FALSE(finalized.has_value());
    CHECK(finalized.error() == motif::db::error_code::io_failure);
    CHECK_FALSE(std::filesystem::exists(file.path()));
}

TEST_CASE("position_postings rejects queries before open", "[motif-db][position_postings]")
{
    temporary_file const file;
    auto postings = motif::db::position_postings {file.path()};
    auto const matches = postings.occurrences(motif::db::zobrist_hash {0x1234});
    REQUIRE_FALSE(matches.has_value());
    CHECK(matches.error() == motif::db::error_code::invalid_argument);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertions inflate test setup complexity.
TEST_CASE("position_postings built from SQLite replay matches hand-computed occurrences", "[motif-db][position_postings][oracle]")
{
    // Game A: 1.Nf3 Nc6 2.Ng1 Nb8 3.Nf3 -- a fully reversible knight shuffle
    // that returns to the exact starting position at ply 4, then repeats
    // 1.Nf3 at ply 5. So "after 1.Nf3" is reached twice within this one
    // game: at ply 1 and at ply 5. Game B: 1.Nf3, reaching the same
    // position once, at ply 1. These expected occurrences are computed by
    // hand from the fixed fixture below, independent of any postings-reader
    // or DuckDB code path.
    temporary_file const file;
    auto manager = motif::db::database_manager::create_scratch();
    REQUIRE(manager.has_value());
    REQUIRE(manager->insert_game(make_game({"Nf3", "Nc6", "Ng1", "Nb8", "Nf3"}, "White One", "Black One", 2700, 2650)).has_value());
    REQUIRE(manager->insert_game(make_game({"Nf3"}, "White Two", "Black Two", std::nullopt, 2400)).has_value());

    REQUIRE(motif::db::position_postings::build(manager->store(), file.path(), 2U).has_value());
    auto postings = motif::db::position_postings {file.path()};
    REQUIRE(postings.open().has_value());

    auto const target_hash = hash_after_sans({"Nf3"});
    auto const posting_matches = postings.occurrences(target_hash);
    REQUIRE(posting_matches.has_value());
    REQUIRE(posting_matches->size() == 3U);

    CHECK((*posting_matches)[0].game_id == motif::db::game_id {1U});
    CHECK((*posting_matches)[0].ply == 1U);
    CHECK((*posting_matches)[0].result == 1);
    CHECK((*posting_matches)[0].white_elo == std::optional<std::int16_t> {2700});
    CHECK((*posting_matches)[0].black_elo == std::optional<std::int16_t> {2650});

    CHECK((*posting_matches)[1].game_id == motif::db::game_id {1U});
    CHECK((*posting_matches)[1].ply == 5U);
    CHECK((*posting_matches)[1].result == 1);
    CHECK((*posting_matches)[1].white_elo == std::optional<std::int16_t> {2700});
    CHECK((*posting_matches)[1].black_elo == std::optional<std::int16_t> {2650});

    CHECK((*posting_matches)[2].game_id == motif::db::game_id {2U});
    CHECK((*posting_matches)[2].ply == 1U);
    CHECK((*posting_matches)[2].result == 1);
    CHECK_FALSE((*posting_matches)[2].white_elo.has_value());
    CHECK((*posting_matches)[2].black_elo == std::optional<std::int16_t> {2400});
}

TEST_CASE("database_manager uses persisted position postings for exact position matches", "[motif-db][position_postings]")
{
    constexpr auto patched_white_elo = std::int32_t {2600};
    constexpr auto elo_bucket_width = 100;
    temporary_file const file;
    auto const bundle_dir = file.path().parent_path() / "motif-position-postings-bundle";
    std::filesystem::remove_all(bundle_dir);
    auto manager = motif::db::database_manager::create(bundle_dir, "postings-search");
    REQUIRE(manager.has_value());
    REQUIRE(manager->insert_game(make_game({"Nf3", "Nc6", "Ng1", "Nb8", "Nf3"}, "White One", "Black One", 2700, 2650)).has_value());
    REQUIRE(manager->insert_game(make_game({"Nf3"}, "White Two", "Black Two", std::nullopt, 2400)).has_value());
    REQUIRE(manager->rebuild_position_postings().has_value());
    REQUIRE(manager->manifest().postings() != nullptr);
    CHECK(std::filesystem::exists(bundle_dir / manager->manifest().postings()->artifact.filename));
    CHECK(manager->manifest().covered_mutation_seq == manager->derived_index_status()->covered_mutation_seq);
    CHECK(manager->derived_index_status()->covered_mutation_seq
          == std::optional<std::uint64_t> {manager->derived_index_status()->mutation_seq});

    auto const target_hash = hash_after_sans({"Nf3"});
    auto const matches = manager->query_position_matches(target_hash);
    REQUIRE(matches.has_value());
    REQUIRE(matches->size() == 3U);
    CHECK((*matches)[0].game_id == motif::db::game_id {1U});
    CHECK((*matches)[0].ply == 1U);
    CHECK((*matches)[0].result == 1);
    CHECK((*matches)[0].white_elo == std::optional<std::int16_t> {2700});
    CHECK((*matches)[0].black_elo == std::optional<std::int16_t> {2650});
    CHECK((*matches)[1].game_id == motif::db::game_id {1U});
    CHECK((*matches)[1].ply == 5U);
    CHECK((*matches)[2].game_id == motif::db::game_id {2U});
    CHECK((*matches)[2].ply == 1U);
    CHECK_FALSE((*matches)[2].white_elo.has_value());
    CHECK((*matches)[2].black_elo == std::optional<std::int16_t> {2400});
    auto const requested_game_ids = std::array<motif::db::game_id, 2> {motif::db::game_id {1U}, motif::db::game_id {2U}};
    auto const first_matches = manager->query_position_first_matches(target_hash, requested_game_ids);
    REQUIRE(first_matches.has_value());
    REQUIRE(first_matches->size() == requested_game_ids.size());
    CHECK((*first_matches)[0].game_id == motif::db::game_id {1U});
    CHECK((*first_matches)[0].ply == 1U);
    CHECK((*first_matches)[1].game_id == motif::db::game_id {2U});
    CHECK((*first_matches)[1].ply == 1U);

    auto const no_requested_game_ids = std::array<motif::db::game_id, 0> {};
    auto const no_first_matches = manager->query_position_first_matches(target_hash, no_requested_game_ids);
    REQUIRE(no_first_matches.has_value());
    CHECK(no_first_matches->empty());
    {
        auto const generation_lock = manager->lock_generation();
        REQUIRE(manager->writer().begin_transaction().has_value());
        REQUIRE(manager->writer().insert(make_game({"d4"}, "White Three", "Black Three")).has_value());
        REQUIRE(manager->writer().commit_transaction().has_value());
    }
    auto const mismatched_first_matches = manager->query_position_first_matches(target_hash, requested_game_ids);
    CHECK_FALSE(mismatched_first_matches.has_value());
    REQUIRE(manager->rebuild_position_postings().has_value());

    REQUIRE(manager->set_manual_game_provenance(motif::db::game_id {1U}, std::nullopt, "new").has_value());
    auto patch = motif::db::game_patch {};
    patch.result = "0-1";
    patch.white_elo = motif::db::rating_patch::set(patched_white_elo);
    REQUIRE(manager->patch_game_metadata(motif::db::game_id {1U}, patch).has_value());
    // The patch is one atomic operation: the sequence advanced and a new snapshot covering it
    // committed together, so the postings stay available and already report the patched
    // metadata. The postings occurrence file is the very same artifact.
    auto const postings_file = manager->manifest().postings()->artifact.filename;
    CHECK(manager->derived_index_status()->postings_usable);
    CHECK(manager->manifest().postings()->artifact.filename == postings_file);
    auto const patched_game = manager->store().get(motif::db::game_id {1U});
    REQUIRE(patched_game.has_value());
    CHECK(patched_game->white.elo == std::optional<std::int32_t> {patched_white_elo});
    auto const incremental_matches = manager->query_position_matches(target_hash);
    REQUIRE(incremental_matches.has_value());
    CHECK((*incremental_matches)[0].result == -1);
    CHECK((*incremental_matches)[0].white_elo == std::optional<std::int16_t> {static_cast<std::int16_t>(patched_white_elo)});
    CHECK(manager->query_position_first_matches(target_hash, requested_game_ids).has_value());
    // A full rebuild of the edited canonical data answers identically.
    REQUIRE(manager->rebuild_position_postings().has_value());
    auto const patched_matches = manager->query_position_matches(target_hash);
    REQUIRE(patched_matches.has_value());
    CHECK((*patched_matches)[0].result == -1);
    CHECK((*patched_matches)[0].white_elo == std::optional<std::int16_t> {static_cast<std::int16_t>(patched_white_elo)});

    auto const paged = manager->query_position_matches(target_hash, 1U, 1U);
    REQUIRE(paged.has_value());
    REQUIRE(paged->size() == 1U);
    CHECK(paged->front().game_id == motif::db::game_id {1U});
    CHECK(paged->front().ply == 5U);

    manager->close();
    auto reopened = motif::db::database_manager::open(bundle_dir);
    REQUIRE(reopened.has_value());
    auto const reopened_matches = reopened->query_position_matches(target_hash);
    REQUIRE(reopened_matches.has_value());
    REQUIRE(reopened_matches->size() == 3U);
    CHECK((*reopened_matches)[0].game_id == motif::db::game_id {1U});
    CHECK((*reopened_matches)[0].ply == 1U);
    CHECK((*reopened_matches)[0].white_elo == std::optional<std::int16_t> {static_cast<std::int16_t>(patched_white_elo)});
    CHECK((*reopened_matches)[0].black_elo == std::optional<std::int16_t> {2650});
    auto const elo_distribution =
        reopened->query_elo_distribution(motif::db::zobrist_hash {chesslib::board {}.hash()}, {}, elo_bucket_width);
    REQUIRE(elo_distribution.has_value());
    REQUIRE(elo_distribution->size() == 1U);
    CHECK(elo_distribution->front().encoded_move == encode_moves({"Nf3"}).front());
    CHECK(elo_distribution->front().elo_bucket_floor == patched_white_elo);
    CHECK(elo_distribution->front().black_wins == 1U);
    CHECK(elo_distribution->front().game_count == 1U);
    auto filter = motif::db::search_filter {};
    filter.position = target_hash;
    filter.limit = motif::db::default_search_limit;
    auto const filtered_games = reopened->find_games(filter);
    REQUIRE(filtered_games.has_value());
    REQUIRE(filtered_games->games.size() == 2U);
    CHECK(filtered_games->games[0].id == motif::db::game_id {1U});
    CHECK(filtered_games->games[1].id == motif::db::game_id {2U});
    reopened->close();
    std::filesystem::remove_all(bundle_dir);
}

TEST_CASE("database_manager::query_position_matches does not overflow with a SIZE_MAX limit", "[motif-db][position_postings]")
{
    temporary_file const file;
    auto const bundle_dir = file.path().parent_path() / "motif-position-postings-overflow-bundle";
    std::filesystem::remove_all(bundle_dir);
    auto manager = motif::db::database_manager::create(bundle_dir, "overflow-search");
    REQUIRE(manager.has_value());
    REQUIRE(manager->insert_game(make_game({"Nf3", "Nc6", "Ng1", "Nb8", "Nf3"}, "White One", "Black One", 2700, 2650)).has_value());
    REQUIRE(manager->insert_game(make_game({"Nf3"}, "White Two", "Black Two", std::nullopt, 2400)).has_value());
    REQUIRE(manager->rebuild_position_postings().has_value());

    auto const target_hash = hash_after_sans({"Nf3"});
    // begin (1) + SIZE_MAX overflows before a std::min clamp if computed via
    // plain addition; the pagination window must still resolve correctly.
    auto const matches = manager->query_position_matches(target_hash, std::numeric_limits<std::size_t>::max(), 1U);
    REQUIRE(matches.has_value());
    REQUIRE(matches->size() == 2U);
    CHECK((*matches)[0].game_id == motif::db::game_id {1U});
    CHECK((*matches)[0].ply == 5U);
    CHECK((*matches)[1].game_id == motif::db::game_id {2U});
    CHECK((*matches)[1].ply == 1U);

    manager->close();
    std::filesystem::remove_all(bundle_dir);
}

TEST_CASE("database_manager::position_summary reports valid, stale, and absent postings", "[motif-db][position_postings]")
{
    temporary_file const file;
    auto const bundle_dir = file.path().parent_path() / "motif-position-summary-bundle";
    std::filesystem::remove_all(bundle_dir);
    auto manager = motif::db::database_manager::create(bundle_dir, "summary-search");
    REQUIRE(manager.has_value());

    auto const target_hash = hash_after_sans({"Nf3"});

    // A new bundle publishes an empty postings snapshot at creation, so this
    // is a valid, current index that simply lacks the hash: success, no data.
    auto const before_build = manager->position_summary(target_hash);
    REQUIRE(before_build.has_value());
    CHECK_FALSE(before_build->has_value());

    REQUIRE(manager->insert_game(make_game({"Nf3", "Nc6", "Ng1", "Nb8", "Nf3"}, "White One", "Black One", 2700, 2650)).has_value());
    REQUIRE(manager->insert_game(make_game({"Nf3"}, "White Two", "Black Two", std::nullopt, 2400)).has_value());
    REQUIRE(manager->rebuild_position_postings().has_value());
    REQUIRE(manager->manifest().postings() != nullptr);

    // Valid postings, hash present.
    auto const valid = manager->position_summary(target_hash);
    REQUIRE(valid.has_value());
    REQUIRE(valid->has_value());
    CHECK(valid->value_or(motif::db::position_postings_summary {}).distinct_game_count == 2U);

    // Valid postings, hash absent from the index.
    auto const absent_hash = motif::db::zobrist_hash {0xDEAD'BEEFU};
    auto const absent = manager->position_summary(absent_hash);
    REQUIRE(absent.has_value());
    CHECK_FALSE(absent->has_value());

    // Postings now stale: another game lands without a postings rebuild. The
    // answer is an error, never "hash absent" -- unavailable coverage must not
    // masquerade as no data.
    {
        auto const scope = manager->lock_generation();
        REQUIRE(manager->writer().begin_transaction().has_value());
        REQUIRE(manager->writer().insert(make_game({"Nf3"}, "White Three", "Black Three", std::nullopt, std::nullopt)).has_value());
        REQUIRE(manager->writer().commit_transaction().has_value());
    }
    auto const stale = manager->position_summary(target_hash);
    REQUIRE_FALSE(stale.has_value());
    CHECK(stale.error() == motif::db::error_code::io_failure);

    manager->close();
    std::filesystem::remove_all(bundle_dir);
}

// NOLINTBEGIN(readability-function-cognitive-complexity) -- Catch2 assertions inflate failure-injection setup complexity.
TEST_CASE("database_manager::rebuild_position_postings leaves the prior generation intact when publication fails",
          "[motif-db][position_postings]")
{
    temporary_file const file;
    auto const bundle_dir = file.path().parent_path() / "motif-position-postings-publish-fail-bundle";
    std::filesystem::remove_all(bundle_dir);
    auto manager = motif::db::database_manager::create(bundle_dir, "publish-fail-search");
    REQUIRE(manager.has_value());

    REQUIRE(manager->insert_game(make_game({"Nf3", "Nc6", "Ng1", "Nb8", "Nf3"}, "White One", "Black One", 2700, 2650)).has_value());
    REQUIRE(manager->rebuild_position_postings().has_value());
    REQUIRE(manager->manifest().postings() != nullptr);
    auto const original_filename = manager->manifest().postings()->artifact.filename;
    auto const original_generation = manager->manifest().publication_generation;
    auto const original_path = bundle_dir / original_filename;
    REQUIRE(std::filesystem::exists(original_path));

    auto const target_hash = hash_after_sans({"Nf3"});
    auto const before = manager->query_position_matches(target_hash);
    REQUIRE(before.has_value());
    REQUIRE(before->size() == 2U);

    // Fail the next publication at the artifact rename without changing
    // canonical SQLite.
    {
        motif::db::fault::scoped_hook const hook {fail_artifact_rename};
        auto const rebuild_res = manager->rebuild_position_postings();
        REQUIRE_FALSE(rebuild_res.has_value());
    }

    // The snapshot, the file it names, and the live in-memory reader are all
    // still the original generation.
    REQUIRE(manager->manifest().postings() != nullptr);
    CHECK(manager->manifest().postings()->artifact.filename == original_filename);
    CHECK(manager->manifest().publication_generation == original_generation);
    CHECK(std::filesystem::exists(original_path));

    // No orphaned unpublished-generation file left behind.
    for (auto const& entry : std::filesystem::directory_iterator {bundle_dir}) {
        auto const name = entry.path().filename().string();
        if (name.starts_with("positions.postings.") && name != original_filename) {
            FAIL("unexpected leftover postings file: " << name);
        }
    }

    // The old file remains queryable because canonical SQLite did not change.
    auto const after_failed_publish = manager->query_position_matches(target_hash);
    REQUIRE(after_failed_publish.has_value());
    CHECK(after_failed_publish->size() == 2U);

    // A retry uses a fresh unique name, succeeds, and supersedes the original.
    REQUIRE(manager->rebuild_position_postings().has_value());
    REQUIRE(manager->manifest().postings() != nullptr);
    CHECK(manager->manifest().postings()->artifact.filename != original_filename);
    CHECK(manager->manifest().publication_generation == original_generation + 1U);
    CHECK_FALSE(std::filesystem::exists(original_path));
    auto const after_retry = manager->query_position_matches(target_hash);
    REQUIRE(after_retry.has_value());
    CHECK(after_retry->size() == 2U);

    manager->close();
    std::filesystem::remove_all(bundle_dir);
}

// NOLINTEND(readability-function-cognitive-complexity)

TEST_CASE("database_manager::open skips rebuilding when the published snapshot covers the canonical sequence",
          "[motif-db][position_postings]")
{
    temporary_file const file;
    auto const bundle_dir = file.path().parent_path() / "motif-postings-skip-rebuild-bundle";
    std::filesystem::remove_all(bundle_dir);
    {
        auto manager = motif::db::database_manager::create(bundle_dir, "postings-skip-rebuild");
        REQUIRE(manager.has_value());
        REQUIRE(manager->insert_game(make_game({"Nf3"}, "White One", "Black One", 2700, 2650)).has_value());
        REQUIRE(manager->rebuild_position_postings().has_value());
        auto const generation_before = manager->manifest().publication_generation;
        auto const filename_before = manager->manifest().postings()->artifact.filename;
        manager->close();

        // Even with the cache gone (an "unclean shutdown" leaves no marker that
        // matters), SQLite's snapshot row proves coverage: the reopen must not
        // build anything. A hook that fails every build makes any replay fatal.
        REQUIRE(std::filesystem::remove(bundle_dir / "manifest.json"));
        motif::db::fault::scoped_hook const hook {fail_every_build};

        auto reopened = motif::db::database_manager::open(bundle_dir);
        REQUIRE(reopened.has_value());
        CHECK(reopened->manifest().publication_generation == generation_before);
        REQUIRE(reopened->manifest().postings() != nullptr);
        CHECK(reopened->manifest().postings()->artifact.filename == filename_before);
        auto const target_hash = hash_after_sans({"Nf3"});
        auto const matches = reopened->query_position_matches(target_hash);
        REQUIRE(matches.has_value());
        REQUIRE(matches->size() == 1U);
        CHECK((*matches)[0].game_id == motif::db::game_id {1U});

        reopened->close();
    }
    std::filesystem::remove_all(bundle_dir);
}

// ── Directory-block boundaries, pagination, and the sorted summary stream ──

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- exercises every directory-block-boundary hash count in one case.
TEST_CASE("position_postings directory block boundaries at 255, 256, and 257 hashes", "[motif-db][position_postings]")
{
    constexpr auto hash_base = std::uint64_t {0x1'0000'0000};
    constexpr auto ply_modulus = std::uint32_t {1000};
    constexpr auto block_size = std::uint32_t {256};
    constexpr auto last_index_in_first_block = block_size - 1U;
    for (auto const hash_count : {block_size - 1U, block_size, block_size + 1U}) {
        temporary_file const file;
        auto postings = motif::db::position_postings {file.path()};
        std::vector<motif::db::position_row> rows;
        rows.reserve(hash_count);
        for (std::uint32_t index = 0; index < hash_count; ++index) {
            rows.push_back(row(hash_base + index, 1U, static_cast<std::uint16_t>(index % ply_modulus)));
        }
        REQUIRE(postings.append(rows).has_value());
        REQUIRE(postings.finalize().has_value());

        auto reopened = motif::db::position_postings {file.path()};
        REQUIRE(reopened.open().has_value());

        // First hash, the hash straddling the 256-entry block boundary (when
        // present), and the last hash must all resolve correctly regardless
        // of which compressed directory block holds them.
        for (auto const index : {std::uint32_t {0}, last_index_in_first_block, block_size, hash_count - 1U}) {
            if (index >= hash_count) {
                continue;
            }
            auto const hash = motif::db::zobrist_hash {hash_base + index};
            auto const matches = reopened.occurrences(hash);
            REQUIRE(matches.has_value());
            REQUIRE(matches->size() == 1U);
            CHECK((*matches)[0].ply == index % ply_modulus);
            auto const summary = reopened.summary(hash);
            REQUIRE(summary.has_value());
            REQUIRE(summary->has_value());
            CHECK(summary->value_or(motif::db::position_postings_summary {}).distinct_game_count == 1U);
        }
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- exercises every pagination boundary in one case.
TEST_CASE("position_postings occurrences pagination boundaries", "[motif-db][position_postings]")
{
    temporary_file const file;
    constexpr auto target_hash = std::uint64_t {0xabcd};
    constexpr auto game_count = std::uint32_t {5};
    auto postings = motif::db::position_postings {file.path()};
    std::vector<motif::db::position_row> rows;
    rows.reserve(game_count);
    for (std::uint32_t index = 0; index < game_count; ++index) {
        rows.push_back(row(target_hash, index + 1U, 0U));
    }
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());

    auto reopened = motif::db::position_postings {file.path()};
    REQUIRE(reopened.open().has_value());
    auto const hash = motif::db::zobrist_hash {target_hash};

    // Zero limit is unbounded.
    auto const all = reopened.occurrences(hash, 0U, 0U);
    REQUIRE(all.has_value());
    CHECK(all->size() == 5U);

    // limit == 1.
    auto const one = reopened.occurrences(hash, 1U, 0U);
    REQUIRE(one.has_value());
    REQUIRE(one->size() == 1U);
    CHECK(one->front().game_id == motif::db::game_id {1U});

    // limit == exact remaining count.
    auto const exact = reopened.occurrences(hash, 5U, 0U);
    REQUIRE(exact.has_value());
    CHECK(exact->size() == 5U);

    // limit beyond the count clamps to what remains.
    auto const beyond = reopened.occurrences(hash, 100U, 3U);
    REQUIRE(beyond.has_value());
    REQUIRE(beyond->size() == 2U);
    CHECK(beyond->front().game_id == motif::db::game_id {4U});

    // offset at exactly the count returns empty, not an error.
    auto const at_count = reopened.occurrences(hash, 0U, 5U);
    REQUIRE(at_count.has_value());
    CHECK(at_count->empty());

    // offset == SIZE_MAX must not overflow the begin/remaining computation.
    auto const max_offset = reopened.occurrences(hash, 0U, std::numeric_limits<std::size_t>::max());
    REQUIRE(max_offset.has_value());
    CHECK(max_offset->empty());
}

TEST_CASE("position_postings first_occurrences returns only requested games at their earliest ply", "[motif-db][position_postings]")
{
    temporary_file const file;
    constexpr auto target_hash = std::uint64_t {0xabcd};
    auto postings = motif::db::position_postings {file.path()};
    auto const rows = std::vector<motif::db::position_row> {
        row(target_hash, 1U, 1U),
        row(target_hash, 1U, 5U),
        row(target_hash, 2U, 3U),
        row(target_hash, 3U, 2U),
    };
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());

    auto reopened = motif::db::position_postings {file.path()};
    REQUIRE(reopened.open().has_value());
    auto const requested = std::vector<motif::db::game_id> {motif::db::game_id {3U}, motif::db::game_id {1U}};
    auto const matches = reopened.first_occurrences(motif::db::zobrist_hash {target_hash}, requested);

    REQUIRE(matches.has_value());
    REQUIRE(matches->size() == 2U);
    CHECK((*matches)[0].game_id == motif::db::game_id {1U});
    CHECK((*matches)[0].ply == 1U);
    CHECK((*matches)[1].game_id == motif::db::game_id {3U});
    CHECK((*matches)[1].ply == 2U);
}

TEST_CASE("position_postings first_occurrences handles empty and missing requested IDs", "[motif-db][position_postings]")
{
    temporary_file const file;
    constexpr auto target_hash = std::uint64_t {0xabcd};
    auto postings = motif::db::position_postings {file.path()};
    auto const rows = std::vector<motif::db::position_row> {row(target_hash, 1U, 2U)};
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());

    auto reopened = motif::db::position_postings {file.path()};
    REQUIRE(reopened.open().has_value());
    CHECK(
        reopened.first_occurrences(motif::db::zobrist_hash {target_hash}, {}).value_or(std::vector<motif::db::position_match> {}).empty());

    auto const requested = std::vector<motif::db::game_id> {motif::db::game_id {1U}, motif::db::game_id {99U}, motif::db::game_id {99U}};
    auto const matches = reopened.first_occurrences(motif::db::zobrist_hash {target_hash}, requested);
    REQUIRE(matches.has_value());
    REQUIRE(matches->size() == 1U);
    CHECK(matches->front().game_id == motif::db::game_id {1U});
    CHECK(matches->front().ply == 2U);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- checks the streamed order plus each summary field per hash.
TEST_CASE("position_postings for_each_summary streams every hash ascending and matches point summary()", "[motif-db][position_postings]")
{
    temporary_file const file;
    constexpr auto hash_low = std::uint64_t {0x100};
    constexpr auto hash_mid = std::uint64_t {0x200};
    constexpr auto hash_high = std::uint64_t {0x300};
    auto postings = motif::db::position_postings {file.path()};
    std::vector<motif::db::position_row> rows {
        row(hash_high, 1U, 0U),
        row(hash_low, 1U, 1U),
        row(hash_low, 2U, 0U),
        row(hash_mid, 3U, 0U),
    };
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());

    auto reopened = motif::db::position_postings {file.path()};
    REQUIRE(reopened.open().has_value());

    std::vector<std::pair<std::uint64_t, motif::db::position_postings_summary>> streamed;
    auto const summary_visitor = [&streamed](motif::db::zobrist_hash const hash,
                                             motif::db::position_postings_summary const& summary) -> motif::db::result<void>
    {
        streamed.emplace_back(hash.value, summary);
        return {};
    };
    auto const stream_result = reopened.for_each_summary(summary_visitor);
    REQUIRE(stream_result.has_value());

    REQUIRE(streamed.size() == 3U);
    CHECK(streamed[0].first == hash_low);
    CHECK(streamed[1].first == hash_mid);
    CHECK(streamed[2].first == hash_high);
    for (auto const& [hash_value, streamed_summary] : streamed) {
        auto const point_summary = reopened.summary(motif::db::zobrist_hash {hash_value});
        REQUIRE(point_summary.has_value());
        REQUIRE(point_summary->has_value());
        auto const expected = point_summary->value_or(motif::db::position_postings_summary {});
        CHECK(streamed_summary.occurrence_count == expected.occurrence_count);
        CHECK(streamed_summary.distinct_game_count == expected.distinct_game_count);
        CHECK(streamed_summary.min_ply == expected.min_ply);
        CHECK(streamed_summary.max_ply == expected.max_ply);
    }
}

TEST_CASE("position_postings directory preserves wide hash deltas and repeated-game occurrence counts", "[motif-db][position_postings]")
{
    temporary_file const file;
    constexpr auto hash_low = std::uint64_t {0x100};
    constexpr auto hash_high = (std::uint64_t {1} << 56U) + hash_low;
    auto postings = motif::db::position_postings {file.path()};
    auto const rows = std::array {
        row(hash_low, 1U, 0U),
        row(hash_high, 1U, 1U),
        row(hash_high, 1U, 3U),
        row(hash_high, 2U, 2U),
    };
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());

    auto reopened = motif::db::position_postings {file.path()};
    REQUIRE(reopened.open().has_value());
    auto const summary = reopened.summary(motif::db::zobrist_hash {hash_high});
    REQUIRE(summary.has_value());
    REQUIRE(summary->has_value());
    auto const value = summary->value_or(motif::db::position_postings_summary {});
    CHECK(value.occurrence_count == 3U);
    CHECK(value.distinct_game_count == 2U);
    CHECK(value.min_ply == 1U);
    CHECK(value.max_ply == 3U);

    auto const occurrences = reopened.occurrences(motif::db::zobrist_hash {hash_high});
    REQUIRE(occurrences.has_value());
    REQUIRE(occurrences->size() == 3U);
    CHECK((*occurrences)[0].game_id == motif::db::game_id {1U});
    CHECK((*occurrences)[0].ply == 1U);
    CHECK((*occurrences)[1].game_id == motif::db::game_id {1U});
    CHECK((*occurrences)[1].ply == 3U);
    CHECK((*occurrences)[2].game_id == motif::db::game_id {2U});
    CHECK((*occurrences)[2].ply == 2U);
}

TEST_CASE("position_postings directory reopens a single-entry block", "[motif-db][position_postings]")
{
    temporary_file const file;
    constexpr auto only_hash = std::uint64_t {0x123456789abcdef0ULL};
    auto postings = motif::db::position_postings {file.path()};
    auto const rows = std::array {row(only_hash, 1U, 7U)};
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());

    auto reopened = motif::db::position_postings {file.path()};
    REQUIRE(reopened.open().has_value());
    auto const summary = reopened.summary(motif::db::zobrist_hash {only_hash});
    REQUIRE(summary.has_value());
    REQUIRE(summary->has_value());
    CHECK(summary->value_or(motif::db::position_postings_summary {}).occurrence_count == 1U);
}

// ── Lifecycle ──

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- checks every query API against the empty-index case.
TEST_CASE("position_postings builds and reopens an empty index", "[motif-db][position_postings]")
{
    temporary_file const file;
    auto postings = motif::db::position_postings {file.path()};
    REQUIRE(postings.finalize().has_value());

    auto reopened = motif::db::position_postings {file.path()};
    REQUIRE(reopened.open().has_value());
    CHECK(reopened.indexed_game_count() == 0U);
    auto const matches = reopened.occurrences(motif::db::zobrist_hash {0x1234});
    REQUIRE(matches.has_value());
    CHECK(matches->empty());
    auto const summary = reopened.summary(motif::db::zobrist_hash {0x1234});
    REQUIRE(summary.has_value());
    CHECK_FALSE(summary->has_value());
    std::size_t streamed_count = 0;
    auto const empty_index_visitor = [&streamed_count](motif::db::zobrist_hash,
                                                       motif::db::position_postings_summary const&) -> motif::db::result<void>
    {
        ++streamed_count;
        return {};
    };
    auto const stream_result = reopened.for_each_summary(empty_index_visitor);
    REQUIRE(stream_result.has_value());
    CHECK(streamed_count == 0U);
}

TEST_CASE("position_postings leaves no .spill*/.dirspool/.tmp temporaries after a successful build", "[motif-db][position_postings]")
{
    temporary_file const file;
    constexpr auto row_count = std::uint32_t {20};
    constexpr auto hash_base = std::uint64_t {0x9000};
    // A tiny spill threshold forces several spill runs and a multi-block
    // directory spool, so the cleanup path has real temporaries to remove.
    auto postings = motif::db::position_postings {file.path(), 2U};
    std::vector<motif::db::position_row> rows;
    rows.reserve(row_count);
    for (std::uint32_t index = 0; index < row_count; ++index) {
        rows.push_back(row(hash_base + index, 1U, static_cast<std::uint16_t>(index)));
    }
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());

    auto const own_filename = file.path().filename().string();
    for (auto const& entry : std::filesystem::directory_iterator {file.path().parent_path()}) {
        auto const name = entry.path().filename().string();
        if (!name.starts_with(own_filename) || name.size() <= own_filename.size()) {
            continue;
        }
        auto const suffix = name.substr(own_filename.size());
        if (suffix == ".tmp" || suffix == ".dirspool" || suffix.starts_with(".spill")) {
            FAIL("unexpected leftover temporary: " << name);
        }
    }
}

// ── Codec and corruption ──

TEST_CASE("position_postings open() rejects a corrupted magic", "[motif-db][position_postings]")
{
    temporary_file const file;
    build_small_valid_artifact(file.path());
    auto bytes = read_whole_file(file.path());
    bytes.at(header_offset_magic) = 'X';
    write_whole_file(file.path(), bytes);

    auto postings = motif::db::position_postings {file.path()};
    auto const opened = postings.open();
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == motif::db::error_code::schema_mismatch);
}

TEST_CASE("position_postings open() rejects nonzero directory bitmap padding", "[motif-db][position_postings]")
{
    temporary_file const file;
    build_small_valid_artifact(file.path());
    auto bytes = read_whole_file(file.path());
    auto const directory_offset = read_little_endian<std::uint64_t>(bytes, header_offset_directory_offset);
    constexpr auto directory_block_header_size = std::size_t {18};
    constexpr auto unused_padding_bit = std::uint8_t {0x80};
    auto& bitmap_byte = bytes.at(static_cast<std::size_t>(directory_offset) + directory_block_header_size);
    bitmap_byte = static_cast<char>(static_cast<std::uint8_t>(bitmap_byte) | unused_padding_bit);
    write_whole_file(file.path(), bytes);

    auto postings = motif::db::position_postings {file.path()};
    auto const opened = postings.open();
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == motif::db::error_code::schema_mismatch);
}

TEST_CASE("position_postings open() rejects an unknown version", "[motif-db][position_postings]")
{
    temporary_file const file;
    build_small_valid_artifact(file.path());
    auto bytes = read_whole_file(file.path());
    constexpr auto unknown_version = std::uint32_t {99};
    patch_little_endian(bytes, header_offset_version, unknown_version);
    write_whole_file(file.path(), bytes);

    auto postings = motif::db::position_postings {file.path()};
    auto const opened = postings.open();
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == motif::db::error_code::schema_mismatch);
}

TEST_CASE("position_postings direct construction records indexed game count", "[motif-db][position_postings]")
{
    temporary_file const file;
    auto postings = motif::db::position_postings {file.path()};
    auto const rows = std::array {row(0x100U, 3U, 0U), row(0x200U, 9U, 0U)};
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());

    auto reopened = motif::db::position_postings {file.path()};
    REQUIRE(reopened.open().has_value());
    CHECK(reopened.indexed_game_count() == 2U);
}

TEST_CASE("position_postings rejects invalid result values", "[motif-db][position_postings]")
{
    temporary_file const file;
    constexpr auto target_hash = std::uint64_t {0x100};
    auto postings = motif::db::position_postings {file.path()};
    auto invalid = row(target_hash, 1U, 0U);
    invalid.result = 2;
    auto const appended = postings.append(std::span {&invalid, 1U});
    REQUIRE_FALSE(appended.has_value());
    CHECK(appended.error() == motif::db::error_code::invalid_argument);
}

TEST_CASE("position_postings for_each_summary propagates visitor failure", "[motif-db][position_postings]")
{
    temporary_file const file;
    auto postings = motif::db::position_postings {file.path()};
    auto const rows = std::array {row(0x100U, 1U, 0U)};
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());

    auto reopened = motif::db::position_postings {file.path()};
    REQUIRE(reopened.open().has_value());
    auto const streamed =
        reopened.for_each_summary([](motif::db::zobrist_hash, motif::db::position_postings_summary const&) -> motif::db::result<void>
                                  { return tl::unexpected {motif::db::error_code::io_failure}; });
    REQUIRE_FALSE(streamed.has_value());
    CHECK(streamed.error() == motif::db::error_code::io_failure);
}

TEST_CASE("position_postings open() rejects a version-4 artifact rather than misreading it", "[motif-db][position_postings]")
{
    temporary_file const file;
    build_small_valid_artifact(file.path());
    auto bytes = read_whole_file(file.path());
    patch_little_endian(bytes, header_offset_version, std::uint32_t {4});
    write_whole_file(file.path(), bytes);

    auto postings = motif::db::position_postings {file.path()};
    auto const opened = postings.open();
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == motif::db::error_code::schema_mismatch);
}

TEST_CASE("position_postings open() rejects a mismatched header_size", "[motif-db][position_postings]")
{
    temporary_file const file;
    build_small_valid_artifact(file.path());
    auto bytes = read_whole_file(file.path());
    constexpr auto header_size_delta = std::uint32_t {8};
    patch_little_endian(bytes, header_offset_header_size, static_cast<std::uint32_t>(header_size) + header_size_delta);
    write_whole_file(file.path(), bytes);

    auto postings = motif::db::position_postings {file.path()};
    auto const opened = postings.open();
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == motif::db::error_code::schema_mismatch);
}

TEST_CASE("position_postings open() rejects a truncated header", "[motif-db][position_postings]")
{
    temporary_file const file;
    build_small_valid_artifact(file.path());
    auto bytes = read_whole_file(file.path());
    bytes.resize(header_size - 1U);
    write_whole_file(file.path(), bytes);

    auto postings = motif::db::position_postings {file.path()};
    auto const opened = postings.open();
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == motif::db::error_code::schema_mismatch);
}

TEST_CASE("position_postings open() rejects trailing bytes after the sparse directory", "[motif-db][position_postings]")
{
    temporary_file const file;
    build_small_valid_artifact(file.path());
    auto bytes = read_whole_file(file.path());
    bytes.push_back('\0');
    write_whole_file(file.path(), bytes);

    auto postings = motif::db::position_postings {file.path()};
    auto const opened = postings.open();
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == motif::db::error_code::schema_mismatch);
}

TEST_CASE("position_postings open() rejects a metadata_offset that overlaps the fixed header", "[motif-db][position_postings]")
{
    temporary_file const file;
    build_small_valid_artifact(file.path());
    auto bytes = read_whole_file(file.path());
    // The fixed header claims metadata starts inside itself, which can never
    // be a valid layout regardless of what the rest of the file contains.
    patch_little_endian(bytes, header_offset_metadata_offset, std::uint64_t {header_size - 1U});
    write_whole_file(file.path(), bytes);

    auto postings = motif::db::position_postings {file.path()};
    auto const opened = postings.open();
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == motif::db::error_code::schema_mismatch);
}

TEST_CASE("position_postings open() rejects a nonexistent file", "[motif-db][position_postings]")
{
    temporary_file const file;
    auto postings = motif::db::position_postings {file.path()};
    auto const opened = postings.open();
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == motif::db::error_code::io_failure);
}

namespace
{

namespace db = motif::db;

constexpr auto merge_shared_hash = std::uint64_t {0xABCDEF};
constexpr auto merge_unique_hash_base = std::uint64_t {0x1000000};

struct merge_game_metadata
{
    std::int8_t result {};
    std::optional<std::int16_t> white_elo;
    std::optional<std::int16_t> black_elo;
};

auto merge_base_metadata(std::uint32_t const number) -> merge_game_metadata
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- a deterministic spread of results and ratings.
    return {.result = static_cast<std::int8_t>(static_cast<std::int32_t>(number % 3U) - 1),
            .white_elo = number % 5U == 0U ? std::optional<std::int16_t> {}
                                           : std::optional<std::int16_t> {static_cast<std::int16_t>(1500U + (number % 100U))},
            .black_elo = static_cast<std::int16_t>(1400U + (number % 77U))};
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

// Three occurrences per game: the shared hash twice (a repeated-position group) and one hash only this game reaches.
auto merge_game_rows(std::uint32_t const number, merge_game_metadata const& metadata) -> std::vector<db::position_row>
{
    auto const ply = static_cast<std::uint16_t>(number % 7U);
    auto make = [&](std::uint64_t const hash, std::uint16_t const row_ply) -> db::position_row
    {
        return {.zobrist_hash = db::zobrist_hash {hash},
                .game_id = db::game_id {number},
                .ply = row_ply,
                .encoded_move = 0U,
                .result = metadata.result,
                .white_elo = metadata.white_elo,
                .black_elo = metadata.black_elo};
    };
    return {make(merge_shared_hash, ply),
            make(merge_shared_hash, static_cast<std::uint16_t>(ply + 3U)),
            make(merge_unique_hash_base + number, static_cast<std::uint16_t>(ply + 1U))};
}

void build_from_rows(std::filesystem::path const& path, std::vector<db::position_row> const& rows)
{
    auto postings = db::position_postings {path};
    REQUIRE(postings.append(rows).has_value());
    REQUIRE(postings.finalize().has_value());
}

auto open_reader(std::filesystem::path const& path) -> db::position_postings
{
    auto reader = db::position_postings {path};
    REQUIRE(reader.open().has_value());
    return reader;
}

auto retired_image(std::uint32_t const number) -> db::position_metadata_after_image
{
    return {.id = db::game_id {number}, .content_revision = 1, .result = 0, .white_elo = {}, .black_elo = {}, .retired = true};
}

void require_no_staging_files(std::filesystem::path const& path)
{
    CHECK_FALSE(std::filesystem::exists(path.string() + ".tmp"));
    CHECK_FALSE(std::filesystem::exists(path.string() + ".dirspool"));
}

// Two sources over disjoint id ranges, some games retired and some edited by the overlay, merged and compared
// BYTE FOR BYTE with an artifact built directly from the surviving games with their effective metadata.
// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this build-merge-compare sequence.
void check_merge_equals_fresh_build(std::uint32_t const first_a,
                                    std::uint32_t const count_a,  // NOLINT(bugprone-easily-swappable-parameters)
                                    std::uint32_t const first_b,
                                    std::uint32_t const count_b)
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- ids and periods are the generated data.
    temporary_file const file_a;
    temporary_file const file_b;
    temporary_file const file_out;
    temporary_file const file_reversed;
    temporary_file const file_reference;

    auto rows_a = std::vector<db::position_row> {};
    auto rows_b = std::vector<db::position_row> {};
    auto reference_rows = std::vector<db::position_row> {};
    auto overlay_a = std::vector<db::position_metadata_after_image> {};
    auto overlay_b = std::vector<db::position_metadata_after_image> {};
    auto live_games = std::uint64_t {0};
    for (auto id = first_a; id < first_a + count_a; ++id) {
        auto const rows = merge_game_rows(id, merge_base_metadata(id));
        rows_a.insert(rows_a.end(), rows.begin(), rows.end());
        if (id % 10U == 0U) {
            overlay_a.push_back(retired_image(id));
        } else {
            reference_rows.insert(reference_rows.end(), rows.begin(), rows.end());
            ++live_games;
        }
    }
    for (auto id = first_b; id < first_b + count_b; ++id) {
        auto const rows = merge_game_rows(id, merge_base_metadata(id));
        rows_b.insert(rows_b.end(), rows.begin(), rows.end());
        if (id % 13U == 0U) {
            overlay_b.push_back(retired_image(id));
        } else if (id % 50U == 0U) {
            // Edited after the build: a white win, a rating added to one side and removed from the other.
            overlay_b.push_back(
                {.id = db::game_id {id}, .content_revision = 1, .result = 1, .white_elo = 2000, .black_elo = {}, .retired = false});
            auto const edited = merge_game_rows(id, {.result = 1, .white_elo = 2000, .black_elo = {}});
            reference_rows.insert(reference_rows.end(), edited.begin(), edited.end());
            ++live_games;
        } else {
            reference_rows.insert(reference_rows.end(), rows.begin(), rows.end());
            ++live_games;
        }
    }
    build_from_rows(file_a.path(), rows_a);
    build_from_rows(file_b.path(), rows_b);
    build_from_rows(file_reference.path(), reference_rows);
    auto reader_a = open_reader(file_a.path());
    auto reader_b = open_reader(file_b.path());
    REQUIRE(reader_a.apply_metadata_overlay(overlay_a).has_value());
    REQUIRE(reader_b.apply_metadata_overlay(overlay_b).has_value());

    auto const sources = std::vector<db::position_postings const*> {&reader_a, &reader_b};
    auto const plan = db::position_postings::prepare_merge(sources);
    REQUIRE(plan.has_value());
    CHECK(plan->source_count() == 2U);
    CHECK(plan->live_game_count() == live_games);
    db::position_postings_build_metrics metrics;
    REQUIRE(db::position_postings::merge(*plan, file_out.path(), &metrics).has_value());
    require_no_staging_files(file_out.path());
    CHECK(metrics.game_count == live_games);
    CHECK(metrics.occurrence_count == live_games * 3U);
    CHECK(metrics.input_occurrence_count == (static_cast<std::uint64_t>(count_a) + count_b) * 3U);

    auto const reference_bytes = read_whole_file(file_reference.path());
    CHECK(read_whole_file(file_out.path()) == reference_bytes);

    // Source order does not matter.
    auto const reversed_sources = std::vector<db::position_postings const*> {&reader_b, &reader_a};
    auto const reversed_plan = db::position_postings::prepare_merge(reversed_sources);
    REQUIRE(reversed_plan.has_value());
    REQUIRE(db::position_postings::merge(*reversed_plan, file_reversed.path()).has_value());
    CHECK(read_whole_file(file_reversed.path()) == reference_bytes);

    auto merged = open_reader(file_out.path());
    CHECK(merged.indexed_game_count() == live_games);
    CHECK(merged.retired_game_count() == 0U);
    // A hash only a retired game reached is gone; the shared hash keeps exactly the live occurrences.
    auto const retired_hash = db::zobrist_hash {merge_unique_hash_base + (first_a - first_a % 10U + 10U)};
    auto const gone = merged.summary(retired_hash);
    REQUIRE(gone.has_value());
    CHECK_FALSE(gone->has_value());
    auto const shared = merged.occurrences(db::zobrist_hash {merge_shared_hash});
    REQUIRE(shared.has_value());
    CHECK(shared->size() == live_games * 2U);
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

}  // namespace

TEST_CASE("position_postings merge equals a fresh build of the surviving games", "[motif-db][position_postings][merge]")
{
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- id ranges are the generated data.
    check_merge_equals_fresh_build(1U, 300U, 1000U, 300U);
}

TEST_CASE("position_postings merge streams a posting block larger than its read buffer", "[motif-db][position_postings][merge]")
{
    // 80000 games reach the shared hash: its block is ~240 KB, far beyond the merge's 128 KiB read buffer.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) -- id ranges are the generated data.
    check_merge_equals_fresh_build(1U, 40000U, 40001U, 40000U);
}

TEST_CASE("position_postings merge rejects an ambiguous or unusable source set", "[motif-db][position_postings][merge]")
{
    temporary_file const file_a;
    temporary_file const file_b;
    temporary_file const file_out;
    build_from_rows(file_a.path(), {row(0x1, 1U, 0U), row(0x1, 2U, 0U)});
    build_from_rows(file_b.path(), {row(0x1, 2U, 0U), row(0x1, 3U, 0U)});
    auto reader_a = open_reader(file_a.path());
    auto reader_b = open_reader(file_b.path());

    CHECK(db::position_postings::prepare_merge({}).error() == db::error_code::invalid_argument);
    auto const with_null = std::vector<db::position_postings const*> {&reader_a, nullptr};
    CHECK(db::position_postings::prepare_merge(with_null).error() == db::error_code::invalid_argument);
    auto const unopened = db::position_postings {file_out.path()};
    auto const with_unopened = std::vector<db::position_postings const*> {&reader_a, &unopened};
    CHECK(db::position_postings::prepare_merge(with_unopened).error() == db::error_code::invalid_argument);

    // Game 2 is live in both sources.
    auto const both = std::vector<db::position_postings const*> {&reader_a, &reader_b};
    CHECK(db::position_postings::prepare_merge(both).error() == db::error_code::duplicate);
    // Retired in one source and live in the other is just as ambiguous...
    REQUIRE(reader_a.apply_metadata_overlay(std::vector {retired_image(2U)}).has_value());
    CHECK(db::position_postings::prepare_merge(both).error() == db::error_code::duplicate);
    // ...until it is retired in both.
    REQUIRE(reader_b.apply_metadata_overlay(std::vector {retired_image(2U)}).has_value());
    auto const plan = db::position_postings::prepare_merge(both);
    REQUIRE(plan.has_value());
    CHECK(plan->live_game_count() == 2U);

    // The output may not be a source.
    CHECK(db::position_postings::merge(*plan, file_a.path()).error() == db::error_code::invalid_argument);
    CHECK(read_whole_file(file_a.path()).size() > header_size);
    REQUIRE(open_reader(file_a.path()).indexed_game_count() == 2U);
}

TEST_CASE("position_postings merge of only retired games yields a valid empty artifact", "[motif-db][position_postings][merge]")
{
    temporary_file const file_a;
    temporary_file const file_out;
    build_from_rows(file_a.path(), {row(0x1, 1U, 0U), row(0x2, 2U, 3U)});
    auto reader = open_reader(file_a.path());
    REQUIRE(reader.apply_metadata_overlay(std::vector {retired_image(1U), retired_image(2U)}).has_value());
    auto const sources = std::vector<db::position_postings const*> {&reader};
    auto const plan = db::position_postings::prepare_merge(sources);
    REQUIRE(plan.has_value());
    REQUIRE(db::position_postings::merge(*plan, file_out.path()).has_value());
    auto merged = open_reader(file_out.path());
    CHECK(merged.indexed_game_count() == 0U);
    auto count = std::size_t {0};
    auto const scanned = merged.for_each_summary(
        [&count](db::zobrist_hash, db::position_postings_summary const&) -> db::result<void>
        {
            ++count;
            return {};
        });
    REQUIRE(scanned.has_value());
    CHECK(count == 0U);
}

// build_small_valid_artifact: hash 0x1111 holds games 1 and 2 (bytes 01 01 00 | 01 01 00) and hash 0x2222 game 1 (01 01 01),
// back to back from the end of the header.
// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this corruption matrix.
TEST_CASE("position_postings merge validates every source block, including those of retired games", "[motif-db][position_postings][merge]")
{
    temporary_file const file_a;
    temporary_file const file_out;
    build_small_valid_artifact(file_a.path());
    auto const pristine = read_whole_file(file_a.path());
    auto reader = open_reader(file_a.path());
    auto const sources = std::vector<db::position_postings const*> {&reader};

    auto const corrupt_and_merge = [&](std::size_t const offset, char const value) -> db::result<void>
    {
        auto bytes = pristine;
        bytes.at(header_size + offset) = value;
        write_whole_file(file_a.path(), bytes);
        auto const plan = db::position_postings::prepare_merge(sources);
        REQUIRE(plan.has_value());
        return db::position_postings::merge(*plan, file_out.path());
    };

    SECTION("a zero game-id delta after the first group")
    {
        auto const merged = corrupt_and_merge(3U, 0);
        REQUIRE_FALSE(merged.has_value());
        CHECK(merged.error() == db::error_code::schema_mismatch);
    }
    SECTION("a game the source holds no document for")
    {
        auto const merged = corrupt_and_merge(3U, 2);  // ids 1 and 3
        REQUIRE_FALSE(merged.has_value());
        CHECK(merged.error() == db::error_code::schema_mismatch);
    }
    SECTION("a ply envelope the directory contradicts")
    {
        auto const merged = corrupt_and_merge(5U, 7);  // game 2's ply 0 becomes 7: the block's max ply no longer matches
        REQUIRE_FALSE(merged.has_value());
        CHECK(merged.error() == db::error_code::schema_mismatch);
    }
    SECTION("a block whose games are all retired")
    {
        REQUIRE(reader.apply_metadata_overlay(std::vector {retired_image(1U), retired_image(2U)}).has_value());
        auto const merged = corrupt_and_merge(7U, 0);  // hash 0x2222: a group of zero plies
        REQUIRE_FALSE(merged.has_value());
        CHECK(merged.error() == db::error_code::schema_mismatch);
    }
    CHECK_FALSE(std::filesystem::exists(file_out.path()));
    require_no_staging_files(file_out.path());
}

TEST_CASE("position_postings document bounds and openness include retired documents", "[motif-db][position_postings]")
{
    temporary_file const file;
    build_small_valid_artifact(file.path());
    auto reader = db::position_postings {file.path()};
    CHECK_FALSE(reader.is_open());
    CHECK_FALSE(reader.document_id_bounds().has_value());
    REQUIRE(reader.open().has_value());
    CHECK(reader.is_open());
    REQUIRE(reader.apply_metadata_overlay(std::vector {retired_image(2U)}).has_value());
    auto const bounds = reader.document_id_bounds();
    REQUIRE(bounds.has_value());
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- has_value() was just required.
    CHECK(bounds->first == db::game_id {1U});
    CHECK(bounds->last == db::game_id {2U});
    // NOLINTEND(bugprone-unchecked-optional-access)
    CHECK(reader.has_document(db::game_id {2U}));
    CHECK_FALSE(reader.has_document(db::game_id {3U}));
    CHECK(reader.indexed_game_count() == 1U);

    temporary_file const empty_file;
    auto empty_builder = db::position_postings {empty_file.path()};
    REQUIRE(empty_builder.finalize().has_value());
    auto empty = open_reader(empty_file.path());
    CHECK(empty.is_open());
    CHECK_FALSE(empty.document_id_bounds().has_value());
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this linear scenario.
TEST_CASE("position_postings replay_rows derives the rows build() records for a game", "[motif-db][position_postings]")
{
    auto const game = make_game({"e4", "e5"}, "White", "Black", 2500);
    auto const rows = db::position_postings::replay_rows(db::game_id {7U}, game);
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 3U);
    auto const expected_moves = encode_moves({"e4", "e5"});
    auto const start_hash = db::zobrist_hash {chesslib::board {}.hash()};
    CHECK((*rows)[0].zobrist_hash == start_hash);
    CHECK((*rows)[1].zobrist_hash == hash_after_sans({"e4"}));
    CHECK((*rows)[2].zobrist_hash == hash_after_sans({"e4", "e5"}));
    for (std::size_t ply = 0; ply < rows->size(); ++ply) {
        auto const& item = (*rows)[ply];
        CHECK(item.game_id == db::game_id {7U});
        CHECK(item.ply == ply);
        CHECK(item.encoded_move == (ply == 0U ? 0U : expected_moves[ply - 1U]));
        CHECK(item.result == 1);
        CHECK(item.white_elo == std::optional<std::int16_t> {2500});
        CHECK_FALSE(item.black_elo.has_value());
    }

    auto const out_of_range = make_game({"e4"}, "White", "Black", 40000);
    auto const rejected = db::position_postings::replay_rows(db::game_id {8U}, out_of_range);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == db::error_code::io_failure);
}
