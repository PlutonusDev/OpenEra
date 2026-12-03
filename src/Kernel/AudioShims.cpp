#include "AudioShims.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <Windows.h>

#include "Core/RangeAllocator.h"
#include "Kernel/ShimModule.h"
#include "Kernel/StubRegistry.h"

namespace OpenEra::Kernel::Apu
{
namespace
{
constexpr HResult kHResultPointer = std::bit_cast<HResult>(0x8000'4003U);
constexpr uint64_t kDefaultAlignment = 16;
constexpr uint64_t kMaxHeapBytes = 0x1'0000'0000ULL - kAddressBase;

struct VirtualFreeDeleter
{
    void operator()(std::byte* block) const noexcept { VirtualFree(block, 0, MEM_RELEASE); }
};

struct Heap
{
    std::unique_ptr<std::byte, VirtualFreeDeleter> Block;
    uint64_t Size = 0;
    Core::RangeAllocator Free;                // Offsets into Block.
    std::map<uint64_t, uint64_t> Allocations; // Offset -> size.
};

struct State
{
    std::mutex Mutex;
    std::unique_ptr<Heap> Heap;
};

State& Global() noexcept
{
    static State state;
    return state;
}

// Offset of `address` into the heap, if it's inside.
std::optional<uint64_t> OffsetOf(const Heap& heap, const void* address) noexcept
{
    const auto start = std::bit_cast<uintptr_t>(heap.Block.get());
    const auto value = std::bit_cast<uintptr_t>(address);
    if (value < start || value - start >= heap.Size)
    {
        return std::nullopt;
    }
    return value - start;
}

[[gsl::suppress("bounds.1")]] void* AddressAt(const Heap& heap, uint64_t offset) noexcept
{
    return heap.Block.get() + offset; // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}

HResult WINAPI CreateHeapShim(uint32_t cachedBytes, uint32_t nonCachedBytes) noexcept
{
    return CreateHeap(cachedBytes, nonCachedBytes);
}

HResult WINAPI AllocShim(void** virtualAddress, ApuAddress* apuAddress, uint32_t sizeInBytes, uint32_t alignment,
                         uint32_t flags) noexcept
{
    return Alloc(virtualAddress, apuAddress, sizeInBytes, alignment, flags);
}

HResult WINAPI FreeShim(void* virtualAddress) noexcept
{
    return Free(virtualAddress);
}

bool WINAPI IsVirtualAddressValidShim(const void* virtualAddress, uint32_t sizeInBytes) noexcept
{
    return IsVirtualAddressValid(virtualAddress, sizeInBytes);
}

ApuAddress WINAPI MapVirtualAddressShim(const void* virtualAddress) noexcept
{
    return MapVirtualAddress(virtualAddress);
}

void* WINAPI MapApuAddressShim(ApuAddress apuAddress) noexcept
{
    return MapApuAddress(apuAddress);
}
} // namespace

HResult CreateHeap(uint32_t cachedBytes, uint32_t nonCachedBytes) noexcept
{
    return GuardHResult("ApuCreateHeap",
                        [&]
                        {
                            const uint64_t size = uint64_t{cachedBytes} + nonCachedBytes;
                            if (size == 0 || size > kMaxHeapBytes)
                            {
                                return kHResultInvalidArgument;
                            }
                            State& state = Global();
                            const std::scoped_lock lock(state.Mutex);
                            if (state.Heap != nullptr)
                            {
                                ReportPartialShim(StubKind::Win32Import, "AcpHal.dll", "ApuCreateHeap",
                                                  "called again after the heap was created");
                                return kHResultFail;
                            }
                            auto* const block = static_cast<std::byte*>(
                                VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                            if (block == nullptr)
                            {
                                return kHResultOutOfMemory;
                            }
                            auto heap = std::make_unique<Heap>();
                            heap->Block.reset(block);
                            heap->Size = size;
                            heap->Free = Core::RangeAllocator(0, size);
                            state.Heap = std::move(heap);
                            return kHResultOk;
                        });
}

HResult Alloc(void** virtualAddress, ApuAddress* apuAddress, uint32_t sizeInBytes, uint32_t alignment,
              uint32_t /*flags*/) noexcept
{
    return GuardHResult("ApuAlloc",
                        [&]
                        {
                            if (virtualAddress == nullptr)
                            {
                                return kHResultPointer;
                            }
                            *virtualAddress = nullptr;
                            if (apuAddress != nullptr)
                            {
                                *apuAddress = 0;
                            }
                            if (sizeInBytes == 0 || (alignment != 0 && !std::has_single_bit(alignment)))
                            {
                                return kHResultInvalidArgument;
                            }
                            State& state = Global();
                            const std::scoped_lock lock(state.Mutex);
                            if (state.Heap == nullptr)
                            {
                                return kHResultFail;
                            }
                            Heap& heap = *state.Heap;
                            const auto offset =
                                heap.Free.Allocate(sizeInBytes, alignment == 0 ? kDefaultAlignment : alignment);
                            if (!offset)
                            {
                                return kHResultOutOfMemory;
                            }
                            heap.Allocations.emplace(*offset, sizeInBytes);
                            *virtualAddress = AddressAt(heap, *offset);
                            if (apuAddress != nullptr)
                            {
                                *apuAddress = kAddressBase + static_cast<ApuAddress>(*offset);
                            }
                            return kHResultOk;
                        });
}

HResult Free(void* virtualAddress) noexcept
{
    return GuardHResult("ApuFree",
                        [&]
                        {
                            State& state = Global();
                            const std::scoped_lock lock(state.Mutex);
                            if (state.Heap == nullptr)
                            {
                                return kHResultFail;
                            }
                            Heap& heap = *state.Heap;
                            const auto offset = OffsetOf(heap, virtualAddress);
                            const auto allocation = offset ? heap.Allocations.find(*offset) : heap.Allocations.end();
                            if (allocation == heap.Allocations.end())
                            {
                                return kHResultInvalidArgument;
                            }
                            heap.Free.Free(allocation->first, allocation->second);
                            heap.Allocations.erase(allocation);
                            return kHResultOk;
                        });
}

bool IsVirtualAddressValid(const void* virtualAddress, uint32_t sizeInBytes) noexcept
{
    return GuardShim<bool>("ApuIsVirtualAddressValid", false, false,
                           [&]
                           {
                               State& state = Global();
                               const std::scoped_lock lock(state.Mutex);
                               if (state.Heap == nullptr)
                               {
                                   return false;
                               }
                               const Heap& heap = *state.Heap;
                               const auto offset = OffsetOf(heap, virtualAddress);
                               // The allocation starting at or before the offset.
                               const auto after =
                                   offset ? heap.Allocations.upper_bound(*offset) : heap.Allocations.begin();
                               if (after == heap.Allocations.begin())
                               {
                                   return false;
                               }
                               const auto allocation = std::prev(after);
                               return *offset + sizeInBytes <= allocation->first + allocation->second;
                           });
}

ApuAddress MapVirtualAddress(const void* virtualAddress) noexcept
{
    State& state = Global();
    const std::scoped_lock lock(state.Mutex);
    if (state.Heap == nullptr)
    {
        return 0;
    }
    const auto offset = OffsetOf(*state.Heap, virtualAddress);
    return offset ? kAddressBase + static_cast<ApuAddress>(*offset) : 0;
}

void* MapApuAddress(ApuAddress apuAddress) noexcept
{
    State& state = Global();
    const std::scoped_lock lock(state.Mutex);
    if (state.Heap == nullptr || apuAddress < kAddressBase || apuAddress - kAddressBase >= state.Heap->Size)
    {
        return nullptr;
    }
    return AddressAt(*state.Heap, apuAddress - kAddressBase);
}

void DestroyHeap() noexcept
{
    State& state = Global();
    std::unique_ptr<Heap> heap;
    {
        const std::scoped_lock lock(state.Mutex);
        heap = std::move(state.Heap);
    }
}
} // namespace OpenEra::Kernel::Apu

namespace OpenEra::Kernel::AcpHal
{
namespace
{
constexpr std::string_view kModule = "AcpHal.dll";

struct Object;
using Method = uint64_t (*)(Object* self, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth) noexcept;
constexpr size_t kMethods = 8;

struct Object
{
    const Method* Methods = nullptr;
};

constexpr std::array<std::string_view, kMethods> kMethodNames{"AcpHal::slot000", "AcpHal::slot001", "AcpHal::slot002",
                                                              "AcpHal::slot003", "AcpHal::slot004", "AcpHal::slot005",
                                                              "AcpHal::slot006", "AcpHal::slot007"};

// Slots titles are seen calling (start-up with two sizes, shut-down, commands, release) succeed; others fail.
template <size_t Slot, bool Seen>
uint64_t Call(Object* /*self*/, uint64_t /*first*/, uint64_t /*second*/, uint64_t /*third*/,
              uint64_t /*fourth*/) noexcept
{
    ReportPartialShim(StubKind::Win32Import, kModule, kMethodNames.at(Slot),
                      Seen ? "succeeds; nothing runs on an audio processor yet" : "not mapped");
    return Seen ? 0 : std::bit_cast<uint32_t>(kHResultNotImplemented);
}

constexpr std::array<Method, kMethods> kObjectMethods{&Call<0, true>,  &Call<1, true>,  &Call<2, true>,
                                                      &Call<3, false>, &Call<4, false>, &Call<5, true>,
                                                      &Call<6, false>, &Call<7, false>};

Object& Instance() noexcept
{
    static Object object{kObjectMethods.data()};
    return object;
}

void FreeContexts(ShapeContexts& contexts) noexcept
{
    for (void*& kind : contexts.Contexts)
    {
        if (kind != nullptr)
        {
            std::ignore = Apu::Free(kind);
            kind = nullptr;
        }
    }
}
} // namespace

HResult AllocateShapeContexts(ShapeContexts* contexts) noexcept
{
    if (contexts == nullptr)
    {
        return std::bit_cast<HResult>(0x8000'4003U);
    }
    contexts->Contexts.fill(nullptr);
    for (size_t kind = 0; kind < contexts->Counts.size(); ++kind)
    {
        const uint32_t count = contexts->Counts.at(kind);
        if (count == 0)
        {
            continue;
        }
        if (count > kMaxShapeContexts)
        {
            FreeContexts(*contexts);
            return kHResultInvalidArgument;
        }
        const uint32_t bytes = count * kShapeContextBytes;
        void* memory = nullptr;
        if (const HResult result = Apu::Alloc(&memory, nullptr, bytes, kShapeContextBytes, 0); result != kHResultOk)
        {
            FreeContexts(*contexts);
            return result;
        }
        std::memset(memory, 0, bytes);
        contexts->Contexts.at(kind) = memory;
    }
    return kHResultOk;
}

HResult ReleaseShapeContexts(ShapeContexts* contexts) noexcept
{
    if (contexts == nullptr)
    {
        return std::bit_cast<HResult>(0x8000'4003U);
    }
    FreeContexts(*contexts);
    return kHResultOk;
}

HResult Create(void** object) noexcept
{
    if (object == nullptr)
    {
        return std::bit_cast<HResult>(0x8000'4003U);
    }
    *object = &Instance();
    return kHResultOk;
}
} // namespace OpenEra::Kernel::AcpHal

namespace OpenEra::Kernel::XApu
{
namespace
{
constexpr std::string_view kModule = "xapu.dll";

struct Connection
{
    std::unique_ptr<std::byte, Apu::VirtualFreeDeleter> Shared;
};

struct Connections
{
    std::mutex Mutex;
    std::vector<std::unique_ptr<Connection>> Open;
};

Connections& Global() noexcept
{
    static Connections connections;
    return connections;
}

bool IsOpen(const void* connection) noexcept
{
    Connections& connections = Global();
    const std::scoped_lock lock(connections.Mutex);
    return std::ranges::any_of(connections.Open, [&](const auto& open) noexcept { return open.get() == connection; });
}
} // namespace

HResult Connect(const ConnectOptions* options, void** shared, void** connection) noexcept
{
    return GuardHResult("XApuConnect",
                        [&]
                        {
                            if (shared == nullptr || connection == nullptr)
                            {
                                return std::bit_cast<HResult>(0x8000'4003U);
                            }
                            *shared = nullptr;
                            *connection = nullptr;
                            const uint32_t bytes = options == nullptr ? 0 : options->SharedBytes;
                            if (bytes > kMaxSharedBytes)
                            {
                                return kHResultInvalidArgument;
                            }
                            auto open = std::make_unique<Connection>();
                            if (bytes != 0)
                            {
                                open->Shared.reset(static_cast<std::byte*>(
                                    VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
                                if (open->Shared == nullptr)
                                {
                                    return kHResultOutOfMemory;
                                }
                            }
                            ReportPartialShim(StubKind::Win32Import, kModule, "XApuConnect",
                                              "connected; commands are taken but not run");
                            *shared = open->Shared.get();
                            *connection = open.get();
                            Connections& connections = Global();
                            const std::scoped_lock lock(connections.Mutex);
                            connections.Open.push_back(std::move(open));
                            return kHResultOk;
                        });
}

HResult Disconnect(void* connection) noexcept
{
    Connections& connections = Global();
    std::unique_ptr<Connection> closed;
    {
        const std::scoped_lock lock(connections.Mutex);
        const auto open = std::ranges::find_if(connections.Open, [&](const auto& candidate) noexcept
                                               { return candidate.get() == connection; });
        if (open == connections.Open.end())
        {
            return kHResultInvalidArgument;
        }
        closed = std::move(*open);
        connections.Open.erase(open);
    }
    return kHResultOk;
}

HResult EnqueueCommand(void* connection, const void* command, uint32_t /*flags*/) noexcept
{
    if (command == nullptr || !IsOpen(connection))
    {
        return kHResultInvalidArgument;
    }
    ReportPartialShim(StubKind::Win32Import, kModule, "XApuEnqueueCommand", "dropped; no result comes back");
    return kHResultOk;
}

uint32_t GetResultCount(void* /*connection*/, uint32_t /*flags*/) noexcept
{
    return 0;
}

HResult DequeueResult(void* /*connection*/, void* /*result*/) noexcept
{
    return kHResultFail;
}
} // namespace OpenEra::Kernel::XApu

namespace OpenEra::Kernel::XDsp
{
namespace
{
constexpr std::string_view kModule = "chad.dll";

// What every connection's handle points at: nothing is read through it.
std::byte& Token() noexcept
{
    static std::byte token{};
    return token;
}

HResult Accept(std::string_view symbol, const void* connection) noexcept
{
    if (connection != &Token())
    {
        return kHResultInvalidArgument;
    }
    ReportPartialShim(StubKind::Win32Import, kModule, symbol, "succeeds; nothing runs on an audio DSP yet");
    return kHResultOk;
}
} // namespace

HResult ConnectWithMaximumStreamLimit(void* /*owner*/, uint32_t /*kind*/, uint32_t /*streamLimit*/,
                                      uint32_t /*blockBytes*/, uint32_t /*flags*/, void** connection) noexcept
{
    if (connection == nullptr)
    {
        return std::bit_cast<HResult>(0x8000'4003U);
    }
    *connection = &Token();
    ReportPartialShim(StubKind::Win32Import, kModule, "XDspConnectWithMaximumStreamLimit",
                      "connected; nothing runs on an audio DSP yet");
    return kHResultOk;
}

HResult Disconnect(void* connection) noexcept
{
    return connection == &Token() ? kHResultOk : kHResultInvalidArgument;
}

HResult Activate(void* connection, uint64_t /*first*/, uint64_t /*second*/, uint64_t /*third*/) noexcept
{
    return Accept("XDspActivate", connection);
}

HResult Deactivate(void* connection, uint64_t /*stream*/) noexcept
{
    return Accept("XDspDeactivate", connection);
}

HResult SubmitCommand(void* command, void* connection) noexcept
{
    return command == nullptr ? kHResultInvalidArgument : Accept("XDspSubmitCommand", connection);
}
} // namespace OpenEra::Kernel::XDsp

namespace OpenEra::Kernel
{
bool RegisterAudioShims(ShimRegistry& shims)
{
    ShimModule acpHal("AcpHal.dll", StubKind::Win32Import);
    ShimModule xapu("xapu.dll", StubKind::Win32Import);
    ShimModule chad("chad.dll", StubKind::Win32Import);
    return acpHal.Export("ApuCreateHeap", ToShimProc(&Apu::CreateHeapShim)) &&
           acpHal.Export("ApuAlloc", ToShimProc(&Apu::AllocShim)) &&
           acpHal.Export("ApuFree", ToShimProc(&Apu::FreeShim)) &&
           acpHal.Export("ApuIsVirtualAddressValid", ToShimProc(&Apu::IsVirtualAddressValidShim)) &&
           acpHal.Export("ApuMapVirtualAddress", ToShimProc(&Apu::MapVirtualAddressShim)) &&
           acpHal.Export("ApuMapApuAddress", ToShimProc(&Apu::MapApuAddressShim)) &&
           acpHal.Export("AcpHalAllocateShapeContexts", ToShimProc(&AcpHal::AllocateShapeContexts)) &&
           acpHal.Export("AcpHalReleaseShapeContexts", ToShimProc(&AcpHal::ReleaseShapeContexts)) &&
           acpHal.Export("AcpHalCreate", ToShimProc(&AcpHal::Create)) &&
           xapu.Export("XApuConnect", ToShimProc(&XApu::Connect)) &&
           xapu.Export("XApuDisconnect", ToShimProc(&XApu::Disconnect)) &&
           xapu.Export("XApuEnqueueCommand", ToShimProc(&XApu::EnqueueCommand)) &&
           xapu.Export("XApuGetResultCount", ToShimProc(&XApu::GetResultCount)) &&
           xapu.Export("XApuDequeueResult", ToShimProc(&XApu::DequeueResult)) &&
           chad.Export("XDspConnectWithMaximumStreamLimit", ToShimProc(&XDsp::ConnectWithMaximumStreamLimit)) &&
           chad.Export("XDspDisconnect", ToShimProc(&XDsp::Disconnect)) &&
           chad.Export("XDspActivate", ToShimProc(&XDsp::Activate)) &&
           chad.Export("XDspDeactivate", ToShimProc(&XDsp::Deactivate)) &&
           chad.Export("XDspSubmitCommand", ToShimProc(&XDsp::SubmitCommand)) && shims.Register(std::move(acpHal)) &&
           shims.Register(std::move(xapu)) && shims.Register(std::move(chad));
}
} // namespace OpenEra::Kernel
