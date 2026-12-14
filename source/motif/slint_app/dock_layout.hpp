#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <tl/expected.hpp>

namespace motif::slint_app
{

// Toolkit-neutral dock layout. The window is divided into areas that each hold
// an ordered list of tabbed panels, and areas are arranged by a binary tree of
// splits: a split places its two children side by side or one above the other
// and records how much of its extent the first child takes. Dropping a panel on
// an edge of an area splits that area; dropping it on the area's tab strip adds
// a tab. A panel is hidden by having no placement. The layout carries
// arrangement only; panel application state stays with the navigator,
// presenters, and services that own it today.
//
// Every function below that takes a layout requires it to satisfy validate().
// The service and parser only ever hand out valid layouts, and every transition
// here keeps them valid.

// Version of the persisted layout schema. Version 1 (four fixed zones) is
// migrated on load; any other version is obsolete.
constexpr std::uint32_t dock_layout_schema_version {2};

enum class dock_panel_id : std::uint8_t
{
    game_browser,
    board,
    notation,
    explorer,
    engine_analysis,
    import_status,
};

constexpr std::size_t dock_panel_count {6};

// Direction a split arranges its children in.
enum class dock_axis : std::uint8_t
{
    horizontal,  // first child on the left, second on the right
    vertical,    // first child on top, second below
};

enum class dock_edge : std::uint8_t
{
    left,
    right,
    top,
    bottom,
};

// Smallest and largest share of a split that either child may hold.
constexpr double dock_min_share {0.05};
constexpr double dock_max_share {1.0 - dock_min_share};

enum class dock_error : std::uint8_t
{
    unsupported_schema_version,
    unknown_zone,
    duplicate_zone,
    missing_zone,
    unknown_panel,
    duplicate_panel,
    invalid_selection,
    invalid_index,
    invalid_structure,
    invalid_ratio,
    invalid_path,
    invalid_target,
    panel_not_placed,
    panel_already_placed,
    malformed_json,
};

template<typename ValueType>
using dock_expected = tl::expected<ValueType, dock_error>;
using dock_status = dock_expected<void>;

// Names a node of the layout tree: one character per step down from the root,
// '0' for the first child and '1' for the second. The empty path is the root.
// Paths describe a particular arrangement; they are not stable across changes
// that add or remove areas, so use one only against the layout it came from.
using dock_path = std::string;

// A node is an area when it has no children and a split when it has two.
struct dock_node
{
    // Area: the tabs in order, and the one shown. `selected` is engaged exactly
    // when tabs is nonempty, and then names one of them.
    std::vector<dock_panel_id> tabs;
    std::optional<dock_panel_id> selected;

    // Split: the share of the extent along `axis` given to the first child.
    dock_axis axis {dock_axis::horizontal};
    double ratio {0.5};
    std::vector<dock_node> children;

    [[nodiscard]] auto is_split() const noexcept -> bool { return !children.empty(); }

    // Fields that do not apply to the node's kind are ignored.
    friend auto operator==(dock_node const& lhs, dock_node const& rhs) -> bool;
};

[[nodiscard]] auto make_dock_area(std::vector<dock_panel_id> tabs, std::optional<dock_panel_id> selected = std::nullopt) -> dock_node;
[[nodiscard]] auto make_dock_split(dock_axis axis, double ratio, dock_node first, dock_node second) -> dock_node;

struct dock_placement
{
    dock_path area;
    std::size_t index;

    [[nodiscard]] friend auto operator==(dock_placement const&, dock_placement const&) -> bool = default;
};

// Where a panel last sat before being hidden, so that restoring it puts it
// back next to what surrounded it. Session memory only: never persisted and
// never part of layout equality.
struct dock_restore_hint
{
    // Panels that shared its area (tab) or that occupied the space it vacated
    // (edge). Companions that have since been hidden are ignored.
    std::vector<dock_panel_id> companions;
    // Engaged when its area disappeared with it; it then returns as a split on
    // this side of the companions. Otherwise it returns as a tab at `index`.
    std::optional<dock_edge> edge;
    std::size_t index {0};
    double share {0.5};
};

struct dock_layout
{
    std::uint32_t schema_version {dock_layout_schema_version};
    // An empty root area means no panel is placed. Any other area is nonempty.
    dock_node root;
    std::array<std::optional<dock_restore_hint>, dock_panel_count> restore_hints;

    // Where the panel is placed, or nullopt when it is hidden.
    [[nodiscard]] auto find_panel(dock_panel_id panel) const -> std::optional<dock_placement>;

    // The node at the path, or nullptr when the path leads nowhere.
    [[nodiscard]] auto node(std::string_view path) -> dock_node*;
    [[nodiscard]] auto node(std::string_view path) const -> dock_node const*;

    // Equality is arrangement equality: restore hints are not compared.
    [[nodiscard]] friend auto operator==(dock_layout const& lhs, dock_layout const& rhs) -> bool
    {
        return lhs.schema_version == rhs.schema_version && lhs.root == rhs.root;
    }
};

// The arrangement a new workspace starts with, in the manner of a chess
// database desktop: the board at the upper left, the notation and the game list
// as tabs at the upper right, the explorer at the lower left and the engine
// analysis at the lower right, with the import panel in a strip along the
// bottom.
[[nodiscard]] auto default_dock_layout() -> dock_layout;

// The default of the releases before the engine panel existed: games, board and
// the notation with the explorer side by side above the import strip, with the
// engine analysis not placed. A saved layout that still equals it was never
// rearranged, so the configuration replaces it with the current default.
[[nodiscard]] auto previous_default_dock_layout() -> dock_layout;

// What the application shipped with before panels could be docked: the default
// layout with the notation placed below the board instead of beside it.
[[nodiscard]] auto notation_below_dock_layout() -> dock_layout;

// Reports the first violated invariant without attempting repair: current
// schema version, well-formed nodes, split shares within bounds, only known
// panels, each panel placed at most once, no empty area except an empty root,
// and a selected tab that belongs to its area exactly when the area is nonempty.
[[nodiscard]] auto validate(dock_layout const& layout) -> dock_status;

// Where a dragged panel lands. When `edge` is engaged the panel gets a new area
// beside the node at `target` (an area or a split, so docking against the whole
// window is the root path with an edge) and `share` is the new area's portion
// of that space. Otherwise `target` must be an area and the panel becomes one
// of its tabs at `index`, a position among the tabs left after the panel has
// been lifted out of its old place.
struct dock_drop
{
    dock_path target;
    std::optional<dock_edge> edge;
    std::size_t index {0};
    double share {0.5};
};

// Transitions validate every argument before touching the layout; on error the
// layout is unchanged. The moved or shown panel becomes its area's selected
// tab. When a hidden or moved-away panel was selected, the tab that takes its
// place (or the last tab) becomes selected. An area left without tabs is
// removed and its sibling takes the space.

// Moves a placed panel, or shows a hidden one, at the drop. Dropping an area's
// only panel on that area's own edge is an invalid target.
[[nodiscard]] auto place_panel(dock_layout& layout, dock_panel_id panel, dock_drop const& drop) -> dock_status;
// Reorders a placed panel inside its current area. Selection is unchanged.
[[nodiscard]] auto reorder_panel(dock_layout& layout, dock_panel_id panel, std::size_t index) -> dock_status;
// Hides a placed panel and remembers where it was for restore_panel.
[[nodiscard]] auto hide_panel(dock_layout& layout, dock_panel_id panel) -> dock_status;
// Shows a hidden panel next to what surrounded it when it was hidden. When
// that is gone (or it was never hidden this session) it goes to the place its
// role suggests: a tab beside its usual companion, else along a window edge.
[[nodiscard]] auto restore_panel(dock_layout& layout, dock_panel_id panel) -> dock_status;
// Selects the panel in whichever area holds it.
[[nodiscard]] auto select_panel(dock_layout& layout, dock_panel_id panel) -> dock_status;
// Sets the share of the split at the path given to its first child. Shares
// outside [dock_min_share, dock_max_share] are rejected.
[[nodiscard]] auto resize_split(dock_layout& layout, std::string_view path, double share) -> dock_status;
void reset(dock_layout& layout);

// Converts a tab slot into a drop. `slot` counts the tabs before the insertion
// point, as the window sees them before the panel is lifted out, so the dragged
// panel's own tab is counted. A slot past the end appends.
[[nodiscard]] auto dock_tab_drop(dock_layout const& layout, dock_panel_id panel, std::string_view area, std::size_t slot) -> dock_drop;

[[nodiscard]] auto dock_panel_name(dock_panel_id panel) -> std::string_view;
[[nodiscard]] auto dock_panel_title(dock_panel_id panel) -> std::string_view;
[[nodiscard]] auto dock_edge_name(dock_edge edge) -> std::string_view;
[[nodiscard]] auto parse_dock_panel(std::string_view name) -> std::optional<dock_panel_id>;
[[nodiscard]] auto parse_dock_edge(std::string_view name) -> std::optional<dock_edge>;
[[nodiscard]] auto describe(dock_error error) -> std::string_view;

// Panels that are not placed, in menu order.
[[nodiscard]] auto dock_hidden_panels(dock_layout const& layout) -> std::vector<dock_panel_id>;

// JSON form. Serialization refuses an invalid layout; parsing rejects malformed
// or invalid input as a whole and never returns a partially repaired layout.
// Parsing also accepts the version 1 form (four fixed zones) and returns the
// equivalent tree.
[[nodiscard]] auto serialize_dock_layout(dock_layout const& layout) -> dock_expected<std::string>;
[[nodiscard]] auto parse_dock_layout(std::string_view json) -> dock_expected<dock_layout>;

// ---- Geometry -------------------------------------------------------------
//
// Positions are logical pixels in the dock stage: the rectangle the areas
// tile, with the origin at its top-left corner.

constexpr float dock_gap {8.0F};
constexpr float dock_tab_strip_height {40.0F};
constexpr float dock_frame_inset {1.0F};
// How close to the left, right or bottom stage edge a pointer must be to dock against the window.
constexpr float dock_window_edge_band {14.0F};

struct dock_size
{
    float width {0.0F};
    float height {0.0F};
};

struct dock_rect
{
    float x {0.0F};
    float y {0.0F};
    float width {0.0F};
    float height {0.0F};
};

// Smallest content a panel needs to stay usable.
[[nodiscard]] auto dock_panel_min_size(dock_panel_id panel) -> dock_size;

struct dock_area_view
{
    dock_path path;
    dock_rect rect;
    // Where the selected panel's content goes: inside the frame, below the tabs.
    dock_rect content;
    // Displayed tabs only, in order, and the one shown.
    std::vector<dock_panel_id> tabs;
    dock_panel_id selected {dock_panel_id::board};
};

// The draggable gap between the two children of a split.
struct dock_splitter_view
{
    dock_path path;
    dock_axis axis {dock_axis::horizontal};
    dock_rect handle;
    // Extent of the first child, the space the children share (the split's
    // extent less the gap), and the bounds the first child's extent can take.
    float first_extent {0.0F};
    float available_extent {0.0F};
    float min_first_extent {0.0F};
    float max_first_extent {0.0F};
};

struct dock_view
{
    dock_size stage;
    // Smallest stage in which every area has the room its panels need.
    dock_size min_stage;
    std::vector<dock_area_view> areas;
    std::vector<dock_splitter_view> splitters;
    // Content rectangle of each displayed panel, indexed by dock_panel_id.
    std::array<std::optional<dock_rect>, dock_panel_count> panel_content;
};

// Arranges the layout's areas in a stage of the given size. Shares are honoured
// as far as each area's minimum size allows; areas that cannot all fit share
// the stage in proportion to their minimums. Areas holding only panels without
// a view take no space.
[[nodiscard]] auto compute_dock_view(dock_layout const& layout, dock_size stage) -> dock_view;

// Sets the extent in pixels of the first child of the split at the path, as a
// splitter drag does, against the arrangement `view` shows. The extent is held
// within the splitter's bounds. Splits of the same direction nested on either
// side keep the size of whatever is farther from the splitter, so that moving
// one boundary does not move the next one along: the area next to the moved
// boundary absorbs the change.
[[nodiscard]] auto resize_split_to(dock_layout& layout, dock_view const& view, std::string_view path, float first_extent) -> dock_status;

// What a dragged panel would do if released at a position, and the region of
// the stage to highlight meanwhile.
struct dock_drop_target
{
    dock_drop drop;
    dock_rect highlight;
    // A drop on a tab strip: the caller supplies the insertion slot, since only
    // the window knows how wide the tabs are. drop.index appends.
    bool over_tab_strip {false};
    bool window_edge {false};
};

// The target under a stage position, or nullopt when releasing there would do
// nothing: outside the stage, on the dragged panel's own body, on an area it
// cannot split, or where the resulting arrangement would not fit the stage.
[[nodiscard]] auto find_dock_drop(dock_layout const& layout, dock_view const& view, dock_panel_id dragged, float x, float y)
    -> std::optional<dock_drop_target>;

}  // namespace motif::slint_app
