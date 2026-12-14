#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <slint-platform.h>
#include <slint.h>

#include "motif/slint_app/dock_controller.hpp"
#include "motif/slint_app/dock_layout.hpp"
#include "motif/slint_app/workspace_service.hpp"
#include "workspace.h"

namespace
{
class snapshot_window_adapter;

struct snapshot_state
{
    snapshot_window_adapter* window_adapter {nullptr};
    // Size of the next window adapter the process-wide platform creates.
    std::uint32_t width {0};
    std::uint32_t height {0};
};

class snapshot_window_adapter final : public slint::platform::WindowAdapter
{
  public:
    explicit snapshot_window_adapter(slint::PhysicalSize const size)
        : size_ {size}
        , pixels_(static_cast<std::size_t>(size.width) * static_cast<std::size_t>(size.height))
        , renderer_ {slint::platform::SoftwareRenderer::RepaintBufferType::ReusedBuffer}
    {
    }

    [[nodiscard]] auto size() -> slint::PhysicalSize override { return size_; }

    [[nodiscard]] auto renderer() -> slint::platform::AbstractRenderer& override { return renderer_; }

    void set_size(slint::PhysicalSize const size) override
    {
        size_ = size;
        pixels_.assign(static_cast<std::size_t>(size.width) * static_cast<std::size_t>(size.height), {});
        window().dispatch_resize_event(slint::LogicalSize {slint::Size<float> {
            .width = static_cast<float>(size.width),
            .height = static_cast<float>(size.height),
        }});
    }

    void render() { renderer_.render(std::span {pixels_}, size_.width); }

    [[nodiscard]] auto pixels() const -> std::span<slint::Rgb8Pixel const> { return pixels_; }

  private:
    slint::PhysicalSize size_;
    std::vector<slint::Rgb8Pixel> pixels_;
    slint::platform::SoftwareRenderer renderer_;
};

class snapshot_platform final : public slint::platform::Platform
{
  public:
    explicit snapshot_platform(std::shared_ptr<snapshot_state> state)
        : state_ {std::move(state)}
    {
    }

    [[nodiscard]] auto create_window_adapter() -> std::unique_ptr<slint::platform::WindowAdapter> override
    {
        auto adapter = std::make_unique<snapshot_window_adapter>(slint::PhysicalSize {slint::Size<std::uint32_t> {
            .width = state_->width,
            .height = state_->height,
        }});
        state_->window_adapter = adapter.get();
        return adapter;
    }

    static constexpr std::uint32_t width {1440};
    static constexpr std::uint32_t height {760};

  private:
    std::shared_ptr<snapshot_state> state_;
};

// Slint allows exactly one platform per process. Test discovery runs one case
// per process, but direct Catch2 execution does not; install once in either
// mode and reconfigure the shared state for each test window.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- callers pass named width/height locals, not literals.
auto use_snapshot_platform(std::uint32_t const width = snapshot_platform::width, std::uint32_t const height = snapshot_platform::height)
    -> std::shared_ptr<snapshot_state>
{
    static auto const state = []() -> std::shared_ptr<snapshot_state>
    {
        auto shared = std::make_shared<snapshot_state>();
        slint::platform::set_platform(std::make_unique<snapshot_platform>(shared));
        return shared;
    }();
    state->window_adapter = nullptr;
    state->width = width;
    state->height = height;
    return state;
}

void write_ppm(std::filesystem::path const& directory, std::string const& name, std::span<slint::Rgb8Pixel const> pixels)
{
    std::filesystem::create_directories(directory);
    auto image = std::ofstream {directory / (name + ".ppm"), std::ios::binary | std::ios::trunc};
    image << "P6\n" << snapshot_platform::width << ' ' << snapshot_platform::height << "\n255\n";
    for (auto const pixel : pixels) {
        image.put(static_cast<char>(pixel.r));
        image.put(static_cast<char>(pixel.g));
        image.put(static_cast<char>(pixel.b));
    }
}

constexpr auto near_white_threshold = std::uint8_t {245};

constexpr auto is_visible_non_background_pixel(slint::Rgb8Pixel const pixel) -> bool
{
    return pixel.r < near_white_threshold || pixel.g < near_white_threshold || pixel.b < near_white_threshold;
}

constexpr auto rendered_pixel_threshold = std::uint8_t {250};

auto render_layout(snapshot_state const& state, std::string const& name) -> std::vector<slint::Rgb8Pixel>
{
    REQUIRE(state.window_adapter != nullptr);
    state.window_adapter->render();

    auto const pixels = state.window_adapter->pixels();
    REQUIRE(pixels.size() == static_cast<std::size_t>(snapshot_platform::width) * snapshot_platform::height);
    REQUIRE(std::ranges::any_of(
        pixels,
        [](slint::Rgb8Pixel const pixel) -> bool
        { return pixel.r < rendered_pixel_threshold || pixel.g < rendered_pixel_threshold || pixel.b < rendered_pixel_threshold; }));

    // NOLINTNEXTLINE(concurrency-mt-unsafe): the test binary is serial and only reads a caller-supplied path.
    if (char const* const output = std::getenv("MOTIF_LAYOUT_SNAPSHOT_DIR"); output != nullptr && *output != '\0') {
        write_ppm(output, name, pixels);
    }
    return {pixels.begin(), pixels.end()};
}

// Keeps a workspace service and the dock controller alive beside a window, so
// that a test shows a dock layout through the same path the application uses.
// It must not move: the controller calls back into it.
struct docked_window
{
    motif::slint_app::workspace_service service;
    std::unique_ptr<motif::slint_app::dock_controller> controller;

    docked_window() = default;
    docked_window(docked_window const&) = delete;
    docked_window(docked_window&&) = delete;
    auto operator=(docked_window const&) -> docked_window& = delete;
    auto operator=(docked_window&&) -> docked_window& = delete;
    ~docked_window() = default;

    void show(WorkspaceWindow& window, motif::slint_app::dock_layout const& layout)
    {
        REQUIRE(service.set_layout(layout).has_value());
        if (controller) {
            controller->publish();
        } else {
            controller = std::make_unique<motif::slint_app::dock_controller>(window, service, []() -> bool { return false; });
        }
    }

    [[nodiscard]] auto layout() const -> motif::slint_app::dock_layout const& { return service.layout(); }
};

// The earlier default, with the explorer tab selected: a tall left column that
// stays usable at the narrow design size.
auto explorer_dock_layout() -> motif::slint_app::dock_layout
{
    auto layout = motif::slint_app::previous_default_dock_layout();
    REQUIRE(motif::slint_app::select_panel(layout, motif::slint_app::dock_panel_id::explorer).has_value());
    return layout;
}

}  // namespace

TEST_CASE("workspace layout: renders right and below notation without a display server", "[motif-slint-app][layout]")
{
    auto const state = use_snapshot_platform();

    auto window = WorkspaceWindow::create();
    auto dock = docked_window {};
    dock.show(*window, motif::slint_app::default_dock_layout());
    window->set_has_database(true);
    window->set_is_scratch(true);
    window->set_display_name("Scratch");
    window->set_game_rows(std::make_shared<slint::VectorModel<GameRow>>());
    window->set_game_column_widths(std::make_shared<slint::VectorModel<std::int32_t>>());
    window->set_board_square_pieces(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_board_square_highlights(std::make_shared<slint::VectorModel<SquareHighlight>>());
    window->set_board_san_moves(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_search_matches(std::make_shared<slint::VectorModel<SearchMatchRow>>());
    window->set_search_continuations(std::make_shared<slint::VectorModel<ContinuationRow>>());

    auto const notation_right = render_layout(*state, "notation-right");

    dock.show(*window, motif::slint_app::notation_below_dock_layout());
    auto const notation_below = render_layout(*state, "notation-below");
    auto const mismatch = std::ranges::mismatch(notation_right,
                                                notation_below,
                                                [](slint::Rgb8Pixel const right, slint::Rgb8Pixel const below) -> bool
                                                { return right.r == below.r && right.g == below.g && right.b == below.b; });
    REQUIRE(mismatch.in1 != notation_right.end());
}

TEST_CASE("workspace layout: renders the setup screen without a database", "[motif-slint-app][layout]")
{
    auto const state = use_snapshot_platform();

    auto window = WorkspaceWindow::create();
    window->set_has_database(false);
    window->set_recent_databases(std::make_shared<slint::VectorModel<RecentEntry>>(std::vector<RecentEntry> {
        RecentEntry {.name = slint::SharedString {"Main"}, .path = slint::SharedString {"/tmp/main.motif"}},
    }));

    auto const pixels = render_layout(*state, "setup-screen");
    REQUIRE(std::ranges::count_if(pixels, is_visible_non_background_pixel) > 5000);
}

TEST_CASE("workspace layout: renders the explorer sidebar tab", "[motif-slint-app][layout]")
{
    auto const state = use_snapshot_platform();

    auto window = WorkspaceWindow::create();
    auto dock = docked_window {};
    dock.show(*window, explorer_dock_layout());
    window->set_has_database(true);
    window->set_is_scratch(true);
    window->set_display_name("Scratch");
    window->set_game_rows(std::make_shared<slint::VectorModel<GameRow>>());
    window->set_game_column_widths(std::make_shared<slint::VectorModel<std::int32_t>>());
    window->set_board_square_pieces(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_board_square_highlights(std::make_shared<slint::VectorModel<SquareHighlight>>());
    window->set_board_san_moves(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_search_matches(std::make_shared<slint::VectorModel<SearchMatchRow>>());
    window->set_search_continuations(std::make_shared<slint::VectorModel<ContinuationRow>>());
    constexpr auto sample_total_games = 42;
    window->set_search_total_games(sample_total_games);

    auto const pixels = render_layout(*state, "explorer-tab");
    REQUIRE(std::ranges::count_if(pixels, is_visible_non_background_pixel) > 5000);
}

namespace
{

struct board_footprint
{
    int left {0};
    int top {0};
    int right {0};
    int bottom {0};
    bool found {false};
};

constexpr auto light_square_r = std::uint8_t {0xf0};
constexpr auto light_square_g = std::uint8_t {0xd9};
constexpr auto light_square_b = std::uint8_t {0xb5};
constexpr auto dark_square_r = std::uint8_t {0xb5};
constexpr auto dark_square_g = std::uint8_t {0x88};
constexpr auto dark_square_b = std::uint8_t {0x63};
constexpr auto square_color_tolerance = 6;

constexpr auto is_board_pixel(slint::Rgb8Pixel const pixel) -> bool
{
    auto const near = [](std::uint8_t const value, int const target, int const tolerance) -> bool
    { return std::abs(static_cast<int>(value) - target) <= tolerance; };
    // Light squares #f0d9b5 and dark squares #b58863 (board_notation.slint).
    return (near(pixel.r, light_square_r, square_color_tolerance) && near(pixel.g, light_square_g, square_color_tolerance)
            && near(pixel.b, light_square_b, square_color_tolerance))
        || (near(pixel.r, dark_square_r, square_color_tolerance) && near(pixel.g, dark_square_g, square_color_tolerance)
            && near(pixel.b, dark_square_b, square_color_tolerance));
}

auto board_bounding_box(std::span<slint::Rgb8Pixel const> pixels, std::uint32_t const width) -> board_footprint
{
    auto const height = static_cast<std::uint32_t>(pixels.size() / width);
    auto box = board_footprint {};
    for (auto row = 0U; row < height; ++row) {
        for (auto col = 0U; col < width; ++col) {
            if (!is_board_pixel(pixels[(static_cast<std::size_t>(row) * width) + col])) {
                continue;
            }
            if (!box.found) {
                box.left = static_cast<int>(col);
                box.right = static_cast<int>(col);
                box.top = static_cast<int>(row);
                box.bottom = static_cast<int>(row);
                box.found = true;
                continue;
            }
            box.left = std::min(box.left, static_cast<int>(col));
            box.right = std::max(box.right, static_cast<int>(col));
            box.top = std::min(box.top, static_cast<int>(row));
            box.bottom = std::max(box.bottom, static_cast<int>(row));
        }
    }
    return box;
}

auto render_at_size(snapshot_state const& state, std::uint32_t const width) -> std::vector<slint::Rgb8Pixel>
{
    REQUIRE(state.window_adapter != nullptr);
    state.window_adapter->render();
    auto const pixels = state.window_adapter->pixels();
    REQUIRE(pixels.size() % width == 0);
    return {pixels.begin(), pixels.end()};
}
}  // namespace

// Catch2 assertion macros inflate this test's measured cognitive complexity.

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("workspace layout: board footprint is invariant under notation content", "[motif-slint-app][layout]")
{
    auto const state = use_snapshot_platform();

    auto window = WorkspaceWindow::create();
    auto dock = docked_window {};
    window->set_has_database(true);
    window->set_is_scratch(true);
    window->set_display_name("Scratch");
    window->set_game_rows(std::make_shared<slint::VectorModel<GameRow>>());
    window->set_game_column_widths(std::make_shared<slint::VectorModel<std::int32_t>>());
    window->set_board_square_pieces(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_board_square_highlights(std::make_shared<slint::VectorModel<SquareHighlight>>());
    window->set_search_matches(std::make_shared<slint::VectorModel<SearchMatchRow>>());
    window->set_search_continuations(std::make_shared<slint::VectorModel<ContinuationRow>>());

    for (auto const notation_below : {false, true}) {
        dock.show(*window, notation_below ? motif::slint_app::notation_below_dock_layout() : motif::slint_app::default_dock_layout());
        auto footprints = std::vector<board_footprint> {};
        for (auto const move_count : {0, 30, 300}) {
            auto moves = std::vector<slint::SharedString> {};
            moves.reserve(static_cast<std::size_t>(move_count));
            for (auto i = 0; i < move_count; ++i) {
                moves.emplace_back("Nf6");
            }
            window->set_board_san_moves(std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(moves)));
            window->set_board_white_name("Averylongplayernamethatcouldwrap White");
            window->set_board_black_name("Averylongplayernamethatcouldwrap Black");
            window->set_board_event_name("Long event name that might also wrap when narrow");
            window->set_board_result("1-0");
            auto const name = std::string {"board-footprint-"} + (notation_below ? "below-" : "right-") + std::to_string(move_count);
            footprints.push_back(board_bounding_box(render_layout(*state, name), snapshot_platform::width));
        }

        REQUIRE(footprints[0].found);
        for (auto i = 1U; i < footprints.size(); ++i) {
            REQUIRE(footprints[i].found);
            REQUIRE(footprints[i].left == footprints[0].left);
            REQUIRE(footprints[i].top == footprints[0].top);
            REQUIRE(footprints[i].right == footprints[0].right);
            REQUIRE(footprints[i].bottom == footprints[0].bottom);
        }
    }
}

// Catch2 assertion macros inflate this test's measured cognitive complexity.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("workspace layout: board footprint is invariant under notation content at a maximized window size", "[motif-slint-app][layout]")
{
    // Reproduces a live-session report: 2518x1377 logical matches a maximized
    // 1650x1050-DPI-scaled desktop window, a very different aspect ratio from
    // the 1440x760 default used by the other snapshot tests in this file.
    constexpr std::uint32_t maximized_width {2518};
    constexpr std::uint32_t maximized_height {1377};

    auto const state = use_snapshot_platform(maximized_width, maximized_height);

    auto window = WorkspaceWindow::create();
    auto dock = docked_window {};
    window->set_has_database(true);
    window->set_is_scratch(true);
    window->set_display_name("Scratch");
    window->set_game_rows(std::make_shared<slint::VectorModel<GameRow>>());
    window->set_game_column_widths(std::make_shared<slint::VectorModel<std::int32_t>>());
    window->set_board_square_pieces(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_board_square_highlights(std::make_shared<slint::VectorModel<SquareHighlight>>());
    window->set_search_matches(std::make_shared<slint::VectorModel<SearchMatchRow>>());
    window->set_search_continuations(std::make_shared<slint::VectorModel<ContinuationRow>>());

    for (auto const notation_below : {false, true}) {
        dock.show(*window, notation_below ? motif::slint_app::notation_below_dock_layout() : motif::slint_app::default_dock_layout());
        auto footprints = std::vector<board_footprint> {};
        for (auto const move_count : {0, 30, 300}) {
            auto moves = std::vector<slint::SharedString> {};
            moves.reserve(static_cast<std::size_t>(move_count));
            for (auto i = 0; i < move_count; ++i) {
                moves.emplace_back("Nf6");
            }
            window->set_board_san_moves(std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(moves)));
            window->set_board_white_name("Averylongplayernamethatcouldwrap White");
            window->set_board_black_name("Averylongplayernamethatcouldwrap Black");
            window->set_board_event_name("Long event name that might also wrap when narrow");
            window->set_board_result("1-0");
            footprints.push_back(board_bounding_box(render_at_size(*state, maximized_width), maximized_width));
        }

        REQUIRE(footprints[0].found);
        for (auto i = 1U; i < footprints.size(); ++i) {
            REQUIRE(footprints[i].found);
            REQUIRE(footprints[i].left == footprints[0].left);
            REQUIRE(footprints[i].top == footprints[0].top);
            REQUIRE(footprints[i].right == footprints[0].right);
            REQUIRE(footprints[i].bottom == footprints[0].bottom);
        }
    }
}

// Catch2 assertion macros inflate this test's measured cognitive complexity.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("workspace layout: board footprint is invariant under the loaded-game sidebar title", "[motif-slint-app][layout]")
{
    // Regression test: the "Loaded: <white> - <black> <result>" status text
    // in the game browser's pagination row (game_browser.slint) previously had
    // no width/overflow constraint. Its natural preferred width scaled with
    // player-name length and leaked through the sidebar's pinned width up into
    // the workspace's HorizontalLayout, stealing space from GameReviewPanel
    // (and therefore the board) every time a game with different player-name
    // lengths was opened. Reproduced live at a maximized 2518x1377 window:
    // GameReviewPanel measured 1742px wide with a short/absent title and
    // 1733px with a long one -- the gap does not show at this file's smaller
    // default snapshot size because GameReviewPanel is already pinned near
    // its 620px floor there, so a maximized size is required to reproduce it.
    constexpr std::uint32_t maximized_width {2518};
    constexpr std::uint32_t maximized_height {1377};

    auto const state = use_snapshot_platform(maximized_width, maximized_height);

    auto window = WorkspaceWindow::create();
    auto dock = docked_window {};
    dock.show(*window, motif::slint_app::default_dock_layout());
    window->set_has_database(true);
    window->set_is_scratch(true);
    window->set_display_name("Scratch");
    window->set_game_rows(std::make_shared<slint::VectorModel<GameRow>>());
    window->set_game_column_widths(std::make_shared<slint::VectorModel<std::int32_t>>());
    window->set_board_square_pieces(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_board_square_highlights(std::make_shared<slint::VectorModel<SquareHighlight>>());
    window->set_board_san_moves(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_search_matches(std::make_shared<slint::VectorModel<SearchMatchRow>>());
    window->set_search_continuations(std::make_shared<slint::VectorModel<ContinuationRow>>());

    auto footprints = std::vector<board_footprint> {};
    for (auto const* const title : {"", "Ab, C - De, F  1-0", "Averylongfirstname, Averylongsurname - Anotherlongname, X  0-1"}) {
        window->set_game_active_title(slint::SharedString {title});
        footprints.push_back(board_bounding_box(render_at_size(*state, maximized_width), maximized_width));
    }

    REQUIRE(footprints[0].found);
    for (auto i = 1U; i < footprints.size(); ++i) {
        REQUIRE(footprints[i].found);
        REQUIRE(footprints[i].left == footprints[0].left);
        REQUIRE(footprints[i].top == footprints[0].top);
        REQUIRE(footprints[i].right == footprints[0].right);
        REQUIRE(footprints[i].bottom == footprints[0].bottom);
    }
}

TEST_CASE("workspace layout: arrow-key game navigation works immediately after a game loads, without a prior board click",
          "[motif-slint-app][layout]")
{
    // Regression test: GameReviewPanel's keyboard-scope FocusScope (which
    // owns Left/Right/Home/End game navigation) previously only received
    // focus reactively, from inside board-square and notation-move click
    // handlers. Loading a game via the game browser never called it, so
    // arrow-key navigation silently did nothing until the board or a move
    // was clicked at least once -- a keyboard-only-use defect matching
    // AC-9-5-2's still-open keyboard-only check.
    auto const state = use_snapshot_platform();

    auto window = WorkspaceWindow::create();
    auto dock = docked_window {};
    dock.show(*window, motif::slint_app::default_dock_layout());
    window->set_has_database(true);
    window->set_is_scratch(true);
    window->set_display_name("Scratch");
    window->set_game_rows(std::make_shared<slint::VectorModel<GameRow>>());
    window->set_game_column_widths(std::make_shared<slint::VectorModel<std::int32_t>>());
    window->set_board_square_pieces(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_board_square_highlights(std::make_shared<slint::VectorModel<SquareHighlight>>());
    window->set_board_san_moves(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_search_matches(std::make_shared<slint::VectorModel<SearchMatchRow>>());
    window->set_search_continuations(std::make_shared<slint::VectorModel<ContinuationRow>>());

    auto navigate_next_calls = 0;
    window->on_board_navigate_next([&navigate_next_calls]() -> void { ++navigate_next_calls; });

    // No game loaded yet: render once so the item tree and window adapter exist.
    render_layout(*state, "arrow-key-before-load");

    // Simulate the game browser activating a game -- board_loaded flips true
    // -- WITHOUT any prior click on the board or a notation move. This is
    // exactly what "select a row, click Open Game" or a double-click
    // produces; a keyboard-only or freshly opened session never clicks the
    // board first.
    auto moves = std::vector<slint::SharedString> {slint::SharedString {"e4"}, slint::SharedString {"e5"}};
    window->set_board_san_moves(std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(moves)));
    window->set_board_loaded(true);
    window->set_board_load_serial(1);
    render_layout(*state, "arrow-key-after-load");

    window->window().dispatch_key_press_event(slint::SharedString {slint::platform::key_codes::RightArrow});
    window->window().dispatch_key_release_event(slint::SharedString {slint::platform::key_codes::RightArrow});

    REQUIRE(navigate_next_calls == 1);
}

TEST_CASE("workspace layout: arrow-key game navigation focuses after interaction re-enables", "[motif-slint-app][layout]")
{
    auto const state = use_snapshot_platform();

    auto window = WorkspaceWindow::create();
    auto dock = docked_window {};
    dock.show(*window, motif::slint_app::default_dock_layout());
    window->set_has_database(true);
    window->set_is_scratch(true);
    window->set_display_name("Scratch");
    window->set_game_rows(std::make_shared<slint::VectorModel<GameRow>>());
    window->set_game_column_widths(std::make_shared<slint::VectorModel<std::int32_t>>());
    window->set_board_square_pieces(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_board_square_highlights(std::make_shared<slint::VectorModel<SquareHighlight>>());
    window->set_board_san_moves(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_search_matches(std::make_shared<slint::VectorModel<SearchMatchRow>>());
    window->set_search_continuations(std::make_shared<slint::VectorModel<ContinuationRow>>());

    auto navigate_next_calls = 0;
    window->on_board_navigate_next([&navigate_next_calls]() -> void { ++navigate_next_calls; });

    render_layout(*state, "arrow-key-disabled-before-load");
    window->set_import_active(true);
    window->set_board_loaded(true);
    window->set_board_load_serial(1);
    render_layout(*state, "arrow-key-disabled-after-load");
    window->set_import_active(false);
    render_layout(*state, "arrow-key-after-enable");

    window->window().dispatch_key_press_event(slint::SharedString {slint::platform::key_codes::RightArrow});
    window->window().dispatch_key_release_event(slint::SharedString {slint::platform::key_codes::RightArrow});

    REQUIRE(navigate_next_calls == 1);
}

TEST_CASE("workspace layout: narrow workspace keeps the board and keyboard navigation usable", "[motif-slint-app][layout]")
{
    constexpr std::uint32_t width {960};
    constexpr std::uint32_t height {560};
    auto const state = use_snapshot_platform(width, height);
    auto window = WorkspaceWindow::create();
    window->set_has_database(true);
    auto dock = docked_window {};
    dock.show(*window, explorer_dock_layout());
    render_at_size(*state, width);
    window->set_board_loaded(true);
    window->set_board_load_serial(1);
    auto next_calls = 0;
    window->on_board_navigate_next([&next_calls]() -> void { ++next_calls; });

    auto const pixels = render_at_size(*state, width);
    auto const board = board_bounding_box(pixels, width);
    REQUIRE(board.found);
    CHECK(board.right - board.left >= 200);
    CHECK(board.bottom < static_cast<int>(height));
    window->window().dispatch_key_press_event(slint::SharedString {slint::platform::key_codes::RightArrow});
    window->window().dispatch_key_release_event(slint::SharedString {slint::platform::key_codes::RightArrow});
    CHECK(next_calls == 1);
}

namespace
{

using dock_events = docked_window;

// Games and Explorer tabbed on the left, Board in the center, Notation on the
// right and Import below; Engine-free, nothing hidden. The drag tests below
// read pixel positions from this arrangement.
auto tabbed_dock_layout() -> motif::slint_app::dock_layout
{
    using motif::slint_app::dock_panel_id;
    auto layout = motif::slint_app::previous_default_dock_layout();
    REQUIRE(motif::slint_app::place_panel(layout, dock_panel_id::explorer, {.target = "00", .edge = std::nullopt, .index = 1, .share = 0.5})
                .has_value());
    REQUIRE(motif::slint_app::select_panel(layout, dock_panel_id::game_browser).has_value());
    return layout;
}

// The tabbed layout has no engine placement, so the engine panel counts as
// hidden. Tests of the View menu that expect a single hidden panel give the
// engine a tab behind Import instead.
auto with_engine_behind_import(motif::slint_app::dock_layout layout) -> motif::slint_app::dock_layout
{
    using motif::slint_app::dock_panel_id;
    auto const import_area = layout.find_panel(dock_panel_id::import_status)->area;
    REQUIRE(motif::slint_app::place_panel(
                layout, dock_panel_id::engine_analysis, {.target = import_area, .edge = std::nullopt, .index = 1, .share = 0.5})
                .has_value());
    REQUIRE(motif::slint_app::select_panel(layout, dock_panel_id::import_status).has_value());
    return layout;
}

auto make_dock_window(dock_events& events) -> slint::ComponentHandle<WorkspaceWindow>
{
    auto window = WorkspaceWindow::create();
    window->set_has_database(true);
    window->set_is_scratch(true);
    window->set_display_name("Scratch");
    window->set_game_rows(std::make_shared<slint::VectorModel<GameRow>>());
    window->set_game_column_widths(std::make_shared<slint::VectorModel<std::int32_t>>());
    window->set_board_square_pieces(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_board_square_highlights(std::make_shared<slint::VectorModel<SquareHighlight>>());
    window->set_board_san_moves(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_search_matches(std::make_shared<slint::VectorModel<SearchMatchRow>>());
    window->set_search_continuations(std::make_shared<slint::VectorModel<ContinuationRow>>());
    events.show(*window, tabbed_dock_layout());
    return window;
}

// Real pointer events through the window, with the frame pumped after each so
// layout-derived state (insertion index, hit targets) is current, as it is in
// the application's event loop.
class pointer_driver
{
  public:
    pointer_driver(WorkspaceWindow& window, snapshot_state const& state)
        : window_ {window}
        , state_ {state}
    {
    }

    void pump() const
    {
        slint::platform::update_timers_and_animations();
        state_.window_adapter->render();
        slint::platform::update_timers_and_animations();
    }

    static auto at(float const x, float const y) -> slint::LogicalPosition
    {
        return slint::LogicalPosition {slint::Point<float> {.x = x, .y = y}};
    }

    void press(float const x, float const y) const
    {
        window_.window().dispatch_pointer_move_event(at(x, y));
        window_.window().dispatch_pointer_press_event(at(x, y), slint::PointerEventButton::Left);
        pump();
    }

    void move(float const x, float const y) const
    {
        window_.window().dispatch_pointer_move_event(at(x, y));
        pump();
    }

    void release(float const x, float const y) const
    {
        window_.window().dispatch_pointer_release_event(at(x, y), slint::PointerEventButton::Left);
        pump();
    }

    // The same events without pumping a frame, for a pointer that moves and
    // releases between two frames of the event loop.
    void move_unpumped(float const x, float const y) const { window_.window().dispatch_pointer_move_event(at(x, y)); }

    void release_unpumped(float const x, float const y) const
    {
        window_.window().dispatch_pointer_release_event(at(x, y), slint::PointerEventButton::Left);
    }

    void exit() const
    {
        window_.window().dispatch_pointer_exit_event();
        pump();
    }

    // Press at `from`, travel in small steps (a drag is a gesture, not a jump), release at `to`.
    void drag(float const from_x, float const from_y, float const to_x, float const to_y) const
    {
        press(from_x, from_y);
        constexpr auto steps = 12;
        for (auto step = 1; step <= steps; ++step) {
            auto const t = static_cast<float>(step) / static_cast<float>(steps);
            move(from_x + ((to_x - from_x) * t), from_y + ((to_y - from_y) * t));
        }
        release(to_x, to_y);
    }

  private:
    WorkspaceWindow& window_;
    snapshot_state const& state_;
};

}  // namespace

// Geometry of the 1440x760 default window. The MenuBar is drawn by Slint in
// the style the app is built with (cosmic: 48px) above all content, so the
// 14px window padding, the 32px header row and the 12px spacing put the dock
// stage's origin at (14, 106); it is 1412 wide. Areas are placed from the
// arrangement the host published, so the tests read them from the window.
// Tab strips are 40px, with tabs at stage y 4..36. In the left area the Games
// tab spans x 18..99 and the Explorer tab x 104..189 (hide buttons are the
// last 22px of a tab). Hidden panels have no on-screen tray: they are restored
// from the View > Show Panel menu, whose "View" title is at the left of the
// menu bar.
namespace
{
constexpr auto menu_bar_height = 48.0F;
constexpr auto menu_bar_y = menu_bar_height / 2.0F;
constexpr auto stage_x = 14.0F;
constexpr auto stage_y = 106.0F;
constexpr auto stage_width = 1412.0F;
constexpr auto stage_height = 598.0F;
constexpr auto tab_y = stage_y + 20.0F;
constexpr auto header_y = 78.0F;
constexpr auto games_x = 40.0F;
constexpr auto explorer_x = 130.0F;
constexpr auto games_hide_x = 85.0F;
// Slint's menus are drawn inside the window: "View" at the left of the bar,
// its only entry "Show Panel" on the first 40px row below the bar, and that
// entry's items in a submenu opened to the right of the 360px-wide first level.
constexpr auto view_menu_x = 20.0F;
constexpr auto show_panel_menu_x = 100.0F;
constexpr auto menu_row_y = menu_bar_height + 20.0F;
constexpr auto hidden_panel_menu_x = 500.0F;

using motif::slint_app::dock_panel_id;

struct dock_fixture
{
    std::shared_ptr<snapshot_state> state {use_snapshot_platform()};
    dock_events events;
    slint::ComponentHandle<WorkspaceWindow> window {make_dock_window(events)};
    pointer_driver driver {*window, *state};

    dock_fixture() { driver.pump(); }

    [[nodiscard]] auto layout() const -> motif::slint_app::dock_layout const& { return events.layout(); }

    // The published area that shows the panel as one of its tabs, in window coordinates.
    struct box
    {
        float x {0.0F};
        float y {0.0F};
        float width {0.0F};
        float height {0.0F};
        std::string path;
    };

    [[nodiscard]] auto area_of(std::string_view panel) const -> box
    {
        auto const areas = window->get_dock_areas();
        for (auto row = std::size_t {0}; row < areas->row_count(); ++row) {
            auto const area = *areas->row_data(row);
            for (auto tab = std::size_t {0}; tab < area.tabs->row_count(); ++tab) {
                if (std::string_view {area.tabs->row_data(tab)->id} == panel) {
                    return {.x = stage_x + area.x,
                            .y = stage_y + area.y,
                            .width = area.width,
                            .height = area.height,
                            .path = std::string {area.path}};
                }
            }
        }
        FAIL("no area shows " << panel);
        return {};
    }

    // A point on the first tab of the area showing the panel.
    [[nodiscard]] auto first_tab_x(std::string_view panel) const -> float { return area_of(panel).x + 32.0F; }

    [[nodiscard]] auto tabs_of(dock_panel_id panel) const -> std::vector<dock_panel_id>
    {
        return layout().node(layout().find_panel(panel)->area)->tabs;
    }

    [[nodiscard]] auto selected_in_area_of(dock_panel_id panel) const -> std::optional<dock_panel_id>
    {
        return layout().node(layout().find_panel(panel)->area)->selected;
    }
};

auto differing_pixels(std::vector<slint::Rgb8Pixel> const& a, std::vector<slint::Rgb8Pixel> const& b) -> std::ptrdiff_t
{
    return std::ranges::count_if(std::views::iota(std::size_t {0}, a.size()),
                                 [&](std::size_t const i) -> bool { return a[i].r != b[i].r || a[i].g != b[i].g || a[i].b != b[i].b; });
}

void press_key(dock_fixture const& fixture, slint::SharedString const& text)
{
    fixture.window->window().dispatch_key_press_event(text);
    fixture.window->window().dispatch_key_release_event(text);
    fixture.driver.pump();
}
}  // namespace

TEST_CASE("workspace layout: the default arrangement publishes five areas with the engine below the notation tabs",
          "[motif-slint-app][layout]")
{
    auto const state = use_snapshot_platform();
    auto window = WorkspaceWindow::create();
    auto dock = docked_window {};
    dock.show(*window, motif::slint_app::default_dock_layout());
    window->set_has_database(true);
    window->set_is_scratch(true);
    window->set_display_name("Scratch");
    window->set_game_rows(std::make_shared<slint::VectorModel<GameRow>>());
    window->set_game_column_widths(std::make_shared<slint::VectorModel<std::int32_t>>());
    window->set_board_square_pieces(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_board_square_highlights(std::make_shared<slint::VectorModel<SquareHighlight>>());
    window->set_board_san_moves(std::make_shared<slint::VectorModel<slint::SharedString>>());
    window->set_search_matches(std::make_shared<slint::VectorModel<SearchMatchRow>>());
    window->set_search_continuations(std::make_shared<slint::VectorModel<ContinuationRow>>());
    render_layout(*state, "default-arrangement");

    CHECK(window->get_dock_areas()->row_count() == 5);
    CHECK(window->get_dock_splits()->row_count() == 4);
    auto const frames = window->get_dock_panel_frames();
    // Order: games, board, notation, explorer, engine, import. Games is a tab behind Notation.
    CHECK_FALSE(frames->row_data(0)->shown);
    for (auto const panel : {1, 2, 3, 4, 5}) {
        CHECK(frames->row_data(static_cast<std::size_t>(panel))->shown);
    }
    auto const board = *frames->row_data(1);
    auto const notation = *frames->row_data(2);
    auto const explorer = *frames->row_data(3);
    auto const engine = *frames->row_data(4);
    CHECK(board.x < notation.x);
    CHECK(explorer.y > board.y);
    CHECK(engine.x > explorer.x);
    CHECK(engine.y == explorer.y);
    CHECK(window->get_hidden_panels()->row_count() == 0);
}

TEST_CASE("dock drag: the dock fills the stage with the published arrangement", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};

    auto const areas = fixture.window->get_dock_areas();
    REQUIRE(areas->row_count() == 4);
    auto const games = fixture.area_of("game_browser");
    CHECK(games.x == Catch::Approx(stage_x));
    CHECK(games.y == Catch::Approx(stage_y));
    // The stage reported by the window, not the controller's initial guess, decides the arrangement.
    auto const import = fixture.area_of("import_status");
    CHECK(import.width == Catch::Approx(stage_width));
    CHECK(import.y + import.height == Catch::Approx(stage_y + stage_height).margin(1.5));
    CHECK(fixture.window->get_dock_splits()->row_count() == 3);
    CHECK(fixture.window->get_dock_panel_frames()->row_data(1)->shown);
    CHECK_FALSE(fixture.window->get_dock_panel_frames()->row_data(3)->shown);
}

TEST_CASE("dock drag: dragging a tab across a neighbor reorders within its area", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};

    // Dropped on the right half of the Explorer tab: after it.
    fixture.driver.drag(games_x, tab_y, 180.0F, tab_y);
    CHECK(fixture.tabs_of(dock_panel_id::board).size() == 1);
    CHECK(fixture.tabs_of(dock_panel_id::game_browser) == std::vector {dock_panel_id::explorer, dock_panel_id::game_browser});

    // Dropped on the left half of the Games tab: before it. The tabs have swapped places.
    fixture.driver.drag(games_x + 90.0F, tab_y, 30.0F, tab_y);
    CHECK(fixture.tabs_of(dock_panel_id::game_browser) == std::vector {dock_panel_id::game_browser, dock_panel_id::explorer});

    // Empty strip space right of the last tab is still the end of the row.
    fixture.driver.drag(games_x, tab_y, 300.0F, tab_y);
    CHECK(fixture.tabs_of(dock_panel_id::game_browser) == std::vector {dock_panel_id::explorer, dock_panel_id::game_browser});
}

TEST_CASE("dock drag: a click selects and a sub-threshold wobble is still a click", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    REQUIRE(fixture.selected_in_area_of(dock_panel_id::game_browser) == dock_panel_id::game_browser);

    fixture.driver.press(explorer_x, tab_y);
    fixture.driver.release(explorer_x, tab_y);
    CHECK(fixture.selected_in_area_of(dock_panel_id::explorer) == dock_panel_id::explorer);

    fixture.driver.press(games_x, tab_y);
    fixture.driver.move(games_x + 3.0F, tab_y + 2.0F);
    fixture.driver.release(games_x + 3.0F, tab_y + 2.0F);
    CHECK(fixture.selected_in_area_of(dock_panel_id::explorer) == dock_panel_id::game_browser);
    CHECK(fixture.tabs_of(dock_panel_id::game_browser) == std::vector {dock_panel_id::game_browser, dock_panel_id::explorer});
}

TEST_CASE("dock drag: a tab dropped on another area's tab strip joins it, and the emptied area goes away",
          "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const notation = fixture.area_of("notation");
    auto const board = fixture.area_of("board");

    // The right area holds only Notation: after the drop it is gone and Board's area holds both tabs.
    fixture.driver.drag(notation.x + 32.0F, tab_y, board.x + 20.0F, tab_y);
    CHECK(fixture.tabs_of(dock_panel_id::board) == std::vector {dock_panel_id::notation, dock_panel_id::board});
    CHECK(fixture.window->get_dock_areas()->row_count() == 3);
    CHECK(fixture.selected_in_area_of(dock_panel_id::board) == dock_panel_id::notation);
}

TEST_CASE("dock drag: a tab dropped on an area's body becomes a tab there", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const board = fixture.area_of("board");

    fixture.driver.drag(fixture.first_tab_x("notation"), tab_y, board.x + (board.width / 2), board.y + (board.height / 2));
    CHECK(fixture.tabs_of(dock_panel_id::board) == std::vector {dock_panel_id::board, dock_panel_id::notation});
}

TEST_CASE("dock drag: dropping a tab on an area's edge splits the area", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const board = fixture.area_of("board");
    auto const middle = board.y + (board.height / 2);

    SECTION("left edge: the dragged panel gets a new area to the left")
    {
        fixture.driver.drag(fixture.first_tab_x("notation"), tab_y, board.x + 14.0F, middle);
        auto const notation = fixture.layout().find_panel(dock_panel_id::notation);
        auto const board_placement = fixture.layout().find_panel(dock_panel_id::board);
        REQUIRE(notation.has_value());
        REQUIRE(board_placement.has_value());
        CHECK(notation->area.substr(0, notation->area.size() - 1) == board_placement->area.substr(0, board_placement->area.size() - 1));
        CHECK(notation->area.back() == '0');
        CHECK(board_placement->area.back() == '1');
        auto const parent = fixture.layout().node(notation->area.substr(0, notation->area.size() - 1));
        CHECK(parent->axis == motif::slint_app::dock_axis::horizontal);
        CHECK(fixture.window->get_dock_areas()->row_count() == 4);
        // Both panels show, side by side, in the space Board had plus the one Notation left.
        CHECK(fixture.area_of("notation").x < fixture.area_of("board").x);
    }

    SECTION("bottom edge: the dragged panel is stacked under")
    {
        // Stacking two panels needs more height than the default arrangement leaves, so Import is hidden.
        auto layout = fixture.layout();
        REQUIRE(motif::slint_app::hide_panel(layout, dock_panel_id::import_status).has_value());
        fixture.events.show(*fixture.window, layout);
        fixture.driver.pump();
        auto const board = fixture.area_of("board");
        fixture.driver.drag(fixture.first_tab_x("notation"), tab_y, board.x + (board.width / 2), board.y + board.height - 14.0F);
        auto const notation = fixture.layout().find_panel(dock_panel_id::notation);
        REQUIRE(notation.has_value());
        auto const parent = fixture.layout().node(notation->area.substr(0, notation->area.size() - 1));
        CHECK(parent->axis == motif::slint_app::dock_axis::vertical);
        CHECK(notation->area.back() == '1');
        CHECK(fixture.area_of("notation").y > fixture.area_of("board").y);
    }

    SECTION("the window's left edge: against everything")
    {
        fixture.driver.drag(fixture.first_tab_x("notation"), tab_y, stage_x + 4.0F, stage_y + 300.0F);
        CHECK(fixture.layout().root.is_split());
        CHECK(fixture.layout().root.axis == motif::slint_app::dock_axis::horizontal);
        CHECK(fixture.layout().root.children[0].tabs == std::vector {dock_panel_id::notation});
        CHECK(fixture.area_of("notation").height == Catch::Approx(stage_height).margin(1.5));
    }
}

TEST_CASE("dock drag: dropping outside every area changes nothing, and a tab's hide button still hides it",
          "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const original = fixture.layout();
    auto const notation_x = fixture.first_tab_x("notation");

    // The menu bar and header row, above the stage.
    for (auto const& [x, y] : {std::pair {1200.0F, menu_bar_y},
                               std::pair {1120.0F, menu_bar_y},
                               std::pair {500.0F, menu_bar_y},
                               std::pair {1200.0F, header_y},
                               std::pair {900.0F, header_y}})
    {
        fixture.driver.drag(notation_x, tab_y, x, y);
        CHECK(fixture.layout() == original);
    }
    // The error strip below the stage.
    fixture.driver.drag(notation_x, tab_y, 700.0F, stage_y + stage_height + 20.0F);
    CHECK(fixture.layout() == original);

    // The tab's own hide button.
    fixture.driver.press(games_hide_x, tab_y);
    fixture.driver.release(games_hide_x, tab_y);
    CHECK_FALSE(fixture.layout().find_panel(dock_panel_id::game_browser).has_value());
    CHECK(fixture.layout().find_panel(dock_panel_id::explorer).has_value());
}

TEST_CASE("dock menu: the menu bar sits above the dock and tab strips start below it", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const pixels = render_layout(*fixture.state, "dock-menu-bar");

    // The "View" title is drawn in the bar: something differs from the plain window background there.
    auto const background = pixels[static_cast<std::size_t>(snapshot_platform::width) - 1];
    auto const bar_end = static_cast<std::size_t>(menu_bar_height) * snapshot_platform::width;
    auto const drawn = std::ranges::count_if(pixels.begin(),
                                             pixels.begin() + static_cast<std::ptrdiff_t>(bar_end),
                                             [&](slint::Rgb8Pixel const pixel) -> bool
                                             { return pixel.r != background.r || pixel.g != background.g || pixel.b != background.b; });
    CHECK(drawn > 0);

    // The header row sits where nothing selects; the strip below it does.
    fixture.driver.press(explorer_x, header_y);
    fixture.driver.release(explorer_x, header_y);
    CHECK(fixture.selected_in_area_of(dock_panel_id::game_browser) == dock_panel_id::game_browser);

    fixture.driver.press(explorer_x, tab_y);
    fixture.driver.release(explorer_x, tab_y);
    CHECK(fixture.selected_in_area_of(dock_panel_id::game_browser) == dock_panel_id::explorer);
}

TEST_CASE("dock menu: a hidden panel is not drawn anywhere in the window", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto layout = with_engine_behind_import(fixture.layout());
    REQUIRE(motif::slint_app::hide_panel(layout, dock_panel_id::import_status).has_value());
    fixture.events.show(*fixture.window, layout);
    fixture.driver.pump();
    auto const hidden = render_layout(*fixture.state, "dock-hidden-import");
    REQUIRE(fixture.window->get_hidden_panels()->row_count() == 1);

    // The tray is gone; the menu is closed, so a hidden panel is only in the model.
    fixture.window->set_hidden_panels(fixture.window->get_hidden_panels());
    fixture.driver.pump();
    CHECK(differing_pixels(hidden, render_layout(*fixture.state, "dock-hidden-import-again")) == 0);
}

TEST_CASE("dock menu: View > Show Panel restores a hidden panel where it was", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const original = with_engine_behind_import(fixture.layout());
    auto layout = original;
    REQUIRE(motif::slint_app::hide_panel(layout, dock_panel_id::import_status).has_value());
    fixture.events.show(*fixture.window, layout);
    fixture.driver.pump();

    fixture.driver.press(view_menu_x, menu_bar_y);
    fixture.driver.release(view_menu_x, menu_bar_y);
    fixture.driver.press(show_panel_menu_x, menu_row_y);
    fixture.driver.release(show_panel_menu_x, menu_row_y);
    CHECK_FALSE(fixture.layout().find_panel(dock_panel_id::import_status).has_value());
    fixture.driver.press(hidden_panel_menu_x, menu_row_y);
    fixture.driver.release(hidden_panel_menu_x, menu_row_y);
    CHECK(fixture.layout() == original);
    CHECK(fixture.window->get_hidden_panels()->row_count() == 0);
    CHECK(fixture.window->get_dock_areas()->row_count() == 4);
}

TEST_CASE("dock drag: Escape abandons a drag", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const original = fixture.layout();
    auto const board = fixture.area_of("board");

    fixture.driver.press(games_x, tab_y);
    fixture.driver.move(300.0F, 200.0F);
    fixture.driver.move(board.x + (board.width / 2), board.y + (board.height / 2));
    fixture.window->window().dispatch_key_press_event(slint::SharedString {slint::platform::key_codes::Escape});
    fixture.window->window().dispatch_key_release_event(slint::SharedString {slint::platform::key_codes::Escape});
    fixture.driver.pump();
    fixture.driver.release(board.x + (board.width / 2), board.y + (board.height / 2));
    CHECK(fixture.layout() == original);

    // The abandoned gesture leaves no stale state behind.
    fixture.driver.drag(games_x, tab_y, board.x + (board.width / 2), board.y + (board.height / 2));
    CHECK(fixture.tabs_of(dock_panel_id::board) == std::vector {dock_panel_id::board, dock_panel_id::game_browser});
}

TEST_CASE("dock drag: keyboard hides and reorders the focused tab", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};

    fixture.driver.press(games_x, tab_y);
    fixture.driver.release(games_x, tab_y);

    fixture.window->window().dispatch_key_press_event(slint::SharedString {slint::platform::key_codes::Control});
    press_key(fixture, slint::SharedString {slint::platform::key_codes::RightArrow});
    fixture.window->window().dispatch_key_release_event(slint::SharedString {slint::platform::key_codes::Control});
    CHECK(fixture.tabs_of(dock_panel_id::game_browser) == std::vector {dock_panel_id::explorer, dock_panel_id::game_browser});

    press_key(fixture, slint::SharedString {slint::platform::key_codes::Delete});
    CHECK_FALSE(fixture.layout().find_panel(dock_panel_id::game_browser).has_value());
}

TEST_CASE("dock drag: a drop preview is drawn while dragging and gone afterwards", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const board = fixture.area_of("board");
    auto const idle = render_layout(*fixture.state, "dock-idle");

    fixture.driver.press(fixture.first_tab_x("notation"), tab_y);
    fixture.driver.move(900.0F, 300.0F);
    fixture.driver.move(board.x + (board.width / 2), board.y + (board.height / 2));
    auto const over_body = render_layout(*fixture.state, "dock-drag-over-body");
    // The target area is tinted and outlined, and the ghost follows the pointer.
    CHECK(differing_pixels(idle, over_body) > 20000);

    fixture.driver.move(board.x + 14.0F, board.y + (board.height / 2));
    auto const over_edge = render_layout(*fixture.state, "dock-drag-over-edge");
    // Only half the area is previewed for an edge, so the picture differs again.
    CHECK(differing_pixels(over_body, over_edge) > 5000);

    fixture.driver.release(board.x + 14.0F, board.y + (board.height / 2));
    CHECK(fixture.layout().find_panel(dock_panel_id::notation)->area.back() == '0');
    // Everything the drag drew is gone once it ends: only the new arrangement remains.
    auto const after = render_layout(*fixture.state, "dock-after-drop");
    CHECK(differing_pixels(over_edge, after) > 5000);
}

TEST_CASE("dock drag: a panel's own area body is not a drop target, but its tab strip still reorders",
          "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const original = fixture.layout();
    auto const board = fixture.area_of("board");

    // Board is alone in its area: neither its middle nor its edges do anything.
    fixture.driver.drag(fixture.first_tab_x("board"), tab_y, board.x + (board.width / 2), board.y + (board.height / 2));
    CHECK(fixture.layout() == original);
    fixture.driver.drag(fixture.first_tab_x("board"), tab_y, board.x + 14.0F, board.y + (board.height / 2));
    CHECK(fixture.layout() == original);

    // Games shares its area with Explorer: the strip reorders, and the area's edge splits it off.
    fixture.driver.drag(games_x, tab_y, 180.0F, tab_y);
    CHECK(fixture.tabs_of(dock_panel_id::game_browser) == std::vector {dock_panel_id::explorer, dock_panel_id::game_browser});
    auto const games = fixture.area_of("game_browser");
    fixture.driver.drag(fixture.first_tab_x("game_browser"), tab_y, games.x + 30.0F, games.y + (games.height / 2));
    CHECK(fixture.tabs_of(dock_panel_id::game_browser).size() == 1);
    CHECK(fixture.tabs_of(dock_panel_id::explorer).size() == 1);
}

TEST_CASE("dock drag: a release right after the final move uses the position the pointer ended on", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const board = fixture.area_of("board");
    auto const original = fixture.layout();

    // Final move and release arrive before any frame: the target must not lag behind.
    fixture.driver.press(explorer_x, tab_y);
    fixture.driver.move(300.0F, tab_y);
    fixture.driver.move_unpumped(30.0F, tab_y);
    fixture.driver.release_unpumped(30.0F, tab_y);
    fixture.driver.pump();
    CHECK(fixture.tabs_of(dock_panel_id::game_browser) == std::vector {dock_panel_id::explorer, dock_panel_id::game_browser});

    // The drop target is derived from the same pointer position: a release over the menu bar does nothing.
    auto const before_menu = fixture.layout();
    fixture.driver.press(fixture.first_tab_x("notation"), tab_y);
    fixture.driver.move(900.0F, 300.0F);
    fixture.driver.move_unpumped(1200.0F, menu_bar_y);
    fixture.driver.release_unpumped(1200.0F, menu_bar_y);
    fixture.driver.pump();
    CHECK(fixture.layout() == before_menu);

    // And leaving the menu bar the same way lands in the area under the pointer.
    fixture.driver.press(fixture.first_tab_x("notation"), tab_y);
    fixture.driver.move(1200.0F, menu_bar_y);
    fixture.driver.move_unpumped(board.x + (board.width / 2), board.y + (board.height / 2));
    fixture.driver.release_unpumped(board.x + (board.width / 2), board.y + (board.height / 2));
    fixture.driver.pump();
    CHECK(fixture.tabs_of(dock_panel_id::board) == std::vector {dock_panel_id::board, dock_panel_id::notation});
    CHECK(original != fixture.layout());
}

TEST_CASE("dock drag: a release completes at the target the last move showed", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};

    // The insertion marker was at the end of the row when the button came up;
    // a release carrying a different position must not redirect the drop.
    fixture.driver.press(games_x, tab_y);
    fixture.driver.move(300.0F, tab_y);
    fixture.driver.release_unpumped(30.0F, tab_y);
    fixture.driver.pump();
    CHECK(fixture.tabs_of(dock_panel_id::game_browser) == std::vector {dock_panel_id::explorer, dock_panel_id::game_browser});
}

TEST_CASE("dock drag: a canceled pointer gesture abandons the drag", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const original = fixture.layout();
    auto const board = fixture.area_of("board");
    auto const idle = render_layout(*fixture.state, "dock-cancel-idle");

    fixture.driver.press(games_x, tab_y);
    fixture.driver.move(300.0F, 200.0F);
    fixture.driver.move(board.x + (board.width / 2), board.y + (board.height / 2));
    fixture.driver.exit();
    fixture.driver.release(board.x + (board.width / 2), board.y + (board.height / 2));
    CHECK(fixture.layout() == original);

    // Nothing the drag drew survives the cancel.
    auto const after = render_layout(*fixture.state, "dock-cancel-after");
    CHECK(differing_pixels(idle, after) < 2000);

    fixture.driver.drag(games_x, tab_y, board.x + (board.width / 2), board.y + (board.height / 2));
    CHECK(fixture.tabs_of(dock_panel_id::board) == std::vector {dock_panel_id::board, dock_panel_id::game_browser});
}

TEST_CASE("dock drag: a busy workspace does not start or complete a drag", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const original = fixture.layout();
    auto const board = fixture.area_of("board");

    fixture.window->set_busy(true);
    fixture.driver.pump();
    fixture.driver.drag(games_x, tab_y, board.x + (board.width / 2), board.y + (board.height / 2));
    fixture.driver.drag(fixture.first_tab_x("notation"), tab_y, board.x + 14.0F, board.y + 100.0F);
    CHECK(fixture.layout() == original);

    // A click is not a drag and still selects.
    fixture.driver.press(explorer_x, tab_y);
    fixture.driver.release(explorer_x, tab_y);
    CHECK(fixture.selected_in_area_of(dock_panel_id::game_browser) == dock_panel_id::explorer);

    // Work that begins mid-drag abandons it.
    fixture.window->set_busy(false);
    fixture.driver.pump();
    auto const before_drag = fixture.layout();
    fixture.driver.press(games_x, tab_y);
    fixture.driver.move(300.0F, 200.0F);
    fixture.driver.move(board.x + (board.width / 2), board.y + (board.height / 2));
    fixture.window->set_busy(true);
    fixture.driver.pump();
    fixture.driver.release(board.x + (board.width / 2), board.y + (board.height / 2));
    CHECK(fixture.layout() == before_drag);

    fixture.window->set_busy(false);
    fixture.driver.pump();
    fixture.driver.drag(games_x, tab_y, board.x + (board.width / 2), board.y + (board.height / 2));
    CHECK(fixture.tabs_of(dock_panel_id::board) == std::vector {dock_panel_id::board, dock_panel_id::game_browser});
}

TEST_CASE("dock drag: tabs are reachable with the Tab key", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};

    // Reset layout and Close precede the area strips in the focus order.
    press_key(fixture, slint::SharedString {slint::platform::key_codes::Tab});
    press_key(fixture, slint::SharedString {slint::platform::key_codes::Tab});
    press_key(fixture, slint::SharedString {slint::platform::key_codes::Tab});
    press_key(fixture, slint::SharedString {" "});
    CHECK(fixture.selected_in_area_of(dock_panel_id::game_browser) == dock_panel_id::game_browser);

    press_key(fixture, slint::SharedString {slint::platform::key_codes::Tab});
    press_key(fixture, slint::SharedString {" "});
    CHECK(fixture.selected_in_area_of(dock_panel_id::game_browser) == dock_panel_id::explorer);
}

TEST_CASE("dock drag: keyboard focus follows a panel when Control and arrow keys reorder it", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};

    fixture.driver.press(games_x, tab_y);
    fixture.driver.release(games_x, tab_y);

    fixture.window->window().dispatch_key_press_event(slint::SharedString {slint::platform::key_codes::Control});
    press_key(fixture, slint::SharedString {slint::platform::key_codes::RightArrow});
    CHECK(fixture.tabs_of(dock_panel_id::game_browser) == std::vector {dock_panel_id::explorer, dock_panel_id::game_browser});
    // Games is now last; the next press must still act on Games, not on whatever now sits at position 0.
    press_key(fixture, slint::SharedString {slint::platform::key_codes::RightArrow});
    CHECK(fixture.tabs_of(dock_panel_id::game_browser) == std::vector {dock_panel_id::explorer, dock_panel_id::game_browser});
    press_key(fixture, slint::SharedString {slint::platform::key_codes::LeftArrow});
    fixture.window->window().dispatch_key_release_event(slint::SharedString {slint::platform::key_codes::Control});
    CHECK(fixture.tabs_of(dock_panel_id::game_browser) == std::vector {dock_panel_id::game_browser, dock_panel_id::explorer});
}

TEST_CASE("dock resize: dragging a splitter resizes its neighbors and keeps the rest", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const games_before = fixture.area_of("game_browser");
    auto const board_before = fixture.area_of("board");
    auto const notation_before = fixture.area_of("notation");
    auto const gap_x = games_before.x + games_before.width + (motif::slint_app::dock_gap / 2.0F);
    auto const gap_y = games_before.y + (games_before.height / 2);

    fixture.driver.drag(gap_x, gap_y, gap_x + 80.0F, gap_y);
    auto const games_after = fixture.area_of("game_browser");
    auto const board_after = fixture.area_of("board");
    CHECK(games_after.width == Catch::Approx(games_before.width + 80.0F).margin(2.0));
    CHECK(board_after.x == Catch::Approx(board_before.x + 80.0F).margin(2.0));
    CHECK(board_after.x + board_after.width == Catch::Approx(board_before.x + board_before.width).margin(2.0));
    // Splitters further right are untouched.
    CHECK(fixture.area_of("notation").width == Catch::Approx(notation_before.width).margin(0.5));
    CHECK(fixture.layout().node("0")->ratio > 0.3);

    // Dragging as far as possible stops at the board's minimum width.
    auto const gap2_x = games_after.x + games_after.width + (motif::slint_app::dock_gap / 2.0F);
    fixture.driver.drag(gap2_x, gap_y, gap2_x + 2000.0F, gap_y);
    CHECK(fixture.area_of("board").width >= 282.0F - 0.5F);
    CHECK(fixture.area_of("notation").x > fixture.area_of("board").x);
    auto const stored = fixture.layout();
    CHECK(motif::slint_app::validate(stored).has_value());

    // Escape during a drag restores where it started.
    auto const games_final = fixture.area_of("game_browser");
    auto const gap3_x = games_final.x + games_final.width + (motif::slint_app::dock_gap / 2.0F);
    fixture.driver.press(gap3_x, gap_y);
    fixture.driver.move(gap3_x - 60.0F, gap_y);
    fixture.driver.move(gap3_x - 120.0F, gap_y);
    press_key(fixture, slint::SharedString {slint::platform::key_codes::Escape});
    fixture.driver.release(gap3_x - 120.0F, gap_y);
    CHECK(fixture.area_of("game_browser").width == Catch::Approx(games_final.width).margin(1.5));
}

TEST_CASE("dock resize: the keyboard resizes a focused splitter", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const games = fixture.area_of("game_browser");
    auto const gap_x = games.x + games.width + (motif::slint_app::dock_gap / 2.0F);
    auto const gap_y = games.y + (games.height / 2);

    // A click focuses the splitter without moving it.
    fixture.driver.press(gap_x, gap_y);
    fixture.driver.release(gap_x, gap_y);
    CHECK(fixture.area_of("game_browser").width == Catch::Approx(games.width).margin(1.0));
    press_key(fixture, slint::SharedString {slint::platform::key_codes::RightArrow});
    CHECK(fixture.area_of("game_browser").width == Catch::Approx(games.width + 16.0F).margin(1.0));
    press_key(fixture, slint::SharedString {slint::platform::key_codes::LeftArrow});
    press_key(fixture, slint::SharedString {slint::platform::key_codes::LeftArrow});
    CHECK(fixture.area_of("game_browser").width == Catch::Approx(games.width - 16.0F).margin(1.0));
}

TEST_CASE("dock resize: the window's stage size, not a stored size, decides the pixels", "[motif-slint-app][layout][dock-drag]")
{
    auto fixture = dock_fixture {};
    auto const wide = fixture.area_of("game_browser").width;
    auto const ratio_before = fixture.layout().node("0")->ratio;

    // Shrinking the window rescales the areas and leaves the stored shares alone.
    fixture.window->window().set_size(slint::LogicalSize {slint::Size<float> {.width = 1100.0F, .height = 700.0F}});
    fixture.driver.pump();
    auto const narrow = fixture.area_of("game_browser").width;
    CHECK(narrow < wide);
    CHECK(narrow >= 242.0F - 0.5F);
    CHECK(fixture.layout().node("0")->ratio == Catch::Approx(ratio_before));
}

namespace
{

constexpr auto browser_row_count = 6;
constexpr auto browser_row_height = 34.0F;
constexpr auto browser_click_x = 60.0F;

auto browser_rows() -> std::shared_ptr<slint::VectorModel<GameRow>>
{
    auto rows = std::vector<GameRow> {};
    for (auto i = 0; i < browser_row_count; ++i) {
        rows.push_back(GameRow {.white = slint::SharedString {"White " + std::to_string(i)},
                                .black = slint::SharedString {"Black " + std::to_string(i)},
                                .result = slint::SharedString {"1-0"},
                                .event = slint::SharedString {"Event"},
                                .date = slint::SharedString {"2020.01.01"},
                                .eco = slint::SharedString {"B01"},
                                .loaded = false});
    }
    return std::make_shared<slint::VectorModel<GameRow>>(std::move(rows));
}

// The Games panel wired the way the application wires it: selecting a row
// makes the host publish a brand-new row model, which recreates every row.
struct browser_fixture
{
    std::shared_ptr<snapshot_state> state {use_snapshot_platform()};
    dock_events events;
    slint::ComponentHandle<WorkspaceWindow> window {make_dock_window(events)};
    pointer_driver driver {*window, *state};
    std::vector<int> selected;
    int activations {0};
    std::vector<int> moves;
    float first_row_y {0.0F};

    browser_fixture()
    {
        window->set_game_rows(browser_rows());
        auto* const raw = &*window;
        window->on_game_selected(
            [this, raw](std::int32_t const row) -> void
            {
                selected.push_back(row);
                raw->set_game_rows(browser_rows());
                raw->set_game_selected_row(row);
            });
        window->on_game_activate_requested([this]() -> void { ++activations; });
        window->on_game_move_selection([this](std::int32_t const delta) -> void { moves.push_back(delta); });
        driver.pump();
        locate_first_row();
    }

    // Slides a click down the panel until a row reports itself. That click
    // lands on row 0, so tests use other rows to keep their own click
    // history clean. Row k then spans first_row_y - 2 + 34k onwards.
    void locate_first_row()
    {
        constexpr auto step = 4.0F;
        for (auto y = 120.0F; y < 700.0F && selected.empty(); y += step) {
            driver.press(browser_click_x, y);
            driver.release(browser_click_x, y);
            first_row_y = y;
        }
        REQUIRE(selected == std::vector<int> {0});
        selected.clear();
        activations = 0;
    }

    [[nodiscard]] auto row_y(int const row) const -> float
    {
        return first_row_y - 2.0F + (browser_row_height * static_cast<float>(row)) + 17.0F;
    }

    void click(int const row) const
    {
        driver.press(browser_click_x, row_y(row));
        driver.release(browser_click_x, row_y(row));
    }

    void press_key(slint::SharedString const& key) const
    {
        window->window().dispatch_key_press_event(key);
        window->window().dispatch_key_release_event(key);
        driver.pump();
    }
};

}  // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("game browser: a double click opens the row even though selecting it rebuilds the list",
          "[motif-slint-app][layout][game-browser]")
{
    auto fixture = browser_fixture {};

    fixture.click(3);
    CHECK(fixture.selected == std::vector<int> {3});
    CHECK(fixture.activations == 0);

    fixture.click(3);
    CHECK(fixture.selected == std::vector<int> {3, 3});
    CHECK(fixture.activations == 1);

    // The pair is consumed: a third click starts a new pair instead of
    // opening the game again.
    fixture.click(3);
    CHECK(fixture.activations == 1);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("game browser: clicks on different rows, or far apart in time, do not open a game", "[motif-slint-app][layout][game-browser]")
{
    auto fixture = browser_fixture {};

    fixture.click(2);
    fixture.click(3);
    CHECK(fixture.activations == 0);

    constexpr auto slower_than_a_double_click = std::chrono::milliseconds {700};
    std::this_thread::sleep_for(slower_than_a_double_click);
    fixture.driver.pump();
    fixture.click(3);
    CHECK(fixture.activations == 0);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("game browser: the keyboard still works after a click rebuilds the list", "[motif-slint-app][layout][game-browser]")
{
    auto fixture = browser_fixture {};

    fixture.click(3);
    fixture.press_key(slint::SharedString {slint::platform::key_codes::DownArrow});
    fixture.press_key(slint::SharedString {slint::platform::key_codes::UpArrow});
    CHECK(fixture.moves == std::vector<int> {1, -1});

    fixture.press_key(slint::SharedString {slint::platform::key_codes::Return});
    CHECK(fixture.activations == 1);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST_CASE("game browser: a busy browser ignores double clicks and keys", "[motif-slint-app][layout][game-browser]")
{
    auto fixture = browser_fixture {};
    fixture.window->set_browser_busy(true);
    fixture.driver.pump();

    fixture.click(3);
    fixture.click(3);
    fixture.press_key(slint::SharedString {slint::platform::key_codes::Return});
    CHECK(fixture.selected.empty());
    CHECK(fixture.activations == 0);
}
