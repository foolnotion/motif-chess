#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "motif/slint_app/dock_layout.hpp"

#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>
#include <tl/expected.hpp>

// Glaze reflection cannot resolve types in anonymous namespaces, so the JSON
// shapes live in a named one.
namespace motif::slint_app::detail
{

// Version 1: four fixed zones.
struct stored_dock_zone
{
    std::vector<std::string> tabs;
    std::optional<std::string> selected;
};

// Glaze fills a map-like member through operator[] once per JSON key, so
// recording a repeated key here exposes duplicates that a plain std::map would
// silently merge. The user-declared constructor keeps this out of aggregate
// reflection so glaze treats it as a map.
struct stored_zone_map : std::map<std::string, stored_dock_zone>
{
    stored_zone_map() = default;

    auto operator[](key_type const& key) -> mapped_type&
    {
        has_duplicate_key = has_duplicate_key || contains(key);
        return std::map<std::string, stored_dock_zone>::operator[](key);
    }

    auto operator[](key_type&& key) -> mapped_type&
    {
        has_duplicate_key = has_duplicate_key || contains(key);
        return std::map<std::string, stored_dock_zone>::operator[](std::move(key));
    }

    bool has_duplicate_key {false};
};

struct stored_dock_layout_v1
{
    std::uint32_t schema_version {0};
    stored_zone_map zones;
};

// Version 2: a tree. A node with `tabs` is an area; a node with `axis`, `ratio`
// and two `children` is a split.
struct stored_dock_node
{
    std::optional<std::string> axis;
    std::optional<double> ratio;
    std::optional<std::vector<stored_dock_node>> children;
    std::optional<std::vector<std::string>> tabs;
    std::optional<std::string> selected;
};

struct stored_dock_layout_v2
{
    std::uint32_t schema_version {0};
    stored_dock_node root;
};

struct stored_dock_version
{
    std::uint32_t schema_version {0};
};

}  // namespace motif::slint_app::detail

namespace motif::slint_app
{

namespace
{

constexpr std::array<std::string_view, dock_panel_count> panel_names {
    "game_browser", "board", "notation", "explorer", "engine_analysis", "import_status"};
constexpr std::array<std::string_view, dock_panel_count> panel_titles {"Games", "Board", "Notation", "Explorer", "Engine", "Import"};
constexpr std::array<std::string_view, 4> edge_names {"left", "right", "top", "bottom"};
constexpr std::array<std::string_view, 2> axis_names {"horizontal", "vertical"};

constexpr std::size_t legacy_zone_count {4};
constexpr std::array<std::string_view, legacy_zone_count> legacy_zone_names {"left", "center", "right", "bottom"};

// Deepest JSON nesting a layout needs is a few dozen levels; refusing more
// keeps hostile input from exhausting the stack in the parser.
constexpr std::size_t max_json_nesting {64};

constexpr auto is_valid(dock_panel_id panel) noexcept -> bool
{
    return static_cast<std::size_t>(panel) < dock_panel_count;
}

constexpr auto is_valid(dock_axis axis) noexcept -> bool
{
    return axis == dock_axis::horizontal || axis == dock_axis::vertical;
}

constexpr auto is_valid(dock_edge edge) noexcept -> bool
{
    return static_cast<std::size_t>(edge) < edge_names.size();
}

auto fail(dock_error error) -> tl::unexpected<dock_error>
{
    return tl::unexpected {error};
}

// Shares are kept to six decimals so that a share and its complement stay exact
// inverses of each other through repeated docking and restoring.
auto tidy_share(double share) -> double
{
    constexpr double scale {1000000.0};
    return std::round(share * scale) / scale;
}

constexpr auto share_in_range(double share) noexcept -> bool
{
    return std::isfinite(share) && share >= dock_min_share && share <= dock_max_share;
}

auto contains(std::vector<dock_panel_id> const& tabs, dock_panel_id panel) -> bool
{
    return std::ranges::find(tabs, panel) != tabs.end();
}

auto is_empty_area(dock_node const& node) -> bool
{
    return !node.is_split() && node.tabs.empty();
}

// Removes the tab at index and repairs the area's selection: the tab that slid
// into the removed slot (or the last tab) takes over, and an empty area has none.
void erase_tab(dock_node& area, std::size_t index)
{
    auto const was_selected = area.selected == area.tabs[index];
    area.tabs.erase(area.tabs.begin() + static_cast<std::ptrdiff_t>(index));
    if (area.tabs.empty()) {
        area.selected.reset();
    } else if (was_selected) {
        area.selected = area.tabs[std::min(index, area.tabs.size() - 1)];
    }
}

void insert_tab(dock_node& area, std::size_t index, dock_panel_id panel)
{
    area.tabs.insert(area.tabs.begin() + static_cast<std::ptrdiff_t>(index), panel);
    area.selected = panel;
}

// Removes areas that lost their last tab: the sibling replaces the split.
void prune_empty(dock_node& node)
{
    if (!node.is_split()) {
        return;
    }
    for (auto& child : node.children) {
        prune_empty(child);
    }
    auto const first_empty = is_empty_area(node.children[0]);
    auto const second_empty = is_empty_area(node.children[1]);
    if (first_empty || second_empty) {
        auto survivor = std::move(node.children[first_empty ? 1 : 0]);
        node = std::move(survivor);
    }
}

constexpr auto panel_bit(dock_panel_id panel) noexcept -> std::uint32_t
{
    return std::uint32_t {1} << static_cast<unsigned>(panel);
}

// Every panel placed in the subtree, as a bit set.
auto panel_mask(dock_node const& node) -> std::uint32_t
{
    if (!node.is_split()) {
        return std::ranges::fold_left(
            node.tabs, std::uint32_t {0}, [](std::uint32_t mask, dock_panel_id panel) -> std::uint32_t { return mask | panel_bit(panel); });
    }
    return panel_mask(node.children[0]) | panel_mask(node.children[1]);
}

void collect_panels(dock_node const& node, std::vector<dock_panel_id>& out)
{
    if (node.is_split()) {
        collect_panels(node.children[0], out);
        collect_panels(node.children[1], out);
        return;
    }
    out.insert(out.end(), node.tabs.begin(), node.tabs.end());
}

template<typename Node>
auto descend(Node& root, std::string_view path) -> Node*
{
    auto* current = &root;
    for (auto const step : path) {
        if ((step != '0' && step != '1') || !current->is_split()) {
            return nullptr;
        }
        current = &current->children[static_cast<std::size_t>(step - '0')];
    }
    return current;
}

auto find_in(dock_node const& node, dock_panel_id panel, dock_path& path) -> std::optional<dock_placement>
{
    if (!node.is_split()) {
        auto const found = std::ranges::find(node.tabs, panel);
        if (found == node.tabs.end()) {
            return std::nullopt;
        }
        return dock_placement {.area = path, .index = static_cast<std::size_t>(found - node.tabs.begin())};
    }
    for (auto const step : {'0', '1'}) {
        path.push_back(step);
        if (auto found = find_in(node.children[static_cast<std::size_t>(step - '0')], panel, path)) {
            return found;
        }
        path.pop_back();
    }
    return std::nullopt;
}

// ---- Version 1 zones and their migration ------------------------------------

struct legacy_zone
{
    std::vector<dock_panel_id> tabs;
    std::optional<dock_panel_id> selected;
};

using legacy_zones = std::array<legacy_zone, legacy_zone_count>;

constexpr std::size_t legacy_left {0};
constexpr std::size_t legacy_center {1};
constexpr std::size_t legacy_right {2};
constexpr std::size_t legacy_bottom {3};

// Version 1 sized its columns at about a quarter of the width each, with the
// center taking the rest, and gave a lone bottom zone the lowest strip. The
// shares below reproduce that, so a migrated version 1 layout keeps the
// arrangement the user saw.
constexpr std::array<double, 3> legacy_column_weights {0.26, 0.48, 0.26};
constexpr double legacy_top_share {0.85};

auto round_share(double share) -> double
{
    constexpr double scale {10000.0};
    return std::round(share * scale) / scale;
}

// Builds a left-to-right row, giving each area its weight's portion of what
// remains after the areas before it.
auto build_row(std::vector<std::pair<double, dock_node>> items) -> std::optional<dock_node>
{
    if (items.empty()) {
        return std::nullopt;
    }
    auto row = std::move(items.back().second);
    auto weight_after = items.back().first;
    for (auto index = items.size() - 1; index-- > 0;) {
        auto const weight = items[index].first;
        row = make_dock_split(
            dock_axis::horizontal, round_share(weight / (weight + weight_after)), std::move(items[index].second), std::move(row));
        weight_after += weight;
    }
    return row;
}

auto area_from_zone(legacy_zone const& zone) -> dock_node
{
    return make_dock_area(zone.tabs, zone.selected);
}

auto layout_from_zones(legacy_zones const& zones) -> dock_layout
{
    auto columns = std::vector<std::pair<double, dock_node>> {};
    for (auto const [slot, zone_index] :
         {std::pair {std::size_t {0}, legacy_left}, std::pair {std::size_t {1}, legacy_center}, std::pair {std::size_t {2}, legacy_right}})
    {
        if (!zones[zone_index].tabs.empty()) {
            columns.emplace_back(legacy_column_weights[slot], area_from_zone(zones[zone_index]));
        }
    }
    auto top = build_row(std::move(columns));
    auto const has_bottom = !zones[legacy_bottom].tabs.empty();

    auto layout = dock_layout {};
    if (top && has_bottom) {
        layout.root = make_dock_split(dock_axis::vertical, legacy_top_share, std::move(*top), area_from_zone(zones[legacy_bottom]));
    } else if (top) {
        layout.root = std::move(*top);
    } else if (has_bottom) {
        layout.root = area_from_zone(zones[legacy_bottom]);
    }
    return layout;
}

// Version 1's own validity rules: each panel at most once, and a selection
// that belongs to its zone exactly when the zone has tabs.
auto validate_zones(legacy_zones const& zones) -> dock_status
{
    auto placed = std::array<bool, dock_panel_count> {};
    for (auto const& zone : zones) {
        for (auto const panel : zone.tabs) {
            if (placed[static_cast<std::size_t>(panel)]) {
                return fail(dock_error::duplicate_panel);
            }
            placed[static_cast<std::size_t>(panel)] = true;
        }
        auto const selection_valid =
            zone.tabs.empty() ? !zone.selected.has_value() : zone.selected.has_value() && contains(zone.tabs, *zone.selected);
        if (!selection_valid) {
            return fail(dock_error::invalid_selection);
        }
    }
    return {};
}

// ---- Validation ---------------------------------------------------------------

auto validate_node(dock_node const& node, std::size_t depth, bool is_root, std::array<bool, dock_panel_count>& placed) -> dock_status
{
    // A valid tree has one area per placed panel at most, so it is never deeper than that.
    if (depth > dock_panel_count) {
        return fail(dock_error::invalid_structure);
    }
    if (node.is_split()) {
        if (node.children.size() != 2 || !node.tabs.empty() || node.selected.has_value() || !is_valid(node.axis)) {
            return fail(dock_error::invalid_structure);
        }
        if (!share_in_range(node.ratio)) {
            return fail(dock_error::invalid_ratio);
        }
        for (auto const& child : node.children) {
            if (auto const valid = validate_node(child, depth + 1, false, placed); !valid) {
                return valid;
            }
        }
        return {};
    }

    if (node.tabs.empty() && !is_root) {
        return fail(dock_error::invalid_structure);
    }
    for (auto const panel : node.tabs) {
        if (!is_valid(panel)) {
            return fail(dock_error::unknown_panel);
        }
        auto const slot = static_cast<std::size_t>(panel);
        if (placed[slot]) {
            return fail(dock_error::duplicate_panel);
        }
        placed[slot] = true;
    }
    auto const selection_valid =
        node.tabs.empty() ? !node.selected.has_value() : node.selected.has_value() && contains(node.tabs, *node.selected);
    if (!selection_valid) {
        return fail(dock_error::invalid_selection);
    }
    return {};
}

// ---- Restoring ----------------------------------------------------------------

// What surrounded the panel at the moment it is about to be hidden.
auto make_restore_hint(dock_layout const& layout, dock_panel_id panel, dock_placement const& at) -> std::optional<dock_restore_hint>
{
    auto const* const area = layout.node(at.area);
    if (area->tabs.size() > 1) {
        auto hint = dock_restore_hint {};
        hint.index = at.index;
        std::ranges::copy_if(
            area->tabs, std::back_inserter(hint.companions), [panel](dock_panel_id other) -> bool { return other != panel; });
        return hint;
    }
    if (at.area.empty()) {
        return std::nullopt;
    }

    // The area goes away with its last panel: remember the neighbors that
    // take its space and on which side it was.
    auto const parent_path = std::string_view {at.area}.substr(0, at.area.size() - 1);
    auto const* const parent = layout.node(parent_path);
    auto const was_first = at.area.back() == '0';
    auto hint = dock_restore_hint {};
    collect_panels(parent->children[was_first ? 1 : 0], hint.companions);
    if (parent->axis == dock_axis::horizontal) {
        hint.edge = was_first ? dock_edge::left : dock_edge::right;
    } else {
        hint.edge = was_first ? dock_edge::top : dock_edge::bottom;
    }
    hint.share = was_first ? parent->ratio : 1.0 - parent->ratio;
    return hint;
}

// The smallest node that contains every panel in `mask`.
auto smallest_node_containing(dock_node const& root, std::uint32_t mask) -> dock_path
{
    auto path = dock_path {};
    auto const* node = &root;
    while (node->is_split()) {
        auto const next =
            std::ranges::find_if(std::views::iota(std::size_t {0}, std::size_t {2}),
                                 [&](std::size_t child) -> bool { return (panel_mask(node->children[child]) & mask) == mask; });
        if (next == std::views::iota(std::size_t {0}, std::size_t {2}).end()) {
            break;
        }
        path.push_back(static_cast<char>('0' + *next));
        node = &node->children[*next];
    }
    return path;
}

struct panel_home
{
    // Panel it prefers to share an area with.
    std::optional<dock_panel_id> companion;
    dock_edge edge;
    double share;
};

constexpr auto default_home(dock_panel_id panel) -> panel_home
{
    switch (panel) {
        case dock_panel_id::game_browser:
            return {.companion = dock_panel_id::notation, .edge = dock_edge::right, .share = 0.5};
        case dock_panel_id::board:
            return {.companion = std::nullopt, .edge = dock_edge::left, .share = 0.45};
        case dock_panel_id::notation:
            return {.companion = dock_panel_id::game_browser, .edge = dock_edge::right, .share = 0.55};
        case dock_panel_id::explorer:
            return {.companion = std::nullopt, .edge = dock_edge::bottom, .share = 0.4};
        case dock_panel_id::import_status:
            return {.companion = std::nullopt, .edge = dock_edge::bottom, .share = 0.12};
        case dock_panel_id::engine_analysis:
            return {.companion = std::nullopt, .edge = dock_edge::bottom, .share = 0.4};
    }
    return {.companion = std::nullopt, .edge = dock_edge::bottom, .share = 0.3};
}

auto restore_drop(dock_layout const& layout, dock_panel_id panel) -> dock_drop
{
    if (auto const& hint = layout.restore_hints[static_cast<std::size_t>(panel)]) {
        auto mask = std::uint32_t {0};
        std::optional<dock_panel_id> first_placed;
        for (auto const companion : hint->companions) {
            if (is_valid(companion) && layout.find_panel(companion)) {
                mask |= panel_bit(companion);
                first_placed = first_placed ? first_placed : std::optional {companion};
            }
        }
        if (first_placed && hint->edge && is_valid(*hint->edge)) {
            return {.target = smallest_node_containing(layout.root, mask),
                    .edge = hint->edge,
                    .index = 0,
                    .share = std::clamp(hint->share, dock_min_share, dock_max_share)};
        }
        if (first_placed) {
            auto const at = layout.find_panel(*first_placed);
            auto const size = layout.node(at->area)->tabs.size();
            return {.target = at->area, .edge = std::nullopt, .index = std::min(hint->index, size), .share = 0.5};
        }
    }

    if (is_empty_area(layout.root)) {
        return {.target = {}, .edge = std::nullopt, .index = 0, .share = 0.5};
    }
    auto const home = default_home(panel);
    if (home.companion) {
        if (auto const at = layout.find_panel(*home.companion)) {
            return {.target = at->area, .edge = std::nullopt, .index = layout.node(at->area)->tabs.size(), .share = 0.5};
        }
    }
    return {.target = {}, .edge = home.edge, .index = 0, .share = home.share};
}

// ---- Geometry -----------------------------------------------------------------

struct measured
{
    bool visible {false};
    dock_size min;
};

auto measure(dock_node const& node) -> measured
{
    if (!node.is_split()) {
        if (node.tabs.empty()) {
            return {};
        }
        auto content = dock_size {};
        for (auto const panel : node.tabs) {
            auto const size = dock_panel_min_size(panel);
            content.width = std::max(content.width, size.width);
            content.height = std::max(content.height, size.height);
        }
        return {.visible = true,
                .min = {.width = content.width + (2.0F * dock_frame_inset),
                        .height = content.height + dock_tab_strip_height + dock_frame_inset}};
    }

    auto const first = measure(node.children[0]);
    auto const second = measure(node.children[1]);
    if (!first.visible || !second.visible) {
        return first.visible ? first : second;
    }
    if (node.axis == dock_axis::horizontal) {
        return {.visible = true,
                .min = {.width = first.min.width + dock_gap + second.min.width, .height = std::max(first.min.height, second.min.height)}};
    }
    return {.visible = true,
            .min = {.width = std::max(first.min.width, second.min.width), .height = first.min.height + dock_gap + second.min.height}};
}

// Extent of the first child. The preferred share wins unless a child would fall
// below its minimum; when both minimums cannot be met the space is divided in
// proportion to them so that neither child collapses.
auto first_extent_of(double share, float available, float min_first, float min_second) -> float
{
    auto const high = available - min_second;
    float first {0.0F};
    if (min_first > high) {
        auto const total = min_first + min_second;
        first = total > 0.0F ? available * min_first / total : available / 2.0F;
    } else {
        first = std::clamp(static_cast<float>(share) * available, min_first, high);
    }
    return std::clamp(std::round(first), 0.0F, available);
}

void arrange(dock_node const& node, dock_path& path, dock_rect const rect, dock_view& view)
{
    if (!node.is_split()) {
        if (node.tabs.empty()) {
            return;
        }
        auto const selected = *node.selected;
        auto const content = dock_rect {.x = rect.x + dock_frame_inset,
                                        .y = rect.y + dock_tab_strip_height,
                                        .width = std::max(0.0F, rect.width - (2.0F * dock_frame_inset)),
                                        .height = std::max(0.0F, rect.height - dock_tab_strip_height - dock_frame_inset)};
        view.panel_content[static_cast<std::size_t>(selected)] = content;
        view.areas.push_back(dock_area_view {.path = path, .rect = rect, .content = content, .tabs = node.tabs, .selected = selected});
        return;
    }

    auto const first = measure(node.children[0]);
    auto const second = measure(node.children[1]);
    auto const descend_into = [&](std::size_t child, dock_rect const child_rect) -> void
    {
        path.push_back(static_cast<char>('0' + child));
        arrange(node.children[child], path, child_rect, view);
        path.pop_back();
    };
    if (!first.visible || !second.visible) {
        // One side has nothing to show; the other takes the whole space.
        if (first.visible) {
            descend_into(0, rect);
        } else if (second.visible) {
            descend_into(1, rect);
        }
        return;
    }

    auto const horizontal = node.axis == dock_axis::horizontal;
    auto const extent = horizontal ? rect.width : rect.height;
    auto const available = std::max(0.0F, extent - dock_gap);
    auto const min_first = horizontal ? first.min.width : first.min.height;
    auto const min_second = horizontal ? second.min.width : second.min.height;
    auto const first_extent = first_extent_of(node.ratio, available, min_first, min_second);
    auto const second_extent = available - first_extent;

    if (horizontal) {
        descend_into(0, {.x = rect.x, .y = rect.y, .width = first_extent, .height = rect.height});
        descend_into(1, {.x = rect.x + first_extent + dock_gap, .y = rect.y, .width = second_extent, .height = rect.height});
    } else {
        descend_into(0, {.x = rect.x, .y = rect.y, .width = rect.width, .height = first_extent});
        descend_into(1, {.x = rect.x, .y = rect.y + first_extent + dock_gap, .width = rect.width, .height = second_extent});
    }
    view.splitters.push_back(dock_splitter_view {
        .path = path,
        .axis = node.axis,
        .handle = horizontal ? dock_rect {.x = rect.x + first_extent, .y = rect.y, .width = dock_gap, .height = rect.height}
                             : dock_rect {.x = rect.x, .y = rect.y + first_extent, .width = rect.width, .height = dock_gap},
        .first_extent = first_extent,
        .available_extent = available,
        .min_first_extent = min_first,
        .max_first_extent = std::max(min_first, available - min_second),
    });
}

auto contains_point(dock_rect const& rect, float x, float y) -> bool
{
    return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}

// The part of `rect` a panel docked on `edge` with the given share would occupy.
auto edge_region(dock_rect const& rect, dock_edge edge, double share) -> dock_rect
{
    auto const portion = static_cast<float>(share);
    switch (edge) {
        case dock_edge::left:
            return {.x = rect.x, .y = rect.y, .width = rect.width * portion, .height = rect.height};
        case dock_edge::right:
            return {.x = rect.x + (rect.width * (1.0F - portion)), .y = rect.y, .width = rect.width * portion, .height = rect.height};
        case dock_edge::top:
            return {.x = rect.x, .y = rect.y, .width = rect.width, .height = rect.height * portion};
        case dock_edge::bottom:
            return {.x = rect.x, .y = rect.y + (rect.height * (1.0F - portion)), .width = rect.width, .height = rect.height * portion};
    }
    return rect;
}

constexpr double window_edge_share {0.3};

// Whether the arrangement the drop would produce still fits the stage.
auto drop_fits(dock_layout const& layout, dock_panel_id panel, dock_drop const& drop, dock_size stage) -> bool
{
    auto trial = layout;
    if (!place_panel(trial, panel, drop)) {
        return false;
    }
    auto const need = measure(trial.root).min;
    return need.width <= stage.width && need.height <= stage.height;
}

}  // namespace

auto operator==(dock_node const& lhs, dock_node const& rhs) -> bool
{
    if (lhs.is_split() != rhs.is_split()) {
        return false;
    }
    if (!lhs.is_split()) {
        return lhs.tabs == rhs.tabs && lhs.selected == rhs.selected;
    }
    return lhs.axis == rhs.axis && std::is_eq(lhs.ratio <=> rhs.ratio) && lhs.children == rhs.children;
}

auto make_dock_area(std::vector<dock_panel_id> tabs, std::optional<dock_panel_id> selected) -> dock_node
{
    auto area = dock_node {};
    area.selected = tabs.empty() ? std::nullopt : (selected ? selected : std::optional {tabs.front()});
    area.tabs = std::move(tabs);
    return area;
}

auto make_dock_split(dock_axis axis, double ratio, dock_node first, dock_node second) -> dock_node
{
    auto split = dock_node {};
    split.axis = axis;
    split.ratio = ratio;
    split.children.push_back(std::move(first));
    split.children.push_back(std::move(second));
    return split;
}

auto dock_layout::find_panel(dock_panel_id panel) const -> std::optional<dock_placement>
{
    auto path = dock_path {};
    return find_in(root, panel, path);
}

auto dock_layout::node(std::string_view path) -> dock_node*
{
    return descend(root, path);
}

auto dock_layout::node(std::string_view path) const -> dock_node const*
{
    return descend(root, path);
}

auto default_dock_layout() -> dock_layout
{
    constexpr double board_share {0.46};
    constexpr double upper_share {0.58};
    constexpr double explorer_share {0.5};
    constexpr double import_share {0.88};

    auto upper = make_dock_split(dock_axis::horizontal,
                                 board_share,
                                 make_dock_area({dock_panel_id::board}, dock_panel_id::board),
                                 make_dock_area({dock_panel_id::notation, dock_panel_id::game_browser}, dock_panel_id::notation));
    auto lower = make_dock_split(dock_axis::horizontal,
                                 explorer_share,
                                 make_dock_area({dock_panel_id::explorer}, dock_panel_id::explorer),
                                 make_dock_area({dock_panel_id::engine_analysis}, dock_panel_id::engine_analysis));
    auto layout = dock_layout {};
    layout.root = make_dock_split(dock_axis::vertical,
                                  import_share,
                                  make_dock_split(dock_axis::vertical, upper_share, std::move(upper), std::move(lower)),
                                  make_dock_area({dock_panel_id::import_status}, dock_panel_id::import_status));
    return layout;
}

auto previous_default_dock_layout() -> dock_layout
{
    auto zones = legacy_zones {};
    zones[legacy_left] = {.tabs = {dock_panel_id::game_browser}, .selected = dock_panel_id::game_browser};
    zones[legacy_center] = {.tabs = {dock_panel_id::board}, .selected = dock_panel_id::board};
    zones[legacy_right] = {.tabs = {dock_panel_id::notation, dock_panel_id::explorer}, .selected = dock_panel_id::notation};
    zones[legacy_bottom] = {.tabs = {dock_panel_id::import_status}, .selected = dock_panel_id::import_status};
    return layout_from_zones(zones);
}

auto notation_below_dock_layout() -> dock_layout
{
    constexpr double notation_share {0.3};
    auto layout = default_dock_layout();
    auto const board = layout.find_panel(dock_panel_id::board);
    if (board
        && place_panel(
            layout, dock_panel_id::notation, {.target = board->area, .edge = dock_edge::bottom, .index = 0, .share = notation_share}))
    {
        return layout;
    }
    return default_dock_layout();
}

auto validate(dock_layout const& layout) -> dock_status
{
    if (layout.schema_version != dock_layout_schema_version) {
        return fail(dock_error::unsupported_schema_version);
    }
    auto placed = std::array<bool, dock_panel_count> {};
    return validate_node(layout.root, 0, true, placed);
}

auto place_panel(dock_layout& layout, dock_panel_id panel, dock_drop const& drop) -> dock_status
{
    if (!is_valid(panel)) {
        return fail(dock_error::unknown_panel);
    }
    auto* const target = layout.node(drop.target);
    if (target == nullptr) {
        return fail(dock_error::invalid_path);
    }
    auto const from = layout.find_panel(panel);

    if (drop.edge) {
        if (!is_valid(*drop.edge)) {
            return fail(dock_error::invalid_target);
        }
        if (!share_in_range(drop.share)) {
            return fail(dock_error::invalid_ratio);
        }
        // Splitting an area off itself would leave nothing behind to split from.
        if (!target->is_split() && target->tabs.size() == 1 && target->tabs.front() == panel) {
            return fail(dock_error::invalid_target);
        }
    } else {
        if (target->is_split()) {
            return fail(dock_error::invalid_target);
        }
        auto const size_after_removal = target->tabs.size() - (from && from->area == drop.target ? 1U : 0U);
        if (drop.index > size_after_removal) {
            return fail(dock_error::invalid_index);
        }
    }

    // Lift the panel out first without touching the tree's shape, so the paths
    // the caller named stay valid, and tidy up emptied areas at the end.
    if (from) {
        erase_tab(*layout.node(from->area), from->index);
    }
    if (drop.edge) {
        auto const fresh_first = *drop.edge == dock_edge::left || *drop.edge == dock_edge::top;
        auto const axis = *drop.edge == dock_edge::left || *drop.edge == dock_edge::right ? dock_axis::horizontal : dock_axis::vertical;
        auto existing = std::move(*target);
        auto fresh = make_dock_area({panel}, panel);
        *target = fresh_first ? make_dock_split(axis, tidy_share(drop.share), std::move(fresh), std::move(existing))
                              : make_dock_split(axis, tidy_share(1.0 - drop.share), std::move(existing), std::move(fresh));
    } else {
        insert_tab(*target, drop.index, panel);
    }
    prune_empty(layout.root);
    layout.restore_hints[static_cast<std::size_t>(panel)].reset();
    return {};
}

auto reorder_panel(dock_layout& layout, dock_panel_id panel, std::size_t index) -> dock_status
{
    if (!is_valid(panel)) {
        return fail(dock_error::unknown_panel);
    }
    auto const from = layout.find_panel(panel);
    if (!from) {
        return fail(dock_error::panel_not_placed);
    }
    auto& tabs = layout.node(from->area)->tabs;
    if (index >= tabs.size()) {
        return fail(dock_error::invalid_index);
    }

    tabs.erase(tabs.begin() + static_cast<std::ptrdiff_t>(from->index));
    tabs.insert(tabs.begin() + static_cast<std::ptrdiff_t>(index), panel);
    return {};
}

auto hide_panel(dock_layout& layout, dock_panel_id panel) -> dock_status
{
    if (!is_valid(panel)) {
        return fail(dock_error::unknown_panel);
    }
    auto const from = layout.find_panel(panel);
    if (!from) {
        return fail(dock_error::panel_not_placed);
    }

    layout.restore_hints[static_cast<std::size_t>(panel)] = make_restore_hint(layout, panel, *from);
    erase_tab(*layout.node(from->area), from->index);
    prune_empty(layout.root);
    return {};
}

auto restore_panel(dock_layout& layout, dock_panel_id panel) -> dock_status
{
    if (!is_valid(panel)) {
        return fail(dock_error::unknown_panel);
    }
    if (layout.find_panel(panel)) {
        return fail(dock_error::panel_already_placed);
    }
    return place_panel(layout, panel, restore_drop(layout, panel));
}

auto select_panel(dock_layout& layout, dock_panel_id panel) -> dock_status
{
    if (!is_valid(panel)) {
        return fail(dock_error::unknown_panel);
    }
    auto const at = layout.find_panel(panel);
    if (!at) {
        return fail(dock_error::panel_not_placed);
    }
    layout.node(at->area)->selected = panel;
    return {};
}

auto resize_split(dock_layout& layout, std::string_view path, double share) -> dock_status
{
    auto* const split = layout.node(path);
    if (split == nullptr || !split->is_split()) {
        return fail(dock_error::invalid_path);
    }
    if (!share_in_range(share)) {
        return fail(dock_error::invalid_ratio);
    }
    split->ratio = tidy_share(share);
    return {};
}

namespace
{

auto find_splitter(dock_view const& view, std::string_view path) -> dock_splitter_view const*
{
    auto const found =
        std::ranges::find_if(view.splitters, [path](dock_splitter_view const& splitter) -> bool { return splitter.path == path; });
    return found == view.splitters.end() ? nullptr : &*found;
}

// A split nested beside the one being resized (same direction) gives up or takes
// space only on the side next to it: `absorbing` names the child there. The other
// child keeps its extent, unless the absorbing one would drop below its minimum.
void absorb_resize(
    dock_layout& layout, dock_view const& view, std::string const& path, dock_axis axis, float new_total, std::size_t absorbing)
{
    auto* const node = layout.node(path);
    auto const* const splitter = find_splitter(view, path);
    if (node == nullptr || splitter == nullptr || !node->is_split() || node->axis != axis) {
        return;
    }
    auto const fixed = 1 - absorbing;
    auto const available = std::max(0.0F, new_total - dock_gap);
    if (available <= 0.0F) {
        return;
    }
    auto const old_second = splitter->available_extent - splitter->first_extent;
    auto const fixed_extent = fixed == 0 ? splitter->first_extent : old_second;
    // The smallest the absorbing child may be: its own minimum extent.
    auto const min_absorbing = absorbing == 0 ? splitter->min_first_extent : splitter->available_extent - splitter->max_first_extent;
    auto const absorbing_extent = std::max(available - fixed_extent, min_absorbing);
    auto const first_extent = absorbing == 0 ? absorbing_extent : available - absorbing_extent;
    node->ratio = tidy_share(std::clamp(static_cast<double>(first_extent / available), dock_min_share, dock_max_share));
    auto child_path = path;
    child_path.push_back(static_cast<char>('0' + absorbing));
    absorb_resize(layout, view, child_path, axis, absorbing_extent, absorbing);
}

}  // namespace

auto resize_split_to(dock_layout& layout, dock_view const& view, std::string_view path, float first_extent) -> dock_status
{
    auto* const node = layout.node(path);
    auto const* const splitter = find_splitter(view, path);
    if (node == nullptr || !node->is_split() || splitter == nullptr) {
        return fail(dock_error::invalid_path);
    }
    if (!std::isfinite(first_extent) || splitter->available_extent <= 0.0F) {
        return fail(dock_error::invalid_ratio);
    }

    auto const first = std::clamp(first_extent, splitter->min_first_extent, splitter->max_first_extent);
    auto const second = splitter->available_extent - first;
    auto const split_path = dock_path {path};
    node->ratio = tidy_share(std::clamp(static_cast<double>(first / splitter->available_extent), dock_min_share, dock_max_share));
    // The first child shrinks or grows from its far edge side: its second child is next to the splitter.
    absorb_resize(layout, view, split_path + '0', node->axis, first, 1);
    absorb_resize(layout, view, split_path + '1', node->axis, second, 0);
    return {};
}

void reset(dock_layout& layout)
{
    layout = default_dock_layout();
}

auto dock_tab_drop(dock_layout const& layout, dock_panel_id panel, std::string_view area, std::size_t slot) -> dock_drop
{
    auto drop = dock_drop {.target = std::string {area}, .edge = std::nullopt, .index = 0, .share = 0.5};
    auto const* const node = layout.node(area);
    if (node == nullptr || node->is_split()) {
        return drop;
    }

    auto tabs = node->tabs;
    if (auto const own = std::ranges::find(tabs, panel); own != tabs.end()) {
        auto const before_own = static_cast<std::size_t>(own - tabs.begin());
        if (slot > before_own) {
            --slot;
        }
        tabs.erase(own);
    }
    drop.index = std::min(slot, tabs.size());
    return drop;
}

auto dock_panel_name(dock_panel_id panel) -> std::string_view
{
    return is_valid(panel) ? panel_names[static_cast<std::size_t>(panel)] : std::string_view {};
}

auto dock_panel_title(dock_panel_id panel) -> std::string_view
{
    return is_valid(panel) ? panel_titles[static_cast<std::size_t>(panel)] : std::string_view {};
}

auto dock_edge_name(dock_edge edge) -> std::string_view
{
    return is_valid(edge) ? edge_names[static_cast<std::size_t>(edge)] : std::string_view {};
}

auto parse_dock_panel(std::string_view name) -> std::optional<dock_panel_id>
{
    auto const found = std::ranges::find(panel_names, name);
    if (found == panel_names.end()) {
        return std::nullopt;
    }
    return static_cast<dock_panel_id>(found - panel_names.begin());
}

auto parse_dock_edge(std::string_view name) -> std::optional<dock_edge>
{
    auto const found = std::ranges::find(edge_names, name);
    if (found == edge_names.end()) {
        return std::nullopt;
    }
    return static_cast<dock_edge>(found - edge_names.begin());
}

auto describe(dock_error error) -> std::string_view
{
    switch (error) {
        case dock_error::unsupported_schema_version:
            return "unsupported dock layout schema version";
        case dock_error::unknown_zone:
            return "unknown dock zone";
        case dock_error::duplicate_zone:
            return "dock layout repeats a zone";
        case dock_error::missing_zone:
            return "dock layout is missing a zone";
        case dock_error::unknown_panel:
            return "unknown dock panel";
        case dock_error::duplicate_panel:
            return "dock panel is placed more than once";
        case dock_error::invalid_selection:
            return "dock area has an invalid selected tab";
        case dock_error::invalid_index:
            return "dock tab index is out of range";
        case dock_error::invalid_structure:
            return "dock layout structure is invalid";
        case dock_error::invalid_ratio:
            return "dock split size is out of range";
        case dock_error::invalid_path:
            return "dock layout position does not exist";
        case dock_error::invalid_target:
            return "dock panel cannot be placed there";
        case dock_error::panel_not_placed:
            return "dock panel is not placed";
        case dock_error::panel_already_placed:
            return "dock panel is already placed";
        case dock_error::malformed_json:
            return "malformed dock layout JSON";
    }
    return "unknown dock layout error";
}

auto dock_hidden_panels(dock_layout const& layout) -> std::vector<dock_panel_id>
{
    auto hidden = std::vector<dock_panel_id> {};
    for (std::size_t index = 0; index < dock_panel_count; ++index) {
        auto const panel = static_cast<dock_panel_id>(index);
        if (!layout.find_panel(panel)) {
            hidden.push_back(panel);
        }
    }
    return hidden;
}

// ---- JSON -----------------------------------------------------------------------

namespace
{

auto to_stored(dock_node const& node) -> detail::stored_dock_node
{
    auto stored = detail::stored_dock_node {};
    if (node.is_split()) {
        stored.axis = std::string {axis_names[static_cast<std::size_t>(node.axis)]};
        stored.ratio = node.ratio;
        auto& children = stored.children.emplace();
        for (auto const& child : node.children) {
            children.push_back(to_stored(child));
        }
        return stored;
    }
    auto& tabs = stored.tabs.emplace();
    for (auto const panel : node.tabs) {
        tabs.emplace_back(dock_panel_name(panel));
    }
    if (node.selected) {
        stored.selected = std::string {dock_panel_name(*node.selected)};
    }
    return stored;
}

auto from_stored(detail::stored_dock_node const& stored, std::size_t depth) -> dock_expected<dock_node>
{
    if (depth > dock_panel_count) {
        return fail(dock_error::invalid_structure);
    }
    auto const split_fields = stored.axis.has_value() || stored.ratio.has_value() || stored.children.has_value();
    auto const area_fields = stored.tabs.has_value() || stored.selected.has_value();
    if (split_fields == area_fields) {
        return fail(dock_error::invalid_structure);
    }

    auto node = dock_node {};
    if (area_fields) {
        if (!stored.tabs) {
            return fail(dock_error::invalid_structure);
        }
        for (auto const& tab : *stored.tabs) {
            auto const panel = parse_dock_panel(tab);
            if (!panel) {
                return fail(dock_error::unknown_panel);
            }
            node.tabs.push_back(*panel);
        }
        if (stored.selected) {
            auto const selected = parse_dock_panel(*stored.selected);
            if (!selected) {
                return fail(dock_error::invalid_selection);
            }
            node.selected = *selected;
        }
        return node;
    }

    if (!stored.axis || !stored.ratio || !stored.children || stored.children->size() != 2) {
        return fail(dock_error::invalid_structure);
    }
    auto const axis = std::ranges::find(axis_names, *stored.axis);
    if (axis == axis_names.end()) {
        return fail(dock_error::invalid_structure);
    }
    node.axis = static_cast<dock_axis>(axis - axis_names.begin());
    node.ratio = *stored.ratio;
    for (auto const& child : *stored.children) {
        auto parsed = from_stored(child, depth + 1);
        if (!parsed) {
            return parsed;
        }
        node.children.push_back(std::move(*parsed));
    }
    return node;
}

auto nesting_exceeds(std::string_view json, std::size_t limit) -> bool
{
    auto depth = std::size_t {0};
    auto in_string = false;
    auto escaped = false;
    for (auto const character : json) {
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (character == '\\') {
                escaped = true;
            } else if (character == '"') {
                in_string = false;
            }
        } else if (character == '"') {
            in_string = true;
        } else if (character == '{' || character == '[') {
            if (++depth > limit) {
                return true;
            }
        } else if ((character == '}' || character == ']') && depth > 0) {
            --depth;
        }
    }
    return false;
}

auto parse_version_1(std::string_view json) -> dock_expected<dock_layout>
{
    auto stored = detail::stored_dock_layout_v1 {};
    if (glz::read_json(stored, json)) {
        return fail(dock_error::malformed_json);
    }
    if (stored.zones.has_duplicate_key) {
        return fail(dock_error::duplicate_zone);
    }

    auto zones = legacy_zones {};
    auto seen = std::array<bool, legacy_zone_count> {};
    for (auto const& [zone_name, stored_zone] : stored.zones) {
        auto const zone_index = static_cast<std::size_t>(std::ranges::find(legacy_zone_names, zone_name) - legacy_zone_names.begin());
        if (zone_index >= legacy_zone_count) {
            return fail(dock_error::unknown_zone);
        }
        seen[zone_index] = true;

        auto& zone = zones[zone_index];
        for (auto const& tab : stored_zone.tabs) {
            auto const panel = parse_dock_panel(tab);
            if (!panel) {
                return fail(dock_error::unknown_panel);
            }
            zone.tabs.push_back(*panel);
        }
        if (stored_zone.selected) {
            auto const selected = parse_dock_panel(*stored_zone.selected);
            if (!selected) {
                return fail(dock_error::invalid_selection);
            }
            zone.selected = *selected;
        }
    }
    if (!std::ranges::all_of(seen, [](bool present) -> bool { return present; })) {
        return fail(dock_error::missing_zone);
    }
    if (auto const valid = validate_zones(zones); !valid) {
        return fail(valid.error());
    }

    auto layout = layout_from_zones(zones);
    if (auto const valid = validate(layout); !valid) {
        return fail(valid.error());
    }
    return layout;
}

auto parse_version_2(std::string_view json) -> dock_expected<dock_layout>
{
    auto stored = detail::stored_dock_layout_v2 {};
    if (glz::read_json(stored, json)) {
        return fail(dock_error::malformed_json);
    }
    auto root = from_stored(stored.root, 0);
    if (!root) {
        return fail(root.error());
    }
    auto layout = dock_layout {};
    layout.schema_version = stored.schema_version;
    layout.root = std::move(*root);
    if (auto const valid = validate(layout); !valid) {
        return fail(valid.error());
    }
    return layout;
}

}  // namespace

auto serialize_dock_layout(dock_layout const& layout) -> dock_expected<std::string>
{
    if (auto const valid = validate(layout); !valid) {
        return fail(valid.error());
    }

    auto const stored = detail::stored_dock_layout_v2 {.schema_version = layout.schema_version, .root = to_stored(layout.root)};
    auto json = std::string {};
    if (glz::write_json(stored, json)) {
        return fail(dock_error::malformed_json);
    }
    return json;
}

auto parse_dock_layout(std::string_view json) -> dock_expected<dock_layout>
{
    if (nesting_exceeds(json, max_json_nesting)) {
        return fail(dock_error::malformed_json);
    }

    // Peek at the version alone, tolerating the fields that differ between versions.
    auto version = detail::stored_dock_version {};
    if (glz::read<glz::opts {.error_on_unknown_keys = false}>(version, json)) {
        return fail(dock_error::malformed_json);
    }
    switch (version.schema_version) {
        case 1:
            return parse_version_1(json);
        case dock_layout_schema_version:
            return parse_version_2(json);
        default:
            return fail(dock_error::unsupported_schema_version);
    }
}

// ---- Geometry entry points ---------------------------------------------------------

auto dock_panel_min_size(dock_panel_id panel) -> dock_size
{
    switch (panel) {
        case dock_panel_id::game_browser:
            return {.width = 240.0F, .height = 300.0F};
        case dock_panel_id::explorer:
            return {.width = 260.0F, .height = 220.0F};
        case dock_panel_id::board:
            return {.width = 280.0F, .height = 300.0F};
        case dock_panel_id::notation:
            return {.width = 220.0F, .height = 150.0F};
        case dock_panel_id::import_status:
            return {.width = 200.0F, .height = 55.0F};
        case dock_panel_id::engine_analysis:
            return {.width = 320.0F, .height = 150.0F};
    }
    return {};
}

auto compute_dock_view(dock_layout const& layout, dock_size stage) -> dock_view
{
    auto view = dock_view {};
    view.stage = stage;
    view.min_stage = measure(layout.root).min;
    auto path = dock_path {};
    arrange(layout.root, path, {.x = 0.0F, .y = 0.0F, .width = std::max(0.0F, stage.width), .height = std::max(0.0F, stage.height)}, view);
    return view;
}

auto find_dock_drop(dock_layout const& layout, dock_view const& view, dock_panel_id dragged, float x, float y)
    -> std::optional<dock_drop_target>
{
    auto const stage = dock_rect {.x = 0.0F, .y = 0.0F, .width = view.stage.width, .height = view.stage.height};
    if (view.areas.empty() || !contains_point(stage, x, y)) {
        return std::nullopt;
    }

    auto const accept = [&](dock_drop_target target) -> std::optional<dock_drop_target>
    {
        if (!drop_fits(layout, dragged, target.drop, view.stage)) {
            return std::nullopt;
        }
        return target;
    };

    // Areas are separated by a gap; the pointer in a gap belongs to the nearer side.
    auto const half_gap = dock_gap / 2.0F;
    auto const area = std::ranges::find_if(view.areas,
                                           [&](dock_area_view const& candidate) -> bool
                                           {
                                               return contains_point({.x = candidate.rect.x - half_gap,
                                                                      .y = candidate.rect.y - half_gap,
                                                                      .width = candidate.rect.width + dock_gap,
                                                                      .height = candidate.rect.height + dock_gap},
                                                                     x,
                                                                     y);
                                           });
    if (area == view.areas.end()) {
        return std::nullopt;
    }
    auto const& rect = area->rect;
    auto const* const node = layout.node(area->path);
    if (node == nullptr || node->is_split()) {
        return std::nullopt;
    }
    auto const holds_dragged = contains(node->tabs, dragged);

    // The tab strip: reorder or add a tab.
    if (y < rect.y + dock_tab_strip_height) {
        auto drop =
            dock_drop {.target = area->path, .edge = std::nullopt, .index = node->tabs.size() - (holds_dragged ? 1U : 0U), .share = 0.5};
        return accept({.drop = std::move(drop), .highlight = rect, .over_tab_strip = true, .window_edge = false});
    }

    // Against the window: the outermost band of the stage on the left, right and
    // bottom. The top is not offered: every top area has its tab strip there,
    // and dragging along a strip must keep meaning reorder.
    auto const sides = std::array {x, stage.width - x, stage.height - y};
    auto const nearest_side = static_cast<std::size_t>(std::ranges::min_element(sides) - sides.begin());
    if (sides[nearest_side] < dock_window_edge_band) {
        constexpr std::array edges {dock_edge::left, dock_edge::right, dock_edge::bottom};
        auto const edge = edges[nearest_side];
        return accept({.drop = {.target = {}, .edge = edge, .index = 0, .share = window_edge_share},
                       .highlight = edge_region(stage, edge, window_edge_share),
                       .over_tab_strip = false,
                       .window_edge = true});
    }

    // The body: near an edge splits the area, the middle adds a tab. Each band
    // is a third of the body (at most 160 pixels) so that large areas keep a
    // generous middle.
    constexpr float max_band {160.0F};
    constexpr float band_fraction {0.3F};
    auto const body_top = rect.y + dock_tab_strip_height;
    auto const body_height = std::max(1.0F, rect.y + rect.height - body_top);
    auto const band_x = std::min(rect.width * band_fraction, max_band);
    auto const band_y = std::min(body_height * band_fraction, max_band);

    struct candidate_edge
    {
        dock_edge edge;
        float closeness;  // 0 at the edge, 1 at the inner border of its band
    };

    auto const closest =
        std::ranges::min(std::array {candidate_edge {.edge = dock_edge::left, .closeness = (x - rect.x) / band_x},
                                     candidate_edge {.edge = dock_edge::right, .closeness = (rect.x + rect.width - x) / band_x},
                                     candidate_edge {.edge = dock_edge::top, .closeness = (y - body_top) / band_y},
                                     candidate_edge {.edge = dock_edge::bottom, .closeness = (rect.y + rect.height - y) / band_y}},
                         {},
                         &candidate_edge::closeness);

    if (closest.closeness < 1.0F) {
        constexpr double split_share {0.5};
        return accept({.drop = {.target = area->path, .edge = closest.edge, .index = 0, .share = split_share},
                       .highlight = edge_region(rect, closest.edge, split_share),
                       .over_tab_strip = false,
                       .window_edge = false});
    }
    // Only the strip reorders: the body of an area the panel is already in is not a target.
    if (holds_dragged) {
        return std::nullopt;
    }
    return accept({.drop = {.target = area->path, .edge = std::nullopt, .index = node->tabs.size(), .share = 0.5},
                   .highlight = rect,
                   .over_tab_strip = false,
                   .window_edge = false});
}

}  // namespace motif::slint_app
