#include <doctest/doctest.h>

#include <string>

#include "app/android_updater.h"
#include "core/config.h"
#include "scratch_dir.h"

using namespace hailstone;
using namespace hailstone::app;

TEST_CASE("android updater: skip key persists across restart without blocking newer builds") {
    hailstone::test::ScratchDir scratch("android_updater");
    const auto ini_path = scratch.path() / "hailstone.ini";

    // Installed: 0.7.4-beta (build 1), Remote: 0.7.4-beta (build 2)
    const std::string display = format_android_display_version(2, "0.7.4-beta", "0.7.4-beta");
    CHECK(display == "0.7.4-beta (build 2)");

    const std::string skip_key = make_android_skip_key(2);
    CHECK(skip_key == "2");

    {
        Config cfg;
        cfg.set("update.skip", skip_key);
        REQUIRE(cfg.save(ini_path));
    }

    Config reloaded;
    REQUIRE(reloaded.load(ini_path));
    const std::string saved_skip = reloaded.get("update.skip").value_or("");
    CHECK(saved_skip == "2");

    // Build 2 is skipped on restart
    CHECK(is_android_update_skipped(saved_skip, 2, "0.7.4-beta"));
    // Build 3 (same version_name) is NOT skipped
    CHECK_FALSE(is_android_update_skipped(saved_skip, 3, "0.7.4-beta"));
}

TEST_CASE("android updater: canonical skip key does not block hotfixes on different version_name") {
    const std::string skip_key = make_android_skip_key(2);
    CHECK(skip_key == "2");
    CHECK(is_android_update_skipped(skip_key, 2, "0.7.5-beta"));
    CHECK_FALSE(is_android_update_skipped(skip_key, 3, "0.7.5-beta"));
}

TEST_CASE("android updater: legacy skip formats and edge cases") {
    // Legacy display string saved before fix
    CHECK(is_android_update_skipped("0.7.4-beta (build 2)", 2, "0.7.4-beta"));
    CHECK_FALSE(is_android_update_skipped("0.7.4-beta (build 2)", 3, "0.7.4-beta"));

    // Legacy version_name saved before fix
    CHECK(is_android_update_skipped("0.7.5-beta", 2, "0.7.5-beta"));

    // Whitespace padding
    CHECK(is_android_update_skipped(" 2 ", 2, "0.7.4-beta"));

    // Empty, garbage, or zero version_code
    CHECK_FALSE(is_android_update_skipped("", 2, "0.7.4-beta"));
    CHECK_FALSE(is_android_update_skipped("   ", 2, "0.7.4-beta"));
    CHECK_FALSE(is_android_update_skipped("not-a-version", 2, "0.7.4-beta"));
    CHECK_FALSE(is_android_update_skipped("2", 0, "0.7.4-beta"));
    CHECK(make_android_skip_key(0).empty());
    CHECK(make_android_skip_key(-5).empty());
}

TEST_CASE("android updater: feed URL validation") {
    std::string err;
    CHECK(resolve_android_feed_url("https://example.com/release-metadata.json", "", "owner/repo", err) ==
          "https://example.com/release-metadata.json");
    CHECK(resolve_android_feed_url("http://127.0.0.1:8080/release-metadata.json", "", "owner/repo", err) ==
          "http://127.0.0.1:8080/release-metadata.json");
    CHECK(resolve_android_feed_url("http://example.com/release-metadata.json", "", "owner/repo", err).empty());
    CHECK_FALSE(err.empty());

    err.clear();
    CHECK(resolve_android_feed_url("", "", "natjster/hailstone-client", err) ==
          "https://github.com/natjster/hailstone-client/releases/latest/download/release-metadata.json");
    CHECK(err.empty());
}

TEST_CASE("android updater: release metadata parsing") {
    const std::string valid_sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const std::string valid_json = R"({
        "version_code": 12,
        "version_name": "0.7.4-beta",
        "tag": "android-triune-b12",
        "apk_name": "hailstone-triune-arm64-v8a.apk",
        "apk_size": 29500000,
        "sha256": ")" + valid_sha + R"("
    })";

    AndroidReleaseMetadata meta;
    std::string err;
    REQUIRE(parse_android_release_metadata(valid_json, meta, err));
    CHECK(meta.version_code == 12);
    CHECK(meta.version_name == "0.7.4-beta");
    CHECK(meta.apk_name == "hailstone-triune-arm64-v8a.apk");
    CHECK(meta.sha256sums_name == "SHA256SUMS");

    // Reject path traversal in apk_name
    const std::string bad_path_json = R"({
        "version_code": 12,
        "version_name": "0.7.4-beta",
        "apk_name": "../evil.apk",
        "apk_size": 100,
        "sha256": ")" + valid_sha + R"("
    })";
    AndroidReleaseMetadata bad_meta;
    CHECK_FALSE(parse_android_release_metadata(bad_path_json, bad_meta, err));

    // Reject bad sha256
    const std::string bad_sha_json = R"({
        "version_code": 12,
        "version_name": "0.7.4-beta",
        "apk_name": "app.apk",
        "apk_size": 100,
        "sha256": "deadbeef"
    })";
    CHECK_FALSE(parse_android_release_metadata(bad_sha_json, bad_meta, err));

    // Reject version_code <= 0
    const std::string bad_code_json = R"({
        "version_code": 0,
        "version_name": "0.7.4-beta",
        "apk_name": "app.apk",
        "apk_size": 100,
        "sha256": ")" + valid_sha + R"("
    })";
    CHECK_FALSE(parse_android_release_metadata(bad_code_json, bad_meta, err));
}
