#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "motif/slint_app/config.hpp"

#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>

namespace motif::slint_app
{

// Glaze reflection cannot resolve types in anonymous namespaces, so the stored
// file shape lives in a named one. dock_layout stays raw so that a bad layout
// cannot fail the rest of the configuration.
namespace detail
{

struct stored_config
{
    std::string database_directory;
    std::vector<recent_entry> recent_databases;
    std::vector<std::string> engine_paths;
    slint_app::ui_preferences ui_preferences;
    glz::raw_json dock_layout;
};

}  // namespace detail

namespace
{

auto io_error() -> config_error
{
    return {.code = config_error_code::io_failure, .message = "Could not read or write workspace configuration."};
}

auto temporary_path(std::filesystem::path const& path) -> std::filesystem::path
{
    auto const nonce = std::random_device {}();
    return path.parent_path() / (path.filename().string() + ".tmp-" + std::to_string(nonce));
}

auto to_stored_config(workspace_config const& config) -> config_result<detail::stored_config>
{
    auto layout_json = serialize_dock_layout(config.layout);
    if (!layout_json) {
        return tl::unexpected {
            config_error {.code = config_error_code::invalid_dock_layout, .message = std::string {describe(layout_json.error())}}};
    }
    return detail::stored_config {
        .database_directory = config.database_directory,
        .recent_databases = config.recent_databases,
        .engine_paths = config.engine_paths,
        .ui_preferences = config.ui_preferences,
        .dock_layout = glz::raw_json {std::move(*layout_json)},
    };
}

// The layout is untrusted: anything malformed, invalid, or obsolete selects the
// current default as a whole, and the other settings load as usual. A version 1
// layout is migrated by the parser. With no layout saved at all, the older
// notation placement preference still decides where the notation goes.
auto from_stored_config(detail::stored_config&& stored) -> workspace_config
{
    auto config = workspace_config {
        .database_directory = std::move(stored.database_directory),
        .recent_databases = std::move(stored.recent_databases),
        .engine_paths = std::move(stored.engine_paths),
        .ui_preferences = std::move(stored.ui_preferences),
        .layout = default_dock_layout(),
    };
    if (stored.dock_layout.str.empty()) {
        if (config.ui_preferences.notation_layout == "below") {
            config.layout = notation_below_dock_layout();
        }
    } else if (auto layout = parse_dock_layout(stored.dock_layout.str)) {
        // A saved layout identical to the earlier default was never rearranged,
        // so it moves to the current default; any other arrangement is kept.
        if (*layout != previous_default_dock_layout()) {
            config.layout = std::move(*layout);
        }
    }
    return config;
}

}  // namespace

auto config_path() -> std::filesystem::path
{
    char const* const xdg = std::getenv("XDG_CONFIG_HOME");  // NOLINT(concurrency-mt-unsafe)
    if (xdg != nullptr && *xdg != '\0') {
        return std::filesystem::path {xdg} / "motif-chess" / "config.json";
    }

    char const* const home = std::getenv("HOME");  // NOLINT(concurrency-mt-unsafe)
    auto const base = home != nullptr ? std::filesystem::path {home} / ".config" : std::filesystem::temp_directory_path();
    return base / "motif-chess" / "config.json";
}

auto load_config(std::filesystem::path const& path) -> config_result<workspace_config>
{
    std::error_code fs_error;
    auto const exists = std::filesystem::exists(path, fs_error);
    if (fs_error) {
        return tl::unexpected {io_error()};
    }
    if (!exists) {
        return workspace_config {};
    }

    auto file = std::ifstream {path};
    if (!file.is_open()) {
        return tl::unexpected {io_error()};
    }
    auto const contents = std::string {std::istreambuf_iterator<char> {file}, {}};
    if (!file.good() && !file.eof()) {
        return tl::unexpected {io_error()};
    }

    auto stored = detail::stored_config {};
    auto const read_error = glz::read_json(stored, contents);
    if (read_error) {
        return tl::unexpected {
            config_error {.code = config_error_code::malformed_config, .message = glz::format_error(read_error, contents)}};
    }
    return from_stored_config(std::move(stored));
}

auto load_config() -> config_result<workspace_config>
{
    return load_config(config_path());
}

auto save_config(workspace_config const& config, std::filesystem::path const& path) -> config_result<void>
{
    auto const stored = to_stored_config(config);
    if (!stored) {
        return tl::unexpected {stored.error()};
    }

    auto const parent_path = path.parent_path();
    if (parent_path.empty()) {
        return tl::unexpected {io_error()};
    }

    std::error_code fs_error;
    std::filesystem::create_directories(parent_path, fs_error);
    if (fs_error) {
        return tl::unexpected {io_error()};
    }

    auto contents = std::string {};
    if (glz::write_json(*stored, contents)) {
        return tl::unexpected {io_error()};
    }

    auto const temp_path = temporary_path(path);
    {
        auto file = std::ofstream {temp_path, std::ios::binary | std::ios::trunc};
        if (!file.is_open()) {
            return tl::unexpected {io_error()};
        }
        file << contents;
        if (!file) {
            std::filesystem::remove(temp_path, fs_error);
            return tl::unexpected {io_error()};
        }
    }

    std::filesystem::rename(temp_path, path, fs_error);
    if (fs_error) {
        std::filesystem::remove(temp_path, fs_error);
        return tl::unexpected {io_error()};
    }
    return {};
}

auto save_config(workspace_config const& config) -> config_result<void>
{
    return save_config(config, config_path());
}

void push_recent(workspace_config& config, std::string const& name, std::string const& path)
{
    auto& recent = config.recent_databases;
    std::erase_if(recent, [&path](recent_entry const& entry) -> bool { return entry.path == path; });
    recent.insert(recent.begin(), {.name = name, .path = path});
    constexpr std::size_t max_recent_count {20};
    if (recent.size() > max_recent_count) {
        recent.resize(max_recent_count);
    }
}

}  // namespace motif::slint_app
