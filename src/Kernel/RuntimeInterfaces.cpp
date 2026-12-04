#include "RuntimeInterfaces.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <Windows.h>

#include "Kernel/Async.h"
#include "Kernel/GameRuntimeShims.h"
#include "Kernel/Recording.h"
#include "Kernel/ShimModule.h"
#include "Kernel/StubRegistry.h"
#include "Kernel/TaskQueue.h"

namespace OpenEra::Kernel
{
namespace
{
constexpr std::string_view kModule = "xgameruntime.dll";
constexpr int32_t kOk = 0;
constexpr int32_t kNotImplemented = std::bit_cast<int32_t>(0x8000'4001U); // E_NOTIMPL
constexpr int32_t kPointer = std::bit_cast<int32_t>(0x8000'4003U);        // E_POINTER
constexpr size_t kRecordedSlots = 128;

std::atomic<StubRegistry*>& Stubs() noexcept
{
    static std::atomic<StubRegistry*> stubs{nullptr};
    return stubs;
}

void Record(std::string_view symbol, std::string_view note) noexcept
{
    if (auto* const stubs = Stubs().load())
    {
        std::ignore = stubs->RecordHit(StubKind::GameCoreApi, kModule, symbol, note);
    }
}

struct Interface;
using SlotFunction = int32_t (*)(Interface* self, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth,
                                 uint64_t fifth) noexcept;

// What QueryApiImpl hands back: a vtable pointer first, as the title calls it.
struct Interface
{
    const SlotFunction* Vtable = nullptr;
    std::string Name;
};

template <size_t Slot>
[[gsl::suppress("con.3")]] int32_t Dispatch(Interface* self, uint64_t first, uint64_t second, uint64_t third,
                                            uint64_t fourth, uint64_t fifth) noexcept
{
    if (self == nullptr)
    {
        return kPointer;
    }
    try
    {
        Record(std::format("{}::slot{:03}", self->Name, Slot),
               std::format("recording stand-in; arguments {}, {}, {}, {}, {}", DescribeArgument(first),
                           DescribeArgument(second), DescribeArgument(third), DescribeArgument(fourth),
                           DescribeArgument(fifth)));
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    return kNotImplemented;
}

template <size_t... Slots>
constexpr std::array<SlotFunction, sizeof...(Slots)> MakeVtable(std::index_sequence<Slots...> /*slots*/) noexcept
{
    return {&Dispatch<Slots>...};
}

using Vtable = std::array<SlotFunction, kRecordedSlots>;

// ---- Runtime functions without a documented-name shim ----------------------------------------
// Semantics from the public GDK reference pages.

constexpr int32_t kInsufficientBuffer = std::bit_cast<int32_t>(0x8007'007AU); // E_NOT_SUFFICIENT_BUFFER
constexpr int32_t kInvalidArgument = std::bit_cast<int32_t>(0x8007'0057U);    // E_INVALIDARG

bool& TimeSensitive() noexcept
{
    thread_local bool timeSensitive = false;
    return timeSensitive;
}

// XThreadSetTimeSensitive / XThreadIsTimeSensitive: a per-thread flag. Windows has no
// equivalent restriction, so nothing else changes.
int32_t ThreadSetTimeSensitive(bool isTimeSensitive) noexcept
{
    TimeSensitive() = isTimeSensitive;
    return kOk;
}

bool ThreadIsTimeSensitive() noexcept
{
    return TimeSensitive();
}

[[gsl::suppress("type.1")]] constexpr char Narrow(wchar_t character) noexcept
{
    return static_cast<char>(character);
}

// XPackageGetUserLocale: the user's locale name, such as "en-US".
[[gsl::suppress("type.1")]] int32_t PackageGetUserLocale(size_t size, char* locale) noexcept
{
    if (locale == nullptr || size == 0)
    {
        return kInvalidArgument;
    }
    std::array<wchar_t, LOCALE_NAME_MAX_LENGTH> wide{};
    const auto length = static_cast<size_t>(std::max(GetUserDefaultLocaleName(wide.data(), LOCALE_NAME_MAX_LENGTH), 0));
    if (length == 0)
    {
        return std::bit_cast<int32_t>(0x8000'4005U); // E_FAIL
    }
    // Locale names are ASCII; the length counts the terminator.
    if (size < length)
    {
        return kInsufficientBuffer;
    }
    const std::span<char> out(locale, size);
    std::ranges::transform(std::span(wide).first(length), out.begin(), &Narrow);
    return kOk;
}

// XVersion and XSystemAnalyticsInfo, as the reference pages declare them.
struct Version
{
    uint16_t Major = 0;
    uint16_t Minor = 0;
    uint16_t Build = 0;
    uint16_t Revision = 0;
};
static_assert(sizeof(Version) == 8);

struct AnalyticsInfo
{
    Version OsVersion;
    Version HostingOsVersion;
    std::array<char, 64> Family{};
    std::array<char, 64> Form{};
};
static_assert(sizeof(AnalyticsInfo) == 144);

[[gsl::suppress("type.1")]] Version HostVersion() noexcept
{
    using GetVersion = int32_t(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    auto* const ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto query = ntdll == nullptr ? nullptr : GetProcAddress(ntdll, "RtlGetVersion");
    if (query == nullptr || FromShimProc<std::remove_pointer_t<GetVersion>>(ToShimProc(query))(&info) != 0)
    {
        return {};
    }
    return {.Major = static_cast<uint16_t>(info.dwMajorVersion),
            .Minor = static_cast<uint16_t>(info.dwMinorVersion),
            .Build = static_cast<uint16_t>(info.dwBuildNumber),
            .Revision = 0};
}

void CopyText(std::string_view text, std::array<char, 64>& out) noexcept
{
    const size_t count = std::min(text.size(), out.size() - 1);
    std::ranges::copy(text.substr(0, count), out.begin());
    out.at(count) = '\0';
}

// XSystemGetAnalyticsInfo returns the structure by value, so the method gets a buffer to fill
// after the interface pointer and returns it, as the observed call expects.
AnalyticsInfo* SystemGetAnalyticsInfo(const Interface* /*self*/, AnalyticsInfo* result) noexcept
{
    if (result == nullptr)
    {
        return nullptr;
    }
    *result = AnalyticsInfo{};
    result->OsVersion = HostVersion();
    result->HostingOsVersion = result->OsVersion;
    const bool console =
        CurrentGameRuntimeTitle().Device != DeviceType::Pc && CurrentGameRuntimeTitle().Device != DeviceType::Unknown;
    CopyText(console ? "Windows.Xbox" : "Windows.Desktop", result->Family);
    switch (CurrentGameRuntimeTitle().Device)
    {
    case DeviceType::XboxScarlettAnaconda:
        CopyText("Xbox Series X", result->Form);
        break;
    case DeviceType::XboxOne:
        CopyText("Xbox One", result->Form);
        break;
    default:
        CopyText("Desktop", result->Form);
        break;
    }
    return result;
}

// XNetworkingConnectivityHint and its enumerations, as the reference pages declare them.
enum class ConnectivityLevel : uint32_t // NOLINT(performance-enum-size): ABI type.
{
    Unknown = 0,
    None = 1,
    LocalAccess = 2,
    InternetAccess = 3,
    ConstrainedInternetAccess = 4,
};
enum class ConnectivityCost : uint32_t // NOLINT(performance-enum-size): ABI type.
{
    Unknown = 0,
    Unrestricted = 1,
    Fixed = 2,
    Variable = 3,
};
struct ConnectivityHint
{
    ConnectivityLevel Level = ConnectivityLevel::Unknown;
    ConnectivityCost Cost = ConnectivityCost::Unknown;
    uint32_t IanaInterfaceType = 0;
    bool NetworkInitialized = false;
    bool ApproachingDataLimit = false;
    bool OverDataLimit = false;
    bool Roaming = false;
};
static_assert(sizeof(ConnectivityHint) == 16);

// NL_NETWORK_CONNECTIVITY_HINT, which Windows' GetNetworkConnectivityHint fills (iphlpapi, Windows 10 2004 on). Its
// levels match the console's, with one more, Hidden, for a network that hides its level.
struct HostConnectivityHint
{
    int32_t Level = 0;
    int32_t Cost = 0;
    uint8_t ApproachingDataLimit = 0;
    uint8_t OverDataLimit = 0;
    uint8_t Roaming = 0;
};
static_assert(sizeof(HostConnectivityHint) == 12);

[[gsl::suppress("type.1")]] std::optional<HostConnectivityHint> HostConnectivity() noexcept
{
    using Query = uint32_t WINAPI(HostConnectivityHint*);
    static Query* const kQuery = []() noexcept -> Query*
    {
        auto* const iphlpapi = LoadLibraryExW(L"iphlpapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto found = iphlpapi == nullptr ? nullptr : GetProcAddress(iphlpapi, "GetNetworkConnectivityHint");
        return found == nullptr ? nullptr : FromShimProc<Query>(ToShimProc(found));
    }();
    HostConnectivityHint hint{};
    if (kQuery == nullptr || kQuery(&hint) != 0)
    {
        return std::nullopt;
    }
    return hint;
}

// XNetworkingGetConnectivityHint: the host's connectivity. The host's network is up before a title starts, so it's
// always initialized, which titles wait for before any networking. Without the host's hint, internet access.
int32_t NetworkingGetConnectivityHint(ConnectivityHint* hint) noexcept
{
    constexpr int32_t kHiddenLevel = 5;
    constexpr int32_t kHighestCost = 3;
    constexpr uint32_t kEthernet = 6; // IANA ethernetCsmacd.
    if (hint == nullptr)
    {
        return kPointer;
    }
    *hint = ConnectivityHint{};
    hint->NetworkInitialized = true;
    if (const auto host = HostConnectivity())
    {
        const int32_t level = host->Level == kHiddenLevel ? static_cast<int32_t>(ConnectivityLevel::None) : host->Level;
        hint->Level = level >= 0 && level <= static_cast<int32_t>(ConnectivityLevel::ConstrainedInternetAccess)
                          ? static_cast<ConnectivityLevel>(level)
                          : ConnectivityLevel::Unknown;
        hint->Cost = host->Cost >= 0 && host->Cost <= kHighestCost ? static_cast<ConnectivityCost>(host->Cost)
                                                                   : ConnectivityCost::Unknown;
        hint->ApproachingDataLimit = host->ApproachingDataLimit != 0;
        hint->OverDataLimit = host->OverDataLimit != 0;
        hint->Roaming = host->Roaming != 0;
    }
    else
    {
        hint->Level = ConnectivityLevel::InternetAccess;
        hint->Cost = ConnectivityCost::Unrestricted;
    }
    hint->IanaInterfaceType =
        hint->Level == ConnectivityLevel::None || hint->Level == ConnectivityLevel::Unknown ? 0 : kEthernet;
    return kOk;
}

// A documented runtime function as an interface method: the same arguments after the interface pointer.
template <auto Function>
struct Method;

template <typename Result, typename... Arguments, Result (*Function)(Arguments...) noexcept>
struct Method<Function>
{
    static Result Call(const Interface* /*self*/, Arguments... arguments) noexcept { return Function(arguments...); }
};

template <auto Function>
SlotFunction AsSlot() noexcept
{
    return FromShimProc<std::remove_pointer_t<SlotFunction>>(ToShimProc(&Method<Function>::Call));
}

// The runtime APIs, by the GUID a title passes to QueryApiImpl. Each slot below was matched against
// the documented call a test application makes at that point, in order, and with matching
// arguments (#101). Where the application reported a failing call by name, that confirms it.

// {073B7DCB-1FCF-4030-94BE-E3C9EB623428}: queried at initialization. XTaskQueue, XAsync, XThread.
constexpr GuidBytes kCoreApi = MakeGuid(0x073B'7DCB, 0x1FCF, 0x4030, {0x94, 0xBE, 0xE3, 0xC9, 0xEB, 0x62, 0x34, 0x28});
// {B884675D-B738-4A9C-815D-9A9A1E0C6C9B}: queried where the application reads system information.
constexpr GuidBytes kSystemApi =
    MakeGuid(0xB884'675D, 0xB738, 0x4A9C, {0x81, 0x5D, 0x9A, 0x9A, 0x1E, 0x0C, 0x6C, 0x9B});
// {E349BD1A-FC20-4E40-B99C-4178CC6B409F} with interface {1861CF2E-E18B-4834-A9F5-B4A4E6EFB4CF}:
// queried where the application reads its console and sandbox identifiers.
constexpr GuidBytes kSystemIdApi =
    MakeGuid(0xE349'BD1A, 0xFC20, 0x4E40, {0xB9, 0x9C, 0x41, 0x78, 0xCC, 0x6B, 0x40, 0x9F});
// {973A344E-24BF-4D0F-8457-56C534892B29} with interface {2549F142-6419-4A06-97B5-931AAB7C2F34}:
// queried where the application reads its title id.
constexpr GuidBytes kGameApi = MakeGuid(0x973A'344E, 0x24BF, 0x4D0F, {0x84, 0x57, 0x56, 0xC5, 0x34, 0x89, 0x2B, 0x29});
// {AF406016-E850-4AA8-A88D-2F3DCB9DAC7E}: queried where the application reads its package.
constexpr GuidBytes kPackageApi =
    MakeGuid(0xAF40'6016, 0xE850, 0x4AA8, {0xA8, 0x8D, 0x2F, 0x3D, 0xCB, 0x9D, 0xAC, 0x7E});
// {37E56907-2F10-41E8-B72F-36EDB185331A} with interface {BF2346B2-39AF-4658-B5EA-44713C7E83B3}: queried where the
// application checks networking (#130).
constexpr GuidBytes kNetworkingApi =
    MakeGuid(0x37E5'6907, 0x2F10, 0x41E8, {0xB7, 0x2F, 0x36, 0xED, 0xB1, 0x85, 0x33, 0x1A});

Vtable CoreVtable() noexcept
{
    Vtable table = MakeVtable(std::make_index_sequence<kRecordedSlots>{});
    // (block, false) while the application waits for its operation.
    table.at(3) = AsSlot<&Gdk::AsyncGetStatus>();
    // (block) where the application cancels an operation.
    table.at(5) = AsSlot<&Gdk::AsyncCancel>();
    // (block, context, identity, identity name, provider) where the application starts a provider.
    table.at(7) = AsSlot<&Gdk::AsyncBegin>();
    // (block, 0) from inside the provider's begin operation; XAsyncBegin then failed with its result.
    table.at(9) = AsSlot<&Gdk::AsyncSchedule>();
    // (block, S_OK, 4) from the provider finishing its work.
    table.at(10) = AsSlot<&Gdk::AsyncComplete>();
    // (block, identity, 4, buffer, &used), with the identity XAsyncBegin was given.
    table.at(11) = AsSlot<&Gdk::AsyncGetResult>();
    // (Manual, Manual, &queue) where the application creates a manual queue.
    table.at(12) = AsSlot<&Gdk::TaskQueueCreate>();
    // (queue, Work, timeout) right after a callback was submitted to the work port.
    table.at(16) = AsSlot<&Gdk::TaskQueueDispatch>();
    // (queue) right after the queue was terminated.
    table.at(17) = AsSlot<&Gdk::TaskQueueCloseHandle>();
    // (queue, Work, context, callback) after the manual queue was created.
    table.at(18) = AsSlot<&Gdk::TaskQueueSubmitCallback>();
    // (queue, Completion, 50, context, callback) where the application submits a delayed callback.
    table.at(19) = AsSlot<&Gdk::TaskQueueSubmitDelayedCallback>();
    // (queue, false, context, callback) where the application terminates a queue.
    table.at(22) = AsSlot<&Gdk::TaskQueueTerminate>();
    // (true) where the application makes its thread time-sensitive.
    table.at(27) = AsSlot<&ThreadSetTimeSensitive>();
    // () first in the same check, which expects threads to start non-time-sensitive.
    table.at(30) = AsSlot<&ThreadIsTimeSensitive>();
    return table;
}

Vtable SystemVtable() noexcept
{
    Vtable table = MakeVtable(std::make_index_sequence<kRecordedSlots>{});
    // (buffer) first where the application reads system information; it then used the return
    // value as a pointer, as a by-value structure return does.
    table.at(3) = FromShimProc<std::remove_pointer_t<SlotFunction>>(ToShimProc(&SystemGetAnalyticsInfo));
    return table;
}

Vtable SystemIdVtable() noexcept
{
    Vtable table = MakeVtable(std::make_index_sequence<kRecordedSlots>{});
    // (39, buffer, &used): the documented console id length, where the application reads it.
    table.at(3) = AsSlot<&Gdk::SystemGetConsoleId>();
    // (16, buffer, &used): the documented sandbox id length, next.
    table.at(4) = AsSlot<&Gdk::SystemGetXboxLiveSandboxId>();
    return table;
}

Vtable GameVtable() noexcept
{
    Vtable table = MakeVtable(std::make_index_sequence<kRecordedSlots>{});
    // (&titleId) where the application reads its title id.
    table.at(3) = AsSlot<&Gdk::GameGetXboxTitleId>();
    return table;
}

Vtable PackageVtable() noexcept
{
    Vtable table = MakeVtable(std::make_index_sequence<kRecordedSlots>{});
    // (85, buffer): LOCALE_NAME_MAX_LENGTH, where the application reads the user's locale.
    table.at(11) = AsSlot<&PackageGetUserLocale>();
    return table;
}

Vtable NetworkingVtable() noexcept
{
    Vtable table = MakeVtable(std::make_index_sequence<kRecordedSlots>{});
    // (&hint): the application's networking check reports it failing by name. A retail title asks each frame.
    table.at(15) = AsSlot<&NetworkingGetConnectivityHint>();
    return table;
}

const SlotFunction* VtableFor(const GuidBytes& api) noexcept
{
    static const Vtable kRecording = MakeVtable(std::make_index_sequence<kRecordedSlots>{});
    static const Vtable kCore = CoreVtable();
    static const Vtable kSystem = SystemVtable();
    static const Vtable kSystemId = SystemIdVtable();
    static const Vtable kGame = GameVtable();
    static const Vtable kPackage = PackageVtable();
    static const Vtable kNetworking = NetworkingVtable();
    static const std::array<std::pair<GuidBytes, const Vtable*>, 6> kMapped = {{{kCoreApi, &kCore},
                                                                                {kSystemApi, &kSystem},
                                                                                {kSystemIdApi, &kSystemId},
                                                                                {kGameApi, &kGame},
                                                                                {kPackageApi, &kPackage},
                                                                                {kNetworkingApi, &kNetworking}}};
    const auto found = std::ranges::find_if(kMapped, [&api](const auto& entry) noexcept { return entry.first == api; });
    return found == kMapped.end() ? kRecording.data() : found->second->data();
}

// One stand-in per (API, interface) pair, kept for the life of the process: titles keep what
// QueryApiImpl returns.
Interface* InterfaceFor(const GuidBytes& api, const GuidBytes& id)
{
    static std::mutex mutex;
    static std::map<std::pair<GuidBytes, GuidBytes>, std::unique_ptr<Interface>> interfaces;
    const std::scoped_lock lock(mutex);
    auto& entry = interfaces[{api, id}];
    if (!entry)
    {
        entry = std::make_unique<Interface>();
        entry->Vtable = VtableFor(api);
        entry->Name = api == id ? std::format("api {}", FormatGuid(api))
                                : std::format("api {} interface {}", FormatGuid(api), FormatGuid(id));
    }
    return entry.get();
}

// Looked up next to the two above but not called in observed runs. A title's loader uses the runtime
// only when every look-up succeeds, so these are exported, recording any call.
template <size_t Name>
int32_t Unobserved(uint64_t first, uint64_t second, uint64_t third, uint64_t fourth) noexcept
{
    static constexpr std::array<std::string_view, 4> kNames = {"InitializeApiImpl", "InitializeApiImplEx",
                                                               "UninitializeApiImpl", "XErrorReport"};
    try
    {
        Record(kNames.at(Name),
               std::format("not observed before; arguments {}, {}, {}, {}", DescribeArgument(first),
                           DescribeArgument(second), DescribeArgument(third), DescribeArgument(fourth)));
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    return kNotImplemented;
}

int32_t InitializeApiImplEx2(uint64_t first, uint64_t second, uint32_t flags, const void* reserved) noexcept
{
    try
    {
        Record("InitializeApiImplEx2", std::format("{:#x}, {:#x}, flags {:#x}, {}", first, second, flags,
                                                   DescribeArgument(std::bit_cast<uint64_t>(reserved))));
    }
    catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
    {
    }
    return kOk;
}

int32_t QueryApiImpl(const GuidBytes* api, const GuidBytes* id, void** out) noexcept
{
    if (api == nullptr || id == nullptr || out == nullptr)
    {
        return kPointer;
    }
    *out = nullptr;
    try
    {
        Interface* const found = InterfaceFor(*api, *id);
        Record(std::format("QueryApiImpl {}", found->Name), "recording stand-in");
        *out = found;
        return kOk;
    }
    catch (...)
    {
        return std::bit_cast<int32_t>(0x8007'000EU); // E_OUTOFMEMORY
    }
}
} // namespace

bool ExportRuntimeInterfaces(ShimModule& runtime)
{
    return runtime.Export("InitializeApiImplEx2", ToShimProc(&InitializeApiImplEx2)) &&
           runtime.Export("QueryApiImpl", ToShimProc(&QueryApiImpl)) &&
           runtime.Export("InitializeApiImpl", ToShimProc(&Unobserved<0>)) &&
           runtime.Export("InitializeApiImplEx", ToShimProc(&Unobserved<1>)) &&
           runtime.Export("UninitializeApiImpl", ToShimProc(&Unobserved<2>)) &&
           runtime.Export("XErrorReport", ToShimProc(&Unobserved<3>));
}

void SetRuntimeInterfaceStubs(StubRegistry* stubs) noexcept
{
    Stubs().store(stubs);
}
} // namespace OpenEra::Kernel
