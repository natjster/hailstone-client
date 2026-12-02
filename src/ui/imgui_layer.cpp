#include "ui/imgui_layer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#ifdef __ANDROID__
#include <SDL3/SDL_keyboard.h>
#endif
#include <imgui.h>
#include <imgui_internal.h> // FindWindowByName and the focused window, for the gamepad's focus requests
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

#include "core/log.h"
#include "platform/window.h"
#include "render/vk_context.h"
#include "ui/imgui_vk_textures.h"
#include "ui/lua/lua_host.h"
#include "ui/text_floor.h"

namespace hailstone::ui {

namespace {

void check_vk(VkResult r) {
    if (r != VK_SUCCESS) log::error("imgui vulkan backend: VkResult {}", static_cast<int>(r));
}

// EQ UI fonts 1..6 (the <Font> numbers in the stock XML): Arial at these pixel sizes,
// here the Arial-class font found below.
constexpr std::array<float, 7> kUiFontSizes = {0, 10, 12, 13, 14, 16, 20};
std::array<ImFont*, 7> g_ui_fonts{};
std::uint32_t g_ui_font_revision = 0;
// The font list a chat window's font indexes (/chatfontsize 0..10, CChatWindow::SetChatFont: CXWndManager +0x118):
// EQGraphicsDX9's font table @0x100b2100, Arial at these cell heights, fonts 5, 6 and 10 bold (weight 700; the
// others 100 or 0, drawn regular).
constexpr std::array<float, kChatFonts> kChatFontSizes = {10, 12, 14, 15, 16, 20, 24, 20, 24, 14, 40};
constexpr std::array<bool, kChatFonts> kChatFontBold = {false, false, false, false, false, true, true, false, false, false, true};
std::array<ImFont*, kChatFonts> g_chat_fonts{};
float g_ui_scale = 1.0f; // the display scale the fonts were built for
// The chat tabs' own faces (ImGuiLayer::set_chat_faces), by family in lower case: regular and bold (null: none).
std::map<std::string, std::pair<ImFont*, ImFont*>> g_chat_faces;

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    return out;
}

// The name plates' (ImGuiLayer::set_plate_font).
ImFont* g_plate_font = nullptr;
float g_plate_font_size = 15.0f;
bool g_plate_faux_bold = false;
// The minimum text size in ImGui's pixels (ImGuiLayer::set_min_text_size; ui/text_floor.h); 0 none.
float g_text_floor_px = 0.0f;

// Metric-compatible Arial-class fonts first (plan section 2), then common sans fonts.
// These are plain file paths; a missing file is simply skipped.
constexpr std::array kFontCandidates = {
#ifdef __ANDROID__
    "/system/fonts/Roboto-Regular.ttf",
    "/system/fonts/DroidSans.ttf",
#endif
    "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/liberation-sans/LiberationSans-Regular.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/noto/NotoSans-Regular.ttf",
    "C:/Windows/Fonts/arial.ttf",
    "C:/Windows/Fonts/segoeui.ttf",
    "/System/Library/Fonts/Supplemental/Arial.ttf",
    "/Library/Fonts/Arial.ttf",
};

// Their bold faces, in the same order.
constexpr std::array kBoldFontCandidates = {
#ifdef __ANDROID__
    "/system/fonts/Roboto-Bold.ttf",
    "/system/fonts/DroidSans-Bold.ttf",
#endif
    "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
    "/usr/share/fonts/liberation-sans/LiberationSans-Bold.ttf",
    "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/noto/NotoSans-Bold.ttf",
    "C:/Windows/Fonts/arialbd.ttf",
    "C:/Windows/Fonts/segoeuib.ttf",
    "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
    "/Library/Fonts/Arial Bold.ttf",
};

// A path as UTF-8, which ImGui's file functions take (they widen it on Windows). path::string() would be in the
// ANSI code page there, and throws for a name that page cannot show.
std::string utf8(const std::filesystem::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

std::filesystem::path find_font(const std::filesystem::path& wanted) {
    std::error_code ec;
    if (!wanted.empty()) {
        if (std::filesystem::is_regular_file(wanted, ec)) return wanted;
        log::warn("UI font {} not found", utf8(wanted));
    }
    for (const char* p : kFontCandidates)
        if (std::filesystem::is_regular_file(p, ec)) return p;
    return {};
}

// The bold face going with `regular` (one of kFontCandidates), if there is one.
std::filesystem::path find_bold_font(const std::filesystem::path& regular) {
    std::error_code ec;
    for (std::size_t i = 0; i < kFontCandidates.size(); ++i)
        if (regular == kFontCandidates[i] && std::filesystem::is_regular_file(kBoldFontCandidates[i], ec))
            return kBoldFontCandidates[i];
    return {};
}

} // namespace

ImFontConfig detail::ui_font_config() {
    // Since ImGui 1.92 glyphs are rasterised on demand, at the density the backend reports
    // (io.DisplayFramebufferScale), so there are no glyph ranges to give and no per-font density.
    return ImFontConfig();
}

void detail::switch_ini_settings(std::string& ini_path, const std::string& to) {
    if (to == ini_path) return;
    ImGuiIO& io = ImGui::GetIO();
    if (GImGui->SettingsLoaded) {
        if (!ini_path.empty()) ImGui::SaveIniSettingsToDisk(ini_path.c_str());
        io.WantSaveIniSettings = false;
        std::error_code ec;
        const std::filesystem::path file(std::u8string(to.begin(), to.end()));
        if (!to.empty() && std::filesystem::is_regular_file(file, ec)) {
            ImGui::ClearIniSettings();
            ImGui::LoadIniSettingsFromDisk(to.c_str());
        } else {
            ImGui::MarkIniSettingsDirty(); // (the places in memory, written to the new file at ImGui's next save)
        }
    }
    ini_path = to;
    io.IniFilename = ini_path.empty() ? nullptr : ini_path.c_str();
}

void detail::add_bundled_fonts(ImFontAtlas& atlas, const std::filesystem::path& dir, float scale) {
    if (dir.empty()) return;
    std::error_code ec;
    const std::filesystem::path roboto = dir / "Roboto-Regular.ttf";
    const std::filesystem::path awesome = dir / "fontawesome-webfont.ttf";
    if (!std::filesystem::is_regular_file(roboto, ec)) return;
    const bool icons = std::filesystem::is_regular_file(awesome, ec);
    // FontAwesome 4.7's glyphs (ICON_MIN_FA .. ICON_MAX_FA), so none of Roboto's own is replaced.
    static constexpr ImWchar kIconRanges[] = {0xf000, 0xf2e0, 0};
    const auto add = [&](const char* name, float size) {
        ImFontConfig cfg = ui_font_config();
        std::snprintf(cfg.Name, sizeof cfg.Name, "%s", name);
        if (!atlas.AddFontFromFileTTF(utf8(roboto).c_str(), std::round(size * scale), &cfg) || !icons) return;
        // MQ's faConfig: merged, at 14 px into the 16 px font, each icon at least 14 px wide.
        ImFontConfig fa = ui_font_config();
        std::snprintf(fa.Name, sizeof fa.Name, "%s", "FontAwesome");
        fa.MergeMode = true;
        const float icon_size = std::round(size * 14.0f / 16.0f * scale);
        fa.GlyphMinAdvanceX = icon_size;
        atlas.AddFontFromFileTTF(utf8(awesome).c_str(), icon_size, &fa, kIconRanges);
    };
    add(kRobotoFontName, 16.0f);
    add(kRobotoLargeFontName, 22.0f);
}

bool detail::build_ui_font_atlas(ImFontAtlas& atlas) {
    // The built-in font and some custom faces lack curly quotes. Let those faces draw straight quotes while
    // keeping the original characters in the chat line, clipboard and log.
    static constexpr std::pair<ImWchar, ImWchar> quote_fallbacks[] = {
        {0x2018, '\''}, {0x2019, '\''}, {0x201c, '"'}, {0x201d, '"'},
    };
    for (ImFont* font : atlas.Fonts) {
        // A face the rasteriser cannot parse has no glyph for anything; the atlas no longer reports that when it is
        // built (there is no build step), so ask the font itself.
        if (!font->IsGlyphInFont('A') && !font->IsGlyphInFont(' ')) return false;
        for (const auto& [curly, straight] : quote_fallbacks) {
            if (!font->IsGlyphInFont(curly) && font->IsGlyphInFont(straight)) font->AddRemapCodepoint(curly, straight);
        }
    }
    return true;
}

namespace {
void clear_ui_interaction() {
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (!g) return;
    ImGuiIO& io = ImGui::GetIO();
    io.ClearEventsQueue();
    io.ClearInputKeys();
    io.ClearInputMouse();
    ImGui::ClearActiveID();
    ImGui::ClearDragDrop();
    // Drop keyboard focus without FocusWindow's popup-closing side effect: confirmations remain open.
    ImGui::SetNavWindow(nullptr);
    g->NavId = 0;
    g->NavFocusScopeId = 0;
    ImGui::NavMoveRequestCancel();
    ImGui::SetNavCursorVisible(false);
    g->MovingWindow = nullptr;
    g->NavActivateId = g->NavActivateDownId = g->NavActivatePressedId = g->NavNextActivateId = 0;
    g->NavNextActivateFlags = ImGuiActivateFlags_None;
    g->WantCaptureMouseNextFrame = g->WantCaptureKeyboardNextFrame = -1;
    g->WantTextInputNextFrame = 0;
    g->PlatformImeData.WantVisible = false;
    io.WantCaptureMouse = io.WantCaptureKeyboard = io.WantTextInput = false;
}
void clear_ui_draw_data() {
    if (ImGuiContext* g = ImGui::GetCurrentContext())
        for (ImGuiViewportP* viewport : g->Viewports) viewport->DrawDataP.Clear();
}
} // namespace

void detail::ImGuiVisibility::set_visible(bool visible) {
    if (visible_ == visible) return;
    visible_ = visible;
    clear_ui_interaction();
    clear_ui_draw_data();
    if (ImGui::GetCurrentContext()) ImGui::GetIO().SetAppAcceptingEvents(visible);
}

void detail::ImGuiVisibility::prepare_input() {
    if (visible_ || !ImGui::GetCurrentContext()) return;
    clear_ui_interaction();
    ImGui::GetIO().SetAppAcceptingEvents(false);
}

bool detail::ImGuiVisibility::finish_frame(bool render) {
    if (visible_ && render) {
        ImGui::Render();
        return true;
    }
    ImGui::EndFrame();
    clear_ui_draw_data();
    if (!visible_) clear_ui_interaction();
    return false;
}

bool detail::ImGuiVisibility::wants_mouse() const {
    return visible_ && ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureMouse;
}
bool detail::ImGuiVisibility::wants_keyboard(int requested) const {
    return visible_ && ImGui::GetCurrentContext() && keyboard_for_ui(requested);
}

ImGuiLayer::ImGuiLayer(platform::Window& window, render::VkContext& vk, const ImGuiLayerDesc& desc)
    : window_(window), vk_(vk) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    // The client's own windows keep their places (ImGui saves them every few seconds and at the end).
    ini_path_ = utf8(desc.ini_path);
    bundled_fonts_dir_ = desc.bundled_fonts_dir;
    io.IniFilename = ini_path_.empty() ? nullptr : ini_path_.c_str();
    // No keyboard navigation: as in the original, the keyboard stays the game's after a click on a window (with it
    // on, a focused window took every key, and Space / Enter pressed its last clicked button). Only an edit box
    // being typed in or a modal dialog keeps the keys, not a widget the mouse holds (keyboard_for_ui); Tab still
    // moves between fields.

    scale_ = desc.scale_override > 0.0f ? desc.scale_override : window_.content_scale();
    g_ui_scale = scale_;
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 4.0f;
    style.FrameRounding = 3.0f;
    style.ScaleAllSizes(scale_);

    font_size_ = desc.font_size;
    font_path_ = desc.font_path;
    build_fonts();
    // Script windows (ui/lua) rely on ImGui's error recovery to close what a failed script left open.
    io.ConfigErrorRecovery = true;
    io.ConfigErrorRecoveryEnableAssert = false;
    io.ConfigErrorRecoveryEnableTooltip = true;
    configure_keys();

    if (!ImGui_ImplSDL3_InitForVulkan(window_.sdl_window())) throw std::runtime_error("ImGui_ImplSDL3_InitForVulkan failed");
    window_.set_event_listener([](const SDL_Event& ev) { ImGui_ImplSDL3_ProcessEvent(&ev); });
    // The gamepad is the window's (platform::Window opens it): the backend gets it only in menu mode
    // (apply_pad_navigation), never opening pads itself.
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, nullptr, 0);

    // The backend's own textures (the font atlas, made again as it grows). The client's (item icon sheets, spell
    // icons, the stock UI art the Lua windows draw, browser tabs) come from pools of their own that grow as they fill
    // (ui/imgui_vk_textures.h).
    constexpr std::uint32_t kBackendSets = 32;

    // The UI draws in the frame's overlay pass (render::VkContext::begin_overlay):
    // the swapchain image, one sample, no depth.
    color_format_ = vk_.color_format(); // the backend keeps a pointer to it
    min_image_count_ = vk_.min_image_count();
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = VK_API_VERSION_1_3;
    info.Instance = vk_.instance();
    info.PhysicalDevice = vk_.physical_device();
    info.Device = vk_.device();
    info.QueueFamily = vk_.queue_family();
    info.Queue = vk_.queue();
    info.DescriptorPoolSize = kBackendSets; // the backend makes its own pool (image and sampler descriptors, split in 1.92)
    info.PipelineCache = vk_.pipeline_cache();
    info.MinImageCount = min_image_count_;
    // Vertex buffers rotate per RenderDrawData call; at least one per frame in flight.
    info.ImageCount = std::max({vk_.image_count(), render::VkContext::kFramesInFlight, min_image_count_});
    info.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    info.PipelineInfoMain.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    info.PipelineInfoMain.PipelineRenderingCreateInfo.pColorAttachmentFormats = &color_format_;
    info.CheckVkResultFn = check_vk;
    if (!ImGui_ImplVulkan_Init(&info)) throw std::runtime_error("ImGui_ImplVulkan_Init failed");
    init_imgui_textures(vk_.device());
}

ImGuiLayer::~ImGuiLayer() {
    vk_.wait_idle();
    shutdown_imgui_textures();
    window_.set_event_listener({});
    ImGui_ImplVulkan_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
}

void ImGuiLayer::build_fonts() {
    ++g_ui_font_revision;
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    // The next frame takes its base size from the new atlas's first font, as the first frame did: ImGui keeps the size
    // it read then, so a font built at another size (the minimum text size) would otherwise not show.
    ImGui::GetStyle().FontSizeBase = 0.0f;
    g_ui_fonts.fill(nullptr);
    g_chat_fonts.fill(nullptr);
    g_chat_faces.clear();
    g_plate_font = nullptr;
    g_text_floor_px = std::round(min_text_points_ * scale_);
    g_plate_font_size = floor_text_px(std::round(plate_size_ * scale_), g_text_floor_px);
    g_plate_faux_bold = false;
    const ImFontConfig cfg = detail::ui_font_config();
    float size = floor_text_px(std::round(font_size_ * scale_), g_text_floor_px);
    // The face set (set_font_face) when its file is there, else the Arial-class font found.
    std::filesystem::path font, bold;
    try {
        std::error_code ec;
        font = !face_.empty() && std::filesystem::is_regular_file(face_, ec) ? face_ : find_font(font_path_);
#ifdef __ANDROID__
        if (font.empty() && !bundled_fonts_dir_.empty()) {
            const std::filesystem::path bundled_roboto = bundled_fonts_dir_ / "Roboto-Regular.ttf";
            if (std::filesystem::is_regular_file(bundled_roboto, ec)) font = bundled_roboto;
        }
#endif
        bold = font == face_ ? face_bold_ : find_bold_font(font);
        if (bold.empty() || !std::filesystem::is_regular_file(bold, ec)) bold = font;
    } catch (const std::exception& e) {
        // A saved face that cannot be used must not stop every start: the built-in font stands in.
        log::warn("UI font: {}; using the built-in font", e.what());
        font.clear();
        bold.clear();
    }
    auto use_default = [&] {
        io.Fonts->Clear();
        g_ui_fonts.fill(nullptr);
        g_chat_fonts.fill(nullptr);
        g_plate_font = nullptr;
        g_plate_faux_bold = plate_bold_;
        ImFontConfig def = cfg;
        def.SizePixels = floor_text_px(std::round(13.0f * scale_), g_text_floor_px);
        io.Fonts->AddFontDefault(&def);
        detail::add_bundled_fonts(*io.Fonts, bundled_fonts_dir_, scale_);
        add_chat_faces();
        detail::build_ui_font_atlas(*io.Fonts);
        log::debug("UI font: built-in, scale {:.2f}", scale_);
    };
    ImFont* loaded = nullptr;
    if (!font.empty()) loaded = io.Fonts->AddFontFromFileTTF(utf8(font).c_str(), size, &cfg);
    if (!loaded) {
        use_default();
        return;
    }
    log::debug("UI font: {} at {:.0f} px, scale {:.2f}", utf8(font), size, scale_);

    {
        for (std::size_t i = 1; i < kUiFontSizes.size(); ++i) {
            g_ui_fonts[i] = io.Fonts->AddFontFromFileTTF(utf8(font).c_str(), std::round(kUiFontSizes[i] * scale_),
                                                         &cfg);
        }
        for (std::size_t i = 0; i < kChatFonts; ++i) {
            const std::filesystem::path& file = kChatFontBold[i] ? bold : font;
            g_chat_fonts[i] = io.Fonts->AddFontFromFileTTF(utf8(file).c_str(),
                                                           std::round(kChatFontSizes[i] * scale_), &cfg);
        }
        // The name plates': their own face when its file is there, else the UI's; its bold file when bold is asked
        // for, else the regular one struck twice (plate_font_faux_bold).
        std::error_code ec;
        const bool own = !plate_face_.empty() && std::filesystem::is_regular_file(plate_face_, ec);
        const std::filesystem::path& regular = own ? plate_face_ : font;
        std::filesystem::path plate_bold = own ? plate_face_bold_ : (bold == font ? std::filesystem::path() : bold);
        if (!plate_bold.empty() && !std::filesystem::is_regular_file(plate_bold, ec)) plate_bold.clear();
        const std::filesystem::path& file = plate_bold_ && !plate_bold.empty() ? plate_bold : regular;
        g_plate_faux_bold = plate_bold_ && plate_bold.empty();
        g_plate_font = io.Fonts->AddFontFromFileTTF(utf8(file).c_str(), g_plate_font_size, &cfg);
    }
    detail::add_bundled_fonts(*io.Fonts, bundled_fonts_dir_, scale_);
    add_chat_faces();
    // A file that reads but is not a font the rasteriser can parse fails here, not when the texture is made.
    if (!detail::build_ui_font_atlas(*io.Fonts)) {
        log::warn("UI font {} could not be built; using the built-in font", utf8(font));
        use_default();
    }
}

void ImGuiLayer::set_font_face(const std::filesystem::path& regular, const std::filesystem::path& bold) {
    if (regular == face_ && bold == face_bold_) return;
    face_ = regular;
    face_bold_ = bold;
    fonts_dirty_ = true;
}

void ImGuiLayer::set_chat_faces(std::vector<ChatFaceFiles> faces) {
    if (faces == chat_faces_) return;
    chat_faces_ = std::move(faces);
    fonts_dirty_ = true;
}

// Each at the UI font's size (a chat tab pushes it at its chat font's). A file the rasteriser cannot parse has no
// glyph for anything: taken out again, so one bad face never costs the whole UI its fonts (build_ui_font_atlas).
void ImGuiLayer::add_chat_faces() {
    ImGuiIO& io = ImGui::GetIO();
    const ImFontConfig cfg = detail::ui_font_config();
    const float size = std::round(font_size_ * scale_);
    auto add = [&](const std::filesystem::path& file, const std::string& name) -> ImFont* {
        std::error_code ec;
        if (file.empty() || !std::filesystem::is_regular_file(file, ec)) return nullptr;
        ImFontConfig c = cfg;
        std::snprintf(c.Name, sizeof c.Name, "%s", name.c_str());
        ImFont* font = io.Fonts->AddFontFromFileTTF(utf8(file).c_str(), size, &c);
        if (font && !font->IsGlyphInFont('A') && !font->IsGlyphInFont(' ')) {
            log::warn("chat font {} could not be read; that tab draws in the UI font", utf8(file));
            io.Fonts->RemoveFont(font);
            return nullptr;
        }
        return font;
    };
    for (const ChatFaceFiles& face : chat_faces_) {
        ImFont* regular = add(face.regular, "Chat: " + face.family);
        if (!regular) continue;
        g_chat_faces[lower_ascii(face.family)] = {regular, add(face.bold, "Chat: " + face.family + " Bold")};
    }
}

void ImGuiLayer::set_plate_font(const std::filesystem::path& regular, const std::filesystem::path& bold, float size,
                                bool bold_face) {
    if (regular == plate_face_ && bold == plate_face_bold_ && size == plate_size_ && bold_face == plate_bold_) return;
    plate_face_ = regular;
    plate_face_bold_ = bold;
    plate_size_ = size;
    plate_bold_ = bold_face;
    fonts_dirty_ = true;
}

void ImGuiLayer::set_ini_path(const std::filesystem::path& path) { pending_ini_ = utf8(path); }

void ImGuiLayer::set_min_text_size(float points) {
    points = std::max(points, 0.0f);
    if (points == min_text_points_) return;
    min_text_points_ = points;
    set_text_floor_px(std::round(min_text_points_ * scale_));
    fonts_dirty_ = true; // the UI and name plate fonts are built no smaller
}

void ImGuiLayer::new_frame() {
    if (frame_open_) end_frame_without_render();
    if (pending_ini_) {
        detail::switch_ini_settings(ini_path_, *pending_ini_);
        pending_ini_.reset();
    }
    if (fonts_dirty_) {
        // The UI font changed (/fontface): the atlas built again, its texture made again by the backend's NewFrame.
        fonts_dirty_ = false;
        vk_.wait_idle();
        build_fonts();
    }
    std::uint32_t min_images = vk_.min_image_count();
    if (min_images != min_image_count_) {
        min_image_count_ = min_images;
        ImGui_ImplVulkan_SetMinImageCount(min_images);
    }
    ImGui_ImplVulkan_NewFrame();
    apply_pad_navigation();
    ImGui_ImplSDL3_NewFrame();
    feed_pad_pointer();
    if (mouse_locked_) {
        // set_mouse_locked: this frame's presses and wheel turns are dropped before ImGui sees them.
        ImVector<ImGuiInputEvent>& q = GImGui->InputEventsQueue;
        for (int i = 0; i < q.Size;) {
            const ImGuiInputEvent& e = q[i];
            if ((e.Type == ImGuiInputEventType_MouseButton && e.MouseButton.Down) || e.Type == ImGuiInputEventType_MouseWheel)
                q.erase(q.Data + i);
            else
                ++i;
        }
    }
    visibility_.prepare_input();
    // Minimized (or not sized yet) the display is 0 x 0: ImGui would pull every window onto that empty screen, and
    // the UI ini would keep those places. The last real size stands in until the window is back.
    ImGuiIO& io = ImGui::GetIO();
    if (window_.minimized() || io.DisplaySize.x < 64.0f || io.DisplaySize.y < 64.0f) {
        if (last_w_ > 0.0f) io.DisplaySize = ImVec2(last_w_, last_h_);
    } else {
        last_w_ = io.DisplaySize.x;
        last_h_ = io.DisplaySize.y;
    }
    keyboard_request_ = GImGui->WantCaptureKeyboardNextFrame; // (NewFrame applies it to io, then clears it)
    keep_tab_from_windows();
    ImGui::NewFrame();
    visibility_.prepare_input();
    frame_open_ = true;
    // The pad's X (ImGui's "menu" key) is the windows' own shortcut (use, take, none, ...; the Lua windows read it from
    // hs.gamepad). Held, ImGui would start its window switcher (a list of every window, the focus moved on release)
    // and, tapped, toggle the menu layer. Locked to an owner (from the frame it goes down until it is let go), ImGui's
    // navigation does not see it; the on-screen keyboard asks for it with that owner.
    ImGui::SetKeyOwner(ImGuiKey_GamepadFaceLeft, ImHashStr("##PadX"), ImGuiInputFlags_LockUntilRelease);
    if (!focus_request_.empty()) {
        if (ImGui::FindWindowByName(focus_request_.c_str())) {
            ImGui::SetWindowFocus(focus_request_.c_str());
            ImGui::SetNavCursorVisible(true);
            focus_request_.clear();
        } else if (++focus_frames_ > 120) {
            log::debug("gamepad: no window '{}' took the focus", focus_request_);
            focus_request_.clear();
        }
    }
}

void ImGuiLayer::apply_pad_navigation() {
    ImGuiIO& io = ImGui::GetIO();
    // Called before the backend's frame: a pad the window closed (unplugged) is taken back from it first.
    SDL_Gamepad* pad = pad_nav_ ? window_.sdl_gamepad() : nullptr;
    if (pad != nav_pad_) {
        ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, pad ? &pad : nullptr, pad ? 1 : 0);
        nav_pad_ = pad;
    }
    if (pad_nav_ == pad_nav_applied_) return;
    pad_nav_applied_ = pad_nav_;
    if (pad_nav_) {
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
        return;
    }
    // Off: the backend stops updating the pad's keys, so whatever was held is let go here.
    io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    for (int k = ImGuiKey_GamepadStart; k <= ImGuiKey_GamepadRStickDown; ++k)
        io.AddKeyAnalogEvent(static_cast<ImGuiKey>(k), false, 0.0f);
}

void ImGuiLayer::feed_pad_pointer() {
    ImGuiIO& io = ImGui::GetIO();
    const platform::Window::PadPointer& p = window_.pad_pointer();
    const platform::Window::FastPointer& fast = window_.fast_pointer();
    // ImGui draws the pointer itself (the backend hides the system's), so it shows where the pad put it, or the
    // window's own cursor (Window::set_pointer_speed) is.
    io.MouseDrawCursor = p.active || fast.active;
    if (fast.active && !p.active) {
        io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
        io.AddMousePosEvent(fast.x, fast.y);
    }
    if (p.active) {
        // After the backend's frame: its own place for the mouse (the system's) comes first and this one wins.
        io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
        io.AddMousePosEvent(p.x, p.y);
        if (p.wheel != 0.0f) io.AddMouseWheelEvent(0.0f, p.wheel);
    }
    const bool left = p.active && p.left, right = p.active && p.right;
    if (left != pointer_left_) io.AddMouseButtonEvent(ImGuiMouseButton_Left, left);
    if (right != pointer_right_) io.AddMouseButtonEvent(ImGuiMouseButton_Right, right);
    pointer_left_ = left;
    pointer_right_ = right;
}

void ImGuiLayer::request_window_focus(std::string name) {
    if (!visible()) return;
    std::erase(pad_windows_, name);
    pad_windows_.push_back(name);
    focus_request_ = std::move(name);
    focus_frames_ = 0;
}

bool ImGuiLayer::pad_window_open() {
    if (!visible()) return false;
    // Between frames: a window drawn in the last frame is Active (its Begin ran) until the next NewFrame.
    const std::string top = pad_windows_.empty() ? std::string() : pad_windows_.back();
    std::erase_if(pad_windows_, [](const std::string& name) {
        const ImGuiWindow* w = ImGui::FindWindowByName(name.c_str());
        return !w || !(w->Active || w->WasActive);
    });
    // The window on top closed (a Tip over the merchant): the pad window under it takes the focus at once, so the
    // pad's next button goes to it rather than only giving it the focus back.
    if (!pad_windows_.empty() && pad_windows_.back() != top && focus_request_.empty())
        request_window_focus(pad_windows_.back());
    return !pad_windows_.empty();
}

bool detail::pad_window_has_focus(const char* name) {
    const ImGuiContext* g = ImGui::GetCurrentContext();
    if (!g || !g->NavWindow) return false;
    ImGuiWindow* tracked = ImGui::FindWindowByName(name);
    return tracked && ImGui::IsWindowChildOf(g->NavWindow, tracked, true);
}

bool ImGuiLayer::pad_window_focused() const {
    return visible() && !pad_windows_.empty() && detail::pad_window_has_focus(pad_windows_.back().c_str());
}

std::string ImGuiLayer::pad_focus_window() const {
    if (!visible()) return {};
    if (!focus_request_.empty()) return focus_request_;
    const ImGuiContext* g = ImGui::GetCurrentContext();
    return g && g->NavWindow ? std::string(g->NavWindow->RootWindow->Name) : std::string();
}

void ImGuiLayer::refocus_pad_window() {
    if (!visible()) return;
    if (!pad_windows_.empty() && focus_request_.empty()) request_window_focus(pad_windows_.back());
}

std::string ImGuiLayer::debug_state() const {
    const ImGuiContext* g = ImGui::GetCurrentContext();
    if (!g) return "no context";
    const ImGuiIO& io = ImGui::GetIO();
    char buf[768];
    std::snprintf(buf, sizeof buf,
                  "nav window '%s', nav id %08x, active id %08x, nav cursor %d, nav active %d, nav visible %d, "
                  "pad nav %d, has gamepad %d, wants mouse %d, wants keyboard %d, text input %d, dpad down %d (owner "
                  "%08x), nav move dir %d, nav init %d, nav layer %d, items in nav window %d",
                  g->NavWindow ? g->NavWindow->Name : "", g->NavId, g->ActiveId, g->NavCursorVisible ? 1 : 0,
                  io.NavActive ? 1 : 0, io.NavVisible ? 1 : 0,
                  (io.ConfigFlags & ImGuiConfigFlags_NavEnableGamepad) ? 1 : 0,
                  (io.BackendFlags & ImGuiBackendFlags_HasGamepad) ? 1 : 0, io.WantCaptureMouse ? 1 : 0,
                  io.WantCaptureKeyboard ? 1 : 0, io.WantTextInput ? 1 : 0, ImGui::IsKeyDown(ImGuiKey_GamepadDpadDown) ? 1 : 0,
                  ImGui::GetKeyOwner(ImGuiKey_GamepadDpadDown), static_cast<int>(g->NavMoveDir),
                  g->NavInitRequest ? 1 : 0, static_cast<int>(g->NavLayer),
                  g->NavWindow ? g->NavWindow->DC.NavLayersActiveMask : -1);
    std::string out = buf;
    out += "; pad windows";
    for (const auto& w : pad_windows_) out += " '" + w + "'";
    return out;
}

void ImGuiLayer::render(const render::FrameInfo& frame) {
    vk_.begin_overlay(frame);
    if (!frame_open_) return;
    const bool draw = visibility_.finish_frame(true);
    frame_open_ = false;
#ifdef __ANDROID__
    if (SDL_Window* sdl_win = window_.sdl_window()) {
        const bool want = visible() && ImGui::GetIO().WantTextInput;
        if (want != android_text_input_) {
            android_text_input_ = want;
            if (want) {
                if (!SDL_TextInputActive(sdl_win)) SDL_StartTextInput(sdl_win);
            } else {
                if (SDL_TextInputActive(sdl_win)) SDL_StopTextInput(sdl_win);
            }
        }
    }
#endif
    if (!draw) return;
    ImDrawData* data = ImGui::GetDrawData();
    if (data->DisplaySize.x <= 0.0f || data->DisplaySize.y <= 0.0f) return;
    // The backend sets its own viewport and scissor, replacing the frame's Y-flipped viewport.
    ImGui_ImplVulkan_RenderDrawData(data, frame.cmd);
}

void ImGuiLayer::end_frame_without_render() {
    if (!frame_open_) return;
    (void)visibility_.finish_frame(false);
    frame_open_ = false;
#ifdef __ANDROID__
    if (android_text_input_) {
        android_text_input_ = false;
        if (SDL_Window* sdl_win = window_.sdl_window(); sdl_win && SDL_TextInputActive(sdl_win))
            SDL_StopTextInput(sdl_win);
    }
#endif
}

void ImGuiLayer::set_visible(bool visible) {
    const bool changed = visible != visibility_.visible();
    visibility_.set_visible(visible);
    if (changed) {
        keyboard_request_ = -1;
        focus_request_.clear();
        focus_frames_ = 0;
        pad_windows_.clear();
    }
}
bool ImGuiLayer::wants_mouse() const { return visibility_.wants_mouse(); }
bool ImGuiLayer::wants_keyboard() const { return visibility_.wants_keyboard(keyboard_request_); }

void configure_keys() { ImGui::GetIO().ConfigMacOSXBehaviors = false; }

void keep_tab_from_windows() {
    // ImGui's tabbing is always on (NavUpdateCreateTabbingRequest, whatever ImGuiConfigFlags_NavEnableKeyboard says)
    // and, with no item active, a Tab focuses the first field of the focused window: the chat's input took the keys
    // from a Tab meant for the game. Owned for the frame, the press is not ImGui's navigation's (it tests for no
    // owner), while ImGui::IsKeyPressed (any owner: a browser page's keys) still sees it. A field being typed in
    // leaves Tab alone, so it still moves to the next field.
    if (GImGui->ActiveId == 0) ImGui::SetKeyOwner(ImGuiKey_Tab, ImHashStr("##GameTab"));
}

bool keyboard_for_ui(int requested) {
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.WantCaptureKeyboard) return false;
    if (requested == 1 || io.WantTextInput || ImGui::GetTopMostPopupModal()) return true;
    const ImGuiContext& g = *GImGui;
    if (g.ActiveId != 0) return g.ActiveIdSource != ImGuiInputSource_Mouse;
    // NewFrame computes capture before clearing a window's move ID on mouse release. With no active item,
    // only enabled keyboard navigation can account for the remaining capture flag.
    return io.NavActive && (io.ConfigFlags & ImGuiConfigFlags_NavEnableKeyboard) && io.ConfigNavCaptureKeyboard;
}

float ui_scale() { return g_ui_scale; }
std::uint32_t ui_font_revision() { return g_ui_font_revision; }
float text_floor_px() { return g_text_floor_px; }
void set_text_floor_px(float px) {
    px = std::max(px, 0.0f);
    if (g_text_floor_px == px) return;
    g_text_floor_px = px;
    ++g_ui_font_revision;
}
void set_ui_scale(float scale) { g_ui_scale = scale; }

ImFont* chat_font(int index) {
    return index >= 0 && index < static_cast<int>(kChatFonts) ? g_chat_fonts[static_cast<std::size_t>(index)] : nullptr;
}

bool chat_font_bold(int index) {
    return index >= 0 && index < static_cast<int>(kChatFonts) && kChatFontBold[static_cast<std::size_t>(index)];
}

ImFont* chat_face_font(std::string_view family, bool bold) {
    if (family.empty()) return nullptr;
    const auto it = g_chat_faces.find(lower_ascii(family));
    if (it == g_chat_faces.end()) return nullptr;
    return bold && it->second.second ? it->second.second : it->second.first;
}

float chat_font_size(int index) {
    return index >= 0 && index < static_cast<int>(kChatFonts) ? kChatFontSizes[static_cast<std::size_t>(index)] : 0.0f;
}

ImFont* plate_font() { return g_plate_font; }
float plate_font_size() { return g_plate_font_size; }
bool plate_font_faux_bold() { return g_plate_faux_bold; }

ImFont* ui_font(int index) {
    return index >= 1 && index < static_cast<int>(kUiFontSizes.size()) ? g_ui_fonts[static_cast<std::size_t>(index)]
                                                                         : nullptr;
}

} // namespace hailstone::ui
