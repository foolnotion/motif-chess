#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "motif/db/position_postings.hpp"

#include <catch2/catch_test_macros.hpp>

#include "motif/chess/chess.hpp"
#include "motif/db/error.hpp"
#include "motif/db/types.hpp"

namespace
{

using motif::db::game_id;
using motif::db::position_postings;

// CPW layout: from(6) | to(6) | flags(4), squares numbered a1 = 0 .. h8 = 63.
constexpr auto square_index(std::string_view const name) -> std::uint16_t
{
    constexpr auto files_per_rank = 8;
    return static_cast<std::uint16_t>(((name[1] - '1') * files_per_rank) + (name[0] - 'a'));
}

constexpr auto word(std::string_view const from, std::string_view const destination, std::uint16_t const flags) -> std::uint16_t
{
    constexpr auto from_shift = 10U;
    constexpr auto destination_shift = 4U;
    return static_cast<std::uint16_t>((std::uint32_t {square_index(from)} << from_shift)
                                      | (std::uint32_t {square_index(destination)} << destination_shift) | std::uint32_t {flags});
}

auto make_game(std::vector<std::uint16_t> moves) -> motif::db::game
{
    auto game = motif::db::game {};
    game.white.name = "White";
    game.black.name = "Black";
    game.result = "1-0";
    game.moves = std::move(moves);
    return game;
}

// Encodes a SAN line through the validated chess API and records the board hash after every ply.
struct line
{
    std::vector<std::uint16_t> moves;
    std::vector<std::uint64_t> hashes;  // hashes[i] is the position after i moves
};

auto play(std::vector<std::string> const& san_moves) -> line
{
    auto result = line {};
    auto board = motif::chess::board {};
    result.hashes.push_back(board.hash());
    for (auto const& san_move : san_moves) {
        auto const encoded = motif::chess::apply_san(board, san_move);
        REQUIRE(encoded.has_value());
        result.moves.push_back(*encoded);
        result.hashes.push_back(board.hash());
    }
    return result;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this loop.
void require_rows_follow(line const& expected, motif::db::game const& game)
{
    auto const rows = position_postings::replay_rows(game_id {1}, game);
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == expected.hashes.size());
    for (auto ply = std::size_t {0}; ply < rows->size(); ++ply) {
        CHECK((*rows)[ply].zobrist_hash.value == expected.hashes[ply]);
        CHECK((*rows)[ply].ply == ply);
        CHECK((*rows)[ply].encoded_move == (ply == 0U ? std::uint16_t {0} : game.moves[ply - 1U]));
    }
}

}  // namespace

TEST_CASE("replay_rows accepts castling, en passant and promotion exactly as the validated board plays them", "[position_postings][replay]")
{
    SECTION("castling")
    {
        auto const played = play({"e4", "e5", "Nf3", "Nc6", "Bb5", "a6", "Ba4", "Nf6", "O-O", "Be7"});
        require_rows_follow(played, make_game(played.moves));
    }
    SECTION("en passant")
    {
        auto const played = play({"e4", "a6", "e5", "d5", "exd6"});
        require_rows_follow(played, make_game(played.moves));
    }
    SECTION("promotion with capture")
    {
        auto const played = play({"h4", "g5", "hxg5", "h6", "gxh6", "Nf6", "h7", "Rg8", "hxg8=Q"});
        require_rows_follow(played, make_game(played.moves));
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertion macros inflate this scenario.
TEST_CASE("replay_rows rejects an illegal move without aborting", "[position_postings][replay]")
{
    auto const pawn_e4 = word("e2", "e4", 0b0001U);
    auto const pawn_e5 = word("e7", "e5", 0b0001U);
    auto const pawn_e6 = word("e7", "e6", 0U);

    // The helper must agree with the validated encoder before the rejects below mean anything.
    {
        auto const played = play({"e4", "e6"});
        REQUIRE(played.moves[0] == pawn_e4);
        REQUIRE(played.moves[1] == pawn_e6);
    }

    auto const expect_rejected = [](std::vector<std::uint16_t> moves) -> void
    {
        auto const rows = position_postings::replay_rows(game_id {1}, make_game(std::move(moves)));
        REQUIRE_FALSE(rows.has_value());
        CHECK(rows.error() == motif::db::error_code::invalid_argument);
    };

    SECTION("an empty square")
    {
        expect_rejected({word("e4", "e5", 0U)});
    }
    SECTION("the all-zero word")
    {
        expect_rejected({0U});
    }
    SECTION("the wrong side's piece")
    {
        expect_rejected({pawn_e5});
    }
    SECTION("a pawn pushed three squares")
    {
        expect_rejected({word("e2", "e5", 0U)});
    }
    SECTION("a legal square pair with the wrong flags")
    {
        constexpr auto reserved_flags = 0b0111U;
        expect_rejected({static_cast<std::uint16_t>(pawn_e4 ^ 0b0001U)});  // double push encoded as a quiet move
        expect_rejected({static_cast<std::uint16_t>(pawn_e4 | 0b0100U)});  // capture flag on an empty target
        expect_rejected({static_cast<std::uint16_t>(pawn_e4 | reserved_flags)});  // reserved flag combination
    }
    SECTION("a pinned pawn leaving the pin line")
    {
        // 1.e4 e6 2.Bb5 pins the d7 pawn to the king; d7-d6 would expose it.
        auto const prefix = play({"e4", "e6", "Bb5"});
        auto moves = prefix.moves;
        moves.push_back(word("d7", "d6", 0U));
        expect_rejected(std::move(moves));
    }
    SECTION("a legal prefix followed by an illegal move rejects the whole game")
    {
        auto moves = play({"e4", "e5", "Nf3"}).moves;
        moves.push_back(word("f3", "f6", 0U));
        expect_rejected(std::move(moves));
    }
    SECTION("a move once the mover has been checkmated")
    {
        // Fool's mate: white is mated, so any further white move is illegal.
        auto moves = play({"f3", "e5", "g4", "Qh4#"}).moves;
        moves.push_back(word("a2", "a3", 0U));
        expect_rejected(std::move(moves));
    }
}
