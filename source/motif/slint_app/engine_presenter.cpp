#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "motif/slint_app/engine_presenter.hpp"

#include <fmt/format.h>

#include "motif/engine/engine_manager.hpp"
#include "motif/engine/error.hpp"

namespace motif::slint_app
{

namespace
{

constexpr auto kilo = 1000.0;
constexpr auto mega = 1000000.0;
constexpr auto giga = 1000000000.0;
constexpr auto centipawns_per_pawn = 100.0;

struct fen_turn
{
    bool white_to_move {true};
    int move_number {1};
};

auto parse_turn(std::string_view fen) -> fen_turn
{
    auto turn = fen_turn {};
    auto fields = std::vector<std::string_view> {};
    while (!fen.empty()) {
        auto const end = fen.find(' ');
        fields.push_back(fen.substr(0, end));
        if (end == std::string_view::npos) {
            break;
        }
        fen.remove_prefix(end + 1);
    }
    constexpr auto side_field = 1U;
    constexpr auto move_number_field = 5U;
    if (fields.size() > side_field) {
        turn.white_to_move = fields[side_field] != "b";
    }
    if (fields.size() > move_number_field) {
        auto number = 0;
        for (auto const digit : fields[move_number_field]) {
            if (digit < '0' || digit > '9') {
                number = 0;
                break;
            }
            number = number * 10 + (digit - '0');
        }
        turn.move_number = std::max(number, 1);
    }
    return turn;
}

auto format_count(double value) -> std::string
{
    if (value < kilo) {
        return fmt::format("{:.0f}", value);
    }
    if (value < mega) {
        return fmt::format("{:.1f}k", value / kilo);
    }
    if (value < giga) {
        return fmt::format("{:.1f}M", value / mega);
    }
    return fmt::format("{:.2f}G", value / giga);
}

auto describe_start_failure(motif::engine::error const& failure, std::string const& engine) -> std::string
{
    using motif::engine::error_code;
    auto const name = engine_display_name(engine);
    switch (failure.code) {
        case error_code::engine_not_configured:
            return "No engine is configured.";
        case error_code::engine_start_failed:
            return fmt::format("Could not start {}. Check that the file is an executable UCI engine.", name);
        case error_code::invalid_analysis_params:
        case error_code::analysis_not_found:
        case error_code::analysis_already_terminal:
        case error_code::engine_stop_failed:
            return fmt::format("Analysis with {} could not be started.", name);
    }
    return fmt::format("Analysis with {} could not be started.", name);
}

}  // namespace

auto engine_display_name(std::string const& path) -> std::string
{
    auto name = std::filesystem::path {path}.filename().string();
    return name.empty() ? path : name;
}

auto format_engine_score(motif::engine::score_value const& score, bool const white_to_move) -> std::string
{
    auto const sign = white_to_move ? 1 : -1;
    if (score.type == "mate") {
        return fmt::format("#{}", sign * score.value);
    }
    auto const pawns = static_cast<double>(sign * score.value) / centipawns_per_pawn;
    if (score.value == 0) {
        return "0.00";
    }
    return fmt::format("{:+.2f}", pawns);
}

auto format_engine_variation(std::string const& fen, std::vector<std::string> const& moves) -> std::string
{
    auto const turn = parse_turn(fen);
    auto white = turn.white_to_move;
    auto number = turn.move_number;
    auto first = true;
    auto text = std::string {};
    for (auto const& move : moves) {
        if (!text.empty()) {
            text += ' ';
        }
        if (white) {
            text += fmt::format("{}. ", number);
        } else if (first) {
            text += fmt::format("{}... ", number);
        }
        text += move;
        if (!white) {
            ++number;
        }
        white = !white;
        first = false;
    }
    return text;
}

engine_presenter::engine_presenter()
{
    state_.status = "No engine configured. Add a UCI engine to analyze.";
    worker_ = std::thread {[this]() -> void { run(); }};
}

engine_presenter::~engine_presenter()
{
    {
        std::scoped_lock const lock {mutex_};
        stopping_ = true;
        on_change_ = nullptr;
    }
    wake_.notify_one();
    worker_.join();
}

void engine_presenter::set_change_handler(change_handler handler)
{
    std::scoped_lock const lock {mutex_};
    on_change_ = std::move(handler);
}

void engine_presenter::invalidate_locked()
{
    ++token_;
    state_.lines.clear();
    state_.summary.clear();
    state_.error_text.clear();
    wake_.notify_one();
}

void engine_presenter::notify(std::unique_lock<std::mutex>& lock)
{
    auto handler = on_change_;
    lock.unlock();
    if (handler) {
        handler();
    }
}

void engine_presenter::set_engines(std::vector<std::string> const& paths)
{
    auto unique_paths = std::vector<std::string> {};
    for (auto const& path : paths) {
        if (!path.empty() && std::ranges::find(unique_paths, path) == unique_paths.end()) {
            unique_paths.push_back(path);
        }
    }
    for (auto const& path : unique_paths) {
        // The path is the manager's key, so the same executable is never registered twice.
        static_cast<void>(manager_.configure_engine(motif::engine::engine_config {.name = path, .path = path}));
    }

    auto lock = std::unique_lock {mutex_};
    auto const previous = state_.selected_engine >= 0 ? engine_paths_[static_cast<std::size_t>(state_.selected_engine)] : std::string {};
    engine_paths_ = std::move(unique_paths);
    state_.engine_names.clear();
    for (auto const& path : engine_paths_) {
        auto name = engine_display_name(path);
        auto const clashes =
            std::ranges::count_if(engine_paths_, [&name](std::string const& other) -> bool { return engine_display_name(other) == name; });
        state_.engine_names.push_back(clashes > 1 ? path : std::move(name));
    }
    auto const found = std::ranges::find(engine_paths_, previous);
    state_.selected_engine =
        engine_paths_.empty() ? -1 : (found == engine_paths_.end() ? 0 : static_cast<int>(found - engine_paths_.begin()));
    auto const engine = state_.selected_engine < 0 ? std::string {} : engine_paths_[static_cast<std::size_t>(state_.selected_engine)];
    if (engine != wanted_.engine) {
        wanted_.engine = engine;
        wanted_.analyzing = wanted_.analyzing && !engine.empty();
        state_.analyzing = wanted_.analyzing;
        state_.status =
            engine.empty() ? "No engine configured. Add a UCI engine to analyze." : (wanted_.analyzing ? "Starting…" : "Stopped");
        invalidate_locked();
    }
    notify(lock);
}

void engine_presenter::select_engine(int const index)
{
    auto lock = std::unique_lock {mutex_};
    if (index < 0 || static_cast<std::size_t>(index) >= engine_paths_.size() || index == state_.selected_engine) {
        return;
    }
    state_.selected_engine = index;
    wanted_.engine = engine_paths_[static_cast<std::size_t>(index)];
    state_.status = wanted_.analyzing ? "Starting…" : "Stopped";
    invalidate_locked();
    notify(lock);
}

void engine_presenter::set_multipv(int const lines)
{
    auto lock = std::unique_lock {mutex_};
    auto const clamped = std::clamp(lines, 1, max_multipv);
    if (clamped == wanted_.multipv) {
        return;
    }
    wanted_.multipv = clamped;
    state_.multipv = clamped;
    if (wanted_.analyzing) {
        state_.status = "Starting…";
    }
    invalidate_locked();
    notify(lock);
}

void engine_presenter::set_analyzing(bool const analyzing)
{
    auto lock = std::unique_lock {mutex_};
    if (analyzing == wanted_.analyzing) {
        return;
    }
    if (analyzing && wanted_.engine.empty()) {
        state_.error_text = "Add a UCI engine before starting analysis.";
        notify(lock);
        return;
    }
    if (analyzing && wanted_.fen.empty()) {
        state_.error_text = "There is no position to analyze.";
        notify(lock);
        return;
    }
    wanted_.analyzing = analyzing;
    state_.analyzing = analyzing;
    state_.status = analyzing ? "Starting…" : "Stopped";
    invalidate_locked();
    notify(lock);
}

void engine_presenter::set_position(std::string const& fen)
{
    auto lock = std::unique_lock {mutex_};
    if (fen == wanted_.fen) {
        return;
    }
    wanted_.fen = fen;
    if (fen.empty() && wanted_.analyzing) {
        wanted_.analyzing = false;
        state_.analyzing = false;
        state_.status = "Stopped";
    }
    invalidate_locked();
    notify(lock);
}

auto engine_presenter::snapshot() const -> engine_state
{
    std::scoped_lock const lock {mutex_};
    return state_;
}

void engine_presenter::publish_status(std::uint64_t const token, std::string status, std::string error_text, bool const still_analyzing)
{
    auto lock = std::unique_lock {mutex_};
    if (token != token_) {
        return;
    }
    state_.status = std::move(status);
    state_.error_text = std::move(error_text);
    if (!still_analyzing) {
        wanted_.analyzing = false;
        state_.analyzing = false;
    }
    notify(lock);
}

void engine_presenter::apply_info(std::uint64_t const token, motif::engine::info_event const& event)
{
    // Progress lines without a variation (current move, hash usage, free text) carry nothing to show.
    if (event.pv_uci.empty() || event.score.type.empty() || event.depth < 1) {
        return;
    }
    auto lock = std::unique_lock {mutex_};
    if (token != token_) {
        return;
    }
    auto const slot = static_cast<std::size_t>(std::clamp(event.multipv, 1, max_multipv)) - 1;
    if (slot >= static_cast<std::size_t>(wanted_.multipv)) {
        return;
    }
    if (state_.lines.size() <= slot) {
        state_.lines.resize(slot + 1);
    }
    auto& line = state_.lines[slot];
    // Replayed history can arrive after a live event; never let an older depth replace a newer one.
    if (line.depth > event.depth) {
        return;
    }
    auto const turn = parse_turn(session_fen_);
    line.multipv = static_cast<int>(slot) + 1;
    line.depth = event.depth;
    line.score = format_engine_score(event.score, turn.white_to_move);
    line.moves = format_engine_variation(session_fen_, event.pv_san ? *event.pv_san : event.pv_uci);
    state_.status = "Analyzing";
    if (slot == 0) {
        auto summary = event.seldepth ? fmt::format("depth {}/{}", event.depth, *event.seldepth) : fmt::format("depth {}", event.depth);
        if (event.nps) {
            summary += fmt::format(" · {} nps", format_count(static_cast<double>(*event.nps)));
        }
        if (event.nodes) {
            summary += fmt::format(" · {} nodes", format_count(static_cast<double>(*event.nodes)));
        }
        state_.summary = std::move(summary);
    }
    notify(lock);
}

void engine_presenter::apply_complete(std::uint64_t const token, motif::engine::complete_event const& event)
{
    // An infinite search only ends by itself when the side to move has no legal move.
    auto const no_move = event.best_move_uci == "(none)" || event.best_move_uci == "0000";
    publish_status(token, no_move ? "No legal moves in this position" : "Stopped", {}, false);
}

void engine_presenter::apply_error(std::uint64_t const token, motif::engine::error_event const& event)
{
    publish_status(token, "Stopped", event.message, false);
}

void engine_presenter::run()
{
    auto active_id = std::string {};
    auto lock = std::unique_lock {mutex_};
    for (;;) {
        wake_.wait(lock, [this]() -> bool { return stopping_ || token_ != applied_token_; });
        if (stopping_) {
            break;
        }
        applied_token_ = token_;
        auto const token = token_;
        auto const want = wanted_;
        session_fen_ = want.fen;
        lock.unlock();

        // The previous session is already obsolete (its token is stale), so release it without holding the lock: its
        // reader thread may be waiting on that lock inside a callback.
        if (!active_id.empty()) {
            static_cast<void>(manager_.release_analysis(active_id));
            active_id.clear();
        }
        if (want.analyzing) {
            auto started = manager_.start_analysis(motif::engine::analysis_params {.fen = want.fen,
                                                                                   .engine = want.engine,
                                                                                   .multipv = want.multipv,
                                                                                   .depth = std::nullopt,
                                                                                   .movetime_ms = std::nullopt,
                                                                                   .infinite = true});
            if (!started) {
                publish_status(token, "Stopped", describe_start_failure(started.error(), want.engine), false);
            } else {
                active_id = std::move(*started);
                publish_status(token, "Analyzing…", {}, true);
                static_cast<void>(manager_.subscribe(
                    active_id,
                    [this, token](motif::engine::info_event const& event) -> void { apply_info(token, event); },
                    [this, token](motif::engine::complete_event const& event) -> void { apply_complete(token, event); },
                    [this, token](motif::engine::error_event const& event) -> void { apply_error(token, event); }));
            }
        }
        lock.lock();
    }
    lock.unlock();
    if (!active_id.empty()) {
        static_cast<void>(manager_.release_analysis(active_id));
    }
}

}  // namespace motif::slint_app
