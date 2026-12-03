#include "Bitcode.h"

#include <array>
#include <cstdint>
#include <map>
#include <utility>

namespace OpenEra::Graphics
{
namespace
{
// Abbreviation IDs every block has, and the blocks and records read here (LLVM 3.7, which DXIL uses).
constexpr uint64_t kEndBlock = 0;
constexpr uint64_t kEnterSubblock = 1;
constexpr uint64_t kDefineAbbrev = 2;
constexpr uint64_t kUnabbreviatedRecord = 3;
constexpr uint64_t kFirstAbbrev = 4;
constexpr uint64_t kBlockInfoBlock = 0;
constexpr uint64_t kModuleBlock = 8;
constexpr uint64_t kValueSymtabBlock = 14;
constexpr uint64_t kSetBlockId = 1;
constexpr uint64_t kGlobalVariable = 7;
constexpr uint64_t kFunction = 8;
constexpr uint64_t kAlias = 9;
constexpr uint64_t kNewAlias = 14;
constexpr uint64_t kSymbolEntry = 1;
constexpr size_t kFunctionIsPrototype = 2;
constexpr unsigned kTopLevelAbbrevWidth = 2;
constexpr int kDeepestBlock = 16;
constexpr size_t kLongestRecord = 1 << 20;

class BitReader
{
public:
    explicit BitReader(std::span<const std::byte> bytes) noexcept
        : m_bytes(bytes)
    {
    }

    [[nodiscard]] size_t Position() const noexcept { return m_bit; }
    [[nodiscard]] bool AtEnd() const noexcept { return m_bit >= m_bytes.size() * 8; }

    [[nodiscard]] bool Seek(size_t bit) noexcept
    {
        if (bit > m_bytes.size() * 8)
        {
            return false;
        }
        m_bit = bit;
        return true;
    }

    [[nodiscard]] std::optional<uint64_t> Fixed(unsigned width) noexcept
    {
        if (width > 64 || m_bit + width > m_bytes.size() * 8)
        {
            return std::nullopt;
        }
        uint64_t value = 0;
        for (unsigned bit = 0; bit < width; ++bit, ++m_bit)
        {
            const auto byte = std::to_integer<unsigned>(m_bytes.subspan(m_bit / 8).front());
            value |= static_cast<uint64_t>((byte >> (m_bit % 8)) & 1U) << bit;
        }
        return value;
    }

    [[nodiscard]] std::optional<uint64_t> Vbr(unsigned width) noexcept
    {
        if (width < 2 || width > 32)
        {
            return std::nullopt;
        }
        const uint64_t more = uint64_t{1} << (width - 1);
        uint64_t value = 0;
        for (unsigned shift = 0; shift < 64; shift += width - 1)
        {
            const auto chunk = Fixed(width);
            if (!chunk)
            {
                return std::nullopt;
            }
            value |= (*chunk & (more - 1)) << shift;
            if ((*chunk & more) == 0)
            {
                return value;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] bool Align32() noexcept { return Seek((m_bit + 31) / 32 * 32); }

private:
    std::span<const std::byte> m_bytes;
    size_t m_bit = 0;
};

enum class Encoding : uint8_t
{
    Literal,
    Fixed,
    Vbr,
    Array,
    Char6,
    Blob,
};

struct AbbrevOp
{
    Encoding Kind = Encoding::Literal;
    uint64_t Value = 0; // The literal, or the Fixed or VBR width.
};
using Abbrev = std::vector<AbbrevOp>;

struct Record
{
    uint64_t Code = 0;
    std::vector<uint64_t> Operands; // Arrays flattened in; blobs left out.
};

constexpr std::optional<uint64_t> Char6(uint64_t value) noexcept
{
    constexpr std::string_view kChars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";
    if (value >= kChars.size())
    {
        return std::nullopt;
    }
    return static_cast<unsigned char>(kChars.substr(value).front());
}

std::optional<Abbrev> ReadAbbrev(BitReader& reader)
{
    const auto count = reader.Vbr(5);
    if (!count || *count > 64)
    {
        return std::nullopt;
    }
    Abbrev abbrev;
    for (uint64_t index = 0; index < *count; ++index)
    {
        const auto literal = reader.Fixed(1);
        if (!literal)
        {
            return std::nullopt;
        }
        if (*literal != 0)
        {
            const auto value = reader.Vbr(8);
            if (!value)
            {
                return std::nullopt;
            }
            abbrev.push_back({.Kind = Encoding::Literal, .Value = *value});
            continue;
        }
        const auto encoding = reader.Fixed(3);
        if (!encoding || *encoding < 1 || *encoding > 5)
        {
            return std::nullopt;
        }
        AbbrevOp op{.Kind = static_cast<Encoding>(*encoding), .Value = 0};
        if (op.Kind == Encoding::Fixed || op.Kind == Encoding::Vbr)
        {
            const auto width = reader.Vbr(5);
            if (!width || *width > 64)
            {
                return std::nullopt;
            }
            op.Value = *width;
        }
        abbrev.push_back(op);
    }
    return abbrev;
}

// One scalar operand of an abbreviated record.
[[gsl::suppress("type.1")]] std::optional<uint64_t> ReadScalar(BitReader& reader, const AbbrevOp& op) noexcept
{
    switch (op.Kind)
    {
    case Encoding::Literal:
        return op.Value;
    case Encoding::Fixed:
        return reader.Fixed(static_cast<unsigned>(op.Value));
    case Encoding::Vbr:
        return op.Value == 0 ? std::optional<uint64_t>(0) : reader.Vbr(static_cast<unsigned>(op.Value));
    case Encoding::Char6:
    {
        const auto value = reader.Fixed(6);
        return value ? Char6(*value) : std::nullopt;
    }
    default:
        return std::nullopt;
    }
}

std::optional<Record> ReadAbbreviated(BitReader& reader, const Abbrev& abbrev)
{
    std::vector<uint64_t> values;
    for (size_t index = 0; index < abbrev.size(); ++index)
    {
        const AbbrevOp& op = abbrev.at(index);
        if (op.Kind == Encoding::Array)
        {
            const auto length = reader.Vbr(6);
            if (!length || *length > kLongestRecord || index + 1 >= abbrev.size())
            {
                return std::nullopt;
            }
            const AbbrevOp& element = abbrev.at(++index);
            for (uint64_t item = 0; item < *length; ++item)
            {
                const auto value = ReadScalar(reader, element);
                if (!value)
                {
                    return std::nullopt;
                }
                values.push_back(*value);
            }
        }
        else if (op.Kind == Encoding::Blob)
        {
            const auto length = reader.Vbr(6);
            if (!length || !reader.Align32() || !reader.Seek(reader.Position() + (*length * 8)) || !reader.Align32())
            {
                return std::nullopt;
            }
        }
        else
        {
            const auto value = ReadScalar(reader, op);
            if (!value)
            {
                return std::nullopt;
            }
            values.push_back(*value);
        }
    }
    if (values.empty())
    {
        return std::nullopt;
    }
    Record record{.Code = values.front(), .Operands = {}};
    record.Operands.assign(values.begin() + 1, values.end());
    return record;
}

std::optional<Record> ReadUnabbreviated(BitReader& reader)
{
    const auto code = reader.Vbr(6);
    const auto count = reader.Vbr(6);
    if (!code || !count || *count > kLongestRecord)
    {
        return std::nullopt;
    }
    Record record{.Code = *code, .Operands = {}};
    for (uint64_t index = 0; index < *count; ++index)
    {
        const auto value = reader.Vbr(6);
        if (!value)
        {
            return std::nullopt;
        }
        record.Operands.push_back(*value);
    }
    return record;
}

// Walks a module, collecting what DeclaredFunctions needs.
class ModuleReader
{
public:
    explicit ModuleReader(std::span<const std::byte> bitcode)
        : m_reader(bitcode)
    {
    }

    [[nodiscard]] std::optional<std::vector<std::string>> Declared()
    {
        constexpr std::array<uint8_t, 4> kMagic{'B', 'C', 0xC0, 0xDE};
        for (const uint8_t expected : kMagic)
        {
            if (m_reader.Fixed(8) != expected)
            {
                return std::nullopt;
            }
        }
        bool sawModule = false;
        while (!m_reader.AtEnd())
        {
            const auto id = m_reader.Fixed(kTopLevelAbbrevWidth);
            if (!id || *id != kEnterSubblock)
            {
                break; // Trailing padding.
            }
            const auto block = EnterBlock();
            if (!block)
            {
                return std::nullopt;
            }
            if (block->Id == kModuleBlock)
            {
                if (!ReadBlock(kModuleBlock, block->AbbrevWidth, 1))
                {
                    return std::nullopt;
                }
                sawModule = true;
            }
            else if (!m_reader.Seek(block->End))
            {
                return std::nullopt;
            }
        }
        if (!sawModule)
        {
            return std::nullopt;
        }
        std::vector<std::string> declared;
        for (const auto& [value, isPrototype] : m_functions)
        {
            if (isPrototype)
            {
                const auto name = m_names.find(value);
                if (name == m_names.end())
                {
                    return std::nullopt; // A declaration needs its name to be judged.
                }
                declared.push_back(name->second);
            }
        }
        return declared;
    }

private:
    struct Block
    {
        uint64_t Id = 0;
        unsigned AbbrevWidth = 0;
        size_t End = 0;
    };

    std::optional<Block> EnterBlock() noexcept
    {
        const auto id = m_reader.Vbr(8);
        const auto width = m_reader.Vbr(4);
        if (!id || !width || *width < 1 || *width > 32 || !m_reader.Align32())
        {
            return std::nullopt;
        }
        const auto words = m_reader.Fixed(32);
        if (!words)
        {
            return std::nullopt;
        }
        return Block{
            .Id = *id, .AbbrevWidth = static_cast<unsigned>(*width), .End = m_reader.Position() + (*words * 32)};
    }

    [[gsl::suppress("type.1")]] bool ReadBlock(uint64_t blockId, unsigned width, int depth)
    {
        if (depth > kDeepestBlock)
        {
            return false;
        }
        std::vector<Abbrev> abbrevs = m_blockAbbrevs[blockId];
        std::optional<uint64_t> infoTarget; // In BLOCKINFO: the block SETBID named.
        while (true)
        {
            const auto id = m_reader.Fixed(width);
            if (!id)
            {
                return false;
            }
            if (*id == kEndBlock)
            {
                return m_reader.Align32();
            }
            if (*id == kEnterSubblock)
            {
                const auto block = EnterBlock();
                if (!block)
                {
                    return false;
                }
                const bool wanted =
                    block->Id == kBlockInfoBlock || (blockId == kModuleBlock && block->Id == kValueSymtabBlock);
                if (wanted ? !ReadBlock(block->Id, block->AbbrevWidth, depth + 1) : !m_reader.Seek(block->End))
                {
                    return false;
                }
                continue;
            }
            if (*id == kDefineAbbrev)
            {
                auto abbrev = ReadAbbrev(m_reader);
                if (!abbrev)
                {
                    return false;
                }
                if (blockId == kBlockInfoBlock)
                {
                    if (!infoTarget)
                    {
                        return false;
                    }
                    m_blockAbbrevs[*infoTarget].push_back(std::move(*abbrev));
                }
                else
                {
                    abbrevs.push_back(std::move(*abbrev));
                }
                continue;
            }
            std::optional<Record> record;
            if (*id == kUnabbreviatedRecord)
            {
                record = ReadUnabbreviated(m_reader);
            }
            else if (*id - kFirstAbbrev < abbrevs.size())
            {
                record = ReadAbbreviated(m_reader, abbrevs.at(*id - kFirstAbbrev));
            }
            if (!record)
            {
                return false;
            }
            if (blockId == kBlockInfoBlock && record->Code == kSetBlockId && !record->Operands.empty())
            {
                infoTarget = record->Operands.front();
            }
            else if (blockId == kModuleBlock)
            {
                Note(*record);
            }
            else if (blockId == kValueSymtabBlock && record->Code == kSymbolEntry && !record->Operands.empty())
            {
                std::string name;
                for (size_t index = 1; index < record->Operands.size(); ++index)
                {
                    name += static_cast<char>(record->Operands.at(index) & 0xFF);
                }
                m_names[record->Operands.front()] = std::move(name);
            }
        }
    }

    // Global values take value IDs in the order their module records come.
    void Note(const Record& record)
    {
        if (record.Code == kFunction)
        {
            m_functions.emplace(m_nextValue, record.Operands.size() > kFunctionIsPrototype &&
                                                 record.Operands.at(kFunctionIsPrototype) != 0);
        }
        if (record.Code == kGlobalVariable || record.Code == kFunction || record.Code == kAlias ||
            record.Code == kNewAlias)
        {
            ++m_nextValue;
        }
    }

    BitReader m_reader;
    std::map<uint64_t, std::vector<Abbrev>> m_blockAbbrevs;
    std::map<uint64_t, bool> m_functions; // Value ID: whether it's only declared.
    std::map<uint64_t, std::string> m_names;
    uint64_t m_nextValue = 0;
};
} // namespace

std::optional<std::vector<std::string>> DeclaredFunctions(std::span<const std::byte> bitcode) noexcept
{
    try
    {
        return ModuleReader(bitcode).Declared();
    }
    catch (...)
    {
        return std::nullopt;
    }
}
} // namespace OpenEra::Graphics
