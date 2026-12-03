#include "ShaderCache.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <tuple>

#include <Windows.h>
#include <bcrypt.h>

#include "Core/Logger.h"
#include "Graphics/NativeProgram.h"
#include "Graphics/Rdna2.h"
#include "Graphics/ShaderTranslator.h"

namespace OpenEra::Graphics
{
namespace
{
std::optional<std::vector<std::byte>> ReadBytes(const std::filesystem::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
    {
        return std::nullopt;
    }
    const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    std::vector<std::byte> bytes(text.size());
    std::memcpy(bytes.data(), text.data(), text.size());
    return bytes;
}

// Writes through a temporary file renamed into place, so a reader never sees half a shader and two writers of
// the same shader don't mix.
bool WriteBytes(const std::filesystem::path& path, std::span<const std::byte> bytes)
{
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    auto temporary = path;
    temporary += std::format(".{}.tmp", GetCurrentThreadId());
    {
        std::string text(bytes.size(), '\0');
        std::memcpy(text.data(), bytes.data(), bytes.size());
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream.write(text.data(), std::ssize(text)).flush())
        {
            std::filesystem::remove(temporary, error);
            return false;
        }
    }
    std::filesystem::rename(temporary, path, error);
    if (error)
    {
        std::filesystem::remove(temporary, error);
        return std::filesystem::exists(path, error);
    }
    return true;
}

struct ActiveCache
{
    std::mutex Lock;
    std::shared_ptr<const ShaderCache> Cache;
    ShaderMode Mode = ShaderMode::Off;
};

ActiveCache& Active() noexcept
{
    static ActiveCache active;
    return active;
}
} // namespace

std::optional<ShaderMode> ParseShaderMode(std::string_view text) noexcept
{
    if (text == "off")
    {
        return ShaderMode::Off;
    }
    if (text == "cache")
    {
        return ShaderMode::Cache;
    }
    if (text == "runtime")
    {
        return ShaderMode::Runtime;
    }
    return std::nullopt;
}

std::optional<ShaderHash> HashShader(std::span<const std::byte> container) noexcept
{
    try
    {
        if (container.size() > UINT32_MAX)
        {
            return std::nullopt;
        }
        // BCryptHash takes its input as non-const.
        std::vector<UCHAR> input(container.size());
        std::memcpy(input.data(), container.data(), container.size());
        ShaderHash hash{};
        if (!BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, input.data(),
                                       static_cast<ULONG>(input.size()), hash.data(), sizeof(hash))))
        {
            return std::nullopt;
        }
        return hash;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

std::string ToHex(const ShaderHash& hash)
{
    std::string text;
    text.reserve(hash.size() * 2);
    for (const uint8_t value : hash)
    {
        text += std::format("{:02x}", value);
    }
    return text;
}

std::optional<std::vector<std::byte>> ShaderCache::Find(const ShaderHash& hash) const
{
    return ReadBytes(m_directory / "Dxil" / (ToHex(hash) + ".dxil"));
}

bool ShaderCache::Store(const ShaderHash& hash, std::span<const std::byte> dxil) const
{
    return WriteBytes(m_directory / "Dxil" / (ToHex(hash) + ".dxil"), dxil);
}

bool ShaderCache::Remember(const ShaderHash& hash, std::span<const std::byte> container) const
{
    const auto path = m_directory / "Native" / (ToHex(hash) + ".dxbc");
    std::error_code error;
    return std::filesystem::exists(path, error) || WriteBytes(path, container);
}

std::vector<std::filesystem::path> ShaderCache::Remembered() const
{
    std::vector<std::filesystem::path> paths;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(m_directory / "Native", error))
    {
        if (entry.is_regular_file(error) && entry.path().extension() == ".dxbc")
        {
            paths.push_back(entry.path());
        }
    }
    std::ranges::sort(paths);
    return paths;
}

void ConfigureShaderCache(std::filesystem::path directory, ShaderMode mode)
{
    auto cache = std::make_shared<const ShaderCache>(std::move(directory));
    ActiveCache& active = Active();
    const std::scoped_lock lock(active.Lock);
    active.Cache = std::move(cache);
    active.Mode = mode;
}

void ResetShaderCache() noexcept
{
    ActiveCache& active = Active();
    const std::scoped_lock lock(active.Lock);
    active.Cache.reset();
    active.Mode = ShaderMode::Off;
}

std::optional<std::vector<std::byte>> ResolveNativeShader(std::span<const std::byte> container) noexcept
{
    try
    {
        std::shared_ptr<const ShaderCache> cache;
        ShaderMode mode = ShaderMode::Off;
        {
            ActiveCache& active = Active();
            const std::scoped_lock lock(active.Lock);
            cache = active.Cache;
            mode = active.Mode;
        }
        const auto hash = HashShader(container);
        if (cache == nullptr || mode == ShaderMode::Off || !hash)
        {
            return std::nullopt;
        }
        if (auto found = cache->Find(*hash))
        {
            return found;
        }
        if (mode == ShaderMode::Runtime)
        {
            auto translation = TranslateNativeShader(container);
            if (!translation.Dxil.empty())
            {
                // Used now even if it can't be kept.
                std::ignore = cache->Store(*hash, translation.Dxil);
                return std::move(translation.Dxil);
            }
        }
        std::ignore = cache->Remember(*hash, container);
        return std::nullopt;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

// File positions are 64-bit either way; converting between their signed and unsigned forms is safe here.
[[gsl::suppress("type.1")]] size_t ScanForNativeShaders(const ShaderCache& cache, const std::filesystem::path& folder)
{
    constexpr size_t kChunk = size_t{16} << 20;
    constexpr size_t kLargestContainer = size_t{16} << 20;
    constexpr size_t kHeaderBytes = 0x20;
    constexpr size_t kSizeOffset = 0x18;
    constexpr std::string_view kMagic = "DXBC";
    size_t found = 0;
    std::error_code error;
    std::vector<char> chunk(kChunk);
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             folder, std::filesystem::directory_options::skip_permission_denied, error))
    {
        if (!entry.is_regular_file(error))
        {
            continue;
        }
        std::ifstream stream(entry.path(), std::ios::binary);
        for (uint64_t position = 0; stream;)
        {
            stream.clear();
            stream.seekg(static_cast<std::streamoff>(position));
            stream.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            const auto got = static_cast<size_t>(stream.gcount());
            if (got < kMagic.size())
            {
                break;
            }
            const std::string_view text(chunk.data(), got);
            for (size_t at = text.find(kMagic); at != std::string_view::npos; at = text.find(kMagic, at + 1))
            {
                uint32_t size = 0;
                stream.clear();
                stream.seekg(static_cast<std::streamoff>(position + at + kSizeOffset));
                std::array<char, sizeof(size)> sizeBytes{};
                if (!stream.read(sizeBytes.data(), sizeBytes.size()))
                {
                    continue;
                }
                std::memcpy(&size, sizeBytes.data(), sizeof(size));
                if (size < kHeaderBytes || size > kLargestContainer)
                {
                    continue;
                }
                std::vector<char> container(size);
                stream.seekg(static_cast<std::streamoff>(position + at));
                if (!stream.read(container.data(), static_cast<std::streamsize>(size)))
                {
                    continue;
                }
                const auto bytes = std::as_bytes(std::span(container));
                if (IsNativeShader(bytes))
                {
                    if (const auto hash = HashShader(bytes); hash && cache.Remember(*hash, bytes))
                    {
                        ++found;
                    }
                }
            }
            if (got < chunk.size())
            {
                break;
            }
            // Overlap the next chunk, so a magic split across two is still found.
            position += got - (kMagic.size() - 1);
        }
    }
    return found;
}

BakeResult BakeShaders(const ShaderCache& cache, unsigned jobs)
{
    const auto paths = cache.Remembered();
    BakeResult result;
    result.Shaders = paths.size();
    std::mutex lock;
    std::atomic<size_t> next{0};
    const auto work = [&]
    {
        for (size_t index = next++; index < paths.size(); index = next++)
        {
            const auto container = ReadBytes(paths.at(index));
            const auto hash = container ? HashShader(*container) : std::nullopt;
            if (!hash)
            {
                const std::scoped_lock guard(lock);
                ++result.Unreadable;
                continue;
            }
            std::error_code error;
            if (std::filesystem::exists(cache.Directory() / "Dxil" / (ToHex(*hash) + ".dxil"), error))
            {
                const std::scoped_lock guard(lock);
                ++result.AlreadyCached;
                continue;
            }
            const auto translation = TranslateNativeShader(*container);
            const bool stored = !translation.Dxil.empty() && cache.Store(*hash, translation.Dxil);
            const auto native = stored ? std::nullopt : ReadNativeProgram(*container);
            const auto decoded = native ? DecodeRdna2Program(native->Code) : std::nullopt;
            const std::scoped_lock guard(lock);
            if (decoded)
            {
                ++result.NativeDecoded;
                result.NativeInstructions += decoded->size();
                for (const auto& instruction : *decoded)
                {
                    const auto opcode = FindRdna2Opcode(instruction.Encoding, instruction.Opcode);
                    ++result.NativeOpcodes[std::format("{} {}", Rdna2EncodingName(instruction.Encoding),
                                                       opcode ? opcode->Mnemonic : std::string_view{})];
                }
            }
            if (stored)
            {
                ++result.Translated;
            }
            else
            {
                ++result.Untranslated;
                ++result.Reasons[translation.Dxil.empty() ? translation.Reason : "couldn't be written"];
            }
        }
    };
    const unsigned threads = std::clamp<unsigned>(jobs == 0 ? std::thread::hardware_concurrency() : jobs, 1,
                                                  static_cast<unsigned>(std::max<size_t>(paths.size(), 1)));
    {
        std::vector<std::jthread> workers;
        for (unsigned thread = 1; thread < threads; ++thread)
        {
            workers.emplace_back(work);
        }
        work();
    }
    return result;
}
} // namespace OpenEra::Graphics
