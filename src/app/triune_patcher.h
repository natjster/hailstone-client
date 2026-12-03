#pragma once

// Native Project Triune (PTPatcher / nmspatcher.exe) protocol implementation:
// fetches https://patch.bestemu.com/<live|test>/filelist_rof.yml, verifies MD5s,
// skips Windows-only binaries on Android by default, applies deletes safely inside
// EverQuest_RoF2, and atomically downloads missing/outdated files.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace hailstone::app {

enum class TriuneChannel {
    Live,
    Test,
};

enum class TriunePatchMode {
    Check,  // Fetch manifest + cache-assisted scan (no writes/deletes)
    Update, // Fetch manifest + cache-assisted scan + download updates + apply deletes
    Scan,   // Full MD5 integrity scan (bypasses cache) + repair + apply deletes
};

enum class TriunePatchPhase {
    Idle,
    FetchingManifest,
    CheckingFiles,
    ScanningIntegrity,
    Downloading,
    ApplyingDeletes,
    ReloadingAssets,
    Complete,
    Cancelled,
    Failed,
};

struct TriuneManifestEntry {
    std::string raw_name; // e.g. "rof/eqhost.txt"
    std::string rel_path; // e.g. "eqhost.txt"
    std::string md5;      // 32-char lowercase hex
    std::uint64_t size = 0;
};

struct TriuneManifest {
    std::string version;
    std::string download_prefix;
    std::vector<std::string> deletes; // relative paths inside EverQuest_RoF2
    std::vector<TriuneManifestEntry> downloads;
    std::uint64_t skipped_windows = 0;
};

struct TriunePatchProgress {
    TriuneChannel channel = TriuneChannel::Live;
    TriunePatchMode mode = TriunePatchMode::Update;
    TriunePatchPhase phase = TriunePatchPhase::Idle;
    bool running = false;
    bool ok = false;
    std::string manifest_version;
    std::string current_file;
    std::string summary;
    std::string error;

    std::uint64_t files_total = 0;
    std::uint64_t files_done = 0;
    std::uint64_t files_verified = 0;
    std::uint64_t files_need_update = 0;
    std::uint64_t files_updated = 0;
    std::uint64_t files_deleted = 0;
    std::uint64_t files_skipped_windows = 0;
    std::uint64_t errors = 0;

    std::uint64_t bytes_total = 0;
    std::uint64_t bytes_done = 0;
};

// Pure helpers (exposed for unit tests / verification).
bool is_allowed_triune_url(std::string_view url);
std::string percent_encode_triune_path(std::string_view path);
bool is_windows_binary_relpath(std::string_view rel_path);
std::optional<std::string> sanitize_triune_relpath(std::string_view raw_name);
bool parse_triune_manifest(std::string_view yaml, TriuneManifest& out, std::string* error = nullptr,
                           bool skip_windows_binaries = true);

class TriunePatcher {
public:
    TriunePatcher() = default;
    ~TriunePatcher();

    TriunePatcher(const TriunePatcher&) = delete;
    TriunePatcher& operator=(const TriunePatcher&) = delete;

    void set_channel(TriuneChannel ch);
    TriuneChannel channel() const;

    bool start(TriunePatchMode mode, TriuneChannel ch, const std::filesystem::path& game_dir,
               const std::filesystem::path& data_dir);
    void cancel();

    TriunePatchProgress snapshot() const;
    bool take_completed_reload();
    void mark_reloading();
    void mark_reload_done();

private:
    void run(TriunePatchMode mode, TriuneChannel ch, std::filesystem::path game_dir,
             std::filesystem::path data_dir);
    void set_progress(const TriunePatchProgress& p);

    mutable std::mutex mutex_;
    TriunePatchProgress progress_;
    std::atomic<bool> cancel_{false};
    bool pending_reload_ = false;
    std::thread worker_;
};

} // namespace hailstone::app
