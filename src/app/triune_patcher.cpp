#include "app/triune_patcher.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <system_error>
#include <unordered_map>

#include "core/ascii_case.h"
#include "core/log.h"
#include "core/md5.h"
#include "core/sha256.h"
#include "platform/http_get.h"

#ifdef __ANDROID__
namespace hailstone::platform {
void acquire_patch_wake_lock();
void release_patch_wake_lock();
} // namespace hailstone::platform
#endif

namespace hailstone::app {
namespace fs = std::filesystem;

namespace {

constexpr const char* kLiveManifestUrl = "https://patch.bestemu.com/live/filelist_rof.yml";
constexpr const char* kTestManifestUrl = "https://patch.bestemu.com/test/filelist_rof.yml";
constexpr const char* kUserAgent = "NMSPatcher/1.0";
constexpr std::uint64_t kMaxManifestBytes = 16ULL * 1024ULL * 1024ULL;
constexpr int kMaxDownloadRetries = 3;

std::string_view trim_ws(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

std::string unquote_yaml(std::string_view s) {
    s = trim_ws(s);
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
        s.remove_prefix(1);
        s.remove_suffix(1);
    }
    return std::string(s);
}

bool is_unreserved_uri(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || c == '.' || c == '~' || c == '/';
}

struct CacheEntry {
    std::uint64_t size = 0;
    std::int64_t mtime_ns = 0;
    std::string md5;
};

fs::path cache_file_path(const fs::path& data_dir, const fs::path& game_dir) {
    const std::string key = to_hex(sha256(game_dir.string())).substr(0, 16);
    return data_dir / "cache" / ("triune_patch_cache_" + key + ".txt");
}

std::unordered_map<std::string, CacheEntry> load_cache(const fs::path& path) {
    std::unordered_map<std::string, CacheEntry> out;
    std::ifstream in(path, std::ios::binary);
    if (!in) return out;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        const auto t2 = line.find('\t', t1 + 1);
        if (t2 == std::string::npos) continue;
        const auto t3 = line.find('\t', t2 + 1);
        if (t3 == std::string::npos) continue;
        try {
            CacheEntry e;
            e.size = std::stoull(line.substr(t1 + 1, t2 - t1 - 1));
            e.mtime_ns = std::stoll(line.substr(t2 + 1, t3 - t2 - 1));
            e.md5 = line.substr(t3 + 1);
            if (e.md5.size() == 32) out.emplace(line.substr(0, t1), std::move(e));
        } catch (...) {
        }
    }
    return out;
}

void save_cache(const fs::path& path, const std::unordered_map<std::string, CacheEntry>& cache) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path tmp = path.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        for (const auto& [rel, e] : cache) {
            out << rel << '\t' << e.size << '\t' << e.mtime_ns << '\t' << e.md5 << '\n';
        }
        out.flush();
        if (!out) return;
    }
    fs::rename(tmp, path, ec);
    if (ec) fs::remove(tmp, ec);
}

std::int64_t file_mtime_ns(const fs::path& p, std::error_code& ec) {
    const auto ft = fs::last_write_time(p, ec);
    if (ec) return 0;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(ft.time_since_epoch()).count();
}

// Verify that `target` resolves strictly within `root` without symlink escape.
bool is_strictly_under_root(const fs::path& root, const fs::path& target) {
    std::error_code ec;
    const fs::path canon_root = fs::weakly_canonical(root, ec);
    if (ec || canon_root.empty()) return false;
    const fs::path canon_target = fs::weakly_canonical(target, ec);
    if (ec || canon_target.empty()) return false;
    auto it_r = canon_root.begin();
    auto it_t = canon_target.begin();
    for (; it_r != canon_root.end(); ++it_r, ++it_t) {
        if (it_t == canon_target.end() || *it_r != *it_t) return false;
    }
    return it_t != canon_target.end();
}

std::string format_mib(std::uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return std::string(buf);
}

#ifdef __ANDROID__
struct WakeLockGuard {
    WakeLockGuard() { platform::acquire_patch_wake_lock(); }
    ~WakeLockGuard() { platform::release_patch_wake_lock(); }
    WakeLockGuard(const WakeLockGuard&) = delete;
    WakeLockGuard& operator=(const WakeLockGuard&) = delete;
};
#endif

} // namespace

bool is_allowed_triune_url(std::string_view url) {
    constexpr std::string_view kPrefix = "https://";
    if (url.size() <= kPrefix.size()) return false;
    for (unsigned char c : url) {
        if (c <= 0x20 || c >= 0x7F || c == '\\' || c == '?' || c == '#') return false;
    }
    for (std::size_t i = 0; i < kPrefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(url[i])) != kPrefix[i]) return false;
    }
    std::string_view rest = url.substr(kPrefix.size());
    const std::size_t auth_end = rest.find_first_of("/?#");
    const std::string_view authority =
        auth_end == std::string_view::npos ? rest : rest.substr(0, auth_end);
    if (authority.empty()) return false;
    if (authority.find_first_of("@[]") != std::string_view::npos) return false;

    const std::size_t colon = authority.find(':');
    std::string_view host = authority;
    if (colon != std::string_view::npos) {
        if (authority.find(':', colon + 1) != std::string_view::npos) return false;
        const std::string_view port = authority.substr(colon + 1);
        if (port != "443") return false;
        host = authority.substr(0, colon);
    }
    return iequals(host, "patch.bestemu.com");
}

std::string percent_encode_triune_path(std::string_view path) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(path.size() + 16);
    for (unsigned char c : path) {
        if (is_unreserved_uri(c)) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

bool is_windows_binary_relpath(std::string_view rel_path) {
    const std::size_t dot = rel_path.rfind('.');
    if (dot == std::string_view::npos) return false;
    const std::size_t slash = rel_path.rfind('/');
    if (slash != std::string_view::npos && dot < slash) return false;
    const std::string_view ext = rel_path.substr(dot);
    return iequals(ext, ".exe") || iequals(ext, ".dll") || iequals(ext, ".bat") ||
           iequals(ext, ".cmd") || iequals(ext, ".ps1") || iequals(ext, ".asi");
}

std::optional<std::string> sanitize_triune_relpath(std::string_view raw_name) {
    constexpr std::string_view kPrefix = "rof/";
    if (raw_name.size() <= kPrefix.size()) return std::nullopt;
    if (!iequals(raw_name.substr(0, kPrefix.size()), kPrefix)) return std::nullopt;
    std::string_view rel = raw_name.substr(kPrefix.size());
    if (rel.empty() || rel.front() == '/' || rel.back() == '/') return std::nullopt;

    for (unsigned char c : rel) {
        if (c < 0x20 || c == '\\' || c == ':') return std::nullopt;
    }

    std::size_t start = 0;
    while (start < rel.size()) {
        const std::size_t slash = rel.find('/', start);
        const std::size_t end = slash == std::string_view::npos ? rel.size() : slash;
        const std::string_view seg = rel.substr(start, end - start);
        if (seg.empty() || seg == "." || seg == "..") return std::nullopt;
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    return std::string(rel);
}

bool parse_triune_manifest(std::string_view yaml, TriuneManifest& out, std::string* error,
                           bool skip_windows_binaries) {
    out = {};
    enum class Section { None, Deletes, Downloads };
    Section section = Section::None;
    TriuneManifestEntry current;
    bool have_current = false;

    auto flush_current = [&]() -> bool {
        if (!have_current) return true;
        have_current = false;
        auto rel = sanitize_triune_relpath(current.raw_name);
        if (!rel) {
            if (error) *error = "invalid manifest download path: " + current.raw_name;
            return false;
        }
        current.rel_path = std::move(*rel);
        if (current.md5.size() != 32 || !parse_md5(current.md5)) {
            if (error) *error = "invalid MD5 for " + current.raw_name;
            return false;
        }
        std::transform(current.md5.begin(), current.md5.end(), current.md5.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (skip_windows_binaries && is_windows_binary_relpath(current.rel_path)) {
            ++out.skipped_windows;
        } else {
            out.downloads.push_back(std::move(current));
        }
        current = {};
        return true;
    };

    std::size_t pos = 0;
    while (pos < yaml.size()) {
        const std::size_t nl = yaml.find('\n', pos);
        const std::size_t end = nl == std::string_view::npos ? yaml.size() : nl;
        std::string_view line = trim_ws(yaml.substr(pos, end - pos));
        pos = nl == std::string_view::npos ? yaml.size() : nl + 1;

        if (line.empty() || line.front() == '#') continue;

        if (line == "deletes:") {
            if (!flush_current()) return false;
            section = Section::Deletes;
            continue;
        }
        if (line == "downloads:") {
            if (!flush_current()) return false;
            section = Section::Downloads;
            continue;
        }

        if (line.starts_with("- ")) {
            const std::string_view rest = trim_ws(line.substr(2));
            if (section == Section::Deletes) {
                if (rest.starts_with("name:")) {
                    const std::string raw = unquote_yaml(rest.substr(5));
                    auto rel = sanitize_triune_relpath(raw);
                    if (!rel) {
                        if (error) *error = "invalid manifest delete path: " + raw;
                        return false;
                    }
                    out.deletes.push_back(std::move(*rel));
                }
            } else if (section == Section::Downloads) {
                if (!flush_current()) return false;
                have_current = true;
                current = {};
                if (rest.starts_with("name:")) current.raw_name = unquote_yaml(rest.substr(5));
            }
            continue;
        }

        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string_view key = trim_ws(line.substr(0, colon));
        const std::string_view val = trim_ws(line.substr(colon + 1));

        if (section == Section::Downloads && have_current) {
            if (key == "name") current.raw_name = unquote_yaml(val);
            else if (key == "md5") current.md5 = unquote_yaml(val);
            else if (key == "size") {
                try {
                    current.size = std::stoull(unquote_yaml(val));
                } catch (...) {
                    if (error) *error = "invalid size for " + current.raw_name;
                    return false;
                }
            }
        } else {
            if (key == "version") out.version = unquote_yaml(val);
            else if (key == "downloadprefix") out.download_prefix = unquote_yaml(val);
        }
    }

    if (!flush_current()) return false;
    if (out.download_prefix.empty() ||
        out.download_prefix.find_first_of("?#") != std::string::npos ||
        !is_allowed_triune_url(out.download_prefix)) {
        if (error) *error = "invalid or disallowed downloadprefix: " + out.download_prefix;
        return false;
    }
    if (out.download_prefix.back() != '/') out.download_prefix.push_back('/');
    return true;
}

TriunePatcher::~TriunePatcher() {
    cancel();
    if (worker_.joinable()) worker_.join();
}

void TriunePatcher::set_channel(TriuneChannel ch) {
    std::lock_guard lock(mutex_);
    if (!progress_.running) progress_.channel = ch;
}

TriuneChannel TriunePatcher::channel() const {
    std::lock_guard lock(mutex_);
    return progress_.channel;
}

bool TriunePatcher::start(TriunePatchMode mode, TriuneChannel ch, const fs::path& game_dir,
                           const fs::path& data_dir) {
    {
        std::lock_guard lock(mutex_);
        if (progress_.running) return false;
    }
    if (worker_.joinable()) worker_.join();

    cancel_.store(false, std::memory_order_relaxed);
    {
        std::lock_guard lock(mutex_);
        pending_reload_ = false;
        progress_ = {};
        progress_.channel = ch;
        progress_.mode = mode;
        progress_.phase = TriunePatchPhase::FetchingManifest;
        progress_.running = true;
        progress_.summary = "Fetching Project Triune manifest...";
    }
    worker_ = std::thread([this, mode, ch, game_dir, data_dir]() { run(mode, ch, game_dir, data_dir); });
    return true;
}

void TriunePatcher::cancel() {
    cancel_.store(true, std::memory_order_relaxed);
}

TriunePatchProgress TriunePatcher::snapshot() const {
    std::lock_guard lock(mutex_);
    return progress_;
}

bool TriunePatcher::take_completed_reload() {
    std::lock_guard lock(mutex_);
    if (!pending_reload_) return false;
    pending_reload_ = false;
    return true;
}

void TriunePatcher::mark_reloading() {
    std::lock_guard lock(mutex_);
    progress_.phase = TriunePatchPhase::ReloadingAssets;
    progress_.summary = "Reloading game assets...";
}

void TriunePatcher::mark_reload_done() {
    std::lock_guard lock(mutex_);
    if (progress_.phase == TriunePatchPhase::ReloadingAssets) {
        progress_.phase = TriunePatchPhase::Complete;
    }
}

void TriunePatcher::set_progress(const TriunePatchProgress& p) {
    std::lock_guard lock(mutex_);
    progress_ = p;
}

void TriunePatcher::run(TriunePatchMode mode, TriuneChannel ch, fs::path game_dir, fs::path data_dir) {
#ifdef __ANDROID__
    WakeLockGuard wake_guard;
#endif

    TriunePatchProgress p;
    p.channel = ch;
    p.mode = mode;
    p.phase = TriunePatchPhase::FetchingManifest;
    p.running = true;
    p.summary = "Fetching Project Triune manifest...";
    set_progress(p);

    auto fail = [&](std::string msg) {
        p.running = false;
        p.ok = false;
        p.phase = cancel_.load(std::memory_order_relaxed) ? TriunePatchPhase::Cancelled : TriunePatchPhase::Failed;
        p.error = cancel_.load(std::memory_order_relaxed) ? "Cancelled" : std::move(msg);
        p.summary = p.error;
        set_progress(p);
    };

    std::error_code dir_ec;
    if (game_dir.empty() || !fs::is_directory(game_dir, dir_ec)) {
        fail("EverQuest RoF2 directory not found");
        return;
    }

    const std::string manifest_url = (ch == TriuneChannel::Test) ? kTestManifestUrl : kLiveManifestUrl;
    std::string yaml_buf;
    platform::HttpGetOptions opts;
    opts.user_agent = kUserAgent;
    opts.max_bytes = kMaxManifestBytes;
    opts.allow_url = [](std::string_view url) { return is_allowed_triune_url(url); };
    opts.cancelled = [this]() { return cancel_.load(std::memory_order_relaxed); };

    const auto m_res = platform::http_get(
        manifest_url, opts,
        [&](std::span<const std::byte> chunk) {
            const auto* ptr = reinterpret_cast<const char*>(chunk.data());
            yaml_buf.append(ptr, chunk.size());
            return !cancel_.load(std::memory_order_relaxed);
        },
        nullptr);

    if (cancel_.load(std::memory_order_relaxed)) {
        fail("Cancelled");
        return;
    }
    if (!m_res.ok) {
        fail("Manifest fetch failed: " + (m_res.error.empty() ? ("HTTP " + std::to_string(m_res.status)) : m_res.error));
        return;
    }

    TriuneManifest manifest;
    std::string parse_err;
    if (!parse_triune_manifest(yaml_buf, manifest, &parse_err, true)) {
        fail("Manifest parse failed: " + parse_err);
        return;
    }

    p.manifest_version = manifest.version;
    p.files_total = manifest.downloads.size();
    p.files_skipped_windows = manifest.skipped_windows;
    p.phase = (mode == TriunePatchMode::Scan) ? TriunePatchPhase::ScanningIntegrity : TriunePatchPhase::CheckingFiles;
    p.summary = (mode == TriunePatchMode::Scan) ? "Scanning file integrity..." : "Checking files...";
    set_progress(p);

    const fs::path cpath = cache_file_path(data_dir, game_dir);
    auto cache = load_cache(cpath);
    const bool use_cache = (mode != TriunePatchMode::Scan);

    std::vector<const TriuneManifestEntry*> to_download;
    std::uint64_t bytes_needed = 0;

    for (std::size_t i = 0; i < manifest.downloads.size(); ++i) {
        if (cancel_.load(std::memory_order_relaxed)) {
            fail("Cancelled");
            return;
        }
        const auto& e = manifest.downloads[i];
        const fs::path target = game_dir / fs::path(e.rel_path);
        std::error_code ec;
        bool match = false;
        if (fs::is_regular_file(target, ec) && is_strictly_under_root(game_dir, target)) {
            const std::uint64_t sz = fs::file_size(target, ec);
            if (!ec && sz == e.size) {
                const std::int64_t mtime = file_mtime_ns(target, ec);
                if (use_cache) {
                    auto it = cache.find(e.rel_path);
                    if (it != cache.end() && it->second.size == sz && it->second.mtime_ns == mtime &&
                        it->second.md5 == e.md5) {
                        match = true;
                    }
                }
                if (!match) {
                    if (auto digest = md5_file(target)) {
                        const std::string hex = to_hex(*digest);
                        cache[e.rel_path] = CacheEntry{sz, mtime, hex};
                        if (hex == e.md5) match = true;
                    }
                }
            }
        }
        if (match) {
            ++p.files_verified;
        } else {
            to_download.push_back(&e);
            bytes_needed += e.size;
        }
        p.files_done = i + 1;
        if ((i & 63u) == 0 || i + 1 == manifest.downloads.size()) {
            p.current_file = e.rel_path;
            p.files_need_update = to_download.size();
            p.bytes_total = bytes_needed;
            set_progress(p);
        }
    }

    if (mode == TriunePatchMode::Check) {
        save_cache(cpath, cache);
        p.running = false;
        p.ok = true;
        p.phase = TriunePatchPhase::Complete;
        p.current_file.clear();
        if (to_download.empty()) {
            p.summary = "Up to date (" + std::to_string(p.files_verified) + " verified, " +
                        std::to_string(p.files_skipped_windows) + " Windows binaries skipped)";
        } else {
            p.summary = "Update available: " + std::to_string(to_download.size()) + " files (" +
                        format_mib(bytes_needed) + " MiB), " +
                        std::to_string(p.files_skipped_windows) + " Windows binaries skipped";
        }
        set_progress(p);
        return;
    }

    // Download phase.
    p.phase = TriunePatchPhase::Downloading;
    p.files_total = to_download.size();
    p.files_done = 0;
    p.bytes_total = bytes_needed;
    p.bytes_done = 0;
    p.summary = to_download.empty() ? "All files verified" : "Downloading updates...";
    set_progress(p);

    std::uint64_t completed_bytes = 0;
    for (std::size_t i = 0; i < to_download.size(); ++i) {
        if (cancel_.load(std::memory_order_relaxed)) {
            fail("Cancelled");
            return;
        }
        const TriuneManifestEntry& e = *to_download[i];
        const fs::path target = game_dir / fs::path(e.rel_path);
        const fs::path part = target.string() + ".nmspart";

        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        if (!is_strictly_under_root(game_dir, target)) {
            ++p.errors;
            log::warn("triune patcher: path escaped game root: {}", e.rel_path);
            continue;
        }

        const std::string url = manifest.download_prefix + percent_encode_triune_path(e.raw_name);
        if (!is_allowed_triune_url(url)) {
            ++p.errors;
            log::warn("triune patcher: disallowed download URL: {}", url);
            continue;
        }
        p.current_file = e.rel_path;
        set_progress(p);

        bool file_ok = false;
        std::string last_err;
        for (int attempt = 0; attempt < kMaxDownloadRetries; ++attempt) {
            if (cancel_.load(std::memory_order_relaxed)) break;
            if (attempt > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(attempt == 1 ? 300 : 900));
            }
            std::ofstream out(part, std::ios::binary | std::ios::trunc);
            if (!out) {
                last_err = "cannot open temp file";
                continue;
            }
            Md5 hasher;
            std::uint64_t received = 0;
            bool write_err = false;

            platform::HttpGetOptions dl_opts;
            dl_opts.user_agent = kUserAgent;
            dl_opts.max_bytes = e.size + 1024;
            dl_opts.allow_url = [](std::string_view u) { return is_allowed_triune_url(u); };
            dl_opts.cancelled = [this]() { return cancel_.load(std::memory_order_relaxed); };

            const auto res = platform::http_get(
                url, dl_opts,
                [&](std::span<const std::byte> chunk) {
                    if (cancel_.load(std::memory_order_relaxed)) return false;
                    out.write(reinterpret_cast<const char*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
                    if (!out) {
                        write_err = true;
                        return false;
                    }
                    hasher.update(chunk);
                    received += chunk.size();
                    p.bytes_done = completed_bytes + std::min(received, e.size);
                    set_progress(p);
                    return true;
                },
                nullptr);

            out.flush();
            out.close();

            if (cancel_.load(std::memory_order_relaxed)) {
                fs::remove(part, ec);
                break;
            }
            if (!res.ok || write_err) {
                fs::remove(part, ec);
                last_err = write_err ? "disk write error"
                                     : (res.error.empty() ? ("HTTP " + std::to_string(res.status)) : res.error);
                continue;
            }
            const std::string got_md5 = to_hex(hasher.finish());
            if (received != e.size || got_md5 != e.md5) {
                fs::remove(part, ec);
                last_err = "checksum/size mismatch";
                continue;
            }
            fs::rename(part, target, ec);
            if (ec) {
                fs::remove(target, ec);
                ec.clear();
                fs::rename(part, target, ec);
            }
            if (ec) {
                fs::remove(part, ec);
                last_err = "rename failed: " + ec.message();
                continue;
            }
            const std::int64_t mtime = file_mtime_ns(target, ec);
            cache[e.rel_path] = CacheEntry{e.size, mtime, e.md5};
            file_ok = true;
            break;
        }

        if (cancel_.load(std::memory_order_relaxed)) {
            fail("Cancelled");
            return;
        }
        if (file_ok) {
            ++p.files_updated;
            completed_bytes += e.size;
        } else {
            ++p.errors;
            log::warn("triune patcher: failed {} ({})", e.rel_path, last_err);
        }
        p.files_done = i + 1;
        p.bytes_done = completed_bytes;
        set_progress(p);
    }

    // Apply deletes list safely inside EverQuest_RoF2.
    p.phase = TriunePatchPhase::ApplyingDeletes;
    p.current_file.clear();
    p.summary = "Applying deletes...";
    set_progress(p);

    for (const std::string& rel : manifest.deletes) {
        if (cancel_.load(std::memory_order_relaxed)) {
            fail("Cancelled");
            return;
        }
        const fs::path target = game_dir / fs::path(rel);
        std::error_code ec;
        if (fs::exists(target, ec) && is_strictly_under_root(game_dir, target)) {
            if (fs::remove(target, ec)) {
                ++p.files_deleted;
                cache.erase(rel);
            }
        }
    }

    save_cache(cpath, cache);

    if (p.files_updated > 0 || p.files_deleted > 0) {
        std::lock_guard lock(mutex_);
        pending_reload_ = true;
    }

    p.running = false;
    p.ok = (p.errors == 0);
    p.phase = TriunePatchPhase::Complete;
    p.current_file.clear();
    p.summary = std::to_string(p.files_updated) + " updated, " + std::to_string(p.files_verified) +
                " verified, " + std::to_string(p.files_deleted) + " removed, " +
                std::to_string(p.files_skipped_windows) + " Windows binaries skipped, " +
                std::to_string(p.errors) + " errors";
    set_progress(p);
}

} // namespace hailstone::app
