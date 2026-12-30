#pragma once

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lixteen::update::transfer
{
// A stable checkpoint unit independent of the bandwidth-dependent HTTP range.
constexpr std::uint64_t Block = 256 * 1024;
constexpr std::uint64_t MaxBytes = 16ULL << 30;

struct CopySpan
{
    std::uint64_t first, source, blocks;
};

struct Delta
{
    std::string baseHash;
    std::uint64_t baseSize = 0;
    std::vector<CopySpan> spans;
};

// Signed ASCII format: base digest:size[:target block:base byte:count]...
inline Delta ParseMap(std::string_view text, std::uint64_t size)
{
    Delta d;
    if (size > MaxBytes || text.size() < 66 || text.size() > 32768 || text[64] != ':' ||
        text.back() == ':' || text.substr(0, 64).find_first_not_of("0123456789abcdef") != text.npos)
        return {};
    d.baseHash = text.substr(0, 64);
    text.remove_prefix(65);
    auto number = [&](std::uint64_t& n) {
        if (text.empty()) return false;
        const auto end = text.data() + text.size();
        auto [ptr, ec] = std::from_chars(text.data(), end, n);
        if (ec != std::errc{} || (ptr != end && *ptr != ':')) return false;
        text.remove_prefix(ptr == end ? text.size() : ptr - text.data() + 1);
        return true;
    };
    if (!number(d.baseSize) || !d.baseSize || d.baseSize > MaxBytes) return {};
    std::uint64_t last = 0;
    while (!text.empty())
    {
        CopySpan s{};
        if (d.spans.size() >= 512 || !number(s.first) || !number(s.source) ||
            !number(s.blocks) || !s.blocks || s.first < last || s.first > size / Block ||
            s.blocks > size / Block - s.first || s.source > d.baseSize ||
            s.blocks > (d.baseSize - s.source) / Block)
            return {};
        last = s.first + s.blocks;
        d.spans.push_back(s);
    }
    return d;
}

inline unsigned Workers(double bytesPerSecond)
{
    return bytesPerSecond >= 5 * 1048576 ? 8 : bytesPerSecond >= 2 * 1048576 ? 6 :
           bytesPerSecond >= 900 * 1024 ? 4 : 2;
}

// Aim for about one second of work per request and split the tail fairly.
inline std::size_t Batch(double workerRate, std::size_t remaining, unsigned workers)
{
    if (!remaining) return 0;
    const auto fair = (remaining + workers - 1) / workers;
    return std::min(fair, static_cast<std::size_t>(std::clamp(workerRate / Block, 1., 8.)));
}
} // namespace lixteen::update::transfer
