#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <tl/expected.hpp>

#include "motif/db/database_manager.hpp"
#include "motif/slint_app/config.hpp"
#include "motif/slint_app/error.hpp"

namespace motif::slint_app
{

template<typename T>
using result = tl::expected<T, error_code>;

enum class database_kind : std::uint8_t
{
    none,
    persistent,
    scratch,
};

class workspace_service
{
  public:
    explicit workspace_service(std::filesystem::path config_file = std::filesystem::path {});
    auto create_database(std::string const& dir_path, std::string const& name) -> result<void>;
    auto open_database(std::string const& dir_path) -> result<void>;
    auto activate_scratch() -> result<void>;
    void close_active() noexcept;

    [[nodiscard]] auto kind() const noexcept -> database_kind { return kind_; }

    [[nodiscard]] auto has_active() const noexcept -> bool { return kind_ != database_kind::none; }

    [[nodiscard]] auto is_temporary() const noexcept -> bool { return kind_ == database_kind::scratch; }

    [[nodiscard]] auto display_name() const noexcept -> std::string_view { return display_name_; }

    [[nodiscard]] auto active_path() const noexcept -> std::string_view { return active_path_; }

    [[nodiscard]] auto recent_databases() const noexcept -> std::vector<recent_entry> const& { return config_.recent_databases; }

    [[nodiscard]] auto error_message() const noexcept -> std::string_view { return error_message_; }

    [[nodiscard]] auto notation_below() const noexcept -> bool { return config_.ui_preferences.notation_layout == "below"; }

    auto set_notation_below(bool below) -> result<void>;

    [[nodiscard]] auto engine_paths() const noexcept -> std::vector<std::string> const& { return config_.engine_paths; }

    // Replaces the persisted UCI engine executables. Like set_notation_below, nothing changes if saving fails.
    auto set_engine_paths(std::vector<std::string> paths) -> result<void>;

    [[nodiscard]] auto layout() const noexcept -> dock_layout const& { return config_.layout; }

    // Validates the layout and adopts it for the session, then tries to persist a copy of the configuration carrying it.
    // An invalid layout is rejected and changes nothing. A failed save (including a protected, unloadable configuration
    // file) still leaves the layout adopted in memory so panels stay usable, but returns the error with error_message()
    // saying why; the saved file is left as it was.
    auto set_layout(dock_layout const& layout) -> result<void>;

    // Adopts a valid layout for the session without writing it, for changes that arrive continuously (dragging a
    // splitter). An invalid layout is rejected and changes nothing. Follow with save_layout() once the change settles.
    auto preview_layout(dock_layout const& layout) -> result<void>;

    // Persists the layout currently in use, with the same failure behaviour as set_layout.
    auto save_layout() -> result<void>;

    // Why the existing configuration file could not be loaded, if it could not; a missing file is not a failure.
    // While set, the file is never written: the defaults in use would replace the user's unread settings.
    [[nodiscard]] auto config_load_error() const noexcept -> std::optional<config_error> const& { return config_load_error_; }

    [[nodiscard]] auto active_database() noexcept -> motif::db::database_manager* { return db_ ? &*db_ : nullptr; }

  private:
    std::optional<motif::db::database_manager> db_;
    workspace_config config_;
    std::filesystem::path config_file_;
    database_kind kind_ {database_kind::none};
    std::string display_name_;
    std::string active_path_;
    std::string error_message_;
    std::optional<config_error> config_load_error_;

    auto persist_config(workspace_config const& config) -> result<void>;
};

}  // namespace motif::slint_app
