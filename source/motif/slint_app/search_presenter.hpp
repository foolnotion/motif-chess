#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <tl/expected.hpp>

#include "motif/db/database_manager.hpp"
#include "motif/db/types.hpp"
#include "motif/db/work_progress.hpp"
#include "motif/search/opening_stats.hpp"
#include "motif/slint_app/error.hpp"

namespace motif::slint_app
{

struct search_error
{
    error_code code;
    std::string message;
};

template<typename T>
using search_result = tl::expected<T, search_error>;

// One matching-game row: find_games() metadata joined with the ply at which
// that game reached the queried position. motif::db::game_list_entry has no
// ply field, so this pairs it with the value looked up separately from
// query_position_matches().
struct search_match
{
    motif::db::game_list_entry game;
    std::uint16_t ply {};
};

// What the person sees while a query runs. label names the current step in
// plain words and is empty when nothing is running. fraction is that step's
// own share done, items processed out of items the step will process, in
// [0, 1]; it restarts at zero when the next counted step begins. It is empty
// when the step cannot say how much work it has, in which case the UI shows
// an indeterminate indicator. It is never an estimate of the whole query.
struct search_progress_view
{
    std::optional<double> fraction;
    std::string label;
};

// Reports the backend's work counters for the current step only. The
// counters are items actually processed (games read, occurrences replayed,
// continuations counted), so the ratio never advances with time.
[[nodiscard]] auto describe_search_progress(motif::db::work_snapshot const& snapshot) -> search_progress_view;

struct search_query
{
    std::uint64_t generation {};
    motif::db::zobrist_hash hash {};
    motif::db::search_filter filter;
    // Written by the worker running execute_query() and sampled by the UI
    // thread through search_presenter::progress(). search() creates it; a
    // query built by hand may leave it empty and simply reports no progress.
    std::shared_ptr<motif::db::work_progress> progress;
};

struct search_page
{
    std::uint64_t generation {};
    motif::db::zobrist_hash hash {};
    std::vector<search_match> matches;
    std::int64_t total_matches {};
    motif::search::opening_stats::stats continuations;
    motif::db::search_filter filter;
    // database_manager::data_revision() read in the same generation scope as
    // the data above; a cached page is reusable only while it is unchanged.
    std::uint64_t data_revision {};
};

// Toolkit-neutral position-search/opening-explorer state. Mirrors
// game_browser_state's generation/error shape (this presenter issues async
// queries), not board_state's synchronous shape. Deliberately has no
// player/result filter fields of its own -- it always renders whatever
// filter accompanied the most recently applied query, reusing the browser's
// filter model rather than building a second one.
struct search_state
{
    motif::db::zobrist_hash current_hash {};
    std::vector<search_match> matches;
    std::int64_t total_matches {0};
    std::size_t page_index {0};
    bool has_previous_page {false};
    bool has_next_page {false};
    std::vector<motif::search::opening_stats::continuation> continuations;
    std::int64_t total_games {0};
    motif::db::search_filter active_filter;
    // Filter of the in-flight query; becomes active_filter when it completes.
    motif::db::search_filter pending_filter;
    bool searching {false};
    bool auto_search {true};
    std::string error_text;
    std::uint64_t query_generation {0};
};

class search_presenter
{
  public:
    explicit search_presenter(motif::db::database_manager& database);

    // Async query pipeline: search() runs on the caller's thread and is
    // cheap; execute_query() performs the (potentially blocking) database
    // reads and should run off the UI event loop; apply_query()/
    // apply_query_error() must run back on the UI thread and are guarded by
    // generation so a stale completion can never replace newer state.
    //
    // search() returns std::nullopt when the request was served
    // synchronously from the starting-position cache (see below): state()
    // already reflects the result and there is nothing to dispatch.
    auto search(motif::db::zobrist_hash hash, motif::db::search_filter filter) -> search_result<std::optional<search_query>>;
    [[nodiscard]] auto execute_query(search_query const& query) const -> search_result<search_page>;
    auto apply_query(search_page page) -> search_result<bool>;
    auto apply_query_error(std::uint64_t generation, search_error query_error) -> search_result<bool>;

    // Progress of the query most recently returned by search(), sampled
    // without locking; safe to call on the UI thread while the worker runs.
    // Empty (no fraction, empty label) when no query is in flight.
    [[nodiscard]] auto progress() const -> search_progress_view;

    void set_auto_search(bool enabled) noexcept;
    void dismiss_error() noexcept;

    // The starting position is the single heaviest, most common query (every
    // game is indexed at ply 0, so it decodes the whole posting block) and
    // is re-issued every time board navigation returns to ply 0. Its result
    // is cached after the first real fetch and served synchronously from
    // then on, but only while it is provably current: the manager's
    // data_revision() (which covers every canonical change, metadata and
    // provenance included) must be unchanged and derived_index_status() must
    // still report usable postings. Anything else falls through to a real
    // query. invalidate_starting_position_cache() remains for callers that
    // want to drop it explicitly.
    void invalidate_starting_position_cache() noexcept;

    [[nodiscard]] auto state() const noexcept -> search_state const&;

  private:
    motif::db::database_manager* database_;
    search_state state_;
    motif::db::zobrist_hash starting_position_hash_;
    std::optional<search_page> starting_position_cache_;
    std::shared_ptr<motif::db::work_progress> active_progress_;

    // True only while the cached starting-position page still describes the
    // database: unchanged data_revision() and usable postings coverage.
    [[nodiscard]] auto starting_position_cache_is_current() const -> bool;

    static auto from_database_error(motif::db::error const& database_error) -> search_error;
    static auto from_search_error(motif::search::error const& search_error_value) -> search_error;
};

}  // namespace motif::slint_app
