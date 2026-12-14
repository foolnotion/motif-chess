#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "motif/engine/engine_manager.hpp"

namespace motif::slint_app
{

// One principal variation of the running analysis. Scores are from White's point of view.
struct engine_line
{
    int multipv {};
    int depth {};
    std::string score;  // "+0.35", "-1.20", "#3" (White mates in 3), "#-2" (Black mates in 2)
    std::string moves;  // "1. e4 e5 2. Nf3" or "12... Nc6 13. Bb5"
};

struct engine_state
{
    // Display names of the configured engines; selected_engine indexes them, -1 when there are none.
    std::vector<std::string> engine_names;
    int selected_engine {-1};
    int multipv {1};
    // True from the moment the user starts analysis until they stop it or it fails; the engine follows the board
    // while it is set.
    bool analyzing {false};
    std::string status;
    // "depth 24 · 1.5 Mn/s · 12.3M nodes" for the best line; empty until the engine reports.
    std::string summary;
    std::string error_text;
    std::vector<engine_line> lines;
};

// Toolkit-neutral controller for continuous engine analysis of the board's position. It owns a UCI engine process per
// analysis session and drives it from a private worker thread, so none of the methods below block on the engine.
// Every method may be called from any thread. The change handler runs on engine or worker threads and must only
// schedule a refresh; read the new state with snapshot().
class engine_presenter
{
  public:
    static constexpr int max_multipv {5};

    using change_handler = std::function<void()>;

    engine_presenter();
    ~engine_presenter();
    engine_presenter(engine_presenter const&) = delete;
    auto operator=(engine_presenter const&) -> engine_presenter& = delete;
    engine_presenter(engine_presenter&&) = delete;
    auto operator=(engine_presenter&&) -> engine_presenter& = delete;

    void set_change_handler(change_handler handler);

    // Replaces the configured engines by executable path. The selection stays on the same path when it is still
    // listed, otherwise moves to the first engine; analysis restarts if the engine it runs on changed.
    void set_engines(std::vector<std::string> const& paths);
    void select_engine(int index);
    void set_multipv(int lines);
    void set_analyzing(bool analyzing);

    // The position to analyze, as FEN. An empty FEN means there is no board: analysis stops and does not resume until
    // asked to. Lines of the previous position are dropped at once.
    void set_position(std::string const& fen);

    [[nodiscard]] auto snapshot() const -> engine_state;

  private:
    struct wanted
    {
        bool analyzing {false};
        std::string fen;
        std::string engine;
        int multipv {1};
    };

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    engine_state state_;
    std::vector<std::string> engine_paths_;
    wanted wanted_;
    // The position the running session analyzes; scores and move numbers are interpreted against it.
    std::string session_fen_;
    // Bumped by every request that makes the running session obsolete. Callbacks of an older session see a different
    // token and drop their data.
    std::uint64_t token_ {0};
    std::uint64_t applied_token_ {0};
    bool stopping_ {false};
    change_handler on_change_;
    motif::engine::engine_manager manager_;
    // Last: it must start after, and join before, everything above.
    std::thread worker_;

    void run();
    void invalidate_locked();
    void notify(std::unique_lock<std::mutex>& lock);
    void apply_info(std::uint64_t token, motif::engine::info_event const& event);
    void apply_complete(std::uint64_t token, motif::engine::complete_event const& event);
    void apply_error(std::uint64_t token, motif::engine::error_event const& event);
    void publish_status(std::uint64_t token, std::string status, std::string error_text, bool still_analyzing);
};

// Display name for an engine executable: its file name.
[[nodiscard]] auto engine_display_name(std::string const& path) -> std::string;

// "+0.35" / "-1.20" / "#3" / "#-2" from White's point of view, given the engine's score for the side to move.
[[nodiscard]] auto format_engine_score(motif::engine::score_value const& score, bool white_to_move) -> std::string;

// Numbers a variation starting at `fen`: "1. e4 e5 2. Nf3" or, when Black moves first, "12... Nc6 13. Bb5".
[[nodiscard]] auto format_engine_variation(std::string const& fen, std::vector<std::string> const& moves) -> std::string;

}  // namespace motif::slint_app
