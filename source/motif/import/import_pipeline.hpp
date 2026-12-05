#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>

#include "motif/db/database_manager.hpp"
#include "motif/import/error.hpp"

namespace motif::import
{

struct import_checkpoint;

// Parallelism default that scales with the host instead of assuming a fixed
// machine size: half of hardware_concurrency(), floor of 1. Chosen over a
// flat cap after measuring diminishing returns above ~16-24 workers on a
// 32-core box (half of that, 16, sits inside the diminishing-returns range
// rather than past it) -- using half leaves the other half free for the
// OS/UI thread and other work on any size of machine, rather than tuning a
// constant to the one box this was measured on.
[[nodiscard]] auto default_worker_count() noexcept -> std::size_t;

struct import_config
{
    static constexpr std::size_t default_lines_per_worker = 16;
    static constexpr std::size_t default_batch_size = 500;

    std::size_t num_workers {default_worker_count()};
    std::size_t num_lines {num_workers * default_lines_per_worker};
    // Enabled by default because postings are the durable exact-position
    // index.
    bool build_position_postings_after_import {true};
    // Disabled by default until the serialized large-corpus benchmark clears
    // the import regression gate.
    bool build_opening_tree_index_after_import {false};
    std::size_t batch_size {default_batch_size};
};

struct import_summary
{
    std::size_t total_attempted {};
    std::size_t committed {};
    std::size_t skipped {};
    std::size_t errors {};
    // Nonzero only for a fresh import, which ingests raw (no per-row identity
    // check) and removes exact duplicates in one pass afterward; included in
    // `skipped`.
    std::size_t duplicates_removed {};
    // Includes PGN parsing and game writes.
    std::chrono::milliseconds ingest_elapsed {};
    // Nonzero only for a fresh import (see duplicates_removed).
    std::chrono::milliseconds dedup_elapsed {};
    std::optional<motif::db::position_postings_build_metrics> position_postings_metrics;
    std::optional<motif::db::opening_tree_index_build_metrics> opening_tree_index_metrics;
    std::chrono::milliseconds elapsed {};
};

enum class import_phase : std::uint8_t
{
    idle,  // before the pipeline starts
    ingesting,  // reading and inserting games into SQLite
    deduplicating,  // fresh imports only: removing exact duplicates from raw ingest
    rebuilding,  // rebuilding derived position indexes
};

struct import_progress
{
    std::size_t games_processed {};
    std::size_t games_committed {};
    std::size_t games_skipped {};
    std::size_t errors {};
    std::size_t total_games {};
    std::chrono::milliseconds elapsed {};
    import_phase phase {import_phase::idle};
};

class import_pipeline
{
  public:
    explicit import_pipeline(motif::db::database_manager& dbm) noexcept;

    // Import of pgn_path into the bound database; resumes an interrupted import of
    // the same source.
    //
    // Three ingest paths, chosen once at the start:
    //   * indexed -- the bundle holds games, its postings are usable and cover it,
    //     its identity index is present and build_position_postings_after_import is
    //     set (a fresh run and a resume alike). Games are appended in batches of
    //     batch_size through database_manager::append_games(): each batch is one
    //     atomic commit that also publishes the postings (and tree, when the bundle
    //     has one) covering it, so the indexes stay usable at every batch boundary
    //     and no identity index is dropped or rebuilt. Duplicates are skipped per
    //     game. No postings metrics are reported; a tree is built afterwards only
    //     when build_opening_tree_index_after_import is set and none is usable.
    //   * raw -- any other fresh run: rows are ingested without an identity check,
    //     duplicates are removed in one pass and the indexes are rebuilt once.
    //   * checked -- any other resume: the same, with checked inserts.
    [[nodiscard]] auto run(std::filesystem::path const& pgn_path, import_config const& config = {}) -> result<import_summary>;

    // Resume from <db-dir>/import.checkpoint.json. Returns io_failure if
    // absent.
    [[nodiscard]] auto resume(std::filesystem::path const& pgn_path, import_config const& config = {}) -> result<import_summary>;

    // Thread-safe snapshot of current progress.
    [[nodiscard]] auto progress() const noexcept -> import_progress;

    // Signal a running import to stop after the current batch.
    void request_stop() noexcept;

  private:
    // The one recovery path for a dropped identity index: fatal error, cancel,
    // normal completion and resume all reconcile raw rows through it. Returns
    // how many exact duplicates were removed, or recovery_required when
    // deduplicate() failed and the index is still absent.
    [[nodiscard]] auto restore_identity_index() -> result<std::size_t>;

    // Resumes an interrupted import: the checkpoint only identifies the source;
    // the source is re-read from offset 0 with checked inserts (see checkpoint.hpp).
    [[nodiscard]] auto resume_from_checkpoint(std::filesystem::path const& pgn_path,
                                              import_checkpoint const& checkpoint,
                                              import_config const& config) -> result<import_summary>;

    [[nodiscard]] auto run_from(std::filesystem::path const& pgn_path,
                                std::int64_t pre_committed,
                                bool resumed,
                                import_config const& config) -> result<import_summary>;

    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    motif::db::database_manager& db_;

    std::atomic<std::size_t> games_processed_ {0};
    std::atomic<std::size_t> games_committed_ {0};
    std::atomic<std::size_t> games_skipped_ {0};
    std::atomic<std::size_t> games_errored_ {0};
    std::atomic<std::size_t> total_games_ {0};
    std::atomic<std::int64_t> start_time_ns_ {0};
    std::atomic<bool> stop_requested_ {false};
    std::atomic<import_phase> phase_ {import_phase::idle};
};

}  // namespace motif::import
