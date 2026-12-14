#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "motif/slint_app/workspace_service.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

namespace
{

struct tmp_dir
{
    std::filesystem::path path;

    explicit tmp_dir(std::string const& suffix)
    {
        auto const tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() / ("motif_slint_app_ws_test_" + suffix + "_" + std::to_string(tick));
    }

    ~tmp_dir() { std::filesystem::remove_all(path); }

    tmp_dir(tmp_dir const&) = delete;
    auto operator=(tmp_dir const&) -> tmp_dir& = delete;
    tmp_dir(tmp_dir&&) = delete;
    auto operator=(tmp_dir&&) -> tmp_dir& = delete;
};

struct tmp_config
{
    std::filesystem::path path;

    explicit tmp_config(std::filesystem::path const& root)
        : path(root / "motif-chess" / "config.json")
    {
    }
};

auto read_file(std::filesystem::path const& path) -> std::string
{
    auto file = std::ifstream {path};
    return {std::istreambuf_iterator<char> {file}, {}};
}

}  // namespace

TEST_CASE("workspace_service: initial state is none", "[motif-slint-app]")
{
    motif::slint_app::workspace_service const service;
    REQUIRE(service.kind() == motif::slint_app::database_kind::none);
    REQUIRE_FALSE(service.has_active());
    REQUIRE_FALSE(service.is_temporary());
    REQUIRE(service.recent_databases().empty());
}

TEST_CASE("workspace_service: active_database follows workspace state", "[motif-slint-app]")
{
    motif::slint_app::workspace_service service;
    REQUIRE(service.active_database() == nullptr);
    REQUIRE(service.activate_scratch().has_value());
    REQUIRE(service.active_database() != nullptr);
    service.close_active();
    REQUIRE(service.active_database() == nullptr);
}

TEST_CASE("workspace_service: create_database produces persistent state", "[motif-slint-app]")
{
    motif::slint_app::workspace_service service;
    tmp_dir const tmp {"create"};
    REQUIRE(service.create_database(tmp.path.string(), "TestDB").has_value());
    REQUIRE(service.kind() == motif::slint_app::database_kind::persistent);
    REQUIRE(service.display_name() == "TestDB");
    REQUIRE(service.active_path() == tmp.path.string());
    REQUIRE_FALSE(service.is_temporary());
}

TEST_CASE("workspace_service: create_database promotes to recent list", "[motif-slint-app]")
{
    motif::slint_app::workspace_service service;
    tmp_dir const tmp {"recent"};
    REQUIRE(service.create_database(tmp.path.string(), "RecentDB").has_value());
    REQUIRE(service.recent_databases().size() == 1);
    REQUIRE(service.recent_databases().front().name == "RecentDB");
    REQUIRE(service.recent_databases().front().path == tmp.path.string());
}

TEST_CASE("workspace_service: open_database opens an existing bundle by path", "[motif-slint-app]")
{
    motif::slint_app::workspace_service creator;
    tmp_dir const tmp {"openbypath"};
    REQUIRE(creator.create_database(tmp.path.string(), "ExistingDB").has_value());
    creator.close_active();
    motif::slint_app::workspace_service opener;
    REQUIRE(opener.open_database(tmp.path.string()).has_value());
    REQUIRE(opener.kind() == motif::slint_app::database_kind::persistent);
    REQUIRE(opener.display_name() == "ExistingDB");
}

TEST_CASE("workspace_service: open_database on a missing bundle fails with database_failure", "[motif-slint-app]")
{
    motif::slint_app::workspace_service service;
    auto const result = service.open_database("/nonexistent/path/that/does/not/exist");
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == motif::slint_app::error_code::database_failure);
    REQUIRE_FALSE(service.error_message().empty());
}

TEST_CASE("workspace_service: create_database validates required fields", "[motif-slint-app]")
{
    motif::slint_app::workspace_service service;
    tmp_dir const tmp {"invalid_create"};
    auto const empty_path = service.create_database("", "SomeName");
    REQUIRE_FALSE(empty_path.has_value());
    REQUIRE(empty_path.error() == motif::slint_app::error_code::invalid_argument);
    auto const empty_name = service.create_database(tmp.path.string(), "");
    REQUIRE_FALSE(empty_name.has_value());
    REQUIRE(empty_name.error() == motif::slint_app::error_code::invalid_argument);
    REQUIRE_FALSE(service.has_active());
    REQUIRE(service.recent_databases().empty());
}

TEST_CASE("workspace_service: open_database validates required path", "[motif-slint-app]")
{
    motif::slint_app::workspace_service service;
    auto const result = service.open_database("");
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == motif::slint_app::error_code::invalid_argument);
    REQUIRE_FALSE(service.has_active());
    REQUIRE(service.recent_databases().empty());
}

TEST_CASE("workspace_service: successful operation clears prior error", "[motif-slint-app]")
{
    motif::slint_app::workspace_service service;
    tmp_dir const tmp {"clear_error"};
    REQUIRE_FALSE(service.open_database("/nonexistent/path/that/does/not/exist").has_value());
    REQUIRE_FALSE(service.error_message().empty());
    REQUIRE(service.create_database(tmp.path.string(), "AfterError").has_value());
    REQUIRE(service.error_message().empty());
}

TEST_CASE("workspace_service: failed operations preserve active database", "[motif-slint-app]")
{
    motif::slint_app::workspace_service service;
    tmp_dir const tmp {"preserve"};
    REQUIRE(service.create_database(tmp.path.string(), "OriginalDB").has_value());
    REQUIRE_FALSE(service.open_database("/nonexistent/path/that/does/not/exist").has_value());
    REQUIRE(service.display_name() == "OriginalDB");
    REQUIRE(service.active_path() == tmp.path.string());
    REQUIRE_FALSE(service.create_database(tmp.path.string(), "Other").has_value());
    REQUIRE(service.display_name() == "OriginalDB");
}

TEST_CASE("workspace_service: scratch state is temporary and excluded from recents", "[motif-slint-app]")
{
    motif::slint_app::workspace_service service;
    REQUIRE(service.activate_scratch().has_value());
    REQUIRE(service.kind() == motif::slint_app::database_kind::scratch);
    REQUIRE(service.has_active());
    REQUIRE(service.is_temporary());
    REQUIRE(service.active_path().empty());
    REQUIRE(service.recent_databases().empty());
}

TEST_CASE("workspace_service: close_active clears active state and errors", "[motif-slint-app]")
{
    motif::slint_app::workspace_service service;
    REQUIRE_FALSE(service.open_database("/nonexistent/path/that/does/not/exist").has_value());
    service.close_active();
    REQUIRE(service.kind() == motif::slint_app::database_kind::none);
    REQUIRE_FALSE(service.has_active());
    REQUIRE(service.display_name().empty());
    REQUIRE(service.active_path().empty());
    REQUIRE(service.error_message().empty());
    service.close_active();
}

TEST_CASE("workspace_service: recent list orders newest first without duplicates", "[motif-slint-app]")
{
    motif::slint_app::workspace_service service;
    tmp_dir const tmp_a {"order_a"};
    tmp_dir const tmp_b {"order_b"};
    REQUIRE(service.create_database(tmp_a.path.string(), "A").has_value());
    service.close_active();
    REQUIRE(service.create_database(tmp_b.path.string(), "B").has_value());
    service.close_active();
    REQUIRE(service.open_database(tmp_a.path.string()).has_value());
    auto const& recent = service.recent_databases();
    REQUIRE(recent.size() == 2);
    REQUIRE(recent[0].path == tmp_a.path.string());
    REQUIRE(recent[1].path == tmp_b.path.string());
}

TEST_CASE("workspace_service: recent databases persist across service instances", "[motif-slint-app]")
{
    tmp_dir const tmp {"persist_recents"};
    auto const config = tmp_config {tmp.path};

    {
        motif::slint_app::workspace_service service {config.path};
        REQUIRE(service.create_database(tmp.path.string(), "PersistentDB").has_value());
    }

    motif::slint_app::workspace_service const restored {config.path};
    REQUIRE(restored.recent_databases().size() == 1);
    REQUIRE(restored.recent_databases().front().name == "PersistentDB");
    REQUIRE(restored.recent_databases().front().path == tmp.path.string());
}

TEST_CASE("workspace_config: serializes and restores preferences", "[motif-slint-app]")
{
    tmp_dir const tmp {"config_round_trip"};
    auto const config_path = tmp_config {tmp.path}.path;
    auto config = motif::slint_app::workspace_config {};
    config.database_directory = "/my/db";
    config.ui_preferences.board_theme = "dark";
    config.ui_preferences.prefetch_depth = 3;

    REQUIRE(motif::slint_app::save_config(config, config_path).has_value());
    auto const restored = motif::slint_app::load_config(config_path);
    REQUIRE(restored.has_value());
    REQUIRE(restored->database_directory == "/my/db");
    REQUIRE(restored->ui_preferences.board_theme == "dark");
    REQUIRE(restored->ui_preferences.prefetch_depth == 3);
}

TEST_CASE("workspace_config: persists notation layout preference", "[motif-slint-app]")
{
    tmp_dir const tmp {"notation_layout"};
    auto const config_path = tmp_config {tmp.path}.path;
    auto service = motif::slint_app::workspace_service {config_path};

    REQUIRE_FALSE(service.notation_below());
    REQUIRE(service.set_notation_below(true).has_value());

    motif::slint_app::workspace_service const restored {config_path};
    REQUIRE(restored.notation_below());
}

TEST_CASE("workspace_config: malformed input remains untouched", "[motif-slint-app]")
{
    tmp_dir const tmp {"config_malformed"};
    auto const config_path = tmp_config {tmp.path}.path;
    std::filesystem::create_directories(config_path.parent_path());
    {
        auto file = std::ofstream {config_path};
        file << "{ this is not valid json";
    }
    auto const original = read_file(config_path);

    auto const result = motif::slint_app::load_config(config_path);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == motif::slint_app::config_error_code::malformed_config);
    REQUIRE(read_file(config_path) == original);
}

TEST_CASE("workspace_service: failed persistence preserves a pre-existing directory and its files", "[motif-slint-app]")
{
    tmp_dir const tmp {"persistence_failure"};
    std::filesystem::create_directories(tmp.path);
    auto const config_path = tmp.path / "not-a-directory" / "config.json";
    {
        auto file = std::ofstream {tmp.path / "not-a-directory"};
        file << "blocking file";
    }
    auto const database_path = tmp.path / "database";
    std::filesystem::create_directories(database_path);
    {
        auto file = std::ofstream {database_path / "keep.txt"};
        file << "caller-owned";
    }
    motif::slint_app::workspace_service service {config_path};

    auto const result = service.create_database(database_path.string(), "PersistentDB");
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == motif::slint_app::error_code::database_failure);
    REQUIRE(std::filesystem::exists(database_path / "keep.txt"));
    REQUIRE_FALSE(std::filesystem::exists(database_path / "games.db"));
    REQUIRE_FALSE(std::filesystem::exists(database_path / "manifest.json"));
    REQUIRE_FALSE(std::filesystem::exists(database_path / ".motif.lock"));
    REQUIRE_FALSE(service.has_active());
    REQUIRE(service.recent_databases().empty());
}

TEST_CASE("workspace_config: write leaves no temporary file", "[motif-slint-app]")
{
    tmp_dir const tmp {"config_atomic_write"};
    auto const config_path = tmp_config {tmp.path}.path;
    auto const config = motif::slint_app::workspace_config {};

    REQUIRE(motif::slint_app::save_config(config, config_path).has_value());
    REQUIRE(std::filesystem::exists(config_path));
    for (auto const& entry : std::filesystem::directory_iterator {config_path.parent_path()}) {
        REQUIRE_FALSE(entry.path().filename().string().starts_with("config.json.tmp-"));
    }
}

namespace
{

void write_file(std::filesystem::path const& path, std::string const& contents)
{
    std::filesystem::create_directories(path.parent_path());
    auto file = std::ofstream {path};
    file << contents;
}

constexpr std::string_view valid_layout_tail {
    R"("center":{"tabs":["board"],"selected":"board"},)" R"("right":{"tabs":["notation"],"selected":"notation"},)" R"("bottom":{"tabs":["engine_analysis","import_status"],"selected":"engine_analysis"})"};

auto layout_with_left(std::string_view version, std::string_view left) -> std::string
{
    return std::string {R"({"schema_version":)"} + std::string {version} + R"(,"zones":{"left":)" + std::string {left} + ","
        + std::string {valid_layout_tail} + "}}";
}

constexpr std::string_view preserved_settings_json {
    R"("database_directory":"/keep","recent_databases":[{"name":"Recent","path":"/recent/db"}],)"
    R"("engine_paths":["/usr/bin/engine"],)"
    R"("ui_preferences":{"board_theme":"dark","piece_set":"alt","prefetch_depth":9,"notation_layout":"below"})"};

// The non-layout settings every layout scenario must leave exactly as persisted.
void require_preserved_settings(motif::slint_app::workspace_config const& config)
{
    REQUIRE(config.database_directory == "/keep");
    REQUIRE(config.recent_databases.size() == 1);
    REQUIRE(config.recent_databases.front().name == "Recent");
    REQUIRE(config.recent_databases.front().path == "/recent/db");
    REQUIRE(config.engine_paths == std::vector<std::string> {"/usr/bin/engine"});
    REQUIRE(config.ui_preferences.board_theme == "dark");
    REQUIRE(config.ui_preferences.piece_set == "alt");
    REQUIRE(config.ui_preferences.prefetch_depth == 9);
    REQUIRE(config.ui_preferences.notation_layout == "below");
}

auto config_with_layout(std::string const& layout) -> std::string
{
    return "{" + std::string {preserved_settings_json} + R"(,"dock_layout":)" + layout + "}";
}

auto customized_layout() -> motif::slint_app::dock_layout
{
    using motif::slint_app::dock_drop;
    using motif::slint_app::dock_panel_id;
    auto layout = motif::slint_app::default_dock_layout();
    // Board joins Notation and Games as a tab, which removes Board's own area.
    REQUIRE(motif::slint_app::place_panel(
                layout,
                dock_panel_id::board,
                dock_drop {.target = layout.find_panel(dock_panel_id::game_browser)->area, .edge = std::nullopt, .index = 0, .share = 0.5})
                .has_value());
    REQUIRE(motif::slint_app::reorder_panel(layout, dock_panel_id::game_browser, 0).has_value());
    REQUIRE(motif::slint_app::hide_panel(layout, dock_panel_id::notation).has_value());
    // Engine leaves the lower right to share the import strip.
    REQUIRE(motif::slint_app::place_panel(
                layout,
                dock_panel_id::engine_analysis,
                dock_drop {.target = layout.find_panel(dock_panel_id::import_status)->area, .edge = std::nullopt, .index = 0, .share = 0.5})
                .has_value());
    REQUIRE(motif::slint_app::select_panel(layout, dock_panel_id::game_browser).has_value());
    REQUIRE(motif::slint_app::resize_split(layout, "", 0.7).has_value());
    return layout;
}

}  // namespace

TEST_CASE("workspace_config: missing config file uses the default dock layout", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"dock_layout_no_file"};

    auto const loaded = motif::slint_app::load_config(tmp_config {tmp.path}.path);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->layout == motif::slint_app::default_dock_layout());
}

TEST_CASE("workspace_config: config without dock layout data uses the default", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"dock_layout_missing"};
    auto const config_path = tmp_config {tmp.path}.path;
    write_file(config_path, R"({"database_directory":"/keep","ui_preferences":{"board_theme":"dark","piece_set":"alt","prefetch_depth":9}})");

    auto const loaded = motif::slint_app::load_config(config_path);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->layout == motif::slint_app::default_dock_layout());
    REQUIRE(loaded->database_directory == "/keep");
}

TEST_CASE("workspace_config: a saved notation-below preference migrates when no layout was saved", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"dock_layout_notation_below"};
    auto const config_path = tmp_config {tmp.path}.path;
    write_file(config_path, "{" + std::string {preserved_settings_json} + "}");

    auto const loaded = motif::slint_app::load_config(config_path);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->layout == motif::slint_app::notation_below_dock_layout());
    REQUIRE(loaded->layout != motif::slint_app::default_dock_layout());
    require_preserved_settings(*loaded);

    // Once a layout is saved it, not the old preference, decides.
    write_file(config_path, config_with_layout(*motif::slint_app::serialize_dock_layout(motif::slint_app::default_dock_layout())));
    auto const saved = motif::slint_app::load_config(config_path);
    REQUIRE(saved.has_value());
    REQUIRE(saved->layout == motif::slint_app::default_dock_layout());
}

TEST_CASE("workspace_config: a saved version 1 layout migrates and is rewritten in the current form", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"dock_layout_migrate_v1"};
    auto const config_path = tmp_config {tmp.path}.path;
    write_file(config_path, config_with_layout(layout_with_left("1", R"({"tabs":["explorer","game_browser"],"selected":"explorer"})")));

    auto loaded = motif::slint_app::load_config(config_path);
    REQUIRE(loaded.has_value());
    require_preserved_settings(*loaded);
    auto const& layout = loaded->layout;
    REQUIRE(layout.node(layout.find_panel(motif::slint_app::dock_panel_id::explorer)->area)->tabs
            == std::vector {motif::slint_app::dock_panel_id::explorer, motif::slint_app::dock_panel_id::game_browser});
    REQUIRE(layout.node(layout.find_panel(motif::slint_app::dock_panel_id::explorer)->area)->selected == motif::slint_app::dock_panel_id::explorer);
    REQUIRE(layout.find_panel(motif::slint_app::dock_panel_id::board).has_value());
    REQUIRE(layout.find_panel(motif::slint_app::dock_panel_id::notation).has_value());
    REQUIRE(layout.find_panel(motif::slint_app::dock_panel_id::engine_analysis).has_value());

    REQUIRE(motif::slint_app::save_config(*loaded, config_path).has_value());
    auto const rewritten = read_file(config_path);
    REQUIRE(rewritten.find(R"("schema_version":2)") != std::string::npos);
    REQUIRE(rewritten.find("zones") == std::string::npos);
    auto const reloaded = motif::slint_app::load_config(config_path);
    REQUIRE(reloaded.has_value());
    REQUIRE(reloaded->layout == layout);
}

TEST_CASE("workspace_config: dock layout round trips with the other settings", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"dock_layout_round_trip"};
    auto const config_path = tmp_config {tmp.path}.path;
    auto config = motif::slint_app::workspace_config {};
    config.database_directory = "/keep";
    config.recent_databases = {{.name = "Recent", .path = "/recent/db"}};
    config.engine_paths = {"/usr/bin/engine"};
    config.ui_preferences = {.board_theme = "dark", .piece_set = "alt", .prefetch_depth = 9, .notation_layout = "below"};
    config.layout = customized_layout();

    REQUIRE(motif::slint_app::save_config(config, config_path).has_value());
    auto const restored = motif::slint_app::load_config(config_path);
    REQUIRE(restored.has_value());
    REQUIRE(restored->layout == config.layout);
    REQUIRE(restored->layout != motif::slint_app::default_dock_layout());
    require_preserved_settings(*restored);
}

TEST_CASE("workspace_config: invalid persisted dock layout falls back to the default", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"dock_layout_recovery"};
    auto const config_path = tmp_config {tmp.path}.path;
    constexpr std::string_view good_left {R"({"tabs":["game_browser","explorer"],"selected":"game_browser"})"};

    auto const layout_json = GENERATE_COPY(as<std::string> {},
                                           // Unknown panel ID.
                                           layout_with_left("1", R"({"tabs":["game_browser","terminal"],"selected":"game_browser"})"),
                                           // Duplicate placement within and across zones.
                                           layout_with_left("1", R"({"tabs":["game_browser","game_browser"],"selected":"game_browser"})"),
                                           layout_with_left("1", R"({"tabs":["board","explorer"],"selected":"board"})"),
                                           // Invalid selected tab.
                                           layout_with_left("1", R"({"tabs":["game_browser","explorer"],"selected":"notation"})"),
                                           layout_with_left("1", R"({"tabs":["game_browser","explorer"]})"),
                                           layout_with_left("1", R"({"tabs":[],"selected":"game_browser"})"),
                                           // Unknown zone.
                                           std::string {R"({"schema_version":1,"zones":{"floating":{"tabs":[]}}})"},
                                           // Duplicate zone key whose copies a plain map would silently merge.
                                           std::string {R"({"schema_version":1,"zones":{"left":)"} + std::string {good_left}
                                               + R"(,"left":)" + std::string {good_left} + "," + std::string {valid_layout_tail}
                                               + "}}",
                                           // Incompatible schema versions, and version 2 data in the version 1 shape.
                                           layout_with_left("2", good_left),
                                           layout_with_left("3", good_left),
                                           layout_with_left("0", good_left),
                                           // Version 2 data that is not a valid tree.
                                           std::string {R"({"schema_version":2,"root":{"axis":"horizontal","ratio":2,"children":[{"tabs":["board"],"selected":"board"},{"tabs":["notation"],"selected":"notation"}]}})"},
                                           std::string {R"({"schema_version":2,"root":{"axis":"horizontal","ratio":0.5,"children":[{"tabs":["board"],"selected":"board"},{"tabs":[]}]}})"},
                                           std::string {R"({"schema_version":2,"root":{"tabs":["board","board"],"selected":"board"}})"},
                                           // Malformed or wrongly shaped layout data.
                                           std::string {R"("garbage")"},
                                           std::string {"5"},
                                           std::string {"[]"},
                                           std::string {"null"},
                                           std::string {"{}"},
                                           std::string {R"({"schema_version":"one","zones":[]})"});
    INFO("dock_layout: " << layout_json);
    write_file(config_path, config_with_layout(layout_json));

    auto const loaded = motif::slint_app::load_config(config_path);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->layout == motif::slint_app::default_dock_layout());
    require_preserved_settings(*loaded);
}

TEST_CASE("workspace_config: a valid persisted layout JSON is accepted as written", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"dock_layout_valid_json"};
    auto const config_path = tmp_config {tmp.path}.path;
    write_file(config_path,
               config_with_layout(
                   R"({"schema_version":2,"root":{"axis":"vertical","ratio":0.25,"children":[{"tabs":["explorer","game_browser"],"selected":"explorer"},)"
                   R"({"axis":"horizontal","ratio":0.5,"children":[{"tabs":["board"],"selected":"board"},{"tabs":["notation"],"selected":"notation"}]}]}})"));

    auto const loaded = motif::slint_app::load_config(config_path);
    REQUIRE(loaded.has_value());
    require_preserved_settings(*loaded);
    auto const& layout = loaded->layout;
    REQUIRE(layout.root.axis == motif::slint_app::dock_axis::vertical);
    REQUIRE(layout.root.ratio == Catch::Approx(0.25));
    REQUIRE(layout.node("0")->tabs
            == std::vector {motif::slint_app::dock_panel_id::explorer, motif::slint_app::dock_panel_id::game_browser});
    REQUIRE(layout.node("0")->selected == motif::slint_app::dock_panel_id::explorer);
    REQUIRE(layout.find_panel(motif::slint_app::dock_panel_id::notation)->area == "11");
}

TEST_CASE("workspace_config: a saved layout that is still the previous default moves to the current default", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"dock_layout_previous_default"};
    auto const config_path = tmp_config {tmp.path}.path;

    SECTION("saved in the current form")
    {
        write_file(config_path, config_with_layout(*motif::slint_app::serialize_dock_layout(motif::slint_app::previous_default_dock_layout())));
        auto const loaded = motif::slint_app::load_config(config_path);
        REQUIRE(loaded.has_value());
        REQUIRE(loaded->layout == motif::slint_app::default_dock_layout());
        require_preserved_settings(*loaded);
    }

    SECTION("saved as the version 1 default zones")
    {
        write_file(config_path,
                   config_with_layout(
                       R"({"schema_version":1,"zones":{"left":{"tabs":["game_browser"],"selected":"game_browser"},)"
                       R"("center":{"tabs":["board"],"selected":"board"},"right":{"tabs":["notation","explorer"],"selected":"notation"},)"
                       R"("bottom":{"tabs":["import_status"],"selected":"import_status"}}})"));
        auto const loaded = motif::slint_app::load_config(config_path);
        REQUIRE(loaded.has_value());
        REQUIRE(loaded->layout == motif::slint_app::default_dock_layout());
    }

    SECTION("any rearrangement of it is kept")
    {
        auto rearranged = motif::slint_app::previous_default_dock_layout();
        REQUIRE(motif::slint_app::resize_split(rearranged, "", 0.8).has_value());
        write_file(config_path, config_with_layout(*motif::slint_app::serialize_dock_layout(rearranged)));
        auto const loaded = motif::slint_app::load_config(config_path);
        REQUIRE(loaded.has_value());
        REQUIRE(loaded->layout == rearranged);
    }
}

TEST_CASE("workspace_config: save refuses an invalid dock layout without touching the file", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"dock_layout_save_invalid"};
    auto const config_path = tmp_config {tmp.path}.path;
    auto config = motif::slint_app::workspace_config {};
    config.layout.node("1")->tabs.push_back(motif::slint_app::dock_panel_id::board);

    auto const result = motif::slint_app::save_config(config, config_path);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == motif::slint_app::config_error_code::invalid_dock_layout);
    REQUIRE_FALSE(std::filesystem::exists(config_path));
}

TEST_CASE("workspace_config: malformed config file still reports an error with a layout present", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"dock_layout_malformed_file"};
    auto const config_path = tmp_config {tmp.path}.path;
    write_file(config_path, R"({"database_directory":"/keep","dock_layout":{)");

    auto const loaded = motif::slint_app::load_config(config_path);
    REQUIRE_FALSE(loaded.has_value());
    REQUIRE(loaded.error() == motif::slint_app::config_error_code::malformed_config);
}

TEST_CASE("workspace_service: persisting other preferences keeps the saved dock layout", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"dock_layout_service"};
    auto const config_path = tmp_config {tmp.path}.path;
    auto config = motif::slint_app::workspace_config {};
    config.layout = customized_layout();
    REQUIRE(motif::slint_app::save_config(config, config_path).has_value());

    auto service = motif::slint_app::workspace_service {config_path};
    REQUIRE(service.set_notation_below(true).has_value());

    auto const restored = motif::slint_app::load_config(config_path);
    REQUIRE(restored.has_value());
    REQUIRE(restored->layout == config.layout);
    REQUIRE(restored->ui_preferences.notation_layout == "below");
}

TEST_CASE("workspace_service: a fresh service starts with the default dock layout", "[motif-slint-app][dock-layout]")
{
    motif::slint_app::workspace_service const in_memory;
    REQUIRE(in_memory.layout() == motif::slint_app::default_dock_layout());

    tmp_dir const tmp {"service_layout_fresh"};
    motif::slint_app::workspace_service const with_missing_file {tmp_config {tmp.path}.path};
    REQUIRE(with_missing_file.layout() == motif::slint_app::default_dock_layout());
}

TEST_CASE("workspace_service: set_layout adopts a copy without a config file", "[motif-slint-app][dock-layout]")
{
    motif::slint_app::workspace_service service;
    REQUIRE(service.activate_scratch().has_value());
    auto layout = customized_layout();

    REQUIRE(service.set_layout(layout).has_value());
    REQUIRE(service.layout() == layout);

    // The service holds its own copy, and the active database is not disturbed.
    REQUIRE(motif::slint_app::hide_panel(layout, motif::slint_app::dock_panel_id::board).has_value());
    REQUIRE(service.layout() == customized_layout());
    REQUIRE(service.kind() == motif::slint_app::database_kind::scratch);
}

TEST_CASE("workspace_service: set_layout persists the layout and keeps the other settings", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"service_layout_persist"};
    auto const config_path = tmp_config {tmp.path}.path;
    write_file(config_path, "{" + std::string {preserved_settings_json} + "}");

    {
        motif::slint_app::workspace_service service {config_path};
        // No layout was saved, and the preserved settings ask for notation below.
        REQUIRE(service.layout() == motif::slint_app::notation_below_dock_layout());
        REQUIRE(service.set_layout(customized_layout()).has_value());
        REQUIRE(service.layout() == customized_layout());
        REQUIRE(service.notation_below());
    }

    auto const saved = motif::slint_app::load_config(config_path);
    REQUIRE(saved.has_value());
    REQUIRE(saved->layout == customized_layout());
    require_preserved_settings(*saved);

    motif::slint_app::workspace_service const restarted {config_path};
    REQUIRE(restarted.layout() == customized_layout());
    REQUIRE(restarted.notation_below());
    REQUIRE(restarted.recent_databases().size() == 1);
}

TEST_CASE("workspace_service: set_layout can restore the default layout", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"service_layout_default"};
    auto const config_path = tmp_config {tmp.path}.path;
    motif::slint_app::workspace_service service {config_path};
    REQUIRE(service.set_layout(customized_layout()).has_value());

    REQUIRE(service.set_layout(motif::slint_app::default_dock_layout()).has_value());

    auto const saved = motif::slint_app::load_config(config_path);
    REQUIRE(saved.has_value());
    REQUIRE(saved->layout == motif::slint_app::default_dock_layout());
    REQUIRE(service.layout() == motif::slint_app::default_dock_layout());
}

TEST_CASE("workspace_service: set_layout rejects an invalid layout and changes nothing", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"service_layout_invalid"};
    auto const config_path = tmp_config {tmp.path}.path;
    motif::slint_app::workspace_service service {config_path};
    REQUIRE(service.set_layout(customized_layout()).has_value());
    auto const saved_contents = read_file(config_path);
    REQUIRE_FALSE(saved_contents.empty());

    auto invalid = motif::slint_app::default_dock_layout();
    SECTION("duplicate placement")
    {
        invalid.node("1")->tabs.push_back(motif::slint_app::dock_panel_id::board);
    }

    SECTION("selected tab outside its area")
    {
        invalid.node("010")->selected = motif::slint_app::dock_panel_id::notation;
    }

    SECTION("obsolete schema version")
    {
        invalid.schema_version = motif::slint_app::dock_layout_schema_version + 1;
    }

    auto const result = service.set_layout(invalid);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == motif::slint_app::error_code::invalid_argument);
    REQUIRE_FALSE(service.error_message().empty());
    REQUIRE(service.layout() == customized_layout());
    REQUIRE(read_file(config_path) == saved_contents);
}

TEST_CASE("workspace_service: set_layout failing to persist reports the error but keeps the layout in memory", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"service_layout_persist_failure"};
    auto const config_path = tmp_config {tmp.path}.path;

    SECTION("config location cannot be created")
    {
        std::filesystem::create_directories(tmp.path);
        auto const blocked_path = tmp.path / "not-a-directory" / "config.json";
        {
            auto file = std::ofstream {tmp.path / "not-a-directory"};
            file << "blocking file";
        }
        motif::slint_app::workspace_service service {blocked_path};

        auto const result = service.set_layout(customized_layout());
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error() == motif::slint_app::error_code::database_failure);
        REQUIRE_FALSE(service.error_message().empty());
        REQUIRE(service.layout() == customized_layout());
    }

    SECTION("saved file cannot be replaced")
    {
        motif::slint_app::workspace_service service {config_path};
        auto first = motif::slint_app::default_dock_layout();
        REQUIRE(motif::slint_app::hide_panel(first, motif::slint_app::dock_panel_id::explorer).has_value());
        REQUIRE(service.set_layout(first).has_value());

        // A non-empty directory in place of the file makes the final rename fail.
        std::filesystem::remove(config_path);
        std::filesystem::create_directories(config_path / "blocker");

        auto const result = service.set_layout(customized_layout());
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error() == motif::slint_app::error_code::database_failure);
        REQUIRE_FALSE(service.error_message().empty());
        REQUIRE(service.layout() == customized_layout());
        for (auto const& entry : std::filesystem::directory_iterator {config_path.parent_path()}) {
            REQUIRE_FALSE(entry.path().filename().string().starts_with("config.json.tmp-"));
        }
    }
}

TEST_CASE("workspace_service: a malformed config file survives layout and preference changes byte for byte", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"malformed_protected"};
    auto const config_path = tmp_config {tmp.path}.path;
    auto const malformed = std::string {R"({"database_directory":"/keep","engine_paths":["/usr/bin/engine"],"dock_layout":{)"};
    write_file(config_path, malformed);

    motif::slint_app::workspace_service service {config_path};
    REQUIRE(service.config_load_error().has_value());
    REQUIRE(service.config_load_error()->code == motif::slint_app::config_error_code::malformed_config);
    REQUIRE_FALSE(service.error_message().empty());

    auto const layout_result = service.set_layout(customized_layout());
    REQUIRE_FALSE(layout_result.has_value());
    REQUIRE(layout_result.error() == motif::slint_app::error_code::database_failure);
    REQUIRE(service.error_message().find("left untouched") != std::string_view::npos);
    REQUIRE(read_file(config_path) == malformed);
    // The layout is adopted for the session so panels stay usable, while the file is never overwritten.
    REQUIRE(service.layout() == customized_layout());

    auto const default_layout = motif::slint_app::default_dock_layout();
    auto const second_result = service.set_layout(default_layout);
    REQUIRE_FALSE(second_result.has_value());
    REQUIRE(service.layout() == default_layout);
    REQUIRE(read_file(config_path) == malformed);

    auto invalid = customized_layout();
    invalid.schema_version = 0;
    REQUIRE_FALSE(service.set_layout(invalid).has_value());
    REQUIRE(service.layout() == default_layout);

    REQUIRE_FALSE(service.set_notation_below(true).has_value());
    REQUIRE_FALSE(service.notation_below());
    REQUIRE(read_file(config_path) == malformed);

    tmp_dir const database {"malformed_protected_db"};
    REQUIRE_FALSE(service.create_database(database.path.string(), "Blocked").has_value());
    REQUIRE_FALSE(service.has_active());
    REQUIRE(service.recent_databases().empty());
    REQUIRE_FALSE(std::filesystem::exists(database.path / "manifest.json"));
    REQUIRE(read_file(config_path) == malformed);
    REQUIRE(service.config_load_error().has_value());
}

TEST_CASE("workspace_service: a missing config file is not protected and is created by the first save", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"missing_unprotected"};
    auto const config_path = tmp_config {tmp.path}.path;

    motif::slint_app::workspace_service service {config_path};
    REQUIRE_FALSE(service.config_load_error().has_value());
    REQUIRE(service.set_layout(customized_layout()).has_value());

    auto const restored = motif::slint_app::load_config(config_path);
    REQUIRE(restored.has_value());
    REQUIRE(restored->layout == customized_layout());
}

TEST_CASE("workspace_service: previewing a layout adopts it without writing until it is saved", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"service_layout_preview"};
    auto const config_path = tmp_config {tmp.path}.path;
    motif::slint_app::workspace_service service {config_path};
    REQUIRE(service.set_layout(motif::slint_app::default_dock_layout()).has_value());
    auto const saved_contents = read_file(config_path);

    auto resized = motif::slint_app::default_dock_layout();
    REQUIRE(motif::slint_app::resize_split(resized, "0", 0.4).has_value());
    REQUIRE(service.preview_layout(resized).has_value());
    REQUIRE(service.layout() == resized);
    REQUIRE(read_file(config_path) == saved_contents);

    REQUIRE(motif::slint_app::resize_split(resized, "0", 0.45).has_value());
    REQUIRE(service.preview_layout(resized).has_value());
    REQUIRE(service.save_layout().has_value());
    auto const restarted = motif::slint_app::load_config(config_path);
    REQUIRE(restarted.has_value());
    REQUIRE(restarted->layout == resized);

    // An invalid preview changes nothing.
    auto invalid = resized;
    invalid.root.ratio = 1.0;
    auto const result = service.preview_layout(invalid);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error() == motif::slint_app::error_code::invalid_argument);
    REQUIRE(service.layout() == resized);
}

TEST_CASE("workspace_service: previewing works while the config file is protected, saving does not touch it", "[motif-slint-app][dock-layout]")
{
    tmp_dir const tmp {"service_layout_preview_protected"};
    auto const config_path = tmp_config {tmp.path}.path;
    auto const malformed = std::string {R"({"dock_layout":{)"};
    write_file(config_path, malformed);
    motif::slint_app::workspace_service service {config_path};

    auto resized = motif::slint_app::default_dock_layout();
    REQUIRE(motif::slint_app::resize_split(resized, "", 0.6).has_value());
    REQUIRE(service.preview_layout(resized).has_value());
    REQUIRE(service.layout() == resized);
    REQUIRE_FALSE(service.save_layout().has_value());
    REQUIRE(read_file(config_path) == malformed);
    REQUIRE(service.layout() == resized);
}
