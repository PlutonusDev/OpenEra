#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace OpenEra::Graphics
{
// When a title's native console shaders are translated to DXIL, and so when pipelines made of them run.
enum class ShaderMode : uint8_t
{
    Off,     // Never: pipelines with native shaders stay stand-ins, and their work is skipped.
    Cache,   // Only shaders already translated (by `openera bake` or an earlier run); nothing while running.
    Runtime, // The cache, and translating what it lacks when a pipeline is created, keeping the result.
};
[[nodiscard]] std::optional<ShaderMode> ParseShaderMode(std::string_view text) noexcept;

// A shader container's SHA-256, which names it in the cache.
using ShaderHash = std::array<uint8_t, 32>;
[[nodiscard]] std::optional<ShaderHash> HashShader(std::span<const std::byte> container) noexcept;
[[nodiscard]] std::string ToHex(const ShaderHash& hash);

// Where translations are kept. It's renamed whenever the translator's output changes, so older translations
// are made again rather than used.
inline constexpr std::string_view kTranslationFolder = "Dxil3";

// Translated shaders on disk, one file each, and the native containers runs met that had none, for baking.
// Nothing is held in memory past a lookup.
//   <directory>\Dxil3\<hash>.dxil   translated DXIL containers
//   <directory>\Native\<hash>.dxbc  native containers met while running, or found by a scan
class ShaderCache
{
public:
    explicit ShaderCache(std::filesystem::path directory) noexcept
        : m_directory(std::move(directory))
    {
    }

    [[nodiscard]] const std::filesystem::path& Directory() const noexcept { return m_directory; }
    [[nodiscard]] std::optional<std::vector<std::byte>> Find(const ShaderHash& hash) const;
    [[nodiscard]] bool Store(const ShaderHash& hash, std::span<const std::byte> dxil) const;
    // Keeps a native container for baking, once.
    [[nodiscard]] bool Remember(const ShaderHash& hash, std::span<const std::byte> container) const;
    [[nodiscard]] std::vector<std::filesystem::path> Remembered() const;

private:
    std::filesystem::path m_directory;
};

// The cache and mode pipeline creation uses, set by the launcher before a title runs. Without one, shaders
// aren't translated (ShaderMode::Off).
void ConfigureShaderCache(std::filesystem::path directory, ShaderMode mode);
void ResetShaderCache() noexcept;

// DXIL for a native shader container: from the cache, or translated now in runtime mode and kept. Nothing if
// there's none yet; the container is then remembered for baking (except with the mode off).
[[nodiscard]] std::optional<std::vector<std::byte>> ResolveNativeShader(std::span<const std::byte> container) noexcept;

struct BakeResult // NOLINT(bugprone-exception-escape): std::map's implicit members.
{
    size_t Shaders = 0;
    size_t AlreadyCached = 0;
    size_t Translated = 0;
    size_t Untranslated = 0;
    size_t Unreadable = 0;
    std::map<std::string, size_t> Reasons; // Why shaders weren't translated, and how many.
    size_t NativeDecoded = 0;              // Untranslated shaders whose native code decodes.
    size_t NativeInstructions = 0;
    std::map<std::string, size_t> NativeOpcodes; // "VOP2 v_add_f32": instructions across those shaders.
    std::map<std::string, size_t> Unsupported;   // Instructions translated as nothing: in how many shaders.
};

// Called with each instruction a shader translated now has no translation for (the stub summary, in a run).
using UnsupportedInstructionHandler = void (*)(std::string_view mnemonic) noexcept;
void SetUnsupportedInstructionHandler(UnsupportedInstructionHandler handler) noexcept;

// Finds native shader containers stored uncompressed in a title's files and remembers them. Returns how many
// it found. Containers in compressed archives are only met by running the title.
size_t ScanForNativeShaders(const ShaderCache& cache, const std::filesystem::path& folder);

// Translates every remembered native shader the cache lacks, on `jobs` threads.
[[nodiscard]] BakeResult BakeShaders(const ShaderCache& cache, unsigned jobs);
} // namespace OpenEra::Graphics
