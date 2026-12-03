#pragma once

// MD5 (RFC 1321): used by the Project Triune (PTPatcher) filelist_rof.yml manifest verification.

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace hailstone {

using Md5Digest = std::array<std::uint8_t, 16>;

class Md5 {
public:
    Md5();
    void update(std::span<const std::byte> data);
    void update(std::string_view data) { update(std::as_bytes(std::span(data.data(), data.size()))); }
    Md5Digest finish();

private:
    void block(const std::uint8_t* p);

    std::array<std::uint32_t, 4> h_{};
    std::array<std::uint8_t, 64> buf_{};
    std::size_t used_ = 0;
    std::uint64_t length_ = 0;
};

Md5Digest md5(std::span<const std::byte> data);
Md5Digest md5(std::string_view data);
std::optional<Md5Digest> md5_file(const std::filesystem::path& path);

// Lower-case hex, 32 characters; parse_md5 takes either case.
std::string to_hex(const Md5Digest& d);
std::optional<Md5Digest> parse_md5(std::string_view hex);

} // namespace hailstone
