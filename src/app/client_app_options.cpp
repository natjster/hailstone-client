// ClientApp: the options the Options window (ui/<pack>/options.lua) shows and changes, by name, and the window /
// frame settings (window mode, resolution, vertical sync, frame caps, field of view, UI scale).

#include "app/client_app_internal.h"
#include <algorithm>
#include <limits>
#include "app/fast_camp_option.h"
#include "app/frame_pace.h"
#include "audio/individual_sounds.h"
#include "core/ascii_case.h"
#include "core/extensions.h"
#include "game/appearance.h"
#include "mq/calc.h"

namespace hailstone::app {

namespace client_internal {

namespace {

constexpr const char* kWindowModes[] = {"windowed", "borderless", "fullscreen"};
constexpr const char* kVsyncModes[] = {"off", "on", "adaptive"};
// game::camera_fov: below an aspect of 2 the horizontal field of view is fov_units x 0.703125 degrees.
constexpr float kDegreesPerFovUnit = 360.0f / 512.0f;

int index_of(const char* const* names, int count, const std::string& name, int fallback) {
    for (int i = 0; i < count; ++i)
        if (name == names[i]) return i;
    return fallback;
}

// The gamepad's numbers as options (gamepad_<setting>, game/gamepad_bindings.h GamepadSettings; a client extension):
// whole steps, so the thresholds are in percent and the camera speed in tenths of a radian a second; booleans 0 / 1
// and the cursor speed (pixels a second) as they are. 0 for a name that is not a gamepad setting.
float gamepad_option_scale(std::string_view setting) {
    if (setting == "deadzone" || setting == "trigger_threshold" || setting == "move_threshold" ||
        setting == "strafe_threshold")
        return 100.0f;
    if (setting == "camera_speed") return 10.0f;
    auto names = game::GamepadSettings::names();
    return std::find(names.begin(), names.end(), setting) != names.end() ? 1.0f : 0.0f;
}

// display.resolution: "WxH" (none: 0 x 0).
platform::DisplayMode parse_resolution(const std::string& s) {
    platform::DisplayMode m;
    if (std::sscanf(s.c_str(), "%dx%d", &m.width, &m.height) != 2) m = {};
    return m;
}

} // namespace

std::optional<int> ClientApp::video_option(std::string_view name) const {
    if (name == "window_mode") return static_cast<int>(window_.mode());
    if (name == "resolution") {
        // The display mode the window is at: the fullscreen mode, or the windowed size when it is one of them
        // (-1: a size of its own, or borderless at the desktop's).
        auto modes = window_.display_modes();
        platform::DisplayMode at = parse_resolution(config_.get_string("display.resolution", ""));
        if (window_.mode() == platform::WindowMode::Windowed) {
            platform::WindowGeometry g = window_.geometry();
            at = {g.width, g.height, 0.0f};
        } else if (window_.mode() == platform::WindowMode::Borderless) {
            at = window_.desktop_mode();
        }
        for (std::size_t i = 0; i < modes.size(); ++i)
            if (modes[i].width == at.width && modes[i].height == at.height) return static_cast<int>(i);
        return -1;
    }
    if (name == "vsync") return static_cast<int>(vk_.vsync());
    if (name == "max_fps") return opts_.max_fps;
    if (name == "background_fps") return background_fps_;
    if (name == "fov") return static_cast<int>(std::lround(camera_.fov_units * kDegreesPerFovUnit));
    if (name == "ui_scale") return std::clamp(config_.get_int("ui.scale", 0), 0, 300);
    if (name == "ui_scale_now") return static_cast<int>(std::lround(ui::ui_scale() * 100.0f));
    // The user interface: its index in option_choices("ui_name") (the server's, at the next login), and the running
    // one's.
    auto ui_index = [&](std::string_view id) {
        for (std::size_t i = 0; i < ui_packs_.size(); ++i)
            if (ui_packs_[i].id == id) return static_cast<int>(i);
        return -1;
    };
    if (name == "ui_name") return ui_index(wanted_ui_pack());
    if (name == "ui_name_now") return ui_index(ui_name_);
    return std::nullopt;
}

bool ClientApp::select_ui_pack(std::string_view requested) {
    const auto* pack = ui::find_ui_pack_exact(ui_packs_, requested);
    if (!pack) return false;
    const std::string id = pack->id;
    auto failed = [&](const char* reason) {
        ui_selection_error_ = reason;
        return false;
    };
    if (!server_profile_.id.empty()) {
        auto saved = load_profile(server_profile_.id, login_view_.servers_dir);
        if (!saved) return failed("Cannot read this server's interface selection");
        saved->ui = id;
        if (!save_profile(*saved, login_view_.servers_dir)) return failed("Cannot save this server's interface selection");
        server_profile_.ui = id;
        for (auto& profile : login_view_.profiles) if (profile.id == saved->id) profile.ui = id;
        if (ui::selected_profile_id(login_view_) == saved->id) login_view_.ui = id;
    } else {
        // Save only the shared default, independently of unrelated character-layer writes. Neither live state nor
        // the pending load changes on failure; after the atomic write succeeds, update the in-memory setting too.
        Config shared;
        std::error_code ec;
        const bool exists = std::filesystem::exists(config_path_, ec);
        if (ec || (exists && !shared.load(config_path_))) return failed("Cannot read the default interface selection");
        shared.set("ui.name", id);
        if (!shared.save(config_path_)) return failed("Cannot save the default interface selection");
        config_.set("ui.name", id);
        login_view_.default_ui = id;
        if (login_view_.transient || ui::selected_profile_id(login_view_).empty()) login_view_.ui = id;
    }
    ui_selection_error_.clear();
    pending_ui_pack_ = id;
    return true;
}

bool ClientApp::set_video_option(std::string_view name, int value) {
    if (name == "window_mode") {
        int m = std::clamp(value, 0, 2);
        config_.set("display.window_mode", kWindowModes[m]);
        platform::DisplayMode size = parse_resolution(config_.get_string("display.resolution", ""));
        // Back to a window: the size it had before (the window keeps it), not the fullscreen resolution.
        window_.set_mode(static_cast<platform::WindowMode>(m), m == 2 ? size : platform::DisplayMode{});
    } else if (name == "resolution") {
        auto modes = window_.display_modes();
        if (value < 0 || value >= static_cast<int>(modes.size())) return true;
        const platform::DisplayMode& m = modes[static_cast<std::size_t>(value)];
        config_.set("display.resolution", std::format("{}x{}", m.width, m.height));
        if (window_.mode() != platform::WindowMode::Borderless) window_.set_mode(window_.mode(), m);
    } else if (name == "vsync") {
        int v = std::clamp(value, 0, 2);
        config_.set("display.vsync", kVsyncModes[v]);
        vk_.set_vsync(static_cast<render::VkContext::Vsync>(v));
    } else if (name == "max_fps") {
        opts_.max_fps = max_fps_setting(value); // kMaxFpsAuto: just under the display's refresh rate
        config_.set_int("display.max_fps", opts_.max_fps);
    } else if (name == "background_fps") {
        background_fps_ = background_fps_setting(value);
        config_.set_int("display.background_fps", background_fps_);
    } else if (name == "fov") {
        // Degrees across (below an aspect of 2); below 0 the original's 90 units (63.3 degrees).
        float units = value < 0 ? game::kStockFovUnits : std::clamp(static_cast<float>(value), 45.0f, 120.0f) / kDegreesPerFovUnit;
        (iso() ? iso_saved_fov_ : camera_.fov_units) = units; // the isometric camera keeps its own until it is left
        config_.set("display.fov", value < 0 ? std::string() : std::format("{:.2f}", units));
    } else if (name == "ui_name") {
        if (value < 0 || value >= static_cast<int>(ui_packs_.size())) return true;
        select_ui_pack(ui_packs_[static_cast<std::size_t>(value)].id);
        return true; // handled here; the helper separately reports whether the choice was saved and queued
    } else if (name == "ui_scale") {
        config_.set_int("ui.scale", value <= 0 ? 0 : std::clamp(value, 50, 300)); // ui_scale_setting, at the next start
    } else {
        return false;
    }
    save_config_soon();
    return true;
}

void ClientApp::apply_frame_options() {
    vk_.set_vsync(static_cast<render::VkContext::Vsync>(
        index_of(kVsyncModes, 3, config_.get_string("display.vsync", "on"), 1)));
    // --max-fps first; -1 (kMaxFpsAuto) is auto.
    const int max_fps = max_fps_arg_ ? *max_fps_arg_ : config_.get_int("display.max_fps", 0);
    opts_.max_fps = max_fps == kMaxFpsAuto ? kMaxFpsAuto : std::max(0, max_fps); // as read before auto came
    background_fps_ = background_fps_setting(config_.get_int("display.background_fps", kBackgroundFpsDefault));
    float fov = config_float("display.fov", 0.0f);
    (iso() ? iso_saved_fov_ : camera_.fov_units) = fov > 0.0f ? fov : game::kStockFovUnits;
}

std::uint32_t ClientApp::hero_forge_filter() const {
    // Once the Options window has set it, hailstone.ini's mask is the one in force; until then the character
    // library's (the game folder eqclient.ini's ActorNewArmorFilter, default 24), so a filter the original
    // client saved there still governs, and the window opens showing what is actually drawn.
    const int saved = config_.get_int("display.hero_forge_filter", -1);
    if (saved >= 0) return static_cast<std::uint32_t>(saved) & static_cast<std::uint32_t>(game::kNewArmorAllBits);
    return actor_library_ ? actor_library_->new_armor_filter() : 24u;
}

void ClientApp::apply_hero_forge_filter() {
    if (!actor_library_) return;
    if (config_.get_int("display.hero_forge_filter", -1) < 0) return; // never set here: the library's stands
    actor_library_->set_new_armor_filter(hero_forge_filter());
}

void ClientApp::apply_video_options() {
    int mode = index_of(kWindowModes, 3, config_.get_string("display.window_mode", "windowed"), 0);
    // Screenshot runs stay in a window of the size asked for.
    if (mode != 0 && opts_.screenshot.empty())
        window_.set_mode(static_cast<platform::WindowMode>(mode),
                         mode == 2 ? parse_resolution(config_.get_string("display.resolution", "")) : platform::DisplayMode{});
}

bool ClientApp::choose_asset_folder() {
    // A build for a patcher that installs Hailstone in <EverQuest>/hailstone/ starts on that EverQuest folder when
    // nothing saved works (HAILSTONE_ALLOW_IN_EQ_FOLDER); others keep asking.
    // install_dir() ends in a separator (SDL_GetBasePath), so its parent_path() is the folder itself: drop the
    // empty last part first, else the "EverQuest folder" checked is Hailstone's own. Only a folder named as
    // GameDir::kOwnFolder counts, the one name GameDir does not index in the EverQuest folder.
    std::filesystem::path beside;
    if (data_folder_subfolder_allowed()) {
        std::filesystem::path own = platform::install_dir();
        if (!own.has_filename()) own = own.parent_path();
        const std::u8string name = own.filename().u8string();
        if (iequals(std::string_view(reinterpret_cast<const char*>(name.data()), name.size()), GameDir::kOwnFolder))
            beside = own.parent_path();
    }
    AssetFolderResolution r = resolve_asset_folder(opts_.game_dir, config_, {}, platform::data_dir(), beside);
    std::optional<std::filesystem::path> folder;
    if (r.source != AssetFolderSource::Picker) {
        folder = r.path;
        AssetFolderCheck check = validate_asset_folder(r.path);
        if (!check.ok) log::warn("asset folder {}: {}", r.path.string(), describe(check));
        // --game-dir / EQ_GAME_DIR is used as asked; the player is told it holds Hailstone's own files.
        if (std::string why = data_folder_conflict(r.path, platform::data_dir()); !why.empty())
            log::error("asset folder {}: {}", r.path.string(), why);
    } else {
#ifdef __ANDROID__
        // On Android, probe known EverQuest_RoF2 locations automatically and never block startup on a desktop folder
        // picker dialog. If no RoF2 installation is present yet, create the app-external folder and proceed cleanly to
        // the gamepad Login screen.
        const auto candidates = platform::android_rof2_candidates();
        std::filesystem::path fallback_dir;
        for (const auto& candidate : candidates) {
            if (fallback_dir.empty()) fallback_dir = candidate;
            AssetFolderCheck check = validate_asset_folder(candidate);
            if (check.ok) {
                log::info("android asset folder: auto-detected valid RoF2 installation at {}", candidate.string());
                folder = candidate;
                remember_asset_folder(config_, *folder);
                config_.save(config_path_);
                break;
            }
        }
        if (!folder) {
            std::error_code ec;
            if (!fallback_dir.empty()) std::filesystem::create_directories(fallback_dir, ec);
            folder = fallback_dir.empty() ? platform::data_dir() / "EverQuest_RoF2" : fallback_dir;
            log::warn("android asset folder: no RoF2 files found yet. Copy your EverQuest RoF2 folder into {} "
                      "(or /sdcard/Download/EverQuest_RoF2 with All Files Access, or set assets.path in hailstone.ini).",
                      folder->string());
        }
#else
        if (r.reason.empty()) log::info("asset folder: none chosen yet, asking");
        else log::info("asset folder: {} {}", r.reason, r.check.is_directory ? describe(r.check) : "");
        ui::AssetPickerView view;
        view.reason = r.reason;
        view.data_folder = platform::data_dir();
        view.recent = recent_asset_folders(config_);
        if (!r.path.empty()) ui::set_picker_folder(view, r.path.string());
        else if (!view.recent.empty()) ui::set_picker_folder(view, view.recent.front());
        folder = ui::run_asset_picker(window_, vk_, ui_, view, opts_.frames, opts_.screenshot);
        if (view.recent != recent_asset_folders(config_)) config_.set("assets.recent", join_recent_folders(view.recent));
        if (folder) remember_asset_folder(config_, *folder);
        config_.save(config_path_);
        if (!folder) return false;
#endif
    }
    try {
        game_.set_base(*folder);
    } catch (const std::exception& e) {
        log::error("asset folder: {}", e.what());
        return false;
    }
    asset_source_ = r.source;
    log::info("asset folder {}{}", folder->string(),
              r.source == AssetFolderSource::Override ? " (--game-dir / EQ_GAME_DIR)"
              : r.source == AssetFolderSource::Found  ? " (the EverQuest folder Hailstone is in)"
                                                      : "");
    return true;
}

void ClientApp::change_asset_folder_at_login() {
    // Only on the idle login screen: no login, connection or zone holds what the old folder's files gave them.
    if (screen_ != Screen::Login || login_ || conn_ || asset_source_ == AssetFolderSource::Override ||
        !asset_folder_pick_requested(config_))
        return;
    log::info("asset folder: changing it ({} now)", game_.root().string());
    ui::AssetPickerView view;
    view.reason = "Choose the asset folder to play with.";
    view.data_folder = platform::data_dir();
    view.recent = recent_asset_folders(config_);
    view.cancel = true;
    ui::set_picker_folder(view, game_.root().string());
    std::optional<std::filesystem::path> folder = ui::run_asset_picker(window_, vk_, ui_, view);
    if (view.recent != recent_asset_folders(config_)) config_.set("assets.recent", join_recent_folders(view.recent));
    if (view.window_closed) {
        config_.save(config_path_); // assets.pick stays: the picker shows at the next start
        quit_ = true;
        return;
    }
    request_asset_folder_pick(config_, false);
    if (!folder || same_folder(std::filesystem::absolute(*folder), game_.root())) {
        if (folder) remember_asset_folder(config_, *folder);
        config_.save(config_path_);
        refresh_game_folders();
        return;
    }
    switch_asset_folder(*folder);
}

bool ClientApp::switch_asset_folder(const std::filesystem::path& folder) {
    // The folder is remembered only once the game runs with it: one that went away after it was checked (removed,
    // unmounted) leaves assets.path naming the folder in use.
    bool ok = true;
    try {
        game_.set_base(folder);
    } catch (const std::exception& e) {
        log::error("asset folder: {}", e.what());
        ok = false;
    }
    if (ok) remember_asset_folder(config_, folder);
    config_.save(config_path_);
    if (ok) {
        log::info("asset folder {}", game_.root().string());
        apply_classic_folder(); // the classic folder's preferred files depend on the base being live
        reload_server_files();
    }
    refresh_game_folders();
    return ok;
}

void ClientApp::refresh_game_folders() {
    auto& folders = login_view_.game_folders;
    folders.clear();
    login_view_.game_folder_fixed = asset_source_ == AssetFolderSource::Override;
    if (!game_.has_base()) return;
    folders.push_back({game_.root().string(), is_live_asset_folder(game_), true});
    if (login_view_.game_folder_fixed) return;
    for (const std::string& recent : recent_asset_folders(config_)) {
        if (same_folder(recent, game_.root())) continue;
        AssetFolderCheck check = validate_asset_folder(std::filesystem::path(recent));
        folders.push_back({recent, check.live, check.ok});
    }
}

void ClientApp::apply_classic_folder() {
    std::string folder = opts_.classic_dir.empty() ? config_.get_string("assets.classic", "") : opts_.classic_dir;
    std::optional<std::filesystem::path> classic;
    if ((asset_source_ != AssetFolderSource::Override || !opts_.classic_dir.empty()) && !folder.empty()) {
        if (check_classic_folder(folder).ok) classic = std::filesystem::path(folder);
        else log::warn("classic folder {}: no classic zone files there; not used", folder);
    }
    if (classic == game_.classic()) return;
    game_.set_classic(classic, is_live_asset_folder(game_) ? GameDir::PreferRule(classic_preferred_file)
                                                           : GameDir::PreferRule());
    if (classic) log::info("classic folder {}", classic->string());
}

const std::vector<ui::FontFace>& ClientApp::font_faces() const {
    if (!font_faces_) {
        // Hailstone's own fonts/ first (Roboto), so its copy of a face the system also has is the one used; its
        // FontAwesome is an icon font with no letters, so not a face to pick.
        auto dirs = ui::system_font_dirs();
        dirs.insert(dirs.begin(), platform::fonts_dir());
        font_faces_ = ui::scan_font_faces(dirs);
        const std::filesystem::path icons = platform::fonts_dir() / "fontawesome-webfont.ttf";
        std::erase_if(*font_faces_, [&icons](const ui::FontFace& f) { return f.file == icons; });
        log::info("fonts: {} faces in {} folders", font_faces_->size(), dirs.size());
    }
    return *font_faces_;
}

void ClientApp::apply_font_face() {
    std::string face = config_.get_string("ui.font_face", "");
    if (face.empty()) {
        ui_.set_font_face({}, {});
        return;
    }
    ui::FontFiles files = ui::find_font_family(font_faces(), face);
    if (files.regular.empty()) files.regular = files.bold; // a face with only a bold file
    if (files.regular.empty()) log::warn("fonts: no face \"{}\"; the default font stays", face);
    else {
        // As UTF-8: path::string() throws on Windows for a file name the ANSI code page cannot show.
        auto text = [](const std::filesystem::path& p) {
            const std::u8string u = p.u8string();
            return std::string(u.begin(), u.end());
        };
        log::info("fonts: {} ({}{})", face, text(files.regular), files.bold.empty() ? "" : ", " + text(files.bold));
    }
    ui_.set_font_face(files.regular, files.bold);
}

void ClientApp::apply_accessibility() {
    game::set_accessibility(accessibility_);
    ui_.set_min_text_size(static_cast<float>(accessibility_.min_text_size));
}

void ClientApp::apply_plate_font() {
    ui::FontFiles files;
    if (!plate_style_.face.empty()) {
        files = ui::find_font_family(font_faces(), plate_style_.face);
        if (files.regular.empty()) files.regular = files.bold; // a face with only a bold file
        if (files.regular.empty()) log::warn("fonts: no face \"{}\" for the name plates; the UI's font stays", plate_style_.face);
    }
    ui_.set_plate_font(files.regular, files.bold, static_cast<float>(plate_style_.size), plate_style_.bold);
}

static_assert(LightTweaks{}.lamp_light_distance == static_cast<int>(render::kLampLightDistance));

LightTweaks ClientApp::light_tweaks() const {
    return {ambient_light_,       baked_lamp_light_,       lamp_light_distance_,  carried_light_,
            carried_light_reach_, carried_light_stacking_, infravision_strength_, ultravision_strength_};
}

void ClientApp::apply_light_tweaks(const LightTweaks& v) {
    // Through set_display_option, so each is held to its slider's range and saved as the slider saves it.
    set_display_option("ambient_light", v.ambient_light);
    set_display_option("baked_lamp_light", v.baked_lamp_light);
    set_display_option("lamp_light_distance", v.lamp_light_distance);
    set_display_option("carried_light", v.carried_light);
    set_display_option("carried_light_reach", v.carried_light_reach);
    set_display_option("carried_light_stacking", v.carried_light_stacking);
    set_display_option("infravision_strength", v.infravision_strength);
    set_display_option("ultravision_strength", v.ultravision_strength);
}

std::vector<std::string> ClientApp::option_choices(std::string_view name) const {
    std::vector<std::string> out;
    // Light Tweaks (app/light_tweaks.h): each preset, then Custom (the sliders matching none).
    if (name == "light_tweaks") {
        for (const auto& p : kLightTweakPresets) out.emplace_back(p.name);
        out.emplace_back("Custom");
    }
    // Hailstone: the colour-vision modes (game/accessibility.h), in the option's order.
    if (name == "colour_vision")
        for (int i = 0; i < game::kColourVisionModes; ++i)
            out.emplace_back(game::colour_vision_label(static_cast<game::ColourVision>(i)));
    // The texture packs (display.texture_folder): "Off", then each folder of textures/.
    if (name == "texture_pack") {
        out.push_back("Off");
        for (auto& p : assets::texture_pack_names(platform::textures_dir())) out.push_back(std::move(p));
    }
    // The Options window's font list (EnumerateSystemFonts): "Default" (the Arial-class font), then every family.
    if (name == "font_face") {
        out.push_back("Default");
        for (auto& f : ui::font_families(font_faces())) out.push_back(f);
    }
    // The Beep sound (/beep's, audio.beep_sound): the tone, then the short list (beep_sound_featured), then every
    // other sound file of the game folder (the packs' search).
    if (name == "beep_sound") return beep_choices();
    if (name == "beep_sound_featured") {
        const auto& all = beep_choices();
        return std::vector<std::string>(all.begin() + 1, all.begin() + 1 + static_cast<std::ptrdiff_t>(beep_featured_));
    }
    // The name plates' font list: "Same as UI", then every family.
    if (name == "plate_font_face") {
        out.push_back("Same as UI");
        for (auto& f : ui::font_families(font_faces())) out.push_back(f);
    }
    // The upscaler providers installed (render/upscaler_provider.h): the Upscaler choices after FSR 3.1
    // (display_option "upscaler" 4 on), each by its own name once it runs, else by its folder's.
    if (name == "upscaler_providers") {
        const render::UpscalerProvider* running = vk_.upscaler_provider();
        for (const auto& p : upscaler_providers()) out.push_back(running && running->name() == p ? running->label() : p);
    }
    // The asset folder the game runs with (one entry; "asset_folder_pick" changes it on the login screen).
    if (name == "asset_folder") out.push_back(game_.root().string());
    if (name == "ui_name")
        for (const auto& p : ui_packs_) out.push_back(p.name);
    if (name == "ui_name_info") // each one's description and input, as "description\ninput"
        for (const auto& p : ui_packs_) out.push_back(p.description + "\n" + p.input);
    if (name == "resolution")
        for (const auto& m : window_.display_modes())
            out.push_back(m.refresh > 0.0f ? std::format("{} x {} ({:.0f} Hz)", m.width, m.height, m.refresh)
                                           : std::format("{} x {}", m.width, m.height));
    return out;
}

int ClientApp::shared_cache_disk_mib() const {
    const auto now = std::chrono::steady_clock::now();
    if (shared_cache_disk_at_ && now - *shared_cache_disk_at_ < std::chrono::seconds(2)) return shared_cache_disk_mib_;
    shared_cache_disk_at_ = now;
    const auto bytes = SharedFileCache::disk_bytes(shared_cache_dir());
    constexpr std::uint64_t kMib = std::uint64_t{1} << 20;
    shared_cache_disk_mib_ =
        bytes ? static_cast<int>(std::min<std::uint64_t>((*bytes + kMib - 1) / kMib, std::numeric_limits<int>::max()))
              : -1;
    return shared_cache_disk_mib_;
}

std::optional<int> ClientApp::option_value(std::string_view o) const {
    // The game options (game/client_options.h): the character's, so only with a connection.
    if (auto id = game::find_client_option(o)) return conn_ ? std::optional<int>(conn_->client_options().get(*id)) : std::nullopt;
    // The boxes of the character's own state (auto split, auto consent, show helm): once the profile is in.
    if (conn_)
        if (auto v = conn_->character_setting(o)) return v;
    // The pet window's PopupOnPet (COptionsWnd +0x250 shows CPetInfoWnd +0x765): the window keeps it in the UI ini.
    if (o == "pet_window_popup")
        return conn_ && ui_api_ ? ui_api_->window_setting("PetInfoWindow", "popup") : std::nullopt;
    if (auto d = display_option(o)) return d;
    if (auto v = video_option(o)) return v;
    if (auto i = iso_option(o)) return i;
    // Hailstone: the shared asset cache (app/shared_memory_options.h), hailstone.ini's, and what this run started with.
    if (auto v = app::shared_memory_option(config_, o)) return v;
    if (o == "shared_memory_now") return shared_cache_started_mib_ > 0 ? 1 : 0;
    if (o == "shared_memory_cache_mb_now") return shared_cache_started_mib_;
    if (o == "shared_memory_disk_mb") return shared_cache_disk_mib();
    // The hero's forge armour shown (game::kHeroForgeArmorFilters, the original Options Display page's nine):
    // its place in that list for the filter in force (game::hero_forge_armor_index; All when none fits).
    if (o == "hero_forge_armor") return game::hero_forge_armor_index(hero_forge_filter());
    if (o == "pc_names") return pc_names_ ? 1 : 0;
    // Hailstone: the player's own name over its head (game::NameSpriteSwitches), on by default.
    if (o == "own_name") return own_name_ ? 1 : 0;
    // Hailstone: a rider under an illusion still rides (game::WorldState::illusion_mounts), on by default.
    if (o == "illusion_mounts") return config_.get_bool("game.illusion_mounts", true) ? 1 : 0;
    // Hailstone: buff stacking passes over empty effect slots as EQEmu does (GameConnection::set_emu_stacking), on
    // by default.
    if (o == "emu_stacking") return config_.get_bool("game.emu_stacking", true) ? 1 : 0;
    // Hailstone: a proc's cast animation for a spell without one (game::spell_cast_animation), on by default.
    if (o == "cast_animation_fallback") return config_.get_bool("game.cast_animation_fallback", true) ? 1 : 0;
    // Hailstone: auto-inventory tops up pack stacks before an empty worn slot (GameConnection::set_pack_stacks_first),
    // on by default; off is RoF2's order.
    if (o == "pack_stacks_first") return config_.get_bool("game.pack_stacks_first", true) ? 1 : 0;
    // Hailstone: a slot click may put down or swap while casting (GameConnection::set_cast_put_down), on by default;
    // off is RoF2's, every slot click does nothing during the cast.
    if (o == "cast_put_down") return config_.get_bool("game.cast_put_down", true) ? 1 : 0;
    // Hailstone: the right-click menu on other players (game::opens_player_menu), on by default.
    if (o == "player_menu") return player_menu_ ? 1 : 0;
    if (o == "right_click_consider") return right_click_consider_ ? 1 : 0;
    if (o == "right_click_corpse_consider") return right_click_corpse_consider_ ? 1 : 0;
    if (o == "beep_sound") {
        // Its place in option_choices("beep_sound"): 0 the tone, -1 a sound this game folder does not have.
        const std::string sound = config_.get_string("audio.beep_sound", "");
        if (sound.empty()) return 0;
        const auto& choices = beep_choices();
        for (std::size_t i = 1; i < choices.size(); ++i)
            if (game::same_no_case(choices[i], sound)) return static_cast<int>(i);
        return -1;
    }
    if (o == "font_face") {
        // The face's place in option_choices("font_face"): 0 the default, -1 one not in the list.
        std::string face = config_.get_string("ui.font_face", "");
        if (face.empty()) return 0;
        auto choices = option_choices("font_face");
        for (std::size_t i = 1; i < choices.size(); ++i)
            if (game::same_no_case(choices[i], face)) return static_cast<int>(i);
        return -1;
    }
    // The story window's eqclient.ini [News] LastRead (a file time) and Automatic, here hailstone.ini news.*.
    if (o == "news_last_read") return config_.get_int("news.last_read", 0);
    if (o == "news_automatic") return config_.get_bool("news.automatic", false) ? 1 : 0;
    if (o == "npc_names") return npc_names_ ? 1 : 0;
    // Hailstone: NPC names in their consider colour, on by default (draw_nameplates).
    if (o == "con_name_colour") return con_name_colour_ ? 1 : 0;
    // Hailstone: "[Name]" for invisibility versus undead the client knows of, off by default (name_invisibility).
    if (o == "show_invis_undead") return show_invis_undead_ ? 1 : 0;
    // Hailstone: the item comparison in the item tooltips and displays (docs/item-compare.md), and its verdict; on by
    // default. Read by the UI packs only.
    if (o == "item_compare") return config_.get_bool("items.compare", true) ? 1 : 0;
    if (o == "item_compare_verdict") return config_.get_bool("items.compare_verdict", true) ? 1 : 0;
    // Hailstone: the target's name on a dark plate edged in its colour with a bobbing marker (draw_nameplates), on by default.
    if (o == "target_plate_highlight") return target_plate_highlight_ ? 1 : 0;
    // Hailstone: names a nearer name covers fade (draw_nameplates), on by default.
    if (o == "plate_overlap_fade") return plate_overlap_fade_ ? 1 : 0;
    // Hailstone: the target's name is not hidden by walls (draw_nameplates), off by default.
    if (o == "target_plate_through_walls") return target_plate_through_walls_ ? 1 : 0;
    // Hailstone: the name plates' text (game/nameplate_style.h); the face is its place in
    // option_choices("plate_font_face"), 0 the UI's, -1 one not in the list.
    if (auto v = game::plate_style_option(plate_style_, o)) return v;
    // Hailstone: colour_vision, con_labels, min_text_size, screen_effects (game/accessibility.h).
    if (auto v = game::accessibility_option(accessibility_, o)) return v;
    if (o == "plate_font_face") {
        if (plate_style_.face.empty()) return 0;
        auto choices = option_choices("plate_font_face");
        for (std::size_t i = 1; i < choices.size(); ++i)
            if (game::same_no_case(choices[i], plate_style_.face)) return static_cast<int>(i);
        return -1;
    }
    // Hailstone: the hot button states the original leaves out (game/hot_button_state.h), on by default.
    if (o == "hotbutton_extras") return config_.get_bool("ui.hotbutton_extras", true) ? 1 : 0;
    // Hailstone: the layout copy window offered at a character's first entry (app/lua_ui_layout.cpp), on by default.
    if (o == "offer_layout_copy") return config_.get_bool("ui.offer_layout_copy", true) ? 1 : 0;
    // Hailstone: Tab's NPC cycle leaves out players' pets and mercenaries (game/targeting.h), on by default.
    if (o == "tab_skip_pets") return config_.get_bool("target.skip_pets", true) ? 1 : 0;
    // Keep the original line-of-sight key and script option so existing preferences still apply.
    if (o == "tab_line_of_sight" || o == "tab_target_through_walls") {
        const bool require_line_of_sight = config_.get_bool("target.line_of_sight", true);
        return o == "tab_line_of_sight" ? require_line_of_sight : !require_line_of_sight;
    }
    if (o == "tab_target_offscreen") return config_.get_bool("target.offscreen", false) ? 1 : 0;
    // Hailstone: a book spell dropped on a gem that holds another spell memorizes over it (app/lua_ui_spellbook.cpp
    // gem_takes_book_spell), on by default; off, the gem refuses it as the original's does.
    if (o == "replace_gem_spell") return config_.get_bool("spells.replace_gem", true) ? 1 : 0;
    // Hailstone: auto attack stays on past the target's death while the extended target list holds a spawn
    // (net::GameConnection::set_attack_until_xtarget_clear), off by default.
    if (o == "attack_until_xtarget_clear") return config_.get_bool("combat.attack_until_xtarget_clear", false) ? 1 : 0;
    // Hailstone: with no target, an NPC that attacks the player becomes the target
    // (net::GameConnection::set_auto_target_xtarget), on by default.
    if (o == "auto_target_xtarget") return config_.get_bool("combat.auto_target_xtarget", true) ? 1 : 0;
    // Hailstone: off, the attack key and buttons leave the player's heading alone; on (the default) they turn the
    // player to the target as the original does (net::GameConnection::set_face_on_attack).
    if (o == "face_on_attack") return config_.get_bool("combat.face_on_attack", true) ? 1 : 0;
    if (o == "red_con_attack_guard") return config_.get_bool("combat.red_con_attack_guard", false) ? 1 : 0;
    // Hailstone: a camp logs out at once unless the server blocks it (app/fast_camp_option.h), off by default.
    if (auto v = app::fast_camp_option(config_, conn_.get(), o)) return v;
    if (o == "clip_plane") return opts_.clip_plane;
    if (o == "max_camera_distance") return static_cast<int>(std::lround(max_camera_distance_));
    if (o == "mouse_invert_y") return mouse_invert_y_ ? 1 : 0;
    if (o == "mouse_wheel_zoom") return mouse_wheel_zoom_ ? 1 : 0;
    if (o == "mouse_sensitivity") return mouse_sensitivity_;
    if (o.starts_with("gamepad_") && gamepad_)
        if (float scale = gamepad_option_scale(o.substr(8)); scale > 0.0f)
            if (auto v = gamepad_->setting(o.substr(8))) return static_cast<int>(std::lround(*v * scale));
    // 1: the asset-folder picker shows on the login screen, or at the next start (assets.pick); 1: this start's
    // folder came from --game-dir or EQ_GAME_DIR, which the picker does not change.
    if (o == "asset_folder_pick") return asset_folder_pick_requested(config_) ? 1 : 0;
    // The texture pack: its index in option_choices("texture_pack") (0 off; -1 a folder given by path, or a missing
    // one). Hailstone Texture Studio (projecthailstone/hailstone-texstudio, the tool add-on "texstudio",
    // docs/addons.md): 1 when it is installed (setting it starts it), 0 when it is not.
    if (o == "texture_pack")
        return assets::texture_pack_choice(config_.get_string("display.texture_folder", ""),
                                           assets::texture_pack_names(platform::textures_dir()));
    if (o == "texture_studio") return texture_studio_installed() ? 1 : 0;
    if (o == "asset_folder_override") return asset_source_ == AssetFolderSource::Override ? 1 : 0;
    audio::AudioSettings s = audio_ ? audio_->settings() : audio::load_audio_settings(config_);
    if (o == "master") return s.master;
    if (o == "music") return s.music;
    if (o == "effects") return s.effects;
    if (o == "npc_hits") return s.npc_hits;
    // Hailstone: the Individual Sounds volumes (audio/individual_sounds.h).
    if (const audio::IndividualSound* sound = audio::find_individual_sound(o)) return s.individual[sound->group];
    if (o == "realism") return s.realism;
    if (o == "environment") return s.environment ? 1 : 0;
    if (o == "combat_music") return s.combat_music ? 1 : 0;
    if (o == "mute") return s.mute ? 1 : 0;
    if (o == "mute_in_background") return s.mute_in_background ? 1 : 0;
    if (o == "reverb") return s.reverb ? 1 : 0;
    if (o == "reverse_sound") return s.reverse_sound ? 1 : 0;
    return std::nullopt;
}

void ClientApp::set_option_value(std::string_view o, int v) {
    if (auto id = game::find_client_option(o)) {
        if (conn_) conn_->change_client_option(*id, v);
        return;
    }
    if (conn_ && conn_->set_character_setting(o, v)) return;
    if (o == "pet_window_popup") {
        // GeneralPageWndNotification's +0x250: CPetInfoWnd::SetShowOnSummon (only with a pet window).
        if (ui_api_) ui_api_->set_window_setting("PetInfoWindow", "popup", v);
        return;
    }
    if (set_display_option(o, v) || set_video_option(o, v) || set_iso_option(o, v)) return;
    if (app::set_shared_memory_option(config_, o, v)) { // at the next start
        save_config_soon();
        return;
    }
    if (o == "beep_sound") { // kept by name, so another game folder's list does not move it
        const auto& choices = beep_choices();
        if (v < 0 || v >= static_cast<int>(choices.size())) return;
        config_.set("audio.beep_sound", v == 0 ? std::string() : choices[static_cast<std::size_t>(v)]);
        save_config_soon();
        return;
    }
    if (o == "font_face") {
        // GeneralPageWndNotification's font button: the face set and saved (Fonts / Font.<set>.0).
        auto choices = option_choices("font_face");
        if (v < 0 || v >= static_cast<int>(choices.size())) return;
        config_.set("ui.font_face", v == 0 ? std::string() : choices[static_cast<std::size_t>(v)]);
        save_config_soon();
        apply_font_face();
        return;
    }
    if (o == "offer_layout_copy") {
        config_.set_bool("ui.offer_layout_copy", v != 0);
        save_config_soon();
        return;
    }
    if (o == "hotbutton_extras") {
        config_.set_bool("ui.hotbutton_extras", v != 0);
        save_config_soon();
        return;
    }
    if (o == "tab_skip_pets") {
        config_.set_bool("target.skip_pets", v != 0);
        save_config_soon();
        return;
    }
    if (o == "tab_line_of_sight" || o == "tab_target_through_walls") {
        const bool require_line_of_sight = o == "tab_line_of_sight" ? v != 0 : v == 0;
        config_.set_bool("target.line_of_sight", require_line_of_sight);
        save_config_soon();
        return;
    }
    if (o == "tab_target_offscreen") {
        config_.set_bool("target.offscreen", v != 0);
        save_config_soon();
        return;
    }
    if (o == "replace_gem_spell") {
        config_.set_bool("spells.replace_gem", v != 0);
        save_config_soon();
        return;
    }
    if (o == "attack_until_xtarget_clear") {
        config_.set_bool("combat.attack_until_xtarget_clear", v != 0);
        save_config_soon();
        if (conn_) conn_->set_attack_until_xtarget_clear(v != 0);
        return;
    }
    if (o == "auto_target_xtarget") {
        config_.set_bool("combat.auto_target_xtarget", v != 0);
        save_config_soon();
        if (conn_) conn_->set_auto_target_xtarget(v != 0);
        return;
    }
    if (o == "face_on_attack") {
        config_.set_bool("combat.face_on_attack", v != 0);
        save_config_soon();
        if (conn_) conn_->set_face_on_attack(v != 0);
        return;
    }
    if (o == "red_con_attack_guard") {
        config_.set_bool("combat.red_con_attack_guard", v != 0);
        save_config_soon();
        return;
    }
    if (app::set_fast_camp_option(config_, conn_.get(), o, v)) {
        save_config_soon();
        return;
    }
    if (o == "news_last_read" || o == "news_automatic") {
        if (o == "news_last_read") config_.set_int("news.last_read", v);
        else config_.set_bool("news.automatic", v != 0);
        save_config_soon();
        return;
    }
    if (o == "item_compare" || o == "item_compare_verdict") {
        config_.set_bool(o == "item_compare" ? "items.compare" : "items.compare_verdict", v != 0);
        save_config_soon();
        return;
    }
    if (o == "con_name_colour") {
        con_name_colour_ = v != 0;
        config_.set_bool("display.con_name_colour", v != 0);
        save_config_soon();
        return;
    }
    if (o == "show_invis_undead") {
        show_invis_undead_ = v != 0;
        config_.set_bool("display.show_invis_undead", show_invis_undead_);
        save_config_soon();
        return;
    }
    if (o == "plate_overlap_fade") {
        plate_overlap_fade_ = v != 0;
        config_.set_bool("display.plate_overlap_fade", v != 0);
        save_config_soon();
        return;
    }
    if (o == "target_plate_through_walls") {
        target_plate_through_walls_ = v != 0;
        config_.set_bool("display.target_plate_through_walls", v != 0);
        save_config_soon();
        return;
    }
    if (o == "plate_font_face") {
        auto choices = option_choices("plate_font_face");
        if (v < 0 || v >= static_cast<int>(choices.size())) return;
        plate_style_.face = v == 0 ? std::string() : choices[static_cast<std::size_t>(v)];
    }
    if (o == "plate_font_face" || game::set_plate_style_option(plate_style_, o, v)) {
        game::store_plate_style(plate_style_, config_);
        save_config_soon();
        apply_plate_font();
        return;
    }
    if (game::set_accessibility_option(accessibility_, o, v)) {
        game::store_accessibility(accessibility_, config_);
        save_config_soon();
        apply_accessibility();
        return;
    }
    if (o == "target_plate_highlight") {
        target_plate_highlight_ = v != 0;
        config_.set_bool("display.target_plate_highlight", v != 0);
        save_config_soon();
        return;
    }
    if (o == "hero_forge_armor") {
        if (v < 0 || v >= game::kHeroForgeArmorFilterCount) return;
        config_.set_int("display.hero_forge_filter",
                        static_cast<int>(game::kHeroForgeArmorFilters[static_cast<std::size_t>(v)]));
        save_config_soon();
        apply_hero_forge_filter();
        return;
    }
    if (o == "pc_names" || o == "npc_names") {
        (o == "pc_names" ? pc_names_ : npc_names_) = v != 0;
        config_.set_bool(o == "pc_names" ? "display.pc_names" : "display.npc_names", v != 0);
        save_config_soon();
        return;
    }
    if (o == "own_name") {
        own_name_ = v != 0;
        config_.set_bool("display.own_name", own_name_);
        save_config_soon();
        return;
    }
    if (o == "illusion_mounts") {
        config_.set_bool("game.illusion_mounts", v != 0);
        save_config_soon();
        if (conn_) conn_->set_illusion_mounts(v != 0);
        return;
    }
    if (o == "emu_stacking") {
        config_.set_bool("game.emu_stacking", v != 0);
        config_.save(config_path_);
        if (conn_) conn_->set_emu_stacking(v != 0);
        return;
    }
    if (o == "cast_animation_fallback") {
        config_.set_bool("game.cast_animation_fallback", v != 0);
        save_config_soon();
        if (conn_) conn_->set_cast_animation_fallback(v != 0);
        return;
    }
    if (o == "pack_stacks_first") {
        config_.set_bool("game.pack_stacks_first", v != 0);
        save_config_soon();
        if (conn_) conn_->set_pack_stacks_first(v != 0);
        return;
    }
    if (o == "cast_put_down") {
        config_.set_bool("game.cast_put_down", v != 0);
        save_config_soon();
        if (conn_) conn_->set_cast_put_down(v != 0);
        return;
    }
    if (o == "player_menu") {
        player_menu_ = v != 0;
        config_.set_bool("mouse.player_menu", player_menu_);
        save_config_soon();
        return;
    }
    if (o == "right_click_consider") {
        right_click_consider_ = v != 0;
        config_.set_bool("mouse.right_click_consider", right_click_consider_);
        save_config_soon();
        return;
    }
    if (o == "right_click_corpse_consider") {
        right_click_corpse_consider_ = v != 0;
        config_.set_bool("mouse.right_click_corpse_consider", right_click_corpse_consider_);
        save_config_soon();
        return;
    }
    if (o == "mouse_invert_y" || o == "mouse_wheel_zoom") {
        (o == "mouse_invert_y" ? mouse_invert_y_ : mouse_wheel_zoom_) = v != 0;
        config_.set_bool(o == "mouse_invert_y" ? "mouse.invert_y" : "mouse.wheel_zoom", v != 0);
        save_config_soon();
        return;
    }
    if (o == "mouse_sensitivity") {
        mouse_sensitivity_ = std::clamp(v, 0, 20);
        config_.set("mouse.sensitivity", std::to_string(mouse_sensitivity_));
        save_config_soon();
        return;
    }
    if (o.starts_with("gamepad_") && gamepad_)
        if (float scale = gamepad_option_scale(o.substr(8)); scale > 0.0f) {
            gamepad_->set_setting(o.substr(8), static_cast<float>(v) / scale); // saved by Gamepad
            return;
        }
    if (o == "asset_folder_pick") {
        request_asset_folder_pick(config_, v != 0);
        save_config_soon();
        return;
    }
    if (o == "texture_pack") {
        // From the next start (or the character's next zone-in, with its own settings): textures already loaded
        // stay as they are, so the pack changes where the folder is indexed (apply_settings).
        auto value = assets::texture_pack_value(v, assets::texture_pack_names(platform::textures_dir()));
        if (!value) return;
        config_.set("display.texture_folder", *value);
        save_config_soon();
        log::info("texture pack: {} (from the next start)", value->empty() ? "default" : *value);
        return;
    }
    if (o == "texture_studio") {
        if (v == 0) return;
        std::string error;
        if (!start_texture_studio(&error)) log::warn("{}", error);
        return;
    }
    if (o == "clip_plane") {
        // ClipPlane and CDisplay::SetYon: the view distance follows at once.
        opts_.clip_plane = std::clamp(v, 0, 20);
        view_ = game::compute_view_distance(zone_fog_, opts_.clip_plane);
        config_.set("display.clip_plane", std::to_string(opts_.clip_plane));
        save_config_soon();
        return;
    }
    if (o == "max_camera_distance") {
        // Hailstone: how far the mouse wheel zooms out; a camera already farther comes in to it.
        int units = std::clamp(v, kMinCameraZoomSetting, kMaxCameraZoomSetting);
        max_camera_distance_ = static_cast<float>(units);
        camera_distance_ = std::min(camera_distance_, max_camera_distance_);
        config_.set_int("display.max_camera_distance", units);
        save_config_soon();
        return;
    }
    audio::AudioSettings s = audio_ ? audio_->settings() : audio::load_audio_settings(config_);
    int percent = std::clamp(v, 0, 100);
    if (o == "master") s.master = percent;
    else if (o == "music") s.music = percent;
    else if (o == "effects") s.effects = percent;
    else if (o == "npc_hits") s.npc_hits = percent;
    else if (const audio::IndividualSound* sound = audio::find_individual_sound(o)) s.individual[sound->group] = percent;
    else if (o == "realism") s.realism = percent;
    else if (o == "environment") s.environment = v != 0;
    else if (o == "combat_music") s.combat_music = v != 0;
    else if (o == "mute") s.mute = v != 0;
    else if (o == "mute_in_background") s.mute_in_background = v != 0;
    else if (o == "reverb") s.reverb = v != 0;
    else if (o == "reverse_sound") s.reverse_sound = v != 0;
    else return;
    if (audio_) audio_->set_settings(s);
    audio::store_audio_settings(s, config_);
    save_config_soon();
}

render::GpuProfile ClientApp::graphics_profile() const {
    render::GpuProfile gpu = vk_.gpu_profile();
    gpu.cpu_threads = std::thread::hardware_concurrency();
    return gpu;
}

void ClientApp::detect_graphics_at_first_start() {
    if (config_.get(render::kGraphicsTierKey)) return;
    const render::GpuProfile gpu = graphics_profile();
    const std::optional<render::GraphicsTier> applied = render::first_start_graphics(config_, gpu);
    log::info("graphics: {} ({} MiB of its own memory, {} CPU threads) is {}{}", gpu.name, gpu.device_local_bytes >> 20,
              gpu.cpu_threads, render::graphics_tier_name(render::detect_graphics_tier(gpu)),
              applied ? ": its settings applied (a new install)" : "; the settings already there are kept");
    config_.save(config_path_);
}

void ClientApp::apply_settings() {
    find_trail_style_ = game::normalize_find_trail_style(config_.get_int("display.find_trail_style", 0));
    // display.lighting = modern (docs/graphics.md) | smooth (the classic, per pixel) | classic (the original's look);
    // /lighting switches.
    lighting_mode_ = render::parse_lighting_mode(config_.get_string("display.lighting", "modern"))
                         .value_or(render::LightingMode::Modern);
    apply_scene_options();
    // display.view_distance: the modern mode draws this many times further than the original (render::modern_view).
    view_distance_ = std::strtof(config_.get_string("display.view_distance", "2.5").c_str(), nullptr);
    // display.texture_folder: replacement textures (assets/texture_overrides.h), read as each zone loads.
    std::filesystem::path textures =
        assets::texture_folder_setting(config_.get_string("display.texture_folder", ""), platform::textures_dir());
    if (textures != assets::texture_overrides().folder() || !settings_applied_) assets::texture_overrides().set_folder(textures);
    assets::texture_overrides().set_material_maps(config_.get_bool("display.material_maps", true));
    // The built-in extensions' settings (core/extensions.h, docs/extensions.md); before any zone loads with them.
    extensions::configure(config_);
    pc_names_ = config_.get_bool("display.pc_names", true);
    npc_names_ = config_.get_bool("display.npc_names", true);
    con_name_colour_ = config_.get_bool("display.con_name_colour", true);
    show_invis_undead_ = config_.get_bool("display.show_invis_undead", false);
    target_plate_highlight_ = config_.get_bool("display.target_plate_highlight", true);
    plate_overlap_fade_ = config_.get_bool("display.plate_overlap_fade", true);
    target_plate_through_walls_ = config_.get_bool("display.target_plate_through_walls", false);
    own_name_ = config_.get_bool("display.own_name", true);
    player_menu_ = config_.get_bool("mouse.player_menu", true);
    right_click_consider_ = config_.get_bool("mouse.right_click_consider", true);
    right_click_corpse_consider_ = config_.get_bool("mouse.right_click_corpse_consider", true);
    // CEverQuest's constructor: ShowNamesLevel 0..6, anything else 4; ShowSpellEffects 0 / 1, else 1.
    show_names_ = config_.get_int("display.show_names", 4);
    if (show_names_ < 0 || show_names_ > 6) show_names_ = 4;
    spell_effects_ = config_.get_bool("display.spell_effects", true);
    grass_ = config_.get_bool("display.grass", true);
    flora_reach_ = std::clamp(static_cast<float>(config_.get_int("display.flora_distance", static_cast<int>(render::kFloraReach))),
                              render::kFloraReach, render::kMaxFloraReach);
    grass_density_ = render::grass_density_percent(config_.get_int("display.grass_density", 100));
    horizon_hills_ = config_.get_bool("display.horizon_hills", true);
    volumetric_clouds_ = config_.get_bool("display.volumetric_clouds", true);
    ambient_light_ = std::clamp(config_.get_int("display.ambient_light", 100), 0, 100);
    baked_lamp_light_ = std::clamp(config_.get_int("display.baked_lamp_light", 100), 0,
                                   static_cast<int>(render::kMaxBakedLamps * 100.0f));
    carried_light_ = std::clamp(config_.get_int("display.carried_light", 100), 0,
                                static_cast<int>(game::kMaxCarriedLight * 100.0f));
    carried_light_reach_ = std::clamp(config_.get_int("display.carried_light_reach", 100),
                                      static_cast<int>(game::kMinCarriedReach * 100.0f),
                                      static_cast<int>(game::kMaxCarriedReach * 100.0f));
    carried_light_stacking_ = std::clamp(config_.get_int("display.carried_light_stacking",
                                                         LightTweaks{}.carried_light_stacking), 0, 100);
    lamp_light_distance_ = std::clamp(config_.get_int("display.lamp_light_distance",
                                                      static_cast<int>(render::kLampLightDistance)),
                                      static_cast<int>(render::kMinLampLightDistance),
                                      static_cast<int>(render::kMaxLampLightDistance));
    infravision_strength_ = std::clamp(config_.get_int("display.infravision_strength", 100), 0, 100);
    ultravision_strength_ = std::clamp(config_.get_int("display.ultravision_strength", 100), 0, 100);
    edge_fog_ = config_.get_bool("display.zone_fog", true);
    tree_detail_ = std::clamp(config_.get_int("display.tree_detail", 100), 50, 200);
    ring_cues_ = config_.get_bool("display.target_ring_cues", true);
    ring_xray_ = config_.get_bool("display.target_ring_xray", false);
    load_ring_colors();
    shadow_clip_plane_ = std::clamp(config_.get_int("display.shadow_clip_plane", game::kDefaultShadowClipPlane), 0, 100);
    viewport_.reset();
    if (auto text = config_.get("display.viewport")) viewport_ = game::parse_viewport(*text);
    apply_font_face();
    plate_style_ = game::load_plate_style(config_);
    apply_plate_font();
    accessibility_ = game::load_accessibility(config_);
    apply_accessibility();
    actor_clip_plane_ = std::max(config_.get_int("display.actor_clip_plane", game::kDefaultActorClipPlane), 0);
    mouse_invert_y_ = config_.get_bool("mouse.invert_y", false);
    mouse_wheel_zoom_ = config_.get_bool("mouse.wheel_zoom", true);
    max_camera_distance_ = static_cast<float>(
        std::clamp(config_.get_int("display.max_camera_distance", static_cast<int>(kMaxCameraDistance)),
                   kMinCameraZoomSetting, kMaxCameraZoomSetting));
    camera_distance_ = std::min(camera_distance_, max_camera_distance_);
    load_iso_settings(); // the isometric camera's (game/iso_camera.h; /camera, Options)
    mouse_sensitivity_ = std::clamp(config_.get_int("mouse.sensitivity", 10), 0, 20);
    {
        // loadOptions: MousePointerSpeedMod 0..10, anything else 0.
        int speed = config_.get_int("mouse.pointer_speed", 0);
        set_pointer_speed(speed < 0 || speed > 10 ? 0 : speed);
    }
    apply_frame_options();
    opts_.clip_plane = clip_plane_arg_ ? *clip_plane_arg_ : std::clamp(config_.get_int("display.clip_plane", 15), 0, 20);
    settings_applied_ = true;
    // What the start makes later reads its settings as it is made (the renderers, sound, keys, gamepad, connection).
    if (!spell_particles_) return;
    view_ = game::compute_view_distance(zone_fog_, opts_.clip_plane);
    apply_particle_densities();
    if (audio_) audio_->set_settings(audio::load_audio_settings(config_));
    if (actions_ui_) actions_ui_->reload_keymap();
    if (gamepad_) gamepad_->reload();
    if (conn_) apply_connection_settings();
}

void ClientApp::apply_connection_settings() {
    conn_->set_combat_report_range(config_.get_float("combat.report_range", 0.0f)); // unset: RoF2's ranges
    conn_->set_attack_until_xtarget_clear(config_.get_bool("combat.attack_until_xtarget_clear", false));
    conn_->set_auto_target_xtarget(config_.get_bool("combat.auto_target_xtarget", true));
    conn_->set_face_on_attack(config_.get_bool("combat.face_on_attack", true));
    conn_->set_fast_camp(config_.get_bool("game.fast_camp", false));
    conn_->set_send_stop_at_once(config_.get_bool("game.send_stop_at_once", true));
    conn_->set_ground_npcs(config_.get_bool("display.ground_npcs", true));
    conn_->set_illusion_mounts(config_.get_bool("game.illusion_mounts", true));
    conn_->set_emu_stacking(config_.get_bool("game.emu_stacking", true));
    conn_->set_cast_animation_fallback(config_.get_bool("game.cast_animation_fallback", true));
    conn_->set_pack_stacks_first(config_.get_bool("game.pack_stacks_first", true));
    conn_->set_cast_put_down(config_.get_bool("game.cast_put_down", true));
}

void ClientApp::use_character_settings(const std::filesystem::path& character_dir) {
    std::filesystem::path file = character_dir.empty() ? std::filesystem::path() : CharacterFiles{character_dir}.settings();
    if (file == config_.character_path()) return;
    flush_config(); // the Options window's last change belongs to the settings being left
    // A box window's size and place are its character's (set_display_per_character): kept for the character it leaves,
    // as a quit keeps them, before it goes.
    if (opts_.box_child && !config_.character_path().empty() && !opts_.window_size_given) {
        remember_window_geometry();
        config_.save(config_path_);
    }
    if (!config_.attach_character(file)) log::warn("settings: {} could not be read or written", file.string());
    // Dear ImGui's window places follow (the plugins' and scripts' windows): the character's own file, so a box
    // set's windows no longer write over one another's; the shared one outside the world.
    ui_.set_ini_path(file.empty() ? platform::imgui_ini() : CharacterFiles{character_dir}.imgui_ini());
    if (!file.empty()) log::info("settings: the character's, {}", file.string());
    else log::info("settings: hailstone.ini's");
    apply_settings();
    if (opts_.box_child && !file.empty()) apply_character_window();
}

void ClientApp::remember_window_geometry() {
    const platform::WindowGeometry g = window_.geometry();
    config_.set_int("window.x", g.x);
    config_.set_int("window.y", g.y);
    config_.set_int("window.width", g.width);
    config_.set_int("window.height", g.height);
    config_.set_bool("window.maximized", g.maximized);
}

void ClientApp::apply_character_window() {
    const bool own_mode = config_.character_has("display.window_mode");
    const bool own_place = config_.character_has("window.width") && config_.character_has("window.height");
    if (!own_mode && !own_place) return; // (its first entry: the window stays as it is, and is kept as its own at quit)
    if (!opts_.screenshot.empty()) return; // screenshot runs keep the size asked for
    const int mode = index_of(kWindowModes, 3, config_.get_string("display.window_mode", "windowed"), 0);
    if (mode != 0) {
        window_.set_mode(static_cast<platform::WindowMode>(mode),
                         mode == 2 ? parse_resolution(config_.get_string("display.resolution", "")) : platform::DisplayMode{});
        return;
    }
    window_.set_mode(platform::WindowMode::Windowed);
    if (!own_place) return;
    platform::WindowGeometry g;
    g.width = std::max(320, config_.get_int("window.width", 1280));
    g.height = std::max(240, config_.get_int("window.height", 720));
    // (no place of its own: one on no display, which set_geometry leaves alone)
    g.x = config_.get_int("window.x", std::numeric_limits<int>::min());
    g.y = config_.get_int("window.y", std::numeric_limits<int>::min());
    g.maximized = config_.get_bool("window.maximized", false);
    window_.set_geometry(g);
    log::info("box: the window as {} keeps it ({}x{}{})", conn_ ? conn_->character_name() : std::string(), g.width,
              g.height, g.maximized ? ", maximized" : "");
}

bool ClientApp::play_sound_test(std::string_view option) {
    const audio::IndividualSound* sound = audio::find_individual_sound(option);
    if (!sound) return false;
    if (sound->group == audio::SoundGroup::Beep) { // the chosen Beep sound, as /beep plays it
        beep_command({});
        return true;
    }
    static std::uint32_t pick = 0; // a footstep test goes through the walk sounds in turn
    if (audio_) audio_->play_group_2d(test_wave(sound->group, pick++), sound->group);
    return true;
}

// The Beep sound's choices, worked out once per sound system (its game folder's soundassets.txt does not change while
// it runs): the tone; the short list (beep_featured_ of them): the folder's named sounds, then those of kBeepFeatured
// it has, in its spelling; then every other wave file it lists. kBeepFeatured is Hailstone's pick of game sounds that
// work as an alert, not a list of the game's.
const std::vector<std::string>& ClientApp::beep_choices() const {
    static constexpr std::string_view kBeepFeatured[] = {
        "LevelUp.WAV",  "EndQuest.WAV", "Achievement.wav", "BuyItem.WAV", "Button_1.WAV", "Teleport.WAV",
        "BoatBell.WAV", "Chest_Op.WAV", "Spell_1.wav",     "Spell_2.wav", "Spell_3.wav",  "Spell_4.wav",
        "Spell_5.wav",  "thunder1.wav"};
    if (beep_choices_for_ == audio_.get() && !beep_choices_.empty()) return beep_choices_;
    beep_choices_for_ = audio_.get();
    beep_choices_.assign(1, std::string(kBeepTone));
    beep_featured_ = 0;
    if (!audio_) return beep_choices_;
    const std::vector<std::string> files = audio_->sound_files();
    for (auto& n : audio_->named_sounds()) beep_choices_.push_back(std::move(n));
    for (std::string_view want : kBeepFeatured)
        for (const std::string& f : files)
            if (game::same_no_case(f, want)) {
                beep_choices_.push_back(f);
                break;
            }
    beep_featured_ = beep_choices_.size() - 1;
    for (const std::string& f : files) {
        const bool listed = std::any_of(beep_choices_.begin() + 1, beep_choices_.end(),
                                        [&](const std::string& c) { return game::same_no_case(c, f); });
        if (!listed) beep_choices_.push_back(f);
    }
    return beep_choices_;
}

// /beep [sound] (MQ's MacroBeep: Beep(0x500, 250) with nothing given, else PlaySound(file)). With nothing, the Beep
// sound chosen in the options (audio.beep_sound); with a word, the game folder's named sound of that name, or any wave
// file its soundassets.txt lists (a path is cut to its file name: MQ plays any file, Hailstone only the game's own
// sounds). A sound the game folder
// does not have, or the Tone, is MQ's 1280 Hz for 250 ms. All at the Beep volume (audio.beep).
void ClientApp::beep_command(std::string_view args) {
    if (!audio_) return;
    std::string sound = mq::get_arg(args, 1);
    if (const auto cut = sound.find_last_of("/\\"); cut != std::string::npos) sound.erase(0, cut + 1);
    if (sound.empty()) sound = config_.get_string("audio.beep_sound", "");
    if (!sound.empty() && audio_->play_named_group_2d(sound, audio::SoundGroup::Beep)) return;
    audio_->play_tone_2d(kBeepToneHz, kBeepToneMs, audio::SoundGroup::Beep);
}

} // namespace client_internal

} // namespace hailstone::app
