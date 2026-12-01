#include "StorageShims.h"

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include <Windows.h>

#include "Kernel/FileRouting.h"
#include "Kernel/Recording.h"
#include "Kernel/ShimModule.h"
#include "Kernel/StubRegistry.h"

namespace OpenEra::Kernel
{
namespace
{
constexpr std::string_view kModule = "XCRDAPI.dll";
constexpr size_t kRecordedSlots = 64;
constexpr uint64_t kOk = 0;
constexpr uint64_t kNotImplemented = 0x8000'4001; // E_NOTIMPL
constexpr uint64_t kPointer = 0x8000'4003;        // E_POINTER

std::atomic<StubRegistry*>& Stubs() noexcept
{
    static std::atomic<StubRegistry*> stubs{nullptr};
    return stubs;
}

// Formatting may throw; recording is best effort.
[[gsl::suppress("f.6")]] void Record(std::string_view symbol, std::string_view note) noexcept
{
    try
    {
        if (auto* const stubs = Stubs().load())
        {
            std::ignore = stubs->RecordHit(StubKind::Win32Import, kModule, symbol, note);
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): see above.
    {
    }
}

struct StandIn;
using SlotFunction = uint64_t (*)(StandIn* self, uint64_t first, uint64_t second, uint64_t third,
                                  uint64_t fourth) noexcept;
using Vtable = std::array<SlotFunction, kRecordedSlots>;

// A console DirectStorage object: a vtable pointer first, as the title calls it. Never freed: the title
// may keep using an object after its last Release.
struct StandIn
{
    const SlotFunction* Methods = nullptr;
    std::string_view Name;
    std::atomic<uint32_t> References{1};
    HANDLE File = INVALID_HANDLE_VALUE; // A file's handle, open for reading.
};

StandIn* NewStandIn(const Vtable& methods, std::string_view name)
{
    static std::mutex mutex;
    static std::deque<std::unique_ptr<StandIn>> objects;
    auto object = std::make_unique<StandIn>();
    object->Methods = methods.data();
    object->Name = name;
    const std::scoped_lock lock(mutex);
    return objects.emplace_back(std::move(object)).get();
}

std::string Guid(uint64_t address) noexcept
{
    try
    {
        GuidBytes id;
        std::memcpy(&id, std::bit_cast<const void*>(address), sizeof(id));
        return FormatGuid(id);
    }
    catch (...)
    {
        return {};
    }
}

// Unmapped slots record their arguments and fail.
template <size_t Slot>
[[gsl::suppress("f.6")]] uint64_t Unmapped(StandIn* self, uint64_t first, uint64_t second, uint64_t third,
                                           uint64_t fourth) noexcept
{
    try
    {
        Record(std::format("{}::slot{:03}", self->Name, Slot),
               std::format("recording stand-in; arguments {}, {}, {}, {}", DescribeArgument(first),
                           DescribeArgument(second), DescribeArgument(third), DescribeArgument(fourth)));
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    return kNotImplemented;
}

[[gsl::suppress("f.6")]] uint64_t QueryInterface(StandIn* self, uint64_t iid, uint64_t out, uint64_t /*third*/,
                                                 uint64_t /*fourth*/) noexcept
{
    if (out == 0)
    {
        return kPointer;
    }
    try
    {
        Record(std::format("{}::QueryInterface {}", self->Name, Guid(iid)), "recording stand-in");
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    ++self->References;
    *std::bit_cast<StandIn**>(out) = self;
    return kOk;
}

uint64_t AddRef(StandIn* self, uint64_t /*first*/, uint64_t /*second*/, uint64_t /*third*/,
                uint64_t /*fourth*/) noexcept
{
    return ++self->References;
}

uint64_t Release(StandIn* self, uint64_t /*first*/, uint64_t /*second*/, uint64_t /*third*/,
                 uint64_t /*fourth*/) noexcept
{
    const uint32_t references = self->References.load();
    return references == 0 ? 0 : --self->References;
}

template <size_t... Slots>
constexpr Vtable Recorded(std::index_sequence<Slots...> /*slots*/) noexcept
{
    return {&Unmapped<Slots>...};
}

constexpr Vtable Unknown() noexcept
{
    Vtable methods = Recorded(std::make_index_sequence<kRecordedSlots>{});
    methods.at(0) = &QueryInterface;
    methods.at(1) = &AddRef;
    methods.at(2) = &Release;
    return methods;
}

constexpr Vtable kQueueMethods = Unknown();

// factory slot 8: observed taking 0x2000000, the staging buffer size (32 MiB). Requests aren't staged
// here, so any size is accepted.
[[gsl::suppress("f.6")]] uint64_t FactorySetStagingBufferSize(StandIn* /*self*/, uint64_t size, uint64_t /*second*/,
                                                              uint64_t /*third*/, uint64_t /*fourth*/) noexcept
{
    try
    {
        Record("factory::SetStagingBufferSize", std::format("accepted; {:#x} bytes", size));
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    return kOk;
}

// factory slot 10: CreateQueue(description, riid, out), with the console's queue description.
uint64_t FactoryCreateQueue(StandIn* /*self*/, uint64_t description, uint64_t iid, uint64_t out,
                            uint64_t /*fourth*/) noexcept
{
    if (out == 0 || description == 0)
    {
        return kPointer;
    }
    try
    {
        std::array<uint64_t, 4> fields{};
        std::memcpy(fields.data(), std::bit_cast<const void*>(description), sizeof(fields));
        Record(std::format("factory::CreateQueue {}", Guid(iid)),
               std::format("queue stand-in; description {:#x} {:#x} {:#x} {:#x}", fields.at(0), fields.at(1),
                           fields.at(2), fields.at(3)));
        *std::bit_cast<StandIn**>(out) = NewStandIn(kQueueMethods, "queue");
        return kOk;
    }
    catch (...)
    {
        return 0x8007'000E; // E_OUTOFMEMORY
    }
}

constexpr Vtable kFileMethods = Unknown();

// A title path opened for reading, through the title folder and its overlay (G: is the folder).
HANDLE OpenTitleFile(const wchar_t* name)
{
    std::wstring host = name;
    if (const auto path = FileRouting::InTitle(name))
    {
        const auto routed = FileRouting::ForRead(*path);
        if (!routed.HostPath)
        {
            SetLastError(routed.Error);
            return INVALID_HANDLE_VALUE;
        }
        host = *routed.HostPath;
    }
    return CreateFileW(host.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                       nullptr);
}

// factory slot 4: OpenFile(path, riid, out), observed with a G: path, as on the desktop.
[[gsl::suppress("f.6")]] uint64_t FactoryOpenFile(StandIn* /*self*/, uint64_t path, uint64_t iid, uint64_t out,
                                                  uint64_t /*fourth*/) noexcept
{
    if (out == 0 || path == 0)
    {
        return kPointer;
    }
    try
    {
        const auto* const name = std::bit_cast<const wchar_t*>(path);
        auto* const file = OpenTitleFile(name);
        const DWORD error = GetLastError();
        Record(std::format("factory::OpenFile {}", Guid(iid)),
               std::format("{} ({})", std::filesystem::path(name).string(),
                           file == INVALID_HANDLE_VALUE ? std::format("error {}", error) : "opened"));
        if (file == INVALID_HANDLE_VALUE)
        {
            *std::bit_cast<StandIn**>(out) = nullptr;
            return HRESULT_FROM_WIN32(error);
        }
        StandIn* const object = NewStandIn(kFileMethods, "file");
        object->File = file;
        *std::bit_cast<StandIn**>(out) = object;
        return kOk;
    }
    catch (...)
    {
        return 0x8007'000E; // E_OUTOFMEMORY
    }
}

constexpr Vtable FactoryMethods() noexcept
{
    Vtable methods = Unknown();
    methods.at(4) = &FactoryOpenFile;
    methods.at(8) = &FactorySetStagingBufferSize;
    methods.at(10) = &FactoryCreateQueue;
    return methods;
}

constexpr Vtable kFactoryMethods = FactoryMethods();

// DStorageGetFactory(riid, out): the title asks once, and needs S_OK and an object.
[[gsl::suppress("f.6")]] HRESULT WINAPI DStorageGetFactoryShim(const GUID* iid, void** factory) noexcept
{
    if (factory == nullptr)
    {
        return E_POINTER;
    }
    try
    {
        static StandIn* const kInstance = NewStandIn(kFactoryMethods, "factory");
        Record(std::format("DStorageGetFactory {}", Guid(std::bit_cast<uint64_t>(iid))), "factory stand-in");
        ++kInstance->References;
        *factory = kInstance;
        return S_OK;
    }
    catch (...)
    {
        *factory = nullptr;
        return E_OUTOFMEMORY;
    }
}
} // namespace

bool RegisterStorageShims(ShimRegistry& shims, StubRegistry* stubs)
{
    Stubs().store(stubs);
    ShimModule module("XCRDAPI.dll", StubKind::Win32Import);
    return module.Export("DStorageGetFactory", ToShimProc(&DStorageGetFactoryShim)) &&
           shims.Register(std::move(module));
}
} // namespace OpenEra::Kernel
