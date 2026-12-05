#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include <pgnlib/types.hpp>  // NOLINT(misc-include-cleaner)

#include "motif/db/types.hpp"
#include "motif/import/error.hpp"

namespace motif::db
{
class database_manager;
}  // namespace motif::db

namespace motif::import
{

struct process_result
{
    motif::db::game_id game_id {};
    std::size_t positions_inserted {};
};

class import_worker
{
  public:
    explicit import_worker(motif::db::database_manager& database) noexcept;

    // Convert pgn::game to a stored game row and insert it through
    // database_manager::insert_game(), so the row, its provenance and the derived
    // indexes are committed as one manager operation. `provenance` is stored with
    // the row up front; nullopt keeps the default (source_type "imported", no label,
    // review_status "new"). Nothing is rewritten after the insert.
    // Errors:
    //   empty_game  — game has no moves; no rows written
    //   duplicate   — identity key already in DB; no rows written
    //   parse_error — chesslib rejected a SAN move in the main line; no rows written
    //   io_failure  — a DB write failed
    [[nodiscard]] auto process(pgn::game const& pgn_game, std::optional<motif::db::game_provenance> const& provenance = std::nullopt)
        -> result<process_result>;

  private:
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    motif::db::database_manager& db_;
};

}  // namespace motif::import
