#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

namespace eMule {

/// Single byte range, RFC 9110 §14.1.2. Multiple ranges are not supported.
struct HttpByteRange
{
    enum class Kind { Invalid, Absolute, Suffix };
    struct Bounds {
        std::int64_t start;
        std::int64_t end; // -1 when the last byte is open
    };

    Kind kind = Kind::Invalid;
    std::int64_t first = 0; // absolute start, or suffix length
    std::int64_t last = -1;

    [[nodiscard]] static HttpByteRange parse(std::string_view header)
    {
        constexpr std::string_view prefix = "bytes=";
        if (!header.starts_with(prefix))
            return {};
        header.remove_prefix(prefix.size());
        const auto dash = header.find('-');
        if (dash == std::string_view::npos)
            return {};

        const auto before = header.substr(0, dash);
        const auto after = header.substr(dash + 1);
        bool overflow = false;
        if (before.empty()) {
            const auto length = decimal(after, overflow);
            if (!length || *length == 0)
                return {};
            // A suffix longer than the representation means the whole file.
            return {Kind::Suffix, *length, -1};
        }

        const auto start = decimal(before, overflow);
        if (!start || overflow)
            return {};
        if (after.empty())
            return {Kind::Absolute, *start, -1};

        const auto end = decimal(after, overflow);
        if (!end)
            return {};
        // An oversized end offset is clamped to the representation's end.
        return {Kind::Absolute, *start, *end};
    }

    [[nodiscard]] std::optional<Bounds> resolve(std::int64_t size) const
    {
        if (kind == Kind::Absolute)
            return Bounds{first, last};
        if (kind != Kind::Suffix || size <= 0)
            return std::nullopt;
        return Bounds{size - std::min(first, size), size - 1};
    }

private:
    // Saturation is intentional for the length of a suffix or a final offset.
    // For a first offset the caller instead rejects overflow as unsatisfiable.
    [[nodiscard]] static std::optional<std::int64_t> decimal(std::string_view digits, bool& overflow)
    {
        if (digits.empty())
            return std::nullopt;
        constexpr auto max = std::numeric_limits<std::int64_t>::max();
        std::int64_t n = 0;
        overflow = false;
        for (const char c : digits) {
            if (c < '0' || c > '9')
                return std::nullopt;
            const auto d = c - '0';
            if (overflow || n > (max - d) / 10) {
                n = max;
                overflow = true;
            } else {
                n = n * 10 + d;
            }
        }
        return n;
    }
};

} // namespace eMule
