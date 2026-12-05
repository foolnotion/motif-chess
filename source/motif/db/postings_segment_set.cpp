#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "motif/db/postings_segment_set.hpp"

#include <tl/expected.hpp>

#include "motif/db/error.hpp"
#include "motif/db/position_postings.hpp"
#include "motif/db/types.hpp"

namespace motif::db
{

namespace
{

template<typename Unsigned>
auto checked_add(Unsigned const lhs, Unsigned const rhs, Unsigned& out) noexcept -> bool
{
    if (lhs > std::numeric_limits<Unsigned>::max() - rhs) {
        return false;
    }
    out = static_cast<Unsigned>(lhs + rhs);
    return true;
}

// The same predicate position_postings applies to an after-image. It is repeated here (not shared) because
// the set must decide, before it touches any segment, whether every segment's own apply will succeed.
auto valid_after_image(position_metadata_after_image const& image) noexcept -> bool
{
    return image.id.value != 0U && image.content_revision == 1U && image.result >= -1 && image.result <= 1
        && (!image.retired || (image.result == 0 && !image.white_elo && !image.black_elo));
}

auto add_documents(std::uint64_t& total, position_postings const& reader) noexcept -> bool
{
    return checked_add(total, reader.indexed_game_count(), total) && checked_add(total, reader.retired_game_count(), total);
}

// Folds one segment's live summary of a hash into the running total; false when a count overflows its field.
auto accumulate_summary(std::optional<position_postings_summary>& total, position_postings_summary const& local) noexcept -> bool
{
    if (!total) {
        total = local;
        return true;
    }
    if (!checked_add(total->occurrence_count, local.occurrence_count, total->occurrence_count)
        || !checked_add(total->distinct_game_count, local.distinct_game_count, total->distinct_game_count))
    {
        return false;
    }
    total->min_ply = std::min(total->min_ply, local.min_ply);
    total->max_ply = std::max(total->max_ply, local.max_ply);
    return true;
}

constexpr auto summary_batch_size = std::size_t {4096};
constexpr auto summary_queue_depth = std::size_t {2};

struct summary_item
{
    zobrist_hash hash {};
    position_postings_summary summary;
};

using summary_batch = std::vector<summary_item>;

// A bounded hand-over of one segment's ascending summaries from the thread scanning it to the merging
// thread. position_postings can only push summaries to a callback, so a merge of several segments in hash
// order needs each scan suspended while the others catch up: each runs on its own thread and blocks once
// `summary_queue_depth` batches wait, which bounds the memory of the merge at
// segments * (depth + 2) * batch size items, whatever the number of distinct hashes.
class summary_channel
{
  public:
    // Producer. False once the consumer has cancelled (the batch is then not taken).
    [[nodiscard]] auto push(summary_batch& batch) -> bool
    {
        auto lock = std::unique_lock {mutex_};
        space_.wait(lock, [this]() -> bool { return cancelled_ || queue_.size() < summary_queue_depth; });
        if (cancelled_) {
            return false;
        }
        queue_.push_back(std::move(batch));
        lock.unlock();
        ready_.notify_one();
        return true;
    }

    void finish(std::optional<error> failure)
    {
        {
            auto const lock = std::scoped_lock {mutex_};
            failure_ = std::move(failure);
            done_ = true;
        }
        ready_.notify_one();
    }

    // Consumer. The next batch; nullopt once the producer finished cleanly; the producer's error once the
    // batches it delivered before failing have been taken.
    [[nodiscard]] auto pop() -> result<std::optional<summary_batch>>
    {
        auto lock = std::unique_lock {mutex_};
        ready_.wait(lock, [this]() -> bool { return !queue_.empty() || done_; });
        if (!queue_.empty()) {
            auto batch = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            space_.notify_one();
            return std::optional<summary_batch> {std::move(batch)};
        }
        if (failure_) {
            return tl::unexpected {*failure_};
        }
        return std::optional<summary_batch> {};
    }

    void cancel()
    {
        {
            auto const lock = std::scoped_lock {mutex_};
            cancelled_ = true;
        }
        space_.notify_all();
    }

  private:
    std::mutex mutex_;
    std::condition_variable ready_;
    std::condition_variable space_;
    std::deque<summary_batch> queue_;
    std::optional<error> failure_;
    bool done_ {false};
    bool cancelled_ {false};
};

// Runs on its own thread, so nothing may escape it.
void produce_summaries(position_postings const& reader, summary_channel& channel) noexcept
{
    try {
        auto batch = summary_batch {};
        batch.reserve(summary_batch_size);
        auto cancelled = false;
        auto const scanned = reader.for_each_summary(
            [&](zobrist_hash const hash, position_postings_summary const& summary) -> result<void>
            {
                batch.push_back(summary_item {.hash = hash, .summary = summary});
                if (batch.size() >= summary_batch_size) {
                    if (!channel.push(batch)) {
                        cancelled = true;
                        return tl::unexpected {error_code::io_failure};
                    }
                    batch.clear();
                    batch.reserve(summary_batch_size);
                }
                return {};
            });
        if (!cancelled && scanned && !batch.empty()) {
            cancelled = !channel.push(batch);
        }
        channel.finish(cancelled || scanned ? std::nullopt : std::optional<error> {scanned.error()});
    } catch (...) {
        channel.finish(error {error_code::io_failure, "segment summary scan failed"});
    }
}

struct summary_cursor
{
    summary_batch batch;
    std::size_t index {0};
    bool exhausted {false};

    [[nodiscard]] auto head() const noexcept -> summary_item const& { return batch[index]; }
};

// Ensures the cursor holds a head item or is exhausted.
auto refill(summary_channel& channel, summary_cursor& cursor) -> result<void>
{
    while (!cursor.exhausted && cursor.index >= cursor.batch.size()) {
        auto next = channel.pop();
        if (!next) {
            return tl::unexpected {next.error()};
        }
        if (!*next) {
            cursor.exhausted = true;
            break;
        }
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access) -- the non-empty case was just established by the check above.
        cursor.batch = std::move(**next);
        cursor.index = 0;
    }
    return {};
}

}  // namespace

auto postings_segment_set::create(std::vector<position_postings> readers) -> result<postings_segment_set>
{
    if (readers.empty()) {
        return tl::unexpected {error {error_code::invalid_argument, "a segment set needs at least one segment"}};
    }
    auto set = postings_segment_set {std::vector<segment_entry> {}};
    set.segments_.reserve(readers.size());
    for (auto& reader : readers) {
        if (auto const appended = set.append(std::move(reader)); !appended) {
            return tl::unexpected {appended.error()};
        }
    }
    return set;
}

auto postings_segment_set::create(position_postings&& reader) -> result<postings_segment_set>
{
    auto set = postings_segment_set {std::vector<segment_entry> {}};
    if (auto const appended = set.append(std::move(reader)); !appended) {
        return tl::unexpected {appended.error()};
    }
    return set;
}

// ── Structure ────────────────────────────────────────────────────────────────

// Each rule is a distinct reason to reject a reader.
// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- one flat sequence of independent rejection rules.
auto postings_segment_set::validate_candidate(position_postings const& reader,
                                              std::size_t const erased_first,
                                              std::size_t const erased_count) const
    -> result<std::optional<position_postings::document_bounds>>
{
    if (!reader.is_open()) {
        return tl::unexpected {error {error_code::invalid_argument, "segment reader is not open"}};
    }
    // nullopt: an open reader without documents (a fresh database publishes one empty segment).
    auto const bounds = reader.document_id_bounds();
    auto const erased_end = erased_first + erased_count;

    auto documents = std::uint64_t {0};
    for (std::size_t index = 0; index < segments_.size(); ++index) {
        if ((index < erased_first || index >= erased_end) && !add_documents(documents, *segments_[index].reader)) {
            return tl::unexpected {error {error_code::schema_mismatch, "segment document counts overflow"}};
        }
    }
    if (!add_documents(documents, reader)) {
        return tl::unexpected {error {error_code::schema_mismatch, "segment document counts overflow"}};
    }

    // The document id ranges (retired documents included) of all populated segments are ordered and disjoint,
    // so it is enough to compare against the nearest retained populated segment on each side of the insertion
    // point. An empty segment holds no document and takes no part.
    if (bounds) {
        auto const check_order = [](position_postings::document_bounds const& before,
                                    position_postings::document_bounds const& after) -> result<void>
        {
            if (before.last < after.first) {
                return {};
            }
            if (after.last < before.first) {
                return tl::unexpected {error {error_code::invalid_argument, "segment ids are out of order"}};
            }
            return tl::unexpected {error {error_code::duplicate, "segment ids overlap an existing segment"}};
        };
        for (auto index = erased_first; index-- > 0;) {
            if (auto const& before = segments_[index].bounds; before) {
                if (auto const ordered = check_order(*before, *bounds); !ordered) {
                    return tl::unexpected {ordered.error()};
                }
                break;
            }
        }
        for (auto index = erased_end; index < segments_.size(); ++index) {
            if (auto const& after = segments_[index].bounds; after) {
                if (auto const ordered = check_order(*bounds, *after); !ordered) {
                    return tl::unexpected {ordered.error()};
                }
                break;
            }
        }
    }
    return bounds;
}

auto postings_segment_set::share() const -> postings_segment_set
{
    auto candidate = postings_segment_set {segments_};
    candidate.candidate_ = true;
    return candidate;
}

auto postings_segment_set::with_appended(position_postings&& reader) const -> result<postings_segment_set>
{
    auto candidate = share();
    if (auto const appended = candidate.append(std::move(reader)); !appended) {
        return tl::unexpected {appended.error()};
    }
    return candidate;
}

auto postings_segment_set::with_replaced(std::size_t const first, std::size_t const count, position_postings&& merged) const
    -> result<postings_segment_set>
{
    auto candidate = share();
    if (auto const replaced = candidate.replace(first, count, std::move(merged)); !replaced) {
        return tl::unexpected {replaced.error()};
    }
    return candidate;
}

void postings_segment_set::promote() noexcept
{
    candidate_ = false;
}

auto postings_segment_set::append(position_postings&& reader) -> result<void>
{
    auto bounds = validate_candidate(reader, segments_.size(), 0U);
    if (!bounds) {
        return tl::unexpected {bounds.error()};
    }
    // Reserve first: the reader is moved only once nothing below can throw.
    segments_.reserve(segments_.size() + 1U);
    auto owned = std::make_shared<position_postings>(std::move(reader));  // may throw, before `reader` is moved from
    segments_.push_back(segment_entry {.reader = std::move(owned), .bounds = *bounds});
    return {};
}

auto postings_segment_set::replace(std::size_t const first, std::size_t const count, position_postings&& merged) -> result<void>
{
    if (count == 0U || first > segments_.size() || count > segments_.size() - first) {
        return tl::unexpected {error {error_code::invalid_argument, "segment range to replace is empty or out of bounds"}};
    }
    auto bounds = validate_candidate(merged, first, count);
    if (!bounds) {
        return tl::unexpected {bounds.error()};
    }
    auto next = std::vector<segment_entry> {};
    next.reserve(segments_.size() - count + 1U);
    auto owned = std::make_shared<position_postings>(std::move(merged));  // the last steps that can throw
    auto const first_it = segments_.begin() + static_cast<std::ptrdiff_t>(first);
    auto const last_it = first_it + static_cast<std::ptrdiff_t>(count);
    std::ranges::move(segments_.begin(), first_it, std::back_inserter(next));
    next.push_back(segment_entry {.reader = std::move(owned), .bounds = *bounds});
    std::ranges::move(last_it, segments_.end(), std::back_inserter(next));
    segments_ = std::move(next);
    return {};
}

// ── Queries ──────────────────────────────────────────────────────────────────

// Each segment's summary() is its exact live count, so a page is cut by skipping whole segments. A segment
// that contributes nothing to the page is still decoded through a one-row window: its posting block is
// validated exactly as a single reader validates the block of every query, and its decoded row count must
// agree with the count the page was cut by.
template<typename Item, typename LiveCount, typename Fetch>
// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- one pass over the segments with skip, window and validation branches.
auto postings_segment_set::page_over_segments(
    zobrist_hash const hash,
    std::size_t const limit,  // NOLINT(bugprone-easily-swappable-parameters) -- matches occurrences(limit, offset).
    std::size_t const offset,
    LiveCount live_count,
    Fetch fetch) const -> result<std::vector<Item>>
{
    if (segments_.empty()) {
        return tl::unexpected {error_code::invalid_argument};
    }
    auto page = std::vector<Item> {};
    auto skip = static_cast<std::uint64_t>(offset);
    for (auto const& entry : segments_) {
        auto const live = entry.reader->summary(hash);
        if (!live) {
            return tl::unexpected {live.error()};
        }
        if (!*live) {
            continue;
        }
        auto const count = static_cast<std::uint64_t>(live_count(**live));
        auto const full = limit != 0U && page.size() >= limit;
        if (full || skip >= count) {
            auto const probe = fetch(*entry.reader, std::size_t {1}, std::size_t {0});
            if (!probe) {
                return tl::unexpected {probe.error()};
            }
            if (probe->size() != 1U) {
                return tl::unexpected {error_code::schema_mismatch};
            }
            if (!full) {
                skip -= count;
            }
            continue;
        }
        auto const want = limit == 0U ? std::size_t {0} : limit - page.size();
        auto const available = count - skip;
        auto const expected = limit == 0U ? available : std::min(static_cast<std::uint64_t>(want), available);
        auto local = fetch(*entry.reader, want, static_cast<std::size_t>(skip));
        if (!local) {
            return tl::unexpected {local.error()};
        }
        if (local->size() != expected) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        page.insert(page.end(), std::make_move_iterator(local->begin()), std::make_move_iterator(local->end()));
        skip = 0;
    }
    return page;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- public pagination order matches position_postings::occurrences(limit, offset).
auto postings_segment_set::occurrences(zobrist_hash const hash, std::size_t const limit, std::size_t const offset) const
    -> result<std::vector<position_match>>
{
    return page_over_segments<position_match>(
        hash,
        limit,
        offset,
        [](position_postings_summary const& live) -> std::uint64_t { return live.occurrence_count; },
        [hash](position_postings const& reader, std::size_t const window_limit, std::size_t const window_offset)
            -> result<std::vector<position_match>> { return reader.occurrences(hash, window_limit, window_offset); });
}

auto postings_segment_set::distinct_game_ids(zobrist_hash const hash) const -> result<std::vector<game_id>>
{
    return distinct_game_ids(hash, 0U, 0U);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- public pagination order matches position_postings::distinct_game_ids(limit,
// offset).
auto postings_segment_set::distinct_game_ids(zobrist_hash const hash, std::size_t const limit, std::size_t const offset) const
    -> result<std::vector<game_id>>
{
    return page_over_segments<game_id>(
        hash,
        limit,
        offset,
        [](position_postings_summary const& live) -> std::uint64_t { return live.distinct_game_count; },
        [hash](position_postings const& reader, std::size_t const window_limit, std::size_t const window_offset)
            -> result<std::vector<game_id>> { return reader.distinct_game_ids(hash, window_limit, window_offset); });
}

auto postings_segment_set::first_occurrences(zobrist_hash const hash, std::span<game_id const> const requested_game_ids) const
    -> result<std::vector<position_match>>
{
    if (segments_.empty()) {
        return tl::unexpected {error_code::invalid_argument};
    }
    auto matches = std::vector<position_match> {};
    // Every segment sees the whole request: a segment simply does not reach the ids that are not its own,
    // and each one validates its block as a single reader does. Segments are ordered by live id, so
    // concatenating their canonical-order answers keeps canonical order.
    for (auto const& entry : segments_) {
        auto local = entry.reader->first_occurrences(hash, requested_game_ids);
        if (!local) {
            return tl::unexpected {local.error()};
        }
        matches.insert(matches.end(), local->begin(), local->end());
    }
    return matches;
}

auto postings_segment_set::summary(zobrist_hash const hash) const -> result<std::optional<position_postings_summary>>
{
    if (segments_.empty()) {
        return tl::unexpected {error_code::invalid_argument};
    }
    auto total = std::optional<position_postings_summary> {};
    for (auto const& entry : segments_) {
        auto const local = entry.reader->summary(hash);
        if (!local) {
            return tl::unexpected {local.error()};
        }
        if (*local && !accumulate_summary(total, **local)) {
            return tl::unexpected {error {error_code::schema_mismatch, "position summary counts overflow"}};
        }
    }
    return total;
}

// Streams every hash with a live game in any segment, ascending, with the summed live summary. One segment is
// streamed directly. Several are merged: each is scanned on its own thread (see summary_channel), so memory
// stays bounded regardless of the number of hashes. The visitor runs on the calling thread; an error from it
// or from any segment cancels the other scans and is returned.
// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- one merge loop: refill, pick the smallest hash, sum, visit.
auto postings_segment_set::for_each_summary(
    std::function<result<void>(zobrist_hash, position_postings_summary const&)> const& visitor) const -> result<void>
{
    if (segments_.empty()) {
        return tl::unexpected {error_code::invalid_argument};
    }
    if (segments_.size() == 1U) {
        return segments_.front().reader->for_each_summary(visitor);
    }
    auto channels = std::vector<summary_channel>(segments_.size());
    auto cursors = std::vector<summary_cursor>(segments_.size());
    auto threads = std::vector<std::jthread> {};
    threads.reserve(segments_.size());

    // Declared after the threads so it runs first on every exit: producers blocked on a full channel are
    // released before their threads are joined.
    struct canceller
    {
        std::vector<summary_channel>& channels;

        explicit canceller(std::vector<summary_channel>& owned) noexcept
            : channels(owned)
        {
        }

        canceller(canceller const&) = delete;
        auto operator=(canceller const&) -> canceller& = delete;
        canceller(canceller&&) = delete;
        auto operator=(canceller&&) -> canceller& = delete;

        ~canceller()
        {
            for (auto& channel : channels) {
                channel.cancel();
            }
        }
    };

    auto const guard = canceller {channels};
    for (std::size_t index = 0; index < segments_.size(); ++index) {
        threads.emplace_back([&reader = *segments_[index].reader, &channel = channels[index]]() -> void
                             { produce_summaries(reader, channel); });
    }
    for (;;) {
        auto smallest = std::optional<zobrist_hash> {};
        for (std::size_t index = 0; index < cursors.size(); ++index) {
            if (auto const filled = refill(channels[index], cursors[index]); !filled) {
                return tl::unexpected {filled.error()};
            }
            if (!cursors[index].exhausted && (!smallest || cursors[index].head().hash < *smallest)) {
                smallest = cursors[index].head().hash;
            }
        }
        if (!smallest) {
            return {};
        }
        auto total = std::optional<position_postings_summary> {};
        for (auto& cursor : cursors) {
            if (cursor.exhausted || cursor.head().hash != *smallest) {
                continue;
            }
            if (!accumulate_summary(total, cursor.head().summary)) {
                return tl::unexpected {error {error_code::schema_mismatch, "position summary counts overflow"}};
            }
            ++cursor.index;
        }
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access) -- `smallest` is set only when some cursor matched, which fills `total`.
        if (auto const visited = visitor(*smallest, *total); !visited) {
            return tl::unexpected {visited.error()};
        }
    }
}

auto postings_segment_set::edge_extrema(position_edge_scan const& scan) const -> result<std::optional<position_edge_extrema>>
{
    if (segments_.empty()) {
        return tl::unexpected {error_code::invalid_argument};
    }
    auto combined = std::optional<position_edge_extrema> {};
    // Every segment runs the scan (and validates both of its blocks to the end) even after an earlier one
    // settled it, as one reader validates its blocks whatever the join found.
    for (auto const& entry : segments_) {
        auto const local = entry.reader->edge_extrema(scan);
        if (!local) {
            return tl::unexpected {local.error()};
        }
        if (!*local) {
            continue;
        }
        if (!combined) {
            combined = **local;
            continue;
        }
        if (scan.want_min_ply) {
            combined->min_root_ply = std::min(combined->min_root_ply, (*local)->min_root_ply);
        }
        if (scan.want_sample_min) {
            combined->sample_min = std::min(combined->sample_min, (*local)->sample_min);
        }
        if (scan.want_sample_max) {
            combined->sample_max = std::max(combined->sample_max, (*local)->sample_max);
        }
    }
    return combined;
}

// Every segment's live count is bounded by the 32-bit id space of its own disjoint ids, and the document
// total was checked against 64-bit overflow when the segment was added; retirement only moves a document from
// one count to the other, so these sums cannot overflow.
auto postings_segment_set::indexed_game_count() const noexcept -> std::uint64_t
{
    auto total = std::uint64_t {0};
    for (auto const& entry : segments_) {
        total += entry.reader->indexed_game_count();
    }
    return total;
}

auto postings_segment_set::retired_game_count() const noexcept -> std::uint64_t
{
    auto total = std::uint64_t {0};
    for (auto const& entry : segments_) {
        total += entry.reader->retired_game_count();
    }
    return total;
}

// ── Metadata overlay ─────────────────────────────────────────────────────────

auto postings_segment_set::locate(game_id const game) const -> std::optional<owner>
{
    // The id ranges of the populated segments are disjoint: at most one segment can hold the document. (The
    // segment count is bounded by compaction, so a scan is cheaper than keeping a second index in step.)
    for (std::size_t index = 0; index < segments_.size(); ++index) {
        auto const& bounds = segments_[index].bounds;
        if (!bounds || game < bounds->first || bounds->last < game) {
            continue;
        }
        auto const& reader = *segments_[index].reader;
        if (!reader.has_document(game)) {
            return std::nullopt;
        }
        return owner {.segment = index, .retired = !reader.metadata_for(game).has_value()};
    }
    return std::nullopt;
}

auto postings_segment_set::apply_metadata_overlay(std::span<position_metadata_after_image const> const sorted_records) -> result<void>
{
    if (segments_.empty()) {
        return tl::unexpected {error_code::invalid_argument};
    }
    if (candidate_) {
        return tl::unexpected {error {error_code::invalid_argument, "a candidate set shares its readers and takes no metadata edits"}};
    }
    // Validate everything first, with the checks each segment's own apply makes, so that no segment can fail
    // once the first is touched: an invalid chain leaves every segment untouched.
    auto routed = std::vector<std::vector<position_metadata_after_image>>(segments_.size());
    auto previous = std::optional<game_id> {};
    for (auto const& image : sorted_records) {
        if (!valid_after_image(image) || (previous && !(*previous < image.id))) {
            return tl::unexpected {error {error_code::io_failure, "metadata after-image is invalid or out of order"}};
        }
        previous = image.id;
        auto const holder = locate(image.id);
        if (!holder) {
            return tl::unexpected {error {error_code::io_failure, "metadata after-image names an unknown document"}};
        }
        if (holder->retired && !image.retired) {
            return tl::unexpected {error {error_code::io_failure, "metadata after-image resurrects a retired document"}};
        }
        routed[holder->segment].push_back(image);  // ascending ids stay ascending per segment
    }
    for (std::size_t index = 0; index < segments_.size(); ++index) {
        if (routed[index].empty()) {
            continue;
        }
        if (auto const applied = segments_[index].reader->apply_metadata_overlay(routed[index]); !applied) {
            return tl::unexpected {applied.error()};
        }
    }
    return {};
}

auto postings_segment_set::prepare_metadata_update(position_metadata_after_image const& image) const -> result<postings_segment_slot>
{
    if (segments_.empty()) {
        return tl::unexpected {error_code::invalid_argument};
    }
    if (candidate_) {
        return tl::unexpected {error {error_code::invalid_argument, "a candidate set shares its readers and takes no metadata edits"}};
    }
    if (auto const holder = locate(image.id); holder) {
        auto prepared = segments_[holder->segment].reader->prepare_metadata_update(image);
        if (!prepared) {
            return tl::unexpected {prepared.error()};
        }
        return postings_segment_slot {.segment = holder->segment, .slot = *prepared};
    }
    // No segment holds the document. A reader reports an invalid image before an unknown id, so ask one of
    // them first to keep the error identical to the single-reader case.
    if (auto const refused = segments_.front().reader->prepare_metadata_update(image); !refused) {
        return tl::unexpected {refused.error()};
    }
    return tl::unexpected {error {error_code::not_found, "metadata after-image names an unknown document"}};
}

void postings_segment_set::install_metadata_update(postings_segment_slot const& slot) noexcept
{
    segments_[slot.segment].reader->install_metadata_update(slot.slot);
}

auto postings_segment_set::metadata_for(game_id const game) const -> std::optional<position_metadata_after_image>
{
    if (auto const holder = locate(game); holder && !holder->retired) {
        return segments_[holder->segment].reader->metadata_for(game);
    }
    return std::nullopt;
}

void postings_segment_set::for_each_metadata(std::function<void(position_metadata_after_image const&)> const& visitor) const
{
    for (auto const& entry : segments_) {
        entry.reader->for_each_metadata(visitor);
    }
}

}  // namespace motif::db
