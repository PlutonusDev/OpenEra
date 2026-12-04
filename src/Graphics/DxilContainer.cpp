#include "DxilContainer.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>

namespace OpenEra::Graphics
{
namespace
{
template <typename T>
std::optional<T> ReadAt(std::span<const std::byte> bytes, size_t offset) noexcept
{
    if (offset > bytes.size() || bytes.size() - offset < sizeof(T))
    {
        return std::nullopt;
    }
    T value{};
    std::memcpy(&value, bytes.subspan(offset).data(), sizeof(T));
    return value;
}

template <typename T>
void Append(std::vector<std::byte>& bytes, const T& value)
{
    const auto raw = std::as_bytes(std::span(&value, 1));
    bytes.insert(bytes.end(), raw.begin(), raw.end());
}

constexpr std::array<uint32_t, 64> kShifts{7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                           5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                           4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                           6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
// floor(abs(sin(i + 1)) * 2^32), as RFC 1321 gives them.
constexpr std::array<uint32_t, 64> kSines{
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};

using Block = std::array<std::byte, 64>;

void Rounds(std::array<uint32_t, 4>& state, const Block& block) noexcept
{
    std::array<uint32_t, 16> words{};
    std::memcpy(words.data(), block.data(), block.size());
    auto [a, b, c, d] = state;
    for (uint32_t step = 0; step < 64; ++step)
    {
        uint32_t mixed = 0;
        uint32_t word = 0;
        if (step < 16)
        {
            mixed = (b & c) | (~b & d);
            word = step;
        }
        else if (step < 32)
        {
            mixed = (d & b) | (~d & c);
            word = ((5 * step) + 1) % 16;
        }
        else if (step < 48)
        {
            mixed = b ^ c ^ d;
            word = ((3 * step) + 5) % 16;
        }
        else
        {
            mixed = c ^ (b | ~d);
            word = (7 * step) % 16;
        }
        mixed += a + kSines.at(step) + words.at(word);
        a = d;
        d = c;
        c = b;
        b += std::rotl(mixed, static_cast<int>(kShifts.at(step)));
    }
    state = {state.at(0) + a, state.at(1) + b, state.at(2) + c, state.at(3) + d};
}
} // namespace

std::optional<std::vector<ContainerPart>> ReadContainer(std::span<const std::byte> container)
{
    const auto header = ReadAt<ContainerHeader>(container, 0);
    if (!header || header->Magic != kContainerMagic || header->ContainerSize > container.size() ||
        header->PartCount > 64)
    {
        return std::nullopt;
    }
    const auto bytes = container.first(header->ContainerSize);
    std::vector<ContainerPart> parts;
    for (uint32_t index = 0; index < header->PartCount; ++index)
    {
        const auto offset = ReadAt<uint32_t>(bytes, sizeof(ContainerHeader) + (index * sizeof(uint32_t)));
        const auto part = offset ? ReadAt<PartHeader>(bytes, *offset) : std::nullopt;
        if (!part || bytes.size() - *offset - sizeof(PartHeader) < part->PartSize)
        {
            return std::nullopt;
        }
        parts.push_back({.FourCc = part->FourCc, .Data = bytes.subspan(*offset + sizeof(PartHeader), part->PartSize)});
    }
    return parts;
}

// PSV0 starts with its runtime information's size and the information, then the resource count and, if there are
// any, each binding's size and the bindings, each starting with its type, space, and lower and upper registers.
bool BindsRegisterSpace(std::span<const std::byte> container, uint32_t space) noexcept
{
    constexpr uint32_t kValidationPart = FourCc('P', 'S', 'V', '0');
    constexpr size_t kSpaceOffset = 4;
    constexpr uint32_t kSmallestBinding = 16;
    try
    {
        const auto parts = ReadContainer(container);
        if (!parts)
        {
            return false;
        }
        const auto validation =
            std::ranges::find_if(*parts, [](const ContainerPart& part) { return part.FourCc == kValidationPart; });
        if (validation == parts->end())
        {
            return false;
        }
        const auto data = validation->Data;
        const auto infoBytes = ReadAt<uint32_t>(data, 0);
        const size_t resources = sizeof(uint32_t) + infoBytes.value_or(0);
        const auto count = ReadAt<uint32_t>(data, resources);
        const auto bindingBytes = ReadAt<uint32_t>(data, resources + sizeof(uint32_t));
        if (!infoBytes || !count || !bindingBytes || *bindingBytes < kSmallestBinding)
        {
            return false;
        }
        const size_t first = resources + (2 * sizeof(uint32_t));
        for (size_t index = 0; index < *count; ++index)
        {
            const auto bound = ReadAt<uint32_t>(data, first + (index * *bindingBytes) + kSpaceOffset);
            if (!bound)
            {
                return false;
            }
            if (*bound == space)
            {
                return true;
            }
        }
        return false;
    }
    catch (...)
    {
        return false;
    }
}

std::optional<std::span<const std::byte>> ProgramBitcode(std::span<const std::byte> dxilPart) noexcept
{
    const auto header = ReadAt<ProgramHeader>(dxilPart, 0);
    if (!header || header->DxilMagic != kDxilPart)
    {
        return std::nullopt;
    }
    const size_t start = kBitcodeOffsetBase + header->BitcodeOffset;
    if (start < sizeof(ProgramHeader) || start > dxilPart.size() || dxilPart.size() - start < header->BitcodeSize)
    {
        return std::nullopt;
    }
    const auto bitcode = dxilPart.subspan(start, header->BitcodeSize);
    constexpr std::array<std::byte, 4> kMagic{std::byte{'B'}, std::byte{'C'}, std::byte{0xC0}, std::byte{0xDE}};
    if (bitcode.size() < kMagic.size() || !std::ranges::equal(bitcode.first(kMagic.size()), kMagic))
    {
        return std::nullopt;
    }
    return bitcode;
}

[[gsl::suppress("type.1")]] std::vector<std::byte> WriteContainer(std::span<const ContainerPart> parts)
{
    std::vector<std::byte> body;
    std::vector<uint32_t> offsets;
    const size_t headerBytes = sizeof(ContainerHeader) + (parts.size() * sizeof(uint32_t));
    for (const ContainerPart& part : parts)
    {
        offsets.push_back(static_cast<uint32_t>(headerBytes + body.size()));
        Append(body, PartHeader{.FourCc = part.FourCc, .PartSize = static_cast<uint32_t>(part.Data.size())});
        body.insert(body.end(), part.Data.begin(), part.Data.end());
    }
    std::vector<std::byte> container;
    container.reserve(headerBytes + body.size());
    Append(container, ContainerHeader{.Magic = kContainerMagic,
                                      .Digest = {},
                                      .MajorVersion = 1,
                                      .MinorVersion = 0,
                                      .ContainerSize = static_cast<uint32_t>(headerBytes + body.size()),
                                      .PartCount = static_cast<uint32_t>(parts.size())});
    for (const uint32_t offset : offsets)
    {
        Append(container, offset);
    }
    container.insert(container.end(), body.begin(), body.end());
    constexpr size_t kDigestStart = offsetof(ContainerHeader, Digest);
    constexpr size_t kDigestEnd = kDigestStart + sizeof(ContainerHeader::Digest);
    const auto digest = ContainerDigest(std::span<const std::byte>(container).subspan(kDigestEnd));
    std::ranges::copy(std::as_bytes(std::span(digest)), container.begin() + kDigestStart);
    return container;
}

[[gsl::suppress("type.1")]] std::array<uint8_t, 16> ContainerDigest(std::span<const std::byte> afterDigest) noexcept
{
    std::array<uint32_t, 4> state{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    const size_t whole = afterDigest.size() / 64 * 64;
    Block block{};
    for (size_t offset = 0; offset < whole; offset += 64)
    {
        std::ranges::copy(afterDigest.subspan(offset, 64), block.begin());
        Rounds(state, block);
    }
    // The final block starts with the length in bits and ends with (length * 2) | 1, where MD5 puts its 64-bit
    // length; a tail too long to share a block with them gets a block of its own first.
    const auto rest = afterDigest.subspan(whole);
    const auto bits = static_cast<uint32_t>(afterDigest.size() * 8);
    const auto closing = static_cast<uint32_t>((afterDigest.size() * 2) | 1);
    constexpr std::byte kPadStart{0x80};
    block.fill(std::byte{0});
    if (rest.size() < 56)
    {
        std::memcpy(block.data(), &bits, sizeof(bits));
        std::ranges::copy(rest, block.begin() + sizeof(bits));
        block.at(sizeof(bits) + rest.size()) = kPadStart;
    }
    else
    {
        std::ranges::copy(rest, block.begin());
        block.at(rest.size()) = kPadStart;
        Rounds(state, block);
        block.fill(std::byte{0});
        std::memcpy(block.data(), &bits, sizeof(bits));
    }
    std::memcpy(std::span(block).last(sizeof(closing)).data(), &closing, sizeof(closing));
    Rounds(state, block);
    std::array<uint8_t, 16> digest{};
    std::memcpy(digest.data(), state.data(), digest.size());
    return digest;
}
} // namespace OpenEra::Graphics
