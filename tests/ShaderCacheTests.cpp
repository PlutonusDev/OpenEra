#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "Graphics/ShaderCache.h"
#include "Graphics/ShaderTranslator.h"

using namespace OpenEra::Graphics;

namespace
{
// A DXBC container with one DXIL part whose 24-byte program header is followed by "XDAT", as the console
// compiler stores native GPU code. `marker` varies the bytes, so containers hash differently.
std::vector<std::byte> NativeContainer(uint32_t marker = 0)
{
    // "DXBC", "DXIL" and "XDAT" as little-endian words.
    constexpr uint32_t kDxbc = 0x4342'5844;
    constexpr uint32_t kDxil = 0x4C49'5844;
    constexpr uint32_t kXdat = 0x5441'4458;
    std::array<uint32_t, 19> words{};
    words.at(0) = kDxbc;
    words.at(1) = marker;
    words.at(6) = sizeof(words); // container size
    words.at(7) = 1;             // part count
    words.at(8) = 0x24;          // part offset
    words.at(9) = kDxil;
    words.at(10) = 32;    // part size; its data starts at word 11
    words.at(13) = kDxil; // program header: version, size, "DXIL", ...
    words.at(17) = kXdat; // right after the 24-byte program header
    std::vector<std::byte> bytes(sizeof(words));
    std::memcpy(bytes.data(), words.data(), sizeof(words));
    return bytes;
}

std::vector<std::byte> Bytes(std::string_view text)
{
    std::vector<std::byte> bytes(text.size());
    std::memcpy(bytes.data(), text.data(), text.size());
    return bytes;
}

// A fresh folder under the temp directory, removed afterwards.
struct TempFolder
{
    std::filesystem::path Path;
    explicit TempFolder(std::string_view name)
        : Path(std::filesystem::temp_directory_path() / "OpenEraTests" / name)
    {
        std::filesystem::remove_all(Path);
        std::filesystem::create_directories(Path);
    }
    ~TempFolder()
    {
        try
        {
            std::error_code error;
            std::filesystem::remove_all(Path, error);
        }
        catch (...) // NOLINT(bugprone-empty-catch): a leftover temp folder is harmless.
        {
        }
    }
    TempFolder(const TempFolder&) = delete;
    TempFolder& operator=(const TempFolder&) = delete;
    TempFolder(TempFolder&&) = delete;
    TempFolder& operator=(TempFolder&&) = delete;
};
} // namespace

TEST_CASE("Native console shaders are told from desktop ones", "[graphics][shaders]")
{
    CHECK(IsNativeShader(NativeContainer()));
    auto desktop = NativeContainer();
    desktop.at(0x44) = std::byte{'B'}; // LLVM bitcode where XDAT was.
    CHECK_FALSE(IsNativeShader(desktop));
    CHECK_FALSE(IsNativeShader(Bytes("DXBC")));
    CHECK_FALSE(IsNativeShader({}));
    // Native code that doesn't decode, with no DXIL beside it, comes back with the reason.
    const auto translation = TranslateNativeShader(NativeContainer());
    CHECK(translation.Dxil.empty());
    CHECK(translation.Reason.find("doesn't decode") != std::string::npos);
}

TEST_CASE("Shader modes and hashes", "[graphics][shaders]")
{
    CHECK(ParseShaderMode("runtime") == ShaderMode::Runtime);
    CHECK(ParseShaderMode("cache") == ShaderMode::Cache);
    CHECK(ParseShaderMode("off") == ShaderMode::Off);
    CHECK_FALSE(ParseShaderMode("bake"));
    const auto hash = HashShader(Bytes("abc"));
    REQUIRE(hash);
    // SHA-256 of "abc" (FIPS 180-2).
    CHECK(ToHex(*hash) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST_CASE("The shader cache keeps translated and native shaders on disk", "[graphics][shaders]")
{
    const TempFolder folder("ShaderCache");
    const ShaderCache cache(folder.Path);
    const auto native = NativeContainer();
    const auto hash = HashShader(native);
    REQUIRE(hash);
    CHECK_FALSE(cache.Find(*hash));
    REQUIRE(cache.Store(*hash, Bytes("dxil")));
    CHECK(cache.Find(*hash) == Bytes("dxil"));
    CHECK(std::filesystem::exists(folder.Path / kTranslationFolder / (ToHex(*hash) + ".dxil")));

    CHECK(cache.Remember(*hash, native));
    CHECK(cache.Remember(*hash, native)); // Once.
    REQUIRE(cache.Remembered().size() == 1);
    CHECK(cache.Remembered().front().filename() == ToHex(*hash) + ".dxbc");
}

TEST_CASE("Pipelines resolve native shaders through the configured cache", "[graphics][shaders]")
{
    const TempFolder folder("ShaderResolve");
    const ShaderCache cache(folder.Path);
    const auto native = NativeContainer(1);
    const auto hash = HashShader(native);
    REQUIRE(hash);

    // Without a cache, or with the mode off, nothing is resolved or remembered.
    ResetShaderCache();
    CHECK_FALSE(ResolveNativeShader(native));
    ConfigureShaderCache(folder.Path, ShaderMode::Off);
    CHECK_FALSE(ResolveNativeShader(native));
    CHECK(cache.Remembered().empty());

    // A miss is remembered for baking; a translated shader is found.
    ConfigureShaderCache(folder.Path, ShaderMode::Runtime);
    CHECK_FALSE(ResolveNativeShader(native));
    CHECK(cache.Remembered().size() == 1);
    REQUIRE(cache.Store(*hash, Bytes("dxil")));
    ConfigureShaderCache(folder.Path, ShaderMode::Cache);
    CHECK(ResolveNativeShader(native) == Bytes("dxil"));
    ResetShaderCache();
}

TEST_CASE("Baking translates remembered shaders and scans title files", "[graphics][shaders]")
{
    const TempFolder folder("ShaderBake");
    const ShaderCache cache(folder.Path / "Shaders");

    // A title file with two native containers among other bytes, and a desktop one.
    const auto title = folder.Path / "Title";
    std::filesystem::create_directories(title);
    {
        std::string file = "padding DXBC not a container ";
        for (const auto& container : {NativeContainer(2), NativeContainer(3)})
        {
            file.append(reinterpret_cast<const char*>(container.data()), // NOLINT(*-reinterpret-cast)
                        container.size());
            file += "more";
        }
        std::ofstream(title / "shaders.bin", std::ios::binary) << file;
    }
    CHECK(ScanForNativeShaders(cache, title) == 2);
    CHECK(ScanForNativeShaders(cache, title) == 2); // Found again, remembered once.
    REQUIRE(cache.Remembered().size() == 2);

    auto result = BakeShaders(cache, 2);
    CHECK(result.Shaders == 2);
    CHECK(result.Untranslated == 2);
    CHECK(result.Translated == 0);
    REQUIRE(result.Reasons.size() == 1);
    CHECK(result.Reasons.begin()->first.find("doesn't decode") != std::string::npos);

    // A shader translated earlier is left as it is.
    const auto hash = HashShader(NativeContainer(2));
    REQUIRE(hash);
    REQUIRE(cache.Store(*hash, Bytes("dxil")));
    result = BakeShaders(cache, 1);
    CHECK(result.AlreadyCached == 1);
    CHECK(result.Untranslated == 1);
}
