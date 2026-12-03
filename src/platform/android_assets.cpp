#include "platform/android_assets.h"

#ifdef __ANDROID__

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_iostream.h>

#include "core/log.h"
#include "platform/paths.h"

namespace hailstone::platform {

namespace {

constexpr const char* kManifestAsset = "assets_manifest.txt";
constexpr const char* kStampFileName = ".hailstone-assets-stamp";

bool read_asset_to_string(const char* asset_path, std::string& out, std::string* error) {
    SDL_IOStream* io = SDL_IOFromFile(asset_path, "rb");
    if (!io) {
        if (error) *error = std::string("failed to open APK asset '") + asset_path + "': " + SDL_GetError();
        return false;
    }
    const Sint64 size = SDL_GetIOSize(io);
    if (size >= 0) {
        out.resize(static_cast<std::size_t>(size));
        std::size_t total = 0;
        while (total < out.size()) {
            const std::size_t n = SDL_ReadIO(io, out.data() + total, out.size() - total);
            if (n == 0) break;
            total += n;
        }
        out.resize(total);
    } else {
        out.clear();
        char buf[16384];
        for (;;) {
            const std::size_t n = SDL_ReadIO(io, buf, sizeof buf);
            if (n == 0) break;
            out.append(buf, n);
        }
    }
    SDL_CloseIO(io);
    return true;
}

bool copy_asset_to_file(const std::string& asset_path, const std::filesystem::path& dest, std::string* error) {
    SDL_IOStream* io = SDL_IOFromFile(asset_path.c_str(), "rb");
    if (!io) {
        if (error) *error = "failed to open APK asset '" + asset_path + "': " + SDL_GetError();
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(dest.parent_path(), ec);
    if (ec) {
        SDL_CloseIO(io);
        if (error) *error = "failed to create directory for '" + dest.string() + "': " + ec.message();
        return false;
    }
    std::ofstream out(dest, std::ios::binary | std::ios::trunc);
    if (!out) {
        SDL_CloseIO(io);
        if (error) *error = "failed to create file '" + dest.string() + "'";
        return false;
    }
    char buf[65536];
    for (;;) {
        const std::size_t n = SDL_ReadIO(io, buf, sizeof buf);
        if (n == 0) {
            if (SDL_GetIOStatus(io) == SDL_IO_STATUS_ERROR) {
                if (error) *error = "error reading APK asset '" + asset_path + "': " + SDL_GetError();
                SDL_CloseIO(io);
                return false;
            }
            break;
        }
        out.write(buf, static_cast<std::streamsize>(n));
        if (!out) {
            SDL_CloseIO(io);
            if (error) *error = "error writing file '" + dest.string() + "'";
            return false;
        }
    }
    SDL_CloseIO(io);
    out.flush();
    return static_cast<bool>(out);
}

std::string trim_cr(std::string line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    return line;
}

} // namespace

bool extract_android_assets(std::string* error) {
    namespace fs = std::filesystem;
    const fs::path root = install_dir();
    if (root.empty()) {
        if (error) *error = "Android internal storage path is unavailable";
        return false;
    }
    std::error_code ec;
    fs::create_directories(root, ec);

    std::string manifest_text;
    if (!read_asset_to_string(kManifestAsset, manifest_text, error)) return false;

    std::istringstream iss(manifest_text);
    std::string stamp_line;
    if (!std::getline(iss, stamp_line)) {
        if (error) *error = "APK assets_manifest.txt is empty";
        return false;
    }
    stamp_line = trim_cr(std::move(stamp_line));

    std::vector<std::string> files;
    std::string line;
    while (std::getline(iss, line)) {
        line = trim_cr(std::move(line));
        if (!line.empty()) files.push_back(std::move(line));
    }

    const fs::path stamp_file = root / kStampFileName;
    if (fs::is_regular_file(stamp_file, ec)) {
        std::ifstream in(stamp_file, std::ios::binary);
        std::string existing;
        std::getline(in, existing);
        existing = trim_cr(std::move(existing));
        if (existing == stamp_line &&
            fs::is_regular_file(root / "shaders" / "post.vert.spv", ec) &&
            fs::is_regular_file(root / "ui" / "gamepad" / "ui.ini", ec)) {
            log::info("android assets: up to date ({}, {} files)", stamp_line, files.size());
            return true;
        }
    }

    log::info("android assets: extracting {} files to {} ({})", files.size(), root.string(), stamp_line);
    // Clean only shipped read-only asset trees; preserve user data (hailstone.ini, ui/settings/, servers/, logs/).
    const fs::path clean_dirs[] = {
        root / "shaders",
        root / "ui" / "gamepad",
        root / "ui" / "modern",
        root / "icons",
        root / "pictures",
        root / "flora",
        root / "fonts",
    };
    for (const auto& d : clean_dirs) {
        std::error_code rm_ec;
        fs::remove_all(d, rm_ec);
    }

    // For bundled native plugins (plugins/<name>/bundled.txt), refresh only their read-only ui/ tree
    // and bundled.txt marker while preserving user .ini files and any manually installed plugins/scripts.
    for (const std::string& rel : files) {
        if (rel.starts_with("plugins/") && rel.ends_with("/bundled.txt")) {
            const fs::path plugin_dir = root / fs::path(rel).parent_path();
            std::error_code rm_ec;
            fs::remove_all(plugin_dir / "ui", rm_ec);
        }
    }

    for (const std::string& rel : files) {
        if (rel.find("..") != std::string::npos || (!rel.empty() && rel.front() == '/')) continue;
        if (!copy_asset_to_file(rel, root / fs::path(rel), error)) return false;
    }

    std::ofstream out_stamp(stamp_file, std::ios::binary | std::ios::trunc);
    if (!out_stamp) {
        if (error) *error = "failed to write asset stamp '" + stamp_file.string() + "'";
        return false;
    }
    out_stamp << stamp_line << '\n';
    out_stamp.flush();
    log::info("android assets: extraction complete");
    return static_cast<bool>(out_stamp);
}

} // namespace hailstone::platform

#else

namespace hailstone::platform {
bool extract_android_assets(std::string*) { return true; }
} // namespace hailstone::platform

#endif
