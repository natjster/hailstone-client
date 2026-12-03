#include "app/android_updater.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <format>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "core/sha256.h"

#ifdef __ANDROID__
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "core/log.h"
#include "core/path_utf8.h"
#include "platform/android_jni.h"
#include "platform/http_get.h"
#endif

namespace hailstone::app {

namespace {

bool is_loopback_http(std::string_view url) {
    return url.starts_with("http://127.0.0.1:") || url.starts_with("http://127.0.0.1/") ||
           url.starts_with("http://localhost:") || url.starts_with("http://localhost/");
}

bool is_valid_repo_slug(std::string_view slug) {
    const auto slash = slug.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= slug.size()) return false;
    if (slug.find('/', slash + 1) != std::string_view::npos) return false;
    auto ok_char = [](unsigned char c) {
        return std::isalnum(c) != 0 || c == '.' || c == '_' || c == '-';
    };
    for (unsigned char c : slug.substr(0, slash)) {
        if (!ok_char(c)) return false;
    }
    for (unsigned char c : slug.substr(slash + 1)) {
        if (!ok_char(c)) return false;
    }
    return true;
}

bool is_safe_filename(std::string_view name) {
    if (name.empty() || name.size() > 160) return false;
    if (name.find('/') != std::string_view::npos || name.find('\\') != std::string_view::npos ||
        name.find("..") != std::string_view::npos) {
        return false;
    }
    return true;
}

std::string trim(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return std::string(sv);
}

// Minimal strict JSON object parser for flat key/value release-metadata.json (bounded to 64 KiB).
class JsonScanner {
public:
    explicit JsonScanner(std::string_view src) : src_(src) {}

    bool parse_object(std::vector<std::pair<std::string, std::string>>& out_strings,
                      std::vector<std::pair<std::string, std::int64_t>>& out_ints) {
        skip_ws();
        if (!consume('{')) return false;
        skip_ws();
        if (peek() == '}') {
            pos_++;
            skip_ws();
            return pos_ == src_.size();
        }
        while (pos_ < src_.size()) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (!consume(':')) return false;
            skip_ws();
            char c = peek();
            if (c == '"') {
                std::string val;
                if (!parse_string(val)) return false;
                out_strings.emplace_back(std::move(key), std::move(val));
            } else if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
                std::int64_t val = 0;
                if (!parse_int(val)) return false;
                out_ints.emplace_back(std::move(key), val);
            } else if (src_.substr(pos_).starts_with("true")) {
                pos_ += 4;
            } else if (src_.substr(pos_).starts_with("false")) {
                pos_ += 5;
            } else if (src_.substr(pos_).starts_with("null")) {
                pos_ += 4;
            } else {
                return false;
            }
            skip_ws();
            if (consume(',')) continue;
            if (consume('}')) {
                skip_ws();
                return pos_ == src_.size();
            }
            return false;
        }
        return false;
    }

private:
    char peek() const { return pos_ < src_.size() ? src_[pos_] : '\0'; }
    bool consume(char expected) {
        if (pos_ < src_.size() && src_[pos_] == expected) {
            pos_++;
            return true;
        }
        return false;
    }
    void skip_ws() {
        while (pos_ < src_.size() && std::isspace(static_cast<unsigned char>(src_[pos_]))) pos_++;
    }
    bool parse_string(std::string& out) {
        if (!consume('"')) return false;
        out.clear();
        while (pos_ < src_.size()) {
            char c = src_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= src_.size()) return false;
                char esc = src_[pos_++];
                switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                default: return false;
                }
            } else if (static_cast<unsigned char>(c) < 0x20) {
                return false;
            } else {
                out.push_back(c);
            }
        }
        return false;
    }
    bool parse_int(std::int64_t& out) {
        const std::size_t start = pos_;
        if (peek() == '-') pos_++;
        if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) return false;
        while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) pos_++;
        if (pos_ < src_.size() && (src_[pos_] == '.' || src_[pos_] == 'e' || src_[pos_] == 'E')) return false;
        try {
            out = std::stoll(std::string(src_.substr(start, pos_ - start)));
            return true;
        } catch (...) {
            return false;
        }
    }

    std::string_view src_;
    std::size_t pos_ = 0;
};

} // namespace

bool parse_android_release_metadata(std::string_view json, AndroidReleaseMetadata& out, std::string& error) {
    if (json.empty() || json.size() > 65536) {
        error = "release-metadata.json is empty or too large";
        return false;
    }
    std::vector<std::pair<std::string, std::string>> strs;
    std::vector<std::pair<std::string, std::int64_t>> ints;
    JsonScanner scanner(json);
    if (!scanner.parse_object(strs, ints)) {
        error = "Invalid release-metadata.json";
        return false;
    }
    for (const auto& [k, v] : ints) {
        if (k == "version_code") out.version_code = v;
        else if (k == "apk_size" && v >= 0) out.apk_size = static_cast<std::uint64_t>(v);
    }
    for (const auto& [k, v] : strs) {
        if (k == "version_name") out.version_name = v;
        else if (k == "tag") out.tag = v;
        else if (k == "apk_name") out.apk_name = v;
        else if (k == "sha256") out.sha256 = v;
        else if (k == "sha256sums_name") out.sha256sums_name = v;
        else if (k == "release_notes_url") out.release_notes_url = v;
    }
    if (out.sha256sums_name.empty()) out.sha256sums_name = "SHA256SUMS";
    if (out.version_code <= 0 || out.version_name.empty()) {
        error = "release-metadata.json missing version_code or version_name";
        return false;
    }
    if (!is_safe_filename(out.apk_name) || !is_safe_filename(out.sha256sums_name)) {
        error = "release-metadata.json has invalid filename";
        return false;
    }
    if (out.apk_size == 0) {
        error = "release-metadata.json missing apk_size";
        return false;
    }
    if (!parse_sha256(out.sha256).has_value()) {
        error = "release-metadata.json has invalid sha256";
        return false;
    }
    for (char& c : out.sha256) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return true;
}

std::optional<std::string> find_android_sha256_in_sums(std::string_view sums_text, std::string_view target_filename) {
    std::istringstream iss{std::string(sums_text)};
    std::string line;
    while (std::getline(iss, line)) {
        std::string trimmed = trim(line);
        if (trimmed.empty() || trimmed[0] == '#') continue;
        // Standard format: "<64-hex>  <filename>" or "<64-hex> *<filename>"
        if (trimmed.size() < 66) continue;
        std::string_view hex = std::string_view(trimmed).substr(0, 64);
        if (!parse_sha256(hex).has_value()) continue;
        std::string rest = trim(std::string_view(trimmed).substr(64));
        if (!rest.empty() && rest[0] == '*') rest.erase(rest.begin());
        if (rest == target_filename) {
            std::string lower(hex);
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return lower;
        }
    }
    return std::nullopt;
}

std::string format_android_display_version(std::int64_t code,
                                           std::string_view name,
                                           std::string_view installed_name) {
    if (name == installed_name) {
        return std::format("{} (build {})", name, code);
    }
    return std::string(name);
}

std::string make_android_skip_key(std::int64_t version_code) {
    return version_code > 0 ? std::to_string(version_code) : std::string{};
}

bool is_android_update_skipped(std::string_view saved_skip,
                               std::int64_t version_code,
                               std::string_view version_name) {
    const std::string trimmed = trim(saved_skip);
    if (trimmed.empty() || version_code <= 0) return false;
    if (trimmed == std::to_string(version_code)) return true;
    if (!version_name.empty()) {
        if (trimmed == std::format("{} (build {})", version_name, version_code)) return true;
        if (trimmed == version_name) return true;
    }
    return false;
}

std::string resolve_android_feed_url(std::string_view feed_url_override,
                                     std::string_view repo_override,
                                     std::string_view default_repo,
                                     std::string& error) {
    std::string feed = trim(feed_url_override);
    if (!feed.empty()) {
        if (feed.starts_with("https://") || is_loopback_http(feed)) {
            return feed;
        }
        error = "update.android_feed_url must use https:// (or loopback http://127.0.0.1 for local testing)";
        return {};
    }

    std::string repo = trim(repo_override);
    if (repo.empty()) repo = trim(default_repo);
    if (repo.empty()) {
        error = "No Android update repository configured";
        return {};
    }
    if (!is_valid_repo_slug(repo)) {
        error = "update.android_repo must be owner/repo";
        return {};
    }
    return std::format("https://github.com/{}/releases/latest/download/release-metadata.json", repo);
}

#ifdef __ANDROID__

namespace {

std::mutex g_active_updater_mu;
AndroidUpdater* g_active_updater = nullptr;

std::string base_directory_url(const std::string& url) {
    const auto slash = url.rfind('/');
    if (slash == std::string::npos) return url;
    return url.substr(0, slash + 1);
}

} // namespace

AndroidUpdater::AndroidUpdater(std::string feed_url,
                               std::string skip_version,
                               std::int64_t installed_version_code,
                               std::string installed_version_name,
                               std::string cache_dir)
    : feed_url_(std::move(feed_url)),
      base_url_(base_directory_url(feed_url_)),
      skip_version_(std::move(skip_version)),
      installed_code_(installed_version_code),
      installed_name_(std::move(installed_version_name)),
      cache_dir_(std::move(cache_dir)) {
    {
        std::lock_guard<std::mutex> lock(g_active_updater_mu);
        g_active_updater = this;
    }
    platform::set_android_self_update_install_callback(&AndroidUpdater::on_native_install_result);
}

AndroidUpdater::~AndroidUpdater() {
    cancel_.store(true);
    if (worker_.joinable()) {
        worker_.join();
    }
    platform::set_android_self_update_install_callback(nullptr);
    std::lock_guard<std::mutex> lock(g_active_updater_mu);
    if (g_active_updater == this) {
        g_active_updater = nullptr;
    }
}

void AndroidUpdater::on_native_install_result(int status, std::string_view message) {
    std::lock_guard<std::mutex> lock(g_active_updater_mu);
    if (g_active_updater) {
        g_active_updater->handle_install_result(status, message);
    }
}

void AndroidUpdater::handle_install_result(int status, std::string_view message) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (status == 0) {
        status_.state = AndroidUpdateState::Installing;
        status_.error.clear();
        log::info("AndroidUpdater: PackageInstaller reported STATUS_SUCCESS");
    } else if (status == -1) {
        // STATUS_PENDING_USER_ACTION
        status_.state = AndroidUpdateState::Installing;
        status_.error.clear();
    } else if (status == -100) {
        // NATIVE_STATUS_PERMISSION_DENIED: keep APK cached so player can retry Install without re-downloading.
        status_.state = AndroidUpdateState::Ready;
        status_.error = std::string(message);
        log::warn("AndroidUpdater: install permission denied: {}", message);
    } else {
        status_.state = AndroidUpdateState::Failed;
        status_.error = message.empty() ? std::format("Install failed ({})", status) : std::string(message);
        apk_path_.clear();
        log::warn("AndroidUpdater: PackageInstaller failed ({}): {}", status, status_.error);
    }
}

void AndroidUpdater::set_status(const AndroidUpdateStatus& s) {
    std::lock_guard<std::mutex> lock(mutex_);
    status_ = s;
}

AndroidUpdateStatus AndroidUpdater::status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void AndroidUpdater::start(void (AndroidUpdater::*job)()) {
    if (busy_.exchange(true)) return;
    if (worker_.joinable()) worker_.join();
    cancel_.store(false);
    worker_ = std::thread([this, job]() {
        (this->*job)();
        busy_.store(false);
    });
}

void AndroidUpdater::check() {
    start(&AndroidUpdater::run_check);
}

void AndroidUpdater::download() {
    AndroidUpdateStatus cur = status();
    if (cur.state != AndroidUpdateState::Available && cur.state != AndroidUpdateState::Failed) return;
    start(&AndroidUpdater::run_download);
}

void AndroidUpdater::install() {
    std::string path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state != AndroidUpdateState::Ready || apk_path_.empty()) return;
        path = apk_path_;
        status_.state = AndroidUpdateState::Installing;
        status_.error.clear();
    }
    const int rc = platform::android_install_apk(path);
    if (rc < 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state == AndroidUpdateState::Installing) {
            status_.state = AndroidUpdateState::Failed;
            status_.error = "Could not start Android installer.";
        }
    }
}

void AndroidUpdater::skip() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (status_.state == AndroidUpdateState::Available) {
        status_.skipped = true;
        if (!status_.skip_key.empty()) {
            skip_version_ = status_.skip_key;
        }
    }
}

void AndroidUpdater::run_check() {
    {
        AndroidUpdateStatus s;
        s.state = AndroidUpdateState::Checking;
        set_status(s);
    }

    std::string body;
    platform::HttpGetOptions opts;
    opts.user_agent = std::string("Hailstone/") + installed_name_;
    opts.cancelled = [this]() { return cancel_.load(); };
    opts.max_bytes = 65536;

    const auto res = platform::http_get(
        feed_url_, opts,
        [&](std::span<const std::byte> chunk) {
            if (body.size() + chunk.size() > 65536) return false;
            body.append(reinterpret_cast<const char*>(chunk.data()), chunk.size());
            return true;
        },
        nullptr);

    if (cancel_.load()) return;
    if (!res.ok) {
        log::info("AndroidUpdater: check failed ({}): {}", res.status, res.error);
        AndroidUpdateStatus s;
        s.state = AndroidUpdateState::Failed;
        s.has_package = false;
        s.error = res.error.empty() ? "Network error" : res.error;
        set_status(s);
        return;
    }

    AndroidReleaseMetadata meta;
    std::string parse_err;
    if (!parse_android_release_metadata(body, meta, parse_err)) {
        log::warn("AndroidUpdater: {}", parse_err);
        AndroidUpdateStatus s;
        s.state = AndroidUpdateState::Failed;
        s.has_package = false;
        s.error = parse_err;
        set_status(s);
        return;
    }

    if (meta.version_code <= installed_code_) {
        log::info("AndroidUpdater: up to date (installed build {}, remote build {})",
                  installed_code_, meta.version_code);
        AndroidUpdateStatus s;
        s.state = AndroidUpdateState::UpToDate;
        set_status(s);
        return;
    }

    const std::string display_ver = format_android_display_version(meta.version_code, meta.version_name, installed_name_);
    const std::string skip_key = make_android_skip_key(meta.version_code);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        remote_ = meta;
        status_ = AndroidUpdateStatus{};
        status_.state = AndroidUpdateState::Available;
        status_.version_code = meta.version_code;
        status_.skip_key = skip_key;
        status_.version = display_ver;
        status_.notes = meta.release_notes_url;
        status_.has_package = true;
        status_.skipped = is_android_update_skipped(skip_version_, meta.version_code, meta.version_name);
    }
    log::info("AndroidUpdater: update available -> {} (build {})", meta.version_name, meta.version_code);
}

void AndroidUpdater::run_download() {
    AndroidReleaseMetadata meta;
    std::string display_ver;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        meta = remote_;
        display_ver = status_.version;
        status_.state = AndroidUpdateState::Downloading;
        status_.error.clear();
        status_.done = 0;
        status_.total = meta.apk_size;
    }

    auto fail = [&](const std::string& msg) {
        platform::android_cleanup_update_cache();
        std::lock_guard<std::mutex> lock(mutex_);
        apk_path_.clear();
        status_.state = AndroidUpdateState::Failed;
        status_.has_package = true;
        status_.error = msg;
        log::warn("AndroidUpdater: download failed: {}", msg);
    };

    // 1. Fetch and verify SHA256SUMS matches release-metadata.json
    const std::string sums_url = base_url_ + meta.sha256sums_name;
    std::string sums_body;
    platform::HttpGetOptions opts;
    opts.user_agent = std::string("Hailstone/") + installed_name_;
    opts.cancelled = [this]() { return cancel_.load(); };
    opts.max_bytes = 65536;

    const auto sums_res = platform::http_get(
        sums_url, opts,
        [&](std::span<const std::byte> chunk) {
            if (sums_body.size() + chunk.size() > 65536) return false;
            sums_body.append(reinterpret_cast<const char*>(chunk.data()), chunk.size());
            return true;
        },
        nullptr);
    if (cancel_.load()) return;
    if (!sums_res.ok) {
        fail("Could not fetch SHA256SUMS: " + sums_res.error);
        return;
    }
    auto expected_from_sums = find_android_sha256_in_sums(sums_body, meta.apk_name);
    if (!expected_from_sums.has_value() || *expected_from_sums != meta.sha256) {
        fail("SHA256SUMS mismatch for " + meta.apk_name);
        return;
    }

    // 2. Stream APK into <cacheDir>/apk-update/<apk_name>.part while computing SHA-256
    platform::android_cleanup_update_cache();
    if (cache_dir_.empty()) {
        fail("Update cache directory unavailable");
        return;
    }
    const std::filesystem::path dir(cache_dir_);
    const std::filesystem::path part_path = dir / (meta.apk_name + ".part");
    const std::filesystem::path final_path = dir / meta.apk_name;

    std::ofstream out(part_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        fail("Could not create update file in cache");
        return;
    }

    Sha256 hasher;
    std::uint64_t written = 0;
    const std::string apk_url = base_url_ + meta.apk_name;
    opts.max_bytes = meta.apk_size;

    const auto apk_res = platform::http_get(
        apk_url, opts,
        [&](std::span<const std::byte> chunk) {
            if (cancel_.load()) return false;
            out.write(reinterpret_cast<const char*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
            if (!out) return false;
            hasher.update(chunk);
            written += chunk.size();
            return true;
        },
        [&](std::uint64_t done, std::uint64_t total) {
            if (cancel_.load()) return false;
            std::lock_guard<std::mutex> lock(mutex_);
            status_.done = done;
            status_.total = total > 0 ? total : meta.apk_size;
            return true;
        });

    out.close();
    if (cancel_.load()) {
        platform::android_cleanup_update_cache();
        return;
    }
    if (!apk_res.ok) {
        fail(apk_res.error.empty() ? "APK download interrupted" : apk_res.error);
        return;
    }
    if (written != meta.apk_size) {
        fail(std::format("APK size mismatch (got {}, expected {})", written, meta.apk_size));
        return;
    }

    const std::string actual_sha = to_hex(hasher.finish());
    if (actual_sha != meta.sha256) {
        fail("APK SHA-256 verification failed");
        return;
    }

    std::error_code ec;
    std::filesystem::rename(part_path, final_path, ec);
    if (ec) {
        fail("Could not finalize downloaded APK: " + ec.message());
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        apk_path_ = path_utf8(final_path);
        status_.state = AndroidUpdateState::Ready;
        status_.version = display_ver;
        status_.done = written;
        status_.total = written;
        status_.error.clear();
    }
    log::info("AndroidUpdater: verified {} ({} bytes, sha256={}...)",
              meta.apk_name, written, actual_sha.substr(0, 12));
}

#endif

} // namespace hailstone::app
