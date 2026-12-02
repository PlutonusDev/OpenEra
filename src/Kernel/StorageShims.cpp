#include "StorageShims.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <Windows.h>

#include "Core/Inflate.h"
#include "Kernel/FileRouting.h"
#include "Kernel/Recording.h"
#include "Kernel/ShimModule.h"
#include "Kernel/StubRegistry.h"

// Slot functions share one signature, so some can't take self as const; the title always passes its object.
#pragma warning(disable : 26429 26461)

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

struct QueueState;

// A console DirectStorage object: a vtable pointer first, as the title calls it. Never freed: the title
// may keep using an object after its last Release.
struct StandIn
{
    const SlotFunction* Methods = nullptr;
    std::string_view Name;
    std::atomic<uint32_t> References{1};
    HANDLE File = INVALID_HANDLE_VALUE; // A file's handle, open for reading.
    // Status arrays: each entry's result, E_PENDING until the requests before it are done.
    std::vector<std::atomic<int32_t>> Statuses;
    // Queues: their requests and the thread running them.
    std::unique_ptr<QueueState> Queue;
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

// A request, as the console's queues take it. The source is a file object (or with kMemorySource an address);
// the destination an address (or with kPageDestination a list of 64 KiB page numbers, the low 16 bits of
// PageOffset saying where in the first page it starts).
struct alignas(8) Request
{
    uint64_t Options;
    uint64_t Destination;
    uint64_t PageOffset;
    uint32_t DestinationSize;
    uint64_t Source;
    uint64_t Offset;
    uint32_t SourceSize;
    uint32_t IntermediateSize; // Between two decompression stages.
    uint64_t Tag;
    uint64_t Name;
};
static_assert(sizeof(Request) == 0x48);

// Request options.
constexpr uint64_t kZlib = 1;                    // Inflate zlib (RFC 1950) data.
constexpr uint64_t kBcPack = uint64_t{0xF} << 1; // Bits 1-4: decode BCPack data of this BC format.
constexpr uint64_t kPageDestination = uint64_t{1} << 21;
constexpr uint64_t kMemorySource = uint64_t{1} << 22;

constexpr int32_t kPending = std::bit_cast<int32_t>(0x8000'000AU); // E_PENDING

struct QueueCommand
{
    std::optional<Request> Read;
    StandIn* StatusArray = nullptr; // Otherwise, a status entry to write.
    uint32_t StatusIndex = 0;
};

// A queue's commands: those enqueued, and those submitted, which its worker runs in order.
struct QueueState
{
    std::mutex Lock;
    std::condition_variable Work;
    std::condition_variable Room;
    std::deque<QueueCommand> Enqueued;
    std::deque<QueueCommand> Submitted;
    size_t Capacity = 0;
    bool Closed = false;
    int32_t Failure = 0; // The first failure since the last status entry.
    std::jthread Worker;
};

std::string_view RequestFailure(uint64_t options) noexcept
{
    if ((options & kBcPack) != 0)
    {
        return "BCPack-compressed (not decoded yet)";
    }
    if ((options & kPageDestination) != 0)
    {
        return "into physical pages (not written yet)";
    }
    return "with options not known yet";
}

// Reads a request's source bytes into `out`.
[[gsl::suppress("type.1")]] int32_t ReadSource(const Request& request, std::span<std::byte> out) noexcept
{
    if ((request.Options & kMemorySource) != 0)
    {
        std::memcpy(out.data(), std::bit_cast<const void*>(request.Source), out.size());
        return 0;
    }
    const auto* const file = std::bit_cast<const StandIn*>(request.Source);
    size_t done = 0;
    while (done < out.size())
    {
        OVERLAPPED at{};
        const uint64_t offset = request.Offset + done;
        at.Offset = static_cast<DWORD>(offset);
        at.OffsetHigh = static_cast<DWORD>(offset >> 32U);
        const DWORD wanted = static_cast<DWORD>(std::min<size_t>(out.size() - done, 1U << 30U));
        DWORD read = 0;
        if (ReadFile(file->File, out.subspan(done).data(), wanted, &read, &at) == FALSE)
        {
            return static_cast<int32_t>(HRESULT_FROM_WIN32(GetLastError()));
        }
        if (read == 0)
        {
            return static_cast<int32_t>(HRESULT_FROM_WIN32(ERROR_HANDLE_EOF));
        }
        done += read;
    }
    return 0;
}

// Runs one request. Uncompressed requests into addresses are read straight into the title's memory.
[[gsl::suppress("f.6")]] int32_t Execute(const Request& request) noexcept
{
    constexpr auto kNotImplementedResult = std::bit_cast<int32_t>(0x8000'4001U);
    constexpr auto kInvalid = std::bit_cast<int32_t>(0x8007'0057U);
    constexpr uint64_t kKnown = kZlib | kBcPack | kPageDestination | kMemorySource;
    const uint64_t unsupported = request.Options & (kBcPack | kPageDestination);
    if (unsupported != 0 || (request.Options & ~kKnown) != 0)
    {
        try
        {
            Record(std::format("queue::request options {:#x}", request.Options),
                   std::format("failed: {}", RequestFailure(request.Options)));
        }
        catch (...) // NOLINT(bugprone-empty-catch): recording is best effort.
        {
        }
        return kNotImplementedResult;
    }
    if (request.Source == 0 || request.Destination == 0)
    {
        return kInvalid;
    }
    const std::span destination(std::bit_cast<std::byte*>(request.Destination),
                                static_cast<size_t>(request.DestinationSize));
    if ((request.Options & kZlib) == 0)
    {
        return request.SourceSize > request.DestinationSize
                   ? kInvalid
                   : ReadSource(request, destination.first(request.SourceSize));
    }
    // A stream that ends short of the destination passes: nothing says it has to fill it.
    try
    {
        std::vector<std::byte> source(request.SourceSize);
        if (const int32_t read = ReadSource(request, source); read < 0)
        {
            return read;
        }
        // Inflated into a buffer of our own, then copied: back-references read what was written, and
        // destinations are often write-combined GPU memory, which the CPU reads about a hundred times slower.
        thread_local std::vector<std::byte> scratch;
        scratch.resize(destination.size());
        const auto inflated = Core::InflateZlib(source, scratch);
        if (!inflated)
        {
            Record("queue::request zlib", "the stream didn't inflate into its destination");
            return static_cast<int32_t>(0x8007'000D); // ERROR_INVALID_DATA
        }
        std::memcpy(destination.data(), scratch.data(), *inflated);
        return 0;
    }
    catch (...)
    {
        return static_cast<int32_t>(0x8007'000E); // E_OUTOFMEMORY
    }
}

// A queue's worker: runs submitted commands in order until the queue is closed.
void RunQueue(const std::stop_token& stop, QueueState& queue) noexcept
{
    while (true)
    {
        QueueCommand command;
        {
            std::unique_lock lock(queue.Lock);
            queue.Work.wait(lock, [&]() noexcept { return stop.stop_requested() || !queue.Submitted.empty(); });
            if (queue.Submitted.empty())
            {
                return;
            }
            command = queue.Submitted.front();
            queue.Submitted.pop_front();
        }
        if (command.Read)
        {
            const int32_t result = Execute(*command.Read);
            const std::scoped_lock lock(queue.Lock);
            if (result < 0 && queue.Failure >= 0)
            {
                queue.Failure = result;
            }
        }
        else if (command.StatusArray != nullptr)
        {
            const std::scoped_lock lock(queue.Lock);
            command.StatusArray->Statuses.at(command.StatusIndex).store(queue.Failure);
            queue.Failure = 0;
        }
        queue.Room.notify_all();
    }
}

// Adds a command; waits while the queue is full (one slot stays free, as on the console). A full queue that
// nothing was submitted from submits itself, since nothing else could make room.
void Enqueue(QueueState& queue, QueueCommand command)
{
    std::unique_lock lock(queue.Lock);
    while (!queue.Closed && queue.Enqueued.size() + queue.Submitted.size() + 1 >= std::max<size_t>(queue.Capacity, 2))
    {
        if (queue.Submitted.empty())
        {
            std::ranges::move(queue.Enqueued, std::back_inserter(queue.Submitted));
            queue.Enqueued.clear();
            queue.Work.notify_one();
        }
        queue.Room.wait(lock);
    }
    if (!queue.Closed)
    {
        queue.Enqueued.push_back(command);
    }
}

// queue slot 3: EnqueueRequest(request).
[[gsl::suppress("f.6")]] uint64_t QueueEnqueueRequest(StandIn* self, uint64_t request, uint64_t /*second*/,
                                                      uint64_t /*third*/, uint64_t /*fourth*/) noexcept
{
    if (request == 0 || !self->Queue)
    {
        return 0;
    }
    try
    {
        Request copied{};
        std::memcpy(&copied, std::bit_cast<const void*>(request), sizeof(copied));
        Enqueue(*self->Queue, QueueCommand{.Read = copied, .StatusArray = nullptr, .StatusIndex = 0});
    }
    catch (...) // NOLINT(bugprone-empty-catch): the request is dropped.
    {
    }
    return 0;
}

// queue slot 4: EnqueueStatus(status array, index): the entry gets the result of the requests before it.
[[gsl::suppress("f.6")]] uint64_t QueueEnqueueStatus(StandIn* self, uint64_t array, uint64_t index, uint64_t /*third*/,
                                                     uint64_t /*fourth*/) noexcept
{
    auto* const statuses = std::bit_cast<StandIn*>(array);
    if (statuses == nullptr || !self->Queue || index >= statuses->Statuses.size())
    {
        return 0;
    }
    try
    {
        statuses->Statuses.at(index).store(kPending);
        Enqueue(*self->Queue, QueueCommand{.Read = std::nullopt,
                                           .StatusArray = statuses,
                                           .StatusIndex = std::bit_cast<std::array<uint32_t, 2>>(index).front()});
    }
    catch (...) // NOLINT(bugprone-empty-catch): the entry stays pending.
    {
    }
    return 0;
}

// queue slot 6: Submit.
uint64_t QueueSubmit(StandIn* self, uint64_t /*first*/, uint64_t /*second*/, uint64_t /*third*/,
                     uint64_t /*fourth*/) noexcept
{
    if (!self->Queue)
    {
        return 0;
    }
    QueueState& queue = *self->Queue;
    try
    {
        const std::scoped_lock lock(queue.Lock);
        std::ranges::move(queue.Enqueued, std::back_inserter(queue.Submitted));
        queue.Enqueued.clear();
    }
    catch (...) // NOLINT(bugprone-empty-catch): what didn't move stays enqueued for the next submit.
    {
    }
    queue.Work.notify_one();
    return 0;
}

// queue slot 8: Close. What wasn't started never completes; returns once the running request is done. Joining a
// running worker from another thread doesn't throw.
[[gsl::suppress("f.6")]] uint64_t QueueClose(StandIn* self, uint64_t /*first*/, uint64_t /*second*/, uint64_t /*third*/,
                                             uint64_t /*fourth*/) noexcept
{
    if (!self->Queue)
    {
        return 0;
    }
    QueueState& queue = *self->Queue;
    {
        const std::scoped_lock lock(queue.Lock);
        queue.Closed = true;
        queue.Enqueued.clear();
        queue.Submitted.clear();
    }
    queue.Room.notify_all();
    queue.Worker.request_stop();
    queue.Work.notify_all();
    if (queue.Worker.joinable() && queue.Worker.get_id() != std::this_thread::get_id())
    {
        queue.Worker.join();
    }
    return 0;
}

constexpr Vtable QueueMethods() noexcept
{
    Vtable methods = Unknown();
    methods.at(3) = &QueueEnqueueRequest;
    methods.at(4) = &QueueEnqueueStatus;
    methods.at(6) = &QueueSubmit;
    methods.at(8) = &QueueClose;
    return methods;
}

constexpr Vtable kQueueMethods = QueueMethods();

// status array slot 3: IsComplete(index). The title polls entry 0.
uint64_t StatusIsComplete(StandIn* self, uint64_t index, uint64_t /*second*/, uint64_t /*third*/,
                          uint64_t /*fourth*/) noexcept
{
    return index < self->Statuses.size() && self->Statuses.at(index).load() != kPending ? 1 : 0;
}

// status array slot 4: GetHResult(index).
uint64_t StatusResult(StandIn* self, uint64_t index, uint64_t /*second*/, uint64_t /*third*/,
                      uint64_t /*fourth*/) noexcept
{
    return index < self->Statuses.size() ? std::bit_cast<uint32_t>(self->Statuses.at(index).load())
                                         : 0x8007'0057; // E_INVALIDARG
}

constexpr Vtable StatusMethods() noexcept
{
    Vtable methods = Unknown();
    methods.at(3) = &StatusIsComplete;
    methods.at(4) = &StatusResult;
    return methods;
}

constexpr Vtable kStatusMethods = StatusMethods();

// factory slot 5: CreateStatusArray(capacity, name, riid, out).
[[gsl::suppress("f.6")]] uint64_t FactoryCreateStatusArray(StandIn* /*self*/, uint64_t capacity, uint64_t /*name*/,
                                                           uint64_t /*iid*/, uint64_t out) noexcept
{
    constexpr uint64_t kLargest = 0x1'0000;
    if (out == 0 || capacity == 0 || capacity > kLargest)
    {
        return kPointer;
    }
    try
    {
        StandIn* const array = NewStandIn(kStatusMethods, "status-array");
        array->Statuses = std::vector<std::atomic<int32_t>>(capacity);
        *std::bit_cast<StandIn**>(out) = array;
        return kOk;
    }
    catch (...)
    {
        return 0x8007'000E; // E_OUTOFMEMORY
    }
}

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
        // (source type, capacity, priority, name, and a field the title sets to 1), as on the desktop plus one.
        std::array<uint64_t, 4> fields{};
        std::memcpy(fields.data(), std::bit_cast<const void*>(description), sizeof(fields));
        Record(
            std::format("factory::CreateQueue {}", Guid(iid)),
            std::format("description {:#x} {:#x} {:#x} {:#x}", fields.at(0), fields.at(1), fields.at(2), fields.at(3)));
        StandIn* const queue = NewStandIn(kQueueMethods, "queue");
        queue->Queue = std::make_unique<QueueState>();
        queue->Queue->Capacity = static_cast<uint16_t>(fields.at(1));
        QueueState& state = *queue->Queue;
        state.Worker = std::jthread([&state](const std::stop_token& stop) noexcept { RunQueue(stop, state); });
        *std::bit_cast<StandIn**>(out) = queue;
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
    methods.at(5) = &FactoryCreateStatusArray;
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
