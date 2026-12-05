#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "motif/db/error.hpp"
#include "motif/db/position_postings.hpp"
#include "motif/db/types.hpp"

namespace motif::db
{

// A verified metadata slot of one segment of a postings_segment_set. position_metadata_slot::index
// addresses a single reader's table, so the set's slot also names the reader it belongs to.
struct postings_segment_slot
{
    std::size_t segment {};
    position_metadata_slot slot;
};

// An ordered sequence of immutable position_postings readers (segments) that holds the documents of one
// index: every game belongs to exactly one segment, and the ids of earlier segments are all smaller
// than those of later ones. The public queries mirror position_postings and answer exactly what a single
// reader over the union of the segments' live games would: pages are cut over the global ascending
// (game id, ply) order, counts are exact sums over the live games, and any corrupt segment block that a
// query touches is an error whatever the page asked for.
//
// Invariants (established by create/append/replace, which reject a violating reader and change nothing):
//   - every segment is an open reader; there is at least one segment. A segment may hold no documents (a
//     new database publishes one empty segment); it is kept until replaced and takes no part in ordering;
//   - the document id ranges [first, last] of the populated segments (retired documents included) are ordered and
//     pairwise disjoint, so a game id belongs to at most one segment and is routed to it exactly;
//   - the summed document counts fit 64 bits.
//
// Thread safety is the readers': const members may run concurrently; apply_metadata_overlay and
// install_metadata_update (and the structural mutators) must be serialized against every other call.
class postings_segment_set
{
  public:
    // Takes ownership of `readers` (in segment order, each opened). On failure nothing is returned and the
    // state of the moved-from readers is unspecified.
    [[nodiscard]] static auto create(std::vector<position_postings> readers) -> result<postings_segment_set>;
    [[nodiscard]] static auto create(position_postings&& reader) -> result<postings_segment_set>;

    postings_segment_set(postings_segment_set const&) = delete;
    auto operator=(postings_segment_set const&) -> postings_segment_set& = delete;
    postings_segment_set(postings_segment_set&&) noexcept = default;
    auto operator=(postings_segment_set&&) noexcept -> postings_segment_set& = default;
    ~postings_segment_set() = default;

    // Appends one opened reader whose document ids (retired ones included) all exceed every document id
    // already held. All-or-nothing: on error the set is unchanged AND `reader` is left unmoved. Errors:
    // invalid_argument (reader not opened, or its ids lie below an existing segment's),
    // duplicate (its id range overlaps an existing segment's), schema_mismatch (summed counts overflow).
    // An open reader without documents is accepted (and may be the sole segment of a set); appending a
    // populated reader after it keeps the empty segment, so use replace() to drop it.
    // Cost: O(1) beyond the count sums, using position_postings::document_id_bounds().
    [[nodiscard]] auto append(position_postings&& reader) -> result<void>;

    // Compaction hook: replaces the `count` (>= 1) segments starting at `first` by one opened reader that
    // stands for their live games. The same checks as append() are made against the segments that stay,
    // and the same all-or-nothing/unmoved-on-error guarantee holds. The caller is responsible for the
    // merged reader holding the live games of the replaced segments.
    [[nodiscard]] auto replace(std::size_t first, std::size_t count, position_postings&& merged) -> result<void>;

    // Candidate for a pre-commit append/replace that must not reload or re-verify the segments already held.
    // The returned set SHARES this set's readers (O(segment_count) pointer copies, no file access), so
    // append()/replace() on it validate and stage a new segment list without touching this set's list or
    // moving anything out of it, and dropping the candidate leaves this set exactly as it was. Readers hold
    // mutable overlay state, so a candidate refuses every metadata edit (apply_metadata_overlay and
    // prepare_metadata_update return invalid_argument): nothing done to a candidate can leak into this set.
    // Queries on a candidate are allowed and see the shared readers' current state.
    //
    // After the durable commit, promote() turns the candidate into an ordinary set; this set must then be
    // retired (it may still serve queries that are already running, but must take no further edits) because
    // the two share overlay state. The caller serializes share/append/promote against edits to this set, as
    // for every other mutator.
    [[nodiscard]] auto share() const -> postings_segment_set;
    // share() followed by append()/replace(), as one call: the candidate list with the new segment, or the error
    // (this set is untouched either way, and `reader`/`merged` stays unmoved on error). The result is a
    // candidate (see share()); promote() it after the durable commit.
    [[nodiscard]] auto with_appended(position_postings&& reader) const -> result<postings_segment_set>;
    [[nodiscard]] auto with_replaced(std::size_t first, std::size_t count, position_postings&& merged) const
        -> result<postings_segment_set>;
    // Makes a candidate editable. noexcept; a no-op on a set that is not a candidate.
    void promote() noexcept;

    [[nodiscard]] auto is_candidate() const noexcept -> bool { return candidate_; }

    [[nodiscard]] auto segment_count() const noexcept -> std::size_t { return segments_.size(); }

    // Precondition: index < segment_count().
    [[nodiscard]] auto segment(std::size_t index) const noexcept -> position_postings const& { return *segments_[index].reader; }

    // limit == 0 means no limit. The page [offset, offset + limit) of the live occurrences in ascending
    // (game id, ply) order. Every segment that reaches `hash` has its posting block decoded and validated.
    [[nodiscard]] auto occurrences(zobrist_hash hash, std::size_t limit = 0, std::size_t offset = 0) const
        -> result<std::vector<position_match>>;
    // Like position_postings::first_occurrences; output is in ascending game-id order.
    [[nodiscard]] auto first_occurrences(zobrist_hash hash, std::span<game_id const> requested_game_ids) const
        -> result<std::vector<position_match>>;
    [[nodiscard]] auto distinct_game_ids(zobrist_hash hash) const -> result<std::vector<game_id>>;
    [[nodiscard]] auto distinct_game_ids(zobrist_hash hash, std::size_t limit, std::size_t offset) const -> result<std::vector<game_id>>;
    // Exact over the live games of all segments; nullopt when none reaches hash. Counts are checked sums:
    // a total that does not fit its field is schema_mismatch.
    [[nodiscard]] auto summary(zobrist_hash hash) const -> result<std::optional<position_postings_summary>>;
    // The edge lies within a game, a game lies within one segment, so the answer combines the segments'
    // answers; only the fields the scan wants are meaningful, as for position_postings::edge_extrema.
    [[nodiscard]] auto edge_extrema(position_edge_scan const& scan) const -> result<std::optional<position_edge_extrema>>;
    // Every hash with at least one live game in any segment, strictly ascending, with its summed live summary
    // (as position_postings::for_each_summary). A single segment streams directly; several are merged with
    // memory bounded independently of the number of hashes (one scan thread per segment, bounded hand-over
    // queues). The visitor runs on the calling thread and must not retain any reader-owned view; its error, or
    // any segment's, ends the scan and is returned. Counts are checked sums.
    [[nodiscard]] auto for_each_summary(std::function<result<void>(zobrist_hash, position_postings_summary const&)> const& visitor) const
        -> result<void>;

    [[nodiscard]] auto indexed_game_count() const noexcept -> std::uint64_t;
    [[nodiscard]] auto retired_game_count() const noexcept -> std::uint64_t;

    // Metadata overlay, routed by game id (retired documents included).
    //
    // apply_metadata_overlay: records sorted ascending and unique by id. All-or-nothing ACROSS segments: every
    // record is validated (valid after-image, known document, no resurrection) before any segment is touched.
    [[nodiscard]] auto apply_metadata_overlay(std::span<position_metadata_after_image const> sorted_records) -> result<void>;
    // prepare changes nothing and may fail; install is scalar assignment on the segment the slot names.
    [[nodiscard]] auto prepare_metadata_update(position_metadata_after_image const& image) const -> result<postings_segment_slot>;
    void install_metadata_update(postings_segment_slot const& slot) noexcept;
    [[nodiscard]] auto metadata_for(game_id game) const -> std::optional<position_metadata_after_image>;
    // Live games only, ascending id order across segments.
    void for_each_metadata(std::function<void(position_metadata_after_image const&)> const& visitor) const;

  private:
    struct segment_entry
    {
        std::shared_ptr<position_postings> reader;  // shared between a set and its candidates
        // Every document the reader holds, retired ones included; nullopt for an open reader without documents.
        std::optional<position_postings::document_bounds> bounds;
    };

    struct owner
    {
        std::size_t segment {};
        bool retired {false};
    };

    explicit postings_segment_set(std::vector<segment_entry> segments) noexcept
        : segments_(std::move(segments))
    {
    }

    // Checks `reader` against the segments that remain once [erased_first, erased_first + erased_count) is
    // removed, and returns its document id bounds. Changes nothing.
    [[nodiscard]] auto validate_candidate(position_postings const& reader, std::size_t erased_first, std::size_t erased_count) const
        -> result<std::optional<position_postings::document_bounds>>;
    // The segment holding the document (live or retired), nullopt when none does.
    [[nodiscard]] auto locate(game_id game) const -> std::optional<owner>;

    template<typename Item, typename LiveCount, typename Fetch>
    [[nodiscard]] auto page_over_segments(zobrist_hash hash, std::size_t limit, std::size_t offset, LiveCount live_count, Fetch fetch) const
        -> result<std::vector<Item>>;

    std::vector<segment_entry> segments_;
    bool candidate_ {false};
};

}  // namespace motif::db
