#include "ImageInitializer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include <Windows.h>
#include <tlhelp32.h>

#include "Core/Logger.h"
#include "Kernel/ExitShims.h"
#include "Kernel/ShimGuard.h"
#include "Loader/ImageMapper.h"

extern "C"
{
    // Room in OpenEra's own TLS for a title executable's, which takes over its slot (see ClaimSlotZero). Never
    // accessed by name; initialised, so it's in the template the OS loader copies rather than zero fill.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables,cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays,readability-identifier-naming)
    __declspec(thread) unsigned char OpenEraTitleTlsReserve[0x1'0000] = {1};
}
#pragma comment(linker, "/INCLUDE:OpenEraTitleTlsReserve")

namespace OpenEra::Loader
{
namespace
{
using Core::Logger;
using TlsCallback = void NTAPI(PVOID, DWORD, PVOID) noexcept;
using DllEntry = BOOL WINAPI(HINSTANCE, DWORD, LPVOID) noexcept;
using ThreadNotify = void (*)(unsigned long reason) noexcept;
using SetNotifyFunction = void(ThreadNotify) noexcept;

constexpr uint16_t kFileDll = 0x2000; // IMAGE_FILE_DLL in the PE Format specification.
constexpr uint32_t kNotifierTemplateSize = 8;
constexpr DWORD kMaxPath = 32'768;
// How long the main thread gets to finish once another title thread asked to exit.
constexpr DWORD kExitGraceMs = 2'000;
// Gaps between "still running" lines while a title's entry point runs: at 10, 30 and 60 s, then every 5 min.
constexpr std::array<DWORD, 4> kHeartbeatGapsMs = {10'000, 20'000, 30'000, 300'000};
constexpr std::string_view kSlotFileName = "OpenEraTlsSlot.dll";

struct LibraryDeleter
{
    void operator()(HMODULE module) const noexcept { FreeLibrary(module); }
};
using Library = std::unique_ptr<std::remove_pointer_t<HMODULE>, LibraryDeleter>;

struct HandleCloser
{
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, HandleCloser>;

struct Slot
{
    Library Module;
    std::filesystem::path File;
    const LoadedModule* Owner = nullptr; // Null for the notifier.
};

// Ids of this process's threads that are still running.
std::unordered_set<DWORD> RunningProcessThreads()
{
    std::unordered_set<DWORD> threads;
    auto* const raw = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (raw == INVALID_HANDLE_VALUE)
    {
        return threads;
    }
    const Handle snapshot(raw);
    const DWORD process = GetCurrentProcessId();
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Thread32First(snapshot.get(), &entry); more != FALSE; more = Thread32Next(snapshot.get(), &entry))
    {
        if (entry.th32OwnerProcessID != process)
        {
            continue;
        }
        const Handle thread(OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID));
        DWORD exitCode = 0;
        if (thread && GetExitCodeThread(thread.get(), &exitCode) != FALSE && exitCode == STILL_ACTIVE)
        {
            threads.insert(entry.th32ThreadID);
        }
    }
    return threads;
}

uint32_t LowDword(uint64_t value) noexcept
{
    return std::bit_cast<std::array<uint32_t, 2>>(value).front();
}

bool IsDll(const PeImage& image) noexcept
{
    return (image.FileHeader.Characteristics & kFileDll) != 0;
}

// TLS directory fields are VAs at the preferred base.
std::optional<uint32_t> VaToRva(const PeImage& image, uint64_t va) noexcept
{
    const uint64_t base = image.OptionalHeader.ImageBase;
    if (va < base || va - base >= image.OptionalHeader.SizeOfImage)
    {
        return std::nullopt;
    }
    return LowDword(va - base);
}

// A thread's TLS array is at offset 0x58 of its TEB (gs:[0x58] on the thread), and the executable's static
// TLS is its slot 0 (the PE Format specification's TLS section).
constexpr uint64_t kTebTlsArray = 0x58;
constexpr DWORD kSuspendFailed = 0xFFFF'FFFF; // SuspendThread's (DWORD)-1.

// What NtQueryInformationThread fills in for ThreadBasicInformation (0).
struct ThreadBasicInformation
{
    LONG ExitStatus;
    void* TebBaseAddress;
    std::array<void*, 2> ClientId;
    uintptr_t AffinityMask;
    LONG Priority;
    LONG BasePriority;
};
static_assert(sizeof(ThreadBasicInformation) == 48);
using QueryThreadFunction = LONG NTAPI(HANDLE, ULONG, void*, ULONG, ULONG*);

// Slot `index` of a TLS array, which callers have checked isn't null.
[[gsl::suppress("bounds.1"), gsl::suppress("f.23")]] void*& TlsSlotOf(void** array, uint32_t index) noexcept
{
    return array[index]; // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic): the OS sizes the array.
}

// Calls `visit` with each running thread's TLS array (null if it can't be read), then `last`, while the
// process's other threads are suspended, so none is halfway through reading its TLS. Neither may allocate:
// a suspended thread may hold the heap's lock.
template <typename Visit, typename Last>
bool WithThreadsStopped(const Visit& visit, const Last& last)
{
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto* const query = std::bit_cast<QueryThreadFunction*>(
        std::bit_cast<uintptr_t>(ntdll == nullptr ? nullptr : GetProcAddress(ntdll, "NtQueryInformationThread")));
    if (query == nullptr)
    {
        return false;
    }
    const DWORD self = GetCurrentThreadId();
    std::vector<Handle> threads;
    for (const DWORD id : RunningProcessThreads())
    {
        if (id != self)
        {
            if (Handle thread(OpenThread(THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, FALSE, id)); thread)
            {
                threads.push_back(std::move(thread));
            }
        }
    }
    std::vector<void**> arrays(threads.size(), nullptr);
    std::vector<char> suspended(threads.size(), 0);
    for (size_t index = 0; index < threads.size(); ++index)
    {
        suspended.at(index) = SuspendThread(threads.at(index).get()) != kSuspendFailed ? 1 : 0;
    }
    for (size_t index = 0; index < threads.size(); ++index)
    {
        ThreadBasicInformation info{};
        if (suspended.at(index) != 0 && query(threads.at(index).get(), 0, &info, sizeof(info), nullptr) >= 0 &&
            info.TebBaseAddress != nullptr)
        {
            arrays.at(index) = *std::bit_cast<void***>(std::bit_cast<uint64_t>(info.TebBaseAddress) + kTebTlsArray);
        }
    }
    for (void** const array : arrays)
    {
        visit(array);
    }
    visit(std::bit_cast<void**>(__readgsqword(kTebTlsArray)));
    last();
    for (size_t index = 0; index < threads.size(); ++index)
    {
        if (suspended.at(index) != 0)
        {
            ResumeThread(threads.at(index).get());
        }
    }
    return true;
}

// The running executable's TLS: its template, index variable and directory fields.
struct HostTls
{
    std::span<std::byte> Template;
    uint32_t* Index = nullptr;
    uint32_t ZeroFill = 0;
    uint32_t Characteristics = 0;

    [[nodiscard]] size_t BlockSize() const noexcept { return Template.size() + ZeroFill; }
};

// Slot copies are numbered across the process, since several initialisers may write them.
std::atomic<uint32_t>& NextSlotCopy() noexcept
{
    static std::atomic<uint32_t> next{0};
    return next;
}

// Moving OpenEra's own TLS out of slot 0 happens once per process.
struct HostTlsMoveState
{
    std::mutex Mutex;
    std::optional<uint32_t> Slot;
    bool Tried = false;
};

HostTlsMoveState& HostTlsMove() noexcept
{
    static HostTlsMoveState state;
    return state;
}

std::optional<HostTls> FindHostTls() noexcept
{
    const auto base = std::bit_cast<uint64_t>(GetModuleHandleW(nullptr));
    const auto& dos = *std::bit_cast<const IMAGE_DOS_HEADER*>(base);
    const auto& nt = *std::bit_cast<const IMAGE_NT_HEADERS64*>(base + std::bit_cast<uint32_t>(dos.e_lfanew));
    const auto& entry = std::span(nt.OptionalHeader.DataDirectory).subspan(IMAGE_DIRECTORY_ENTRY_TLS).front();
    if (entry.VirtualAddress == 0 || entry.Size < sizeof(IMAGE_TLS_DIRECTORY64))
    {
        return std::nullopt;
    }
    const auto& tls = *std::bit_cast<const IMAGE_TLS_DIRECTORY64*>(base + entry.VirtualAddress);
    if (tls.EndAddressOfRawData < tls.StartAddressOfRawData || tls.AddressOfIndex == 0)
    {
        return std::nullopt;
    }
    return HostTls{.Template = std::span(std::bit_cast<std::byte*>(tls.StartAddressOfRawData),
                                         tls.EndAddressOfRawData - tls.StartAddressOfRawData),
                   .Index = std::bit_cast<uint32_t*>(tls.AddressOfIndex),
                   .ZeroFill = tls.SizeOfZeroFill,
                   .Characteristics = tls.Characteristics};
}

// Title code is called through pointers built from its RVAs, which are never null.
[[gsl::suppress("f.23")]] void RunTlsCallbacks(const LoadedModule& module, DWORD reason) noexcept
{
    if (!module.Pe.Tls)
    {
        return;
    }
    const uint64_t base = module.Base();
    for (const uint32_t rva : module.Pe.Tls->CallbackRvas)
    {
        auto* const callback = std::bit_cast<TlsCallback*>(base + rva);
        callback(std::bit_cast<PVOID>(base), reason, nullptr);
    }
}

[[gsl::suppress("f.23")]] std::optional<BOOL> CallDllMain(const LoadedModule& module, DWORD reason) noexcept
{
    const uint32_t rva = module.Pe.OptionalHeader.AddressOfEntryPoint;
    if (!IsDll(module.Pe) || rva == 0)
    {
        return std::nullopt;
    }
    auto* const entry = std::bit_cast<DllEntry*>(module.Base() + rva);
    return entry(std::bit_cast<HINSTANCE>(module.Base()), reason, nullptr);
}

std::optional<std::vector<std::byte>> ReadFileBytes(const std::filesystem::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
    {
        return std::nullopt;
    }
    const std::vector<char> raw((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    std::vector<std::byte> bytes(raw.size());
    std::ranges::transform(raw, bytes.begin(), [](char value) { return std::bit_cast<std::byte>(value); });
    return bytes;
}

bool WriteFileBytes(const std::filesystem::path& path, std::span<const std::byte> bytes)
{
    std::vector<char> raw(bytes.size());
    std::ranges::transform(bytes, raw.begin(), [](std::byte value) { return std::bit_cast<char>(value); });
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(raw.data(), std::ssize(raw));
    return static_cast<bool>(stream);
}

// Writes the module's TLS index variable, which may sit on a read-only page.
bool WriteTlsIndex(const LoadedModule& module, uint32_t rva, uint32_t index)
{
    auto& memory = *module.Image.Memory;
    const auto section = std::ranges::find_if(
        module.Pe.Sections, [rva](const SectionHeader& header) noexcept
        { return rva >= header.VirtualAddress && rva - header.VirtualAddress < header.VirtualSize; });
    const bool inSection = section != module.Pe.Sections.end();
    const bool writable = inSection && (section->Characteristics & kSectionMemoryWrite) != 0;
    const size_t page = rva - (rva % kPageSize);
    if (!writable && !memory.Protect(page, kPageSize, PageProtection::ReadWrite))
    {
        return false;
    }
    std::ranges::copy(std::bit_cast<std::array<std::byte, sizeof(uint32_t)>>(index),
                      memory.Bytes().subspan(rva, sizeof(uint32_t)).begin());
    if (writable)
    {
        return true;
    }
    const auto restore = inSection ? SectionProtection(section->Characteristics) : PageProtection::ReadOnly;
    return memory.Protect(page, kPageSize, restore);
}
} // namespace

struct ImageInitializer::State
{
    std::filesystem::path SlotSource;
    std::filesystem::path WorkDirectory;
    std::reference_wrapper<Logger> Log;

    // Slots are only touched while attaching (serialised by the manager) and on destruction.
    std::vector<Slot> Slots;
    bool NotifierLoaded = false;

    // Guards Attached only. Never held while calling title code or the OS loader,
    // since thread notifications arrive under the OS loader lock.
    std::mutex Mutex;
    std::vector<std::reference_wrapper<const LoadedModule>> Attached; // Thread notifications, in attach order.
    // Held shared while notifications run, so an unloaded module waits them out.
    std::shared_mutex Notifying;
    std::unordered_set<DWORD> LiveThreads;     // Threads started since the first attach, still running.
    std::unordered_set<DWORD> BaselineThreads; // Threads running before the first attach.
    bool KeepSlotsLoaded = false;

    State(std::filesystem::path slotSource, std::filesystem::path workDirectory, Logger& log)
        : SlotSource(std::move(slotSource))
        , WorkDirectory(std::move(workDirectory))
        , Log(log)
    {
    }

    static std::atomic<State*>& Active() noexcept
    {
        static std::atomic<State*> active{nullptr};
        return active;
    }

    static void OnThread(unsigned long reason) noexcept
    {
        try
        {
            State* const state = Active().load();
            if (state == nullptr)
            {
                return;
            }
            const std::shared_lock notifying(state->Notifying);
            std::vector<std::reference_wrapper<const LoadedModule>> modules;
            {
                const std::scoped_lock lock(state->Mutex);
                modules = state->Attached;
                if (reason == DLL_THREAD_ATTACH)
                {
                    state->LiveThreads.insert(GetCurrentThreadId());
                }
                else
                {
                    state->LiveThreads.erase(GetCurrentThreadId());
                }
            }
            for (const LoadedModule& module : modules)
            {
                RunTlsCallbacks(module, reason);
                std::ignore = CallDllMain(module, reason);
            }
        }
        catch (const std::exception& exception)
        {
            Kernel::ReportShimException("ImageInitializer thread notification", exception);
        }
        catch (...)
        {
            Kernel::ReportShimException("ImageInitializer thread notification", "unknown exception");
        }
    }

    // Loads a copy of the slot DLL carrying `tlsTemplate`, returning its TLS index.
    std::optional<uint32_t> CreateSlot(std::span<const std::byte> tlsTemplate, uint32_t zeroFill,
                                       uint32_t characteristics)
    {
        auto& log = Log.get();
        auto bytes = ReadFileBytes(SlotSource);
        if (!bytes)
        {
            log.Warn("Modules: TLS slot {} not found", SlotSource.string());
            return std::nullopt;
        }
        const auto parsed = ParsePe(*bytes, log);
        if (!parsed.Image || !parsed.Image->Tls)
        {
            log.Warn("Modules: {} is not a TLS slot image", SlotSource.string());
            return std::nullopt;
        }
        const auto& slotImage = *parsed.Image;
        const auto& directory = parsed.Image->Tls->Directory;
        const auto directoryEntry = slotImage.Directory(DataDirectoryIndex::Tls);
        const auto startRva = VaToRva(slotImage, directory.RawDataStartVa);
        const auto indexRva = VaToRva(slotImage, directory.IndexAddressVa);
        const auto startOffset = startRva ? RvaToFileOffset(slotImage, *startRva) : std::nullopt;
        const auto directoryOffset =
            directoryEntry ? RvaToFileOffset(slotImage, directoryEntry->VirtualAddress) : std::nullopt;
        if (!startOffset || !directoryOffset || !indexRva || directory.RawDataEndVa < directory.RawDataStartVa)
        {
            log.Warn("Modules: {} has an unusable TLS directory", SlotSource.string());
            return std::nullopt;
        }
        const uint64_t capacity = directory.RawDataEndVa - directory.RawDataStartVa;
        if (tlsTemplate.size() > capacity)
        {
            log.Warn("Modules: TLS template of {} bytes exceeds the slot's {}", tlsTemplate.size(), capacity);
            return std::nullopt;
        }
        if (*startOffset + capacity > bytes->size() || *directoryOffset + sizeof(TlsDirectory64) > bytes->size())
        {
            log.Warn("Modules: {} is truncated", SlotSource.string());
            return std::nullopt;
        }

        const std::span<std::byte> file(*bytes);
        std::ranges::copy(tlsTemplate, file.subspan(*startOffset).begin());
        TlsDirectory64 patched = directory;
        patched.RawDataEndVa = directory.RawDataStartVa + tlsTemplate.size();
        patched.ZeroFillSize = zeroFill;
        patched.Characteristics = characteristics;
        std::ranges::copy(std::bit_cast<std::array<std::byte, sizeof(TlsDirectory64)>>(patched),
                          file.subspan(*directoryOffset).begin());

        std::error_code error;
        std::filesystem::create_directories(WorkDirectory, error);
        auto path =
            WorkDirectory / std::format("OpenEraTlsSlot-{}-{}.dll", GetCurrentProcessId(), NextSlotCopy().fetch_add(1));
        if (!WriteFileBytes(path, file))
        {
            log.Warn("Modules: writing TLS slot {} failed", path.string());
            return std::nullopt;
        }
        Library module(LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH));
        if (!module)
        {
            log.Warn("Modules: loading TLS slot {} failed ({})", path.string(), GetLastError());
            std::filesystem::remove(path, error);
            return std::nullopt;
        }
        // The OS loader stores the index it assigned in the slot's own index variable.
        const auto* const indexAddress =
            std::bit_cast<const uint32_t*>(std::bit_cast<uint64_t>(module.get()) + *indexRva);
        if (indexAddress == nullptr)
        {
            return std::nullopt;
        }
        const uint32_t index = *indexAddress;
        Slots.push_back({.Module = std::move(module), .File = std::move(path)});
        return index;
    }

    // A slot with a tiny template that forwards thread notifications, so they
    // reach title modules whether or not any of them use TLS.
    bool EnsureNotifier()
    {
        if (NotifierLoaded)
        {
            return true;
        }
        constexpr std::array<std::byte, kNotifierTemplateSize> kEmpty{};
        if (!CreateSlot(kEmpty, 0, 0))
        {
            return false;
        }
        auto* const proc = GetProcAddress(Slots.back().Module.get(), "OpenEraTlsSlotSetNotify");
        if (proc == nullptr)
        {
            Log.get().Warn("Modules: {} has no thread notification export", SlotSource.string());
            return false;
        }
        BaselineThreads = RunningProcessThreads();
        Active().store(this);
        std::bit_cast<SetNotifyFunction*>(std::bit_cast<uintptr_t>(proc))(&OnThread);
        NotifierLoaded = true;
        return true;
    }

    bool SetUpTls(const LoadedModule& module, const PeTls& tls)
    {
        auto& log = Log.get();
        const auto& directory = tls.Directory;
        const auto bytes = module.Image.Memory->Bytes();
        const auto indexRva = VaToRva(module.Pe, directory.IndexAddressVa);
        const uint64_t size =
            directory.RawDataEndVa > directory.RawDataStartVa ? directory.RawDataEndVa - directory.RawDataStartVa : 0;
        const auto startRva = size == 0 ? std::optional<uint32_t>(0) : VaToRva(module.Pe, directory.RawDataStartVa);
        if (!indexRva || !startRva || *startRva + size > bytes.size() || *indexRva + sizeof(uint32_t) > bytes.size())
        {
            log.Warn("Modules: {} has an unusable TLS directory", module.Name);
            return false;
        }
        // Copied from the mapped image, so pointers in the template are already relocated.
        const auto tlsTemplate = bytes.subspan(*startRva, size);
        if (!IsDll(module.Pe))
        {
            if (ClaimSlotZero(tlsTemplate, directory.ZeroFillSize) && WriteTlsIndex(module, *indexRva, 0))
            {
                log.Info("Modules: {} uses TLS index 0", module.Name);
                return true;
            }
            log.Warn("Modules: {} can't have TLS index 0; code that assumes it will use the wrong TLS", module.Name);
        }
        const auto index = CreateSlot(tlsTemplate, directory.ZeroFillSize, directory.Characteristics);
        if (!index || !WriteTlsIndex(module, *indexRva, *index))
        {
            log.Warn("Modules: setting up TLS for {} failed", module.Name);
            return false;
        }
        Slots.back().Owner = &module;
        log.Info("Modules: {} uses TLS index {}", module.Name, *index);
        return true;
    }

    // OpenEra's own executable has TLS slot 0, which the OS loader always gives the executable. Its TLS moves
    // to a slot copy, carrying every thread's values over, so slot 0 can go to a title's executable. Once.
    // A thread-local address taken before the move and still held after it points at slot 0's block; the
    // launcher holds none across loading a title.
    bool MoveHostTls()
    {
        auto& move = HostTlsMove();
        const std::scoped_lock lock(move.Mutex);
        if (move.Slot || move.Tried)
        {
            return move.Slot.has_value();
        }
        move.Tried = true;
        const auto host = FindHostTls();
        if (!host || *host->Index != 0)
        {
            return false;
        }
        const std::vector<std::byte> original(host->Template.begin(), host->Template.end());
        const auto slot = CreateSlot(original, host->ZeroFill, host->Characteristics);
        if (!slot)
        {
            return false;
        }
        // Never unloaded: OpenEra's TLS lives in it from now on.
        std::ignore = Slots.back().Module.release();
        Slots.pop_back();
        const uint32_t moved = *slot;
        const size_t blockSize = host->BlockSize();
        uint32_t* const index = host->Index;
        const bool stopped = WithThreadsStopped(
            [moved, blockSize](void** array) noexcept
            {
                if (array != nullptr && TlsSlotOf(array, 0) != nullptr && TlsSlotOf(array, moved) != nullptr)
                {
                    std::memcpy(TlsSlotOf(array, moved), TlsSlotOf(array, 0), blockSize);
                }
            },
            [index, moved]() noexcept { *index = moved; });
        if (!stopped)
        {
            return false;
        }
        move.Slot = moved;
        Log.get().Info("Modules: OpenEra's own TLS moved to index {}, so a title's executable can have index 0", moved);
        return true;
    }

    // Console executables reach their TLS through slot 0 directly rather than their TLS index, so a title's
    // executable takes slot 0. The OS loader keeps sizing and filling slot 0's blocks from OpenEra's
    // executable: its template becomes the title's for new threads, and running threads get it copied in.
    bool ClaimSlotZero(std::span<const std::byte> tlsTemplate, uint32_t zeroFill)
    {
        if (!MoveHostTls())
        {
            return false;
        }
        const auto host = FindHostTls();
        if (!host || tlsTemplate.size() > host->Template.size() || tlsTemplate.size() + zeroFill > host->BlockSize())
        {
            return false;
        }
        DWORD protection = 0;
        if (VirtualProtect(host->Template.data(), host->Template.size(), PAGE_READWRITE, &protection) == FALSE)
        {
            return false;
        }
        std::ranges::copy(tlsTemplate, host->Template.begin());
        std::ranges::fill(host->Template.subspan(tlsTemplate.size()), std::byte{0});
        VirtualProtect(host->Template.data(), host->Template.size(), protection, &protection);
        const size_t blockSize = host->BlockSize();
        return WithThreadsStopped(
            [tlsTemplate, blockSize](void** array) noexcept
            {
                if (array == nullptr || TlsSlotOf(array, 0) == nullptr)
                {
                    return;
                }
                const std::span block(static_cast<std::byte*>(TlsSlotOf(array, 0)), blockSize);
                std::ranges::copy(tlsTemplate, block.begin());
                std::ranges::fill(block.subspan(tlsTemplate.size()), std::byte{0});
            },
            []() noexcept {});
    }
};

ImageInitializer::ImageInitializer(std::filesystem::path tlsSlot, std::filesystem::path workDirectory,
                                   Core::Logger& logger)
    : m_state(std::make_unique<State>(std::move(tlsSlot), std::move(workDirectory), logger))
{
}

// Copy and move are deleted by ModuleInitializer, and redeclaring them here is C26456.
[[gsl::suppress("c.21")]] ImageInitializer::~ImageInitializer()
{
    State* expected = m_state.get();
    State::Active().compare_exchange_strong(expected, nullptr);
    // Freeing a slot waits for the OS loader lock, so in-flight notifications finish first.
    // With title threads still running, freeing it would pull their TLS away; the
    // process is about to end anyway, so the slots stay loaded (their files stay too).
    while (!m_state->KeepSlotsLoaded && !m_state->Slots.empty())
    {
        Slot& slot = m_state->Slots.back();
        slot.Module.reset();
        std::error_code error;
        std::filesystem::remove(slot.File, error);
        m_state->Slots.pop_back();
    }
}

bool ImageInitializer::Attach(const LoadedModule& module)
{
    auto& state = *m_state;
    if (!state.EnsureNotifier() || (module.Pe.Tls && !state.SetUpTls(module, *module.Pe.Tls)))
    {
        return false;
    }
    // Each step is logged as it starts, so a run that stops in title code shows where (#138).
    if (module.Pe.Tls && !module.Pe.Tls->CallbackRvas.empty())
    {
        state.Log.get().Info("Modules: running {} TLS callback(s) of {}", module.Pe.Tls->CallbackRvas.size(),
                             module.Name);
    }
    RunTlsCallbacks(module, DLL_PROCESS_ATTACH);
    if (IsDll(module.Pe) && module.Pe.OptionalHeader.AddressOfEntryPoint != 0)
    {
        state.Log.get().Info("Modules: calling {} DllMain(DLL_PROCESS_ATTACH)", module.Name);
    }
    if (const auto result = CallDllMain(module, DLL_PROCESS_ATTACH))
    {
        state.Log.get().Info("Modules: {} DllMain(DLL_PROCESS_ATTACH) returned {}", module.Name, *result);
        if (*result == FALSE)
        {
            return false;
        }
    }
    const std::scoped_lock lock(state.Mutex);
    state.Attached.emplace_back(module);
    return true;
}

void ImageInitializer::Detach(const LoadedModule& module)
{
    auto& state = *m_state;
    {
        const std::scoped_lock lock(state.Mutex);
        std::erase_if(state.Attached, [&module](const LoadedModule& entry) noexcept { return &entry == &module; });
    }
    if (const auto result = CallDllMain(module, DLL_PROCESS_DETACH))
    {
        state.Log.get().Info("Modules: {} DllMain(DLL_PROCESS_DETACH) returned {}", module.Name, *result);
    }
    RunTlsCallbacks(module, DLL_PROCESS_DETACH);
}

void ImageInitializer::Unloading(const LoadedModule& module) noexcept
{
    auto& state = *m_state;
    // Detach already removed it, so only notifications already running can still reach it.
    state.Notifying.lock();
    state.Notifying.unlock();
    const auto slot =
        std::ranges::find_if(state.Slots, [&module](const Slot& entry) noexcept { return entry.Owner == &module; });
    if (slot != state.Slots.end())
    {
        slot->Module.reset();
        std::error_code error;
        std::filesystem::remove(slot->File, error);
        state.Slots.erase(slot);
    }
}

std::optional<uint32_t> ImageInitializer::RunEntryPoint(const LoadedModule& module)
{
    auto& log = m_state->Log.get();
    const uint32_t rva = module.Pe.OptionalHeader.AddressOfEntryPoint;
    if (IsDll(module.Pe) || rva == 0)
    {
        log.Warn("Modules: {} has no executable entry point", module.Name);
        return std::nullopt;
    }
    auto* const start = std::bit_cast<LPTHREAD_START_ROUTINE>(module.Base() + rva);
    const SIZE_T stackReserve = module.Pe.OptionalHeader.SizeOfStackReserve;
    const Handle thread(
        CreateThread(nullptr, stackReserve, start, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
    if (!thread)
    {
        log.Warn("Modules: starting {} failed ({})", module.Name, GetLastError());
        return std::nullopt;
    }
    log.Info("Modules: started {}'s entry point on thread {}", module.Name, GetThreadId(thread.get()));
    // The entry point returning, or any title thread ending "the process" (Kernel::RequestTitleExit).
    // A title can run a long time without logging anything, so a quiet log says it's still running,
    // which tells that apart from a hang in start-up.
    const std::array<HANDLE, 2> waits = {thread.get(), Kernel::TitleExitEvent()};
    DWORD signalled = WAIT_TIMEOUT;
    uint64_t runningMs = 0;
    for (size_t beat = 0; signalled == WAIT_TIMEOUT; ++beat)
    {
        const DWORD gap = kHeartbeatGapsMs.at(std::min(beat, kHeartbeatGapsMs.size() - 1));
        signalled = WaitForMultipleObjects(2, waits.data(), FALSE, gap);
        if (signalled == WAIT_TIMEOUT)
        {
            runningMs += gap;
            log.Info("Modules: {} still running ({} s)", module.Name, runningMs / 1'000);
        }
    }
    if (signalled == WAIT_OBJECT_0 + 1 && WaitForSingleObject(thread.get(), kExitGraceMs) == WAIT_TIMEOUT)
    {
        // Another thread asked to exit; the main thread would have been ended with the process.
        const uint32_t code = Kernel::TitleExitCode().value_or(0);
        log.Info("Modules: {} asked to exit; stopping its main thread", module.Name);
        TerminateThread(thread.get(), code);
        WaitForSingleObject(thread.get(), INFINITE);
        const std::scoped_lock lock(m_state->Mutex);
        m_state->LiveThreads.erase(GetThreadId(thread.get()));
    }
    DWORD exitCode = 0;
    if (GetExitCodeThread(thread.get(), &exitCode) == FALSE)
    {
        return std::nullopt;
    }
    if (const auto requested = Kernel::TitleExitCode())
    {
        log.Info("Modules: {} exited the process with {}", module.Name, *requested);
        return *requested;
    }
    log.Info("Modules: {} entry point returned {}", module.Name, exitCode);
    return exitCode;
}

size_t ImageInitializer::RunningThreadCount() const
{
    // A snapshot too: a thread just created may not have sent its attach notification yet.
    // Without a baseline nothing was attached, so no title code ever ran.
    auto running = m_state->NotifierLoaded ? RunningProcessThreads() : std::unordered_set<DWORD>{};
    std::erase_if(running, [this](DWORD id) { return m_state->BaselineThreads.contains(id); });
    {
        const std::scoped_lock lock(m_state->Mutex);
        running.insert(m_state->LiveThreads.begin(), m_state->LiveThreads.end());
    }
    running.erase(GetCurrentThreadId());
    return running.size();
}

void ImageInitializer::KeepLoaded() noexcept
{
    m_state->KeepSlotsLoaded = true;
}

std::filesystem::path ImageInitializer::DefaultTlsSlotPath()
{
    std::wstring path(kMaxPath, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), kMaxPath);
    path.resize(length);
    return std::filesystem::path(path).parent_path() / kSlotFileName;
}

bool ImageInitializer::FreeTlsSlotZero(const std::filesystem::path& tlsSlot,
                                       const std::filesystem::path& workDirectory) noexcept
{
    try
    {
        // Copies still loaded can't be deleted, so those of processes that have ended are cleared here.
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(workDirectory, error))
        {
            constexpr std::string_view kPrefix = "OpenEraTlsSlot-";
            const std::string name = entry.path().filename().string();
            const std::string_view rest = std::string_view(name).substr(std::min(kPrefix.size(), name.size()));
            DWORD owner = 0;
            if (name.starts_with(kPrefix) &&
                std::from_chars(std::to_address(rest.begin()), std::to_address(rest.end()), owner).ec == std::errc{} &&
                owner != GetCurrentProcessId())
            {
                const Handle process(OpenProcess(SYNCHRONIZE, FALSE, owner));
                if (!process || WaitForSingleObject(process.get(), 0) == WAIT_OBJECT_0)
                {
                    std::filesystem::remove(entry.path(), error);
                }
            }
        }
        Logger log;
        State state(tlsSlot, workDirectory, log);
        return state.MoveHostTls();
    }
    catch (...)
    {
        return false;
    }
}
} // namespace OpenEra::Loader
