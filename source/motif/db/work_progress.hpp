#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace motif::db
{

// What a long read is doing right now. The database names the work; callers
// decide how to word it for a person.
enum class work_phase : std::uint8_t
{
    idle,
    finding_games,        // decoding the posting list and matching games
    applying_filters,     // narrowing the games by player, result, rating
    reading_games,        // loading game moves from the store
    replaying_moves,      // walking each game's moves to the continuation
    counting_positions,   // counting games per continuation
    finishing,            // formatting what was found
};

struct work_snapshot
{
    work_phase phase {work_phase::idle};
    // Items finished in the current phase, out of `total`. A total of zero
    // means the phase cannot say how much work it has.
    std::uint64_t completed {0};
    std::uint64_t total {0};
};

// Counters a worker thread advances while a read runs and another thread
// samples. Every counter measures items actually processed (games read,
// occurrences replayed), never elapsed time. Sampling is lock-free and may
// observe a phase change half-applied; snapshot() clamps so completed never
// exceeds total, and the next sample is consistent again.
class work_progress
{
  public:
    // Starts a phase. total is the number of items it will process, or zero
    // when that is not known up front.
    void begin(work_phase const next_phase, std::uint64_t const total = 0) noexcept
    {
        completed_.store(0, std::memory_order_relaxed);
        total_.store(total, std::memory_order_relaxed);
        phase_.store(next_phase, std::memory_order_release);
    }

    void advance(std::uint64_t const items = 1) noexcept { completed_.fetch_add(items, std::memory_order_relaxed); }

    [[nodiscard]] auto snapshot() const noexcept -> work_snapshot
    {
        auto const current = phase_.load(std::memory_order_acquire);
        auto const total = total_.load(std::memory_order_relaxed);
        auto const completed = completed_.load(std::memory_order_relaxed);
        return work_snapshot {.phase = current, .completed = total == 0U ? completed : std::min(completed, total), .total = total};
    }

  private:
    std::atomic<std::uint64_t> completed_ {0};
    std::atomic<std::uint64_t> total_ {0};
    std::atomic<work_phase> phase_ {work_phase::idle};
};

}  // namespace motif::db
