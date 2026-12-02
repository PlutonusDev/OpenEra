#include "CrashReporting.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <filesystem>
#include <format>
#include <string>

#include <Windows.h>

#include "Core/Logger.h"
#include "Kernel/ShimModule.h"
#include "Loader/ModuleManager.h"

namespace OpenEra::Loader
{
namespace
{
struct State
{
    std::atomic<bool> Armed{false};
    std::atomic<bool> Reported{false};
    std::atomic<Core::Logger*> Log{nullptr};
    std::atomic<CrashCallback> Callback{nullptr};
    std::atomic<void*> Context{nullptr};
    // The title's own filter, chained after OpenEra's.
    std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> TitleFilter{nullptr};
    // The process's filter from before arming.
    LPTOP_LEVEL_EXCEPTION_FILTER Previous = nullptr;
};

State& Crash() noexcept
{
    static State state;
    return state;
}

std::string_view NameOf(uint32_t code) noexcept
{
    switch (code)
    {
    case 0x8000'0002:
        return "datatype misalignment";
    case 0x8000'0003:
        return "breakpoint";
    case 0xC000'0006:
        return "in-page error";
    case 0xC000'001D:
        return "illegal instruction";
    case 0xC000'008C:
        return "array bounds exceeded";
    case 0xC000'008E:
        return "floating-point divide by zero";
    case 0xC000'0090:
        return "invalid floating-point operation";
    case 0xC000'0094:
        return "integer divide by zero";
    case 0xC000'0095:
        return "integer overflow";
    case 0xC000'0096:
        return "privileged instruction";
    case 0xC000'00FD:
        return "stack overflow";
    case 0xC000'0374:
        return "heap corruption";
    case 0xC000'0409:
        return "stack buffer overrun";
    case 0xE06D'7363:
        return "C++ exception";
    default:
        return {};
    }
}

LONG WINAPI Filter(EXCEPTION_POINTERS* exception) noexcept
{
    return FilterUnhandledException(exception);
}

LPTOP_LEVEL_EXCEPTION_FILTER WINAPI SetUnhandledExceptionFilterShim(LPTOP_LEVEL_EXCEPTION_FILTER filter) noexcept
{
    auto& state = Crash();
    if (state.Armed.load())
    {
        return state.TitleFilter.exchange(filter);
    }
    return SetUnhandledExceptionFilter(filter);
}

// "name+0xoffset" for an address in a module Windows loaded, or empty.
std::string DescribeHostAddress(uint64_t address)
{
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           std::bit_cast<LPCWSTR>(address), &module) == FALSE)
    {
        return {};
    }
    std::array<wchar_t, MAX_PATH> path{};
    const DWORD length = GetModuleFileNameW(module, path.data(), MAX_PATH);
    if (length == 0 || length >= MAX_PATH)
    {
        return {};
    }
    const auto name = std::filesystem::path(std::wstring_view(path.data(), length)).filename().u8string();
    return std::format("{}+{:#x}", std::string(name.begin(), name.end()), address - std::bit_cast<uint64_t>(module));
}
} // namespace

std::string DescribeCodeAddress(uint64_t address)
{
    if (const auto* manager = ModuleManager::Active())
    {
        if (const uint64_t base = manager->ImageBaseFor(address); base != 0)
        {
            if (const auto* module = manager->FindByHandle(base))
            {
                return std::format("{}+{:#x}", module->Name, address - base);
            }
        }
    }
    if (auto host = DescribeHostAddress(address); !host.empty())
    {
        return host;
    }
    return std::format("{:#x}", address);
}

std::string DescribeException(uint32_t code, uint64_t address, std::span<const uint64_t> parameters)
{
    std::string detail(NameOf(code));
    // An access violation's parameters: what was attempted (0 read, 1 write, 8 execute), and where.
    if (code == 0xC000'0005)
    {
        detail = "access violation";
        if (parameters.size() >= 2)
        {
            const uint64_t kind = parameters.front();
            if (kind == 1)
            {
                detail += " writing";
            }
            else if (kind == 8)
            {
                detail += " executing";
            }
            else
            {
                detail += " reading";
            }
            detail += std::format(" {:#x}", parameters.subspan(1).front());
        }
    }
    return std::format("0x{:08X}{} at {}", code, detail.empty() ? std::string() : " (" + detail + ")",
                       DescribeCodeAddress(address));
}

// Values on the stack that look like return addresses in a title module: right after a call instruction (E8 rel32,
// FF /2 through a register, memory or a displacement). Title images have no unwind data the host walks (#98), so
// this stands in for a back trace.
namespace
{
[[gsl::suppress("type.1")]] std::string LikelyCallers(const CONTEXT& context)
{
    const auto* const manager = ModuleManager::Active();
    if (manager == nullptr)
    {
        return {};
    }
    constexpr size_t kSlots = 2048;
    constexpr size_t kMost = 16;
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQuery(std::bit_cast<const void*>(context.Rsp), &region, sizeof(region)) == 0)
    {
        return {};
    }
    const uint64_t end = std::bit_cast<uint64_t>(region.BaseAddress) + region.RegionSize;
    const size_t slots = std::min<size_t>(kSlots, (end - context.Rsp) / sizeof(uint64_t));
    const std::span stack(std::bit_cast<const uint64_t*>(context.Rsp), slots);
    const auto afterCall = [](uint64_t value)
    {
        const auto byte = [&](uint64_t back) { return *std::bit_cast<const uint8_t*>(value - back); };
        return byte(5) == 0xE8 || (byte(6) == 0xFF && (byte(5) & 0x38) == 0x10) ||
               (byte(3) == 0xFF && (byte(2) & 0xF8) == 0x50) || (byte(2) == 0xFF && (byte(1) & 0xF8) == 0xD0);
    };
    std::string callers;
    size_t found = 0;
    for (const uint64_t value : stack)
    {
        if (found == kMost)
        {
            break;
        }
        if (manager->ImageBaseFor(value) == 0 || !afterCall(value))
        {
            continue;
        }
        callers += (found == 0 ? "" : ", ") + DescribeCodeAddress(value);
        ++found;
    }
    return callers;
}
} // namespace

namespace
{
// OPENERA_CRASH_DUMP: memory to show when a title crashes, for working out what it was missing. A comma-separated
// list of `address[>offset...][:bytes]`, in hex: each `>offset` reads the pointer at the address so far and adds
// the offset. 32 bytes unless given. Unreadable memory is said so, not read.
std::vector<std::string> MemoryDumps()
{
    std::vector<std::string> lines;
    constexpr DWORD kLongest = 1024;
    std::array<char, kLongest> value{};
    const DWORD length = GetEnvironmentVariableA("OPENERA_CRASH_DUMP", value.data(), kLongest);
    if (length == 0 || length >= value.size())
    {
        return lines;
    }
    const auto read = [](uint64_t address, std::span<uint8_t> out) noexcept
    {
        SIZE_T done = 0;
        return ReadProcessMemory(GetCurrentProcess(), std::bit_cast<const void*>(address), out.data(), out.size(),
                                 &done) != FALSE &&
               done == out.size();
    };
    std::string_view rest(value.data(), length);
    while (!rest.empty())
    {
        const size_t comma = rest.find(',');
        std::string entry(rest.substr(0, comma));
        rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
        uint64_t bytes = 32;
        std::string chain = entry;
        if (const size_t colon = chain.find(':'); colon != std::string::npos)
        {
            bytes = std::min<uint64_t>(std::stoull(chain.substr(colon + 1), nullptr, 16), 512);
            chain.resize(colon);
        }
        size_t at = chain.find('>');
        uint64_t address = std::stoull(chain.substr(0, at), nullptr, 16);
        bool readable = true;
        while (at != std::string::npos && readable)
        {
            const size_t next = chain.find('>', at + 1);
            std::array<uint8_t, sizeof(uint64_t)> pointer{};
            readable = read(address, pointer);
            address = std::bit_cast<uint64_t>(pointer) + std::stoull(chain.substr(at + 1, next - at - 1), nullptr, 16);
            at = next;
        }
        if (!readable)
        {
            lines.push_back(std::format("{}: a pointer on the way isn't readable", entry));
            continue;
        }
        std::vector<uint8_t> memory(bytes);
        if (!read(address, memory))
        {
            lines.push_back(std::format("{} ({:#x}): not readable", entry, address));
            continue;
        }
        std::string hex;
        for (const uint8_t byte : memory)
        {
            hex += std::format("{:02x} ", byte);
        }
        lines.push_back(std::format("{} ({:#x}): {}", entry, address, hex));
    }
    return lines;
}
} // namespace

// Logger calls don't throw; only their format strings are declared as possibly throwing.
[[gsl::suppress("f.6")]] long FilterUnhandledException(void* exception) noexcept
{
    auto& state = Crash();
    auto* const pointers = static_cast<EXCEPTION_POINTERS*>(exception);
    // Logged before the title's filter runs, which may end the process itself.
    std::string description;
    if (pointers != nullptr && pointers->ExceptionRecord != nullptr)
    {
        try
        {
            const EXCEPTION_RECORD& record = *pointers->ExceptionRecord;
            std::array<uint64_t, EXCEPTION_MAXIMUM_PARAMETERS> parameters{};
            const size_t count = std::min<size_t>(record.NumberParameters, parameters.size());
            std::ranges::copy(std::span(record.ExceptionInformation).first(count), parameters.begin());
            description = DescribeException(record.ExceptionCode, std::bit_cast<uint64_t>(record.ExceptionAddress),
                                            std::span(parameters).first(count));
            if (auto* const log = state.Log.load())
            {
                log->Error("Crash: unhandled exception {} on thread {}", description, GetCurrentThreadId());
                if (pointers->ContextRecord != nullptr)
                {
                    if (const auto callers = LikelyCallers(*pointers->ContextRecord); !callers.empty())
                    {
                        log->Error("Crash: return addresses on the stack, innermost first: {}", callers);
                    }
                }
                for (const auto& line : MemoryDumps())
                {
                    log->Error("Crash: {}", line);
                }
            }
        }
        catch (...) // NOLINT(bugprone-empty-catch): the title's filter, or the end of the process, still follows.
        {
        }
    }
    LONG disposition = EXCEPTION_EXECUTE_HANDLER; // Ends the process with the exception code, without a crash dialog.
    if (auto* const title = state.TitleFilter.load())
    {
        disposition = title(pointers);
        if (disposition == EXCEPTION_CONTINUE_EXECUTION)
        {
            if (auto* const log = state.Log.load())
            {
                log->Info("Crash: the title's own handler resumed it");
            }
            return disposition;
        }
    }
    // The process ends: the summary and report are finished once.
    if (!description.empty() && !state.Reported.exchange(true))
    {
        if (auto* const callback = state.Callback.load())
        {
            callback(state.Context.load(), description);
        }
    }
    return disposition;
}

void ArmCrashReporting(Core::Logger& logger, CrashCallback callback, void* context) noexcept
{
    auto& state = Crash();
    state.Log.store(&logger);
    state.Callback.store(callback);
    state.Context.store(context);
    state.TitleFilter.store(nullptr);
    state.Reported.store(false);
    if (!state.Armed.exchange(true))
    {
        state.Previous = SetUnhandledExceptionFilter(&Filter);
    }
}

void DisarmCrashReporting() noexcept
{
    auto& state = Crash();
    if (state.Armed.exchange(false))
    {
        SetUnhandledExceptionFilter(state.Previous);
    }
    state.TitleFilter.store(nullptr);
    state.Callback.store(nullptr);
    state.Context.store(nullptr);
    state.Log.store(nullptr);
}

bool AddCrashExports(Kernel::ShimModule& kernel32)
{
    return kernel32.Export("SetUnhandledExceptionFilter", Kernel::ToShimProc(&SetUnhandledExceptionFilterShim));
}
} // namespace OpenEra::Loader
