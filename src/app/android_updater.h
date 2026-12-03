#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#ifdef __ANDROID__
#include <atomic>
#include <mutex>
#include <thread>
#endif

namespace hailstone::app {

struct AndroidReleaseMetadata {
    std::int64_t version_code = 0;
    std::string version_name;
    std::string tag;
    std::string apk_name;
    std::uint64_t apk_size = 0;
    std::string sha256;
    std::string sha256sums_name;
    std::string release_notes_url;
};

// Resolves the Android release-metadata.json URL from hailstone.ini (`update.android_feed_url` or
// `update.android_repo`, falling back to `default_repo`). Returns empty string and sets `error` if invalid.
std::string resolve_android_feed_url(std::string_view feed_url_override,
                                     std::string_view repo_override,
                                     std::string_view default_repo,
                                     std::string& error);

bool parse_android_release_metadata(std::string_view json,
                                    AndroidReleaseMetadata& out,
                                    std::string& error);
std::optional<std::string> find_android_sha256_in_sums(std::string_view sums_text,
                                                       std::string_view target_filename);
std::string format_android_display_version(std::int64_t code,
                                           std::string_view name,
                                           std::string_view installed_name);
std::string make_android_skip_key(std::int64_t version_code);
bool is_android_update_skipped(std::string_view saved_skip,
                               std::int64_t version_code,
                               std::string_view version_name);

#ifdef __ANDROID__

enum class AndroidUpdateState {
    Idle,
    Checking,
    UpToDate,
    Available,
    Downloading,
    Ready,
    Installing,
    Failed,
};

struct AndroidUpdateStatus {
    AndroidUpdateState state = AndroidUpdateState::Idle;
    std::int64_t version_code = 0;
    std::string skip_key;
    std::string version;
    std::string notes;
    std::string error;
    bool has_package = true;
    bool skipped = false;
    std::uint64_t done = 0;
    std::uint64_t total = 0;
};

class AndroidUpdater {
public:
    AndroidUpdater(std::string feed_url,
                   std::string skip_version,
                   std::int64_t installed_version_code,
                   std::string installed_version_name,
                   std::string cache_dir);
    ~AndroidUpdater();

    AndroidUpdater(const AndroidUpdater&) = delete;
    AndroidUpdater& operator=(const AndroidUpdater&) = delete;

    void check();
    void download();
    void install();
    void skip();
    AndroidUpdateStatus status() const;

private:
    void run_check();
    void run_download();
    void start(void (AndroidUpdater::*job)());
    void set_status(const AndroidUpdateStatus& s);
    void handle_install_result(int status, std::string_view message);
    static void on_native_install_result(int status, std::string_view message);

    std::string feed_url_;
    std::string base_url_;
    std::string skip_version_;
    std::int64_t installed_code_ = 0;
    std::string installed_name_;
    std::string cache_dir_;

    mutable std::mutex mutex_;
    AndroidUpdateStatus status_;
    AndroidReleaseMetadata remote_;
    std::string apk_path_;

    std::thread worker_;
    std::atomic<bool> cancel_{false};
    std::atomic<bool> busy_{false};
};

#endif

} // namespace hailstone::app
