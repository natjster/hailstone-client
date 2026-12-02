#pragma once

#include <string>

namespace hailstone::platform {

// Extracts bundled APK assets (shaders/, ui/, icons/, pictures/, flora/, fonts/, CHANGELOG.md) into install_dir()
// on first launch or after an APK update, preserving user writable data (hailstone.ini, ui/settings/, servers/,
// logs/). No-op on non-Android platforms. Returns false with a human-readable error message on failure.
bool extract_android_assets(std::string* error = nullptr);

} // namespace hailstone::platform
