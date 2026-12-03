#include "CpuEmulation.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <optional>

#include <Windows.h>

// Bit-level decoding and addressing: conversions between integer widths are the work here, and every index is checked
// against its buffer before use.
#pragma warning(disable : 26446 26451 26472)

namespace OpenEra::Kernel
{
namespace
{
constexpr uint64_t kLineBytes = 64;
constexpr uint64_t kCarryFlag = 1;
constexpr uint64_t kZeroFlag = static_cast<uint64_t>(1) << 6;

// CLZERO; ADD RAX, 40h; CMP RAX, reg; JB back to the CLZERO: the length of the loop, and the register it ends at.
struct ZeroLoop
{
    size_t Bytes = 0;
    size_t End = 0;
};

// The loop's bytes are checked against kLoopBytes before any is read.
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
[[gsl::suppress("bounds.4")]] std::optional<ZeroLoop> MatchZeroLoop(std::span<const uint8_t> code) noexcept
{
    constexpr size_t kLoopBytes = 12;
    if (code.size() < kLoopBytes)
    {
        return std::nullopt;
    }
    // ADD RAX, 40h (REX.W 83 /0 ib).
    if (code[3] != 0x48 || code[4] != 0x83 || code[5] != 0xC0 || code[6] != kLineBytes)
    {
        return std::nullopt;
    }
    // CMP RAX, reg (REX.W[R] 39 /r, register direct, r/m RAX).
    const uint8_t rex = code[7];
    const uint8_t modrm = code[9];
    if ((rex & 0xFBU) != 0x48 || code[8] != 0x39 || (modrm & 0xC7U) != 0xC0)
    {
        return std::nullopt;
    }
    const size_t end = ((modrm >> 3U) & 7U) | ((rex & 4U) != 0 ? 8U : 0U);
    // JB rel8 back to the CLZERO.
    if (code[10] != 0x72 || std::bit_cast<int8_t>(code[11]) != -static_cast<int8_t>(kLoopBytes))
    {
        return std::nullopt;
    }
    return ZeroLoop{.Bytes = kLoopBytes, .End = end};
}
// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)

std::atomic<bool>& Installed() noexcept
{
    static std::atomic<bool> installed{false};
    return installed;
}

LONG CALLBACK Handler(EXCEPTION_POINTERS* exception) noexcept
{
    if (exception == nullptr || exception->ExceptionRecord == nullptr || exception->ContextRecord == nullptr ||
        exception->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    CONTEXT& context = *exception->ContextRecord;
    constexpr size_t kCodeBytes = 16;
    std::array<uint8_t, kCodeBytes> code{};
    std::memcpy(code.data(), std::bit_cast<const void*>(context.Rip), code.size());
    std::array<uint64_t, 16> registers{context.Rax, context.Rcx, context.Rdx, context.Rbx, context.Rsp, context.Rbp,
                                       context.Rsi, context.Rdi, context.R8,  context.R9,  context.R10, context.R11,
                                       context.R12, context.R13, context.R14, context.R15};
    uint64_t rip = context.Rip;
    uint64_t flags = context.EFlags;
    if (!EmulateInstruction(code, registers, rip, flags))
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    context.Rax = registers.at(0);
    context.Rcx = registers.at(1);
    context.Rdx = registers.at(2);
    context.Rbx = registers.at(3);
    context.Rsi = registers.at(6);
    context.Rdi = registers.at(7);
    context.R8 = registers.at(8);
    context.R9 = registers.at(9);
    context.R10 = registers.at(10);
    context.R11 = registers.at(11);
    context.R12 = registers.at(12);
    context.R13 = registers.at(13);
    context.R14 = registers.at(14);
    context.R15 = registers.at(15);
    context.Rip = rip;
    context.EFlags = static_cast<DWORD>(flags);
    return EXCEPTION_CONTINUE_EXECUTION;
}
} // namespace

[[gsl::suppress("type.1")]] bool EmulateInstruction(std::span<const uint8_t> code, std::span<uint64_t, 16> registers,
                                                    uint64_t& rip, uint64_t& flags) noexcept
{
    constexpr std::array<uint8_t, 3> kClzero{0x0F, 0x01, 0xFC};
    constexpr std::array<uint8_t, 3> kMonitorx{0x0F, 0x01, 0xFA};
    constexpr std::array<uint8_t, 3> kMwaitx{0x0F, 0x01, 0xFB};
    const auto is = [code](const std::array<uint8_t, 3>& bytes) noexcept
    { return code.size() >= bytes.size() && std::equal(bytes.begin(), bytes.end(), code.begin()); };
    if (is(kMonitorx) || is(kMwaitx))
    {
        // A wait that may end at any time anyway: the loop around it checks again.
        rip += kMonitorx.size();
        return true;
    }
    if (!is(kClzero))
    {
        return false;
    }
    uint64_t& rax = registers.front();
    const uint64_t first = rax & ~(kLineBytes - 1);
    if (const auto loop = MatchZeroLoop(code))
    {
        // do { CLZERO; RAX += 64; } while (RAX < end), unsigned: at least one line.
        const uint64_t end = registers.subspan(loop->End).front();
        const uint64_t lines = rax < end ? (end - rax + kLineBytes - 1) / kLineBytes : 1;
        std::memset(std::bit_cast<void*>(first), 0, lines * kLineBytes);
        rax += lines * kLineBytes;
        flags &= ~(kCarryFlag | kZeroFlag);
        if (rax == end)
        {
            flags |= kZeroFlag;
        }
        else if (rax < end)
        {
            flags |= kCarryFlag; // Only when the addition wrapped.
        }
        rip += loop->Bytes;
        return true;
    }
    std::memset(std::bit_cast<void*>(first), 0, kLineBytes);
    rip += kClzero.size();
    return true;
}

void InstallCpuEmulation() noexcept
{
    if (Installed().exchange(true))
    {
        return;
    }
    if (AddVectoredExceptionHandler(1, &Handler) == nullptr)
    {
        Installed().store(false);
    }
}
} // namespace OpenEra::Kernel
