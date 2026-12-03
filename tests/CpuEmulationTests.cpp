#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>

#include <catch2/catch_test_macros.hpp>

#include "Kernel/CpuEmulation.h"

using OpenEra::Kernel::EmulateInstruction;

namespace
{
constexpr size_t kRax = 0;
constexpr size_t kR10 = 10;

struct alignas(64) Lines
{
    std::array<uint8_t, 256> Bytes{};
};

bool Zero(const Lines& lines, size_t from, size_t to)
{
    return std::all_of(lines.Bytes.begin() + static_cast<std::ptrdiff_t>(from),
                       lines.Bytes.begin() + static_cast<std::ptrdiff_t>(to), [](uint8_t value) { return value == 0; });
}

bool Untouched(const Lines& lines, size_t from, size_t to)
{
    return std::all_of(lines.Bytes.begin() + static_cast<std::ptrdiff_t>(from),
                       lines.Bytes.begin() + static_cast<std::ptrdiff_t>(to),
                       [](uint8_t value) { return value == 0xFF; });
}
} // namespace

TEST_CASE("CLZERO zeroes the cache line at RAX", "[kernel][cpu]")
{
    Lines lines;
    lines.Bytes.fill(0xFF);
    std::array<uint64_t, 16> registers{};
    // Anywhere in the line: the whole line.
    registers.at(kRax) = std::bit_cast<uint64_t>(lines.Bytes.data()) + 64 + 5;
    const std::array<uint8_t, 4> code{0x0F, 0x01, 0xFC, 0x90};
    uint64_t rip = 0x1000;
    uint64_t flags = 0;
    REQUIRE(EmulateInstruction(code, registers, rip, flags));
    CHECK(rip == 0x1003);
    CHECK(Untouched(lines, 0, 64));
    CHECK(Zero(lines, 64, 128));
    CHECK(Untouched(lines, 128, 256));

    // Other instructions are left alone.
    const std::array<uint8_t, 3> other{0x0F, 0x01, 0xF9}; // RDTSCP
    CHECK_FALSE(EmulateInstruction(other, registers, rip, flags));
}

TEST_CASE("A CLZERO loop is run in one go", "[kernel][cpu]")
{
    Lines lines;
    lines.Bytes.fill(0xFF);
    const auto base = std::bit_cast<uint64_t>(lines.Bytes.data());
    std::array<uint64_t, 16> registers{};
    registers.at(kRax) = base + 64;
    registers.at(kR10) = base + 192;
    // CLZERO; ADD RAX, 40h; CMP RAX, R10; JB back.
    const std::array<uint8_t, 13> code{0x0F, 0x01, 0xFC, 0x48, 0x83, 0xC0, 0x40, 0x4C, 0x39, 0xD0, 0x72, 0xF4, 0x90};
    uint64_t rip = 0x2000;
    uint64_t flags = 1; // Carry set, as the loop's compare left it.
    REQUIRE(EmulateInstruction(code, registers, rip, flags));
    CHECK(rip == 0x200C);
    CHECK(registers.at(kRax) == base + 192);
    CHECK((flags & 1U) == 0);         // Not below: the loop ended.
    CHECK((flags & (1U << 6U)) != 0); // Equal.
    CHECK(Untouched(lines, 0, 64));
    CHECK(Zero(lines, 64, 192));
    CHECK(Untouched(lines, 192, 256));
}

TEST_CASE("MONITORX and MWAITX only move past themselves", "[kernel][cpu]")
{
    for (const uint8_t last : {uint8_t{0xFA}, uint8_t{0xFB}})
    {
        const std::array<uint8_t, 4> code{0x0F, 0x01, last, 0x90};
        std::array<uint64_t, 16> registers{};
        registers.at(kRax) = 0x1234;
        const auto before = registers;
        uint64_t rip = 0x1000;
        uint64_t flags = 0x246;
        REQUIRE(EmulateInstruction(code, registers, rip, flags));
        CHECK(rip == 0x1003);
        CHECK(flags == 0x246);
        CHECK(registers == before);
    }
}
