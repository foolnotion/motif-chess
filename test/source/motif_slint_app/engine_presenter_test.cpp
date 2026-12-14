#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "motif/slint_app/engine_presenter.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

namespace
{

constexpr auto black_to_move_fen = "rnbqkbnr/pppppppp/8/8/4P3/8/PPPP1PPP/RNBQKBNR b KQkq e3 0 1";
constexpr auto other_fen = "rnbqkbnr/pppppppp/8/8/3P4/8/PPP1PPPP/RNBQKBNR b KQkq d3 0 1";
constexpr auto wait_limit = std::chrono::seconds {10};
constexpr auto wait_step = std::chrono::milliseconds {10};

// A UCI engine that reports two lines for the position and then keeps searching until it is stopped.
auto make_fake_engine() -> std::filesystem::path
{
    auto const stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto const path = std::filesystem::temp_directory_path() / fmt::format("motif_presenter_fake_engine_{}.sh", stamp);
    auto script = std::ofstream {path};
    script << "#!/usr/bin/env sh\n"
              "while IFS= read -r line; do\n"
              "  case \"$line\" in\n"
              "    uci) printf '%s\\n' 'id name Fake' 'uciok' ;;\n"
              "    isready) printf '%s\\n' 'readyok' ;;\n"
              "    go*)\n"
              "      printf '%s\\n' 'info depth 7 seldepth 9 multipv 1 score cp 50 nodes 1500000 nps 2000000 pv e7e5 g1f3'\n"
              "      printf '%s\\n' 'info depth 7 seldepth 9 multipv 2 score mate 3 pv c7c5'\n"
              "      printf '%s\\n' 'info string not a variation'\n"
              "      ;;\n"
              "    stop) printf '%s\\n' 'bestmove e7e5' ;;\n"
              "    quit) exit 0 ;;\n"
              "  esac\n"
              "done\n";
    script.close();
    std::filesystem::permissions(
        path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::owner_exec);
    return path;
}

auto wait_until(std::function<bool()> const& condition) -> bool
{
    auto const deadline = std::chrono::steady_clock::now() + wait_limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(wait_step);
    }
    return condition();
}

}  // namespace

TEST_CASE("engine_presenter: scores are shown from White's point of view", "[motif-slint-app][engine-presenter]")
{
    using motif::slint_app::format_engine_score;
    CHECK(format_engine_score({.type = "cp", .value = 35}, true) == "+0.35");
    CHECK(format_engine_score({.type = "cp", .value = 35}, false) == "-0.35");
    CHECK(format_engine_score({.type = "cp", .value = 0}, false) == "0.00");
    CHECK(format_engine_score({.type = "mate", .value = 3}, true) == "#3");
    CHECK(format_engine_score({.type = "mate", .value = 3}, false) == "#-3");
}

TEST_CASE("engine_presenter: variations are numbered from the position's move number", "[motif-slint-app][engine-presenter]")
{
    using motif::slint_app::format_engine_variation;
    CHECK(format_engine_variation("8/8/8/8/8/8/8/K6k w - - 0 1", {"Kb1", "Kg2", "Kc1"}) == "1. Kb1 Kg2 2. Kc1");
    CHECK(format_engine_variation(black_to_move_fen, {"e5", "Nf3", "Nc6"}) == "1... e5 2. Nf3 Nc6");
    CHECK(format_engine_variation("8/8/8/8/8/8/8/K6k b - - 4 12", {"Kh2", "Kb2"}) == "12... Kh2 13. Kb2");
}

TEST_CASE("engine_presenter: analysis follows the position, line count and stop requests", "[motif-slint-app][engine-presenter]")
{
    auto const engine = make_fake_engine().string();
    auto presenter = motif::slint_app::engine_presenter {};
    presenter.set_engines({engine});
    presenter.set_position(black_to_move_fen);

    auto state = presenter.snapshot();
    CHECK(state.selected_engine == 0);
    CHECK_FALSE(state.analyzing);
    CHECK(state.lines.empty());

    presenter.set_analyzing(true);
    REQUIRE(wait_until([&presenter]() -> bool { return !presenter.snapshot().lines.empty(); }));
    state = presenter.snapshot();
    CHECK(state.analyzing);
    REQUIRE(state.lines.size() == 1);
    // Black to move and the engine prefers Black slightly: negative from White's side.
    CHECK(state.lines[0].score == "-0.50");
    CHECK(state.lines[0].moves == "1... e5 2. Nf3");
    CHECK(state.lines[0].depth == 7);
    CHECK(state.summary == "depth 7/9 · 2.0M nps · 1.5M nodes");

    presenter.set_multipv(2);
    REQUIRE(wait_until([&presenter]() -> bool { return presenter.snapshot().lines.size() == 2; }));
    state = presenter.snapshot();
    CHECK(state.lines[1].score == "#-3");
    CHECK(state.lines[1].moves == "1... c5");

    // A new position drops the old lines at once, before the engine has said anything about it.
    presenter.set_position(other_fen);
    CHECK(presenter.snapshot().lines.empty());
    REQUIRE(wait_until([&presenter]() -> bool { return presenter.snapshot().lines.size() == 2; }));

    presenter.set_analyzing(false);
    state = presenter.snapshot();
    CHECK_FALSE(state.analyzing);
    CHECK(state.status == "Stopped");
    CHECK(state.lines.empty());

    // Having no board stops analysis and keeps it from resuming by itself.
    presenter.set_analyzing(true);
    REQUIRE(wait_until([&presenter]() -> bool { return !presenter.snapshot().lines.empty(); }));
    presenter.set_position("");
    CHECK_FALSE(presenter.snapshot().analyzing);

    std::filesystem::remove(engine);
}

TEST_CASE("engine_presenter: an engine that cannot start stops analysis with a message", "[motif-slint-app][engine-presenter]")
{
    auto presenter = motif::slint_app::engine_presenter {};
    presenter.set_engines({"/nonexistent/motif-no-such-engine"});
    presenter.set_position(black_to_move_fen);
    presenter.set_analyzing(true);

    REQUIRE(wait_until([&presenter]() -> bool { return !presenter.snapshot().analyzing; }));
    auto const state = presenter.snapshot();
    CHECK(state.error_text.find("motif-no-such-engine") != std::string::npos);
    CHECK(state.lines.empty());
}

TEST_CASE("engine_presenter: analysis cannot start without an engine", "[motif-slint-app][engine-presenter]")
{
    auto presenter = motif::slint_app::engine_presenter {};
    presenter.set_position(black_to_move_fen);
    presenter.set_analyzing(true);

    auto const state = presenter.snapshot();
    CHECK_FALSE(state.analyzing);
    CHECK_FALSE(state.error_text.empty());
    CHECK(state.selected_engine == -1);
}
