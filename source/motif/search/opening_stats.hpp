#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "motif/db/types.hpp"
#include "motif/db/work_progress.hpp"
#include "motif/search/error.hpp"

namespace motif::db
{
class database_manager;
}  // namespace motif::db

namespace motif::search::opening_stats
{

inline constexpr int default_elo_bucket_width {25};

struct continuation
{
    std::string san;
    motif::db::zobrist_hash result_hash {};
    // Games that reached the child position by any move order.
    std::uint32_t frequency {};
    // Games that selected this exact continuation from the queried parent.
    std::uint32_t direct_frequency {};
    std::uint32_t white_wins {};
    std::uint32_t draws {};
    std::uint32_t black_wins {};
    std::optional<double> average_white_elo;
    std::optional<double> average_black_elo;
    std::optional<std::string> eco;
    std::optional<std::string> opening_name;
    double elo_weighted_score {0.0};
};

struct stats
{
    stats() = default;

    std::uint32_t total_games {};
    std::vector<continuation> continuations;
};

[[nodiscard]] auto query(motif::db::database_manager const& database, motif::db::zobrist_hash hash) -> result<stats>;
// With a metadata filter and a progress object, the query reports what it is
// doing through the object (applying_filters, then the counted reading_games,
// replaying_moves and counting_positions phases, then finishing). Unfiltered
// queries also report finishing and any countable fallback work.
[[nodiscard]] auto query(motif::db::database_manager const& database,
                         motif::db::zobrist_hash hash,
                         motif::db::search_filter const& filter,
                         motif::db::work_progress* progress = nullptr) -> result<stats>;

[[nodiscard]] auto query_elo_distribution(motif::db::database_manager const& database,
                                          motif::db::zobrist_hash hash,
                                          motif::db::search_filter const& filter,
                                          int bucket_width = default_elo_bucket_width)
    -> result<std::vector<motif::db::elo_distribution_row>>;

}  // namespace motif::search::opening_stats
