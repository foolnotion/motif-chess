#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "motif/slint_app/dock_layout.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

namespace
{

using Catch::Approx;
using motif::slint_app::compute_dock_view;
using motif::slint_app::dock_area_view;
using motif::slint_app::dock_axis;
using motif::slint_app::dock_drop;
using motif::slint_app::dock_edge;
using motif::slint_app::dock_error;
using motif::slint_app::dock_layout;
using motif::slint_app::dock_panel_id;
using motif::slint_app::dock_path;
using motif::slint_app::dock_rect;
using motif::slint_app::dock_size;
using motif::slint_app::dock_view;
using motif::slint_app::make_dock_area;
using motif::slint_app::make_dock_split;

constexpr std::array all_panels {
    dock_panel_id::game_browser,
    dock_panel_id::board,
    dock_panel_id::notation,
    dock_panel_id::explorer,
    dock_panel_id::engine_analysis,
    dock_panel_id::import_status,
};

auto const bad_panel = static_cast<dock_panel_id>(99);

constexpr dock_size wide_stage {.width = 1412.0F, .height = 700.0F};

auto area_path(dock_layout const& layout, dock_panel_id panel) -> dock_path
{
    auto const placement = layout.find_panel(panel);
    REQUIRE(placement.has_value());
    return placement->area;
}

auto tabs_with(dock_layout const& layout, dock_panel_id panel) -> std::vector<dock_panel_id>
{
    return layout.node(area_path(layout, panel))->tabs;
}

auto placed_count(dock_layout const& layout) -> std::size_t
{
    return static_cast<std::size_t>(
        std::ranges::count_if(all_panels, [&](dock_panel_id panel) -> bool { return layout.find_panel(panel).has_value(); }));
}

// Board | Notation, each alone in its area.
auto two_panel_layout(dock_axis axis = dock_axis::horizontal, double share = 0.4) -> dock_layout
{
    auto layout = dock_layout {};
    layout.root = make_dock_split(axis, share, make_dock_area({dock_panel_id::board}), make_dock_area({dock_panel_id::notation}));
    return layout;
}

auto tab_drop(dock_path target, std::size_t index) -> dock_drop
{
    return {.target = std::move(target), .edge = std::nullopt, .index = index, .share = 0.5};
}

auto edge_drop(dock_path target, dock_edge edge, double share = 0.5) -> dock_drop
{
    return {.target = std::move(target), .edge = edge, .index = 0, .share = share};
}

auto area_of(dock_view const& view, dock_panel_id panel) -> dock_area_view const&
{
    auto const found = std::ranges::find_if(
        view.areas, [&](dock_area_view const& area) -> bool { return std::ranges::find(area.tabs, panel) != area.tabs.end(); });
    REQUIRE(found != view.areas.end());
    return *found;
}

auto overlaps(dock_rect const& a, dock_rect const& b) -> bool
{
    return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
}

// Version 1 JSON from per-zone fragments, so each test varies one thing.
constexpr std::string_view left_json {R"({"tabs":["game_browser"],"selected":"game_browser"})"};
constexpr std::string_view center_json {R"({"tabs":["board"],"selected":"board"})"};
constexpr std::string_view right_json {R"({"tabs":["notation","explorer"],"selected":"notation"})"};
constexpr std::string_view bottom_json {R"({"tabs":["import_status"],"selected":"import_status"})"};
constexpr std::string_view empty_zone_json {R"({"tabs":[]})"};

auto v1_json(std::string_view left = left_json,
             std::string_view center = center_json,
             std::string_view right = right_json,
             std::string_view bottom = bottom_json,
             int version = 1) -> std::string
{
    auto json = std::string {R"({"schema_version":)"} + std::to_string(version) + R"(,"zones":{"left":)";
    json += left;
    json += R"(,"center":)";
    json += center;
    json += R"(,"right":)";
    json += right;
    json += R"(,"bottom":)";
    json += bottom;
    json += "}}";
    return json;
}

auto v2_json(std::string_view root) -> std::string
{
    return std::string {R"({"schema_version":2,"root":)"} + std::string {root} + "}";
}

// The default of the releases before the engine panel existed, reached through
// the version 1 migration: games, board and notation with explorer side by
// side above Import. Most tests below exercise docking mechanics on it because
// it has a column, a tabbed area and a bottom strip.
auto legacy_layout() -> dock_layout
{
    auto parsed = motif::slint_app::parse_dock_layout(v1_json());
    REQUIRE(parsed.has_value());
    return std::move(*parsed);
}

}  // namespace

TEST_CASE("dock_layout: default puts the board above-left, notation and games above-right, explorer and engine below",
          "[motif-slint-app][dock-layout]")
{
    auto const layout = motif::slint_app::default_dock_layout();

    REQUIRE(layout.schema_version == motif::slint_app::dock_layout_schema_version);
    REQUIRE(validate(layout).has_value());
    REQUIRE(placed_count(layout) == motif::slint_app::dock_panel_count);
    REQUIRE(motif::slint_app::dock_hidden_panels(layout).empty());

    // (Board | Notation and Games) above (Explorer | Engine), all above Import.
    REQUIRE(area_path(layout, dock_panel_id::board) == "000");
    REQUIRE(area_path(layout, dock_panel_id::notation) == "001");
    REQUIRE(area_path(layout, dock_panel_id::game_browser) == "001");
    REQUIRE(area_path(layout, dock_panel_id::explorer) == "010");
    REQUIRE(area_path(layout, dock_panel_id::engine_analysis) == "011");
    REQUIRE(area_path(layout, dock_panel_id::import_status) == "1");
    REQUIRE(layout.root.axis == dock_axis::vertical);
    REQUIRE(layout.node("0")->axis == dock_axis::vertical);
    REQUIRE(layout.node("00")->axis == dock_axis::horizontal);
    REQUIRE(layout.node("01")->axis == dock_axis::horizontal);
    REQUIRE(layout.node("001")->tabs == std::vector {dock_panel_id::notation, dock_panel_id::game_browser});
    REQUIRE(layout.node("001")->selected == dock_panel_id::notation);
    REQUIRE(motif::slint_app::default_dock_layout() == layout);
}

TEST_CASE("dock_layout: the previous default is the version 1 default arrangement without engine analysis",
          "[motif-slint-app][dock-layout]")
{
    auto const previous = motif::slint_app::previous_default_dock_layout();
    REQUIRE(validate(previous).has_value());
    REQUIRE(previous == legacy_layout());
    REQUIRE_FALSE(previous.find_panel(dock_panel_id::engine_analysis).has_value());
    REQUIRE(previous != motif::slint_app::default_dock_layout());
}

TEST_CASE("dock_layout: reset restores the current default", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();
    reset(layout);
    REQUIRE(layout == motif::slint_app::default_dock_layout());
}

TEST_CASE("dock_layout: find_panel and node follow paths", "[motif-slint-app][dock-layout]")
{
    auto const layout = legacy_layout();

    REQUIRE(layout.find_panel(dock_panel_id::explorer) == motif::slint_app::dock_placement {.area = "011", .index = 1});
    REQUIRE(layout.node("") == &layout.root);
    REQUIRE(layout.node("0")->is_split());
    REQUIRE(layout.node("2") == nullptr);
    REQUIRE(layout.node("0x") == nullptr);
    REQUIRE(layout.node("1000") == nullptr);
}

TEST_CASE("dock_layout: validate rejects each invariant failure", "[motif-slint-app][dock-layout]")
{
    auto const expect_invalid = [](dock_layout const& layout, dock_error expected) -> void
    {
        auto const result = validate(layout);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error() == expected);
    };

    SECTION("incompatible schema version")
    {
        auto layout = legacy_layout();
        layout.schema_version = motif::slint_app::dock_layout_schema_version + 1;
        expect_invalid(layout, dock_error::unsupported_schema_version);
        layout.schema_version = 0;
        expect_invalid(layout, dock_error::unsupported_schema_version);
    }

    SECTION("panels")
    {
        auto layout = legacy_layout();
        layout.node("1")->tabs.push_back(dock_panel_id::board);
        expect_invalid(layout, dock_error::duplicate_panel);

        layout = legacy_layout();
        layout.node("1")->tabs.push_back(bad_panel);
        expect_invalid(layout, dock_error::unknown_panel);
    }

    SECTION("selection")
    {
        auto layout = legacy_layout();
        layout.node("1")->selected = dock_panel_id::notation;
        expect_invalid(layout, dock_error::invalid_selection);

        layout = legacy_layout();
        layout.node("1")->selected.reset();
        expect_invalid(layout, dock_error::invalid_selection);

        layout = dock_layout {};
        layout.root.selected = dock_panel_id::board;
        expect_invalid(layout, dock_error::invalid_selection);
    }

    SECTION("structure")
    {
        auto layout = legacy_layout();
        layout.node("0")->children.pop_back();
        expect_invalid(layout, dock_error::invalid_structure);

        layout = legacy_layout();
        layout.node("0")->tabs.push_back(dock_panel_id::engine_analysis);
        expect_invalid(layout, dock_error::invalid_structure);

        layout = legacy_layout();
        layout.node("1")->tabs.clear();
        layout.node("1")->selected.reset();
        expect_invalid(layout, dock_error::invalid_structure);

        layout = two_panel_layout();
        layout.root.axis = static_cast<dock_axis>(7);
        expect_invalid(layout, dock_error::invalid_structure);

        // A chain of splits deeper than any layout of six panels could need.
        layout = dock_layout {};
        layout.root = make_dock_area({dock_panel_id::board});
        for (auto depth = 0; depth < 8; ++depth) {
            layout.root = make_dock_split(dock_axis::horizontal, 0.5, std::move(layout.root), make_dock_area({}));
        }
        expect_invalid(layout, dock_error::invalid_structure);
    }

    SECTION("split shares")
    {
        for (auto const share :
             {0.0, 0.04, 0.96, 1.0, -1.0, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()})
        {
            auto layout = two_panel_layout(dock_axis::horizontal, share);
            expect_invalid(layout, dock_error::invalid_ratio);
        }
        REQUIRE(validate(two_panel_layout(dock_axis::horizontal, motif::slint_app::dock_min_share)).has_value());
        REQUIRE(validate(two_panel_layout(dock_axis::vertical, motif::slint_app::dock_max_share)).has_value());
    }

    SECTION("an empty root is the only empty area allowed")
    {
        REQUIRE(validate(dock_layout {}).has_value());
    }
}

TEST_CASE("dock_layout: placing a panel in another area as a tab removes the area it emptied", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();

    REQUIRE(place_panel(layout, dock_panel_id::game_browser, tab_drop("010", 1)).has_value());

    REQUIRE(validate(layout).has_value());
    REQUIRE(tabs_with(layout, dock_panel_id::board) == std::vector {dock_panel_id::board, dock_panel_id::game_browser});
    REQUIRE(layout.node(area_path(layout, dock_panel_id::board))->selected == dock_panel_id::game_browser);
    // The left column is gone: Board's area and Notation's now split the top row.
    REQUIRE(area_path(layout, dock_panel_id::board) == "00");
    REQUIRE(area_path(layout, dock_panel_id::notation) == "01");
    REQUIRE(layout.node("0")->ratio == Approx(0.6486));
    REQUIRE(placed_count(layout) == 5);
}

TEST_CASE("dock_layout: leaving a tab behind repairs the old area's selection", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();

    REQUIRE(place_panel(layout, dock_panel_id::notation, tab_drop("010", 1)).has_value());

    REQUIRE(layout.node("011")->tabs == std::vector {dock_panel_id::explorer});
    REQUIRE(layout.node("011")->selected == dock_panel_id::explorer);
    REQUIRE(layout.node("010")->selected == dock_panel_id::notation);
}

TEST_CASE("dock_layout: dropping on an edge splits the area on that side", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();

    SECTION("right: the new area is second and takes its share")
    {
        REQUIRE(place_panel(layout, dock_panel_id::explorer, edge_drop("010", dock_edge::right, 0.4)).has_value());
        auto const* const split = layout.node("010");
        REQUIRE(split->is_split());
        REQUIRE(split->axis == dock_axis::horizontal);
        REQUIRE(split->ratio == Approx(0.6));
        REQUIRE(split->children[0].tabs == std::vector {dock_panel_id::board});
        REQUIRE(split->children[1].tabs == std::vector {dock_panel_id::explorer});
        REQUIRE(split->children[1].selected == dock_panel_id::explorer);
        REQUIRE(layout.node("011")->tabs == std::vector {dock_panel_id::notation});
    }

    SECTION("top: the new area is first and takes its share")
    {
        REQUIRE(place_panel(layout, dock_panel_id::explorer, edge_drop("010", dock_edge::top, 0.3)).has_value());
        auto const* const split = layout.node("010");
        REQUIRE(split->axis == dock_axis::vertical);
        REQUIRE(split->ratio == Approx(0.3));
        REQUIRE(split->children[0].tabs == std::vector {dock_panel_id::explorer});
        REQUIRE(split->children[1].tabs == std::vector {dock_panel_id::board});
    }

    SECTION("left and bottom")
    {
        REQUIRE(place_panel(layout, dock_panel_id::explorer, edge_drop("010", dock_edge::left)).has_value());
        REQUIRE(layout.node("010")->axis == dock_axis::horizontal);
        REQUIRE(layout.node("010")->children[0].tabs == std::vector {dock_panel_id::explorer});
        REQUIRE(place_panel(layout, dock_panel_id::notation, edge_drop("1", dock_edge::bottom)).has_value());
        REQUIRE(layout.node("1")->axis == dock_axis::vertical);
        REQUIRE(layout.node("1")->children[1].tabs == std::vector {dock_panel_id::notation});
        REQUIRE(layout.node("1")->children[0].tabs == std::vector {dock_panel_id::import_status});
    }

    REQUIRE(validate(layout).has_value());
}

TEST_CASE("dock_layout: a split can pull one tab out of its own area", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();

    REQUIRE(place_panel(layout, dock_panel_id::notation, edge_drop("011", dock_edge::bottom)).has_value());

    auto const* const split = layout.node("011");
    REQUIRE(split->is_split());
    REQUIRE(split->children[0].tabs == std::vector {dock_panel_id::explorer});
    REQUIRE(split->children[0].selected == dock_panel_id::explorer);
    REQUIRE(split->children[1].tabs == std::vector {dock_panel_id::notation});
    REQUIRE(validate(layout).has_value());
}

TEST_CASE("dock_layout: docking against the whole window uses the root path", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();

    REQUIRE(place_panel(layout, dock_panel_id::game_browser, edge_drop("", dock_edge::bottom, 0.3)).has_value());

    REQUIRE(layout.root.is_split());
    REQUIRE(layout.root.axis == dock_axis::vertical);
    REQUIRE(layout.root.ratio == Approx(0.7));
    REQUIRE(layout.root.children[1].tabs == std::vector {dock_panel_id::game_browser});
    // Games left its old area, which disappeared: Board and Notation now share the top row.
    REQUIRE(area_path(layout, dock_panel_id::board) == "000");
    REQUIRE(area_path(layout, dock_panel_id::notation) == "001");
    REQUIRE(area_path(layout, dock_panel_id::import_status) == "01");
    REQUIRE(validate(layout).has_value());
}

TEST_CASE("dock_layout: a split can include the dragged panel's own area", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();

    // Games alone in the left column, dropped under the whole top row it belongs to.
    REQUIRE(place_panel(layout, dock_panel_id::game_browser, edge_drop("0", dock_edge::bottom)).has_value());

    REQUIRE(layout.node("0")->axis == dock_axis::vertical);
    REQUIRE(layout.node("0")->children[1].tabs == std::vector {dock_panel_id::game_browser});
    REQUIRE(area_path(layout, dock_panel_id::board) == "000");
    REQUIRE(validate(layout).has_value());
    REQUIRE(placed_count(layout) == 5);
}

TEST_CASE("dock_layout: a panel alone in its area cannot be split off itself", "[motif-slint-app][dock-layout]")
{
    auto layout = two_panel_layout();
    auto const before = layout;

    for (auto const edge : {dock_edge::left, dock_edge::right, dock_edge::top, dock_edge::bottom}) {
        auto const result = place_panel(layout, dock_panel_id::board, edge_drop("0", edge));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error() == dock_error::invalid_target);
    }
    REQUIRE(layout == before);

    // As a tab of its own area it is a harmless no-op.
    REQUIRE(place_panel(layout, dock_panel_id::board, tab_drop("0", 0)).has_value());
    REQUIRE(layout == before);
}

TEST_CASE("dock_layout: reordering by placing in the same area", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();

    REQUIRE(place_panel(layout, dock_panel_id::notation, tab_drop("011", 1)).has_value());
    REQUIRE(layout.node("011")->tabs == std::vector {dock_panel_id::explorer, dock_panel_id::notation});
    REQUIRE(layout.node("011")->selected == dock_panel_id::notation);

    // Only one slot is left after lifting the panel out of a two-tab area, so index 2 is out of range.
    auto const result = place_panel(layout, dock_panel_id::notation, tab_drop("011", 2));
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == dock_error::invalid_index);
}

TEST_CASE("dock_layout: placing shows a hidden panel", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();

    REQUIRE(place_panel(layout, dock_panel_id::engine_analysis, tab_drop("1", 1)).has_value());
    REQUIRE(layout.node("1")->tabs == std::vector {dock_panel_id::import_status, dock_panel_id::engine_analysis});
    REQUIRE(layout.node("1")->selected == dock_panel_id::engine_analysis);

    auto const parsed = motif::slint_app::parse_dock_layout(*motif::slint_app::serialize_dock_layout(layout));
    REQUIRE(parsed.has_value());
    REQUIRE(*parsed == layout);
}

TEST_CASE("dock_layout: rejected placements change nothing", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();
    auto const before = layout;
    auto const expect_rejected = [&](dock_panel_id panel, dock_drop const& drop, dock_error expected) -> void
    {
        auto const result = place_panel(layout, panel, drop);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error() == expected);
        REQUIRE(layout == before);
    };

    expect_rejected(bad_panel, tab_drop("1", 0), dock_error::unknown_panel);
    expect_rejected(dock_panel_id::board, tab_drop("2", 0), dock_error::invalid_path);
    expect_rejected(dock_panel_id::board, tab_drop("0000", 0), dock_error::invalid_path);
    // A split is not a place for a tab.
    expect_rejected(dock_panel_id::board, tab_drop("", 0), dock_error::invalid_target);
    expect_rejected(dock_panel_id::board, tab_drop("0", 0), dock_error::invalid_target);
    expect_rejected(dock_panel_id::board, tab_drop("1", 2), dock_error::invalid_index);
    expect_rejected(dock_panel_id::board, edge_drop("1", dock_edge::left, 0.0), dock_error::invalid_ratio);
    expect_rejected(dock_panel_id::board, edge_drop("1", dock_edge::left, 1.0), dock_error::invalid_ratio);
    expect_rejected(
        dock_panel_id::board, edge_drop("1", dock_edge::left, std::numeric_limits<double>::quiet_NaN()), dock_error::invalid_ratio);
    expect_rejected(dock_panel_id::board, edge_drop("1", static_cast<dock_edge>(9)), dock_error::invalid_target);
}

TEST_CASE("dock_layout: reorder, select and resize", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();

    REQUIRE(reorder_panel(layout, dock_panel_id::explorer, 0).has_value());
    REQUIRE(layout.node("011")->tabs == std::vector {dock_panel_id::explorer, dock_panel_id::notation});
    REQUIRE(layout.node("011")->selected == dock_panel_id::notation);
    REQUIRE(reorder_panel(layout, dock_panel_id::explorer, 2).error() == dock_error::invalid_index);
    REQUIRE(reorder_panel(layout, dock_panel_id::engine_analysis, 0).error() == dock_error::panel_not_placed);
    REQUIRE(reorder_panel(layout, bad_panel, 0).error() == dock_error::unknown_panel);

    REQUIRE(select_panel(layout, dock_panel_id::explorer).has_value());
    REQUIRE(layout.node("011")->selected == dock_panel_id::explorer);
    REQUIRE(select_panel(layout, dock_panel_id::engine_analysis).error() == dock_error::panel_not_placed);
    REQUIRE(select_panel(layout, bad_panel).error() == dock_error::unknown_panel);

    REQUIRE(resize_split(layout, "", 0.7).has_value());
    REQUIRE(layout.root.ratio == Approx(0.7));
    REQUIRE(resize_split(layout, "01", motif::slint_app::dock_max_share).has_value());

    auto const before = layout;
    REQUIRE(resize_split(layout, "00", 0.5).error() == dock_error::invalid_path);
    REQUIRE(resize_split(layout, "7", 0.5).error() == dock_error::invalid_path);
    for (auto const share : {0.0, 0.01, 0.99, 1.0, std::numeric_limits<double>::quiet_NaN(), -std::numeric_limits<double>::infinity()}) {
        REQUIRE(resize_split(layout, "", share).error() == dock_error::invalid_ratio);
    }
    REQUIRE(layout == before);
}

TEST_CASE("dock_layout: hiding and restoring a tab returns it to its area", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();

    REQUIRE(hide_panel(layout, dock_panel_id::notation).has_value());
    REQUIRE_FALSE(layout.find_panel(dock_panel_id::notation).has_value());
    REQUIRE(layout.node("011")->tabs == std::vector {dock_panel_id::explorer});
    REQUIRE(layout.node("011")->selected == dock_panel_id::explorer);

    REQUIRE(restore_panel(layout, dock_panel_id::notation).has_value());
    REQUIRE(layout == legacy_layout());
}

TEST_CASE("dock_layout: restoring a panel whose area vanished puts it back on the same side", "[motif-slint-app][dock-layout]")
{
    auto const original = legacy_layout();

    SECTION("bottom area")
    {
        auto layout = original;
        REQUIRE(hide_panel(layout, dock_panel_id::import_status).has_value());
        REQUIRE(layout.root.axis == dock_axis::horizontal);
        REQUIRE(restore_panel(layout, dock_panel_id::import_status).has_value());
        REQUIRE(layout == original);
    }

    SECTION("left column")
    {
        auto layout = original;
        REQUIRE(hide_panel(layout, dock_panel_id::game_browser).has_value());
        REQUIRE(restore_panel(layout, dock_panel_id::game_browser).has_value());
        REQUIRE(layout == original);
    }

    SECTION("after the layout around it was rearranged")
    {
        auto layout = original;
        REQUIRE(hide_panel(layout, dock_panel_id::game_browser).has_value());
        // Board, which stayed, is moved into the bottom area; Games then returns to the left of Board's new area.
        REQUIRE(place_panel(layout, dock_panel_id::board, tab_drop(area_path(layout, dock_panel_id::import_status), 1)).has_value());
        REQUIRE(restore_panel(layout, dock_panel_id::game_browser).has_value());
        REQUIRE(validate(layout).has_value());
        REQUIRE(layout.find_panel(dock_panel_id::game_browser).has_value());
        REQUIRE(placed_count(layout) == 5);
    }
}

TEST_CASE("dock_layout: restoring falls back to the panel's usual place when its neighbors are gone", "[motif-slint-app][dock-layout]")
{
    SECTION("every neighbor hidden: the panel fills the window")
    {
        auto layout = legacy_layout();
        REQUIRE(hide_panel(layout, dock_panel_id::notation).has_value());
        for (auto const panel : {dock_panel_id::explorer, dock_panel_id::board, dock_panel_id::game_browser, dock_panel_id::import_status})
        {
            REQUIRE(hide_panel(layout, panel).has_value());
        }
        REQUIRE(placed_count(layout) == 0);
        REQUIRE(validate(layout).has_value());

        REQUIRE(restore_panel(layout, dock_panel_id::notation).has_value());
        REQUIRE_FALSE(layout.root.is_split());
        REQUIRE(layout.root.tabs == std::vector {dock_panel_id::notation});
    }

    SECTION("no memory of hiding: a tab beside its usual companion")
    {
        auto layout = motif::slint_app::default_dock_layout();
        REQUIRE(hide_panel(layout, dock_panel_id::notation).has_value());
        auto reloaded = motif::slint_app::parse_dock_layout(*motif::slint_app::serialize_dock_layout(layout));
        REQUIRE(reloaded.has_value());

        REQUIRE(restore_panel(*reloaded, dock_panel_id::notation).has_value());
        REQUIRE(tabs_with(*reloaded, dock_panel_id::notation) == std::vector {dock_panel_id::game_browser, dock_panel_id::notation});
    }

    SECTION("no memory of hiding: along the window edge")
    {
        auto layout = motif::slint_app::default_dock_layout();
        REQUIRE(hide_panel(layout, dock_panel_id::import_status).has_value());
        auto reloaded = motif::slint_app::parse_dock_layout(*motif::slint_app::serialize_dock_layout(layout));
        REQUIRE(reloaded.has_value());

        REQUIRE(restore_panel(*reloaded, dock_panel_id::import_status).has_value());
        REQUIRE(*reloaded == motif::slint_app::default_dock_layout());

        REQUIRE(restore_panel(*reloaded, dock_panel_id::game_browser).error() == dock_error::panel_already_placed);
    }

    SECTION("hiding the neighbors too only loses their own memory")
    {
        auto layout = legacy_layout();
        REQUIRE(hide_panel(layout, dock_panel_id::explorer).has_value());
        REQUIRE(hide_panel(layout, dock_panel_id::notation).has_value());
        // Explorer was remembered next to Notation, which is hidden now: it goes where the layout still has room.
        REQUIRE(restore_panel(layout, dock_panel_id::explorer).has_value());
        REQUIRE(validate(layout).has_value());
        REQUIRE(layout.find_panel(dock_panel_id::explorer).has_value());
    }
}

TEST_CASE("dock_layout: restoring rejects unknown and already placed panels, and placing forgets the memory",
          "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();
    REQUIRE(restore_panel(layout, bad_panel).error() == dock_error::unknown_panel);
    REQUIRE(restore_panel(layout, dock_panel_id::board).error() == dock_error::panel_already_placed);
    REQUIRE(hide_panel(layout, dock_panel_id::board).has_value());
    REQUIRE(hide_panel(layout, dock_panel_id::board).error() == dock_error::panel_not_placed);

    // Placing it by hand wins over what was remembered.
    REQUIRE(place_panel(layout, dock_panel_id::board, tab_drop("1", 0)).has_value());
    REQUIRE(layout.node("1")->tabs == std::vector {dock_panel_id::board, dock_panel_id::import_status});
    REQUIRE(hide_panel(layout, dock_panel_id::board).has_value());
    REQUIRE(restore_panel(layout, dock_panel_id::board).has_value());
    REQUIRE(layout.node("1")->tabs == std::vector {dock_panel_id::board, dock_panel_id::import_status});
}

TEST_CASE("dock_layout: layout equality ignores restore memory", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();
    auto remembered = layout;
    REQUIRE(hide_panel(remembered, dock_panel_id::notation).has_value());
    REQUIRE(restore_panel(remembered, dock_panel_id::notation).has_value());
    REQUIRE(remembered == layout);

    REQUIRE(hide_panel(layout, dock_panel_id::notation).has_value());
    auto reloaded = *motif::slint_app::parse_dock_layout(*motif::slint_app::serialize_dock_layout(layout));
    REQUIRE(reloaded == layout);
}

TEST_CASE("dock_layout: the notation-below layout puts the notation under the board", "[motif-slint-app][dock-layout]")
{
    auto const layout = motif::slint_app::notation_below_dock_layout();
    REQUIRE(validate(layout).has_value());
    auto const board = area_path(layout, dock_panel_id::board);
    auto const notation = area_path(layout, dock_panel_id::notation);
    REQUIRE(board.substr(0, board.size() - 1) == notation.substr(0, notation.size() - 1));
    REQUIRE(layout.node(board.substr(0, board.size() - 1))->axis == dock_axis::vertical);
    REQUIRE(board.back() == '0');
    REQUIRE(notation.back() == '1');
    REQUIRE(tabs_with(layout, dock_panel_id::explorer) == std::vector {dock_panel_id::explorer});
}

TEST_CASE("dock_layout: tab slots become raw positions", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();

    // Notation and Explorer: a slot is a gap between the two tabs shown.
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::board, "011", 0).index == 0);
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::board, "011", 1).index == 1);
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::board, "011", 2).index == 2);
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::board, "011", 99).index == 2);

    // For a panel already in the area, its own tab still counts as a slot before lifting it out.
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::explorer, "011", 0).index == 0);
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::explorer, "011", 1).index == 1);
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::explorer, "011", 2).index == 1);
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::notation, "011", 1).index == 0);
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::notation, "011", 2).index == 1);

    // Every tab is a slot, including the engine's.
    REQUIRE(place_panel(layout, dock_panel_id::engine_analysis, tab_drop("011", 1)).has_value());
    REQUIRE(layout.node("011")->tabs == std::vector {dock_panel_id::notation, dock_panel_id::engine_analysis, dock_panel_id::explorer});
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::board, "011", 1).index == 1);
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::board, "011", 2).index == 2);
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::board, "011", 3).index == 3);
    CHECK(motif::slint_app::dock_tab_drop(layout, dock_panel_id::engine_analysis, "011", 3).index == 2);

    // Whatever the slot, the result is a drop the layout accepts.
    for (auto slot = std::size_t {0}; slot < 5; ++slot) {
        auto trial = layout;
        REQUIRE(place_panel(trial, dock_panel_id::board, motif::slint_app::dock_tab_drop(layout, dock_panel_id::board, "011", slot))
                    .has_value());
    }
    // An area that does not exist stays a bad target rather than a crash.
    REQUIRE(place_panel(layout, dock_panel_id::board, motif::slint_app::dock_tab_drop(layout, dock_panel_id::board, "9", 0)).error()
            == dock_error::invalid_path);
}

// ---- JSON -------------------------------------------------------------------------

TEST_CASE("dock_layout: JSON round trips arrangements, including splits and engine tabs", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();
    REQUIRE(place_panel(layout, dock_panel_id::explorer, edge_drop("010", dock_edge::bottom, 0.35)).has_value());
    REQUIRE(place_panel(layout, dock_panel_id::engine_analysis, tab_drop("1", 1)).has_value());
    REQUIRE(resize_split(layout, "", 0.8125).has_value());

    for (auto const& original : {motif::slint_app::default_dock_layout(), legacy_layout(), layout, dock_layout {}}) {
        auto const json = motif::slint_app::serialize_dock_layout(original);
        REQUIRE(json.has_value());
        auto const parsed = motif::slint_app::parse_dock_layout(*json);
        REQUIRE(parsed.has_value());
        REQUIRE(*parsed == original);
    }

    auto const default_json = *motif::slint_app::serialize_dock_layout(motif::slint_app::default_dock_layout());
    REQUIRE(default_json.find(R"("schema_version":2)") != std::string::npos);
    REQUIRE(default_json.find("zones") == std::string::npos);
}

TEST_CASE("dock_layout: serialization refuses an invalid layout", "[motif-slint-app][dock-layout]")
{
    auto layout = legacy_layout();
    layout.node("1")->tabs.push_back(dock_panel_id::board);
    auto const result = motif::slint_app::serialize_dock_layout(layout);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == dock_error::duplicate_panel);
}

TEST_CASE("dock_layout: a version 1 layout migrates to the same arrangement", "[motif-slint-app][dock-layout]")
{
    SECTION("the version 1 default is the previous default layout")
    {
        auto const parsed = motif::slint_app::parse_dock_layout(v1_json());
        REQUIRE(parsed.has_value());
        REQUIRE(*parsed == motif::slint_app::previous_default_dock_layout());
        REQUIRE(parsed->schema_version == motif::slint_app::dock_layout_schema_version);
    }

    SECTION("custom tabs and selection survive; empty zones disappear")
    {
        auto const parsed = motif::slint_app::parse_dock_layout(
            v1_json(R"({"tabs":["explorer","game_browser"],"selected":"game_browser"})", center_json, empty_zone_json, empty_zone_json));
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->root.axis == dock_axis::horizontal);
        REQUIRE(parsed->root.ratio == Approx(0.3514));
        REQUIRE(parsed->root.children[0].tabs == std::vector {dock_panel_id::explorer, dock_panel_id::game_browser});
        REQUIRE(parsed->root.children[0].selected == dock_panel_id::game_browser);
        REQUIRE(parsed->root.children[1].tabs == std::vector {dock_panel_id::board});
    }

    SECTION("left and right without a center share the width evenly")
    {
        auto const parsed = motif::slint_app::parse_dock_layout(
            v1_json(left_json, empty_zone_json, R"({"tabs":["notation"],"selected":"notation"})", empty_zone_json));
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->root.ratio == Approx(0.5));
    }

    SECTION("a bottom zone alone is the whole layout; no zones is an empty layout")
    {
        auto const only_bottom =
            motif::slint_app::parse_dock_layout(v1_json(empty_zone_json, empty_zone_json, empty_zone_json, bottom_json));
        REQUIRE(only_bottom.has_value());
        REQUIRE_FALSE(only_bottom->root.is_split());
        REQUIRE(only_bottom->root.tabs == std::vector {dock_panel_id::import_status});

        auto const none = motif::slint_app::parse_dock_layout(v1_json(empty_zone_json, empty_zone_json, empty_zone_json, empty_zone_json));
        REQUIRE(none.has_value());
        REQUIRE(placed_count(*none) == 0);
    }

    SECTION("engine analysis placements are kept")
    {
        auto const parsed = motif::slint_app::parse_dock_layout(
            v1_json(left_json, center_json, right_json, R"({"tabs":["import_status","engine_analysis"],"selected":"engine_analysis"})"));
        REQUIRE(parsed.has_value());
        REQUIRE(tabs_with(*parsed, dock_panel_id::engine_analysis)
                == std::vector {dock_panel_id::import_status, dock_panel_id::engine_analysis});
    }
}

TEST_CASE("dock_layout: invalid version 1 layouts are rejected whole", "[motif-slint-app][dock-layout]")
{
    auto const expect_error = [](std::string const& json, dock_error expected) -> void
    {
        INFO(json);
        auto const result = motif::slint_app::parse_dock_layout(json);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error() == expected);
    };

    expect_error(v1_json(left_json, center_json, right_json, bottom_json, 3), dock_error::unsupported_schema_version);
    expect_error(v1_json(left_json, center_json, right_json, bottom_json, 0), dock_error::unsupported_schema_version);
    expect_error(R"({"zones":{}})", dock_error::unsupported_schema_version);
    expect_error(R"({"schema_version":1,"zones":{"left":{"tabs":[]}}})", dock_error::missing_zone);
    expect_error(
        R"({"schema_version":1,"zones":{"left":{"tabs":[]},"left":{"tabs":[]},"center":{"tabs":[]},"right":{"tabs":[]},"bottom":{"tabs":[]}}})",
        dock_error::duplicate_zone);
    expect_error(
        R"({"schema_version":1,"zones":{"top":{"tabs":[]},"left":{"tabs":[]},"center":{"tabs":[]},"right":{"tabs":[]},"bottom":{"tabs":[]}}})",
        dock_error::unknown_zone);
    expect_error(v1_json(R"({"tabs":["nope"],"selected":"nope"})"), dock_error::unknown_panel);
    expect_error(v1_json(R"({"tabs":["board"],"selected":"nope"})"), dock_error::invalid_selection);
    expect_error(v1_json(left_json, center_json, right_json, R"({"tabs":["board"],"selected":"board"})"), dock_error::duplicate_panel);
    expect_error(v1_json(left_json, center_json, right_json, R"({"tabs":["import_status"],"selected":"notation"})"),
                 dock_error::invalid_selection);
    expect_error(v1_json(left_json, center_json, right_json, R"({"tabs":["import_status"]})"), dock_error::invalid_selection);
    expect_error(v1_json(left_json, center_json, right_json, R"({"tabs":[],"selected":"board"})"), dock_error::invalid_selection);
}

TEST_CASE("dock_layout: invalid or hostile version 2 layouts are rejected whole", "[motif-slint-app][dock-layout]")
{
    auto const expect_error = [](std::string const& json, dock_error expected) -> void
    {
        INFO(json);
        auto const result = motif::slint_app::parse_dock_layout(json);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error() == expected);
    };
    auto const area = [](std::string_view panel) -> std::string
    { return R"({"tabs":[")" + std::string {panel} + R"("],"selected":")" + std::string {panel} + R"("})"; };
    auto const split = [](std::string_view axis, std::string_view ratio, std::string const& first, std::string const& second) -> std::string
    {
        return R"({"axis":")" + std::string {axis} + R"(","ratio":)" + std::string {ratio} + R"(,"children":[)" + first + "," + second
            + "]}";
    };

    REQUIRE(motif::slint_app::parse_dock_layout(v2_json(split("horizontal", "0.4", area("board"), area("notation")))).has_value());
    REQUIRE(motif::slint_app::parse_dock_layout(v2_json(R"({"tabs":[]})")).has_value());

    expect_error(R"({"schema_version":2})", dock_error::invalid_structure);
    expect_error(v2_json("{}"), dock_error::invalid_structure);
    expect_error(v2_json(split("horizontal", "0", area("board"), area("notation"))), dock_error::invalid_ratio);
    expect_error(v2_json(split("horizontal", "1.5", area("board"), area("notation"))), dock_error::invalid_ratio);
    expect_error(v2_json(split("diagonal", "0.5", area("board"), area("notation"))), dock_error::invalid_structure);
    expect_error(v2_json(split("horizontal", "0.5", area("board"), area("board"))), dock_error::duplicate_panel);
    expect_error(v2_json(split("horizontal", "0.5", area("board"), R"({"tabs":[]})")), dock_error::invalid_structure);
    expect_error(v2_json(split("horizontal", "0.5", area("board"), area("nope"))), dock_error::unknown_panel);
    expect_error(v2_json(R"({"axis":"horizontal","ratio":0.5,"children":[)" + area("board") + "]}"), dock_error::invalid_structure);
    expect_error(v2_json(R"({"axis":"horizontal","ratio":0.5,"children":[)" + area("board") + "," + area("notation") + ","
                         + area("explorer") + "]}"),
                 dock_error::invalid_structure);
    expect_error(v2_json(R"({"axis":"horizontal","children":[)" + area("board") + "," + area("notation") + "]}"),
                 dock_error::invalid_structure);
    expect_error(v2_json(R"({"tabs":["board"],"selected":"board","axis":"horizontal"})"), dock_error::invalid_structure);
    expect_error(v2_json(R"({"tabs":["board"],"selected":"notation"})"), dock_error::invalid_selection);
    expect_error(v2_json(R"({"tabs":["board"]})"), dock_error::invalid_selection);
    expect_error(v2_json(R"({"selected":"board"})"), dock_error::invalid_structure);
    expect_error(v2_json(R"({"tabs":["board"],"selected":"gone"})"), dock_error::invalid_selection);
    expect_error(R"({"schema_version":2,"zones":{}})", dock_error::malformed_json);
    expect_error(R"({"schema_version":2,"root":{"tabs":[]},"extra":1})", dock_error::malformed_json);
    expect_error(R"({"schema_version":2,"root":)", dock_error::malformed_json);
    expect_error("not json", dock_error::malformed_json);
    expect_error("", dock_error::malformed_json);
    expect_error(R"([1,2])", dock_error::malformed_json);

    // Splits nested far beyond what six panels can fill.
    auto deep = area("board");
    for (auto depth = 0; depth < 12; ++depth) {
        deep = split("horizontal", "0.5", deep, R"({"tabs":[]})");
    }
    expect_error(v2_json(deep), dock_error::invalid_structure);

    // Nesting deep enough to threaten the parser's stack is refused before it is read.
    expect_error(v2_json(std::string(10000, '[') + std::string(10000, ']')), dock_error::malformed_json);
    expect_error(v2_json(std::string(200, '{') + R"("a":1)" + std::string(200, '}')), dock_error::malformed_json);
}

// ---- Geometry ---------------------------------------------------------------------

TEST_CASE("dock_view: areas tile the stage with a gap between neighbors", "[motif-slint-app][dock-layout][dock-view]")
{
    auto const layout = legacy_layout();
    auto const view = compute_dock_view(layout, wide_stage);

    REQUIRE(view.areas.size() == 4);
    REQUIRE(view.splitters.size() == 3);

    auto const& games = area_of(view, dock_panel_id::game_browser);
    auto const& board = area_of(view, dock_panel_id::board);
    auto const& notation = area_of(view, dock_panel_id::notation);
    auto const& import = area_of(view, dock_panel_id::import_status);
    CHECK(games.path == "00");
    CHECK(games.rect.x == Approx(0.0F));
    CHECK(games.rect.y == Approx(0.0F));
    CHECK(board.rect.x == Approx(games.rect.x + games.rect.width + motif::slint_app::dock_gap));
    CHECK(notation.rect.x == Approx(board.rect.x + board.rect.width + motif::slint_app::dock_gap));
    CHECK(notation.rect.x + notation.rect.width == Approx(wide_stage.width));
    CHECK(games.rect.height == Approx(board.rect.height));
    CHECK(import.rect.x == Approx(0.0F));
    CHECK(import.rect.width == Approx(wide_stage.width));
    CHECK(import.rect.y == Approx(games.rect.height + motif::slint_app::dock_gap));
    CHECK(import.rect.y + import.rect.height == Approx(wide_stage.height));

    for (auto first = view.areas.begin(); first != view.areas.end(); ++first) {
        for (auto second = first + 1; second != view.areas.end(); ++second) {
            CHECK_FALSE(overlaps(first->rect, second->rect));
        }
    }
    // The left column takes about a quarter of the width, as the fixed layout did.
    CHECK(games.rect.width / wide_stage.width == Approx(0.26).margin(0.01));

    // Only the selected tab of an area has content, placed below the tabs inside the frame.
    REQUIRE(notation.selected == dock_panel_id::notation);
    REQUIRE(notation.tabs == std::vector {dock_panel_id::notation, dock_panel_id::explorer});
    auto const content = view.panel_content[static_cast<std::size_t>(dock_panel_id::notation)];
    REQUIRE(content.has_value());
    CHECK(content->x == Approx(notation.rect.x + motif::slint_app::dock_frame_inset));
    CHECK(content->y == Approx(notation.rect.y + motif::slint_app::dock_tab_strip_height));
    CHECK(content->width == Approx(notation.rect.width - (2.0F * motif::slint_app::dock_frame_inset)));
    CHECK(content->height == Approx(notation.rect.height - motif::slint_app::dock_tab_strip_height - motif::slint_app::dock_frame_inset));
    CHECK_FALSE(view.panel_content[static_cast<std::size_t>(dock_panel_id::explorer)].has_value());
    CHECK_FALSE(view.panel_content[static_cast<std::size_t>(dock_panel_id::engine_analysis)].has_value());
    CHECK(view.panel_content[static_cast<std::size_t>(dock_panel_id::board)].has_value());
}

TEST_CASE("dock_view: splitters report their handle and bounds", "[motif-slint-app][dock-layout][dock-view]")
{
    auto const layout = legacy_layout();
    auto const view = compute_dock_view(layout, wide_stage);

    auto const root = std::ranges::find(view.splitters, dock_path {}, &motif::slint_app::dock_splitter_view::path);
    REQUIRE(root != view.splitters.end());
    CHECK(root->axis == dock_axis::vertical);
    CHECK(root->available_extent == Approx(wide_stage.height - motif::slint_app::dock_gap));
    CHECK(root->first_extent == Approx(area_of(view, dock_panel_id::board).rect.height));
    CHECK(root->handle.y == Approx(root->first_extent));
    CHECK(root->handle.height == Approx(motif::slint_app::dock_gap));
    CHECK(root->handle.width == Approx(wide_stage.width));
    // The bottom area needs its tab strip and Import's minimum; the top needs the tallest panel above it.
    CHECK(root->max_first_extent == Approx(root->available_extent - (55.0F + motif::slint_app::dock_tab_strip_height + 1.0F)));
    CHECK(root->min_first_extent == Approx(300.0F + motif::slint_app::dock_tab_strip_height + 1.0F));

    auto const columns = std::ranges::find(view.splitters, dock_path {"0"}, &motif::slint_app::dock_splitter_view::path);
    REQUIRE(columns != view.splitters.end());
    CHECK(columns->axis == dock_axis::horizontal);
    CHECK(columns->handle.x == Approx(area_of(view, dock_panel_id::game_browser).rect.width));
    CHECK(columns->handle.width == Approx(motif::slint_app::dock_gap));
}

TEST_CASE("dock_view: a stored share is honored only as far as minimum sizes allow", "[motif-slint-app][dock-layout][dock-view]")
{
    constexpr float board_min {280.0F + 2.0F};
    constexpr float notation_min {220.0F + 2.0F};

    SECTION("a tiny share still leaves the first child its minimum")
    {
        auto const view = compute_dock_view(two_panel_layout(dock_axis::horizontal, 0.05), wide_stage);
        CHECK(area_of(view, dock_panel_id::board).rect.width == Approx(board_min));
        CHECK(area_of(view, dock_panel_id::notation).rect.width == Approx(wide_stage.width - motif::slint_app::dock_gap - board_min));
    }

    SECTION("a huge share still leaves the second child its minimum")
    {
        auto const view = compute_dock_view(two_panel_layout(dock_axis::horizontal, 0.95), wide_stage);
        CHECK(area_of(view, dock_panel_id::notation).rect.width == Approx(notation_min));
    }

    SECTION("a share within bounds is applied as stored")
    {
        auto const view = compute_dock_view(two_panel_layout(dock_axis::horizontal, 0.5), wide_stage);
        CHECK(area_of(view, dock_panel_id::board).rect.width == Approx((wide_stage.width - motif::slint_app::dock_gap) / 2.0F).margin(1.0));
    }

    SECTION("a stage smaller than both minimums shares it in proportion, never negatively")
    {
        auto const view = compute_dock_view(two_panel_layout(), {.width = 300.0F, .height = 400.0F});
        auto const& board = area_of(view, dock_panel_id::board);
        auto const& notation = area_of(view, dock_panel_id::notation);
        CHECK(board.rect.width > 0.0F);
        CHECK(notation.rect.width > 0.0F);
        CHECK(board.rect.width + motif::slint_app::dock_gap + notation.rect.width == Approx(300.0F));
        CHECK(board.rect.width > notation.rect.width);
    }

    SECTION("a degenerate stage produces no negative sizes")
    {
        auto const view = compute_dock_view(legacy_layout(), {.width = 0.0F, .height = 0.0F});
        for (auto const& area : view.areas) {
            CHECK(area.rect.width >= 0.0F);
            CHECK(area.rect.height >= 0.0F);
            CHECK(area.content.width >= 0.0F);
            CHECK(area.content.height >= 0.0F);
        }
        for (auto const& splitter : view.splitters) {
            CHECK(splitter.available_extent >= 0.0F);
        }
    }
}

TEST_CASE("dock_view: the minimum stage adds up the minimums of what is side by side or stacked",
          "[motif-slint-app][dock-layout][dock-view]")
{
    auto const side_by_side = compute_dock_view(two_panel_layout(dock_axis::horizontal), wide_stage).min_stage;
    CHECK(side_by_side.width == Approx(282.0F + motif::slint_app::dock_gap + 222.0F));
    CHECK(side_by_side.height == Approx(300.0F + motif::slint_app::dock_tab_strip_height + 1.0F));

    auto const stacked = compute_dock_view(two_panel_layout(dock_axis::vertical), wide_stage).min_stage;
    CHECK(stacked.width == Approx(282.0F));
    CHECK(stacked.height == Approx(341.0F + motif::slint_app::dock_gap + 150.0F + motif::slint_app::dock_tab_strip_height + 1.0F));

    auto const empty = compute_dock_view(dock_layout {}, wide_stage);
    CHECK(empty.areas.empty());
    CHECK(empty.splitters.empty());
    CHECK(empty.min_stage.width == Approx(0.0F));
}

TEST_CASE("dock_view: the default arrangement fits the default window and gives every panel its minimum",
          "[motif-slint-app][dock-layout][dock-view]")
{
    // The window's preferred 1440x860 less its padding and header.
    constexpr dock_size stage {.width = 1412.0F, .height = 746.0F};
    auto const layout = motif::slint_app::default_dock_layout();
    auto const view = compute_dock_view(layout, stage);

    CHECK(view.min_stage.width <= stage.width);
    CHECK(view.min_stage.height <= stage.height);
    REQUIRE(view.areas.size() == 5);
    CHECK(view.splitters.size() == 4);
    for (auto const& area : view.areas) {
        auto const minimum = motif::slint_app::dock_panel_min_size(area.selected);
        CHECK(area.content.width >= minimum.width);
        CHECK(area.content.height >= minimum.height);
    }
    for (auto first = view.areas.begin(); first != view.areas.end(); ++first) {
        for (auto second = first + 1; second != view.areas.end(); ++second) {
            CHECK_FALSE(overlaps(first->rect, second->rect));
        }
    }

    auto const& board = area_of(view, dock_panel_id::board).rect;
    auto const& notation = area_of(view, dock_panel_id::notation).rect;
    auto const& explorer = area_of(view, dock_panel_id::explorer).rect;
    auto const& engine = area_of(view, dock_panel_id::engine_analysis).rect;
    auto const& import = area_of(view, dock_panel_id::import_status).rect;
    // Board upper left, notation and games upper right, explorer and engine side by side below.
    CHECK(board.x == Approx(0.0F));
    CHECK(board.y == Approx(0.0F));
    CHECK(notation.x > board.x + board.width);
    CHECK(notation.y == Approx(board.y));
    CHECK(notation.x + notation.width == Approx(stage.width));
    CHECK(explorer.x == Approx(0.0F));
    CHECK(explorer.y > board.y + board.height);
    CHECK(engine.y == Approx(explorer.y));
    CHECK(engine.x > explorer.x + explorer.width);
    CHECK(engine.x + engine.width == Approx(stage.width));
    CHECK(import.y > explorer.y + explorer.height);
    CHECK(import.width == Approx(stage.width));
    CHECK(import.y + import.height == Approx(stage.height));

    // Games is a tab behind Notation: it has no content rectangle until selected.
    CHECK(area_of(view, dock_panel_id::game_browser).selected == dock_panel_id::notation);
    CHECK_FALSE(view.panel_content[static_cast<std::size_t>(dock_panel_id::game_browser)].has_value());
    CHECK(view.panel_content[static_cast<std::size_t>(dock_panel_id::engine_analysis)].has_value());
}

TEST_CASE("dock_layout: the engine panel can be hidden and restored to the lower right", "[motif-slint-app][dock-layout]")
{
    auto layout = motif::slint_app::default_dock_layout();
    REQUIRE(hide_panel(layout, dock_panel_id::engine_analysis).has_value());
    REQUIRE(motif::slint_app::dock_hidden_panels(layout) == std::vector {dock_panel_id::engine_analysis});
    REQUIRE(restore_panel(layout, dock_panel_id::engine_analysis).has_value());
    REQUIRE(layout == motif::slint_app::default_dock_layout());

    // With no memory of hiding it (a reloaded layout) it returns along the bottom of the window.
    REQUIRE(hide_panel(layout, dock_panel_id::engine_analysis).has_value());
    auto reloaded = *motif::slint_app::parse_dock_layout(*motif::slint_app::serialize_dock_layout(layout));
    REQUIRE(restore_panel(reloaded, dock_panel_id::engine_analysis).has_value());
    REQUIRE(validate(reloaded).has_value());
    REQUIRE(reloaded.find_panel(dock_panel_id::engine_analysis).has_value());
}

// ---- Drop targets --------------------------------------------------------------------

namespace
{

struct drop_fixture
{
    dock_layout layout {legacy_layout()};
    dock_view view {compute_dock_view(layout, wide_stage)};

    [[nodiscard]] auto find(dock_panel_id dragged, float x, float y) const -> std::optional<motif::slint_app::dock_drop_target>
    {
        return find_dock_drop(layout, view, dragged, x, y);
    }

    [[nodiscard]] auto area(dock_panel_id panel) const -> dock_rect const& { return area_of(view, panel).rect; }
};

}  // namespace

TEST_CASE("dock_drop: the middle of another area's body adds a tab", "[motif-slint-app][dock-layout][dock-drop]")
{
    auto const fixture = drop_fixture {};
    auto const& board = fixture.area(dock_panel_id::board);

    auto const target = fixture.find(dock_panel_id::explorer, board.x + (board.width / 2), board.y + (board.height / 2));
    REQUIRE(target.has_value());
    CHECK(target->drop.target == "010");
    CHECK_FALSE(target->drop.edge.has_value());
    CHECK(target->drop.index == 1);
    CHECK_FALSE(target->over_tab_strip);
    CHECK_FALSE(target->window_edge);
    CHECK(target->highlight.x == Approx(board.x));
    CHECK(target->highlight.width == Approx(board.width));

    auto applied = fixture.layout;
    REQUIRE(place_panel(applied, dock_panel_id::explorer, target->drop).has_value());
    CHECK(tabs_with(applied, dock_panel_id::board) == std::vector {dock_panel_id::board, dock_panel_id::explorer});
}

TEST_CASE("dock_drop: a tab strip is a target, even the dragged panel's own", "[motif-slint-app][dock-layout][dock-drop]")
{
    auto const fixture = drop_fixture {};
    auto const& board = fixture.area(dock_panel_id::board);
    auto const& right = fixture.area(dock_panel_id::notation);

    auto const other = fixture.find(dock_panel_id::game_browser, board.x + 20.0F, board.y + 10.0F);
    REQUIRE(other.has_value());
    CHECK(other->over_tab_strip);
    CHECK(other->drop.target == "010");

    auto const own = fixture.find(dock_panel_id::notation, right.x + 20.0F, right.y + 10.0F);
    REQUIRE(own.has_value());
    CHECK(own->over_tab_strip);
    CHECK(own->drop.target == "011");
    // Appending to its own two tabs means position 1 once it has been lifted out.
    CHECK(own->drop.index == 1);
}

TEST_CASE("dock_drop: near an area's edge splits it on that side", "[motif-slint-app][dock-layout][dock-drop]")
{
    auto const fixture = drop_fixture {};
    auto const& board = fixture.area(dock_panel_id::board);
    auto const mid_x = board.x + (board.width / 2);
    auto const mid_y = board.y + (board.height / 2);

    struct probe
    {
        float x;
        float y;
        dock_edge edge;
    };

    for (auto const& at : {probe {.x = board.x + 12.0F, .y = mid_y, .edge = dock_edge::left},
                           probe {.x = board.x + board.width - 12.0F, .y = mid_y, .edge = dock_edge::right},
                           probe {.x = mid_x, .y = board.y + motif::slint_app::dock_tab_strip_height + 12.0F, .edge = dock_edge::top},
                           probe {.x = mid_x, .y = board.y + board.height - 12.0F, .edge = dock_edge::bottom}})
    {
        // Notation is short enough to stack above or below Board in the default window.
        auto const target = fixture.find(dock_panel_id::notation, at.x, at.y);
        REQUIRE(target.has_value());
        CHECK(target->drop.target == "010");
        CHECK(target->drop.edge == at.edge);
        CHECK_FALSE(target->over_tab_strip);
        auto applied = fixture.layout;
        REQUIRE(place_panel(applied, dock_panel_id::notation, target->drop).has_value());
        CHECK(applied.node("010")->is_split());
    }

    // The highlight shows the half the new panel would take.
    auto const left = fixture.find(dock_panel_id::explorer, board.x + 12.0F, mid_y);
    REQUIRE(left.has_value());
    CHECK(left->highlight.x == Approx(board.x));
    CHECK(left->highlight.width == Approx(board.width / 2.0F));
    CHECK(left->highlight.height == Approx(board.height));
}

TEST_CASE("dock_drop: a panel's own area body is not a target unless it has other tabs to split from",
          "[motif-slint-app][dock-layout][dock-drop]")
{
    auto const fixture = drop_fixture {};
    auto const& games = fixture.area(dock_panel_id::game_browser);
    auto const& right = fixture.area(dock_panel_id::notation);

    // Games is alone: neither its middle nor its edges do anything.
    CHECK_FALSE(fixture.find(dock_panel_id::game_browser, games.x + (games.width / 2), games.y + (games.height / 2)).has_value());
    CHECK_FALSE(fixture.find(dock_panel_id::game_browser, games.x + 20.0F, games.y + (games.height / 2)).has_value());

    // Notation shares its area with Explorer: its middle is still not a target, but an edge splits it off.
    CHECK_FALSE(fixture.find(dock_panel_id::notation, right.x + (right.width / 2), right.y + (right.height / 2)).has_value());
    auto const edge = fixture.find(dock_panel_id::notation, right.x + (right.width / 2), right.y + right.height - 10.0F);
    REQUIRE(edge.has_value());
    CHECK(edge->drop.edge == dock_edge::bottom);
}

TEST_CASE("dock_drop: the outermost band docks against the whole window", "[motif-slint-app][dock-layout][dock-drop]")
{
    auto const fixture = drop_fixture {};

    auto const left = fixture.find(dock_panel_id::explorer, 3.0F, 300.0F);
    REQUIRE(left.has_value());
    CHECK(left->window_edge);
    CHECK(left->drop.target.empty());
    CHECK(left->drop.edge == dock_edge::left);
    CHECK(left->highlight.width == Approx(wide_stage.width * 0.3F));
    CHECK(left->highlight.height == Approx(wide_stage.height));

    auto const bottom = fixture.find(dock_panel_id::notation, 600.0F, wide_stage.height - 2.0F);
    REQUIRE(bottom.has_value());
    CHECK(bottom->window_edge);
    CHECK(bottom->drop.edge == dock_edge::bottom);

    auto applied = fixture.layout;
    REQUIRE(place_panel(applied, dock_panel_id::explorer, left->drop).has_value());
    CHECK(applied.root.children[0].tabs == std::vector {dock_panel_id::explorer});
}

TEST_CASE("dock_drop: outside the stage and between areas", "[motif-slint-app][dock-layout][dock-drop]")
{
    auto const fixture = drop_fixture {};
    CHECK_FALSE(fixture.find(dock_panel_id::explorer, -1.0F, 300.0F).has_value());
    CHECK_FALSE(fixture.find(dock_panel_id::explorer, 300.0F, wide_stage.height).has_value());
    CHECK_FALSE(fixture.find(dock_panel_id::explorer, wide_stage.width + 5.0F, 300.0F).has_value());

    // In the gap, the pointer belongs to the nearer neighbor.
    auto const& games = fixture.area(dock_panel_id::game_browser);
    auto const near_games = fixture.find(dock_panel_id::explorer, games.x + games.width + 2.0F, 300.0F);
    REQUIRE(near_games.has_value());
    CHECK(near_games->drop.target == "00");
    auto const near_board = fixture.find(dock_panel_id::explorer, games.x + games.width + 6.0F, 300.0F);
    REQUIRE(near_board.has_value());
    CHECK(near_board->drop.target == "010");

    CHECK_FALSE(
        find_dock_drop(dock_layout {}, compute_dock_view(dock_layout {}, wide_stage), dock_panel_id::board, 100.0F, 100.0F).has_value());
}

TEST_CASE("dock_drop: a drop that would not fit the stage is not offered", "[motif-slint-app][dock-layout][dock-drop]")
{
    auto fixture = drop_fixture {};
    // Exactly as much room as the current arrangement needs.
    fixture.view = compute_dock_view(fixture.layout, fixture.view.min_stage);
    auto const& board = fixture.area(dock_panel_id::board);

    // Another tab costs nothing, a split needs more room than there is.
    CHECK(fixture.find(dock_panel_id::explorer, board.x + 20.0F, board.y + 10.0F).has_value());
    CHECK_FALSE(fixture.find(dock_panel_id::explorer, board.x + 2.0F, board.y + (board.height / 2)).has_value());
}
