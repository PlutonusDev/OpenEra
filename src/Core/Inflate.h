#pragma once

#include <cstddef>
#include <optional>
#include <span>

namespace OpenEra::Core
{
// Inflates a zlib stream (RFC 1950: a two-byte header, DEFLATE data per RFC 1951, an Adler-32 check) into
// `out`. Returns the bytes written, or nothing for a stream that's malformed, fails its check, or doesn't fit.
[[nodiscard]] std::optional<size_t> InflateZlib(std::span<const std::byte> stream, std::span<std::byte> out) noexcept;

// Inflates raw DEFLATE data (RFC 1951) into `out`. Returns the bytes written, or nothing.
[[nodiscard]] std::optional<size_t> InflateRaw(std::span<const std::byte> data, std::span<std::byte> out) noexcept;
} // namespace OpenEra::Core
