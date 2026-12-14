#pragma once

// Connects the workspace window's dock to the persisted dock layout: publishes
// the arrangement for the window's current size and applies the window's
// requests (select, drop, hide, restore, reorder, resize, reset) to the
// workspace service. Include it from a translation unit that also has the
// Slint-generated workspace.h, as main.cpp and the layout tests do.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "motif/slint_app/dock_layout.hpp"
#include "motif/slint_app/workspace_service.hpp"
#include "workspace.h"

namespace motif::slint_app
{

class dock_controller
{
  public:
    // The controller registers callbacks that refer to itself, the window and the
    // service, so all three must outlive it and it must stay where it is.
    // `is_busy` says whether another activity owns the service right now; layout
    // changes are then ignored rather than racing it.
    dock_controller(WorkspaceWindow& window, workspace_service& service, std::function<bool()> is_busy)
        : window_ {window}
        , service_ {service}
        , is_busy_ {std::move(is_busy)}
    {
        window_.set_dock_areas(areas_);
        window_.set_dock_splits(splits_);
        window_.set_dock_panel_frames(frames_);
        window_.set_hidden_panels(hidden_);
        register_callbacks();
        publish();
    }

    dock_controller(dock_controller const&) = delete;
    dock_controller(dock_controller&&) = delete;
    auto operator=(dock_controller const&) -> dock_controller& = delete;
    auto operator=(dock_controller&&) -> dock_controller& = delete;
    ~dock_controller() = default;

    // Shows the service's layout. Called on construction and after every change
    // the controller makes; call it again only if the layout changed elsewhere.
    void publish()
    {
        view_ = compute_dock_view(service_.layout(), stage_);
        publish_view();
        auto hidden = std::vector<DockHiddenPanel> {};
        for (auto const panel : dock_hidden_panels(service_.layout())) {
            hidden.push_back(DockHiddenPanel {.id = slint::SharedString {dock_panel_name(panel)},
                                              .title = slint::SharedString {dock_panel_title(panel)}});
        }
        sync_rows(*hidden_, std::move(hidden));
    }

  private:
    // Rewrites a model's rows in place so that widgets built from them (and
    // their keyboard focus) survive an arrangement change.
    template<typename Row>
    static void sync_rows(slint::VectorModel<Row>& model, std::vector<Row> rows)
    {
        for (std::size_t index = 0; index < rows.size(); ++index) {
            if (index >= model.row_count()) {
                model.push_back(rows[index]);
            } else if (*model.row_data(index) != rows[index]) {
                model.set_row_data(index, rows[index]);
            }
        }
        while (model.row_count() > rows.size()) {
            model.erase(model.row_count() - 1);
        }
    }

    static auto shared(std::string_view text) -> slint::SharedString { return slint::SharedString {text}; }

    static auto as_string(slint::SharedString const& text) -> std::string_view { return std::string_view {text.data(), text.size()}; }

    // Only the geometry depends on the stage size; the tabs and hidden list do not.
    void publish_view()
    {
        auto areas = std::vector<DockArea> {};
        areas.reserve(view_.areas.size());
        for (std::size_t index = 0; index < view_.areas.size(); ++index) {
            auto const& area = view_.areas[index];
            auto tabs = std::vector<DockTab> {};
            for (auto const panel : area.tabs) {
                tabs.push_back(DockTab {
                    .id = shared(dock_panel_name(panel)), .title = shared(dock_panel_title(panel)), .selected = panel == area.selected});
            }
            // Reuse the row's tab model when there is one, so tabs keep their widgets.
            auto tab_model = std::shared_ptr<slint::VectorModel<DockTab>> {};
            if (index < areas_->row_count()) {
                tab_model = std::dynamic_pointer_cast<slint::VectorModel<DockTab>>(areas_->row_data(index)->tabs);
            }
            if (!tab_model) {
                tab_model = std::make_shared<slint::VectorModel<DockTab>>();
            }
            sync_rows(*tab_model, std::move(tabs));
            areas.push_back(DockArea {.path = shared(area.path),
                                      .x = area.rect.x,
                                      .y = area.rect.y,
                                      .width = area.rect.width,
                                      .height = area.rect.height,
                                      .tabs = tab_model});
        }
        sync_rows(*areas_, std::move(areas));

        auto splits = std::vector<DockSplit> {};
        for (auto const& split : view_.splitters) {
            auto const side_by_side = split.axis == dock_axis::horizontal;
            splits.push_back(DockSplit {.path = shared(split.path),
                                        .vertical = side_by_side,
                                        .x = split.handle.x,
                                        .y = split.handle.y,
                                        .width = split.handle.width,
                                        .height = split.handle.height,
                                        .first_extent = split.first_extent,
                                        .available_extent = split.available_extent,
                                        .minimum = split.min_first_extent,
                                        .maximum = split.max_first_extent});
        }
        sync_rows(*splits_, std::move(splits));

        auto frames = std::vector<DockPanelFrame> {};
        for (auto const& content : view_.panel_content) {
            frames.push_back(
                content
                    ? DockPanelFrame {.shown = true, .x = content->x, .y = content->y, .width = content->width, .height = content->height}
                    : DockPanelFrame {});
        }
        sync_rows(*frames_, std::move(frames));

        window_.set_dock_min_width(view_.min_stage.width);
        window_.set_dock_min_height(view_.min_stage.height);
    }

    void report(std::string const& message) { window_.set_error_text(shared(message)); }

    // Applies one change to a copy of the layout and adopts the result. A valid
    // change is shown even when saving it fails (the service keeps it for the
    // session); the failure is reported without taking the panels away.
    // `persist` is false for a change that is part of a continuing gesture; the
    // caller saves once the gesture ends.
    template<typename Mutation>
    void change(Mutation const& mutation, bool persist = true)
    {
        if (is_busy_()) {
            return;
        }
        auto const& before = service_.layout();
        auto layout = before;
        if (auto const changed = mutation(layout); !changed) {
            report("Could not change the panel layout: " + std::string {describe(changed.error())});
            return;
        }
        if (layout == before) {
            return;
        }
        auto const saved = persist ? service_.set_layout(layout) : service_.preview_layout(layout);
        if (!(service_.layout() == layout)) {
            report("Could not change the panel layout: " + std::string {service_.error_message()});
            return;
        }
        publish();
        if (!saved) {
            report("The panel layout changed but could not be saved: " + std::string {service_.error_message()});
        }
    }

    void register_callbacks()
    {
        window_.on_dock_stage_resized(
            [this](float width, float height) -> void
            {
                constexpr float tolerance {0.01F};
                if (width <= 0.0F || height <= 0.0F
                    || (std::fabs(width - stage_.width) < tolerance && std::fabs(height - stage_.height) < tolerance))
                {
                    return;
                }
                stage_ = dock_size {.width = width, .height = height};
                view_ = compute_dock_view(service_.layout(), stage_);
                publish_view();
            });

        window_.on_dock_select_requested(
            [this](slint::SharedString const& panel_name) -> void
            {
                if (auto const panel = parse_dock_panel(as_string(panel_name))) {
                    change([&](dock_layout& layout) -> dock_status { return select_panel(layout, *panel); });
                }
            });

        // A dragged panel released over an area's tab strip, body, or edge. The
        // slot counts the area's displayed tabs before the pointer, including the
        // dragged panel's own tab when it moves within its area; a negative slot
        // appends. An edge drop on the whole dock (the root of a split layout)
        // takes a smaller share than one on a single area.
        window_.on_dock_drop_requested(
            [this](slint::SharedString const& panel_name,
                   slint::SharedString const& area,
                   slint::SharedString const& edge_name,
                   std::int32_t slot) -> void
            {
                auto const panel = parse_dock_panel(as_string(panel_name));
                auto const edge = edge_name.empty() ? std::nullopt : parse_dock_edge(as_string(edge_name));
                if (!panel || (!edge_name.empty() && !edge)) {
                    return;
                }
                change(
                    [&](dock_layout& layout) -> dock_status
                    {
                        auto const path = std::string {as_string(area)};
                        if (edge) {
                            constexpr double window_share {0.3};
                            constexpr double area_share {0.5};
                            auto const* const target = layout.node(path);
                            auto const share = target != nullptr && target->is_split() ? window_share : area_share;
                            return place_panel(layout, *panel, dock_drop {.target = path, .edge = edge, .index = 0, .share = share});
                        }
                        auto const position = slot < 0 ? std::numeric_limits<std::size_t>::max() : static_cast<std::size_t>(slot);
                        return place_panel(layout, *panel, dock_tab_drop(layout, *panel, path, position));
                    });
            });

        window_.on_dock_restore_requested(
            [this](slint::SharedString const& panel_name) -> void
            {
                if (auto const panel = parse_dock_panel(as_string(panel_name))) {
                    change([&](dock_layout& layout) -> dock_status { return restore_panel(layout, *panel); });
                }
            });

        // Moves a panel past its next neighbor in the area.
        window_.on_dock_reorder_requested(
            [this](slint::SharedString const& panel_name, std::int32_t delta) -> void
            {
                auto const panel = parse_dock_panel(as_string(panel_name));
                if (!panel || delta == 0) {
                    return;
                }
                change(
                    [&](dock_layout& layout) -> dock_status
                    {
                        auto const from = layout.find_panel(*panel);
                        if (!from) {
                            return tl::unexpected {dock_error::panel_not_placed};
                        }
                        auto const count = static_cast<std::ptrdiff_t>(layout.node(from->area)->tabs.size());
                        auto const target =
                            static_cast<std::ptrdiff_t>(from->index) + (delta < 0 ? std::ptrdiff_t {-1} : std::ptrdiff_t {1});
                        if (target < 0 || target >= count) {
                            return {};
                        }
                        return reorder_panel(layout, *panel, static_cast<std::size_t>(target));
                    });
            });

        window_.on_dock_hide_requested(
            [this](slint::SharedString const& panel_name) -> void
            {
                if (auto const panel = parse_dock_panel(as_string(panel_name))) {
                    change([&](dock_layout& layout) -> dock_status { return hide_panel(layout, *panel); });
                }
            });

        window_.on_dock_reset_requested(
            [this]() -> void
            {
                change(
                    [](dock_layout& layout) -> dock_status
                    {
                        reset(layout);
                        return {};
                    });
            });

        // A splitter moves continuously, so each step is adopted in memory only;
        // the layout is written once when the drag ends.
        window_.on_dock_resize_requested(
            [this](slint::SharedString const& path, float first_extent) -> void
            {
                change([&](dock_layout& layout) -> dock_status { return resize_split_to(layout, view_, as_string(path), first_extent); },
                       false);
            });

        window_.on_dock_resize_finished(
            [this]() -> void
            {
                if (is_busy_()) {
                    return;
                }
                if (auto const saved = service_.save_layout(); !saved) {
                    report("The panel layout changed but could not be saved: " + std::string {service_.error_message()});
                }
            });

        window_.on_dock_drop_preview_requested(
            [this](slint::SharedString const& panel_name, float x, float y) -> DockDropPreview
            {
                auto const panel = parse_dock_panel(as_string(panel_name));
                auto const target = panel ? find_dock_drop(service_.layout(), view_, *panel, x, y) : std::nullopt;
                if (!target) {
                    return DockDropPreview {};
                }
                return DockDropPreview {.valid = true,
                                        .area = shared(target->drop.target),
                                        .edge = shared(target->drop.edge ? dock_edge_name(*target->drop.edge) : std::string_view {}),
                                        .over_tabs = target->over_tab_strip,
                                        .window_edge = target->window_edge,
                                        .x = target->highlight.x,
                                        .y = target->highlight.y,
                                        .width = target->highlight.width,
                                        .height = target->highlight.height};
            });
    }

    WorkspaceWindow& window_;
    workspace_service& service_;
    std::function<bool()> is_busy_;
    // Until the window reports its stage, arrange for a typical window.
    dock_size stage_ {.width = 1412.0F, .height = 700.0F};
    dock_view view_;
    std::shared_ptr<slint::VectorModel<DockArea>> areas_ {std::make_shared<slint::VectorModel<DockArea>>()};
    std::shared_ptr<slint::VectorModel<DockSplit>> splits_ {std::make_shared<slint::VectorModel<DockSplit>>()};
    std::shared_ptr<slint::VectorModel<DockPanelFrame>> frames_ {std::make_shared<slint::VectorModel<DockPanelFrame>>()};
    std::shared_ptr<slint::VectorModel<DockHiddenPanel>> hidden_ {std::make_shared<slint::VectorModel<DockHiddenPanel>>()};
};

}  // namespace motif::slint_app
