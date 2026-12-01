// DEFLATE (RFC 1951) and zlib (RFC 1950) decoding, written from the RFCs.
#include "Inflate.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <utility>

// Bit-level decoding and addressing: conversions between integer widths are the work here, and every index is checked
// against its buffer before use.
#pragma warning(disable : 26446 26451 26472)

namespace OpenEra::Core
{
// The decoders below check every index against their buffers before using it, in their hot loops.
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
namespace
{
constexpr uint32_t kMaxBits = 15;
constexpr uint32_t kFastBits = 10;
constexpr size_t kLiteralCodes = 288;
constexpr size_t kDistanceCodes = 30;

// Least-significant-bit-first bits of the data.
class BitReader
{
public:
    explicit BitReader(std::span<const std::byte> data) noexcept
        : m_data(data)
    {
    }

    // The next `count` bits (up to 32), consumed. Past the end, Overrun() becomes true.
    uint32_t Take(uint32_t count) noexcept
    {
        const uint32_t value = Peek(count);
        Drop(count);
        return value;
    }

    // The next `count` bits without consuming them; missing bits past the end read as zeros.
    [[gsl::suppress("type.1")]] uint32_t Peek(uint32_t count) noexcept
    {
        Fill(count);
        // At most 32 bits: the narrowing keeps them all.
        return static_cast<uint32_t>(m_buffer & ((static_cast<uint64_t>(1) << count) - 1));
    }

    void Drop(uint32_t count) noexcept
    {
        if (count > m_count)
        {
            m_overrun = true;
            m_buffer = 0;
            m_count = 0;
            return;
        }
        m_buffer >>= count;
        m_count -= count;
    }

    // Skips to the next byte boundary, and hands back the byte position there.
    size_t AlignToByte() noexcept
    {
        Drop(m_count % 8);
        const size_t position = m_position - (m_count / 8);
        m_buffer = 0;
        m_count = 0;
        m_position = position;
        return position;
    }

    void Seek(size_t position) noexcept
    {
        m_position = position;
        m_buffer = 0;
        m_count = 0;
    }

    [[nodiscard]] bool Overrun() const noexcept { return m_overrun; }
    [[nodiscard]] std::span<const std::byte> Data() const noexcept { return m_data; }

private:
    [[gsl::suppress("bounds.4")]] void Fill(uint32_t count) noexcept
    {
        constexpr uint32_t kByteBits = 8;
        while (m_count < count && m_position < m_data.size())
        {
            m_buffer |= std::to_integer<uint64_t>(m_data[m_position]) << m_count;
            m_count += kByteBits;
            ++m_position;
        }
    }

    std::span<const std::byte> m_data;
    size_t m_position = 0;
    uint64_t m_buffer = 0;
    uint32_t m_count = 0;
    bool m_overrun = false;
};

constexpr uint32_t Reverse(uint32_t code, uint32_t length) noexcept
{
    uint32_t reversed = 0;
    for (uint32_t bit = 0; bit < length; ++bit)
    {
        reversed = (reversed << 1U) | ((code >> bit) & 1U);
    }
    return reversed;
}

// A canonical Huffman code: a table of the codes up to kFastBits long, and the counts and symbols for longer
// ones, decoded a bit at a time.
class Huffman
{
public:
    // False for lengths that don't make a prefix code.
    bool Build(std::span<const uint8_t> lengths) noexcept
    {
        m_count.fill(0);
        m_fast.fill(0);
        for (const uint8_t length : lengths)
        {
            ++m_count.at(length);
        }
        m_count.at(0) = 0;
        int32_t left = 1;
        for (uint32_t length = 1; length <= kMaxBits; ++length)
        {
            left = (left * 2) - m_count.at(length);
            if (left < 0)
            {
                return false; // Over-subscribed.
            }
        }
        std::array<uint16_t, kMaxBits + 2> offsets{};
        for (uint32_t length = 1; length <= kMaxBits; ++length)
        {
            offsets.at(length + 1) = static_cast<uint16_t>(offsets.at(length) + m_count.at(length));
        }
        std::array<uint32_t, kMaxBits + 1> next{};
        uint32_t code = 0;
        for (uint32_t length = 1; length <= kMaxBits; ++length)
        {
            code = (code + m_count.at(length - 1)) << 1U;
            next.at(length) = code;
        }
        for (size_t symbol = 0; symbol < lengths.size(); ++symbol)
        {
            const uint32_t length = lengths[symbol];
            if (length == 0)
            {
                continue;
            }
            m_symbols.at(offsets.at(length)++) = static_cast<uint16_t>(symbol);
            const uint32_t assigned = next.at(length)++;
            if (length <= kFastBits)
            {
                const auto entry = static_cast<uint16_t>((symbol << 4U) | length);
                for (uint32_t index = Reverse(assigned, length); index < m_fast.size(); index += 1U << length)
                {
                    m_fast.at(index) = entry;
                }
            }
        }
        return true;
    }

    // The next symbol, or -1 for bits that are no code.
    int32_t Decode(BitReader& bits) const noexcept
    {
        const uint16_t entry = m_fast.at(bits.Peek(kFastBits));
        if (entry != 0)
        {
            bits.Drop(entry & 0xFU);
            return entry >> 4U;
        }
        int32_t code = 0;
        int32_t first = 0;
        int32_t index = 0;
        for (uint32_t length = 1; length <= kMaxBits; ++length)
        {
            code |= static_cast<int32_t>(bits.Take(1));
            const int32_t count = m_count.at(length);
            if (code - count < first)
            {
                const int32_t at = index + (code - first);
                return m_symbols.at(static_cast<size_t>(at));
            }
            index += count;
            first = (first + count) << 1;
            code <<= 1;
            if (bits.Overrun())
            {
                return -1;
            }
        }
        return -1;
    }

private:
    std::array<uint16_t, static_cast<size_t>(1) << kFastBits> m_fast{}; // symbol << 4 | length; 0 for longer codes.
    std::array<uint16_t, kMaxBits + 1> m_count{};
    std::array<uint16_t, kLiteralCodes> m_symbols{};
};

constexpr std::array<uint16_t, 29> kLengthBase{3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                               31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::array<uint8_t, 29> kLengthExtra{0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                               2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr std::array<uint16_t, kDistanceCodes> kDistanceBase{
    1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr std::array<uint8_t, kDistanceCodes> kDistanceExtra{0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                                             6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

// Writes a block's literals and copies until its end-of-block code.
bool InflateCodes(BitReader& bits, const Huffman& literals, const Huffman& distances, std::span<std::byte> out,
                  size_t& written) noexcept
{
    constexpr int32_t kEndOfBlock = 256;
    while (true)
    {
        const int32_t symbol = literals.Decode(bits);
        if (symbol < 0 || bits.Overrun())
        {
            return false;
        }
        if (symbol < kEndOfBlock)
        {
            if (written >= out.size())
            {
                return false;
            }
            out[written++] = static_cast<std::byte>(symbol);
            continue;
        }
        if (symbol == kEndOfBlock)
        {
            return true;
        }
        const auto lengthCode = static_cast<size_t>(symbol - kEndOfBlock - 1);
        if (lengthCode >= kLengthBase.size())
        {
            return false;
        }
        const size_t length = kLengthBase.at(lengthCode) + bits.Take(kLengthExtra.at(lengthCode));
        const int32_t distanceCode = distances.Decode(bits);
        if (distanceCode < 0 || std::cmp_greater_equal(distanceCode, kDistanceCodes))
        {
            return false;
        }
        const auto index = static_cast<size_t>(distanceCode);
        const size_t distance = kDistanceBase.at(index) + bits.Take(kDistanceExtra.at(index));
        if (bits.Overrun() || distance > written || length > out.size() - written)
        {
            return false;
        }
        // Byte by byte: a copy may overlap what it writes.
        for (size_t at = 0; at < length; ++at)
        {
            out[written + at] = out[written + at - distance];
        }
        written += length;
    }
}

// The codes are built once, when first needed; building them doesn't throw.
[[gsl::suppress("f.6")]] bool FixedBlock(BitReader& bits, std::span<std::byte> out, size_t& written) noexcept
{
    static const auto kCodes = []
    {
        constexpr size_t kNineBitStart = 144;
        constexpr size_t kSevenBitStart = 256;
        constexpr size_t kEightBitAgain = 280;
        std::array<uint8_t, kLiteralCodes> literalLengths{};
        for (size_t symbol = 0; symbol < kLiteralCodes; ++symbol)
        {
            uint8_t length = 8;
            if (symbol >= kNineBitStart && symbol < kSevenBitStart)
            {
                length = 9;
            }
            else if (symbol >= kSevenBitStart && symbol < kEightBitAgain)
            {
                length = 7;
            }
            literalLengths.at(symbol) = length;
        }
        std::array<uint8_t, kDistanceCodes> distanceLengths{};
        distanceLengths.fill(5);
        std::pair<Huffman, Huffman> built;
        built.first.Build(literalLengths);
        built.second.Build(distanceLengths);
        return built;
    }();
    return InflateCodes(bits, kCodes.first, kCodes.second, out, written);
}

bool DynamicBlock(BitReader& bits, std::span<std::byte> out, size_t& written) noexcept
{
    constexpr std::array<uint8_t, 19> kOrder{16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    const uint32_t literalCount = bits.Take(5) + 257;
    const uint32_t distanceCount = bits.Take(5) + 1;
    const uint32_t lengthCount = bits.Take(4) + 4;
    if (literalCount > kLiteralCodes - 2 || distanceCount > kDistanceCodes)
    {
        return false;
    }
    std::array<uint8_t, 19> lengthLengths{};
    for (uint32_t index = 0; index < lengthCount; ++index)
    {
        lengthLengths.at(kOrder.at(index)) = static_cast<uint8_t>(bits.Take(3));
    }
    Huffman lengthCode;
    if (bits.Overrun() || !lengthCode.Build(lengthLengths))
    {
        return false;
    }
    std::array<uint8_t, kLiteralCodes + kDistanceCodes> lengths{};
    const uint32_t total = literalCount + distanceCount;
    for (uint32_t index = 0; index < total;)
    {
        constexpr int32_t kRepeatPrevious = 16;
        constexpr int32_t kShortZeros = 17;
        const int32_t symbol = lengthCode.Decode(bits);
        if (symbol < 0 || bits.Overrun())
        {
            return false;
        }
        if (symbol < kRepeatPrevious)
        {
            lengths.at(index++) = static_cast<uint8_t>(symbol);
            continue;
        }
        uint8_t value = 0;
        uint32_t repeat = 0;
        if (symbol == kRepeatPrevious)
        {
            if (index == 0)
            {
                return false;
            }
            value = lengths.at(index - 1);
            repeat = 3 + bits.Take(2);
        }
        else if (symbol == kShortZeros)
        {
            repeat = 3 + bits.Take(3);
        }
        else
        {
            repeat = 11 + bits.Take(7);
        }
        if (index + repeat > total)
        {
            return false;
        }
        for (; repeat > 0; --repeat)
        {
            lengths.at(index++) = value;
        }
    }
    constexpr size_t kEndOfBlock = 256;
    Huffman literals;
    Huffman distances;
    const std::span all(lengths);
    if (lengths.at(kEndOfBlock) == 0 || !literals.Build(all.first(literalCount)) ||
        !distances.Build(all.subspan(literalCount, distanceCount)))
    {
        return false;
    }
    return InflateCodes(bits, literals, distances, out, written);
}

bool StoredBlock(BitReader& bits, std::span<std::byte> out, size_t& written) noexcept
{
    const size_t at = bits.AlignToByte();
    const auto data = bits.Data();
    constexpr size_t kHeader = 4;
    if (at > data.size() || data.size() - at < kHeader)
    {
        return false;
    }
    const auto byte = [&](size_t index) noexcept { return std::to_integer<uint32_t>(data[at + index]); };
    const uint32_t length = byte(0) | (byte(1) << 8U);
    const uint32_t check = byte(2) | (byte(3) << 8U);
    if ((length ^ 0xFFFFU) != check || data.size() - at - kHeader < length || out.size() - written < length)
    {
        return false;
    }
    std::memcpy(out.subspan(written).data(), data.subspan(at + kHeader).data(), length);
    written += length;
    bits.Seek(at + kHeader + length);
    return true;
}

// Inflates DEFLATE data; `consumed` is where its last block ended, rounded up to a byte.
std::optional<size_t> Inflate(std::span<const std::byte> data, std::span<std::byte> out, size_t& consumed) noexcept
{
    BitReader bits(data);
    size_t written = 0;
    bool last = false;
    while (!last)
    {
        last = bits.Take(1) != 0;
        bool ok = false;
        switch (bits.Take(2))
        {
        case 0:
            ok = StoredBlock(bits, out, written);
            break;
        case 1:
            ok = FixedBlock(bits, out, written);
            break;
        case 2:
            ok = DynamicBlock(bits, out, written);
            break;
        default:
            ok = false;
            break;
        }
        if (!ok || bits.Overrun())
        {
            return std::nullopt;
        }
    }
    consumed = bits.AlignToByte();
    return written;
}

uint32_t Adler32(std::span<const std::byte> data) noexcept
{
    constexpr uint32_t kModulus = 65521;
    constexpr size_t kBlock = 5552; // The most bytes before the sums can overflow 32 bits.
    uint32_t low = 1;
    uint32_t high = 0;
    while (!data.empty())
    {
        const auto chunk = data.first(std::min(data.size(), kBlock));
        for (const std::byte value : chunk)
        {
            low += std::to_integer<uint32_t>(value);
            high += low;
        }
        low %= kModulus;
        high %= kModulus;
        data = data.subspan(chunk.size());
    }
    return (high << 16U) | low;
}
} // namespace

std::optional<size_t> InflateRaw(std::span<const std::byte> data, std::span<std::byte> out) noexcept
{
    size_t consumed = 0;
    return Inflate(data, out, consumed);
}

std::optional<size_t> InflateZlib(std::span<const std::byte> stream, std::span<std::byte> out) noexcept
{
    constexpr size_t kHeader = 2;
    constexpr size_t kTrailer = 4;
    constexpr uint32_t kDeflate = 8;
    constexpr uint32_t kPresetDictionary = 0x20;
    constexpr uint32_t kCheckModulus = 31;
    if (stream.size() < kHeader + kTrailer)
    {
        return std::nullopt;
    }
    const auto method = std::to_integer<uint32_t>(stream.front());
    const auto flags = std::to_integer<uint32_t>(stream[1]);
    if ((method & 0xFU) != kDeflate || ((method << 8U) | flags) % kCheckModulus != 0 ||
        (flags & kPresetDictionary) != 0)
    {
        return std::nullopt;
    }
    size_t consumed = 0;
    const auto written = Inflate(stream.subspan(kHeader), out, consumed);
    if (!written || stream.size() - kHeader - consumed < kTrailer)
    {
        return std::nullopt;
    }
    const auto check = stream.subspan(kHeader + consumed, kTrailer);
    const uint32_t expected = (std::to_integer<uint32_t>(check[0]) << 24U) |
                              (std::to_integer<uint32_t>(check[1]) << 16U) |
                              (std::to_integer<uint32_t>(check[2]) << 8U) | std::to_integer<uint32_t>(check[3]);
    if (Adler32(out.first(*written)) != expected)
    {
        return std::nullopt;
    }
    return written;
}
// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
} // namespace OpenEra::Core
