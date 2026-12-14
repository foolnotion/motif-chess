#pragma once

// Connects the engine panel (the EngineState global of the workspace window) to an
// engine_presenter: publishes the presenter's state to the panel, applies the
// panel's requests, and keeps the configured engines in the workspace settings.
// Include it from a translation unit that also has the Slint-generated
// workspace.h, as main.cpp does.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <slint.h>

#include "motif/slint_app/engine_presenter.hpp"
#include "motif/slint_app/workspace_service.hpp"
#include "workspace.h"

namespace motif::slint_app
{

class engine_controller
{
  public:
    // Asks the user for an engine executable; nullopt when they cancel.
    using choose_engine_file = std::function<std::optional<std::string>()>;

    // The controller registers callbacks that refer to itself, the window and the service, so all three must
    // outlive it and it must stay where it is. `is_busy` says whether another activity owns the service right now;
    // changes to the engine list are then refused rather than racing it.
    engine_controller(WorkspaceWindow& window, workspace_service& service, std::function<bool()> is_busy, choose_engine_file choose_file)
        : window_ {window}
        , service_ {service}
        , is_busy_ {std::move(is_busy)}
        , choose_file_ {std::move(choose_file)}
        , shared_ {std::make_shared<shared_state>()}
    {
        shared_->owner = this;
        lines_ = std::make_shared<slint::VectorModel<EngineLineRow>>();
        engines_ = std::make_shared<slint::VectorModel<slint::SharedString>>();
        auto& panel = window_.global<EngineState>();
        panel.set_lines(lines_);
        panel.set_engines(engines_);

        for (auto const& path : service_.engine_paths()) {
            if (!path.empty() && std::ranges::find(paths_, path) == paths_.end()) {
                paths_.push_back(path);
            }
        }
        if (paths_.empty()) {
            // Nothing configured yet: offer an engine found on PATH rather than an empty panel. It is saved only
            // once the user changes the list.
            if (auto found = find_on_path("stockfish")) {
                paths_.push_back(std::move(*found));
            }
        }
        presenter_.set_change_handler(
            [shared = shared_]() -> void
            {
                // Engines report many times a second; one queued refresh reads the latest state for all of them.
                if (shared->pending.exchange(true, std::memory_order_acq_rel)) {
                    return;
                }
                slint::invoke_from_event_loop(
                    [shared]() -> void
                    {
                        shared->pending.store(false, std::memory_order_release);
                        if (shared->owner != nullptr) {
                            shared->owner->publish();
                        }
                    });
            });
        presenter_.set_engines(paths_);
        register_callbacks();
        publish();
    }

    engine_controller(engine_controller const&) = delete;
    engine_controller(engine_controller&&) = delete;
    auto operator=(engine_controller const&) -> engine_controller& = delete;
    auto operator=(engine_controller&&) -> engine_controller& = delete;

    ~engine_controller()
    {
        shared_->owner = nullptr;
        presenter_.set_change_handler(nullptr);
    }

    // The board's position as FEN; empty when no board is open, which stops any analysis.
    void set_position(std::string const& fen) { presenter_.set_position(fen); }

  private:
    struct shared_state
    {
        std::atomic<bool> pending {false};
        // Cleared on the event-loop thread, the only thread that reads it.
        engine_controller* owner {nullptr};
    };

    WorkspaceWindow& window_;
    workspace_service& service_;
    std::function<bool()> is_busy_;
    choose_engine_file choose_file_;
    std::shared_ptr<shared_state> shared_;
    std::shared_ptr<slint::VectorModel<EngineLineRow>> lines_;
    std::shared_ptr<slint::VectorModel<slint::SharedString>> engines_;
    std::vector<std::string> paths_;
    // Problems of this controller's own actions (a bad file, a failed save); the presenter reports the engine's.
    std::string local_error_;
    // Joins its worker thread on destruction, so it is declared (and destroyed) last.
    engine_presenter presenter_;

    static auto shared_text(std::string_view text) -> slint::SharedString { return slint::SharedString {text}; }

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

    static auto is_executable(std::filesystem::path const& path) -> bool
    {
        auto ec = std::error_code {};
        if (!std::filesystem::is_regular_file(path, ec)) {
            return false;
        }
#ifdef _WIN32
        return true;
#else
        auto const perms = std::filesystem::status(path, ec).permissions();
        constexpr auto any_exec =
            std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec | std::filesystem::perms::others_exec;
        return (perms & any_exec) != std::filesystem::perms::none;
#endif
    }

    static auto find_on_path(std::string_view name) -> std::optional<std::string>
    {
        auto const* const raw = std::getenv("PATH");  // NOLINT(concurrency-mt-unsafe)
        if (raw == nullptr) {
            return std::nullopt;
        }
#ifdef _WIN32
        constexpr auto separator = ';';
        auto const file_name = std::string {name} + ".exe";
#else
        constexpr auto separator = ':';
        auto const file_name = std::string {name};
#endif
        auto remaining = std::string_view {raw};
        while (!remaining.empty()) {
            auto const end = remaining.find(separator);
            auto const directory = remaining.substr(0, end);
            if (!directory.empty()) {
                auto const candidate = std::filesystem::path {directory} / file_name;
                if (is_executable(candidate)) {
                    return candidate.string();
                }
            }
            if (end == std::string_view::npos) {
                break;
            }
            remaining.remove_prefix(end + 1);
        }
        return std::nullopt;
    }

    void publish()
    {
        auto const state = presenter_.snapshot();
        auto& panel = window_.global<EngineState>();

        auto lines = std::vector<EngineLineRow> {};
        for (auto const& line : state.lines) {
            if (line.depth > 0) {
                lines.push_back(EngineLineRow {
                    .multipv = line.multipv, .depth = line.depth, .score = shared_text(line.score), .moves = shared_text(line.moves)});
            }
        }
        sync_rows(*lines_, std::move(lines));

        auto names = std::vector<slint::SharedString> {};
        for (auto const& name : state.engine_names) {
            names.push_back(shared_text(name));
        }
        sync_rows(*engines_, std::move(names));

        panel.set_selected_engine(state.selected_engine);
        panel.set_multipv_index(state.multipv - 1);
        panel.set_analyzing(state.analyzing);
        panel.set_status(shared_text(state.status));
        panel.set_summary(shared_text(state.summary));
        panel.set_error_text(shared_text(local_error_.empty() ? state.error_text : local_error_));
    }

    // Applies a new engine list: refuses while the service is busy, shows a failed save without discarding the
    // change (the engines still work for this session), and keeps the list in step with the presenter.
    void change_engines(std::vector<std::string> paths, std::optional<std::size_t> select)
    {
        if (is_busy_()) {
            local_error_ = "Wait until the workspace has finished its current task before changing engines.";
            publish();
            return;
        }
        local_error_.clear();
        if (auto saved = service_.set_engine_paths(paths); !saved) {
            local_error_ = fmt::format("The engine list could not be saved: {}", service_.error_message());
        }
        paths_ = std::move(paths);
        presenter_.set_engines(paths_);
        if (select) {
            presenter_.select_engine(static_cast<int>(*select));
        }
        publish();
    }

    void add_engine()
    {
        auto chosen = choose_file_();
        if (!chosen) {
            return;
        }
        auto const found = std::ranges::find(paths_, *chosen);
        if (found != paths_.end()) {
            local_error_.clear();
            presenter_.select_engine(static_cast<int>(found - paths_.begin()));
            publish();
            return;
        }
        if (!is_executable(std::filesystem::path {*chosen})) {
            local_error_ = fmt::format("{} is not an executable file.", *chosen);
            publish();
            return;
        }
        auto paths = paths_;
        paths.push_back(std::move(*chosen));
        auto const index = paths.size() - 1;
        change_engines(std::move(paths), index);
    }

    void remove_engine()
    {
        auto const selected = presenter_.snapshot().selected_engine;
        if (selected < 0 || static_cast<std::size_t>(selected) >= paths_.size()) {
            return;
        }
        auto paths = paths_;
        paths.erase(paths.begin() + selected);
        change_engines(std::move(paths), std::nullopt);
    }

    void register_callbacks()
    {
        auto& panel = window_.global<EngineState>();
        panel.on_toggle_requested(
            [this]() -> void
            {
                local_error_.clear();
                presenter_.set_analyzing(!presenter_.snapshot().analyzing);
                publish();
            });
        panel.on_engine_selected(
            [this](std::int32_t index) -> void
            {
                local_error_.clear();
                presenter_.select_engine(index);
                publish();
            });
        panel.on_multipv_selected(
            [this](std::int32_t lines) -> void
            {
                local_error_.clear();
                presenter_.set_multipv(lines);
                publish();
            });
        panel.on_add_engine_requested([this]() -> void { add_engine(); });
        panel.on_remove_engine_requested([this]() -> void { remove_engine(); });
    }
};

}  // namespace motif::slint_app
