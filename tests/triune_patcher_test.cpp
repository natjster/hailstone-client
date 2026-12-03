#include <doctest/doctest.h>

#include <string>

#include "app/triune_patcher.h"

using namespace hailstone::app;

TEST_CASE("triune patcher: valid URLs are allowed") {
    CHECK(is_allowed_triune_url("https://patch.bestemu.com/live/filelist_rof.yml"));
    CHECK(is_allowed_triune_url("HTTPS://PATCH.BESTEMU.COM/test/rof/eqhost.txt"));
    CHECK(is_allowed_triune_url("https://patch.bestemu.com:443/live/rof/a.txt"));
    CHECK(is_allowed_triune_url("https://patch.bestemu.com"));
}

TEST_CASE("triune patcher: adversarial URL bypasses are rejected") {
    // Userinfo tricks
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com:x@other-host/"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com:@other-host/"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com@other-host/"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com:443@other-host/"));
    CHECK_FALSE(is_allowed_triune_url("https://user:pass@patch.bestemu.com/live/"));

    // Authority / delimiter tricks
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com\\other-host/"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com?@other-host"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com#@other-host"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com/live/\\evil"));

    // Host / port confusion
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com./live/"));
    CHECK_FALSE(is_allowed_triune_url("https://sub.patch.bestemu.com/live/"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com.evil.com/live/"));
    CHECK_FALSE(is_allowed_triune_url("https://evil-patch.bestemu.com/live/"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com:/live/"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com:8443/live/"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com:0443/live/"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com:abc/live/"));

    // Scheme & control characters
    CHECK_FALSE(is_allowed_triune_url("http://patch.bestemu.com/live/"));
    CHECK_FALSE(is_allowed_triune_url("ftp://patch.bestemu.com/live/"));
    CHECK_FALSE(is_allowed_triune_url("file:///etc/passwd"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com/live/ file"));
    CHECK_FALSE(is_allowed_triune_url("https://patch.bestemu.com/live/\r\nX: y"));
    CHECK_FALSE(is_allowed_triune_url(""));
    CHECK_FALSE(is_allowed_triune_url("https://"));
}

TEST_CASE("triune patcher: manifest parsing and relpath sanitization") {
    const std::string valid_yaml =
        "version: \"1.0\"\n"
        "downloadprefix: \"https://patch.bestemu.com/live\"\n"
        "deletes:\n"
        "  - name: rof/old.txt\n"
        "downloads:\n"
        "  - name: rof/eqhost.txt\n"
        "    md5: 0123456789abcdef0123456789abcdef\n"
        "    size: 42\n"
        "  - name: rof/eqgame.exe\n"
        "    md5: 0123456789abcdef0123456789abcdef\n"
        "    size: 100\n";

    TriuneManifest m;
    std::string err;
    REQUIRE(parse_triune_manifest(valid_yaml, m, &err, true));
    CHECK(m.download_prefix == "https://patch.bestemu.com/live/");
    REQUIRE(m.downloads.size() == 1);
    CHECK(m.downloads[0].rel_path == "eqhost.txt");
    CHECK(m.skipped_windows == 1);
    REQUIRE(m.deletes.size() == 1);
    CHECK(m.deletes[0] == "old.txt");

    // Reject @ bypass, ? and # in downloadprefix
    for (const char* bad_prefix : {
             "https://patch.bestemu.com@evil.com/live",
             "https://patch.bestemu.com/live?foo=1",
             "https://patch.bestemu.com/live#frag",
         }) {
        const std::string bad_yaml =
            std::string("version: \"1.0\"\ndownloadprefix: \"") + bad_prefix + "\"\ndownloads:\n";
        TriuneManifest bad_m;
        CHECK_FALSE(parse_triune_manifest(bad_yaml, bad_m, &err, true));
    }

    // Relpath sanitization
    CHECK_FALSE(sanitize_triune_relpath("rof/../evil.txt").has_value());
    CHECK_FALSE(sanitize_triune_relpath("/etc/passwd").has_value());
    CHECK_FALSE(sanitize_triune_relpath("rof\\eqhost.txt").has_value());
    CHECK_FALSE(sanitize_triune_relpath("other/eqhost.txt").has_value());
    CHECK(sanitize_triune_relpath("rof/Resources/GlobalLoad.txt") == "Resources/GlobalLoad.txt");
}
